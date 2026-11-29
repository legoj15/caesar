# NW4C `snd` disassembly — session handoff

**Purpose.** Ground-truth the 3DS NintendoWare-for-CTR (`nw::snd`) sound runtime by
disassembling a game's ARM11 `code.bin`, to settle open fidelity questions in caesar
(chiefly: what does envelope byte `127` really mean). This file is the starting point
for the next session — it records what is *resolved*, the exact addresses/artifacts,
the Wii (NW4R) crib that made it readable, and what is still open.

Author date: 2026-07-09. Target binary: **StreetPass Mii Plaza**, `MeetSound` engine.

---

## TL;DR — the headline result is in

**Release/decay byte `127` = the FASTEST envelope rate (instant), NOT a long release.**
The NW4C rate-conversion routine is byte-for-byte identical to the Wii NW4R
`EnvGenerator::CalcRelease`, including the `if (x == 127) return 65535.0f;` branch.
65535.0f is the maximum per-millisecond rate → the envelope collapses in ~one step.

Consequence for caesar: the committed change mapping release-`127` to `ConvertTime(3.5)`
(~3.5 s, commit `b078932`) is **contrary to the hardware** and should be reverted toward
instant. The audible multi-second tail on those Mii Plaza pads is **DSP reverb**, not the
note's release — so it belongs in the reverb path (already emitted as CC91), not faked
with a long note-release. `decay == 127` is the *same* sentinel and is *also* instant,
which means caesar's existing treatment of decay-127 as instant is **correct** and needs
no change. (Do not edit code from this handoff alone — see "Recommended caesar change"
for the sign-off gate.)

---

## How we got here (state coming in)

- The engine ships **statically linked in each title's `code.bin`** (no shared system
  module). Confirmed present in every binary we checked via BCSAR magics + the NW4R
  envelope-table fingerprint. Binaries are **stripped** (no `nw::snd` symbols).
