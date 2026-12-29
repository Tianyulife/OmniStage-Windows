#pragma once
#include "link.hpp"
#include "audio.hpp"
#include <set>
#include <chrono>
#include <shellapi.h>
#include <cfgmgr32.h>
#pragma comment(lib,"cfgmgr32.lib")

inline wstring samsungStatus(const wstring& name) try {
    if(name.find(L"SAMSUNG")==wstring::npos)return {};
    wchar_t ids[4096]{};
    constexpr ULONG flags=CM_GETIDLIST_FILTER_ENUMERATOR|CM_GETIDLIST_FILTER_PRESENT;
    if(CM_Get_Device_ID_ListW(L"DISPLAY",ids,4096,flags)!=CR_SUCCESS)return {};
    wstring device;
    for(auto p=ids;*p;p+=wcslen(p)+1){
        if(!wstring_view(p).starts_with(L"DISPLAY\\SAM7017\\"))continue;
        if(!device.empty())return {};
        device=p;
    }
    if(device.empty())return {};
    auto path=L"SYSTEM\\CurrentControlSet\\Enum\\"+device+L"\\Device Parameters";
    array<B,256> edid{};
    DWORD size=256;
    if(RegGetValueW(HKEY_LOCAL_MACHINE,path.c_str(),L"EDID",RRF_RT_REG_BINARY,nullptr,edid.data(),&size)||size!=256)
        return L" · EDID 未知";
    Hash hash;hash.add(edid);
    if(hash.finish()!="85730487ebb471c77b6b9b267feb05affcddaff5b7843a8f4ceed395d1a7dacc")
        return L" · EDID 与预设不同";
    array<B,128> block{};
    size=128;
    if(RegGetValueW(HKEY_LOCAL_MACHINE,(path+L"\\EDID_OVERRIDE").c_str(),L"1",RRF_RT_REG_BINARY,nullptr,block.data(),&size)
       ||size!=128||!equal(block.begin(),block.end(),edid.begin()+128))return L" · 请检查 EDID 覆盖";
    return L" · EDID 匹配";
} catch(...){return {};}

