#!/usr/bin/env python3
"""Check how the player runs loops: counted repeats and the whole-song loop.

    loop_check.py --play PLAY [--keep DIR] [-v]

caesar-play ran every loop once: a counted loop (0xD4 loop start, 0xFC loop end)
was skipped over, and an unconditional jump back into code the track had played
(the format's whole-song loop) ended the track. Now the player runs a counted
loop `count` times (0 = forever, which is a whole-song loop point like the jump),
and `--loops <n>` takes each track's whole-song loop point n times before the
track ends there. This check builds small synthetic archives (the builders of
tools/diag-smoke, with the bank of zero_length_check.py), runs `caesar-play
--trace` on each and asserts the (track, tick, key) of every note the player
schedules. It needs no game data.

The cases:
  counted        a loop of 3 round a note: the note three times, then the next one;
  nested         a loop of 2 round a note and an inner loop of 3: six inner notes;
  forever        a count-0 loop is a whole-song loop point: by default the body
                 runs once and the track ends there, the note after it never plays;
  forever-loops  the same with `--loops 2`: the body three times, still no note after;
  jump           a track that jumps back to its first command: once by default,
                 and with `--loops 2` the jump is taken twice (the body three
                 times in all, the first pass and two repeats) and the track ends;
  zero           `--loops 0` is the default;
  per-track      two tracks that loop at different lengths: each takes its OWN
                 jumps n times (a pass is per track), so the short one ends first;
  inside         a counted loop inside a whole-song loop: it runs its count again
                 in every pass;
  forward-jump   an unconditional jump FORWARD inside a counted body, to a command
                 an earlier iteration already ran: taken again, not read as a loop;
  gated-forward  an [If] jump forward to code an earlier PASS ran, with no
                 variable written since: taken again (a pass starts from nothing);
  counted-out    a counted body that jumps to code past its end, which jumps back
                 into it: the second iteration runs, whatever the first reached;
  pass-bridge    a whole-song pass that reached code past its loop point starts
                 the next pass from nothing (a full second pass, not a stop);
  var-count      a loop whose count is read from a variable runs that many times;
  reopen         a track that is opened again starts its new routine with its own
                 budget of whole-song jumps;
  return-in-loop a return drops the loops its subroutine opened, so the caller's 0xFC
                 finds and repeats the caller's own loop;
  count-negative a negative variable count is 0 (forever); count-large a count past
                 255 is 255;
  big-nest       255 x 255 loops round 20 instant commands, more than the per-track
                 execution budget: it finishes, the note after it plays;
  runaway        the same shape inside a whole-song loop with `--loops 1000`: the
                 per-track execution ceiling ends it, not a thousand passes;
  subroutine     a counted loop inside a subroutine runs its count in every call;
  old-schedule   `--no-counted-repeats` is the converter's schedule (what
                 mid_trace_compare.py compares the converter's .mid against): the
                 loop body once and on;
  old-schedule-forever
                 with the same flag a count-0 loop still ends the track at its
                 0xFC, the note after it never plays.

Exit codes: 0 every case passed, 1 a case failed, 2 the check could not run.
Standard library only.
"""

import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / 'diag-smoke'))

import zero_length_check as zlc        # noqa: E402  (the command builders and the bank)

FIN = zlc.FIN
note, rest, assemble = zlc.note, zlc.rest, zlc.assemble


def loop_start(count):
    return bytes([0xD4, count])


LOOP_END = bytes([0xFC])


def jump(target, gated=False):
    return (b'\xA2' if gated else b'') + b'\x89' + target.to_bytes(3, 'big')


def set_var(index, value):
    return bytes([0xF0, 0x80, index]) + value.to_bytes(2, 'big')


def cmp_eq(index, value):
    return bytes([0xF0, 0x90, index]) + value.to_bytes(2, 'big')


def offset_of(*parts):
    """The offset a command lands on after these byte strings."""
    return sum(len(p) for p in parts)


