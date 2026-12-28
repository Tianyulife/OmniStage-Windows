#include "capture.hpp"
#include "frida-core.h"
#include <iostream>
using namespace capture;
static string utf8(const wstring& s){
    int n=WideCharToMultiByte(CP_UTF8,0,s.data(),int(s.size()),nullptr,0,nullptr,nullptr);string out(n,0);
    WideCharToMultiByte(CP_UTF8,0,s.data(),int(s.size()),out.data(),n,nullptr,nullptr);return out;
}
int wmain(int argc,wchar_t** argv){
    try{
        if(argc==4&&wstring_view(argv[1])==L"--fixture"){
            Handle ready(OpenEventW(EVENT_MODIFY_STATE,FALSE,argv[2]));Handle quit(OpenEventW(SYNCHRONIZE,FALSE,argv[3]));
            wchar_t system[MAX_PATH];GetSystemDirectoryW(system,MAX_PATH);
            auto engine=LoadLibraryExW((filesystem::path(system)/L"audioeng.dll").c_str(),nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
            require(engine&&ready&&quit,"Fixture audioeng load");SetEvent(ready);
            WaitForSingleObject(quit,30000);FreeLibrary(engine);return 0;
        }
        require(argc==2,"Pass OST-Capture.dll path");
        wstring base=L"Local\\OST.GumTest.";for(auto b:uuid())base+=wchar_t(L'a'+(b&15));
        Event stop(true),data,space;Shared shared;
        Handle ready(CreateEventW(nullptr,TRUE,FALSE,(base+L".ready").c_str()));
        Handle quit(CreateEventW(nullptr,TRUE,FALSE,(base+L".quit").c_str()));
        Handle config(CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(Control),nullptr));
        auto control=(Control*)MapViewOfFile(config,FILE_MAP_READ|FILE_MAP_WRITE,0,0,sizeof(Control));require(control,"Test control mapping");new(control)Control;
        wchar_t exe[32768];GetModuleFileNameW(nullptr,exe,32768);
        wstring command=L"\""+wstring(exe)+L"\" --fixture "+base+L".ready "+base+L".quit";
        STARTUPINFOW si{sizeof(si)};PROCESS_INFORMATION pi{};
        require(CreateProcessW(exe,command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi),"Start isolated fixture");
        CloseHandle(pi.hThread);Handle child(pi.hProcess);
        struct ChildStop {HANDLE quit,child;~ChildStop(){SetEvent(quit);WaitForSingleObject(child,5000);}}cleanup{quit,child};
        require(WaitForSingleObject(ready,10000)==WAIT_OBJECT_0,"Fixture ready");
        auto duplicate=[&](HANDLE h,DWORD access){HANDLE remote=nullptr;require(DuplicateHandle(GetCurrentProcess(),h,child,&remote,access,FALSE,0),"Test duplicate");return U(remote);};
        auto args=format("{:x},{:x},{:x},{:x},{:x},{:x}",duplicate(shared.mapping,FILE_MAP_READ|FILE_MAP_WRITE),duplicate(data,EVENT_MODIFY_STATE),
            duplicate(stop,SYNCHRONIZE),duplicate(config,FILE_MAP_READ|FILE_MAP_WRITE),duplicate(GetCurrentProcess(),SYNCHRONIZE),duplicate(space,SYNCHRONIZE));
        frida_init();auto manager=frida_device_manager_new();GError* error=nullptr;
        auto device=frida_device_manager_get_device_by_type_sync(manager,FRIDA_DEVICE_TYPE_LOCAL,0,nullptr,&error);
        require(device&&!error,"Frida local device");bool unloaded=false;
        g_signal_connect(device,"uninjected",G_CALLBACK(+[](FridaDevice*,guint,gpointer p){*(bool*)p=true;}),&unloaded);
        auto id=frida_device_inject_library_file_sync(device,pi.dwProcessId,utf8(filesystem::absolute(argv[1]).wstring()).c_str(),"ost_capture_main",args.c_str(),nullptr,&error);
        if(error)throw runtime_error(error->message);require(id!=0,"Native DLL injection");
        U deadline=ticks()+hz*15;
        while(!control->ready.load()&&!control->done.load()&&ticks()<deadline){while(g_main_context_iteration(nullptr,FALSE)){}Sleep(1);}
        bool started=control->ready.load()!=0;stop.set();
        while(!unloaded&&ticks()<deadline){while(g_main_context_iteration(nullptr,FALSE)){}Sleep(1);}
        auto code=control->error.load();bool done=control->done.load()!=0;
        require(WaitForSingleObject(child,0)==WAIT_TIMEOUT,"Fixture survived native detach");
        frida_device_manager_close_sync(manager,nullptr,nullptr);g_object_unref(device);g_object_unref(manager);frida_deinit();
        UnmapViewOfFile(control);
        require(started&&done&&unloaded&&code==0,"Native DLL startup/detach validation");
        cout<<"PASS: isolated process injection, duplicated handles, image/entry checks, native hooks ready, stop, uninjected, target survived\n";return 0;
    }catch(const exception& e){cerr<<"FAIL: "<<e.what()<<"\n";return 1;}
}
