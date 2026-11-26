#!/usr/bin/env python3
"""Render sequences with two caesar-play builds and say how the audio differs.

    render_compare.py OLD_EXE NEW_EXE ARCHIVE [--seq INDEX ...] [--jobs N]
                      [--max-seconds N] [--out FILE] [--work DIR]

Renders every sequence of the archive (or only the --seq indices) with both
builds and sorts each pair into one class:

  identical     the two WAVs are byte-identical
  silence-only  one is longer, the common part is identical, and the extra
                tail is exact digital silence (no audible change)
  tail          the common part is identical and the extra tail has audio in it
  differs       the common part itself differs; the time of the first
                differing sample frame is reported

Progress and every non-identical pair are printed as they finish, so a long
run can be stopped and still be useful. The WAVs are written to a work
directory (a fresh temporary one by default) and deleted after comparing.
Standard library only. Assumes the player's default output: 48 kHz, 16-bit
stereo, 44-byte header.
"""
import argparse
import concurrent.futures
import os
import struct
import subprocess
import sys
import tempfile

HEADER_BYTES = 44
BYTES_PER_SECOND = 48000 * 4


def render(exe, archive, index, path, max_seconds):
    run = subprocess.run([exe, '--render', archive, '--seq', str(index), '--out', path,
                          '--max-seconds', str(max_seconds)], capture_output=True)
    if run.returncode != 0 or not os.path.exists(path):
        return None
    with open(path, 'rb') as handle:
        data = handle.read()
    os.remove(path)
    return data[HEADER_BYTES:]


def peak(pcm):
    count = len(pcm) // 2
    if count == 0:
        return 0
    return max(abs(v) for v in struct.unpack('<%dh' % count, pcm[:count * 2]))


def first_difference(a, b, length):
    step = 1 << 16
    for start in range(0, length, step):
        if a[start:start + step] != b[start:start + step]:
            for i in range(start, min(start + step, length), 4):
                if a[i:i + 4] != b[i:i + 4]:
                    return i
    return length


def classify(args, index, name):
    a = render(args.old_exe, args.archive, index, os.path.join(args.work, 'old_%d.wav' % index), args.max_seconds)
    b = render(args.new_exe, args.archive, index, os.path.join(args.work, 'new_%d.wav' % index), args.max_seconds)
    if a is None or b is None:
        return ('failed', index, name, 'old' if a is None else 'new')
    if a == b:
        return ('identical', index, name)
    common = min(len(a), len(b))
    old_s, new_s = len(a) / BYTES_PER_SECOND, len(b) / BYTES_PER_SECOND
    if a[:common] != b[:common]:
        at = first_difference(a, b, common) / BYTES_PER_SECOND
        return ('differs', index, name, old_s, new_s, at)
    tail = a[common:] if len(a) > len(b) else b[common:]
    level = peak(tail)
    return ('silence-only' if level == 0 else 'tail', index, name, old_s, new_s, level)


def describe(result):
    kind, index, name = result[:3]
    if kind == 'failed':
        return '%-12s %5d %-40s the %s build failed to render' % (kind, index, name[:40], result[3])
    if kind == 'differs':
        return '%-12s %5d %-40s %8.3f s -> %8.3f s, first difference at %.3f s' % (
            kind, index, name[:40], result[3], result[4], result[5])
    return '%-12s %5d %-40s %8.3f s -> %8.3f s (%+.3f), extra tail peaks at %d of 32767' % (
        kind, index, name[:40], result[3], result[4], result[4] - result[3], result[5])


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('old_exe')
    parser.add_argument('new_exe')
    parser.add_argument('archive')
    parser.add_argument('--seq', type=int, action='append', help='sequence index (repeatable); default: all')
    parser.add_argument('--jobs', type=int, default=12)
    parser.add_argument('--max-seconds', type=int, default=30)
    parser.add_argument('--out', help='also write the report to this file (UTF-8)')
    parser.add_argument('--work', help='directory for the temporary WAVs (default: a new temporary directory)')
    args = parser.parse_args()
    if not args.work:
        args.work = tempfile.mkdtemp(prefix='caesar-render-compare-')
    os.makedirs(args.work, exist_ok=True)

    listing = subprocess.run([args.new_exe, '--list', args.archive], capture_output=True).stdout.decode('utf-8', 'replace')
    sequences = []
    for line in listing.splitlines():
        cells = line.strip().split('\t')
        if len(cells) >= 5 and cells[0].strip().isdigit():
            sequences.append((int(cells[0]), cells[4]))
    if args.seq:
        wanted = set(args.seq)
        sequences = [s for s in sequences if s[0] in wanted]

    results = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for result in pool.map(lambda s: classify(args, s[0], s[1]), sequences):
            results.append(result)
            if result[0] != 'identical':
                print(describe(result), flush=True)
            if len(results) % 50 == 0:
                print('... %d of %d' % (len(results), len(sequences)), flush=True)

    counts = {}
    for result in results:
        counts[result[0]] = counts.get(result[0], 0) + 1
    summary = '=== %s: %d sequences: %s' % (
        os.path.basename(args.archive), len(results),
        ', '.join('%d %s' % (counts[k], k) for k in ('identical', 'silence-only', 'tail', 'differs', 'failed') if k in counts))
    print(summary)
    if args.out:
        with open(args.out, 'w', encoding='utf-8') as handle:
            handle.write(summary + '\n')
            for result in sorted((r for r in results if r[0] != 'identical'), key=lambda r: (r[0], r[1])):
                handle.write(describe(result) + '\n')


if __name__ == '__main__':
    main()
