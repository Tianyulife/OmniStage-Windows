#pragma once
#include "engine.hpp"
#ifdef OST_PURE
#include "publisher.hpp"
struct Game{
    wstring base=sourceName;
    Shared map{base.c_str()};
    Handle wake{CreateEventW(nullptr,FALSE,FALSE,(base+L".data").c_str())};
    Handle stop{CreateEventW(nullptr,TRUE,FALSE,(base+L".stop").c_str())};
    Handle child{CreateEventW(nullptr,TRUE,FALSE,nullptr)};
    Game(){require(wake&&stop&&child,"Publisher events");}
    ~Game(){SetEvent(stop);}
};
constexpr auto gameMode="publisher";
#else
#ifdef OST_GUM
constexpr auto gameMode="gum";
#include "gum_source_hash.hpp"
#else
constexpr auto gameMode="compat";
#include "source_hash.hpp"
#endif
static_assert(sizeof(Block)==527408);
#ifndef OST_GUM
static_assert(sizeof(Ring)==128+16*sizeof(Block));
#endif
struct Game{
    wstring base=L"Local\\OST.Audio."+wide(hexstr(uuid()));
    Shared map{base.c_str()};
    Handle wake{CreateEventW(nullptr,FALSE,FALSE,(base+L".data").c_str())};
    Handle stop{CreateEventW(nullptr,TRUE,FALSE,(base+L".stop").c_str())};
#ifdef OST_GUM
    Handle space{CreateEventW(nullptr,FALSE,FALSE,(base+L".space").c_str())};
#endif
    Handle child;
    Game(){
#ifdef OST_GUM
        require(space,"Object queue space event");
#endif
        wchar_t exe[32768];GetModuleFileNameW(nullptr,exe,32768);
#ifdef OST_GUM
        auto source=filesystem::path(exe).parent_path()/L"OST-GumSource.exe";
#else
        auto source=filesystem::path(exe).parent_path()/L"OST-ObjectSource.exe";
#endif
        require(filesystem::is_regular_file(source)&&wake&&stop,"Object source executable missing");
        Handle image(CreateFileW(source.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr));
        require(image.h!=INVALID_HANDLE_VALUE,"Cannot open object source");
        Hash hash;array<B,65536> part;DWORD n;
        do{
            require(ReadFile(image,part.data(),DWORD(part.size()),&n,nullptr)!=FALSE,"Object source read");
            hash.add(Bytes(part.data(),n));
        }while(n);
        require(hash.finish()==SOURCE_SHA256,"Object source version mismatch");
        wstring args=L"\""+source.wstring()+L"\" "+base;
        STARTUPINFOW si{sizeof(si)};PROCESS_INFORMATION pi{};
        require(CreateProcessW(source.c_str(),args.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,
            source.parent_path().c_str(),&si,&pi),"Object source startup");
        CloseHandle(pi.hThread);child.h=pi.hProcess;
    }
    ~Game(){if(child){SetEvent(stop);WaitForSingleObject(child,6500);}}
};
#endif
struct Mixer{
    Ring& pcm;
    bool separate=false;
    U owner=0,last=0;long long skew=0;bool calibrated=false;
    explicit Mixer(Ring& bedRing):pcm(bedRing){}
    void retire(U stream){if(owner==stream){owner=0;calibrated=false;}}
    void mix(Block& b){
        separate=false;
        verifyBlock(b);
        if(owner&&b.stream!=owner&&b.qpc<=last+hz*3/100)return;
        if(owner!=b.stream){calibrated=false;owner=b.stream;}
        last=b.qpc;
        while(auto p=pcm.peek()){
            verifyBlock(*p);
            auto delta=static_cast<long long>(b.qpc)-static_cast<long long>(p->qpc);
            auto period=static_cast<long long>(hz*b.frames/48000);
            if(!calibrated){
                if(delta>period*2){pcm.release();continue;}
                if(delta<-period)return;
                skew=delta;calibrated=true;
            }
            if(delta-skew>period*3/4){pcm.release();continue;}
            if(delta-skew<-period*3/4){if(delta-skew<-period*4)calibrated=false;return;}
            if(b.frames!=p->frames){pcm.release();continue;}
            if(b.count+p->count>64){separate=true;return;}
            memcpy(b.objects+b.count,p->objects,sizeof(Object)*p->count);
            memcpy(b.pcm+b.count*b.frames,p->pcm,4*p->count*b.frames);
            b.count+=p->count;pcm.release();return;
        }
    }
};
inline bool pcmDue(const Block& oldest,U t,U depth){
    // Allow several matching periods, always less than the 50 ms send deadline.
    const U grace=clamp<U>(U(oldest.frames)*3000000000ULL/48000,12000000,30000000);
    return depth>=8 || t>=ns(oldest.captured)+grace;
}
struct Controller{
    Event quit{true},confirm;
    atomic<bool> connected=false,finished=false;
    Meter meter;
    mutex lock;
    wstring state=L"正在打开雷电网卡",info;
    thread worker;
    string phase="opening",sid;
    void set(wstring title,wstring detail=L""){
        lock_guard l(lock);state=title;info=detail;
    }
    void launch(Adapter adapter,bool game){
        worker=thread([this,adapter,game]{
            U start=now();string reason="user_stop";
            try{run(adapter,game);set(L"已停止",L"停止后保留静音");}
            catch(const exception& e){reason=e.what();set(L"连接已结束",wide(e.what()));}
            meter.ended(reason,phase,game?gameMode:"pcm",start,now(),sid);
            connected=false;finished=true;
        });
    }
    ~Controller(){quit.set();if(worker.joinable())worker.join();}
    void run(const Adapter& a,bool useGame){
        Apartment apt;Pcap p;p.start(a);
        Session session(a.mac);
        auto emit=[&](Bytes frame){
#ifdef OST_BATCH
            if(p.sendMany&&frame.size()>=70&&frame[19]==4&&get(frame.data()+60,2)>1){
                return p.batch.append(frame,[&](B* buf,unsigned len){
                    auto start=now();
                    auto sent=p.sendMany(p.tx,buf,len,0);
                    meter.driverTime(start);meter.batchCalls++;
                    require(sent==len,"Incomplete Npcap batch");
                    return true;
                });
            }
#endif
            auto start=now();
            bool ok=p.write(frame);meter.driverTime(start);return ok;
        };
        auto recv=[&]{p.drain([&](Bytes packet){session.handle(packet,emit);});};
        phase="discovery";
        set(L"等待 Mac 连接",L"仅 Thunderbolt  ·  OST-L2/1");
        HANDLE wait[]={quit,p.event,confirm};
        while(true){
            auto r=WaitForMultipleObjects(3,wait,FALSE,100);
            if(r==WAIT_OBJECT_0)return;
            require(r!=WAIT_FAILED,"Wait");
            if(r==WAIT_OBJECT_0+1)recv();
            meter.lastPeer=session.last;session.maintain(emit);
            if(session.started&&!connected.exchange(true)){phase="approval";sid=hexstr(session.link.session);set(L"等待确认发送",L"Mac   "+macText(session.link.dst));}
            if(r==WAIT_OBJECT_0+2&&session.started)break;
        }
        connected=false;
        phase="starting";
        Task task;
        Sender sender(session.link,meter);
        unique_ptr<Game> game;
        if(useGame)game=make_unique<Game>();
        Loop loop(meter,true);
        Mixer mixer(loop.ring);
        sender.open(emit);
        loop.start();
        auto msg=L"Mac   "+macText(session.link.dst);
        set(L"正在采集",msg);
        HANDLE active[]={quit,p.event,game?game->wake.h:loop.ready.h,game?game->child.h:nullptr,loop.ready.h};
        U lastInfo=0,lastGame=now(),pcmQ=0,pcmStart=0;
        bool pending=false,sourceLost=false;
        // Stream 1 is reserved for PCM-only fallback, game streams start at 2.
        bool fallback=!game;
        phase="streaming";
        while(true){
            auto r=WaitForMultipleObjects(game?5:3,active,FALSE,pending?0:10);
            pending=false;
            if(r==WAIT_OBJECT_0)break;
            require(r!=WAIT_FAILED,"Wait");
            if(r==WAIT_OBJECT_0+1)recv();
            if(game&&WaitForSingleObject(game->child,0)==WAIT_OBJECT_0){
                meter.sourceExit++;sourceLost=true;
                game.reset();fallback=true;active[2]=loop.ready.h;
                lastInfo=0;
            }
            meter.lastPeer=session.last;session.maintain(emit);sender.beat(emit);
            if(loop.failed)throw runtime_error("Default audio device unavailable (48 kHz Float32)");
            if(game){
                Ring& ring=*game->map.data;
                auto previousTail=ring.tail.load(memory_order_relaxed);
                for(int i=0;i<4;i++){
                    Block* b=ring.peek();if(!b)break;
                    require(b->stream&&b->stream<UINT32_MAX,"Stream identifier");
                    b->stream++;
                    if(!b->frames&&!b->count){mixer.retire(b->stream);sender.retire(b->stream,emit);ring.release();continue;}
                    meter.dequeue(ring,*b);
                    verifyBlock(*b);
                    if(now()>=ns(b->captured)+50000000ULL){
                        meter.expired++;meter.expiredObjects++;meter.late++;ring.release();continue;
                    }
                    if(fallback){sender.retire(1,emit);fallback=false;pcmStart=pcmQ=0;}
                    lastGame=now();mixer.mix(*b);sender.audio(*b,emit,&ring);
                    if(mixer.separate){
                        auto extra=loop.ring.peek();
                        extra->stream=1;extra->frame=pcmStart;extra->quantum=pcmQ++;
                        pcmStart+=extra->frames;
                        sender.audio(*extra,emit,&loop.ring);
                    }
                }
                pending=ring.peek()!=nullptr;
#ifdef OST_GUM
                if(ring.tail.load(memory_order_relaxed)!=previousTail)SetEvent(game->space);
#endif
            }
            auto& bed=loop.ring;
            auto depth=bed.head.load(memory_order_acquire)-bed.tail.load(memory_order_relaxed);
            if(depth>meter.pcmHigh.load())meter.pcmHigh=depth;
            if(!fallback&&!pending){
                auto oldest=bed.peek();
                if((oldest&&pcmDue(*oldest,now(),depth))||now()-lastGame>200000000ULL){
                    fallback=true;meter.fallbackCount++;
                }
            }
            if(fallback){
                for(int i=0;i<4;i++){
                    auto b=loop.ring.peek();if(!b)break;
                    b->stream=1;b->frame=pcmStart;b->quantum=pcmQ++;
                    pcmStart+=b->frames;
                    sender.audio(*b,emit,&loop.ring);
                }
                pending=pending||loop.ring.peek()!=nullptr;
            }
            if(now()-lastInfo>=500000000){
                set(sourceLost?L"对象源已退出 · 仅 PCM，请重新监听":
                    !fallback?L"空间对象 + PCM":(game?L"PCM · 等待空间对象":L"正在发送 PCM"),loop.status());
                lastInfo=now();
            }
        }
        loop.quit.set();
        sender.finish(emit);
    }
};
