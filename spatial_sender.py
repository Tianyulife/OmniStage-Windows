"""OST Windows spatial-object LAN sender. See OST_PROTOCOL.md."""
import argparse
import ctypes
import hashlib
import json
import math
from pathlib import Path
import queue
import socket
import struct
import subprocess
import sys
import threading
import time
import uuid

from probe_spatial_engine import ROOT, debug_privilege, targets, frida
from sender_latency import AudioScheduling, LatencyStats, StatusWriter, qpc_clock
from ost_protocol import PORT, PROTOCOL, HELLO, QUANTUM, END, ERROR, HEARTBEAT, STREAM_EVENT, RecordCodec
from ost_pairing import lan_address, load_identity
from ost_discovery import Discovery, network_interfaces, transport_for_address
from tcp_sender import (TcpRecordWriter, AGE_LIMIT_MS, CAPTURE_TARGET_MS,
                        RECOVERY_LIMIT_MS, CAPTURE_AGE_LIMIT_MS, NO_PROGRESS_LIMIT_MS)
from capture_credit import CaptureCredits
from l2_transport import RawServer
from l2_sender import RawRecordWriter

CAPTURE_RECORD_LIMIT = 64
CAPTURE_BYTE_LIMIT = 8 * 1024 * 1024
RECOVERY_SLOTS = 256


def unpack_period(item, pcm, state_only=False):
    """Expand private IPC rows once, before applying OST object state."""
    rows = item.pop('rows', None)
    if rows is None:
        return pcm
    if len(rows) > 64 or not 1 <= item['frames'] <= 2048:
        raise ValueError('Invalid IPC dimensions')
    width = item['frames'] * 4
    objects = []
    item['objects'] = objects
    nulls = 0
    for index, row in enumerate(rows):
        host, source, kind, flags, xyz, gain, call_gain, silent = row
        nulls += bool(silent)
        objects.append(dict(source_host=host, source_id=source, type=kind, flags=flags,
                            xyz_update=xyz, gain_update=gain, call_gain=call_gain,
                            pcm_null=silent, pcm_offset=index*width, pcm_bytes=width))
    if state_only:
        return b''
    if len(pcm) != (len(rows)-nulls)*width:
        raise ValueError('Truncated IPC audio')
    if not nulls:
        return pcm
    if nulls == len(rows):
        return bytes(width*nulls)
    source = memoryview(pcm)
    zero = bytes(width)
    chunks = iter(source[i:i+width] for i in range(0,len(pcm),width))
    return b''.join(zero if o['pcm_null'] else next(chunks) for o in objects)


class ObjectState:
    def __init__(self):
        self.streams = {}
        self.next_id = 1

    def retire(self, stream_id):
        self.streams.pop(stream_id, None)

    def quantum(self, metadata, pcm, *, state_only=False):
        states = self.streams.setdefault(metadata['stream_id'], {})
        events = []
        expected_offset = 0
        keys = set()
        for obj in metadata['objects']:
            key = (obj['source_host'], obj['source_id'], obj['type'])
            if key in keys:
                raise ValueError('Duplicate object within one quantum')
            keys.add(key)
            if obj['pcm_offset'] != expected_offset or obj['pcm_bytes'] != metadata['frames'] * 4:
                raise ValueError('Invalid object PCM offsets')
            expected_offset += obj['pcm_bytes']
            flags = obj['flags']
            state = states.get(key)
            if state is None or flags & 1:
                if state is not None:
                    events.append({'event': 'object_end', 'object_id': state['id'], 'reason': 'recreated'})
                if len(states) >= 4096:
                    raise ValueError('Object-state capacity exceeded')
                state = {'id': str(self.next_id), 'position': None, 'gain': None}
                self.next_id += 1
                states[key] = state
                events.append({'event': 'object_begin', 'object_id': state['id'],
                               'reason': 'created' if flags & 1 else 'observed'})
            if flags & 1:
                state.update(position=[0.0, 0.0, 0.0], gain=1.0)
            if flags & 2:
                state['gain'] = obj['gain_update']
            if flags & 4:
                state['position'] = obj['xyz_update']
            obj['object_id'] = state['id']
            obj['position'] = state['position'] if obj['type'] == 1 else None
            obj['position_known'] = obj['type'] != 1 or state['position'] is not None
            obj['gain'] = state['gain']
            obj['gain_known'] = state['gain'] is not None
            obj['effective_gain'] = None if state['gain'] is None else state['gain'] * obj['call_gain']
            obj['end_after_block'] = bool(flags & 8)
            if flags & 8:
                events.append({'event': 'object_end', 'object_id': state['id'], 'reason': 'source_end'})
                del states[key]
        if not state_only and expected_offset != len(pcm):
            raise ValueError('PCM payload length mismatch')
        metadata['events'] = events
        return metadata


