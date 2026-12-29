"""Compare diagnostic fingerprints, excluding startup/teardown and zero chunks."""
import argparse
from collections import defaultdict
import json
from pathlib import Path
import statistics


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('trace', type=Path)
    args = parser.parse_args()
    trace = json.loads(args.trace.read_text(encoding='utf-8'))
    if trace['status'] != 'complete' or trace.get('reference_exit') != 0:
        raise RuntimeError('A successful trace and loopback reference are required')
    rows = [json.loads(line) for line in Path(trace['loopback_reference']).read_text().splitlines()]
    fmt, packets = rows[0], rows[1:]
    frequency = fmt['qpc_hz']
    # Match entire packets as well as 16-frame chunks. The latter can identify
    # an existing stage delay that shifts samples within a device period.
    by_packet, by_chunk = defaultdict(list), defaultdict(list)
    zero = 2166136261
    for _ in range(16 * fmt['channels'] * 4):
        zero = (zero * 16777619) & 0xffffffff
    for packet in packets:
        by_packet[tuple(packet['hashes'])].append(packet['captured'])
        for value in set(packet['hashes']):
            if value != zero:
                by_chunk[value].append(packet['captured'])
    start = packets[0]['captured'] + frequency / 4
    end = packets[-1]['captured'] - frequency / 4
    groups = {}
    for row in trace['trace']['fingerprints']:
        stamp = int(row['qpc'])
        if not start <= stamp <= end or row['channels'] != fmt['channels']:
            continue
        key = (row['phase'], row['target'], row['self'], row['side'], row['connection'])
        if key not in groups:
            groups[key] = dict(zip(('phase', 'target', 'self', 'side', 'connection'), key),
                               packets=0, packets_matched=0, chunks=0, chunks_matched=0, delays=[])
        group = groups[key]
        nonzero = [value for value in row['hashes'] if value != zero]
        if not nonzero:
            continue
        group['packets'] += 1
        times = [t for t in by_packet.get(tuple(row['hashes']), []) if abs(t - stamp) < frequency / 10]
        if times:
            group['packets_matched'] += 1
            # A hook observes the whole quantum at once. Do NOT add the sample
            # index to this capture timestamp when comparing delivery times.
            group['delays'].append((min(times, key=lambda t: abs(t - stamp)) - stamp) * 1000 / frequency)
        for value in nonzero:
            group['chunks'] += 1
            if any(abs(t - stamp) < frequency / 10 for t in by_chunk.get(value, [])):
                group['chunks_matched'] += 1
    for group in groups.values():
        delays = sorted(group.pop('delays'))
        group['packet_match_percent'] = 100 * group['packets_matched'] / group['packets'] if group['packets'] else None
        group['chunk_match_percent'] = 100 * group['chunks_matched'] / group['chunks'] if group['chunks'] else None
        if delays:
            group['loopback_delivery_minus_hook_ms'] = {'median': statistics.median(delays),
                'p95': delays[int((len(delays) - 1) * .95)], 'min': min(delays), 'max': max(delays)}
    summary = {'source': str(args.trace), 'reference_format': fmt,
               'note': 'Fingerprint agreement, not saved PCM. Diagnostic hooks affect timing. No end-to-end latency claim.',
               'groups': list(groups.values())}
    output = args.trace.with_suffix('.summary.json')
    output.write_text(json.dumps(summary, ensure_ascii=False, indent=2), encoding='utf-8')
    print(json.dumps(summary, ensure_ascii=False, indent=2))


if __name__ == '__main__':
    main()
