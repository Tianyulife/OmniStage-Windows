#pragma once
// Read-only source selection. Keep the producer unfiltered to detect conflicts.
struct NativePcmBridge {
    Ring& ring;
    Meter& meter;
    U key=0,lastCallback=0,lastFrameEnd=0,conflictUntil=0;
    bool changed=false;
    explicit NativePcmBridge(Ring& config,Meter& m):ring(config),meter(m){}
    bool convert(Block& b){
        meter.slotSkips=ring.rejected.load(memory_order_relaxed);
        if(!b.count||b.count!=ring.pcmChannels||b.count>8||!b.frames||b.frames>2048||
           !b.objects[0].host||!b.qpc||b.qpc>b.captured){++meter.rejected;return false;}
        U id=b.objects[0].host;
        for(unsigned i=0;i<b.count;++i)
            if(b.objects[i].host!=id||b.objects[i].type!=ring.pcmTypes[i]){++meter.rejected;return false;}
        U callback=b.qpc;
        if(key!=id){
            if(key&&callback<lastCallback+hz/2){
                conflictUntil=max(conflictUntil,callback+hz/2);
                ++meter.pcmConflicts;
            }
            key=id;lastFrameEnd=0;changed=true;
        }
        if(callback<=lastCallback||b.frame<lastFrameEnd)return false;
        lastCallback=callback;lastFrameEnd=b.frame+b.frames;
        if(callback<conflictUntil)return false;
        // PCM and objects both retain the original callback entry QPC.
        b.stream=1;
        // Mirror bed(): no fabricated dynamic objects, omit all-zero channels,
        // preserve exact sample bits and apply the sender's current master gain.
        unsigned count=0;
        for(unsigned ch=0;ch<b.count;++ch){
            auto samples=b.pcm+ch*b.frames;uint32_t bits=0;
            for(unsigned i=0;i<b.frames;++i)bits|=samples[i];
            if(!bits)continue;
            b.objects[count]=b.objects[ch];b.objects[count].host=UINT64_MAX;
            b.objects[count].call=sendVolume.bedGain.load();
            if(count!=ch)memmove(b.pcm+count*b.frames,samples,b.frames*4);
            ++count;
        }
        b.count=count;meter.nativePcmBlocks++;
        meter.packetFrames=b.frames;
        meter.pcmAge.add(ns(b.captured)-ns(b.qpc));
        return true;
    }
};
