#pragma once
#include "wire.hpp"
#include <shlwapi.h>
struct Adapter{wstring name;string path;Mac mac;};
inline vector<Adapter> adapters(){
    ULONG size=0;vector<Adapter> out;
    MIB_IF_TABLE2* table=nullptr;
    if(GetIfTable2(&table)!=NO_ERROR)return out;
    for(unsigned i=0;i<table->NumEntries;i++){
        auto& a=table->Table[i]; wstring desc=a.Description;
        if(a.InterfaceAndOperStatusFlags.FilterInterface || a.Type!=IF_TYPE_ETHERNET_CSMACD || a.OperStatus!=IfOperStatusUp||a.PhysicalAddressLength!=6||
           (!StrStrIW(desc.c_str(),L"Thunderbolt")&&!wcsstr(desc.c_str(),L"雷电")))continue;
        wchar_t guid[48];StringFromGUID2(a.InterfaceGuid,guid,48);
        string path="\\Device\\NPF_";for(wchar_t c:wstring_view(guid))path+=char(c);
        Adapter x{wstring(a.Alias)+L"  ·  "+desc,path,{}};
        memcpy(x.mac.data(),a.PhysicalAddress,6);out.push_back(x);
    }
    FreeMibTable(table);return out;
}
struct Packet{HANDLE event;OVERLAPPED ov;void* buffer;ULONG len,received;B complete;};
static_assert(offsetof(Packet,received)==52);
struct Ins{unsigned short code;B t,f;unsigned k;};
struct Filter{UINT len; Ins* code;};
#ifdef OST_BATCH
// Npcap send queue: Windows timeval, captured length, original length, frame.
struct PacketBatch {
    vector<B> buffer=vector<B>(32*1530);
    unsigned used=0;
    template<class F>bool append(Bytes frame,F flush){
        require(frame.size()>=70&&frame.size()<=1514,"Batch frame size");
        uint32_t len=uint32_t(frame.size());
        uint32_t header[4]={0,0,len,len};
        auto p=buffer.data()+used;
        memcpy(p,header,16);memcpy(p+16,frame.data(),len);used+=16+len;
        if(used+1530<=buffer.size()&&get(frame.data()+58,2)+1<get(frame.data()+60,2))return true;
        return flush(buffer.data(),exchange(used,0u));
    }
};
#endif
struct Pcap{
#ifdef OST_BATCH
    PacketBatch batch;
    ULONG (*sendMany)(void*,B*,ULONG,B)=nullptr;
#endif
    HMODULE lib=nullptr;
    void* rx=nullptr;void* tx=nullptr;Packet* in=nullptr;Packet* out=nullptr;
    HANDLE event=nullptr;
    vector<B> buf=vector<B>(1024*1024);
    using Open=void*(*)(const char*);
    using Close=void(*)(void*);
    using Alloc=Packet*(*)();
    using Init=void(*)(Packet*,void*,UINT);
    using Free=void(*)(Packet*);
    using Set=B(*)(void*,int);
    using Bpf=B(*)(void*,Filter*);
    using GetEvent=HANDLE(*)(void*);
    using Io=B(*)(void*,Packet*,B);
    Init init=nullptr;Free freePacket=nullptr;Close close=nullptr;Io send=nullptr,receive=nullptr;
    template<class T>T fn(const char* name){auto p=GetProcAddress(lib,name);require(p!=nullptr,name);return reinterpret_cast<T>(p);}
    void start(const Adapter& dev){
        wchar_t dir[MAX_PATH];GetSystemDirectoryW(dir,MAX_PATH);
        for(auto suffix:{L"\\Npcap\\Packet.dll",L"\\Packet.dll"}){
            lib=LoadLibraryExW((wstring(dir)+suffix).c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
            if(lib)break;
        }
        require(lib!=nullptr,"Npcap Packet.dll");
#ifdef OST_BATCH
        sendMany=reinterpret_cast<decltype(sendMany)>(GetProcAddress(lib,"PacketSendPackets"));
#endif
        auto open=fn<Open>("PacketOpenAdapter");close=fn<Close>("PacketCloseAdapter");
        auto alloc=fn<Alloc>("PacketAllocatePacket");freePacket=fn<Free>("PacketFreePacket");
        init=fn<Init>("PacketInitPacket");send=fn<Io>("PacketSendPacket");receive=fn<Io>("PacketReceivePacket");
        rx=open(dev.path.c_str());tx=open(dev.path.c_str());require(rx&&tx,"Npcap adapter");
        require(fn<Set>("PacketSetBuff")(rx,4<<20)&&fn<Set>("PacketSetMinToCopy")(rx,0)&&
            fn<Set>("PacketSetReadTimeout")(rx,-1),"Npcap setup");
        Ins ins[]={{0x28,0,0,12},{0x15,0,3,0x88b5},{0x30,0,0,19},{0x15,1,0,4},{6,0,0,65535},{6,0,0,0}};
        Filter f{6,ins},drop{1,ins+5};
        auto set=fn<Bpf>("PacketSetBpf");
        require(set(rx,&f)&&set(tx,&drop),"Npcap filter");
        event=fn<GetEvent>("PacketGetReadEvent")(rx);
        in=alloc();out=alloc();require(in&&out&&event,"Npcap buffers");
        init(in,buf.data(),UINT(buf.size()));
    }
    ~Pcap(){if(in)freePacket(in);if(out)freePacket(out);if(rx)close(rx);if(tx)close(tx);if(lib)FreeLibrary(lib);}
    bool write(Bytes data){
        init(out,const_cast<B*>(data.data()),UINT(data.size()));
        require(send(tx,out,1)!=0,"Thunderbolt send");return true;
    }
    template<class F>void drain(F callback){
        require(receive(rx,in,1)&&in->received<=buf.size(),"Thunderbolt receive");
        for(size_t off=0;off+18<=in->received;){
            auto p=buf.data()+off;uint32_t n;uint16_t h;
            memcpy(&n,p+8,4);memcpy(&h,p+16,2);
            if(h<18||off+h+n>in->received)break;
            if(n>=71&&n<=1514&&get(p+h+12,2)==0x88b5)callback(Bytes(p+h,n));
            off+=(h+n+3)&~size_t(3);
        }
    }
};
inline string field(string_view data,string key){
    size_t p=data.find("\""+key+"\"");
    if(p==data.npos)return {};
    p=data.find_first_not_of(" \t\r\n",p+key.size()+2);
    if(p==data.npos||data[p]!=':')return {};
    p=data.find_first_not_of(" \t\r\n",p+1);
    if(p==data.npos||data[p]!='"')return {};
    auto end=data.find('"',++p);
    if(end==data.npos||end-p>90)return {};
    string value;
    for(;p<end;++p){
        if(data[p]=='\\' && (++p==end || data[p]!='/'))return {};
        value.push_back(data[p]);
    }
    return value;
}
struct Session{
    Link link;
    string nonce;
    // Match any outstanding heartbeat within the existing three-second lease.
    array<string,12> pending{};
    unsigned nextSlot=0;
    U offerAt=0,last=0,nextPing=0;
    bool started=false;
    explicit Session(Mac mac){link.src=mac;}
    template<class F>void control(int kind,const string& msg,F emit){frames(link,kind,0,bytes(msg),emit);}
    template<class F>void handle(Bytes data,F emit){
        if(data.size()<71)return;auto p=data.data();
        Mac dst{},src{};Id sid{};
        memcpy(dst.data(),p,6);memcpy(src.data(),p+6,6);memcpy(sid.data(),p+22,16);
        static const Mac broadcast={255,255,255,255,255,255};
        if(src==link.src||src==Mac{}||(src[0]&1)||get(p+12,2)!=0x88b5||memcmp(p+14,"OSTL",4)||
           p[18]!=1||get(p+20,2)||get(p+50,4)||get(p+58,4)!=1)return;
        auto n=get(p+46,4);if(!n||n>1444||n+70>data.size()||get(p+54,4)!=crc(data.subspan(70,n)))return;
        string_view body((const char*)p+70,n);int k=p[19];U t=now();
        if(!started&&k==1&&sid==Id{}&&(dst==link.src||dst==broadcast)){
            auto v=field(body,"nonce");
            if(v.size()!=32||v.find_first_not_of("0123456789abcdefABCDEF")!=v.npos||
                field(body,"protocol")!="OST-L2/1"||field(body,"transport")!="thunderbolt")return;
            if(src!=link.dst||v!=nonce||t-offerAt>2000000000ULL)link.session=uuid();
            nonce=v;link.dst=src;offerAt=t;
            control(2,"{\"protocol\":\"OST-L2/1\",\"transport\":\"thunderbolt\",\"nonce\":\""+nonce+
                      "\",\"pcm\":\"float32-le\",\"compression\":\"raw\",\"record_protocol\":\"OST/2\"}",emit);
            return;
        }
        if(src!=link.dst||dst!=link.src||sid!=link.session)return;
        if(!started){
            if(k==3&&t-offerAt<=2000000000ULL&&field(body,"nonce")==nonce){started=true;last=t;}
            return;
        }
        auto e=field(body,"echo_ns");
        if(k==5&&!e.empty()&&e.find_first_not_of("0123456789")==e.npos){
            last=t;control(6,"{\"echo_ns\":\""+e+"\"}",emit);
        }else if(k==6&&!e.empty()){
            for(auto& token:pending)if(e==token){
                U sent=0;
                auto r=from_chars(e.data(),e.data()+e.size(),sent);
                if(r.ec==errc()&&sent<=t&&t-sent<3000000000ULL)last=t;
                token.clear();break;
            }
        }
        else if(k==7)throw runtime_error("Mac disconnected");
    }
    template<class F>void maintain(F emit){
        if(!started)return;
        U t=now();require(t-last<3000000000ULL,"Mac timeout (3 s)");
        if(t>=nextPing){
            auto& ping=pending[nextSlot++%pending.size()];
            ping=to_string(t);control(5,"{\"echo_ns\":\""+ping+"\"}",emit);nextPing=t+250000000;
        }
    }
};