def audio_pid(explicit):
    command = "@(Get-Process audiodg -ErrorAction Stop | Select-Object -ExpandProperty Id) | ConvertTo-Json -Compress"
    output = subprocess.run(['powershell.exe', '-NoProfile', '-Command', command],
                            capture_output=True, text=True, timeout=15, check=True,
                            creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0)).stdout
    found = json.loads(output)
    found = found if isinstance(found, list) else [found]
    if explicit is not None:
        if explicit not in found:
            raise ValueError('Specified PID is not an active audiodg process')
        return explicit
    if len(found) != 1:
        raise ValueError(f'Found multiple audiodg processes {found}; select one with --pid')
    return found[0]


def verification_client(address, report, stop, stall_ms=0, identity=None):
    connection = None
    try:
        deadline = time.monotonic() + 15
        while connection is None:
            try:
                connection = socket.create_connection(address, timeout=1)
            except OSError:
                if time.monotonic() >= deadline:
                    raise TimeoutError('Self-test could not connect')
                time.sleep(0.1)
        connection.settimeout(15)
        codec = RecordCodec()
        sequence = 0
        digest = hashlib.sha256()
        digest_pending = bytearray()
        frames = {}
        latency = LatencyStats()
        source_ns = qpc_clock()
        objects = set()
        report.update(records=0, quanta=0, object_blocks=0, pcm_bytes=0,
                      nonzero_blocks=0, dynamic_blocks=0, positioned_dynamic_blocks=0)
        last_stall = time.monotonic()
        while True:
            if stall_ms and time.monotonic() - last_stall >= 1:
                time.sleep(stall_ms / 1000)
                last_stall = time.monotonic()
            kind, number, metadata, pcm = codec.receive(connection)
            if number != sequence:
                raise ValueError('Record sequence gap')
            if sequence == 0 and kind != HELLO:
                raise ValueError('Missing HELLO')
            sequence += 1
            report['records'] += 1
            if kind == QUANTUM:
                latency.add('capture_to_client_ms',
                            (time.perf_counter_ns() - source_ns(metadata.get('capture_qpc', metadata['qpc']))) / 1e6)
                stream = metadata['stream_id']
                if metadata['start_frame'] != frames.get(stream, 0):
                    raise ValueError('Audio frame discontinuity')
                frames[stream] = metadata['start_frame'] + metadata['frames']
                silence = bytes(metadata['frames'] * 4)
                for event in metadata['events']:
                    if event['event'] == 'object_begin':
                        objects.add(event['object_id'])
                offset = 0
                for obj in metadata['objects']:
                    if obj['object_id'] not in objects:
                        raise ValueError('Object audio before lifecycle discovery')
                    if obj['pcm_offset'] != offset or obj['pcm_bytes'] != metadata['frames'] * 4:
                        raise ValueError('Object payload mismatch')
                    block = pcm[offset:offset + obj['pcm_bytes']]
                    if report['quanta'] % 100 == 0:
                        values = struct.unpack('<' + 'f' * metadata['frames'], block)
                        if not all(math.isfinite(value) for value in values):
                            raise ValueError('Nonfinite captured PCM')
                    report['nonzero_blocks'] += block != silence
                    report['dynamic_blocks'] += obj['type'] == 1
                    report['positioned_dynamic_blocks'] += obj['type'] == 1 and obj['position_known']
                    offset += len(block)
                if offset != len(pcm):
                    raise ValueError('Unexpected trailing PCM')
                for event in metadata['events']:
                    if event['event'] == 'object_end':
                        objects.discard(event['object_id'])
                digest_pending.extend(pcm)
                if len(digest_pending) >= 1048576:
                    digest.update(digest_pending)
                    digest_pending.clear()
                report['quanta'] += 1
                report['object_blocks'] += len(metadata['objects'])
                report['pcm_bytes'] += len(pcm)
            elif kind == ERROR:
                raise RuntimeError(metadata['error'])
            elif kind == END:
                digest.update(digest_pending)
                report['sha256_pcm'] = digest.hexdigest()
                report['match'] = (metadata['pcm_sha256'] == digest.hexdigest() and
                                   metadata['quanta'] == report['quanta'] and
                                   metadata['pcm_bytes'] == report['pcm_bytes'])
                report['clean_end'] = metadata['clean']
                report['latency_ms'] = latency.summary()
                return
    except Exception as error:
        report['error'] = str(error)
        stop.set()
    finally:
        if connection is not None:
            connection.close()


