#!/usr/bin/env python3
"""Build the battery-v6 console capture cartridge: what a re-open of a running track
keeps beyond volume and pan, and four older pitch and pan questions.

Battery v5 (build_cartridge_v5.py) settled on the console that a 0x88 to a RUNNING track
releases its sounding notes and restarts it at the new offset, and that the restarted
track KEEPS its parameters (measured for volume and pan only). For everything else that
rests on the engine's open routine (0x14D8B0), which resets only the wait, the
note-finish wait and the call stack: tie mode, note-wait, the armed sweep and the
armed portamento start key should all stand as well. Probes A1 to A4 ask the console.
A5 and B1 to B3 are four old questions about pan and pitch the player answers from the
disassembly alone.

The model, as src/play/SeqRuntime.cpp implements it (openTrack, processTrack, the note
arm, the 0xC7, 0xC8, 0xC9, 0xCE, 0xCF, 0xE3, 0xC0 and 0xDC arms):

  - tracks run on one tick clock and are visited in index order within a tick;
  - a 0x88 to a running track releases its sounding notes at that moment (a tied voice
    included) and restarts it at the new offset, in the same tick when the opener's index
    is lower than the target's and one tick later when it is higher; every parameter of
    the track stands;
  - a track that reaches Fin is gone for the rest of the play.

THE CONSTRAINT THAT SHAPES EVERYTHING, as in v5: a track index can be used only until
its routine reaches Fin, once per play. So every probe has its own index; a routine
that is to be re-opened is kept alive with a long rest after its notes (the builder
checks that it is still running at the re-open); and the SECOND loop pass is SILENT on
every track index used in the first (expected, not a fault: only the pilot and the
opener's own markers repeat). The pilot at the loop jump marks the pass boundary.

The conventions are v4's and v5's: the slow tick (tempo 25 x timebase 48 / 60 = 20
ticks/s, one tick 50 ms, restored to 120 before the loop); the opener plays a 4-tick
MARKER note (note-wait off, a key no routine uses) in the tick of each 0x88 (and, in B2,
of each tempo change, which the capture could not otherwise place); every note has its
own key (markers above the pilot, routine notes below it; a note that is retuned or
glides counts by its command's key); release byte 114 on every routine note that may be
cut (a tail of about 0.88 s tells a release from a stop); at least 2 s of settling after
the last note a probe could still be sounding.

Track A -> BGM_MAIN_Mii_Only_One, BANK_MEET_SE_MAIN, INFO allocation mask 0x3F (tracks 1
to 5; the builder refuses any other mask). Program 23 throughout. The opener (track 0)
opens each probe's track on routine X, and 40 ticks later (2 s) re-opens it on routine Y.

  A1  tie, track 1.  X: tie on (0xC8 1), a 20-tick note, a 200-tick rest. Y has no
      tie command: a 10-tick note, a 10-tick note on another key (+5 semitones), a
      30-tick rest, Fin. X is the control: tie holds its voice until the re-open (2.0 s),
      not 20 ticks; a voice that ends at tick 20 means tie does not work as modelled and Y
      cannot be read. Tie KEPT: Y's first note starts ONE voice in the re-open tick, the
      second note retunes it 10 ticks later (no second start; the pitch steps up 5
      semitones) and the voice lasts to Y's Fin, 50 ticks after the re-open. Tie RESET:
      Y plays two separate 10-tick voices.
  A2  note-wait, track 2.  X: note-wait off (0xC7 0), a 20-tick note, a 200-tick rest. Y
      has no 0xC7 (the builder strips the one routine() would put first): two 20-tick
      notes on two keys back to back, a 40-tick rest, Fin. Note-wait KEPT (off): both of
      Y's notes start in the re-open tick. RESET (the engine's default is on): the second
      starts 20 ticks after the first.
  A3  armed sweep, track 3.  X: a 10-tick note, 0xE3 +5 semitones (320 in 1/64-semitone
      units), a 200-tick rest with no note. Y: one 40-tick note. KEPT: Y's note starts 5
      semitones off its key and glides linearly (in semitones) to it over the note's
      written gate, 2.0 s. RESET: it starts on its key. This is also the first console
      reading of what 0xE3 does to a note: the glide time, shape and direction.
  A4  armed start key, track 4.  X: a 10-tick note, 0xCF 40 (a glide of about one second
      over 4 semitones), 0xC9 with a start key 4 semitones above Y's key, a 200-tick rest.
      Y: one 40-tick note. KEPT: Y glides down from the 0xC9 key over about 1 s (the
      player's law 0.978 s). RESET (portamento off again): no glide, the note starts on
      its key. Another origin: the glide starts from X's note key (4 semitones below Y's)
      or from 60, the engine's default origin (1 semitone above Y's). No glide at all
      cannot tell a reset from a 0xC9 that does not turn portamento on; B1 settles that
      (its first glide has no 0xCE either). This is also the first console reading of 0xC9.
  A5  pan under a note, track 5.  No re-open. One routine: a 100-tick note it does not
      wait for, at pan 64; 20 ticks in, pan 0 (0xC0 0); 20 ticks later init pan (0xDC) 96;
      20 ticks later pan 127; a 40-tick rest to the end of the note, Fin. The player
      follows the track's pan and init pan every frame (four segments, four lane gain
      pairs: 0.5305 / 0.5305, then 0.7502 / 0, then 0.6480 / 0.3780, then 0 / 0.7502 at
      velocity 110, lanes 0 / 1). A note that keeps what it had at note-on holds the
      first pair throughout; one that follows pan but latches init pan skips the third.

Track B -> BGM_DEN_EMPTY_LANDSCAPE, BANK_MEET_LEGEND, INFO allocation mask 0x0F (tracks 1
to 3). Program 23 again (the sustained loop of v5's track B). The builder refuses any
other mask. The probes are scheduled B2, B3, B1: B1 is by far the longest (an octave at
a time byte of 127 takes 29.6 s, at 200 unclamped 73.3 s) and a capture that stops at
the tap's 90 s cap should lose its tail and nothing else.

  B1  portamento byte above 127, track 1.  One routine: 0xCF 127, 0xC9 a key an octave
      below, a note long enough for the slower reading to finish; then 0xCF 200, 0xC9
      another key an octave below, a second such note. The player clamps the byte to 127,
      so both glides take the same 29.6 s. If the engine uses the whole byte (the law is
      1/byte^2) the second takes 73.3 s, 2.5 times as long; if it keeps only the low
      seven bits (200 -> 72) it takes 9.5 s. B1_SEMITONES shortens it (5 semitones: 12.3,
      30.6, 4.0 s).
  B2  tempo change during a glide, track 2.  One glide of 7.5 s (0xCF 64, an octave) on a
      230-tick note. Track 0 doubles the tempo (25 -> 50 bpm) 3.75 s in, half-way through
      the glide, and restores it 2 s later. The player's glide is a wall-clock rate
      (1.6 semitones/s) and does not change; a glide that follows the tempo runs twice as
      fast for those 2 s and arrives about 1.9 s early.
  B3  a glide re-opened, track 3.  X: 0xCF 64, 0xC9 an octave below, a 160-tick note it
      does not wait for (an octave glide of 7.5 s), a 200-tick rest. 3.75 s in, half-way
      through the glide, track 0 re-opens it on Y: one plain 100-tick note a minor third
      up from X's key. X's voice is released at the re-open like any other note. The
      player keeps the portamento settings and nothing else of the glide: Y's note
      starts at X's note key (the origin is the last note's key), 6 semitones above where
      X's glide had reached, and glides up to its own key over 1.9 s. A glide that was
      inherited would start where X's voice was; a reset portamento would start on Y's
      key.

Probe times in MANIFEST.md are the nominal schedule in seconds from the start of a pass
(the slow section counted at 20 ticks/s); take predicted note ticks, times, gates, start
rates and lane gains from `caesar-play --trace` on the built archive.

Stdlib only. Never writes to the source path; output goes to --out.
"""

