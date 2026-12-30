#pragma once
#include "engine.hpp"
#include "sender_trace.hpp"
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
    explicit Game(bool objects,const Device& device){
#ifdef OST_GUM
        require(space,"Object queue space event");
        map.data->pcmChannels=unsigned(device.types.size());
        copy(device.types.begin(),device.types.end(),map.data->pcmTypes);
        map.data->captureObjects=objects;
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
inline wstring displayError(string_view reason){
    if(reason=="Mac timeout (3 s)")return L"连续 3 秒未收到 Mac 消息。请检查雷电连接和接收端，再开始监听。";
    if(reason=="Audio source exited")return L"原生采集组件已退出，音频发送已停止。请检查采集日志后重新监听。";
    if(reason=="Mac disconnected")return L"Mac 已结束会话。点击“开始监听”即可重新连接。";
    if(reason.starts_with("Native PCM requires"))return L"请将默认播放设备设为 48 kHz，最多 8 声道。";
    if(reason.starts_with("Object source")||reason=="Cannot open object source")
        return L"采集组件缺失、版本不匹配或启动失败。请使用同一版本的完整程序包。";
    if(reason.starts_with("Npcap")||reason.starts_with("Incomplete Npcap")||reason.starts_with("Thunderbolt"))
        return L"雷电网卡通信失败。请检查 Npcap 和网卡连接。"+wide(string(reason));
    if(reason=="Cannot verify endpoint mute")return L"无法确认本机播放设备已静音，请检查默认播放设备。";
    return wide(string(reason));
}
struct Controller{
    Event quit{true},confirm;
    atomic<bool> connected=false,finished=false;
    Meter meter;
    SenderTrace trace;
    mutex lock;
    wstring state=L"正在打开雷电网卡",info,clockText,failureDetail;
    thread worker;
    string phase="opening",sid;
    void set(wstring title,wstring detail=L"",wstring clock=L""){
        lock_guard l(lock);state=title;info=detail;clockText=clock;
    }
    void launch(Adapter adapter,bool game){
        worker=thread([this,adapter,game]{
            U start=now();string reason="user_stop";
            try{run(adapter,game);set(L"已停止",L"点击“开始监听”可等待 Mac 连接。");}
            catch(const exception& e){reason=e.what();set(phase=="opening"?L"无法开始监听":phase=="starting"?L"无法启动采集":
                phase=="discovery"?L"监听已中断":L"连接已结束",failureDetail.empty()?displayError(reason):failureDetail);}
            meter.ended(reason,phase,game?gameMode:"pcm",start,now(),sid);
            connected=false;finished=true;
        });
    }
    ~Controller(){quit.set();if(worker.joinable())worker.join();trace.flush();}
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
                    if(trace.ring)trace.checkStage("npcap_batch",now()-start);
                    require(sent==len,"Incomplete Npcap batch");
                    return true;
                });
            }
#endif
            auto start=now();
            bool ok=p.write(frame);meter.driverTime(start);
            if(trace.ring)trace.checkStage("npcap_write",now()-start);
            return ok;
        };
        auto recv=[&]{p.drain([&](Bytes packet){session.handle(packet,emit);});};
        phase="discovery";
        set(L"等待 Mac 连接",L"请在 Mac 接收端选择对应的雷电接口，连接后核对 MAC 地址。");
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
        trace.session=sid;
        SenderPriority task(trace);
        Sender sender(session.link,meter);
        Device device(true);
        auto description=device.name+format(L"  ·  48 kHz  ·  {} 声道",device.types.size())+samsungStatus(device.name);
#ifdef OST_PURE
        auto game=make_unique<Game>();
#else
        auto game=make_unique<Game>(useGame,device);
#endif
#ifdef OST_GUM
        NativePcmBridge native(*game->map.data,meter);
#endif
        sender.open(emit);
        set(L"正在等待音频",description);
        HANDLE active[]={quit,p.event,game->wake.h,game->child.h};
        U lastInfo=0,lastGame=0,lastPcm=0;
        bool pending=false;
        trace.ring=game->map.data;
        phase="streaming";
        while(true){
            SenderTrace::Span span{trace,"wait_events"};
            auto r=WaitForMultipleObjects(4,active,FALSE,pending?0:10);
            span.next("receive");
            pending=false;
            if(r==WAIT_OBJECT_0)break;
            require(r!=WAIT_FAILED,"Wait");
            if(r==WAIT_OBJECT_0+1)recv();
            span.next("source_check");
            if(WaitForSingleObject(game->child,0)==WAIT_OBJECT_0){
                meter.sourceExit++;throw runtime_error("Audio source exited");
            }
            span.next("heartbeat");
            meter.lastPeer=session.last;session.maintain(emit);sender.beat(emit);
            span.next("volume");
            device.volume.apply();
            span.next("queue_scan");
            Ring* objects=game->map.data;
            auto previousTail=objects->tail.load(memory_order_relaxed);
            for(int i=0;i<8;i++){
                span.next("queue_peek");
                auto b=objects->peek();
                if(!b)break;
#ifdef OST_GUM
                if(b->stream==UINT32_MAX){
                    span.next("pcm_convert");
                    if(native.convert(*b)){
                        if(native.changed){sender.retire(1,emit);native.changed=false;}
                        span.next("pcm_send");
                        sender.audio(*b,emit,objects);
                        lastPcm=now();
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
                span.next("object_send");
                sender.object(*b,emit,*objects);
            }
            span.next("signal_space");
            pending=objects->peek()!=nullptr;
#ifdef OST_GUM
            if(objects&&objects->tail.load(memory_order_relaxed)!=previousTail)SetEvent(game->space);
#endif
            if(now()-lastInfo>=500000000){
                span.next("default_device");
                auto endpoint=Device::current();
                span.next("device_layout");
                if(Device::identifier(endpoint.Get())!=device.id||Device::readLayout(endpoint.Get())!=device.types){
                    failureDetail=L"默认播放设备或声道布局已更改，请重新监听。";
                    throw runtime_error("Default output changed");
                }
                span.next("volume_refresh");
                device.volume.apply(true);
                span.next("ui_update");
                bool spatial=lastGame&&now()-lastGame<200000000ULL;
                bool pcm=lastPcm&&now()-lastPcm<500000000ULL;
                wstring clock;
#ifdef OST_GUM
                if(native.conflictUntil>ticks()){
                    pcm=false;clock=L"多个同声道音源，PCM 已暂停。请只保留目标输出设备播放。";
                }else clock=pcm?format(L"audiodg  ·  {} 帧 / 块",meter.packetFrames.load()):L"audiodg  ·  等待 PCM 数据";
#endif
                set(spatial?(pcm?L"空间对象 + PCM":L"空间对象"):pcm?
                    (useGame?L"PCM · 等待空间对象":L"正在发送 PCM"):L"已连接 · 等待音频",description,clock);
                lastInfo=now();
            }
        }
        sender.finish(emit);
    }
};
