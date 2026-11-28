#!/usr/bin/env python3
"""Build the battery-v4 console capture cartridge: the OpenTrack probes.

Same mechanism as v1 to v3 (two StreetPass Mii Plaza music-player entries
hijacked in place; build_cartridge.py, build_cartridge_v2.py and
build_cartridge_v3.py supply the primitives this reuses). v4 asks the console
one question the player has so far answered from the engine's disassembly
alone: what does command 0x88 (OpenTrack: track index, 3-byte big-endian
target offset) do? The model, as src/play/SeqRuntime.cpp implements it:

  - tracks run concurrently on one tick clock and are visited in index order
    within a tick;
  - a 0x88 does nothing when its target is the track running it, when the
    index is 16 or more, or when the sound's INFO allocation mask leaves the
    index out;
  - otherwise it closes the target if it is running, releasing the notes it is
    sounding at that moment, and starts it at the new offset with freshly
    initialised track parameters;
  - so the newly opened track runs its first command in the same tick when its
    index is higher than the opener's, and in the next tick when it is lower.

Track B is v3's track B, unchanged (imported). Track A is new, on the same host
as v3's track A: BGM_MAIN_Mii_Only_One, BANK_MEET_SE_MAIN, program 23 (a looping
tone with an instant envelope). Its INFO allocation mask is 0x3F: tracks 0 to 5
exist, 6 to 15 do not (the builder reads the mask and refuses any other).

The battery opens with v2's pilot tone, then runs every probe at a SLOW TICK:
tempo 25 x timebase 48 / 60 = 20 ticks/s, so one tick is 50 ms (about ten audio
frames) and "same tick" against "next tick" is unmistakable in a capture. Tempo
is restored to 120 before the loop. In every probe the opener plays a short
MARKER note (4 ticks, note-wait off, a key no routine uses) at the tick of its
0x88, so the capture shows the open tick itself and each routine's first note
can be timed against it. Every note in the battery has its own key (markers in
the octave above the pilot, routine notes in the octave below it), so a capture
pairs each voice with its command unambiguously. Every routine sets program,
volume 127, pan 64 and release byte 114 (a tail of about 0.88 s, to tell a
release from a stop) unless its probe says otherwise.

  A1  track 0 rests 40 ticks, then opens track 1 (a 20-tick note).
      Model: the note starts in the marker's tick.
  A2  track 0 opens track 6 (a 20-tick note); 2 s later opens track 5 on the
      same routine. Model: nothing from track 6, the note from track 5. A voice
      from track 6 would mean the console's mask does not stop the open.
  A3  track 0 opens track 1 (a 100-tick note); 20 ticks later re-opens track 1
      on a second routine (a 20-tick note on another key). Model: the first note
      is released in the tick of the second marker and the second note starts in
      that same tick (track 1 is visited after track 0).
  A4  track 0 opens track 1 (a 100-tick note) and track 2; track 2 rests 20
      ticks and re-opens track 1 on a second routine, playing its own marker in
      that tick. Model: the first note is released in the marker's tick and the
      second note starts ONE TICK AFTER the marker (track 1 was visited before
      track 2 in that tick).
  A5  track 0 opens track 1, whose routine plays a 100-tick note without
      waiting, rests 20 ticks, opens track 1 itself on a second routine, rests
      40 ticks and ends. Model: no second note (a track cannot open itself); the
      first note is cut where the track ends (Fin releases), not at the
      self-open. A second note would mean the self-open restarted the track.
  A6  track 0 opens track 3 on routine X and, in the same tick, opens track 3
      again on routine Y (20-tick notes on two keys). Model: only Y's note.
  A7  track 0 opens track 1 on a routine that sets volume 40 and pan 0 and plays
      a 20-tick note; 2 s later re-opens track 1 on a routine that sets neither
      and plays a 20-tick note. Model: the second note at full volume and centre
      pan (the open resets the track's parameters).

Probes are separated by at least 2 s after the last note a probe could still be
sounding (the 100-tick notes counted at their full length, so a console that
ignores the release is not cut short by the next probe). Probe times in
MANIFEST.md are the nominal schedule in seconds from the start of a pass; take
predicted note ticks and times from `caesar-play --trace` on the built archive.

Stdlib only. Never writes to the source path; output goes to --out.
"""