inline wstring wide(string s){return wstring(s.begin(),s.end());}
inline wstring macText(Mac m){return format(L"{:02X}:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}",m[0],m[1],m[2],m[3],m[4],m[5]);}
struct WindowStats {
    array<atomic<unsigned>,4096> us{};
    atomic<U> n{0};
    void add(U diff){
        U i=n.load(memory_order_relaxed);
        us[i%4096].store(unsigned(min<U>(diff/1000,UINT_MAX)),memory_order_relaxed);
        n.store(i+1,memory_order_release);
    }
    pair<double,double> summary()const{
        size_t count=size_t(min<U>(n.load(memory_order_acquire),4096));
        if(!count)return {0,0};
        array<unsigned,4096>a;
        for(size_t i=0;i<count;i++)a[i]=us[i].load(memory_order_relaxed);
        auto k=(count-1)*95/100;
        auto peak=*max_element(a.begin(),a.begin()+count);
        nth_element(a.begin(),a.begin()+k,a.begin()+count);
        return {a[k]/1000.,peak/1000.};
    }
};
struct Meter : WindowStats {
    WindowStats input,output;
    atomic<U> miss{0},late{0},objects{0};
    #include "metrics.inc"
    void save() const {
        wchar_t data[MAX_PATH];
        DWORD len=GetEnvironmentVariableW(L"LOCALAPPDATA",data,MAX_PATH);
        if(!len||len>=MAX_PATH)return;
        auto dir=filesystem::path(data)/L"SpatialObjectSender"/L"Native2";
        error_code ec;
        filesystem::create_directories(dir,ec);
        auto tmp=dir/"native.status.tmp";
        auto path=dir/"native.status.json";
        auto [p,m]=summary();
        auto [a,b]=input.summary();
        auto [c,d]=output.summary();
        ofstream out(tmp);
        auto base=format(R"({{"pid":{},"periods":{},"object_blocks":{},"pcm_overruns":{},"stale_or_partial":{},"render_to_native_ms":{{"p95":{},"max":{}}},"native_to_send_ms":{{"p95":{},"max":{}}},"render_to_send_ms":{{"p95":{},"max":{}}}}})",
            GetCurrentProcessId(),n.load(),objects.load(),miss.load(),late.load(),a,b,c,d,p,m);
        base.pop_back();out<<base<<diagnostics()<<"}";
        out.close();if(out)MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING);
    }
};
inline string engineHash(){
    wchar_t path[MAX_PATH];GetSystemDirectoryW(path,MAX_PATH);
    ifstream file(filesystem::path(path)/L"audioeng.dll",ios::binary);
    require(bool(file),"Audio engine file");
    array<B,32768>b;Hash hash;
    while(file.read((char*)b.data(),b.size())||file.gcount())hash.add(Bytes(b.data(),size_t(file.gcount())));
    return hash.finish();
}
struct Loop {
    Event ready;
    Event command;
    atomic<bool> nativeMode{false};
    Shared memory;
    Ring& ring=*memory.data;
    Event quit{true};
    thread worker;
    mutex lock;
    wstring state;
    atomic<bool> failed=false;
    Meter& meter;
    bool mute;
    Loop(Meter& m,bool s):meter(m),mute(s){}
    void info(wstring t){lock_guard l(lock);state=t;}
    wstring status(){lock_guard l(lock);return state;}
    void useNative(bool enabled){nativeMode=enabled;command.set();}
    void start(){
        worker=thread([this]{
            try{
                Apartment apt;Task task;
                U frame=0,number=0,badSince=0;
                while(WaitForSingleObject(quit,0)!=WAIT_OBJECT_0){
                    try{
                        Device dev(mute);
                        meter.minFrames=dev.minFrames;meter.periodFrames=dev.periodFrames;
                        info(dev.name+format(L"  ·  {} 声道",dev.types.size())+samsungStatus(dev.name));
                        HANDLE handles[]={quit,dev.event,command};
                        U next=now()+1000000000;
                        for(;;){
                            auto r=WaitForMultipleObjects(3,handles,FALSE,200);
                            if(r==WAIT_OBJECT_0)return;
                            require(r!=WAIT_FAILED,"Audio event");
                            if(mute)dev.volume.apply();
                            if(nativeMode&&dev.running){dev.stopCapture();meter.nativePcm=1;}
                            if(!nativeMode&&!dev.running){meter.nativePcm=0;break;}
                            if(r==WAIT_OBJECT_0+1&&dev.running)dev.drain([&](const B*p,unsigned count,U stamp,const auto& types){
                                auto read=ticks();
                                meter.packetFrames.store(count,memory_order_relaxed);
                                if(read>=stamp)meter.pcmAge.add(ns(read)-ns(stamp));
                                auto b=ring.reserve();
                                if(b){
                                    b->qpc=stamp;b->captured=read;b->stream=1;b->frame=frame;b->quantum=number;
                                    b->frames=count;b->count=0;
                                    bed(*b,p,types);ring.commit();ready.set();
                                }else meter.miss++;
                                frame+=count;number++;
                            });
                            if(now()>=next){
                                if(Device::identifier(Device::current().Get())!=dev.id){
                                    if(nativeMode){failed=true;info(L"播放端点已更改，请重新监听");ready.set();return;}
                                    break;
                                }
                                if(mute)dev.volume.apply(true);
                                badSince=0;next=now()+1000000000;
                            }
                        }
                    }catch(const exception& e){
                        if(!badSince)badSince=now();
                        info(L"等待默认播放设备  ·  "+wide(e.what()));
                        if(now()-badSince>=15000000000ULL)throw;
                        if(WaitForSingleObject(quit,250)==WAIT_OBJECT_0)return;
                    }
                }
            }catch(const exception& e){info(wide(e.what()));failed=true;ready.set();}
        });
    }
    ~Loop(){quit.set();if(worker.joinable())worker.join();}
};
inline string localId(Mac m){
    Hash d;d.add(m);return d.finish().substr(0,32);
}
inline void verifyBlock(const Block& b){
    require(b.frames&&b.frames<=2048&&b.count<=64&&b.stream&&b.qpc&&b.captured,"Invalid audio slot");
}
struct Sender{
    Wire wire;
    Encoder encoder;

    Meter& meter;
    U nextBeat=0;
    Sender(Link link,Meter& m):wire(link),meter(m){}
    template<class F>void open(F emit){
        wire.record(1,wire.hello(localId(wire.link.src),engineHash()),{},emit);
        nextBeat=now()+1000000000;
    }
    template<class F>void beat(F emit){
        if(now()>=nextBeat){wire.record(5,wire.beat(),{},emit);nextBeat=now()+1000000000;}
    }
    #include "lanes.inc"
        auto& text=encoder.describe(b);
        auto pcm=sendVolume.samples(Bytes((const B*)b.pcm,b.frames*b.count*4));
        U first=0;
        bool sent=wire.record(2,std::move(text),pcm,[&](Bytes frame){
            if(!first){
                // Wire now owns the complete payload. Release before the first driver call.
                lease.release();first=now();
                if(first>=deadline){meter.expired++;meter.expiredPreparing++;return false;}
                meter.prepare.add(first-arrived);
            }
            return emit(frame);
        });
        if(sent){
            const U done=now();
            meter.write.add(done-first);
            if(done>=deadline)meter.overBudget++;
            meter.input.add(arrived>start?arrived-start:0);
            meter.output.add(done-arrived);
            meter.add(done>start?done-start:0);
            meter.objects+=count;
            if(source==1){
                meter.pcmPeriods++;
                if(done>=captured)meter.pcmAfterRead.add(done-captured);
                if(done>=start)meter.pcmSend.add(done-start);
                if(!count)meter.silentPcm++;
            }else meter.objectPeriods++;
            if(source!=1&&done>=start)meter.objectSend.add(done-start);
        }else meter.late++;
    }
    template<class F>void finish(F emit){
        for(size_t i=0;i<lanes.size();++i)if(lanes[i].opened)wire.record(6,streamEvent(i+1,false),{},emit);
        wire.record(3,wire.end(),{},emit);
    }
};
