#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <objbase.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmreg.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>
#include <commctrl.h>
#include <atomic>
#include <array>
#include <algorithm>
#include <vector>
#include <span>
#include <string>
#include <sstream>
#include <fstream>
#include <thread>
#include <mutex>
#include <cmath>
#include <format>
#include <memory>
#include <stdexcept>
#include <map>
#include <charconv>
#include <optional>
#include <filesystem>
using namespace std;
using namespace Microsoft::WRL;
using U=uint64_t;
using B=unsigned char;
using Mac=array<B,6>;
using Id=array<B,16>;
using Bytes=span<const B>;
static_assert(sizeof(void*)==8);
inline void require(bool ok,const char* why){if(!ok)throw runtime_error(why);}
inline void check(HRESULT r){if(FAILED(r))throw runtime_error(format("Windows 0x{:08X}",(unsigned)r));}
struct Handle{
    HANDLE h=nullptr;
    Handle(HANDLE v=nullptr):h(v){}
    Handle(const Handle&)=delete;
    ~Handle(){if(h&&h!=INVALID_HANDLE_VALUE)CloseHandle(h);}
    operator HANDLE()const{return h;}
};
struct Event:Handle{
    Event(bool manual=false):Handle(CreateEventW(nullptr,manual,FALSE,nullptr)){require(h,"Event");}
    void set(){SetEvent(h);}
};
struct Apartment{
    Apartment(){check(CoInitializeEx(nullptr,COINIT_MULTITHREADED));}
    ~Apartment(){CoUninitialize();}
};
struct Task{
    DWORD id=0;
    HANDLE h=AvSetMmThreadCharacteristicsW(L"Audio",&id);
    Task(){if(h)AvSetMmThreadPriority(h,AVRT_PRIORITY_HIGH);}
    ~Task(){if(h)AvRevertMmThreadCharacteristics(h);}
};
inline U ticks(){LARGE_INTEGER n;QueryPerformanceCounter(&n);return n.QuadPart;}
inline const U hz=[](){LARGE_INTEGER n;QueryPerformanceFrequency(&n);return U(n.QuadPart);}();
inline U ns(U t){return t/hz*1000000000ULL+(t%hz)*1000000000ULL/hz;}
inline U now(){return ns(ticks());}
inline string hexstr(Bytes b){
    string s; s.reserve(b.size()*2);
    for(auto x:b){s+="0123456789abcdef"[x>>4];s+="0123456789abcdef"[x&15];}
    return s;
}
inline Id uuid(){Id i;check(BCryptGenRandom(nullptr,i.data(),16,BCRYPT_USE_SYSTEM_PREFERRED_RNG));i[6]=(i[6]&15)|64;i[8]=(i[8]&63)|128;return i;}
struct Hash{
    BCRYPT_HASH_HANDLE h=nullptr;
    Hash(){check(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE,&h,nullptr,0,nullptr,0,BCRYPT_HASH_REUSABLE_FLAG));}
    Hash(const Hash&)=delete;
    ~Hash(){if(h) BCryptDestroyHash(h);}
    void add(Bytes b){if(!b.empty())check(BCryptHashData(h,const_cast<B*>(b.data()),ULONG(b.size()),0));}
    array<B,32> digest(){array<B,32>d;check(BCryptFinishHash(h,d.data(),32,0));return d;}
    string finish(){return hexstr(digest());}
};
inline uint32_t crc(Bytes b){
    // IEEE CRC-32, slicing by eight. x64 permits unaligned memcpy loads.
    static constexpr auto t=[](){array<array<uint32_t,256>,8>a{};
        for(unsigned i=0;i<256;i++){
            auto x=i;for(int j=0;j<8;j++)x=x&1?(x>>1)^0xedb88320u:x>>1;a[0][i]=x;
        }
        for(unsigned n=1;n<8;n++)for(unsigned i=0;i<256;i++){
            auto x=a[n-1][i];a[n][i]=(x>>8)^a[0][x&255];
        }
        return a;
    }();
    uint32_t x=~0u;const B* p=b.data();size_t n=b.size();
    while(n>=8){
        U v;memcpy(&v,p,8);v^=x;
        x=t[7][v&255]^t[6][(v>>8)&255]^t[5][(v>>16)&255]^t[4][(v>>24)&255]^
          t[3][(v>>32)&255]^t[2][(v>>40)&255]^t[1][(v>>48)&255]^t[0][v>>56];
        p+=8;n-=8;
    }
    while(n--){x=(x>>8)^t[0][(x^*p++)&255];}
    return ~x;
}
inline U get(const B* p,int n){U v=0;while(n--)v=v*256+*p++;return v;}
inline void put(B*p,U v,int n){while(n){p[--n]=B(v);v>>=8;}}
inline Bytes bytes(string_view s){return {reinterpret_cast<const B*>(s.data()),s.size()};}
struct Link{Mac src{},dst{};Id session{};};
template<class F> bool frames(const Link& l,int kind,U seq,Bytes payload,F&& emit){
    constexpr size_t chunk=1444;
    array<B,1514>a;B*p=a.data();
    memcpy(p,l.dst.data(),6);memcpy(p+6,l.src.data(),6);
    put(p+12,0x88b5,2);memcpy(p+14,"OSTL",4);p[18]=1;p[19]=B(kind);put(p+20,0,2);
    memcpy(p+22,l.session.data(),16);put(p+38,seq,8);put(p+46,payload.size(),4);
    put(p+60,(payload.size()+chunk-1)/chunk,2);put(p+62,now(),8);
    for(size_t off=0;off<payload.size();off+=chunk){
        auto part=payload.subspan(off,min(chunk,payload.size()-off));
        put(p+50,off,4);put(p+54,crc(part),4);put(p+58,off/chunk,2);
        memcpy(p+70,part.data(),part.size());
        if(!emit(Bytes(p,70+part.size())))return false;
    }
    return true;
}
struct Wire{
    Link link;
    Hash per,total;
    U sequence=0,quanta=0,pcmBytes=0;
    vector<B> buf;
    Wire(Link l):link(l){buf.resize(1048576);}
    template<class F>bool record(int kind,string&& meta,Bytes pcm,F&& emit){
        require(meta.size()>=2&&meta.back()=='}',"Metadata");
        per.add(pcm);meta.pop_back();
        if(meta.size()>1)meta+=',';
        format_to(back_inserter(meta),R"("_ost":{{"codec":"raw","pcm_bytes":{},"sha256":")",pcm.size());
        for(B v:per.digest()){
            meta.push_back("0123456789abcdef"[v>>4]);
            meta.push_back("0123456789abcdef"[v&15]);
        }
        meta+="\"}}";
        const size_t len=4+meta.size()+pcm.size();
        require(len<=4194304,"Record size");
        if(buf.size()<20+len)buf.resize(20+len);
        auto p=buf.data();
        memcpy(p,"OST2",4);put(p+4,2,2);put(p+6,kind,2);put(p+8,len,4);put(p+12,sequence,8);put(p+20,meta.size(),4);
        memcpy(p+24,meta.data(),meta.size());if(pcm.size())memcpy(p+24+meta.size(),pcm.data(),pcm.size());
        U seq=sequence++;
        Bytes packet(p,20+len);
        for(int i=0;i<((kind==1||kind==3)?3:1);i++)if(!frames(link,4,seq,packet,emit))return false;
        // The source slot may already be reused while Npcap sends the fragments.
        if(kind==2){total.add(packet.last(pcm.size()));quanta++;pcmBytes+=pcm.size();}
        return true;
    }
    string hello(string device,string engine){
        auto id=hexstr(link.session);
        string name=id.substr(0,8)+"-"+id.substr(8,4)+"-"+id.substr(12,4)+"-"+id.substr(16,4)+"-"+id.substr(20);
        return "{\"protocol\":\"OST/2\",\"session_id\":\""+name+"\",\"compression\":\"raw\",\"transport\":\"thunderbolt-l2\",\"pairing\":\"none\",\"device_id\":\""+device+
        "\",\"transport_protocol\":\"OST-L2/1\",\"pcm_preservation\":\"bit-exact-all-captured-blocks\",\"spatial_layout\":\"raw-audioeng-types; dynamic=1; bed-mapping-unverified\",\"sample_rate\":48000,\"sample_rate_source\":\"sender_configuration\",\"pcm_format\":\"float32-le\",\"object_channels\":1,\"qpc_frequency\":\""+to_string(hz)+
        "\",\"audioeng_sha256\":\""+engine+"\",\"coordinates\":{\"handedness\":\"right\",\"unit\":\"meter\",\"origin\":\"listener\",\"x_positive\":\"right\",\"y_positive\":\"up\",\"z_positive\":\"behind\"},\"capture_stage\":\"pre-encoder-object-submission\",\"shared_pcm_bed\":true,\"independent_pcm_stream\":1,\"timing_model\":\"audiodg-callback-v1\",\"max_objects_per_quantum\":64,\"max_frames_per_quantum\":2048,\"property_layout\":\"experimental-audioeng-26100.9974\",\"gain_rule\":\"apply effective_gain once; null means unknown\",\"missing_object_rule\":\"silence for this quantum; keep cached state\",\"silent_object_pruning\":false,\"sender_queue_limit_ms\":50,\"sender_queue_target_ms\":50,\"capture_age_target_ms\":250,\"no_progress_limit_ms\":3000,\"capture_age_limit_ms\":250,\"recommended_buffer_ms\":100}";
    }
    string beat(){return "{\"quanta\":"+to_string(quanta)+",\"pcm_bytes\":"+to_string(pcmBytes)+"}";}
    string end(){auto s=beat();s.pop_back();return s+",\"clean\":true,\"reason\":\"sender_stopped\",\"pcm_sha256\":\""+total.finish()+"\"}";}
};


