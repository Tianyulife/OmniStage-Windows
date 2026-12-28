// config is injected by spatial_sender.py after the exact local image is checked.
const engine = Process.getModuleByName('audioeng.dll');
const addresses = new Map(config.targets.map(t => [t.name, engine.base.add(parseInt(t.rva, 16))]));
const passes = new Map();
const domains = new Map();
const busy = new Set();
let running = true;
let failure = null;
let nextDomain = 1;
let inflight = 0;
let inflightBytes = 0;
let inflightHighWater = 0;
let shedQuanta = 0;
let shedMode = false;
const recoverySlots = config.recovery_slots || 0;
const creditSizes = [];
let quanta = 0;
let submissions = 0;
const counter = Memory.alloc(8);
const qpc = new NativeFunction(Process.getModuleByName('kernel32.dll')
    .getExportByName('QueryPerformanceCounter'), 'int', ['pointer']);
const qpf = new NativeFunction(Process.getModuleByName('kernel32.dll')
    .getExportByName('QueryPerformanceFrequency'), 'int', ['pointer']);
qpf(counter);
const frequency = counter.readS64().toString();

function now() {
    qpc(counter);
    return counter.readS64().toString();
}

function fail(error) {
    if (failure !== null) return;
    failure = String(error);
    running = false;
    send({kind: 'fatal', error: failure});
}

function publish(metadata, data) {
    if (failure !== null) return;
    const bytes = data ? data.byteLength : 0;
    if (inflight >= config.max_inflight + recoverySlots || inflightBytes + bytes > config.max_capture_bytes) {
        fail('Capture queue exceeded its bounded capacity');
        return;
    }
    inflight++;
    inflightBytes += bytes;
    creditSizes.push(bytes);
    inflightHighWater = Math.max(inflightHighWater, inflight);
    send(metadata, data);
}

// Private IPC only. OST on the wire still uses complete objects and raw Float32.
function publishPeriod(pass) {
    if (shedMode && inflight <= 8) shedMode = false;
    if (recoverySlots && (inflight >= config.max_inflight ||
        inflightBytes + pass.bytes > config.max_capture_bytes)) shedMode = true;
    const item = {kind:'quantum', stream_id:pass.domain.id,
        quantum:pass.domain.quantum++, start_frame:pass.domain.frame,
        frames:pass.frames, qpc:pass.qpc};
    let data;
    if (config.compact_ipc) {
        item.rows = pass.objects.map(o => [o.source_host, o.source_id, o.type, o.flags,
            o.xyz_update, o.gain_update, o.call_gain, o.pcm_null]);
    } else item.objects = pass.objects;
    if (shedMode) {
        item.state_only = true;
        shedQuanta++;
    } else if (pass.chunks.length === 1) {
        data = pass.chunks[0];
    } else if (pass.chunks.length) {
        const payload = new Uint8Array(pass.chunks.length * pass.frames * 4);
        let offset = 0;
        for (const chunk of pass.chunks) {
            payload.set(new Uint8Array(chunk), offset);
            offset += chunk.byteLength;
        }
        data = payload.buffer;
    }
    item.capture_qpc = now();
    publish(item, data);
}

function acknowledge() {
    recv('ack', message => {
        if (!Number.isInteger(message.count) || message.count < 1 || message.count > inflight) {
            fail('Invalid capture acknowledgement');
        } else {
            for (let index = 0; index < message.count; index++) inflightBytes -= creditSizes.shift();
            inflight -= message.count;
        }
        acknowledge();
    });
}
acknowledge();

for (const target of config.targets) {
    const actual = new Uint8Array(addresses.get(target.name).readByteArray(16));
    if (!target.bytes.every((b, i) => actual[i] === b)) {
        throw new Error('Hook entry bytes changed: ' + target.name);
    }
}

function find(prefix) {
    return config.targets.filter(t => t.name.startsWith(prefix));
}

const submitAddresses = find('?SetAudioObject@').map(t => addresses.get(t.name).toString());
const seen = new Set();
function hook(target, callbacks) {
    const address = addresses.get(target.name);
    if (seen.has(address.toString())) return;
    seen.add(address.toString());
    Interceptor.attach(address, callbacks);
}

for (const target of find('?Process@MainPluginRenderer@')) hook(target, {
    onEnter(args) {
        this.pass = null;
        if (!running) return;
        try {
            const thread = Process.getCurrentThreadId();
            if (passes.has(thread)) throw new Error('Nested renderer pass');
            const encoder = args[0].add(8).readPointer();
            const table = encoder.readPointer();
            if (!submitAddresses.includes(table.add(2 * Process.pointerSize).readPointer().toString())) {
                throw new Error('Unsupported spatial renderer wrapper');
            }
            if (args[1].toUInt32() !== 1 || args[2].isNull()) {
                throw new Error('Unsupported renderer input layout');
            }
            const connection = args[2].readPointer();
            const frames = connection.add(8).readU32();
            if (frames < 1 || frames > 2048) throw new Error('Unsupported frame count');
            const key = encoder.toString();
            if (busy.has(key)) throw new Error('Overlapping passes for one encoder');
            let domain = domains.get(key);
            if (!domain) {
                if (domains.size >= 8) throw new Error('Too many renderer domains');
                domain = {id: String(nextDomain++), frame: 0, quantum: 0};
                domains.set(key, domain);
                publish({kind: 'stream', event: 'begin', stream_id: domain.id,
                         reason: 'observed', qpc: now()});
            }
            const pass = {thread, key, domain, frames, qpc: now(), objects: [],
                          chunks: [], bytes: 0, processed: false, inside: false};
            passes.set(thread, pass);
            busy.add(key);
            this.pass = pass;
        } catch (error) { fail(error); }
    },
    onLeave() {
        const pass = this.pass;
        if (!pass) return;
        try {
            if (!pass.processed || pass.inside) throw new Error('Incomplete renderer pass');
            if (failure === null) {
                publishPeriod(pass);
                pass.domain.frame += pass.frames;
                quanta++;
            }
        } catch (error) { fail(error); }
        finally {
            passes.delete(pass.thread);
            busy.delete(pass.key);
        }
    }
});

