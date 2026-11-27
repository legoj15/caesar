# diag-smoke — corpus-free smoke check of malformed-input diagnostics

`diag_smoke.py` writes small synthetic `.bcsar` files from scratch (nothing is
committed, nothing is game data), runs the built `caesar` on each, and asserts
only the exit code and the diagnostic family marker. It needs Python 3.9+ and
the standard library, and runs anywhere a `caesar` binary does, so it is wired
into the public three-OS CI (`.github/workflows/build.yml`, after the usage
smoke step).

```
python tools/diag-smoke/diag_smoke.py --caesar <caesar binary> [--keep <dir>] [-v]
```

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
they name, before the stub is parsed. Every fixture other than the four
controls (`control`, `group-control`, `group-warc-id-collision`,
`direct-war-control`) must exit exactly 1 (never a crash) and print its marker.

Three fixtures (`group-*`) use a third base: the archive's one internal file is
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
against the group after the collision.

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

| Family marker | Printed by | Fixtures |
|---|---|---|
| `INSTEAD GOT` | `ParseContext::Assert` (the `Error` block prints the same line; these four hit `Assert`) | `bad-magic`, `bad-bom`, `wrong-declared-length`, `info-length-overrun` |
| `archive damaged` | `ParseContext::CheckBounds` | `info-offset-outside`, `truncated-header`, `strg-string-overrun`, `embedded-file-overrun`, `group-file-overrun`, `direct-war-wave-past-end` |
| `EXPECTED A valid chunk type` / `... file type` | `ParseContext::Error` (enum default arm) | `unknown-info-chunk-id`, `unknown-file-record-type` |
| `could not open or read file` | `ParseContext::RequireOpen` | `empty-file`, `missing-file` |

No code path compares a section's declared length with the file size: a header
length that overruns the file consistently with its block is not caught at all.
`info-length-overrun` therefore trips a different check, the `Assert` that the
header's INFO length equals the INFO block's own length word. The
`archive damaged` length overruns are a STRG string length, an embedded
file's own length word, and (inside a group) a wave archive's own length word;
`direct-war-wave-past-end` is the one position fault, a read that starts past
its own object's end.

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
3. Run the script with `-v` against a fresh build and read the fixture's output:
   confirm it failed at the landmark you aimed at, not earlier.
4. Keep it honest: if a fixture exposes a crash or a wrong exit code in caesar,
   do not assert the bad behaviour. File an issue and leave the fixture out
   until caesar is fixed.
