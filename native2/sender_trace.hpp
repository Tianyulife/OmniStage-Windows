#pragma once
// Single producer on the sender, single consumer on the UI timer.
// No formatting, allocation or file I/O on the streaming thread.
struct SenderTrace {
    struct Entry {
        SYSTEMTIME utc;
        DWORD tid;
        const char* stage;
        U elapsed,depth,oldest;
        DWORD error;
    };
    array<Entry,128> entries{};
    atomic<U> head{},tail{},lost{};
    Ring* ring=nullptr;
    string session;
    void record(const char* stage,U elapsed,DWORD error=0){
        auto i=head.load(memory_order_relaxed);
        if(i-tail.load(memory_order_acquire)>=entries.size()){++lost;return;}
        auto& e=entries[i%entries.size()];
        e={{},GetCurrentThreadId(),stage,elapsed,0,0,error};
        GetSystemTime(&e.utc);
        if(ring){
            auto t=ring->tail.load(memory_order_relaxed);
            e.depth=uint32_t(ring->head.load(memory_order_acquire)-t);
#if defined(OST_PURE) || defined(OST_GUM)
            if(e.depth){
                auto stamp=ring->published[t&15],end=ticks();
                if(stamp&&stamp<=end)e.oldest=ns(end)-ns(stamp);
            }
#endif
        }
        head.store(i+1,memory_order_release);
    }
    void checkStage(const char* stage,U elapsed){
        if(elapsed>=20000000)record(stage,elapsed);
    }
    struct Span {
        SenderTrace& log;
        const char* stage;
        U start=now();
        void next(const char* name){
            auto end=now();
            log.checkStage(stage,end-start);
            stage=name;start=end;
        }
        ~Span(){next(nullptr);}
    };
    void flush(filesystem::path dir={}) noexcept {
        try{
            auto i=tail.load(),end=head.load(memory_order_acquire);
            if(i==end)return;
            if(dir.empty())dir=Meter::folder();
            auto path=dir/L"sender-stalls.jsonl";
            if(filesystem::exists(path)&&filesystem::file_size(path)>4194304)
                MoveFileExW(path.c_str(),(dir/L"sender-stalls.previous.jsonl").c_str(),MOVEFILE_REPLACE_EXISTING);
            ofstream out(path,ios::app);
            for(;i<end;++i){
                auto e=entries[i%entries.size()];
                auto s=e.utc;
                out<<format(R"({{"utc":"{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z","pid":{},"tid":{},"session":"{}","stage":"{}","elapsed_ms":{:.3f},"queue_depth":{},"oldest_ms":{:.3f},"win32_error":{},"dropped_total":{}}})",
                    s.wYear,s.wMonth,s.wDay,s.wHour,s.wMinute,s.wSecond,s.wMilliseconds,
                    GetCurrentProcessId(),e.tid,session,e.stage,e.elapsed/1e6,e.depth,e.oldest/1e6,e.error,lost.load())<<"\n";
            }
            out.close();
            if(out)tail.store(end,memory_order_release);
        }catch(...){}
    }
};
struct SenderPriority {
    HANDLE handle=nullptr;
    explicit SenderPriority(SenderTrace& trace){
        DWORD id=0;
        handle=AvSetMmThreadCharacteristicsW(L"Pro Audio",&id);
        if(handle&&AvSetMmThreadPriority(handle,AVRT_PRIORITY_CRITICAL)){
            trace.record("mmcss_pro_audio_critical",0);return;
        }
        trace.record("mmcss_pro_audio_failed",0,GetLastError());
        if(handle)AvRevertMmThreadCharacteristics(handle);
        id=0;
        handle=AvSetMmThreadCharacteristicsW(L"Audio",&id);
        if(handle&&AvSetMmThreadPriority(handle,AVRT_PRIORITY_HIGH))
            trace.record("mmcss_audio_high",0);
        else trace.record("mmcss_audio_high_failed",0,GetLastError());
    }
    ~SenderPriority(){if(handle)AvRevertMmThreadCharacteristics(handle);}
};
