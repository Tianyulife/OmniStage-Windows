"""QPC-backed OST-L2 preflight and generated-audio low-latency test harness."""
import argparse
import hashlib
import json
from pathlib import Path
import threading
import time
import math
import struct

from l2_interfaces import interfaces
from l2_pcap import Pcap
from l2_protocol import BROADCAST, ZERO_SESSION, DISCOVER, frames, control, parse_frame, mac_bytes
from l2_transport import RawServer
from l2_sender import RawRecordWriter
from ost_protocol import HELLO, QUANTUM, END
from sender_latency import LatencyStats


def preflight(device=None):
    candidates = interfaces()
    if not device:
        if len(candidates) != 1:
            raise ValueError('Specify one active Thunderbolt interface')
        device = candidates[0]['device']
    adapter = Pcap(device, include_outbound=True)
    try:
        local = mac_bytes(adapter.interface['mac'])
        packet = next(frames(BROADCAST, local, DISCOVER, ZERO_SESSION, 0,
            control({'protocol': 'OST-L2-PREFLIGHT', 'probe': True})))
        before = time.perf_counter_ns()
        adapter.send(packet)
        injected = time.perf_counter_ns()
        observed = False
        deadline = time.monotonic() + 0.25
        while time.monotonic() < deadline:
            value = adapter.receive(0.01)
            if value:
                try:
                    fragment = parse_frame(value)
                    observed |= fragment.source == local and fragment.payload == parse_frame(packet).payload
                except ValueError:
                    pass
        return dict(protocol='OST-L2/1', interface=adapter.interface, backend=adapter.backend,
                    injected=True, local_capture_observed=observed, ethertype='0x88B5',
                    injection_us=(injected-before)/1000, clock=time.get_clock_info('perf_counter').implementation,
                    remote_delivery_verified=False)
    finally:
        adapter.close()


def server_probe(device, duration, objects):
    server = RawServer(device)
    stop = threading.Event()
    print('Waiting for L2 receiver; generated PCM only, no audiodg capture', flush=True)
    session, _ = server.accept(stop, Path('__unused_l2_probe_stop__'))
    latency = LatencyStats()
    writer = RawRecordWriter(session, None, latency)
    try:
        writer.submit(HELLO, dict(protocol='OST/2', transport_protocol='OST-L2/1',
            transport='thunderbolt-l2', compression='raw', sample_rate=48000, pcm_format='float32-le'))
        pcm = struct.pack('<480f', *[0.125 * math.sin(2 * math.pi * 440 * i / 48000) for i in range(480)]) * objects
        started = time.perf_counter_ns()
        for index in range(int(duration * 100)):
            target = started + index * 10_000_000
            delay = (target - time.perf_counter_ns()) / 1e9
            if delay > 0:
                time.sleep(delay)
            writer.submit(QUANTUM, dict(stream_id='1', quantum=index, frames=480,
                start_frame=index * 480, sample_rate=48000,
                objects=[dict(object_id=str(i), type=1, position=[0, 0, -1],
                    position_known=True, gain=1, gain_known=True, call_gain=1,
                    effective_gain=1, pcm_offset=i*1920, pcm_bytes=1920) for i in range(objects)], events=[]),
                pcm, capture_ns=target, render_ns=target)
        writer.flush()
        snapshot = writer.snapshot()
        writer.submit(END, dict(clean=True, quanta=snapshot['quanta'], pcm_bytes=snapshot['pcm_bytes'],
                                pcm_sha256=snapshot['pcm_sha256']))
        writer.flush()
        return dict(source='generated PCM, not game capture', duration_seconds=duration,
                    objects=objects, **writer.snapshot(), latency_ms=latency.summary())
    finally:
        writer.close()
        server.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--interface')
    parser.add_argument('--server', action='store_true')
    parser.add_argument('--duration', type=float, default=10)
    parser.add_argument('--objects', type=int, choices=range(1, 65), default=32)
    parser.add_argument('--report', default='ost-l2-probe.json')
    args = parser.parse_args()
    if not 0 < args.duration <= 3600:
        parser.error('Invalid duration')
    candidates = interfaces()
    device = args.interface or (candidates[0]['device'] if len(candidates) == 1 else None)
    if device is None:
        parser.error('Specify one active Thunderbolt interface')
    result = server_probe(device, args.duration, args.objects) if args.server else preflight(device)
    Path(args.report).write_text(json.dumps(result, indent=2), encoding='utf-8')
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
