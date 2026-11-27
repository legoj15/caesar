# DSP tap — design & license verdict

The console-capture side of the **analog-free capture program** (issues #25
and #26, formerly ROADMAP "Analog-free capture program", sub-points 3–4). A small **Luma 3GX game plugin**
runs inside StreetPass Mii Plaza, copies the live DSP audio shared-memory frame
state to an SD-card ring/file every ~4.889 ms audio frame, and the PC-side
**replay reader** feeds that dump to `dsp_oracle` (route-b) and diffs it against
caesar's stage-2 player output.

This document is the research deliverable: the license verdict, the plugin's
concrete mechanism, the on-disk dump contract, the build story, and exactly what
could not be verified without a devkitARM toolchain or a live console.

> **Status: built and running.** The sources under `src/` build with devkitARM
> and have captured on a New 3DS since 2026-11-26 (section 6, "Verification
> status", has what the first runs changed). What no console run has confirmed
> yet is still marked `VERIFY` in the code.

---

## 1. License verdict — barebones `.3gx`, not CTRPluginFramework

**caesar is GPLv3** (repo-root `LICENSE`, verified — full GNU GPL v3 text).

The ROADMAP flagged this as "check CTRPluginFramework's GPL license vs a
barebones 3gx." That premise turns out to be **factually off in a way that
matters**: **CTRPluginFramework is _not_ GPL.** It ships under a bespoke
source-availability license (thepixellizeross / Nanquitas), whose three
conditions are, in substance:

1. binary-form access to any derived work must not be gated behind a fee;
2. you are exempt from (1) if you provide the derived work's source alongside
   the binary;
3. any copy/modification/distribution of the source must retain that same
   license text.

That is a weak-copyleft, non-OSI, non-standard license. For a GPLv3 project this
is **worse** than a clean permissive dependency, not better:

- GPLv3 §7 forbids adding "further restrictions." A bespoke license with its own
  retention/disclosure terms is a further restriction, so CTRPF-covered source
  is **not relicensable under GPLv3** and cannot be melded into the repo's GPLv3
  license. A CTRPF-based plugin's own source would have to **carry CTRPF's
  license** (condition 3), creating a non-GPL licensing island inside a GPL repo.
- It is not the clean, GPL-compatible quarantine the repo already uses for
  `tools/dsp-oracle/external/teakra` (MIT). Vendoring CTRPF would import a large
  framework under a non-standard license plus its transitive bundled deps.

Two things that are **not** actually problems, to be precise:

- There is **no GPL "combined work" between caesar and the plugin** either way.
  The plugin is a separate ARM binary that links libctru (and, in the rejected
  option, CTRPF) — it never links `caesar_core`. caesar-the-converter and the
  plugin are two programs that never share an address space at build time.
- The **`3gxtool`** packer (and `arm-none-eabi-gcc`) are **build tools**, not
  linked into the plugin. GPL §1 explicitly excludes build tools from
  Corresponding Source, and a tool's license never propagates to its output. So
  `3gxtool`'s own license is irrelevant to the plugin's license (worth a glance
  anyway; it is permissive in practice).

### Recommendation: **build a barebones `.3gx`.** Reasons, in priority order:

1. **License cleanliness.** The whole repo stays GPLv3. The plugin source is
   plain GPLv3 C linking only libctru (permissive, GPL-compatible). No
   non-GPL/non-OSI island, no framework vendoring — it mirrors the discipline the
   repo already applies to teakra.
2. **CTRPF is massive overkill.** Its value is a cheat engine, an on-screen menu,
   input hooks, an OSD, Action-Replay — a headless memory tap uses **none** of
   it. The tap's whole job is: locate DSP RAM, poll a counter, `memcpy` ~5 KB to
   a ring. Pulling in a UI framework to do that is all cost, no benefit.
3. **Smaller, self-contained footprint.** A few hundred lines + one linker script
   + one `.plgInfo`, versus vendoring a framework and its bundled libc/ctrulib.

**Honest cost of the barebones path:** you write the 3GX plumbing yourself — the
linker script (`3gx.ld`), a from-scratch `_start`, your own service init, and
getting `3gxtool` packing right. CTRPF would have handed you that boilerplate.
But it is a one-time cost on a genuinely tiny plugin, and it is exactly the
boilerplate that is well-documented by the loader ABI (below). The first build on
a real devkitARM machine is where this bites; after that it is inert.

The `.3gx` format and loader contract are public and stable (Luma3DS has shipped
the Rosalina plugin loader since ~v10.3), so a barebones plugin is a supported,
first-class citizen of the loader — not a hack around it.

---

## 2. The 3GX loader ABI (what a barebones plugin must satisfy)

Verified from upstream Luma3DS master (2026-09-09):
`sysmodules/rosalina/include/plugin/{3gx.h,plgldr.h}`,
`source/plugin/{file_loader.c,memoryblock.c,pluginLoader.s}` — and enforced in
practice by the first devkitARM build + 3gxtool pack (HISTORY 2026-09-09):

- **`.3gx` file** = `_3gx_Header` (magic `0x3230303024584733` = `"3GX$0002"`),
  then `_3gx_Infos` (author/title/summary/description + a flags word:
  `memoryRegionSize`, `eventsSelfManaged`, `swapNotNeeded`, …), `_3gx_Executable`
  (`codeOffset/rodataOffset/dataOffset` + sizes + `bssSize`), `_3gx_Targets`
  (allowed title-ID list), and `_3gx_Symtable`. `3gxtool` builds this from our
  ELF + `.plgInfo`.
- **Install path**: `sd:/luma/plugins/<TitleID>/<name>.3gx` (full 64-bit TitleID
  folder). The loader injects it only for that title — the plugin is **inherently
  per-title**. MiiPlaza (`0004001000021800`) hosts **both** the capture cartridge
  and this tap.
- **Targets match the LOW u32 of the title ID**: `CheckPluginCompatibility(header,
  (u32)tid)` — so the `.plgInfo` target for MiiPlaza is `0x00021800` (137216),
  not the full 64-bit ID. (`PluginLoadParameters.lowTitleId` is likewise u32.)
- **Address-space model (the key fact):** the loader reserves the plugin memblock
  at **`0x07000000`** (`svcControlMemoryUnsafe` with base `0x07000000`,
  LINEAR-flagged, size = the plgInfo `MemorySize`; 5 MiB for us), writes the
  0x100-byte **`PluginHeader`** at `0x07000000` and the segments at
  **`0x07000100`** (`Read_3gx_LoadSegments(dst = memblock + sizeof(PluginHeader))`),
  then **patches the game's entry instruction** at `0x00100000` to
  `ldr pc, =gamePatchFunc`, which **`blx 0x07000100` — a hardcoded address, the
  ELF entry field is not used by the loader** (3gxtool only requires
  `e_entry ==` first-segment base). Consequences:
  1. `_start` must be the **first byte of `.text`** (pinned via `.text.start` in
     `3gx.ld`);
  2. the entry runs **on the game's own main thread, before the game's `main()`** —
     it must start our thread and **return** (the scaffold's never-returning
     entry would have hung the game forever);
  3. the whole memblock is remapped **RWX** afterwards, so the segment flags
     matter only to 3gxtool, not to faulting.
- **No crt0 runs.** The plugin links `-nostartfiles`; nothing initializes the
  libctru runtime — no heap (`malloc`/libctru `threadCreate` are unusable),
  `.bss` is zeroed only because the loader zeroes the whole memblock, and
  `__service_ptr` must be provided by us (`NULL` → services resolve through our
  own `srvInit()` session, which is what an in-game plugin wants).
- **PHDRS**: exactly three PT_LOADs, flags 5(RX)/4(R)/6(RW), **contiguous**
  (each segment starts exactly where the previous ends, `memSize` word-aligned)
  — these are 3gxtool hard errors, not conventions. `3gx.ld` reproduces this.

`src/main.c` reads `PluginHeader` at `0x07000000`, checks its magic, spawns the
sampler thread (raw `svcCreateThread`, static stack), and returns.

---

## 3. Mechanism, concretely

### (a) Mapping / reading the DSP shared memory

Because the plugin runs in MiiPlaza's process, and MiiPlaza has DSP access in its
exheader (it uses NW4C/ndsp), the **512 KB DSP RAM is already mapped at the fixed
`0x1FF00000`** in that process. The plugin reads it **directly** — the simplest,
safest mechanism:

- DSP **data** space begins at `0x1FF40000` (`= 0x1FF00000 + 0x40000`). A DSP data
  **word** address `W` (words are 16-bit) → ARM11 vaddr `0x1FF40000 + W*2`. This
  is exactly libctru's `DSP_ConvertProcessAddressFromDspDram` result
  (`(W<<1) + (DSP_RAM_VADDR + 0x40000)`), and it matches the oracle's
  `kDspDataOffset = 0x40000`. (`include/dsp_regions.h`.)
- **No `dsp::DSP` session, no `dspInit`.** `dspInit` *"unloads any previously
  loaded DSP binary"* — calling it would kill the running firmware and the game's
  audio. We never call it. (The libctru IPC `DSP_ConvertProcessAddressFromDspDram`
  is the "robust" alternative to hardcoding `0x1FF40000`, but it needs a dsp
  session; direct reads at the fixed mapping avoid all session risk, which is why
  they are the primary path.)
- **Region word addresses are firmware-specific but known for MiiPlaza.** The
  pipe-2 region table's *order* is fixed across all audio firmware; only the
  concrete word addresses vary between firmware builds. MiiPlaza's are the oracle
  exemplar values (`frame_counter 0xBFFF`, `source_config 0x9E92`,
  `dsp_config 0x9430`, `source_status 0x8680`, `final_mix 0x8540`), and MiiPlaza's
  build is byte-identical to launch (no newer build exists — NW4C handoff), so
  hardcoding them for this per-title plugin is safe. `tap_probe_wait()` still
  sanity-checks by requiring the frame counter to advance before any file is
  created (it now WAITS for that to happen — see (e)).

### (b) Frame-parity bank selection (the tearing trap)

The application-visible region is **double-banked**: region 0 (word base
`0x8000`, vaddr `0x1FF50000`) and region 1 (word base `0x18000`, vaddr
`0x1FF70000`); a region-1 word is the region-0 word `| 0x10000`. Each frame the
game writes next-frame config into the bank it is about to make current, **then
bumps that bank's frame counter**; the DSP reads whichever bank has the **higher
counter** (config finished, stable) and writes its outputs into the **other**
bank. So:

- **SourceConfiguration + DspConfiguration** (application-written inputs) are read
  from the **current (higher-counter)** bank — what the DSP is acting on now.
- **SourceStatus + final_mix** (DSP-written outputs) are read from the **other
  (lower-counter)** bank — the DSP's most recent results.

`tap_snapshot()` picks the current bank by comparing the two 16-bit counters
(with signed-wrap), copies, then **re-reads the current bank's counter (seqlock)**:
if it changed mid-copy the game came back around and started overwriting the
bank, so the record is discarded and retried. In practice the game does not
rewrite a bank until ~2 frames (~9.8 ms) later while the copy takes microseconds,
so retries essentially never fire; the seqlock is correctness insurance. Retries
exhausted → the record is still written with `DSPTAP_REC_TORN` set (honest data
beats dropped data).

### (c) Copy → SD without tearing or blowing the frame budget

SD writes are slow and bursty and **must never block** the game's audio. So the
copy path and the write path are split across two threads (`src/ring.c`):

- **Sampler thread** (`src/main.c` loop): polls the frame counter every ~1 ms
  (frame is ~4.889 ms, so every frame is caught), does the seqlock snapshot into
  a reusable ~5.7 KB staging record, and `ring_push`es it. `ring_push` **never
  blocks**: if the ring is full (SD stalled), it drops the record and the next
  one is flagged `DSPTAP_REC_DROP_BEFORE`. A 4 MiB ring absorbs multi-frame SD
  latency spikes (about 4 s of records at the no-final-mix size).
- **Sampler makes NO FS or other blocking IPC call while capturing** — a blocked
  sampler loses frames. Its only stop inputs are plain memory reads:
  `config[0]`, the ring's volatile `disarm` flag, and the loader's exit event.
  Consequently the arm-file
  watch (see (e)) lives on the writer thread, which polls the path every ≥250 ms
  between writes and publishes the flag.
- **Writer thread**: drains ring chunks to the open file via libctru FS on an
  app core, so blocking there never starves the sampler. SPSC lock-free ring
  (published head/tail + DMB). **Batched** (issue #25): a write goes out only
  when ≥64 KiB is readable, or when data has been aging for 100 ms, or on stop;
  one write is capped at 256 KiB and at the contiguous run to the buffer end.
  Record writes carry no `FS_WRITE_FLUSH` (the first build's per-chunk flush,
  at the 2 ms drain cadence, was ~200 flushed SD writes per second); instead
  the card is flushed with `FSFILE_Flush` about once a second and once in
  `ring_close` before `FSFILE_Close`. The file-header write keeps its flush so
  the dump is identifiable as early as possible.

Per-frame producer cost is a `memcpy` of ~5 KB (single-digit microseconds) — a
rounding error against the 4.889 ms budget. Throughput: ~5.1 KB/record ×
204.5 rec/s ≈ **1.04 MB/s** (config + status); with `final_mix`, +131 KB/s.

### (d) On-disk dump format — the same-repo replay contract

`include/dsptap_format.h` is the **single shared header** both the plugin and the
PC replay reader `#include`; changing the layout means bumping
`DSPTAP_FORMAT_VERSION`. All little-endian (both ends are LE); payload sections
are the **raw shared-memory bytes** verbatim (including the DSP's middle-endian
`u32_dsp` fields) — decoding is the reader's job.

**A `SOURCE_CONFIG` slot is a delta, not a state (console finding, 2026-11-26).**
The game sets one bit in the slot's dirty word (the `u32` at slot+0x00) for each
field it wrote this frame and leaves every other field as that bank last held
it. The two banks alternate, so the raw bytes of an idle slot flip between two
unrelated stale images from one record to the next: on the first captures a
silent voice appeared to change gain, pitch and sample address every 5 ms.
A reader must take a field only from a record whose dirty word marks it, and
carry it forward until the next record that does. That is what the DSP does, and
it is what the replay harness must do. `dsptap_inspect.py --events` decodes this
way; its summary's per-source gains are labelled raw for the same reason. The
format does not change: the dirty word is already in every slot.

**File header** (`DspTapFileHeader`, fixed 128 B): magic `DSPTAP01`,
`format_version`, `header_bytes`, `record_bytes` (so an older reader can stride
records it doesn't fully parse), `title_id`, **`firmware_sha_prefix`** (binds the
dump to the exact `dspfirm.cdc` the oracle must replay it under — MiiPlaza
`0x944b40b5`), geometry (`native_sample_rate 32728`, `samples_per_frame 160`,
`source_config_stride 192`, `num_sources 24`, `dsp_config_bytes 196`,
`source_status_stride 12`), `section_flags` (which optional sections every record
carries), and `start_tick`.

**Per-frame record**: a 16-byte `DspTapFrameRecord` header (`frame_index`,
`dsp_frame_counter`, `region_parity`, `status`, `tick`) followed by the present
sections in fixed order:

| section | bytes | source bank | gate |
|---|---|---|---|
| `SOURCE_CONFIG` (24×192) | 4608 | current | always |
| `DSP_CONFIG` | 196 | current | always |
| `SOURCE_STATUS` (24×12) | 288 | other (DSP-written) | recommended on |
| `FINAL_SAMPLES` (s16[160][2]) | 640 | other (DSP-written) | **route-a gated, default OFF** |

Helpers `dsptap_record_bytes()` / `dsptap_section_offset()` give the reader exact
strides/offsets from `section_flags` alone.

**Gain-offset note (SETTLED 2026-07-19 — Candidate A @ slot+0x04).** The
`SOURCE_CONFIG` section is the **raw 192-byte slot**, so it captures *both*
candidate gain layouts in every record: candidate A (Azahar HLE, `float_le
gain[3][4]` @ slot+0x04) and candidate B (real ARM11 driver, disasm Session 7,
s16 lanes @ slot+0x3c). The slot geometry + both offsets + the verdict live in the
one cross-tool authority `tools/dsp-shared/dsp_gain_geometry.h` (included by
`include/dsp_regions.h`); the replay reader decodes from there. The surround-probe
Part B live read settled it: **Candidate A (f32 @ +0x04) is the live DSP
shared-memory gain layout** (it tracked span through a constant-power crossfade),
and **Candidate B (+0x3c) is an ARM11-side intermediate**, so the DSP-region tap
sees the marshalled +0x04 gains, not the raw s16 pan lanes — which is exactly what
the tap wants. The raw slot bytes are still dumped whole, so the record stays
self-describing on any future firmware.

**Not in the dump (by design, for v1):** the actual PCM/ADPCM **sample buffers**
the sources point at. `SourceConfiguration.physical_address` references FCRAM, not
the shared region, so the config says *which* buffer + gains/rate/interpolation,
not the samples. This is deliberate and sufficient for the **primary** consumer —
the command-stream diff ("is caesar's ARM11 runtime model right?" isolates cleanly
by comparing caesar's *computed* SourceConfiguration against the console's
*actual* one, no samples needed). The more ambitious consumer (full WAV re-render
through the oracle) additionally needs the referenced buffers; capturing each
unique buffer once on first sighting (not per frame — that would blow the budget)
is a versioned v1 extension: add a `DSPTAP_SECT_*`/side-section, bump the version.
Flagged as future work, not v0.

### (e) Control from outside + the breadcrumb log (issue #25, first bring-up)

The original design captured from boot until the game died (~1 MB/s) and exited
silently if the probe failed — unusable for a first on-console run, where
*nobody knows yet* whether any of it works. Now:

- **The probe waits.** `tap_probe_read`/`tap_probe_wait` read both banks'
  counters, then poll every 5 ms until the newer counter moves, for up to
  `DSPTAP_PROBE_TIMEOUT_MS` (default 180 s, `make PROBE_TIMEOUT_MS=...`). The
  plugin starts at process entry, **before** the game has loaded the DSP
  firmware, so a fixed 30 ms window could only ever fail. On a timeout it logs
  `probe timeout` and stays parked until a stop condition; when the loader's
  exit event arrives mid-wait it logs `probe abort` and leaves at once. Either
  way it never touches the game.
- **Three states** (`src/main.c`): *idle* (poll `/luma/staging/dsptap.arm`
  every 250 ms), *capture* (see (c)), *wait-release* (after a capture, wait for
  the arm file to be gone so a cap-ended capture does not restart at once).
  Create the arm file to start a capture, delete it to stop — `/luma/staging/`
  is the one folder the n3ds-mcp file service can both write and delete in.
  One-time exception: if
  `/luma/plugins/0004001000021800/dsptap.autostart` exists at probe success,
  exactly one capture runs immediately (cap `AUTOSTART_SECONDS`, default 20 s,
  no arm file involved — the zero-interaction first-run path). Armed captures
  are additionally capped at `MAX_SECONDS` (default 90 s; records =
  ⌈seconds × 32728/160⌉) and everything stops on `config[0] != 0` or on the
  title exiting (the loader's `PLG_ABOUT_TO_EXIT`; a capture hit by it is
  abandoned — see the log bullet below).
- **Breadcrumb log** (`src/diag.c`): a plain-text line per event — sixteen hex
  digits of `svcGetSystemTick()`, a space, the message — at
  `/luma/plugins/<TitleID>/dsptap.log`, recreated each plugin start, flushed
  per line. Keywords (grepped by the PC side): `start fmt=… final=… rec_bytes=…`,
  `loader connect`, `loader arbiter=1|0 rc=…`,
  `probe wait c0=… c1=…`, `probe ok|timeout|abort c0=… c1=… waited_ms=…`,
  `idle`, `capture start
  reason=arm|autostart`, `capture stop reason=disarm|cap|config|title|openfail
  records=… missed=… rebases=… torn=… drop_bytes=… ring_peak=… io_error=…`,
  `threads sampler_prio=… main_prio=…`, `exit` / `exit reason=title`. No
  heap/stdio (no crt0 ran): digits are hand-rolled into a static-sized buffer.
  A failed log open makes logging a no-op, never a failed run. `reason=title`
  is a capture abandoned because the title is exiting: the writer is stopped
  without draining, flushing or closing (the game is parked in its exit call
  until the plugin answers the loader), so what was still queued is lost and
  counted in `drop_bytes`, and `records` is what had been handed to the file.
  A capture already stopped for another reason is abandoned the same way if
  the exit arrives while its writer is still draining or before its final
  flush starts; a flush already under way runs to its end. An abandoned dump
  can end part-way through a record, which `dsptap_inspect.py` reports as
  trailing bytes. `missed` is the
  sum over consecutive recorded frames of (16-bit counter delta − 1); `torn`
  counts `DSPTAP_REC_TORN` records; `ring_peak` is the largest ring fill the
  producer saw at push time.
- **PC-side validation**: `dsptap_inspect.py <dump> [--log dsptap.log] [--json]`
  (stdlib Python) checks the dump against the header's own
  `header_bytes`/`record_bytes`/`section_flags`, reports counter gaps, torn and
  dropped records, the tick-derived frame period, per-source enable counts and
  the first/last gain matrix of every source that ever played, and cross-checks
  the log's `capture stop records=` figure (an abandoned capture, `reason=title`,
  may hold fewer records than logged; only more is an anomaly).
- **Title exit** (`src/main.c`, the comment above `loader_wants_out`): the
  loader parks the game inside its own exit call, posts `PLG_ABOUT_TO_EXIT` in
  the header's `plgldrEvent` word and waits for an answer on its address
  arbiter before letting the exit proceed; up to 2.5 s later it unmaps the
  plugin. The plugin therefore treats the event as a stop condition everywhere,
  takes the arbiter once at start from the loader's `plg:ldr` named port
  (command 9), and on exit writes its log line, answers (`PLG_OK` in
  `plgldrReply`, then an arbiter signal) and exits its thread with no other
  service call. The 500 ms `waitForReplyTimeout` it writes into the header is
  the fallback when it cannot answer, which includes a plugin stopped earlier
  by `config[0]`: its thread is gone, so the title's exit waits the 500 ms.
  `EventsSelfManaged` must stay false in the plgInfo or the loader posts
  nothing. Verified on the console for a
  normal close and a close during a capture; a console reboot with the title
  open is not verified. `--selftest` builds a synthetic
  dump in memory and asserts the structural figures (record size and count,
  continuity, gaps, torn and dropped counts, one source's enable count and gains).

---

## 4. Build story

`Makefile` targets devkitARM (`arm-none-eabi`) and is **optional and quarantined
from `caesar_core`/CI**, mirroring how `tools/dsp-oracle` keeps teakra out of the
core:

- It **detects** the toolchain (`DEVKITARM`/`DEVKITPRO` env, else
  `arm-none-eabi-gcc` on PATH) and, if absent, prints how to get it and **exits 0**
  — running `make` here can never break a converter-only machine.
- With devkitARM present: compile `main.c`/`tap.c`/`ring.c`/`diag.c` (`-lctru`),
  link with
  `3gx.ld` (`-nostartfiles`, our own `_start`), then `3gxtool` packs the ELF +
  `dsp-tap.plgInfo` into `build/dsp-tap.3gx`.
- **`3gxtool` is ThePixellizerOSS/3gxtool on GitLab** (C++, CMake; permissive
  license, build-tool only). Built once on the dev VM (`debian-on-s1`):
  `git clone --recursive` + `cmake .. && make` → `build/3gxtool`; put it on PATH
  for the plugin `make`. The devkitPro pacman tools do **not** ship it.
- **3gxtool-enforced shape** (each a hard error at pack time, hit and fixed on
  the first build): at most **3 PT_LOADs** with flags **exactly** 5(RX)/4(R)/6(RW);
  **contiguous** segments (`memPos[i] == top of i-1`, so `.rodata` ends on a
  32-byte boundary because `.bss` inputs carry up-to-32 alignments); word-aligned
  segment sizes (`.rodata` is string-padded to 4); only the RW segment may have
  `memSize != fileSize` (BSS); `e_entry == first-segment base` (our `_start` at
  `0x07000100`). `-fno-unwind-tables` keeps `.ARM.exidx` empty — EXIDX content
  would pull a 4th (PT_ARM_EXIDX) segment. The 4 MiB static ring is `.bss`
  (NOBITS): file size stays ~6 KB; the pack prints a >2 MiB warning which is
  expected and harmless (the loader's region for `MemorySize: 5mib` holds
  ~4.2 MiB of image + slack, and we use none of the loader heap).
- **`.plgInfo` keys are 3gxtool v1.3's exact set** (top-level YAML): `Version`,
  `Author`, `Title`, `Summary`, `Description`, `Compatibility` (`console`),
  `MemorySize` (`5mib` → loader size index 0), `EventsSelfManaged`,
  `SwapNotNeeded`, `Targets` (u32 list; decimal `137216` = low word of the
  MiiPlaza TitleID).
- **Route-a gate** is a compile flag: `DSPTAP_CAPTURE_FINAL_SAMPLES` (default
  `0`). Route-a itself is **answered YES** (dsp_oracle commit 2, 2026-07-16 —
  the firmware does populate `final_samples`); the flag stays default-off so the
  first bring-up can A/B the tap's own overhead (program item 5), not because
  the region is in question.

Deploy: `build/dsp-tap.3gx` → `sd:/luma/plugins/0004001000021800/`, enable Plugin
Loader in Rosalina. n3ds-mcp deploys/toggles it (ftp + input) and drives captures
through the file service: create `/luma/staging/dsptap.arm` to start, delete it to
stop (the one folder that service can both write and delete in); `config[0]!=0`
remains the unconditional stop. No new MCP code, per the ROADMAP placement
decision.

---

## 5. Dependency on route-a (explicit)

`final_samples` capture is **entirely gated on the concurrent `dsp_oracle`
commit-2 route-a spike**: does the real firmware write the final mix back to
ARM11-visible shared memory, or only feed BTDMP internally? Until that says
**yes**, `DSPTAP_SECT_FINAL_SAMPLES` stays off (the region may be stale/garbage on
hardware) and the tap captures **per-voice SourceConfiguration + DspConfiguration
(+ SourceStatus) unconditionally**. If route-a says yes, one compile flag turns on
bit-perfect console ground-truth audio with no analog rig anywhere. The dump
format already reserves the section and the version discipline covers the flip.

---

## 6. Verification status

**Build-side: DONE (2026-09-09, devkitARM 16.1.0 / libctru 2.7.0 on the
`debian-on-s1` VM).** The plugin compiles clean (`-Wall -Wextra`), links, and
packs: `build/dsp-tap.3gx` (6,768 B) with `_start` at 0x07000100, three
contiguous segments 5/4/6 summing exactly to the ELF image, the default checksum
recomputing byte-exact, and the header fields (5 MiB region, console-only
compatibility, targets `[0x21800]`) matching the loader's struct layout. The
first build also **corrected five scaffold assumptions** against the real
loader/toolchain (full story in HISTORY): the entry is a hardcoded `blx
0x07000100` on the game's main thread (→ spawn-and-return), `.plgInfo` keys are
3gxtool v1.3's top-level set, targets match the **low u32**, no crt0 runs (→
static ring + raw `svcCreateThread` + `__service_ptr`), and `srvInit()` must
precede `fsInit()`.

**On the console: DONE (New 3DS, Luma v13.5 n3ds-mcp fork, 2026-11-26).** Two
runs, full narrative in HISTORY. What they settled:

- **Barebones plugin viability: confirmed.** The loader accepts the `.3gx`, the
  game boots, and the no-crt0 runtime holds: raw `svcCreateThread` threads,
  `srvInit` then `fsInit`, our own `fs:USER` session, and SD writes from inside
  the game (Luma's `pm` grants every process full FS access).
- **DSP region reads: confirmed.** `0x1FF40000 + W*2` reads without a fault and
  MiiPlaza's word addresses are the oracle's. The frame counters are already
  advancing at process entry (the probe passed in 5 ms), so the DSP is live
  before the game's own sound system starts. The game restarts its counter when
  it re-initialises sound for a scene (52824 to 4 across 212 ms on entering the
  plaza), which a reader must not count as lost frames.
- **The higher-counter-is-current bank rule: confirmed**, with the correction
  recorded in §3(d): a slot is a delta, read through its dirty word.
- **Thread priority matters.** Run 1 created the sampler at the main thread's
  priority and lost about one frame in four while the plaza scene loaded (2,679
  single-frame gaps in a minute); with nothing loading it lost none in 165 s.
  Run 2 created it at 0x18, the highest priority an application may ask for (the
  kernel granted it; main is 0x30), with the SD writer one step below main:
  2 frames missed in 18,412.
- **Frame budget under real SD latency: met when armed, not at boot.** Run 1
  captured from process entry: the first SD write stalled about 10 s behind the
  game's own loading, the 4 MiB ring overflowed twice (1,111 frames), and the
  plaza took about 4.5 minutes to load instead of about 80 s. Run 2 idled until
  armed and wrote in 64 KiB batches with a flush per second: no ring drops, ring
  peak 178,780 bytes (4% of the pool), no I/O error, and the game loaded at its
  normal speed. Capturing from boot is the wrong mode; the autostart marker
  exists for bring-up only.
- **A frame is "any change of the counter", not "a newer counter".** The game
  restarts its frame counter when it re-initialises sound. A signed 16-bit
  "newer than" test accepts that only when the old value was in the upper half
  of the range; otherwise the sampler would record nothing until the new counter
  climbed back past the old one (up to 160 s). Found in review, not on the
  console (run 1's restart happened to start from 52824). The sampler now takes
  any change, flags a restart on the record (`DSPTAP_REC_REBASE`) and counts it
  apart from `missed`. Checked on the console with a capture armed before launch,
  starting from counter 0x0AD0: 18,410 records, 5 missed, 1 rebase, ring peak
  566,988 bytes, through the whole plaza load.
- **No libctru light primitives.** `LightEvent` and `LightLock` rest on an
  address arbiter that crt0 creates. A no-crt0 plugin has none, so a wait cannot
  be trusted to block. The writer polls on `svcSleepThread`; no plugin thread
  waits on an arbiter. (The one arbiter call the plugin makes is a signal on
  the loader's own arbiter when the title exits.)
- **The tap does not disturb the audio (issue #27).** Two analog recordings of
  the same battery pass, one with the tap capturing and one with it idle: every
  probe within 0.003 dB, except the two quietest (0.03 and 0.11 dB), which sit
  a few dB above the -66.5 dBFS noise floor; 20 ms envelope correlation over the
  pass 0.999998. One input only: the capture interface was delivering one
  channel duplicated to both that day.
- **Validation against the stage-2 model on the battery (v2, track A): passed,
  note for note.** 17,105 records, zero gaps. All 19 onsets within 4 ms of
  `caesar-play --trace`, every gate length within one frame, pass length
  36.059 s (model 36.06), rate multiplier 2.0 for the octave-up probes, and
  velocity amplitude equal to (v/127)^2 to five decimals at all eight ladder
  steps. The 30-note stack took all 24 voices. **The pan probes settled the pan
  law:** lane 0 = `T[(int)((p+1)*128+0.5)]`, lane 1 = `T[(int)((1-p)*128+0.5)]`,
  `T[i] = sqrt(1-i/256)`, `p = (pan-64)/63`, with pan byte 0 on lane 0 (the left
  output). Measured gains at bytes 0/32/64/96/127, as a fraction of the note's
  amplitude: 1.00000/0, 0.86828/0.49608, 0.70711/0.70711, 0.49608/0.86828,
  0/1.00000. That is the law disassembly Session 8 read from the binary, and it
  reverses the direction the player had (issue #29).
- **Validation against the stage-2 model: passed on the Part B stimulus**
  (`BGM_MAIN_Mii_Only_One` in the surround-probe cartridge: a 1 s pilot note, a
  26 s held note, 29 s per pass). Console versus `caesar-play --trace`: second
  onset 1.999 s after the first (model 1.9995 s), note lengths 0.997 s and
  25.998 s to the gain drop (model 1.0 and 26.0), next pass 29.000 s later
  (model 29.00), rate multiplier 1.0 (model speed 1.0 at 32,728 Hz), front
  gains 0.70711/0.70711 at centre pan and full level (model sqrt(1/2)). Stopping
  playback from the music player fades the voice in ten equal steps over about
  150 ms, which belongs to the game's player, not the sequence.

Still open:

- **`final_mix` capture A/B** — the region is confirmed populated (route-a YES)
  but the tap's own overhead must be proven inaudible: dumper-on vs dumper-off
  analog captures must match (program item 5, issue #27).
- **Battery track B and the filter coefficients.** Track A is captured and
  matched. Track B (LFO and portamento probes: per-frame pitch) is not, and the
  event view does not print the filter coefficients a slot carries (the low-pass
  probes changed nothing it shows).
- **Sample buffers.** The dump names each buffer (address, length) but does not
  carry the samples (§3(d)), so a full re-render through the oracle still needs
  the v1 extension.

---

## References (protocol, not code — cite, never copy)

- `tools/dsp-oracle/src/shared_mem.h`, `src/PORT-NOTES.md` — region table, struct
  sizes, word/byte addressing, frame-parity double-buffering (the tap reads the
  **same** structures the console DSP driver writes).
- `docs/NW4C-disasm-handoff.md` §5 — the DspConfiguration/region pointers in
  MiiPlaza's ARM11 driver; confirms the region layout and that reverb/config live
  where the oracle expects.
- Luma3DS `sysmodules/rosalina/include/plugin/{3gx,plgldr}.h`, PabloMK7 `3gx.ld` —
  the loader ABI (GPL; referenced as protocol, no code copied).
- libctru `os.h` (`OS_DSPRAM_VADDR 0x1FF00000`, size `0x80000`), `services/dsp.c`
  (`DSP_ConvertProcessAddressFromDspDram`) — the DSP mapping.
- CTRPluginFramework license (thepixellizeross/Nanquitas) — the custom
  source-availability terms the verdict rejects.
