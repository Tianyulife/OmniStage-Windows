"""Default render endpoint shared-mode PCM -> OST static beds. No changes to the spatial renderer."""
import ctypes as c
from ctypes import wintypes as w
import struct
import time
from inspect_audio_sessions import GUID, call, release, ole
from samsung_mute import default_output, mute_output

# WAVEFORMATEXTENSIBLE 0x63f orders back channels before side channels.
TYPES = (2, 4, 8, 16, 128, 256, 32, 64)
P = c.c_void_p


def layout(tag, n, rate, align, bits, mask):
    if rate != 48000 or bits != 32 or align != n*4 or tag not in (3, 65534):
        raise ValueError('默认播放设备需要 48 kHz Float32，当前采样率 %d Hz' % rate)
    layouts = {(1,0):(8,), (1,4):(8,), (2,0):(2,4), (2,3):(2,4),
               (4,0x33):(2,4,128,256), (6,0x3f):(2,4,8,16,128,256),
               (6,0x60f):(2,4,8,16,32,64), (8,0x63f):TYPES}
    if (n,mask) not in layouts:
        raise ValueError(f'不支持的默认设备声道布局 {n} 声道，掩码 {mask:#x}')
    return layouts[n,mask]


def append_bed(item, pcm, interleaved, types=TYPES):
    if len(interleaved) != item['frames'] * 4 * len(types):
        raise ValueError('Invalid PCM size')
    if interleaved == bytes(len(interleaved)):
        return pcm
    samples = memoryview(interleaved).cast('I')
    silence = bytes(item['frames'] * 4)
    parts = [pcm]
    offset = len(pcm)
    for index, kind in enumerate(types):
        block = samples[index::len(types)].tobytes()
        if block == silence:
            continue
        if len(item['objects']) >= 64:
            raise ValueError('Combined audio exceeds OST object limit')
        item['objects'].append(dict(source_host='18446744073709551615',
            source_id=index, type=kind, flags=2, xyz_update=None,
            gain_update=1.0, call_gain=1.0, pcm_offset=offset,
            pcm_bytes=len(block), pcm_null=False))
        parts.append(block)
        offset += len(block)
    return b''.join(parts)


