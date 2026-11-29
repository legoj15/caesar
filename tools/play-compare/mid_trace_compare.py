#!/usr/bin/env python3
"""Compare the converter's .mid files with what caesar-play schedules.

    mid_trace_compare.py --caesar CAESAR --play PLAY [ARCHIVE ...] [--list FILE]
                         [--jobs N] [--work DIR] [--out FILE] [--tsv FILE] [--top N]
    mid_trace_compare.py --mid-dir OUT --trace TRACE.tsv [--out FILE] [--tsv FILE] [--top N]

caesar turns an archive into files, one .mid per sequence; caesar-play --trace
prints, as TSV, every note its sequence VM schedules. The player is the
reference, so this tool answers, for every sequence the player lists: does the
.mid have the same notes, on the same tracks, at the same ticks, as the player
schedules? Dropped notes count too (the player could not sound them, but the
converter still wrote them). Both sides are reduced to a multiset of
(track, tick, key) -- ticks are sequence ticks on both sides, the .mid's
division being the sequence's own timebase -- and compared track by track:

  same     the two multisets for that track are equal
  missing  the trace has notes on the track, the .mid has none
  extra    the .mid has notes on the track, the trace has none
  shifted  both have the same notes at the same spacing, but starting
           elsewhere: the number printed is the .mid's first tick minus the
           trace's (negative: the .mid plays the track early)
  fewer    every note of the .mid is in the trace, which has more (the player
           went on where the .mid stops: a loop it repeats, say)
  more     every note of the trace is in the .mid, which has more. Usually a
           tied voice: the player schedules one note and retunes it (the
           summary line's tie-retunes), where a .mid needs a note per pitch.
           Otherwise notes the player never reaches: a branch a game variable
           gates, or notes past the player's time cap
  differs  each side has notes the other lacks; both counts are printed

A sequence's verdict is the first of missing, shifted, differs, fewer, more,
extra that any of its tracks has, in that order; match when every track is
same. Two more verdicts are not comparisons: untraced (the player could not
resolve the sequence, so there is nothing to compare with) and unpaired (no
.mid, or several it could be: the tool never guesses).

The player runs a counted loop (0xD4 loop start, 0xFC loop end) its count of
times, and the converter does not: it writes the body once with EMIDI loop
markers that carry the count. So the traces this tool compares against are made
with `caesar-play --trace --no-counted-repeats` (the convert-and-trace form adds
the flag itself; for an existing TRACE.tsv, make it with the flag).

A sequence is paired through its name, its start offset and the bank it binds
to, which is the folder the converter writes it into; the player prints all
three in the trace's '# seq' summary lines. The file is <bank>/<name>.mid,
or <bank>/<name>_0x<start>.mid (or that plus _<file id>) when the converter
had to tell two entries of one name apart.

The first form runs the converter and the player itself, on the archives
named and on those listed one per line in --list, --jobs of them at a time
(a --work directory given is kept; the default temporary one is removed
afterwards). An archive the player has no sequence for is reported as skipped.
The second form compares an existing converter output directory (the archive's
own folder, or the folder holding it) with an existing trace file.

Read the summary block first: sequences compared, verdict counts, the
sequences not compared and why, the notes on each side, and the .mid files no
sequence was paired with. Then up to --top sequences per verdict are listed,
largest disagreement first, with what each of their non-same tracks showed.
--tsv writes one row per sequence, in archive then sequence order, so two runs
can be diffed. Exit code 0 whenever a comparison ran (differences are the
result, not an error); 2 for a usage error, an executable or input that is
missing or fails, or an output file that cannot be written.
Standard library only.
"""

import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

VERDICT_ORDER = ('missing', 'shifted', 'differs', 'fewer', 'more', 'extra')
NOT_COMPARED = ('unpaired', 'untraced')
SUMMARY_LINE = re.compile(
    r'^# seq (\d+) (.*?): (?:start=(0x[0-9A-Fa-f]+) bank=(.*?) )?(not traced|notes=\d+)(.*)$')


def fail(message):
    sys.stderr.write('mid_trace_compare: %s\n' % message)
    raise SystemExit(2)


