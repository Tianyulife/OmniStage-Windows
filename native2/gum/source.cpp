#include "capture.hpp"
#include "frida-core.h"
#include "gum_targets.hpp"
#include "gum_hash.hpp"
#include <tlhelp32.h>
#include <iostream>

using namespace capture;
static string utf8(const wstring& text){
    int n=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,text.data(),int(text.size()),nullptr,0,nullptr,nullptr);
    require(n>0,"UTF-8 path");string out(n,0);
    require(WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,text.data(),int(text.size()),out.data(),n,nullptr,nullptr)==n,"UTF-8 path");return out;
}
static string digest(const filesystem::path& path){
    ifstream f(path,ios::binary);require(bool(f),"Cannot read capture image");Hash h;array<B,65536> b;
    while(f.read((char*)b.data(),b.size())||f.gcount())h.add(Bytes(b.data(),size_t(f.gcount())));
    require(f.eof(),"Capture image read");return h.finish();
}
static void privilege(){
    HANDLE raw=nullptr;require(OpenProcessToken(GetCurrentProcess(),TOKEN_ADJUST_PRIVILEGES|TOKEN_QUERY,&raw),"Process token");Handle token(raw);
    TOKEN_PRIVILEGES p{};p.PrivilegeCount=1;p.Privileges[0].Attributes=SE_PRIVILEGE_ENABLED;
    require(LookupPrivilegeValueW(nullptr,SE_DEBUG_NAME,&p.Privileges[0].Luid),"Debug privilege");
    SetLastError(0);require(AdjustTokenPrivileges(token,FALSE,&p,0,nullptr,nullptr)&&GetLastError()==0,"Run native capture as administrator");
}
static DWORD audioPid(){
    Handle snap(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0));require(snap.h!=INVALID_HANDLE_VALUE,"Process list");
    PROCESSENTRY32W entry{sizeof(entry)};DWORD pid=0;
    for(BOOL ok=Process32FirstW(snap,&entry);ok;ok=Process32NextW(snap,&entry))if(!_wcsicmp(entry.szExeFile,L"audiodg.exe")){
        require(!pid,"Multiple audiodg processes; native capture requires one active engine");pid=entry.th32ProcessID;
    }
    require(pid!=0,"No audiodg process");return pid;
}
static DWORD parentPid(){
    Handle snap(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0));require(snap.h!=INVALID_HANDLE_VALUE,"Parent process list");
    PROCESSENTRY32W entry{sizeof(entry)};
    for(BOOL ok=Process32FirstW(snap,&entry);ok;ok=Process32NextW(snap,&entry))
        if(entry.th32ProcessID==GetCurrentProcessId())return entry.th32ParentProcessID;
    throw runtime_error("Sender process unavailable");
}
static void verifyTarget(HANDLE process){
    wchar_t path[32768],system[MAX_PATH];DWORD length=32768;
    require(QueryFullProcessImageNameW(process,0,path,&length),"Cannot verify audiodg image");
    GetSystemDirectoryW(system,MAX_PATH);
    require(_wcsicmp(path,(filesystem::path(system)/L"audiodg.exe").c_str())==0,"Unexpected target image");
    USHORT machine=0,native=0;
    require(IsWow64Process2(process,&machine,&native)&&machine==IMAGE_FILE_MACHINE_UNKNOWN&&native==IMAGE_FILE_MACHINE_AMD64,"Native capture needs x64 audiodg");
}
struct RemoteHandles {
    HANDLE process;
    vector<HANDLE> values;
    bool transferred=false;
    ~RemoteHandles(){if(!transferred)for(auto value:values){HANDLE local=nullptr;
        if(DuplicateHandle(process,value,GetCurrentProcess(),&local,0,FALSE,DUPLICATE_CLOSE_SOURCE))CloseHandle(local);
    }}
    U add(HANDLE h,DWORD access){HANDLE copy=nullptr;
        require(DuplicateHandle(GetCurrentProcess(),h,process,&copy,access,FALSE,0),"Duplicate capture handle");values.push_back(copy);return U(copy);
    }
};
static void fridaError(GError*& error){
    if(!error)return;string message=error->message;g_error_free(error);error=nullptr;throw runtime_error(message);
}
int wmain(int argc,wchar_t** argv){
    ofstream log;
    try{
        wchar_t local[32768];DWORD length=GetEnvironmentVariableW(L"LOCALAPPDATA",local,32768);
        if(length&&length<32768){
            auto folder=filesystem::path(local)/L"SpatialObjectSender"/L"Native2";
            error_code ec;filesystem::create_directories(folder,ec);
            auto path=folder/L"native-gum-source.log";
            if(filesystem::exists(path,ec)&&filesystem::file_size(path,ec)>4*1024*1024)filesystem::remove(path,ec);
            log.open(path,ios::app);log<<"start qpc="<<ticks()<<"\n";log.flush();
        }
        wchar_t exe[32768],system[MAX_PATH];GetModuleFileNameW(nullptr,exe,32768);GetSystemDirectoryW(system,MAX_PATH);
        auto folder=filesystem::path(exe).parent_path();auto dll=folder/L"OST-Capture.dll";
        require(digest(filesystem::path(system)/L"audioeng.dll")==expectedImage,"Unsupported audioeng.dll; rebuild only after version verification");
        Handle dllLock(CreateFileW(dll.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr));
        require(dllLock.h!=INVALID_HANDLE_VALUE&&digest(dll)==GUM_DLL_SHA256,"Native capture DLL mismatch");
        if(argc==2&&wstring_view(argv[1])==L"--preflight"){
            cout<<"PASS: x64 native capture images verified; no injection performed\n";return 0;
        }
        require(argc==2,"Usage: OST-GumSource.exe Local\\OST.Audio.<session> | --preflight");
        wstring name=argv[1];require(name.starts_with(L"Local\\OST.Audio.")&&name.size()==48,"Invalid sender mapping");
        for(auto ch:wstring_view(name).substr(16))require((ch>=L'0'&&ch<=L'9')||(ch>=L'a'&&ch<=L'f'),"Invalid sender session");
        Handle mapping(OpenFileMappingW(FILE_MAP_READ|FILE_MAP_WRITE,FALSE,name.c_str()));
        Handle ready(OpenEventW(EVENT_MODIFY_STATE,FALSE,(name+L".data").c_str()));
        Handle stop(OpenEventW(SYNCHRONIZE|EVENT_MODIFY_STATE,FALSE,(name+L".stop").c_str()));
        Handle space(OpenEventW(SYNCHRONIZE,FALSE,(name+L".space").c_str()));
        require(mapping&&ready&&stop&&space,"Sender session unavailable");
        Handle sender(OpenProcess(SYNCHRONIZE,FALSE,parentPid()));require(sender,"Sender process unavailable");
        Handle config(CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(Control),nullptr));
        require(config,"Capture control mapping");
        auto control=(Control*)MapViewOfFile(config,FILE_MAP_READ|FILE_MAP_WRITE,0,0,sizeof(Control));require(control,"Capture control view");
        struct View{void* p;~View(){UnmapViewOfFile(p);}}view{control};new(control)Control;
        privilege();auto pid=audioPid();
        Handle target(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|PROCESS_DUP_HANDLE|SYNCHRONIZE,FALSE,pid));require(target,"Cannot access audiodg");verifyTarget(target);
        RemoteHandles remote{target};
        auto data=format("{:x},{:x},{:x},{:x},{:x},{:x}",remote.add(mapping,FILE_MAP_READ|FILE_MAP_WRITE),remote.add(ready,EVENT_MODIFY_STATE),
            remote.add(stop,SYNCHRONIZE),remote.add(config,FILE_MAP_READ|FILE_MAP_WRITE),remote.add(GetCurrentProcess(),SYNCHRONIZE),remote.add(space,SYNCHRONIZE));
        frida_init();GError* error=nullptr;bool unloaded=false;
        auto manager=frida_device_manager_new();
        struct Manager{FridaDeviceManager* p;~Manager(){frida_device_manager_close_sync(p,nullptr,nullptr);g_object_unref(p);frida_deinit();}}managerScope{manager};
        struct AgentStop{HANDLE event;~AgentStop(){SetEvent(event);}}stopOnExit{stop};
        auto device=frida_device_manager_get_device_by_type_sync(manager,FRIDA_DEVICE_TYPE_LOCAL,0,nullptr,&error);fridaError(error);require(device,"Frida local device");
        struct DeviceRef{FridaDevice* p;~DeviceRef(){g_object_unref(p);}}deviceScope{device};
        g_signal_connect(device,"uninjected",G_CALLBACK(+[](FridaDevice*,guint,gpointer p){*(bool*)p=true;}),&unloaded);
        auto id=frida_device_inject_library_file_sync(device,pid,utf8(dll.wstring()).c_str(),"ost_capture_main",data.c_str(),nullptr,&error);
        fridaError(error);require(id!=0,"Native injection failed");remote.transferred=true;
        log<<"injected pid="<<pid<<" id="<<id<<" capture_abi=2 event_driven=1\n";log.flush();
        U deadline=ticks()+hz*10;bool started=false,stopping=false;
        while(!unloaded){
            while(g_main_context_iteration(nullptr,FALSE)){}
            if(WaitForSingleObject(sender,0)!=WAIT_TIMEOUT)SetEvent(stop);
            if(WaitForSingleObject(target,0)!=WAIT_TIMEOUT)throw runtime_error("Audio engine exited");
            if(control->ready.load(memory_order_acquire)&&!started){started=true;log<<"native hooks ready\n";log.flush();}
            if(control->done.load(memory_order_acquire))stopping=true;
            if(!started&&!stopping&&ticks()>deadline)throw runtime_error("Native capture initialization timed out");
            Sleep(5);
        }
        auto result=format("Native capture: quanta={} objects={} bytes={} wakeups={} error={}\n",control->quanta.load(),control->objects.load(),control->bytes.load(),control->wakeups.load(),control->error.load());
        cout<<result;log<<result;log.flush();
        require(control->done.load()&&control->error.load()==0,"Native capture failed; see native-gum-source.log");return 0;
    }catch(const exception& e){cerr<<e.what()<<"\n";log<<"FAIL: "<<e.what()<<"\n";return 1;}
}