for (const target of find('?SetAudioObject@')) hook(target, {
    onEnter(args) {
        this.pass = null;
        if (failure !== null) return;
        const pass = passes.get(Process.getCurrentThreadId());
        if (!pass) {
            if (running) fail('Object submission outside a bound renderer pass');
            return;
        }
        try {
            if (pass.inside || pass.processed || pass.key !== args[0].toString()) {
                throw new Error('Unexpected object submission order');
            }
            const frames = args[4].toUInt32();
            if (frames !== pass.frames || pass.objects.length >= 64) {
                throw new Error('Partial or oversized object quantum');
            }
            const properties = args[2];
            const gain = this.context.rsp.add(0x30).readFloat();
            const flags = properties.add(12).readU32();
            const type = properties.add(8).readU32();
            if (flags & ~15 || type < 1 || (type & (type - 1))) {
                throw new Error('Unsupported object properties ' + JSON.stringify({
                    type, flags, unknown_flags: (flags & ~15) >>> 0,
                    invalid_type: type < 1 || (type & (type - 1)) !== 0,
                    stream: pass.domain.id, quantum: pass.domain.quantum,
                    frames, previous_types: pass.objects.map(o => o.type),
                    pcm_null: args[3].isNull()
                }));
            }
            const xyz = [16, 20, 24].map(offset => properties.add(offset).readFloat());
            const volume = properties.add(28).readFloat();
            if (!Number.isFinite(gain) || ((flags & 2) && !Number.isFinite(volume)) ||
                ((flags & 4) && !xyz.every(Number.isFinite))) {
                throw new Error('Nonfinite object properties');
            }
            this.object = {
                source_host: args[1].add(4).readU64().toString(),
                source_id: properties.readU32(), type, flags,
                xyz_update: (flags & 4) ? xyz : null,
                gain_update: (flags & 2) ? volume : null,
                call_gain: gain, pcm_offset: pass.bytes, pcm_bytes: frames * 4,
                pcm_null: args[3].isNull()
            };
            this.pcm = this.object.pcm_null ? (config.compact_ipc ? null : new Uint8Array(frames * 4).buffer) :
                args[3].readByteArray(frames * 4);
            pass.inside = true;
            this.pass = pass;
        } catch (error) { fail(error); }
    },
    onLeave(result) {
        if (!this.pass) return;
        const pass = this.pass;
        pass.inside = false;
        if (result.toInt32() !== 0) {
            fail('Object submission failed: ' + result);
            return;
        }
        pass.objects.push(this.object);
        if (this.pcm !== null) pass.chunks.push(this.pcm);
        pass.bytes += this.object.pcm_bytes;
        submissions++;
    }
});

for (const target of find('?SetAudioObjectWithMetadataReader@')) hook(target, {
    onEnter() {
        if (passes.has(Process.getCurrentThreadId())) fail('Extended object metadata is unsupported');
    }
});

for (const target of find('?Process@').filter(t => t.name.includes('AsarEncoderWrapper@'))) hook(target, {
    onEnter(args) {
        this.pass = passes.get(Process.getCurrentThreadId());
        if (!this.pass) return;
        const pass = this.pass;
        if (pass.processed || pass.inside || pass.key !== args[0].toString() ||
            args[1].toUInt32() !== pass.frames) fail('Unexpected encoder processing order');
    },
    onLeave(result) {
        if (!this.pass) return;
        this.pass.processed = true;
        if (result.toInt32() !== 0) fail('Encoder process failed: ' + result);
    }
});

for (const target of config.targets.filter(t => t.name.startsWith('?Reset@') ||
                                               t.name.startsWith('??_G'))) hook(target, {
    onEnter(args) {
        const key = args[0].toString();
        const domain = domains.get(key);
        if (!domain) return;
        if (busy.has(key)) {
            fail('Encoder retired during its render pass');
            return;
        }
        publish({kind: 'stream', event: 'end', stream_id: domain.id,
                 reason: target.name.startsWith('?Reset@') ? 'reset' : 'destroy', qpc: now()});
        domains.delete(key);
    }
});

Interceptor.flush();
rpc.exports = {
    stop() { running = false; return passes.size; },
    status() { return {running, failure, inflight, inflight_bytes: inflightBytes,
                      inflight_high_water: inflightHighWater, shed_quanta:shedQuanta,
                      quanta, submissions, active_passes: passes.size}; }
};
send({kind: 'ready', qpc_frequency: frequency, hooks: seen.size});