- Extraction is done. Fully-decrypted base `.cia`s are in
  the local `3ds firmware` dump folder (ctrtool reports `Crypto key: None`,
  no keys needed). `ctrtool.exe` (2020 build) does the whole chain and
  auto-decompresses `.code`. Extracted apps live in a local `re_extract\<App>\`
  folder (`exheader.bin`, `plain.bin`, `exefs\code.bin`, romfs listing):
  **MiiPlaza** (MeetSound), **eShop** (TigerSound),
  **Photos_Camera** = the 3DS Camera app (PNOTE_Sound), **SystemSettings** (mset),
  **Sound_SNOTE** (3DS Sound app).
- The console has **no newer Mii Plaza build** — its installed copy is byte-identical
  to the launch build (SDK 5.2). The only "update" is data-only DLC. So the launch
  build is the final ground truth; nothing newer to chase (and the eShop SDK-11.2
  envelope tables are already proven identical to it anyway).

---

## Similarity to the Wii — why the disassembly was readable at all

NW4C `snd` is the direct descendant of the Wii's **NW4R** `snd`, which has a complete,
byte-matching public decompilation in **`doldecomp/ogws`** (Wii Sports). The envelope
module in particular is 100 % matched there. This gave us an exact structural + numeric
crib, so we could identify stripped NW4C functions by matching their *shape* and
*constants* to the NW4R source. The lineage is real and load-bearing:

| | Wii (NW4R) | 3DS (NW4C) |
|---|---|---|
| namespace | `nw4r::snd::detail` | `nw::snd::internal` |
| envelope class | `EnvGenerator` | (same, stripped) |
| decay/release curve | `CalcRelease(int)` | **identical** (see below) |
| `DecibelSquareTable[128]` | `-723,-722,-721,-651,…,-1,0` | **byte-identical** |
| `attackTable[128]` | `0.9992175f … 0.0f` | **byte-identical** |
| sequence opcodes | BRSEQ MML | BCSEQ MML (same command set) |

The decay/release rate table is *not* stored — like NW4R, NW4C **computes** it in
`CalcRelease`. (caesar's `DecayTable` is caesar's own precomputation of the same curve.)

### The Wii reference (`ogws/src/nw4r/snd/snd_EnvGenerator.cpp`)

```cpp
f32 EnvGenerator::CalcRelease(int release) {
    if (release == 127)     return 65535.0f;               // fastest rate = instant
    if (release == 127 - 1) return 24.0f;                  // 126
    if (release < 50)       return (release * 2 + 1) / 128.0f / 5.0f;
    return 60.0f / (127 - 1 - release) / 5.0f;             // 60 / (126 - release) / 5
}
```
`SetDecay` calls `CalcRelease` too — one curve serves both decay and release. Class
functions: `Init, Reset, GetValue, Update, SetAttack, SetDecay, SetSustain, SetRelease,
CalcRelease, CalcDecibelSquare`. `GetValue()` returns `mValue / 10.0f`.

---

## The NW4C match (Mii Plaza `code.bin`, load base `0x00100000`)

Two leaf functions implement the identical curve. Annotated disassembly of the first
(the decay-rate converter; writes the computed rate to object `+0x8`):

```
0x201D60:  cmp    r1, #0x7f            ; if (x == 127)
0x201D64:  vldreq s0, [pc, #0x58]      ;   s0 = *0x201DC4 = 0x477FFF00 = 65535.0f
0x201D68:  beq    0x201DBC             ;   -> store & return   (INSTANT)
0x201D6C:  cmp    r1, #0x7e            ; if (x == 126)
0x201D70:  vldreq s0, [pc, #0x50]      ;   s0 = *0x201DC8 = 0x41C00000 = 24.0f
0x201D74:  beq    0x201DBC
0x201D78:  cmp    r1, #0x32            ; if (x < 50)   (0x32 = 50)
0x201D7C:  vldr   s0, [pc, #0x48]      ;   s0 = *0x201DCC = 0.2f  (= 1/5)
0x201D80:  bge    0x201DA4             ;   else -> 60/(126-x)/5 branch
0x201D84:  mov    r2, #1               ; --- x < 50: (2*x + 1) ---
0x201D88:  add    r1, r2, r1, lsl #1
0x201D8C:  vmov   s1, r1
0x201D90:  vldr   s2, [pc, #0x38]      ;   s2 = *0x201DD0 = 0.0078125f  (= 1/128)
0x201D94:  vcvt.f32.s32 s1, s1
0x201D98:  vmul.f32 s1, s1, s2         ;   (2x+1) * 1/128
0x201D9C:  vmul.f32 s0, s1, s0         ;          * 1/5
0x201DA0:  b      0x201DBC
0x201DA4:  rsb    r1, r1, #0x7e        ; --- x >= 50: (126 - x) ---
0x201DA8:  vmov   s1, r1
0x201DAC:  vldr   s2, [pc, #0x20]      ;   s2 = *0x201DD4 = 60.0f
0x201DB0:  vcvt.f32.s32 s1, s1
0x201DB4:  vdiv.f32 s3, s2, s1         ;   60 / (126 - x)
0x201DB8:  vmul.f32 s0, s3, s0         ;          * 1/5
0x201DBC:  vstr   s0, [r0, #8]         ; store rate -> obj+0x8
0x201DC0:  bx     lr
; literal pool:
0x201DC4: 0x477FFF00 (65535.0f)  0x201DC8: 0x41C00000 (24.0f)
0x201DCC: 0.2f (1/5)  0x201DD0: 0.0078125f (1/128)  0x201DD4: 0x42700000 (60.0f)
```

This is a 1:1 match to the Wii `CalcRelease` — same four branches, same constants
(65535.0, 24.0, 1/128, 1/5, 60.0), same `(2x+1)` and `(126-x)` arithmetic. **The
`x == 127 → 65535.0f` branch is present and unchanged.**

The second, identical function at **`0x201E3C`** writes its rate to object `+0xC`
instead of `+0x8` — i.e. one is the **decay**-rate setter and the other the
**release**-rate setter, both using the one shared curve exactly as NW4R does. So
**both** decay-127 and release-127 resolve to 65535.0f (instant).

---

## Concrete artifacts & addresses (for the next session)

All vaddrs assume load base `0x00100000`; file offset = vaddr − 0x100000.

| item | vaddr | notes |
|---|---|---|
| `DecibelSquareTable[128]` (`s16`) | `0x328844` | in `.rodata`; head `-723,-722,-721,-651,…` |
| `attackTable[128]` (`f32`) | `0x328944` | head `0.9992175f`, tail `…0.0f` |
| decay-rate converter (`CalcRelease` form) | `0x201D60` | leaf; writes rate → obj `+0x8` |
| release-rate converter (`CalcRelease` form) | `0x201E3C` | leaf; writes rate → obj `+0xC` |
| EnvGenerator `Init`/reset | `0x201CD0` | zeroes byte params `+0xC..+0x10`, sets float fields `+0x14..+0x3C`. **Session 8: not the envelope init** (the sequence player's init calls it too); the envelope init is `0x190564`, and the envelope sits at Channel `+0x90` with decay at `+0x8` and release at `+0xC` |
| sustain / decibel-square calc | `0x14AFC8` | uses `DecibelSquareTable`; `vsqrt`-based |
| `DecibelSquareTable` load site | `0x14B10C` | `LDR r3, =0x328844` |
| `attackTable` load sites | `0x19051C`, `0x201DD8` | `LDR r1/r2, =0x328944` |

EnvGenerator object layout (partial, from `Init` @ `0x201CD0` and the setters): byte
params at `+0xC..+0x10` (attack/decay/sustain/release/… as bytes), computed **decay
rate** `f32` at `+0x8`, **release rate** `f32` at `+0xC`, and a block of `f32` state at
`+0x14,+0x18,+0x1C,+0x20,+0x24,+0x28,+0x30,+0x38,+0x3C`. (Confirm exact field names
against the NW4R `EnvGenerator` struct if you need them.)

### Segment layout (Mii Plaza exheader)
`.text` @ `0x00100000` size `0x210684` · `.rodata` @ `0x00311000` size `0x34DAC` ·
`.data` @ `0x00346000` size `0x1F5D4`, bss `0xA8158`. Flat, page-aligned — a raw import
at `0x00100000` (ARMv6K, little-endian) reproduces the loader's view.

---

## How to reproduce / continue

- **Disassembler:** none installed locally. We worked headless
  with **capstone 5.0.7** (`pip install capstone`). The hunt script and its report
  live in a session-temporary scratchpad — re-run the script to regenerate. For interactive
  work, install **Ghidra + `Martmists-GH/ghidra-ctr-loader`**, load
  `re_extract\MiiPlaza\exefs\code.bin` at `0x00100000` with `exheader.bin`, and jump to
  the addresses above.
- **Re-extract any app from a CIA:** `ctrtool -t cia --contents=c <cia>` then
  `ctrtool -t ncch --exheader=exheader.bin --plainrgn=plain.bin --exefsdir=exefs <c.0000.*>`.
  `.code` comes out already decompressed. Read SDK version tags from `plain.bin` (e.g.
  `[SDK+NINTENDO:NW4C_3_6_1_snd]`); older SDKs (Mii Plaza's 5.2) omit the per-module tag.
- **Other binaries for cross-checking drift:** eShop (`0x3C627C`/`0x3C637C` tables,
  SDK 11.2) has byte-identical envelope tables — a late-SDK confirmation. The 3DS FTP
  homebrew (ftpd, port 5000, **anonymous**) can pull more titles/CIAs if needed.

---

## Recommended caesar change (shipped 2026-07-09 as `6186d28`; kept for the reasoning)

`Cbnk.cpp::ConvertRelease` currently special-cases `release == 127 → ConvertTime(3.5)`.
Ground truth says `127` is the *fastest* rate (instant). The faithful fix:

1. Map release-`127` to instant/fastest (mirror `ConvertDecay`'s existing 127 handling),
   removing the `~3.5 s` special case.
2. Rely on the already-emitted CC91 reverb for the audible tail; optionally document that
   faithful playback needs a reverb-capable player (the tail is DSP reverb, not release).
3. Re-check `BGM_DEN_EMPTY_LANDSCAPE` and `BGM_MAIN_Mii_Only_One` with short-release +
   reverb against the console captures.

This changes `.mid`/SF2 output, so gate it on the user's ear + explicit approval, per the
project's verification norms. `decay == 127` needs **no** change (already instant, now
confirmed correct).

---

## Resolved in session 2 (2026-07-09) — reverb location, NAND, per-note fields

Settled by a 15-agent investigation (5 recon + 9 adversarial verifiers + synthesis); all three
load-bearing claims survived 3-of-3 refutation attempts. The practical upshot is that **no further
`code.bin` disassembly is warranted**, and the DSP-firmware work — while now precisely targeted —
has no consumer in caesar's output formats.

### Reverb runs on the DSP, not the ARM11 — confirmed

This *reverses the architecture* relative to the Wii, so it was worth checking rather than
assuming. On Wii, NW4R's `FxReverbHi`/`FxReverbStd`/`FxChorus`/`FxDelay` were thin parameter
wrappers around `AXFXReverbHiCallback`, which processed the aux-bus buffer **on the PowerPC CPU**
(`ogws` proves this; the comb/allpass tables live in the closed AXFX SDK, not the decomp). On
3DS, Nintendo moved effect computation onto the Teak DSP. Evidence:

- **Binary positive.** The only audio-DSP code in Mii Plaza's `code.bin` is the *upload path*.
  At vaddr `0x10D15C` it loads the `dsp::DSP` service string (vaddr `0x31F8DC`) and does the
  `srv` `GetServiceHandle` dance; at vaddr `0x10D204` it loads `r1 = 0x00355100` (firmware
  pointer) and `r2 = 0x0000C288` (firmware size) from its literal pool at `0x10D268`/`0x10D26C`,
  `stm`s them into the DSP descriptor at `obj+0x18`, and calls `LoadComponent` at `0x228F4C`.
  That pointer/size pair is byte-exact the embedded `DSP1` blob. The ARM11 connects, uploads and
  configures. It does not compute audio.
- **Binary negative.** No comb/allpass delay-length table (Freeverb/Schroeder `1116,1188,1277,
  1356,1422,1491,1557,1617` and `556,441,341,225`) exists in Mii Plaza *or* eShop `code.bin`, at
  any width or endianness; no `Reverb`/`AXFX`/`FxReverb`/`allpass`/`AuxBus`/`SoundSystem`/
  `nw::snd` strings. (The `Comb`/`Delay` substring hits are `EnemyCombination`, shader
  `combineRgb`, `EnterDelay` — UI, not audio.) Taken alone this is a heuristic and not the
  linchpin, but it rules out the one competing architecture 3dbrew documents: an ARM11-side
  custom effect over the intermediate-mix/aux buffers, i.e. the Wii model carried forward.
- **Architecture.** 3dbrew: the DSP reverb "consists of two comb filters and one all-pass filter
  in standard configuration". Azahar/Citra `audio_core/hle/shared_memory.h` models
  `ReverbEffect reverb_effect[2]` and `DelayEffect delay_effect[2]` as config blocks the
  *application writes* and the *DSP consumes each audio frame* (the `*_dirty` flags are "set by
  the application… The DSP clears these each audio frame"). `ReverbEffect` is
  `INSERT_PADDING_DSPWORDS(26); ///< TODO` — 52 bytes, not one field named, an ~8-year-old stub
  that survived the Citra→Azahar migration. That stub is *why* emulated NW4C audio sounds dry;
  it is corroboration, not counter-evidence.

So the seconds-long tail is DSP reverb, and only the Teak firmware can account for it. `0xD9`
"fx send a" sets an aux-bus send *gain* (`SourceConfiguration.gain[1]`/`gain[2]`, feeding
intermediate mixers 1/2) — a DSP mixer send, not a CPU-effect send. Mapping it to CC91 is
semantically correct, and is the format ceiling (see below).

### The NAND dump, `otp.bin` and `movable.sed` are not needed — for anything here

**There is no standalone `dspfirm.cdc` on 3DS NAND.** The firmware exists only embedded inside
application `.code`. Verified three ways:

- Scanning all 90 system modules under `nand/00040130/**/*.app` for the `DSP1` magic hits exactly
  one: title `0004013000001a02` (the `dsp` sysmodule, `0x6600` bytes). Its lone `DSP1` at `0x4842`
  is the magic-compare constant it uses to *validate* a firmware an app hands it via
  `DSP_LoadComponent`. Far too small to be a firmware.
- The canonical dumper, `zoogie/DSP1` (`source/main.c`), never touches NAND, OTP or
  `movable.sed`. It iterates six hardcoded Home Menu title IDs, opens Home Menu's `.code` via
  archive `0x2345678a`, LZSS-decompresses, `memmem`s for `DSP1`, checks the per-segment SHA-256s,
  and writes the file.
- The NAND `.app`s here are already decrypted (NCCH NoCrypto bit set) but still LZSS-compressed —
  strictly *less* usable than the five already-decompressed copies in `re_extract`. OTP and
  `movable.sed` are console-unique NAND/SD crypto secrets, irrelevant to this work.

### The 3 "discarded" per-note fields are structural plumbing — nothing to recover

Hypothesis (NW4R's `lfoTable`/`graphEnvTable`/`randomizerTable`) **refuted**. NW4R's
`BankFile::InstParam` is only `0x14` bytes and has no such note-level tables at all. In NW4C the
note wrapper holds a Velocity Region starting at note`+0x10`; subtract `0x10` and everything lines
up with Gota7's Citric-Composer BCBNK spec:

| caesar site | VR offset | meaning |
|---|---|---|
| `Note 0x24` | `+0x14` | **f32 tune** — dropped entirely (see below) |
| `Note 0x28` | `+0x18` | interpolation (read, never emitted) |
| `Note 0x2C` | `+0x1C` | `0x20` = offset from VR start to the ADSHR reference |
| `Note 0x30` | `+0x20` | ADSHR `Reference.type` = 0 |
| `Note 0x34` | `+0x24` | ADSHR `Reference.offset` = 8 |

`0x30 + 8 = 0x38`, exactly where caesar already reads attack/decay/sustain/hold/release. The three
words are the self-referential `DataRef` chain pointing at the envelope caesar already parses.
Across 1,628 notes in 57 banks spanning three engines (MeetSound, PNOTE_Sound, GardenSound) they
are perfectly invariant at `0x20`/`0x00000000`/`0x00000008`, with flags word `0x21F` throughout.
Binary confirmation: the voice-setup site at vaddr `0x192390`–`0x1923C8` installs
A→`0x201DD8`, D→`0x201D60`, S→`strb +0x18`, H→`0x201D40`, R→`0x201E3C`, and reads nothing else
alongside them.

**Do not try to recover them.** The one per-note field carrying genuinely lost musical intent is
the **f32 tune at `Note 0x24`** (`VR+0x14`): `1.0` for ~99 % of notes, but real values occur
(`0x3F7B9A21` ≈ 0.982 ≈ −31 cents; `0x3F811D26` ≈ 1.0087 ≈ +15 cents). It maps cleanly to SF2
`fineTune`/`coarseTune` via `cents = 1200·log2(tune)`. Small, real, cheap.

Latent robustness note: caesar hardcodes these offsets. All 1,628 sampled notes carry flags word
`0x21F`; a bank with a different flags word would shift every field and caesar would silently
misparse. Following the reference (`note+0x10 + *(note+0x2C)`, then `+8`) instead of the hardcoded
`+0x38` would harden it. Not an observed bug. *(Done for #42: Session 9 maps the engine's reader;
the curve is `ref + *(ref+4)`, not a fixed `+8`, and for flags `0x21F` exactly the engine itself reads
it at the fixed `VR+0x28`.)*

---

## Session 3 (2026-07-09) — voice manager & steal policy: the Wii crib HOLDS

**Strategic verdict: CONFIRMED, high confidence.** The NW4C voice runtime is a behavioural 1:1 port
of the Wii NW4R `snd_VoiceManager`. This was the de-risking dig for the whole player project: if the
crib held for the voice manager, the rest of the sequence runtime is a *bounded port* rather than a
research project. It held. Four recon agents, six adversarial re-disassemblies (two claims × three
lenses, **0 refutations**), and the orchestrator re-disassembled every load-bearing instruction
from the raw bytes this session (`scratchpad\verify_voice.py`).

### The pool: 24 voices, byte-confirmed three ways

There are two nested voice layers, and both cap at **24**:

| Layer | AllocVoice | Manager (BSS) | `sizeof` | priority @ | how sized |
|---|---|---|---|---|---|
| **Upper** — NW4R `VoiceManager` port (soft voices) | `0x14D7B8` | `0x00407828` | `0x60` | `+0x40`, masked `&0xFF` | dynamic `count = size / 0x60`; config default **24** |
| **Lower** — DSP-source pool (replaces Wii AX) | `0x14F3F4` | `0x004058D8` | ~`0x70` (est.) | `+0x20` | fixed **24**: 24-bit alloc bitmask + hard `popcount == 0x18` |

The upper layer computes `voices = poolSize / sizeof(Voice)` exactly like NW4R — `Setup` @ `0x12D0E0`
divides by `0x60` via a reciprocal-multiply (`umull … ; lsr #6`, magic `0xAAAAAAAB` ⇒ ÷96), and
`SoundSystem::Setup` (`0x11F0CC`) reads the config word at `.data 0x354DD4`, **which I read directly
as `0x18` = 24**. The lower layer hardcodes 24 to match the DSP's 24 hardware sources
(Citra/Azahar `num_sources = 24`). Two different sizing philosophies, same number. A separate config
path clamps a requestable soft-voice count to `[4, 32]`, so 32 is a soft ceiling but **24 is the
operative floor** — the DSP has only 24 sources regardless.

### The steal policy — the exact NW4R guard, verified from raw bytes

Both `AllocVoice`s implement the NW4R algorithm verbatim: reuse a free voice; else look at the
**front of a priority-sorted active list** (a single head-pointer deref `ldr [mgr+8]`, *not* a
linear min-scan — the list is kept sorted on insert); **refuse to steal if the front outranks the
requester**; else evict the front and fire its callback with `status = 2` (drop-voice). The upper
layer's decisive bytes, which I re-disassembled this session:

```
0x14D7F0  ldr  r0, [r5, #8]      ; front of priority list
0x14D7F4  sub  r4, r0, #0x58     ; intrusive list node at Voice+0x58
0x14D7F8  ldr  r1, [r0, #-0x18]  ; front->priority   (node-0x18 = Voice+0x40)
0x14D7FC  cmp  r1, r7            ; vs requested priority
0x14D800  bgt  0x14D890          ; front outranks -> return NULL   <-- NW4R guard, verbatim
...
0x14D86C  and  r0, r7, #0xff     ; priority & PRIORITY_MAX(255)
0x14D870  str  r0, [r4, #0x40]   ; store into the reused voice
```

The lower layer (`0x14F3F4`) is the same policy over the bitmask pool, with one NW4C addition — a
`0x7FFF` "never-steal" sentinel checked *before* the priority compare
(`sub #0x7f00 ; subs #0xff ; beq → NULL`), the 3DS analogue of NW4R's pinned `PRIORITY_MAX`; here
priority is a full signed word. The pool-full test at `0x14F418` is `popcount(bitmask) == 0x18`
(the popcount helper is `0x14FF70`, SWAR masks `55../33../0f..`) — i.e. the "24" is semantically a
pool-full test, not a stray constant.

### Correction to a recon misread — priority is NOT coarsened

One recon agent reported note priority collapsing to a 0..2 class (the `cmp #2 / movgt` at
`0x192364`). I re-disassembled it: that value is loaded from `[sp,#0x14]`, clamped to ≤2, and passed
as AllocVoice's **r1 = `numChannels`** (mono/stereo/≤3 channels per note; Session 8 read the clamp: it is 2, one DSP voice per wave channel) — *not* r2 = priority. The
real priority threads separately (note-on `r5` → wrapper `0x193E0C` arg1 → AllocVoice r2) and is
masked to 0..255. **The player must model the full 0..255 priority**, sourced per the crib as
`playerPriority + trackPriority` (`DEFAULT_PRIORITY = 64`, released notes dropped to
`PRIORITY_RELEASE = 1`), not a 3-level approximation.

### Key addresses (all `[self]` = orchestrator re-disassembled this session)

| vaddr | what |
|---|---|
| `0x14D7B8` | upper `VoiceManager::AllocVoice` (DropLowestPriorityVoice inlined) |
| `0x14D7F0`–`800` | the steal guard (front `[mgr+8]`, prio `[node-0x18]=+0x40`, `cmp/bgt → NULL`) |
| `0x14D86C` | priority write `and r0,r7,#0xff ; str [r4,#0x40]` |
| `0x14D890` | return-NULL epilogue (`mov r0,#0 ; pop {…pc}`) |
| `0x14F3F4` | lower DSP-source `AllocVoice` (bitmask pool, same policy) |
| `0x14F418` | pool-full test `popcount(bitmask) == 0x18` (popcount helper `0x14FF70`) |
| `0x14F428` | `0x7FFF` never-steal sentinel; `0x14F434/438` the guard; prio field `+0x20` |
| `0x12D0E0` | upper `Setup(mem,size)`: `count = size / 0x60` (reciprocal ÷96), node `+0x58` |
| `0x11F0CC` | `SoundSystem::Setup`: reads `0x354DD4`, carves `24 * 0x60`, calls `0x12D0E0` |
| `0x354DD4` | `.data` config word = **`0x18` = 24** (upper voice count) — read directly |
| `0x00407828` | upper VoiceManager singleton; `+8` prioList head, `+0x10` freeList |
| `0x004058D8` | lower DSP-source manager; bitmask `+0`, list head `+8`, `Voice*[24]` at `+0x15DC` |
| `0x193E0C` | two-layer note-on allocator (soft voice `0x192218` + upper `0x14D7B8`; handle → soft`+0x134`) |

Upper Voice: priority `+0x40` (masked 0..255), list node `+0x58`, `sizeof 0x60`.
Lower DSP voice: priority `+0x20`, DSP-source ptr `+0x68`, ~`0x70` B (sizeof estimated, not pinned).

### What it means & the next experiment

**The voice manager is a solved, bounded port**, so the presumption that the rest of the runtime
(SeqTrack MML interpreter, channel/tie/portamento, LFO, variables/conditionals/random) is *also* a
clean NW4R port is now well-supported. The ~7–10-session estimate for the sequence runtime stands.
Model a single 24-voice priority pool for a first cut; only pathological dense-stereo passages need
the 1–3-DSP-sources-per-note accounting.

**Most informative next dig:** trace the note-on priority argument (r5 into `0x193E0C`) upstream to
its sequence-data source and read the MML `SET_PRIORITY` handler. It confirms the
`playerPrio + trackPrio` computation, is the first probe into the **SeqTrack** module (early signal
on whether the parser is also a clean port), and directly feeds the caesar fix — teaching the
converter to *preserve* priority so a downstream player can steal correctly.

**Caveats.** How `0x14F3F4` is invoked was not byte-traced (no direct `bl` caller, no literal-pool
hit) — immaterial to the policy, but don't assert the call path. "1:1 port" is *behavioural*, not
byte-identical (ARM/VFP vs Wii PPC; offsets are 3DS-specific — `0x60`/`+0x40` here vs Wii
`0x12C`/`+0xB4`). All offsets are MiiPlaza's SDK-5.2 build; the logic is SDK-invariant, exact
offsets may shift in other titles.

---

## Session 4 (2026-07-13) — sequence-variable machinery: CTR ground truth, and a real NW4C≠NW4R divergence

Dug for the convert-time variable VM (see HISTORY). All from MiiPlaza `code.bin`, ARM mode,
capstone-only, anchored at the Session-3-adjacent dispatcher find `MmlParser::CommandProc @
0x2E32D4`; the `Parse` command-fetch loop is at `0x2E3B80`, reaching CommandProc for extended
ops with `r2 = 0xF000 | subop` (`0x2E40C0`).

**The 18 variable/comparison ops, byte-verified.** Extended second-bytes `0x80–0x8B` (setvar,
addvar, subvar, mulvar, divvar, shiftvar, randvar, andvar, orvar, xorvar, notvar, modvar) and
`0x90–0x95` (cmp eq/ge/gt/le/lt/ne, exactly that order). Highlights: divvar (`0x2E3A48`) and
modvar (`0x2E3AC8`) are **÷0-guarded** (`cmp r6,#0 / beq` → variable unchanged, no fault; the
signed div/mod helper is `0x236DE0`, quotient r0 / remainder r1); shiftvar (`0x2E3A6C`) is LSL
for a non-negative operand, ASR by `-op` for negative; **notvar (`0x2E39B4`) is `*var = ~operand`
(`mvn r0, r6`) — it never reads the variable** (GotaSequenceLib's implementation of this op is
garbled — do not crib it); randvar (`0x2E3A84`) is `(rand16()·(|op|+1)) >> 16`, sign-restored —
uniform inclusive `[0, |op|]`, LCG at `0x211D94` (mult `0x19660D`, incr `0x3C6EF35F`).
Comparisons store to **cmpFlag = SeqTrack+0x24** (`strb` @`0x2E3AFC`), init **true** in
`SeqTrack::InitParam` (`0x191FC4`: `mov r0,#1` → `strb [r4,#0x24]`).

**Variable scoping (GetVariablePtr, split across `0x1C7E1C`/`0x201B54`):** idx 0–15 → SeqPlayer
locals (`SeqPlayer+0xC8`), idx 16–31 → **process-global array at absolute `0x00407468`** (shared
across all players, persists across songs), idx 32–47 → SeqTrack vars (`SeqTrack+0xA0`) — **16
track variables, not 8**; idx ≥ 48 → NULL, checked, no-op. All three arrays init to **−1**
(fill loops `0x12D2C0` global / `0x1920E4` track / `0x193414` local) — confirms
`DEFAULT_VARIABLE_VALUE = −1` on CTR.

**The divergence that matters — the `[If]` (0xA2) gate covers Fin on CTR.** In `Parse`, doExec
(r6) = cmpFlag (`0x2E3BF0`), arguments are always consumed, and the gate is checked before
every handler — **including `0xFF` Fin (`cmp r6,#0` @`0x2E4000`: false → return 0, track keeps
playing) and `0xFD` Return (default tail @`0x2E403C`: false → no stack pop)**. The Wii NW4R
decomp returns `PARSE_RESULT_FINISH` for MML_FIN *outside* the gate — **the CTR port moved Fin
inside it**, so `[If] Fin` truncates *conditionally* on 3DS where the Wii engine would truncate
unconditionally. This is the first byte-verified behavioural NW4C≠NW4R divergence in this
project; it directly shaped caesar's VM gate. Only `0xFE` alloctrack escapes the gate
(`0x2E3FEC`: consumes the u16 mask, executes nothing either way — its consumer is the
sequence-open path, not Parse). An `[If]`-skipped comparison therefore also cannot write
cmpFlag (CommandProc is never entered).

Takeaway for the suite: the "clean NW4R port" presumption now has a counterexample — small
control-flow details CAN differ. Byte-verify anything gate- or lifecycle-shaped on CTR before
porting Wii-decomp behaviour into the stage-2 player.

---

## Session 5 (2026-07-16) — DspConfiguration setter family, the ReverbEffect flush site, and the 26-word block layout

The stage-3 de-risk spike: statically locate where Mii Plaza's ARM11 driver writes the 52-byte
`ReverbEffect` block (Citra/Azahar's ~8-year `INSERT_PADDING_DSPWORDS(26)` TODO stub), so the
teakra oracle can replay a config known to engage reverb on real hardware. All addresses are VAs
(load base `0x00100000`; file offset = VA − 0x100000).

**Method integrity note first:** capstone's `disasm()` over the whole `.text` silently halts at
the first literal-pool word, so naive immediate scans return false zeros. Every conclusion below
was drawn only after rebuilding a gap-tolerant disassembly (539,101 instructions, coverage to
`0x310680`).

**The Rosetta Stone — the DspConfiguration setter family.** The driver singleton lives at data
`0x004042D4`; it stores the region-0/region-1 shared-config pointers at `+0x10A0`/`+0x10A4`
(proved by the pipe-2 table-read loop at `0x129D18`, which converts each received word address via
the `ConvertProcessAddressFromDspDram` idiom and lands index 4 in `+0x10A0`), and the write-region
index at `+0x131E`. Every scalar setter resolves `cfg = [driver + [driver+0x131E]*4 + 0x10A0]` and
then matches Azahar's `shared_memory.h` field offset AND dirty bit exactly — `0x215B88`
master_volume `+0x04`/bit 16, `0x215AAC` aux_bus_enable `+0x28`/bits 8–9, `0x2159EC` surround_depth
`+0x1C`/bit 29, `0x136A00` output_format `+0x16`/bit 26, ten-plus in all. That family makes
DspConfiguration writes reliably identifiable in the stripped binary.

**The write sites.** `0x1367D0` is the *delay*-effect flush — its writes match the documented
`DelayEffect` layout field-for-field (enable `+2`, outputs `+6`, work_buffer_address `+8`,
frame_count `+0xC`, then g/a/b), stride 20. Its byte-for-byte sibling **`0x1368B4`** with stride
**52** is therefore the **reverb flush**: `FlushReverbEffect(driver, index, shadow*)` writes the
26-word block to `cfg+0x54` (index 0) / `cfg+0x88` (index 1), gated by the block's own word-0
dirty bits, then sets `DspConfiguration.dirty_raw |= 0x1000/0x2000` — exactly Azahar's
`reverb_effect_0/1_dirty`. A whole-`.text` scan found no other writer reaching `cfg+0x54` (the
command-interpreter at `0x12FA38` with its many `orr #0x1000` writes an indirect shadow, not the
config region — excluded). Supporting sites: `0x1299A8` per-effect flush loop, `0x12983C`
`SetReverbEffect`, `0x13B51C` the float-param→packed-word converter (caller `0x22A4A8`, the
3-aux-bus updater).

**The recovered 52-byte `ReverbEffect` layout** (byte offsets inside the block; the first three
fields parallel the documented DelayEffect):

```
+0x00  w0      dirty_raw u16    (bit0 = enable, bit1 = u32 block, bit2 = coeffs)
+0x02  w1      enable    u16    gated by bit0
+0x04  w2      (padding — never written)
+0x06  w3      outputs   u16    gated by bit2
+0x08  w4–5    work_buffer_address u32_dsp   gated by bit1   ← engage-vs-bypass field
+0x0C..+0x18   w6–13   four more u32         gated by bit1
+0x1C..+0x32   w14–25  twelve u16 coefficients   gated by bit2
```

**The values are runtime-computed, not static.** The packer `0x13B51C` reads a heap reverb
object's float params (`obj+0x18/+0x1C/+0x20/+0x24` each ×255.0 packed to gain/level bytes;
`obj+0x28` ×256.0 clamped to [4096, 8191] — a delay-line length; more from `obj+0x34`). A
`.rodata`/`.data` scan found no 26-word template and no NW4R `FxReverbHi` default cluster
(`{.02, 3, .6, .4, .1, 1}`). So the exact engaged bytes Mii Plaza uses require a live read
(Luma 3GX tap of the config region while `BGM_DEN_EMPTY_LANDSCAPE` plays — already on the
roadmap's analog-free capture program) or a structured sweep with words 0–5 held valid.

**Replay skeleton for the oracle** (target addresses from the firmware's own struct table, also
embedded in `code.bin` at file `0x255440` = firmware `+0x340`): `dsp_configuration` = DSP word
`0x9430` → teakra DspMemory byte `0x52860` (region 0) / `0x72860` (region 1); `reverb_effect[0]` =
`cfg+0x54` → byte `0x528B4` / `0x728B4`. Write the full block first (w0 `dirty_raw=0x0007`, w1
`enable=1`, w3 `outputs=1`, w4–5 = a **valid non-zero DSP work-buffer address** — this field
decides engage vs silent bypass — w6–25 from capture/sweep), *then* OR `0x1000` into the config
`dirty_raw`, with `aux_bus_enable[0]=1` (`+0x28`, dirty `0x100`) and the source's `gain[1]/gain[2]`
non-zero, writing both regions identically to sidestep the frame-parity double-buffer. Full
recipe + analysis scripts: the stage-3 session records (HISTORY 2026-07-16).

---

## Session 6 (2026-07-16) — the `0xB6` bank-select verdict: **CONFIRMED-SLOT**

The open semantics question (ROADMAP battery-v2 bullet): is `0xB6 <arg>`'s argument a **global**
index into the archive's `CbnkRecords`/INFO bank table (caesar's current reading, in both the
player and convert-time handling), or an index into the **sound's own up-to-N INFO bank SLOTS**
(caesar parsed only slot 0 until #4)? **It is a SLOT index.** High confidence — the whole chain from the
opcode handler to the per-sound bank array was byte-traced this session (capstone-only, gap-tolerant
disassembly of MiiPlaza `code.bin`, load base `0x00100000`; the base title's SDK-5.2 MeetSound
build, same binary as sessions 1–5). caesar's global reading is wrong the moment a track issues
`0xB6` with `arg >= 1` on a sound that declares more than one bank.

### Why the corpus couldn't tell them apart

The `0xB6` argument's **default is 0** (`SeqTrack::InitParam` @ `0x192028` does
`strb r5(=0), [track+0x4D]`), and slot 0 **is** the sound's primary bank — exactly the single bank
id caesar reads from the SEQ INFO today. So for every sequence that never issues `0xB6`, or issues
it only with `arg 0`, the slot reading and the global reading coincide. They diverge only when a
track selects `arg >= 1` **and** the sound's INFO declares a second bank: caesar fetches global
`CbnkRecords[arg]` (an unrelated archive bank → wrong instrument), where the engine fetches the
sound's own bank **slot** `arg`.

### The evidence chain (all byte-verified, `[self]`-re-disassembled)

1. **The opcode just stashes a raw byte.** `MmlParser::CommandProc` (`0x2E32D4`; the dispatcher
   from Session 4) resolves `r4 = track + 0x1C` (`0x2E32EC`) and `r0 = arg & 0xFF` (`r7 = arg`,
   `0x2E32DC`/`0x2E32FC`). The `0xB6` arm is two instructions:
   ```
   0x2E3390  cmp   r2, #0xb6
   0x2E3394  strbeq r0, [r4, #0x31]     ; SeqTrack[+0x4D] = arg & 0xFF   (the "bankNo" field)
   0x2E3398  beq   0x2E3368             ; -> return
   ```
   No indexing, no bounds check at store time — it is a plain per-track byte. (Program-change `0x81`
   is the neighbour: `0x2E3520` stores a u16 prgNo to `SeqTrack[+0x50]`.)

2. **Note-on reads that byte and hands it to the resolver.** The note path in `MmlParser::Parse`
   (`0x2E3B80`) virtual-calls `driver->vtable[1]` (thunk `0x2E3B44`) → the real
   `SeqTrack::NoteOn` at **`0x191BD0`**. There:
   ```
   0x191CCC  ldr   r0, [r6, #0x50]      ; prgNo (into the note-on param block at sp)
   0x191D00  ldrb  r1, [r6, #0x4d]      ; bankNo  (r6 = SeqTrack)
   0x191D04  ldr   r0, [r6, #0xc0]      ; player  (SeqTrack[+0xC0] = owning player)
   0x191D08  bl    0x1937EC            ; resolve -> returns a Channel (r5), or NULL -> note dropped
   ```
   `SeqTrack[+0xC0] = player` is corroborated by `CommandProc` (`ldr sb,[r1,#0xc0]`) and by the
   track-attach helper `0x193A8C` (`str player, [track+0xC0]`).

3. **The resolver dispatches to the per-sound note-on callback.** `0x1937EC` is a thin tailcall:
   ```
   ldr r0,[player+0x78]   ; the note-on callback (a per-sound object)
   ldr r1,[r0]            ; its vtable
   ldr r4,[r1,#8]         ; vtable[2]
   ; -> callback->vtable[2](this=callback, r1=player, r2=bankNo, r3=paramBlock)
   ```
   So the argument reaches the callback as an integer `bankNo`. The callback lives at
   `player+0x78`.

4. **The player's banks are a PER-SOUND slot array, populated from the sound's own INFO.**
   `SeqPlayer::Setup` (`0x193EB8`) sets `player+0x78 = StartInfo[+0xC]` (the callback) and then runs
   the decisive copy loop:
   ```
   0x193EF0  ldr r0,[player+0x134]      ; the inner SeqPlayer
   0x193EF8  ldr r0,[r0,#8]             ; numBanks  (a per-sound count)
   ; for i in [0, numBanks):
   0x193F18  ldr sl,[StartInfo + i*0x30 + 0x14]   ; the i-th resolved bank pointer (from the sound)
   0x193F98  str sl,[player + i*0x30]             ; -> player bank SLOT i
   ```
   The `StartInfo` bank slots themselves are filled by the start-info builder `0x2E1F6C` from the
   sound's **own** bank-reference table: it loops `i in [0, [accessor+0x14])` (the sound's declared
   bank count) calling the bound-checked accessor `GetBankRef(i)` (`0x2E45EC`:
   `cmp index, count; movls r0,#0` → NULL past the end) and stores each resolved bank into
   `StartInfo + i*0x30 + 0x14`. This build **caps the stored slots at 2** (`0x2E1FDC cmp r4,#2`),
   i.e. MeetSound (SDK 5.2) sequence sounds carry up to **2** banks; the format's field is wider
   ("up to 4"), later SDKs may populate more, but the count is always data-driven from the INFO.

5. **No global bank table is ever consulted on the note-on path.** Every bank the note-on can reach
   was loaded into this player's slots from *this sound's* INFO. There is no archive-wide
   `CbnkRecords`-style array indexed by a note-on `bankNo` anywhere in the chain. Ergo the argument
   is a slot index into the sound's ≤N loaded banks. **CONFIRMED-SLOT.**

### This also explains the silent `0xB6` battery — retire the diagnostic

The `slot-vs-global open` battery diagnostic (`capture-cartridge/README.md`, "Why two tracks / no
`0xB6`") is now settled by the disasm, not needed as a probe. Under slot semantics the silent
battery is exactly the expected outcome: the cartridge hijacked a **BGM** INFO entry (which loads a
single bank into slot 0) but kept the **SE's** command stream, whose `0xB6` selects slot `>= 1`.
`GetBankRef`/the player slot for an index past the hijacked entry's `numBanks` returns NULL →
`NoteOn`'s `0x1937EC` returns NULL (`0x191D0C movs r5,r0; beq bail`) → the note is dropped → silence.
(The competing "global index at an unloaded bank" story predicts the same silence, which is why the
battery was only ever weak evidence; the disasm is the decider.)

### Key addresses (MiiPlaza `code.bin`, base `0x00100000`)

| vaddr | what |
|---|---|
| `0x2E3390`–`0x2E3398` | `0xB6` handler: `strb (arg&0xFF) -> SeqTrack[+0x4D]` (bankNo), then return |
| `0x2E32EC` | `CommandProc` sets `r4 = SeqTrack + 0x1C` (so `+0x31` = track `+0x4D`) |
| `0x192028` | `SeqTrack::InitParam`: `strb 0 -> [+0x4D]` — **default bankNo = 0 = slot 0** |
| `0x2E3520` | `0x81` prg-change: `str prgNo(u16) -> SeqTrack[+0x50]` (the sibling field) |
| `0x191BD0` | `SeqTrack::NoteOn`: reads `[+0x4D]` bankNo, `[+0x50]` prgNo, `[+0xC0]` player |
| `0x191D00`–`0x191D08` | the load of bankNo + the `bl 0x1937EC` resolve call |
| `0x1937EC` | resolver: tailcall `[player+0x78]->vtable[2](player, bankNo, param)` |
| `0x193EB8` | `SeqPlayer::Setup`: copies `numBanks` bank ptrs from `StartInfo` into player slots (`+i*0x30`) |
| `0x193EF8` | `numBanks = [innerSeqPlayer+8]` — the per-sound bank count (loop bound) |
| `0x2E1F6C` | start-info builder: loads the sound's bank refs into `StartInfo[+0x14 + i*0x30]`, cap 2 |
| `0x2E45EC` | `GetBankRef(i)`: bound-checked (`index >= count → NULL`) accessor over the sound's bank table |
| `0x1937EC`+`0x78` | player field `+0x78` = the note-on callback; `+0x134` = inner SeqPlayer (banks `+0`, count `+8`) |

SeqTrack fields recovered here: bankNo `+0x4D`, prgNo(u16) `+0x50`, player back-ptr `+0xC0`;
TrackParam sub-block base `+0x1C`. Offsets are MeetSound SDK-5.2; logic is SDK-invariant.

### What must change in caesar if we act on this (SLOT wins) — IMPLEMENTED by #4 (2026-11-29)

> Status: done. `CsarCseq::BankSlots` holds the counted slot table (up to 4, not the MeetSound build's cap of 2; see HISTORY "#4"); the player resolves a per-track slot at note-on and drops the note on a missing or empty slot. The plan below is kept as the record of what was scoped.

Two edits, plus the convert-time cosmetic. The INFO parser and the player bank plumbing are the
substance; both are load-bearing because the *default* already coincides, so only multi-bank sounds
with `0xB6 arg>=1` are currently mis-rendered.

- **INFO parser — read all bank slots, not just slot 0.** `src/Csar.cpp` (`ParseInfo`, the CSEQ
  record loop ~L423-446) currently reads a *single* bank at the bank-reference sub-structure:
  `pos += cseq.CbnkOffset; cseq.BankIndex = Ctx.ReadFixLen(pos, 2);`. The sub-structure is a table
  of up to 4 bank `ItemId`s (the engine's `GetBankRef(i)` walks a counted array). Parse the count
  and read each slot's `ItemId` into a small `std::vector<uint32_t> BankSlots` (resolve each `ItemId`
  → `CbnkRecords` index the same way the current single read does). Keep `BankIndex` = slot 0 for
  back-compat / default. (`CseqRecord` in `src/Csar.hpp` gains the vector.)
- **Player/VM bank plumbing — treat `0xB6` as a slot index.** `src/play/SeqRuntime.cpp`: the `0xB6`
  handler (~L1143) does `t.bankIndex = v;` treating `v` as a global `CbnkRecords` index, and
  `getBank(arch, ev.bankIndex)` (`src/play/CaesarPlay.hpp`/`.cpp`) looks it up globally. Change so
  the `0xB6` argument selects `arch.bankSlots[v]` (the per-sound slot list parsed above), i.e. store
  the *resolved* `CbnkRecords` index for slot `v`, or clamp/drop when `v >= slotCount` (mirroring the
  engine's `GetBankRef` NULL → note-dropped). `LoadedArchive`/`SequenceInfo` need to carry the
  slot list (populate from the new `CseqRecord::BankSlots`). `defaultBankIndex` stays = slot 0.
- **Convert-time `0xB6` (cosmetic).** `src/Cseq.cpp` (~L1697) still just warns "mid-sequence bank
  select not implemented". If/when it emits CC0, the slot index must be mapped through the sound's
  slot list to the resolved bank before co-designing CC0 with Cbnk's SF2 bank layout — do not emit
  the raw `0xB6` arg as a bank number.

Gate: this changes player output (and eventually `.mid`/SF2). Verify with the multi-bank sounds
first (a corpus scan for entries whose SEQ INFO declares `slotCount >= 2` **and** whose sequence
contains a `0xB6 arg>=1` finds the sounds that actually change); the vast default-only majority stays
byte-identical.

---

## Why the RE stops here — *for the SF2/MIDI exporter only*

> **Scope correction (2026-07-09, later the same day).** Everything in this section is correct
> **conditional on caesar's output being SoundFont2 + MIDI.** The project's actual goal is a BCSEQ
> tool suite including a console-accurate **player**, which has no format between it and the
> speaker. Under that scope this verdict inverts: the reverb is *required*, and the ARM11
> `nw::snd` **sequence runtime** (voice stealing, LFO, variables/conditionals/random, tie,
> portamento) becomes the critical path — none of which an exporter ever needed. See
> `SUITE-DESIGN.md` (formerly the "Beyond the converter" section of `ROADMAP.md`).
>
> What survives unchanged: **Teak disassembly is still not the way in.** Recover the reverb
> behaviourally by running the real firmware in `teakra` offline, impulsing the aux bus, and
> fitting a comb+allpass model to the captured tail — then validate against a New 3DS line-in
> capture. And do **not** crib `ogws`' `snd_FxReverbHi.cpp`: it wraps the Wii's PowerPC-CPU
> `AXFXReverbHi*` SDK calls, so lifting it would import *Wii* reverb into a 3DS player.



**SoundFont2 and MIDI cannot carry a reverb algorithm.** SF2's only reverb hook is generator 16
`reverbEffectsSend`, a 0–1000 *send amount* into the **player's own** effects unit; the spec
declines to define any reverb algorithm and says the unit is optional and player-dependent. MIDI's
only hook is CC91 (reverb send depth). Neither can hold an impulse response, room size, decay
time, or coefficients. caesar already emits `0xD9 → CC91` and `0xDA → CC93`, so **it is already at
the format ceiling.** FluidSynth would apply Freeverb (8 comb + 4 allpass; four knobs — roomsize,
damping, width, level) — not the 3DS reverb, and not adjustable into it, because Freeverb is not a
convolution reverb.

So even with the exact Teak coefficients in hand, there is nowhere in caesar's output to put them.
The only faithful consumers would be (a) shipping a separate convolution-IR `.wav`, or (b) caesar
growing an offline renderer — both outside "the maintained, correct BCSAR → SF2/MIDI converter".
Treat Teak disassembly as a *separate hobby project* (a standalone faithful 3DS reverb IR or
plugin), never as a caesar feature. Baking reverb into the samples is also wrong: it is a mix
send, not a per-sample property; it kills dry/wet control, breaks SF2 loop points, and bloats
tails.

---

## Corrections to earlier claims in this file

- The embedded firmware starts at file offset **`0x255100`**, not `0x255200` — that is the magic,
  which sits at firmware `+0x100`, after the RSA-2048 signature.
- Each firmware's `content size` field at `+0x104` **includes** the `0x100` signature. Hashing
  `magic … magic+size` overshoots by `0x100` bytes and yields a wrong digest.
- DSP1 header layout: the segment count is 1 byte at **`+0x10E`** (`+0x10F` is flags), and segment
  records are **`0x30`** bytes, not `0x2C`. A `0x2C` stride yields a bogus 3-segment count.
- "The dumped firmware is effectively shared across titles … a once-off extraction, not a per-game
  problem" — **overstated**. Three distinct images across the five extracted titles:
  Mii Plaza `sha256 944b40b5…` (`0xC288`, SDK 5.2-era; 5 segments, PROG `0x1E5A` + `0x8CA6`);
  eShop = Photos/Camera = System Settings, byte-identical `sha256 8e213f3e…` (`0xC25C`; 5 segments,
  PROG `0x1E5C` + `0x8C78`); and 3DS Sound `sha256 5c03dd63…` (`0x34B1A`, `layout 0xFFFF`, 6
  segments, 3 PROG totalling ~210 KB — the AAC-capable firmware, matching its `plain.bin` tags for
  TMC `AACDec`/`M4ADemux`/`MP3Dec` and Nintendo `DSPAACEnc_1_0_0`). Only the DSP *program* code and
  the AAC data differ: the special segment (word `0xEF29`, `0x214` B) and two DATA tables (`0x854`
  and `0x24`) are byte-identical in **all five**, and the `0xC10` table is shared by the four
  non-AAC titles. Per-SDK-generation, not once-off — and not per-game either.

---

## Session 7 (2026-07-16) — the pan-lane verdict: **pan 0 → RIGHT (CONFIRMED), and the pan LAW is NOT sqrt**

> **Superseded by Session 8 (2026-11-26). Do not act on this section.** The routine it
> reads as the pan law (`0x14AFB8`, reached through `0x14B174`) is the one-pole low-pass
> filter, and its two tables are a sine/cosine table and a table of cutoff frequencies in
> Hz. Its "linear crossfade" law and its "pan 0 → right" verdict have no support in the
> binary. The real pan path, the real law (a 257-entry sqrt table, `/63` centre) and the
> direction (pan byte 0 → DSP lane 0, the left output) are in Session 8, Q3, and were
> confirmed the same day by reading the live DSP gains off the console through the DSP
> tap (HISTORY, 2026-11-26). The text below is kept as the record of what was believed.

Settled the open direction question behind caesar's shipped pan fix (`src/play/Dsp.cpp`, commit
`9769a96`): does pan value 0 route to the front-LEFT or front-RIGHT DSP lane? **Front-RIGHT.**
The lane assignment is established **purely from the binary** (independent of the capture rig's
`ch0 = 3DS-left` labeling, which was the fix's only prior support). Capstone-only, gap-tolerant
disasm of MiiPlaza `code.bin`, load base `0x00100000`. All `[self]`-re-disassembled.

### The full front-L/R pan chain (traced end-to-end)

1. **The pan routine is `0x14AFB8`** (its `push` is at `0x14AFC8`, the address the earlier memo
   recorded; the routine does scalar setup before spilling). It is a **leaf that computes two
   16-bit gains and pushes them to the voice's DSP source.** Input `r1` = a **0..16000 pan
   *position*** (clamped `movhi #0x3E80`), NOT a 0..127 byte. Literals: scale `1/125` (`0x14b034`),
   `2.0`, `1.0`, `32768.0`. The transcendental `bl 0x211224` is a **256-entry COSINE table**
   (`0x31F95C`; `g(x)=cos(π·x/128)`, verified: `g(0)=1, g(64)=0, g(128)=−1`). With `t=cos(π·pos/16000)`
   and `a=2−t`, it computes `orig = √(a²−1) − a`, then stores `gainA=(orig+1)·32768 → obj+8` and
   `gainB=−orig·32768 → obj+0xa` (the second negated via `rsb`). **`gainA + gainB ≡ 32768`** — a
   **linear crossfade** (constant-*sum*), NOT the constant-*power* `√(pan/127)` caesar models.
2. Tailcall `0x14D030 → 0x14D708` copies the packed word `{obj+8 low, obj+0xa high}` into
   `dspSource+0x10` (dspSource = the lower DSP voice's `+0x68` ptr) and sets dirty bit 3 (`0x8`).
   **`0x14D708` has exactly one caller** (this routine) — so the front pair is written *only* here.
3. **Commit `0x14D474` (dirty bit 3):** `ldrsh r2,[dsp+0x10]` (gainA) / `ldrsh r3,[dsp+0x12]`
   (gainB) → `bl 0x145E38(driver 0x004042D4, voiceIdx, gainA, gainB)`.
4. **`0x145E38` writes the DSP-RAM SourceConfiguration, in order:**
   `strh gainA,[slot+0x3c]` then `strh gainB,[slot+0x3e]`, then `orr dirty |= 0x800000`. The
   sibling `0x145E98` (bit 4) writes **five** more s16 gains to `slot+0x40..0x48` (rear + aux).
   So the per-voice gain block is s16 `[FL@+0x3c, FR@+0x3e, RL@+0x40, RR@+0x42, aux…]` — **channel 0
   (front-L) is the first/lowest, channel 1 (front-R) second.** (Note: this is s16 at `+0x3c`, NOT
   the f32-at-`+0x04` that `surround-probe/partb` guessed from the Azahar HLE model — that layout
   was never console-verified; the real driver uses this one. The **channel order** L-before-R is
   unchanged and is what matters.)

**⇒ front-L (channel 0) = gainA = `obj+8`, which GROWS with the pan position; front-R (channel 1) =
gainB = `obj+0xa`, which SHRINKS.** At the low pan extreme the routine emits gainA≈0.016 (L muted),
gainB≈0.984 (R full). This is the exact mirror of caesar's `mgL=√(pan/127)` (grows→L) /
`mgR=√(1−pan/127)` (shrinks→R). **Same lane assignment ⇒ pan 0 → L muted → RIGHT. `9769a96`
CONFIRMED, no revert.**

### The value plumbing (context; direction corroborated 3 ways)

`Voice::SetPan` (`0x14C398`) sets `Voice+0x38` + dirty `0x10`; the per-frame sync `0x1499FC` converts
it via `0x14B174` (float `s0∈[0,1]` → position: `<0.1356→80`, `[0.1356,0.9)→`exp LUT `0x325B90`,
`≥0.9→`**disable**, switching the source to the full quad-matrix path `0x14C48C`). `s0 = playerPan
[player+0x24] + 1.0`. The note-pan byte (`+0xd`: byte0→−63/63=−1, byte127→+1, monotone) feeds a
separate field (`Voice+0x30`, the surround/quad path), not the 2-gain front pan. That the pan
*command* value 0 lands at the position minimum (front-L muted) rests on: (a) the standard monotone
convention, (b) the byte→signed encoding above, and (c) the console battery (byte 32 → L 4.83 dB
*below* R; byte 96 → L *above* R ⇒ L rises with the byte, matching front-L=gainA rising with
position). The **lane assignment** (the rig-independent crux) is proven from the binary; the sign is
triangulated.

### Consequence for caesar (beyond the confirmed direction)

The pan **law** is wrong-shaped, though the **direction** is right. The engine is a cos-driven
**linear** crossfade (gains sum to 1) over an **exponential** position LUT, with a near-centre
switch to the 12-lane quad matrix — not `√(pan/127)`. caesar's constant-power `sqrt` is an amplitude
approximation (e.g. at position 3200 the console splits ~0.456/0.544 ≈ −1.6 dB; `sqrt` at the same
balance differs). Direction verdict needs no change; the amplitude curve is a candidate refinement
(file under the pan-fidelity follow-up, not a direction bug).

Key addresses (MiiPlaza SDK-5.2; logic SDK-invariant): pan routine `0x14AFB8`; cosine table fn
`0x211224` / table `0x31F95C`; pos-converter `0x14B174` (exp LUT `0x325B90`); `Voice::SetPan`
`0x14C398` (`Voice+0x38`, dirty `0x10`); front-pair flush `0x14D708` (dsp `+0x10`, dirty bit 3);
commit `0x14D474`; **gain writer `0x145E38` → `slot+0x3c`=FL / `slot+0x3e`=FR**; rear/aux writer
`0x145E98` → `slot+0x40..0x48`; quad-matrix path `0x14C48C`/`0x14DEF4`.

---

## Session 8 (2026-11-26) — track mask, length-0 notes, the real pan law, mute/damper/porta, ramps, envelope, dropped arms

Read-only capstone session on MiiPlaza `code.bin` (ARM mode, load base `0x00100000`, VA = file
offset + `0x100000`; SDK 5.2 MeetSound build, same binary as Sessions 1–7). Every address below was
re-disassembled from the raw bytes this session (scripts `re8/d.py`, `re8/xr.py`, `re8/scan.py`,
`pan_law.py`, `re8/wit.py`). **Second witness:** System Settings `code.bin` carries byte-identical
copies of `CommandProc` (at its `0x23FAC4`), `ParseAllocTrack` (`0x1EAB50`), `SetMute` (`0x1E8510`), the
note-length path (`0x24051C`) and the pan-curve function (`0x1BB138`); eShop (SDK 11.2) and Camera
have recompiled but structurally identical `ParseAllocTrack` / `SetMute` / length-0 code; the three
pan-curve tables, the sin/cos table and the LPF Hz table are present byte-identical in all five apps.
"NW4R" below means precedent from the Wii decomp; everything else is read from this binary.

| Q | Verdict | Confidence |
|---|---|---|
| Q1 `0xFE` / `0x88` | Mask allocates the track objects; `0x88` on a track whose bit is clear is a **no-op**; no `0xFE` ⇒ mask = 1 (track 0 only) | confirmed (+ System Settings, eShop) |
| Q2 length 0 | NoteOn gets length **−1 = never auto-released**; with note-wait on, the track also **waits until all its channels have ended** | confirmed |
| Q3 pan law | Constant-power **sqrt** table law (257-entry `sqrt(1−i/256)`); Session 7's tables/routine were the **one-pole LPF**; pan byte 0 drives DSP lane `gain[0][0]` full | confirmed (law); lane→speaker = Azahar precedent, conflicts with the capture rig |
| Q4 `0xDD` mute | 0 off / 1 mute new notes / 2 mute + **release** sounding + detach / 3 mute + **stop** sounding; ≥4 no-op; mute keeps note-wait timing | confirmed (+ eShop) |
| Q5 `0xDF` / `0xCE` | damper = `(arg & 0xFF) >= 64`; porta switch = `arg != 0` | confirmed |
| Q6 `0xC9` | stores key = transpose + arg **and** sets porta on; flag is **sticky** (cleared only by `0xCE 0` / init); origin := last note key after every note | confirmed |
| Q7 ramps | Linear in the **stored control byte**, integer-quantized, advanced **once per sequence tick**; volume then becomes amplitude `(vol·expr·mainVol/127³)²` — no dB table | confirmed |
| Q8 envelope attack | start **−904** (0.1 dB units = −90.4 dB), attack ends when value > −1/32 (same units), updated with **5 ms per Channel::Update**, attack multiplied once per ms inside | confirmed |
| Q9 envelope layout | env at Channel `+0x90`: **decay rate `+0x8`, release rate `+0xC`** (proved by Update's decay/release states) | confirmed |
| Q10 dropped arms | `0xB3` vel range (`vel·r/127`), `0xFB` reset ADSR+hold overrides to 0xFF, `0xDB` main send, `0xDE` **no-op**, `0xB4/0xB5` biquad type / `arg/127`, `0xC6` track priority | confirmed |
| Q11 voices | 1 DSP source per wave channel, clamped to **[1,2]**; `0x7FFF` never-steal exists only in the lower layer and is unreachable from sequence priorities | confirmed |

### Q0 — the dispatcher map (resolved first)

`MmlParser::CommandProc @ 0x2E32D4` is ARM, no Thumb. Args: `r1` = SeqTrack, `r2` = command,
`r3` = arg1 (`r7`), `[sp+0x20]` = arg2 (`r6`, the `_t` time), `r4 = track+0x1C` (so `[r4+N]` =
track `+N+0x1C`), `r0 = arg & 0xFF`, `r1 = arg − 0x40` (both computed before the compare tree,
`0x2E32FC`/`0x2E3304`). A compare tree splits on `0xCC/0xC0/0xB2/0x8A/…`, then three `ldrlo pc,[pc,rX,lsl#2]`
jump tables, decoded from the words that follow each `ldrlo`:

| table @ | ops | arms |
|---|---|---|
| `0x2E33C8` (`r2−0xC1 < 11`) | `0xC1..0xCB` | C1 `0x2E3540`, C2 `0x2E3598`, C3 `0x2E35A0`, C4 `0x2E35A8`, C5 `0x2E35C8`, C6 `0x2E363C`, C7 `0x2E3644`, C8 `0x2E36F8`, C9 `0x2E373C`, CA `0x2E3660`, CB `0x2E3678` |
| `0x2E3418` (`r2−0xCD < 12`) | `0xCD..0xD8` | CD `0x2E3690`, CE `0x2E3754`, CF `0x2E3658`, D0–D3 `0x2E3698..0x2E36B0`, D4 `0x2E3878`, D5 `0x2E3590`, D6 `0x2E37A4`, D7 `0x2E35F8`, D8 `0x2E3768` |
| `0x2E346C` (`r2−0xDA < 6`) | `0xDA..0xDF` | DA `0x2E3794`, DB `0x2E379C`, DC `0x2E35F0`, DD `0x2E3530`, **DE `0x2E3368` (= the shared `pop {…,pc}` return)**, DF `0x2E36E4` |

Direct compares: `0xCC` (`0x2E3308`), `0xC0` (`0x2E3318`), `0xB0/B1/B3/B4/B5/B6/BF`, `0xD9` (`0x2E33FC`),
`0xE0/E1/E3/FB/FC/FD`, `0x81/0x88/0x89/0x8A`. Argument types come from `Parse @ 0x2E3B80` (high-nibble
table at `0x2E3CB4`) and `ReadArg @ 0x1C7CCC` (type 1 u8, 2 u16 BE, 3 VLQ, 4 random, 5 variable):
`0xB0–0xDF` read a **u8** (sign-extended only for `0xC3` and `0xC4`, `0x2E3F60`); `0xE0–0xEF` read a
**s16**; `0xA3/0xA4/0xA5` select the type of the second (time) argument (s16 / random / variable).

### Q1 — track allocation mask (`0xFE`) and OpenTrack (`0x88`)

**`ParseAllocTrack @ 0x194488`** (one caller, the sequence-start path `0x18F9C4`):
```
0x194490  ldrb   r1, [r3, r0]!        ; first byte of the sequence at seqOffset
0x194494  cmp    r1, #0xfe
0x194498  movne  r1, #1               ; no 0xFE  -> mask = 1 (track 0 only)
0x19449c  strne  r1, [r2]
0x1944a0  bne    0x1944b8             ;            offset unchanged
0x1944a4  ldrb   r1, [r3, #1]         ; 0xFE hi lo
0x1944a8  ldrb   r3, [r3, #2]
0x1944ac  add    r0, r0, #3           ; track 0 starts AFTER the 0xFE command
0x1944b0  orr    r1, r3, r1, lsl #8   ; mask = big-endian u16
0x1944b4  str    r1, [r2]
```
The mask travels in a driver command (type `0xC`, built at `0x190E54`, mask at `cmd+0x18`) to the
command handler `0x1493A4`, which calls **`SeqPlayer::Setup @ 0x14C14C(player, allocator, mask, cb)`**:
```
0x14c170  tst   r0, #1 / addne r5,#1 / lsrs r0,#1   ; popcount(mask)
0x14c18c  blx   allocator->vtable[4]                ; allocatable track count
0x14c190  cmp   r5, r0 ; ble ok                     ; too many bits -> Setup aborts (sound never starts)
0x14c1b8  tst   r4, #1 ; beq next                   ; for each SET bit only:
0x14c1d0  blx   allocator->vtable[2]                ;   track = AllocTrack(player)
0x14c1e8  str   r7, [player + i*4 + 0x88]           ;   player->tracks[i] = track
0x14c1f0  strb  r1, [track, #4]                     ;   track->number = i
0x14c1fc  lsrs  r4, r4, #1 ; add r5,#1 ; bne loop
```
Slots start NULL (player init loop `0x19343C..0x193458` stores 0 into all 16). **OpenTrack** arm
`0x2E37E4` and `GetPlayerTrack @ 0x14BE8C`:
```
0x14be8c  cmp    r1, #0xf ; addle r0, r0, r1, lsl #2 ; movgt r0, #0 ; ldrle r0, [r0, #0x88] ; bx lr
0x2e37e4  mov    r1, r7 ; mov r0, sb            ; (trackNo, player)
0x2e37ec  bl     0x14be8c                       ; GetPlayerTrack
0x2e37f0  movs   r5, r0
0x2e37f8  beq    return                         ; bit not set (or N>15) -> NO-OP
0x2e37fc  cmp    r5, r8 ; beq return            ; opening yourself -> no-op
0x2e3804  bl     0x201b68                       ; SeqTrack::Close (release+detach its notes)
0x2e3814  bl     0x14d8a0                       ; SetSeqData(base=[cur+0x1C], offset=arg2)
0x2e3820  b      0x14d8b0                       ; Open: clears wait/flags, open=1 (track+5)
```
Answers: **a `0x88` to a track whose mask bit is clear finds no track object and does nothing.** A
sequence with **no `0xFE` gets mask 1 → only track 0 exists**, and every `0x88` to tracks 1–15 is a
no-op. Re-opening an already-open track first closes it (its sounding notes go to release). The
sequence starts by opening track 0 only (`0x14BDAC`: `ldr r4,[player+0x88]; cmp r4,#0 … beq`): in this
SDK a mask **without bit 0** leaves track 0 absent and the sequence silent.
**SDK drift (eShop SDK 11.2, `0x2DB76C`):** the same routine adds `orr r1, r1, #1` after building the
mask — later SDKs force track 0 on. Mid-stream `0xFE` is consumed and ignored by `Parse` (Session 4).
Confidence: confirmed; System Settings byte-identical, eShop/Camera same shape.

**What a re-open resets (read 2026-11-27, after battery v5).** `SetSeqData @ 0x14D8A0` stores the
base at `+0x1C` and base + offset at `+0x20`. `Open @ 0x14D8B0` is four stores and nothing else:
```
0x14d8b0  mov r1,#0 ; strb r1,[r0,#0x4a]   ; note-finish wait = 0
0x14d8b8  strb r1,[r0,#0x40]               ; call-stack depth = 0
0x14d8c0  str  r1,[r0,#0x44]               ; wait = 0
0x14d8c4  strb r2(=1),[r0,#5]              ; open flag
```
Every other field `InitParam @ 0x191FC4` sets is left as it was: cmpFlag `+0x24`, note-wait `+0x25`,
tie `+0x26`, the portamento flag `+0x4B`, the bank `+0x4D`, volume, pan, the sixteen track variables
at `+0xA0`. `InitParam` runs when the track object is set up for the sound, not at an open. So **a
re-opened track keeps its parameters**; the console showed it for volume and pan (battery v5, A4:
a track set to volume 40 and pan 0 played its next routine at both).

**A finished track is given back.** The player loop (`0x193508..0x193584`) visits slots 0 to 15 in
order, reading each slot when it gets to it. For a track whose `ParseNextTick @ 0x1918E8` returns
negative:
```
0x193550  bl   0x201b68                    ; SeqTrack::Close
0x193554  ldr  r0,[player,#0x7c]           ; the track allocator
0x193558  ldr  r1,[slot,#0x88] ; ldr r2,[r0] ; ldr r2,[r2,#0xc] ; blx r2   ; free the track object
0x193568  mov  r0,#0 ; str r0,[slot,#0x88] ; the slot is NULL from here on
```
So `GetPlayerTrack` returns NULL for that index afterwards: **a track that has reached Fin cannot be
opened again** for the rest of the play (battery v4: every later `0x88` to such a track stayed
silent, the next loop pass included). The visiting order gives the same-tick cases: a `0x88` from a
lower index in the tick the target reaches its Fin still finds the object, and the target then runs
its new routine when the loop gets to it (battery v5, B1); from a higher index the slot is already
NULL (B2).

### Q2 — a note with length 0

Note path in `Parse` (`0x2E3CD4..0x2E3D7C`):
```
0x2e3ce8  ldrb   sb, [r2]                ; velocity
0x2e3d00  bl     0x1c7ccc                ; length = ReadArg(VLQ)   -> r7
0x2e3d1c  usat   r2, #7, r0              ; key = clamp(note + transpose)
0x2e3d18  ldrb   r1, [r4, #0x2c]         ; mute flag (track+0x48)  -> skip NoteOn if set
0x2e3d34  cmp    r7, #0
0x2e3d38  mvnle  r1, #0                  ; length <= 0  ->  -1
0x2e3d3c  movgt  r1, r7                  ; else length
0x2e3d30  ldrsb  r0, [r4, #0xa]          ; tie flag as 5th arg
0x2e3d5c  blx    ip                      ; -> 0x2E3B44 -> SeqTrack::NoteOn 0x191BD0
0x2e3d60  ldrb   r0, [r4, #9]            ; noteWait (track+0x25, default 1)
0x2e3d68  beq    done
0x2e3d74  str    r7, [r4, #0x28]         ; wait = length (0)
0x2e3d6c  cmp r7,#0 ; moveq r0,#1
0x2e3d78  strbeq r0, [r4, #0x2e]         ; length 0 -> noteFinishWait = 1 (track+0x4A)
```
So `length > 0 ? length : −1` exactly as NW4R. NoteOn puts it in the param block (`0x191CD8..0x191CE0`)
and `Channel::Start @ 0x194048` stores it raw: `str r2, [ch, #0x120]`. The only automatic release is
`UpdateChannelLength @ 0x191B54`, once per tick:
```
0x191b70  ldr   r0, [ch, #0x120] ; cmp r0,#0 ; subgt r0,#1 ; strgt   ; decrement only if > 0
0x191b80  ldr   r1, [ch, #0x120] ; cmp r1,#0 ; bne skip              ; -1 never equals 0
0x191b90  ldrb  r1, [ch, #0x90]  ; cmp r1,#4 ; beq skip              ; already releasing
0x191b9c  ldrb  r1, [track,#0x4c]; cmp r1,#0 ; bleq 0x1940d4         ; damper off -> NoteOff
```
A length-0 note is therefore **never released by time**. What ends it:
- **the voice stopping**: a one-shot wave reaching its end (Channel stop → the channel callback at
  `ch+0x12C` unlinks it from the track list; the unlink routine is `0x191AD8`, NW4R
  `ChannelCallbackFunc` shape) — the CD-master "rings the full wave" behaviour;
- **the track ending**: `Fin` makes `ParseNextTick @ 0x1918E8` return −1 (`0x1919E0 mvn r0,#0`); the
  player loop `0x19353C..0x19356C` then calls `SeqTrack::Close @ 0x201B68`, which **Releases** every
  active channel (normal release rate, `0x201DF8`) and detaches them;
- mute modes 2/3 (Q4), `0xC8` tie on/off or `0xB2` mono on (both call `ReleaseAllChannel(-1)` +
  `FreeAllChannel` at `0x2E372C/0x2E3738`), re-opening the track with `0x88`, voice stealing;
- **a later note on the same track only in mono mode** (`0xB2`: NoteOn reuses the list head and
  overwrites its length, `0x191C68`) or tie mode, or when both channels carry the same non-zero
  key-group byte `ch+0x128` (the old one is released with rate 126, `0x191D18..0x191D50`; field meaning
  probable, not traced to the bank). Ordinary later notes are polyphonic and leave it ringing.
A note that is not in release never stops on envelope level: the −90.4 dB stop test in
`Channel::Update` (`0x149E7C..0x149EA0`) runs only when the envelope state is 4 (release).

**Note-wait on + length 0:** the wait counter gets 0 and `noteFinishWait` is set; `ParseNextTick`
then refuses to parse while the flag is set and the track's channel list is non-empty:
```
0x191960  ldrb  r0, [track, #0x4a] ; cmp r0,#0 ; beq go
0x19196c  ldr   r0, [track, #0xc4] ; cmp r0,#0     ; channel list empty?
0x191974  strbeq r0, [track, #0x4a]                ;   yes -> clear flag, continue
0x191978  bne   return_1                           ;   no  -> track stays parked this tick
```
i.e. the track waits until **every** channel it owns has ended (including earlier notes' release
tails), so a looped sample with length 0 and note-wait on parks the track forever. **Note-wait off:**
no wait, the note rings as above while the track continues. Confidence: confirmed (eShop/Camera/System
Settings carry the same `cmp/mvnle/movgt` triplet at `0x379C5C` / `0x30BEB4` / `0x240524`).

**Added 2026-11-26, re-read after a reviewer asked: the rest of `ParseNextTick`, and what `Fin` does.**
```
0x19197c  ldr r0,[track,#0x44] ; cmp r0,#0 ; ble parse     ; wait <= 0: no decrement
0x191988  sub r0,r0,#1 ; str ; cmp r0,#0 ; bgt return_1     ; wait > 0: count down, parse when it hits 0
0x1919a8  ... blx [vtable+8]   ; cmp r0,#1 ; beq return_-1  ; Parse(); a result of 1 ends the track
0x1919c4  ldr r0,[track,#0x44] ; cmp r0,#0 ; ldrbeq r0,[track,#0x4a] ; cmpeq r0,#0 ; beq 0x1919a8
```
The loop is `while (wait == 0 && noteFinishWait == 0) Parse()`. So a length-0 note under note-wait
ends that tick's parsing (the flag is set, the loop exits) and the track is looked at again from the
next tick: one tick at least. A **negative** length, which only a variable or random argument can
produce, is stored in the wait counter as it is (`0x2E3D74`), and a negative wait is neither counted
down nor equal to 0, so that track never parses again. caesar-play plays a negative length as 0.

The player loop `0x193508..0x193584` runs the tracks in index order, each `UpdateChannelLength
(0x191B54)` then `ParseNextTick`; on −1 it calls `SeqTrack::Close @ 0x201B68`, which calls
`0x201DF8` on every active channel of the list (it sets envelope state 4, release, unless the
channel is already there), detaches each (`0x2021CC`), and clears the list and the track's active
byte. **A note still sounding when its track reaches `Fin` is released there**, whatever length it
has left. `0xC8` and `0xB2`-on reach the same release through `0x191A84` (ReleaseAllChannel) and
`0x1919E8` (FreeAllChannel).

### Q3 — the pan law, exactly (and what Session 7 actually read)

**Session 7's routine and tables are the one-pole low-pass filter, not pan.** Evidence:
- `0x14B174` converts the float at **Voice+0x38** into a value in **80..16000**: `<0.135614 → 80`,
  `≥0.9 → 0x3E80 = 16000`, else `u16 table 0x325B90[(int)((x−0.135614)·30)]`. That table is
  `80,100,128,160,200,256,320,400,500,640,800,1000,1280,1600,2000,2560,3200,4000,5120,6400,8000,
  10240,12800,16000` (24 × u16, 1/3-octave cutoff frequencies in Hz, followed by `0`).
- The per-frame sync `0x1499FC` (dirty bit `0x10`): if the Hz value ≥ 16000 it calls `0x14D668(src,0)`
  (filter off), else `0x14D668(src,1)` then `0x14AFB8(src, hz)`.
- `0x14AFB8` computes `t = cos(2π·hz/32000)`, `a = 2 − t`, `c = a − √(a²−1)` and stores
  `b0 = (1−c)·32768`, `a1 = c·32768` — the textbook one-pole low-pass. At 80 Hz this gives
  b0 = 0.0156, a1 = 0.984 — the "gainA≈0.016 at the low extreme" Session 7 reported.
- `0x145E38` writes those two s16 to `slot+0x3C/+0x3E` and sets dirty `0x800000` = bit 23 =
  Azahar's `simple_filter_dirty`; its sibling `0x145E98` writes five s16 to `slot+0x40..+0x48` with
  dirty `0x1000000` = bit 24 `biquad_filter_dirty`. This matches the live partb dump (the "s16 @ +0x3C
  lanes" were constant per voice because they are filter coefficients).
- `0x31F95C` is a 256 × 16-byte table `{sin, cos, Δsin, Δcos}` of `2πk/256` (row 0 = `0, 1.0,
  0.024541, −0.000301` — what the earlier reader saw); `0x211224` returns the interpolated cos column.
- `Voice+0x38` is the LPF frequency (`0x14C398`, dirty `0x10`), **not** pan.

**The real pan path** (all byte-traced this session):
1. `0xC0` arm `0x2E35D0`: target `= (s8)(arg − 0x40)` into the pan MoveValue at track `+0x72`.
2. `SeqTrack::UpdateChannelParam @ 0x201EB4`: current pan byte `v` (interpolated, `0x201FB4..0x201FCC`),
   `p = clamp(v · (1/63), −1, 1)` (`0x201FD4..0x202000`, literal `0x3C820821` = 0.015873), then
   `chPan = trackExtPan(+0x10) + playerPan(+0x1C) + p · trackPanRange(+0x18, init 1.0) ·
   playerPanRange(+0x5C, init 1.0)` → `ch+0xD4` (`0x202124`).
3. `Channel::Update` (`0x149FB8..0x14A0AC`): `voicePan = ch+0x104 (init/note pan) + ch+0xD4`
   (+ LFO when the LFO target is 2) → **`Voice::SetPan @ 0x210970`** (`Voice+0x30`, dirty `8`).
4. Dirty `8` → `0x14C48C` → per DSP source **`0x14DEF4`** builds a 3×4 f32 gain matrix → `0x14E944` /
   `0x14E970` copy it in order to the DSP-source shadow → `0x145F0C` scales all 12 by the voice
   volume, order preserved → **`0x1487B4`** copies them half-word by half-word to `slot+0x04..+0x33`
   (`gain[3][4]`, Azahar layout) and sets dirty `0xE000000` (gain_0/1/2 dirty, bits 25–27).

`0x14DEF4`, stereo output (`[0x40C778+1] == 1`), pan mode DUAL, one DSP source:
```
0x14df10  vldr   s20, [r5, #0x44]        ; main bus send, clamped [0,1]
0x14df94  ldrb   r1, [r5, #0x2d]         ; pan CURVE (9-way table 0x14DFAC -> {type,0dB,clamp})
0x14e068  ldrb   r7, [0x40c778, #1]      ; output mode 0 mono / 1 stereo / 2 surround
0x14e0b4  vldr   s16, [r5, #0x30]        ; p = voice pan
0x14e110  cmp r6,#0 ; vsubeq s16,s16,s23 ; ; 2-source DUAL: channel 0 gets p-1,
0x14e11c  cmp r6,#1 ; vaddeq s16,s16,s23 ; ;                channel 1 gets p+1
0x14e130  bl     0x2103a8                ; s17 = Curve(p)
0x14e138  vldr   s0, [r8]                ; 0.0  (table 0x328B68 = {0.0, 0.0, 2.0})
0x14e140  vsub.f32 s0, s0, s16
0x14e144  bl     0x2103a8                ; s16 = Curve(0 - p)
0x14e168  vldr   s0, [r8, #4] ; bl 0x210320   ; front = T[0]   = 1.0  (stereo)
0x14e178  vldr   s0, [r8, #8] ; bl 0x210320   ; rear  = T[256] = 0.0  (stereo)
0x14e1b8  vmul.f32 s0, s18, s17          ; front*Curve(p)
0x14e1bc  vmul.f32 s1, s18, s16          ; front*Curve(-p)
0x14e1cc  vmul.f32 s4, s0, s20           ; -> out[0] = gain[0][0]
0x14e1d4  vmul.f32 s6, s1, s20           ; -> out[1] = gain[0][1]
0x14e1fc  vstr s4,[r4] / 0x14e204 vstr s6,[r4,#4]
```
`Curve @ 0x2103A8`:
```
0x2103bc  clamp s0 to [-1, 1]
0x2103e0  vadd.f32 s0, s0, s16 ; vmul s18, s0, 0.5      ; x = (p+1)/2
0x210434  vmla.f32 s17, s18, s0                          ; 0.5 + x*256
0x210444  ldreq r1,=0x362404 / ldrne r1,=0x3623f8        ; surround / stereo table set
0x21044c  vcvt.s32.f32 s0, s17                           ; idx = (int)(x*256 + 0.5)
0x210450  ldr r0, [r1, curveType, lsl #2]                ; table pointer by type
0x210464  vldr s0, [r0 + idx*4]
0x21046c  0dB flag: s0 /= T[128]  (vldr s3,[r0,#0x200])
0x210478  clamp flag: [0,1], else [0,2]
```
Tables (all `.rodata`, 257 × f32, values read from the binary and checked numerically, max error
3e-8):

| set | type | addr | definition | first | T[64] | T[128] | T[192] | last |
|---|---|---|---|---|---|---|---|---|
| stereo (`0x3623F8`) | sqrt | `0x326F04` | `sqrt(1−i/256)` | 1.0, 0.99804, 0.99609 | 0.86603 | 0.70711 | 0.5 | 0.08839, 0.0625, 0.0 |
| | sincos | `0x32770C` | `cos(π/2·i/256)` | 1.0, 0.99998, 0.99992 | 0.92388 | 0.70711 | 0.38268 | 0.01227, 0.00614, 0.0 |
| | linear | `0x327F14` | `1−i/256` | 1.0, 0.99609, 0.99219 | 0.75 | 0.5 | 0.25 | 0.00781, 0.00391, 0.0 |
| surround (`0x362404`) | sqrt / sincos / linear | `0x327308` / `0x327B10` / `0x328318` | front half rescaled to start at 0.8, back half as stereo | 0.8, 0.79927 | 0.75355 / 0.75355 / 0.65 | 0.70711 / 0.70711 / 0.5 | as stereo | as stereo |

Pan-curve byte `Voice+0x2D` (jump table `0x14DFAC`): 0 SQRT, 1 SQRT_0dB, 2 SQRT_0dB_CLAMP, 3 SINCOS,
4 SINCOS_0dB, 5 SINCOS_0dB_CLAMP, 6 LINEAR, 7 LINEAR_0dB, 8 LINEAR_0dB_CLAMP (NW4C `PanCurve` enum
order). The writer of `Voice+0x2D` was not found (no direct `strb`; it is copied in from the sound's
parameters) — the **SQRT** default is fixed by the console data, below.

**(a) Formula** (stereo output, DUAL, mono wave, curve SQRT, no 0 dB flag):
`p = clamp((pan − 64)/63, −1, 1)` (plus init/note/player pan, summed in the same −1..1 domain, then
re-clamped inside Curve);
`lane0 = gain[0][0] = T[(int)((p+1)·128 + 0.5)]`, `lane1 = gain[0][1] = T[(int)((1−p)·128 + 0.5)]`,
`T[i] = sqrt(1 − i/256)`, times main send × voice volume. Constant power, quantized to 257 steps.
Mono output: both lanes `T[128]` = 0.7071. Stereo waves (DUAL): channel 0 uses `p−1`, channel 1
`p+1`. BALANCE (`Voice+0x2C == 1`): channel 0 gets only lane 0 = Curve(p), channel 1 only lane 1 =
Curve(−p).

**(b)** `pan_law.csv` (columns `pan,left,right`, **left := DSP lane 0 = `gain[0][0]`, right := lane
1 = `gain[0][1]`**), generated by `pan_law.py` from the binary's own table bytes. Spot values:
pan 0 → (1.0, 0.0); 1 → (1.0, 0.0) (clamp); 32 → (0.868278, 0.496078) = **+4.862 dB**;
64 → (0.707107, 0.707107); 96 → (0.496078, 0.868278) = **−4.862 dB**; 127 → (0.0, 1.0).

**Check against the console battery:** the measured ±4.83 / 4.82 dB at bytes 32 / 96 match SQRT
(4.862 dB) and rule out SINCOS (7.807) and LINEAR (9.724). So caesar's sqrt shape is right; the
residual differences are the engine's `/63` centre (caesar divides by 127, putting its centre at
64/127) and the 257-step quantization.

**Direction — read this before acting.** The binary sends pan byte 0 (`p = −1`) to **lane 0 =
`gain[0][0]`** at full gain and lane 1 to zero; no negation exists anywhere on the path (checked:
`0xC0` arm, UpdateChannelParam, `Channel::Update`, `0x14DEF4`, `0x145F0C`, `0x1487B4` all
order-preserving). Whether lane 0 is the left speaker is not in this binary. Azahar's HLE mixer maps
lane 0 to left (precedent), and the engine's own stereo handling agrees: a stereo wave's channel 0,
and a stereo stream track's channel 0 (`0x192A38`/`0x192AEC`, pan byte 0 → −63/63), are pushed toward
`p = −1`, i.e. toward lane 0, so lane 0 = left unless every stereo asset plays mirrored. **That says
pan 0 = LEFT, the opposite of caesar's `9769a96` (pan 0 = right).** Session 7's "pan 0 → right" came
from the LPF routine and has no binary support. The 2026-07-16 battery (byte 32 quieter on ch0,
labelled 3DS-left) is the only evidence left for "right"; the rig was signed off as not reversed
only on 2026-07-19. One listen settles it: a sequence with `0xC0 0` on headphones, or a capture of a
known left-only stereo stream on the current rig. Confidence: law confirmed in this binary; lane-to-speaker
mapping precedent only.

**Added 2026-11-26: what the sound designers wrote.** Sounds whose names say left or right pan the
way "byte 0 = left" predicts, in every pair the corpus has: Majora's Mask 3D
`NA_SE_SY_WIN_SCROLL_LEFT` / `_RIGHT` carry pan 0 / 127 (Ocarina 3D, same names: 24 / 104); Mii Plaza
`SE_MEET3_MOVE_MII_LEFT` / `_RIGHT` 32 / 96 and `SE_JOURNEY_PICTRUE_LEFT` / `_RIGHT` 34 / 94 (both
then return to 64); WarioWare Gold `SEQ_S_BOSS_DANCING_LEFT1` / `RIGHT1` 17 / 117. Five pairs, four
archives, three developers, no counter-example (the other LEFT/RIGHT-named sequences carry no pan
command). Read off the converted `.mid` files' CC10, which is the 0xC0 byte plus the 0xDC init-pan
offset (zero unless a sequence sets it). Together with
the order-preserving path above, pan 0 = left unless all of those games play mirrored. A capture on
a two-channel rig remains the only physical check (the current rig's Windows input is dual-mono).

Extra: `0xD7` is **span** (surround pan): `sxtb(arg)` (not `arg − 64`), ramped (MoveValue track
`+0x78`), `/63` clamped to `[0, 2]` (`0x202054..0x20207C`) → `ch+0xD8` → `Voice+0x34` (`0x14C400`). In
surround output mode it drives `front = Curve2(span)`, `rear = Curve2(2 − span)` (`0x14E18C..0x14E1B4`).

### Q4 — track mute (`0xDD`)

Arm `0x2E3530`: `and r1, r7, #0xff ; mov r0, r8 ; b 0x191ef8` → **`SeqTrack::SetMute @ 0x191EF8`**:
```
0x191efc  cmp   r1, #0 ; strbeq r6(=0), [r0, #0x48] ; beq ret   ; 0: mute flag off
0x191f10  cmp   r1, #1 ; mov r7,#1 ; strbeq r7, [r0,#0x48] ; beq ret ; 1: flag on, notes untouched
0x191f20  cmp   r1, #2 ; beq mode2
0x191f28  cmp   r1, #3 ; bne ret                                ; >=4: no-op
; mode 3:
0x191f3c  bl    0x2021cc        ; detach channel callback (ch+0x12C/0x130 = 0)
0x191f4c  bl    0x21ea5c        ; Channel::Stop: free the voice NOW (hard cut)
0x191f50  ldr   r4, [r4, #0x138] ; loop over track list (head track+0xC4)
; mode 2:
0x191f64  bl    0x201eb4        ; UpdateChannelParam (last param push)
0x191f74  ldrb  r0, [r4, #0xc6] ; if active:
0x191f80  blne  0x201df8        ;   Channel::Release (state 4, its own release rate)
0x191fa0  bl    0x2021cc        ; then detach every channel
0x191fb0  str   r6, [r5, #0xc4] ; modes 2,3: channel list = NULL
0x191fb4  strb  r7, [r5, #0x48] ; mute flag = 1
```
Mute flag = track `+0x48`. Its only reader in the parser is the note path (`0x2E3D18`): a muted
track **skips NoteOn but still applies note-wait**, so timing is unchanged. Mode 1 leaves sounding
notes alone (they keep receiving volume/pan updates). Mode 2 releases them with their normal release
and detaches them, so later track volume/pan changes no longer reach the tails. Mode 3 cuts them at
once. The code matches NW4R `SetMute`. Confidence: confirmed; eShop `0x2D41B4` same structure.

### Q5 — damper (`0xDF`) and portamento switch (`0xCE`)

```
0x2e32fc  and    r0, r7, #0xff
0x2e36e4  cmp    r0, #0x40 ; movhs r0,#1 ; movlo r0,#0 ; strb r0,[r4,#0x30]   ; 0xDF: (arg&0xFF) >= 64 -> track+0x4C
0x2e3754  cmp    r7, #0    ; movne r0,#1 ; moveq r0,#0 ; strb r0,[r4,#0x2f]   ; 0xCE: arg != 0      -> track+0x4B
```
Damper effect (`UpdateChannelLength`, `0x191B9C`): a note whose length hits 0 is released only if the
damper is off; because the length counter stays at 0, the next tick after damper-off releases the
held notes. Confidence: confirmed (System Settings `0x23FED4` identical).

### Q6 — portamento start key (`0xC9`)

```
0x2e373c  ldrb   r0, [r4, #0x6c]     ; transpose (track+0x88)
0x2e3740  mov    r1, #1
0x2e3744  strb   r1, [r4, #0x2f]     ; porta ON (track+0x4B)
0x2e3748  add    r0, r0, r7
0x2e374c  strb   r0, [r4, #0x6e]     ; portaKey (track+0x8A) = transpose + arg
```
NoteOn (`0x191DBC..0x191E50`): if porta on, `sweep += portaKey − key`; porta time 0 → sweep over the
note length in ticks (`0x193E94(ch, length, 0)`), else `((time² · |sweep|) >> 5) · 5` ms
(`0x191DEC..0x191E28`); then **unconditionally `strb key, [track,#0x8A]`** (`0x191E50`). Writers of
track `+0x4B` in the whole sound module: `InitParam 0x192020` (0), `0xC9` (1), `0xCE` (arg≠0) — **the
flag is sticky** until `0xCE 0`, and the origin becomes the last note's key after every note
(default 60, `InitParam 0x1920A8`). caesar's current model matches. Confidence: confirmed.

### Q7 — timed ramps (`_t`) and how track values move

`MoveValue` = `{u8/s8 start, target; s16 duration; s16 counter}`. `SetTarget` is inlined per arm
(`0x2E3540` volume, `0x2E35A8` bend, `0x2E35D0` pan, `0x2E35F8` span):
```
0x2e3548  ldrsh r0,[r4,#4] ; ldrsh r1,[r4,#2] ; cmp r0,r1   ; counter vs duration
0x2e3558  ldrbge r0,[r4,#1]                                ; done -> current = target
0x2e3560  r2 = target - start ; r0 = r2*counter ; bl 0x236de0 (sdiv by duration) ; + start
0x2e357c  strb r0,[r4]  ; start  = current (integer)
0x2e3580  strh r5,[r4,#4] ; counter = 0
0x2e3584  strb r8,[r4,#1] ; target = new value
0x2e3588  strh r7,[r4,#2] ; duration = arg2 (the _t time)
```
`ParseNextTick @ 0x1918E8` advances the four counters (`+0x6C` vol, `+0x72` pan, `+0x78` span,
`+0x7E` bend) by one **per sequence tick** (`0x191900..0x19195C`), and `UpdateChannelParam` reads
`start + (target−start)·counter/duration` with integer division (`0x201ED8..0x201F04`, etc.). So the
interpolation is **linear in the stored control byte, integer-quantized, stepping once per tick**.
Volume then becomes an amplitude, not dB: `(vol · expression(+0x84) · playerVol(+0x70) /127³)²` ×
player/track float volumes (`0x201F20..0x201F4C`, literal `1/2048383`). Pan goes through the `/63`
position and the Curve table (Q3). Only `0xC0/0xC1/0xC4/0xD7` ramp; on other commands the `_t` time is
read and ignored. Confidence: confirmed.

### Q8 — envelope attack

`EnvGenerator::Init @ 0x190564`, called only from `Channel::Start` (`0x194064..0x194070`):
```
0x194064  ldr    r0, =0x328840 ; vldr s0,[r0]   ; -90.4f (the word just before DecibelSquareTable)
0x190568  mov    r1, #0 ; strb r1, [r0]         ; state 0 = attack
0x190570  vmul.f32 s0, s0, #10.0
0x190574  vstr   s0, [r0, #4]                   ; value = -904  (units: 0.1 dB)
```
`EnvGenerator::Update @ 0x14B064(env, msec)`, state jump table `0x14B074` = {0 `0x14B088` attack,
1 `0x14B0E0` hold, 2 `0x14B104` decay, 3 `0x14B070` sustain, 4 `0x14B150` release}:
```
0x14b088  add  r3, r1, #1 ; …                   ; loop msec times:
0x14b09c  vldr s0,[r0,#4] ; vmul s0,s0,s1(rate +0x10) ; vstr
0x14b0ac  cmp  r2(bits), #0xbd000000 ; bhs next ; ; still <= -1/32  -> keep attacking
0x14b0b4  value = 0 ; state = 1 ; holdCounter(+0x16) = hold(+0x14)
```
`GetValue @ 0x14C64C` returns `value · 0.1` (dB), or 0 dB in attack with rate 0 (byte 127).
`Channel::Update` calls `Update(env, 5)` (`0x14A030 mov r1,#5`), so each channel update advances the
envelope **5 ms**, and the attack multiplies **once per ms** inside it. (LFO and sweep advance by the same
hard-coded 5, `0x14A00C`/`0x14A024`.) How often `Channel::Update` runs was not traced. dB→amplitude is
the table `0x325FF0` indexed `(int)(dB·10)+904`, clamped `[−90.4, +6]`, `T[0] = 0.0`, `T[904] = 1.0`
(`0x14B338`). A releasing channel stops when `GetValue < −90.4` (`0x149E94..0x149EA0`).
**caesar today: start −2000 → should be −904; attack-done test −1/32 is right in the same 0.1 dB
units.** Confidence: confirmed.

### Q9 — envelope object layout

Envelope = Channel `+0x90` (setters called with `r0 = ch+0x90`). From `Update` and the setters:
`+0x0` u8 state, `+0x4` f32 value (0.1 dB), **`+0x8` f32 decay rate** (`0x201D60`; used by state 2
`0x14B114 vldr s2,[r0,#8]`), **`+0xC` f32 release rate** (`0x201E3C`; used by state 4
`0x14B158 vldr s2,[r0,#0xc]`), `+0x10` f32 attack coefficient (`0x201DD8`, `attackTable[byte]`),
`+0x14` u16 hold ms (`0x201D40`: `(h+1)²/4`), `+0x16` u16 hold counter, `+0x18` u8 sustain
(DecibelSquareTable index, decay floor at `0x14B10C..0x14B13C`). Decay/release no longer
"unconfirmed". Confidence: confirmed.

### Q10 — other command arms caesar drops

| op | arm | arg | effect |
|---|---|---|---|
| `0xB3` vel range | `0x2E337C` `strbeq → track+0x85` | u8, default 127 | NoteOn `vel = vel·range/127` (`0x191BE4..0x191C20`, magic `0x81020409`) |
| `0xFB` env reset | `0x2E36B8` | none | track `+0x8C..+0x8F` (A/D/S/R overrides) = `0xFF`, `+0x90` hold = `0x00FF`; NoteOn applies an override only if `<= 0x7F` (`0x191D6C..0x191DB8`) ⇒ back to instrument values |
| `0xDB` main send | `0x2E379C` `strb → track+0x92` | u8, default 127 | `ch+0xE4 = byte/127 − 1 + player+0x30` (`0x20209C..0x2020D4`, `0x202140`) |
| `0xD9` / `0xDA` fx send A / B | `0x2E33FC` / `0x2E3794` → `+0x93` / `+0x94` | u8 | `ch+0xE8/+0xEC = byte/127 + playerFx[i]` (loop `0x2020D8..0x202108`) |
| `0xDE` fx send C | jump-table slot → `0x2E3368` | u8 consumed | **no-op** in this build (only two fx buses) |
| `0xB4` biquad type | `0x2E3388` `strb → track+0x95` | u8 | `0x193EAC(ch, type, value)` unless the player overrides (`0x202088..0x2020B0`) |
| `0xB5` biquad value | `0x2E377C` | u8 | `track+0x9C = arg · (1/127)` (`0x3C010204`) |
| `0xC6` priority | `0x2E363C` `strb → track+0x89` | u8, default 64 | note priority = `player+0x71 + track+0x89` (`0x191CEC..0x191CFC`) |

Also read: `0xC8` tie and `0xB2` mono (on) call `ReleaseAllChannel(-1)` + `FreeAllChannel`
(`0x2E36F8..0x2E3738`); `0xD8` LPF = `(arg−64)/64` → `+0x98`; `0xE3` sweep = `s16 · 1/64`; `0xCA`
depth = `arg/128`; `0xCB` speed = `arg · 0.390625`; `0xE0` delay = `arg · 5`; `0xBF` front-bypass
flag; `0xE1` tempo clamp `[0, 1023]`. Confidence: confirmed.

### Q11 — voice allocation

`Voice::Alloc @ 0x14EAA4` clamps the channel count to **[1, 2]** (`cmp r1,#2 ; movgt r7,#2 … movlt
r7,#1`) and allocates **one DSP source per channel** (`0x14ED38` each, stored at `Voice+0` / `+4`,
count `+8`; stereo retries through `0x14F1B8` on failure). So mono = 1 source, stereo = 2, 3+ channel
waves use the first two. The caller clamps first as well (`0x192370 cmp r0,#2 ; movgt`). Priority:
upper layer stores `prio & 0xFF` (`0x14D86C`); the lower layer gets `usat(prio, 15)` (`0x14EADC`) and
refuses to steal a source whose priority is `0x7FFF` (`0x14F428..0x14F430`). Sequence note priority is
`playerPrio + trackPrio` (≤ 382), so **no sequence value reaches 0x7FFF**; nothing in the sequence path
means "never steal". Confidence: confirmed.

### Corrections to earlier sessions

- **Session 7 (pan), wrong in substance:** `0x14AFB8` is the one-pole LPF coefficient routine;
  `0x14B174` maps the LPF float `Voice+0x38` to a cutoff in Hz using `0x325B90` (u16 Hz, not an
  exponential pan table); `0x145E38` writes `simple_filter` b0/a1 (`slot+0x3C/+0x3E`, dirty bit 23)
  and `0x145E98` the biquad (`+0x40..+0x48`, bit 24). `0x14C398` sets the LPF, not pan. The real pan
  is `Voice::SetPan @ 0x210970` (`Voice+0x30`) → `0x14DEF4` → `gain[0][*]` at `slot+0x04` via
  `0x1487B4` (bits 25–27). The pan **direction** verdict and the "linear crossfade" law therefore have
  no binary basis; the law is sqrt (Q3). `0x31F95C` is a sin/cos/slope table, not a plain cosine table.
- **Concrete-artifacts table:** `0x201CD0` is not `EnvGenerator::Init` (it is also called from the
  SeqPlayer init `0x1933B4` and initializes a shared parameter block); the envelope init is `0x190564`.
- **Session 3:** the per-note channel clamp is ≤ 2 (mono/stereo), not "≤ 3".
- **"Still open" item "confirm decay-vs-release object offsets"** is now closed (Q9).

### Not reached / left open

- Writer of the pan-curve byte `Voice+0x2D` and pan-mode `+0x2C` (default inferred SQRT from the
  console data, not read).
- Composition of `ch+0x104` (init pan `0xDC` + instrument note pan) not traced.
- How often `Channel::Update` runs per DSP frame.
- Meaning of channel `+0x128` (key-group-like exclusive release on note-on) not tied to a bank field.
  *(Session 9: it is the velocity region's key-group byte.)*

## Session 9 (2026-11-29) — the bank note read path: region tables, the flags word, `0x6001` (#42)

Goal: replace caesar's fixed note offsets with what the engine reads. Everything below is
`[self]`-disassembled from MiiPlaza `code.bin` (base `0x00100000`, capstone, ARM mode). The table
lookup and the `0x21F` fast path are **byte-identical** in eShop (SDK 11.2, at `0x37A090` /
`0x37A25C`), Photos_Camera (`0x30C27C` / `0x30C448`) and SystemSettings (`0x240938` / `0x240B04`);
eShop's reader (`0x3765C8..`) matches field for field. Sound_SNOTE carries neither.

### The chain, top to bottom

`ReadVelocityRegionInfo(reader, out, prgNo, key, velocity)` at **`0x2E1E00`**, called only by the
bank `NoteOn` at **`0x2E3100`** (`bl 0x2E1E00` at `0x2E3150`):

```
0x2E1E1C  inst table = info + [info+0xC]  (0x2E424C); prgNo >= count -> NULL
0x2E1E40  inst      = 0x2E41FC(info, prgNo)    ; entry type must be 0x5900, offset rel. to the table
0x2E1E54  keyRegion = 0x2E4148(inst, key)      ; region-table lookup (below)
0x2E1E68  velRegion = 0x2E441C(keyRegion, vel) ; the same lookup, a byte-identical copy
0x2E1E7C  wave = waveIdTable(info + [info+4]) + [VR+0]*8 ; out+0 = archive id (+4), out+4 = index (+8)
0x2E1E9C  p = 0x2E4314(VR) ; [VR+4] == 0x21F ? VR+8 : NULL      <- the fast path
```

**Region-table lookup** (`0x2E4148` / `0x2E441C`), `r0` = a reference `{u16 type, u16 pad, u32
offset}`; the table is at `ref + offset`, every entry reference's offset is relative to the table:

| type | table layout | selection |
|---|---|---|
| `0x6000` direct | one reference `{type, offset}` (the type is never read) | always that region |
| `0x6001` range | `u32 count`, `count` upper-bound bytes, pad to 4, `count` references | first entry with `bound >= value` (inclusive), none → NULL |
| `0x6002` index | `u8 min`, `u8 max`, u16 pad, `max-min+1` references | `min <= value <= max` → entry `value-min`, else NULL |
| other | — | NULL (the note-on is dropped) |

So a caesar **note is a key region** and its first word is the velocity-table type; `0x6001` notes
are **velocity splits**, not layers.

**The velocity region** (`VR`): `u32 waveIdTableIndex`, `u32 flags`, then one 32-bit slot per set
flag bit in bit order. `BitFlag::GetValue(&flags, &out, bit)` at **`0x2119A8`**: false unless the
bit is set; otherwise `out = (&flags)[popcount(flags & ((2<<bit)-1))]`, i.e. the slot of `bit` is
`VR + 8 + 4 * popcount(flags & ((1<<bit)-1))`. Per-field accessors (slow path), with defaults:

| bit | accessor | reads | default |
|---|---|---|---|
| 0 | `0x2E42C0` | original key, `slot & 0xFF` | 60 |
| 1 | `0x2E43F4` | volume, `slot & 0xFF` | 127 |
| 2 | `0x2E4358` | pan, `slot & 0xFF` (the surround byte is never read) | 64 |
| 3 | `0x2E4380` | pitch, `f32` slot (own popcount loop) | 1.0 |
| 4 | `0x2E42E8` / `0x2E4258` / `0x2E432C` | ignore-note-off byte 0 (`!= 0`), key group byte 1, interpolation byte 2 | 0 |
| 9 | `0x2E4284` | envelope: `ref = VR + slot`, curve `= ref + [ref+4]` | `0x365310` = `{127,127,127,127,127}` (static init `0x2F0980`) |

No other bit is read; bits 5–8 and 10+ only shift the later slots. **Fast path:** when `flags ==
0x21F` exactly, `0x2E1EAC..0x2E1EE8` reads `p = VR+8` at fixed offsets — key `p[0]`, volume `p[4]`,
pan `p[8]`, pitch `[p+0xC]`, ignore-note-off `p[0x10]`, key group `p[0x11]`, interpolation
`p[0x12]` — and the curve at **`p+0x20 = VR+0x28`**, *without* following the envelope reference.
For any other flags word the accessors run. The curve copy (`0x2274C4`) takes 5 bytes: A, D, S, H, R.

### Where each field lands (`NoteOn` `0x2E3100`, `out` at `sp+0x80`)

ADSHR → the envelope setters exactly as in Session 2 (A `0x201DD8`, H `0x201D40`, D `0x201D60`,
S `strb +0x18`, R `0x201E3C`); key → `ch+0x126`, original key → `ch+0x127`; volume →
`ch+0x100 = vel² · volume / 127³` (`0x2E31CC..`, constant `4.8819e-7 = 1/2048383`); pan →
`ch+0x104 = (pan + noteOnInitPan − 64) / 63` (`0x2E3230..`, constant `1/63`; this answers the
Session 8 open item on `ch+0x104`); pitch → `ch+0x10C`; ignore-note-off → `ch+0xCA`; **key group →
`ch+0x128`**; interpolation → `ch+0x129`.

### `0x6001` on the corpus

All 46 range-table notes (30 distinct note bodies in 5 distinct banks, found in MeetSound and its
update/NAND copies, MEET5_CHF, mgTrd and WarioWare's SoundData1) have count 2, references `(0x5902, 0x18)` and `(0x5902, 0x48)` — so
two `0x30`-byte regions at note `+0x20` and `+0x50`, the `0x80` stride — both flags `0x21F`. Bounds:
`7E/7F` on 36 notes, `5E/68/65/5B/3F/78` on the rest, always `7F` last. The second region names a
different wave on most of them (an accent sample: mgTrd's kit zone 38 plays wave 22 up to velocity
94 and wave 23 above). The "quartet" Word6001_10.._1C was the two references; the 1,584 unread bytes
were the second regions. Census over the 93-archive corpus: 68,085 direct notes + 46 range notes,
68,177 regions, every one flags `0x21F`, envelope slot `0x20`, reference `(0, 8)`, key/volume/pan
upper bytes 0, note-parameter pad 0; 7,208 regions set ignore-note-off, 731 a non-zero key group,
598 a non-zero interpolation byte.

### What caesar does with it (#42, 2026-11-29)

`Cbnk::ParseNote`/`ParseVelRegion` follow the reference, the table type and the flags as above
(fast path included) and keep every region; `PutNoteFields` is the one description the gap capture
and `Serialize` share. Output is unchanged on the corpus. **Not acted on (audible, follow-up):**
picking the region by velocity (SF2 velocity ranges; the player's zone lookup), ignore-note-off, key
group (exclusive release), interpolation. **Latent caesar bug found on the way (fixed, #73):** the
instrument-level `0x6002` table is `u8 min, u8 max`, but `Cbnk::Parse` read a big-endian half-word
as `count - 1`, right only while `min == 0` (true for all 317 corpus kits).

## Still open

- **DSP reverb coefficients.** *(Update 2026-07-16: the ARM11-side half is now done — Session 5
  recovered the `ReverbEffect` write site, the 26-word block layout, and the replay recipe; what
  remains open is the coefficient VALUES, which are runtime-computed → console 3GX tap or
  structured sweep. The Teak-side "deliberately not pursued" ruling stands; the oracle recovers
  the behaviour, not the code.)* Original pointer kept for the firmware side: firmware at Mii
  Plaza `code.bin` file offset `0x255100`, content size `0xC288`. Parser + extractor: the local `dsp_extract.py` (dump-tree scratch script), which writes
  standalone `*_dspfirm.cdc` and the PROG segments into `re_extract\dspfirm\`, self-certified by
  the firmware's own embedded per-segment SHA-256s (all `OK`).

  Mii Plaza's Teak code is two PROG segments — firmware offset `0x300` size `0x1E5A` at Teak
  program word `0x0`, and firmware offset `0x215A` size `0x8CA6` at word `0x2900` (≈43 KB total).
  Coefficient/delay-line DATA tables sit at firmware offsets `0xAE00` (word `0x3C2C`, `0xC10` B),
  `0xBA10` (word `0x4C00`, `0x854` B) and `0xC264` (word `0xC298`, `0x24` B). Tool:
  `wwylele/teakra` (MIT) — build with `-DTEAKRA_BUILD_TOOLS` for `dsp1_reader`, then wrap
  `Teakra::Disassembler::Do(uint16_t opcode, …)` in a ~30-line harness; there is no
  bytes-in/asm-out CLI. Nobody has publicly RE'd this reverb: Citra/Azahar's `ReverbEffect` has
  been a 52-byte `TODO` for ~8 years, while the sibling `DelayEffect` *is* mapped (transfer
  function `H(z) = a·z^-N / (1 − b·z^-1 + a·g·z^-N)`, 7-fractional-bit coefficients).
- **Confirm decay-vs-release object offsets** (`+0x8` vs `+0xC`) if you want to be 100 %
  sure which setter is which (immaterial to the 127 result — both are instant).
- **Thumb false positive:** the CMP-#127/#126 fingerprint also flagged a Thumb region at
  `~0x1CF2C0`; that disassembles as a jump/dispatch table, **not** CalcRelease. The real
  match is the ARM pair above. Ignore the Thumb hit.