# ---------------------------------------------------------------- the trace

def read_trace(text):
    """One dict per sequence the player lists, in sequence-index order: seq,
    name, start (int, or None when the trace does not say), bank (the folder
    name, or None when the trace does not say), traced, capped, notes
    [(track, tick, key), ...]. A sequence that scheduled no note has no row,
    only its '# seq' summary line, and is listed all the same."""
    header, rows, seqs = None, [], {}

    def entry(seq, name):
        if seq not in seqs:
            seqs[seq] = {'seq': seq, 'name': name, 'start': None, 'bank': None,
                         'traced': True, 'capped': False, 'notes': []}
        return seqs[seq]

    for line in text.splitlines():
        if not line.strip():
            continue
        if line.startswith('#'):
            found = SUMMARY_LINE.match(line)
            if found:
                seq, name, start, bank, state, rest = found.groups()
                one = entry(seq, name)
                if start is not None:
                    one['start'], one['bank'] = int(start, 16), bank
                one['traced'] = state != 'not traced'
                one['capped'] = 'cap)' in rest
            continue
        cells = line.split('\t')
        if header is None:
            header = cells
            continue
        if cells == header:            # two traces joined into one file
            continue
        rows.append(cells)
    if header is None:
        raise ValueError('no header row')
    col = {name: i for i, name in enumerate(header)}
    missing = [n for n in ('seq', 'seq_name', 'start_off', 'track', 'tick', 'key') if n not in col]
    if missing:
        raise ValueError('trace has no column(s) %s' % ', '.join(missing))

    for cells in rows:
        try:
            one = entry(cells[col['seq']], cells[col['seq_name']])
            one['start'] = int(cells[col['start_off']], 16)
            one['notes'].append((int(cells[col['track']]), int(cells[col['tick']]),
                                 int(cells[col['key']])))
        except (ValueError, IndexError):
            raise ValueError('bad trace row: %r' % '\t'.join(cells))
    return [seqs[seq] for seq in sorted(seqs, key=seq_order)]


def seq_order(seq):
    return (0, int(seq), '') if seq.lstrip('-').isdigit() else (1, 0, seq)


# ------------------------------------------------------------------- the MIDI

def read_vlq(data, pos):
    """One variable-length quantity: (value, position after it)."""
    value = 0
    for _ in range(4):
        if pos >= len(data):
            raise ValueError('VLQ runs off the end of the chunk')
        byte = data[pos]
        pos += 1
        value = (value << 7) | (byte & 0x7F)
        if not byte & 0x80:
            return value, pos
    raise ValueError('VLQ longer than four bytes')


def midi_notes(data):
    """Every note of a .mid as (track, tick, key): a note-on (any channel)
    with velocity above 0, MTrk chunk number i being sequence track i."""
    if data[:4] != b'MThd':
        raise ValueError('not a MIDI file (no MThd)')
    notes, pos, chunk = [], 0, -1
    while pos + 8 <= len(data):
        tag = data[pos:pos + 4]
        length = int.from_bytes(data[pos + 4:pos + 8], 'big')
        body = data[pos + 8:pos + 8 + length]
        if len(body) != length:
            raise ValueError('chunk %r runs off the end of the file' % tag)
        pos += 8 + length
        if tag != b'MTrk':
            continue                      # MThd, or a foreign chunk: not a track
        chunk += 1
        try:
            tick = i = 0
            runnable = None               # the status a data byte alone reuses
            while i < len(body):
                delta, i = read_vlq(body, i)
                tick += delta
                if body[i] & 0x80:
                    status = body[i]
                    i += 1
                    runnable = status if status < 0xF0 else None
                else:
                    status = runnable
                    if status is None:
                        raise ValueError('data byte 0x%02X with no status to reuse' % body[i])
                kind = status & 0xF0
                if status == 0xFF:        # meta: type, VLQ length, data
                    meta = body[i]
                    i += 1
                    length, i = read_vlq(body, i)
                    i += length
                    if meta == 0x2F:      # End of Track: nothing after it is the track's
                        break
                elif status in (0xF0, 0xF7):     # sysex: VLQ length, data
                    length, i = read_vlq(body, i)
                    i += length
                elif kind == 0x90:
                    key, vel = body[i], body[i + 1]
                    i += 2
                    if vel > 0:           # a note-on with velocity 0 is a note-off
                        notes.append((chunk, tick, key))
                elif kind in (0x80, 0xA0, 0xB0, 0xE0):
                    i += 2
                elif kind in (0xC0, 0xD0):
                    i += 1
                elif status in (0xF1, 0xF3):
                    i += 1
                elif status == 0xF2:
                    i += 2
                # 0xF4, 0xF5, 0xF6 carry no data bytes
                if i > len(body):
                    raise IndexError
        except IndexError:
            raise ValueError('MTrk chunk %d ends mid-event' % chunk)
    return notes