import argparse
import sys
from pathlib import Path

from build_cartridge import (
    Bcsar, check_payload, patch_track, u32,
    TICKS_PER_SEC, SEQ_HOST_A, SEQ_HOST_B, DEFAULT_TID, DEFAULT_ROMFS_REL,
)
from build_cartridge_v2 import (
    Battery2, emit_manifest, BANK_SE_MAIN, BANK_LEGEND, PILOT_PROG, PILOT_KEY,
)
from build_cartridge_v3 import (
    assemble_b, wait_ticks, held_note, SLOW_RELEASE,
)

SLOW_BPM = 25                 # x timebase 48 / 60 = 20 ticks/s: a tick is 50 ms
SLOW_TPS = SLOW_BPM * 48 / 60
MARKER_TICKS = 4              # a marker note lasts 0.2 s
MARKER_VEL = 100
NOTE_VEL = 110
SHORT = 20                    # a routine's short note: 1.0 s
LONG = 100                    # a routine's long note: 5.0 s
SETTLE = 40                   # rest after the last note could end: 2.0 s, against a 0.88 s tail
ALLOC_MASK_A = 0x3F           # tracks 0 to 5 exist on the track A host

# One key per note in the battery. Markers sit above the pilot (60), routine
# notes below it.
MARKER_KEYS = {"A1": 72, "A2a": 73, "A2b": 74, "A3a": 75, "A3b": 76, "A4a": 77,
               "A4b": 78, "A5a": 79, "A5b": 80, "A6": 81, "A7a": 82, "A7b": 83}
NOTE_KEYS = {"A1": 48, "A2": 49, "A3a": 50, "A3b": 51, "A4a": 52, "A4b": 53,
             "A5a": 54, "A5b": 55, "A6x": 56, "A6y": 57, "A7a": 58, "A7b": 59}
ALL_KEYS = [PILOT_KEY] + list(MARKER_KEYS.values()) + list(NOTE_KEYS.values())


class Battery4(Battery2):
    """Battery2 whose tick accounting follows the tempo in force, so the
    manifest's times stay real seconds through the slow section and
    rest(seconds) means seconds there too. A routine is a Battery4 built at the
    slow rate (`tps`); its 0x88 target offsets are filled in by link()."""

    def __init__(self, bank, tps=TICKS_PER_SEC):
        super().__init__(bank)
        self.tps = tps
        self.opens = []        # (offset of the 3 target bytes in buf, routine name)

    def emit(self, data, adv=0):
        super().emit(data, adv * TICKS_PER_SEC / self.tps)

    def tempo(self, bpm):
        super().tempo(bpm)
        self.tps = bpm * 48 / 60

    def rest(self, seconds):
        ticks = round(seconds * self.tps)
        if ticks > 0:
            wait_ticks(self, ticks)

    def open_track(self, index, routine):
        self.emit(bytes([0x88, index]))
        self.opens.append((len(self.buf), routine))
        self.emit(b"\x00\x00\x00")


def marker(bat, key):
    """The marker note: 4 ticks, note-wait off, at the tick of the 0x88 after it."""
    held_note(bat, key, MARKER_VEL, MARKER_TICKS)


def routine(volume=127, pan=64, release=SLOW_RELEASE):
    """A track routine with its explicit state; None leaves that state to the
    track's fresh defaults (what an open initialises it to)."""
    r = Battery4(BANK_SE_MAIN, tps=SLOW_TPS)
    r.set_notewait(True)
    r.prg(PILOT_PROG)
    if volume is not None:
        r.cc(0xC1, volume)
    if pan is not None:
        r.cc(0xC0, pan)
    if release is not None:
        r.cc(0xD3, release)
    return r


