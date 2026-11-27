#!/usr/bin/env python3
"""Build the battery-v3 console capture cartridge.

Same mechanism as v1 and v2 (two StreetPass Mii Plaza music-player entries
hijacked in place; see build_cartridge.py and build_cartridge_v2.py, whose
primitives this reuses). v3 is written for the DSP tap (tools/dsp-tap), which
reads each voice's gains and pitch off the console every audio frame, so its
probes ask about timing and state rather than about sound:

  track A -> BGM_MAIN_Mii_Only_One, BANK_MEET_SE_MAIN (program 23, a looping
  tone with an instant envelope)
    A1  pan sweep, 17 bytes: the whole pan table, not five points of it
    A2  a tempo change under a held note: does the note end by ticks or by
        the time written at its note-on?
    A3  24 one-tick notes at 240 ticks/s, where a tick is shorter than an
        audio frame: which of them does the console sound at all?
    A4  a one-tick note with the damper down: held until the pedal lifts?
    A5  a length-0 note released by 0xC8
    A6  a long note under track mute mode 2 (release) and mode 3 (stop)
    A7  a second track that plays a long note and reaches Fin: is the note
        released there?

  track B -> BGM_DEN_EMPTY_LANDSCAPE, BANK_MEET_LEGEND
    B1  slow attacks (0xD0 100/110/118/124) on the clean program-9 tone: the
        rise, frame by frame, gives the envelope's starting level
    B2  a one-shot wave (program 45, 0.975 s) unbent, bent down and bent up:
        does it play to its end at the bent pitch?
    B3  a length-0 one-shot under note-wait: the marker note after it starts
        when the track stops waiting
    B4  one portamento glide at 120 and at 240 bpm: is its duration in
        seconds independent of tempo?
    B5  vibrato at depth 127, range 2 (the depth law at a second point)

Each battery opens with v2's pilot tone. Probe times in MANIFEST.md are
nominal (ticks / 96): the tempo excursions in A2, A3 and B4 and the note-wait
parks in B3 shift everything after them, so take predicted times from
`caesar-play --trace` on the built archive, not from the manifest.

Stdlib only. Never writes to the source path; output goes to --out.
"""

import argparse
import sys
from pathlib import Path

from build_cartridge import (
    Bcsar, enc_varint, check_payload, patch_track,
    TICKS_PER_SEC, SEQ_HOST_A, SEQ_HOST_B, DEFAULT_TID, DEFAULT_ROMFS_REL,
)
from build_cartridge_v2 import (
    Battery2, emit_manifest, BANK_SE_MAIN, BANK_LEGEND, PILOT_PROG, PITCH_PROG,
)

PAN_SWEEP = tuple(range(0, 128, 8)) + (127,)   # 17 bytes
ONE_TICK_NOTES = 24
ONE_TICK_TEMPO = 300          # x timebase 48 / 60 = 240 ticks/s: a tick is 4.17 ms
SLOW_RELEASE = 114            # a release slow enough to tell a release from a stop
ATTACK_BYTES = (100, 110, 118, 124)
ONESHOT_PROG = 45             # BANK_MEET_LEGEND: 22050 Hz, 21494 frames (0.975 s), root 60
BENDS = (0, -64, 63)          # of bend range 12: 0, -6.0 and +5.9 semitones
FIN_TRACK = 1                 # both hosts allocate it (INFO masks 0x3F and 0x0F)


def wait_ticks(bat, ticks):
    """A rest counted in ticks, for stretches where the tempo is not 120."""
    bat.emit(b"\x80" + enc_varint(ticks), adv=ticks)


def held_note(bat, key, vel, ticks):
    """A note the track does not wait for (note-wait off around it)."""
    bat.set_notewait(False)
    bat.note(key, vel, ticks)
    bat.set_notewait(True)


def bend(bat, value):
    bat.emit(bytes([0xC4, value & 0xFF]))


