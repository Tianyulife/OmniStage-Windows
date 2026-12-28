#include "scene.hpp"
#include <cstdio>
int main()try{
    // Exclusive synthetic fixture. Refuse to run if the real sender owns it.
    Shared memory(sourceName);
    Handle ready(CreateEventW(nullptr,FALSE,FALSE,(wstring(sourceName)+L".data").c_str()));
    Handle stop(CreateEventW(nullptr,TRUE,FALSE,(wstring(sourceName)+L".stop").c_str()));
    ost::Scene scene;
    array<float,480> left{},right{};
    for(unsigned q=0;q<500;++q){
        for(unsigned i=0;i<480;++i){left[i]=float(i+q)/1024;right[i]=-left[i];}
        ost::Voice voices[]={{7,-1,.5f,-.2f,.75f,left,q==0,q==499},
                             {12,1,float(q)/500,0,.25f,right,q==0,q==499}};
        require(scene.submit(ticks(),480,voices),"submit");
        auto b=memory.data->peek();
        require(b&&b->count==2&&b->frame==480*q&&b->quantum==q,"timeline");
        for(unsigned j=0;j<2;++j){
            auto& a=b->objects[j];auto& v=voices[j];
            require(a.source==v.id&&a.type==1&&a.x==v.x&&a.y==v.y&&a.z==v.z&&a.gain==v.gain&&
                a.flags==(q==0?7:q==499?14:6),"metadata");
            require(!memcmp(b->pcm+480*j,v.mono.data(),1920),"PCM");
        }
        memory.data->release();
    }
    require(scene.finish()&&memory.data->peek()&&!memory.data->peek()->frames,"end");
    puts("PASS: 500 periods, 1000 objects, 1920000 PCM bytes, positions, gains and lifecycle");
    return 0;
}catch(const exception& e){puts(e.what());return 1;}
