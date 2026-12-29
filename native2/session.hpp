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
#include "native_pcm.hpp"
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
    explicit Game(bool objects=true){
#ifdef OST_GUM
        require(space,"Object queue space event");
        configureNativePcm(*map.data,objects);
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
#ifdef OST_GUM
        game=make_unique<Game>(useGame);
        auto native=make_unique<NativePcmBridge>(*game->map.data,meter);
#else
        if(useGame)game=make_unique<Game>();
#endif
        Loop loop(meter,true);
        sender.open(emit);
        loop.start();
        auto msg=L"Mac   "+macText(session.link.dst);
        set(L"正在采集",msg);
        HANDLE active[]={quit,p.event,game?game->wake.h:loop.ready.h,game?game->child.h:nullptr,loop.ready.h};
        U lastInfo=0,lastGame=0;
        bool pending=false,sourceLost=false;
        phase="streaming";
        while(true){
            auto r=WaitForMultipleObjects(game?5:3,active,FALSE,pending?0:10);
            pending=false;
            if(r==WAIT_OBJECT_0)break;
            require(r!=WAIT_FAILED,"Wait");
            if(r==WAIT_OBJECT_0+1)recv();
            if(game&&WaitForSingleObject(game->child,0)==WAIT_OBJECT_0){
                meter.sourceExit++;sourceLost=true;
#ifdef OST_GUM
                native.reset();loop.useNative(false);sender.retire(1,emit);
#endif
                game.reset();active[2]=loop.ready.h;
                lastInfo=0;
            }
            meter.lastPeer=session.last;session.maintain(emit);sender.beat(emit);
#ifdef OST_GUM
            if(native&&native->target&&now()-native->lastSeen>500000000ULL){
                // A graph rebuild can replace the limiter without killing the
                // engine process. Re-probe against loopback instead of silence.
                game->map.data->pcmTarget.store(0,memory_order_release);
                native=make_unique<NativePcmBridge>(*game->map.data,meter);
                loop.useNative(false);sender.retire(1,emit);
            }
#endif
            if(loop.failed)throw runtime_error("Default audio device unavailable (48 kHz Float32)");
            // WASAPI timestamps the first sample: by the time a packet is
            // readable it is already a device period old. Interleave ready
            // producers, PCM first, instead of blocking it behind 4 object blocks.
            auto& bed=loop.ring;
            auto depth=bed.head.load(memory_order_acquire)-bed.tail.load(memory_order_relaxed);
            if(depth>meter.pcmHigh.load())meter.pcmHigh=depth;
            Ring* objects=game?game->map.data:nullptr;
            auto previousTail=objects?objects->tail.load(memory_order_relaxed):0u;
            for(int i=0;i<4;i++){
                auto pcm=bed.peek();
                if(pcm){
#ifdef OST_GUM
                    if(native){
                        native->reference(*pcm);
                        sender.audio(*pcm,emit,&bed);
                        if(native->target)loop.useNative(true);
                    }else sender.audio(*pcm,emit,&bed);
#else
                    sender.audio(*pcm,emit,&bed);
#endif
                }
                auto b=objects?objects->peek():nullptr;
                if(!b){
                    if(!pcm)break;
                    continue;
                }
#ifdef OST_GUM
                if(b->stream==UINT32_MAX){
                    if(native&&native->convert(*b)){
                        loop.useNative(true);
                        sender.audio(*b,emit,objects);
                    }else objects->release();
                    continue;
                }
#endif
                require(b->stream&&b->stream<UINT32_MAX,"Stream identifier");
                b->stream++;
                if(!b->frames&&!b->count){
                    sender.retire(b->stream,emit);
                    objects->release();
                    continue;
                }
                if(b->count)lastGame=now();
                sender.object(*b,emit,*objects);
            }
            pending=bed.peek()||(objects&&objects->peek());
#ifdef OST_GUM
            if(objects&&objects->tail.load(memory_order_relaxed)!=previousTail)SetEvent(game->space);
#endif
            if(now()-lastInfo>=500000000){
                set(sourceLost?L"对象源已退出 · 仅 PCM，请重新监听":
                    lastGame&&now()-lastGame<200000000ULL?L"空间对象 + PCM":(useGame&&game?L"PCM · 等待空间对象":L"正在发送 PCM"),
                    (meter.nativePcm?L"audiodg 原生 PCM  ·  ":L"WASAPI PCM  ·  ")+loop.status());
                lastInfo=now();
            }
        }
        loop.quit.set();
        sender.finish(emit);
    }
};
