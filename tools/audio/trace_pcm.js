// Diagnostic only: never modifies an audio buffer, volume or engine setting.
// Private offsets are accepted only with the exact image checked by the host.
const config = __CONFIG__;
const engine = Process.getModuleByName('audioeng.dll');
const started = Date.now();
const listeners = [];
const groups = new Map();
let phase = 'browser';
let stopped = false;
const fingerprints = [];
const qpcMemory = Memory.alloc(8);
const qpc = new NativeFunction(Module.getGlobalExportByName('QueryPerformanceCounter'), 'int', ['pointer'], {scheduling: 'exclusive'});
const hashModule = new CModule(`
    unsigned int hash_chunks(const unsigned char *input, unsigned int frames,
            unsigned int channels, unsigned int *out) {
        unsigned int count = frames / 16, size = 16 * channels * 4;
        for (unsigned int i = 0; i < count; ++i) {
            unsigned int h = 2166136261u;
            for (unsigned int j = 0; j < size; ++j) h = (h ^ input[i * size + j]) * 16777619u;
            out[i] = h;
        }
        return count;
    }
`);
const hashChunks = new NativeFunction(hashModule.hash_chunks, 'uint', ['pointer', 'uint', 'uint', 'pointer'], {scheduling: 'exclusive'});
const hashMemory = Memory.alloc(8192 / 16 * 4);

function location(address) {
    const module = Process.findModuleByAddress(address);
    return module ? module.name + '+' + address.sub(module.base) : address.toString();
}
function format(self, spatial) {
    // Spatial renderer's input cache uses a different field order. Its output
    // may be an encoded transport and must not be interpreted with this format.
    if (spatial) return {channels: self.add(0xf4).readU32(), bytes: self.add(0xf8).readU32(), rate: null};
    return {channels: self.add(0x48).readU32(), bytes: self.add(0x4c).readU32(),
        bits: self.add(0x50).readU32(), rate: self.add(0x54).readFloat()};
}
function observe(group, connections, count, side, fmt) {
    if (count < 1 || count > 64 || connections.isNull()) return;
    // Mixer APO has one input and several outputs. Other candidates usually
    // have one of each. Inspect every connection, rather than assuming [0].
    for (let i = 0; i < count; i++) {
        const prop = connections.add(i * Process.pointerSize).readPointer();
        if (prop.isNull()) continue;
        const frames = prop.add(8).readU32();
        const flags = prop.add(12).readU32();
        const key = side + ':' + i;
        let s = group.connections[key];
        if (!s) s = group.connections[key] = {calls: 0, frames: {}, flags: {}, sampled: 0,
            nonzero: 0, peak: 0, rms_max: 0, signatures: {}, buffers: []};
        s.calls++;
        s.frames[frames] = (s.frames[frames] || 0) + 1;
        s.flags[flags] = (s.flags[flags] || 0) + 1;
        const sig = prop.add(16).readU32().toString(16);
        s.signatures[sig] = (s.signatures[sig] || 0) + 1;
        const buffer = prop.readPointer();
        if (s.buffers.length < 4 && !s.buffers.includes(buffer.toString())) s.buffers.push(buffer.toString());
        if (config.fingerprints && (!config.input_only || side === 'input') && flags === 1 && frames >= 16 && frames <= 8192 &&
                fmt.bytes === 4 && fmt.channels >= 1 && fmt.channels <= 64 && !buffer.isNull() &&
                fingerprints.length < 40000) {
            qpc(qpcMemory);
            const stamp = qpcMemory.readU64().toString();
            const count = hashChunks(buffer, frames, fmt.channels, hashMemory);
            fingerprints.push({phase, target: group.target, self: group.self, side, connection: i,
                qpc: stamp, frames, channels: fmt.channels,
                hashes: Array.from(new Uint32Array(hashMemory.readByteArray(count * 4)))});
        }
        if (flags !== 1 || frames < 1 || frames > 8192 || fmt.bytes !== 4 ||
            fmt.channels < 1 || fmt.channels > 64 || buffer.isNull() || s.calls % 10 !== 1) continue;
        const values = new Float32Array(buffer.readByteArray(Math.min(frames, 64) * fmt.channels * 4));
        let peak = 0, sum = 0;
        for (const value of values) {
            if (!Number.isFinite(value)) { s.nonfinite = (s.nonfinite || 0) + 1; return; }
            peak = Math.max(peak, Math.abs(value)); sum += value * value;
        }
        s.sampled++;
        if (peak > 0) s.nonzero++;
        s.peak = Math.max(s.peak, peak);
        s.rms_max = Math.max(s.rms_max, Math.sqrt(sum / values.length));
    }
}
for (const target of config.targets) {
    const address = engine.base.add(target.rva);
    const actual = Array.from(new Uint8Array(address.readByteArray(16)));
    if (actual.some((value, i) => value !== target.bytes[i])) throw new Error('Entry changed: ' + target.name);
    listeners.push(Interceptor.attach(address, {
        onEnter(args) {
            this.group = null;
            try {
                const self = args[0];
                const key = phase + ':' + target.name + ':' + self;
                let group = groups.get(key);
                if (!group) {
                    if (groups.size >= 256) return;
                    group = {phase, target: target.name, rva: target.rva, self: self.toString(),
                        format: format(self, target.spatial), calls: 0, connections: {}, errors: 0,
                        caller: location(this.returnAddress),
                        stack: Thread.backtrace(this.context, Backtracer.ACCURATE).slice(0, 12).map(location)};
                    groups.set(key, group);
                }
                group.calls++;
                this.group = group;
                this.outputs = args[4];
                this.outputCount = args[3].toUInt32();
                this.outputFormat = target.spatial ? {bytes: 0, channels: 0} : group.format;
                observe(group, args[2], args[1].toUInt32(), 'input', group.format);
            } catch (e) { if (this.group) this.group.errors++; }
        },
        onLeave() {
            if (!this.group) return;
            try { observe(this.group, this.outputs, this.outputCount, 'output', this.outputFormat); }
            catch (e) { this.group.errors++; }
        }
    }));
}
function finish() {
    if (!stopped) {
        stopped = true;
        for (const listener of listeners) listener.detach();
        Interceptor.flush();
    }
    return {elapsed_ms: Date.now() - started, groups: Array.from(groups.values()),
        target_names: config.targets.map(t => t.name), detached: stopped, fingerprints};
}
rpc.exports = {phase(value) { phase = value; }, finish};
setTimeout(() => { const result = finish(); send({event: 'watchdog', result}); }, config.timeout_ms);
send({event: 'ready', pid: Process.id, engine_base: engine.base.toString(),
    capture_loaded: Process.enumerateModules().some(m => m.name.toLowerCase() === 'ost-capture.dll')});