import argparse
import math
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
    SLOW_BPM, SLOW_TPS, NOTE_VEL, SHORT, LONG, SETTLE, ALLOC_MASK_A,
)
from build_cartridge_v5 import ALLOC_MASK_B, KEEP_ALIVE

# One index per probe (a track index is usable once per play).
PROBE_TRACK_A = {"A1": 1, "A2": 2, "A3": 3, "A4": 4, "A5": 5}
PROBE_TRACK_B = {"B1": 1, "B2": 2, "B3": 3}
PROBES_A = ["A1", "A2", "A3", "A4", "A5"]
PROBES_B = ["B2", "B3", "B1"]          # the long one last, see the docstring

# Track A ---------------------------------------------------------------------------
REOPEN_AT = 40                # ticks (2 s) from the first open to the re-open
TIE_STEP = 5                  # A1: Y's second note is this many semitones above its first
Y1_TICKS = 10                 # A1: Y's two notes
A1_Y_REST = 30
A2_Y_REST = 40                # A2: the rest after Y's two notes
A3_X_NOTE = 10                # A3 and A4: X's one note
A34_Y_NOTE = 40               # A3 and A4: Y's one note (2.0 s)
SWEEP_SEMIS = 5               # A3: the armed sweep, in semitones (0xE3 takes 1/64 semitone)
PORTA_BYTE_A4 = 40            # A4: 4 semitones at byte 40 take 0.978 s under the player's law
PORTA_OFFSET_A4 = 4           # A4: the 0xC9 start key sits this far above Y's key
A5_PAN_AT = (20, 40, 60)      # A5: ticks into the note of pan 0, init pan, pan 127
A5_INIT_PAN = 96              # A5: init pan (+0.508 in the player's position domain)

