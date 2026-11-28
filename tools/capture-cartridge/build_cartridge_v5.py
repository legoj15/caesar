#!/usr/bin/env python3
"""Build the battery-v5 console capture cartridge: OpenTrack (0x88) probes on
tracks that are still running when they are re-opened.

Battery v4 (build_cartridge_v4.py) settled three things on the console and
exposed a fourth: an open after a wait starts the track in the tick of the
command; an open to an index outside the sound's allocation mask plays nothing;
two opens of one index in one tick play only the second routine; and a track
that has reached its Fin is GONE for the rest of the play, so every later 0x88
to that index did nothing, in the same pass and in the next loop pass. v4's
re-open probes (A3, A4, A5, A7) all opened track 1 after its first routine had
ended and so showed only silence. v5 asks those questions again, and two more
about the exact tick a track ends.

The model, as src/play/SeqRuntime.cpp implements it (openTrack, the 0x88 arm and
the Fin arm of processTrack, stepOneTick):

  - tracks run on one tick clock and are visited in index order within a tick;
  - a 0x88 to a running track closes it (its sounding notes are released at that
    moment) and restarts it at the new offset. When this battery was built the
    model also said "with freshly initialised parameters"; probe A4's capture
    showed the opposite (the parameters are kept), and the player follows the
    console now. The restarted track runs its first command in the same tick when
    its index is higher than the opener's, and in the next tick when it is lower;
  - a 0x88 to the track running it does nothing;
  - a track that reaches Fin is given back, and a later 0x88 to it does nothing.
    An open that runs in the very tick of the Fin still finds the track when the
    opener's index is lower (it is visited first) and finds nothing when the
    opener's index is higher.

THE CONSTRAINT THAT SHAPES EVERYTHING: a track index can be used only until its
routine reaches Fin, once per play. So every probe has its own index; a routine
that is to be re-opened is kept alive with a long rest after its note; and the
second loop pass is SILENT on every track index used in the first (expected, not
a fault: only the pilot and the opener's own markers repeat). The pilot at the
loop jump is the pass marker that tells the passes apart.

The battery reuses v4's machinery (Battery4, marker, routine, note_routine, link)
and its conventions: the same slow tick (tempo 25 x timebase 48 / 60 = 20
ticks/s, one tick 50 ms, restored to 120 before the loop); in every probe the
opener plays a 4-tick MARKER note (note-wait off, a key no routine uses) in the
tick of each 0x88; every note in a track has its own key (markers in the octave
above the pilot, routine notes in the octave below it); release byte 114 on every
routine note that may be cut (a tail of about 0.88 s tells a release from a
stop); at least 2 s of settling after the last note a probe could still be
sounding (a 100-tick note counted at its full length, so a console that ignores
a release is not cut short by the next probe).

Track A -> BGM_MAIN_Mii_Only_One, BANK_MEET_SE_MAIN, INFO allocation mask 0x3F
(tracks 1 to 5; the builder refuses any other mask). Program 23 throughout.

  A1  track 1.  Track 0 opens it on routine X: a 100-tick note it does not wait
      for, a 200-tick rest, Fin. 20 ticks later track 0 re-opens it on routine Y:
      a 20-tick note, a 100-tick rest, Fin. Model: the first note is released in
      the tick of the second marker and the second note starts in that same tick.
      A first note that runs its full 100 ticks would mean an open does not close
      a running track; a second note one tick late, that the console runs the
      restarted track after the tick's other work; no second note, that a running
      track cannot be re-opened.
  A2  tracks 2 and 3.  Track 0 opens track 2 (on routine X's shape) and track 3.
      Track 3 rests 20 ticks, plays its own marker and re-opens track 2 on a
      second routine, then rests and ends. Model: the first note is released in
      the marker's tick and the second note starts ONE TICK AFTER the marker (the
      lower-indexed track was visited before the opener in that tick). A second
      note in the marker's tick would mean the restarted track runs at once
      whatever its index.
  A3  track 4.  Track 0 opens it: a 100-tick note it does not wait for, a 20-tick
      rest, a marker of its own, a 0x88 to track 4 ITSELF on a second routine (a
      20-tick note on another key), a 40-tick rest, Fin. Model: no second note,
      and the first note is not cut at the self-open but at the Fin, 60 ticks in.
      A second note would mean the self-open restarted the track; a first note
      ending at tick 20 would mean it closed it.
  A4  track 5.  Track 0 opens it on a routine that sets volume 40 and pan 0, plays
      a 20-tick note and rests 200 ticks. 40 ticks after the open, track 0
      re-opens it on a routine that sets neither and plays a 20-tick note. The
      prediction when this was built: the second note at volume 127 and centre
      pan (the open re-initialises the track's parameters); volume 40 or pan 0 on
      the second note would mean a restart keeps them. CAPTURED 2026-11-27: the
      second note came at volume 40 and pan 0. A restart keeps them.
  A5  track 1 once more, after everything above (its second routine reached Fin
      long before; the builder checks the gap). Model: nothing. A note would mean
      a track can be re-used some time after its Fin, against v4's capture.

Track B -> BGM_DEN_EMPTY_LANDSCAPE, BANK_MEET_LEGEND, INFO allocation mask 0x0F
(tracks 1 to 3). The routines play program 23, the sustained looping tone that
v2 already plays in this bank as its pilot (wave 9, 32728 Hz, loop 26880-49488,
attack 127, decay 127, sustain 127, hold 0 by the bank's own zone, so an instant
envelope without any override). Program 9, the pitch program of v2 and v3, has
the same envelope; 23 is used so the routines are the very ones of track A.

  B1  track 1.  Track 0 opens it on a 20-tick note it waits for, then Fin, so the
      Fin is executed 20 ticks after the open. Exactly 20 ticks after that open
      track 0 plays a marker and opens track 1 on a second routine (a 20-tick
      note on another key). Model: the second note plays, starting in the
      marker's tick: track 0 is visited before track 1 reaches its Fin. No second
      note would mean the console ends the track before the opener's turn.
  B2  tracks 2 and 3.  Track 0 opens track 2 (a 20-tick note it waits for, then
      Fin) and track 3. Track 3 rests exactly 20 ticks, plays its own marker and
      opens track 2 on a second routine. Model: nothing from the second routine,
      because track 2 reached Fin earlier in that same tick (it is visited before
      track 3). A note would mean the Fin runs after the opener's turn.

Probe times in MANIFEST.md are the nominal schedule in seconds from the start of
a pass (the slow section counted at 20 ticks/s); take predicted note ticks and
times from `caesar-play --trace` on the built archive.

Stdlib only. Never writes to the source path; output goes to --out.
"""

