# Changelog

All notable, user-facing changes to caesar (behavior, output, CLI, build) are
recorded here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); release tags are
`vX.Y.Z` on GitHub, release zips bundle this file, and the release workflow
publishes the released version's section as the GitHub Release notes (with the
auto-generated commit list appended).

House rules:

- Every user-facing change adds a line under **[Unreleased]** in the same
  commit, grouped as Added / Changed / Fixed (plus Removed / Security when
  needed).
- Each line states its **output impact** — `output-identical` (extraction
  bytes unchanged; stderr/UX/build only) or which output types change (e.g.
  `changes .mid only`). This mirrors the project's byte-identical A/B
  verification discipline.
- Cutting a release: bump `project(... VERSION X.Y.Z ...)` in `CMakeLists.txt`
  (it is what `--version` prints), rename `[Unreleased]` to
  `[X.Y.Z] — YYYY-MM-DD`, start a fresh empty `[Unreleased]` above it, update
  the compare links at the bottom, then push the tag. The release workflow
  refuses a tag that disagrees with either the CMake version or the changelog.

## [Unreleased]

### Added

- **`caesar-play --loops <n>` renders a song's loop more than once (#17).**
  A track's whole-song loop point is an unconditional jump back into code it has
  already played, or the end of a counted loop whose count is 0 (it never ends).
  By default the first time a track reaches it the track ends there, so the body
  plays once. `--loops n` is n repeats after that first pass: each track takes its
  own loop point n times, so a looping track plays its body n + 1 times and then
  its voices ring out (`--loops 0` is the default, the body once). The count is
  per track, not per song: tracks that loop over different lengths each repeat
  their own length (189 of the 1,628 corpus sequences with two or more looping
  tracks have unequal lengths, and their shorter loops end before the longest one
  does). Each pass starts afresh for everything the one before it reached, inside
  the loop or past it, so a jump forward to code an earlier pass ran is not taken
  for a jump back and an `[If]` spin loop gets its retake budget again.
  `--render` and `--trace` take it, up to 1000; `--max-seconds` still caps the
  render, so raise it for a long song. Output impact: `caesar-play` renders only,
  and only with the flag; the converter and every `.mid`/`.sf2` it writes are
  output-identical.
- **`caesar-play --no-counted-repeats`** runs counted loops the way the
  converter writes them: the body once and on, and a loop whose count is 0 ends
  the track at its loop end (#76; see Changed for the repeats themselves). It
  exists for `tools/play-compare/mid_trace_compare.py`, which compares the
  converter's `.mid` files with the player's schedule and now passes it,
  because the converter writes a counted loop once with EMIDI loop markers and
  does not unroll it. When the flag was added the player's `--trace` with it was
  identical to the previous build's over every sequence of the corpus (45,150
  sequences, 93 archives); the count-0 rule came after that measurement. The
  one place the two schedules part is a loop's conditional exit, at a jump back
  or at the end of a count-0 loop, which the converter takes once and the
  player never does.
- `tools/play-compare/loop_check.py`: twenty-two synthetic cases that hold the
  player's loops to the track, tick and key of every note (counted loops, nested,
  forever, `--loops`, the per-track rule, a loop in a subroutine, a return out of
  a loop, a variable count and its clamps, a track opened again, jumps to code an
  earlier iteration or pass reached, inside the loop's span or past it, a nest
  larger than the execution budget, and a thousand passes of an instant body);
  it needs no corpus.