class PlayerRefused(Exception):
    """The player exited non-zero on a valid archive: a failed case, not a harness error."""


RUN_TIMEOUT = 120                                 # seconds a run may take: the longest case, `runaway`, takes about 30
CAP_SECONDS = 5                                   # every run is capped here, so a loop that does not end stops
TICKS_PER_SECOND = 2 * zlc.TIMEBASE               # the default 120 BPM: two beats a second


def trace_notes(play, archive, flags):
    """(notes, capped): the player's notes as sorted (track, tick, key), and
    whether the sequence ran as long as the --max-seconds cap allows (the
    summary line's ticks=N reaches the cap's tick count), which a case whose
    loops end never does."""
    try:
        run = subprocess.run([play, '--trace', str(archive), '--max-seconds', str(CAP_SECONDS)] + flags,
                             capture_output=True, timeout=RUN_TIMEOUT)
    except subprocess.TimeoutExpired:
        raise PlayerRefused('caesar-play --trace %s did not end within %d s' % (' '.join(flags), RUN_TIMEOUT))
    if run.returncode != 0:
        raise PlayerRefused('caesar-play --trace %s exited %d: %s' % (
            ' '.join(flags), run.returncode, run.stderr.decode('utf-8', 'replace').strip()))
    notes, capped, header = [], False, None
    for line in run.stdout.decode('utf-8', 'replace').splitlines():
        if line.startswith('# seq '):
            ticks = re.search(r' ticks=(\d+)', line)
            if ticks and int(ticks.group(1)) >= CAP_SECONDS * TICKS_PER_SECOND - 2:
                capped = True
        if not line.strip() or line.startswith('#'):
            continue
        cells = line.split('\t')
        if header is None:
            header = {name: i for i, name in enumerate(cells)}
            continue
        notes.append((int(cells[header['track']]), int(cells[header['tick']]), int(cells[header['key']])))
    return sorted(notes), capped


def on_track(track, *pairs):
    """(track, tick, key) triples from (key, ticks...) pairs."""
    return [(track, tick, key) for key, ticks in pairs for tick in ticks]


