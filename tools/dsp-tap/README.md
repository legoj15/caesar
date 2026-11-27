# dsp-tap — Luma 3GX DSP capture plugin

The **console-capture side** of the analog-free capture program (route-b). A
headless, per-title **3GX game plugin** that runs inside StreetPass Mii Plaza,
reads the live DSP audio shared memory each ~4.889 ms frame, and streams a
tear-free per-voice `SourceConfiguration` + `DspConfiguration` snapshot to an SD
ring/file. The PC-side replay reader feeds that dump to `dsp_oracle` and diffs it
against caesar's stage-2 player — isolating "is the ARM11 runtime model right?"
from "is the DSP model right?" at exactly the stage-2/3 boundary.

> **Status: runs on the console (New 3DS, 2026-11-26).** Armed captures of the
> battery cartridge recorded every frame (17,105 of 17,105, none torn, no ring
> drops), and the decoded voice events match caesar's stage-2 model of the same
> sequence note for note: onsets, note lengths, loop period, pitch ratios,
> velocities. They also settled the pan law and its direction. Capturing does
> not disturb the audio (an analog recording with the tap running matches one
> without it to 0.003 dB). Results and what is still open: DSP-TAP-DESIGN.md §6.
> The plugin waits for the game's DSP, then idles until armed from outside (see
> **Running a capture**); every run leaves a breadcrumb log and can be checked
> on the PC with `dsptap_inspect.py`.
>
> **Reading a dump: every voice slot is a delta.** The game writes only the
> fields it flags in the slot's dirty word; the rest of the slot is stale. Use
> `dsptap_inspect.py --events` (which honours the dirty word), never the raw
> slot bytes.

## Why barebones `.3gx`, not CTRPluginFramework

caesar is **GPLv3**. CTRPluginFramework is **not GPL** — it uses a bespoke,
non-OSI source-availability license that would form a non-GPL licensing island
inside this repo (a GPLv3 "further restriction" problem), and it is pure overkill
(cheat menu / OSD / input) for a headless memory tap. A barebones `.3gx` links
only libctru (permissive, GPL-compatible), keeps the whole repo GPLv3, and is a
few hundred lines. Verdict + reasoning: DSP-TAP-DESIGN.md §1.

## Layout

```
include/dsptap_format.h   the on-disk dump contract (SHARED verbatim with the
                          PC replay reader — the single source of truth)
include/dsp_regions.h     DSP shared-mem region map (MiiPlaza word addresses)
src/main.c                entrypoint (_start), PluginHeader, control state machine
src/tap.c/.h              frame-parity bank pick + seqlock snapshot + probe
src/ring.c/.h             SPSC ring + SD writer thread (never blocks audio)
src/diag.c/.h             breadcrumb log (dsptap.log, one flushed line per event)
dsptap_inspect.py         PC-side dump validator/summariser (stdlib Python)
3gx.ld                    barebones linker script (loader ABI)
dsp-tap.plgInfo           3gxtool metadata (author/title/targets)
Makefile                  OPTIONAL devkitARM build; skips cleanly if absent
```

Nothing here is referenced by caesar's root CMake build or CI — like
`tools/dsp-oracle` keeps teakra out of `caesar_core`, dsp-tap keeps devkitARM out
of the core.

## Build (devkitARM machine only)

```sh
make               # no devkitARM -> prints how to get it and exits 0
make FINAL_SAMPLES=1   # also capture the final mix (route-a confirmed YES; default
                       # off so the first on-console run can A/B the tap's overhead)
make MAX_SECONDS=120 AUTOSTART_SECONDS=30 PROBE_TIMEOUT_MS=300000   # caps/patience
```