# ------------------------------------------------------------------ pairing

def index_mids(root):
    """The .mid files under one archive's output folder, two ways:
    {bank folder name: {stem: [path]}} for the files directly inside a bank
    folder (where the converter writes a sequence), and {stem: [paths]} over
    every file, for a trace that does not say which bank a sequence binds to."""
    root = Path(root)
    by_bank, everywhere = defaultdict(lambda: defaultdict(list)), defaultdict(list)
    for path in sorted(root.rglob('*.mid')):
        everywhere[path.stem].append(str(path))
        if path.parent.parent == root:
            by_bank[path.parent.name][path.stem].append(str(path))
    return by_bank, everywhere


def find_mid(name, start, files, sibling_starts):
    """The .mid of one sequence among `files` ({stem: [paths]}), or
    (None, why not). The converter gives the first entry to claim a name the
    bare <name>.mid and tells a later, different entry apart by its start
    offset (<name>_0x<start>, then that plus _<file id>). So a sequence with
    no such suffixed file owns the bare name (or repeats the entry that does);
    one with exactly one suffixed file owns that, provided the bare name
    plainly belongs to another start offset of the same name
    (`sibling_starts`: the start offsets of every sequence of this name in
    this bank). Anything else could be either file, and is not guessed."""
    def suffixed(offset):
        if offset is None:
            return [p for stem, paths in files.items() if stem.startswith(name + '_0x') for p in paths]
        dis = '%s_0x%x' % (name, offset)
        return [p for stem, paths in files.items()
                if stem == dis or (stem.startswith(dis + '_') and stem[len(dis) + 1:].isdigit())
                for p in paths]

    bare = files.get(name, [])
    mine = suffixed(start)
    if not mine:
        if len(bare) == 1:
            return bare[0], None
        return None, 'several candidates' if bare else 'no file'
    bare_is_anothers = any(other != start and not suffixed(other) for other in sibling_starts)
    if start is not None and len(mine) == 1 and (bare_is_anothers or not bare):
        return mine[0], None
    return None, 'several candidates'


# ---------------------------------------------------------------- comparison

def by_track(notes):
    out = defaultdict(Counter)
    for track, tick, key in notes:
        out[track][(tick, key)] += 1
    return out


def track_findings(trace_notes, mid_notes):
    """{track: (kind, text, size)} for every track with notes on either side;
    size is the notes in disagreement there, for the largest-first ordering."""
    trace_t, mid_t = by_track(trace_notes), by_track(mid_notes)
    findings = {}
    for track in sorted(set(trace_t) | set(mid_t)):
        a, m = trace_t[track], mid_t[track]
        if a == m:
            continue
        count_a, count_m = sum(a.values()), sum(m.values())
        if not count_m:
            findings[track] = ('missing', 't%d missing (%d notes)' % (track, count_a), count_a)
            continue
        if not count_a:
            findings[track] = ('extra', 't%d extra (%d notes)' % (track, count_m), count_m)
            continue
        first_a = min(t for t, _ in a)
        first_m = min(t for t, _ in m)
        rel_a = Counter({(t - first_a, k): n for (t, k), n in a.items()})
        rel_m = Counter({(t - first_m, k): n for (t, k), n in m.items()})
        only_a, only_m = sum((a - m).values()), sum((m - a).values())
        if first_a != first_m and rel_a == rel_m:
            findings[track] = ('shifted', 't%d shifted %+d' % (track, first_m - first_a), count_a)
        elif not only_m:
            findings[track] = ('fewer', 't%d fewer (trace has %d more)' % (track, only_a), only_a)
        elif not only_a:
            findings[track] = ('more', 't%d more (mid has %d more)' % (track, only_m), only_m)
        else:
            findings[track] = ('differs', 't%d differs (trace-only %d, mid-only %d)' % (track, only_a, only_m),
                               only_a + only_m)
    return findings


