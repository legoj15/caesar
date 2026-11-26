# play-compare

Two scripts that compare an old and a new `caesar-play` build on real archives.
They are for the question the render goldens cannot answer: *what did this
change do, and to how much of the corpus?* The goldens say eight renders moved
or did not; these say which notes and which sounds, and by how much.

Both take two executables. Keep the "before" one by copying
`build\Release\caesar-play.exe` aside before you rebuild.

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

## What they found (2026-11-26)

- A one-shot wave was sized from the note's base pitch while it was rendered
  at the modulated pitch: 336 of Kirby's 2,201 sounds changed when that was
  fixed, most of them `silence-only`, 74 with a cut tail restored.
- Note lengths were fixed at the tempo of their note-on: across 276,370 notes
  no note-on moved when lengths went onto the tick grid, and 301 note ends
  moved by more than a frame, each a tempo change or a damper hold.
