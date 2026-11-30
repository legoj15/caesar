# play-compare

Two scripts that compare an old and a new `caesar-play` build on real archives,
one that compares the player with the console, two that check the converter's
MIDI against what the player schedules, and one that counts whether a drum kit
reaches its preset (`kit_census.py`, below).

The first two are for the question the render goldens cannot answer: *what did
this change do, and to how much of the corpus?* The goldens say which pinned renders
moved or did not; these say which notes and which sounds, and by how much. Both
take two executables. Keep the "before" one by copying
`build\Release\caesar-play.exe` aside before you rebuild.

The third, `tap_compare.py`, is for the other question: *is the player right?*
It reads a DSP-tap capture of the console playing a sequence and pairs every
note the player predicts with what the console's DSP was told.

The fourth, `mid_trace_compare.py`, turns the player on the converter's own
output, which is how a conversion bug is told apart from a playback bug. The
fifth, `zero_length_check.py`, is the same comparison on six small archives it
builds itself, so it needs no corpus. The sixth, `loop_check.py`, checks how the
player runs loops (counted repeats and `--loops`), again on archives it builds.

## trace_compare.py: did notes move, or only end elsewhere?

    python tools/play-compare/trace_compare.py OLD.exe NEW.exe ARCHIVE [ARCHIVE ...] [--out FILE] [--top N]

Runs `--trace` (no audio, fast: a few minutes for four large archives) and
pairs the rows by position. Read the summary line of each archive:

- **other columns differ in N rows**: N notes changed something other than
  their gate: start time, pitch, zone, envelope, track state. For a change that
  should only move note ends this must be 0.
- **gate only: within a frame / beyond a frame**: how far note ends moved. One
  frame is 160 samples, 4.889 ms. The rows beyond a frame are listed, largest
  first; each needs an explanation (a tempo change under the note, a damper
  hold, a release by `Fin`).
- **timed notes with gate 0 only in the new build**: notes that are now
  released before their first envelope update, which is silence.
- **ROW COUNT DIFFERS**: the builds schedule different notes (a track that now
  parks, a mask that drops a track). Everything after the first inserted row is
  misaligned; narrow it down with `--trace ARCHIVE --seq NAME` by hand.

## render_compare.py: does the audio differ, and how?

    python tools/play-compare/render_compare.py OLD.exe NEW.exe ARCHIVE [--seq I ...] [--jobs N] [--max-seconds N] [--out FILE]

Renders every sequence (or the `--seq` indices) with both builds. Each pair is
one of: `identical`; `silence-only` (same audio, one file has more trailing
silence: not an audible change); `tail` (same audio, one file continues with
sound); `differs` (the audio itself differs, from the reported time).

It is slow on a large archive, because each render reloads the archive: Kirby:
Planet Robobot's 2,201 sequences took about an hour at 16 jobs. Start with a
small archive, or pass `--seq` for the sounds `trace_compare.py` pointed at.
Non-identical pairs are printed as they finish, so a run can be cut short.

## tap_compare.py: does the console do what the player predicts?

    caesar-play --trace ARCHIVE --seq NAME > trace.tsv
    python tools/play-compare/tap_compare.py trace.tsv CAPTURE.dsptap [--out FILE]