def run(args):
    raw_l2 = getattr(args, 'transport', 'l2') == 'l2'
    status_path = Path(args.status).resolve()
    stop_path = status_path.with_suffix('.stop')
    stop = getattr(args, 'stop_event', None) or threading.Event()
    engine_detached = threading.Event()
    identity = load_identity(Path(getattr(args, 'identity', status_path.parent / 'ost-identity.json')))
    interfaces = [] if raw_l2 else network_interfaces()
    codec = discovery = writer = acknowledger = None
    messages = queue.Queue(maxsize=CAPTURE_RECORD_LIMIT + (RECOVERY_SLOTS if raw_l2 else 0))
    capture_lock = threading.Lock()
    capture_bytes = 0
    latency = LatencyStats()
    source_ns = qpc_clock()
    verification = {}
    state = ObjectState()
    bed = None
    session = script = connection = server = None
    verifier = None
    scheduling = None
    bound = False
    status = {'session_id': str(uuid.uuid4()), 'state': 'starting', 'port': args.port,
              'bind': args.bind, 'sender_pid': __import__('os').getpid(),
              'quanta': 0, 'object_blocks': 0, 'pcm_bytes': 0, 'network_bytes': 0,
              'sample_rate': args.sample_rate, 'format': 'mono-float32-le',
              'low_latency': True, 'queue_high_water': 0,
              'silent_objects_omitted': 0, 'pcm_bytes_avoided': 0}
    status.update(protocol=PROTOCOL, pairing='none', authenticated=False, lan_only=True, tcp_pipeline=True,
                  sender_queue_limit_ms=RECOVERY_LIMIT_MS, sender_queue_target_ms=AGE_LIMIT_MS,
                  no_progress_limit_ms=NO_PROGRESS_LIMIT_MS, capture_record_limit=CAPTURE_RECORD_LIMIT,
                  capture_byte_limit=CAPTURE_BYTE_LIMIT, capture_pending_bytes=0,
                  capture_bytes_high_water=0, capture_acknowledgements=0,
                  capture_age_limit_ms=CAPTURE_AGE_LIMIT_MS)
    if raw_l2:
        status.update(ipc_skipped=0, ipc_recoveries=0, ipc_recovering=False,
                      ipc_metadata_slots=RECOVERY_SLOTS, ipc_null_bytes_saved=0)
        status.update(protocol='OST-L2/1', record_protocol=PROTOCOL, tcp_pipeline=False,
            transport='thunderbolt-l2', compression='raw', ethertype='0x88B5',
            interface=getattr(args, 'interface', None), delivery_guarantee='best-effort-no-retransmit',
            sender_queue_target_ms=50, sender_queue_limit_ms=50, capture_age_limit_ms=250,
            no_progress_limit_ms=3000)
    clean = False
    failure = None
    clock_observations = {}
    status_writer = StatusWriter(getattr(args, 'status_callback', None))

    def save():
        async_stats = raw_l2 and status['state'] == 'streaming'
        if writer is not None and not async_stats:
            status.update(writer.snapshot())
        if acknowledger is not None:
            status.update(acknowledger.snapshot())
        status_writer.submit(status_path, status, latency, writer if async_stats else None)

    def send_record(kind, metadata, pcm=b'', ready_ns=None):
        if writer is None:
            raise OSError('OST connection is not ready')
        capture_ns = source_ns(metadata.get('capture_qpc', metadata['qpc'])) if kind == QUANTUM else None
        render_ns = source_ns(metadata['qpc']) if kind == QUANTUM else None
        writer.submit(kind, metadata, pcm, capture_ns, render_ns, ready_ns=ready_ns,
                      wait_for_capacity=True)

    def on_message(message, data):
        nonlocal capture_bytes
        if message.get('type') == 'send':
            item = message['payload']
        else:
            item = {'kind': 'fatal', 'error': str(message)}
        try:
            pcm = data or b''
            item['_arrival_ns'] = time.perf_counter_ns()
            with capture_lock:
                if raw_l2 and item.get('kind') == 'quantum' and (
                    messages.qsize() >= CAPTURE_RECORD_LIMIT or
                    capture_bytes + len(pcm) > CAPTURE_BYTE_LIMIT
                ):
                    item['state_only'] = True
                    pcm = b''
                if capture_bytes + len(pcm) > CAPTURE_BYTE_LIMIT:
                    raise queue.Full
                messages.put_nowait((item, pcm))
                capture_bytes += len(pcm)
                status['capture_pending_bytes'] = capture_bytes
                status['capture_bytes_high_water'] = max(status['capture_bytes_high_water'], capture_bytes)
                status['queue_high_water'] = max(status['queue_high_water'], messages.qsize())
            # Retained in a bounded host queue: release the agent's IPC credit now,
            # independently of the consumer, encoder or network writer.
            if item.get('kind') in ('stream', 'quantum'):
                try:
                    acknowledger.retained()
                except Exception as error:
                    status['capture_ack_error'] = str(error)
                    stop.set()
        except queue.Full:
            status['capture_queue_overflow'] = True
            stop.set()

    def consume(item, pcm):
        nonlocal failure, capture_bytes
        with capture_lock:
            capture_bytes -= len(pcm)
            status['capture_pending_bytes'] = capture_bytes
        arrived = item.pop('_arrival_ns', time.perf_counter_ns())
        kind = item['kind']
        if kind == 'fatal':
            raise RuntimeError(item['error'])
        if kind == 'ready':
            status.update(qpc_frequency=item['qpc_frequency'], hooks=item['hooks'], state='streaming')
            send_record(HELLO, {
                'protocol': PROTOCOL, 'session_id': status['session_id'],
                'compression': status['compression'], 'transport': status['transport'],
                'pairing': 'none', 'device_id': identity['device_id'],
                'transport_protocol': 'OST-L2/1' if raw_l2 else 'TCP',
                'pcm_preservation': 'bit-exact-all-captured-blocks',
                'spatial_layout': 'raw-audioeng-types; dynamic=1; bed-mapping-unverified',
                'sample_rate': args.sample_rate, 'sample_rate_source': 'sender_configuration',
                'pcm_format': 'float32-le', 'object_channels': 1,
                'qpc_frequency': item['qpc_frequency'], 'audioeng_sha256': status['audioeng_sha256'],
                'coordinates': {'handedness': 'right', 'unit': 'meter', 'origin': 'listener',
                                'x_positive': 'right', 'y_positive': 'up', 'z_positive': 'behind'},
                'capture_stage': 'pre-encoder-object-submission',
                'shared_pcm_bed': bed is not None,
                'max_objects_per_quantum': 64, 'max_frames_per_quantum': 2048,
                'property_layout': 'experimental-audioeng-26100.9974',
                'gain_rule': 'apply effective_gain once; null means unknown',
                'missing_object_rule': 'silence for this quantum; keep cached state',
                'silent_object_pruning': False,
                'sender_queue_limit_ms': 50 if raw_l2 else RECOVERY_LIMIT_MS,
                'sender_queue_target_ms': 50 if raw_l2 else AGE_LIMIT_MS,
                'capture_age_target_ms': 250 if raw_l2 else CAPTURE_TARGET_MS,
                'no_progress_limit_ms': 3000 if raw_l2 else NO_PROGRESS_LIMIT_MS,
                'capture_age_limit_ms': 250 if raw_l2 else CAPTURE_AGE_LIMIT_MS,
                'recommended_buffer_ms': 100})
            save()
            return
        if kind == 'stream':
            if item['event'] == 'end':
                state.retire(item['stream_id'])
                if bed:
                    bed.retire(item['stream_id'])
            send_record(STREAM_EVENT, item)
        elif kind == 'quantum':
            current = time.perf_counter_ns()
            age = (current - source_ns(item.get('capture_qpc', item['qpc']))) / 1e6
            latency.add('python_queue_ms', (current - arrived) / 1e6)
            latency.add('capture_to_python_ms', (arrived - source_ns(item.get('capture_qpc', item['qpc']))) / 1e6)
            latency.add('render_pass_ms',
                        (source_ns(item.get('capture_qpc', item['qpc'])) - source_ns(item['qpc'])) / 1e6)
            if raw_l2 and (item.pop('state_only', False) or age >= 250 or current-arrived >= 50_000_000):
                # Advance object deltas even when their audio is past the L2 deadline.
                # Never consume today's loopback samples for a stale object period.
                unpack_period(item, pcm, state_only=True)
                state.quantum(item, b'', state_only=True)
                status['ipc_skipped'] += 1
                status['ipc_recovering'] = True
                return
            if not raw_l2 and age > CAPTURE_AGE_LIMIT_MS:
                raise RuntimeError(f'Capture IPC age exceeded {CAPTURE_AGE_LIMIT_MS} ms ({age:.0f} ms)')
            if raw_l2:
                if status['ipc_recovering']:
                    status['ipc_recoveries'] += 1
                    status['ipc_recovering'] = False
                packed_size = len(pcm)
                pcm = unpack_period(item, pcm)
                status['ipc_null_bytes_saved'] += len(pcm)-packed_size
            if bed:
                pcm = bed.merge(item, pcm)
            item = state.quantum(item, pcm)
            item['sample_rate'] = args.sample_rate
            send_record(QUANTUM, item, pcm, ready_ns=arrived)
            observation = clock_observations.setdefault(item['stream_id'],
                {'first_qpc': int(item['qpc']), 'first_frame': item['start_frame']})
            observation.update(last_qpc=int(item['qpc']), last_frame=item['start_frame'])
        else:
            raise ValueError('Unexpected capture message: ' + kind)

    try:
        if raw_l2:
            if args.self_test:
                raise ValueError('TCP loopback self-test is unavailable for raw Ethernet; use l2_probe.py')
            server = getattr(args, 'server_factory', RawServer)(args.interface)
            status.update(l2_local=server.adapter.interface['mac'], l2_backend=server.adapter.backend)
            bound = True
        else:
            server = socket.socket()
            if hasattr(socket, 'SO_EXCLUSIVEADDRUSE'):
                server.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
            server.bind((args.bind, args.port))
            bound = True
            server.listen(1)
            server.settimeout(0.5)
            status['port'] = server.getsockname()[1]
            if args.bind != '0.0.0.0' and not lan_address(args.bind):
                raise ValueError('OST requires a LAN IPv4 or loopback bind address')
        status['device_id'] = identity['device_id']
        if not raw_l2 and not args.self_test and getattr(args, 'discovery', True):
            discovery = Discovery(identity, status['port'], args.bind,
                transport='auto' if args.bind == '0.0.0.0' else transport_for_address(args.bind, interfaces))
            status['discovery_errors'] = discovery.errors
        privilege = debug_privilege()
        if not privilege['enabled']:
            raise PermissionError('SeDebugPrivilege is unavailable. Start with Start-Sender.ps1 for elevation.')
        status['debug_privilege'] = privilege
        image_hash, selected = targets()
        status['audioeng_sha256'] = image_hash
        status['audiodg_pid'] = audio_pid(args.pid)
        if stop_path.exists():
            stop_path.unlink()
        status['state'] = 'waiting_for_client'
        save()
        print('Waiting for receiver on ' + (str(args.interface) if raw_l2 else f"{args.bind}:{status['port']}"), flush=True)
        if args.self_test:
            verifier = threading.Thread(target=verification_client,
                args=(('127.0.0.1', status['port']), verification, stop,
                      getattr(args, 'verification_stall_ms', 0), identity), daemon=True)
            verifier.start()
        if raw_l2:
            connection, peer = server.accept(stop, stop_path)
            codec = RecordCodec(compress=False)
            if peer:
                status['peer'] = list(peer)
        while not raw_l2 and connection is None and not stop.is_set() and not stop_path.exists():
            try:
                connection, peer = server.accept()
                try:
                    if not lan_address(peer[0]):
                        raise ValueError('OST rejects non-LAN peers')
                    local_address = connection.getsockname()[0]
                    transport = transport_for_address(local_address, interfaces)
                    compression = getattr(args, 'compression', 'auto')
                    compress = transport != 'thunderbolt' and compression != 'raw'
                    codec = RecordCodec(compress=compress)
                    status.update(local_address=local_address, transport=transport,
                        compression='OST-Lossless/1' if compress else 'raw')
                except (OSError, ValueError, KeyError, TypeError, EOFError):
                    connection.close()
                    connection = None
                    status['rejected_connections'] = status.get('rejected_connections', 0) + 1
                    save()
                    stop.wait(0.25)
                    continue
                status['peer'] = list(peer)
            except socket.timeout:
                pass
        if connection is None:
            clean = True
            return True
        approval = getattr(args, 'confirm_connection', None)
        if approval is not None:
            status['state'] = 'waiting_for_confirmation'
            save()
            if not approval(peer):
                connection.close()
                connection = None
                clean = True
                status['stop_reason'] = 'connection_declined'
                return True
        if not raw_l2:
            connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            connection.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 65536)
            status['socket_send_buffer'] = connection.getsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF)
        scheduling = AudioScheduling()
        status['scheduling'] = scheduling.info
        writer_class = getattr(args, 'writer_factory', RawRecordWriter) if raw_l2 else TcpRecordWriter
        writer = writer_class(connection, codec, latency,
                                 scheduling_factory=lambda: AudioScheduling(raise_process=False))
        session = frida.attach(status['audiodg_pid'])
        session.on('detached', lambda *unused: engine_detached.set())
        configuration = {'targets': selected, 'max_inflight': CAPTURE_RECORD_LIMIT,
                         'compact_ipc': raw_l2, 'recovery_slots': RECOVERY_SLOTS if raw_l2 else 0,
                         'max_capture_bytes': CAPTURE_BYTE_LIMIT}
        code = 'const config=' + json.dumps(configuration) + ';\n' + (ROOT / 'capture_objects.js').read_text(encoding='utf-8')
        script = session.create_script(code)
        acknowledger = CaptureCredits(script.post, latency,
                                      scheduling_factory=lambda: AudioScheduling(raise_process=False))
        receiver = getattr(args, 'period_receiver', None)
        if receiver is not None:
            receiver.bind(on_message, acknowledger.retained)
        script.on('message', receiver.message if receiver is not None else on_message)
        if raw_l2 and getattr(args, 'default_bed', False):
            from samsung_bed import OutputManager
            bed = OutputManager(status)
        script.load()
        deadline = time.monotonic() + args.duration if args.duration else float('inf')
        last_status = last_heartbeat = time.monotonic()
        while time.monotonic() < deadline and not stop.is_set() and not engine_detached.is_set():
            writer.check()
            if bed:
                bed.refresh()
            acknowledger.check()
            try:
                item, pcm = messages.get(timeout=0.1)
                consume(item, pcm)
            except queue.Empty:
                pass
            current = time.monotonic()
            if current - last_heartbeat >= 1 and status.get('hooks'):
                if stop_path.exists():
                    break
                counts = writer.heartbeat() if raw_l2 else writer.snapshot()
                send_record(HEARTBEAT, {'quanta': counts['quanta'], 'pcm_bytes': counts['pcm_bytes']})
                last_heartbeat = current
            if current - last_status >= 1:
                save()
                last_status = current
        if status.get('capture_queue_overflow'):
            raise RuntimeError('Python capture queue exceeded its bounded capacity')
        if status.get('capture_ack_error'):
            raise RuntimeError('Capture acknowledgement failed: ' + status['capture_ack_error'])
        # Stop new passes, let existing ones finish, and drain before sending END.
        script.exports_sync.stop()
        drain_deadline = time.monotonic() + 3
        while time.monotonic() < drain_deadline:
            try:
                item, pcm = messages.get(timeout=0.05)
                consume(item, pcm)
            except queue.Empty:
                snapshot = script.exports_sync.status()
                if snapshot['failure']:
                    raise RuntimeError(snapshot['failure'])
                # Agent credit now means retained by Python, not consumed by it.
                # A callback may enqueue the last block while the RPC is in flight.
                if snapshot['active_passes'] == 0 and snapshot['inflight'] == 0 and messages.empty():
                    break
        else:
            raise RuntimeError('Capture did not drain before deadline')
        status['capture'] = script.exports_sync.status()
        if engine_detached.is_set() or verification.get('error'):
            raise RuntimeError(verification.get('error', 'Audio engine detached unexpectedly'))
        clean = True
    except KeyboardInterrupt:
        failure = 'Interrupted; captured tail may be incomplete'
    except Exception as error:
        failure = str(error)
        if not bound:
            # Preserve the active sender's status when a second invocation cannot bind.
            status_path = status_path.with_name(f'{status_path.stem}.failed-{status["sender_pid"]}.json')
    finally:
        if bed:
            try:
                bed.close()
            except Exception as error:
                failure = failure or str(error)
        if script is not None:
            try:
                script.exports_sync.stop()
                status['capture'] = script.exports_sync.status()
            except Exception:
                pass
        if acknowledger is not None:
            try:
                acknowledger.close()
            except Exception as error:
                failure = failure or str(error)
        if session is not None:
            try:
                session.detach()
                status['detached'] = True
            except Exception as error:
                failure = failure or f'Detach failed: {error}'
        status['clean'] = clean and failure is None
        if writer is not None:
            try:
                writer.flush()
                status.update(writer.snapshot())
                if failure is not None:
                    send_record(ERROR, {'error': failure})
                send_record(END, {'clean': status['clean'], 'reason': failure or 'sender_stopped',
                                  'quanta': status['quanta'], 'pcm_bytes': status['pcm_bytes'],
                                  'pcm_sha256': status['pcm_sha256']})
            except Exception as error:
                status['clean'] = False
                failure = failure or str(error)
            finally:
                try:
                    writer.close()
                except Exception as error:
                    status['clean'] = False
                    failure = failure or str(error)
                status.update(writer.snapshot())
        for resource in (connection, server):
            if resource is not None:
                try:
                    resource.close()
                except Exception as error:
                    status['clean'] = False
                    failure = failure or str(error)
        if discovery is not None:
            discovery.close()
        if scheduling is not None:
            scheduling.close()
        if verifier is not None:
            verifier.join(5)
            status['self_test'] = verification
        for stream, observation in clock_observations.items():
            elapsed = observation['last_qpc'] - observation['first_qpc']
            if elapsed > 0:
                observation['observed_sample_rate'] = ((observation['last_frame'] - observation['first_frame']) *
                                                       int(status['qpc_frequency']) / elapsed)
        status['clock_observations'] = clock_observations
        status['state'] = 'stopped' if status['clean'] else 'failed'
        if failure is not None:
            status['error'] = failure
        save()
        status_writer.close()
        status['latency_ms'] = status_writer.last_latency
        print(json.dumps(status, indent=2), flush=True)
    return status['clean'] and (not args.self_test or verification.get('match', False))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bind', default='0.0.0.0')
    parser.add_argument('--interface', help='Active Thunderbolt adapter name or Npcap device path')
    parser.add_argument('--transport', choices=('l2',), default='l2')
    parser.add_argument('--port', type=int, default=PORT)
    parser.add_argument('--compression', choices=('auto', 'raw'), default='auto',
                        help='auto: raw on Thunderbolt, lossless compression on other LAN adapters')
    parser.add_argument('--identity', default=str(Path(__import__('os').environ.get('LOCALAPPDATA', str(ROOT))) / 'SpatialObjectSender' / 'ost-identity.json'))
    parser.add_argument('--pid', type=int)
    parser.add_argument('--duration', type=float, default=0, help='Seconds after connection; 0 means until stopped')
    parser.add_argument('--sample-rate', type=int, default=48000, choices=(48000,))
    parser.add_argument('--status', default=str(ROOT / 'sender.status.json'))
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()
    if not args.interface:
        from l2_interfaces import interfaces as l2_interfaces
        candidates = l2_interfaces()
        if len(candidates) != 1:
            parser.error('Select exactly one active Thunderbolt interface using --interface')
        args.interface = candidates[0]['device']
    if not 0 <= args.port <= 65535 or not math.isfinite(args.duration) or args.duration < 0:
        parser.error('Invalid port or duration')
    if args.self_test:
        args.bind = '127.0.0.1'
        if not args.duration:
            args.duration = 10
    raise SystemExit(0 if run(args) else 1)


if __name__ == '__main__':
    main()
