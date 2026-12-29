#include "capture.hpp"
#include "frida-gum.h"
#include "gum_targets.hpp"
#include <cstdio>

namespace {
using namespace capture;
thread_local Domain* current=nullptr;
struct Invocation { Domain* domain; };
struct Agent {
    Capture& capture;
    unsigned char* engine;
    array<uintptr_t,16> submissions{};
    unsigned submissionCount=0;
};
template<class T>T read(uintptr_t p){T value;memcpy(&value,(void*)p,sizeof(value));return value;}
uintptr_t arg(GumInvocationContext* ic,unsigned n){return uintptr_t(gum_invocation_context_get_nth_argument(ic,n));}
unsigned kind(GumInvocationContext* ic){return unsigned(uintptr_t(gum_invocation_context_get_listener_function_data(ic)));}
Invocation* invocation(GumInvocationContext* ic){
    return (Invocation*)gum_invocation_context_get_listener_invocation_data(ic,sizeof(Invocation));
}
void enterImpl(GumInvocationContext* ic,Agent& a){
    auto& cap=a.capture;auto state=invocation(ic);state->domain=nullptr;
    if(cap.failed())return;
    auto k=kind(ic);
    if(k==6){
        auto self=arg(ic,0);
        if(arg(ic,1)!=1||!arg(ic,2))return;
        // This exact private layout is pinned by the engine hash/entry checks.
        if(read<uint32_t>(self+0x4c)!=4||read<uint32_t>(self+0x50)!=32||read<float>(self+0x54)!=48000.f)return;
        auto prop=read<uintptr_t>(arg(ic,2));
        auto signature=read<uint32_t>(prop+16);
        if(signature!=0x41435053&&signature!=0x41435049){cap.fail(Error::layout);return;}
        cap.pcm(self,read<uint32_t>(prop+8),read<uint32_t>(self+0x48),read<uint32_t>(prop+12),(void*)read<uintptr_t>(prop));
    }else if(k==1){
        if(current){cap.fail(Error::nested);return;}
        auto encoder=read<uintptr_t>(arg(ic,0)+8);
        auto submit=read<uintptr_t>(read<uintptr_t>(encoder)+16);
        bool match=false;
        for(unsigned i=0;i<a.submissionCount;++i)if(submit==a.submissions[i])match=true;
        if(!match||arg(ic,1)!=1||!arg(ic,2)){cap.fail(Error::layout);return;}
        auto frames=read<uint32_t>(read<uintptr_t>(arg(ic,2))+8);
        current=state->domain=cap.begin(encoder,frames,ticks());
    }else if(k==2){
        auto d=current;
        if(!d){cap.fail(Error::order);return;}
        if(d->key.load()!=arg(ic,0)||uint32_t(arg(ic,4))!=d->current->frames){cap.fail(Error::order);return;}
        auto props=arg(ic,2);
        Object o{};
        o.host=read<U>(arg(ic,1)+4);o.source=read<uint32_t>(props);
        o.type=read<uint32_t>(props+8);o.flags=read<uint32_t>(props+12);
        if(o.flags&4){o.x=read<float>(props+16);o.y=read<float>(props+20);o.z=read<float>(props+24);}
        o.gain=(o.flags&2)?read<float>(props+28):1.f;
        o.call=read<float>(ic->cpu_context->rsp+0x30);o.empty=arg(ic,3)==0;
        if(cap.submit(*d,o,(void*)arg(ic,3)))state->domain=d;
    }else if(k==3){if(current)cap.fail(Error::metadata);}
    else if(k==4){
        if(!current)return;
        auto& d=*current;
        if(d.key.load()!=arg(ic,0)||arg(ic,1)!=d.current->frames||d.processed||d.inside){cap.fail(Error::order);return;}
        state->domain=&d;
    }else if(k==5)cap.retire(arg(ic,0));
}
void leaveImpl(GumInvocationContext* ic,Agent& a){
    auto d=invocation(ic)->domain;if(!d)return;
    auto k=kind(ic);auto hr=int32_t(uintptr_t(gum_invocation_context_get_return_value(ic)));
    if(k==1){a.capture.end(*d);current=nullptr;}
    else if(k==2)a.capture.submitted(*d,hr);
    else if(k==4){d->processed=true;if(hr!=0)a.capture.fail(Error::submission);}
}
// No structured exception or C++ exception may escape into the audio engine.
void onEnter(GumInvocationContext* ic,gpointer user){
    auto a=(Agent*)user;
    __try {enterImpl(ic,*a);} __except(EXCEPTION_EXECUTE_HANDLER){a->capture.fail(Error::memory);}
}
void onLeave(GumInvocationContext* ic,gpointer user){
    auto a=(Agent*)user;
    __try {leaveImpl(ic,*a);} __except(EXCEPTION_EXECUTE_HANDLER){a->capture.fail(Error::memory);}
}
string imageHash(){
    wchar_t path[MAX_PATH];require(GetSystemDirectoryW(path,MAX_PATH)!=0,"System directory");
    ifstream file(filesystem::path(path)/L"audioeng.dll",ios::binary);require(bool(file),"Audio engine image");
    Hash hash;array<B,65536> buffer;
    while(file.read((char*)buffer.data(),buffer.size())||file.gcount())hash.add(Bytes(buffer.data(),size_t(file.gcount())));
    return hash.finish();
}
}