def verdict_of(findings):
    kinds = {finding[0] for finding in findings.values()}
    for kind in VERDICT_ORDER:
        if kind in kinds:
            return kind
    return 'match'


def compare_archive(label, seqs, root):
    """Pair every sequence of a trace with its .mid under `root` (one
    archive's output folder) and compare: the per-archive half of the report
    (and of the --tsv)."""
    by_bank, everywhere = index_mids(root)
    siblings = defaultdict(set)
    for one in seqs:
        siblings[(one['bank'], one['name'])].add(one['start'])
    results, used = [], set()
    for one in seqs:
        result = {'label': label, 'seq': one['seq'], 'name': one['name'],
                  'start_off': '' if one['start'] is None else '0x%X' % one['start'],
                  'verdict': 'unpaired', 'findings': {}, 'size': 0, 'capped': one['capped'],
                  'trace': len(one['notes']), 'mid': 0, 'reason': ''}
        results.append(result)
        if not one['traced']:
            result['verdict'], result['reason'] = 'untraced', 'the player could not resolve it'
            continue
        files = everywhere if one['bank'] is None else by_bank.get(one['bank'], {})
        mid, reason = find_mid(one['name'], one['start'], files, siblings[(one['bank'], one['name'])])
        if mid is None:
            result['reason'] = reason
            continue
        used.add(mid)
        try:
            mid_notes = midi_notes(Path(mid).read_bytes())
        except (OSError, ValueError) as exc:
            fail('%s: %s' % (mid, exc))
        result['mid'] = len(mid_notes)
        result['findings'] = track_findings(one['notes'], mid_notes)
        result['verdict'] = verdict_of(result['findings'])
        result['size'] = sum(f[2] for f in result['findings'].values())
    return {'label': label, 'results': results, 'skipped': None,
            'trace': sum(r['trace'] for r in results),
            'mid': sum(r['mid'] for r in results),
            'unused': sum(len(paths) for paths in everywhere.values()) - len(used)}


# ------------------------------------------------------------------ the report

def sequence_line(result):
    text = '; '.join(result['findings'][track][1] for track in sorted(result['findings'])) or result['reason']
    if result['capped']:
        text += ' [trace stopped at the time cap]'
    return '%-36s %s' % (result['name'], text)


def render_archive(archive, top):
    if archive['skipped']:
        return ['=== %s: skipped (%s)' % (archive['label'], archive['skipped'])]
    results = archive['results']
    verdicts = Counter(r['verdict'] for r in results)
    reasons = Counter(r['reason'] for r in results if r['verdict'] == 'unpaired')
    compared = len(results) - verdicts['unpaired'] - verdicts['untraced']
    lines = ['=== %s: %d sequences (%d compared, %d unpaired, %d untraced)' % (
        archive['label'], len(results), compared, verdicts['unpaired'], verdicts['untraced'])]
    lines.append('   verdicts: %d match, %s' % (
        verdicts['match'], ', '.join('%d %s' % (verdicts[kind], kind) for kind in VERDICT_ORDER)))
    lines.append('   unpaired: %d (%s)' % (
        verdicts['unpaired'], ', '.join('%s %d' % (reason, reasons[reason])
                                        for reason in ('no file', 'several candidates'))))
    lines.append('   notes: trace %d, mid %d; .mid files no sequence was paired with: %d' % (
        archive['trace'], archive['mid'], archive['unused']))
    for verdict in VERDICT_ORDER + NOT_COMPARED:
        picked = [r for r in results if r['verdict'] == verdict]
        if not picked:
            continue
        picked.sort(key=lambda r: (-r['size'], seq_order(r['seq'])))
        lines.append('   %s (%d%s):' % (verdict, len(picked),
                                        ', largest disagreement first' if verdict in VERDICT_ORDER else ''))
        lines.extend('      ' + sequence_line(r) for r in picked[:max(top, 0)])
    return lines