# Markers sit above the pilot (60), routine notes below it. One key per note in a track.
MARKER_KEYS_A = {"A1a": 72, "A1b": 73, "A2a": 74, "A2b": 75, "A3a": 76, "A3b": 77,
                 "A4a": 78, "A4b": 79, "A5": 80}
NOTE_KEYS_A = {"A1x": 48, "A1y1": 49, "A1y2": 49 + TIE_STEP, "A2x": 50, "A2y1": 51, "A2y2": 52,
               "A3x": 53, "A3y": 57, "A4x": 55, "A4y": 59, "A5": 58}
# Pitches that are not note keys but that a voice starts from: no other note may sit there.
ORIGIN_PITCHES_A = {"A3 sweep start": NOTE_KEYS_A["A3y"] + SWEEP_SEMIS,
                    "A4 portamento start key": NOTE_KEYS_A["A4y"] + PORTA_OFFSET_A4}

# Track B ---------------------------------------------------------------------------
# The player's portamento law (SeqRuntime.cpp portaDurationSamples): 2.841 semitones/s at
# time byte 48, rate proportional to 1/byte^2, in wall-clock seconds. It sizes the notes
# below, with a margin; the trace gives the exact figures.
PORTA_ST_PER_S_AT_48 = 2.841
B1_SEMITONES = 5              # the interval of both B1 glides: a fourth, so a pass (82.75 s) fits the tap's 90 s cap; an octave makes it 144.75 s
B1_ARRIVAL_S = 4.0            # seconds of the note after the slowest reading's glide ends
B1_BYTES = (127, 200)         # the second is above the 7-bit range
B2_BYTE = 64                  # an octave takes 7.5 s
B2_SEMITONES = 12
B2_FAST_AT = 75               # ticks into the note (3.75 s) of the tempo doubling
B2_FAST_BPM = 2 * SLOW_BPM
B2_FAST_TICKS = 80            # ticks at the doubled tempo (2.0 s) before the restore
B2_NOTE = 230                 # ticks: 75 + 80 + 75, arrives about 2 s before it ends
B3_BYTE = 64
B3_SEMITONES = 12
B3_X_NOTE = 160               # X's unwaited note (8.0 s) against a 7.5 s glide
B3_REOPEN_AT = 75             # ticks (3.75 s): half-way through the glide
B3_Y_STEP = 3                 # Y's key above X's key
B3_Y_NOTE = LONG              # Y's note: 1.9 s of glide and a settled pitch after it

