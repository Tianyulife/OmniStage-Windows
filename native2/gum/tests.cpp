// Exercises the very same callbacks used by OST-Capture.dll, in this process.
// It never opens audiodg, an audio endpoint, or a network interface.
#include "agent.cpp"
#include "../engine.hpp"
#include "../native_pcm.hpp"
#include <iostream>

struct Properties {uint32_t id,pad,type,flags;float x,y,z,gain;};
struct Host {uint32_t pad;unsigned char id[8];};
struct Input {U pad;uint32_t frames;};
struct Wrapper {void** table;};
struct Renderer {U pad;Wrapper* encoder;};
static volatile int fakeResult=0;
static Properties properties{7,0,1,7,-.25f,.75f,.5f,.5f};
static Host host{};
static array<uint32_t,480> pcm;
static bool nullPcm=false;
static bool useExtended=false;
static const void* overridePcm=nullptr;
__declspec(noinline) int object(Wrapper*,Host*,Properties*,const void*,unsigned,float){return fakeResult;}
__declspec(noinline) int process(Wrapper*,unsigned){return fakeResult;}
__declspec(noinline) void reset(Wrapper*){MemoryBarrier();}
__declspec(noinline) void extended(Wrapper*){MemoryBarrier();}
__declspec(noinline) void render(Renderer* self,unsigned,Input** input){
    if(useExtended)extended(self->encoder);
    object(self->encoder,&host,&properties,overridePcm?overridePcm:(nullPcm?nullptr:pcm.data()),(*input)->frames,.25f);
    process(self->encoder,(*input)->frames);
}
struct Hooks {
    GumInterceptor* interceptor=gum_interceptor_obtain();
    GumInvocationListener* listener;
    explicit Hooks(Agent& a):listener(gum_make_call_listener(onEnter,onLeave,&a,nullptr)){}
    void add(void* address,unsigned k){GumAttachOptions options{};options.listener_function_data=(void*)uintptr_t(k);
        require(gum_interceptor_attach(interceptor,address,listener,&options)==GUM_ATTACH_OK,"Synthetic hook attach");}
    ~Hooks(){gum_interceptor_detach(interceptor,listener);while(!gum_interceptor_flush(interceptor))Sleep(1);g_object_unref(listener);g_object_unref(interceptor);}
};
static void hookTest(){
    Control control;auto capture=make_unique<Capture>(control);Agent a{*capture,nullptr};
    a.submissions[a.submissionCount++]=uintptr_t(&object);
    Shared shared;Hooks hooks(a);
    hooks.add((void*)&render,1);hooks.add((void*)&object,2);hooks.add((void*)&extended,3);
    hooks.add((void*)&process,4);hooks.add((void*)&reset,5);
    void* table[]={nullptr,nullptr,(void*)&object};Wrapper encoder{table};Renderer renderer{0,&encoder};
    Input input{0,480};Input* connection=&input;
    U hostId=0x123456789abcdef0ULL;memcpy(host.id,&hostId,8);
    for(unsigned i=0;i<pcm.size();i++)pcm[i]=0x3b000000+i;pcm[0]=0x80000000;
    render(&renderer,1,&connection);
    require(!capture->failed(),"Native callback validation");capture->drain(*shared.data,nullptr);
    auto b=shared.data->peek();require(b&&b->count==1&&b->frames==480,"Native quantum dimensions");
    auto& o=b->objects[0];
    require(o.host==hostId&&o.source==7&&o.type==1&&o.flags==7&&o.call==.25f&&o.gain==.5f&&o.x==-.25f&&o.y==.75f&&o.z==.5f,"x64 ABI and object fields");
    require(memcmp(b->pcm,pcm.data(),sizeof(pcm))==0,"PCM exact bits including negative zero");
    auto stream=b->stream;shared.data->release();
    properties.flags=0;nullPcm=true;render(&renderer,1,&connection);capture->drain(*shared.data,nullptr);
    b=shared.data->peek();require(b&&b->quantum==1&&b->frame==480&&b->objects[0].flags==6&&b->objects[0].x==-.25f&&b->objects[0].gain==.5f,"Sticky metadata");
    require(b->objects[0].empty==1&&all_of(b->pcm,b->pcm+480,[](auto v){return v==0;}),"Null PCM zeros");shared.data->release();
    reset(&encoder);capture->drain(*shared.data,nullptr);b=shared.data->peek();
    require(b&&b->stream==stream&&b->frames==0&&b->count==0,"Ordered stream end");shared.data->release();
    properties.flags=7;nullPcm=false;render(&renderer,1,&connection);capture->drain(*shared.data,nullptr);b=shared.data->peek();
    require(b&&b->stream!=stream&&b->quantum==0&&b->frame==0,"Reset creates new stream");shared.data->release();
    fakeResult=-1;render(&renderer,1,&connection);require(control.error==uint32_t(Error::submission),"Failed HRESULT halts capture");
    capture->drain(*shared.data,nullptr);require(!shared.data->peek(),"Failed quantum not published");fakeResult=0;
    control.error=0;overridePcm=(void*)1;
    render(&renderer,1,&connection);require(control.error==uint32_t(Error::memory),"Invalid PCM read is contained");
    overridePcm=nullptr;control.error=0;useExtended=true;
    render(&renderer,1,&connection);require(control.error==uint32_t(Error::metadata),"Unsupported extended metadata fails closed");
    useExtended=false;
}
static void capacityTest(){
    Control control;auto capture=make_unique<Capture>(control);Shared shared;
    Object o{1,1,1,7,1,.1f,.2f,.3f,.4f,.5f};
    for(unsigned i=0;i<Domain::capacity;i++){
        auto d=capture->begin(42,480,ticks());require(d,"Reserve capture quantum");
        require(capture->submit(*d,o,nullptr),"Submit object");capture->submitted(*d,0);d->processed=true;capture->end(*d);
    }
    require(!capture->begin(42,480,ticks())&&control.error==uint32_t(Error::capacity),"Bounded overflow fails explicitly");
    capture->drain(*shared.data,nullptr);unsigned count=0;
    while(auto b=shared.data->peek()){require(b->quantum==count,"Queue order");shared.data->release();++count;}
    require(count==Domain::capacity,"Queued quanta retained");
}
static void concurrentTest(){
    Control control;auto capture=make_unique<Capture>(control);Shared shared;
    array<atomic<unsigned>,8> progress{};atomic<unsigned> finished=0;
    vector<thread> producers;
    for(unsigned i=0;i<8;++i)producers.emplace_back([&,i]{
        Object o{U(i),i,1,7,1,0,0,0,1,1};
        for(unsigned n=0;n<200;++n){
            while(progress[i].load()!=n)SwitchToThread();
            auto d=capture->begin(100+i,32,ticks());if(!d)break;
            if(!capture->submit(*d,o,nullptr))break;
            capture->submitted(*d,0);d->processed=true;capture->end(*d);
            // Consumer controls pacing so this verifies races independently of overflow.
            while(progress[i].load()==n)SwitchToThread();
        }
        finished.fetch_add(1);
    });
    U count=0;U deadline=ticks()+hz*15;
    while(finished<8&&ticks()<deadline&&!capture->failed()){
        capture->drain(*shared.data,nullptr);
        while(auto b=shared.data->peek()){
            unsigned i=unsigned(b->objects[0].host);require(i<8&&b->quantum==progress[i].load(),"Concurrent sequence");
            shared.data->release();progress[i].fetch_add(1);++count;
        }
        SwitchToThread();
    }
    if(finished<8||capture->failed()){
        // Avoid hanging a failed test in a producer spin loop.
        cerr<<"Concurrent capture failed error="<<control.error<<" count="<<count<<"\n";ExitProcess(1);
    }
    for(auto& t:producers)t.join();require(count==1600&&!capture->failed(),"Eight concurrent domains");
}
static void cacheTest(){
    auto domain=make_unique<Domain>();
    for(unsigned i=0;i<20000;++i){Object o{1,i,1,15,1,1,2,3,.5f,1};require(domain->normalize(o),"Ended cache slot reuse");}
}
struct PcmProperty {const void* buffer;uint32_t frames,flags,signature=0x41435053,pad=0;};
__declspec(noinline) void fakeLimiter(void*,unsigned,PcmProperty**,unsigned,PcmProperty**){MemoryBarrier();}
static void pcmHookTest(){
    Shared shared;auto& ring=*shared.data;ring.pcmChannels=2;ring.pcmTypes[0]=2;ring.pcmTypes[1]=4;
    Control control;auto capture=make_unique<Capture>(control,nullptr,&ring);Agent agent{*capture,nullptr};
    Hooks hooks(agent);hooks.add((void*)&fakeLimiter,6);
    alignas(16) array<B,128> self{},other{};
    uint32_t channels=2,bytes=4,bits=32;float rate=48000;
    for(auto p:{self.data(),other.data()}){
        memcpy(p+0x48,&channels,4);memcpy(p+0x4c,&bytes,4);memcpy(p+0x50,&bits,4);memcpy(p+0x54,&rate,4);
    }
    array<uint32_t,64> input{};for(unsigned i=0;i<64;++i)input[i]=0x3b000000+i;input[0]=0x80000000;
    PcmProperty prop{input.data(),32,1};auto connection=&prop;
    fakeLimiter(self.data(),1,&connection,0,nullptr);capture->drain(ring,nullptr);
    auto b=ring.peek();require(b&&b->stream==UINT32_MAX&&b->count==2&&b->frames==32,"Native PCM marker and dimensions");
    for(unsigned i=0;i<32;++i)require(b->pcm[i]==input[2*i]&&b->pcm[32+i]==input[2*i+1],"Native PCM exact channel bits");
    require(b->objects[0].host==U(self.data())&&b->objects[1].type==4,"Native PCM target and speaker types");ring.release();
    ring.pcmTarget=U(self.data());fakeLimiter(other.data(),1,&connection,0,nullptr);capture->drain(ring,nullptr);
    require(!ring.peek(),"Other endpoint excluded after native selection");
    prop.flags=2;fakeLimiter(self.data(),1,&connection,0,nullptr);capture->drain(ring,nullptr);b=ring.peek();
    require(b&&b->frame==32&&all_of(b->pcm,b->pcm+64,[](auto v){return v==0;}),"Silent native packet never replays old PCM");ring.release();
    require(!capture->failed(),"PCM callback contained and valid");
}
static void pcmSlotTest(){
    Shared shared;auto& ring=*shared.data;ring.pcmChannels=1;ring.pcmTypes[0]=8;
    Control control;auto capture=make_unique<Capture>(control,nullptr,&ring);
    auto push=[&](unsigned id){capture->pcm(id,1,1,1,&id);};
    auto read=[&](unsigned id,U n){
        auto b=ring.peek();
        require(b&&b->objects[0].host==id&&b->pcm[0]==id&&b->frame==n&&b->quantum==n,
                "PCM slot ownership and sequence");
        ring.release();
    };
    for(unsigned id=10;id<14;++id)push(id);
    Sleep(550);
    push(14); // Old but unread: all four must survive.
    require(!capture->failed()&&ring.rejected==1,"Busy PCM slots do not end capture");
    capture->drain(ring,nullptr);
    for(unsigned id=10;id<14;++id)read(id,0);
    push(10);capture->drain(ring,nullptr);read(10,1);
    push(14);capture->drain(ring,nullptr);read(14,0);
    push(10);capture->drain(ring,nullptr);read(10,2);
    push(15);push(16);capture->drain(ring,nullptr);
    read(15,0);read(16,0);
    push(17);require(ring.rejected==2,"Recent owners stay reserved");
    for(unsigned pass=0;pass<3;++pass){
        Sleep(550);
        array<thread,4> producers;
        auto base=20+pass*4;
        for(unsigned i=0;i<4;++i)producers[i]=thread([&,i]{push(base+i);});
        for(auto& t:producers)t.join();
        capture->drain(ring,nullptr);
        unsigned seen=0;
        while(auto b=ring.peek()){
            auto id=unsigned(b->objects[0].host);
            require(id>=base&&id<base+4,"PCM slot stale data");
            seen|=1u<<(id-base);read(id,0);
        }
        require(seen==15&&!capture->failed()&&ring.rejected==2,"Four concurrent PCM reclaims");
    }
    cout<<"PASS: PCM slot reuse, unread protection, live continuity and concurrent replacement\n";
}
static void pcmBridgeTest(){
    Shared shared;auto& ring=*shared.data;ring.pcmChannels=2;ring.pcmTypes[0]=2;ring.pcmTypes[1]=4;
    Meter meter;NativePcmBridge bridge(ring,meter);
    auto block=make_unique<Block>();auto& b=*block;sendVolume.bedGain=.5f;
    auto fill=[&](U key,unsigned n,unsigned ms){
        b.stream=UINT32_MAX;b.frames=480;b.count=2;b.frame=n*480;b.quantum=n;
        b.qpc=b.captured=hz+hz*ms/1000;
        b.objects[0]={key,0,2,2,0,0,0,0,1,1};b.objects[1]={key,1,4,2,0,0,0,0,1,1};
        memset(b.pcm,0,960*4);b.pcm[480]=0x3c000123;
    };
    fill(42,0,0);require(bridge.convert(b)&&b.stream==1&&b.qpc==hz,"Native clock");
    require(b.count==1&&b.objects[0].type==4&&b.objects[0].call==.5f&&b.pcm[0]==0x3c000123,"Sparse PCM");
    fill(42,0,0);require(!bridge.convert(b),"Duplicate rejected");
    fill(42,1,250);require(bridge.convert(b),"Time gap without disconnect");
    fill(43,0,260);require(!bridge.convert(b),"Competing domains");
    fill(42,2,270);require(!bridge.convert(b),"Conflict holds PCM");
    fill(42,3,800);b.pcm[480]=0;require(bridge.convert(b)&&!b.count,"Silent recovery");
    fill(44,0,1400);require(bridge.convert(b)&&bridge.key==44,"Graph rebuild");
    sendVolume.bedGain=1;
}
int main(){
    try{gum_init_embedded();hookTest();capacityTest();concurrentTest();cacheTest();pcmHookTest();pcmSlotTest();pcmBridgeTest();gum_deinit_embedded();
        cout<<"PASS: native Gum hooks, x64 ABI, PCM bits, metadata, lifecycle, HRESULT, overflow, 8 concurrent domains, cache reuse\n";return 0;
    }catch(const exception& e){cerr<<"FAIL: "<<e.what()<<"\n";return 1;}
}