def write_tsv(path, archives):
    with open(path, 'w', encoding='utf-8', newline='') as handle:
        handle.write('n\tarchive\tseq\tname\tstart_off\tverdict\ttracks\n')
        for n, archive in enumerate(archives):
            if archive['skipped']:
                handle.write('%d\t%s\t\t\t\tskipped\t%s\n' % (n, archive['label'], archive['skipped']))
                continue
            for result in sorted(archive['results'], key=lambda r: seq_order(r['seq'])):
                handle.write('%d\t%s\t%s\t%s\t%s\t%s\t%s\n' % (
                    n, result['label'], result['seq'], result['name'], result['start_off'],
                    result['verdict'],
                    ';'.join(result['findings'][track][1] for track in sorted(result['findings']))
                    or result['reason']))


# ------------------------------------------------------------ the two forms

def archive_label(path):
    """What the report calls an archive: its base name without extension
    (mgTrd.bcsar and mgTrd.trace.tsv are both mgTrd, so two runs line up)."""
    base = Path(path).name
    if base.endswith('.trace.tsv'):
        return base[:-len('.trace.tsv')]
    return Path(base).stem


def compare_existing(mid_dir, trace_path):
    try:
        text = Path(trace_path).read_text(encoding='utf-8', errors='replace')
    except OSError as exc:
        fail('cannot read the trace: %s' % exc)
    if not Path(mid_dir).is_dir():
        fail('no converter output directory %s' % mid_dir)
    try:
        seqs = read_trace(text)
    except ValueError as exc:
        fail('%s: %s' % (trace_path, exc))
    label = archive_label(trace_path)
    inner = Path(mid_dir) / label          # OUT holds one folder per archive
    return compare_archive(label, seqs, inner if inner.is_dir() else mid_dir)