MARKER_KEYS_B = {"B2a": 72, "B2fast": 73, "B2back": 74, "B3a": 75, "B3b": 76, "B1": 77}
NOTE_KEYS_B = {"B1a": 55, "B1b": 56, "B2": 57, "B3x": 58, "B3y": 58 + B3_Y_STEP}
START_KEYS_B = {"B1a": NOTE_KEYS_B["B1a"] - B1_SEMITONES, "B1b": NOTE_KEYS_B["B1b"] - B1_SEMITONES,
                "B2": NOTE_KEYS_B["B2"] - B2_SEMITONES, "B3x": NOTE_KEYS_B["B3x"] - B3_SEMITONES}


def glide_seconds(byte, semitones):
    return semitones * byte * byte / (PORTA_ST_PER_S_AT_48 * 48 * 48)


def round_up_ticks(seconds):
    """Seconds as slow-tick ticks, rounded up to a multiple of 10 (0.5 s)."""
    return int(math.ceil(seconds * SLOW_TPS / 10.0) * 10)


# The B1 notes: the glide at the player's law plus 3 % (the engine's 5 ms steps run 2.3 %
# long against the player's wall clock, and 30.2 s is the formula's own figure for 127),
# plus seconds to see the arrival.
B1_NOTES = tuple(round_up_ticks(glide_seconds(b, B1_SEMITONES) * 1.03 + B1_ARRIVAL_S) for b in B1_BYTES)


def bare_routine(**state):
    """routine() without its leading 0xC7 1, for a routine that must leave the track's
    note-wait as it found it."""
    r = routine(**state)
    assert bytes(r.buf[:2]) == b"\xc7\x01", "routine() no longer starts with 0xC7 1"
    del r.buf[:2]
    return r


def fin(r):
    r.emit(b"\xff")
    return r


def assert_running(probe, x_ticks, reopen_at):
    """The routine to be re-opened must still be running at the re-open."""
    if x_ticks <= reopen_at:
        raise ValueError(f"{probe}: routine X ends at tick {x_ticks}, before the re-open at {reopen_at}")


