# diag-smoke — corpus-free smoke check of malformed-input diagnostics

`diag_smoke.py` writes small synthetic `.bcsar` files from scratch (nothing is
committed, nothing is game data), runs the built `caesar` on each, and asserts
only the exit code and the diagnostic family marker. It needs Python 3.9+ and
the standard library, and runs anywhere a `caesar` binary does, so it is wired
into the public three-OS CI (`.github/workflows/build.yml`, after the usage
smoke step).

```
python tools/diag-smoke/diag_smoke.py --caesar <caesar binary>
    [--roundtrip <caesar-roundtrip binary>] [--play <caesar-play binary>]
    [--keep <dir>] [-v]
```

- `--roundtrip` and `--play` add the crash check described below; both are
  optional, and the CI step passes them.
- `--keep <dir>` writes the fixtures and caesar's output there and leaves them;
  the default is a fresh temp directory that is removed afterwards.
- `-v` prints every fixture's captured output (a failing fixture always does).
- Exit `0` all passed, `1` at least one failed (a wrong exit code, a crash, a
  missing marker, or a hang past 30 s), `2` harness problem (binary missing or
  not launchable, work directory not writable).

## What it covers

Every archive fixture is one well-formed minimal archive plus ONE mutation, so
it can only fail for the reason its builder names (`empty-file` and
`missing-file` are not archives: they exercise the open check). The `control`
fixture is the unmutated minimal base and must exit 0 with output and no
`ERROR IN`; it proves that base parses and also fails a stand-in binary that
always errors. Two fixtures (`embedded-file-overrun`,
`unknown-file-record-type`) use a second base that adds a bank record and an
embedded file. That base has no control of its own, because its 16-byte
embedded stub is not a valid bank; `-v` shows both fixtures stop at the check
they name, before the stub is parsed. Every fixture other than the
controls (`control`, `group-control`, `group-warc-id-collision`,
`direct-war-control`, `direct-adpcm-control`, `bank-control`,
`direct-seq-control`, `group-seq-control`) and
`group-seq-warning-names-sequence` (which passes `-w` and exits 0) and
`kit-program-change-off-the-drum-channel`, `kit-first-key` and
`bank-note-flags-without-volume` (exit 0, output checked) must exit exactly 1
(never a crash) and print its marker. `bank-note-flags-without-volume` gives two instruments one sound, once
with every note parameter written (flags `0x21F`) and once with the volume left
out (flags `0x21D`, so the later parameters and the envelope sit elsewhere); the
two must convert to the same SF2 zone. `kit-first-key` is a drum kit over keys
36..39; its zones must sit on those keys, one a key.

`bank-control` swaps the stub for a whole bank with no samples and no
instruments (`build_cbnk_empty`), which parses, converts and re-serialises.
Three fixtures are about *placements*: numbers the parser keeps without
reading through them, and which `Serialize` later writes at. They are
`strg-first-offset-outside` (the first string's placement; the string itself
is read from where the records end), `file-offset-outside` (the FILE block's
placement, unused when no record needs an embedded file) and
`bank-info-placement-past-end` (the bank's INFO placement; the chunk is read
at a fixed position). Before each was checked at parse time the converter
accepted the archive and `caesar-roundtrip` wrote outside its output buffer.

Four fixtures (`group-*`) use a third base: the archive's one internal file is
a group (a `.bcgrp` built by `build_bcgrp`) holding one wave archive per file
id, each wave archive holding a single four-sample PCM8 wave. That base
converts completely, so unlike the bank stub it gets controls of its own.
`group-control` is the unmutated form (two wave archives with distinct file
ids; exit 0 with both archives written out and both waves decoded).
`group-warc-id-collision` gives two of the group's wave archives the same file
id and adds a third with its own id after them: `Cgrp::Export` stores every
wave archive in one id-keyed map, so the second store displaces the first, and
the group must still read its own bytes afterwards (exit 0, nothing skipped).
`group-file-overrun` mutates that again, blowing the last wave archive's
declared length past the end of the group file: bounds are still enforced
against the group after the collision. `group-length-past-end` starts from the
unmutated group instead and declares the group's own length 256 MiB, with the
group's INFO offset moved out to 128 MiB: `Csar::Export` rejects the length
(`archive damaged`), and `caesar-roundtrip` must not follow that offset out of
the archive when it walks the group's file table.

