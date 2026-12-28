#include "scene.hpp"
#include <cstdio>
int main(int argc,char** argv)try{
    require(argc==2,"count");
    int n=atoi(argv[1]);require(n==12||n==28,"objects");
    Shared mem(sourceName);
    Handle ready(CreateEventW(nullptr,FALSE,FALSE,(wstring(sourceName)+L".data").c_str()));
    Handle stop(CreateEventW(nullptr,TRUE,FALSE,(wstring(sourceName)+L".stop").c_str()));
    ost::Scene scene;
    vector<float> pcm(480*n);vector<ost::Voice> voices;
    for(int i=0;i<480*n;++i)pcm[i]=float(i%512)/512;
    for(int i=0;i<n;++i)voices.push_back({unsigned(i+1),-.25f,.75f,.5f,.5f,span<const float>(pcm.data()+i*480,480)});
    vector<U> elapsed;elapsed.reserve(10000);
    for(unsigned i=0;i<10500;i++){
        auto q=ticks(),start=ticks();
        bool ok=scene.submit(q,480,voices);
        auto end=ticks();
        if(i>=500)elapsed.push_back(ns(end)-ns(start));
        auto b=mem.data->peek();
        require(ok&&b&&b->count==n&&b->quantum==i&&b->objects[n-1].gain==.5f&&b->objects[n-1].x==-.25f&&!memcmp(b->pcm,pcm.data(),pcm.size()*4),"Mismatch");
        mem.data->release();
    }
    for(auto t:elapsed)printf("%llu\n",t);
    return 0;
}catch(const exception& e){fprintf(stderr,"%s\n",e.what());return 1;}