def assemble_a(loop_target):
    bat = Battery4(BANK_SE_MAIN)
    bat.setup_and_pilot()
    bat.tempo(SLOW_BPM)
    mk, nk = MARKER_KEYS_A, NOTE_KEYS_A
    routines = {}

    wait_ticks(bat, SETTLE)

    # A1. tie kept or reset. X is 20 ticks of waited note under tie, then a 200-tick rest.
    t = PROBE_TRACK_A["A1"]
    bat.mark("A1", f"marker 72 + open track {t} (tie on, key 48, 20 ticks, rest 200), +40 ticks marker 73 + "
             "re-open it with no tie command (key 49 10 ticks, key 54 10 ticks, rest 30, Fin) "
             "(model: X voice held to the re-open, Y one voice retuned +5 semitones at +10 ticks, "
             "released at Y's Fin 50 ticks in)")
    marker(bat, mk["A1a"])
    bat.open_track(t, "a1x")
    x = routine()
    x.cc(0xC8, 1)
    x.note(nk["A1x"], NOTE_VEL, SHORT)
    wait_ticks(x, KEEP_ALIVE)
    routines["a1x"] = fin(x)
    assert_running("A1", SHORT + KEEP_ALIVE, REOPEN_AT)
    wait_ticks(bat, REOPEN_AT)
    marker(bat, mk["A1b"])
    bat.open_track(t, "a1y")
    y = routine()
    y.note(nk["A1y1"], NOTE_VEL, Y1_TICKS)
    y.note(nk["A1y2"], NOTE_VEL, Y1_TICKS)
    wait_ticks(y, A1_Y_REST)
    routines["a1y"] = fin(y)
    a1_end = REOPEN_AT + 2 * Y1_TICKS + A1_Y_REST        # the tied voice lasts to Y's Fin
    wait_ticks(bat, a1_end - REOPEN_AT + SETTLE)

    # A2. note-wait kept (off) or reset (on). X turns note-wait off and plays one note.
    t = PROBE_TRACK_A["A2"]
    bat.mark("A2", f"marker 74 + open track {t} (note-wait off, key 50 20 ticks, rest 200), +40 ticks marker "
             "75 + re-open it with no 0xC7 (key 51 20 ticks, key 52 20 ticks, rest 40, Fin) "
             "(model: both Y notes in the re-open tick)")
    marker(bat, mk["A2a"])
    bat.open_track(t, "a2x")
    x = bare_routine()
    x.set_notewait(False)
    x.note(nk["A2x"], NOTE_VEL, SHORT)
    wait_ticks(x, KEEP_ALIVE)
    routines["a2x"] = fin(x)
    assert_running("A2", KEEP_ALIVE, REOPEN_AT)          # note-wait is off: the rest starts at tick 0
    wait_ticks(bat, REOPEN_AT)
    marker(bat, mk["A2b"])
    bat.open_track(t, "a2y")
    y = bare_routine()
    y.note(nk["A2y1"], NOTE_VEL, SHORT)
    y.note(nk["A2y2"], NOTE_VEL, SHORT)
    wait_ticks(y, A2_Y_REST)
    routines["a2y"] = fin(y)
    a2_end = REOPEN_AT + 2 * SHORT                        # the reset reading's second note ends here
    wait_ticks(bat, a2_end - REOPEN_AT + SETTLE)

    # A3. armed sweep kept or reset. X arms 0xE3 and plays nothing after it.
    t = PROBE_TRACK_A["A3"]
    bat.mark("A3", f"marker 76 + open track {t} (key 53 10 ticks, 0xE3 +{SWEEP_SEMIS} semitones, rest 200), "
             "+40 ticks marker 77 + re-open it (key 57 40 ticks) (model: Y starts 5 semitones above "
             "its key and glides to it over 2.0 s)")
    marker(bat, mk["A3a"])
    bat.open_track(t, "a3x")
    x = routine()
    x.note(nk["A3x"], NOTE_VEL, A3_X_NOTE)
    x.emit(b"\xe3" + (SWEEP_SEMIS * 64).to_bytes(2, "big", signed=True))
    wait_ticks(x, KEEP_ALIVE)
    routines["a3x"] = fin(x)
    assert_running("A3", A3_X_NOTE + KEEP_ALIVE, REOPEN_AT)
    wait_ticks(bat, REOPEN_AT)
    marker(bat, mk["A3b"])
    bat.open_track(t, "a3y")
    routines["a3y"] = note_routine(nk["A3y"], A34_Y_NOTE)
    wait_ticks(bat, A34_Y_NOTE + SETTLE)

    # A4. armed portamento start key kept or reset. X sets the time and the start key after
    # its note, so its own note never glides.
    t = PROBE_TRACK_A["A4"]
    bat.mark("A4", f"marker 78 + open track {t} (key 55 10 ticks, 0xCF {PORTA_BYTE_A4}, 0xC9 "
             f"{ORIGIN_PITCHES_A['A4 portamento start key']}, rest 200), +40 ticks marker 79 + re-open it "
             "(key 59 40 ticks) (model: Y glides down 4 semitones from key 63 over 0.98 s)")
    marker(bat, mk["A4a"])
    bat.open_track(t, "a4x")
    x = routine()
    x.note(nk["A4x"], NOTE_VEL, A3_X_NOTE)
    x.cc(0xCF, PORTA_BYTE_A4)
    x.cc(0xC9, ORIGIN_PITCHES_A["A4 portamento start key"])
    wait_ticks(x, KEEP_ALIVE)
    routines["a4x"] = fin(x)
    assert_running("A4", A3_X_NOTE + KEEP_ALIVE, REOPEN_AT)
    wait_ticks(bat, REOPEN_AT)
    marker(bat, mk["A4b"])
    bat.open_track(t, "a4y")
    routines["a4y"] = note_routine(nk["A4y"], A34_Y_NOTE)
    wait_ticks(bat, A34_Y_NOTE + SETTLE)

    # A5. pan under a note. No re-open: the note outlives three track commands.
    t = PROBE_TRACK_A["A5"]
    bat.mark("A5", f"marker 80 + open track {t} (key 58 100 ticks unwaited at pan 64; pan 0 at +20, init pan "
             f"{A5_INIT_PAN} at +40, pan 127 at +60, Fin at +100) (model: the note follows every one)")
    marker(bat, mk["A5"])
    bat.open_track(t, "a5")
    r = routine()
    held_note(r, nk["A5"], NOTE_VEL, LONG)
    at = 0
    for when, op, value in ((A5_PAN_AT[0], 0xC0, 0), (A5_PAN_AT[1], 0xDC, A5_INIT_PAN),
                            (A5_PAN_AT[2], 0xC0, 127)):
        wait_ticks(r, when - at)
        r.cc(op, value)
        at = when
    wait_ticks(r, LONG - at)
    routines["a5"] = fin(r)
    wait_ticks(bat, LONG + SETTLE)

    bat.tempo(120)
    bat.finish(loop_target)
    link(bat, loop_target, routines)
    return bat