import argparse
import sys
from pathlib import Path

from build_cartridge import (
    Bcsar, check_payload, patch_track, u32,
    TICKS_PER_SEC, SEQ_HOST_A, SEQ_HOST_B, DEFAULT_TID, DEFAULT_ROMFS_REL,
)
from build_cartridge_v2 import emit_manifest, BANK_SE_MAIN, BANK_LEGEND, PILOT_KEY
from build_cartridge_v3 import wait_ticks, held_note
from build_cartridge_v4 import (
    Battery4, marker, routine, note_routine, link,
    SLOW_BPM, SLOW_TPS, MARKER_TICKS, NOTE_VEL, SHORT, LONG, SETTLE, ALLOC_MASK_A,
)

ALLOC_MASK_B = 0x0F           # tracks 0 to 3 exist on the track B host
KEEP_ALIVE = 200              # the rest that keeps a first routine running when it is re-opened (10 s)
SECOND_REST = 100             # the rest after a second routine's note, so it is still running too

# One key per note in a track. Markers sit above the pilot (60), routine notes below it.
MARKER_KEYS_A = {"A1a": 72, "A1b": 73, "A2a": 74, "A2b": 75, "A3a": 76, "A3b": 77,
                 "A4a": 78, "A4b": 79, "A5": 80}
NOTE_KEYS_A = {"A1a": 48, "A1b": 49, "A2a": 50, "A2b": 51, "A3a": 52, "A3b": 53,
               "A4a": 54, "A4b": 55, "A5": 56}