Two fixtures (`direct-war-*`) use a fourth base: the archive's one internal
file is a wave archive of its own (a `.bcwar` holding one four-sample PCM8
wave, named by an INFO wave-archive record), followed in the FILE block by a
second, complete wave file with different samples. The wave archive borrows its
bytes from the archive's buffer, so the neighbouring file lies past the wave
archive's end but inside the same buffer. `direct-war-control` is the unmutated
form (exit 0, the one wave decoded). `direct-war-wave-past-end` re-points the
wave archive's one wave record at the neighbouring file: a read is held to the
buffer of the object making it, so `Cwar::Export` must reject it
(`archive damaged`) rather than decode the neighbour's samples as its own.

Two fixtures (`direct-adpcm-*`) reuse that base with the wave archive's one wave
swapped for a DSP-ADPCM wave (`build_cwav_dsp_adpcm`) and the neighbouring file
left out, so the wave is the last thing in the wave archive and the wave archive
the last thing in the `.bcsar`: the wave's final byte is the file's final byte.
`direct-adpcm-control` declares 16 samples, a full 14-sample frame and a frame
of two, which take exactly the ten bytes the wave holds (exit 0).
`direct-adpcm-odd-sample-past-end` declares 17 (one word differs): the last
frame then holds three samples, and the third is the first of its pair, the
read that does not advance, so it needs an eleventh byte, one past the end of
the wave and of the file. `Cwav::Parse` must reject it (`archive damaged`)
rather than read the byte.

Five fixtures (`direct-seq-*`, `group-seq-*`) add a sequence, built by
`build_cseq` (three commands, a Fin and one label, the smallest `.bcseq`
`Cseq::Parse` accepts; the control round-trips byte for byte through
`caesar-roundtrip`). `direct-seq-control` has it as the archive's own sequence
(a file record, the INFO sequence record that makes `Csar::Export` convert it,
and the bank record that names an absent file, so no bank is parsed): exit 0.
`direct-seq-labl-length-past-end` declares its LABL section 4 GiB long, in the
header and in the section's own word so the two agree: `Cseq::Parse` refuses it
(`archive damaged`), where it used to accept it and `Cseq::Serialize` padded the
section out to that length, which `caesar-roundtrip` showed as a 4 GiB
allocation. This is the one fixture that also names a marker for
`caesar-roundtrip --verify` (`archive damaged`, its `HARNESS` line): the crash
check alone cannot tell a refusal from a 4 GiB allocation that happens to
finish. A DATA section declared that long has no fixture: the command walk runs
off the buffer and fails the bounds check with or without a length check, so
it could not fail first. `direct-seq-labels-share-a-record` gives the label
table three entries that all point at the one record: every read stays inside
the file, but `Cseq::Parse` keeps a name per entry and `Cseq::Serialize` writes
a record per entry, so the labels no longer fit the section they came from
(with thousands of entries and a large name the output grew to hundreds of
megabytes). `Parse` adds the labels up and refuses the table (`archive damaged`,
thrown by `Cseq::Parse` itself, not by a bounds check); it also names a
`--verify` marker. `group-seq-control` and `group-seq-warning-names-sequence`
put a sequence first in a group, ahead of two wave archives. The group builds
the sequence's frame and then the archives', converts the sequence last, and
the second fixture's sequence holds a command the exporter cannot render, so
`-w` prints one warning whose `WARNING IN` line has to name the sequence
(`SEQ_7.bcseq`), not the last wave archive pushed above it. `caesar-play --list`
never parses a sequence's bytes (only playing or tracing one does, and that needs
a real bank), so neither sequence fixture says anything about the player.

`kit-program-change-off-the-drum-channel` is a playable archive (`build_playable_archive`)
whose bank has a melodic instrument 0 and a drum kit as instrument 1
(`build_cbnk_instruments(2, kit_keys={1: 4})`, type 0x6002), and whose one sequence selects
instrument 1 from track 0, which is MIDI channel 0. Its output check
(`check_kit_reachable`, with the SF2 and MIDI readers `read_sf2_presets` and
`read_midi_program_changes`) holds the `.mid`'s program change to a preset of the `.sf2`
that plays the kit, and the kit to the GM percussion bank as well. On a build that wrote the
kit only to bank 128 the program change asked for a melodic preset that did not exist, and a
player such as FluidSynth fell back to instrument 0.

