// Read-only loopback reference. Stores fingerprints, never PCM samples.
#include "../../native2/audio.hpp"
#include <iostream>

static uint32_t fingerprint(const B* data, size_t size) {
    uint32_t h=2166136261u;
    for(size_t i=0;i<size;i++)h=(h^data[i])*16777619u;
    return h;
}
int wmain(int argc,wchar_t** argv) {
    try {
        require(argc==3,"loopback-fingerprint <output.jsonl> <seconds>");
        int seconds=_wtoi(argv[2]);require(seconds>=2&&seconds<=35,"Duration 2..35 seconds");
        Apartment apartment;Task task;Device device(false);
        std::ofstream out(std::filesystem::path(argv[1]),std::ios::trunc);
        require(bool(out),"Open fingerprints");
        out<<format(R"({{"kind":"format","channels":{},"rate":48000,"bytes":4,"qpc_hz":{},"period_frames":{},"chunk_frames":16}})",device.types.size(),hz,device.periodFrames)<<"\n";
        auto deadline=ticks()+hz*seconds;
        while(ticks()<deadline) {
            auto result=WaitForSingleObject(device.event,200);
            require(result!=WAIT_FAILED,"Wait for loopback");
            if(result!=WAIT_OBJECT_0)continue;
            device.drain([&](const B* data,unsigned frames,U stamp,const auto& types){
                auto captured=ticks();
                out<<format(R"({{"kind":"packet","qpc":{},"captured":{},"frames":{},"silent":{},"hashes":[)",stamp,captured,frames,!data);
                bool first=true;
                if(data)for(unsigned offset=0;offset+16<=frames;offset+=16){
                    if(!first)out<<',';first=false;
                    out<<fingerprint(data+offset*types.size()*4,16*types.size()*4);
                }
                out<<"]}\n";
            });
        }
        require(bool(out),"Write fingerprints");return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}
}