MARKER_KEYS_B = {"B1a": 72, "B1b": 73, "B2a": 74, "B2b": 75}
NOTE_KEYS_B = {"B1a": 48, "B1b": 49, "B2a": 50, "B2b": 51}


def long_routine(key, **state):
    """A 100-tick note the track does not wait for, then a long rest, then Fin:
    a routine that is still running when it is re-opened."""
    r = routine(**state)
    held_note(r, key, NOTE_VEL, LONG)
    wait_ticks(r, KEEP_ALIVE)
    r.emit(b"\xff")
    return r


def note_rest_routine(key, rest, **state):
    """A 20-tick note the track waits for, a rest, then Fin."""
    r = routine(**state)
    r.note(key, NOTE_VEL, SHORT)
    if rest:
        wait_ticks(r, rest)
    r.emit(b"\xff")
    return r


def reopener_routine(marker_key, target_index, target_name):
    """Track 3 of A2 and B2: rest 20 ticks, play a marker, open target_index on
    target_name, rest until the marker is over (Fin releases a track's notes, so
    it must not come first), Fin. It plays no routine note, hence no release byte."""
    r = routine(release=None)
    wait_ticks(r, SHORT)
    marker(r, marker_key)
    r.open_track(target_index, target_name)
    wait_ticks(r, MARKER_TICKS + 2)
    r.emit(b"\xff")
    return r


def assemble_a(loop_target):
    bat = Battery4(BANK_SE_MAIN)
    bat.setup_and_pilot()
    bat.tempo(SLOW_BPM)
    mk, nk = MARKER_KEYS_A, NOTE_KEYS_A
    routines = {}

    wait_ticks(bat, SETTLE)

    bat.mark("A1", "marker 72 + open track 1 (key 48, 100 ticks, rest 200), +20 ticks marker 73 + "
             "re-open track 1 (key 49, 20 ticks) (model: first note released at marker 73, "
             "second note in that same tick)")
    marker(bat, mk["A1a"])
    bat.open_track(1, "r1a")
    routines["r1a"] = long_routine(nk["A1a"])
    wait_ticks(bat, SHORT)
    marker(bat, mk["A1b"])
    bat.open_track(1, "r1b")
    routines["r1b"] = note_rest_routine(nk["A1b"], SECOND_REST)
    wait_ticks(bat, LONG - SHORT + SETTLE)

    bat.mark("A2", "marker 74 + open tracks 2 (key 50, 100 ticks, rest 200) and 3; track 3 +20 ticks "
             "marker 75 + re-open track 2 (key 51, 20 ticks) (model: first note released at marker "
             "75, second note ONE tick after it)")
    marker(bat, mk["A2a"])
    bat.open_track(2, "r2a")
    bat.open_track(3, "r2t3")
    routines["r2a"] = long_routine(nk["A2a"])
    routines["r2t3"] = reopener_routine(mk["A2b"], 2, "r2b")
    routines["r2b"] = note_rest_routine(nk["A2b"], SECOND_REST)
    wait_ticks(bat, LONG + SETTLE)

    bat.mark("A3", "marker 76 + open track 4 (key 52, 100 ticks unwaited); track 4 +20 ticks marker 77 "
             "+ open track 4 itself (key 53, 20 ticks), +40 ticks Fin (model: no key 53; key 52 "
             "released at the Fin, 60 ticks in, not at the self-open)")
    marker(bat, mk["A3a"])
    bat.open_track(4, "r3a")
    r3a = routine()
    held_note(r3a, nk["A3a"], NOTE_VEL, LONG)
    wait_ticks(r3a, SHORT)
    marker(r3a, mk["A3b"])
    r3a.open_track(4, "r3b")
    wait_ticks(r3a, 40)
    r3a.emit(b"\xff")
    routines["r3a"] = r3a
    routines["r3b"] = note_routine(nk["A3b"], SHORT)
    wait_ticks(bat, LONG + SETTLE)

    bat.mark("A4", "marker 78 + open track 5 (key 54, volume 40, pan 0, 20 ticks, rest 200), +40 ticks "
             "marker 79 + re-open track 5 setting neither (key 55, 20 ticks) (model: second note "
             "volume 127, pan 64)")
    marker(bat, mk["A4a"])
    bat.open_track(5, "r4a")
    r4a = routine(volume=40, pan=0)
    r4a.note(nk["A4a"], NOTE_VEL, SHORT)
    wait_ticks(r4a, KEEP_ALIVE)
    r4a.emit(b"\xff")
    routines["r4a"] = r4a
    wait_ticks(bat, 40)
    marker(bat, mk["A4b"])
    bat.open_track(5, "r4b")
    routines["r4b"] = note_routine(nk["A4b"], SHORT, volume=None, pan=None)
    wait_ticks(bat, SHORT + SETTLE)

    bat.mark("A5", "marker 80 + open track 1 once more, long after its second routine's Fin (key 56, "
             "20 ticks) (model: nothing)")
    marker(bat, mk["A5"])
    bat.open_track(1, "r5")
    routines["r5"] = note_routine(nk["A5"], SHORT)
    wait_ticks(bat, SHORT + SETTLE)

    bat.tempo(120)
    bat.finish(loop_target)
    link(bat, loop_target, routines)
    return bat


