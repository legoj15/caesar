# capture-cartridge — hands-free console calibration batteries

Builds a surgically patched `MeetSound.bcsar` that turns TWO StreetPass
Mii Plaza music-player tracks into looping calibration batteries, played
by the console's own NW4C engine via Luma3DS LayeredFS. One line-in
recording of each track closes every flagged stage-2 constant
(decay-table spot-check, absolute output level, pan curve, velocity law,
attack, LPF depth, portamento time, release tail);
`tools/console-tolerance` verdicts the captures against the
`PREDICTION_battery_A/B.wav` renders.

- **Track A** replaces `BGM_MAIN_Mii_Only_One` ("Main Theme 1"):
  3× `SE_NEW_DRUM01`, pan probes L/R/C, `SE_NEW_SLIDE_MAP`, velocity
  ladder 96/64/32 — all in `BANK_MEET_SE_MAIN`. ~23.5 s/pass.
- **Track B** replaces `BGM_DEN_EMPTY_LANDSCAPE` (the den track captured
  2026-07-08): `SE_LEGEND_KEY_FLY` + 12 s ring, `SE_LEGEND_MENU_CURSOR`,
  a portamento glide — all in `BANK_MEET_LEGEND`. ~23 s/pass.

The probes replay the target sound effects' **own command bytes**, lifted
verbatim from the same archive. Each hijacked entry gets three same-size,
in-place pokes (volume byte -> 127, bank index -> the sections' bank, DATA
payload -> the battery); the archive round-trips byte-identically through
the stage-1 serializer.

