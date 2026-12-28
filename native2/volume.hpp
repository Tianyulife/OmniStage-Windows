#pragma once
#include "wire.hpp"

struct SendVolume {
    atomic<int> percent{-1};
    atomic<bool> muted{false};
    atomic<float> bedGain{1};
    static constexpr auto key=L"Software\\OmniStage\\Sender";
    void load(const wchar_t* name=L"SendVolume"){
        DWORD v=0,n=sizeof(v);
        if(RegGetValueW(HKEY_CURRENT_USER,key,name,RRF_RT_REG_DWORD,nullptr,&v,&n)==ERROR_SUCCESS
            && (v&255)<=100 && v<512){
            percent=int(v&255);muted=(v&256)!=0;
        }
    }
    bool save(const wchar_t* name=L"SendVolume"){
        int p=percent.load();if(p<0)return true;
        DWORD v=p|(muted?256:0);
        return RegSetKeyValueW(HKEY_CURRENT_USER,key,name,REG_DWORD,&v,sizeof(v))==ERROR_SUCCESS;
    }
    Bytes samples(Bytes in)const{
        static constexpr B zeros[64*2048*4]{};
        if(!muted && percent!=0)return in;
        require(in.size()<=sizeof(zeros),"Audio block too large");
        return Bytes(zeros,in.size());
    }
};
inline SendVolume sendVolume;

// One saved scalar per endpoint, retained across a temporary device removal.
struct VolumeJournal {
    static constexpr auto key=L"Software\\OmniStage\\Sender\\RestoreVolume";
    wstring endpoint;
    float remember(float current) {
        DWORD size=sizeof(float);
        float saved=0;
        auto rc=RegGetValueW(HKEY_CURRENT_USER,key,endpoint.c_str(),RRF_RT_REG_BINARY,nullptr,&saved,&size);
        if(rc==ERROR_SUCCESS && size==sizeof(float) && isfinite(saved)&&saved>=0&&saved<=1
           )return saved;
        require(rc==ERROR_SUCCESS||rc==ERROR_FILE_NOT_FOUND||rc==ERROR_PATH_NOT_FOUND,"Read saved volume");
        require(RegSetKeyValueW(HKEY_CURRENT_USER,key,endpoint.c_str(),REG_BINARY,&current,sizeof(current))==ERROR_SUCCESS,
                "Save original volume");
        return current;
    }
    void clear() noexcept {RegDeleteKeyValueW(HKEY_CURRENT_USER,key,endpoint.c_str());}
};

template<class Endpoint=IAudioEndpointVolume,class Journal=VolumeJournal>
struct VolumeLease {
    Endpoint* endpoint=nullptr; // Lifetime guaranteed by Device's COM member.
    Journal journal;
    float original=0;
    bool armed=false;
    VolumeLease()=default;
    VolumeLease(const VolumeLease&)=delete;
    VolumeLease& operator=(const VolumeLease&)=delete;
    void ensureMuted(){
        BOOL muted=FALSE;
        check(endpoint->GetMute(&muted));
        if(!muted)check(endpoint->SetMute(TRUE,nullptr));
        check(endpoint->GetMute(&muted));
        require(muted,"Cannot verify endpoint mute");
    }
    float scalar(){
        float v=0;check(endpoint->GetMasterVolumeLevelScalar(&v));
        require(isfinite(v)&&v>=0&&v<=1,"Invalid master volume");return v;
    }
    void start(Endpoint* v,const wstring& id){
        endpoint=v;journal.endpoint=id;
        float prior=scalar();
        ensureMuted();
        original=journal.remember(prior);
        armed=true;
        int unset=-1;
        sendVolume.percent.compare_exchange_strong(unset,int(lround(original*100)));
        apply();
    }
    int applied=-1;
    void apply(bool verify=false){
        int p=sendVolume.percent.load();
        if(p==applied&&!verify)return;
        ensureMuted();
        if(int(lround(scalar()*100))!=p){
            check(endpoint->SetMasterVolumeLevelScalar(p/100.f,nullptr));
            ensureMuted();
        }
        float db=0;check(endpoint->GetMasterVolumeLevel(&db));
        require(isfinite(db),"Invalid endpoint level");
        sendVolume.bedGain=p?powf(10.f,db/20.f):0.f;
        applied=p;
    }
    ~VolumeLease() noexcept {
        if(!armed)return;
        try{
            ensureMuted();
            if(abs(scalar()-original)>0.0001f)
                check(endpoint->SetMasterVolumeLevelScalar(original,nullptr));
            ensureMuted();
            if(abs(scalar()-original)<0.001f)journal.clear();
        }catch(...){/* Keep the saved value if the endpoint disappeared. */}
    }
};
