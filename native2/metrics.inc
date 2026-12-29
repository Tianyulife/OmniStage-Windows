    WindowStats ipc,queue,dispatch,render,objectSend;
    WindowStats prepare,write,pcmSend,pcmAge,pcmAfterRead;
    atomic<U> minFrames{0},periodFrames{0},packetFrames{0};
    atomic<U> nativePcm{0},nativePcmMatches{0},nativePcmBlocks{0};
    atomic<U> expiredPcm{0},expiredObjects{0},expiredPreparing{0},driverMaxUs{0},batchCalls{0};
    void driverTime(U start){
        auto us=(now()-start)/1000;
        if(us>driverMaxUs.load(memory_order_relaxed))driverMaxUs.store(us,memory_order_relaxed);
    }
    atomic<U> pcmPeriods{0},silentPcm{0},objectPeriods{0},emptyObjects{0},pcmHigh{0},expired{0},overBudget{0},sourceExit{0},capacity{0};
    atomic<U> rejected{0},badClock{0},lastPeer{0},lastObject{0},high{0};
    void dequeue(const Ring& ring,const Block& b){
        auto t=ticks();
        lastObject=ns(t);
        auto tail=ring.tail.load(memory_order_relaxed);
        U pending=ring.head.load(memory_order_acquire)-tail;
        if(pending>high.load())high=pending;
        if(!b.frames)return;
        if(b.captured>t||b.qpc>b.captured){badClock++;return;}
        render.add(ns(b.captured)-ns(b.qpc));
        ipc.add(ns(t)-ns(b.captured));
#if defined(OST_PURE) || defined(OST_GUM)
        rejected=ring.rejected.load();
        auto commit=ring.published[tail&15];
        if(commit>=b.captured&&commit<=t){
            dispatch.add(ns(commit)-ns(b.captured));
            queue.add(ns(t)-ns(commit));
        }
#endif
    }
    static filesystem::path folder(){
        wchar_t data[32768];
        DWORD len=GetEnvironmentVariableW(L"LOCALAPPDATA",data,32768);
        require(len&&len<32768,"Local application data");
        auto dir=filesystem::path(data)/L"SpatialObjectSender"/L"Native2";
        filesystem::create_directories(dir);
        return dir;
    }
    string diagnostics() const {
        string result;
        auto append=[&](const char* name,const WindowStats& stat){
            auto [p,m]=stat.summary();
            result+=format(R"(,"{}":{{"samples":{},"p95":{},"max":{}}})",name,min<U>(stat.n.load(),4096),p,m);
        };
        append("capture_to_dequeue_ms",ipc);append("shared_queue_ms",queue);
        append("capture_dispatch_ms",dispatch);
        result+=format(R"(,"expired_pcm":{},"expired_objects":{},"expired_during_prepare":{},"driver_call_max_us":{},"batch_calls":{})",
            expiredPcm.load(),expiredObjects.load(),expiredPreparing.load(),driverMaxUs.load(),batchCalls.load());
        result+=format(R"(,"wasapi_min_frames":{},"wasapi_period_frames":{},"wasapi_packet_frames":{})",
            minFrames.load(),periodFrames.load(),packetFrames.load());
        result+=format(R"(,"pcm_capture":"{}","native_pcm_matches":{},"native_pcm_blocks":{})",
            nativePcm.load()?"audiodg":"wasapi",nativePcmMatches.load(),nativePcmBlocks.load());
        append("pcm_first_sample_to_read_ms",pcmAge);append("pcm_read_to_send_ms",pcmAfterRead);
        append("pcm_to_send_ms",pcmSend);append("render_pass_ms",render);append("object_render_to_send_ms",objectSend);
        append("encode_to_first_fragment_ms",prepare);append("fragment_send_ms",write);
        result+=format(R"(,"pcm_high_water":{},"pcm_periods":{},"silent_pcm_periods":{},"object_periods":{},"empty_object_skips":{},"expired_before_send":{},"finished_over_budget":{},"source_exits":{},"capacity_skips":{})",
            pcmHigh.load(),pcmPeriods.load(),silentPcm.load(),objectPeriods.load(),emptyObjects.load(),expired.load(),overBudget.load(),sourceExit.load(),capacity.load());
        return result+format(R"(,"ring_high_water":{},"native_rejected":{},"invalid_clock":{})",high.load(),rejected.load(),badClock.load());
    }
    void ended(string reason,string phase,string mode,U start,U end,const string& session,filesystem::path dir={}) const noexcept {
        try{
            if(dir.empty())dir=folder();
            for(char& c:reason)if(c=='"'||c=='\\'||c<32)c='_';
            SYSTEMTIME s{};GetSystemTime(&s);
            auto path=dir/L"disconnect.jsonl";
            if(filesystem::exists(path)&&filesystem::file_size(path)>4194304)
                MoveFileExW(path.c_str(),(dir/L"disconnect.previous.jsonl").c_str(),MOVEFILE_REPLACE_EXISTING);
            ofstream f(path,ios::app);
            auto age=[&](U t){return t&&t<=end?to_string((end-t)/1000000):string("null");};
            f<<format(R"({{"utc":"{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z","pid":{},"session":"{}","mode":"{}","phase":"{}","reason":"{}","duration_ms":{},"last_peer_ms_ago":{},"last_object_ms_ago":{},"periods":{},"pcm_overruns":{},"stale_or_partial":{})",
                s.wYear,s.wMonth,s.wDay,s.wHour,s.wMinute,s.wSecond,s.wMilliseconds,GetCurrentProcessId(),session,mode,phase,reason,(end-start)/1000000,age(lastPeer),age(lastObject),n.load(),miss.load(),late.load())<<diagnostics()<<"}\n";
        }catch(...){}
    }
