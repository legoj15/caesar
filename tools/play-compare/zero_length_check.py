#!/usr/bin/env python3
"""Check that the converter waits for a zero-length note the way the player does.

    zero_length_check.py --caesar CAESAR --play PLAY [--keep DIR] [-v]

With note-wait on, a note of length 0 holds its track until every sound the track
started has ended. caesar-play schedules that wait; this check builds small
synthetic archives (the builders of tools/diag-smoke, with a bank the player can
sound: one-shot and looped PCM8 waves of known length), converts and traces each
with mid_trace_compare.py's own functions, and asserts per case:

  * every note of the .mid lies on the track and tick the player schedules it
    on (the checker's verdict is "match");
  * the zero-length note is written with the length the player gives it: from
    its tick to its release (a Fin), or, for a sound on a looped wave that
    nothing releases, to the end of the sequence and at least four beats.

The cases:
  a  note-wait on: a zero-length note, then a timed note, then Fin;
  b  the same with note-wait off (nothing waits, the Fin releases the note);
  c  track 0 parks on a zero-length note while track 1, opened first, plays on;
  d  track 0 parks on a looped wave for good while track 1 plays and ends;
  e  tie on: a zero-length note on a one-shot, then Fin (the tie region has no
     length until the player's wait gives it one; its length is the player's
     own gate for the note);
  f  tie on: a zero-length note on a looped wave in an endless loop (the shape
     of Ibiza_Sound SEQ_SE_NINJA_KAGEBASHIRI, once a silent .mid, #61).

Two more cases are about the sound's own bank slots (a 0xB6 bank select picks a
slot of the sound's INFO slot table, not a bank of the archive): the archive has
three banks and a sound with two slots, and the player's trace and the .mid are
held to the bank the slot names:
  g  `0xB6 1` then a zero-length note: the bank of slot 1 (bank-table index 2,
     a longer wave) is the one sounding, where the archive's bank 1 (slot 0,
     a shorter wave) is not; the note after it starts when that wave ends;
  h  `0xB6 2` on a sound with two slots: the note finds no bank and drops, and
     the .mid still carries it.

Exit codes: 0 every case passed, 1 a case failed, 2 the check could not run.
Standard library only.
"""

import argparse
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / 'diag-smoke'))

import diag_smoke                      # noqa: E402  (the archive builders)
import mid_trace_compare as mtc        # noqa: E402  (pairing, the verdicts, the MIDI reader)

TIMEBASE = 48                          # the converter's and the player's default
ONE_SHOT_SAMPLES = 5000                # at the native rate: about 14.7 ticks at 120 BPM
LONG_SHOT_SAMPLES = 12000              # about 35.2 ticks: the wave of the slot cases' second bank
NATIVE_RATE = 32728


def varlen(value):
    out = [value & 0x7F]
    value >>= 7
    while value:
        out.insert(0, (value & 0x7F) | 0x80)
        value >>= 7
    return bytes(out)


def note(key, length, velocity=100):
    return bytes([key, velocity]) + varlen(length)


def rest(ticks):
    return b'\x80' + varlen(ticks)


def program(index):
    return b'\x81' + varlen(index)


def note_wait(on):
    return bytes([0xC7, 1 if on else 0])


def tie(on):
    return bytes([0xC8, 1 if on else 0])


LOOP_START = bytes([0xD4, 0])       # count 0: forever
LOOP_END = bytes([0xFC])


def open_track(track, offset):
    return bytes([0x88, track]) + offset.to_bytes(3, 'big')


FIN = b'\xFF'


def assemble(track0, track1=None):
    """Track 0's commands, then (when given) track 1's, which track0 is a
    function of: it receives track 1's offset. A rest of 0 is put before the
    last Fin until the list is a multiple of three bytes (build_cseq's rule)."""
    if track1 is None:
        body = track0(0)
    else:
        length0 = len(track0(0))
        body = track0(length0) + track1
    while len(body) % 3:
        body = body[:-1] + rest(0) + FIN
    return body


def archive_bytes(commands):
    waves = [diag_smoke.build_cwav_pcm8(bytes([0x40]) * ONE_SHOT_SAMPLES, sample_rate=32728),
             diag_smoke.build_cwav_pcm8(bytes([0x40]) * 64, sample_rate=32728, looped=True)]
    return diag_smoke.build_playable_archive(
        diag_smoke.build_cseq(commands), diag_smoke.build_cbnk_instruments(len(waves)),
        diag_smoke.build_bcwar(waves), track_mask=0x3)