**Why two tracks / no `0xB6`:** the first single-track battery came back
**silent** on hardware with a `0xB6` bank switch in the stream — whether
its argument is a global bank index (caesar's data-derived reading) or a
per-sound bank-SLOT index is unresolved, so the batteries avoid the
command entirely; each track's bank is set through the INFO entry, the
exact mechanism retail playback uses. The split doubles as a diagnostic:
if both tracks are still silent, the problem is bank *loading* for
BGM-player playback, not command semantics.

## Build

```powershell
tools\capture-cartridge\build-cartridge.ps1     # defaults to the MiiPlazaUpdate dump
```

Outputs under `build\cartridge\`:

- `sd\luma\titles\0004001000021800\romfs\region_common\frame\sound\MeetSound.bcsar`
  — the cartridge (the plaza's v14 **update** romfs path; the base title's
  `sound/MeetSound.bcsar` is never requested by the updated game — an
  override there is a silent no-op, found the hard way 2026-07-14)
- `PREDICTION_battery_A.wav` / `_B.wav` — what the console should output
- `MANIFEST.md` — patched byte ranges + both event schedules
- `verify\` — converter/round-trip/render logs

The driver gates the build on: converter parse, byte-identical
round-trip, both prediction renders, and a numerical schedule check
(onsets, pan L/R split, velocity-ladder monotonicity) per track.

## Console procedure

1. Copy the **contents** of `build\cartridge\sd\` onto the SD card root
   (or FTP the `.bcsar` straight to
   `/luma/titles/0004001000021800/romfs/region_common/frame/sound/`).
2. Boot with SELECT held; enable **Game Patching** in the Luma3DS config
   (current Luma build required — old ones don't intercept the update
   title's romfs).
3. Capture rig, same as the 2026-07-08 session: headphone jack ->
   line-in, stereo 192 kHz (or 48 kHz), 16/24-bit, volume slider FIXED
   (peaks ~-6 dBFS).
4. In the plaza music player: play "Main Theme 1" and record two full
   passes (~50 s) as `BATTERY_A_console.wav`; then play the Empty
   Landscape den track and record two passes as `BATTERY_B_console.wav`.
   Each battery starts with 1 s of silence and loops forever.
5. Drop both WAVs in the captures directory (or hand them over) and run
   `tools\console-tolerance\console-tolerance.ps1`.

Remove the file from the SD card (or disable Game Patching) to restore
the original music. Nothing on the console is modified.

## If it misbehaves

- **Music unchanged:** Game Patching off, Luma outdated, or a future
  plaza update moved the archive again — dump the active title's romfs
  with GodMode9 and rebuild with `-Source <dumped.bcsar>
  -RomfsRel <romfs path>` (the builder locates every entry by name).
- **Both tracks silent:** bank loading is implicated — the BGM player
  path may not load non-BGM banks/wave archives on demand; report back,
  the fallback battery uses `BANK_BGM`'s own instruments.
- **One track silent:** partial load info — also report back.
- The regular in-game SEs still play normally over the batteries — record
  on a quiet screen and avoid input during a pass.

---

# Battery v2 — the four still-open constants

`build_cartridge_v2.py` + `build-cartridge-v2.ps1` + `check_prediction_v2.py`
are the parallel v2 builder (v1 above stays the shipped tool). v2 closes the
constants v1 could not: unfaded release + reverb residual, isolated pitch
vibrato, pan bytes 32/96, a 2nd portamento point, a 2nd LPF point, the
decay-table console spot-check, and the steal-saturation tie order. Every probe
is a **crafted** command stream on the banks' own sustained looping tone —
program 23 is the *same* 1.512 s loop in both `BANK_MEET_SE_MAIN` and
`BANK_MEET_LEGEND` — so v2 lifts no SE replicas at all; the envelope, LFO,
portamento, and LPF are shaped with the engine's own sequence commands.

```powershell
tools\capture-cartridge\build-cartridge-v2.ps1     # -> build\cartridge-v2\
```

Outputs mirror v1 (`sd\...\MeetSound.bcsar`, `PREDICTION_battery_A/B.wav`,
`MANIFEST.md`, `verify\`). The driver gates on: build + static schedule check,
converter parse, byte-identical round-trip, both prediction renders (recalibrated
player), a numerical schedule check per track, and the steal voice-count from
the render log. **Predictions require the recalibrated `caesar_play`**
(constant-rate portamento, 1-pole ~4.1 kHz LPF, /200 divisor).

## Pilot tone (both tracks, tick 0.000)

Program 23, key 60, vel 127, 1.0 s, center pan — bytes `81 17 3C 7F 60`.
Analysis normalises **each channel** to the pilot's RMS per session, so slider,
knobs, and temperature divide out and absolute levels become tone-referenced.
The pilot is the first thing after `setup()` on both tracks; find it at the
manifest's tick-0 row.

## Console run-sheet

Same rig as v1 (headphone jack -> line-in, slider FIXED, ~-6 dBFS peaks; the
capture-rig-v2 Rosalina volume pin replaces the slider when available). Play
each track and record **two full passes** — track A pass = 36.1 s, track B pass
= 85.8 s.

| Track | Sect | t (s) | Measures | Expected analysis |
|---|---|---|---|---|
| A | PILOT | 0.0 | reference tone | normalise ch to this |
| A | A1 | 2.0-11.5 | pan 0/32/64/96/127 | L-R split; **32->+7.6 / 96->-7.9 dB** in the player (equal-power). Console tells cos-sin vs sqrt-poly at 32/96 |
| A | A2 | 11.5-21.1 | LPF cutoff 24/40/48/64 | corner per byte; **64 = open** (confirm); 2nd point at 24/40 pins the per-byte slope + 1-pole order |
| A | A3 | 21.1-30.9 | velocity 127...16 | fit (vel/127)^2; resolve the vel-96 -1.2 dB anomaly with neighbours |
| A | A4 | 31.1 | 30 stacked voices | 24 survive, 6 stolen — which pitches sound = sorted-insert tie order |
| B | PILOT | 0.0 | reference tone | normalise ch to this |
| B | B1 | 2.0-31.9 | release 60/100/114/124 (dry) | note-off slope per byte; **114 & 124 are corrected-DecayTable-tail indices** (first console A/B). Model -20 dB after 2.04/0.86/0.42/0.10 s |
| B | B1r | 32.0 | R127 instant cut, reverb send 127 | pure DSP reverb IR (no release confound) — stage-3 reverb fit |
| B | B2 | 42.5 | decay 122 / sustain 40 | decay slope at corrected index 122 |
| B | B3 | 50.0 / 54.4 | vibrato rate 48 / 96 | **FM-demodulate the 262 Hz C4 fundamental** (prog 9); model 3.75 / 7.50 Hz, dev +-64 cents. Two rates separate the vibrato from the fixed partial-beat (the 6.5 Hz trap) |
| B | B4d | 58.8 / 62.3 | porta +3 / +12 st @ byte48 | glide duration proportional to distance (model 1.06 / 4.22 s) |
| B | B4r | 68.8 / 73.8 | porta +12 st @ byte24 / byte96 | glide rate vs time byte (model 2.11 / 8.45 s); tests the 1/byte law |

All predicted numbers are the recalibrated player's; the point of the capture is
the **console minus prediction** residual. The `MANIFEST.md` carries every
probe's tick, payload offset, and signature bytes for deterministic location.

## Caveats / what a battery v3 still owes

- **B1/B2/B1r depend on the `0xD1`/`0xD3`/`0xD9` track overrides being honored
  in BGM-player playback** (untested on hardware; every MeetSound instrument is
  the A127/D127/S127/R127 default, so there is no natural non-127 release to fall
  back on). If the console shows instant cuts where the prediction shows slopes,
  the overrides are not honored in this path — itself a finding. B1r's natural
  R127 reverb-residual is override-free and always valid.
- **Portamento tempo-independence** (item 5c) was dropped to keep the manifest
  tick accounting honest — a v3 owe (needs a per-tempo battery or a tempo-aware
  assembler).
- The DSP reverb (B1r) is a **console-only** signal: the dry player safe-skips
  `0xD9`, so the prediction is dry by design; the residual IS the reverb.

---

# Battery v4 — the OpenTrack probes

`build_cartridge_v4.py` (no `.ps1` wrapper, like v3) asks the console what
command `0x88` (OpenTrack) does, which the player so far knows only from the
engine's disassembly. Track B is v3's track B unchanged; track A is new, on the
same host as v3's (`BGM_MAIN_Mii_Only_One`, `BANK_MEET_SE_MAIN`, program 23), and
the builder refuses a host whose INFO track mask is not `0x3F` (tracks 0 to 5).

```powershell
python tools\capture-cartridge\build_cartridge_v4.py --source "<dump>\MiiPlazaUpdate\region_common\frame\sound\MeetSound.bcsar" --out build\cartridge-v4
```

Track A opens with the v2 pilot, then runs the probes at tempo 25 (20 ticks/s, a
50 ms tick) and returns to tempo 120 for the loop: 43.0 s per pass. Every probe
has the opener play a 4-tick **marker** note at the tick of its `0x88` (keys 72
to 83), and every note has its own key (routine notes 48 to 59), so the tap's
capture pairs each voice with its command. Routine notes use release byte 114
(tail about 0.88 s) so a release shows as a tail and a stop does not.

| Probe | What the sequence does | The model's answer |
|---|---|---|
| A1 | track 0 rests 40 ticks, opens track 1 (20-tick note) | note starts in the marker's tick |
| A2 | opens track 6 (unallocated), 2 s later track 5, same routine | nothing from track 6; the note from track 5 |
| A3 | opens track 1 (100-tick note); 20 ticks later re-opens it on a second routine | first note released at the second marker; second note starts in that tick |
| A4 | opens tracks 1 (100-tick note) and 2; track 2 re-opens track 1 after 20 ticks | first note released at the marker; second note ONE tick after it |
| A5 | track 1 plays a 100-tick note unwaited, opens itself after 20 ticks, ends after 40 more | no second note; first note released at the track's end (60 ticks) |
| A6 | opens track 3 on routine X and, in the same tick, on routine Y | only Y's note |
| A7 | opens track 1 on a routine with volume 40, pan 0; 2 s later re-opens it on one that sets neither | second note at volume 127, centre pan |

Predicted ticks and times: `caesar-play --trace <built archive> --seq
BGM_MAIN_Mii_Only_One` (columns `track`, `tick`, `key`, `t_s`, `gate_s`,
`trk_vol`, `trk_pan`); the trace agrees with the table above row for row.

**What the v4 capture showed (2026-11-27).** An open after a wait starts the
track in the tick of the command (A1). An open to an index outside the sound's
allocation mask plays nothing (A2: nothing from track 6, the note from track 5).
Two opens of one index in one tick play only the second routine (A6). And **a
track that has reached its Fin is gone for the rest of the play**: every later
`0x88` to that index did nothing, in the same pass and in the next loop pass.
That last result invalidates A3, A4, A5 and A7, which all re-opened track 1
after its first routine had ended and so showed only silence; do not repeat
them. The player now has the Fin rule, so a trace of the v4 archive no longer
matches the table above for those four. Battery v5 asks the questions again on
tracks that are still running.

---

# Battery v5 — re-opening a track that is still running

`build_cartridge_v5.py` reuses v4's machinery (`Battery4`, the marker, the
routine helpers, the slow tick, the pilot) and its conventions. Because
**a track index can be used only until its routine reaches Fin, once per play**,
every probe has its own index, a routine that is to be re-opened is kept alive
with a long rest after its note, and the **second loop pass is silent on every
track index used in the first** (expected, not a fault: only the pilot and the
opener's own markers repeat; the pilot at the loop jump marks the pass boundary).

```powershell
python tools\capture-cartridge\build_cartridge_v5.py --source "<dump>\MiiPlazaUpdate\region_common\frame\sound\MeetSound.bcsar" --out build\cartridge-v5
```

Track A (`BGM_MAIN_Mii_Only_One`, `BANK_MEET_SE_MAIN`, INFO mask `0x3F`, tracks 1
to 5) is 35.00 s per pass; track B (`BGM_DEN_EMPTY_LANDSCAPE`, `BANK_MEET_LEGEND`,
INFO mask `0x0F`, tracks 1 to 3) is 14.05 s. The builder refuses a host whose
mask differs. Track B's routines play program 23, the sustained loop v2 already
plays in that bank as its pilot (attack, decay and sustain 127 in the bank's own
zone, so the envelope is instant with no override).

| Probe | Tracks | What the sequence does | The model's answer |
|---|---|---|---|
| A1 | 1 | track 0 opens track 1 (100-tick note unwaited, 200-tick rest, Fin); 20 ticks later re-opens it (20-tick note, 100-tick rest, Fin) | first note released in the second marker's tick; second note starts in that same tick |
| A2 | 2, 3 | track 0 opens tracks 2 (as A1's first routine) and 3; track 3 rests 20 ticks, plays a marker, re-opens track 2 | first note released in the marker's tick; second note ONE tick after the marker |
| A3 | 4 | track 4: 100-tick note unwaited, 20-tick rest, marker, `0x88` to track 4 itself (20-tick note elsewhere), 40-tick rest, Fin | no second note; the first note is cut at the Fin, 60 ticks in, not at the self-open |
| A4 | 5 | opens track 5 with volume 40, pan 0 (20-tick note, 200-tick rest); 40 ticks later re-opens it on a routine that sets neither | second note at volume 40, pan 0: a re-open keeps the track's parameters (before this capture the model said 127 and centre) |
| A5 | 1 | after everything above, opens track 1 once more (its second routine reached Fin long before) | nothing |
| B1 | 1 | opens track 1 (20-tick note waited, then Fin); exactly 20 ticks later marker + re-open on a second routine | second note in the marker's tick (track 0 is visited before track 1's Fin) |
| B2 | 2, 3 | opens tracks 2 (20-tick note waited, then Fin) and 3; track 3 rests exactly 20 ticks, marker, opens track 2 | nothing from the second routine (track 2 reached Fin earlier in that tick) |

Predicted ticks and times: `caesar-play --trace <built archive> --seq
BGM_MAIN_Mii_Only_One` and `--seq BGM_DEN_EMPTY_LANDSCAPE`; the traces agree with
the table row for row (17 rows on track A, 8 on track B, the notes the model
says are silent absent). Marker keys are 72 and up, routine notes 48 and up,
each key used once per track.

**What the v5 capture showed (2026-11-27).** Every row of the table, with one
correction. A re-open of a running track releases the note it is sounding at
that tick, with its release tail (A1, A2). The restarted track plays in the same
tick when the opener's index is lower and one tick later when it is higher (A1
against A2). A track opening itself does nothing (A3). A track that has ended
stays silent (A5). An open issued by a lower index in the very tick the target
reaches its Fin still plays (B1); the same from a higher index does not (B2).
The correction is A4: **a re-opened track keeps its parameters.** The second
note came out at volume 40 and pan 0 (lane gains 0.07442 and 0), where the model
had said 127 and centre. The player and the converter now carry a track's state
through a re-open, and `tap_compare.py` pairs all 17 and all 8 predicted notes
with the two captures (`--pass-seconds 35.0` and `14.05`), none absent.

---

# Battery v6 — what a re-open keeps, and four old pitch and pan questions

`build_cartridge_v6.py` reuses v4's machinery (`Battery4`, the marker, the routine
helpers, the slow tick, the pilot) and v5's constraint: **a track index can be used only
until its routine reaches Fin, once per play**, so every probe has its own index, a routine
that is to be re-opened is kept alive with a long rest after its notes, and the **second
loop pass is silent on every track index used in the first** (expected, not a fault: only
the pilot and the opener's own markers repeat; the pilot at the loop jump marks the pass
boundary).

Battery v5 measured that a re-opened track keeps its volume and pan. The engine's open
routine (`0x14D8B0`) resets only the wait, the note-finish wait and the call stack, so
tie mode, note-wait, an armed sweep and an armed portamento start key should stand as well.
A1 to A4 ask the console. A5 and B1 to B3 are four older questions the player answers from
the disassembly alone.

```powershell
python tools\capture-cartridge\build_cartridge_v6.py --source "<dump>\MiiPlazaUpdate\region_common\frame\sound\MeetSound.bcsar" --out build\cartridge-v6
```

Track A (`BGM_MAIN_Mii_Only_One`, `BANK_MEET_SE_MAIN`, INFO mask `0x3F`, tracks 1 to 5) is
37.50 s per pass; track B (`BGM_DEN_EMPTY_LANDSCAPE`, `BANK_MEET_LEGEND`, INFO mask
`0x0F`, tracks 1 to 3) is 82.75 s. The builder refuses a host whose mask differs.
Program 23 throughout. Every routine note has release byte 114 and its own key (48 to 59
on track A, 55 to 61 on track B); markers are keys 72 and up. The opener plays a marker in
the tick of each `0x88`, and in B2 at each tempo change.

**Track B is scheduled B2, B3, B1, and B1 glides a fourth, not an octave.** An octave of
portamento at time byte 127 takes 29.6 s and, if byte 200 is not clamped, 73.3 s, which made a
pass 144.75 s; the tap stops a capture at its `MAX_SECONDS`. With `B1_SEMITONES = 5` the two
glides are 12.3 s and (unclamped) 30.6 s and the pass fits. The numbers in the B1 row below are
for the octave; scale them by 5/12.

| Probe | Track | What the sequence does | What each reading looks like |
|---|---|---|---|
| A1 tie | 1 | X: tie on (`0xC8 1`), 20-tick note, 200-tick rest. 40 ticks later Y, with no tie command: 10-tick note, 10-tick note 5 semitones up, 30-tick rest, Fin | X is the control: its voice lasts to the re-open (2.0 s), not 20 ticks. Tie kept: Y starts ONE voice at the re-open, retunes it 10 ticks later (rate 0.5297 to 0.7071, no second start), releases it at Y's Fin, 2.5 s in. Tie reset: two separate voices of 0.5 s |
| A2 note-wait | 2 | X: `0xC7 0`, 20-tick note, 200-tick rest. 40 ticks later Y with no `0xC7`: two 20-tick notes, 40-tick rest, Fin | Kept (off): both Y notes start in the re-open tick. Reset (on): the second starts 20 ticks (1.0 s) after the first |
| A3 armed sweep | 3 | X: 10-tick note, `0xE3` +5 semitones (320), 200-tick rest, no note. Y: one 40-tick note | Kept: Y starts at rate 1.1225 (+5 st) and glides linearly in semitones to 0.8409 over 2.0 s (its written gate). Reset: a flat 0.8409. Either way the first console reading of `0xE3` |
| A4 armed start key | 4 | X: 10-tick note, `0xCF 40`, `0xC9 63`, 200-tick rest. Y: one 40-tick note on key 59 | Kept: Y starts at rate 1.1892 (key 63) and glides down to 0.9439 over 0.978 s. Reset (portamento off): flat 0.9439. Start key lost but flag kept: from X's key 55 (rate 0.7492, up) or from 60 (1.0, 0.244 s). A flat note also reads "`0xC9` does not turn portamento on"; B1 settles that |
| A5 pan under a note | 5 | One routine, no re-open: 100-tick note unwaited at pan 64; pan 0 at +20 ticks, init pan 96 at +40, pan 127 at +60, Fin at +100 | Follows pan and init pan every frame: lanes 0 / 1 of 0.5305 / 0.5305, then 0.7502 / 0, then 0.6480 / 0.3780, then 0 / 0.7502. Keeps what it had at note-on: the first pair throughout. Follows pan but latches init pan: the third pair is missing (0.7502 / 0 again) |
| B2 tempo in a glide | 2 | One 7.51 s octave glide (`0xCF 64`) on a 230-tick note; tempo 25 to 50 bpm at 3.75 s, back at 5.75 s | Wall-clock rate: 1.598 semitones/s throughout, arrival at 7.51 s. Follows the tempo: 3.196 semitones/s from 3.75 s to 5.75 s, arrival at 5.63 s |
| B3 a glide re-opened | 3 | X: `0xCF 64`, `0xC9` an octave below, 160-tick note unwaited, 200-tick rest. 75 ticks (3.75 s) later Y: one 100-tick note 3 semitones above X's key | X released at the re-open (gate 3.75 s) at pitch 52.0 (rate 0.6300). Settings only: Y starts at X's key 58 (rate 0.8909) and glides to key 61 (1.0595) over 1.877 s. Glide inherited: Y starts at 0.6300. Portamento reset: Y flat at 1.0595 |
| B1 byte above 127 | 1 | One routine: `0xCF 127`, `0xC9` an octave below, 690-tick note; `0xCF 200`, `0xC9` an octave below, 1600-tick note | Clamped to 127: both glides 29.57 s. Whole byte: the second 73.33 s (2.48 times). Low seven bits (72): 9.50 s |

Predicted ticks, times, gates, start rates and lane gains: `caesar-play --trace <built
archive> --seq BGM_MAIN_Mii_Only_One` (20 rows) and `--seq BGM_DEN_EMPTY_LANDSCAPE` (12
rows); the A1 retune and the A5 pan segments are not note rows (the trace counts one
tie retune). `tap_compare.py` pairs the rows with a capture (`--pass-seconds 37.5` and
`82.75`), but its predicted start rate leaves out the sweep (A3) and it compares the
start only, so the glides (A3, A4, B1 to B3) need the pitch rate read frame by frame.

**What the v6 capture showed (2026-11-27).** Both tracks captured with no frame missed, 20 of
20 and 12 of 12 predicted notes paired, the worst onset 1.7 ms off.

- **A re-open keeps everything it was predicted to keep.** Tie mode (A1: X's note held to the
  re-open, then Y's two notes are ONE voice, retuned 5 semitones after 0.499 s and held to Y's
  Fin). Note-wait (A2: both of Y's notes start in the same tick). An armed sweep (A3: Y starts
  at rate 1.122462, 5 semitones up). An armed start key (A4: Y starts at 1.189207, key 63).
- **`0xE3`, first reading.** The note starts off its key by the sweep and reaches it at the end
  of its written length, linearly in semitones, and **in one step per sequencer tick**: 40
  steps of exactly 1/8 semitone for a 40-tick note, 48 to 54 ms apart on the 50 ms tick. The
  player glides it smoothly over the same time.
- **`0xC9`, first reading.** As modelled: a glide from the start key at a constant rate, updated
  every audio frame, arriving 978.0 ms after the start where the player says 977.8 ms.
- **Pan under a sounding note (A5).** A `0xC0` moves the note in that frame (0.75020 / 0 at
  pan 0, 0 / 0.75020 at pan 127). A `0xDC` (init pan) does NOT: the lanes stayed at
  0.75020 / 0 for the whole second after it. The channel takes its init pan when the note
  starts. The player read it live; it now reads it as of the note-on.
- **Portamento ignores the tempo (B2).** Twelve semitones in 7509.0 ms with the tempo doubled
  for two of those seconds, straight through; the player says 7509.1 ms.
- **A glide that is re-opened (B3).** The gliding voice is released at the re-open and goes on
  gliding through its release tail (it ended at key 53.40, having been released at 52.0). The
  new routine's note glides from the previous NOTE's key (58), not from where the glide had
  got to and not from nothing: 3 semitones in 1877 ms, as the player says.
- **The portamento time byte is a whole byte (B1).** Five semitones took 12.314 s at byte 127
  and 30.535 s at byte 200: 2.480 times as long, which is (200/127) squared. No clamp at 127 and
  no 7-bit mask. The player clamped; it no longer does.
