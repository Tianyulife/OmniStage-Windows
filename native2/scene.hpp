#pragma once
#ifndef OST_PURE
#define OST_PURE
#endif
#include "publisher.hpp"

namespace ost {
struct Voice {
    uint32_t id;
    float x,y,z,gain;
    span<const float> mono;
    bool created=false, ended=false;
};

// Construct outside the audio callback. Submit from one producer thread.
class Scene {
    ObjectPublisher publisher;
    U sequence=0,frame=0;
    bool closed=false;
public:
    bool submit(U renderQpc,unsigned frames,span<const Voice> voices) {
        if(closed||!frames||frames>2048||voices.size()>56||!renderQpc||renderQpc>ticks())return false;
        for(size_t i=0;i<voices.size();++i){
            auto& v=voices[i];
            if(v.mono.size()!=frames||!isfinite(v.x)||!isfinite(v.y)||!isfinite(v.z)||!isfinite(v.gain))return false;
            for(size_t j=0;j<i;++j)if(voices[j].id==v.id)return false;
        }
        auto q=sequence++,start=frame;frame+=frames;
        Block* b=publisher.begin();
        if(!b)return false;
        b->qpc=renderQpc;b->quantum=q;b->frame=start;b->stream=1;
        b->frames=frames;b->count=unsigned(voices.size());
        for(unsigned i=0;i<b->count;++i){
            auto& v=voices[i];
            auto flags=6u|(v.created?1u:0u)|(v.ended?8u:0u);
            b->objects[i]={1,v.id,1,flags,0,v.x,v.y,v.z,v.gain,1.f};
            memcpy(b->pcm+i*frames,v.mono.data(),v.mono.size_bytes());
        }
        return publisher.publish();
    }
    bool finish(){
        if(closed)return true;
        auto b=publisher.begin();if(!b)return false;
        b->qpc=b->captured;b->stream=1;b->frames=b->count=0;
        return closed=publisher.publish();
    }
};
}