def slots_archive_bytes(commands):
    """Three banks in the table, the sound's two slots naming banks 1 and 2: the
    bank at table index 1 (the sound's primary bank, slot 0) sounds the short
    wave at program 0, the bank at index 2 (slot 1) the long one. Index 0 is a
    decoy. The sound is allocated track 0 only. The primary bank's folder is B."""
    waves = [diag_smoke.build_cwav_pcm8(bytes([0x40]) * ONE_SHOT_SAMPLES, sample_rate=NATIVE_RATE),
             diag_smoke.build_cwav_pcm8(bytes([0x40]) * LONG_SHOT_SAMPLES, sample_rate=NATIVE_RATE)]
    short_bank = diag_smoke.build_cbnk_instruments(1, [0])
    long_bank = diag_smoke.build_cbnk_instruments(1, [1])
    return diag_smoke.build_playable_archive(
        diag_smoke.build_cseq(commands), short_bank, diag_smoke.build_bcwar(waves),
        track_mask=0x1, more_banks=[short_bank, long_bank], slots=[1, 2])


def bank_select(slot):
    return bytes([0xB6, slot])


def midi_note_spans(data):
    """Every note of a .mid as (track, start tick, end tick or None, key): a
    note-on paired with the next note-off of its key and channel in the same
    MTrk chunk (None when no note-off follows it)."""
    spans, pos, chunk = [], 0, -1
    while pos + 8 <= len(data):
        tag, length = data[pos:pos + 4], int.from_bytes(data[pos + 4:pos + 8], 'big')
        body = data[pos + 8:pos + 8 + length]
        pos += 8 + length
        if tag != b'MTrk':
            continue
        chunk += 1
        tick = i = 0
        runnable = None
        sounding = {}
        while i < len(body):
            delta, i = mtc.read_vlq(body, i)
            tick += delta
            if body[i] & 0x80:
                status = body[i]
                i += 1
                runnable = status if status < 0xF0 else None
            else:
                status = runnable
            kind = status & 0xF0
            if status == 0xFF:
                meta = body[i]
                length, i = mtc.read_vlq(body, i + 1)
                i += length
                if meta == 0x2F:
                    break
            elif status in (0xF0, 0xF7):
                length, i = mtc.read_vlq(body, i)
                i += length
            elif kind in (0x80, 0x90):
                key, vel = body[i], body[i + 1]
                i += 2
                slot = (status & 0x0F, key)
                if kind == 0x90 and vel > 0:
                    sounding.setdefault(slot, []).append(len(spans))
                    spans.append([chunk, tick, None, key])
                elif sounding.get(slot):
                    spans[sounding[slot].pop(0)][2] = tick
            elif kind in (0xA0, 0xB0, 0xE0):
                i += 2
            else:
                i += 1
    return [tuple(s) for s in spans]


def trace_notes(play, archive):
    """(notes, gates): the player's notes as (track, tick, key), and each note's
    gate in ticks (the player's own note length, from the trace's gate_s column
    at the default 120 BPM) keyed the same way. Like mid_trace_compare's, the
    trace runs without counted repeats: the .mid holds a loop body once."""
    run = subprocess.run([play, '--trace', str(archive), '--no-counted-repeats'], capture_output=True)
    if run.returncode != 0:
        raise RuntimeError('caesar-play --trace exited %d: %s' % (
            run.returncode, run.stderr.decode('utf-8', 'replace').strip()))
    text = run.stdout.decode('utf-8', 'replace')
    seqs = mtc.read_trace(text)
    if len(seqs) != 1:
        raise RuntimeError('the trace lists %d sequences, not one' % len(seqs))
    gates, header = {}, None
    for line in text.splitlines():
        if not line or line.startswith('#'):
            continue
        cells = line.split(chr(9))
        if header is None:
            header = {name: i for i, name in enumerate(cells)}
            continue
        key = (int(cells[header['track']]), int(cells[header['tick']]), int(cells[header['key']]))
        gates[key] = round(float(cells[header['gate_s']]) * TIMEBASE * 2)
    return seqs[0]['notes'], gates


def tick_of(notes, track, key):
    ticks = [t for tr, t, k in notes if tr == track and k == key]
    return ticks[0] if len(ticks) == 1 else None