The `standalone-*` fixtures are not archives: each is one child file given
to caesar alone (`ext` in the case row is its name suffix; main routes by the
file's magic, never its name, and `ExtractChild` in `src/Standalone.cpp` does the
rest). They carry an output check (`check`, run once the exit code and marker
pass: it reads what landed under `-o`), as do many archive fixtures (the name
collision and unsafe-name ones, and the playable ones such as
`bank-note-flags-without-volume`). The checks for a wave
archive and a group look for files of each type under the folder named for the
input, not for the names the archive format gives the files inside.
`standalone-cwav-ima` is the one that pins bytes: a codec-3 wave (`build_cwav_ima(IMA_CODES)`) whose
codes visit all 89 step sizes, every index adjustment and both predictor rails,
converted and compared with `IMA_EXPECTED_PCM`, a literal that came from
`vgmstream-cli -i` (r2023) on the same file and equals a textbook reference
decoder, so it does not move with caesar's decoder. Changing any one step size or
adjustment by one, or the nibble order, the predictor clamp, the `step/8` term or
the starting step index, fails it (the mutation run is in docs/HISTORY.md, #59).
To change the codes or the rate, regenerate the literal the same way: build the
file, decode it with vgmstream, cross-check against a reference, paste the hex.
`standalone-cwar`, `-cbnk-empty` and the sequence fixtures check that each format
converts; a loose `.bcseq` carries labels, so `-cseq` (one label) expects the
`.mid` the label names under the folder named for the input, `-cseq-no-labels`
(an empty label table) keeps the single `.mid` beside the file, and
`-cseq-two-entries` writes one `.mid` per label with each entry starting on its
own note (`read_first_midi_note` walks enough SMF -- delta times, running
status, meta and sysex -- to tell two first notes apart without a third-party
reader), `-cseq-case-collision` (labels differing only in case) writes both
entries with the later one suffixed, and `-cseq-label-refused` (a label too long
for a file name) fails the input instead of reporting success;
`-cbnk-samples` that a bank naming samples is refused (nonzero exit, no `.sf2`);
`-cgrp` that a loose group extracts its waves and sequence, converts a bank that
names no sample, and writes a bank that names one out unconverted and says so in
the default notice; `-cwav-adpcm-offset-outside` that a damaged loose wave stops at
the bounds check. All of them fail on a build without the loose-file route.

The `seq-*` fixtures are loose `.bcseq` files whose commands are written inline
(`cseq_note`, `cseq_rest`, `cseq_padded`) and whose check (`check_midi_events`, with
`read_midi_events`) reads the `.mid` back as events: the exact notes (channel, key,
velocity, start and end tick) and the events of the controllers it names, each on the
channel the expectation gives. `seq-counted-loop-*` also read where the track's timing
ends (`check_midi_track_end`, with `read_midi_track_ends`: the end-of-track meta event
of the first track chunk, which says the conversion stopped there and not only that no
note is left). They hold the sequence commands that decide what a `.mid`
says about a track's notes:

- velocity range (`0xB3`, a velocity scaled by range/127; one that changes under a tie
  must not split the tie's segment; one that scales a velocity to 0 leaves the note out
  and reports it);
- counted loops (`0xD4` loop start, `0xFC` loop end): a count of 0 never ends on
  hardware -- the `0xFC` is the track's whole-song loop point -- so the track ends
  there (`seq-counted-loop-forever`: the note inside the body is written, the one after
  the `0xFC` -- which is how the next entry's code looks in a shared bank -- is not, the
  track's end timing stops at the `0xFC`, the loop commands still come out as the
  EMIDI pair CC116/CC117, and the span carries the `loopStart`/`loopEnd` markers a
  jump-back loop gets). A nonzero count is unchanged (`seq-counted-loop-finite`): the
  loop is written once with its markers and the code after it plays. A conditional
  jump the walk did not take decides the rest. One that goes to the code after the
  `0xFC` is the loop's exit, which the console takes once its condition comes true,
  so it is taken once and that code is written (`seq-counted-loop-forever-exit`: the
  note after the loop is there and the track ends at its Fin, with no loop span).
  One that lands inside the loop is a branch of the body, so the track ends at the
  `0xFC` with the body written once (`seq-counted-loop-forever-branch`: taking it
  as an exit wrote the end of the body twice and stretched the loop span). One that
  goes past the `0xFC` to a second variant of the body, which ends in a `0xFC` of
  its own, is not a way out either (`seq-counted-loop-forever-variant`: one variant
  is written, not both). And a loop whose body is only a rest, which is how a track
  waits out the rest of a song, ends the track without a loop span
  (`seq-counted-loop-forever-idle`: `CC116`/`CC117` are there, the
  `loopStart`/`loopEnd` markers are not);
- track mute (`0xDD`): one fixture per mode, 1 to 4, plus mode 2 over a held tie. Mode 3
  also expects All Sound Off (CC120), but only while a note has started since the track's
  channels were last released, so there is one fixture for a mode 3 after a mode 2 and
  one after a tie edge and mono on, where none is written. One fixture runs the mode 3 on
  track 9, which is moved off the GM drum channel, to pin the All Sound Off to the channel
  it moved to;
- the envelope reset (`0xFB`): the controllers it moved go back to 64, held to the value
  on the wire and not the argument;
- the release of a note the track did not wait for, at its Fin (`seq-fin-release`), at
  either edge of a tie command (`seq-release-at-tie-edge`, which includes a tie off while
  the tie is already off) and where mono turns on and not where it turns off
  (`seq-release-at-mono-on`, with `-tie` for a held tie).

Each fails on a build without its rule, except six that pass on a build lacking the
feature they sit beside, by design: `seq-fin-release` (the Fin rule was already in),
`seq-mute-mode-4` (a value of 4 or more must not mute, which a build that mutes nothing
passes; it is the guard against reading the mode as a boolean), `seq-tie-velocity-range`
(it guards against a velocity-range implementation that splits ties, which a build
without `0xB3` also passes), `seq-mute-mode-3-track9` (a regression guard: the All
Sound Off was already written on the channel the track was moved to, and this fixture
holds it there; it passes on `400d07a`, before the fixture existed),
`seq-counted-loop-finite` (a regression guard: a nonzero count must pass through
untouched, which a build that walks past every `0xFC` also passes) and
`seq-counted-loop-forever-exit` (a regression guard: the code after the loop must
still be written, which a build that walks past every `0xFC` also does; it fails on
a build that ends the track at every count-0 `0xFC`).

More (`standalone-*-over-its-own-*`, `-name-collision`, `-is-another-input`,
`-is-a-hard-link-of-the-input`, `-folder-is-an-input`, `-archive-over-a-loose-input`,
`-loose-input-then-the-archive-over-it`) give caesar several inputs in one run, or an
input inside the output folder (a case's `inputs` instead of `build`; the run's `-o`
is the case directory's `out/`, which starts empty every time). Each is a refusal
that must leave the file already on disk as it was: a wave archive named `0.bcwav`
or a group named `SEQ_7.bcseq` inside its own output folder would have its first
wave or its sequence written over it; two waves or wave archives of one name from
different folders both want the same output; a wave's `.wav` would land on another
input of the run, or is a hard link to the input itself; a wave archive with no
extension would be extracted into a folder that is its own file; an archive's wave
0 would be dumped over a loose input at that path, whichever of the two comes first.
Each must exit 1 with a `refusing to write` line (the refusal's own text, not the
generic `MESSAGE`), and the check then reads the file back (the first input's
output, or the input itself, unchanged). Without the refusals every one of them
reports success, or fails some other way, with the file destroyed. The hard-link
case needs the file system to link; where `os.link` fails the case prints `SKIP`
and the run's totals say so, which means that case was not checked there.

Fifteen fixtures (`direct-wsd-*`, `group-wsd-*`) use a fifth base, built by
`build_wsd_archive` (and `build_wave_sound_archive` for the common shapes): a wave archive
(one PCM8 wave) and a wave sound file (`build_cwsd`: one wave sound that plays wave 0, laid
out the way the corpus lays one out), plus the one sound record, called "A", that names it.
A wave sound failing is one file's notice, never the archive's: those fixtures exit 0 and say
what the archive still wrote (their marker is only that the run said something; the files
prove the behaviour). Every run starts from an empty output folder, so `--keep` cannot hand
a later run a file an earlier one left. A fixture can therefore also name `files`
(paths under its own output folder that must exist), `absent` (paths that must not) and
`contains` (a file that must hold given bytes), which is how the harness checks that
an exit 0 still wrote the rest.

- `direct-wsd-control` converts completely: `Csar::Export` finds the file from the record,
  converts it after the walk, and writes `WSD_1/A.wav`, so the marker is that file's name in
  the stdout echo, and `caesar-roundtrip --verify` must report the one BCWSD matched.
  `direct-wsd-gap-roundtrip` puts four non-zero bytes in the alignment padding no field
  accounts for: the round-trip must still match, which only holds if `Cwsd::Parse` retains the
  run and `Cwsd::Serialize` lays it back. `direct-wsd-note-fields-roundtrip` gives the note
  info all five of its optional fields (original key, volume, pan, pitch, an ADSHR
  reference), which no note in the corpus has, so the round-trip is the only thing that
  checks Serialize writes them in the order Parse read them.
- `direct-wsd-unknown-flags` (a flag bit the parser has no field for) and
  `direct-wsd-table-count-past-end` (0x7FFFFFFF entries in the wave-id table, refused by the
  reader's bounds check) are the two ways a file is unreadable: the notice is `wave sound
  files that could not be read`, the raw `.bcwsd` dump stays, no wave sound is written, and
  the wave archive's wave and the `.log` are. `direct-wsd-orphan-past-end` is a FILE-table
  entry no record names that starts with CWSD and declares a length 256 MiB past the archive
  (a notice, not dumped, the real wave sound beside it written), and
  `direct-wsd-record-names-other-file` is a sound record naming the wave archive (a notice;
  the CWSD no record names is still converted, under its index).
- `group-wsd-*` (the same builder with a group): the wave archive and the wave sound file sit
  in a group, the sound file listed AHEAD of the wave archive it plays, so only a conversion
  made once the group's table is complete finds the wave. `group-wsd-control` is that base
  (exit 0, `A.wav` written). `group-wsd-variants` lists two different files under the one file
  id (they differ in a padding byte; in the corpus a game's groups each carry their own copy
  of a shared sound file, naming their own wave archive): both are converted, the second into
  `WSD_2_2`. `group-wsd-identical-repeat` lists the same file twice: converted once (no
  `WSD_2_2`). `group-wsd-past-end` has a group's CWSD declaring a length past the group (a
  notice; the group's other CWSD and its wave archive are written).
- `group-wsd-war-in-later-group`: a group's wave sound file plays a wave archive only a later
  group stores, which that first group's table cannot resolve when it ends; the wave sound
  waits for the last pass and resolves against the finished table (`WSD_4/A.wav` holds the
  later group's samples). `direct-wsd-copy-beside-group-copy`: the archive embeds a wave sound
  file and a group holds a byte-identical copy; they are different files resolving against
  different tables, so both are converted (`WSD_0` and `WSD_0_2`).
- `group-wsd-own-war` is the resolution fixture: two groups each hold the SAME wave sound
  file and their OWN wave archive under one file id with different samples, and each group's
  wave sound must play its own (`WSD_4/A.wav` holds the first group's samples,
  `WSD_4_2/A.wav` the second's). A wave sound converted after the whole walk would find only
  the last group's copy. `direct-wsd-war-in-later-group` is its counterpart: the archive's own
  wave sound file plays a wave archive that only a later group holds, and still resolves.

The `*-symbol-*` fixtures (except `bank-symbol-index-out-of-range`) and `warc-fallback-collision` use a sixth base, built by `build_named_archive`: an archive
whose INFO records carry symbols the fixture picks (wave archives of different waves, empty
banks, a bank record whose file lives in an extra group, a sequence record whose file lives
in an extra group, groups), each record with its own
file id. They check the one thing the output names must do whatever the symbols are: every
record's output is written, inside the archive's folder. The checks count files and decode
waves; they never look at what a file is called. `warc-symbol-dotdot`,
`bank-symbol-dotdot` and `group-bank-symbol-dotdot` give a record the symbol `..`, which
used to make the folder above the archive's own the destination (the case's `-o` folder
must then hold nothing but the archive's folder; the group-bank one goes through the name
table a group names its files from). `warc-symbol-collision`, `bank-symbol-collision`,
`group-bank-symbol-collision` and `group-symbol-collision` give three or two different
records one symbol (once in another case, which Windows folds onto it): each used to
overwrite the one before, so only one folder, one `.sf2` or one `.bcgrp` was left.
`warc-fallback-collision` pairs a direct wave archive whose symbol is literally `WARC_5`
with a group holding an unnamed wave archive of file id 5: the group's numeric fallback
name never took part in the collision pass, so it landed on the same folder and the
group's later write replaced the archive's `.bcwar` (both must survive). Its counterpart
`group-warc-symbol-collision` gives a group-held wave archive (no file of its own in the
archive's FILE table) and a direct one the same symbol: the group still writes its wave
archive, so both must take part in the collision pass and both sets of waves survive.
`group-warc-takes-bank-symbol` (#72) gives a bank record and a direct wave archive the
same symbol and puts a wave archive in a group under the bank's file id: the name table a
group names its files from was keyed by file id alone and was filled bank over wave
archive, so the group's wave archive took the bank's symbol and its later write replaced
the direct wave archive's `.bcwar` (both wave sets must survive — the group's under its
numeric fallback, while the group-resident bank of the other group keeps the bank's
symbol, which is the name its own kind's record chose). `group-seq-symbol-collision`
gives two group-resident sequences one INFO symbol: a group sequence writes
`<name>.bcseq` straight into the archive's folder and its `.mid` beside it, and nothing
claimed the name (the claimed-name suffixing lived in the archive's own sequence pass,
and `SEQ` is not one of the kinds the group's fallback check knows), so the second
entry's files replaced the first's; both `.mid` must be written, each starting on its own
note (`read_first_midi_note`). `direct-seq-case-collision` gives two sequences the
archive holds itself the symbols `Bgm` and `bgm`: the archive's own pass claimed paths
by exact string, so on Windows and macOS both wrote one `Bgm.mid`; with case-folded
claim keys both `.mid` are written on every system (#81). The case catches the old
behavior only where the file system ignores case (it passed on Linux before the fix).
`bank-symbol-empty` gives two banks an empty symbol, which used to make the bank's folder
the archive's own, both banks writing one loose `.bcbnk` and `.sf2`.
`bank-symbol-reserved-device` (CON, NUL, COM1, aux.x) and `bank-symbol-trailing-dot-space`
(`dot.` beside `dot`, `space ` beside `space`) are the two Windows name rules: a device
name is not a file, and a trailing dot or space is dropped, so two banks became one
folder. On Windows the old build stopped with a stream error on both; on a file system
that keeps such names they pass whatever the build does, which is why they are the
weaker pair.

The `refused-write-*` fixtures (#43) are one per place that writes an output file: the
`.log`, a direct wave archive's `.bcwar` and its `.bcwav`, a bank's `.bcbnk`, the `.sf2`, a
direct sequence's `.bcseq`, a group's `.bcgrp`, and what a group dumps (`.bcwar`, `.bcbnk`,
`.bcseq`). Each stands an empty directory at the one path the run has to write a file to
(an `Obstacle` in the case's `inputs`: created, not given to caesar; no file system lets a
file be made over a directory, so it is the same refusal on Windows and POSIX with short
paths) and expects exit 1 with `could not write file` naming that file. The old build
exited 0 having written nothing for all but the `.sf2`, where it stopped with a bare
stream error that named no file. `bank-symbol-non-ascii` (a Japanese bank symbol is the
folder it names) and `bank-symbol-not-utf8` (bytes that are not text become underscores)
pin how a stored symbol becomes a name; `input-path-non-ascii` reads and converts a loose
wave found by a Japanese path, which the old Windows build could not open.

## The crash check

With `--roundtrip` and `--play` every fixture that was written is also given to
`caesar-roundtrip --verify` and `caesar-play --list` (read-only invocations).
The check asserts only that each run ends on its own with an ordinary exit
status: a negative status (a POSIX signal), a status above 255 (a Windows
NTSTATUS such as `0xC0000005`), and a hang past 30 s fail it. Neither tool's
output nor which ordinary status it returned is asserted (apart from the one
`archive damaged` marker `direct-seq-labl-length-past-end` names for
`caesar-roundtrip`) -- `caesar-roundtrip` exits `2` on most damaged archives,
and that is fine -- so the check is about crashes, not diagnostics. `embedded-file-overrun`, `group-file-overrun` and
`group-length-past-end` carry the case that matters: a child whose own length
word names bytes the archive does not hold, which `caesar-roundtrip` has to
report instead of copying or parsing.

On Windows the harness sets the process error mode so that a crashing child
reports its status instead of raising a dialog. A sanitizer build only fails
the check if it aborts with a signal (`ASAN_OPTIONS=abort_on_error=1`); its
default exit status of 1 is an ordinary one.

| Family marker | Printed by | Fixtures |
|---|---|---|
| `INSTEAD GOT` | `ParseContext::Assert` (the `Error` block prints the same line; these four hit `Assert`) | `bad-magic`, `bad-bom`, `wrong-declared-length`, `info-length-overrun` |
| `archive damaged` | `ParseContext::CheckBounds` | `info-offset-outside`, `truncated-header`, `strg-string-overrun`, `strg-first-offset-outside`, `file-offset-outside`, `bank-info-placement-past-end`, `embedded-file-overrun`, `group-file-overrun`, `group-length-past-end`, `direct-war-wave-past-end`, `direct-adpcm-odd-sample-past-end`, `direct-seq-labl-length-past-end` |
| `archive damaged` | `Cseq::Parse` (the label total) | `direct-seq-labels-share-a-record` |
| `EXPECTED A valid chunk type` / `... file type` | `ParseContext::Error` (enum default arm) | `unknown-info-chunk-id`, `unknown-file-record-type` |
| `could not open or read file` | `ParseContext::RequireOpen` | `empty-file`, `missing-file` |

No `Csar` code path compares a section's declared length with the file size: a
header length that overruns the file consistently with its block is not caught
at all (a sequence's own two sections are held to its buffer, see above).
`info-length-overrun` therefore trips a different check, the `Assert` that the
header's INFO length equals the INFO block's own length word. The
`archive damaged` length overruns are a STRG string length, an embedded
file's own length word, a group's own length word, and (inside a group) a wave
archive's own length word;
`direct-war-wave-past-end` is the one position fault, a read that starts past
its own object's end, and `direct-adpcm-odd-sample-past-end` is the same fault
reached by a decoder's own read rather than by a record.

## Relation to `tools/diag-goldens`

`tools/diag-goldens` is byte-exact (stderr, stdout, exit, `.log`) against
mutated copies of private corpus archives and runs only on the dev machine.
This check asserts only exit code and family, uses no corpus, and runs in CI.
Use `diag-goldens` for "did the diagnostic text change"; use this for "does each
failure mechanism still fail cleanly with the right family".

## Adding a fixture

1. Write a `build_<mechanism>()` function in `diag_smoke.py`. Start from
   `build_archive(...)`, patch the bytes with `put32` (the returned layout dict
   names the offsets worth patching; extend it if you need another), and say in
   a comment which `Csar::Parse` / `Csar::Export` landmark it targets (function
   and landmark, not a line number).
2. Add a `Case(...)` row to `CASES` with the expected exit code and a marker
   regex. Use a family marker the code prints, not a whole message.
   A loose child file (not an archive) also sets `ext`; to look at what it wrote
   under `-o`, give it a `check(out_dir, stem)` that returns None or a reason.
3. Run the script with `-v` against a fresh build and read the fixture's output:
   confirm it failed at the landmark you aimed at, not earlier.
4. Keep it honest: if a fixture exposes a crash or a wrong exit code in caesar,
   do not assert the bad behaviour. File an issue and leave the fixture out
   until caesar is fixed.