def assemble_a(loop_target):
    bat = Battery2(BANK_SE_MAIN)
    bat.setup_and_pilot()

    for pan in PAN_SWEEP:
        bat.cc(0xC0, pan)
        bat.probe_note("A1", f"pan sweep byte {pan}", 60, 110, 48, 0.25)
    bat.cc(0xC0, 64)

    # 192 ticks are 2.0 s at 120 bpm; at 240 bpm they pass in 1.0 s.
    bat.mark("A2", "192-tick note started at 120 bpm, tempo 240 set right after")
    held_note(bat, 60, 110, 192)
    bat.tempo(240)
    wait_ticks(bat, 384)
    bat.tempo(120)
    bat.rest(0.5)

    bat.tempo(ONE_TICK_TEMPO)
    bat.mark("A3", f"{ONE_TICK_NOTES} one-tick notes, 48 ticks apart, at 240 ticks/s (keys 60..71 twice)")
    for i in range(ONE_TICK_NOTES):
        bat.note(60 + i % 12, 110, 1)
        wait_ticks(bat, 47)
    bat.tempo(120)
    bat.rest(0.5)

    bat.mark("A4", "damper down, a one-tick note, damper up 2.0 s later")
    bat.cc(0xDF, 127)
    bat.note(64, 110, 1)
    bat.rest(2.0)
    bat.cc(0xDF, 0)
    bat.rest(0.5)

    bat.cc(0xD3, SLOW_RELEASE)
    bat.mark("A5", f"length-0 note, 0xC8 after 1.5 s (release byte {SLOW_RELEASE})")
    held_note(bat, 62, 110, 0)
    bat.rest(1.5)
    bat.cc(0xC8, 0)
    bat.rest(1.5)

    for mode in (2, 3):
        bat.mark("A6", f"480-tick note, 0xDD {mode} after 1.0 s (release byte {SLOW_RELEASE})")
        held_note(bat, 65, 110, 480)
        bat.rest(1.0)
        bat.cc(0xDD, mode)
        bat.rest(1.5)
        bat.cc(0xDD, 0)

    bat.mark("A7", f"track {FIN_TRACK} opened: a 480-tick note, then Fin 0.5 s later")
    open_at = len(bat.buf)
    bat.emit(bytes([0x88, FIN_TRACK, 0, 0, 0]))
    bat.rest(3.0)
    bat.env_reset()
    bat.finish(loop_target)

    # The second track's routine sits after the loop jump, where track 0 never
    # runs. Offsets are relative to the sequence data, like the loop target.
    routine = loop_target + len(bat.buf)
    bat.buf[open_at + 2:open_at + 5] = routine.to_bytes(3, "big")
    bat.buf += (b"\x81" + enc_varint(PILOT_PROG)
                + bytes([0xC1, 127, 0xC0, 64, 0xD3, SLOW_RELEASE, 0xC7, 0])
                + bytes([67, 110]) + enc_varint(480)
                + bytes([0xC7, 1]) + b"\x80" + enc_varint(48) + b"\xff")
    return bat


def assemble_b(loop_target):
    bat = Battery2(BANK_LEGEND)
    bat.setup_and_pilot()

    bat.prg(PITCH_PROG)
    for attack in ATTACK_BYTES:
        bat.cc(0xD0, attack)
        bat.probe_note("B1", f"attack byte {attack}", 60, 127, 144, 0.5)
    bat.env_reset()

    bat.prg(ONESHOT_PROG)
    bat.cc(0xC5, 12)
    for value in BENDS:
        bend(bat, value)
        bat.mark("B2", f"one-shot wave, bend {value} of range 12")
        held_note(bat, 60, 110, 240)
        bat.rest(2.5)

    for value in BENDS[:2]:
        bend(bat, value)
        bat.mark("B3", f"length-0 one-shot under note-wait, bend {value}; then a marker note")
        bat.note(60, 110, 0)
        bend(bat, 0)
        bat.prg(PITCH_PROG)
        bat.note(72, 100, 24)
        bat.prg(ONESHOT_PROG)
        bat.rest(0.5)
    bend(bat, 0)

    bat.prg(PITCH_PROG)

    def glide(label, origin_ticks, glide_ticks):
        bat.mark("B4", label + " [origin]")
        bat.note(60, 120, origin_ticks)
        bat.cc(0xCE, 1)
        bat.cc(0xCF, 48)
        bat.mark("B4", label + " [glide]")
        bat.note(63, 120, glide_ticks)
        bat.cc(0xCE, 0)

    glide("portamento +3 st, time byte 48, 120 bpm", 48, 240)
    bat.rest(0.5)
    bat.tempo(240)
    glide("portamento +3 st, time byte 48, 240 bpm", 96, 480)
    wait_ticks(bat, 96)
    bat.tempo(120)

    bat.cc(0xCC, 0)
    bat.cc(0xCD, 2)
    bat.cc(0xCA, 127)
    bat.lfo_delay0()
    bat.cc(0xCB, 48)
    bat.probe_note("B5", "vibrato depth 127, range 2 (1.98 semitones predicted)", 60, 120, 384, 0.4)
    bat.cc(0xCA, 0)

    bat.finish(loop_target)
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
        "# Capture-cartridge v3 manifest\n\nProbe times are nominal (ticks / 96); see build_cartridge_v3.py.", 1)
    manifest.write_text(text, encoding="utf-8")
    if unexpected:
        print(f"FATAL: unexpected diffs at {[hex(s) for s in unexpected]}", file=sys.stderr)
        return 1

    print(f"cartridge v3 OK: {sd_path}")
    for letter, bat, host, span in (("A", bat_a, host_a, span_a), ("B", bat_b, host_b, span_b)):
        print(f"track {letter}: {bat.tick / TICKS_PER_SEC:.1f} s nominal, "
              f"{len(bat.buf)} of {span[1] - host.start_offset} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
