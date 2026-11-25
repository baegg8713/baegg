#!/usr/bin/env python3
"""Compare the sender and receiver manifests and their recorded frame timings."""
import argparse
import json
from math import ceil
from pathlib import Path
from statistics import median


def read_frames(path):
    if path.is_dir():
        path /= 'frames.jsonl'
    with path.open(encoding='utf-8') as manifest:
        frames = [json.loads(line) for line in manifest if line.strip()]
    return {(frame['sequence'], frame['sender_ns']): frame for frame in frames}


def summarize(label, values):
    if values:
        values = sorted(values)
        p95 = values[ceil(.95 * len(values)) - 1]
        print(f'{label} median={median(values):.1f} ms, p95={p95:.1f} ms')


def compare(sender, receiver):
    keys = sorted(sender.keys() & receiver.keys())
    different = []
    transfer, analysis, source_age, bounds = [], [], [], []
    for key in keys:
        tx, rx = sender[key], receiver[key]
        if tx['sha256'] != rx['sha256']:
            different.append(key)
            continue
        request, received = rx['request_wall_ns'], rx['received_wall_ns']
        if rx.get('analyzed_wall_ns') is not None:
            analysis.append((rx['analyzed_wall_ns'] - received) / 1e6)
        if tx.get('dxcam_age_ms') is not None:
            source_age.append(tx['dxcam_age_ms'])
        if tx.get('request_received_ns') is not None:
            desktop_start, desktop_send = tx['request_received_ns'], tx['send_started_ns']
            bounds.append(((desktop_send - received) / 1e6, (desktop_start - request) / 1e6))
            transfer.append(((received - request) - (desktop_send - desktop_start)) / 1e6)
    print(f'Matched JPEGs: {len(keys) - len(different)}, hash differences: {len(different)}')
    print(f'TX only: {len(sender) - len(keys)}, RX only: {len(receiver) - len(keys)}')
    for sequence, stamp in different:
        print(f'Different JPEG: {sequence:08d}_{stamp}.jpg')
    summarize('Request plus JPEG transit, excluding desktop preparation', transfer)
    summarize('Pi frame analysis', analysis)
    summarize('DXcam frame age at desktop acquisition', source_age)
    if bounds:
        low, high = max(x for x, _ in bounds), min(y for _, y in bounds)
        if low <= high:
            print(f'Estimated clock offset (desktop minus Pi): {low:+.1f} to {high:+.1f} ms')
        else:
            print('Clock-offset samples disagree; use within-device durations for this recording.')
    return not different and bool(keys)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('sender', type=Path)
    parser.add_argument('receiver', type=Path)
    args = parser.parse_args()
    raise SystemExit(0 if compare(read_frames(args.sender), read_frames(args.receiver)) else 1)