// Frida Windows native injection ABI. Stay on this worker until hooks are drained.
extern "C" __declspec(dllexport) void ost_capture_main(const char* data,int* stayResident,void*){
    *stayResident=0;
    unsigned long long handles[6]{};
    if(sscanf_s(data,"%llx,%llx,%llx,%llx,%llx,%llx",&handles[0],&handles[1],&handles[2],&handles[3],&handles[4],&handles[5])!=6)return;
    Handle mapping((HANDLE)handles[0]),ready((HANDLE)handles[1]),stop((HANDLE)handles[2]),
        config((HANDLE)handles[3]),parent((HANDLE)handles[4]),space((HANDLE)handles[5]);
    auto ring=(Ring*)MapViewOfFile(mapping,FILE_MAP_READ|FILE_MAP_WRITE,0,0,sizeof(Ring));
    auto control=(Control*)MapViewOfFile(config,FILE_MAP_READ|FILE_MAP_WRITE,0,0,sizeof(Control));
    if(!ring||!control){if(ring)UnmapViewOfFile(ring);if(control)UnmapViewOfFile(control);return;}
    GumInterceptor* interceptor=nullptr;GumInvocationListener* listener=nullptr;
    bool initialized=false;
    unique_ptr<Capture> capture;
    unique_ptr<Agent> agent;
    Handle work(CreateEventW(nullptr,FALSE,FALSE,nullptr));
    try{
        require(work,"Capture wake event");
        require(control->magic==0x314d5547&&control->version==3,"Capture ABI");
        require(imageHash()==expectedImage,"Audio engine version");
        auto engine=(unsigned char*)GetModuleHandleW(L"audioeng.dll");require(engine,"Audio engine not loaded");
        // Confirm the loaded module is the same system image before using RVAs.
        wchar_t loaded[MAX_PATH],system[MAX_PATH];
        require(GetModuleFileNameW((HMODULE)engine,loaded,MAX_PATH)>0,"Loaded audio engine");
        GetSystemDirectoryW(system,MAX_PATH);
        require(_wcsicmp(loaded,(filesystem::path(system)/L"audioeng.dll").c_str())==0,"Unexpected audio engine path");
        for(auto& t:targets)require(memcmp(engine+t.rva,t.bytes,16)==0,"Hook entry changed");
        capture=make_unique<Capture>(*control,work,ring);agent=make_unique<Agent>(Agent{*capture,engine});
        for(auto& t:targets)if(t.kind==2){
            require(agent->submissionCount<agent->submissions.size(),"Submission target limit");
            agent->submissions[agent->submissionCount++]=uintptr_t(engine+t.rva);
        }
        gum_init_embedded();initialized=true;
        interceptor=gum_interceptor_obtain();listener=gum_make_call_listener(onEnter,onLeave,agent.get(),nullptr);
        gum_interceptor_begin_transaction(interceptor);
        bool attached=true;
        for(auto& t:targets){
            if((t.kind==6&&!ring->pcmChannels)||(t.kind!=6&&!ring->captureObjects))continue;
            GumAttachOptions options{};options.listener_function_data=(void*)uintptr_t(t.kind);
            if(gum_interceptor_attach(interceptor,engine+t.rva,listener,&options)!=GUM_ATTACH_OK){attached=false;break;}
        }
        gum_interceptor_end_transaction(interceptor);
        if(!attached)capture->fail(Error::attach);
        else control->ready.store(1,memory_order_release);
        Task task;
        HANDLE waits[]={stop,parent,work,space};
        while(!capture->failed()){
            capture->drain(*ring,ready);
            auto result=WaitForMultipleObjects(4,waits,FALSE,INFINITE);
            if(result==WAIT_OBJECT_0||result==WAIT_OBJECT_0+1)break;
            if(result==WAIT_FAILED){capture->fail(Error::memory);break;}
            control->wakeups.fetch_add(1,memory_order_relaxed);
        }
        gum_interceptor_detach(interceptor,listener);
        // In-flight callbacks still refer to agent, Capture and DLL code.
        while(!gum_interceptor_flush(interceptor))Sleep(1);
    }catch(...){uint32_t zero=0;control->error.compare_exchange_strong(zero,uint32_t(Error::image));}
    if(listener&&interceptor){gum_interceptor_detach(interceptor,listener);while(!gum_interceptor_flush(interceptor))Sleep(1);}
    if(listener)g_object_unref(listener);
    if(interceptor)g_object_unref(interceptor);
    if(initialized)gum_deinit_embedded();
    control->done.store(1,memory_order_release);
    UnmapViewOfFile(ring);UnmapViewOfFile(control);
}