def convert_and_compare(caesar, play, archive, out_dir):
    """One archive through both executables, then compared. An archive the
    player exits on without a trace (it has no sequence to play) is skipped,
    with the player's last line as the reason.

    The player is run with --no-counted-repeats: the converter writes a counted
    loop (0xD4/0xFC) once, with EMIDI loop markers that carry the count, and does
    not unroll it, so the notes it writes are the player's schedule with each
    loop body played once."""
    label = archive_label(archive)
    shutil.rmtree(out_dir, ignore_errors=True)      # a kept --work may hold an earlier run's files
    try:
        run = subprocess.run([play, '--trace', archive, '--no-counted-repeats'], capture_output=True)
    except OSError as exc:
        fail('cannot run %s: %s' % (play, exc))
    if run.returncode != 0 or not run.stdout:
        said = run.stderr.decode('utf-8', 'replace').strip().splitlines()
        return {'label': label, 'results': [], 'trace': 0, 'mid': 0, 'unused': 0,
                'skipped': said[-1] if said else 'the player exited %d with no trace' % run.returncode}
    try:
        seqs = read_trace(run.stdout.decode('utf-8', 'replace'))
    except ValueError as exc:
        fail('%s --trace %s: %s' % (play, archive, exc))
    try:
        run = subprocess.run([caesar, '-o', out_dir, archive],
                             stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    except OSError as exc:
        fail('cannot run %s: %s' % (caesar, exc))
    if run.returncode != 0:
        fail('%s exited %d on %s:\n%s' % (caesar, run.returncode, archive,
                                          run.stderr.decode('utf-8', 'replace')[-2000:]))
    mid_root = Path(out_dir) / Path(archive).stem
    if not mid_root.is_dir():
        fail('%s wrote nothing under %s' % (caesar, mid_root))
    return compare_archive(label, seqs, mid_root)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('archives', nargs='*', help='archives to convert and trace')
    ap.add_argument('--caesar', help='caesar executable (the convert-and-trace form)')
    ap.add_argument('--play', help='caesar-play executable (the convert-and-trace form)')
    ap.add_argument('--list', help='a file naming more archives, one path per line')
    ap.add_argument('--jobs', type=int, default=1, help='archives to work on at once (default 1)')
    ap.add_argument('--work', help='converter output directory, kept '
                    '(default: a fresh temporary one, removed afterwards)')
    ap.add_argument('--mid-dir', help='an existing converter output directory (the compare form)')
    ap.add_argument('--trace', help='an existing caesar-play --trace TSV, to go with --mid-dir')
    ap.add_argument('--out', help='also write the report to this file (UTF-8)')
    ap.add_argument('--tsv', help='write one row per sequence to this file, for diffing two runs')
    ap.add_argument('--top', type=int, default=15, help='sequences to list per verdict (default 15)')
    args = ap.parse_args(argv)

    if args.mid_dir or args.trace:
        if args.caesar or args.play or args.archives or args.list or args.work:
            ap.error('the --mid-dir/--trace form takes no archives, executables or --work')
        if not (args.mid_dir and args.trace):
            ap.error('--mid-dir and --trace go together')
        archives = [compare_existing(args.mid_dir, args.trace)]
    else:
        paths = list(args.archives)
        if args.list:
            try:
                listed = Path(args.list).read_text(encoding='utf-8-sig').splitlines()
            except OSError as exc:
                fail('cannot read --list: %s' % exc)
            paths.extend(line.strip() for line in listed if line.strip())
        if not (args.caesar and args.play and paths):
            ap.error('give either --caesar and --play with archives, or --mid-dir with --trace')
        for exe in (args.caesar, args.play):
            if not Path(exe).is_file():
                fail('no executable %s' % exe)
        # Windows will not start a relative path written with forward slashes.
        caesar, play = str(Path(args.caesar).resolve()), str(Path(args.play).resolve())
        keep = bool(args.work)
        work = args.work or tempfile.mkdtemp(prefix='mid_trace_compare_')
        try:
            with ThreadPoolExecutor(max_workers=max(args.jobs, 1)) as pool:
                archives = list(pool.map(
                    lambda item: convert_and_compare(caesar, play, item[1],
                                                     str(Path(work) / str(item[0]))),
                    enumerate(paths)))
        finally:
            if not keep:
                shutil.rmtree(work, ignore_errors=True)
        if all(archive['skipped'] for archive in archives):
            for archive in archives:
                sys.stderr.write('%s: %s\n' % (archive['label'], archive['skipped']))
            fail('the player gave no trace for any archive')

    report = []
    for archive in archives:
        report.extend(render_archive(archive, args.top))
        report.append('')
    results = [r for a in archives for r in a['results']]
    verdicts = Counter(r['verdict'] for r in results)
    where = Counter(kind for a in archives for kind in {r['verdict'] for r in a['results']})
    report.append('TOTAL over %d archive(s), %d skipped: %d sequences (%d compared, %d unpaired, %d untraced), '
                  '%d match, %s; notes: trace %d, mid %d' % (
                      len(archives), sum(1 for a in archives if a['skipped']), len(results),
                      len(results) - verdicts['unpaired'] - verdicts['untraced'],
                      verdicts['unpaired'], verdicts['untraced'], verdicts['match'],
                      ', '.join('%d %s' % (verdicts[kind], kind) for kind in VERDICT_ORDER),
                      sum(a['trace'] for a in archives), sum(a['mid'] for a in archives)))
    report.append('archives with at least one: %s' % ', '.join(
        '%s %d' % (kind, where[kind]) for kind in VERDICT_ORDER + NOT_COMPARED))

    text = '\n'.join(report) + '\n'
    sys.stdout.buffer.write(text.encode('utf-8', 'replace'))
    sys.stdout.flush()
    try:
        if args.out:
            with open(args.out, 'w', encoding='utf-8', newline='') as handle:
                handle.write(text)
        if args.tsv:
            write_tsv(args.tsv, archives)
    except OSError as exc:
        fail('cannot write the output file: %s' % exc)
    return 0


if __name__ == '__main__':
    sys.exit(main())