class DefaultBed:
    def __init__(self, status):
        self.status = status
        self.client, self.reader, self.device = P(), P(), P()
        self.started = False
        self.pending = bytearray()
        self.stream = None
        self.check_at = 0
        self.head = self.phase = self.last_tick = None
        self.closed = False
        ole.CoInitializeEx(None, 0)
        e,d,fmt = P(),P(),P()
        try:
            endpoint, name = default_output()
            self.endpoint = endpoint
            ole.CoCreateInstance(c.byref(GUID('bcde0395-e52f-467c-8e3d-c4579291692e')), None, 23,
                c.byref(GUID('a95664d2-9614-4f35-a746-de8db63617e6')), c.byref(e))
            call(e,5,[c.c_wchar_p,P],endpoint,c.byref(d))
            call(d,3,[P,w.DWORD,P,P],c.byref(GUID('1cb9ad4c-dbfa-4c32-b178-c2f568a703b2')),23,None,c.byref(self.client))
            call(self.client,8,[P],c.byref(fmt))
            tag,n,rate,_,align,bits,extra=struct.unpack('<HHIIHHH',c.string_at(fmt,18))
            mask = 0
            if tag == 65534:
                if extra < 22:
                    raise ValueError('Invalid WAVEFORMATEXTENSIBLE')
                raw = c.string_at(fmt,40)
                if raw[24:] != bytes(GUID('00000003-0000-0010-8000-00aa00389b71')):
                    raise ValueError('默认播放设备需要 Float32 混音格式')
                mask = struct.unpack_from('<I',raw,20)[0]
            self.types = layout(tag,n,rate,align,bits,mask)
            self.stride = align
            call(self.client,3,[c.c_int,w.DWORD,c.c_longlong,c.c_longlong,P,P],0,0x20000,1000000,0,fmt,None)
            call(self.client,14,[P,P],c.byref(GUID('c8adbd64-e71e-48a0-a4de-185c395cd317')),c.byref(self.reader))
            call(self.client,10,[])
            self.started=True
            mute_output(d)
            self.device, d = d, P()
            status.update(output_muted=True,output_name=name,output_channels=n,bed_pending_frames=0)
            for key in ('bed_blocks','spatial_blocks','bed_gap_frames','bed_drop_frames','bed_discontinuities','output_switches','bed_time_resets','bed_bad_timestamps','bed_owner_changes','bed_secondary_quanta'):
                status.setdefault(key,0)
            self.check_at = time.monotonic()+1
        except Exception:
            self.close()
            raise
        finally:
            if fmt: ole.CoTaskMemFree(fmt)
            release(d)
            release(e)

    def refresh(self):
        if time.monotonic() < self.check_at:
            return self
        endpoint, _ = default_output()
        if endpoint != self.endpoint:
            return self.reopen()
        mute_output(self.device)
        self.check_at = time.monotonic()+1
        return self

    def reopen(self):
        self.close()
        replacement = DefaultBed(self.status)
        self.status['output_switches'] += 1
        return replacement

    def read(self):
        for _ in range(16):
            count=w.UINT()
            call(self.reader,5,[P],c.byref(count))
            if not count.value:
                break
            stamp=c.c_uint64()
            data,flags,pos=P(),w.DWORD(),c.c_uint64()
            call(self.reader,3,[P]*5,c.byref(data),c.byref(count),c.byref(flags),c.byref(pos),c.byref(stamp))
            try:
                length = count.value*self.stride
                payload = bytes(length) if flags.value & 2 or not data else c.string_at(data,length)
                self.push(payload, stamp.value, flags.value)
            finally:
                call(self.reader,4,[w.UINT],count.value)

    def reset_queue(self):
        self.pending.clear()
        self.head = self.phase = None
        self.status['bed_pending_frames'] = 0

    def push(self, payload, stamp, flags):
        # WASAPI QPC units are 100 ns. MAT device positions use a different rate.
        if flags & 1 and self.head is not None:
            self.status['bed_discontinuities'] += 1
            self.reset_queue()
        if not stamp or flags & 4:
            self.status['bed_bad_timestamps'] += 1
        else:
            observed = round(stamp * 48000 / 10_000_000)
            buffered = len(self.pending) // self.stride
            if self.head is None:
                self.head = observed - buffered
            elif abs(observed - self.head - buffered) > 240:
                self.status['bed_time_resets'] += 1
                self.status['bed_drop_frames'] += buffered
                self.reset_queue()
                self.head = observed
        self.pending.extend(payload)

    def discard(self, frames):
        del self.pending[:frames*self.stride]
        self.status['bed_drop_frames'] += frames
        if self.head is not None:
            self.head += frames

    def aligned(self, frames, tick):
        # Calibrate fixed loopback delay, then correct whole periods only.
        queued = len(self.pending)//self.stride
        if queued > frames*3:
            self.discard(queued-frames*3)
            queued = frames*3
        if self.head is not None and queued:
            if self.phase is None:
                skip = (max(0,queued-frames)//frames)*frames
                self.discard(skip)
                queued -= skip
                self.phase = tick-self.head
            error = tick-self.phase-self.head
            if error >= frames and queued >= frames*2:
                skip = min(error//frames, queued//frames-1)*frames
                self.discard(skip)
                queued -= skip
                error -= skip
            if abs(error) > frames*3:
                self.phase = tick-self.head
                self.status['bed_time_resets'] += 1
                error = 0
            self.status['bed_sync_error_ms'] = round(error/48,3)
            if error <= -frames:
                self.status['bed_gap_frames'] += frames
                self.status['bed_pending_frames'] = queued
                return None
        take = min(frames,queued)
        block = self.pending[:take*self.stride]
        del self.pending[:take*self.stride]
        if self.head is not None:
            self.head += take
        self.status['bed_gap_frames'] += frames-take
        self.status['bed_pending_frames'] = queued-take
        if not take:
            return None
        block.extend(bytes((frames-take)*self.stride))
        return block

    def retire(self, stream):
        if self.stream == stream:
            self.stream = self.last_tick = None
            self.reset_queue()

    def merge(self,item,pcm):
        tick = int(item['qpc'])*48000//int(self.status['qpc_frequency'])
        frames = item['frames']
        stream = item['stream_id']
        before = len(item['objects'])
        if self.stream is not None and stream != self.stream:
            # Keep the shared mix on just one live stream.
            if tick-self.last_tick < max(1440,frames*3):
                self.status['bed_secondary_quanta'] += 1
                self.status['spatial_blocks'] += before
                return pcm
            self.status['bed_owner_changes'] += 1
            self.reset_queue()
        self.stream, self.last_tick = stream, tick
        self.read()
        self.status['spatial_blocks'] += before
        block = self.aligned(frames,tick)
        if block is None:
            return pcm
        result = append_bed(item,pcm,block,self.types)
        self.status['bed_blocks'] += len(item['objects'])-before
        return result

    def close(self):
        if self.closed:
            return
        self.closed=True
        try:
            if self.started:
                try:
                    call(self.client,11,[])
                except OSError as exc:
                    if str(exc) != '0x88890004':
                        raise
        finally:
            release(self.device)
            release(self.reader)
            release(self.client)
            ole.CoUninitialize()


class OutputManager:
    def __init__(self, status):
        self.status = status
        self.current = None
        self.next_try = 0
        self.since = None
        status.update(output_recoveries=0, output_retries=0, output_recovering=False)
        self.refresh()

    def close(self):
        old, self.current = self.current, None
        if old is not None:
            old.close()

    def offline(self, exc):
        if str(exc).lower() not in {'0x88890004','0x88890010','0x8889000f',
                                    '0x80070490','0x88890026','0x80010108'}:
            raise exc
        try:
            self.close()
        except OSError:
            pass
        now = time.monotonic()
        if self.since is None:
            self.since = now
        if now-self.since >= 15:
            raise RuntimeError('默认设备已失效 15 秒，请检查音频输出并重新连接') from exc
        self.status.update(output_recovering=True, output_error=str(exc),
                           output_muted=None, bed_pending_frames=0)
        self.status['output_retries'] += 1
        self.next_try = now + min(1.0,0.15+(now-self.since)*0.1)

    def refresh(self):
        if self.current is None and time.monotonic() < self.next_try:
            return
        try:
            if self.current is None:
                self.current = DefaultBed(self.status)
                if self.since is not None:
                    self.status['output_recoveries'] += 1
                    self.since = None
                    self.status.update(output_recovering=False, output_error=None)
            else:
                self.current = self.current.refresh()
        except OSError as exc:
            self.offline(exc)

    def retire(self, stream):
        if self.current:
            self.current.retire(stream)

    def merge(self, item, pcm):
        if self.current:
            try:
                return self.current.merge(item,pcm)
            except OSError as exc:
                self.offline(exc)
        self.status['spatial_blocks'] = self.status.get('spatial_blocks',0)+len(item['objects'])
        return pcm
