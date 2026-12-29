#include "session.hpp"
#include <iostream>
#include "tests.hpp"
#pragma comment(linker,"/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='amd64' publicKeyToken='6595b64144ccf1df' language='*'\"")

static string utf8(const wstring& text){
    int size=WideCharToMultiByte(CP_UTF8,0,text.c_str(),int(text.size()),nullptr,0,nullptr,nullptr);
    string s(size,0);
    if(size)WideCharToMultiByte(CP_UTF8,0,text.c_str(),int(text.size()),s.data(),size,nullptr,nullptr);
    return s;
}
static void selftest(filesystem::path folder,bool listen){
    Apartment apt;
    filesystem::create_directories(folder);
    ofstream log(folder/"native-test.txt");
    try{
        auto list=adapters();
        log<<"x64 "<<8*sizeof(void*)<<" adapters "<<list.size()<<"\n";
        for(auto& a:list)log<<a.path<<" "<<utf8(a.name)<<"\n";
        if(listen){
            require(!list.empty(),"No active Thunderbolt adapter");
            Pcap nic;nic.start(list[0]);log<<"Npcap ready\n";
        }
        Mac pc{2,3,4,5,6,7},mac{4,0,0,0,0,1};
        Session session(pc);
        Link remote{mac,pc,{}};
        auto send=[&](Bytes){return true;};
        auto control=[&](int kind,string data){frames(remote,kind,0,bytes(data),[&](Bytes b){session.handle(b,send);return true;});};
        string nonce=hexstr(uuid());
        control(1,R"({"nonce":"700d8b1071fc4f0e8f41f290d5e2c300","protocol":"OST-L2\/1","transport":"thunderbolt"})");
        require(session.nonce=="700d8b1071fc4f0e8f41f290d5e2c300","Mac JSON discovery");
        log<<"Mac escaped slash discovery OK\n";
        control(1,"{\"protocol\":\"OST-L2/1\",\"transport\":\"thunderbolt\",\"nonce\":\""+nonce+"\"}");
        remote.session=session.link.session;
        control(3,"{\"nonce\":\""+nonce+"\"}");require(session.started,"Discovery");
        ofstream out(folder/"native-wire.bin",ios::binary);
        auto emit=[&](Bytes b){uint32_t n=uint32_t(b.size());out.write((char*)&n,4);out.write((const char*)b.data(),n);return bool(out);};
        Meter meter;Sender sender(session.link,meter);sender.open(emit);
        Shared input;
        auto object=make_unique<Block>();
        auto& b=*object;b.stream=2;b.frames=480;
        auto types=layout(8,0x63f);
        array<uint32_t,480*8> samples;
        for(unsigned i=0;i<samples.size();i++)samples[i]=0x3c000000+i;
        for(unsigned j=0;j<3;j++){
            auto p=input.data->reserve();require(p!=nullptr,"Ring");
            p->count=0;p->frames=480;p->stream=1;p->frame=j*480;p->quantum=j;p->qpc=ticks();p->captured=ticks();
            bed(*p,(B*)samples.data(),types);input.data->commit();
            b.qpc=ticks();b.captured=ticks();b.frame=480*j;b.quantum=j;b.count=1;
            b.objects[0]={10,3,1,j==0?7u:(j==2?8u:0u),0,-0.25f,0.75f,0.5f,0.5f,0.25f};
            for(unsigned i=0;i<480;i++)b.pcm[i]=i?0x3b000000+i:0x80000000;
            require(p->count==8&&b.count==1,"Independent streams");
            sender.audio(*p,emit,input.data);
            sender.audio(b,emit);
        }
        sender.finish(emit);require(sender.wire.quanta==6,"Synthetic late drop");
        log<<"Synthetic OST-L2 frames OK\n";out.close();
        {
            WindowStats handoff;
            Loop loop(meter,false);loop.start();U start=now(),buffers=0;
            while(now()-start<1600000000){
                WaitForSingleObject(loop.ready,20);
                while(auto p=loop.ring.peek()){
                    handoff.add(now()-ns(p->captured));
                    verifyBlock(*p);buffers++;loop.ring.release();
                }
                if(loop.failed)break;
            }
            log<<"WASAPI read to consumer p95 ms="<<handoff.summary().first<<"\n";
            auto info=loop.status();
            log<<"WASAPI min="<<meter.minFrames<<" period="<<meter.periodFrames<<" packet="<<meter.packetFrames
               <<" first sample to read p95 ms="<<meter.pcmAge.summary().first<<"\n";
            log<<"WASAPI buffers "<<buffers<<", drops "<<meter.miss<<", status "<<utf8(info)<<"\n";
            require(!loop.failed&&!info.empty()&&!info.starts_with(L"等待"),"WASAPI not ready");
        }
        lifecycleTest(folder,log);
        recoveryTest(log);
        volumeTest(log);
        log<<utf8(Device::levelText())<<"\n";
#ifdef OST_PURE
        ipcTest(folder,log);
#endif
        log<<"PASS\n";
    }catch(const exception& e){log<<"FAIL "<<e.what()<<endl;throw;}
}
static void localGameTest(){
    auto path=filesystem::current_path()/"diagnostics"/"native";
    filesystem::create_directories(path);
    ofstream log(path/"object-test.txt");
    try{
        Handle unique(CreateMutexW(nullptr,FALSE,L"Local\\SpatialObjectSender"));
        require(unique&&GetLastError()!=ERROR_ALREADY_EXISTS,"Sender active");
        Apartment apt;
        Meter meter;
        Sender sender({{2,1,2,3,4,5},{4,5,6,7,8,9},uuid()},meter);
        U fragments=0,active=0,channels=0;
        auto sink=[&](Bytes){fragments++;return true;};
        sender.open(sink);
        Loop loop(meter,false);
        {
            Game game;
#ifdef OST_GUM
            NativePcmBridge native(*game.map.data,meter);
#endif
            loop.start();
            U deadline=now()+20000000000ULL;
            while(now()<deadline&&meter.n<550){
                require(WaitForSingleObject(game.child,0)!=WAIT_OBJECT_0,"Object source stopped");
                HANDLE ready[]={game.wake.h,loop.ready.h};
                WaitForMultipleObjects(2,ready,FALSE,10);
                while(auto pcm=loop.ring.peek()){
#ifdef OST_GUM
                    native.reference(*pcm);
#endif
                    channels+=pcm->count;
                    sender.audio(*pcm,sink,&loop.ring);
#ifdef OST_GUM
                    if(native.target)loop.useNative(true);
#endif
                }
                while(auto p=game.map.data->peek()){
#ifdef OST_GUM
                    if(p->stream==UINT32_MAX){
                        if(native.convert(*p)){loop.useNative(true);sender.audio(*p,sink,game.map.data);}
                        else game.map.data->release();
                        SetEvent(game.space);continue;
                    }
#endif
                    require(p->stream&&p->stream<UINT32_MAX,"Stream identifier");
                    ++p->stream; // As in live mode, lane source 1 is reserved for PCM.
                    if(p->frames){
                        active+=p->count;
                        sender.object(*p,sink,*game.map.data);
                    }else{sender.retire(p->stream,sink);game.map.data->release();}
#ifdef OST_GUM
                    SetEvent(game.space);
#endif
                }
            }
        }
        sender.finish(sink);
        auto [p95,peak]=meter.summary();
        log<<"periods="<<meter.n<<" objects="<<active<<" added_beds="<<channels
           <<" stale="<<meter.late<<" fragments="<<fragments<<" render_to_memory_p95_ms="<<p95
           <<" peak_ms="<<peak<<"\n"<<meter.diagnostics()<<"\n";
        require(meter.n>0,"No game periods received");
#ifdef OST_GUM
        require(meter.nativePcmMatches>=3&&meter.nativePcmBlocks>100,"Native PCM handoff not verified");
#endif
        log<<"PASS"<<endl;
    }catch(const exception& e){log<<"FAIL "<<e.what()<<endl;throw;}
}
struct Ui{
    HWND adapter,mode,state,detail,latency,approve,listen,stop,level,slider,toggle,amount;
    U nextLevel=0;
    bool closing=false,refreshPending=false;
    vector<Adapter> choices;
    unique_ptr<Controller> ctl;
    vector<HFONT> fonts;
    int dpi=96;
    int px(int v){return MulDiv(v,dpi,96);}
    ~Ui(){for(auto f:fonts)DeleteObject(f);}
    HWND add(HWND w,const wchar_t* cls,const wchar_t* text,int id,int x,int y,int width,int height,int size=15,int weight=400,DWORD style=0){
        auto ctrl=CreateWindowExW(0,cls,text,WS_CHILD|WS_VISIBLE|style,px(x),px(y),px(width),px(height),w,(HMENU)(INT_PTR)id,nullptr,nullptr);
        auto font=CreateFontW(-px(size),0,0,0,weight,FALSE,FALSE,FALSE,DEFAULT_CHARSET,OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,DEFAULT_PITCH,L"Microsoft YaHei UI");
        fonts.push_back(font);SendMessageW(ctrl,WM_SETFONT,(WPARAM)font,TRUE);return ctrl;
    }
    void inventory(){
        choices=adapters();SendMessage(adapter,CB_RESETCONTENT,0,0);
        for(auto& a:choices)SendMessage(adapter,CB_ADDSTRING,0,(LPARAM)a.name.c_str());
        SendMessage(adapter,CB_SETCURSEL,0,0);
    }
    void start(){
        if(ctl)return;
        if(choices.empty())inventory();
        int idx=int(SendMessage(adapter,CB_GETCURSEL,0,0));
        if(idx<0||size_t(idx)>=choices.size()){SetWindowText(state,L"未发现雷电网卡，请连接后重新监听");return;}
        auto current=adapters();
        if(none_of(current.begin(),current.end(),[&](auto& d){return d.path==choices[idx].path&&d.mac==choices[idx].mac;})){
            inventory();SetWindowText(state,L"网卡已更改，请重新选择");return;}
        EnableWindow(mode,FALSE);EnableWindow(adapter,FALSE);EnableWindow(listen,FALSE);
        EnableWindow(stop,TRUE);SetWindowText(latency,L"延迟  —     峰值  —");
        ctl=make_unique<Controller>();ctl->launch(choices[idx],SendMessage(mode,BM_GETCHECK,0,0)==BST_CHECKED);
    }
    void displayVolume(){
        int p=sendVolume.percent;
        auto label=p<0?wstring(L"—"):format(L"{}%",p);
        SetWindowText(amount,label.c_str());
        SetWindowText(toggle,sendVolume.muted?L"取消发送静音":L"发送静音");
        nextLevel=0;
    }
    void changeVolume(HWND w,bool button){
        if(button)sendVolume.muted=!sendVolume.muted;
        else sendVolume.percent=int(SendMessage(slider,TBM_GETPOS,0,0));
        displayVolume();
        if(!refreshPending)refreshPending=SetTimer(w,2,75,nullptr)!=0;
        SetTimer(w,3,200,nullptr);
    }
    void persist(){
        if(!sendVolume.save())SetWindowText(level,L"保存音量失败，本次设置仍有效");
    }
    void init(HWND w){
        dpi=GetDpiForWindow(w);
        add(w,L"STATIC",L"OmniStage",0,26,18,296,42,29,650);
        add(w,L"STATIC",L"OST-L2   /   THUNDERBOLT   /   x64",0,308,32,292,28,13,500,SS_RIGHT);
        state=add(w,L"STATIC",L"准备监听",0,28,76,570,34,21,600);
        detail=add(w,L"STATIC",L"",0,28,112,565,42,14,400,SS_ENDELLIPSIS);
        add(w,L"STATIC",L"雷电网卡",0,28,158,86,27);
        adapter=add(w,L"COMBOBOX",L"",10,118,153,477,180,15,400,CBS_DROPDOWNLIST|WS_TABSTOP);
#ifdef OST_PURE
        const auto label=L"原生对象输入 + PCM（需应用接入，普通游戏仅 PCM）";
#elif defined(OST_GUM)
        const auto label=L"游戏对象 + PCM（C++ / Frida Gum 原生采集）";
#else
        const auto label=L"游戏对象 + PCM（兼容采集器，内含 Python）";
#endif
        mode=add(w,L"BUTTON",label,11,27,204,550,30,15,400,BS_AUTOCHECKBOX|WS_TABSTOP);
        SendMessage(mode,BM_SETCHECK,BST_CHECKED,0);
        add(w,L"STATIC",L"发送时调节 Windows 主音量。停止后恢复原音量，HDMI 保持静音。",0,28,237,575,24,14);
        level=add(w,L"STATIC",L"Windows 主音量  —",0,28,266,575,26,16,500);
        add(w,L"STATIC",L"发送音量",0,28,305,78,27);
        slider=add(w,TRACKBAR_CLASSW,L"发送音量",14,105,300,286,34,15,400,TBS_NOTICKS|WS_TABSTOP);
        amount=add(w,L"STATIC",L"",0,394,304,65,27,16,500,SS_CENTER);
        toggle=add(w,L"BUTTON",L"",13,465,296,130,38,15,500,WS_TABSTOP);
        SendMessage(slider,TBM_SETRANGE,TRUE,MAKELONG(0,100));
        sendVolume.load();
        int initial=-1;
        try{SetWindowText(level,Device::levelText(&initial).c_str());}catch(...){}
        if(sendVolume.percent<0)sendVolume.percent=initial;
        SendMessage(slider,TBM_SETPOS,TRUE,max(0,sendVolume.percent.load()));
        displayVolume();
        latency=add(w,L"STATIC",L"延迟  —     峰值  —",0,27,360,575,40,17,600);
        approve=add(w,L"BUTTON",L"确认连接并发送",1,26,411,204,44,16,500,BS_DEFPUSHBUTTON|WS_TABSTOP);
        listen=add(w,L"BUTTON",L"开始监听",2,245,411,165,44,16,400,WS_TABSTOP);
        stop=add(w,L"BUTTON",L"停止",3,425,411,170,44,16,400,WS_TABSTOP);
        EnableWindow(approve,FALSE);EnableWindow(stop,FALSE);
        inventory();SetTimer(w,1,500,nullptr);start();
    }
    void refreshLevel(){
        {
            nextLevel=now()+1000000000;
            try{
                int actual=-1;
                auto text=Device::levelText(&actual);
                if(sendVolume.percent<0){
                    sendVolume.percent=actual;
                    SendMessage(slider,TBM_SETPOS,TRUE,actual);displayVolume();
                }
                if(sendVolume.muted||sendVolume.percent==0)text+=L"   ·   发送 −∞ dB";
                SetWindowText(level,text.c_str());
            }
            catch(...){SetWindowText(level,L"Windows 主音量  ·  等待默认设备");}
        }
    }
    void poll(HWND w){
        if(now()>=nextLevel||(ctl&&ctl->finished))refreshLevel();
        if(!ctl)return;
        wstring title,description;
        {lock_guard g(ctl->lock);title=ctl->state;description=ctl->info;}
        SetWindowText(state,title.c_str());SetWindowText(detail,description.c_str());
        EnableWindow(approve,ctl->connected&&!closing);
        if(ctl->meter.n||ctl->finished){
            ctl->meter.save();
            auto [p,m]=ctl->meter.summary();
            SetWindowText(latency,format(L"P95  {:.2f} ms    峰值  {:.2f} ms    对象 IPC P95  {}",p,m,ctl->meter.ipc.n?format(L"{:.2f} ms",ctl->meter.ipc.summary().first):wstring(L"—")).c_str());
        }
        if(ctl->finished){
            ctl.reset();EnableWindow(approve,FALSE);EnableWindow(stop,FALSE);EnableWindow(listen,TRUE);EnableWindow(mode,TRUE);EnableWindow(adapter,TRUE);
            if(closing)DestroyWindow(w);
        }
    }
};
static Ui ui;
static LRESULT CALLBACK proc(HWND w,UINT msg,WPARAM wp,LPARAM lp){
    switch(msg){
    case WM_CREATE:ui.init(w);return 0;
    case WM_HSCROLL:
        if(HWND(lp)==ui.slider)ui.changeVolume(w,false);
        return 0;
    case WM_COMMAND:
        if(LOWORD(wp)==13)ui.changeVolume(w,true);
        if(LOWORD(wp)==1&&ui.ctl&&ui.ctl->connected)ui.ctl->confirm.set();
        if(LOWORD(wp)==2)ui.start();
        if(LOWORD(wp)==3&&ui.ctl)ui.ctl->quit.set();
        return 0;
    case WM_TIMER:
        if(wp==1)ui.poll(w);
        if(wp==2){KillTimer(w,2);ui.refreshPending=false;ui.refreshLevel();}
        if(wp==3){KillTimer(w,3);ui.persist();ui.refreshLevel();}
        return 0;
    case WM_CLOSE:if(ui.ctl){ui.closing=true;ui.ctl->quit.set();}else DestroyWindow(w);return 0;
    case WM_DESTROY:ui.persist();PostQuitMessage(0);return 0;
    }
    return DefWindowProc(w,msg,wp,lp);
}
int WINAPI wWinMain(HINSTANCE app,HINSTANCE,LPWSTR args,int show){
    try{
        wstring_view mode(args);
        while(!mode.empty()&&iswspace(mode.back()))mode.remove_suffix(1);
#ifdef OST_PURE
        if(mode==L"--test-publisher"){testProducer();return 0;}
#endif
        if(mode==L"--verify-source"){localGameTest();return 0;}
        if(mode==L"--selftest"||mode==L"--preflight"){
            selftest(filesystem::current_path()/"diagnostics"/"native",mode==L"--preflight");return 0;
        }
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        #ifndef OST_PURE
        BOOL admin=FALSE;SID_IDENTIFIER_AUTHORITY auth=SECURITY_NT_AUTHORITY;PSID sid=nullptr;
        if(AllocateAndInitializeSid(&auth,2,SECURITY_BUILTIN_DOMAIN_RID,DOMAIN_ALIAS_RID_ADMINS,0,0,0,0,0,0,&sid)){
            CheckTokenMembership(nullptr,sid,&admin);FreeSid(sid);
        }
        if(!admin){
            wchar_t exe[32768];GetModuleFileName(nullptr,exe,32768);
            if((INT_PTR)ShellExecute(nullptr,L"runas",exe,nullptr,nullptr,SW_SHOWNORMAL)<=32)return 2;
            return 0;
        }
        #endif
        Handle unique(CreateMutexW(nullptr,FALSE,L"Local\\SpatialObjectSender"));
        if(!unique||GetLastError()==ERROR_ALREADY_EXISTS){MessageBoxW(nullptr,L"请先关闭旧版发送端，再启动新版。",L"OmniStage",MB_ICONINFORMATION);return 1;}
        Apartment uiApartment;
        InitCommonControls();
        WNDCLASS wc{};wc.lpfnWndProc=proc;wc.hInstance=app;wc.hCursor=LoadCursor(nullptr,IDC_ARROW);
        wc.hbrBackground=GetSysColorBrush(COLOR_BTNFACE);wc.lpszClassName=L"OSTDesktop64";
        RegisterClass(&wc);int dpi=GetDpiForSystem();
        DWORD style=WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU|WS_MINIMIZEBOX;
        RECT r{0,0,MulDiv(624,dpi,96),MulDiv(488,dpi,96)};AdjustWindowRectExForDpi(&r,style,FALSE,0,dpi);
        auto w=CreateWindow(wc.lpszClassName,L"OmniStage · Native 2 x64",style,CW_USEDEFAULT,CW_USEDEFAULT,r.right-r.left,r.bottom-r.top,nullptr,nullptr,app,nullptr);
        require(w!=nullptr,"Window creation");ShowWindow(w,show);
        MSG msg;while(GetMessage(&msg,nullptr,0,0)>0){if(!IsDialogMessage(w,&msg)){TranslateMessage(&msg);DispatchMessage(&msg);}}
        return 0;
    }catch(const exception& e){if(!*args)MessageBoxA(nullptr,e.what(),"OmniStage",MB_ICONERROR);return 1;}
}
