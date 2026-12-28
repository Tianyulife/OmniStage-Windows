#include "capture.hpp"
#include <iostream>
using namespace capture;
__declspec(noinline) static uint32_t referenceCrc(Bytes b){
    static const auto table=[](){array<uint32_t,256> a{};for(unsigned i=0;i<256;++i){auto x=i;for(unsigned j=0;j<8;++j)x=(x>>1)^((x&1)?0xedb88320u:0);a[i]=x;}return a;}();
    uint32_t x=~0u;for(auto v:b)x=(x>>8)^table[(x^v)&255];return ~x;
}
__declspec(noinline) static uint32_t fastCrc(Bytes b){return crc(b);}
static void crcTest(){
    require(crc(bytes("123456789"))==0xcbf43926&&crc({})==0,"IEEE CRC vectors");
    vector<B> input(4112);uint32_t random=42;
    for(auto& b:input){random=random*1664525+1013904223;b=B(random>>24);}
    for(unsigned offset=0;offset<16;++offset)for(unsigned n=0;n<=4096;++n)
        require(crc(Bytes(input.data()+offset,n))==referenceCrc(Bytes(input.data()+offset,n)),"CRC length/alignment compatibility");
    auto measure=[&](auto fn){uint32_t sum=0;auto start=ticks();
        for(unsigned i=0;i<50000;++i){input[0]=B(i);sum^=fn(Bytes(input.data(),1444));}
        auto elapsed=ns(ticks())-ns(start);cout<<"crc checksum="<<sum<<" ";return double(elapsed)/1000000;
    };
    auto old=measure(referenceCrc),optimized=measure(fastCrc);
    cout<<"CRC 50000 x 1444 bytes: reference_ms="<<old<<" optimized_ms="<<optimized<<" speedup="<<old/optimized<<"\n";
}
static void eventTest(){
    Control control;Event work,space,data,stop(true);Shared shared;
    auto capture=make_unique<Capture>(control,work);
    thread worker([&]{
        HANDLE waits[]={stop,work,space};
        while(WaitForSingleObject(stop,0)==WAIT_TIMEOUT){
            capture->drain(*shared.data,data);
            if(WaitForMultipleObjects(3,waits,FALSE,INFINITE)==WAIT_OBJECT_0)break;
        }
    });
    struct Join{Event& stop;thread& worker;~Join(){stop.set();worker.join();}}join{stop,worker};
    vector<U> dispatch;dispatch.reserve(500);Object o{1,1,1,7,1,.1f,.2f,.3f,.4f,1};
    for(unsigned n=0;n<500;++n){
        auto d=capture->begin(100,480,ticks());require(d,"Event begin");
        require(capture->submit(*d,o,nullptr),"Event submit");capture->submitted(*d,0);d->processed=true;capture->end(*d);
        require(WaitForSingleObject(data,2000)==WAIT_OBJECT_0,"No lost work wakeup");
        auto b=shared.data->peek();require(b&&b->quantum==n,"Event quantum order");
        auto commit=shared.data->published[shared.data->tail.load()&15];
        require(commit>=b->captured&&commit<=ticks(),"Publication clock");
        dispatch.push_back(ns(commit)-ns(b->captured));shared.data->release();space.set();
    }
    capture->retire(100);require(WaitForSingleObject(data,2000)==WAIT_OBJECT_0,"Retire wakes worker");
    auto b=shared.data->peek();require(b&&b->frames==0,"Event stream end");shared.data->release();space.set();
    sort(dispatch.begin(),dispatch.end());cout<<"Event capture-to-publish synthetic: samples="<<dispatch.size()<<" p95_ms="<<dispatch[474]/1000000.<<" max_ms="<<dispatch.back()/1000000.<<"\n";
}
static void backpressureTest(){
    Control control;Event work,space,data,stop(true);Shared shared;auto capture=make_unique<Capture>(control,work);
    for(unsigned n=0;n<16;++n){auto b=shared.data->reserve();b->stream=999;b->count=b->frames=0;shared.data->commit();}
    auto d=capture->begin(100,480,ticks());require(d,"Blocked ring capture");d->processed=true;capture->end(*d);
    thread worker([&]{HANDLE waits[]={stop,work,space};for(;;){capture->drain(*shared.data,data);if(WaitForMultipleObjects(3,waits,FALSE,INFINITE)==WAIT_OBJECT_0)break;}});
    struct Join{Event& stop;thread& worker;~Join(){stop.set();worker.join();}}join{stop,worker};
    shared.data->release();space.set();
    require(WaitForSingleObject(data,2000)==WAIT_OBJECT_0,"Space wakes blocked writer");
    for(unsigned n=0;n<15;++n){auto b=shared.data->peek();require(b&&b->stream==999,"Backpressure preserves queue");shared.data->release();}
    auto b=shared.data->peek();require(b&&b->stream!=999&&b->frames==480,"Pending quantum published after space");shared.data->release();
}
static void cacheTest(){
    auto d=make_unique<Domain>();vector<unsigned> ids;
    // Deliberately construct a collision chain that wraps at the table boundary.
    for(unsigned id=0;ids.size()<32;++id)if(cacheHash(1,id,1)==8191)ids.push_back(id);
    for(auto id:ids){Object o{1,id,1,7,0,float(id),2,3,.5f,1};require(d->normalize(o),"Collision insert");}
    for(unsigned n=0;n<ids.size();n+=2){Object o{1,ids[n],1,8,0,0,0,0,1,1};require(d->normalize(o),"Collision erase");}
    for(unsigned n=1;n<ids.size();n+=2){Object o{1,ids[n],1,0,0,0,0,0,1,1};require(d->normalize(o)&&o.x==float(ids[n])&&o.gain==.5f,"Backshift preserves cached state");}
    auto empty=make_unique<Domain>();for(unsigned n=0;n<20000;++n){Object o{1,n,1,15,0,0,0,0,1,1};require(empty->normalize(o),"Cache churn");}
    require(all_of(empty->cache.begin(),empty->cache.end(),[](auto& c){return !c.used;}),"No tombstones after churn");
}
int main(){try{crcTest();eventTest();backpressureTest();cacheTest();cout<<"PASS: CRC compatibility, event wakeups, queue backpressure, publication clocks, collision deletion\n";return 0;}
    catch(const exception& e){cerr<<"FAIL: "<<e.what()<<"\n";return 1;}}