def note_routine(key, ticks, **state):
    r = routine(**state)
    r.note(key, NOTE_VEL, ticks)
    r.emit(b"\xff")
    return r


def assemble_a(loop_target):
    bat = Battery4(BANK_SE_MAIN)
    bat.setup_and_pilot()
    bat.tempo(SLOW_BPM)
    routines = {}

    wait_ticks(bat, 40)
    bat.mark("A1", "marker 72 + open track 1 after 40 ticks of rest; track 1: key 48, 20 ticks "
             "(model: starts in the marker's tick)")
    marker(bat, MARKER_KEYS["A1"])
    bat.open_track(1, "r1")
    routines["r1"] = note_routine(NOTE_KEYS["A1"], SHORT)
    wait_ticks(bat, SHORT + SETTLE)

    bat.mark("A2", "marker 73 + open track 6 (not allocated), +40 ticks marker 74 + open track 5, "
             "same routine: key 49, 20 ticks (model: nothing from 6, the note from 5)")
    marker(bat, MARKER_KEYS["A2a"])
    bat.open_track(6, "r2")
    wait_ticks(bat, 40)
    marker(bat, MARKER_KEYS["A2b"])
    bat.open_track(5, "r2")
    routines["r2"] = note_routine(NOTE_KEYS["A2"], SHORT)
    wait_ticks(bat, SHORT + SETTLE)

    bat.mark("A3", "marker 75 + open track 1 (key 50, 100 ticks), +20 ticks marker 76 + re-open track 1 "
             "(key 51, 20 ticks) (model: first note released at marker 76, second note in that tick)")
    marker(bat, MARKER_KEYS["A3a"])
    bat.open_track(1, "r3a")
    routines["r3a"] = note_routine(NOTE_KEYS["A3a"], LONG)
    wait_ticks(bat, 20)
    marker(bat, MARKER_KEYS["A3b"])
    bat.open_track(1, "r3b")
    routines["r3b"] = note_routine(NOTE_KEYS["A3b"], SHORT)
    wait_ticks(bat, LONG - 20 + SETTLE)

    bat.mark("A4", "marker 77 + open tracks 1 (key 52, 100 ticks) and 2; track 2 +20 ticks marker 78 + "
             "re-open track 1 (key 53, 20 ticks) (model: first note released at marker 78, "
             "second note one tick after it)")
    marker(bat, MARKER_KEYS["A4a"])
    bat.open_track(1, "r4a")
    bat.open_track(2, "r4t2")
    routines["r4a"] = note_routine(NOTE_KEYS["A4a"], LONG)
    t2 = routine(release=None)
    wait_ticks(t2, 20)
    marker(t2, MARKER_KEYS["A4b"])
    t2.open_track(1, "r4b")
    wait_ticks(t2, MARKER_TICKS + 2)        # Fin must not release the marker note
    t2.emit(b"\xff")
    routines["r4t2"] = t2
    routines["r4b"] = note_routine(NOTE_KEYS["A4b"], SHORT)
    wait_ticks(bat, LONG + SETTLE)

    bat.mark("A5", "marker 79 + open track 1; track 1: key 54 100 ticks unwaited, +20 ticks marker 80 + "
             "open track 1 itself (key 55, 20 ticks), +40 ticks Fin (model: no key 55; key 54 released "
             "at the Fin, 60 ticks in)")
    marker(bat, MARKER_KEYS["A5a"])
    bat.open_track(1, "r5a")
    r5a = routine()
    held_note(r5a, NOTE_KEYS["A5a"], NOTE_VEL, LONG)
    wait_ticks(r5a, 20)
    marker(r5a, MARKER_KEYS["A5b"])
    r5a.open_track(1, "r5b")
    wait_ticks(r5a, 40)
    r5a.emit(b"\xff")
    routines["r5a"] = r5a
    routines["r5b"] = note_routine(NOTE_KEYS["A5b"], SHORT)
    wait_ticks(bat, LONG + SETTLE)

    bat.mark("A6", "marker 81 + open track 3 on routine X (key 56) and, in the same tick, on routine Y "
             "(key 57), 20 ticks each (model: only key 57)")
    marker(bat, MARKER_KEYS["A6"])
    bat.open_track(3, "r6x")
    bat.open_track(3, "r6y")
    routines["r6x"] = note_routine(NOTE_KEYS["A6x"], SHORT)
    routines["r6y"] = note_routine(NOTE_KEYS["A6y"], SHORT)
    wait_ticks(bat, SHORT + SETTLE)

    bat.mark("A7", "marker 82 + open track 1 (key 58, volume 40, pan 0, 20 ticks), +40 ticks marker 83 + "
             "re-open track 1 setting neither (key 59, 20 ticks) (model: second note volume 127, pan 64)")
    marker(bat, MARKER_KEYS["A7a"])
    bat.open_track(1, "r7a")
    routines["r7a"] = note_routine(NOTE_KEYS["A7a"], SHORT, volume=40, pan=0)
    wait_ticks(bat, 40)
    marker(bat, MARKER_KEYS["A7b"])
    bat.open_track(1, "r7b")
    routines["r7b"] = note_routine(NOTE_KEYS["A7b"], SHORT, volume=None, pan=None)
    wait_ticks(bat, SHORT + SETTLE)

    bat.tempo(120)
    bat.finish(loop_target)
    link(bat, loop_target, routines)
    return bat


