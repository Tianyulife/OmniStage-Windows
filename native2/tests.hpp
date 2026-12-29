static void volumeTest(ostream& log){
    struct Mock {
        float value=.61f;BOOL muted=FALSE;bool refuse=false;int writes=0;
        HRESULT GetMasterVolumeLevel(float* v){*v=-6;return S_OK;}
        HRESULT GetMute(BOOL* v){*v=muted;return S_OK;}
        HRESULT SetMute(BOOL v,LPCGUID){if(!refuse)muted=v;return S_OK;}
        HRESULT GetMasterVolumeLevelScalar(float* v){*v=value;return S_OK;}
        HRESULT SetMasterVolumeLevelScalar(float v,LPCGUID){
            require(muted,"Unsafe volume change");++writes;value=v;return S_OK;
        }
    };
    struct Journal{
        wstring endpoint;
        float remember(float v){return v;}
        void clear(){}
    };
    using Lease=VolumeLease<Mock,Journal>;
    Mock a,b;b.value=.32f;
    {
        Lease lease;lease.start(&a,L"a");
        require(a.value==.61f&&a.muted&&!a.writes,"No automatic unity");
        sendVolume.percent=42;lease.apply();lease.apply();
        require(a.value==.42f&&a.writes==1&&abs(sendVolume.bedGain.load()-.501187f)<.0001f,"Slider");
        a.muted=FALSE;lease.ensureMuted();
    }
    require(a.value==.61f&&a.muted&&a.writes==2,"Restore on switch");
    try{
        Lease lease;lease.start(&b,L"b");
        require(b.value==.42f&&b.muted,"Second device");
        throw 1;
    }catch(int){}
    require(b.value==.32f&&b.muted&&b.writes==2,"Restore on disconnect");
    Mock failed;failed.refuse=true;bool caught=false;
    try{Lease lease;lease.start(&failed,L"fail");}catch(const exception&){caught=true;}
    require(caught&&!failed.writes,"Mute must be verified before gain");
    sendVolume.percent=100;Mock full;full.value=1;
    {Lease lease;lease.start(&full,L"full");}
    require(!full.writes&&full.muted,"Unity device");
    VolumeJournal journal{L"selftest-"+wide(hexstr(uuid()))};
    require(journal.remember(.61f)==.61f&&journal.remember(.42f)==.61f,"Restore after unplug");
    journal.clear();
    B data[]={1,2,3,4};
    sendVolume.percent=42;sendVolume.muted=true;
    auto name=L"Test-"+wide(hexstr(uuid()));
    require(sendVolume.save(name.c_str()),"Save preference");
    SendVolume restored;restored.load(name.c_str());
    RegDeleteKeyValueW(HKEY_CURRENT_USER,SendVolume::key,name.c_str());
    require(restored.percent==42&&restored.muted&&ranges::all_of(restored.samples(data),[](B x){return !x;}),"Mute persistence");
    restored.muted=false;require(restored.samples(data)[0]==1,"Unmute");
    restored.percent=0;require(!restored.samples(data)[0],"Zero slider");
    sendVolume.percent=-1;sendVolume.muted=false;sendVolume.bedGain=1;
    log<<"Volume: slider, persistence, silence, mute guard, switching, disconnect, unplug and unity OK\n";
}
static void recoveryTest(ostream& log){
#ifdef OST_BATCH
    {
        PacketBatch batch;
        vector<B> payload(1444*70+3,0x51),rebuilt;
        unsigned calls=0,index=0;
        frames(Link{},4,7,payload,[&](Bytes frame){
            return batch.append(frame,[&](B* p,unsigned size){
                ++calls;
                while(size){
                    require(size>=86,"Batch header");
                    uint32_t h[4];memcpy(h,p,16);
                    require(!h[0]&&!h[1]&&h[2]==h[3]&&h[2]>=70&&h[2]<=size-16,"Batch lengths");
                    auto f=p+16;
                    require(get(f+58,2)==index++&&get(f+54,4)==crc(Bytes(f+70,h[2]-70)),"Batch order/CRC");
                    rebuilt.insert(rebuilt.end(),f+70,f+h[2]);size-=16+h[2];p+=16+h[2];
                }
                return true;
            });
        });
        require(!batch.used&&calls==3&&index==71&&rebuilt==payload,"Batch boundary");
        log<<"71 fragments in 3 batches, order, CRC and payload OK\n";
    }
#endif
    Mac pc{2,3,4,5,6,7},mac{4,0,0,0,0,1};
    Session peer(pc);peer.link.dst=mac;peer.link.session=uuid();
    peer.started=true;peer.last=now()-500000000ULL;
    auto discard=[](Bytes){return true;};
    peer.maintain(discard);
    auto token=peer.pending[0];
    peer.nextPing=0;
    peer.maintain(discard);
    auto pong=[&]{
        frames(Link{mac,pc,peer.link.session},6,0,bytes("{\"echo_ns\":\""+token+"\"}"),
            [&](Bytes packet){peer.handle(packet,discard);return true;});
    };
    auto before=peer.last;pong();require(peer.last>before,"Previous ping not matched");
    peer.last=before;pong();require(peer.last==before,"Duplicate pong accepted");
    peer.last=now()-3100000000ULL;
    bool timed=false;
    try{peer.maintain(discard);}catch(const runtime_error&){timed=true;}
    require(timed,"Dead peer not detected");
    log<<"Delayed heartbeat, replay rejection and real timeout OK\n";
    auto meter=make_unique<Meter>();
    Sender sender(peer.link,*meter);
    sender.open(discard);
    Shared shared;
    auto& ring=*shared.data;
    for(unsigned i=0;i<16;i++){
        auto b=ring.reserve();require(b!=nullptr,"Reserve");
        b->stream=2;b->quantum=i;b->frame=i*480;b->frames=480;b->count=1;
        b->qpc=b->captured=ticks()-(i<15?hz/10:0);
        b->objects[0]={1,1,1,7,0,0,0,1,1,1};
        b->pcm[0]=0x80000000;
        ring.commit();
    }
    require(!ring.reserve(),"Full ring");
    for(unsigned i=0;i<15;i++)sender.audio(*ring.peek(),discard,&ring);
    require(meter->expired==15&&meter->expiredObjects==15&&ring.peek()->quantum==15,"Stale backlog");
    Hash expected;
    expected.add(Bytes((B*)ring.peek()->pcm,480*4));
    unsigned fragments=0,target=0;
    auto stall=[&](Bytes v){
        if(ring.peek())return true; // stream begin
        if(!fragments++){
            target=unsigned(get(v.data()+60,2));
            shared.data->slots[15].pcm[0]=0;
            Sleep(60);
        }
        return true;
    };
    sender.audio(*ring.peek(),stall,&ring);
    require(!ring.peek()&&fragments==target&&target>1&&meter->overBudget==1&&
            sender.wire.total.finish()==expected.finish(),"Partial record or premature reuse");
    for(unsigned i=0;i<1000;i++){
        auto b=ring.reserve();
        require(b!=nullptr,"Recovery slot");
        b->qpc=b->captured=ticks();b->quantum=i+16;b->frame=(i+16)*480;
        ring.commit();
        sender.audio(*b,discard,&ring);
    }
    require(meter->n==1001&&meter->late==15,"Recovery failed");
    log<<"16-slot backlog, 60 ms driver stall, payload hash, 1000 subsequent periods OK\n";
    // Different frame sizes, a 25 ms clock offset and no active objects must
    // never cause a PCM period to be dropped or replaced by an empty sender.
    {
        auto stats=make_unique<Meter>();
        Sender dual(peer.link,*stats);
        dual.open(discard);
        Shared beds;
        Hash want;
        for(U i=0;i<1333;i++){
            auto pcm=beds.data->reserve();
            pcm->stream=1;pcm->frames=480;pcm->count=2;
            pcm->quantum=i;pcm->frame=i*480;
            pcm->captured=ticks();pcm->qpc=pcm->captured-hz/40;
            for(unsigned c=0;c<2;c++)pcm->objects[c]={UINT64_MAX,c,2u<<c,2,0,0,0,0,1,1};
            fill_n(pcm->pcm,960,0x3c000000u+unsigned(i));
            want.add(Bytes((B*)pcm->pcm,960*4));
            beds.data->commit();
            auto blank=ring.reserve();
            blank->stream=2;blank->frames=i%2?256:480;blank->count=0;
            blank->qpc=blank->captured=ticks();
            ring.commit();
            dual.object(*blank,discard,ring);
            dual.audio(*pcm,discard,beds.data);
        }
        require(stats->pcmPeriods==1333&&stats->emptyObjects==1333&&!stats->silentPcm&&
                dual.wire.quanta==1333&&dual.wire.total.finish()==want.finish(),"Independent PCM payload");
        log<<"1333 PCM blocks intact with 1333 empty object periods, SHA256 OK\n";
    }
    auto pBed=ring.reserve();
    pBed->frames=480;pBed->count=1;pBed->stream=1;pBed->qpc=pBed->captured=ticks();
    ring.commit();
    auto obj=make_unique<Block>();
    obj->stream=2;obj->frames=480;obj->count=64;obj->qpc=obj->captured=pBed->qpc;
    pBed->frame=0;pBed->quantum=0;
    sender.audio(*pBed,discard,&ring);
    for(unsigned c=0;c<64;c++)obj->objects[c]={1,c,1,7,0,0,0,1,1,1};
    sender.audio(*obj,discard);
    require(meter->pcmPeriods==1&&sender.lanes[0].source==1&&sender.lanes[1].source==2,"Independent PCM lane");
    auto empty=ring.reserve();
    empty->stream=2;empty->frames=480;empty->count=0;empty->qpc=empty->captured=ticks();
    ring.commit();
    sender.object(*empty,discard,ring);
    require(!ring.peek()&&meter->emptyObjects==1&&meter->n==1003,"Empty object leaked");
    obj->count=1;
    for(U id=3;id<=9;++id){
        obj->stream=id;obj->qpc=obj->captured=ticks();sender.audio(*obj,discard);
    }
    require(meter->capacity==1,"Stream overflow not isolated");
    sender.retire(2,discard);
    obj->qpc=obj->captured=ticks();sender.audio(*obj,discard);
    require(meter->capacity==1&&meter->n==1010,"Lane recovery");
    log<<"64 objects plus PCM and ninth-stream recovery OK\n";
}
static void lifecycleTest(const filesystem::path& folder,ostream& log){
    ofstream file(folder/"switch.bin",ios::binary);
    auto sink=[&](Bytes data){
        uint32_t n=uint32_t(data.size());
        file.write((const char*)&n,4);file.write((const char*)data.data(),n);
        return bool(file);
    };
    auto meter=make_unique<Meter>();
    Sender sender({{2,1,2,3,4,5},{4,5,6,7,8,9},uuid()},*meter);
    sender.open(sink);
    auto block=make_unique<Block>();
    auto send=[&](U id,U q){
        Block& b=*block;
        b.stream=id;b.frames=480;b.quantum=q;b.frame=q*480;b.count=1;
        b.qpc=b.captured=ticks();
        b.objects[0]={id,1,id==1?2u:1u,7,0,-.5f,.25f,1,1,1};
        sender.audio(b,sink);
    };
    for(unsigned i=0;i<100;++i){
        send(1,0);sender.retire(1,sink);
        send(i+2,0);send(i+2,1);send(i+502,0);
        sender.retire(i+2,sink);sender.retire(i+502,sink);
    }
    sender.finish(sink);
    require(!meter->late&&meter->n==400&&file.good(),"Stream switch test");
    log<<"100 PCM/object switch cycles, 400 quanta OK\n";
    meter->ended("Mac timeout (3 s)","test","test",now()-5000000,now(),"test",folder);
}
#ifdef OST_PURE
static void testProducer(){
    ObjectPublisher pub;
    for(unsigned i=0;i<256;i++){
        auto deadline=now()+1000000000;
        Block* b=nullptr;
        while(!(b=pub.begin())){require(now()<deadline,"Publisher timeout");Sleep(1);}
        b->qpc=b->captured;b->count=1;b->stream=1;b->frames=480;b->frame=i*480;b->quantum=i;
        b->objects[0]={1,2,1,7,0,-.5f,.25f,1,.75f,1};
        for(unsigned j=0;j<480;j++)b->pcm[j]=0x3b000000+i*480+j;
        require(pub.publish(),"Publisher send");
        Sleep(1);
    }
}
static void ipcTest(const filesystem::path& dir,ostream& log){
    Game game;
    wchar_t exe[32768];GetModuleFileNameW(nullptr,exe,32768);
    wstring args=L"\""+wstring(exe)+L"\" --test-publisher";
    STARTUPINFOW si{sizeof(si)};PROCESS_INFORMATION pi{};
    require(CreateProcessW(exe,args.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi),"Test publisher");
    Handle child(pi.hProcess),threadHandle(pi.hThread);
    auto meter=make_unique<Meter>();
    auto& ring=*game.map.data;
    U deadline=now()+10000000000;
    unsigned i=0;
    while(i<256&&now()<deadline){
        WaitForSingleObject(game.wake,100);
        while(auto b=ring.peek()){
            meter->dequeue(ring,*b);
            require(b->quantum==i&&b->count==1&&b->objects[0].gain==.75f&&b->objects[0].x==-.5f,"IPC metadata");
            for(unsigned j=0;j<480;j++)require(b->pcm[j]==0x3b000000+i*480+j,"IPC PCM");
            ++i;ring.release();
        }
        if(WaitForSingleObject(child,0)==WAIT_OBJECT_0&&!ring.peek())break;
    }
    DWORD status=1;
    require(WaitForSingleObject(child,3000)==WAIT_OBJECT_0&&GetExitCodeProcess(child,&status)&&status==0&&
        i==256&&meter->ipc.n==256&&meter->queue.n==256,"IPC producer test");
    meter->ended("publisher_test","test","test",deadline-10000000000,now(),"test",dir);
    log<<"IPC 256 exact blocks OK "<<meter->diagnostics()<<"\n";
}
#endif
