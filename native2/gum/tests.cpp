// Exercises the very same callbacks used by OST-Capture.dll, in this process.
// It never opens audiodg, an audio endpoint, or a network interface.
#include "agent.cpp"
#include <iostream>

struct Properties {uint32_t id,pad,type,flags;float x,y,z,gain;};
struct Host {uint32_t pad;unsigned char id[8];};
struct Input {U pad;uint32_t frames;};
struct Wrapper {void** table;};
struct Renderer {U pad;Wrapper* encoder;};
static volatile int fakeResult=0;
static Properties properties{7,0,1,7,-.25f,.75f,.5f,.5f};
static Host host{};
static array<uint32_t,480> pcm;
static bool nullPcm=false;
static bool useExtended=false;
static const void* overridePcm=nullptr;
__declspec(noinline) int object(Wrapper*,Host*,Properties*,const void*,unsigned,float){return fakeResult;}
__declspec(noinline) int process(Wrapper*,unsigned){return fakeResult;}
__declspec(noinline) void reset(Wrapper*){MemoryBarrier();}
__declspec(noinline) void extended(Wrapper*){MemoryBarrier();}
__declspec(noinline) void render(Renderer* self,unsigned,Input** input){
    if(useExtended)extended(self->encoder);
    object(self->encoder,&host,&properties,overridePcm?overridePcm:(nullPcm?nullptr:pcm.data()),(*input)->frames,.25f);
    process(self->encoder,(*input)->frames);
}
struct Hooks {
    GumInterceptor* interceptor=gum_interceptor_obtain();
    GumInvocationListener* listener;
    explicit Hooks(Agent& a):listener(gum_make_call_listener(onEnter,onLeave,&a,nullptr)){}
    void add(void* address,unsigned k){GumAttachOptions options{};options.listener_function_data=(void*)uintptr_t(k);
        require(gum_interceptor_attach(interceptor,address,listener,&options)==GUM_ATTACH_OK,"Synthetic hook attach");}
    ~Hooks(){gum_interceptor_detach(interceptor,listener);while(!gum_interceptor_flush(interceptor))Sleep(1);g_object_unref(listener);g_object_unref(interceptor);}
};
static void hookTest(){
    Control control;auto capture=make_unique<Capture>(control);Agent a{*capture,nullptr};
    a.submissions[a.submissionCount++]=uintptr_t(&object);
    Shared shared;Hooks hooks(a);
    hooks.add((void*)&render,1);hooks.add((void*)&object,2);hooks.add((void*)&extended,3);
    hooks.add((void*)&process,4);hooks.add((void*)&reset,5);
    void* table[]={nullptr,nullptr,(void*)&object};Wrapper encoder{table};Renderer renderer{0,&encoder};
    Input input{0,480};Input* connection=&input;
    U hostId=0x123456789abcdef0ULL;memcpy(host.id,&hostId,8);
    for(unsigned i=0;i<pcm.size();i++)pcm[i]=0x3b000000+i;pcm[0]=0x80000000;
    render(&renderer,1,&connection);
    require(!capture->failed(),"Native callback validation");capture->drain(*shared.data,nullptr);
    auto b=shared.data->peek();require(b&&b->count==1&&b->frames==480,"Native quantum dimensions");
    auto& o=b->objects[0];
    require(o.host==hostId&&o.source==7&&o.type==1&&o.flags==7&&o.call==.25f&&o.gain==.5f&&o.x==-.25f&&o.y==.75f&&o.z==.5f,"x64 ABI and object fields");
    require(memcmp(b->pcm,pcm.data(),sizeof(pcm))==0,"PCM exact bits including negative zero");
    auto stream=b->stream;shared.data->release();
    properties.flags=0;nullPcm=true;render(&renderer,1,&connection);capture->drain(*shared.data,nullptr);
    b=shared.data->peek();require(b&&b->quantum==1&&b->frame==480&&b->objects[0].flags==6&&b->objects[0].x==-.25f&&b->objects[0].gain==.5f,"Sticky metadata");
    require(b->objects[0].empty==1&&all_of(b->pcm,b->pcm+480,[](auto v){return v==0;}),"Null PCM zeros");shared.data->release();
    reset(&encoder);capture->drain(*shared.data,nullptr);b=shared.data->peek();
    require(b&&b->stream==stream&&b->frames==0&&b->count==0,"Ordered stream end");shared.data->release();
    properties.flags=7;nullPcm=false;render(&renderer,1,&connection);capture->drain(*shared.data,nullptr);b=shared.data->peek();
    require(b&&b->stream!=stream&&b->quantum==0&&b->frame==0,"Reset creates new stream");shared.data->release();
    fakeResult=-1;render(&renderer,1,&connection);require(control.error==uint32_t(Error::submission),"Failed HRESULT halts capture");
    capture->drain(*shared.data,nullptr);require(!shared.data->peek(),"Failed quantum not published");fakeResult=0;
    control.error=0;overridePcm=(void*)1;
    render(&renderer,1,&connection);require(control.error==uint32_t(Error::memory),"Invalid PCM read is contained");
    overridePcm=nullptr;control.error=0;useExtended=true;
    render(&renderer,1,&connection);require(control.error==uint32_t(Error::metadata),"Unsupported extended metadata fails closed");
    useExtended=false;
}
static void capacityTest(){
    Control control;auto capture=make_unique<Capture>(control);Shared shared;
    Object o{1,1,1,7,1,.1f,.2f,.3f,.4f,.5f};
    for(unsigned i=0;i<Domain::capacity;i++){
        auto d=capture->begin(42,480,ticks());require(d,"Reserve capture quantum");
        require(capture->submit(*d,o,nullptr),"Submit object");capture->submitted(*d,0);d->processed=true;capture->end(*d);
    }
    require(!capture->begin(42,480,ticks())&&control.error==uint32_t(Error::capacity),"Bounded overflow fails explicitly");
    capture->drain(*shared.data,nullptr);unsigned count=0;
    while(auto b=shared.data->peek()){require(b->quantum==count,"Queue order");shared.data->release();++count;}
    require(count==Domain::capacity,"Queued quanta retained");
}
static void concurrentTest(){
    Control control;auto capture=make_unique<Capture>(control);Shared shared;
    array<atomic<unsigned>,8> progress{};atomic<unsigned> finished=0;
    vector<thread> producers;
    for(unsigned i=0;i<8;++i)producers.emplace_back([&,i]{
        Object o{U(i),i,1,7,1,0,0,0,1,1};
        for(unsigned n=0;n<200;++n){
            while(progress[i].load()!=n)SwitchToThread();
            auto d=capture->begin(100+i,32,ticks());if(!d)break;
            if(!capture->submit(*d,o,nullptr))break;
            capture->submitted(*d,0);d->processed=true;capture->end(*d);
            // Consumer controls pacing so this verifies races independently of overflow.
            while(progress[i].load()==n)SwitchToThread();
        }
        finished.fetch_add(1);
    });
    U count=0;U deadline=ticks()+hz*15;
    while(finished<8&&ticks()<deadline&&!capture->failed()){
        capture->drain(*shared.data,nullptr);
        while(auto b=shared.data->peek()){
            unsigned i=unsigned(b->objects[0].host);require(i<8&&b->quantum==progress[i].load(),"Concurrent sequence");
            shared.data->release();progress[i].fetch_add(1);++count;
        }
        SwitchToThread();
    }
    if(finished<8||capture->failed()){
        // Avoid hanging a failed test in a producer spin loop.
        cerr<<"Concurrent capture failed error="<<control.error<<" count="<<count<<"\n";ExitProcess(1);
    }
    for(auto& t:producers)t.join();require(count==1600&&!capture->failed(),"Eight concurrent domains");
}
static void cacheTest(){
    auto domain=make_unique<Domain>();
    for(unsigned i=0;i<20000;++i){Object o{1,i,1,15,1,1,2,3,.5f,1};require(domain->normalize(o),"Ended cache slot reuse");}
}
int main(){
    try{gum_init_embedded();hookTest();capacityTest();concurrentTest();cacheTest();gum_deinit_embedded();
        cout<<"PASS: native Gum hooks, x64 ABI, PCM bits, metadata, lifecycle, HRESULT, overflow, 8 concurrent domains, cache reuse\n";return 0;
    }catch(const exception& e){cerr<<"FAIL: "<<e.what()<<"\n";return 1;}
}
