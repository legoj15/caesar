#!/usr/bin/env python3
"""Compare what two caesar-play builds schedule, note by note.

    trace_compare.py OLD_EXE NEW_EXE ARCHIVE [ARCHIVE ...] [--out FILE] [--top N]

Runs `caesar-play --trace` on each archive with both builds and compares the
rows by position. It answers two separate questions:

  * Did any note MOVE or change (any column other than gate_s differs)?
  * Did any note END elsewhere (gate_s differs), and by how much: equal, within
    one DSP frame (160 samples at 32,728 Hz), or beyond it?

Rows beyond a frame are listed largest first and counted per sequence. Timed
notes whose gate is 0 in only one of the builds are counted too: a gate of 0
is a note released before its first envelope update, which is silent.

Nothing is written unless --out is given; the report also goes to stdout.
Standard library only.
"""
import argparse
import os
import subprocess
import sys

FRAME_SECONDS = 160.0 / 32728.0
# gate_s is printed to 0.1 ms; allow for that when judging "within a frame".
FRAME_TOLERANCE = FRAME_SECONDS + 0.00011


def trace(exe, archive):
    """Return (header columns, data rows) of one build's trace of one archive."""
    run = subprocess.run([exe, '--trace', archive], capture_output=True)
    header, rows = None, []
    for line in run.stdout.decode('utf-8', 'replace').splitlines():
        if line.startswith('#'):
            continue
        cells = line.split('\t')
        if header is None:
            header = cells
            continue
        if cells == header:
            continue
        rows.append(cells)
    return header or [], rows, run.returncode


def compare(old, new, archive, top):
    header, a, code_a = trace(old, archive)
    _, b, code_b = trace(new, archive)
    out = ['=== %s: %d rows old, %d rows new (exit %d / %d)' % (
        os.path.basename(archive), len(a), len(b), code_a, code_b)]
    if not header:
        out.append('   no trace output')
        return out
    if len(a) != len(b):
        out.append('   ROW COUNT DIFFERS: the builds do not schedule the same notes; '
                   'the comparison below pairs rows by position and is unreliable past the first insertion')

    col = {name: i for i, name in enumerate(header)}
    gate, length = col['gate_s'], col['len_ticks']
    name, track, tick = col['seq_name'], col['track'], col['tick']

    equal = within = other = 0
    beyond, zero_new, zero_old = [], [], []
    for x, y in zip(a, b):
        if x == y:
            equal += 1
            continue
        differing = [i for i, (p, q) in enumerate(zip(x, y)) if p != q]
        if differing != [gate]:
            other += 1
            if other <= 8:
                out.append('   OTHER COLUMNS  %-30s trk %s tick %s: %s' % (
                    x[name][:30], x[track], x[tick],
                    ', '.join('%s %s -> %s' % (header[i], x[i], y[i]) for i in differing[:4])))
            continue
        old_gate, new_gate = float(x[gate]), float(y[gate])
        if x[length] != '0':
            if new_gate == 0.0 and old_gate > 0.0:
                zero_new.append(x)
            if old_gate == 0.0 and new_gate > 0.0:
                zero_old.append(x)
        if abs(new_gate - old_gate) <= FRAME_TOLERANCE:
            within += 1
        else:
            beyond.append((abs(new_gate - old_gate), new_gate - old_gate, x[name], x[track], x[tick],
                           old_gate, new_gate, x[length]))

    sequences = {row[2] for row in beyond}
    out.append('   notes: %d identical rows; gate only: %d within a frame, %d beyond a frame (in %d sequences); '
               'other columns differ in %d rows' % (equal, within, len(beyond), len(sequences), other))
    later = sum(1 for row in beyond if row[1] > 0)
    out.append('   beyond a frame: %d end earlier, %d end later' % (len(beyond) - later, later))
    beyond.sort(reverse=True)
    for row in beyond[:top]:
        out.append('      %+9.4f s  %-34s trk %-2s tick %-6s gate %.4f -> %.4f  len %s' % row[1:])
    out.append('   timed notes with gate 0 only in the new build: %d (%d sequences); only in the old: %d' % (
        len(zero_new), len({x[name] for x in zero_new}), len(zero_old)))
    for x in zero_new[:min(top, 6)]:
        out.append('      %-34s trk %-2s tick %-6s len %s  old gate %s' % (
            x[name][:34], x[track], x[tick], x[length], x[gate]))
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('old_exe')
    parser.add_argument('new_exe')
    parser.add_argument('archives', nargs='+')
    parser.add_argument('--out', help='also write the report to this file (UTF-8)')
    parser.add_argument('--top', type=int, default=25, help='rows to list per archive (default 25)')
    args = parser.parse_args()

    report = []
    for archive in args.archives:
        lines = compare(args.old_exe, args.new_exe, archive, args.top)
        report.extend(lines)
        sys.stdout.buffer.write(('\n'.join(lines) + '\n').encode('utf-8', 'replace'))
        sys.stdout.flush()
    if args.out:
        with open(args.out, 'w', encoding='utf-8') as handle:
            handle.write('\n'.join(report) + '\n')


if __name__ == '__main__':
    main()
