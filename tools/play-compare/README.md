# play-compare

Two scripts that compare an old and a new `caesar-play` build on real archives,
and one that compares the player with the console.

The first two are for the question the render goldens cannot answer: *what did
this change do, and to how much of the corpus?* The goldens say eight renders
moved or did not; these say which notes and which sounds, and by how much. Both
take two executables. Keep the "before" one by copying
`build\Release\caesar-play.exe` aside before you rebuild.

The third, `tap_compare.py`, is for the other question: *is the player right?*
It reads a DSP-tap capture of the console playing a sequence and pairs every
note the player predicts with what the console's DSP was told.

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

## What they found (2026-11-26)

- A one-shot wave was sized from the note's base pitch while it was rendered
  at the modulated pitch: 336 of Kirby's 2,201 sounds changed when that was
  fixed, most of them `silence-only`, 74 with a cut tail restored.
- Note lengths were fixed at the tempo of their note-on: across 276,370 notes
  no note-on moved when lengths went onto the tick grid, and 301 note ends
  moved by more than a frame, each a tempo change or a damper hold.