- **caesar converts a loose `.bcwav`, `.bcwar`, `.bcseq`, `.bcgrp` or `.bcbnk`
  given as input (#59).** The file's first four bytes pick the reader, never
  its name, so the wave files and extracted trees of a game work without an
  archive around them; the IMA-ADPCM waves, which only ever exist loose, are
  now reachable from the command line. A wave writes `<name>.wav`, a sequence
  `<name>.mid` (from the top of its data, with no bank, as a group's sequence
  does; a labelled multi-entry bank writes `<name>/<label>.mid` instead, see
  #67 below), a wave archive a folder `<name>/` of `<n>.bcwav` and `<n>.wav`, a group
  a folder `<name>/` laid out as inside an archive. A bank is converted only if
  it names no sample; otherwise it is refused with a one-line reason (its
  samples are named by index into its archive's wave-archive table), and in a
  loose group a bank that names samples is written out as `.bcbnk` and reported
  in the default notice instead of converted (one that names none converts). No
  `.log` is written for a loose file. Every output is checked against the other
  inputs of the run before it is written (archives included, since a loose file
  is often a child an archive would extract, so `caesar -o out game.bcsar
  out/game/WARC_1/0.bcwav` is a collision). A loose output file is refused if it is an
  input of the run or the same file as one under another name (a hard link), or
  if an earlier input already wrote it. A folder is refused if it is itself an
  input file, if an earlier input already wrote there, or if any input of the run
  lies anywhere inside it, even one no output name could collide with: the
  folder of a loose wave archive or group, and an archive's whole output folder,
  which is claimed before it is extracted (a `.bcsar` may itself lie directly in
  that folder: no file it writes directly there is a `.bcsar` (its `.log`, its
  groups' `.bcgrp` dumps and their sequences, a nameless child's dump); an
  archive named otherwise is refused there; an archive's files are not claimed one by one, only its folder and its `.log`,
  so a hard link planted inside an archive's folder is not detected). A refused input fails with one `MESSAGE` line naming
  the path (`refusing to write ...`), the first input's output stays, later
  inputs still run, and the exit code is 1 at the end. So no loose file's output
  lands on an input, no archive is extracted into a folder that holds another
  input, and no
  input's output replaces another's.
  Output impact for archives: every run of one archive is output-identical,
  console included (also a `.bcsar` re-extracted into the folder it lies in;
  an archive of another extension lying in its own output folder is now
  refused);
  two archives with one name given together with `-o`, or one archive named
  twice in a run, used to be extracted into one shared folder, overwriting, and
  the second is now refused. Only inputs that were rejected with a wrong-magic error before now
  produce output.

- **`tools/diag-smoke` pins the IMA-ADPCM decode.** A synthetic IMA wave that
  touches every step size, every index adjustment and both clamps is converted
  as a loose file and its PCM compared with a literal taken from
  `vgmstream-cli` (not from caesar); changing any step size or adjustment by
  one, or the nibble order, fails it. Further loose-file fixtures cover the
  routing of each child format, the bank refusal, and the refusals to write over
  an input or over an earlier input's output. Tooling only; output-identical.

- **Wave sounds (CWSD) are converted: one `.wav` per wave sound.** Most sound
  effects live in `.bcwsd` files, which were skipped outright. Each wave sound
  file is now dumped as `WSD_<file id>/WSD_<file id>.bcwsd` beside the wave
  archives, with one `.wav` per wave sound in the same folder, named after the
  sound record that names it (the numeric-only symbols get a `WSD_` prefix; a
  wave sound no record names is written under its index). Each is rendered from
  the wave its note event plays. A wave sound in a group plays the wave archives
  of that group (its own copy where the group stores one); one that table cannot
  resolve (a wave archive only a later group stores) waits for the last pass and
  plays the finished table, as do the files the archive embeds itself. The same
  physical file (a group entry pointing at bytes the archive already listed) is
  converted once. Files that merely have the
  same bytes are not the same file: an archive's copy beside a group's, or the
  same bytes in two groups, resolve against different tables and can differ, so
  each is converted and gets its own folder (`WSD_<id>`, then `WSD_<id>_2`, `_3`
  ...; a different copy under the same file id gets one too); only byte-identical
  files of one place are written once.
  **Rendering.** Pitch scales the sample rate exactly (no resampling). The note
  volume goes through the engine's decibel-square table, the same one the player
  applies to a bank note's volume byte: amplitude 10^(table[v]/200), which is
  (v/127)^2 for bytes 2 to 127 (bytes 0 and 1 sit at the table's floor, about
  -72 dB, not at 0). The pan: a centred pan byte (64) leaves the wave exactly as
  stored, mono and at full level, and so does a pan byte past 127 (the player's
  "no pan" value). Any other byte applies the player's pan curve, p = (byte - 64)
  / 63, left = Curve(p), right = Curve(-p), byte 0 hard left, a quantised sqrt
  table with constant power: about 0.70 per side near centre, and a mono wave
  becomes stereo. So the centre is a step, not part of that curve: a centred sound
  is about 3 dB hotter than its off-centre neighbours, and hotter than the
  player's own mix, which puts 0.707 on each side even at centre. A looping wave
  keeps its loop in a `smpl` chunk.
  **Notices.** Counted in the default notices: the effect sends (the `.wav` is
  dry), a low-pass filter, and note timing / extra events / note and surround pan
  (this last one never fires on the corpus). Left out and not reported: the
  envelope's release, and the sound record's own volume byte (an archive-level
  level that is not part of the wave sound file; the converter leaves per-sound
  volume to the player, as the MIDI path does). One file's trouble is a notice and
  never the archive's: a wave sound file that cannot be read keeps its raw
  `.bcwsd` and writes no wave sounds, a record naming a file that is not a wave
  sound file, a file whose length runs past its archive or group, and a wave sound
  whose wave cannot be written in a WAV header are skipped, and the rest of the
  archive is written with the exit code unchanged (none of these occurs in the
  corpus). **Output impact:** adds files only, across the 93-archive corpus one
  folder per wave sound file the walk found, 1,166 `.bcwsd` in all (the 1,166
  files the round-trip counts, each in a folder of its own), and 37,975 `.wav`,
  one per wave sound; the 274,598 existing files are byte-identical (0 changed, 0
  removed, `.log` included). Console: the "CWSD wave-sound blocks skipped" notice
  is gone; stdout gains one echo line per new file; stderr gains three notices
  (written dry 37,975, low-pass filter not applied 55, wave sounds in files that
  are not embedded in the archive 511).

- **The player's volume and pan laws are shared with the converter.** The
  decibel-square volume table and the pan curve moved out of `src/play/Dsp.cpp`
  into `src/EngineLaws.hpp` (header-only, so `caesar_core` can use it), and
  `caesar-play` calls them there. Player output-identical (the render goldens are
  byte-identical); converter output-identical.

- **`caesar-roundtrip` round-trips wave sound files, and `--scan-cwsd` surveys
  them.** `Cwsd` gains a `Serialize` (every structure written at its retained
  offset, any byte no field covers kept as a gap span), so BCWSD, the last opaque
  format, is verified like the rest: 1,166 of 1,166 re-serialised byte-identically
  over a poisoned source, and the byte-flip proof now covers it. `tools/diag-smoke`
  gains fifteen synthetic wave sound fixtures (a control, a retained gap,
  note-level fields, an unknown flag, an oversize table, an oversize file in the FILE
  table and in a group, a record naming the wrong file, a group copy ahead of its
  wave archive, group variants and repeats, an archive copy beside a group's, two
  groups each playing their own wave archive, wave sounds playing a later group's
  wave archive from the archive and from a group) and checks the files a fixture's
  exit 0 still wrote, from an empty output folder each run. Tooling only; converter
  output unaffected.

- **Render goldens pin the portamento duration and pitch-LFO depth laws.**
  `tools/play-goldens` gains `porta-deamon` and `lfo-magic`; reverting either
  law now fails its golden and no other. Tooling only; output-identical.
- **`caesar-roundtrip` round-trips wave archives, waves and groups, and
  compares only after destroying the source buffer.** `Cwav`, `Cwar` and `Cgrp`
  gain a `Serialize` that rebuilds framing from typed fields and copies only the
  payload (never re-encoding samples); every unit is serialized after its source
  bytes are overwritten, so a serializer that reads the live buffer fails. BCWSD
  followed once CWSD was parsed (above). Tooling only; converter output-identical.

- `tools/capture-cartridge/build_cartridge_v6.py`: a third OpenTrack battery,
  for what a re-opened track keeps (tie mode, note-wait, a pending sweep, a
  pending glide start key) and for pan under a sounding note, portamento time
  above 127, a tempo change during a glide and a glide that is re-opened. No
  effect on converter output or on rendered audio.

- `tools/capture-cartridge/build_cartridge_v4.py` and `build_cartridge_v5.py`:
  two capture batteries that ask the console what OpenTrack does (when an
  opened track starts, a track outside the sound's allocation, a track that
  has ended, a track re-opened while it runs, a track opening itself), built
  to be read through the DSP tap and compared with `tap_compare.py`. No effect
  on converter output or on rendered audio.

- `tools/play-compare/mid_trace_compare.py`: checks the converter's `.mid`
  files against what `caesar-play` schedules, sequence by sequence and track
  by track (the same notes at the same ticks; a track missing, extra or
  shifted; notes on one side only), for one archive or a list of them in
  parallel. `caesar-play --trace` now prints each sequence's start offset and
  bank in its `# seq` summary lines, which is what lets the tool pair every
  sequence with its file. No effect on converter output or on rendered audio.

- `tools/play-compare/tap_compare.py`: compares a `caesar-play --trace` with a
  DSP-tap capture of the console playing the same sequence, note by note
  (onset, time at full level, release tail and its slope, pitch, lane gains,
  attack curves against the player's own envelope constants). No effect on
  converter or player output.

- **`tools/play-compare` — compare two `caesar-play` builds on whole
  archives.** `trace_compare.py` pairs the two builds' `--trace` rows and says
  whether any note moved or changed, and how far note ends moved (equal, within
  one audio frame, beyond it). `render_compare.py` renders every sequence with
  both and sorts each pair into identical, silence-only, tail, or differs. The
  render goldens say whether eight renders moved; these say which notes and
  which sounds across an archive. Tooling only; no output changes.

- **`tools/dsp-tap` runs on the console, and has a reader.** The Luma 3GX tap
  that copies the console's per-voice DSP configuration every audio frame was
  brought up on a New 3DS. It now writes a breadcrumb log, waits for the game's
  DSP, stays idle until an arm file appears and stops when it goes (or after a
  cap), batches its SD writes, and runs its sampler above the game's threads.
  An armed capture of the battery cartridge recorded 17,105 of 17,105 frames,
  and an analog recording made with the tap running matches one without it to
  0.003 dB. `tools/dsp-tap/dsptap_inspect.py` validates a dump and, with
  `--events`, decodes what each voice was told (every slot is a delta: only the
  fields its dirty word flags are real). Tooling only; output-identical.

- **`tools/diag-smoke` — a corpus-free CI check of malformed-input diagnostics.**
  `diag_smoke.py` writes small synthetic `.bcsar` files from scratch (bad magic
  and byte-order mark, wrong declared length, a section offset outside the
  file, a header/block length mismatch, string and embedded-file length
  overruns, unknown INFO chunk id and file-record type, empty and missing file)
  and asserts `caesar` exits 1 with each mechanism's error-family marker; it now
  runs after the usage smoke step on all three CI operating systems, so public CI
  covers the failure paths that `tools/diag-goldens` pins only locally. Tooling
  and CI only; output-identical.

- **`caesar-play --zones` and `--trace` — two read-only diagnostics.** They
  answer which bank zones and which sequence notes play a given wave, and at
  what pitch, level and envelope. `--zones <archive> [--wave <warFileId>:<waveIndex>]`
  prints a TSV of every bank zone (its wave, tune/volume/pan/envelope fields,
  the unnamed words, and a status saying whether it can sound); `--trace
  <archive> [--seq <name-or-index>] [--wave …]` runs the same sequence VM as
  `--render` up to note-to-voice resolution and prints a TSV of every note event
  with the zone it resolved to, the semitone offset and playback speed, the
  envelope used, sweep/portamento, the track's mix state at note-on, and
  `fired` or `dropped:<reason>`, plus per-sequence counts and a drop-reason
  histogram. Existing modes (`--list`, `--render`, `--render-note`) are
  output-identical; no audio or converter output changes.

- **`tools/sample-locate` — find a bank sample inside a recording.** A
  numpy/scipy command-line tool (`speeds`, `semis`, `pursue`, `fit`, `all`)
  that pins where, at which semitone, in which stereo channel and at what level
  a sound-bank wave occurs in a reference recording, by sample-exact matched
  filtering. Worked case in its README: one Kid Icarus: Uprising sequence found
  note for note in a CD master. Tooling only; output-identical.

- **`tools/console-capture` live-shakedown hardening (console-in-the-loop
  automation shipped).** The capture pipeline is now live-proven end-to-end on
  the New 3DS (console-tolerance PASS): a closed-loop `RosalinaMenuDriver`
  pins the console volume override (rig constant 65%) verified against the
  Rosalina text readout; deploy is verify-first (hash the on-console cartridge
  read-only; push only when bytes differ — the boot-time file service is
  write-confined to `/luma/staging/`); the plaza navigation path is the
  live-verified route (HOME-tile walk, Y/switch-icons, touch-select). Offline
  tests 26 → 32. Tooling only; output-identical.

- **`tools/dsp-oracle` — the stage-3 DSP oracle (offline measuring
  instrument).** Vendors the teakra Teak-DSP interpreter (MIT, pinned commit,
  no patches) and adds a standalone `dsp_oracle` that boots the console's real
  DSP1 firmware (extracted locally from the user's own dumps via the included
  self-certifying `extract_dspfirm.py`; the firmware is copyrighted and never
  committed) through the LLE boot/pipe protocol to the audio callback, capturing
  the final stereo mix as WAV. Its own standalone CMake tree — never part of the
  main build or CI. Output-identical: no converter or player code touched.
- **`dsp_oracle --click` (stage-3 commit 2)** renders one dry PCM16 source
  through the real DSP firmware and captures it at the final mix, and answers
  route-a: the firmware **does** write the final mix back to the ARM11-visible
  `final_samples` region (word 0x8540) — region peak equals DAC peak at every
  amplitude. New `dsp_oracle_config_smoke` target. Offline measuring instrument
  only, out of caesar_core and CI; output-identical.

- **`tools/console-capture/` — hands-free New-3DS audio capture harness.**
  Independently-callable stages (preflight / deploy / navigate / record /
  verdict / perturbation-A-B) reusing `n3ds-mcp` by import; 26 offline tests
  against the simulators + a fake ffmpeg/ftp. Offline dev tooling only,
  output-identical (no caesar output type changes).
- **`tools/dsp-tap/` — Luma 3GX DSP shared-memory tap (scaffold + design).**
  Route-b console-capture side of the analog-free program: a barebones `.3gx`
  (not CTRPluginFramework — that is not GPL-compatible with this repo) that
  streams per-frame DSP config to an SD ring; versioned dump-format contract in
  `DSP-TAP-DESIGN.md`. Optional devkitARM, never in caesar_core/CI;
  output-identical.
  **First devkitARM build + 3gxtool pack DONE (2026-09-09)** on the dev VM:
  `build/dsp-tap.3gx` packs clean and its header validates against the loader's
  struct layout (`_start` at 0x07000100, three contiguous 5/4/6 segments,
  checksum exact). The build corrected five scaffold-vs-loader assumptions
  (entry semantics, `.plgInfo` keys, low-u32 targets, no-crt0 → static ring +
  raw `svcCreateThread`, `srvInit` before `fsInit`); on-console bring-up
  remains.
- **Battery-v2 console-capture analysis scripts** (`tools/capture-cartridge/`):
  `analyze_capture_v2.py` (pilot-normalized pan L/R split + law/direction,
  LPF corner, velocity, steal tie-order), `analyze_capture_v2_trackB.py`
  (release/decay slopes, LFO FM-demod, portamento rate law, reverb residual),
  and `verify_lfo_porta.py` (independent blind re-measure). Offline analysis
  tooling; output-identical.
- **`tools/surround-probe/partb/` — Surround Part B stimulus + register reader,
  live run DONE (2026-07-19).** A span-sweep (`0xD7`)/`front_bypass` stimulus
  cartridge (`build_partb_cartridge.py`, byte-identical stage-1 round-trip gated)
  and a one-shot Rosalina GDB-RSP client (`gdb_read.py`, dual-dumps both candidate
  gain layouts + raw slot bytes; 36 offline checks). The live New 3DS read **bound
  `span` (0xD7) to the DSP MAIN rear gain lanes** (`SourceConfiguration.gain[0][2]`/`[0][3]`,
  a constant-power front↔rear crossfade) and **settled the gain address**:
  Candidate A (f32 @ slot+0x04) is the live shared-memory layout; Candidate B
  (s16 @ slot+0x3c) is disproven (an ARM11 intermediate). Offline dev tooling;
  output-identical.
- **`tools/dsp-shared/dsp_gain_geometry.h` — one cross-tool authority for the
  per-voice DSP gain geometry.** The gain offset (previously duplicated and
  diverged across `gdb_read.py`, `shared_mem.h`, `dsp_regions.h`) now lives once;
  the C/C++ consumers `#include` it and the Python reader parses it, so they cannot
  re-diverge. Flipped to settled = Candidate A by the Part B live read. Offline
  dev tooling; output-identical.
- **`tools/gate/` — the player-change regression-gate orchestrator.** `gate.ps1`
  runs the five offline nets (`ab-verify`, `play-goldens`, `diag-goldens`,
  `roundtrip-verify`, `console-tolerance`) as isolated `pwsh` children honouring
  the shared 0/1/2 (+ab-verify's 3) exit contract, into one FULL PASS / FAILED /
  ERROR / REDUCED verdict; `-SkipCorpus` forces a loud REDUCED and a missing
  binary fails fast BLOCKED (it never builds). A checked-in `goldens-manifest.json`
  (sha256/provenance, never content) is verified first so a missing/altered
  gate-critical golden marks its net DEGRADED (killing the silent-shrink hole,
  proven live: a poisoned hash → exit 3 even though the net itself passed).
  Offline dev tooling; output-identical.
- **`tools/console-capture` — deploy moved onto the file-service titles lane,
  a per-step `ScreenSource` seam, and a `SoundTestProfile` (offline, 51 tests).**
  `deploy()` now pushes over the 4952 `/luma/titles/` STOR lane (ftpd:5000 no
  longer needed for cartridge deploy), refuses an over-16-MiB cartridge before
  any transfer, and — new hard constraint proven live — **refuses to write while
  the NTR-HR stream is up** (a sustained STOR dies within seconds during NTR
  streaming; RETR is unaffected). A `RosalinaScreenshotSource` gives a per-step
  NTR-free eye (menu → screenshot → fetch newest BMP by set-difference), and
  `SoundTestProfile` lifts the plaza navigation constants (HOME→plaza corrected
  to the 3rd tile). Offline dev tooling; output-identical.
- **`caesar-play --list` now prints each entry's INFO volume byte.** The list
  already loaded the per-sound volume byte but never showed it; `doList` gains
  a `vol` column between `start` and `name`. Output-identical everywhere else
  (extraction and `.wav` renders unchanged; only `caesar-play --list` stdout
  gains a column).
- **`tools/capture-cartridge` — the console calibration cartridge builder.**
  Surgically patches a retail `MeetSound.bcsar` (same-size, in-place, by-name
  lookup; three byte regions) so StreetPass Mii Plaza's `BGM_MAIN_Mii_Only_One`
  plaza tune becomes a hands-free 43.5 s looping calibration battery played by
  the console's own engine via Luma3DS LayeredFS — replacing the impractical
  per-SE in-game trigger hunt in `docs/CAPTURE-REQUEST.md`. The driver gates
  the build on converter parse, byte-identical round-trip, a `caesar-play`
  prediction render, and a numerical schedule check. Tooling only:
  output-identical (no `src/` change; all converter and player outputs
  unchanged).
- **`caesar-play` — the suite stage-2 offline dry player (Phase I: first audible
  `.wav`).** A new `caesar_play` static library and `caesar-play` CLI, built
  alongside the converter but entirely separate from it: they re-interpret
  `Cseq`'s emit walk as a concurrent real-time sequencer feeding an in-memory
  voice DSP that mixes at the DSP's native 32,728 Hz and resamples once
  (Blackman-Harris windowed-sinc) to the output rate. `caesar-play --list` names
  an archive's renderable sequences; `--render <archive> --seq <name-or-index>
  --out <file.wav> [--rate <hz>] [--max-seconds <n>]` renders a chosen sequence to
  a 16-bit stereo WAV with no audio device; `--render-note` is the single-voice
  DSP proof. Loads read-only via `Csar::Parse` and an in-memory construct+parse of
  the wave archives, banks and sequence (no extraction, no `.wav`/`.sf2`/`.mid`
  written). A render golden net (`tools/play-goldens`) byte-pins the rendered WAV
  hashes with a determinism guard and self-test. Commands wired: notes, rests,
  program change, tempo (0xE1), timebase (0xB0), note-wait (0xC7), OpenTrack/
  Jump/Call/Return/Fin, and the `[If]`/variable/comparison VM; volume/pan/pitch/
  LFO/fx-send commands are safe-skipped (no timing desync) pending later commits.
  **`output-identical` for the converter** — `caesar` is a byte-for-byte unchanged
  parallel target (ab-verify + diag-goldens both exit 0); this adds a new build
  artifact only.
- **`caesar-play` Phase II — the "mostly right" milestone (C4–C6): native
  envelope, voice pool, and gain/pan/pitch.** The dry player now shapes every note
  with a direct port of the NW4R/NW4C `EnvGenerator` (attack/hold/decay/sustain/
  release) instead of a declick gate — its `DecibelSquareTable`/`attackTable` read
  byte-for-byte from the console binary, `CalcRelease` verbatim, so a `release`/
  `decay` byte of 127 stops the voice in one step (the instant-release correction,
  no fake 3.5 s tail); Cbnk's SF2 timecent approximations are ignored. Voices now
  contend for the single 24-voice priority pool (reuse-free / steal-lowest /
  refuse-if-front-outranks, verbatim from the disasm), with `0xC6` track priority
  and `0xB2` mono/poly honoured (both of which the converter can only drop). Track
  volume (`0xC1`), master volume (`0xC2`), expression (`0xD5`), additive pan
  (`0xC0`/`0xDC` + the note's own pan, equal-power), velocity (linear-squared), and
  pitch bend + range + coarse-tune (`0xC4`/`0xC5`/`0xC3`) fold natively into
  per-voice gain / pan / step — resolving Phase I's dry-sum clipping (BGM_DEN_RESULT
  peak-clip 0.64 % of samples → 11 samples, RMS 0.29 → 0.12, with a real stereo
  field). **`output-identical` for the converter** — `caesar` stays byte-for-byte
  unchanged (ab-verify + diag-goldens exit 0); only `caesar-play`'s audio changes.
- **`caesar-play` Phase IV — the console-tolerance net (`tools/console-tolerance/`),
  built and self-validated, and run against the real captures.** A numpy-only
  analyzer (`console_tolerance.py`) verdicts a `caesar-play --render` against a New
  3DS line-in capture of the same sequence to the stage-2 criterion — match within
  tolerance EXCEPT the reverb tail — over four metrics (envelope fit, onset-timing
  tempo/clock, per-channel Welch-PSD distance, loudness distribution), reports the
  reverb-attributable residual separately (never a failure; it is stage 3's target),
  and emits a targeted measurement for each flagged constant (output level, pan,
  vibrato rate, tail-decay time, interpolation HF). A PowerShell driver
  (`console-tolerance.ps1`) renders each captured sequence at the capture's own rate
  and verdicts it (default `-CapturesDir` is the extracted MeetSound bank directory,
  handling **192 kHz / 16-bit** captures), with the ab-verify/play-goldens discipline
  (build-freshness gate, Stop-funnel, exit 0/1/2). A mandatory `--self-validate`
  synthesizes a realistic capture-chain fixture (capture-rate resample, gain, −85 dBFS
  noise, lead-in, ±50 ppm drift, exponential reverb tail) that must PASS while three
  negative controls (wrong tempo, padded release, different sequence) each FAIL their
  named metric. First real run: `BGM_MAIN_Mii_Only_One` and `BGM_DEN_EMPTY_LANDSCAPE`
  both PASS all four metrics against their console captures. **`output-identical`** —
  no C++ changed; this is dev tooling only (`caesar` byte-for-byte unchanged).
- **`caesar-play` Phase III — the fidelity mass (C7–C10): live `_t` ramps, tie,
  sweep, portamento, the LFO, and the remaining track features.** Per-track
  volume/pan/pitch/expression stop latching at note-on: a reusable
  timeline-flattener makes them **live curves** a sounding voice follows every
  frame, and a `_t`-suffixed command glides the parameter to its target over the
  trailing duration (the ~462k-event ramp mass). Tie (`0xC8`) plays **one
  continuous voice** across its notes, retuning it with no re-attack (the tied
  WarpstarUp sweeps go from 249 stolen voices to 3 continuous ones); sweep
  (`0xE3`) and portamento (`0xC9`/`0xCE`/`0xCF`) add independent intra-note pitch
  glides. The persistent, retargetable track **LFO** (`0xCA`–`0xCD` + `0xE0`)
  renders vibrato / tremolo / auto-pan (pitch cents = depth × range; rate linear in
  the commanded value). Mid-sequence **bank switch** (`0xB6`) re-points a track's
  instrument lookup to another in-archive bank (resolving notes that otherwise
  drop); velocity range (`0xB3`), track mute (`0xDD`), damper (`0xDF`), and an RBJ
  low-pass biquad for the LPF cutoff (`0xD8`/`0xB4`/`0xB5`) round it out. Four new
  render goldens pin the repros (a ramp fade, a tie sweep, a vibrato tune, a
  bank-switcher). LFO rate/sine, portamento timing and the biquad topology are not
  in the disasm and are flagged for the Phase IV console capture. **`output-
  identical` for the converter** — `caesar` stays byte-for-byte unchanged (ab-verify
  257,125 files + diag-goldens 18/18 exit 0); only `caesar-play`'s audio changes.
- **BCSAR container round-trip serialization (`Csar::Serialize()` in `caesar_core`)
  — the stage-1 milestone reached: byte-identical BCSAR + BCSEQ + BCBNK round-trip,
  proven corpus-wide.** The inverse of `Csar::Parse`, reading only model state
  (child blobs, opaque tails, the STRG lookup tree and the `0x220B` block are the
  only reads of the source, and those are pure copy-throughs). It rebuilds the CSAR
  header, the STRG string table, the INFO section (8-entry reference block, each
  sub-table's count + entry-offset array, and the FILE table's `0x220C` data
  offsets) and the FILE section, recomputing every section and sub-table offset/
  length from the laid-out content. Child blobs are copied through as spans (the
  deep BCSEQ/BCBNK re-embed is an optional later capstone); the FILE section lays
  out only the **maximal (top-level)** blobs and **re-points** a nested FILE entry
  (a bank/sequence/wave-archive that lives inside a CGRP container blob) into that
  copied container rather than emitting it twice. Layout facts pinned by a
  standalone parser+serializer over all 82 corpus archives first: `declaredLength`
  (the header file-length word) is larger than the physical file for archives that
  reference external content and is retained separately; a few archives carry no
  STRG symbol table (`StrgOffset == 0xFFFFFFFF`); the `0x220B` "end" reference is a
  real trailing metadata block, not padding; FILE blobs are `0x20`-aligned with
  all-zero gaps. The `caesar-roundtrip` dev tool's `--verify` now re-serialises the
  container itself: **82 / 82 archives byte-identical, 0 mismatched** (BCSEQ stays
  20,791 / 20,791, BCBNK 11,136 / 11,136). With all three deep formats serialising,
  the per-archive and corpus exit contract reaches its final form — **exit 0 = every
  deep format matched**, the permanently-opaque BCWAR/BCWAV/BCWSD/BCGRP children
  reported SKIPPED informationally (they never block a pass). The exe's `--selftest`
  and the wrapper's `-SelfTest` byte-flip proof now cover BCSAR as well as BCSEQ and
  BCBNK. (`output-identical` for the shipped `caesar` — the added `Csar::Parse`
  retention produces no output and `Serialize` is dev-tool-only; 82-archive /
  257,125-file corpus A/B byte-identical with identical stdout/stderr, exit 0;
  18-surface diagnostics goldens byte-identical.)
- **BCBNK round-trip serialization (`Cbnk::Serialize()` in `caesar_core`) — the
  stage-1 milestone's second serializer, proven byte-identical over the whole
  corpus.** The inverse of `Cbnk::Parse`, reading only model state and never the
  source buffer. The header, INFO header, CWAV table and instrument table are
  recomputed at their fixed positions; the instrument and note bodies are written
  **positionally** — each at its retained file offset into a zero-filled buffer —
  because the offset tables place bodies out of index order with gaps between them,
  so a linear re-emit is impossible. The one Cbnk-internal trap (found by a
  standalone parser+serializer over all 11,136 corpus banks before the C++): the
  read fields tile each bank almost perfectly, but a handful of note-body tails
  and inter-body pads are never read — corpus-wide only ~1.5 KB across 5 banks —
  so `Parse` now captures those unread runs (only the non-zero ones; the rest are
  reproduced by the zero fill) and `Serialize` overlays them. The `caesar-roundtrip`
  dev tool's `--verify` now re-serialises every embedded `.bcbnk` and compares
  against a saved source span: **11,136 / 11,136 banks across 82 archives
  byte-identical, 0 mismatched** (BCSEQ stays 20,791 / 20,791; the BCSAR container
  and the opaque BCWAR/BCWAV/BCWSD/BCGRP children remain SKIPPED, so the run stays
  exit 2 = PARTIAL by contract until the commit-4 container serializer). The exe's
  `--selftest` and the wrapper's `-SelfTest` byte-flip proof now cover BCBNK as
  well as BCSEQ. (`output-identical` for the shipped `caesar` — the `Parse`
  gap-capture produces no output and `Serialize` is dev-tool-only; 82-archive /
  257,125-file corpus A/B byte-identical with identical stdout/stderr, exit 0;
  18-surface diagnostics goldens byte-identical.)
- **BCSEQ round-trip serialization (`Cseq::Serialize()` in `caesar_core`) — the
  stage-1 milestone's first serializer, proven byte-identical over the whole
  corpus.** The exact inverse of `Cseq::Parse`: it walks the parsed command map
  and re-emits every command's prefix/status/argument bytes (canonical VarLen,
  big-endian fixed-width command args, `Rnd` bounds verbatim) plus the CSEQ
  header and the LABL symbol section, reading only model state and never the
  source buffer. Three findings drove the design and are now handled exactly:
  the DATA section's `0x20` zero-padding is parsed as phantom note commands that
  spill up to two bytes into LABL (reproduced by re-emitting the command stream
  and truncating to the retained section length); the LABL entry table carries
  duplicate-target labels the parse's pointer-keyed map collapses (a full label
  table is now retained on the model, separate from the per-command label Export
  uses); and each LABL record is null-terminated and 4-byte aligned with the
  section `0x20`-padded. The `caesar-roundtrip` dev tool's `--verify` now
  re-serialises every embedded `.bcseq` and compares against a saved copy of the
  source span: **20,791 / 20,791 sequences across 82 archives byte-identical, 0
  mismatched.** A new `--selftest` mode and the wrapper's upgraded `-SelfTest`
  carry the byte-flip proof (round-trip a real BCSEQ, then confirm a planted
  one-byte diff is caught). Shared little/big-endian + canonical-VarLen emit
  primitives (`WriteFixLen`/`WriteVarLen`, the inverses of the `ReadFixLen`/
  `ReadVarLen` parse helpers) live in `Common` for the BCBNK/BCSAR serializers
  to reuse. (`output-identical` for the shipped `caesar` — additive `caesar_core`
  API + dev-tool proof only; 82-archive / 257,125-file corpus A/B byte-identical
  with identical stdout/stderr, exit 0; 18-surface diagnostics goldens
  byte-identical.)
- **`caesar-roundtrip` — a development tool (not shipped) that scaffolds the
  stage-1 byte-identical round-trip verifier and carries the two one-time corpus
  scans that gate the serializer commits.** It is `caesar_core`'s first external
  consumer, which is why `caesar_core` now carries an explicit
  `target_include_directories(... PUBLIC src)` instead of borrowing the header
  path from libsmfc. `--verify` parses an archive read-only, enumerates every
  embedded child plus the container, copies each source span out, and (once a
  `Serialize()` lands) compares a re-serialisation against that copy; with no
  serializers yet it reports every format SKIPPED and exits 2 ("nothing
  verifiable"), so the harness can never print a false pass. `--scan-varlen` and
  `--scan-gaps` produced the commit-0 gate verdicts. A `tools/roundtrip-verify`
  corpus fan-out wrapper (ab-verify-grade guards + a self-test) drives it.
  (`output-identical` for the shipped `caesar` — new dev binary only; public CI
  builds it but the release zip does not package it; 82-archive / 257,125-file
  corpus A/B byte-identical with identical stdout/stderr, exit 0; 18-surface
  diagnostics goldens byte-identical.)
- **The convert-time variable VM — sequence variables, comparisons, and `[If]`
  conditions now execute during conversion.** The extended command space that
  previously dropped with notices (353k `setvar`-family ops, 210k comparisons
  corpus-wide) runs in a deterministic VM: all 12 variable ops and 6
  comparisons with byte-verified 3DS semantics (each op was disassembled in a
  real CTR binary — including the ÷0-guarded div/mod, `notvar` complementing
  the *operand*, and the s16 wrap), 48 variable slots in the engine's three
  scopes, and the `[If]` prefix gating **every** command as the CTR engine
  does — including `Fin` and `Return`, where the 3DS port diverges from the
  Wii engine (conditional truncation is real hardware behavior; disasm-cited
  in the code). Consequences: `Var`-valued arguments now carry the live
  variable value instead of the variable *index*; conditional jumps are
  evaluated exactly, retiring the two-reachability dispatcher heuristic;
  counted conditional loops unroll until their comparison clears (budgeted);
  self-contained RNG re-roll loops — which always eventually play on hardware
  but whose exit a PRNG-free converter can never roll open — take their gated
  exit once instead of ending the track silent; and a per-track execution
  budget closes a latent infinite-loop hazard on `Call` cycles. Converter
  policies, each surfaced by a notice: variables initialise to 0 (the
  game-at-rest "default section"; a two-init corpus A/B against the hardware's
  −1 power-on value showed −1 rescues nothing and silences 1,294 more files),
  `randvar` and `Rnd` arguments stand in their range midpoint, and reads of
  never-written (game-seeded) variables are flagged per execution. Also
  retires the latched-stand-in hazard at note-wait/portamento/timebase (a
  `Var`-prefixed flag used to latch the variable index as persistent state).
  (changes `.mid` only — 3,356 files across 55 archives; net +37k note-ons as
  conditional content becomes reachable; an independent SMF parse of every
  changed pair ran clean; 332 files render honestly silent where the old
  converter fabricated notes by ignoring conditions — each is a
  mechanism-diagnosed game-triggered spin-wait or minority-probability random
  selector, named by its read-before-write notice; no `.sf2`/`.wav`/raw dump
  differs and no file is added or removed)

### Changed

- **Bank notes are read the way the engine reads them (#42).** A bank note is a
  reference to a velocity table (direct, range or index) that names one or more
  velocity regions, and a region's parameters sit wherever its flags word puts
  them. The converter used to read every field at a fixed offset, which is right
  only for the one flags word every known bank uses. A bank with another flags
  word now converts with the right key, volume, pan, pitch and envelope (a
  parameter the flags leave out takes the engine's default) instead of a
  plausible misreading, and the "unrecognized flags word" notice gives way to one
  for flag bits the engine itself does not read. A note whose velocity-table
  type the engine does not know is dropped with a notice, as the engine drops
  it, rather than refusing the bank. The velocity-split notes of five
  banks are now parsed whole; the SF2 and the player still use the first region,
  as before. `caesar-play --zones` shows the velocity-table type, the flags, the
  ignore-note-off and key-group bytes and every region (bound:wave:key) in place
  of the raw note words. Output-identical on the corpus (console included);
  `caesar-roundtrip` re-serialises all 11,277 banks byte-identically.

- **A loose multi-entry `.bcseq` writes one `.mid` per label (#67).** Most loose
  `.bcseq` files are shared sequence banks: every sound starts at its own offset
  into the data, which an archive's INFO record names for an embedded copy and
  the file's own LABL section names here. A loose `.bcseq` that carries labels
  now writes one `.mid` per distinct label target, into a folder named for the
  input (`<stem>/<label>.mid`, the label made safe the way an archive names a
  sequence; the first label in file order names a target two labels share, and
  labels that map to one safe name, case ignored, are suffixed `_2`, `_3`, ...;
  an empty label falls back to its index), each entry converted from its own offset as an archive's entry is. A file with no labels
  keeps the one `<stem>.mid` from the top of the data, exactly as before.
  `tools/diag-smoke` gains fixtures for both (a two-entry bank whose entries
  play different notes, a label-less file, and two labels differing only in
  case, and a label the file system refuses as a name). A `.mid` the file
  system refuses to create or finish writing is now an error for that input
  instead of a silent success; for an archive that stops the run at that entry,
  as a failed `.wav` write already does. Output impact: only loose `.bcseq`
  inputs change; every successful archive conversion is identical.

- **`caesar-play` runs counted loops (#17).** A loop start `0xD4` with a loop end
  `0xFC` plays its body `count` times, the count being 0xD4's argument (a
  variable's value or a random range's midpoint included); a count of 0 never
  ends, so its `0xFC` is the track's whole-song loop point (see `--loops`) and the
  track ends there. The player used to skip both commands, so a loop body played
  once and the track read on past the `0xFC`, which for a loop that never ends was
  into whatever code follows it, the next sound's among it. Every command of every
  repeat counts toward the track's execution limit: each repeat, and each
  whole-song pass, starts the 1M-command budget over (a 255 x 255 nest of a
  16-command body, 1.04M commands, finishes), and a ceiling of 16M commands per
  track that nothing refills ends a track that nests counts too deep, or takes a
  thousand passes of a body that takes no time; the render summary then counts the
  tracks that ended there (no corpus sequence reaches either limit). This entry
  leaves the converter as it was: it still writes a counted loop once, with EMIDI
  loop markers (CC116 holds the count); what it does at a loop whose count is 0 is
  #76 under Fixed. Output impact: `caesar-play` renders and `--trace` change for
  the sequences that execute a counted loop; 2,915 of the corpus's 34,661 traced
  sequences execute one and 1,721 of the 45,150 listed ones schedule differently
  (1,264 only finite counts, 295 only count-0 loops, 162 both); the ten
  play-goldens renders are byte-identical. `caesar` and every file it writes are
  output-identical.
- **A wave whose sample rate would wrap the WAV byte rate is refused.** The shared
  RIFF writer (`WriteWav`, used for a wave's own `.wav` and for wave sounds) now
  throws when the sample rate times the channel count times 2 does not fit 32
  bits, i.e. a rate of 2^31 or more for a mono wave (2^30 for two channels),
  where a crafted BCWAV used to write a header whose byte rate had wrapped; such a
  file now fails its archive with an error. No wave in the corpus is near it, so
  the corpus output is identical.

- **A zero-length note now lasts as long as its sound (#51).** With note-wait
  on, a note written with length 0 holds its track until the note's sound
  ends, measured by the player's own voice model, and the `.mid` note gets
  that length instead of none. Sounds the console holds until the game stops
  them end at the last tick (at least four beats), with a notice; notes whose
  wave or bank is not in the archive keep a short or zero length, also with a
  notice. `.mid` changes in sequences that run a zero-length note (13,255
  files in the corpus) and stderr gains the new notices (47 archives); every
  other output, and the player, output-identical.

- **A bank finds its wave archive through the archive's record order, and a bad
  index is refused when the bank is read.** A bank names a wave archive by its
  position in the sound archive's wave-archive records. The converter and
  `caesar-play` found it by counting along a table sorted by file id, which gives
  the same answer only while the two orders agree; both now look the record up
  by position. Over the 93-archive corpus the two always agreed (41,091 sample
  references in 85 archives, 12 of them reaching banks that live in a group), and
  a file-id reading would have found none of them, so extraction output is
  byte-identical. A bank whose sample points past the wave-archive records now
  stops at parse with an `ERROR IN` report naming the offset, instead of at the
  sample lookup; no corpus archive has one. `caesar-play` refuses such a bank
  too, where it used to silence the zone. A record that repeats an earlier
  record's file id resolves to the archive stored under that id (no corpus
  archive has one). The summary line `caesar-play
  --zones` prints about wave archives no longer says whether two orders match
  (nothing depends on that any more) and instead lists records that repeat an
  earlier record's file id.

- **The MIDI exporter converts from the same sequencing VM the player runs.**
  `Cseq::Export` used to walk the command data itself, one track at a time
  from its start to its end, with its own copy of the sequencing rules. It now
  runs the shared VM, which steps all sixteen tracks tick by tick the way the
  console does. Two things change in the output. A track that a
  higher-numbered track opens again while it is still running now ends its
  earlier part at that moment, as the console does (batteries v4 and v5); the
  converter used to let the earlier part play on beside the new one and print
  the notice "OpenTrack restarts that overlap an earlier part of the same
  track", which no longer exists. And tracks that share variables now see each
  other's writes in tick order, not a whole track at a time. Over the
  93-archive corpus 63 `.mid` files in 18 archives change (31 for the first
  reason, 32 for the second) and every other output file is byte-identical.
  Checked against the player's own schedule, 15 more sequences match (30,629
  to 30,644) and none stops matching; three sound effects in one archive
  (MEET4_FSH `SE_ENV_09A`, `SE_ENV_09C`, `SE_ENV_14D`) are further from the
  player than before, until the converter also makes a track wait for a
  zero-length note. With `-w`, a sequence's warnings come out grouped by
  track, which is a different order than before only where a higher track
  opens a lower one. Converting the corpus takes about a quarter longer (the
  VM runs twice per sequence). Changes `.mid` output for those 63 files, and
  the notice counts printed for 13 archives.

- **The MIDI exporter no longer converts tracks a sound does not allocate.**
  Each sound's archive entry carries a mask of the tracks the console creates
  for it, and the engine ignores a track-open command aimed at any other; the
  converter used to convert those tracks anyway. Over the 93-archive corpus 92
  `.mid` files lose whole tracks the console never plays (144 tracks, 468
  notes; 37 files in Luigi's Mansion and 30 in Majora's Mask 3D); every other
  track in them, and every other output file, is byte-identical. The affected
  archives print a new notice, "OpenTrack to unallocated tracks (not converted;
  the console does not play them)". Changes `.mid` output for those 92 files
  only.

- **Console capture harness: the plaza path copes with both of the plaza's
  views and with a launch that shows no warning.** The plaza opens either in
  its walkable view or in the quick plaza, and only sometimes behind a
  "Careful!" modal. The path pressed A once for the modal unconditionally
  (which opens a game when there is no modal) and then Y, which switches icons
  only in the quick plaza. The modal is now part of the look-first clearing
  step, and a new step checks which view the plaza is in and touches the view
  toggle only from the walkable one. Measured from the console on 2026-11-26.
  Tooling only; no output changes.

- **Console capture harness: the plaza's announcement cards are cleared by
  looking, not by counting.** Entering StreetPass Mii Plaza shows a title card
  and then a varying number of announcement cards, one A press each; the
  harness pressed A a fixed number of times, and one press too many opens the
  player's own Mii menu and sends the rest of the navigation into another
  game. A navigation step can now be closed-loop (`NavStep.repeat_until_max`):
  it checks the screen first and repeats its taps only until the expected
  screen is there. The card step uses it with a predicate measured from the
  console on 2026-11-26 (a small region of the top screen that is white only
  in the walkable plaza). The harness's default verifier now checks a step's
  region colour when the step carries one. Limit: the predicate describes a
  first visit of the session; a relaunch that opens straight into the quick
  plaza is not recognised and the step fails at its bound. Tooling only; no
  output changes.

- **Regression gate: a player-only edit no longer trips the converter and
  round-trip nets.** Each net refuses to run against a binary older than its
  sources, but all five watched the whole of `src/`, so editing `src/play`
  made the `caesar.exe` and `caesar-roundtrip.exe` nets refuse binaries that
  were current, and the way past was `-AllowStaleExe`, which switches the
  guard off for real staleness too. Each guard now watches the shared sources
  plus its own front end and ignores the other two. No output changes.

- **`Cbnk` now parses into a retained model, then builds the SF2 from it in a
  separate step** (stage-1 commit 2 — the split the other five classes already
  had). The former one-pass `Convert` is split into `Parse` (the CBNK/INFO walk:
  the CWAV reference table, every instrument and note body, and all of the
  parse-phase `Analyse`/`Warning`/`Assert` output) and `Export` (the live-`Cwav`
  sample resolution, the `<id>.wav` echoes, the release-127 warning, and the SF2
  write); Csar and Cgrp call them back to back per bank, so the output stream is
  unchanged. The model is promoted off `Convert`'s function locals onto the
  object and the last two raw-pointer model fields (`CbnkInst::Offset`,
  `CbnkNote::Offset`) become span-relative `uint32_t` body offsets; the model now
  also retains the discarded `cbnkVersion`, the instrument-type discriminator,
  the note `id` gating the layered-note quartet, the raw CWAV index, and the raw
  instrument/note offset-table words — the lossless retention the BCBNK
  round-trip serializer will consume. (`output-identical` — 82-archive /
  257,125-file corpus A/B byte-identical with identical stdout/stderr, exit 0;
  18-surface diagnostics goldens byte-identical.)
- **`Cwav` now parses into a retained model, then writes the `.wav` from that
  model in a separate step** (stage-0 model/exporter split, commit 1 of 5). The
  former one-pass `Convert` is split into `Parse` (INFO walk + PCM decode into
  the object; no file output) and `ExportWav` (RIFF/`smpl` writer, reading only
  model fields); the wave archive calls them back to back. The object now retains
  the codec, per-channel DSP context/coefficients as span-relative offsets, the
  raw DATA-section span (offset+length, no copy), and the previously discarded
  header words — groundwork for the round-trip serializer. (`output-identical` —
  82-archive / 257,125-file corpus A/B byte-identical with identical
  stdout/stderr, exit 0; 17-surface diagnostics goldens byte-identical.)
- **`Cwar` and `Cbnk` likewise parse into a retained model, then export from
  it** (stage-0 model/exporter split, commits 2–3 of 5). `Cwar::Extract` splits
  into `Parse` (the cwav offset+length table, the FILE span, and `cwarVersion`)
  and `Export` (dump each `.bcwav`, then construct + `Parse`/`ExportWav` the
  child `Cwav`); `Cbnk`'s `CbnkCwav` shrinks to the raw sample reference, with
  live-`Cwav` resolution (decoded PCM, sample rate, loop points, the per-sample
  `<id>.wav` echo) moved out of the parse walk and into the SF2-emit phase, and
  the note words it previously logged-then-dropped now retained on the model.
  (`output-identical` — 82-archive / 257,125-file corpus A/B byte-identical with
  identical stdout/stderr, exit 0; 17-surface diagnostics goldens byte-identical.)
- **Embedded wave archives and waves are parsed from the parent's buffer
  instead of re-reading the file they were just written to** (stage-0 per-file
  split, first tranche: `Cwar`, then `Cwav`). `Csar`/`Cgrp` still write each
  extracted `.bcwar`, and `Cwar` still writes each `.bcwav` (and `Cwav` its
  `.wav`) — the user output is unchanged — but the child parser now receives the
  exact bytes as a pointer + length into the parent's already-loaded buffer
  rather than opening, seeking, and re-reading the file. The direct-`Csar` wave
  archive and every wave borrow the parent span (their parent provably outlives
  them); a group-resident wave archive, stored in the archive-lifetime shared
  map but built from the stack-local `Cgrp` buffer, takes an owned copy. The old
  file-path constructors are removed. (`output-identical` — 82-archive /
  257,125-file corpus A/B byte-identical with identical stdout/stderr, exit 0;
  17-surface diagnostics goldens byte-identical; extraction is modestly faster
  from dropping the per-child re-read.)
- **Embedded banks, sequences and group files are likewise parsed from the
  parent's buffer — the disk round-trip for embedded children is now fully
  gone** (stage-0 per-file split, second tranche: `Cbnk`, `Cseq`, `Cgrp`). With
  `Cwar`/`Cwav` already migrated, every embedded child now receives its bytes as
  a pointer + length into the parent's already-loaded buffer instead of
  re-opening the file it was just written to; only the root `Csar` still reads
  from disk, because it opens the actual CLI input rather than a child it wrote.
  `Csar`/`Cgrp` still write each extracted `.bcbnk`/`.bcseq`/`.bcgrp` as user
  output. All five new sites borrow the parent span (each parent provably
  outlives its child — a `Cbnk`/`Cseq` never enters the archive-lifetime shared
  map, and a group borrows a window into `Csar`'s buffer that outlives it), so
  the only owned copy in the whole split stays the group-resident `Cwar`. The
  old file-path constructors are removed. (`output-identical` — 82-archive /
  257,125-file corpus A/B byte-identical with identical stdout/stderr, exit 0
  each commit; 17-surface diagnostics goldens byte-identical.)
- **The global mutable parser state is now a `ParseContext` passed by
  reference** (stage-0 library-core fold). The six process-globals behind the
  old `Common::` facade (`ShowWarnings`, `FileNames`, `Offsets`, `Buffers`,
  `Log`, `Notices`) and the parse helpers that operate on them (`Assert`,
  `Error`, `Warning`, `FlushNotices`, `Push`/`Pop`/`Reset`, `RequireOpen`,
  `CheckBounds`, `Analyse`, `Dump`, `ReadFixLen`/`ReadVarLen`) now live on a
  `ParseContext` object created in `main` and threaded through every reader
  (`Csar` → `Cgrp` → `Cbnk`/`Cwar`/`Cwav`/`Cseq`), mirroring the existing
  `Options` injection; the `Common` struct and the free read functions are
  gone (`TypedName`, being context-free, stays a free function). The context's
  lifetime still spans the whole run, so cross-input behaviour is unchanged;
  this is the internal-architecture prerequisite for reentrancy and later
  per-input scoping. (`output-identical` — 82-archive / 257,125-file corpus
  A/B byte-identical with identical stdout/stderr, exit 0; 17-surface
  diagnostics goldens byte-identical.)
- **`Rnd` argument bounds now survive parse; the midpoint stand-in is computed
  at emit** (`Cseq.cpp`/`Cseq.hpp`). `ReadArgs` used to collapse a random
  range's two raw `s16` bounds to their `(lo + hi) / 2` midpoint at parse time,
  welding an exporter policy into the parsed command model. The model now
  retains the raw pair as read (`CseqCmd::Arg1Rnd`/`Arg2Rnd`, kept UNSORTED —
  the hardware stores them unsorted and both orders occur), and the emit walk
  (`resolveArg`) computes the identical midpoint at the same point every
  consumer already saw it. Groundwork for the stage-1 lossless round-trip
  serializer. (`output-identical` — 82-archive / 257,125-file corpus A/B
  byte-identical with identical stdout/stderr, exit 0.)
- **`Cseq` now parses into a retained command model, then emits the `.mid` from
  that model in a separate step** (stage-0 model/exporter split, commit 4 of 5 —
  the last per-class split before `Csar`/`Cgrp`). The former one-pass `Convert`
  splits into `Parse` (CSEQ/LABL/DATA headers → the command map; no file output,
  every `Assert`/`Error` fires here) and `Export` (the convert-time VM +
  control-flow interpreter + MIDI writer, reading only model state); `Csar`/`Cgrp`
  call them back to back per sequence, so the per-file phase boundary — and the
  `-w` warning ordering — is unchanged. The emit walk **no longer reads the
  source buffer at all**: each command now carries its own DATA-relative source
  offset, and `DataOffset`/`Version` (the `cseqVersion` word) are retained on the
  object, so the walk locates every command and every diagnostic from a stored
  offset (`DataOffset + 8 + offset`) rather than a raw pointer into the live
  bytes. Groundwork for the stage-1 lossless round-trip serializer.
  (`output-identical` — 82-archive / 257,125-file corpus A/B byte-identical with
  identical stdout/stderr, exit 0; diagnostics goldens byte-identical, including
  the `-w` surfaces corpus-wide.)
- **`Csar` and `Cgrp` now parse the whole archive into a persistent record tree,
  then export from it — the model/exporter split is complete across all six
  classes** (stage-0 model/exporter split, commit 5 of 5). Each container's
  former one-pass `Extract` splits into `Parse` (headers/STRG/INFO/FILE →
  retained `Strgs`/`Files`/`Cwar`/`Cbnk`/`Cseq`/`Cgrp` record vectors, the
  discarded header words, and the never-parsed player/set/INFX regions as opaque
  spans) and `Export` (the child-dump/recurse walk: directory creation, blob
  writes, child echoes, conversions, and skip/external warnings, ending in the
  `.log` dump). `Csar::Extract` stays the public entry `main` calls, now a thin
  Parse-then-Export driver. Every record offset is span-relative (no new
  raw-pointer state), the internal/external discriminator on file records is
  explicit, and the previously logged-then-dropped INFO words are retained as
  typed fields. (`output-identical` — 82-archive / 257,125-file corpus A/B
  byte-identical with identical stdout/stderr, exit 0; 18-surface diagnostics
  goldens byte-identical, including the multi-input and `-w` surfaces.)
- **A `caesar_core` static library is split out from the CLI** (stage-0 library
  split — the final step; **stage 0 is now complete**). The six BCSAR format
  classes, their shared `Common`/`ParseContext`, and the header-only `Options`
  now build as a `caesar_core` static library (which links the vendored
  `sf2cute` + `libsmfc`); the `caesar` executable is just `src/caesar.cpp`
  linking it. This is the library the suite's player/tracker/editor will link
  directly — the CLI is merely its first consumer. (`output-identical` — a
  build-only restructure with no code changes; every first-party translation
  unit's compile flags verified byte-identical before/after via a
  `compile_commands.json` diff, 82-archive / 257,125-file corpus A/B
  byte-identical with identical stdout/stderr, exit 0, 18-surface diagnostics
  goldens byte-identical.)

### Fixed

- **Two sequences whose names differ only in the case of their A-Z letters no
  longer write one `.mid` on Windows and macOS (#81).** An archive holding
  sequences named, say, `Bgm` and `bgm` wrote both to one file there, the second replacing the first, while Linux
  kept both; the second is now named apart on every system, as banks and wave
  archives already were. Output impact: output-identical over the 93-archive
  corpus (no archive in it has such a pair).

- **A converted `.mid` no longer contains the code after a loop that repeats
  forever (#76).** A counted loop start (`0xD4`) whose count is 0 never ends on
  the console: its loop end (`0xFC`) is the track's whole-song loop point, and
  nothing after it on that track plays. caesar wrote the loop markers and
  walked on, so the `.mid` held whatever followed the `0xFC` -- most often the
  next sound's commands in a bank several sounds share, which could also open
  tracks of its own and cut the sound's real ones short. The track now ends at
  that `0xFC` as it does at a jump back, with the loop span marked (`loopStart`
  at the `0xD4`, `loopEnd` at the `0xFC`); a loop whose count is not 0 is
  unchanged (written once with its markers, the code after it converted). Three
  cases are told apart at the `0xFC`:
  - A conditional jump out of the loop that the walk did not take is the
    loop's exit. It is taken once, as at a jump back, so the code after such a
    loop is still written, under the same "re-roll loop exits taken once"
    notice.
  - A conditional jump that stays inside the loop, or goes to another variant
    of its body that ends in a loop end of its own, is not an exit: one pass is
    written.
  - A loop whose body only waits (how a track sits out the rest of a song) ends
    the track with no loop span. Players that read these markers disagree on a
    second pair beside the song's real one: one loops from the earliest start
    to the latest end, one takes the last pair, one refuses the loop.

  Output impact: changes `.mid` for sequences with a count-0 loop, and the
  run's notices where the code past the loop was what raised them;
  `caesar-play --no-counted-repeats` ends a track at a count-0 loop too. Over
  the 93-archive corpus 1,865 `.mid` change. 1,434 only gain the
  loopStart/loopEnd markers, whole songs among them (the 8-bit music of Tri
  Force Heroes loops this way and had no loop points). 393 also lose the code
  past the loop; 81 of those end a sounding note at the loop end and 4 lose a
  track only that code opened. The other 38: in 34 the code past the loop
  had also disturbed a track before its loop end, which now runs to it, and 4
  have their loop start marked at the `0xD4` where a jump back after the loop
  used to mark the start of the sound. Notice counts drop in 58 archives, by the
  notices that code raised (8,200 "conditional loops broken (revisit budget
  exhausted)" become 0, 4,104 "MIDI loop repeat counts clamped" become 23).
  No `.sf2`, `.wav` or other output changes.

- **A group's files no longer take a name from another kind of record, and two
  group sequences of one symbol no longer write one `.mid` (#72).** A group's
  wave archive could be handed the symbol of a bank record with the same file id
  and write its `.bcwar` over a wave archive the archive itself named that; a
  group now reuses a symbol only from a record of the same kind, else the
  numeric fallback. Group sequences now claim their output names the way the
  archive's own sequences do, so two of one symbol (or one landing on a name
  already used) are suffixed apart instead of the second overwriting the first,
  and a symbol that itself spells a suffixed name can no longer take another
  sequence's file. Output impact: output-identical over the 93-archive corpus;
  only a crafted or future archive changes.

- **A drum kit whose keys start above 0 converts (#73).** A kit's key table
  holds its first and last key, a byte each; the converter read the two as one
  big-endian count, which is right only when the first key is 0 (every kit in the
  corpus). A kit starting at key 36 was refused as a damaged bank; it now
  converts with one zone a key over its own range, and round-trips. Output
  impact: output-identical over the corpus; only a kit whose first key is not 0
  changes.

- **A group's unnamed files no longer overwrite an output the archive named
  (#71).** Two gaps the symbol-collision pass (#37) left. A group-resident wave
  archive or bank the INFO section does not enumerate is named by the numeric
  fallback `WARC_<id>` / `BANK_<id>`, which never took part in that pass: a
  direct wave archive whose symbol is literally `WARC_40`, beside a group
  holding an unnamed wave archive of file id 40, both wrote
  `WARC_40/WARC_40.bcwar` and the group's later write destroyed the archive's.
  The fallback is now checked against the names the pass settled on for that
  kind (case-folded, as the pass compares) and suffixed apart (`WARC_40_2`,
  ...) when it lands on one; a fallback nothing shares keeps its name, two groups
  holding one such file agree on it, and a fallback handed out is taken for the
  rest of the run. And an external group record -- one whose file is not in the
  archive -- no longer claims a name in the pass: nothing is written for it, so
  it could only push a needless `_<file id>` suffix onto an internal group
  sharing its symbol (wave archives and banks still claim whatever their file
  is: one that lives in a group has no file of its own yet is written under the
  name its record got). Output impact:
  output-identical over the 93-archive corpus (no archive holds either case),
  so only a crafted or future archive changes.

- **File names outside ASCII work on Windows (#43).** A path with characters
  outside the machine's legacy code page (a Japanese folder or file name on a
  Western install) reached caesar as question marks, so the input could not be
  opened, and an archive symbol written in such text became garbled folder
  names. `caesar`, `caesar-play` and `caesar-roundtrip` now carry an application
  manifest that makes the process's code page UTF-8 (Windows 10 version 1903 or
  later; older Windows behaves as before), so the paths on the command line and
  the names written to disk are the same text. A symbol that is UTF-8 text names
  the folder it spells, and bytes in a symbol that are not text become
  underscores on every platform, so an archive extracts to the same names
  everywhere. Output impact: output-identical over the 93-archive corpus (313,739
  files, stdout and stderr identical; all 98,037 symbol strings in its 89
  archives with a symbol table are plain ASCII); only an input path or a symbol
  outside ASCII changes. Evidence in `docs/HISTORY.md`.

- **Output paths of 260 characters or more are written, and an output file the
  file system refuses fails the run (#43).** A path past the limit was dropped
  without a word and the run exited 0 (MiiPlaza's `MeetSound.bcsar` under a
  218-character folder lost 236 files). The manifest above also declares the
  executables long-path aware, so a deep output folder is written in full where
  Windows allows long paths (the `LongPathsEnabled` setting; where it is off, the
  file system still refuses a long path). And every output file is now written
  through one checked path: the `.log`, every `.bcwar`, `.bcwav`, `.bcbnk`,
  `.bcseq`, `.bcgrp` dump and the `.sf2` fail the input with the file's name
  and a nonzero exit when it cannot be created or the write does not complete,
  as the `.wav`, `.mid` and `.bcwsd` already did (the `.sf2` used to stop with a
  bare stream error naming no file). Output impact: output-identical over the
  93-archive corpus (313,739 files, stdout and stderr identical); a run that
  used to succeed while dropping a file now exits 1 naming it.

- **A converted `.mid` ends the notes a track did not wait for at a tie edge
  and where mono turns on (#80).** On the console either edge of the tie
  command (`0xC8`, even one that leaves the tie as it was) and mono on (`0xB2`
  with a nonzero value) release every channel the track owns, so a note written
  without note-wait that is still sounding there ends there, and a held tie
  closes there. caesar wrote such a note at its full length; it now ends it at
  that tick, the same release a Fin and the mute modes 2 and 3 already do (a
  held tie already closed at a tie edge, and now does at mono on). Mono off
  releases nothing. A note the damper pedal keeps held past its length is still
  not ended (approximated). Output impact: output-identical over the 93-archive
  corpus: no sequence in it has a note it did not wait for still sounding at
  either command, so this entry changes no `.mid` there (the corpus A/B shows
  only the entry below's 39 `.mid`, with the same hashes); no other file,
  stdout or stderr changes either.
  Synthetic fixtures cover it. `caesar-play` is unaffected (it released at both
  commands already).

- **A converted `.mid` follows a sequence's track mute, velocity range and
  envelope reset (#3).** Track mute (`0xDD`) is a mode, as on the console: 0
  unmutes; 1 mutes, so the notes after it are not written while the notes
  already sounding keep their length; 2 mutes and ends the notes the track
  wrote without waiting for, and a held tie, at that tick (a waited note that
  the damper pedal keeps held past its length is not ended: approximated); 3
  does the same and, when a note has started since the track's channels were
  last released, sends All Sound Off (CC120) on the track's channel, which also
  cuts the release tails of notes it let go earlier (the console's stop reaches
  only the channels still on the track's list, so a mode 3 after a mode 2, a
  tie edge, mono on or a re-open writes none; All Sound Off cuts every voice of
  the channel, so an older released tail still ringing beside a new note is cut
  too, which MIDI cannot avoid); 4 and above do nothing. A muted track keeps
  its timing. Velocity range (`0xB3`) scales each later note-on velocity of the
  track by range/127, and does not split a tie's segment when it changes under
  a tie; a velocity of 1 to 127 that it scales to 0 is not written (a note-on
  of velocity 0 is a note-off in MIDI, and raising it to 1 would sound a note
  the console keeps silent) and is reported. Envelope reset (`0xFB`) sends the
  attack, decay and release controllers (CC73, CC75, CC72) of a track back to
  64, the neutral value of the `(arg / 2) + 64` mapping their commands use, for
  each one the track had moved. These three commands no longer raise a notice
  of their own, since they no longer drop anything; the main-send (`0xDB`) and
  fx-send-C (`0xDE`) notices stay and now say why nothing is written (MIDI has
  no dry-send controller, and the engine ignores fx send C). A note a track has
  not waited for was already released where the track reaches its Fin. The
  length-0-note notices are no longer raised for a note that is not written
  (a muted track's, or one whose velocity is out of range, 0 as written, or
  scaled to 0); no archive of the corpus has its notices changed by that.
  Output impact:
  changes `.mid` only, 39 of the 45,019 `.mid` in the 93-archive corpus (in
  JokerSound, mgSht and mgZmb: each gains CC72, CC73 or CC75 events at an
  envelope reset, 103 events in all; a parse of every changed file shows no
  note, other event or end-of-track time differing). The mute modes 1 to 3 and
  `0xB3` do not occur in the corpus (the 256 `0xDD` in the two GardenSound
  archives are all mode 0 on an unmuted track), so synthetic fixtures are what
  cover them. stderr: the "mute", "velocity range" and "envelope reset"
  categories disappear and the main-send one is reworded, in 6 archives;
  stdout and every other file are unchanged. `caesar-play` is unaffected.
  Evidence in `docs/HISTORY.md`.

- **A drum kit is reachable from any channel of a converted `.mid` (#65).** A
  kit (a bank instrument of type `0x6002`) was written to SoundFont bank 128
  only, but a sequence's program change selects it like any instrument, through
  bank `index / 128` and program `index % 128`, so a kit played from any
  channel but 9 asked for a preset that did not exist and FluidSynth
  substituted instrument 0 (caesar writes control 0 only, seven bits, so its
  bank select cannot reach 128; only a channel the player treats as the drum
  channel looks there). A kit at index 128 or above on channel 9 is still
  looked up at bank 128 by such a player, which is another kit's address. The `.sf2` now carries each kit twice: at that melodic-space address
  (same name, same instrument) and, as before, at the percussion bank for a
  drum channel; FluidSynth 2.1 plays the kit from channel 3 and from channel 9
  in every bank-select mode. Output impact: changes `.sf2` only, 228 of the
  10,577 `.sf2` in the 93-archive corpus (exactly the ones that hold a kit; 287
  presets added, nothing else in those files differs); no `.mid`, other file,
  stdout or stderr changes. Of the 5,014 program changes that select a kit from
  a channel other than 9, none found a preset before and all do now; the 26 on
  channel 9 still do. `caesar-play` is unaffected. Evidence in
  `docs/HISTORY.md`.

- **Wave-archive, bank and group outputs no longer overwrite each other when
  their symbols agree, and a symbol can no longer pick where the dump lands
  (#37).** Two wave archives, banks or groups of one symbol (or two that differ
  only in ASCII case, which Windows folds into one) used to write into one folder or
  one `.bcgrp` file, so the later ones destroyed the earlier ones' `.bcwar`,
  `.wav`, `.bcbnk`, `.sf2` and `.bcgrp`. The first of them keeps its name and a
  later one is written as `<name>_<file id>` (in a group, too: its files take
  the name the archive's INFO record got). A symbol of `..` made the folder
  above the archive's own the destination, and an empty symbol made a bank's
  files land loose in the archive's folder; a symbol that is a Windows device
  name (CON, NUL, COM1, with or without an extension) or ends in a dot or a
  space was not written where it was expected, or at all (the run stopped on a
  stream error). A trailing dot or space now becomes an underscore (`..` is
  `__`), a device name gets a leading underscore, and an empty symbol names the
  record by its file id like an archive with no symbol table does; wave sounds'
  `.wav` names and sequences follow the same rules. Output impact:
  output-identical over the 93-archive corpus (no archive holds a collision or
  an unsafe symbol; the census is in `docs/HISTORY.md`), so only a crafted or
  future archive changes.
- **A `0xB6` bank select picks one of the sound's own bank slots, not a bank of
  the archive (#4).** The argument is a slot of the bank list in the sound's
  INFO record, 0 being its primary bank (`docs/NW4C-disasm-handoff.md`,
  Session 6); `caesar-play` read it as an index into the archive's bank table,
  so `0xB6 0` left the sound's own bank and a higher argument reached an
  unrelated one. A slot past the sound's count, or an empty one, now drops the
  note as the engine does (traces say `dropped:bank-slot-empty`); a negative
  variable argument wraps to slot 255 and drops too (the engine stores
  `arg & 0xFF`). Output impact: `caesar-play` renders and traces change for the
  2,159 sequences in 35 archives whose `0xB6` resolves differently (the
  `bank-blackboard` render golden is re-pinned); `.mid` output changes in 269
  files in 11 archives, where the notes after a zero-length note now start when
  the right bank's wave ends; stderr notice counts change in 14 archives; no
  `.sf2`, other file or stdout changes. A `.mid` still cannot switch banks, so
  the `0xB6` notice stays (#66). Evidence in `docs/HISTORY.md`.
- **IMA-ADPCM waves (codec 3) are decoded.** They were not: a wave of that
  codec came out as a `.wav` with a header and no samples (and an empty SF2
  sample), with a notice that said it had been left silent. The decoder is the
  standard IMA step table, low nibble first, started from the predictor and
  step index the wave's channel record carries; all 33 standalone IMA waves in
  the corpus decode sample for sample the same as vgmstream's. The notice is
  gone. No IMA wave in the corpus sits inside a `.bcsar` (the 53 there are
  standalone `.bcwav` files; LZ-compressed containers were not scanned), so
  converting the 93-archive corpus is output-identical (274,598 files, none
  changed); every fixture is mono, so the stereo layout (each channel its own
  run, as in DSP-ADPCM) is unverified; for an archive
  that holds one, the `.wav` and the SF2
  sample data change from empty to the audio, `caesar-play` renders it
  instead of dropping the voice, and the notice line disappears.

- **A note still sounding when its track ends is cut there.** When a track
  reaches its end the console releases whatever that track is still sounding.
  The converter gave a note written without note-wait its full written length
  anyway, so the `.mid` went on playing a track the console had silenced (the
  console capture that settled it: a 100-tick note released 60 ticks in, when
  its track ended). Such notes now end at the tick their track ends. 376
  `.mid` files in 59 archives change, by 772 note ends moving earlier (a
  median of 20 ticks, up to 9,984) and nothing else: every note still starts
  where it did, and no other event moves. Changes `.mid` only.

- `caesar-play`: **a note takes its init pan when it starts.** The player
  applied a track's init pan (`0xDC`) live, so changing it moved notes that
  were already sounding. On the console it does not (measured: a note stayed
  hard left for the whole second after an init-pan change, while a plain pan
  change moved it at once). Changes the render of sequences that change init
  pan under a sounding note; none of the 8 render goldens.

- `caesar-play`: **the portamento time byte is used whole.** The player
  clamped it to 127. The console glides 2.48 times slower at 200 than at 127,
  which is the same law carried on, so the clamp is gone. Changes the render of
  sequences with a portamento time above 127; none of the 8 render goldens.

- **A track that runs off the end of its data no longer ends the
  conversion.** The converter stopped at the first track that ran past the end
  of the sequence data without a Fin, and every track it had not reached yet
  was left out of the `.mid` without a notice. It now ends that one track
  there, as `caesar-play` does, and carries on with the rest. No sequence in
  the 93-archive corpus does this, so it is output-identical there (all output
  files and both console streams, with and without `-w`); for a sequence that
  does, the `.mid` gains the tracks that were dropped.

- **A sequence whose label section lies about its size is rejected.** Two
  holes, both in what `caesar-roundtrip` writes back. A sequence's DATA and
  LABL sections each declare a length that was never compared with the file,
  and the output is padded out to the LABL length: a 160-byte sequence that
  declared 4 GiB produced a 4 GiB file. And label entries that all point at one
  name were written out once per entry, so a 92 KB crafted file grew to 240 MB.
  Both now stop with `archive damaged`, in the converter as well, which used
  to accept them. Output-identical for every well-formed archive (all output
  files and both console streams, with and without `-w`; 33,790 parts still
  round-trip byte-identically, among them all 22,420 sequences).

- **A `-w` warning about a sequence stored inside a group names the
  sequence.** The warning's `WARNING IN` line named whatever file had been
  opened last, which for a sequence in a group is the group's last wave
  archive. No archive in the 93-archive corpus stores a sequence that way, so
  this is output-identical there; for an archive that does, it changes the
  `-w` text on stderr only.

- **The MIDI writer frees its track structures.** Every converted sequence
  left a few dozen bytes behind until the program exited (the track records and
  the list that holds them). Harmless for the converter, which exits, but it
  would grow in anything that keeps the library loaded. Output-identical (all
  output files and both console streams, with and without `-w`).

- **A track that has ended cannot be opened again.** Once a track reaches its
  end the console gives it back, and every later OpenTrack to that track does
  nothing for the rest of the play, the next loop pass included. The
  converter and `caesar-play` both started such a track again and so produced
  notes the console never plays. Measured on the console with two capture
  batteries and read in the engine. 37 `.mid` files in 13 archives lose those
  notes (Majora's Mask 3D 15, Luigi's Mansion 4, a Mii Plaza game 4, others 1
  to 3), and a new notice, "OpenTrack to tracks that had already ended",
  counts the opens that are no longer converted (55 across the corpus).
  Changes `.mid` and the notices on stderr; in `caesar-play`, changes the
  render of sequences that do this (none of the 8 render goldens).

- **A track that is opened again keeps its settings.** The converter and
  `caesar-play` both rebuilt a track from its defaults every time an OpenTrack
  restarted it. The console does not: a re-open releases the notes the track
  is sounding and moves it to the new position, and everything else it holds
  stays (volume, pan, tie mode, note-wait, its variables). Measured on the
  console for volume and pan, and read in the engine, whose open routine
  resets only the wait, the note-finish wait and the call stack. 7 `.mid`
  files in 3 archives change (a tie that was on before the re-open now holds
  or joins the notes after it, as the engine's does), and the notice "tracks
  opened more than once" is gone, since it described a reset that does not
  happen. Changes `.mid` and the notices on stderr; in `caesar-play`, changes
  the render of sequences that re-open a track (none of the 8 render goldens).

- **Three positions the parser trusted without checking are now checked.** An
  archive's first string, its FILE block and a bank's INFO chunk each carry
  an offset that was kept but never read through, and `caesar-roundtrip`
  later wrote at it: with a wild value there it wrote outside its buffer,
  while the converter accepted the archive. Such an archive now stops with
  `archive damaged` in all three programs. Output-identical for every
  well-formed archive (all output files and both console streams, with and
  without `-w`; 33,790 parts still round-trip byte-identically).

- **A DSP-ADPCM wave cut one byte short is rejected.** The decoder read every
  other sample's byte without checking it was there; a wave missing its last
  byte was decoded from whatever followed it in memory and converted
  "successfully" with one garbage sample. It now stops with `archive damaged`.
  Output-identical for every well-formed archive (all output files and both
  console streams, with and without `-w`).

- **`caesar-roundtrip` no longer crashes on an archive whose embedded file
  declares more bytes than exist.** It copied the declared length before
  checking it. Such a unit is now reported on a `DAMAGED` line and skipped, in
  every mode. The smoke check also runs `caesar-roundtrip` and `caesar-play`
  on each of its synthetic archives and fails a run that crashes, on all three
  platforms in CI. No effect on converter output; round-trip results for
  well-formed archives are unchanged (33,790 parts still re-serialise
  byte-identically).

- **A damaged embedded file can no longer read its neighbour's bytes.** A
  file inside an archive (a wave archive, a wave, a bank, a sequence) whose
  own offsets pointed past its end, but still inside the archive, was read
  from wherever they pointed: a synthetic archive built that way converted
  "successfully" into a wave made of the next file's samples. Every read is
  now held to the buffer of the file doing the reading, and such an archive
  stops with `archive damaged`. Output-identical for every well-formed
  archive: all output files and both console streams, with and without `-w`,
  over the 93-archive corpus.

- **A wave archive pushed out of its slot by another with the same file id is
  freed.** The converter and the player both kept wave archives in a table
  keyed by file id and, when a second one arrived with an id already in use,
  dropped the first without releasing it or its decoded audio. No known
  archive does this; a synthetic one now does, in the smoke check, which also
  gains its first archive with a group in it (three fixtures, run on every
  platform in CI). Output-identical: every output file and both console
  streams, with and without `-w`.

- **`-w` warnings name the right file and the right position.** A per-item
  warning took its file name and its position from whichever file the
  converter had opened last, not from the file the warning was about. Over the
  93-archive corpus that put 50,415 warnings in 80 archives under the wrong
  name, 50,321 of them at a meaningless position such as
  `0xFFFFFFFFFFFF4A48`. Each now names the file its position lies in and the
  offset inside that file. Output-identical without `-w` (every output file
  and both console streams); with `-w`, only the `WARNING IN` and
  `AT POSITION` lines of those warnings change.

- **The MIDI exporter starts each track where the sequence opens it, and
  converts every open.** A track-open command starts its track at the tick the
  command runs, and opening a running track again restarts it from the new
  place. The exporter used to start every opened track at tick 0, convert only
  the last place a track was opened at, and ignore an open aimed at a
  lower-numbered track. Each open is now converted as its own part, from its
  own tick until the track ends or is opened again; a note still sounding
  there is shortened to that tick, as the console releases it. Over the
  93-archive corpus 390 `.mid` files in 40 archives change and no other output
  file does. Checked against the player's own schedule, sequences with a track
  starting at the wrong tick fall from 233 to 2 and sequences missing a track
  from 21 to 13 (the rest wait on zero-length notes being timed), and none
  that matched stops matching. (Two notices this change first shipped with are
  gone again. One said where a `.mid` could not follow the console, "OpenTrack
  restarts that overlap an earlier part of the same track": the converter now
  follows it there, see the entry on the sequencing VM above. The other was
  about a track's state being reset at each open: the console keeps it, see
  the entry under Fixed.) Changes `.mid` output for those 390 files only.

- `caesar-play`: the tick clock follows the console's rule. It carries the
  time to the next tick and re-reads the tempo after every tick, so a tempo
  change takes effect inside the audio frame it lands in, and the first tick
  runs in the first frame. Measured through the DSP tap: the old clock put 40
  of 48 battery note starts on the console's frame, this one 45, and the
  one-tick notes the console drops now come in its pattern. Against the
  console recording of the plaza's main theme the envelope-fit residual drops
  from 1.68 dB to 1.15 dB. Changes every `caesar-play` render (each starts
  9.8 ms earlier at 120 bpm, and notes after a tempo change can move by a
  frame); converter output is identical.

- `caesar-play`: the volume envelope now runs on the console's clock. The
  engine steps it 5 nominal milliseconds per 4.889 ms audio frame, starts an
  attack at −90.4 dB and reads gains off a 0.1 dB table; the player stepped it
  4.889 ms, started at −200 dB and used no table. Measured through the DSP tap:
  four attack curves and five decay and release rates now match the console
  frame for frame. Changes `caesar-play` renders wherever an envelope is not
  instant (attacks rise sooner, every envelope phase is 2.27% shorter); seven
  of the eight pinned renders were re-pinned. Converter output is identical.

- `tools/dsp-tap`: the plugin now leaves when its title exits. It had declared
  that it manages loader events itself, so the loader never told it the title
  was going and then unmapped it under a running thread (two console crashes on
  a reboot with Mii Plaza open). It now receives the exit event, answers the
  loader through its address arbiter and exits its thread; a capture in
  progress is abandoned in bounded time (`capture stop reason=title`, the lost
  tail counted in `drop_bytes`). Verified on the console for a normal close
  and a close during a capture. A reboot from the Luma overlay with the title
  open and a plugin loaded still hangs the console after the plugin has left
  (with the plugin loader off the same reboot takes 16 s), so close the title
  first. New log lines: `loader connect`, `loader arbiter=…`, `probe abort`,
  `exit reason=title`. No effect on converter or player output.

- A sequence whose track-open command points off a command boundary (malformed
  input only) no longer loses every later track without a word: that one track
  is skipped, a notice says so, and the rest convert. A test archive with one
  such offset went from a 1,181-byte MIDI holding one track to 31,151 bytes
  (31,649 undamaged). Output-identical for well-formed archives.

- **`caesar-play` — a note's length runs out on the sequencer's tick grid.**
  The player fixed a note's length in samples when the note started, at the
  tempo of that moment. The console counts the length down in ticks, once per
  sequencer tick, so a note ends when its ticks have passed whatever the tempo
  does meanwhile, and a note the damper holds goes out on the first tick that
  finds the pedal up. The player now does the same. A tempo change under a
  held note no longer leaves it the wrong length (a ritardando, or a sound
  effect that starts a note before it sets its tempo), and a damper pressed in
  the same tick as a note now holds that note. Note-on times do not change. At
  constant tempo a note's end moves by less than one 4.9 ms audio frame, and a
  one-tick note whose start and end fall inside the same frame is silent, as
  on the console. Changes every sequence `caesar-play` render slightly, and
  the `--trace` `gate_s` column; six of the eight render goldens are
  re-pinned. `--render-note` and converter outputs identical.

- **`caesar-play` — a one-shot wave under pitch modulation plays to its real
  end.** The player sized a voice from the note's base pitch and rendered it at
  the modulated pitch (bend, sweep, portamento, vibrato, a tie retune). A wave
  pitched down was cut off before its end; a wave pitched up left silence
  behind it, kept its voice-pool slot, and kept a track that was waiting on it
  parked for too long. The end is now found with the same per-frame pitch the
  render uses. Changes `caesar-play` renders of sounds whose one-shot waves are
  pitch-modulated: most lose trailing silence only, a wave pitched down gains
  the tail it was missing, and a sound that waits on such a wave moves on at
  the right time. Voices with no pitch modulation are bit-identical; converter
  outputs identical.

- **`caesar-play` — a track releases its notes where the console does, and
  track mute has its four modes.** Read from the Mii Plaza binary: closing a
  track (`Fin`, or another track re-opening it with `0x88`), either edge of a
  tie (`0xC8`) and mono switched on (`0xB2`) put every note the track still has
  sounding into its release at that moment, whatever length it has left and
  whatever the damper holds. The player released only length-0 notes there, so
  a long note written just before `Fin` rang for its full written length, and a
  sequence that ended with the damper down rang to the `--max-seconds` cap.
  Track mute (`0xDD`) is a mode, not a switch: 0 unmutes, 1 mutes new notes, 2
  mutes and releases the sounding ones, 3 mutes and cuts them at once, 4 and
  above do nothing; the player treated every non-zero value as mode 1. A tie's
  one voice is released the same way and no longer waits for the damper.
  Changes `caesar-play` renders and `--trace` gates of sounds that close a
  track, switch tie or mono, or mute while notes are still sounding: those
  notes release earlier, never later. Converter outputs identical.

- **`caesar-play` — pitch vibrato is no longer 28% too deep.** The pitch LFO's
  peak deviation is (depth / 128) × range semitones; the player used
  depth × range cents. The console's own DSP pitch, read back while it played
  the battery's two vibrato probes (depth 64, range 1), swings exactly ±50.00
  cents at both LFO rates, where the player rendered 64. Changes `caesar-play`
  renders of sequences with pitch vibrato; converter outputs identical.

- **A damaged archive whose records point past the file or string table no
  longer crashes caesar.** A wave-archive, bank, sequence or group record's
  file id and symbol index were used as table subscripts unchecked: a large
  value was an access violation with no message, and a small overshoot read
  whatever sat past the table and could let the run "succeed". Both are now
  checked while parsing and reported as an ordinary parse error (exit 1), and
  `tools/diag-smoke` has a fixture for each. Output-identical on valid
  archives.

- **`caesar-play` — only the tracks a sound allocates can be opened, and a track
  opening itself does nothing.** The engine creates a track object only for each
  bit set in the sound's track allocation mask, which an archive-started sound
  takes from its INFO record (the word 8 bytes before the entry's start offset;
  it matches the `0xFE` command before the start in all 14,485 sounds that have
  one, give or take track 0's bit). An open-track command (`0x88`) to a track
  whose bit is clear, or to the track running it, returns without effect.
  `caesar-play` opened any track 0–15, and a self-open restarted the running
  track and skipped the first command at its target. Over the 93-archive A/B
  corpus (34,994 sequences) 78 sounds open a track their mask does not allocate (those tracks now stay
  silent, as on the console) and 1,360 open their own track (now a no-op).
  Changes `caesar-play` renders of those sounds only; converter outputs
  identical in that change (the MIDI exporter got the same mask rule later, in
  its own entry).

- **`caesar-play` — a note written with length 0 now rings instead of being cut
  at once.** The disassembly shows the engine turning a length of 0 into −1, a
  length its note-off counter never reaches: the note sounds until its one-shot
  wave runs out, its track ends, or something releases it (a tie on/off, mono
  switched on, the track being re-opened, the voice pool). With note-wait on, the
  track then reads nothing more until every voice it owns has stopped, which is
  how a sequence waits out a ringing wave. Kid Icarus: Uprising's shared archive,
  sequence 286, now holds its five length-0 boom notes for 2.3 to 3.6 s, the
  wave lengths a CD master shows, where they were silent before. A length-0 note
  on a looped wave under note-wait holds its track until the render's
  `--max-seconds` cap, as the console would hold it until the game stops the
  sound. Changes `caesar-play` renders and the `--trace` `gate_s` column of
  sequences with length-0 notes (and the timing of any track that waits on one);
  converter outputs identical (the converter still writes such a note as a
  zero-length MIDI note).

- **`caesar-play` — pan byte 0 is hard left again, through the engine's own pan
  table.** The disassembly (MiiPlaza and System Settings, byte-identical) shows
  the engine turning a pan byte into a position `(byte − 64) / 63`, clamped to
  ±1, and reading both output gains from a 257-step table of `sqrt(1 − i/256)`:
  left = `T[(p+1)·128]`, right = `T[(1−p)·128]`, with no negation between the
  sequence command and the DSP's left lane. The console's own DSP gains, read
  back while it played a pan sweep, match to five decimals (byte 32: left
  0.86828, right 0.49608 of the note's level). The pan law stays constant-power
  sqrt, but the direction set by the earlier pan fix (`9769a96`, byte 0 → right)
  is reversed: that fix rested on the analog capture rig's channel labelling and
  on a misread routine that turned out to be the low-pass filter. That the
  loud lane at byte 0 is the left speaker is not in the binary; it rests on
  the engine's stereo-wave routing and on the sound designers: in every pair
  the corpus has, a sound named LEFT pans below 64 and its RIGHT twin above
  (Majora's Mask 3D's window-scroll pair is 0 and 127). No capture confirms
  the side yet. The centre
  moves from 63.5 to byte 64, the curve is quantised as the console's is, and a
  track pan is clamped to ±1 before the note and initial pan are added, as the
  engine does. Changes every sequence `caesar-play` render (panned voices swap
  sides; centred voices move by under 0.04 dB per side); `--render-note` and
  converter outputs identical. The battery check (`check_prediction_v2.py`) and
  analyser (`analyze_capture_v2.py`) in `tools/capture-cartridge` now expect
  this direction and use the same table.

- **`caesar-play` no longer re-parses an unbuildable bank on every note.** A
  bank that a mid-sequence `0xB6` switch selects but that is external, or that
  fails to parse, is now remembered as such, so it is looked up once per
  sequence instead of once per note. Renders and the `--trace`/`--zones` tables
  are identical: the same notes drop for the same reason. The one visible
  difference is on stderr, where a bank that fails to parse now prints its
  error block once per sequence, not once per note.

- **Builds again with GCC 15.** The Linux CI job had been failing since the
  hosted runners moved to Ubuntu 26.04, because neither vendored library
  compiled there: libsmfc's header defines `bool` with a typedef, which C23
  (GCC 15's default dialect) rejects, and about twenty sf2cute headers use
  `uint16_t` and friends without including `<cstdint>`, which libstdc++ 15 no
  longer brings in through other headers. The build now pins libsmfc to C99 and
  force-includes `<cstdint>` for sf2cute on non-MSVC compilers; the vendored
  sources are untouched. Build only; output-identical (MSVC gets no new flag).

- **Sequences of an archive without a string table now bind to their own
  bank.** The sound record's symbol-index word was only consumed when the
  archive had a string table, so on a table-less archive the bank reference was
  read 4 bytes short and every sequence got bank position 1. On Kid Icarus:
  Uprising's shared archive all 246 extracted sequences landed under one bank
  folder and `caesar-play` dropped 376 of 451 notes; they now spread over 18
  bank folders and 7 notes drop. Archives with a string table are output-identical;
  for table-less archives `.bcseq`/`.mid` outputs move to the right `BANK_n`
  folder, convert against the right bank, `caesar-play` renders change, and the
  `-w` position printed for a skipped stream or wave-sound record moves 4 bytes
  onto the record's type field. A sequence whose bank index is past the bank
  table is now a parse error instead of an unchecked read.

- **`tools/capture-cartridge/check_prediction_v2.py` pan gate un-staled.** The
  track-A pan check predated the console-confirmed pan-direction inversion
  (player fix `9769a96`, byte 0 → RIGHT) and failed correct renders; it now
  asserts the monotone-increasing L−R split. Verification tooling only;
  output-identical.
- **`caesar-play` — the portamento byte→rate law is now `1/byte²` (console
  battery v2).** The `aafb2f3` provisional law made the glide rate `∝ 1/byte`
  (anchored byte 48 = 2.841 st/s). Battery v2 (2026-07-15, both agents,
  blind-cross-verified) pinned the law at **three** points — byte 24/48/96 =
  **11.49/2.84/0.713 st/s** — which is rate **∝ 1/byte²** (byte²·rate ≈ 6578,
  constant to ±0.6%); the `1/byte` form predicts 5.68/1.42 st/s at byte 24/96
  (2× wrong). The law is now `rate = 2.841·(48/byte)²` st/s (time-per-semitone
  ∝ byte²). The distance law (duration ∝ pitch distance) and the byte-48 = 2.841
  st/s anchor were already confirmed — only the byte→rate exponent changes. Byte
  0 (portamento off) stays instant. Changes portamento `caesar-play` `.wav`
  renders only; converter outputs identical (play-goldens byte-identical — no
  pinned sequence uses portamento; both New 3DS console-tolerance captures PASS).
- **`caesar-play` — the LFO rate constant is ~5.11× faster (console battery
  v2).** `kLfoRateHz` was a flagged `5/64` (0.078 Hz/unit) NW4R-precedent guess.
  Battery v2 (2026-07-15, two independent agents, FM-sideband spacing,
  blind-cross-verified) measured vibrato at **19.17 Hz at rate byte 48 and
  38.31 Hz at byte 96** — rate ∝ byte (exact 2× doubling) but 5.11× faster than
  the model. The constant is now the exact closed form `kNativeRate ÷ (512 ×
  kFrameSamples)` = 32728/81920 = **0.3995 Hz/unit** (the LFO advances byte/512
  of a cycle per 160-sample DSP frame at 32728 Hz; predicts 19.176/38.35 Hz at
  byte 48/96, ≤0.04% error). The rate ∝ byte law is unchanged; only the
  constant. Changes vibrato/LFO-modulated `caesar-play` `.wav` renders (CC1/
  pitch/etc. gated on the `0xCC` LFO target); converter outputs identical
  (play-goldens re-pinned; both New 3DS console-tolerance captures PASS).
- **`caesar-play` — the `0xD8` low-pass byte-48 corner is re-anchored to
  ~5.15 kHz (battery v2).** The shipped byte-48 anchor of 4.1 kHz came from
  battery v1, which undershot. Battery v2 (2026-07-15 stereo) reads the byte-48
  −3 dB corner at **≈5.1 kHz** (5.06–5.22 kHz across passes; the more defensible
  −3 dB crossing ≈5150 Hz, so `kLpfByte48Hz` moves 4100 → 5150). The
  187.5-cents/unit slope and the 1-pole order are confirmed — re-anchoring to
  5150 also fits byte-24 ≈400 Hz and byte-40 ≈2.1 kHz. Makes the `0xD8`-filtered
  voices brighter; changes LPF'd `caesar-play` `.wav` renders only; converter
  outputs identical (play-goldens re-pinned; both New 3DS console-tolerance
  captures PASS).
- **`caesar-play` — the pan law is now constant-power sqrt with the console's
  L/R direction.** The stereo pan used an equal-power `cos`/`sin` split; the
  console battery v2 (2026-07-15 stereo, both passes ≤0.01 dB apart) measured a
  **constant-power sqrt** split — byte 32 = −4.83 dB, byte 96 = +4.82 dB L/R,
  fit by sqrt to **0.10 dB** where `cos`/`sin` misses by 2.91 dB — and that the
  **direction is inverted**: byte 0 → RIGHT, byte 127 → LEFT (byte 64 → both
  √0.5). The sqrt law is corroborated by the disasm (the vsqrt pan routine at
  `0x14AFC8`); the L/R direction rests on the console split sign plus the rig's
  ch0 = 3DS-left labeling (flagged for a one-probe re-confirm). Changes every
  non-center-panned stereo `caesar-play` `.wav` render: the L/R spread narrows
  ~2.9 dB at the extremes **and mirrors**; loudness is preserved (both laws are
  constant-power). Converter outputs identical (play-goldens re-pinned; both
  New 3DS console-tolerance captures PASS).
- **`caesar-play` — the voice low-pass filter is retuned and softened to
  1-pole.** The `0xD8` LPF was an RBJ 2nd-order biquad placing byte 48 at
  2,890 Hz with a 12 dB/oct slope. The console battery (2026-07-14) measured
  byte 48 at **≈4.1 kHz with a ~6–7 dB/oct (1-pole) slope** — half an octave
  too dark and twice too steep. The byte→corner curve is re-anchored on the
  measured point (byte 48 = 4.1 kHz, the 187.5-cents/unit slope kept and
  flagged for battery v2) and the topology is now a bilinear-transform 1-pole
  low-pass (reusing the biquad state with `b2 = a2 = 0`). This lifts the
  LPF'd `SE_NEW_SLIDE_MAP` **+5.7 dB RMS (+4.8 dB peak)** while the unfiltered
  `SE_NEW_DRUM01` is unchanged (0.0 dB), closing most of the battery-A finding
  that the slide rendered quiet relative to the drums. Changes `caesar-play` `.wav` renders only; converter
  outputs identical (play-goldens re-pinned; both New 3DS console-tolerance
  captures PASS).
- **`caesar-play` — portamento is now a constant-rate, distance-proportional
  glide.** The `0xCF` glide was a fixed full-distance glide over
  `portaTime × samplesPerTick` (distance-independent, ~17× too fast on the
  measured interval). The console battery (2026-07-14, KEY_FLY) measured a
  constant-rate, linear-in-cents glide of **2.841 st/s at time byte 48**
  (0.352 s/semitone, R²=0.99998), so the duration is now `|distance| / rate`.
  The `portaTime → rate` law is a **provisional single-point fit**
  (seconds-per-semitone linear in the time byte, anchored so byte 48 = 2.841
  st/s; monotonic and tempo-independent), pending battery v2's second capture
  point. Byte 0 (portamento off) stays instant. Changes `caesar-play` `.wav`
  renders only; converter outputs identical (play-goldens re-pinned; both New
  3DS console-tolerance captures PASS).
- **`caesar-play` — the decibel-domain divisor: volume/expression/sustain bytes
  now map to `(v/127)²` amplitude and decay/release run at their true dB rate.**
  `gainFromValue` applied the NW4C `DecibelSquareTable` as `10^(value/400)`
  (byte-linear amplitude); the engine applies `value/10` as plain dB —
  `10^(value/200)`. Diagnosed from a user report that `SEQ_SD_BGM_RESULT`
  (Mii Plaza DLC `mgExp`) buried its kick drum: the accompaniment tracks ride
  expression bytes 74/83/59 and each played 3.7–6.7 dB too loud. The fix lands
  kick prominence within ~1 dB of the console capture (was 3.4 dB under), makes
  the player's volume law agree with the SF2 exporter's `ConvertVolume` and the
  console-confirmed vel² law, and closes the capture battery's "decay dynamics
  ×2" finding (−188 dB/s modelled vs −174 measured) without touching the
  disasm-verbatim `calcRelease` rates. Changes `caesar-play` renders only;
  converter outputs identical (play-goldens re-pinned; both New 3DS
  console-tolerance captures PASS).

- **`caesar-play`: the per-sound INFO volume byte now reaches the mix.** Every
  CSAR sound entry carries a designer-set volume (low byte of the retained
  `Word08`); the player never applied it, so the bus ran hot and the final
  clamp flat-topped loud passages — the diagnosed eShop-menu bass distortion
  (`SEQ_TIGER_TOP_EF` ships at 101 = −2.0 dB; retail archives almost never use
  127). The byte is now a typed `CsarCseq::Volume` field applied per voice as
  a plain linear ratio `vol/127` (bytes above 127 exist in retail archives, so
  the law is linear-with-boost, not a dB-table lookup). Measured: eShop
  clipped samples collapse 2,367 → 166 and the render's RMS shifts −1.98 dB
  against the byte's predicted −1.99 dB. **Changes `caesar-play` rendered
  audio only** — the converter never consumed the byte and its outputs are
  byte-identical (ab-verify + diag-goldens + round-trip all exit 0).

- **`caesar-play`: a force-stopped voice now declicks over one DSP frame instead
  of stopping dead.** A voice cut by a pool steal, a mono re-trigger or the
  render cap ended at its instantaneous amplitude with no ramp — an audible
  click landing exactly on a 160-sample frame boundary (the diagnosed
  `BGM_DEN_EMPTY_LANDSCAPE` 8.06 s click: two still-audible releasing pads
  stolen at native sample 263,840). The same off-by-one-frame truncation in
  `voiceEndSample` dropped the envelope's final sustain→0 ramp frame, cutting
  every release-127 (instant-release) note-off dead at sustain gain. Both paths
  now render that one final frame linearly faded to zero (~4.9 ms), matching
  the hardware DSP's per-frame gain interpolation. **Changes `caesar-play`
  rendered audio only** (every render: +160 native samples of final-ramp tail;
  the converter is untouched — no A/B surface changes).

- **Sequence `-w` warning positions now derive from a stored offset instead of a
  pointer subtraction against the shared stack top** — the Cseq slice of the
  heap-layout `-w` nondeterminism Known bug. A new
  `ParseContext::Warning(uint32_t position, …)` overload takes the `AT POSITION`
  value directly (same output format); the ~40 Cseq emit-walk warning sites pass
  `DataOffset + 8 + <command offset>` rather than the old `pos - Offsets.top()`,
  which is only correct when this sequence's own frame tops the stack. **Latent
  on this corpus:** every corpus sequence converts direct off the `Csar` (a
  whole-corpus scan found none routed through an embedded group), where the
  stored offset equals what the subtraction already produced — so the `-w` bytes
  are unchanged corpus-wide. A *group-resident* sequence, which this corpus
  lacks, would previously have printed run-to-run-varying garbage
  (`0xFFFFFFFFFF…`-class) and now prints the correct in-file offset. The Known
  bug stays **open** for the `Cwav`/`Cbnk`/`Cgrp`/`Csar` warning sites (the ones
  that do manifest run-to-run on the corpus), which keep the pointer form; the
  new overload is theirs to adopt next. (`output-identical` — corpus-wide,
  default *and* `-w`; a new `w-dlplay` diagnostics golden pins the direct-path
  Cseq `-w` surface the corpus A/B never sees.)
- **macOS build fixed (again)** — the Cbnk model/exporter split introduced
  three more unqualified `move(...)` calls, rejected by Apple Clang under
  `-Werror` (`-Wunqualified-std-cast-call`); qualified as `std::move`.
  Windows/Linux builds were unaffected. (output-identical — build only)
- **Multi-input runs no longer bleed the analysis `.log` across archives** — in
  `caesar a.bcsar b.bcsar` the single process reused one parser context, whose
  `Log` was cleared only on the exception path, so `b`'s `.log` was `a`'s
  analysis rows *followed by* `b`'s own (the per-input dropped/approximated
  notice summary already flushed per input and never bled). Each top-level input
  now gets a fresh `ParseContext`, so every input behaves exactly as if it were
  the only argument on the command line: a multi-input run is now N independent
  single-input runs. The now-structurally-guaranteed cross-input isolation also
  means an earlier input's soft-fail or a partial parse can no longer influence a
  later input's diagnostics or attribution (the old exception-path `Reset()`,
  which existed only for that cleanup, is removed). Unchanged across inputs, by
  design: the leaked `cerr` format flags (they live on the stream, not the
  context) and the shared process exit code. `-w` remains positional — it
  applies only to inputs after it on the command line. (changes `.log` content in
  **multi-input** runs only; single-input output is byte-identical — 82-archive /
  257,125-file corpus A/B byte-identical with identical stdout/stderr, exit 0,
  and the 17-surface diagnostics goldens show the sole change is the multi-input
  `.log`, recaptured)
- **macOS build fixed** — the in-memory sample handoff used an unqualified
  `move(...)` call, which Apple Clang rejects under `-Werror`
  (`-Wunqualified-std-cast-call`); now qualified as `std::move`. Windows/Linux
  builds were unaffected. (output-identical — build only)
- **A failed or truncated `.wav` write is now reported instead of silently
  succeeding** — `Cwav::Convert` never checked its output stream, so a full disk
  or I/O error left a short/empty `.wav` behind while the run reported success.
  The stream is now checked after close and a write failure throws (caught by the
  per-input handler). This rides in on the in-memory sample handoff: `Cwav` now
  retains its decoded PCM, channel count, sample rate, and raw loop points, and
  `Cbnk` reads samples from the live wave object rather than re-opening and
  re-parsing the `.wav` it just wrote — which also retires a latent stale-frame /
  bounds-check leak on the old read-back's error paths. The `.wav` files are
  still written exactly as before, and malformed banks that reference an absent
  or out-of-range wave archive now fail with the same clean per-input error as a
  missing sample instead of crashing. (output-identical — byte-identical and
  stderr-identical across the corpus on healthy inputs; the new throw fires only
  on real I/O failure, which the corpus does not exercise. Runtime tradeoff:
  extraction is modestly faster, and peak memory roughly doubles on the largest
  archives because decoded samples now live in memory for the archive's
  lifetime — measured 0.46 GB → 1.0 GB on the corpus's worst case, a 151 MB
  archive)
- **The `0x8A`/`0xFD` call stack no longer leaks across track boundaries** —
  `sp`, the Call/Return stack, was a single `stack<uint32_t>` shared by all 16
  tracks of a sequence, and `advanceToNextTrack` reset every other per-track
  field (`absTime`, `noteWait`, pan, mod type, tie state, `offsetTime`, …) but
  not it. A track that ended (`Fin`, a whole-song loop-back, or a stray Return)
  while a Call frame was still on the stack left that frame behind, so the next
  track's first unbalanced `0xFD` Return took the non-empty branch and jumped
  into the **previous track's code**, replaying it under the new track's index
  and channel — silently, since the "Return with empty call stack" notice only
  fires when the stack *is* empty. The engine keeps the call stack per-track
  (NW4R `callStack[]`/`callStackDepth`), so caesar now clears `sp` alongside the
  other resets. The same commit hardens the `0x8A` Call handler: a call target
  that is not a command boundary is now reported (`call target out of range;
  call ignored`) and skipped, instead of silently ending the whole track walk
  and dropping every remaining track; and a Call that is the last command in the
  bank no longer reads one past the end of the command map for its return
  address (undefined behaviour — the same family as the already-fixed
  `--begin()` bug) but jumps without pushing, leaving a later Return to take the
  honest empty-stack end-of-track path. (output-identical — byte-identical and
  stderr-identical across the 82-archive / 257,097-file corpus, where no leaked
  frame is ever consumed by a subsequent track's Return and every call target is
  valid; the fix removes latent cross-track corruption and two undefined-
  behaviour / silent-track-drop hazards that this corpus does not exercise)
- **Distinct sequence entries sharing a symbol name no longer overwrite each
  other's output** — a bank can be referenced by many INFO entries, each with
  its own start offset but the same symbol name, and both the extracted
  `.bcseq` and the converted `.mid` were named from that symbol alone. Every
  such entry composed the same output path, so the last writer won and the
  earlier entries' music silently never reached disk. The output path now keeps
  the bare name for the first entry to claim it and suffixes later collisions
  with the entry's start offset (`SEQ_1_0x1b40`, and the file id as a further
  tiebreak), so every distinct entry keeps its own `.bcseq`/`.mid`; an exact-
  duplicate INFO entry (same id and start offset) still reuses the one path.
  (changes `.mid`/`.bcseq` only — across the 82-archive / 257,097-file corpus
  this adds 28 files in one archive, `safe.bcsar` (14 `.bcseq` + 14 `.mid`, the
  relocated collision siblings of a 17-entry `SEQ_1` group), and changes 1 bare
  `.mid` to carry the first entry's output instead of the last's; no `.sf2`,
  `.wav`, raw-dump, stderr, or exit-code output changes)
- **The plain-value clamp is now universal, and the two comment-only sequence
  approximations emit a run-time notice.** `clampPlainCtrl` — a plain
  (un-prefixed) out-of-range `Uint8` clamps to 127 with an approximation notice,
  while unevaluated `Rnd`/`Var` stand-ins keep dropping — was applied at pan,
  volume, master volume, expression and init pan, but not at bend range (`0xC5`),
  portamento control (`0xC9`), modulation depth (`0xCA`) or portamento time
  (`0xCF`), which dropped a plain out-of-range write instead. All four now clamp;
  `0xCA` clamps once into the value it both latches into the mod shadow and
  emits, so the `0xCC` restore path can never replay an unclamped value.
  Separately, the `0xD8` LPF-cutoff → CC74 curve (which reads ~20% shallower than
  hardware) and `0xE0` mod delays above 1 s (which flatten to CC78 = 127) — both
  previously documented only in code comments — now fire the standard
  default-visible approximation notice. (changes `.mid` only, and only from the
  clamp: the corpus carries 228 plain portamento-time (`0xCF`) values above 127 —
  160 in `JokerSound.bcsar`, 68 in `QueenSound.bcsar`, refuting the v0.5.1
  triage's assumption that the remaining out-of-range drops were all `Rnd`/`Var` —
  which previously dropped their glide-time write and now clamp to CC5 = 127,
  changing 47 `.mid` across those two archives, every differing event a
  newly-emitted CC5 = 127 by independent SMF parse; `0xC5`/`0xC9`/`0xCA` never
  fire on the corpus. The two notices change no emitted value — stderr only:
  +4,121 LPF notices across 35 archives and +2 mod-delay notices, matching the
  documented p99 = 500 ms / max = 1,150 ms delay distribution. No `.sf2`/`.wav`/
  raw dump differs and no file is added or removed.)

## [0.5.1] — 2026-07-12

### Added

- **Tie mode (`0xC8`) is now converted** — tied notes previously re-attacked
  as independent short notes. On hardware a tie region is one continuous
  voice: the first note attacks, each later note only updates the sounding
  voice's pitch/velocity, note lengths are ignored for audio (the voice
  sustains through gates and rests), and the voice releases at the next tie
  command, `Fin`, or track end (NW4R-confirmed, cross-checked against
  GotaSequenceLib's executing player). caesar now flattens each region to
  gap-free back-to-back segments — one MIDI note per commanded
  pitch/velocity, spanning rests, the last extended to the region's end;
  identical re-commands merge into one sustained note. The remaining
  approximation (a re-attack at each pitch change instead of one continuous
  envelope — MIDI has no "retune the sounding note") is surfaced by a
  default-visible per-region notice. (changes `.mid` only, in sequences
  using tie)

- **Init pan (`0xDC`) and LPF cutoff (`0xD8`) are now converted** instead of
  being dropped (12,110 previously discarded commands across 46 and 35
  archives). Neither is the raw mapping the roadmap assumed. Init pan is an
  *additive* offset the engine sums with the `0xC0` pan — writing it straight to
  CC10 would have clobbered the pan on the 76 corpus tracks that set both — so
  caesar tracks both terms and emits the combined stereo position (the note's own
  pan stays in the SF2 `kPan` generator, which SoundFont players already sum with
  CC10, exactly as hardware does). LPF cutoff maps to CC74 brightness but is
  *darken-only*: the engine clamps its cutoff scale at 64, so values above it are
  clamped rather than passed through, which would have told synths to brighten
  past the sample's own tone. Both semantics were confirmed against the CSEQ
  command dispatcher in a real 3DS binary. (changes `.mid` only — 2,963 files
  across 54 archives; every one of the 11,865 differing events is a CC10 (7,383,
  in 1,000 files) or CC74 (4,482, in 2,002 files), verified by independent SMF
  parse of every changed pair — no `.wav`, `.sf2` or raw dump differs, and no
  file is added or removed)

- This changelog, bundled into release zips and published as the release notes
  by `release.yml`. (output-identical)
- `docs/HISTORY.md` (completed-work narratives) and `docs/SUITE-DESIGN.md`
  (tool-suite design); `docs/ROADMAP.md` slimmed to goals + open work, with a
  v0.5.1 MIDI-fidelity patch scoped. (docs only — output-identical)
- **Surround-mode `span` (0xD7) confirmed audible on real hardware.** The
  `tools/surround-probe/` v2 console capture shows the 3DS Surround output mode
  performs genuine front/back virtualization on the headphone jack (front-vs-rear
  spectrum reshapes ~6 dB and +46 dB of cross-channel energy appears, only in
  Surround; both null controls pass) — upgrading the HISTORY finding from
  inference-grade to console-confirmed. (docs/tooling only — output-identical)

### Changed

- `Rnd`-valued (random-range) arguments now convert as the range **midpoint**
  instead of the first-stored bound (nominally the minimum; the corpus
  carries both orders, which the symmetric midpoint makes moot). The engine
  rolls a fresh value between the bounds per execution; a deterministic
  converter must pick one stand-in, and the old choice silently biased 196k
  volumes, 177k pitch bends, and 94k rest durations (timing!) toward one end
  corpus-wide. Midpoint is the honest deterministic choice until real
  randomness lands with the convert-time VM. (changes `.mid` only — 5,135
  files across 60 archives; an independent SMF parse of every changed pair
  found only the predicted value changes, tick shifts, and note-duration
  changes, with zero note key/velocity changes and zero events added or
  removed)

- Warning-hygiene pass over the sequence converter's drop sites: everything the
  converter drops or approximates is now a default-visible notice with an
  honest category (previously most were `-w`-only, and several were fully
  silent). Notably: the extended (`0xF0`) command space — 353k `setvar`, 210k
  comparison ops corpus-wide — warned through a dead code path that could never
  fire (the parser never recorded the extended opcode) and is now surfaced;
  `Rnd`/`Var`-valued arguments (which convert as a deterministic stand-in —
  the range midpoint / the variable *index*) and `[If]`-prefixed non-jump
  commands (which execute unconditionally) get per-execution notices; `span`, `priority`, and
  `front bypass` are demoted to benign "no MIDI equivalent" notices (span is
  the console's front/rear surround axis — real on hardware under Surround
  mode, but MIDI has no surround axis in any mode); `0xDE` FX-send-C and any
  future unhandled opcode hit a final catch-all notice instead of vanishing;
  and the mod4 LFO warning labels (`0xAC`–`0xB1`), scrambled against the CTR
  byte map, are corrected. (output-identical — byte-identical across the
  82-archive corpus; stderr notices only)

### Fixed

- **Tracks now start with note-wait ON, matching the engine** — caesar
  initialised it OFF, compressing the timing of every track that plays notes
  before an explicit `0xC7` note-wait command (~112k notes across 67
  archives, overwhelmingly sound effects: steps lost their note-length
  waits, and the no-rest tied sweeps like `SE_Map_WarpstarUp*` collapsed
  onto a single tick). Three lines of evidence: the NW4R track constructor
  initialises `noteWaitFlag = true`; 92% of the corpus's explicit `0xC7`
  commands are *disables* (44,349 off vs 3,654 on — an authoring tool
  escaping an on-default); and the tie sweeps only produce their console
  sound with waits. (changes `.mid` only, in sequences with notes before
  any `0xC7`)

- A mod type (`0xCC`, or the extended mod2–4 types) above 2 no longer aborts
  the whole sequence with a parse error. The hardware stores the LFO target
  unvalidated and simply applies no LFO to an out-of-range value — the
  console plays such a file with the LFO silent — so caesar now emits a
  default-visible notice and converts the sequence, suppressing the
  pitch-vibrato CCs exactly as it does for any non-pitch target.
  (output-identical on the whole corpus, where no such value occurs; inputs
  carrying one now convert instead of failing)

- The sequence parser's two latent wrong-arg-count desync hazards are closed.
  A `_t` (ramp) suffix's trailing duration was only consumed for commands in
  `0xB0`–`0xDF` — on a note, tempo, sweep, or extended command those bytes
  were left unread, misframing every later command in the track — and the
  fixed-1-byte command group (`0xB2`/`0xBF`/`0xC7`/`0xC8`/`0xC9`/`0xCE`/
  `0xDF`, plus `0xCC` and the extended mod-types) read its argument with a
  bare 1-byte read that ignored a `Rnd` prefix's 4-byte range form. Both now
  go through the prefix-aware argument reader, and the trailing duration is
  consumed for every command form. Alongside: the non-opcodes `0x90`/`0x96`
  and `0xB7`–`0xBC` (not in the CTR command map; the original author's guessed
  probes) now fail fast as unknown commands instead of swallowing a guessed
  length that would perpetuate an upstream desync, and every `_t` ramp
  surfaces a per-execution "flattened to an instant jump" notice (375k
  volume fades corpus-wide were flattening silently). (output-identical —
  byte-identical across the 82-archive corpus, where none of the hazard
  patterns occur; stderr notices only)

- Vibrato CCs are now gated on the track LFO target (`0xCC` mod type). The
  3DS track LFO is one retargetable oscillator — pitch, volume (tremolo), or
  pan (auto-pan) — and caesar emitted the pitch-vibrato CCs (CC1/76/77/78)
  unconditionally, so tremolo and auto-pan spans (3,020 of the corpus's 8,006
  mod-type commands, at nearly double the depth of typical pitch spans) played
  as pitch wobble on every GM/SF2 player. Those CCs are now suppressed while
  the LFO targets volume or pan (default-visible notice), a live CC1 is zeroed
  when the LFO leaves pitch — the SF2 default mod-wheel modulator otherwise
  keeps wobbling pitch — and persisted values are restored when it returns
  (NW4R keeps the LFO parameters across a retarget). (changes `.mid` only —
  2,146 files across 58 archives; every differing event is a removed
  CC1/76/77/78 or an inserted CC1=0 by independent SMF parse of every changed
  pair, with no note or timing change; no `.sf2`/`.wav`/raw dump differs and
  no file is added or removed)

- `0xB2` mono/poly no longer emits CC126/CC127. Those are Channel *Mode*
  messages — the MIDI 1.0 spec hangs an implicit All Notes Off on CC124–127,
  so each of the 56 corpus firings that land mid-track (35 with notes already
  sounding) chopped every ringing note on its channel — and FluidSynth-class
  players treat the pair as a basic-channel poly/mono *reconfiguration* that
  can disable every other channel outright (49 of the 249 corpus firings sit
  on channel 0). The engine's per-track voice-allocation flag has no MIDI
  equivalent, so the command now drops with a default-visible notice.
  (changes `.mid` only — 53 files across 11 archives; all 249 removed events
  are CC126/127 by independent SMF parse of every changed pair, with no other
  event, note, or timing change; no `.sf2`/`.wav`/`.log`/raw dump differs and
  no file is added or removed)

- `0xDF` damper pedal now applies the sound engine's own threshold when writing
  CC64 (`arg >= 64` → pedal down), instead of passing the raw argument to a
  control that the MIDI writer will drop if it exceeds 127. The argument's
  domain is `Uint8` 0–255 and hardware reads *anything* ≥ 64 as pedal-down, so
  a value above 127 used to lose its pedal event entirely. (Note: the v0.5.1
  plan called this a *bool* bug, on the claim that "damper on" was emitted as a
  1 and read as pedal-*off*; that premise was refuted — the engine thresholds at
  64 exactly as MIDI does, and every value in the 82-archive corpus is already
  0 or 127. The prescribed `? 127 : 0` normalization would have inverted the
  1–63 range.) (output-identical on the whole corpus; changes `.mid` only for
  inputs carrying a damper argument > 127)
- Finite loop repeat counts now reach the loop markers. `0xD4` (loop start)
  emits its count as EMIDI **CC116** (was a hardcoded 0, which means *infinite*
  in that convention — so EMIDI-aware players replayed a finite "play N×"
  section forever), and `0xFC` (loop end) emits the spec-fixed **CC117 = 127**
  (was 0). The CTR and EMIDI conventions match exactly — both total-plays with
  0 = infinite — so the count passes through 1:1; counts above the 7-bit CC
  range clamp to 127 with a default-visible approximation notice, and
  unevaluated `Rnd`/`Var` counts keep the 0 (= infinite) stand-in. (changes
  `.mid` only, in sequences that use `0xD4`/`0xFC` loops)
- `0xE3` "sweep pitch" — an intra-note pitch ramp — is no longer mis-emitted
  as CC78 vibrato delay. It has no static MIDI equivalent (the faithful form
  is a pitch-bend ramp — future-player territory), so it now drops with a
  default-visible notice. Removes the 86 bogus CC78 events corpus-wide and
  surfaces all 871 sweep-pitch commands honestly instead of as generic
  out-of-range drops. (changes `.mid` only in sequences using sweep pitch)
- `0xE0` mod delay (vibrato onset delay; signed-16 in 5 ms units per the NW4R
  decomp) now scales into CC78's relative upper half — 64 = no delay,
  saturating at 1 s, above the corpus's largest real value — replacing the
  `(x/2)+64` transform that treated the time as a signed ±64 parameter and
  pushed delays ≥ 640 ms out of MIDI range. (changes `.mid` only in sequences
  using mod delays ≥ 10 ms)
- Plain (un-prefixed) out-of-range values for pan, volume, master volume, and
  expression (`Uint8` 128–255) now clamp to 127 and emit — surfaced by a
  default-visible "clamped" approximation notice — instead of being dropped;
  values from unevaluated `Rnd`/`Var` prefixes still drop with a notice.
  (output-identical on the whole 82-archive corpus, where no such plain values
  occur; changes `.mid` only for inputs that carry them)
- A sequence tempo of 0 BPM no longer reaches the vendored `libsmfcx.c`
  division whose infinite result has an undefined-behavior `int` cast; a
  caller-side `bpm > 0` guard drops it with the standard out-of-range notice.
  (output-identical)
- `tools/surround-probe/tools/split_run.py` mis-segmented the real broadband
  AUTO capture: the app's post-run idle tail became a phantom 11th "body", and
  naming keyed on pip counts (which the multitone's envelope dips and transition
  ticks corrupt). It now rejects over-long bodies by duration, names segments by
  deterministic schedule order (pip counts demoted to a cross-check), and cuts
  `noise_floor.wav` from a raw-envelope onset so it never clips the first pip.
  (tooling only — does not affect caesar output)
- Out-of-bounds guard on the sequence `OpenTrack` (`0x88`) handler: the track
  index is a full byte but the format has only 16 tracks (the `0xFE` enable mask
  is 16-bit), and an index ≥ 16 wrote past the 16-entry `trackOffsets` stack
  array. No real archive uses such an index (verified across the corpus), so this
  only hardens against malformed input and surfaces it as a skipped-content
  notice. (output-identical)
- GM percussion-channel collision: the CSEQ track index was used directly as the
  MIDI channel, so a sequence's 10th track (index 9) landed on channel 9 — the
  channel GM/GS players reserve for drums — and its melodic notes rendered as a
  drum kit or (with no drum-bank preset in the SF2) as silence. The MIDI channel
  is now decoupled from the SMF track number: track 9 is relocated to a free
  channel, and only when all 16 tracks are in use does it stay on channel 9,
  with a Roland GS "Use for Rhythm Part: OFF" SysEx for part 10 emitted so
  GS-aware players (e.g. FluidSynth) treat it melodically. (changes `.mid` only;
  sequences that never open a 10th track are byte-identical)

## [0.5.0] — 2026-07-10

The first maintained release, continuing
[kr3nshaw/caesar](https://github.com/kr3nshaw/caesar) (unmaintained since
2021). Changes are relative to the last upstream commit.

### Added

- Modern CMake build (3.21+, C++17) with a Windows/MSVC preset; the two
  vendored libraries (`libsmfc`, `sf2cute`) build as static libs. Output
  verified byte-identical between Windows/MSVC and Linux/GCC; three-OS GitHub
  Actions CI plus this tag-driven release pipeline.
- `-o <dir>` / `--output-dir <dir>` — extraction composes full output paths
  (the working-directory dance is gone), so multi-archive runs are isolated
  and output can be redirected.
- `-v` / `--version`.
- `--pad-sustain[=SECONDS]` — opt-in long release tail for release-127 voices,
  for players without usable reverb. The accurate default is instant; the
  console's audible tail is DSP reverb, which SF2/MIDI can only reference by
  send level.
- Default-visible notices summarizing skipped or approximated content (CWSD
  sound-effect blocks, external streams, INFX chunks, IMA-ADPCM waves left
  silent, notes pointing at missing samples, dropped MIDI events, unloadable
  external groups); `-w` still prints the per-item detail.
- Whole-song loops: the sequence jump command now produces
  `loopStart`/`loopEnd` markers honored by loop-aware players (foobar2000's
  foo_midi) and DAW timelines.
- Per-note tune field emitted as SF2 coarse/fine tune (was read and
  discarded; 24 of 1,222 corpus banks carry real detunes).
- Sequence FX sends mapped to MIDI: reverb → CC91, chorus → CC93 (were
  dropped, so extracted MIDIs rendered bone-dry).

### Changed

- Unnamed numeric outputs gain type prefixes (`206.sf2` → `BANK_206.sf2`), and
  group-resident items inherit the archive's symbol names instead of numbers,
  landing in the directories the archive level already named.

### Fixed

- Shared multi-entry `.bcseq` banks: every sequence entry now converts from
  its own start offset (previously every entry walked byte 0 — thousands of
  MIDIs were missing or duplicated; Mario Kart 7 alone went from 23 to 1,027
  distinct MIDIs).
- Banked instruments (index ≥ 128) were unreachable from MIDI: an SF2 bank
  split plus CC0 bank select recovers 6,422 program changes corpus-wide
  (console-validated on a New 3DS).
- Note-less conditional-jump dispatcher tracks converted to silent MIDIs: 909
  sequences gained their notes, with zero notes lost elsewhere.
- Envelope decay-table decimal-shift typos (eight entries ~10× too fast,
  upstream since 2019) — sustained instruments no longer collapse to
  near-silence.
- Envelope byte 127 settled by disassembly of the NW4C driver as the
  instant/fastest sentinel for both decay and release (see `--pad-sustain`
  for the compensating option).
- Robustness and hardening: bounds-checked reads ("archive damaged at offset
  X" instead of crashes or over-reads), per-input failure isolation,
  missing/empty-input checks, archive-supplied names sanitized (the
  path-separator escape is closed), the group file-table desync on
  absent/external entries, an 8-byte-read undefined behavior, uninitialized-
  memory copies (including a non-deterministic SF2 byte), and a warning-clean
  build enforced with warnings-as-errors.

### Licensing

- The vendored `libsmfc`'s MIT notice restored, and all third-party licenses
  documented and bundled into the release zips — binaries are distributable.

[Unreleased]: https://github.com/legoj15/caesar/compare/v0.5.1...HEAD
[0.5.1]: https://github.com/legoj15/caesar/compare/v0.5.0...v0.5.1
[0.5.0]: https://github.com/legoj15/caesar/releases/tag/v0.5.0
