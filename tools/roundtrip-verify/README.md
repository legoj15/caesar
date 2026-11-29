# roundtrip-verify

Corpus fan-out for the `caesar-roundtrip` dev tool: the stage-1 byte-identical
round-trip net. It runs `caesar-roundtrip --verify` over every `.bcsar` in the
corpus, aggregates the per-format match/mismatch/skip tallies, and enforces the
same never-a-false-pass exit contract as `tools/ab-verify`.

This is the companion to ab-verify, not a replacement:

- **ab-verify** proves the *export* path (BCSAR -> MIDI/SF2/WAV) is byte-identical
  old-vs-new. It is the shipped tool's regression net.
- **roundtrip-verify** proves the *serializer* (model -> bytes) reproduces the
  original archive bytes. It is the stage-1 milestone's proof net.

## Status (stage-1 complete, wave children included)

Every deep format serialises byte-identically over the whole corpus, each unit
compared after its source buffer was poisoned (see "Poisoning" below); the
counts are in docs/HISTORY.md (#16, and #6 for BCWSD, the last format to get a
model: no format is opaque any more). A child of unknown magic, a group or wave
record that points outside its own container, or any span past the archive is
damage and holds the exit (exit 2). Regions the models do not name are written as
zero, which holds over the corpus; a nonzero one shows as a MISMATCH, never a pass
(BCBNK and BCWSD retain such runs outright, as gap spans, instead).

The wave formats never re-encode: CWAV's DSP-ADPCM and IMA-ADPCM payloads (and
the wave and group archives' FILE payloads, and the group's INFX chunk) are
copied from a span the model owns, while the headers, INFO tables and offsets
are rebuilt from typed fields. The earlier claim that waves "cannot round-trip"
only ever applied to re-encoding from decoded PCM.

## Poisoning

A serializer that copies through "bytes it did not change" makes any unmodified
file round-trip trivially. So for every unit the exe parses the model over a
private copy of the child's bytes, lets the model take the owned spans its
`Serialize` reads (`RetainSpans`), overwrites that copy with its own bitwise
complement (every byte then differs from the original), and only then calls
`Serialize`. The compare is against the saved original. A `Serialize` that reads
the buffer it was parsed from gets the poison and fails. The BCSAR container is
the archive buffer itself, so it is verified last. The converter never calls
`RetainSpans` (it does not serialize), so its memory use is unchanged.

Each `VERIFY` line carries `poisoned=<n>`; `n` must equal matched + mismatched
for every format, and this script refuses a verdict (exit 2, "NOT PROVEN") where
it does not (exit 1 instead when the run also has a mismatch), so a harness regression that silently skipped the poison cannot
read as a pass. `-SelfTest` also runs a control serialiser that returns its
input: it must match unpoisoned and must not once poisoned.

## Usage

```powershell
# Build the dev exe first (from a VS dev prompt):
cmake --build build --config Release        # produces build/Release/caesar-roundtrip.exe

# Verify the whole corpus:
tools\roundtrip-verify\roundtrip-verify.ps1

# Prove the harness plumbing before trusting a verdict:
tools\roundtrip-verify\roundtrip-verify.ps1 -SelfTest

# One game:
tools\roundtrip-verify\roundtrip-verify.ps1 -Filter '*Fates*'
```

Key parameters: `-Exe` (default `build\Release\caesar-roundtrip.exe`),
`-CorpusRoot`, `-Jobs`, `-Filter`, `-OutDir` (report + `mismatches.tsv`),
`-AllowStaleExe` (skip the "exe older than its sources" guard - named for what it
lets through).

## Exit codes

| code | meaning |
|------|---------|
| 0 | every format present (BCSEQ/BCBNK/BCWAR/BCWAV/BCWSD/BCGRP/BCSAR) re-serialised byte-identically over a poisoned source |
| 1 | at least one child mismatched (see `mismatches.tsv`) |
| 2 | a deep format failed to re-serialise, a record is damaged (DAMAGED line), a compared unit escaped the poison, or nothing was verifiable - **never read as a pass** |

## What the exe does per archive

`caesar-roundtrip --verify <archive>` parses the archive (read-only: no output
files, no directories), enumerates every embedded child - BCSEQ / BCBNK / BCWAR /
BCWAV / BCWSD / BCGRP, the waves inside every wave archive, plus the
BCSAR container itself, recursing into embedded groups and de-duplicating by
archive offset. For each it **copies the source span out**, re-serialises the
child over a poisoned source, and compares against that copy. Its own exit is `0`
(every format matched) / `1` mismatch / `2` a format failed to re-serialise, a
record is damaged, or nothing verifiable.

The exe also carries the two one-time stage-1 gate scans, run per archive, and a
survey of the wave sound files:

```powershell
build\Release\caesar-roundtrip.exe --scan-varlen <archive>   # VarLen canonicality
build\Release\caesar-roundtrip.exe --scan-gaps   <archive>   # FILE-section gap zero-fill
build\Release\caesar-roundtrip.exe --scan-cwsd   <archive>   # what every BCWSD and wave sound record holds
```

whose corpus verdicts are recorded in `docs/HISTORY.md` (stage-1 commit 0; #6 for
the CWSD survey).

## Discipline (mirrored from ab-verify)

- A single `Stop-RtHarness` funnel for every fatal path, and a `trap` so no
  unhandled error is ever mistaken for "no mismatches".
- An AST-derived shadowed-helper guard (the `man`-alias trap).
- A stale-exe guard: a source the binary is built from (or a CMake file) newer
  than the binary stops the run - a stale exe is a false result waiting to
  happen. `src/play` and `src/caesar.cpp` are the other two front ends and are
  not watched.
- A zero-children guard: if the corpus walked nothing, the enumeration is broken
  and a "0 mismatches" verdict is meaningless.
- `-SelfTest`: checks that a real archive exits 0 (every format matched), that a
  missing archive is a harness error, and that the
  verdict aggregation maps 0/1/2 (and a vacuous "0 walked" run, or a unit that
  escaped the poison, -> 2) exactly. It also carries the **byte-flip proof**: the
  exe's `--selftest` re-serialises the first serialisable BCSEQ, BCBNK, BCWAR,
  BCWAV, BCWSD and BCGRP child plus the BCSAR container (each over a poisoned source),
  asserts each reproduces the source span, then flips one output byte and requires
  the compare to catch it - a harness that has never caught a planted diff must not
  be trusted with a clean verdict - and the **poison proof** described above.