def trace_rows(play, archive):
    """The player's trace of a one-sequence archive as one dict per note row."""
    run = subprocess.run([play, '--trace', str(archive), '--no-counted-repeats'], capture_output=True)
    if run.returncode != 0:
        raise RuntimeError('caesar-play --trace exited %d: %s' % (
            run.returncode, run.stderr.decode('utf-8', 'replace').strip()))
    header, rows = None, []
    for line in run.stdout.decode('utf-8', 'replace').splitlines():
        if not line.strip() or line.startswith('#'):
            continue
        cells = line.split('\t')
        if header is None:
            header = cells
        elif cells != header:
            rows.append(dict(zip(header, cells)))
    return rows


CASES = [
    ('a', 'note-wait on: a zero-length note, then a timed note',
     lambda: assemble(lambda _: note(60, 0) + note(62, 24) + FIN),
     lambda tr, g: (tick_of(tr, 0, 62) + 24) if tick_of(tr, 0, 62) is not None else None),
    ('b', 'note-wait off: the same, released by the Fin 30 ticks on',
     lambda: assemble(lambda _: note_wait(False) + note(60, 0) + note(62, 24) + rest(30) + FIN),
     lambda tr, g: 30),
    ('c', 'track 0 parks while track 1, opened first, plays on',
     lambda: assemble(lambda t1: open_track(1, t1) + note(60, 0) + note(62, 12) + FIN,
                      note(64, 6) + note(65, 6) + note(67, 6) + note(69, 6) + FIN),
     lambda tr, g: (tick_of(tr, 0, 62) + 12) if tick_of(tr, 0, 62) is not None else None),
    ('d', 'track 0 parks for good on a looped wave while track 1 plays and ends',
     lambda: assemble(lambda t1: open_track(1, t1) + program(1) + note(60, 0) + note(62, 12) + FIN,
                      note(64, 6) + note(65, 6) + note(67, 6) + note(69, 6) + FIN),
     lambda tr, g: 4 * TIMEBASE),
    ('e', 'tie on: a zero-length note on a one-shot, then Fin',
     lambda: assemble(lambda _: tie(True) + note(60, 0) + FIN),
     lambda tr, g: g.get((0, 0, 60))),
    ('f', 'tie on: a zero-length note on a looped wave, in an endless loop',
     lambda: assemble(lambda _: tie(True) + program(1) + LOOP_START + note(60, 0) + LOOP_END + FIN),
     lambda tr, g: 4 * TIMEBASE),
]


def run_case(case, caesar, play, work, verbose):
    name, what, build, expected_length = case
    folder = work / name
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    archive = folder / ('zero_%s.bcsar' % name)
    archive.write_bytes(archive_bytes(build()))

    problems = []
    result = mtc.convert_and_compare(caesar, play, str(archive), str(folder / 'out'))
    if result['skipped']:
        raise RuntimeError('the player gave no trace: %s' % result['skipped'])
    rows = result['results']
    if len(rows) != 1:
        raise RuntimeError('%d sequences compared, not one' % len(rows))
    row = rows[0]
    if row['verdict'] != 'match':
        problems.append('verdict %s (%s)' % (row['verdict'], mtc.sequence_line(row).strip()))

    traced, gates = trace_notes(play, archive)
    mid = folder / 'out' / archive.stem / 'A' / 'A.mid'
    spans = midi_note_spans(mid.read_bytes())
    zero = [s for s in spans if s[0] == 0 and s[3] == 60]
    want = expected_length(traced, gates)
    if len(zero) != 1:
        problems.append('the .mid has %d notes of key 60 on track 0, not one' % len(zero))
    elif want is None:
        problems.append('the trace does not place the note after the zero-length one')
    else:
        _, start, end, _ = zero[0]
        got = None if end is None else end - start
        if got is None:
            problems.append('zero-length note written with no note-off after its note-on; '
                            'the player gives it %d ticks' % want)
        elif got != want:
            problems.append('zero-length note written %d ticks long; the player gives it %d' % (got, want))
    if verbose:
        print('   trace: %s  gates: %s' % (sorted(traced), sorted(gates.items())))
        print('   .mid:  %s' % sorted(spans, key=lambda s: (s[0], s[1], s[3])))
    return problems