def assemble_b(loop_target):
    bat = Battery4(BANK_LEGEND)
    bat.setup_and_pilot()
    bat.tempo(SLOW_BPM)
    mk, nk = MARKER_KEYS_B, NOTE_KEYS_B
    routines = {}

    wait_ticks(bat, SETTLE)

    bat.mark("B1", "marker 72 + open track 1 (key 48, 20 ticks waited, then Fin), exactly 20 ticks later "
             "marker 73 + open track 1 again (key 49, 20 ticks) (model: second note in marker 73's "
             "tick, track 0 is visited before track 1's Fin)")
    marker(bat, mk["B1a"])
    bat.open_track(1, "b1a")
    routines["b1a"] = note_routine(nk["B1a"], SHORT)
    wait_ticks(bat, SHORT)
    marker(bat, mk["B1b"])
    bat.open_track(1, "b1b")
    routines["b1b"] = note_routine(nk["B1b"], SHORT)
    wait_ticks(bat, SHORT + SETTLE)

    bat.mark("B2", "marker 74 + open tracks 2 (key 50, 20 ticks waited, then Fin) and 3; track 3 rests "
             "exactly 20 ticks, marker 75, opens track 2 (key 51, 20 ticks) (model: nothing from key "
             "51, track 2 reached Fin earlier in that tick)")
    marker(bat, mk["B2a"])
    bat.open_track(2, "b2a")
    bat.open_track(3, "b2t3")
    routines["b2a"] = note_rest_routine(nk["B2a"], 0)
    routines["b2t3"] = reopener_routine(mk["B2b"], 2, "b2b")
    routines["b2b"] = note_rest_routine(nk["B2b"], 0)
    wait_ticks(bat, SHORT + 1 + SHORT + SETTLE)

    bat.tempo(120)
    bat.finish(loop_target)
    link(bat, loop_target, routines)
    return bat


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--source", required=True, help="retail MeetSound.bcsar (read-only)")
    ap.add_argument("--out", required=True, help="output directory")
    ap.add_argument("--tid", default=DEFAULT_TID, help="Luma title-ID folder")
    ap.add_argument("--romfs-rel", default=DEFAULT_ROMFS_REL,
                    help="romfs-relative destination path under the TID folder")
    args = ap.parse_args()

    src_path = Path(args.source)
    out_dir = Path(args.out)
    original = src_path.read_bytes()
    ar = Bcsar(original)
    host_a = ar.sound_by_name(SEQ_HOST_A)
    host_b = ar.sound_by_name(SEQ_HOST_B)

    for name, host, want in ((SEQ_HOST_A, host_a, ALLOC_MASK_A), (SEQ_HOST_B, host_b, ALLOC_MASK_B)):
        mask = u32(ar.data, host.start_off_field - 8)
        if mask != want:
            print(f"FATAL: {name} allocates tracks {mask:#x}, the probes need {want:#x}", file=sys.stderr)
            return 1
    for letter, mks, nks in (("A", MARKER_KEYS_A, NOTE_KEYS_A), ("B", MARKER_KEYS_B, NOTE_KEYS_B)):
        keys = [PILOT_KEY] + list(mks.values()) + list(nks.values())
        if len(set(keys)) != len(keys):
            print(f"FATAL: two notes on track {letter} share a key", file=sys.stderr)
            return 1

    def bank_index(name):
        for i in range(len(ar._category_records(ar.cbnk_table, 0x2206))):
            if ar.bank_name(i) == name:
                return i
        raise ValueError(f"bank not found: {name}")

    bat_a = assemble_a(host_a.start_offset)
    bat_b = assemble_b(host_b.start_offset)
    bat_a.bank = bank_index(BANK_SE_MAIN)
    bat_b.bank = bank_index(BANK_LEGEND)

    for letter, bat, probes in (("A", bat_a, [f"A{i}" for i in range(1, 6)]), ("B", bat_b, ["B1", "B2"])):
        ticks = [e[0] for e in bat.events]
        if ticks != sorted(ticks) or bat.events[0][2] != "PILOT" or ticks[0] != 0:
            print(f"FATAL: track {letter} schedule is malformed", file=sys.stderr)
            return 1
        if [e[2] for e in bat.events if e[2] in probes] != probes:
            print(f"FATAL: track {letter} is missing a probe", file=sys.stderr)
            return 1

    # A5 must open track 1 only after its second routine's Fin (A1's second routine: 20 ticks
    # of rest before the re-open, a 20-tick note, a 100-tick rest) and a settle on top.
    t = {e[2]: e[0] for e in bat_a.events}
    a1_fin = t["A1"] + (SHORT + SHORT + SECOND_REST + SETTLE) * TICKS_PER_SEC / SLOW_TPS
    if t["A5"] < a1_fin:
        print("FATAL: A5 opens track 1 before its second routine has ended", file=sys.stderr)
        return 1

    patched = bytearray(original)
    span_a = patch_track(patched, host_a, bat_a)
    span_b = patch_track(patched, host_b, bat_b)

    reparsed = Bcsar(bytes(patched))
    for name, bat, (s_abs, s_len) in ((SEQ_HOST_A, bat_a, span_a), (SEQ_HOST_B, bat_b, span_b)):
        chk = reparsed.sound_by_name(name)
        assert chk.volume == 127 and chk.bank_index == bat.bank, f"{name}: INFO poke mismatch"
        check_payload(bytes(patched[s_abs:s_abs + s_len]))

    sd_path = out_dir / "sd" / "luma" / "titles" / args.tid / Path(args.romfs_rel)
    sd_path.parent.mkdir(parents=True, exist_ok=True)
    sd_path.write_bytes(patched)

    unexpected, diffs = emit_manifest(out_dir, src_path, original, patched, ar, host_a, host_b,
                                      bat_a, bat_b, span_a, span_b, args.tid, args.romfs_rel)
    manifest = out_dir / "MANIFEST.md"
    text = manifest.read_text(encoding="utf-8").replace(
        "# Capture-cartridge v2 manifest",
        "# Capture-cartridge v5 manifest\n\nTimes are the nominal schedule in seconds from the "
        "start of a pass (the slow section counted at 20 ticks/s); each row is the tick of that "
        "probe's first marker. Take predicted note ticks from `caesar-play --trace`. "
        "See build_cartridge_v5.py.\n\n"
        "**A track index can be used only until its routine reaches Fin, once per play.** Every "
        "probe therefore has its own index, and the SECOND loop pass is SILENT on every track "
        "index used in the first pass (tracks 1 to 5 on track A, 1 to 3 on track B): only the "
        "pilot and track 0's markers repeat. That is expected, not a fault. The pilot at the "
        "loop jump marks the pass boundary.", 1)
    manifest.write_text(text, encoding="utf-8")
    if unexpected:
        print(f"FATAL: unexpected diffs at {[hex(s) for s in unexpected]}", file=sys.stderr)
        return 1

    print(f"cartridge v5 OK: {sd_path}")
    for letter, bat, host, span in (("A", bat_a, host_a, span_a), ("B", bat_b, host_b, span_b)):
        print(f"track {letter}: {bat.tick / TICKS_PER_SEC:.2f} s per pass, "
              f"{len(bat.buf)} of {span[1] - host.start_offset} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