`CAPTURE.dsptap` is a dump from `tools/dsp-tap` of the console playing that
sequence (arm, play one pass, disarm; see that tool's README). The clocks are
aligned on the first note, then each predicted note is paired with the nearest
captured voice start. Per note the report gives the onset error, the time at
full level against the predicted gate, what followed the gate (a release tail
with its slope in dB per audio frame, or nothing: a cut), the DSP rate at the
start, and the two lane gains against the pan and velocity laws. The summary
lines are the ones to read first:

- **paired N of N**, and **predicted but absent**: a predicted note the console
  never started.
- **started silent on the console**: voices started with every gain at zero. A
  note released in the audio frame it began does this; the row numbers say
  which.
- **release byte B: captured X dB/frame, player's law Y**: the envelope's
  release rate as the console applied it, beside the player's.
- **rising start**: a slow attack; its first levels are listed frame by frame.
- **captured within the pass but not predicted**: the console sounded something
  the model does not. On a battery this should be 0. If it is in the thousands
  the capture is of a different track than the trace.

Before arming a capture, read the highlighted track title on the console's
screen. A capture of the wrong track pairs by accident and reports nonsense.

## mid_trace_compare.py: does the converter write the notes the player plays?

    python tools/play-compare/mid_trace_compare.py --caesar CAESAR.exe --play PLAY.exe [ARCHIVE ...] [--list FILE] [--jobs N] [--work DIR] [--out FILE] [--tsv FILE] [--top N]
    python tools/play-compare/mid_trace_compare.py --mid-dir OUT --trace TRACE.tsv [--out FILE] [--tsv FILE] [--top N]

`caesar` writes one `.mid` per sequence and `caesar-play --trace` prints every
note its sequence VM schedules; the player is the reference. The first form
runs both executables itself, on the archives named and on those listed one
per line in `--list`, `--jobs` of them at a time (a `--work` directory given is
kept; the default temporary one is removed). The second compares an existing
converter output directory with an existing trace.

The player runs a counted loop (`0xD4` loop start, `0xFC` loop end) its count
of times, and the converter does not unroll it: it writes the body once, with
EMIDI loop markers that carry the count. So the player is run with
`--trace --no-counted-repeats` (the first form adds the flag itself; for the
second, make `TRACE.tsv` with it), which schedules each loop body once, as the
converter's `.mid` has it. Without the flag 1,115 of the 38,507 sequences of the
65 archives whose schedule changes would move verdict (2026-11-29, measured
before the converter's count-0 change): 529 `match` to `fewer`, 211 `more` to
`fewer`, 166 `match` to `more`, 109 `more` to `differs`, 99 `match` to `differs`,
1 `match` to `extra`. The moves to `more` came from loops that never end
(count 0): the player ended the track at their `0xFC` and the converter still
wrote the code after it. Since #76 the converter ends the track there too, and
with the flag so does the player, so the two agree at such a loop: over the 93
archives 274 sequences moved to `match` and none left it (2026-11-30; 31,122
match, 3 differs, 3,344 more, 192 extra of 34,661 compared). They still part
where the converter takes a loop's conditional exit once, which the player
never does; such a sequence reads `more`.

A sequence is paired with its `.mid` through its name, its start offset and
the bank it binds to, which is the folder the converter writes it into; the
trace's `# seq` summary lines carry all three, so a sequence that schedules no
note at all is still compared. Where the converter had to tell two entries of
one name apart (`name_0x<start>`), the tool pairs only what is unambiguous and
reports the rest as `unpaired`. Both sides are reduced to a multiset of
(track, tick, key), dropped notes included, since the converter writes those
too. Then, per track that has notes on either side:

- **same**: the two multisets for that track are equal.
- **missing**: the trace has notes on the track, the `.mid` has none.
- **extra**: the `.mid` has notes on the track, the trace has none.
- **shifted**: the same notes at the same spacing but starting elsewhere; the
  number is the `.mid`'s first tick minus the trace's, so negative means the
  `.mid` plays the track early.
- **fewer**: every note of the `.mid` is in the trace, which has more.
- **more**: every note of the trace is in the `.mid`, which has more. Usually
  a tied voice: the player schedules one note and retunes it, where a `.mid`
  needs one note per pitch (Kirby's sound effects do this by the hundred). A
  branch gated on a game variable shows up here too, since the converter
  writes what a sequence *can* play. Neither is a defect by itself.
- **differs**: each side has notes the other lacks; both counts are printed.

A sequence's verdict is the first of missing, shifted, differs, fewer, more,
extra that any of its tracks has, in that order; `match` when every track is
same. `untraced` means the player could not resolve the sequence, and an
archive the player has no sequence for is reported as skipped. The summary
block is the one to read first: verdict counts, the sequences not compared and
why, the notes on each side, and the `.mid` files no sequence was paired with.
`--tsv` writes one row per sequence for diffing two runs of the tool, which is
how a converter change is judged: run it with the old and the new `caesar.exe`
and compare the verdict columns.

## zero_length_check.py: does the converter wait for a zero-length note?

    python tools/play-compare/zero_length_check.py --caesar CAESAR.exe --play PLAY.exe [--keep DIR] [-v]

With note-wait on, a note of length 0 holds its track until every sound the
track started has ended; the converter measures that with the player's own
voice model. This check builds six archives with the builders of
`tools/diag-smoke` (a bank of one-shot and looped PCM8 waves of known length),
converts and traces each through `mid_trace_compare.py`'s functions, and
passes a case when the `.mid` puts every note on the track and tick the player
schedules it on, and writes the zero-length note with the length the player
gives it (to the release, here the Fin; to the end of the sequence and at
least four beats for a looped wave nothing releases; for a tied note, the
player's own gate):

- **a**: note-wait on, a zero-length note on a one-shot, then a timed note;
- **b**: the same with note-wait off;
- **c**: track 0 parks on a zero-length note while track 1, opened first, plays on;
- **d**: track 0 parks for good on a looped wave while track 1 plays and ends;
- **e**: tie on, a zero-length note on a one-shot, then Fin;
- **f**: tie on, a zero-length note on a looped wave in an endless loop (these
  two are the shape of the two sequences #61 found silent in the `.mid`: a
  tie region closed at its own start was dropped before the voice model gave
  it a length);
- **g**: a bank select (`0xB6 1`) on a sound with two bank slots, in an archive
  of three banks: the player's trace and the `.mid` follow the bank of slot 1
  (a longer wave), not the archive's bank 1, so the note after a zero-length
  note starts when the longer wave ends;
- **h**: `0xB6 2` on that sound, past its two slots: the player drops the note
  and the `.mid` still carries it.

Exit 0 when every case passes, 1 when one fails, 2 when it could not run.
It needs no game data, so it is the check to hand to someone without the corpus.

## kit_census.py: does a drum kit reach its preset?

    python tools/play-compare/kit_census.py --caesar CAESAR.exe [ARCHIVE ...] [--jobs N] [--work DIR] [--json FILE]

A drum kit is selected by a sequence's program change like any instrument, by
its flat index, and the `.sf2` beside the `.mid` has to carry a preset at the
(bank, program) the `.mid` writes that plays it. The tool converts every
archive (the corpus when none is named), reads each `.mid`'s program changes,
the `.sf2` beside it and the `.bcbnk` that says which instruments are kits, and
counts the program changes that select a kit: off channel 9 and on it, and how
many of each land on a preset that plays the kit ("reached"; on channel 9 also
through bank 128, where a player that forces the drum channel looks). Run it
with the old and the new `caesar.exe` to judge a change to where kits are
written. The synthetic form of the same check is
`kit-program-change-off-the-drum-channel` in `tools/diag-smoke`.

## loop_check.py: does the player run loops the way it should?

    python tools/play-compare/loop_check.py --play PLAY [--keep DIR] [-v]

The player runs a counted loop (`0xD4` loop start with a count, `0xFC` loop end)
its count of times, a count of 0 meaning forever, and `--loops <n>` makes each
track take its whole-song loop point n times before it ends there. A track's
whole-song loop point is an unconditional jump back into code it has already
run, or the `0xFC` of a loop whose count is 0. The count is the track's own, so
two tracks that loop over different lengths each repeat their own length, and
with n a looping track plays its body n + 1 times (the first pass and n
repeats). This check builds small archives (the builders of `tools/diag-smoke`,
the bank of `zero_length_check.py`), traces each with `caesar-play --trace` and
asserts the track, tick and key of every note, so it needs no corpus: a counted
loop of 3, nested loops, a count-0 loop with and without `--loops`, a jump back
with `--loops 2` (it must end, not run to the cap), `--loops 0` as the default,
two tracks of different lengths, a counted loop inside a whole-song loop, a jump
forward and an `[If]` jump forward over code an earlier iteration or pass ran
(each must be taken again, not read as a jump back), the same for code past the
loop's own end that an iteration or pass jumped to (a pass forgets everything it
reached, not only what lies between the loop's two ends), a loop in a subroutine, a
return out of a loop, a loop whose count is a variable (a negative one is 0, forever;
past 255 is 255), a track opened again (it starts its routine with its own budget),
a nest of 255 x 255 loops bigger than the per-track execution budget (it must
finish), a thousand passes of a body that takes no time (the per-track ceiling must end
it; this is the longest case, about 30 s), and `--no-counted-repeats`. Exit 0 when
every case passes, 1 when one fails, 2 when it could not run.

## What they found (2026-11-26)

- A one-shot wave was sized from the note's base pitch while it was rendered
  at the modulated pitch: 336 of Kirby's 2,201 sounds changed when that was
  fixed, most of them `silence-only`, 74 with a cut tail restored.
- Note lengths were fixed at the tempo of their note-on: across 276,370 notes
  no note-on moved when lengths went onto the tick grid, and 301 note ends
  moved by more than a frame, each a tempo change or a damper hold.
