#pragma once
#include "../audio.hpp"

// Shared only by the native DLL, native controller and synthetic tests.
namespace capture {
enum class Error : uint32_t { none, image, entry, attach, memory, layout, nested,
    overlap, domains, frames, order, properties, submission, metadata, capacity, state };
struct Control {
    uint32_t magic=0x314d5547,version=3;
    atomic<uint32_t> ready{0},done{0},error{0};
    atomic<U> quanta{0},objects{0},bytes{0};
    atomic<U> wakeups{0};
};
static_assert(atomic<U>::is_always_lock_free);
struct Cached {
    U host=0;
    uint32_t source=0,type=0;
    float x=0,y=0,z=0,gain=1;
    uint32_t known=0;
    uint32_t used=0;
};
inline size_t cacheHash(U host,uint32_t source,uint32_t type){
    return size_t((host^(U(source)<<32)^type)*0x9e3779b97f4a7c15ULL)>>51;
}
struct Domain {
    static constexpr uint32_t capacity=8;
    atomic<uintptr_t> key{0};
    atomic<bool> active{false},retiring{false};
    atomic<uint32_t> head{0},tail{0};
    U id=0,frame=0,quantum=0;
    array<Block,capacity> blocks;
    array<Cached,8192> cache{};
    Block* current=nullptr;
    bool inside=false,processed=false;
    bool normalize(Object& o){
        size_t h=cacheHash(o.host,o.source,o.type);
        Cached* vacant=nullptr;Cached* found=nullptr;
        for(size_t n=0;n<cache.size();++n){
            auto& c=cache[(h+n)&8191];
            if(!c.used&&!vacant)vacant=&c;
            if(!c.used)break;
            if(c.used==1&&c.host==o.host&&c.source==o.source&&c.type==o.type){found=&c;break;}
        }
        if(!found){if(!vacant)return false;found=vacant;*found={o.host,o.source,o.type,0,0,0,1,0,1};}
        auto& c=*found;
        if(o.flags&1){c.x=c.y=c.z=0;c.gain=1;c.known=6;}
        if(o.flags&2){c.gain=o.gain;c.known|=2;}
        if(o.flags&4){c.x=o.x;c.y=o.y;c.z=o.z;c.known|=4;}
        o.x=c.x;o.y=c.y;o.z=c.z;o.gain=c.gain;
        o.flags|=c.known;
        if(o.flags&8){
            // Backshift deletion keeps lookup chains intact without accumulating
            // tombstones after a long game session with many transient voices.
            size_t hole=size_t(found-cache.data()),j=(hole+1)&8191;
            for(size_t n=0;n<8191&&cache[j].used;++n,j=(j+1)&8191){
                auto home=cacheHash(cache[j].host,cache[j].source,cache[j].type);
                if(((j-home)&8191)>=((j-hole)&8191)){cache[hole]=cache[j];hole=j;}
            }
            cache[hole]=Cached{};
        }
        return true;
    }
};
class Capture {
    array<Domain,8> domains;
    atomic<U> next{1};
    SRWLOCK registry=SRWLOCK_INIT;
    Control& control;
    HANDLE work;
    struct PcmDomain {
        // Keys are Windows user-mode pointers. Claim the slot and its writer
        // in one CAS so a stale lookup cannot write under a new owner's key.
        static constexpr U busy=U(1)<<63;
        atomic<U> owner{0};
        atomic<U> lastWrite{0};
        atomic<uint32_t> head{0},tail{0};
        U frame=0,quantum=0;
        array<Block,8> blocks;
    };
    array<PcmDomain,4> pcmDomains;
    Ring* pcmConfig;
    PcmDomain* claimPcm(U key,U now){
        constexpr U busy=PcmDomain::busy;
        if(!key||(key&busy))return nullptr;
        // Bounded retries only. Prefer an existing owner, then an unused slot,
        // then the oldest drained owner outside the source conflict window.
        for(size_t attempt=0;attempt<pcmDomains.size();++attempt){
            PcmDomain* candidate=nullptr;
            U expected=0,oldest=UINT64_MAX;
            for(auto& d:pcmDomains){
                U owner=d.owner.load(memory_order_acquire);
                if((owner&~busy)==key){
                    if(owner&busy)return nullptr;
                    candidate=&d;expected=owner;break;
                }
                if(owner&busy)continue;
                U last=d.lastWrite.load(memory_order_relaxed);
                if(owner&&(now<=last||now-last<hz/2||
                           d.head.load(memory_order_relaxed)!=d.tail.load(memory_order_acquire)))continue;
                if(!candidate||last<oldest){candidate=&d;expected=owner;oldest=last;}
            }
            if(!candidate)return nullptr;
            auto& d=*candidate;
            if(!d.owner.compare_exchange_strong(expected,key|busy,memory_order_acq_rel))continue;
            if(expected!=key){
                // Recheck after ownership: the old writer may have completed
                // another callback between selection and CAS (same key).
                U last=d.lastWrite.load(memory_order_relaxed);
                if(expected&&(now<=last||now-last<hz/2||
                              d.head.load(memory_order_relaxed)!=d.tail.load(memory_order_acquire))){
                    d.owner.store(expected,memory_order_release);continue;
                }
                // The consumer owns tail. Keep both queue indices monotonic.
                d.frame=d.quantum=0;
            }
            return &d;
        }
        return nullptr;
    }
public:
    explicit Capture(Control& c,HANDLE signal=nullptr,Ring* config=nullptr):control(c),work(signal),pcmConfig(config){}
    void notify(){if(work)SetEvent(work);}
    void fail(Error e){uint32_t zero=0;if(control.error.compare_exchange_strong(zero,uint32_t(e)))notify();}
    bool failed()const{return control.error.load()!=0;}
    // Audio callback: bounded copy only, no allocation or wait for the consumer.
    void pcm(U key,unsigned frames,unsigned channels,unsigned flags,const void* input){
        if(!pcmConfig||!pcmConfig->pcmChannels||failed())return;
        U target=pcmConfig->pcmTarget.load(memory_order_acquire);
        if(target&&target!=key)return;
        if(channels!=pcmConfig->pcmChannels||channels>8||!channels||!frames||frames>2048||flags>2){
            if(target==key)fail(Error::layout);return;
        }
        const U entered=ticks();
        auto selected=claimPcm(key,entered);
        if(!selected){pcmConfig->rejected.fetch_add(1,memory_order_relaxed);return;}
        auto& d=*selected;
        struct Leave{PcmDomain& d;U key;~Leave(){d.owner.store(key,memory_order_release);}}leave{d,key};
        auto h=d.head.load(memory_order_relaxed);
        if(h-d.tail.load(memory_order_acquire)>=d.blocks.size()){fail(Error::capacity);return;}
        auto& b=d.blocks[h&7];
        b.stream=UINT32_MAX;b.frame=d.frame;b.quantum=d.quantum++;
        b.frames=frames;b.count=channels;b.qpc=b.captured=entered;
        for(unsigned ch=0;ch<channels;++ch){
            b.objects[ch]={key,ch,pcmConfig->pcmTypes[ch],2,0,0,0,0,1,1};
            auto out=b.pcm+ch*frames;
            if(flags==1&&input){
                auto in=(const uint32_t*)input;
                for(unsigned i=0;i<frames;++i)out[i]=in[i*channels+ch];
            }else memset(out,0,frames*4);
        }
        b.captured=ticks();d.frame+=frames;
        d.lastWrite.store(b.captured,memory_order_relaxed);
        d.head.fetch_add(1,memory_order_release);notify();
    }
    Domain* begin(uintptr_t key,uint32_t frames,U qpc){
        if(failed())return nullptr;
        if(key<=1||frames<1||frames>2048){fail(Error::frames);return nullptr;}
        Domain* selected=nullptr;
        AcquireSRWLockShared(&registry);
        for(auto& d:domains)if(d.key.load(memory_order_acquire)==key&&!d.retiring.load()){selected=&d;break;}
        if(selected){
            bool overlap=selected->active.exchange(true);
            ReleaseSRWLockShared(&registry);
            if(overlap){fail(Error::overlap);return nullptr;}
        }else{
            ReleaseSRWLockShared(&registry);
            AcquireSRWLockExclusive(&registry);
            // A second audio thread may have registered this encoder meanwhile.
            for(auto& d:domains)if(d.key.load()==key&&!d.retiring.load()){selected=&d;break;}
            if(!selected){
                for(auto& d:domains){
                    uintptr_t zero=0;
                    if(!d.key.compare_exchange_strong(zero,1))continue;
                    d.id=next.fetch_add(1);d.frame=d.quantum=0;d.head=0;d.tail=0;
                    d.retiring=false;
                    d.key.store(key,memory_order_release);selected=&d;break;
                }
            }
            if(!selected){ReleaseSRWLockExclusive(&registry);fail(Error::domains);return nullptr;}
            bool overlap=selected->active.exchange(true);
            ReleaseSRWLockExclusive(&registry);
            if(overlap){fail(Error::overlap);return nullptr;}
        }
        auto& d=*selected;
        auto h=d.head.load(memory_order_relaxed);
        if(h-d.tail.load(memory_order_acquire)>=Domain::capacity){d.active=false;fail(Error::capacity);return nullptr;}
        auto& b=d.blocks[h&(Domain::capacity-1)];d.current=&b;d.inside=d.processed=false;
        b.stream=d.id;b.frame=d.frame;b.quantum=d.quantum++;b.qpc=qpc;
        b.frames=frames;b.count=0;
        return &d;
    }
    bool submit(Domain& d,Object o,const void* pcm){
        auto& b=*d.current;
        if(d.inside||d.processed||b.count>=64){fail(Error::order);return false;}
        if(!o.type||(o.type&(o.type-1))||o.flags>15||!isfinite(o.call)||
            ((o.flags&2)&&!isfinite(o.gain))||((o.flags&4)&&(!isfinite(o.x)||!isfinite(o.y)||!isfinite(o.z)))){
            fail(Error::properties);return false;
        }
        if(!d.normalize(o)){fail(Error::state);return false;}
        b.objects[b.count]=o;
        auto p=b.pcm+b.count*b.frames;
        if(pcm)memcpy(p,pcm,b.frames*4);else memset(p,0,b.frames*4);
        d.inside=true;return true;
    }
    void submitted(Domain& d,int32_t hr){
        d.inside=false;
        if(hr!=0){fail(Error::submission);return;}
        ++d.current->count;
    }
    void end(Domain& d){
        if(!d.processed||d.inside)fail(Error::order);
        if(!failed()){
            d.current->captured=ticks();d.frame+=d.current->frames;
            d.head.fetch_add(1,memory_order_release);
        }
        d.current=nullptr;d.active.store(false,memory_order_release);
        notify();
    }
    void retire(uintptr_t key){
        AcquireSRWLockExclusive(&registry);
        for(auto& d:domains)if(d.key.load()==key&&!d.retiring.load()){
            if(d.active.load())fail(Error::order);
            else d.retiring.store(true,memory_order_release);
            break;
        }
        ReleaseSRWLockExclusive(&registry);
        notify();
    }
    // Only the agent worker writes the sender's SPSC queue.
    bool drain(Ring& ring,HANDLE ready){
        bool wrote=false;
        for(auto& d:pcmDomains){
            while(d.tail.load(memory_order_relaxed)!=d.head.load(memory_order_acquire)){
                auto out=ring.reserve();if(!out){if(wrote&&ready)SetEvent(ready);return wrote;}
                auto& b=d.blocks[d.tail.load(memory_order_relaxed)&7];
                memcpy(out,&b,offsetof(Block,objects));
                memcpy(out->objects,b.objects,sizeof(Object)*b.count);
                memcpy(out->pcm,b.pcm,size_t(b.frames)*b.count*4);
                ring.published[ring.head.load(memory_order_relaxed)&15]=ticks();
                ring.commit();d.tail.fetch_add(1,memory_order_release);wrote=true;
            }
        }
        for(auto& d:domains){
            if(d.key.load(memory_order_acquire)<=1)continue;
            while(d.tail.load(memory_order_relaxed)!=d.head.load(memory_order_acquire)){
                auto out=ring.reserve();if(!out){if(wrote&&ready)SetEvent(ready);return wrote;}
                auto& b=d.blocks[d.tail.load(memory_order_relaxed)&(Domain::capacity-1)];
                memcpy(out,&b,offsetof(Block,objects));
                memcpy(out->objects,b.objects,sizeof(Object)*b.count);
                memcpy(out->pcm,b.pcm,size_t(b.frames)*b.count*4);
                control.quanta.fetch_add(1,memory_order_relaxed);control.objects.fetch_add(b.count,memory_order_relaxed);control.bytes.fetch_add(U(b.frames)*b.count*4,memory_order_relaxed);
                ring.published[ring.head.load(memory_order_relaxed)&15]=ticks();
                ring.commit();d.tail.fetch_add(1,memory_order_release);
                wrote=true;
            }
            if(d.retiring.load(memory_order_acquire)&&!d.active.load()){
                auto out=ring.reserve();if(!out)break;
                out->stream=d.id;out->frames=out->count=0;out->qpc=out->captured=ticks();
                out->quantum=d.quantum;out->frame=d.frame;
                ring.published[ring.head.load(memory_order_relaxed)&15]=ticks();ring.commit();wrote=true;
                d.cache.fill(Cached{});
                AcquireSRWLockExclusive(&registry);
                d.key.store(0,memory_order_release);
                ReleaseSRWLockExclusive(&registry);
            }
        }
        if(wrote&&ready)SetEvent(ready);
        return wrote;
    }
};
}
