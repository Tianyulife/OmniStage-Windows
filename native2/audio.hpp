#pragma once
#include "wire.hpp"
#include "volume.hpp"
struct Object {
    U host;
    uint32_t source,type,flags,empty;
    float x,y,z,gain,call;
};
static_assert(sizeof(Object)==48);
struct Block {
    U qpc,captured,stream,quantum,frame;
    uint32_t frames,count;
    Object objects[64];
    uint32_t pcm[64*2048];
};
static_assert(offsetof(Block,pcm)==3120);
struct alignas(64) Ring {
    alignas(64) atomic<uint32_t> head{0};
    alignas(64) atomic<uint32_t> tail{0};
    alignas(64) Block slots[16];
#if defined(OST_PURE) || defined(OST_GUM)
    U published[16]{};
    atomic<U> rejected{0};
#endif
#ifdef OST_GUM
    // Written before injection. Target is selected by matching this endpoint's
    // loopback during bootstrap; zero permits bounded candidate discovery.
    uint32_t pcmChannels=0,pcmTypes[8]{},captureObjects=1;
    atomic<U> pcmTarget{0};
#endif
    Block* reserve(){
        auto h=head.load(memory_order_relaxed);
        if(h-tail.load(memory_order_acquire)>=16)return nullptr;
        return &slots[h&15];
    }
    void commit(){head.fetch_add(1,memory_order_release);}
    Block* peek(){
        auto t=tail.load(memory_order_relaxed);
        return t==head.load(memory_order_acquire)?nullptr:&slots[t&15];
    }
    void release(){tail.fetch_add(1,memory_order_release);}
};
static_assert(atomic<uint32_t>::is_always_lock_free && offsetof(Ring,slots)==128);
struct Shared {
    Handle mapping;
    Ring* data=nullptr;
    explicit Shared(const wchar_t* name=nullptr):mapping(CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(Ring),name)){
        require(mapping.h && (!name||GetLastError()!=ERROR_ALREADY_EXISTS),"Shared audio ring");
        auto addr=MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(Ring));require(addr,"Map audio ring");
        data=new(addr) Ring;
    }
    ~Shared(){if(data)UnmapViewOfFile(data);}
};
struct State {
    U id=0;
    float x=0,y=0,z=0,gain=1;
    bool pos=false,volume=false;
};
using Key=tuple<U,uint32_t,uint32_t>;
struct Encoder{
    map<U,map<Key,State>> groups;
    U next=1;
    string text,events;
    Encoder(){text.reserve(65536);events.reserve(16384);}
    void retire(U stream){groups.erase(stream);}
    void event(string_view kind,U id,string_view reason){
        if(!events.empty())events+=',';
        format_to(back_inserter(events),R"({{"event":"{}","object_id":"{}","reason":"{}"}})",kind,id,reason);
    }
    string& describe(const Block& b){
        require(b.count<=64&&b.frames>0&&b.frames<=2048,"Audio dimensions");
        auto& cache=groups[b.stream];require(groups.size()<=32,"Stream limit");
        text.clear();events.clear();
        format_to(back_inserter(text),R"({{"kind":"quantum","stream_id":"{}","quantum":{},"start_frame":{},"frames":{},"qpc":"{}","capture_qpc":"{}","sample_rate":48000,"objects":[)",b.stream,b.quantum,b.frame,b.frames,b.qpc,b.captured);
        for(unsigned i=0;i<b.count;i++){
            auto& o=b.objects[i];auto f=o.flags;
            require(o.type&&!(o.type&(o.type-1))&&f<16&&isfinite(o.call)&&isfinite(o.gain)&&isfinite(o.x)&&isfinite(o.y)&&isfinite(o.z),"Object fields");
            Key key{o.host,o.source,o.type};
            auto& s=cache[key];require(cache.size()<=4096,"Object limit");
            if(!s.id||(f&1)){
                if(s.id)event("object_end",s.id,"recreated");
                s=State{next++};event("object_begin",s.id,(f&1)?"created":"observed");
                if(f&1)s.pos=s.volume=true;
            }
            if(f&2){s.gain=o.gain;s.volume=true;}
            if(f&4){s.x=o.x;s.y=o.y;s.z=o.z;s.pos=true;}
            if(i)text+=',';
            format_to(back_inserter(text),R"({{"source_host":"{}","source_id":{},"type":{},"flags":{},"xyz_update":)",o.host,o.source,o.type,f);
            if(f&4)format_to(back_inserter(text),"[{},{},{}]",o.x,o.y,o.z);else text+="null";
            text+=",\"gain_update\":";
            if(f&2)format_to(back_inserter(text),"{}",o.gain);else text+="null";
            format_to(back_inserter(text),R"(,"call_gain":{},"pcm_offset":{},"pcm_bytes":{},"pcm_null":{},"object_id":"{}","position":)",o.call,i*b.frames*4,b.frames*4,o.empty!=0,s.id);
            if(s.pos&&o.type==1)format_to(back_inserter(text),"[{},{},{}]",s.x,s.y,s.z);else text+="null";
            format_to(back_inserter(text),R"(,"position_known":{},"gain":)",s.pos||o.type!=1);
            if(s.volume)format_to(back_inserter(text),"{}",s.gain);else text+="null";
            format_to(back_inserter(text),R"(,"gain_known":{},"effective_gain":)",s.volume);
            if(s.volume)format_to(back_inserter(text),"{}",double(o.call)*s.gain);else text+="null";
            format_to(back_inserter(text),R"(,"end_after_block":{}}})",bool(f&8));
            if(f&8){event("object_end",s.id,"source_end");cache.erase(key);}
        }
        text+="],\"events\":[";text+=events;text+="]}";
        return text;
    }
};
inline string streamEvent(U stream,bool begin){
    return format(R"({{"kind":"stream","event":"{}","stream_id":"{}","reason":"{}","qpc":"{}"}})",begin?"begin":"end",stream,begin?"observed":"reset",ticks());
}
inline vector<unsigned> layout(unsigned n,unsigned mask){
    if(n==1&&(mask==4||!mask))return {8};
    if(n==2&&(mask==3||!mask))return {2,4};
    if(n==4&&mask==0x33)return {2,4,128,256};
    if(n==6&&mask==0x3f)return {2,4,8,16,128,256};
    if(n==6&&mask==0x60f)return {2,4,8,16,32,64};
    if(n==8&&mask==0x63f)return {2,4,8,16,128,256,32,64};
    throw runtime_error("Unsupported speaker mask");
}
inline void bed(Block& b,const B* input,const vector<unsigned>& types){
    if(!input)return;
    const float master=sendVolume.bedGain.load();
    for(unsigned ch=0;ch<types.size();ch++){
        if(b.count==64)break;
        auto p=b.pcm+b.count*b.frames;
        uint32_t bits=0;
        for(unsigned i=0;i<b.frames;i++){
            memcpy(p+i,input+4*(i*types.size()+ch),4);bits|=p[i];
        }
        if(!bits)continue;
        b.objects[b.count++]={UINT64_MAX,ch,types[ch],2,0,0,0,0,1,master};
    }
}
struct Device {
    ComPtr<IMMDevice> dev;
    ComPtr<IAudioClient> audio;
    ComPtr<IAudioCaptureClient> capture;
    ComPtr<IAudioEndpointVolume> vol;
    VolumeLease<> volume;
    Event event;
    wstring id,name;
    vector<unsigned> types;
    UINT32 minFrames=0,periodFrames=0;
    bool running=false;
    static ComPtr<IMMDevice> current(){
        ComPtr<IMMDeviceEnumerator> e;
        check(CoCreateInstance(__uuidof(MMDeviceEnumerator),nullptr,CLSCTX_ALL,IID_PPV_ARGS(&e)));
        ComPtr<IMMDevice> d;check(e->GetDefaultAudioEndpoint(eRender,eMultimedia,&d));return d;
    }
    static wstring identifier(IMMDevice* dev){
        LPWSTR p=nullptr;check(dev->GetId(&p));wstring s(p);CoTaskMemFree(p);return s;
    }
    static wstring levelText(int* percent=nullptr){
        auto dev=current();
        ComPtr<IAudioEndpointVolume> v;
        check(dev->Activate(__uuidof(IAudioEndpointVolume),CLSCTX_ALL,nullptr,(void**)v.GetAddressOf()));
        float level=0,db=0;BOOL muted=FALSE;
        check(v->GetMasterVolumeLevelScalar(&level));check(v->GetMasterVolumeLevel(&db));check(v->GetMute(&muted));
        if(percent)*percent=int(lround(level*100));
        return format(L"Windows 主音量  {:.0f}%   ·   {:.1f} dB   ·   {}",level*100,db,muted?L"已静音":L"未静音");
    }
    explicit Device(bool silence){
        dev=current();id=identifier(dev.Get());
        ComPtr<IPropertyStore> ps;
        if(SUCCEEDED(dev->OpenPropertyStore(STGM_READ,&ps))){
            PROPVARIANT v{};if(SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName,&v))&&v.vt==VT_LPWSTR)name=v.pwszVal;
            PropVariantClear(&v);
        }
        check(dev->Activate(__uuidof(IAudioClient),CLSCTX_ALL,nullptr,(void**)audio.GetAddressOf()));
        WAVEFORMATEX* fmt=nullptr;check(audio->GetMixFormat(&fmt));
        unique_ptr<WAVEFORMATEX,decltype(&CoTaskMemFree)> guard(fmt,CoTaskMemFree);
        unsigned mask=0;bool floating=fmt->wFormatTag==WAVE_FORMAT_IEEE_FLOAT;
        if(fmt->wFormatTag==WAVE_FORMAT_EXTENSIBLE&&fmt->cbSize>=22){
            auto f=(WAVEFORMATEXTENSIBLE*)fmt;mask=f->dwChannelMask;
            floating=f->SubFormat==KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
        }
        require(floating&&fmt->wBitsPerSample==32&&fmt->nSamplesPerSec==48000&&fmt->nBlockAlign==fmt->nChannels*4,"Requires 48 kHz Float32");
        types=layout(fmt->nChannels,mask);
        constexpr DWORD flags=AUDCLNT_STREAMFLAGS_LOOPBACK|AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        // Request a supported ~5 ms shared period. Do not force a format or
        // period lock on other clients. Some HDMI drivers only allow 480 frames.
        ComPtr<IAudioClient3> client;
        UINT32 normal=0,step=0,maximum=0;
        bool initialized=false;
        if(SUCCEEDED(audio.As(&client)) &&
           SUCCEEDED(client->GetSharedModeEnginePeriod(fmt,&normal,&step,&minFrames,&maximum)) && step){
            UINT32 requested=max(minFrames,((240u+step-1)/step)*step);
            if(requested<normal && requested<=maximum){
                initialized=SUCCEEDED(client->InitializeSharedAudioStream(flags,requested,fmt,nullptr));
                if(!initialized){
                    client.Reset();audio.Reset();
                    check(dev->Activate(__uuidof(IAudioClient),CLSCTX_ALL,nullptr,(void**)audio.GetAddressOf()));
                }
            }
        }
        if(!initialized)check(audio->Initialize(AUDCLNT_SHAREMODE_SHARED,flags,1000000,0,fmt,nullptr));
        if(client || SUCCEEDED(audio.As(&client))){
            WAVEFORMATEX* currentFmt=nullptr;
            client->GetCurrentSharedModeEnginePeriod(&currentFmt,&periodFrames);
            CoTaskMemFree(currentFmt);
        }
        check(audio->SetEventHandle(event));
        check(audio->GetService(IID_PPV_ARGS(&capture)));
        if(silence){
            check(dev->Activate(__uuidof(IAudioEndpointVolume),CLSCTX_ALL,nullptr,(void**)vol.GetAddressOf()));
            volume.start(vol.Get(),id);
        }
        check(audio->Start());running=true;
    }
    ~Device(){if(running)audio->Stop();}
    void stopCapture(){
        if(running){check(audio->Stop());running=false;}
        capture.Reset();audio.Reset();
    }
    template<class F>void drain(F submit){
        for(int batch=0;batch<24;batch++){
            UINT32 n=0; // GetBuffer reports AUDCLNT_S_BUFFER_EMPTY without a separate query.
            BYTE* p=nullptr;DWORD flags;UINT64 q;
            HRESULT hr=capture->GetBuffer(&p,&n,&flags,nullptr,&q);
            if(hr==AUDCLNT_S_BUFFER_EMPTY)return;check(hr);
            U start=(q&&!(flags&AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR))?q/10000000*hz+(q%10000000)*hz/10000000:ticks();
            for(UINT32 i=0;i<n;i+=2048){
                submit((flags&AUDCLNT_BUFFERFLAGS_SILENT)||!p?nullptr:p+4*i*types.size(),min(2048u,n-i),start+U(i)*hz/48000,types);
            }
            check(capture->ReleaseBuffer(n));
        }
    }
};
