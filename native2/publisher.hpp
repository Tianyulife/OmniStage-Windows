#pragma once
#include "audio.hpp"
// Application-owned producer. One producer per login session, no audio hooks.
inline constexpr wchar_t sourceName[]=L"Local\\OmniStage.Publisher.v1";
struct ObjectPublisher {
    Handle writer, mapping, ready, stop;
    Ring* ring=nullptr;
    Block* pending=nullptr;
    ObjectPublisher(){
        writer.h=CreateMutexW(nullptr,FALSE,L"Local\\OmniStage.Publisher.v1.writer");
        require(writer&&GetLastError()!=ERROR_ALREADY_EXISTS,"Object publisher busy");
        mapping.h=OpenFileMappingW(FILE_MAP_READ|FILE_MAP_WRITE,FALSE,sourceName);
        ready.h=OpenEventW(EVENT_MODIFY_STATE,FALSE,(wstring(sourceName)+L".data").c_str());
        stop.h=OpenEventW(SYNCHRONIZE,FALSE,(wstring(sourceName)+L".stop").c_str());
        require(mapping&&ready&&stop,"Native sender not accepting objects");
        ring=(Ring*)MapViewOfFile(mapping,FILE_MAP_READ|FILE_MAP_WRITE,0,0,sizeof(Ring));
        require(ring,"Object mapping");
    }
    ~ObjectPublisher(){if(ring)UnmapViewOfFile(ring);}
    bool stopped()const{return WaitForSingleObject(stop,0)!=WAIT_TIMEOUT;}
    Block* begin(){
        if(pending||stopped())return nullptr;
        pending=ring->reserve();
        if(!pending){ring->rejected.fetch_add(1,memory_order_relaxed);return nullptr;}
        pending->captured=ticks();
        return pending;
    }
    void cancel(){pending=nullptr;}
    bool publish(){
        auto b=exchange(pending,nullptr);
        if(!b||stopped()||!b->stream||b->stream>=UINT32_MAX||b->count>64||
            b->frames>2048||(!b->frames&&b->count)||!b->qpc||!b->captured)return false;
        ring->published[ring->head.load(memory_order_relaxed)&15]=ticks();
        ring->commit();
        SetEvent(ready);
        return true;
    }
};