def run_slot_case(name, caesar, play, work, verbose):
    """Cases g and h: build the three-bank archive, convert and trace it, hold
    the trace and the .mid to the bank the track's slot names."""
    if name == 'g':
        commands = bank_select(1) + note(60, 0) + note(62, 24) + FIN
    else:
        commands = bank_select(2) + note(60, 12) + FIN
    folder = work / name
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    archive = folder / ('zero_%s.bcsar' % name)
    archive.write_bytes(slots_archive_bytes(assemble(lambda _: commands)))

    problems = []
    result = mtc.convert_and_compare(caesar, play, str(archive), str(folder / 'out'))
    if result['skipped']:
        raise RuntimeError('the player gave no trace: %s' % result['skipped'])
    rows = result['results']
    if len(rows) != 1:
        raise RuntimeError('%d sequences compared, not one' % len(rows))
    if rows[0]['verdict'] != 'match':
        problems.append('verdict %s (%s)' % (rows[0]['verdict'], mtc.sequence_line(rows[0]).strip()))

    traced = trace_rows(play, archive)
    by_key = dict((int(r['key']), r) for r in traced)
    mid = folder / 'out' / archive.stem / 'B' / 'A.mid'
    spans = midi_note_spans(mid.read_bytes())
    if verbose:
        print('   trace: %s' % [(r['key'], r['tick'], r['bank_pos'], r['status']) for r in traced])
        print('   .mid:  %s' % sorted(spans, key=lambda s: (s[0], s[1], s[3])))

    if name == 'g':
        zero, after = by_key.get(60), by_key.get(62)
        if zero is None or after is None:
            problems.append('the trace lacks the zero-length note or the one after it')
            return problems
        if zero['status'] != 'fired':
            problems.append('the note after `0xB6 1` did not sound: %s' % zero['status'])
        if zero['bank_pos'] != '2':
            problems.append('the note sounds from bank position %s, not 2 (slot 1\'s bank)' % zero['bank_pos'])
        # The note after the zero-length one starts when the long wave ends.
        wave_ticks = LONG_SHOT_SAMPLES * 2 * TIMEBASE / NATIVE_RATE        # 120 BPM, TIMEBASE ticks a beat
        for what, tick in (('player', int(after['tick'])),
                           ('.mid', min((s[1] for s in spans if s[3] == 62), default=-1))):
            if not wave_ticks - 1 <= tick <= wave_ticks + 3:
                problems.append('the %s starts the next note at tick %d; the long wave ends at tick %.1f'
                                % (what, tick, wave_ticks))
    else:
        only = by_key.get(60)
        if only is None:
            problems.append('the trace lacks the note')
        elif not only['status'].startswith('dropped'):
            problems.append('a note after `0xB6 2` on a two-slot sound sounded: %s' % only['status'])
        if not any(s[0] == 0 and s[3] == 60 for s in spans):
            problems.append('the .mid does not carry the dropped note')
    return problems


SLOT_CASES = [
    ('g', 'a bank select to slot 1 sounds the bank of slot 1, not the archive\'s bank 1'),
    ('h', 'a bank select past the sound\'s slot count drops the note; the .mid keeps it'),
]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--caesar', required=True, help='caesar executable')
    ap.add_argument('--play', required=True, help='caesar-play executable')
    ap.add_argument('--keep', help='keep the archives and outputs in this directory')
    ap.add_argument('-v', '--verbose', action='store_true', help='print both note lists per case')
    args = ap.parse_args(argv)

    for exe in (args.caesar, args.play):
        if not Path(exe).is_file():
            sys.stderr.write('zero_length_check: no executable %s\n' % exe)
            return 2
    caesar, play = str(Path(args.caesar).resolve()), str(Path(args.play).resolve())
    work = Path(args.keep) if args.keep else Path(tempfile.mkdtemp(prefix='zero_length_check_'))

    failed = 0
    try:
        for case in CASES:
            try:
                problems = run_case(case, caesar, play, work, args.verbose)
            except (Exception, SystemExit) as exc:   # any error is "could not run" (2), never a failed case (1)
                sys.stderr.write('zero_length_check: case %s could not run: %s\n' % (case[0], exc))
                return 2
            print('%s  %s: %s' % ('PASS' if not problems else 'FAIL', case[0], case[1]))
            for problem in problems:
                print('      ' + problem)
            failed += bool(problems)

        for name, what in SLOT_CASES:
            try:
                problems = run_slot_case(name, caesar, play, work, args.verbose)
            except (Exception, SystemExit) as exc:
                sys.stderr.write('zero_length_check: case %s could not run: %s\n' % (name, exc))
                return 2
            print('%s  %s: %s' % ('PASS' if not problems else 'FAIL', name, what))
            for problem in problems:
                print('      ' + problem)
            failed += bool(problems)
    finally:
        if not args.keep:
            shutil.rmtree(work, ignore_errors=True)

    total = len(CASES) + len(SLOT_CASES)
    print('%d of %d cases passed' % (total - failed, total))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