def assemble_b(loop_target):
    bat = Battery4(BANK_LEGEND)
    bat.setup_and_pilot()
    bat.tempo(SLOW_BPM)
    mk, nk, sk = MARKER_KEYS_B, NOTE_KEYS_B, START_KEYS_B
    routines = {}

    wait_ticks(bat, SETTLE)

    # B2. one glide, the tempo doubled half-way through and restored 2 s later. The note is
    # counted in ticks and runs faster while the tempo is doubled; 230 ticks outlast the glide.
    t = PROBE_TRACK_B["B2"]
    bat.mark("B2", f"marker 72 + open track {t} (0xCF {B2_BYTE}, 0xC9 {sk['B2']}, key {nk['B2']} 230 ticks: an "
             f"octave glide of {glide_seconds(B2_BYTE, B2_SEMITONES):.2f} s) (model: the glide runs at one "
             "wall-clock rate through the tempo change)")
    marker(bat, mk["B2a"])
    bat.open_track(t, "b2")
    r = routine()
    r.cc(0xCF, B2_BYTE)
    r.cc(0xC9, sk["B2"])
    r.note(nk["B2"], NOTE_VEL, B2_NOTE)
    routines["b2"] = fin(r)
    wait_ticks(bat, B2_FAST_AT)
    bat.mark("B2t", f"marker 73 + tempo {B2_FAST_BPM} (doubled) 3.75 s into the glide")
    marker(bat, mk["B2fast"])
    bat.tempo(B2_FAST_BPM)
    wait_ticks(bat, B2_FAST_TICKS)
    bat.mark("B2t", f"marker 74 + tempo {SLOW_BPM} (restored) 2.0 s later")
    marker(bat, mk["B2back"])
    bat.tempo(SLOW_BPM)
    wait_ticks(bat, B2_NOTE - B2_FAST_AT - B2_FAST_TICKS + SETTLE)

    # B3. a glide re-opened half-way. X's note is unwaited so the track is free to be
    # re-opened while it rests; Y plays one plain note on a different key.
    t = PROBE_TRACK_B["B3"]
    bat.mark("B3", f"marker 75 + open track {t} (0xCF {B3_BYTE}, 0xC9 {sk['B3x']}, key {nk['B3x']} 160 ticks "
             f"unwaited, rest 200), +75 ticks marker 76 + re-open it (key {nk['B3y']} 100 ticks) (model: X "
             f"released; Y starts at key {nk['B3x']} and glides to {nk['B3y']})")
    marker(bat, mk["B3a"])
    bat.open_track(t, "b3x")
    x = routine()
    x.cc(0xCF, B3_BYTE)
    x.cc(0xC9, sk["B3x"])
    held_note(x, nk["B3x"], NOTE_VEL, B3_X_NOTE)
    wait_ticks(x, KEEP_ALIVE)
    routines["b3x"] = fin(x)
    assert_running("B3", KEEP_ALIVE, B3_REOPEN_AT)       # unwaited note: the rest starts at tick 0
    wait_ticks(bat, B3_REOPEN_AT)
    marker(bat, mk["B3b"])
    bat.open_track(t, "b3y")
    routines["b3y"] = note_routine(nk["B3y"], B3_Y_NOTE)
    wait_ticks(bat, max(B3_X_NOTE - B3_REOPEN_AT, B3_Y_NOTE) + SETTLE)

    # B1. the portamento time byte above 127. One routine, two glides of the same interval.
    t = PROBE_TRACK_B["B1"]
    bat.mark("B1", f"marker 77 + open track {t} (0xCF 127, 0xC9 {sk['B1a']}, key {nk['B1a']} {B1_NOTES[0]} "
             f"ticks; 0xCF 200, 0xC9 {sk['B1b']}, key {nk['B1b']} {B1_NOTES[1]} ticks) (model: both glides "
             f"{glide_seconds(127, B1_SEMITONES):.1f} s; an unclamped byte takes "
             f"{glide_seconds(200, B1_SEMITONES):.1f} s for the second)")
    marker(bat, mk["B1"])
    bat.open_track(t, "b1")
    r = routine()
    for byte, key, start, ticks in zip(B1_BYTES, (nk["B1a"], nk["B1b"]), (sk["B1a"], sk["B1b"]), B1_NOTES):
        r.emit(bytes([0xCF, byte]))                       # raw: cc() would keep only the low 7 bits
        r.cc(0xC9, start)
        r.note(key, NOTE_VEL, ticks)
    routines["b1"] = fin(r)
    wait_ticks(bat, sum(B1_NOTES) + SETTLE)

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
    for letter, probe_track, mask in (("A", PROBE_TRACK_A, ALLOC_MASK_A), ("B", PROBE_TRACK_B, ALLOC_MASK_B)):
        used = list(probe_track.values())
        if len(set(used)) != len(used) or any(not 1 <= i < 16 or not mask >> i & 1 for i in used):
            print(f"FATAL: track {letter}: probes share a track index or use one the host does not "
                  "allocate", file=sys.stderr)
            return 1
    # One key per note in a track, and nothing else sounding from the pitch a glide or a sweep
    # starts on (the pilot and the markers included).
    for letter, mks, nks, origins in (("A", MARKER_KEYS_A, NOTE_KEYS_A, ORIGIN_PITCHES_A.values()),
                                      ("B", MARKER_KEYS_B, NOTE_KEYS_B, START_KEYS_B.values())):
        keys = [PILOT_KEY] + list(mks.values()) + list(nks.values()) + list(origins)
        if len(set(keys)) != len(keys) or not all(0 <= k <= 127 for k in keys):
            print(f"FATAL: two notes or start pitches on track {letter} share a key", file=sys.stderr)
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

    for letter, bat, probes in (("A", bat_a, PROBES_A), ("B", bat_b, PROBES_B)):
        ticks = [e[0] for e in bat.events]
        if ticks != sorted(ticks) or bat.events[0][2] != "PILOT" or ticks[0] != 0:
            print(f"FATAL: track {letter} schedule is malformed", file=sys.stderr)
            return 1
        if [e[2] for e in bat.events if e[2] in probes] != probes:
            print(f"FATAL: track {letter} is missing a probe or has them out of order", file=sys.stderr)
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
        "# Capture-cartridge v6 manifest\n\nTimes are the nominal schedule in seconds from the "
        "start of a pass (the slow section counted at 20 ticks/s); each row is the tick of that "
        "probe's first marker (B2 also marks its two tempo changes). Take predicted note ticks "
        "from `caesar-play --trace`. See build_cartridge_v6.py.\n\n"
        "**A track index can be used only until its routine reaches Fin, once per play.** Every "
        "probe therefore has its own index, and the SECOND loop pass is SILENT on every track "
        "index used in the first pass (tracks 1 to 5 on track A, 1 to 3 on track B): only the "
        "pilot and track 0's markers repeat. That is expected, not a fault. The pilot at the "
        "loop jump marks the pass boundary. Track B runs B2, B3, then B1, which is the long one "
        "(over 100 s): a capture that stops at the tap's 90 s cap keeps B2, B3 and the start of B1.",
        1)
    manifest.write_text(text, encoding="utf-8")
    if unexpected:
        print(f"FATAL: unexpected diffs at {[hex(s) for s in unexpected]}", file=sys.stderr)
        return 1

    print(f"cartridge v6 OK: {sd_path}")
    for letter, bat, host, span in (("A", bat_a, host_a, span_a), ("B", bat_b, host_b, span_b)):
        print(f"track {letter}: {bat.tick / TICKS_PER_SEC:.2f} s per pass, "
              f"{len(bat.buf)} of {span[1] - host.start_offset} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