def link(bat, loop_target, routines):
    """Append the routines after the loop jump, where track 0 never runs, and
    point every 0x88 at its routine. Offsets are relative to the sequence data,
    like the loop target."""
    placed = {}
    for name, r in routines.items():
        placed[name] = len(bat.buf)
        bat.buf += r.buf
    for base, opens in [(0, bat.opens)] + [(placed[n], r.opens) for n, r in routines.items()]:
        for pos, name in opens:
            bat.buf[base + pos:base + pos + 3] = (loop_target + placed[name]).to_bytes(3, "big")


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

    mask = u32(ar.data, host_a.start_off_field - 8)
    if mask != ALLOC_MASK_A:
        print(f"FATAL: {SEQ_HOST_A} allocates tracks {mask:#x}, the probes need {ALLOC_MASK_A:#x}",
              file=sys.stderr)
        return 1
    if len(set(ALL_KEYS)) != len(ALL_KEYS):
        print("FATAL: two notes in the battery share a key", file=sys.stderr)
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

    for letter, bat in (("A", bat_a), ("B", bat_b)):
        ticks = [e[0] for e in bat.events]
        if ticks != sorted(ticks) or bat.events[0][2] != "PILOT" or ticks[0] != 0:
            print(f"FATAL: track {letter} schedule is malformed", file=sys.stderr)
            return 1
    if [e[2] for e in bat_a.events if e[2].startswith("A")] != [f"A{i}" for i in range(1, 8)]:
        print("FATAL: track A is missing a probe", file=sys.stderr)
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
        "# Capture-cartridge v4 manifest\n\nTrack A times are the nominal schedule in seconds from the "
        "start of a pass (the slow section counted at 20 ticks/s); each row is the tick of that "
        "probe's first marker. Take predicted note ticks from `caesar-play --trace`. "
        "See build_cartridge_v4.py.", 1)
    manifest.write_text(text, encoding="utf-8")
    if unexpected:
        print(f"FATAL: unexpected diffs at {[hex(s) for s in unexpected]}", file=sys.stderr)
        return 1

    print(f"cartridge v4 OK: {sd_path}")
    for letter, bat, host, span in (("A", bat_a, host_a, span_a), ("B", bat_b, host_b, span_b)):
        print(f"track {letter}: {bat.tick / TICKS_PER_SEC:.1f} s nominal, "
              f"{len(bat.buf)} of {span[1] - host.start_offset} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