Needs devkitPro `3ds-dev` (devkitARM + libctru) and **3gxtool**
([ThePixellizerOSS/3gxtool](https://gitlab.com/thepixellizeross/3gxtool) — C++,
CMake, build-tool only; devkitPro's pacman does not ship it). On the dev VM
(`debian-on-s1`) 3gxtool is already built at `~/caesar-build/3gxtool/build/`
(`git clone --recursive` + `cmake .. && make`). Add it to PATH, then:
Output: `build/dsp-tap.3gx` → install to
`sd:/luma/plugins/0004001000021800/`, enable Plugin Loader in Rosalina.

## Running a capture

The plugin does **not** capture at boot. At process entry it brings up its own
`srv`/`fs` sessions, opens the breadcrumb log, and then **waits** for the game
to load the DSP firmware (the frame counters to move) for up to
`PROBE_TIMEOUT_MS` (default 180 s; the plugin starts before the game has
touched the DSP, so this wait is expected). After a successful probe it idles
until a capture is requested. On a timeout it logs `probe timeout` and stays
parked until a stop condition (`config[0]` or the title exiting) instead of
leaving; if the title starts exiting during the wait it logs `probe abort` and
leaves at once.

- **Armed capture** — create the empty arm file `/luma/staging/dsptap.arm` to
  start, delete it to stop. `/luma/staging/` is the one folder the n3ds-mcp
  file service can both write **and** delete in, which is exactly what a
  start/stop signal needs. While capturing, the *writer* thread (never the
  sampler) checks the arm file every ≥250 ms; the sampler makes no FS call at
  all while sampling. A capture also ends on its record cap
  (`MAX_SECONDS`, default 90 s), on `config[0] != 0` (`stop reason=config`), or
  when the title exits (`stop reason=title`: the capture is abandoned — what
  was still queued is lost and counted in `drop_bytes`; this also happens to a
  capture that had already been stopped and was still writing out); after a cap- or
  openfail-ended capture the plugin waits for the arm file to be gone before
  idling again, so it does not restart at once.
- **Autostart capture** — if `/luma/plugins/0004001000021800/dsptap.autostart`
  exists, exactly one capture runs right after the probe (cap
  `AUTOSTART_SECONDS`, default 20 s, no arm file needed). This is the
  zero-interaction path for a first run.

Each capture recreates `/luma/plugins/0004001000021800/dsptap.bin`. Every run
recreates `/luma/plugins/0004001000021800/dsptap.log` — one flushed line per
event (`start`, `loader connect` then `loader arbiter=1` or
`loader arbiter=0 rc=…`, `probe wait/ok/timeout/abort`, `idle`, `capture
start/stop`, `exit` or `exit reason=title`), so a silent exit, a hang and a
crash are told apart by the last line. The
`capture stop` line carries
`records/missed/rebases/torn/drop_bytes/ring_peak/io_error`: `records` is what
is in the file (for `reason=title`, what had been handed to the file when the
capture was abandoned; the dump may hold that many or fewer), `missed` the
frames the sampler did not see, and `rebases` the
times the game restarted its frame counter (it does when it re-initialises
sound for a scene; that is not a loss).

Validate a dump (and cross-check the log) on the PC:

```sh
python tools/dsp-tap/dsptap_inspect.py sd:/dsptap.bin --log sd:/dsptap.log
python tools/dsp-tap/dsptap_inspect.py --selftest
```

Exit 0 = structurally sound, 1 = parsed but has gaps/torn/dropped records
(everything is still printed), 2 = not a parseable dump.

To see what the voices did, decode the events (dirty fields only, see the note
at the top):

```sh
python tools/dsp-tap/dsptap_inspect.py dsptap.bin --events            # every voice
python tools/dsp-tap/dsptap_inspect.py dsptap.bin --events --source 0
```

Each line is one configuration write: time, voice, and whichever of buffer
(address and length in samples), enable, rate multiplier and the 3x4 gain matrix
rows the game wrote in that frame. Compare with `caesar-play --trace` of the
same sequence.

### The procedure that worked (2026-11-26)

1. Put `dsp-tap.3gx` in `/luma/plugins/0004001000021800/`. The n3ds-mcp file
   service cannot write there (its write lanes are `/luma/staging/` and
   `/luma/titles/` only), so use FTPD on the console for this one file.
2. Rosalina menu: **Plugin Loader: [Enabled]**.
3. Launch Mii Plaza and navigate to the sound to capture. Read `dsptap.log` over
   the file service: it should end in `idle`.
4. Create `/luma/staging/dsptap.arm` (any content), start playback, wait, stop,
   delete the arm file. Leave under 90 s between arming and disarming, or build
   with a larger `MAX_SECONDS`.
5. Read the log's `capture stop` line, then fetch `dsptap.bin` (about 1 MB per
   second of capture; about 270 KB/s over the file service with NTR streaming).
6. Close Mii Plaza from the HOME menu when done, and turn the Plugin Loader off
   again. Closing the title first is always safe. Rebooting from the Luma
   overlay with the title open and a plugin loaded depends on the Luma build:
   on the fork build of 2026-11-27 and later (Rosalina's footer reads
   `v13.5-35e53717` or newer) it works, and on that path the plugin is ended
   with the process and logs no `exit` line; **on the earlier build
   (`f6bdb5b7`) the console hangs and has to be power-cycled.** That hang was
   the loader's, not the plugin's: with the loader off the same reboot always
   completed.

Before arming, read the highlighted track title on the screen. The music
player's list has shifted by a row before, and a capture of the wrong track
still looks like a capture.

## Route-a dependency

`final_samples` capture is gated on the `dsp_oracle` commit-2 route-a spike
(does the firmware write the final mix back to ARM11-visible memory?). Default
**OFF** — the tap captures per-voice + `DspConfiguration` unconditionally; the
final mix is one compile flag away once route-a confirms it. See DSP-TAP-DESIGN.md
§5.

## Per-title note

The plugin is inherently per-title (loader injects it only from the Title-ID
folder). **MiiPlaza (`0004001000021800`) hosts both the capture cartridge and
this tap.**