def build_cases():
    """(name, what, commands, [(flags, expected notes)])."""
    cases = []

    cases.append(('counted', 'a loop of 3 round a note: the note three times, then the next one',
                  assemble(lambda _: loop_start(3) + note(60, 6) + LOOP_END + note(62, 6) + FIN),
                  [([], on_track(0, (60, [0, 6, 12]), (62, [18])))]))

    cases.append(('nested', 'a loop of 2 round a note and an inner loop of 3',
                  assemble(lambda _: loop_start(2) + note(60, 4) + loop_start(3) + note(62, 2)
                           + LOOP_END + LOOP_END + FIN),
                  [([], on_track(0, (60, [0, 10]), (62, [4, 6, 8, 14, 16, 18])))]))

    forever = assemble(lambda _: loop_start(0) + note(60, 6) + LOOP_END + note(62, 6) + FIN)
    cases.append(('forever', 'a count-0 loop is a whole-song loop point: the body once, then the track ends',
                  forever, [([], on_track(0, (60, [0])))]))
    cases.append(('forever-loops', 'a count-0 loop with --loops 2: the body three times',
                  forever, [(['--loops', '2'], on_track(0, (60, [0, 6, 12])))]))

    body = note(60, 6) + note(62, 6)
    jump_back = assemble(lambda _: body + jump(0) + FIN)
    cases.append(('jump', 'a jump back to the first command: once by default, three bodies with --loops 2',
                  jump_back,
                  [([], on_track(0, (60, [0]), (62, [6]))),
                   (['--loops', '2'], on_track(0, (60, [0, 12, 24]), (62, [6, 18, 30])))]))

    cases.append(('zero', '--loops 0 is the default',
                  jump_back,
                  [(['--loops', '0'], on_track(0, (60, [0]), (62, [6])))]))

    def build_two_tracks():
        # Track 0 opens track 1, then loops over 12 ticks (60, 61, a jump back to
        # the 60); track 1 loops over 6 (72 and a jump back to it).
        loop_head = len(zlc.open_track(1, 0))
        t0_len = loop_head + len(note(60, 6)) + len(note(61, 6)) + len(jump(0)) + len(FIN)
        t0 = zlc.open_track(1, t0_len) + note(60, 6) + note(61, 6) + jump(loop_head) + FIN
        t1 = note(72, 6) + jump(t0_len) + FIN
        body = t0 + t1
        while len(body) % 3:
            body = body[:-1] + rest(0) + FIN
        return body
    cases.append(('per-track', 'two tracks that loop at different lengths each take their own jumps',
                  build_two_tracks(),
                  [(['--loops', '2'],
                    on_track(0, (60, [0, 12, 24]), (61, [6, 18, 30])) + on_track(1, (72, [0, 6, 12])))]))

    inside = assemble(lambda _: loop_start(2) + note(60, 4) + LOOP_END + note(62, 4) + jump(0) + FIN)
    cases.append(('inside', 'a counted loop inside a whole-song loop runs its count in every pass',
                  inside,
                  [([], on_track(0, (60, [0, 4]), (62, [8]))),
                   (['--loops', '1'], on_track(0, (60, [0, 4, 12, 16]), (62, [8, 20])))]))

    # D4 2; 60; jump L; 61 (skipped); L: 62; FC; Fin. The jump runs twice and its
    # target was already run by the first iteration.
    head = loop_start(2) + note(60, 4)
    skipped = note(61, 4)
    target = offset_of(head, jump(0), skipped)
    forward = assemble(lambda _: head + jump(target) + skipped + note(62, 4) + LOOP_END + FIN)
    cases.append(('forward-jump', 'an unconditional jump forward inside a counted body is taken in every iteration',
                  forward,
                  [([], on_track(0, (60, [0, 8]), (62, [4, 12])))]))

    # set v0 5; cmp v0 == 5; [If] jump L; 61 (skipped); L: 62; jump 0. In the second
    # pass nothing has been written since L ran, so a jump read as "back to code
    # already run" would be left untaken and 61 would play.
    prelude = set_var(0, 5) + cmp_eq(0, 5)
    skip = note(61, 4)
    land = offset_of(prelude, jump(0, True), skip)
    gated = assemble(lambda _: prelude + jump(land, True) + skip + note(62, 4) + jump(0) + FIN)
    cases.append(('gated-forward', 'an [If] jump forward to code an earlier pass ran is taken in every pass',
                  gated,
                  [([], on_track(0, (62, [0]))),
                   (['--loops', '1'], on_track(0, (62, [0, 4])))]))

    # 0: D4 2 | 2: 60 | 5: jump 17 | 9: 62 | 12: FC | 13: 64 | 16: Fin | 17: jump 9 | 21: Fin.
    # The body jumps to code PAST the loop's end, which jumps back into it: code the
    # second iteration reaches that the first already did, outside the loop's span.
    counted_out = assemble(lambda _: loop_start(2) + note(60, 4) + jump(17) + note(62, 4) + LOOP_END
                           + note(64, 4) + FIN + jump(9) + FIN)
    cases.append(('counted-out', 'a counted body that jumps out of its span runs its count, whatever it reached',
                  counted_out,
                  [([], on_track(0, (60, [0, 8]), (62, [4, 12]), (64, [16])))]))

    # 0: 60 | 3: jump 14 | 7: 62 | 10: jump 0 | 14: 64 | 17: jump 7 | 21: Fin.
    # The pass reaches 14 and 17, past its loop point at 10; the next pass must find
    # them unreached again and play the same three notes.
    bridge = assemble(lambda _: note(60, 6) + jump(14) + note(62, 6) + jump(0) + note(64, 6) + jump(7) + FIN)
    cases.append(('pass-bridge', 'a whole-song pass forgets what it reached past its loop point too',
                  bridge,
                  [([], on_track(0, (60, [0]), (64, [6]), (62, [12]))),
                   (['--loops', '1'], on_track(0, (60, [0, 18]), (64, [6, 24]), (62, [12, 30])))]))

    # set v0 3; D4 v0; 60; FC; Fin.
    cases.append(('var-count', 'a loop whose count is read from a variable runs that many times',
                  assemble(lambda _: set_var(0, 3) + bytes([0xA1, 0xD4, 0x00]) + note(60, 4) + LOOP_END + FIN),
                  [([], on_track(0, (60, [0, 4, 8])))]))

    # Track 0 opens track 1 and loops over 24 ticks, opening it again every pass;
    # track 1 loops over 6. The routine a track is opened on starts with its own
    # budget: each of track 1's two routines plays its body twice.
    def reopen():
        loop_head = 0
        t0_length = len(zlc.open_track(1, 0)) + len(rest(24)) + len(jump(0)) + len(FIN)
        t0 = zlc.open_track(1, t0_length) + rest(24) + jump(loop_head) + FIN
        t1 = note(72, 6) + jump(t0_length) + FIN
        body = t0 + t1
        while len(body) % 3:
            body = body[:-1] + rest(0) + FIN
        return body
    cases.append(('reopen', 'a track opened again starts its new routine with its own budget of jumps',
                  reopen(),
                  [(['--loops', '1'], on_track(1, (72, [0, 6, 24, 30])))]))

    # main: D4 2; call S; FC; 62; Fin.  S: D4 2; 60; return (the loop in S has no 0xFC).
    # The return drops S's open loop with S, so main's 0xFC finds main's own loop and
    # repeats it: S is called twice and plays one note each time.
    def return_in_loop():
        def call(to):
            return b'\x8A' + to.to_bytes(3, 'big')
        main_length = len(loop_start(2)) + len(call(0)) + len(LOOP_END) + len(note(62, 4)) + len(FIN)
        body = loop_start(2) + call(main_length) + LOOP_END + note(62, 4) + FIN \
            + loop_start(2) + note(60, 4) + b'\xFD'
        while len(body) % 3:
            body += rest(0)
        return body
    cases.append(('return-in-loop', 'a return drops the loops of its subroutine, so the caller\'s 0xFC repeats its own',
                  return_in_loop(),
                  [([], on_track(0, (60, [0, 4]), (62, [8])))]))

    # The count is one byte: a variable's negative value is 0 (forever, so the track
    # ends at the 0xFC with the note after it unplayed) and one past 255 is 255.
    cases.append(('count-negative', 'a negative variable count is 0: the loop never ends, the track ends at its 0xFC',
                  assemble(lambda _: set_var(0, 0xFFFF) + bytes([0xA1, 0xD4, 0x00]) + note(60, 1) + LOOP_END
                           + note(62, 1) + FIN),
                  [([], on_track(0, (60, [0])))]))
    cases.append(('count-large', 'a variable count past 255 is 255',
                  assemble(lambda _: set_var(0, 300) + bytes([0xA1, 0xD4, 0x00]) + note(60, 1) + LOOP_END + FIN),
                  [([], on_track(0, (60, list(range(255)))))]))

    # A nest of 255 x 255 loops round 20 commands that take no time is about 1.4M
    # commands, more than the per-track budget of 1M, and a loop that runs its count
    # is no spin: the note after the nest plays. (C7 is note-wait on: the VM's own.)
    instant = bytes([0xC7, 1]) * 20
    cases.append(('big-nest', 'a legitimate nest of counted loops larger than the execution budget finishes',
                  assemble(lambda _: loop_start(255) + loop_start(255) + instant + LOOP_END + LOOP_END
                           + note(60, 4) + FIN),
                  [([], on_track(0, (60, [0])))]))

    # The same shape inside a whole-song loop (255 x 100 x 21 is 0.5M commands a
    # pass, within the budget) with --loops 1000 would run half a billion commands
    # in a few ticks; the per-track ceiling ends the track after some passes.
    def runaway(got):
        if not got:
            return 'no pass played at all'
        if len(got) >= 1001:
            return 'all 1001 passes ran: nothing bounded them'
        return None
    cases.append(('runaway', 'passes of a body that takes no time are cut by the ceiling, not run a thousand times',
                  assemble(lambda _: loop_start(255) + loop_start(100) + instant + LOOP_END + LOOP_END
                           + note(60, 1) + jump(0) + FIN),
                  [(['--loops', '1000'], runaway)]))

    # main: call S; call S; 62; Fin.  S: D4 2; 60; FC; return.
    def subroutine():
        def call(to):
            return b'\x8A' + to.to_bytes(3, 'big')
        main_length = 2 * len(call(0)) + len(note(62, 4)) + len(FIN)
        body = call(main_length) + call(main_length) + note(62, 4) + FIN \
            + loop_start(2) + note(60, 4) + LOOP_END + b'\xFD'
        while len(body) % 3:
            body += rest(0)
        return body
    cases.append(('subroutine', 'a loop inside a subroutine runs its count in every call',
                  subroutine(),
                  [([], on_track(0, (60, [0, 4, 8, 12]), (62, [16])))]))

    cases.append(('old-schedule', "--no-counted-repeats: the converter's schedule, the loop body once and on",
                  assemble(lambda _: loop_start(3) + note(60, 6) + LOOP_END + note(62, 6) + FIN),
                  [(['--no-counted-repeats'], on_track(0, (60, [0]), (62, [6])))]))

    cases.append(('old-schedule-forever', '--no-counted-repeats: a count-0 loop still ends the track at its 0xFC',
                  assemble(lambda _: loop_start(0) + note(60, 6) + LOOP_END + note(62, 6) + FIN),
                  [(['--no-counted-repeats'], on_track(0, (60, [0])))]))
    return cases


