#pragma once
// Only the pinned native Gum build uses this bootstrap/clock bridge. The wire
// representation, stream 1, channel types and gain semantics remain unchanged.
inline wstring configureNativePcm(Ring& ring,bool objects){
    auto device=Device::current();auto id=Device::identifier(device.Get());
    ComPtr<IAudioClient> audio;
    check(device->Activate(__uuidof(IAudioClient),CLSCTX_ALL,nullptr,(void**)audio.GetAddressOf()));
    WAVEFORMATEX* fmt=nullptr;check(audio->GetMixFormat(&fmt));
    unique_ptr<WAVEFORMATEX,decltype(&CoTaskMemFree)> guard(fmt,CoTaskMemFree);
    unsigned mask=0;bool floating=fmt->wFormatTag==WAVE_FORMAT_IEEE_FLOAT;
    if(fmt->wFormatTag==WAVE_FORMAT_EXTENSIBLE&&fmt->cbSize>=22){
        auto ext=(WAVEFORMATEXTENSIBLE*)fmt;mask=ext->dwChannelMask;floating=ext->SubFormat==KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    }
    require(floating&&fmt->nSamplesPerSec==48000&&fmt->wBitsPerSample==32&&fmt->nChannels<=8,"Native PCM requires 48 kHz Float32, up to 8 channels");
    auto types=layout(fmt->nChannels,mask);
    ring.pcmChannels=unsigned(types.size());copy(types.begin(),types.end(),ring.pcmTypes);
    ring.captureObjects=objects;return id;
}

struct NativePcmBridge {
    struct Reference {U hash=0,qpc=0,frame=0,quantum=0;unsigned frames=0;};
    struct Observation {Reference ref;U key=0,captured=0;};
    array<Reference,32> refs{};
    array<Observation,32> observations{};
    unsigned referenceNext=0,observationNext=0;
    U target=0,candidate=0,lastMatch=UINT64_MAX,matches=0,nextFrame=0;
    int64_t frameOffset=0,quantumOffset=0;
    U anchorFrame=0,anchorQpc=0,lag=0,lastQpc=0,lastSeen=0;
    int64_t clockCorrection=0;
    Ring& ring;
    Meter& meter;
    explicit NativePcmBridge(Ring& config,Meter& m):ring(config),meter(m){}
    U signature(const Block& b)const{
        static constexpr uint32_t zeros[2048]{};
        // Canonical channel order, including absent/silent channels. Per-channel
        // IEEE CRCs cover every sample bit; require three different matching
        // quanta and a consistent frame/time relation before selecting an APO.
        U hash=14695981039346656037ULL;
        for(unsigned ch=0;ch<ring.pcmChannels;++ch){
            auto samples=zeros;
            for(unsigned i=0;i<b.count;++i)if(b.objects[i].type==ring.pcmTypes[ch]){samples=b.pcm+i*b.frames;break;}
            auto checksum=crc(Bytes((const B*)samples,b.frames*4));
            hash=(hash^checksum)*1099511628211ULL;
        }
        return (hash^b.frames)*1099511628211ULL;
    }
    void reference(const Block& b){
        nextFrame=max(nextFrame,b.frame+b.frames);
        if(target||!b.count)return; // All-silent endpoints are intentionally ambiguous.
        uint32_t signal=0;
        for(unsigned i=0;i<b.count*b.frames;++i)signal|=b.pcm[i]&0x7fffffff;
        if(!signal)return;
        auto ref=Reference{signature(b),b.qpc,b.frame,b.quantum,b.frames};
        refs[referenceNext++%refs.size()]=ref;
        for(auto& observation:observations)if(match(observation,ref))break;
    }
    bool match(const Observation& observation,const Reference& ref){
        auto& b=observation.ref;
        if(!target&&observation.key&&ref.hash==b.hash&&ref.frames==b.frames&&ref.qpc<=observation.captured&&observation.captured-ref.qpc<hz/10){
            auto key=observation.key;
            auto offset=int64_t(ref.frame)-int64_t(b.frame);
            if(candidate!=key||frameOffset!=offset){candidate=key;matches=0;lastMatch=UINT64_MAX;}
            if(lastMatch==b.frame)return false;
            lastMatch=b.frame;frameOffset=offset;quantumOffset=int64_t(ref.quantum)-int64_t(b.quantum);
            ++matches;meter.nativePcmMatches=matches;
            if(matches<3)return false;
            target=key;anchorFrame=b.frame;anchorQpc=ref.qpc;lag=observation.captured-ref.qpc;
            lastSeen=now();
            ring.pcmTarget.store(target,memory_order_release);return true;
        }
        return false;
    }
    bool select(const Block& b){
        if(target)return b.objects[0].host==target;
        Observation observation{{signature(b),0,b.frame,b.quantum,b.frames},b.objects[0].host,b.captured};
        observations[observationNext++%observations.size()]=observation;
        for(auto& ref:refs)if(match(observation,ref))return true;
        return false;
    }
    bool convert(Block& b){
        if(!select(b))return false;
        lastSeen=now();
        auto frame=int64_t(b.frame)+frameOffset,quantum=int64_t(b.quantum)+quantumOffset;
        if(frame<0||quantum<0||U(frame)<nextFrame)return false;
        // Retain the calibrated first-sample clock. Follow slow device/QPC drift
        // without relabeling the callback time as the first-sample time.
        auto sampleTicks=[](U frame){return frame/48000*hz+(frame%48000)*hz/48000;};
        int64_t projected=int64_t(anchorQpc)+int64_t(sampleTicks(b.frame))-int64_t(sampleTicks(anchorFrame))+clockCorrection;
        auto observed=int64_t(b.captured)-int64_t(lag);
        auto difference=observed-projected;
        require(abs(difference)<int64_t(hz/10),"Native PCM clock discontinuity; restart listening");
        clockCorrection+=difference/1000;
        projected+=difference/1000;
        require(projected>0&&U(projected)<=b.captured,"Native PCM first-sample clock invalid");
        if(lastQpc)require(U(projected)>lastQpc,"Native PCM clock regressed");
        b.qpc=U(projected);lastQpc=b.qpc;
        b.frame=U(frame);b.quantum=U(quantum);b.stream=1;nextFrame=b.frame+b.frames;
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
