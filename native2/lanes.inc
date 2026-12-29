    // Mac holds ended IDs for the entire session. Lease stable wire lanes instead.
    struct Lane{
        U source=0,nextFrame=0,nextQuantum=0,sourceFrame=0,sourceQuantum=0;
        bool opened=false;
    };
    array<Lane,8> lanes{};
    template<class F>void retire(U id,F){
        for(size_t i=0;i<lanes.size();++i)if(lanes[i].source==id){
            lanes[i].source=0;encoder.retire(i+1);return;
        }
    }
    template<class F>bool route(Block& b,F emit){
        const size_t first=b.stream==1?0:1; // Keep lane 1 available even if objects arrive first.
        size_t index=first;
        while(index<lanes.size()&&lanes[index].source!=b.stream)++index;
        bool fresh=index==lanes.size();
        if(fresh){
            index=first;
            while(index<lanes.size()&&lanes[index].source)++index;
            if(index==lanes.size()){meter.capacity++;return false;}
        }
        auto& s=lanes[index];
        auto q=b.quantum,f=b.frame;
        s.source=b.stream;b.stream=index+1;
        if(!s.opened){
            wire.record(6,streamEvent(b.stream,true),{},emit);
            s.opened=true;
        }
        // Preserve source gaps within a lease, never regress after a restart.
        if(!fresh&&f>=s.sourceFrame&&q>=s.sourceQuantum){
            s.nextFrame+=f-s.sourceFrame;
            s.nextQuantum+=q-s.sourceQuantum;
        }
        s.sourceFrame=f+b.frames;s.sourceQuantum=q+1;
        b.frame=s.nextFrame;b.quantum=s.nextQuantum++;
        s.nextFrame+=b.frames;
        return true;
    }
    template<class F>void object(Block& b,F emit,Ring& ring){
        verifyBlock(b);
        if(!b.count){
            meter.emptyObjects++;
            ring.release();
            return;
        }
        meter.dequeue(ring,b);
        audio(b,emit,&ring);
    }
    template<class F>void audio(Block& b,F emit,Ring* owner=nullptr){
        const U arrived=now();
        verifyBlock(b);
        const U source=b.stream,quantum=b.quantum,frame=b.frame;
        struct Lease{
            Block& b;U s,q,f;Ring* ring;bool held=true;
            void release(){
                if(!held)return;
                held=false;b.stream=s;b.quantum=q;b.frame=f;
                if(ring)ring->release();
            }
            ~Lease(){release();}
        } lease{b,source,quantum,frame,owner};
        const auto start=ns(b.qpc),captured=ns(b.captured);
        const auto count=b.count;
        const U deadline=min(ns(b.captured)+50000000,ns(b.qpc)+250000000);
        if(arrived>=deadline){meter.expired++;meter.late++;(source==1?meter.expiredPcm:meter.expiredObjects)++;return;}
        if(!route(b,emit))return;