def run_case(case, play, work, verbose):
    name, what, commands, expectations = case
    folder = work / name
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    archive = folder / ('loop_%s.bcsar' % name.replace('-', '_'))
    archive.write_bytes(zlc.archive_bytes(commands))

    problems = []
    for flags, want in expectations:
        label = ' '.join(flags) or 'no flag'
        try:
            got, capped = trace_notes(play, archive, flags)
        except PlayerRefused as exc:
            problems.append('%s: %s' % (label, exc))
            continue
        if callable(want):
            problem = want(got)
            if problem:
                problems.append('%s: %s' % (label, problem))
        elif got != sorted(want):
            problems.append('%s: the player schedules %s, expected %s' % (label, got, sorted(want)))
        if capped:
            problems.append('%s: the render hit the --max-seconds cap (the loop did not end)' % label)
        if verbose:
            print('   %s: %s' % (label, got))
    return problems


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--play', required=True, help='caesar-play executable')
    ap.add_argument('--keep', help='keep the archives in this directory')
    ap.add_argument('-v', '--verbose', action='store_true', help='print the notes of every run')
    args = ap.parse_args(argv)

    if not Path(args.play).is_file():
        sys.stderr.write('loop_check: no executable %s\n' % args.play)
        return 2
    play = str(Path(args.play).resolve())
    work = Path(args.keep) if args.keep else Path(tempfile.mkdtemp(prefix='loop_check_'))

    cases = build_cases()
    failed = 0
    try:
        for case in cases:
            try:
                problems = run_case(case, play, work, args.verbose)
            except (Exception, SystemExit) as exc:   # any error is "could not run" (2), never a failed case (1)
                sys.stderr.write('loop_check: case %s could not run: %s\n' % (case[0], exc))
                return 2
            print('%s  %s: %s' % ('PASS' if not problems else 'FAIL', case[0], case[1]))
            for problem in problems:
                print('      ' + problem)
            failed += bool(problems)
    finally:
        if not args.keep:
            shutil.rmtree(work, ignore_errors=True)

    print('%d of %d cases passed' % (len(cases) - failed, len(cases)))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
