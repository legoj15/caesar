# caesar engineering history

What shipped, in full detail — the verification narratives, A/B evidence, and
investigation stories behind every completed roadmap item. This file exists so
[ROADMAP.md](ROADMAP.md) can stay a short statement of what is open: when an
item ships, its checkbox flips there and the full write-up is appended here.
Settled design for the tool suite lives in [SUITE-DESIGN.md](SUITE-DESIGN.md);
deep reverse-engineering findings (addresses, evidence chains) in
[NW4C-disasm-handoff.md](NW4C-disasm-handoff.md).

Entries are grouped by the v0.5.0 roadmap section they closed out, in the
original roadmap order, followed by the v0.5.1 release record, post-v0.5.1
feature narratives, fixed bugs, and investigations.

---

## v0.5.0 §1 — Modern build system

A single CMake build that works on current (2026) toolchains.

- [x] Consolidate on CMake (CMake 3.21+, C++17); drop the hand-written Visual
      Studio solution/project and the dead AppVeyor config.
- [x] Build the two vendored libraries (`libsmfc`, `sf2cute`) as static libs.
- [x] Add `CMakePresets.json` for one-click Windows/MSVC builds.
- [x] Repo hygiene: slim `.gitignore`, fix `.gitattributes`, document building.
- [x] Verify the build on Linux (2026-07-10). macOS output verification remains
      open — tracked in ROADMAP.md.

      **Linux — ✅ DONE (end-to-end, output A/B).** On Linux (GCC 14.2.0 /
      CMake 3.31.6), configured with a plain `cmake -S . -B build
      -DCMAKE_BUILD_TYPE=Release` (no preset — the only preset is Windows-gated;
      Ninja absent so the default Make generator is used) and built in ~17 s. The
      clone→configure→build→extract chain ran clean. Extracted three archives
      spanning the main code paths — `menu` (no groups, 331 files), `MeetSound`
      (banked instruments + release-127 notices, 1074), `ctr_dash` (MK7, embedded
      **groups** via `Cgrp`, 4595) — identical file counts to Windows. **A/B vs a
      Windows/MSVC build of the identical commit (`4c451e4`): every `.wav` (1198),
      `.mid` (1721), `.sf2` (27) and every raw sub-file dump
      (`.bcbnk`/`.bcgrp`/`.bcseq`/`.bcwar`/`.bcwav`) is byte-identical across
      platforms.** The SF2 envelope float math (`log`/`pow`/`lround`) matched to
      the bit — no glibc-vs-MSVC-CRT libm divergence, no FP-contraction or
      endianness bug. The *only* cross-platform differences were in the human-
      readable `.log` (the analysis CSV): its first column echoes the input path
      as spelled on the command line (I gave different paths per box), and it is
      written in text mode so line endings are CRLF vs LF — both expected; after
      normalising those two, the logs hash-match exactly. Note: GCC surfaced two
      `-Wmaybe-uninitialized` that MSVC hid — `Cwav.cpp` default-constructed
      `CwavChan chan;` and `Cbnk.cpp` `CbnkInst inst;` (not `{}`), copying
      uninitialised members into the channel/instrument vectors. Harmless in
      practice (the fields are overwritten before use, hence the byte-identical
      output), but real UB; **both fixed** to `chan{}` / `inst{}` in the v0.5.0
      hardening pass. **macOS/Clang (libc++) remains untested** — its libc++
      (vs libstdc++) is the most likely place a latent `std::filesystem` / float-
      formatting / `memcpy` issue would surface. Still no Linux/macOS CMake preset
      (CI can configure without one, as done here).

## v0.5.0 §2 — Robustness

A tool whose job is parsing files ripped from game images should treat malformed
or unusual input as normal, not exceptional. Previously, bad input crashed with no
explanation, and some failures corrupted output silently.

- [x] Check that every input file actually opened before using its size — a
      missing, empty, or unreadable path previously triggered a giant bogus
      allocation and crashed. (`Common::RequireOpen`, all load sites.)
- [x] Wrap each input in top-level error handling so one bad file reports
      cleanly and the rest still process (previously the first failure aborted
      the whole run), so multi-archive runs (`caesar a.bcsar b.bcsar`) work.
      (The between-inputs working-directory restore this originally added was
      later removed as unnecessary — see the composed-output-paths item below,
      which eliminates the working directory from extraction entirely.)
- [x] Add a bounds-checked reader so a truncated or corrupt file reports
      "archive damaged at offset X" instead of reading past the buffer. Every
      read through `ReadFixLen`/`ReadVarLen` is checked against whichever loaded
      buffer the position falls in. Verified behavior-preserving by diffing
      13,843 output files across 31 real archives against the pre-change build
      (byte-identical), and that truncated/corrupt inputs now fail cleanly.
- [x] Bounds-check the remaining bulk reads that bypass the readers (name/label
      string construction, the null-terminated location scan, and every raw
      sub-file dump), so a corrupt length or offset can no longer over-read.
      Verified byte-identical output on real archives.
- [x] Replace the change-working-directory extraction model with composed output
      paths (enables an `--output-dir` option and removes remaining failure-path
      and parallelism limits). Extraction no longer calls `current_path`/`chdir`
      at all: each level composes a full output path (`archiveDir / <name> / …`)
      and threads the destination through `Cwar`/`Cbnk`/`Cseq`/`Cwav`/`Cgrp` via
      each object's own full dump-file path — so, e.g., `Cbnk` now locates its
      `.wav`s from the wave-archive's stored path instead of a relative `..` hop,
      and its `cwarPath` argument is gone. Added `-o <dir>` / `--output-dir <dir>`;
      the default layout (beside the input) is unchanged. With no global
      working-directory state, one invocation can process many archives and a
      malformed one is isolated without a cwd reset, and inputs given with a path
      prefix now extract correctly (the old model mis-placed the `.log` for those).
      Display/log/embedded names are still bare basenames, so the SF2 `INAM`, the
      `.log`, and console progress are unchanged. Verified byte-identical
      old-vs-new over **24,928 output files across 6 real archives** (MK7
      `ctr_dash` incl. internal groups, MiiPlaza `MeetSound` [+0x60 layout] and
      `mgCar`, Animal `GardenSound`, eShop `TigerSound` [+0x54 layout], System
      `menu`); `-o` output matches the default byte-for-byte except the `.log`
      (which records the input path as spelled, as it always did).
- [x] Sanitize archive-supplied names before using them as file/dir names —
      illegal characters (including path separators, which could otherwise
      escape the output folder) are replaced. Done in the same `TypedName`
      choke-point; a no-op on normal names, so valid output is unchanged.

## v0.5.0 §3 — Surface what's being dropped

By default (without `-w`), the tool printed no warnings at all — so a normal run
reported success while silently omitting sound effects, whole-song loops, an
entire audio codec, and more. Users couldn't tell what they didn't get.

- [x] Promote "content was skipped / approximated" notices so they show by
      default; keep `-w` for verbose per-command detail. A normal run now prints a
      compact per-input summary of what it dropped — e.g. `41 CWSD wave-sound
      blocks skipped (sound effects not extracted)`, `267 external streams
      skipped`, `47 INFX metadata chunks skipped`, IMA-ADPCM waves left silent, and
      instrument notes pointing at a missing sample. Implemented as a second tier
      on `Common::Warning`: an optional `noticeCategory` argument tallies the site
      into `Common::Notices` (a `map<category,count>`) regardless of `-w`, while the
      existing verbose positional line still only prints under `-w`; sites with no
      category (all the per-command `Cseq` "…not implemented" spam) stay `-w`-only
      exactly as before. `Common::FlushNotices` prints and clears the tally once per
      top-level input (even if that input failed partway, so anything dropped before
      the failure is still surfaced). The five content-drop sites tagged: CWSD in
      `Cgrp`/`Csar` (merged into one count), external streams and INFX in
      `Csar`/`Cgrp`, IMA-ADPCM in `Cwav`, and the out-of-range CWAV reference in
      `Cbnk`. Verified byte-identical extraction (stderr-only change): 19,768 output
      files across 5 archives (menu, MeetSound, TigerSound, cardboard, GardenSound)
      diff clean old-vs-new; the old binary prints nothing by default while the new
      one emits the summaries, and `-w` still shows all 471 per-item warnings on
      `menu` plus the summary.
- [x] Check the MIDI-writer's return values (it silently rejected out-of-range
      events, so notes/program-changes/controllers vanished with no warning). Every
      value-bearing `smfInsert*` in `Cseq::Convert` is now checked: two file-local
      helpers `emitCtrl`/`emitProgram` surface a rejected event as a default-visible
      notice (grouped — "MIDI program changes dropped", "MIDI control/parameter
      events dropped") plus `-w` positional detail, reusing bullet 1's
      `Common::Warning` notice tier. The note site is checked inline and flags only a
      genuinely out-of-range velocity (> 127), not a velocity-0 rest (which the
      writer legitimately skips). Inserts whose value is a constant, clamped, or a
      provably in-range expression (`Int8 * 64` pitch bend, `Int8/2 + 64`
      attack/decay/release) are still emitted raw. An adversarial multi-agent audit
      (14 agents) confirmed the instrumentation and turned up the fixes below.

      **Surfacing exposed a real pre-existing bug — banked instruments were
      unreachable (fixed end-to-end).** A `.cbnk` can hold more than 128 instruments,
      but caesar numbered every SF2 preset by its raw instrument index in a single
      bank, while a MIDI program change only addresses 0-127 — so any instrument at
      index ≥ 128 could not be selected at all. The `0x81` program change passed the
      raw index to `smfInsertProgram`, which rejected it (> 127) and wrote nothing, so
      the voice was dropped and the track fell back to the wrong/default instrument —
      **6,422 program changes across the 82-archive corpus** (up to 2,038 in one).
      The complete fix makes the soundfont and the sequence agree on a bank split:
      `Cbnk` now places instrument *i* at (bank *i*/128, preset *i*%128), and `Cseq`
      selects it with a bank select + masked program (bank *i*/128, program *i*%128).
      The bank goes in the **MSB** control (CC0), because the common SF2 players —
      FluidSynth's default GS mode, and GM — take the SF2 bank from CC0 and ignore the
      LSB; a first LSB-only attempt selected bank 0 and played the wrong instrument on
      those players (only XG/MMA read the LSB). Unbanked voices (bank 0) emit exactly
      as before. The two bank-select controls are checked (`emitCtrl`) too, since a
      `Rnd`/`Var` prefix can make `Args[0]` negative.

      Verified. The surfacing half is stderr-only — **byte-identical extraction over
      40,941 files** (the pre-bullet-2 build reported nothing; the new build emits the
      summaries; `-w` still prints every per-item warning). The banked-instrument half
      changes SF2 + MIDI output but is surgically confined: over a 10-archive A/B vs
      the original, only **1,192 `.mid` (sequences that reference a banked instrument)
      and 6 `.sf2` (the only banks with > 127 instruments) differ; every `.wav`/`.log`/
      raw dump is byte-identical**, and within a changed SF2 only the `phdr`
      preset/bank numbers move (sample PCM byte-identical, file size unchanged). In
      FluidSynth's default mode the affected Mii Plaza SEs now play the intended
      instrument (they differ from the old dropped-default render). **Console-validated
      on the New 3DS (2026-07-08):** A/B of a six-effect MeetSound SE pack (staged
      in a local A/B folder) confirmed the pre-fix renders all collapse
      onto the same wrong fallback patch while the fixed renders play the intended,
      distinct instruments and match the console. Five of six were confirmed
      positively by ear; the sixth (`SE_LEGEND_ENEMY_HEAL`) was subtle-by-design and
      inconclusive only because two of its three instrument layers already used
      in-range programs that never dropped, so the fix changes just one layer there.
      Caveat: banked voices resolve in GS/GM players; an XG/MMA-mode player reads the
      bank from the LSB and would need that convention instead (documented in
      `Cseq.cpp`). Remaining surfaced drops: ~1,020
      control/parameter events corpus-wide (8-bit values > 127, or `Int16`
      vibrato-delay/tempo) — now *visible* rather than silent; some likely want 8-bit →
      7-bit scaling instead of dropping, tracked as a follow-up fidelity item
      ("Sequence fidelity" in ROADMAP.md).

## v0.5.0 §4 — High-value fidelity & UX wins

The cheapest changes with the most audible or visible payoff.

- [x] Give numeric output names a type prefix so numbered items are
      identifiable and can't collide. Symbol-table names (e.g. `BANK_CTR_COMMON`)
      were already used where present; now items the archive leaves unnamed —
      including everything inside groups, which had no naming at all — become
      `BANK_206`, `WARC_390`, `SEQ_…` instead of bare numbers (issue #17's
      `206.sf2` → `BANK_206.sf2`). Verified content-preserving over real
      archives (only the SF2 embedded name and the `.log` change, as intended).
- [x] Deeper naming: groups keep symbol names too. A group's own file table
      carries only a numeric id for each bank/wave-archive/sequence, so
      group-resident items were extracted under a number (`BANK_206`) even though
      the CSAR INFO section already names the same file by its shared id. Fixed by
      building a `namesById` map (file id → the type-prefixed name resolved at the
      CSAR level, for every enumerated CWAR/CBNK/CSEQ) in `Csar::Extract` and
      threading it into `Cgrp` (new ctor arg + `NamesFromCsar` member); a
      `nameFor(id, type)` helper in `Cgrp::Extract` prefers the CSAR name and falls
      back to the old numeric `TypedName` only for ids the CSAR did not enumerate.
      So `BANK_206` now extracts as `BNK_SELECT_SINGLE_MULTI_G` — into the very
      directory the CSAR level had already created for it (which also holds the
      sequence that references the bank, `SEQ_MENU_SINGLE_MULTI`), instead of a
      numeric duplicate beside it. Bank/sequence are now co-located under one
      meaningful name.

      **Correction to the original framing.** This item claimed the "28 of 85 empty
      named dirs" in MK7 `ctr_dash` *were* the numerically-duplicated banks. They
      are not — they are two disjoint sets. The numeric duplicates were a separate
      **19** banks (`BANK_206`–`BANK_249`), whose data lives in the archive's
      **embedded** group; those are what this fix relocates. The **28** empty
      `BNK_*` dirs are banks whose data lives in an **external** sibling `.bcgrp`
      that caesar does not load yet — there is no data to put in them, so they stay
      empty and are untouched by this change. Filling them is the external-`.bcgrp`
      group work (still open — tracked in ROADMAP.md).

      Verified old-vs-new on `ctr_dash` (all group banks): the 19 numeric `BANK_*`
      dirs are gone, the 28 external empties are unchanged, and content is
      preserved — the `.wav` (864), `.mid` (1369), `.bcbnk` (19), `.bcseq` (1369)
      and `.bcwar` (44) content multisets are byte-identical old-vs-new, and the
      `.log` is byte-identical. The 19 `.sf2` differ **only in the embedded name**:
      parsing each pair's RIFF chunks shows the sample audio (`sdta`) and all
      preset/instrument/generator/sample data (`pdta`) byte-identical for all 19,
      with only the `INFO`/`INAM` string changed (the SF2 name comes from the bank
      file's stem, `Cbnk.cpp:482`). A group-free archive (`menu`) is fully
      byte-identical old-vs-new (330 files), confirming zero collateral effect (the
      change only runs inside `Cgrp`, which is constructed only when an archive has
      groups).
- [x] Implement whole-song loops. The sequence "jump" (`0x89`) command now ends a
      track at its loop-back and writes `loopStart`/`loopEnd` marker meta events
      spanning the looped region — honored by loop-aware players (e.g.
      foobar2000's foo_midi) and shown on the timeline by DAWs. The loop start is
      placed at the tick its target first played, so an intro before the loop is
      preserved (verified: the marker lands exactly on the sequence's own
      `..._LoopStart` label). A jump into not-yet-played code — a shared block
      several tracks reuse — is instead followed as a goto, so those tracks keep
      their notes. Verified across 5 real archives
      (~8,000 MIDIs): jump-free sequences stay byte-identical, BGM/`SEQ` music
      gains correct loop markers, sound effects don't, and nothing hangs.
- [x] Resolve note-less conditional (`[If]`) jump dispatchers. Some sequences
      build a whole track out of nothing but conditional jumps — the track body
      is a dispatcher and every note lives behind an `[If]` branch keyed on a
      runtime variable — so skipping the branches (the previous behaviour) wrote a
      silent MIDI. The variable can't be modelled statically, but when a track
      would otherwise emit no notes at all, the converter now follows the first
      branch that actually reaches a note (the default `variable == 0` section the
      engine would pick), even through a chain of nested `[If]` jumps. It only
      fires while the track is still silent, so any track that already produces
      sound is byte-for-byte unchanged, and it never removes a note. This also
      fixed a latent crash-class bug: the walk's jump/call redirect used
      `--iterator` on the first command, which is undefined behaviour when a
      target is offset 0 (exactly where these note blocks sit) — replaced with an
      explicit redirect flag. Verified old-vs-new across 8 archives (~12,300
      MIDIs): games with no dispatchers (Zelda ALBW, Kirby) stay 100%
      byte-identical, 909 previously-silent sequences gained notes (812 in
      GardenSound alone, incl. full multi-track songs), the only sequences still
      silent are genuinely note-less (`dummy_seq`, `SE_SYS_SILENT`, control-only
      `*_CTRL_*`/`*_GVAR` setters), zero notes were lost, and nothing hangs.
- [x] Fix the typo in the envelope decay-rate table in `Cbnk.cpp`, which made
      some instruments fade out ~10x too fast. It was not one typo but a
      systematic decimal-shift error on **eight** entries. The `DecayTable`
      (indexed by the decay/release parameter byte, shared by `ConvertDecay` and
      `ConvertRelease`) follows the exact curve `-1.2 / (126 - index)` over
      indices 50-126; the eight "round-number" tail entries had all been typed
      10x too large (decimal shifted one place right): indices 114, 120, 121,
      122, 123, 124, 125, 126 read `-1, -2, -2.4, -3, -4, -6, -12, -24` but sit
      on the curve at `-0.1, -0.2, -0.24, -0.3, -0.4, -0.6, -1.2, -2.4`. A rate
      10x too steep makes the decay/release time ~10x too short (≈3986 timecents
      early), so sustained/pad instruments collapse to near-silence. The single
      curve fits ~68 untouched neighbours to 5 decimals, and index 126 (at the
      curve's pole) is pinned to `-2.4` because leaving it at `-24` after fixing
      125→`-1.2` would introduce a fresh 20x discontinuity. Bug is upstream
      (traces to commit e99708a, 2019). Verified by cross-checking the curve fit
      three ways (independent derivation, adversarial refutation, external
      DS/3DS shape reference) and a clean Release rebuild. Confirmed in the
      output: regenerating MeetSound `BANK_BGM.sf2` shifts exactly 99 release
      generators by +3986 timecents (10x longer), no other bytes. Note the
      original repro, `BGM_DEN_EMPTY_LANDSCAPE`, is *not* affected by this fix —
      its four instruments use release `127` (the instant sentinel, special-cased
      before the table), so old/new render bit-identical; that track's wrongness
      was the release-127 cutoff and dropped reverb (both below), not decay.
      Console A/B still worthwhile for the many tracks that do use the table.
- [x] Emit the per-note **tune** field, previously dropped. `Cbnk.cpp`'s `Note 0x24`
      (velocity-region `+0x14`) is an `f32` pitch ratio that caesar read and discarded —
      it was not even stored in `CbnkNote`. It is `1.0` for ~99 % of notes, but real
      detunes occur (`0x3F7B9A21` = 0.9828 = −30 cents; `0x3F811D26` = 1.0087 = +15
      cents). Now stored as `CbnkNote::Tune` (raw bits `memcpy`'d to `float`) and emitted
      via a new `ConvertTune` (`cents = 1200·log2(tune)`) as SF2 `kCoarseTune` (semitone)
      + `kFineTune` (cent), split so the fine part stays within ±50 cents and the
      remainder becomes whole semitones. A note at exactly 1.0 (the >99 % case) yields
      0/0 and adds no generator; sf2cute sorts generators into spec order on write, so the
      new tune generators never disturb the byte layout of the untouched notes. A corrupt
      bank's tune ≤ 0 / NaN is guarded (non-finite cents → no detune) so `lround()` stays
      defined. The logic lives entirely in `Cbnk::Convert`, so it covers both direct-CSAR
      and group-resident banks with no second code path.

      **Verified** by A/B against the pre-change build over **19 archives (~74,500 output
      files)**: every `.wav`, `.mid`, `.log`, and raw sub-file dump (`.bcbnk`/`.bcgrp`/
      `.bcseq`/`.bcwar`/`.bcwav`) is byte-identical, and **only 24 of 1,222 `.sf2` differ**
      — each solely by inserted `kCoarseTune`/`kFineTune` generators (sample audio `sdta`
      byte-identical), 569 tune generators total. The sparsity (only detuned notes change;
      24 of 1,222 banks) independently confirms the field offset — a misread would perturb
      nearly every note. Both cited example bytes reproduce exactly in the output:
      `0x3F811D26` → MeetSound `BANK_BGM` `fineTune 15`; `0x3F7B9A21` → GardenSound
      `BANK_BGM_DJ_FAMICOM` `fineTune −30` (the roadmap's earlier "−31" was a loose
      approximation; precise value is −30.0). The shared Kirby `B_ST_FGM` bank carries the
      same ~25 detunes across all four Kirby titles tested. Remaining nuance: the `0x28`
      interpolation byte is still read-and-dropped (fine — SF2 playback is always
      interpolated). Console A/B not required: the change only *adds* pitch data the engine
      itself applies, and the two ground-truth byte patterns round-trip exactly.

      This was the *only* discarded per-note field carrying lost musical intent: the three
      4-byte fields at `Note 0x2C`/`0x30`/`0x34`, long suspected of holding LFO / graph-
      envelope / randomizer tables, were resolved (2026-07-09) to be the self-referential
      `DataRef` chain that points at the ADSHR envelope caesar already reads at `0x38`
      (`0x20` → ref; type `0`; offset `8`; `0x30 + 8 = 0x38`). They are invariant across
      1,628 notes in 57 banks and three engines, and confirmed against the voice-setup
      code at vaddr `0x192390`–`0x1923C8`. Nothing to recover there — the `Analyse` labels
      could be renamed to "ADSHR ref" to stop them looking like an open question. The
      `0x28` interpolation byte is read but never emitted; that is fine, SF2 playback is
      always interpolated.
- [x] Map the sequence FX-send commands to reverb (CC91) / chorus (CC93). The
      converter dropped `0xD9` (fx send a) and `0xDA` (fx send b) with a
      "not implemented" warning, so extracted MIDIs were bone-dry even where the
      game routed tracks through the DSP reverb/chorus — one reason
      `BGM_DEN_EMPTY_LANDSCAPE` sounded wrong vs console (525 reverb-sends dropped
      across MeetSound; 4 on that track alone), though the bigger cause on that
      track was the release-127 cutoff (below). Now `0xD9`→CC91 reverb depth and
      `0xDA`→CC93 chorus depth, passing the 7-bit send level through (observed
      0-120; clamped 0-127 so the MIDI writer can't silently drop it). Verified:
      the track's MIDI now carries 4 `CC91=60` events (was 0), and a reverb-on
      FluidSynth render differs from the old dry render by 11% RMS. Remaining
      unmapped: `0xDB` main send and the `0xD2` envelope-sustain override (no
      clean MIDI CC equivalent).
- [x] Fix envelope release `127` being treated as instant. `ConvertRelease`
      special-cased `release == 127` to `-12000` timecents (~1 ms), chopping any
      such voice dead at note-off. That is backwards: `127` is a *long*-release
      sentinel (the 0-126 table already spans fast→slow; nothing uses `127` for
      an instant stop), and on 3DS these voices ring out for seconds. This — more
      than the dropped reverb — is why `BGM_DEN_EMPTY_LANDSCAPE` (whose four
      instruments all read `A=D=S=R=127`) sounded sharply cut off. Now mapped to
      ~3.5 s (`ConvertTime(3.5)`), calibrated by A/B of patched soundfonts against
      a Citra HLE capture; the four pads went from `-12000` to `~2168` tc and the
      render matches the chosen reference to floating-point noise. **Validated
      against a real console capture** (2026-07-08, 192 kHz line-in off the CFW
      New 3DS, `EMPTY_LANDSCAPE_console.wav`): the fixed render's loudness
      distribution matches console (median ~-8 dB below peak, same ~18 dB dynamic
      range, neither ever below -30 dB — the instant-cutoff signature is gone).
      The exact release *time* is not measurable from that dense track (a voice is
      essentially always sounding, so its aggregate envelope is near-identical for
      1 ms vs 5 s release). So the value was pinned from a *second* console capture
      (2026-07-08) of `BGM_MAIN_Mii_Only_One`, which has a 1.61 s all-voices-off
      gap at ~51 s where sentinel voices ring out exposed. **A least-squares fit of
      that gap's decay against a rendered release grid (aligned at the -25 dB
      crossing, over the reliable -26…-43 dB window above the recording's -49 dB
      noise floor) minimises at 3.5 s** (RMS 4.5 dB; 4.0 s→7.0, 5.0 s→12.3).
      **BUT this is now DISPUTED — 3.5 s likely over-blends and is too long.** A
      controlled busy-section comparison of the *same* console capture (dense
      passage, only release varied between renders) shows console peak-to-trough
      articulation = 11.1 dB vs renders 0.3 s→9.4, 1.0 s→6.5, 3.5 s→5.1: console
      sits at the SHORT-release end (polyphony/voice-stealing ruled out). Since all
      34 sentinel programs are identical full-sustain/instant-decay voices, the gap
      note == the busy pads, so they share one release; if busy is short, the gap's
      long tail is **DSP reverb, not release**. Reading: the note release is short
      and the ring is reverb (already emitted as CC91) — `ConvertTime(3.5)` fakes
      reverb with note-sustain, OK for sparse pads (both the gap fit and
      EMPTY_LANDSCAPE confound reverb+release) but wrong for busy tracks.

      **RESOLVED BY DISASSEMBLY (2026-07-09): `127` = instant, NOT long — the dispute
      is settled against 3.5 s.** The `code.bin` RE is done (see
      `NW4C-disasm-handoff.md`). The NW4C rate-conversion routine (Mii Plaza `code.bin`
      @ vaddr `0x201D60` decay / `0x201E3C` release) is byte-for-byte the Wii NW4R
      `EnvGenerator::CalcRelease`, including `if (x == 127) return 65535.0f;` — 65535 is
      the *fastest* per-ms rate, i.e. an effectively instant cutoff. So byte 127 is the
      instant/fastest sentinel at the driver level (same as DS/Wii), and the seconds-long
      tail is **DSP reverb**, not note release.

      **✅ APPLIED (2026-07-09, session 3). Default is now instant; `--pad-sustain` keeps
      the old behaviour opt-in.** The listening A/B that gated the flip was finally run
      properly (instant + CC91 reverb, which had never been rendered — every prior test
      compared instant *dry*). Findings, on `BGM_MAIN_Mii_Only_One`'s 1.62 s
      all-voices-off gap at 50.90 s:
        - Instant release sounds **console-correct** to the user, both dry and with reverb.
          The long tail the 3.5 s value was inventing simply is not in the console output
          the way `ConvertTime(3.5)` renders it.
        - A GM player's reverb cannot stand in for the DSP's. At the game's own CC91=60
          send, FluidSynth's freeverb contributes ~1 dB and leaves the gap silent
          (−85 dB at +0.5 s vs the 3.5 s render's −36 dB). Boosting it (room 0.85) only
          reaches −54 dB and, per the user's ear, "sounds like a real room — the 3DS's
          reverb goes in a different direction". **Do not try to compensate by raising the
          send level or the player's reverb; the shape is wrong, not the level.**
        - **`BGM_DEN_EMPTY_LANDSCAPE` cannot settle this question and never could** — it is
          dense enough that a voice is always sounding, so instant and 3.5 s differ only
          marginally (peak −8.8 vs −8.1 dB, no near-silent frames either way). Months of
          argument used the one repro that does not discriminate. `Only_One` is the
          discriminating track because it has the only exposed tail. The user accepts that
          EMPTY_LANDSCAPE's pads now read short — they *are* short, and the console's
          sustain there is carried heavily by DSP processing that a soundfont cannot encode.
        - Implementation: `Options` struct (`src/Options.hpp`) threaded
          `Caesar` → `Csar` → `Cgrp` → `Cbnk`, replacing the loose `bool P`.
          `--pad-sustain[=SECONDS]` (bare flag defaults to 3.5) is named for the deviation,
          not for correctness, and its help text says so. A default-visible notice now
          fires on any bank containing release-127 voices, worded differently per mode
          (default: the tail is DSP reverb, use a reverb-capable player; with the flag: the
          tail is faked). Verified: default output is byte-identical to a hardcoded-instant
          build; `--pad-sustain` is byte-identical to the old 3.5 s build; across 26
          archives the flag moves **only `.sf2` bytes** (never `.mid`/`.wav`/`.log`), and on
          a sentinel-free archive it emits no notice and is a no-op. Invalid values
          (`abc`, `-1`, `0`, `3.5s`) are rejected.

      **`decay == 127` is the same branch and also instant → caesar's decay-127 handling
      was already correct** (both setters share the one `CalcRelease` curve, so
      `decay == 127` hits the same `→ 65535.0f` fastest-rate branch; no change needed).

      **REVERB LOCATION CONFIRMED, AND THE RE ENDS HERE (2026-07-09, session 2).** A
      15-agent investigation (5 recon + 9 adversarial verifiers) settled the last three
      open questions; all three claims survived 3-of-3 refutation attempts. See
      `NW4C-disasm-handoff.md` for addresses and evidence.
        - **Reverb is computed by the embedded Teak DSP firmware, not by ARM11 code.** This
          *reverses* the Wii architecture (where NW4R's `FxReverbHi` ran on the PowerPC via
          `AXFXReverbHiCallback`), so it needed checking rather than assuming. Mii Plaza's
          `code.bin` contains only the DSP *upload path* — vaddr `0x10D204` hands
          `LoadComponent` the firmware pointer `0x355100` and size `0xC288`, byte-exact the
          embedded `DSP1` blob — and contains no comb/allpass delay tables and no
          `Reverb`/`AXFX`/`AuxBus`/`nw::snd` strings at all. `0xD9` "fx send a" sets a DSP
          aux-bus mixer gain (`SourceConfiguration.gain[1]`/`[2]`), so caesar's `0xD9 → CC91`
          mapping is semantically right.
        - **The NAND dump, `otp.bin` and `movable.sed` are not needed.** No standalone
          `dspfirm.cdc` exists on 3DS NAND; every app embeds its own copy in `.code`. The
          five already-decompressed copies in `re_extract` are strictly more usable than the
          LZSS-compressed NAND ones. Extractor: `re_extract\dsp_extract.py` (self-certifying
          — the firmware's own per-segment SHA-256s all verify).
        - **RE'ing the DSP reverb cannot improve the SF2/MIDI *exporter*.** SF2 and MIDI
          carry only a reverb *send amount* (SF2 generator 16 `reverbEffectsSend`; MIDI
          CC91) — never an algorithm, IR, room size, or coefficients. caesar already emits
          both sends, so the exporter is at the format ceiling. FluidSynth applies Freeverb,
          which is not the 3DS reverb and cannot be tuned into it.
          **Scope note (superseded for the player):** this verdict holds *only* for the
          SF2/MIDI export path. The project's actual goal is a tool suite including a
          console-accurate player, which has no format between it and the speaker — there,
          reverb is required and is on the critical path. See
          [SUITE-DESIGN.md](SUITE-DESIGN.md). Teak *disassembly* still isn't needed: the
          reverb is recoverable behaviourally by running the firmware in `teakra` offline
          and capturing its impulse response.

      **ROOT CAUSE (user's ear, 2026-07-08): no single release can ever be right.**
      A per-instrument A/B ("0.3 s perfect for some notes, too short for others;
      1.0 fits nothing; 3.5 fits a couple but muds the rest") plus `variance.py`
      shows all 34 sentinel programs are ENVELOPE-IDENTICAL (attack/hold instant,
      decay 127, full sustain, release 127). The tail variation the user hears is
      NOT in the envelope — it lives in the **sample** (6 one-shot vs 28 looped;
      loop lengths 225…28k samples) and the **per-note reverb sends**. So byte 127
      is one global behaviour; caesar is being asked to fake, with one release knob,
      a variation that physically lives in the samples + reverb. Accurate-fix
      options, best→cheapest, as they stood at the time (option 1 was subsequently
      done and option 4 became the shipped default; the rest stand):
        1. **RE the ARM11 `code.bin` (`nw::snd` over `nn::snd`)** — settles the
           *envelope* half. The whole BCSEQ/BCBNK interpreter (sequence parse, note
           alloc, ADSR, LFO, pitch, bank lookup) runs in game-side ARM11 code, so the
           true meaning of release/decay `127` lives here. But note the envelope
           *curve* is already known byte-for-byte from the NW4R (Wii) decomp
           (`doldecomp/ogws` `snd_EnvGenerator.cpp` `CalcRelease`) and matches
           caesar's `DecayTable`; what is genuinely open is only whether NW4C kept
           NW4R/DS's `127 → 65535` (instant/fastest) branch or changed it. Same place:
           the 3 discarded per-note 4-byte fields (`Cbnk.cpp` Note 0x2C/0x30/0x34).
           Target `MiiPlazaEX\code.bin` (see prep note below). **Correction (prep,
           2026-07-09): the reverb is NOT in `code.bin`.** `code.bin` only writes the
           aux-send *level* (the CC91-equivalent) into the DSP voice's
           `SourceConfiguration`; the reverb *algorithm and room coefficients* live in
           the embedded DSP firmware (Teak core) and are still undocumented (Citra/
           Azahar HLE leaves the reverb block as 26 padding words, TODO). So a
           `code.bin` disassembly cannot answer the per-instrument-tail (reverb)
           question — only the envelope-127 question.
        2. **RE / model the 3DS DSP reverb** — **out of scope for the SF2/MIDI exporter;
           ON THE CRITICAL PATH for the player (2026-07-09).** Confirmed to govern the
           per-instrument tails and to live in the DSP1 Teak component embedded in each
           app's binary (not the ARM11 image). SF2/MIDI can only carry a reverb *send
           amount*, so the exporter can never use it. A player can, and must — skip it and
           the player reproduces exactly the `EMPTY_LANDSCAPE` dryness this whole thread
           began with. **Do not disassemble the Teak code, and do not crib the Wii's
           reverb**: `ogws`' `snd_FxReverbHi.cpp` is a wrapper around the Wii's PowerPC-CPU
           `AXFXReverbHi*` SDK calls, so lifting it would import Wii reverb into a 3DS
           player. Recover it behaviourally instead — run the real firmware in `teakra`
           offline, impulse the aux bus, capture the tail, fit a comb+allpass model, and
           validate against a New 3DS line-in capture. Note the firmware is **not** shared
           across all titles: three distinct images across five extracted apps (Mii Plaza
           `944b40b5…`; eShop = Photos = System Settings `8e213f3e…`; 3DS Sound
           `5c03dd63…`, the AAC-capable variant) — per-SDK-generation, not once-off.
           Addresses in `NW4C-disasm-handoff.md`.
        3. **Per-instrument isolated-note console capture** — a generated test
           `.bcseq` playing each sentinel instrument as one note→silence; measure
           each tail empirically (tooling exists). No RE; laborious.
        4. **Faithful model**: set release-127 to the true short value + rely on
           emitted CC91/93, optionally boosting reverb depth to offset weak GM
           reverb in common players; document that faithful playback needs a
           reverb-capable player.
        5. **Sample-loop-aware release** (cheap stopgap): don't force long release
           on one-shot samples; cap release relative to loop length. Heuristic,
           reduces mud without RE.
      ~~**Open follow-up:** `decay == 127` (`ConvertDecay`)~~ — **resolved 2026-07-09.**
      Both setters share the one `CalcRelease` curve, so `decay == 127` hits the same
      `→ 65535.0f` fastest-rate branch. caesar's existing instant treatment of decay-127
      is correct and needs no change.

      ~~**Remaining decision (needs the user's ear — reverses committed `b078932`).**~~
      **Done — see "✅ APPLIED" above.** One caveat from that work survives as a standing
      rule: do **not** set an SF2 `reverbEffectsSend` generator to compensate for the
      missing tail. The known send levels live in the sequence, not the bank, so it would
      only double-count the CC91 that `Cseq` already emits.

      **Disassembly prep — target selection & toolchain (2026-07-09).** Before
      committing to a target we checked whether "engine version drift across titles"
      is a real hazard. Conclusion: it's real but minor, and Mii Plaza is a sound
      target.
        - **How the engine ships.** NW4C `snd` is *statically linked into each
          title's own binary* (confirmed via leaked Sun/Moon build props linking
          `libnw_snd.a`; the OS exposes only voice-level `dsp::DSP`/`csnd:SND`, no
          sequence service). So every `code.bin` carries its own copy — there is
          genuine per-title version drift, but the ground truth for a given archive
          is that title's own binary. Since the release-127 repros
          (`EMPTY_LANDSCAPE`, `BGM_MAIN_Mii_Only_One`) are Mii Plaza archives,
          `MiiPlazaEX\code.bin` *is* the correct ground truth for them.
        - **Drift is minor and doesn't touch the envelope.** The DS→Wii→3DS→WiiU→
          Switch sequence/bank/envelope lineage is essentially invariant: the
          decay/release curve is byte-identical (up to a representation scale) across
          DS `SSEQPlayer`, NW4R `ogws`, and caesar's own table; sequence opcodes match
          between the CSEQ command list and Kinnay's BFSEQ table. Our corpus shows 5
          CSAR container versions (0x02000000 … 0x02030200), 2 BCSEQ (1.0.0.0 /
          1.1.0.0), and just **1** BCBNK (1.0.1.0) — and caesar already parses all of
          them with one code path (the only version branch is `Csar.cpp:74-80`). Mii
          Plaza is launch-era (CSAR 0x02000000, the *oldest* engine), which is exactly
          right for its own archives; if a late-era title ever needs confirming, diff
          its `code.bin` against Mii Plaza's with BinDiff rather than re-RE'ing.
        - **Mii Plaza specifics.** `MiiPlazaEX\code.bin` decompresses 1.45 MB → 2.51 MB
          and is monolithic — **no `.cro` dynamic modules** in its romfs — so the
          whole `snd` runtime is in one flat image (the easy case; nothing to chase
          into CROs). It embeds its DSP1 firmware at file offset **0x255100** (the `DSP1`
          magic sits at `+0x100` = 0x255200, after the RSA-2048 signature).
        - **Toolchain.** Decompress `.code` with GodMode9 "Extract .code" on-console
          (auto-decompresses) or `ctrtool --decompresscode` (the BLZ backwards-LZ;
          we already scripted a decompressor and produced `code.dec.bin` locally).
          Load raw at vaddr **0x00100000** (ARMv6K, LE) using the exheader's text/ro/
          data code-set info — via `kynex7510/3ds_ida` (IDA, maintained 2025) or
          `Martmists-GH/ghidra-ctr-loader` (Ghidra), or a plain raw import + manual
          segment splits. The exheader is the one missing piece: dump it with
          `ctrtool --exheader=` or GodMode9's NCCH mount. Use the NW4R `ogws`/`ss`
          decomp `snd_EnvGenerator.cpp`/`snd_MmlParser.cpp` as the structural map, and
          `SMBNext/nsmb2-headers` `symbols.ld` (real `nw::snd` addresses in a shipped
          3DS binary — note NW4C uses `nw::snd::internal`, vs NW4R's `nw4r::snd::detail`)
          as an anchor set. No public NW4C `snd` decomp exists; disassembling with the
          NW4R decomp as a crib is the only route. For the exact per-title NW4C `snd`
          revision, read the NCCH **plain region** SDK tags (e.g.
          `[SDK+NINTENDO:NW4C_3_7_5_snd]`) — a separate NCCH section our ExeFS-only
          dumps don't include, dumpable via GodMode9.
        - **Reverb caveat (repeated because it's the crux).** A `code.bin`
          disassembly answers envelope-127 but **not** the per-instrument tails —
          those are DSP-firmware reverb (option 2), a distinct `teakra` job on the
          embedded DSP1 component, which is shared across titles.

      **Disassembly prep — extraction DONE, envelope anchors located (2026-07-09).**
      The local `3ds firmware` dump folder holds fully-decrypted base `.cia`s
      (ctrtool: `Crypto key: None` → no keys needed). `ctrtool.exe` does the whole
      chain and auto-decompresses `.code` — so **GodMode9 was not needed**. Extracted
      exheader + plain region + decompressed `code.bin` for Mii Plaza (MeetSound),
      eShop (TigerSound), 3DS Camera/"Photos" (PNOTE_Sound), System Settings (mset),
      3DS Sound (SNOTE) into `re_extract\<App>\`. Mii Plaza `code.bin` is
      byte-identical to the earlier scripted BLZ decompress (cross-validated).
        - **Engine confirmed present in every binary, incl. Mii Plaza** — via BCSAR
          magics and the NW4R-form envelope `DecibelSquareTable` fingerprint. (Mii
          Plaza's plain region has no per-module `NW4C_snd` tag — early CTR_SDK 5.2
          omits it — but the fingerprint proves the engine is compiled in.)
        - **Envelope anchors (Mii Plaza, load base 0x00100000):** `DecibelSquareTable`
          @ vaddr **0x328844**, `attackTable[128]` @ **0x328944**, both in `.rodata`.
          The envelope generator (`CalcRelease` + the release-127 branch) references
          these by address, so they are the entry points for the 127 investigation.
          Tables are byte-identical between Mii Plaza (SDK 5.2) and eShop
          (`NW4C_3_6_1`, SDK 11.2) — envelope invariance now confirmed *empirically*
          in the target binaries, not just inferred from the Wii decomp.
        - Binaries are **stripped** (no `nw::snd` symbols), so identification is by
          envelope-anchor xref + NW4R (`ogws`) structural match.
        - **Remaining gap: a disassembler.** Either install Ghidra +
          `Martmists-GH/ghidra-ctr-loader` (free), or `pip install capstone` and
          script the xref hunt to 0x328844/0x328944 headlessly. The NAND dump in
          progress is not required. (Since resolved: the `capstone` route was used
          for the session-3 disassembly work recorded above and in
          `NW4C-disasm-handoff.md`.)

## v0.5.0 §5 — Licensing

The vendored `libsmfc` shipped without a license notice, but it is loveemu's
MIT-licensed code (identical to the copy in
[loveemu-lab](https://github.com/loveemu/loveemu-lab)); the copy had simply
dropped the repo-level license. MIT is GPL-3.0-compatible, so there is no
conflict with caesar's GPL-3.0.

- [x] Add the MIT notice for `libsmfc` (`src/libsmfc/LICENSE`) and document the
      third-party licenses in the README. Binaries are now distributable.

## v0.5.0 §6 — Continuous integration & first release

- [x] GitHub Actions workflow: build on every push. Scope grew from the original
      "start with Windows/MSVC" to a **three-OS matrix** (`windows-latest`,
      `ubuntu-latest`, `macos-latest`), since the Linux path is now proven and
      macOS runners are free on public repos. `.github/workflows/build.yml`:
      push/PR-to-`master` + `workflow_dispatch`, `permissions: contents: read`,
      concurrency-cancel of superseded runs, `fail-fast: false`, the verified
      portable incantation (`cmake -S . -B build -DCMAKE_BUILD_TYPE=Release` then
      `cmake --build build --config Release --parallel`), and a `shell: bash`
      usage/liveness smoke that tolerates caesar's by-design non-zero no-input exit
      while failing if the banner is absent (a crash signature). Runs on
      **GitHub-hosted runners**, not self-hosted: caesar is a public repo, so a
      self-hosted runner would let a fork PR execute code on the always-on host —
      a documented RCE risk with nothing to gain (hosted is free and the build is
      ~17 s). Private hardware remains the A/B bench for copyrighted archives,
      which can't enter public CI.
- [x] Release workflow: `.github/workflows/release.yml`, triggered on `v*` tags.
      Build matrix (same three OSes) → per-OS `caesar-<os>-<arch>.zip`
      (binary + `LICENSE` + `README.md`) → `upload-artifact@v4` → a single gather
      job (`needs: build`, `permissions: contents: write`) that downloads all zips
      and publishes one GitHub Release via `softprops/action-gh-release`, **pinned
      to a commit SHA** (it holds the only write token) with
      `generate_release_notes`. `.github/dependabot.yml` keeps the actions current.
- [x] Add a CI status badge to the README (links to the `build.yml` runs).

      Validation before first push: both workflows pass `actionlint` 1.7.12 clean
      and parse as valid YAML; the build commands are the same ones verified
      end-to-end on Linux. The live run has since gone green across all three
      hosted OSes.
- [x] **v0.5.0 shipped 2026-07-10** — the `v0.5.0` tag was pushed and
      `release.yml` published the first maintained GitHub Release, with
      `caesar-windows-x64.zip`, `caesar-linux-x64.zip`, and
      `caesar-macos-arm64.zip` attached.

## v0.5.1 — MIDI-fidelity patch (shipped 2026-07-12)

The item-level release record, moved here from the roadmap after release. A
post-release opcode-by-opcode audit of the MIDI converter against the
12,308-file corpus (scoped 2026-07-10) found the discrepancies below. All were
exporter-side, bounded, and touched `.mid` output only; every item shipped in
v0.5.1 (released 2026-07-12), each verified by corpus A/B and — where output
changed — an independent SMF parse of every changed pair. Full narratives are
in [Fixed bugs](#fixed-bugs) below; the user-facing summary is the changelog's
`[0.5.1]` section. Two engine-level discoveries landed alongside: the
note-wait default is ON (a long-standing timing bug affecting ~112k notes) and
tie mode's true semantics — both also below.

- **Fixed the GM percussion-channel collision** — track 9 now relocates off
  GM channel 9 to a free channel (or, when all 16 tracks are used, stays put
  with a GS "rhythm part off" SysEx for part 10); the SMF track layout is
  unchanged, so sequences without a 10th track are byte-identical.
- **Triaged the ~1,020 surfaced controller/parameter drops** — plain
  out-of-range volume/pan/master-volume/expression values now clamp to 127
  with an approximation notice (unevaluated `Rnd`/`Var` stand-ins keep
  dropping with a notice until suite stage 4), and a caller-side `bpm > 0`
  guard closes the vendored `libsmfcx.c` zero-BPM division UB. Corpus A/B
  byte-identical (82 archives, 257,097 files).
- **Fixed the two mis-wired vibrato/pitch controls** — `0xE3` sweep pitch
  no longer masquerades as CC78 (it drops with an honest notice until the
  stage-2 player can render pitch-bend ramps), and `0xE0` mod delay — s16
  in **5 ms units** per the NW4R decomp, correcting the triage's
  "milliseconds" — scales into CC78's relative upper half (64 = no delay,
  saturating at 1 s). A/B: 1,772 `.mid` diffs, every one CC78-only by
  independent SMF parse; out-of-range drops fell 1,020 → 230.
- **Passed finite loop repeat counts through.** `0xD4`'s count now drives
  EMIDI CC116 and `0xFC` emits the spec-fixed CC117 = 127, so EMIDI-aware
  players honour a finite "play N×" instead of looping forever (0 stays
  infinite in both conventions; counts ≥ 128 clamp to 127 with a notice).
  (Fully unrolling repeats in the timeline stays stage-2/5 flattening work.)
- **Damper pedal (`0xDF`) — the reported bug was a phantom; hardened
  anyway.** The triage's "argument is a bool" premise was *refuted* (NW4R
  thresholds it at `>= 64`, exactly as MIDI CC64 does, and every corpus
  value is already 0 or 127), so the prescribed `? 127 : 0` would have
  inverted args 1–63; caesar now applies the engine's own threshold, which
  is byte-identical on the corpus and fixes a latent >127 drop.
- **Implemented the two dropped commands — but neither was the prescribed
  one-liner.** The engine *sums* `0xDC` init_pan with `0xC0` pan, so a raw
  CC10 write clobbers the pan (76 corpus tracks set both); caesar now tracks
  both terms and emits the combined position. And `0xD8` lpf_cutoff is
  darken-only — the engine clamps its scale at 64, so a raw pass-through
  would have told synths to brighten past the sample's own tone (261
  commands). Both semantics confirmed in the 3DS binary itself (the CSEQ
  dispatcher, found at last). A/B: `.mid`-only, 2,385 files, every diff
  CC10/CC74 by independent SMF parse.
- **Stopped `0xB2` mono/poly from silencing the channel** — the census
  confirmed mid-track firings (56 of 249 corpus executions, 35 after notes
  were already sounding), so the CC126/CC127 emission is demoted to a
  default-visible "no MIDI equivalent" notice.
- **Gated the vibrato CCs on mod type (`0xCC`)** — tracks whose LFO
  targets volume (tremolo) or pan (auto-pan) no longer render as pitch
  wobble: CC1/76/77/78 are suppressed on those spans, a live CC1 is
  zeroed when the LFO leaves pitch, and persisted values are restored on
  return (the engine keeps them across a retarget — NW4R-confirmed). A/B:
  2,146 `.mid`-only diffs across 58 archives, every event a removed
  CC1/76/77/78 or an inserted CC1=0 by independent SMF parse.
- **Warning-hygiene pass over the drop sites** — every drop/approximation
  is now a default-visible categorized notice: span/priority/front-bypass
  demoted to benign "no MIDI equivalent", the dead extended-command warning
  chain revived (parse now records the extended opcode) with its mod4
  labels corrected against CtrCafe, per-execution notices for the silent
  `Rnd`/`Var`/`[If]` manglings, and final unknown-opcode catch-alls
  (`0xDE` FxSendC included). Byte-identical corpus A/B.
- **Closed the two wrong-arg-count desync hazards** — the `_t` trailing
  duration is now consumed for every command form (not just `0xB0–0xDF`),
  and the fixed-1-byte group (plus `0xCC` and the extended mod-types) reads
  its argument through the prefix-aware path; the `0x90`/`0x96`/`0xB7–0xBC`
  non-opcodes now fail fast instead of swallowing guessed lengths, and `_t`
  ramps surface a per-execution flatten notice. Byte-identical corpus A/B.
- **`Rnd` values now convert as the range midpoint** instead of the
  minimum (which silently biased 196k volumes, 177k pitch bends, and 94k
  rest durations low) — the honest deterministic stand-in until the
  convert-time VM brings real randomness. `.mid`-only A/B.
- **Tie mode (`0xC8`) implemented** — tie regions flatten to gap-free
  back-to-back segments (one note per commanded pitch/velocity, sustaining
  through gates and rests, released at the next tie command/`Fin`/track
  end; NW4R-confirmed semantics), replacing the per-note re-attacks. The
  re-attack-at-pitch-change approximation is surfaced per region.
  `.mid`-only A/B.
- **Adopted a changelog** (`CHANGELOG.md`, Keep a Changelog format; release
  zips bundle it and `release.yml` publishes the version's section as the
  release notes). Convention: every user-facing change adds a line under
  `[Unreleased]` in the same commit, stating its output impact
  (output-identical vs which output types change).

## The convert-time variable VM (2026-07-13)

The largest single fidelity item since the fork began: the sequence variable
machinery — 353k `setvar`-family ops, 210k comparisons, the `[If]` prefix,
and `Var`-valued arguments — now *executes* during conversion instead of
dropping with notices. This entry is the full record: semantics sourcing,
converter policies, the verification net, and the two design rules the
verification itself forced.

**Semantics sourcing — three independent layers, and a real engine
divergence.** (1) The NW4R decomp (kiwi515/ogws `snd_MmlParser.cpp` /
`snd_SeqPlayer.cpp` / `snd_SeqTrack.cpp`) supplied the op formulas; (2)
GotaSequenceLib supplied the CTR byte map but was found wrong in **five**
places (garbled `notvar`, exclusive-max `Rnd` roll, unguarded ÷0, unchecked
variable indices, global-var default 0) — every one resolved in NW4R's
favour; (3) a fresh capstone disassembly of MiiPlaza `code.bin` byte-verified
all 18 ops in the shipped 3DS engine (addresses in the disasm handoff,
Session 4). The disassembly also settled scoping — 16 player locals (idx
0–15), 16 **process-global** vars at an absolute address (16–31), **16**
track vars (32–47, not 8), NULL no-op at ≥48 — and caught a genuine
NW4C≠NW4R divergence found nowhere else: **the CTR port gates `Fin` and
`Return` behind `[If]`** (`[If] Fin` with a false flag keeps the track
playing), where the Wii engine returns FINISH outside the gate. The Wii
reading had already been written into the implementation spec; the binary
overruled it mid-flight. Only the inert `0xFE` alloc-track escapes the gate.

**Converter policies (each surfaced by a notice).** Variables initialise to
**0** — a deliberate policy, not the hardware's −1 power-on value: the
roadmap-mandated two-init corpus A/B showed init −1 rescues *nothing* (0
files) while silencing **1,294 more** files and ~309k note-ons, because
authored comparisons overwhelmingly key on 0 as the default section; the
per-group mechanism diagnoses independently confirmed init choice was
irrelevant to every contested file (their variables are sequence-written
before read). `randvar` and `Rnd` arguments stand in their range midpoint
(the VM is deliberately PRNG-free — one input, one reproducible file). Reads
of never-written variables fire a per-execution notice naming the variable —
the honest marker for game-seeded state. `cmpFlag` inits true per track;
skipped commands consume arguments and no time; an `[If]`-skipped comparison
cannot write `cmpFlag` (all binary-confirmed).

**Control flow.** The two-reachability dispatcher heuristic is deleted —
conditional jumps evaluate exactly. Backward conditional takes follow the
spin-wait/counted-loop rule (allowed while VM state changed since the target
last ran, under a 1024-per-site revisit budget): a counted loop unrolls until
its comparison clears; a spin-wait's body plays once. A per-track execution
budget (1M commands, added after the adversarial review) is the terminal
backstop and incidentally closes a latent pre-existing hang on `Call` cycles.
No loop markers ever come from conditional jumps.

**The re-roll-loop escape rule — forced by verification.** The first corpus
census found 482 sound→silent files. Mechanism diagnosis (per-group, against
the raw `.bcseq` streams, with a validated Python re-implementation of both
walks) split them three ways: (a) **50 unique Pokémon `niji_sound` files
(403 notes)** are self-contained RNG re-roll loops — `randvar`, compare,
`[If]`-exit to the play block, unconditional jump back — which on hardware
ALWAYS eventually play (every threshold satisfiable), but whose exit a
PRNG-free midpoint can never roll open; the unconditional back-jump then
read as a "whole-song loop" and the track ended silent. The fix: when the
whole-song-loop rule fires, if the loop span contains an `[If]`-jump the
gate turned off **whose comparison read only sequence-written state**, take
that exit once — it is the loop's guaranteed hardware escape. (b) **138
GardenSound files** are game-triggered spin-wait dispatchers polling
never-written variables (`cmp_ne var33 != var17`-style) — the old converter's
notes were *fabricated* by the heuristic taking an arbitrary branch; honest
silence-at-rest is console-accurate, so these are deliberately NOT escaped
(the never-written tag excludes them), and each names its trigger variable
in a notice. An opt-in trigger-seed preview mode is filed on the roadmap.
(c) **17 niji selector chirps + 6 GreenCube selectors** are random one-shots
whose midpoint outcome is the (majority) "no fire" branch — honest silence.
After the rule landed, the census settled at exactly the diagnosed
honest-silence population (332 files incl. archive duplicates) and the 50
re-roll files recovered all 403 notes; 11 additional ambience/engine SEs
(bakery cafés, Zelda waves, kart wind, WarioWare engines) gained notes the
old converter never reached.

**Verification.** Corpus A/B (82 archives, 257,125 files/side): every diff
`.mid`-only — 3,356 files across 55 archives, none added or removed, no
`.sf2`/`.wav`/raw-dump byte moved; 19 machinery-free archives byte-identical
including stderr. Independent SMF parse of all 3,356 changed pairs: zero
parse errors; net **+37,486 note-ons** (+55,175 gained as conditional content
became reachable, −17,689 lost to honest gating). Every sound→silent
transition mechanism-diagnosed and justified (above); the 909-file
dispatcher regression watch resolved as: the majority still sound via real
evaluation, 5 GardenSound files *gained* sound (incl. `SE_ESC_INSECT_HORNET`
0→1, `SE_ESCAPE_ENV_SHAPER` 0→5), and the 138 silenced ones are proven
fabrications. A three-lens adversarial review (engine-semantics fidelity /
byte-identity threat model / loop termination) confirmed **zero defects**;
its informational findings produced the execution-budget backstop and two
comment corrections. Two byte-diff oddities were run to ground as correct
improvements: `SEQ_BGM_PROLOGUE_12` swaps a same-tick loopStart/note-on pair
(the old converter executed an `[If]` tie-off unconditionally, finalizing the
tie mid-stream; the VM correctly gates it), and `SE_DJ_CTRL_WAIT_TO_FIN`
loses a bogus 7 BPM tempo + 8-tick rest that were the old variable-*index*
stand-ins (var7/var8 resolve to 0; the 0-BPM guard drops the tempo).

**Residue, documented.** Six GardenSound-class files whose trigger is seeded
still select a velocity-0 variant under the randvar midpoint (the known
midpoint approximation, not a silencing bug). GotaSequenceLib was dropped as
a cross-oracle (its execution layer failed five semantic checks); the
validated per-file Python walk simulators used for the diagnoses served that
role instead. The New 3DS in-game spot checks for default-section ground
truth remain available on request but were superseded by the two-init A/B's
unambiguous result plus the per-mechanism diagnoses.

## Fixed bugs

Concrete defects found while surveying and evolving the code, since fixed.
Still-open defects are tracked under "Known bugs" in ROADMAP.md.

- **The note-wait default fixed: tracks start with note-wait ON, as the
  engine does** (`Cseq.cpp`) (*2026-07-12*). A new bug found (and fixed)
  during the tie-mode work — caesar initialised `noteWait = false` (track
  time advanced only via explicit rests until an explicit `0xC7`), so every
  track that plays notes before its first `0xC7` was time-compressed:
  ~112k notes across 67 archives (instrumented census), overwhelmingly
  sound effects, lost their note-length waits — `SE_CTR_COMMON_WAIT`'s
  steps played on a 9-tick grid instead of the engine's 13 (gate 4 +
  rest 9), and the no-rest tied sweeps (`SE_Map_WarpstarUp*`, 300+ tied
  notes, zero rests) collapsed onto a single tick, which the tie-mode
  verification surfaced as 3,366 suddenly-silent files.

  **The evidence chain (three independent lines).** (1) The NW4R decomp's
  track constructor initialises `noteWaitFlag = true` (ogws
  `snd_MmlSeqTrack.cpp`). (2) An instrumented corpus census of explicit
  `0xC7` arguments: **44,349 executions disable note-wait vs 3,654 that
  enable it** — 92% disables is an authoring tool escaping an ON default
  (an OFF default would make 44k explicit "off" commands pointless). (3)
  The tied sweeps are dispositive: under OFF they are inaudible nonsense
  (a 327-step swell in one tick), under ON they are exactly the rising
  sweep the console plays. An earlier same-day reading of the rest-timed
  UI blips ("OFF matches; ON would drag them") mistook a genuinely
  ambiguous case for evidence — the sweeps and the `0xC7` census are not
  ambiguous. (A LayeredFS timing probe remains the definitive console
  check if ever doubted.)

  **Verification.** A/B over the 82-archive corpus: 257,097 files per
  side, none added or removed; only `.mid` changed — 12,562 files across
  66 archives (the 67th census archive's default-dependent notes shift
  nothing) — and stdout/stderr are byte-identical (no notice depends on
  the clock). Independent SMF parse of every changed pair (old side
  re-extracted and SHA-matched against the A/B manifest): **0 violations,
  0 unresolved**. Zero value changes on any event, zero control events
  added or dropped, zero events moving earlier; 112,987 events shift
  monotonically later (max 97,408 ticks). Non-tie notes keep key,
  velocity, and duration by construction (60,930 shifted intact); all
  3,255 duration changes are tie-span recomputations; 31,782 notes
  *reappear* inside tie regions as clean monophonic segments (99.96%
  non-overlapping, none creating new polyphony) — the silent sweeps
  restored. Same-channel note overlaps corpus-wide drop 39,080 → 1,995
  (collapsed chord-stacks becoming sequential audio), and end-of-track
  times only grow or stay. The 156 strict-monotonicity heuristic trips
  were each run to ground as benign loop-marker anchoring or tie-cluster
  restructuring with zero absolute earlier-moves.

- **Tie mode (`0xC8`) implemented — tied notes no longer re-attack as
  independent short notes** (`Cseq.cpp`) (*2026-07-12*). Closes the v0.5.1
  stretch item, completing the section's work items.

  **Ground truth (NW4R decomp, cross-checked against GotaSequenceLib's
  executing player and the NitroStudio2 spec — three independent sources
  agreeing line-for-line).** A tie region is ONE continuous monophonic
  voice: `MML_SET_TIE` (both edges!) releases and frees the track's
  channels, then latches the flag; with tie on, `SeqTrack::NoteOn` reuses
  the sounding channel and merely updates its key and velocity — no
  re-attack — and a fresh allocation stores length −1, which
  `UpdateChannelLength` never counts down, so the note-length argument is
  ignored for audio and the voice sustains through gates and rests until
  the next tie command, `Fin`, or track end. Note-wait still advances track
  time by the length argument, so tie affects audio duration only, never
  event timing. (For `0xC8` specifically Gota's player *executes* the
  command, so its bool arg-typing is validated — unlike the damper trap.)

  **The flattening.** MIDI has no "retune the sounding note" event a GM/SF2
  player honours, so each region flattens to gap-free back-to-back
  segments: a note command with a new (key, velocity) closes the current
  segment at its tick and opens the next; identical re-commands merge into
  one sustained note; the last segment extends to the region's end;
  zero-length segments (same-tick updates) are skipped. Segments close at
  every region exit — tie command, `Fin`, stray Return, whole-song
  loop-back, and the no-`Fin` end-of-bank walk exit. The remaining
  approximation — a re-attack at each pitch change instead of one
  continuous envelope — is surfaced by a per-region default-visible notice
  (the faithful single-envelope form is a pitch-bend ramp, stage-2
  territory).

  **Verification.** A/B over the 82-archive corpus: 257,097 files per
  side, none added or removed; every non-`.mid` file byte-identical; 6,566
  `.mid` changed across exactly the census's 33 tie archives, the only
  stderr change on each being the tie notice swap. An independent SMF
  parse of **every** changed pair: 0 violations, 0 unresolved. The note
  accounting reconciles exactly — 51,465 old notes = 15,288 surviving
  (14,161 duration-unchanged, 336 extended across gates/rests, 791
  shortened where an old gate overran the region's end) + 36,177 removed,
  which decompose fully into 152 same-pitch merges (containment verified),
  2,481 notes subsumed inside a sustained segment, 33,532 zero-length
  skips, and 12 same-tick tie-off collapses; zero notes added, zero
  note-on ticks moved, zero velocity changes, zero non-note events
  touched, and all 8,301 end-of-track shrinks explained by old gates
  overrunning the (unchanged) track end. 14 files differ only in
  equal-tick event order (a tie segment's note-on, emitted at finalize
  time, now sorts after a same-tick CC it used to precede — no tick or
  value changes).

  **The verification's headline side-finding: 3,366 of the changed files
  now emit zero notes.** Their tie regions sit on tracks that never advance
  time — 300+ tied notes at one tick, no rests — so every segment is
  zero-length. Under tie's (correct) model that is what the commanded
  time base says; the real defect is the time base itself: those are
  exactly the tracks that play notes before any `0xC7`, where caesar's
  note-wait default (OFF) contradicts the engine's (ON). The tie work thus
  *exposed* the pre-existing default bug — see the note-wait entry above
  for the evidence chain and fix. With the default corrected, these
  regions become the rising swept notes the console actually plays
  (`SE_Map_WarpstarUp*` and kin).

- **Mod types above 2 no longer abort the sequence** (`Cseq.cpp`)
  (*2026-07-12*). Closes the "parse hard-errors on mod types above 2" known
  bug. NW4R stores the LFO target unvalidated and its routing if-chain
  applies no LFO to an out-of-range value, so the console plays such a file
  (LFO silent) where caesar's `Common::Error` refused it outright — a
  converter stricter than the hardware it models. The `0xCC` check is now a
  default-visible notice and the sequence converts, with the emit phase
  suppressing the pitch-vibrato CCs for the out-of-range target (the same
  wire behaviour as tremolo/auto-pan, and exactly the audible result of "no
  LFO"); a live CC1 is still zeroed on the retarget, with an out-of-range
  wording. The extended mod2–4 type checks are dropped entirely — that
  family is wholly unimplemented and already notices per execution. Zero
  corpus occurrences: the A/B is byte-identical with byte-identical stderr
  (exit 0).

- **`Rnd` values converted as the range midpoint instead of the first bound —
  the silent bias on 500k+ random-valued events** (`Cseq.cpp`)
  (*2026-07-12*). Closes the v0.5.1 Rnd-midpoint item. The `Rnd` prefix
  (`0xA0`) encodes two s16 bounds the engine rolls between per execution; a
  deterministic converter must pick one stand-in, and `ReadArgs` returned
  the raw pair with every consumer taking `Args[0]` — the *first bound*
  (the triage called it the minimum; the verification below found the pair
  is stored in file order and both orders occur, which the symmetric
  midpoint makes irrelevant). Census scale (2026-07-11 triage): 196k
  volumes, 177k pitch bends, 94k rest durations (timing!), 71k transposes
  silently biased toward one end of their ranges. The fix collapses the
  pair to `(a + b) / 2` (C++ truncation toward zero) at the single read
  site, so every consumer — including note durations and rests, which move
  absolute time — inherits the midpoint; the emit-side drop decisions keyed
  on `Suffix1` (lpf, init pan, mod type, loop count) are unaffected and
  keep dropping their unevaluated stand-ins.

  **Verification.** A/B over the 82-archive corpus: 257,097 files per side,
  none added or removed, every non-`.mid` file byte-identical; 5,135 `.mid`
  changed across 60 archives (stderr diffs are exactly the notice wording
  swap on 61 — the one extra, `safe.bcsar`, carries Rnd commands whose
  stand-ins land unchanged or on drop paths). An independent SMF parse of
  **every** changed pair (fresh stdlib parser, OLD side re-extracted with
  the cached baseline exe): **0 violations, 0 unresolved**. Note
  key/velocity changes: 0; note insertions/deletions: 0. The 18,413
  value-changed events sit entirely in the predicted set — 9,608 pitch
  bends, 2,983 CC7 volume, 1,907 CC11 expression, 1,884 CC6 RPN data
  (transpose/bend-range), 1,530 CC10 pan, 317 program changes, 136
  CC72/73/75 envelope, 29 CC1/76/78 mod, 12 GM master-volume SysEx, 5
  tempi, 2 CC5 — plus 16,410 tick-shifted events and 2,769 note-duration
  changes from `Rnd` rests/durations (file split: 3,607 value-only, 274
  timing-only, 1,254 mixed). The drop-path controls (CC74, init-pan
  combines, mod-type, loop counts) correctly appear in no diff, and zero
  events crossed the MIDI-validity boundary (no insertions/deletions
  anywhere). The 321 value *decreases* were all inverted-transform-verified
  as unsorted-pair cases (first bound > second), not anomalies.

- **The two wrong-arg-count desync hazards closed; guessed non-opcodes now
  fail fast** (`Cseq.cpp`) (*2026-07-12*). Closes the v0.5.1 desync item and
  the "unknown-opcode bytes are swallowed" known bug in one parse-safety pass.
  Every hazard here has **zero corpus occurrences** — these are latent
  misframe bombs, not observed breakage — which is why the whole change is
  verifiably byte-identical.

  **(a) The `_t` trailing duration.** The Time suffix (`0xA3`/`0xA4`/`0xA5`)
  appends an s16 ramp duration (or its Rnd/Var form) after the command's own
  arguments, for *any* command the prefix byte can precede — but the parser
  consumed it only inside the `0xB0–0xDF` branch. A `_t` on a note, tempo,
  sweep, or extended command left those bytes unread, and every later command
  in the track misframed. The consumption is hoisted to run after the whole
  command dispatch (error paths still return first), so it now applies to
  every command form; stream position is unchanged for the ~473k corpus `_t`
  commands, which all sit in the safe range.

  **(b) The bare 1-byte reads.** `0xB2`/`0xBF`/`0xC7`/`0xC8`/`0xC9`/`0xCE`/
  `0xDF` — plus `0xCC` in its own branch, `0xD6` (which always read
  `ArgType::Var`), and the extended mod-types `0xA4`/`0xAA`/`0xB0` — read
  their argument with a raw 1-byte read that ignored `cmd.Arg1`, so a
  `Rnd`-prefixed command in that set consumed 1 byte where the stream carries
  a 4-byte range: the same misframe. All of them now route through the
  prefix-aware `ReadArgs`, with defaults preserved (`Uint8`, `Var` for
  `0xD6`), so literal arguments read the identical byte. The mod-type `> 2`
  validation applies only to literal arguments now — an unevaluated Rnd/Var
  stand-in is not a target byte, and the emit phase already notices it.

  **(c) Fail fast on bytes that are not commands.** `0x90`/`0x96` (the
  original author's 2-byte `Analyse` probes) and `0xB7–0xBC` (a 1-byte
  catch-all) are not CTR opcodes — the plain command map jumps `0xB6 → 0xBD`,
  re-verified against `CtrCafe.cs` for this change. If one ever appears, the
  parser has already desynced upstream, and consuming a guessed length only
  perpetuates the misframe with plausible-looking garbage; they now hit
  `Common::Error` like any other unknown byte.

  **(d) The ramps themselves surface.** A `_t` ramp commands a glide from the
  parameter's current value to the target over the duration; caesar emits the
  target at the command tick (375,316 volume fades, 76,362 pan sweeps, 10,725
  pitch-bend ramps corpus-wide — the single largest fidelity gap, previously
  completely silent). Each execution now emits a "ramped (_t) change flattened
  to an instant jump" notice; real interpolation stays stage-2/5 flattening
  work.

  **Verification.** A/B over the 82-archive corpus: 257,097 files per side,
  none added or removed, every one byte-identical; stderr gained only the new
  ramp-flatten notices. The hazard fixes themselves are exercised by no corpus
  file (as expected), so their proof is the unchanged stream position for
  every literal argument plus inspection.

- **Warning-hygiene pass over the drop sites — the converter no longer drops
  anything silently** (`Cseq.cpp`) (*2026-07-12*). Closes the v0.5.1
  warning-hygiene item, implementing the 2026-07-11 triage's census-ranked
  demote/surface calls.

  **The dead extended-command chain.** The walk's entire `Extended` branch —
  42 "not implemented" warnings covering `setvar`/`cmp`/`mod2–4`/`userproc` —
  was dead code: parse recorded `Cmd = 0xF0` and never the extended opcode
  behind it, so no branch could match and 353k `setvar` + 210k `cmp_eq` +
  64k `addvar` (and the rest) vanished with no trace. Parse now records the
  extended opcode (safe because every consumer — `ReachableNotes`,
  `collectEntryTracks`, both emit chains — branches on `Extended` first),
  and the 42-branch chain is replaced by one name table in CtrCafe byte
  order — which also fixes the mod4 labels (`0xAC`–`0xB1`), scrambled
  (rotated by one, `range` first instead of last) against the authoritative
  map. The corrected order, the `0xDE` = FxSendC identity, and the
  0x90/0x96/0xB7–0xBC "not real plain opcodes" claim were each re-verified
  directly against `Gota7/GotaSequenceLib CtrCafe.cs` for this change.

  **Demotions (census verdicts).** `span` (55,291 occurrences — the #1
  warning corpus-wide), `priority` (3,161) and `front bypass` (7,129) are
  demoted to benign "no MIDI equivalent" notices: span is the front/rear
  axis of the DSP's quad voice-gain matrix — console-confirmed audible under
  the Surround output mode, but MIDI has no surround axis in any mode —
  priority is voice-steal scheduling state, and front bypass is
  Surround-path routing.

  **Default-visible categories for every remaining drop.** Every bare
  (`-w`-only) warning at a drop site gained a notice category: sustain
  level, tie mode, bank select, biquad type/value, envelope hold, mute,
  velocity range, mod phase/curve/period, print var, main send, envelope
  reset, conditional-jump skips, out-of-range jump targets.

  **The silent manglings now surface per execution.** `Rnd`-valued
  arguments (converted as the range minimum), `Var`-valued arguments
  (converted as the variable *index* — garbage), and `[If]`-prefixed
  non-jump commands (executed unconditionally — including the 33k
  conditional `Return`s that can truncate tracks) each get a notice at
  every execution, so the biggest known fidelity gaps are visible in every
  affected extraction instead of only in the triage document.

  **The catch-alls.** `0xDE` FxSendC (a real CTR command — third aux send,
  no GM equivalent) gets an explicit notice, and both the plain and extended
  chains end in a final `else` that names any parsed-but-unwired opcode, so
  a future gap can never be silent again.

  **Verification.** A/B over the 82-archive corpus: 257,097 files per side,
  none added or removed, every one byte-identical
  (`.mid`/`.sf2`/`.wav`/`.log`/raw dumps); stderr notice summaries changed
  on 66 archives — the intended (and only) effect.

- **Vibrato CCs gated on the `0xCC` LFO target — tremolo and auto-pan no
  longer render as pitch wobble** (`Cseq.cpp`) (*2026-07-12*). Closes the
  v0.5.1 "gate the vibrato CCs on mod type" item. The track LFO is one
  retargetable oscillator: `0xCC` routes it to pitch (0, the engine default),
  volume (1, tremolo) or pan (2, auto-pan). caesar emitted the pitch-vibrato
  CCs (CC1 mod depth, CC76 rate, CC77 range, CC78 delay) unconditionally, so
  a tremolo or auto-pan span played as pitch vibrato — CC1 drives an audible
  ±up-to-50-cent wobble through the SF2 2.01 §8.4 default mod-wheel modulator,
  which FluidSynth implements — i.e. qualitatively the wrong effect, not a
  miscalibrated right one.

  **Ground truth (NW4R decomp, ogws — the established NW4C lineage).**
  `LfoTarget { PITCH, VOLUME, PAN }` = 0/1/2; `MML_SET_LFOTARGET` stores the
  raw byte into a `lfoTarget` field *separate from* the `LfoParam` block
  (depth/speed/range/delay), so parameters persist untouched across a
  retarget — which is what makes restoring them on a return to pitch faithful
  rather than invented. Track defaults are target=pitch, depth=0 (no LFO
  until a `0xCA`), range=1, speed=6.25 Hz, delay=0; param changes propagate
  to sounding voices every frame, and phase/delay restart per note-on. The
  routing applies depth × range in *cents* to pitch, dB-domain amplitude to
  volume, and an additive pan sweep — so types 1/2 are genuinely different
  effects with no static-CC MIDI equivalent (CC92 "tremolo depth" is inert in
  FluidSynth-class players, same as CC76–78; a real auto-pan needs a
  synthesized CC10 stream, which is stage-2 player territory).

  **The census (an instrumented build over all 82 archives).** 8,006 literal
  `0xCC` executions in 64 archives — an exact match to the triage figure,
  confirming that number counted mod-type *commands*, not affected CCs. The
  split: 4,986 set pitch (overwhelmingly redundant init-time re-assertions of
  the default), 1,828 tremolo, 1,192 auto-pan — 38% select a non-pitch
  target. Zero are `Rnd`/`Var`-prefixed; 98% fire before the track's first
  note (501 after, only 156 of them value-changing), so the target is in
  practice a static per-track patch attribute. The content being mis-rendered
  is *strong*: mean commanded depth inside tremolo/auto-pan spans is 41/127,
  versus 24/127 on pitch spans. Two numbers drove the design: **70% of
  switches away from pitch (1,961 of 2,804) happen with a nonzero CC1 already
  on the wire** — suppression alone leaves that stale CC1 wobbling forever,
  so the CC1=0 write is load-bearing, not a safety net — and exactly **one**
  track in the whole corpus ever returns to pitch, so the restore logic is
  nearly theoretical but cheap.

  **The fix.** A per-track `trackModType` (default 0 = the engine default)
  tracked in walk order exactly like the existing `trackPan` state, reset at
  every track boundary; wire/shadow value pairs per CC. While the target is
  volume/pan: the four commands update their shadows but emit nothing, each
  surfacing a default-visible "pitch-vibrato CCs suppressed (track LFO
  targets volume/pan)" notice. Leaving pitch with a live nonzero CC1 writes
  CC1=0 (plus a "tremolo/auto-pan LFO dropped (no MIDI equivalent)" notice);
  returning to pitch re-emits any shadow that differs from the wire. An
  unevaluated `Rnd`/`Var` mod type never latches (its parse also shares the
  fixed-1-byte desync hazard now folded into the ROADMAP's wrong-arg-count
  item). Only literal args update shadows, so stand-ins are never persisted.

  **Verification.** A/B over the 82-archive corpus, 257,097 files per side,
  none added or removed; every `.sf2`, `.wav`, `.log` and raw dump
  byte-identical. 2,146 `.mid` differ across 58 archives (census predicted
  2,141 files, 58 archives). An independent SMF parse of **every** differing
  pair classifies every event-level change with zero unexpected diffs:
  removed CCs — 1,242 CC1, 1,509 CC76, 822 CC77, 685 CC78 — plus 1,971
  inserted CC1=0, and no note, timing, or other-event change anywhere. Each
  removal count reconciles with the census's 4,260 suppressions: the corpus's
  single return-to-pitch case (`safe.bcsar` `BANK_4/SEQ_1.mid`, an init-time
  `pitch → auto-pan → pitch` sequence entirely at tick 0) restores its CC1
  and CC76 byte-identically at the same tick, cancelling one CA and one CB
  removal — the engine-faithful restore converging back to the old bytes on
  its own is exactly the behaviour the persistence model predicts. The
  CC1-zero count exceeds the census's 1,961 because the census heuristic
  counted only literal prior depths, while the implementation zeroes based on
  what is actually on the wire (including emitted `Rnd`/`Var` stand-ins) —
  the wire-accurate superset.

- **`0xB2` mono/poly demoted from CC126/CC127 to an honest notice — the
  Channel-Mode note-killer** (`Cseq.cpp`) (*2026-07-12*). Closes the v0.5.1
  "stop `0xB2` from silencing the channel" item. The engine's command is a
  per-track *voice-allocation* flag — mono means a new note steals the track's
  previous voice, and toggling it does nothing to already-sounding voices. The
  CCs caesar emitted are not that: CC126/CC127 are Channel **Mode** messages,
  and the MIDI 1.0 spec mandates an implicit All Notes Off on every one of
  CC124–127, so each mid-track toggle chops the channel's ringing notes.

  **The census (the roadmap's decision criterion).** An instrumented build
  logged every `0xB2` execution across the 82-archive corpus: **249
  executions — 56 mid-track, 35 of them after the track had already sounded
  notes**, so the "demote rather than emit a note-killer" branch is the one
  the roadmap's own rule selects. The argument is a 0/127 two-state like the
  damper's (values observed: 127 "mono on" ×160, 0 "poly off" ×89; never
  Rnd/Var-prefixed). The users are concentrated: Mii Plaza's `mgCar.bcsar`
  racing minigame (189 executions), `cplay.bcsar` (20 per dump),
  `MeetSound.bcsar` (4 per dump), Kirby Team Clash and the Pokémon Sun family
  (1 each).

  **The player-side finding that killed the "fix the value" alternative.** The
  fallback plan — keep the emission for track-header inits, correcting the
  data byte (the old code sent CC126 value 0, the "as many channels as
  available" legacy form, where a single mono channel should send 1) — fails
  against how real players implement these messages. FluidSynth (the
  project's reference player class) honours CC126/127 **only on a basic
  channel** (default: channel 0), where they do not act on that channel alone
  — they reconfigure the poly/mono layout of the whole channel *group*, and
  channels left outside any group are **disabled outright**. 49 of the 249
  corpus executions sit on track 0 = channel 0, 25 of them the mono form: on
  FluidSynth 2.x each of those could silence every other channel in the file,
  even when "safely" emitted at tick 0. Players that don't implement basic
  channels ignore CC126/127 entirely. So the choice was between a message
  that is ignored, kills notes, or mutes the rest of the file — and a notice.

  **An aside for the record.** The Wii-era NW4R MML has no mono/poly command
  at all — the ogws decomp's `MmlParser` dispatch and command enum skip
  straight past `0xB2` — so it is a CTR/Cafe addition, consistent with
  `CtrCafe.cs` (not the NW4R decomps) being the byte-map authority for this
  command. Its engine-side semantics stay on the stage-2 player's plate,
  where the flag is read from the sequence itself; nothing is lost for the
  suite by dropping the CC.

  **Verification.** A/B over the 82-archive corpus, 257,097 files per side,
  none added or removed. Every `.sf2`, `.wav`, `.log` and raw dump
  **byte-identical**; 53 `.mid` differ, spread over the same 11 archives the
  census flagged. An independent SMF parse of every differing pair confirms
  the only change is the removal of CC126/CC127 events — 249 removed (160
  CC126, 89 CC127), a one-to-one match with the census's 249 executions — no
  note, timing, or other-event change anywhere, and no SMF track appears or
  disappears. The drop is surfaced by a new default-visible "mono/poly
  dropped (no MIDI equivalent)" notice.

- **Init pan (`0xDC`) and LPF cutoff (`0xD8`) implemented — and *both* of the
  triage's prescriptions were wrong** (`Cseq.cpp`) (*2026-07-12*). Closes the
  v0.5.1 "two dropped commands with clean MIDI targets" item. The roadmap called
  for "one line each, mirroring the existing pan / FX-send handlers": `0xDC` →
  CC10 raw ("exact mapping"), `0xD8` → CC74 raw ("near-identity 0–127"). Neither
  survived contact with the engine. As with the `0xDF` damper phantom, the
  argument semantics had been *assumed*, not read.

  **The `0xDC` clobber.** The triage's own table said "engine sums init_pan+pan"
  and, in the same sentence, called a raw CC10 write "exact" — an internal
  contradiction nobody had cashed out. MIDI has exactly one CC10 register per
  channel and caesar already writes `0xC0` pan to it, so a second independent
  raw CC10 stream is *last-writer-wins*: whichever command comes second wins and
  the other is silently lost. The engine instead treats the two as **additive
  offsets from centre** — NW4R's MML parser reads them with the *identical*
  conversion (`pan = arg - 64`, `initPan = arg - 64`) and sums both into the
  voice's pan, along with a third term, the bank note's own pan. So `pan=32`
  with `init_pan=32` is hard left on hardware (−32/63 + −32/63 → clamped −1.0),
  where a raw emit gives half-left.

  **Why the pan sum is exact, not an approximation.** caesar already exports the
  note term as the SF2 `kPan` generator (`Cbnk.cpp`: `(pan - 64) * (500/63)` —
  literally the engine's `(instInfo.pan - 64) / 63` rescaled), and a SoundFont
  player *sums* `kPan` with CC10 at the generator summing node. That is the
  engine's own additive structure, so CC10 must carry exactly the other two
  terms and must not re-fold in the note pan (which would double-count it).
  `Cbnk` needed no change. The new `combinePan` emits
  `clamp(pan + initPan - 64, 0, 127)`; because `initPan` defaults to 64, this
  collapses to `pan` on every track that never sends `0xDC`, which is what makes
  the change byte-identical everywhere else and gives the A/B a falsifiable
  prediction.

  **The `0xD8` invented brightening.** "Neutral 64" was right (`InitParam` starts
  `lpfFreq` at 64), but "near-identity 0–127" was not: the value scales the
  voice's cutoff by `value / 64`, and `Voice::SetLpfFreq` **clamps that scale to
  [0,1]**. Every byte ≥ 64 is therefore bit-identical to 64 — the command can
  only *darken*, never brighten. CC74 above 64, by contrast, tells a synth to
  brighten past the sample's own tone, so a raw pass-through would have
  manufactured treble the console never produced, on the 261 corpus commands
  that sit above 64. caesar clamps to the engine's own ceiling instead. The
  residual approximation is the curve, not the direction: hardware steps 187.5
  cents per unit (an exponential 31.25 Hz – 32 kHz sweep) against GM2's ~150, so
  a cut reads about 20% shallow — a relative control can carry the direction,
  the neutral point and both end stops, and it does.

  **The CSEQ command dispatcher, found at last.** The evidence chain ran on the
  actual 3DS binary, not only the Wii decomps: `MmlParser::CommandProc` lives at
  `0x2E32D4` in MiiPlaza's `code.bin` (load base `0x00100000`), pre-computing
  `arg - 0x40` at `0x2E3304`. The `0xDC` case (`0x2E35F0`) is a bare
  `strb r1, [r4, #0x6b]` → SeqTrack+0x87; the `0xC0` case (`0x2E35D0`) writes a
  *different* field (+0x72); `Channel::Update` (`0x149FC0`) adds them with
  `vadd.f32 s16, s2, s3`. The `0xD8` case (`0x2E3768`) multiplies by
  `0x3C800000` = 1/64. This is the sequence runtime that the disasm handoff's
  Session 3 listed as the next dig and never reached — worth carrying into
  `NW4C-disasm-handoff.md` and into suite stage 2.

  Two incidental findings: `0xDC`'s CTR handler is a plain `strb` that ignores
  any `_t` ramp length, so a time-suffixed init_pan is an instant jump **on
  hardware too** — caesar's instant emit is exact there, not a flattening. And
  an unevaluated `Rnd`/`Var`-prefixed `0xDC` now drops with a notice rather than
  emitting: unlike other commands, baking in a range-minimum or variable index
  would poison the *combined* pan for every later note on the track, not just
  its own event.

  **Verification.** A/B over the 82-archive corpus, 216,485 files per side, none
  added or removed. Every `.sf2` (6,059), `.wav` (64,580), `.log` and raw dump
  **byte-identical**; 2,385 `.mid` differ and 31,266 do not. An independent SMF
  parse of all 2,385 confirms **every difference is a CC10 or CC74 event** — no
  note, timing, or other-event change anywhere (3,448 CC74 added, 4,664 CC10
  added, 99 CC10 values changed by the pan combination). The differing-file count
  reconciles exactly with a control-flow-scoped corpus census: 787 init_pan files
  + 1,917 lpf files − 319 overlap = 2,385.

  **The census also refuted the "common case" claim** the roadmap leaned on.
  "Set-once-before-notes" is not the common case: init_pan fires **mid-track,
  after notes have already sounded, in 6,209 of 8,438 uses (74%)**. It is used as
  a live pan move, and its values cluster on real stereo positions (64 centre,
  then 32/48/80/96) rather than sitting at centre. The one place the export stays
  approximate is a consequence of MIDI, not of this fix: hardware *latches*
  init_pan at note-on and never moves a sounding note, whereas CC10 moves the
  whole channel. MIDI has no per-note pan, so the tick is the honest place to put
  it.

- **Damper pedal (`0xDF`): the reported bug did not exist — the *premise* was
  the bug** (`Cseq.cpp`, the `0xDF` handler) (*investigated and hardened
  2026-07-12*). Closes the v0.5.1 damper work item, but not the way that item
  described. **The claim under test** (from the 2026-07-11 triage, since
  retracted): the argument is a Bool (0/1) written raw to CC64, and since CC64
  is a threshold control (< 64 = pedal up), "damper on" emitted as `1` reads as
  pedal *up* — the pedal never engages and ringing notes get cut. The
  prescribed fix was a one-liner mirroring the sibling bool `0xCE`:
  `Args[0] ? 127 : 0`. **The premise was refuted on two independent axes before
  the line was touched.** *Engine side*: the "Bool" typing traces to
  GotaSequenceLib's `SequenceCommand.cs` argument table — but its player never
  executes Damper (it sits in the `//Not implemented.` fallthrough), so the
  typing is an untested modelling guess. The Wii RSEQ command map is
  byte-identical to CtrCafe's over `0xC0–0xE3`, making the NW4R decomps
  directly authoritative, and two *matching* decomps (doldecomp/ogws and
  zeldaret/ss, both of which recompile to Nintendo's shipped bytes) read the
  command as `rTrackParam.damperFlag = static_cast<u8>(arg1) >= 64` — a full
  `u8` argument thresholded at 64, **exactly the MIDI CC64 rule**, not a bool.
  (`snd_SeqTrack.cpp` confirms the semantics are a true CC64 hold: a channel
  whose note length has expired is not released while `damperFlag` is set.)
  *Corpus side*: the baseline extraction wrote `Args[0]` straight to CC64, so
  every CC64 value in a baseline `.mid` **is** the raw argument. Across all
  41,235 corpus `.mid`, 20 files carry damper at all, for **1,548 events whose
  value is only ever 0 (786×) or 127 (762×)** — never 1, and **zero occurrences
  in the disputed 1–63 range**. Nintendo's tooling emits MIDI-style pedal
  values. So the raw pass-through was *already correct* (the engine's ≥ 64 rule
  and a GM synth's ≥ 64 rule are the same rule), the pedal did engage, and the
  prescribed `? 127 : 0` would have **inverted** args 1–63 — emitting pedal-down
  where hardware leaves it up. **What shipped instead** is the engine's own
  threshold, `(Args[0] >= 64) ? 127 : 0`, which is exact across the argument's
  entire `Uint8` 0–255 domain and closes a real (if unobserved) latent hole: an
  argument above 127 is pedal-**down** on hardware, but the libsmfc writer
  silently drops any control value outside 7-bit range, so that pedal event
  vanished. The normalized value is 7-bit by construction, so the `emitCtrl`
  drop-guard is no longer needed. **Verification, in two parts.** (1) The
  full-corpus byte-identical A/B (82 archives, 257,097 compared files per tree):
  **zero differing files** — no `.mid`, no `.sf2`/`.wav`/raw dump, none added or
  removed, and all 82 console logs identical down to the notice counts. That is
  the expected result, and it doubles as proof that no corpus damper argument
  lies outside {0, 127}. (2) Because the corpus therefore never *exercises* the
  new branch, the untested bands were driven directly: the three damper-on
  arguments inside `Torte.bcsar`'s `SE_BossMb_Tornade` sequence were patched
  in-place (the blob was located by matching caesar's own raw `.bcseq` dump back
  into the archive, so the offsets are exact) and both binaries re-run. With the
  real value 127, old and new agree exactly (`CC64 = {0:3, 127:3}`). Patched to
  **30** (hardware: pedal *up*), old emits `CC64 = 30` and new emits `CC64 = 0` —
  same pedal-up result, and the *prescribed* `? 127 : 0` would have emitted 127,
  **pedal down, inverted**. Patched to **200** (hardware: pedal *down*), the old
  build **dropped the events entirely** ("2 MIDI control/parameter events dropped
  (value out of range)") and the pedal silently vanished, while the new build
  emits `CC64 = 127`. Note-on counts were identical (23,728) across all six runs,
  confirming the patch landed on real damper arguments and desynced nothing. The
  companion audit of the same bug *class* — a sequence argument whose domain
  does not match its MIDI controller's domain — found **no siblings**: of the
  MIDI switch controllers (CC64–69) caesar only ever emits CC64 and CC65, and
  CC65 (`0xCE` portamento) is a genuine bool, correctly normalized. It did
  surface an adjacent defect of a *different* class (`0xB2` mono/poly emits
  Channel Mode messages that carry a mandated All Notes Off), now filed in
  ROADMAP.md.
- **Finite loop repeat counts discarded — `0xD4`/`0xFC` loops always emitted as
  infinite** (`Cseq.cpp`, the `0xD4`/`0xFC` handlers) (*fixed 2026-07-11*).
  Implements the finite-loop-count v0.5.1 work item. `0xD4` (loop start)
  hardcoded EMIDI **CC116 = 0** and `0xFC` (loop end) emitted **CC117 = 0**. In
  the EMIDI convention CC116 = 0 means *loop forever*, so an EMIDI-aware player
  replays a finite "play N×" section endlessly; CC117's value should be the
  spec's fixed 127, not 0. **Semantics were pinned from primary sources on both
  sides before touching the line.** CTR side — GotaSequenceLib
  `Playback/Player.cs` (whose `CtrCafe.cs` is the authoritative CTR byte map)
  and Kermalis VGMusicStudio use byte-identical logic: `LoopStart` stores the
  U8 count on the call stack; `LoopEnd` does
  `if (count != 0) { count--; if (count == 0) { pop; break; } } <jump back>`,
  so the count is **total-plays** (1 → play once, 2 → twice) and **0 is the
  infinite sentinel** (it is never decremented) — no off-by-one. EMIDI side —
  the Apogee Expanded MIDI v1.1 spec defines CC116 as "0 = infinite, 1 = loop
  once, 2 = loop twice, x = loop x times" (total-plays) and CC117 as a
  value-less marker fixed at 127; libADLMIDI / BW_Midi_Sequencer, the reference
  EMIDI engine, honours the count with `infinity = (value == 0)` and decrements
  to N plays. The two conventions line up 1:1, so `0xD4`'s count now passes
  straight through to CC116 (0 → 0 = infinite → infinite) and `0xFC` emits
  CC117 = 127. **Honest scope limit:** only EMIDI/XMI-aware players (the
  libADLMIDI family, ZDoom) *honour* the finite count — precisely the
  "EMIDI-aware player" the bug describes; marker-only players such as
  foobar2000's foo_midi read the loop points but ignore the value, so they
  looped regardless before and are unchanged now. (The future stage-2 player
  reads the count natively, not through MIDI.) The count is a U8 (0–255) while
  a MIDI CC is 7-bit and the libsmfc writer silently drops an event whose value
  exceeds 127 — which would lose the loop-start marker outright — so counts
  ≥ 128 clamp to 127 (the maximum finite "many times", closer to intent than
  flipping back to 0 = infinite) with a new default-visible "loop repeat counts
  clamped to 127" approximation notice, mirroring the plain-controller clamp; a
  `Rnd`/`Var`-prefixed count is not yet evaluable, so it keeps the old 0
  (= forever) stand-in. The EMIDI/CTR semantics were cross-checked by a research
  fan-out (Apogee spec + libADLMIDI/foo_midi source) and two independent
  adversarial verifiers (both reading the RE'd player sources), returning
  "supported" on the pass-through and "0 = infinite" claims. Verified with the
  full-corpus byte-identical A/B (82 archives, 257,261 files per tree, all runs
  exit 0): **exactly 3,415 `.mid` files differ and nothing else** — zero
  `.sf2`/`.wav`/`.log`/raw-dump changes, zero files added or removed. An
  independent SMF byte parser proved every difference sits at a CC116 or CC117
  value slot (old `0x00` → new count ≤ 127 for CC116 / exactly `0x7F` for
  CC117): **2,812 CC116 count-byte changes and 6,863 CC117 → 127 changes, with
  zero file-size changes and zero off-target bytes**. Emitted CC116 counts are
  realistically small (modes at 2, 5 and 10). The ≥ 128 clamp fired 23 times
  across five archives (Animal Crossing's `GardenSound` plus four Kirby titles —
  Team Clash, Fighters Deluxe, Planet Robobot, Triple Deluxe), surfaced by the
  new notice; a separate rebuild-and-re-run confirmed that adding the notice
  leaves all 41,235 corpus `.mid` byte-identical (the notice is stderr-only).
  Fully unrolling repeats into the timeline is deferred to the stage-2/5
  flattening machinery.
- **The two mis-wired vibrato/pitch controls: `0xE3` sweep pitch and `0xE0`
  mod delay** (`Cseq.cpp`, the `0xE0`/`0xE3` handlers) (*fixed 2026-07-11*).
  Implements the second v0.5.1 work item; both commands were emitted as CC78
  "vibrato delay". `0xE3` is SweepPitch — a signed-16 intra-note pitch ramp in
  1/64-semitone units that glides from the offset to the note's nominal pitch
  (confirmed against GotaSequenceLib's sweep implementation), independent of
  and *additive with* the portamento commands — so CC78 was doubly wrong:
  mis-targeted, and sweeps of two semitones or more (|value| ≥ 128) also fell
  out of MIDI range, forming the bulk of the census's 1,020 out-of-range
  drops. No static CC expresses a per-note pitch ramp (the faithful form is a
  pitch-bend ramp — stage-2 flattening territory; a one-shot bend at note-on
  was considered and rejected: channel-global, needs resets, collides with
  real `0xC4` bends), so it now drops with a default-visible "sweep pitch
  dropped (no MIDI equivalent)" notice. `0xE0` is ModDelay — the per-note
  delay before the track LFO engages. The research pass *corrected the
  triage's unit claim*: the argument is in **5 ms units**, not milliseconds
  (NW4R decomp `snd_MmlParser.cpp`: `lfoParam.delay = arg * 5`, accumulated
  against real milliseconds in `snd_Lfo.cpp`; NW4C is its documented port, so
  the exact ×5 is Wii-confirmed, 3DS-presumed — the mapping's shape survives
  either constant). An instrumented corpus census (4,780 plain events over 40
  archives) found median arg = 1 (5 ms), p90 = 25 (125 ms), p99 = 100
  (500 ms), max = 230 (1,150 ms). The old `(x/2)+64` treated the time value
  as a signed ±64 parameter — meaningless — and pushed delays ≥ 640 ms out of
  MIDI range entirely. New mapping: `CC78 = 64 + min(ms·63/1000, 63)` with
  `ms = max(arg, 0)·5`. CC78 is a GM2/XG *relative* control (64 = patch
  default), and caesar's SF2s program no LFO delay, so 64 is the honest 0 ms
  baseline; the delay scales into the upper half, saturating at 1 s (above
  the corpus p99); delays ≤ 15 ms — including the corpus median — collapse to
  the neutral 64, far below onset-perception thresholds. Rnd/Var-prefixed
  `0xE0` keeps the old path bit-identically (3 corpus events, values 0–1) so
  unevaluated stand-ins still drop when out of range rather than being scaled
  into plausible-looking delays. A 13-agent adversarial review (3 lenses,
  every finding independently verified) returned zero confirmed findings.
  Verified with the full-corpus A/B: 257,097 files per tree, all 164 runs
  exit 0; exactly 1,772 `.mid` files differ and nothing else; an independent
  SMF event parser proved every difference is CC78-only — 86 events removed
  (the bogus `0xE3` emissions), 2,233 rescaled, 5 added (the ≥ 640 ms delays
  the old transform dropped) — matching the census prediction
  event-for-event, with all note streams untouched. The notice ledger
  reconciles exactly: "out of range" drops fell 1,020 → 230 (the remainder is
  unevaluated `Rnd`/`Var` garbage, correct until the convert-time VM), and
  all 871 sweep-pitch commands now surface under the honest new category.
  Side finding filed under Known bugs: `0xC9` portamento may under-serve the
  engine's "also turns portamento on" semantics, pending CC84-interpretation
  checks.
- **Out-of-range controller values dropped instead of clamped, and a zero-BPM
  tempo UB** (`Cseq.cpp`, the plain-controller emit sites and the `0xE1`
  handler) (*fixed 2026-07-11*). Implements the first v0.5.1 triage work item.
  A plain (un-prefixed) `Uint8` argument to pan (`0xC0`), volume (`0xC1`),
  master volume (`0xC2`), or expression (`0xD5`) is genuine 0–255 sequence
  data, but the libsmfc writer rejects anything above 127, so such values
  vanished with a drop notice. They now clamp to 127 and emit, surfaced by a
  default-visible "clamped" approximation notice; `Rnd`/`Var`-prefixed
  arguments (whose value is an unevaluated stand-in — the range minimum or the
  variable index) keep the honest drop-with-notice path until the convert-time
  VM lands. `Suffix1 == None` is the discriminator, verified sound: only the
  `0xA0`/`0xA1` prefixes set it, the Time and `[If]` prefixes live in other
  fields, and for Time-suffixed ramps `Args[0]` is still the value (the
  duration is appended after). The `0xE1` tempo handler gained a `bpm > 0`
  guard: the argument decodes as signed 16-bit, and `bpm == 0` made the
  vendored `libsmfcx.c` compute `60000000 / 0.0` = infinity, whose `int` cast
  is UB (benign in practice — on MSVC/x86-64 it lands on `INT_MIN` and fails
  the writer's later range check — but UB nonetheless); the guard closes it
  caller-side, keeping the vendored copy pristine, and routes the drop through
  the same notice. A 15-agent adversarial review (4 lenses, every finding
  independently verified) confirmed the design — clamp-direction is
  hardware-correct (masking `& 0x7F` would flip loud values quiet, and a
  0–255→0–127 rescale would fabricate a scale these 7-bit commands don't
  have), the four sites are exactly the sanctioned ones, and the guard is
  output-preserving for every representable input — and produced one applied
  cosmetic fix (the notice says "control/parameter" to match the `emitCtrl`
  house style, since master volume is a SysEx, not a control change).
  Verified with a byte-identical old-vs-new A/B over all 82 corpus archives:
  257,097 files per tree, **zero** diffs, all 164 runs exit 0, all stderr
  notice summaries identical. No real archive carries a plain out-of-range
  value for these four commands (corroborating the census: the ~1,020
  out-of-range drops are all `0xE3`/`Rnd`/`Var`-sourced), so the change is
  pure hardening today and only alters output for hypothetical future inputs.
- **GM percussion-channel collision: melodic 10th tracks rendered as drums**
  (`Cseq.cpp`, the sequence-to-MIDI walk) (*fixed 2026-07-10*). Every emitted
  MIDI event used the CSEQ track index directly as the MIDI channel — the channel
  and SMF-track arguments of every `smfInsert*` were passed the same `track`.
  Channel 9 is the GM/GS percussion channel, so a sequence's 10th track (index 9)
  played as a drum kit or, since caesar SF2s carry no bank-128 drum preset, as
  silence. The channel is now decoupled from the SMF track number (which stays
  equal to the index, so the file's track layout is unchanged): `channelOf[]` is
  the identity map except track 9, which relocates to the lowest channel the
  entry leaves free. Only when the entry genuinely uses all 16 tracks — no free
  channel — does track 9 stay on channel 9, and then a Roland GS "Use for Rhythm
  Part: OFF" SysEx for part 10 (`F0 41 10 42 12 40 10 15 00 1B F7`) is emitted
  lazily, just before that track's first note, so GS-aware players (FluidSynth)
  treat channel 9 melodically. The tracks an entry uses are gathered by
  control-flow reachability from the entry's own start offset
  (`collectEntryTracks`), **not** a scan of the shared bank's whole command map:
  the first attempt used the bank-wide scan and the full-corpus A/B caught the
  regression it caused — a one-track sound-effect entry sharing a bank whose
  siblings collectively open all 16 tracks was told "16 tracks used," emitting a
  spurious rhythm-off SysEx that materialised nine empty SMF tracks (a 1-track
  MIDI became 10). An independent 13-agent adversarial code review reached the
  same root cause in parallel and confirmed the rest of the change (identity map,
  channel kept in 0–15 so the port stays 0, master-volume/tempo/meta/marker/
  end-timing calls left on the SMF-track argument) was sound. Verified with a
  byte-identical old-vs-new A/B over all 81 corpus archives (241,893 files):
  every `.sf2`/`.wav`/`.log`/raw dump is byte-identical, no file is added or
  removed, and of 37,864 MIDIs the 1,004 that changed are each identical to the
  old output except that channel 9's events moved to a free channel — verified
  event-by-event by an independent SMF parser (only channel 9 ever remaps,
  note-on totals preserved). 85,111 melodic note-ons were rescued off the drum
  channel and 87 all-16-track sequences took the GS-SysEx path. Ear repro:
  `GardenSound\BANK_BGM_IND_MUSEUM\SEQ_BGM_IND_MUSEUM.mid`, whose 65 channel-9
  notes now play on channel 13.
- **`OpenTrack` index out-of-bounds write** (`Cseq.cpp`, the `0x88` handler)
  (*fixed 2026-07-11*). The handler stored a sibling track's start offset as
  `trackOffsets[Args[0]]`, but `Args[0]` is a full byte while the array holds 16
  entries; an index ≥ 16 wrote past it onto the stack. Found while answering
  "does any sequence use more than 16 tracks?" during the channel-collision work:
  an instrumented pass over all 81 archives found **zero** `OpenTrack` opcodes
  with an index ≥ 16, confirming the format's 16-track cap (the `0xFE` enable
  mask is 16-bit) and that the write is safe on every real archive — but a
  malformed one could corrupt the stack. Now guarded like the other bounds
  checks from the v0.5.0 hardening pass, emitting a default-visible
  "OpenTrack index out of range" notice instead. Output-identical on the corpus
  (the guarded branch is never taken).
- **Group file-table desync** (`Cgrp.cpp`, the file-record loop) (*fixed
  2026-07-09*). Each file record is a fixed 16 bytes — `Id`, a presence marker,
  an offset, and a length — but the offset was read inside a short-circuiting
  `?:` (`ReadFixLen(pos, 4) == 0x1F00 ? … + ReadFixLen(pos, 4) : nullptr`), so on
  any marker other than `0x1F00` the offset `ReadFixLen` never ran and `pos`
  advanced only 12 bytes. The `Length` field then picked up the offset word and
  every following record was parsed 4 bytes early, so a group holding an external
  or absent file misparsed everything after it. The offset is now read
  unconditionally into a local and only *used* when the marker is `0x1F00`, so the
  cursor always advances a full 16-byte record. Verified with a synthetic-group
  A/B (old binary vs fixed) built from the vendored parser: with an absent record
  preceding a present file, the old parse loses the following file entirely (it
  resolves to `nullptr`) while the fixed parse finds and reports it; an all-present
  group is unchanged (both report every file), confirming the fix is
  behaviour-preserving on the common case and only repairs the desynced path.
  Note the synthetic A/B exercises the parser logic directly (via the vendored
  objects), not the shipped binary end-to-end; the source also *compiles* cleanly
  under GCC 13 on Linux. (The "Linux functionality remains untested" caveat this
  entry originally carried was closed on 2026-07-10 — see §1's end-to-end Linux
  A/B.)
- **32-bit reader invoked with an 8-byte width** (`Csar.cpp`, the `0x220C` and
  `0x220D` file-record branches) (*fixed 2026-07-09*). Both branches called
  `ReadFixLen(pos, 8)`, which accumulates into an `int32_t` via
  `result |= *pos++ << (i * 8)`; for the 5th–8th bytes that shifts a 32-bit value
  by 32–56 bits — undefined behavior — and silently folds the top four bytes back
  into the low word. It worked under MSVC (whose shift is masked mod 32) only
  because the field is a genuine 8-byte little-endian value whose low word is the
  size (`0xC`) and whose high word is reserved (`0`). Each branch now reads the
  field as two bounds-checked 32-bit halves — asserting the low word is `0xC` and
  the high word is `0` — so no shift ever exceeds 24 bits. Verified with UBSan:
  the old width-8 read reports `shift exponent 32 is too large for 32-bit type`,
  while the two-halves read is clean and consumes the same 8 bytes, leaving the
  cursor byte-identical for every real archive (high word always `0`).
- **Compiler narrowing warnings** (`C4267` / `C4244`, `size_t`/`int` to smaller
  types) (*fixed 2026-07-10, v0.5.0 hardening pass*). Harmless in practice but
  they flagged real implicit truncations. The hardening pass (`388e1bb`,
  `55e1b3c`) cleaned the warning set and the build now treats warnings as errors
  (`/W3 /WX` on MSVC, `-Wall -Wextra -Werror` on GCC/Clang; the vendored
  libraries are exempted so the caesar target's gate stays honest), so new
  warnings fail the build.
- **Non-deterministic SF2 output from an uninitialised sample key** (*fixed
  2026-07-08*). `CbnkCwav::Key` — written as each sample's shdr `byOriginalKey` —
  was only assigned when a note referenced the sample, but every sample with
  `Id < 0xF000` is emitted regardless, so a sample no instrument used wrote an
  *uninitialised* byte into the `.sf2`. Output was therefore non-deterministic:
  that byte varied (0x00 / 0x01 / 0x0D) between runs and with the output-path
  length. Value-initialising the record (`CbnkCwav cwav{}` in `Cbnk.cpp`) pins it
  to 0. Behaviour-preserving for every *defined* byte — the garbage happened to be
  0 in the runs sampled, so the 24,928-file A/B above stayed byte-identical — and
  it only ever affects the cosmetic root key of a sample that no zone plays. Found
  while validating the composed-path rewrite above, whose extra `std::filesystem`
  allocations perturbed the heap enough to expose the latent read. (The wider
  value-initialisation audit this suggested was done in the v0.5.0 hardening
  pass — see §1's `chan{}`/`inst{}` fixes.)
- **Shared sequence banks: per-entry start offsets now honoured** (*fixed
  2026-07-07*). Most `.bcseq` in these archives are *multi-entry banks*: one DATA
  blob holds many independent mini-sequences (each ends in `Fin`) plus helper
  subroutines (each ends in `Return`), and the archive maps many differently-named
  SEQ entries onto the *same* blob, each meant to begin at its own offset.
  `Cseq::Convert` used to always start at byte 0, which caused two bugs at once:
    - byte 0 is usually a `Return`-terminated helper, so the walk hit a `Return`
      with an empty call stack and the old `0xFD` handler `smfDelete`d the
      in-progress MIDI and wrote nothing — silently dropping 972/1369 sequences
      in MK7 `ctr_dash` and 115 in `GardenSound`; and
    - even the sequences that *did* convert were mostly wrong duplicates — every
      entry sharing a blob produced the same byte-0 walk.

  The fix has two parts. (1) `Csar.cpp` reads each entry's start offset from its
  INFO record and passes it to `Cseq::Convert`, which begins the walk there
  (falling back to the top, with a warning, if it does not land on a command
  boundary). The field sits `0xC` before the bank-reference sub-structure that
  `cbnkOffset` locates, so it is read at `entry + cbnkOffset + 0x10` — **not** a
  fixed `+0x54`. Two record layouts exist in the wild under the same CSAR version:
  the common one (`cbnkOffset 0x44` → field at `+0x54`, e.g. MK7, System `mset`,
  eShop `TigerSound`) and a `+0xC`-larger one (`cbnkOffset 0x50` → field at
  `+0x60`, e.g. the MiiPlaza `MeetSound`/`mgCar` archives); anchoring to
  `cbnkOffset` handles both, whereas a fixed `+0x54` silently read the constant
  `0x18` for the larger layout. (2) The `0xFD` handler now treats a stray `Return`
  as end-of-track (same path as `Fin`) rather than discarding, as a safety net.

  Verified side-by-side (old binary vs fixed) on eight archives. Original three:
  distinct MIDIs 23→1027 (`ctr_dash`), 862→2825 (`GardenSound`), 11→83 (`menu`).
  Regression set (System/MiiPlaza/eShop, accuracy-critical): distinct MIDIs
  5→40 (`mset`), 9→74 (`TigerSound`), 56→252 / 64→395 (`MeetSound` ×2),
  105→105 (`mgCar`); all boundary-fallbacks 0 after the layout fix (were 147/87);
  every start offset lands on a command boundary, and 57–76% land exactly on a
  named `..._Start` label whose name matches the entry (e.g. `SD_BGM01` →
  `SMF_SD_CAR_BGM01_Start`), which is the decisive accuracy signal. Apparent
  note-loss cases resolve to labels literally named `<nosound>`/`<dummy_bgm>`
  (intentionally silent — the old byte-0 walk played a placeholder). No hangs, no
  crashes. Sequences that emitted no notes were either those silent entries or
  dispatchers that select a section via conditional (`[If]`) jumps; the latter
  were resolved next (see the `[If]`-dispatcher item in §4 above).
- **The `0x8A`/`0xFD` call stack was shared across all 16 tracks; now cleared
  per track** (`Cseq.cpp`) (*2026-07-12*). Found by the 2026-07-12 pre-VM audit.
  `sp`, the Call/Return stack in `Cseq::Convert`, was one `stack<uint32_t>` for
  the whole sequence, and `advanceToNextTrack` — which resets `absTime`,
  `noteWait`, `trackHasNote`, pan, mod type, tie state, `modShadow`/`modWire`
  and `offsetTime` at each track boundary — never touched it. A track that ended
  (`Fin`, a whole-song loop-back, or a stray `Return`) while a `0x8A` Call frame
  was still on the stack left that frame behind for the next track. The next
  track's first *unbalanced* `0xFD` Return then took the `!sp.empty()` branch and
  jumped to the leaked return address — inside the **previous** track's code —
  replaying it under the new track's index and channel, silently (the "Return
  with empty call stack; ending track" notice only fires when the stack *is*
  empty). The 3DS engine keeps the call stack per-track (NW4R
  `callStack[]`/`callStackDepth`), so such a frame can never cross a track
  boundary on hardware.

  **The fix (one commit).** (1) `advanceToNextTrack` now clears `sp` (`sp = {};`)
  alongside the other per-track resets. (2) The `0x8A` Call handler is hardened
  the way the `0x89` jump handler already was: it resolves the call target
  first, and if the target is not a command boundary it emits a default-visible
  notice (`call target out of range; call ignored`) and falls through, instead
  of the old `commands.find(...)` with no `end()` check — which, on a bad
  target, left the walk's iterator at `end()` and silently ended the entire
  multi-track walk, dropping every remaining track. (3) The same handler no
  longer evaluates `next(i, 1)->first` unconditionally: when the Call is the last
  command in the bank, `next(i, 1)` is `end()` and dereferencing it is undefined
  behaviour (the same family as the already-fixed `--begin()` bug). It now pushes
  the return address only when one exists; when it does not, it jumps without
  pushing, so a later Return honestly takes the empty-stack end-of-track path.

  **Verification (A/B + independent SMF check).** Corpus A/B
  (`tools/ab-verify/ab-verify.ps1 -KeepTrees`, buggy `f344e19` baseline vs fixed
  working build): **byte-identical AND stderr-identical across all 82 archives /
  257,097 output files — 0 changed, 0 added, 0 removed, 0 stream diffs** (exit
  0). The bug is therefore *latent* on this corpus: no sequence leaves a call
  frame on the stack that a later track's unbalanced Return then consumes. The
  stderr-identical result is the dispositive proof — had any leaked frame been
  consumed, the fixed build would have emitted an extra "Return with empty call
  stack" notice exactly where the old build silently followed the leaked frame,
  and none appeared. Likewise both `0x8A` guard branches never fire: every call
  target in the corpus is a valid command boundary and no Call is a bank's last
  command (the guards are output-neutral, like the `[If]`/`Rnd`/mono-poly
  hardening above). Because zero `.mid` files changed, the planned per-pair SMF
  classification (the only permissible change being trailing events removed from
  an affected track, never an added event or a changed value) had no pairs to
  examine and no anomalies to flag — and the harness's own per-file SHA-256
  comparison over all 257,097 files is byte-level, strictly stronger than an
  event-level SMF diff would have been. The fix is a latent-correctness
  hardening: it eliminates cross-track state corruption and two
  undefined-behaviour / silent-track-drop hazards without moving a single output
  byte on the available corpus.

- **Distinct sequence entries sharing a symbol name no longer overwrite each
  other's `.bcseq`/`.mid`** (`Csar.cpp`) (*2026-07-12*). A `.bcsar` maps many
  sequence INFO entries onto shared sequence banks; each entry carries a symbol
  name and its own start offset within the bank. The `case 0x2203:` extraction
  composed both the raw `.bcseq` path and (via `Cseq::Convert`) the `.mid` path
  from the symbol name alone (`bankDir / (FileName + ".bcseq")`), so two entries
  with the same name wrote the same two paths. Last writer won; every earlier
  entry's converted music silently never reached disk, and when the colliding
  entries referenced different file ids even the raw `.bcseq` bytes were
  clobbered.

  **The fix (name composition only).** A per-archive record maps each claimed
  `seqFile` path to the `(id, startOffset)` that claimed it. The first entry to
  claim a path keeps the bare name unchanged — so every non-colliding entry and
  each collision group's first entry stay byte-identical to before. A later
  entry landing on a path already held by a *different* `(id, startOffset)` is a
  genuinely distinct sequence sharing the name, and gets its start offset as a
  lowercase-hex suffix (`SEQ_1_0x1b40`); if even that collides (same name and
  offset, different id) the id is appended as a further tiebreak, so the
  `(name, startOffset, id)` triple — unique per distinct entry — always
  resolves. A repeat of the same `(id, startOffset)` is an exact-duplicate INFO
  entry and is left to rewrite identical bytes over the one path, as before. The
  suffix is local to the path: `cseqs[i].FileName` and `namesById[id]` keep the
  bare name, so group naming (Cgrp reads `namesById`) and log/display uses are
  untouched — only the entry's own per-file console line shows the suffixed
  basename, which is what distinguishes the siblings.

  **Verification (corpus A/B, output-changing by design).** Baseline HEAD
  `91517e7`, 82-archive / 257,097-file corpus; exit 1 as expected. New side
  257,125 files: **29 output diffs — 1 changed, 28 added, 0 removed**, all in
  `3DSNand/sound/safe.bcsar`, `BANK_4/SEQ_1`. The 28 additions are 14 `.bcseq`
  + 14 `.mid` (the relocated collision siblings); the single change is the bare
  `SEQ_1.mid`. Console echoes 17 `SEQ_1` write lines on both sides: the group is
  **17 INFO entries → 15 distinct `(id, startOffset)`** (1 bare + 14 suffixed)
  **plus 2 exact duplicates** (a second entry each at `0x12e` and `0x402`, same
  id and offset) that reuse their path and add nothing — the exact-duplicate
  passthrough, exercised on real data. All 15 entries reference the same bank id,
  so every `.bcseq` is byte-identical (`D997D71…`, 1760 B) and the bare `.bcseq`
  therefore does not change; only the bare `.mid` moves, from the last writer
  (271 B `D0A653…`, offset `0x41e`) to the first writer (36 B `818A61…`). **No
  music lost, only relocated:** the old bare `.mid` content reappears
  byte-identical as `SEQ_1_0x41e.mid`, and the old bare `.bcseq` content is
  present across the whole group. Every other invariant held exactly: no file
  removed; every addition matches `<base>_0x<hex>[_id]` with the bare base
  present in the same directory; every change is a collision-group bare
  `.bcseq`/`.mid`; **no `.sf2`, `.wav`, or raw-dump byte changed anywhere**;
  stderr byte-identical (0 diffs, so no warning category added or vanished) and
  exit codes unchanged, the one stdout diff being the suffixed basenames on
  `safe.bcsar`'s per-file write lines (same 17-line count both sides).

  **Reconciling the roadmap's "104 of 7,990".** Scanning the new trees:
  **41,249** `.bcseq` reach disk across **28,375** distinct symbol names, of
  which **9,334 recur across more than one directory** — but those are benign
  (each archive/bank extracts into its own directory, so cross-directory
  same-names never share a path). Genuine *within-directory* path collisions,
  the only case that overwrote, number exactly **one** here (the `SEQ_1` group).
  The roadmap headline counted recurring output names corpus-wide (dominated by
  that benign cross-directory reuse) and drew on a wider survey than the
  harness's default corpus; the fix mechanism is collision-count-agnostic, and
  this corpus simply contains a single true collision site. MSVC Release build
  warning-clean.

- **Made the plain-value clamp universal and gave the two comment-only
  approximations a run-time notice** (`Cseq.cpp`) (*2026-07-12*). Closes two open
  "Known bugs" items. `clampPlainCtrl` (a plain, un-prefixed out-of-range `Uint8`
  clamps to 127 with an approximation notice; unevaluated `Rnd`/`Var` stand-ins
  keep dropping through the `emitCtrl` notice, since a range midpoint or a
  variable index is not a real value to bake in) was wired at `0xC0`/`0xC1`/
  `0xC2`/`0xD5`/`0xDC` but not at four other plain-`Uint8`→7-bit sites: `0xC5`
  bend range, `0xC9` portamento control, `0xCA` modulation depth and `0xCF`
  portamento time all dropped a plain out-of-range write instead of clamping it.
  All four now call the helper. `0xCA` was the one with teeth: it latches its
  value into the mod-wheel shadow (`modShadow[0]`) that the `0xCC` retarget
  restore path later replays, so the value is now clamped **once** into a local
  used for both the shadow latch and the CC1 emission — clamping only the emitted
  copy would have left the `0xCC` path replaying an unclamped >127 that the writer
  drops.

  **The two silent approximations.** `0xD8` LPF cutoff → CC74 gets the direction
  and end-points of a relative darken right, but the mapped curve reads ~20%
  shallow (hardware steps 187.5 cents/unit against GM2's ~150); that residual was
  recorded only in a code comment. It now fires a default-visible per-execution
  notice — but only when an actual cut is emitted (`CC74 != 64`; a value of
  exactly 64 is a no-op open filter). `0xE0` mod delay scales into CC78's upper
  half saturating at 1,000 ms, so real delays above 1 s all flatten to
  CC78 = 127; that too was comment-only and now notices on the saturating branch
  (`ms > 1000`). Neither changes an emitted value.

  **Verification (corpus A/B) — and a refuted triage assumption.** Baseline HEAD
  `fe2d717`, 82-archive / 257,125-file corpus. Exit 1, as the fallback path
  anticipated: **47 `.mid` changed, 0 added, 0 removed**, every one in a single
  pair of archives — `Majora/sound/sequence/JokerSound.bcsar` (23) and
  `Ocarina/sound/QueenSound.bcsar` (24). The 2026-07-11 triage had assumed the
  corpus's remaining ~230 out-of-range drops were "100% `Rnd`/`Var` stand-ins";
  they are not. All **228** are plain (un-prefixed) `0xCF` portamento-time values
  above 127 — 160 in JokerSound, 68 in QueenSound — which previously dropped their
  glide-time write outright and now clamp to a single new **CC5 = 127** event per
  command (confirmed by parsing every changed pair: the sole per-file delta is an
  added CC5 = 127, its count matching the per-archive notice tally exactly).
  Clamping is the right call here — strictly better than the old silent drop (the
  glide command now reaches the synth as "slowest portamento time" instead of
  vanishing), surfaced by the "clamped to 127" notice, and exactly the
  plain-`Uint8`→7-bit convention the other five sites already use. `0xC5`/`0xC9`/
  `0xCA` never fired on this corpus (no CC6/CC84/CC1 added anywhere), so the value
  change is `0xCF`-only.

  **stderr classification.** 37 archives changed stderr, exhaustively accounted
  for: (a) `+4,121` new "lpf cutoff approximated (CC74 curve reads ~20% shallow)"
  notices across 35 archives; (b) `+2` new "mod delay saturated (CC78 caps at
  1000 ms)" notices, both in `CTR_SOUND.bcsar` (its two corpus copies),
  reconciling with the documented delay distribution (p99 = 500 ms, max =
  1,150 ms — only values in (1000, 1150] ms saturate); (c) in JokerSound and
  QueenSound the existing "control/parameter events dropped (value out of range)"
  category is renamed to "…values clamped to 127 (above range)" with its count
  unchanged (160 and 68). No other notice category's count moved, no existing
  category vanished, stdout and exit codes are unchanged everywhere, and the two
  Part-B notices change no output file. MSVC Release build warning-clean.

## Investigations

### 2026-07-11 — Dropped-parameter triage (full census + provenance)

Triggered by a user observation that `caesar -w` reports "pan" and "sustain"
as not implemented on `mset.bcsar`. Method: (1) a corpus census running the
stock binary with `-w` over all 82 BCSAR archives, aggregating every warning
message; (2) a second census with a scratch-instrumented build that also
tallies content the stock converter drops **with no warning at all**
(parse-time counters; the instrumentation was never committed); (3) parallel
research/adversarial-verify agents pinning each opcode's hardware semantics
against **Gota7/GotaSequenceLib `CtrCafe.cs`** — established here as the
authoritative CTR byte→command map (the NitroStudio2 enum is SSEQ-ordered and
does *not* match CSEQ bytes) — plus the byte-matched NW4R decomps
(doldecomp/ogws, zeldaret/ss), gbatek, and this repo's disasm handoff.

**Headline: the warned drops (~140k events) are the tip of an iceberg —
~2.4M additional sequence events convert wrong or vanish silently.**

Warned drops, census-ranked (occurrences / distinct sub-files / archives):

| Warning | Occ | Files | Archives | Verdict |
|---|---|---|---|---|
| span (0xD7) | 55,291 | 417 | 49 | **No MIDI target.** SurroundPan: front/rear axis of the DSP's quad voice-gain matrix. Silent in Mono/Stereo output modes, **audible under the System Settings *Surround* mode** — see the same-day addendum below. MIDI has no surround axis, so demote to a benign notice; the future player must model it. |
| sustain (0xD2) | 19,188 | 10,397 | 63 | Correctly dropped — ADSR sustain *level*; no GM2/GS CC exists for it. Not the pedal (that is 0xDF). |
| tie (0xC8) | 13,948 | 6,617 | 33 | Real articulation loss (notes re-attack); already the v0.5.1 stretch item. |
| conditional jump | 13,871 | 2,260 | 26 | Superseded by the convert-time VM plan (below). |
| bank select (0xB6) | 8,778 | 2,934 | 41 | Real: mid-sequence bank switch → wrong instrument. Needs Cbnk SF2-layout co-design. Top users: WarioWare Gold `SoundData1` (4,585), Majora `JokerSound`, `GreenCube`, Fire Emblem. |
| init pan (0xDC) | 8,438 | 1,212 | 46 | ~~**Exact one-line fix**: CC10 at the tick (engine sums init_pan+pan; set-once-before-notes is the common case).~~ **Both halves of this were wrong** — see the 2026-07-12 entry. A raw CC10 write *clobbers* the pan it is supposed to be summed with, and init_pan is used mid-track (74% of uses) far more often than as an initialiser. Fixed by combining the two terms. |
| mod type (0xCC) | 8,006 | 4,512 | 64 | Linchpin: LFO target select (0 pitch / 1 volume / 2 pan). caesar emits vibrato CCs unconditionally, so tremolo/auto-pan tracks render as pitch wobble. Fix = gate CC1/76/77/78 on tracked type. |
| biquad value/type (0xB5/0xB4) | 8,057 | ~1,030 | 27 | No audible MIDI target (filter response select + blend). Keep dropped; CC30/31 only if lossless round-trip ever matters. |
| front bypass (0xBF) | 7,129 | 550 | 15 | Surround-path routing bool — only meaningful under the Surround output mode (addendum below); no MIDI target. Demote. |
| lpf cutoff (0xD8) | 4,672 | 2,157 | 35 | CC74 brightness — but ~~near-identity 0–127~~ **darken-only 0–64**: the neutral-64 half was right, the range half was not. The engine clamps the cutoff scale at 64, so a raw pass-through would brighten past the sample's own tone. See the 2026-07-12 entry. |
| envelope hold (0xB1) | 3,709 | 2,439 | 21 | NW4C ADSHR hold-stage override; no CC exists. Keep dropped. |
| priority (0xC6) | 3,161 | 1,005 | 35 | Voice-steal priority; meaningless in MIDI (demote), but must be preserved as state for the future player. |
| mute (0xDD) | 512 | 4 | 2 | Mode byte (off/no-stop/release/stop). Faithful handling = per-track flag suppressing note emission (+CC120/123); fully doable in the one-pass walk. Rare — low priority. |
| print var / env reset / main send | 12 / 1 / 1 | — | — | Negligible. |
| velocity range (0xB3), mod phase/curve/period (0xBD/0xBE/0xE4) | **0** | 0 | 0 | Never occur in the corpus. Off the list. |

Silent drops (instrumented census; **no warning fires today for any of
these**):

- **`_t` (Time-suffix) ramps flattened to instant jumps**: 375,316 volume
  fades, 76,362 pan sweeps, 10,725 pitch-bend ramps, plus span/expression —
  the single largest fidelity gap in the converter, and completely silent.
- **Extended (0xF0) command space is 100% silently dropped**: the walker's
  extended branch is dead code (`cmd.Cmd` is never updated past `0xF0`, so
  none of its "not implemented" warnings can fire). Corpus: 353k `setvar`,
  210k `cmp_eq`, 64k `addvar`, 55k `randvar`, 42k `subvar`, 17k `cmp_ne`…
  Notably **zero** occurrences of the entire mod2/3/4 multi-LFO family
  (extended 0xA0–0xB1, 0xE1–0xE6) — NW4C's one genuine engine unknown is
  unused by every game in the corpus. (Also: caesar's mod4 warning labels
  0xAC–0xB1 are scrambled vs CtrCafe — cosmetic, since they never print.)
- **`Rnd`-prefixed values collapse to the range minimum**: 196k volume,
  177k pitch-bend, 94k rest durations (timing bias!), 71k transpose.
  Midpoint would be the honest deterministic choice.
- **`Var`-prefixed values emit the variable INDEX as the value** (e.g.
  volume=var[3] emits CC7=3): 59k transpose, 27k setvar operands, 15k
  pitch-bend, 13k volume. Garbage data, silent.
- **`[If]` on non-jump commands executes unconditionally**: 34k transpose,
  30k conditional Calls, and — control-flow-corrupting — **33k conditional
  Returns + 8.5k conditional Fins** that can truncate tracks early, plus
  ~11k conditional notes that always play. Concentrated in the adaptive-music
  engines: GardenSound (AC), Alice (Triforce Heroes), Jack (ALBW), ctr_dash.
- **`0xDE` = FxSendC** (third aux send, a real CTR command): parsed, no
  convert branch, no warning. Zero corpus occurrences, but the plain switch
  has no final `else`, so any future gap is silent too.
- **Latent desync**: the Time-suffix trailing s16 is consumed only for
  0xB0–0xDF; a `_t` on tempo/sweep/notes/extended leaves 2 bytes unread and
  misframes the rest of the track. Zero corpus hits (all ~473k observed `_t`
  sit in the safe range) — but it is the one genuine wrong-arg-count hazard.
- `0x90`/`0x96` (not in the CTR map; the original author's `Analyse` probes,
  2-byte length guessed) and `0xB7–0xBC` (also not real opcodes): zero corpus
  occurrences; if they ever appear it means an upstream desync, so they
  should fail fast rather than swallow bytes.

Audit of the *implemented* mappings (each finding adversarially verified):

- ~~**`0xDF` Damper bool bug (new)**: the argument is a Bool (0/1) but the raw
  value goes to CC64, and CC64 < 64 means pedal **off** — so "damper on"
  never engages on any GM/GS synth and ringing notes get cut. The sibling
  bool 0xCE is already normalized `? 127 : 0`; 0xDF was simply missed.
  One-line fix, output-changing for sequences using damper.~~
  **RETRACTED 2026-07-12 — this finding was wrong.** The "Bool" premise came
  from GotaSequenceLib's argument table, whose player never executes the
  command; the engine actually thresholds the argument at 64, exactly as MIDI
  CC64 does, so the raw pass-through was already correct and the prescribed
  `? 127 : 0` would have *inverted* the pedal for arguments 1–63. See the
  damper entry under "Fixed bugs" for the refutation and the mapping that
  shipped instead. **Standing lesson: Gota's `SequenceCommandParameter` typing
  is a modelling guess wherever his player leaves the command unimplemented —
  it is authoritative for the byte *map*, not for argument *semantics*. Check
  the NW4R matching decomps (and the corpus) before acting on it.**
- **`0xE3` → CC78 confirmed wrong** (it is SweepPitch, s16, units of 1/64
  semitone — the roadmap's existing v0.5.1 item stands, now provenance-backed:
  CtrCafe + GotaSequenceLib `Channel.SweepMain`); sweeps ≥ 2 semitones exceed
  127 and are the bulk of the ~1,020 "out of MIDI range" drops (census total
  for that notice: exactly 1,020, matching the roadmap figure).
- **`0xE0` ModDelay** transform `(v/2)+64` overflows for delays ≥ 128 ticks →
  spurious out-of-range notices; clamp (also already scoped in v0.5.1).
- **`(v/2)+64` on 0xCB/0xCD/0xD0/0xD1/0xD3** compresses 0–127 args into
  64–127 (can never say "faster/shorter than default"). Root cause: the
  parse phase types 0xD0/D1/D3 as *signed* Int8 under a mistaken signed
  model, so a fix must touch both phases. Low priority — FluidSynth-class
  players ignore CC72–79 entirely.
- Clean bill (verified correct, no change): 0xC9→CC84 portamento control,
  timebase, ~~mono/poly~~, pan, volume, master volume, transpose→RPN2,
  bend→14-bit, bend range→RPN0, notewait, expression→CC11, FX A/B→CC91/93,
  loop CC116/117 (finite-count pass-through stays a v0.5.1 item).
  **Correction (2026-07-12): mono/poly (`0xB2`) does not deserve its clean
  bill.** This audit checked the *value* domain and missed the *message class*:
  CC126/CC127 are Channel Mode messages, which the MIDI 1.0 spec mandates carry
  an implicit All Notes Off, so a mid-track mono toggle silences the channel's
  ringing notes — something the engine's voice-allocation flag never does. Filed
  as a v0.5.1 work item in ROADMAP.md.

The variable/conditional machinery ("vm-flow") conclusion, feeding the
roadmap's sequence-fidelity plan: a small deterministic convert-time VM —
three variable scopes initialised to 0 (matching power-on hardware state), the
12 arithmetic ops, the 6 comparisons setting a per-track flag, `[If]` gating
*every* command type, the existing revisit guard for backward jumps, a fixed
documented value for `randvar` — resolves sequence-internal `[If]`s
bit-exactly and defaults game-driven globals to the same "default section" the
heuristic aims for. It strictly supersedes the two-reachability heuristic
(which ignores the comparison operator and cannot handle 3-way dispatch), and
it is a direct down-payment on suite stage 4.

#### Addendum (2026-07-11): the 3DS *Surround* mode — span verdict corrected

The user pointed out that System Settings offers Mono/Stereo/**Surround**, and
asked whether span relates to it. It does. Research pass (Azahar DSP-HLE
source, libctru ndsp headers, doldecomp/ogws NW4R decomp, Pokémon Sun/Moon's
gflib2 wrapper over `nw::snd`, all adversarially verified) established:

- **The 3DS DSP mix model is quad end-to-end.** Every voice carries a
  3-bus × 4-channel gain matrix (`SourceConfiguration.gain[3][4]`: front-L/R
  + rear-L/R on main, aux A, aux B — Azahar `shared_memory.h:156`; mirrored
  by libctru's `ndspChnSetMix(float mix[12])`). The intermediate mix buffers
  are `QuadFrame32`. The earlier "3DS mixes to a stereo main bus" reading of
  our handoff was an over-simplification — the *final* output is 2-channel,
  the buses are not.
- **Surround is a DSP-firmware virtualization, selected by
  `DspConfiguration.output_format` (Mono=0/Stereo=1/Surround=2)** with live
  parameters `surround_depth`, `surround_speaker_position` (SQUARE/WIDE),
  `rear_ratio`, two "surround biquad filters" (3dbrew), and a
  `headphones_connected` flag that swaps the coefficient set (speaker
  crosstalk-cancellation vs headphone virtualization). No Dolby/SRS branding
  found; unlike the Wii's real DPL2 *encode*, the 3DS folds the quad field
  down for its own two transducers. libctru exposes the same controls
  (`NDSP_OUTPUT_SURROUND`, `ndspSurroundSetDepth/Pos/RearRatio`).
- **Corrected mechanism for span's silence in Stereo/Mono**: it is *not*
  that rear channels get dropped — Azahar's stereo fold-down **sums** rear
  into front (`L = FL+RL`, `R = FR+RR`). It is the *sequence runtime* that
  zeroes the rear sends outside Surround/DPL2 modes: NW4R's
  `Voice::CalcMixParam` computes the front/rear split from surroundPan but
  forces the surround term to 0 in `OUTPUT_MODE_STEREO`/`MONO`
  (ogws `snd_Voice.cpp:1001-1089`); span's byte scales as `/63 → 0.0–2.0`,
  1.0 = center (`snd_SeqTrack.cpp UpdateChannelParam`). Right verdict, wrong
  reason — now fixed above.
- **In Surround mode span IS a real, audible front/rear positioning
  command** (confirmed on Wii; inference-grade on 3DS — the one missing link
  is the un-decompiled NW4C ARM11 mix routine, but Sun/Moon's headers prove
  `nw::snd` carries `OUTPUT_MODE_SURROUND` and `SetSurroundPan` on 3DS, and
  the DSP plumbing is confirmed). Under the constant-power pan curves
  (`PAN_CURVE_SQRT`/`SINCOS`) a front↔rear move is not even level-neutral
  after fold-down.
- **Citra/Azahar are not an oracle here**: `mixers.cpp` has
  `case OutputFormat::Surround: // TODO(merry) … fallthrough` to Stereo —
  surround has never been emulated. Recovering the real virtualization means
  the same offline-`teakra` impulse method already planned for reverb.
- **Circumstantial gem from the census**: the heaviest span user in the
  corpus (12,602 of 55,291 occurrences, in just 6 sequence files) is
  `mset.bcsar` — **System Settings itself**, the applet hosting the
  Mono/Stereo/Surround selector. Its sound-config demo music appears to
  sweep voices through the surround field deliberately. Games use span far
  less (cplay 5.5k, cardboard 4.2k, Fire Emblem 460, Animal Crossing 203).
- **Hardware test (New 3DS + CFW) that settles the residual inference**,
  in order of rigor: (A) libctru homebrew playing a steady tone with
  `ndspChnSetMix` front-only vs rear-only under `NDSP_OUTPUT_STEREO` vs
  `SURROUND`, capturing line-out — prediction: bit-identical in Stereo,
  measurably different (level / L-R correlation / difference spectrum) in
  Surround; also A/B the headphone-detect state. (B) Dump the live
  `SourceConfiguration.gain[3][4]` while a span-sweeping `.bcseq` plays
  under each System Settings mode — rear lanes zero in Stereo but
  span-dependent in Surround confirms the whole chain at the source.

Converter impact: none (MIDI has no surround axis; the demote-to-benign call
stands, with corrected wording). Player impact (suite stages 2–3): span must
be preserved as voice state and the Surround virtualization captured
behaviourally via `teakra`, exactly like reverb.

##### Console confirmation (2026-07-11, surround-probe v2) — CONFIRMED

The residual inference above is now settled empirically on the user's New 3DS
(Luma3DS). The `tools/surround-probe/` homebrew was rebuilt as **v2** after v1
came back inconclusive — v1's steady, L/R-symmetric 440 Hz tone with mono-summed
analysis is structurally blind to front/back virtualization (a centered pure
tone carries no spectral handle for HRTF coloration, and symmetric routing is
collapsed by the naive stereo fold; every condition nulled to the ~−30 dB
capture floor, Surround showing only a ~+2 dB level bump with zero L/R
decorrelation). v2 fixed both the stimulus and the analysis:

- **Stimulus**: a periodic, band-limited (100 Hz–14 kHz) Schroeder-phase pink
  multitone (`source/probe_buf.h`, low crest, seamless loop at the DSP-native
  32728 Hz), hard-panned to **one quad corner** — front-left (FL) vs back-left
  (BL). Same physical side, so a naive stereo fold makes FL and BL identical,
  and the opposite (R) output channel becomes a clean crosstalk meter.
- **Matrix**: a hands-off 10-segment AUTO run — Stereo / Surround(0x7FFF) /
  Surround(0xFFFF, depth positive-control) / Surround(WIDE) / Mono, each ×
  {FL, BL} — recorded as one take with a countable pip burst (segment N = N
  pips) marking each segment.
- **Analysis** (`analyze_surround.py`, alignment-free, never mono-sums):
  per-channel Welch PSD → **MAGDEV** (median-subtracted front-vs-rear
  spectral-reshaping RMS over trusted bins — level-independent, so a pure gain
  change reads 0) and **XTALK** (energy bleeding into the silent channel).

**Capture** (`run.wav`, 48 kHz/24-bit line-in from the headphone jack, System
Settings = Surround): the results are unambiguous and every control fires
correctly.

| Mode | D (front-vs-rear reshaping) | XTALK into silent channel |
|---|---|---|
| **STEREO** | 0.23 dB (flat) | −53.5 dB (at the −85 dBFS floor) |
| **SURROUND** (0x7FFF) | **6.12 dB** | **−7.7 dB** |
| SURR + DEPTH (0xFFFF) | 6.07 dB | −7.6 dB |
| SURR + WIDE | 6.86 dB | −8.3 dB |
| **MONO** | 0.33 dB (flat) | 0.1 dB (L = R) |

Discriminators: **dD = +5.88 dB**, **dXTALK = +46 dB**. Verdict: **CONFIRMED**.
The result is robust against every alternative explanation:

- **Not a capture-rig artifact.** The Stereo segments use the *identical*
  routing (loud L, off-center source) yet their R channel sits dead at the
  −85 dBFS noise floor — so the cable/ADC contribute zero L→R bleed. The
  −7.7 dB of energy that appears in R only under Surround is generated inside
  the 3DS. The Stereo row *is* the rig-crosstalk null, and it is silent.
- **Not "Surround just spreads to mono."** The decisive metric is that FL and
  BL produce *different spectra* in Surround (D = 6.1 dB) but are
  indistinguishable in Stereo (D = 0.23 dB). That ~6 dB of front/back HRTF
  coloration is exactly the axis `span` moves a voice along.
- **Positive controls fire.** The WIDE speaker position raises reshaping to
  6.86 dB (the position parameter is live, not saturated); depth holds steady
  rather than collapsing — the effect is large and stable, not marginal.
- **Both null controls pass.** Stereo FL≡BL and Mono FL≡BL (D ≈ 0.3, and Mono
  correctly gives L = R) — the probe and routing do not manufacture a
  difference on their own.

So the 3DS Surround output mode performs genuine front/back spatial
virtualization on the headphone jack, and **`span` (SurroundPan, 0xD7) is
audible on real hardware** whenever the console is in Surround mode — upgrading
the entry above from inference-grade to console-confirmed, and closing the
"Surround-mode A/B probe" roadmap item. The register-level Part B (dumping live
`gain[3][4]` while a span-sweeping `.bcseq` plays) remains queued as a
follow-up; the *physics* is now settled. All converter/player impacts above are
unchanged — MIDI still has no surround axis, and the suite player must model the
virtualization behaviourally.

*Tooling note:* `split_run.py`'s pip-burst segmenter misfired on the real
broadband capture — the low-but-nonzero envelope dips of the multitone
fragmented the 8 s bodies, body fragments and transition ticks inflated the pip
counts, and the app's post-run idle (which keeps looping the probe) appeared as
a spurious 44 s "11th body". The synthetic validation had passed because the
fixture did not reproduce those envelope dips or the idle tail — classic
fixture unrealism. The analysis here was run on interior slices cut at the
ground-truth body boundaries (cross-checked two ways: the inter-body pip counts
read 1…10 in order, and the R-channel level signature — dead in Stereo, lifted
in Surround, equal in Mono — matches the schedule exactly). `split_run.py` was
subsequently hardened to name segments by schedule order with aggressive
gap-closing and a duration clamp that rejects the idle tail, keeping pip counts
as a soft cross-check only.

### 2026-07-13 — Suite stage-0 kickoff survey

Run before writing the first line of suite code, to check the settled stage-0
plan (SUITE-DESIGN.md "Library-core refactor", four steps) against the tree as
it stands after the v0.5.1 and VM work. Method: five parallel survey agents
(global-state census, disk-round-trip map, per-format parser/exporter
coupling, CLI/build/library split, plan-delta audit) plus one adversarial
critique agent instructed to verify every claim against source; the new bugs
it surfaced were re-verified by hand before filing under Known bugs.

**Verdict: the four steps survive, but the execution order changes —
2 (narrowed to the `.wav` handoff) → 1 (context fold) → 3 (per-file split,
widened) → 4 (library split).**

- **Why step 2 goes first, narrowed.** The in-memory sample handoff deletes
  the codebase's one non-RAII `Push`/`Pop` pair (and its latent stale-frame
  leak), it sits under the strongest byte signal the A/B has (SF2 bytes,
  default-on, corpus-wide), and it shrinks the later context fold. Its
  contract has four traps a naive port would miss: (a) the missing-`.wav`
  `RequireOpen` abort is currently the only thing between an out-of-range
  sample id and out-of-bounds UB at the `SampleMode` lookup — the in-memory
  path needs an explicit bounds check reproducing the same error text;
  (b) decode-failure (no `.wav` today) and IMA-ADPCM (valid `.wav`, zero
  samples) become indistinguishable in memory — a converted-successfully flag
  keeps the failure paths byte-equivalent; (c) the `<id>.wav` stdout echo
  lines come from the `Push` inside the loop and must be kept (push an empty
  range); (d) the unchecked `.wav` `ofstream` must gain its check or disk and
  SF2 output can silently diverge on I/O failure. The mono/stereo read-back
  quirks (first `smpl` loop record only, no-loop default of
  `0..LeftSamples.size()`, the >2-channel interleave-into-left degenerate)
  must be copied, not fixed.
- **Why step 1 is the riskiest step, not the safest.** Its ~600-site diff
  lands almost entirely on surfaces the default A/B never exercises: `-w`
  text, `Assert`/`Error` failure text, exception text, multi-input runs.
  Guard committed *before* the fold: diagnostics goldens — corrupted-archive
  stderr fixtures per failure family, a `-w` run restricted to
  Csar-direct-path archives (group-path `-w` positions are nondeterministic
  today), and one two-archive single-process run pinning the multi-input
  `.log` bleed. The first fold commit can be zero-call-site: a `ParseContext`
  struct holding the six members, with `Common`'s statics becoming references
  bound to one process-lifetime instance — byte-identical by construction —
  then the context threads through class-by-class on the existing `Options`
  injection pattern. The context stays per-process in step 1; per-input
  scoping (which fixes the `.log` bleed and changes bytes) is its own later
  commit.
- **Attribution is top-of-stack, never "my file" — and the wrong names are in
  the shipped bytes.** Long-lived objects leave frames on the shared stack,
  so `.log` rows and warnings on the Csar/Cgrp paths attribute to the
  last-extracted `.cwav`/group file. The context must reproduce that, not
  clean it up in the same change.
- **A second disk round-trip family the plan never named:** Csar and Cgrp
  write every embedded child (`.bcwar`/`.bcbnk`/`.bcseq`/`.bcgrp`) to disk
  and immediately re-open it through the child's constructor. Folding it into
  step 2 would broaden the weakest-verified step and touch all seven
  constructors twice; it belongs to step 3's per-file migrations (span +
  context + model per file, one signature change each; split order
  Cwar → Cwav → Cgrp → Cbnk → Csar → Cseq by measured difficulty).
- **Cseq is already model + interpreter.** Pass 1 builds a clean
  `map<offset, CseqCmd>` with no I/O; the VM lives entirely in the emit walk
  and needs no model state. The one genuine lossless-model blocker in the
  codebase: `ReadArgs` collapses random-range (`Rnd`) argument bounds to
  their midpoint *at parse time*, welding exporter policy into the model
  layer — the bounds must survive parse and the midpoint decision move to
  emit. Secondary: VM diagnostics rebuild raw source pointers for warning
  positions and must become stored offsets (also a stage-1 drop-the-buffer
  prerequisite).
- **Scale drift and state census.** Own-source is ~5,020 LOC (the doc sized
  ~3,744); Cseq.cpp alone is 2,165 — 43 % of the codebase, most of it one
  function. No new globals since the doc: the VM's state is all
  `Convert`-local, and the only mutable process state outside `struct Common`
  is the `cerr` format-flag leakage (hex/fill/uppercase persist across
  calls), which is itself part of the byte surface — reordering diagnostic
  calls changes later output.
- **Vendored code needs no touching** (zero `Common` references in
  sf2cute/libsmfc), with one caution: sf2cute holds pointer-keyed hash maps
  that are deterministic only because they are never iterated for output —
  do not casually upgrade or iterate it.
- **The library split (step 4) is cheap.** Format handlers have zero direct
  console I/O (every diagnostic funnels through `Common` — one class to give
  a pluggable sink), `Options` is already parameter-threaded, CI needs no
  edits, and ab-verify constrains only the CLI surface (exe name/location,
  `-o` semantics, exit codes, stdout echo, stderr notices). Keep sources
  under `src/` — the harness's stale-exe guard watches only that tree.
- **Doc hygiene:** SUITE-DESIGN's `Cbnk.cpp:213-293` citations were already
  stale on the day the doc was committed (the read-back is the
  `cwav.Id < 0xF000` block in `Cbnk::Convert`). Landmarks over line numbers
  in design docs from here on.

## Suite stage 0 — session 1: the in-memory sample handoff (2026-07-13)

First code of the suite plan, executed the same day as the kickoff survey and
in its revised order (this was sub-step 2, narrowed to the `.wav` trip and
pulled ahead of the context fold). `Cwav` now retains channel count, sample
rate, the raw INFO loop points, per-channel decoded PCM, and a
converted-successfully flag alongside the already-retained `SampleMode`;
`Cbnk` fills its per-sample state from the live `Cwav` (reached through the
unchanged positional `Cwars` lookup) instead of re-opening and re-parsing the
`.wav` it just wrote. The `.wav` user output is byte-unchanged. Deleted with
the read-back: the RIFF header asserts, the smpl scan, the per-sample heap
buffer, and the codebase's only manual `Push`/`Pop` pair — retiring the
stale-frame/bounds-Range leak on its return-false paths, filed that morning.
Added: the `.wav` write is checked (previously silent on I/O failure), and
the bank-side guard turns three formerly-crashing malformed references
(positional index past the map, absent/nullptr WARC, out-of-range sample id)
into the exact missing-file error text `RequireOpen` always threw. Quirks
reproduced, not fixed: >2-channel waves still collapse frame-interleaved into
`LeftSamples`; SampleMode-odd loop points are recovered even with empty PCM
(the IMA-ADPCM case); the no-loop default stays `0..LeftSamples.size()`. The
per-sample `<id>.wav` stdout echo is kept by pushing an empty context range.

Verification: full-corpus A/B (tools/ab-verify, baseline = the survey commit)
— 82 archives, **257,125 output files byte-identical, stdout/stderr
identical**, exit 0. Peak working set on the corpus's largest archive
(FatesB `IRON15_sound.bcsar`, 151 MB): 461 MB → 1,028 MB — the retained
decoded PCM, accepted and changelogged; it is the future player's sample
path — with single-run wall time 24.1 s → 22.2 s. Three adversarial Opus
reviewers (byte-surface, value-simulation across every channel-count ×
SampleMode × codec combination, lifetime/UB) found zero blockers; lifetimes
are anchored by the pre-existing live-object `SampleMode` deref in the SF2
build. One real latent divergence was found and deliberately kept: when two
WARCs share a symbol (and therefore an output directory), the old build
silently built SF2s from whichever colliding on-disk `.wav` won the
overwrite; the new build reads the correct per-archive samples. That is a
bugfix on a case absent from the corpus — the WARC naming-collision entry in
Known bugs stays open for the on-disk overwrite itself. Also surfaced:
`Cgrp`'s map-insert-by-assignment leaks an overwritten `Cwar` on group id
collisions (pre-existing, unobserved, now heavier — filed in Known bugs).

Pattern note: one Opus implementation agent working against the survey's
quirk contract, then parallel Opus adversarial review — the tier-1-fixes
pattern, holding up well.

## Suite stage 0 — session 2: the diagnostics-goldens harness (2026-07-13)

The guard the kickoff survey required **before** the `ParseContext` fold, built
as a tools+docs commit (no `src/` touched). `tools/diag-goldens/diag-goldens.ps1`
(PowerShell 7, single file + README), modelled on `ab-verify`'s discipline
(`Set-StrictMode`, a `Stop-DgHarness` funnel that says "nothing was verified", a
`trap`, atomic writes, an AST-derived shadowed-helper guard, a `-SelfTest`).
Two modes: `-Capture` builds fixtures + goldens from the current exe (refuses to
overwrite without `-Force`); default compare regenerates the fixtures, runs the
current exe, and byte-compares. Exit contract is `ab-verify`'s: 0 identical,
1 diffs, 2 harness error. Fixtures **and** goldens stay under
`%LOCALAPPDATA%\caesar-diag` (they embed corpus names / analysis rows), so only
the script and README are in the repo — the same reason `ab-verify` is
gitignored.

**Inventory — 17 invocation surfaces over 10 fixtures / 3 source archives.**
Sources chosen by property: `caravel` (`F-Zero`, version `0x02000000`, smallest
Csar direct-path archive with real banks/seqs/wave-archives) is the base for the
header/section mutations and the multi-input `a`; `pksnd` (`pokemon red`,
version `0x02030100`) is required for the `assert-length` fixture because the
stored-length `Assert` is *guarded out* for `0x02000000` — the survey
anticipated exactly this "use a second tiny archive" case; `queenstream`
(`Ocarina`) is a second deterministic `-w` archive. One mutation per
**mechanism**: magic/BOM/length Asserts, the INFO enum-default `Error`,
`CheckBounds` overrun (STRG string length → `0xFFFFFF00`, message pinned at the
deterministic `4294967039`-byte / offset `0x1D0` form) and outside
(`infoOffset` → `0x10000000`), and a zero-byte `RequireOpen`. Plus the five
CLI-error paths, the two deterministic `-w` runs, the two `-w`-on-failure runs,
and the multi-input `.log`-bleed run. Every corrupted fixture self-validates its
family marker + exit at capture *and* compare — a fixture that stops firing is
exit 2, not a pass. `require-open`'s stdout is pinned **empty** (the `Push` echo
is never reached), and the multi-input golden pins the bleed as-is:
`pksnd.log` = `caravel`'s 178 analysis rows **followed by** `pksnd`'s own (the
fold must reproduce this; fixing it is a later commit).

**Two survey claims corrected against the running exe.** (1) The survey said
group-path `-w` is the nondeterministic case; empirically it is **broader** —
any archive that warns during wave/bank decode subtracts a `pos` and a
top-of-stack buffer base from **different heap allocations**. `caravel`
(direct-path) prints `0xFFFFFFFF…`-class garbage; `pika` (direct-path) prints
*plausible-looking* positions (`0x0000D860` vs `0x0000E590`, a constant per-run
delta) that a "looks-like-garbage" heuristic would wrongly accept. So the `-w`
set is selected by an **empirical twice-run byte-identity check** (in capture
and compare; a mismatch is exit 2), which leaves only `pksnd` and `queenstream`
among the small archives. (2) The CLI's bad-`--pad-sustain` path is `=`-form
only (`--pad-sustain=x`); the space form `--pad-sustain x` would instead treat
`x` as a missing input file, so the golden uses the `=` form to pin the intended
argument-error path.

**Verification.** Built exe present (`caesar 0.5.1`); `-Capture` then compare
against the same exe → **exit 0, all 17 surfaces byte-identical**;
no-`-Force` recapture correctly refused (exit 2); `-SelfTest` → exit 0
(clean compare identical, an injected golden change reported and named as a
`fix-error-enum stderr` diff, restored set clean again, and the fixture-firing
guard proven to match a real family marker and reject empty stderr). `ab-verify`
was **not** run (its lock is another agent's to take). For the fold executor:
recapture from the pre-fold build, then compare after each rebuild; a
`--version` bump or any deliberate diagnostic-text change requires
`-Capture -Force`.

## Suite stage 0 — the `Rnd` parse/emit split: the one lossless-model blocker (2026-07-13)

The kickoff survey named a single genuine lossless-model blocker in the
codebase: `Cseq::ReadArgs` collapsed a random-range (`Rnd`) argument's two raw
`s16` bounds to their `(lo + hi) / 2` midpoint *at parse time*, so the parsed
command model (`map<offset, CseqCmd>`) never held the source bytes for a `Rnd`
argument — an exporter policy welded into the model layer, and the one thing
standing between Cseq and a raw-backed round-trip serializer.

The fix keeps the raw pair and moves the midpoint decision to the emit walk,
byte-for-byte. Parse: `ReadArgs` gained an optional out-parameter and now hands
the two bounds (in file order, **UNSORTED** — the hardware stores them unsorted
and both orders occur in the corpus; a v0.5.1 finding, never to be normalized)
back to the caller, which parks them on the command as `CseqCmd::Arg1Rnd` (the
Arg1-typed slot: a note length, rest, program, `0xB0`–`0xE4` parameter, or an
extended op's operand) or `Arg2Rnd` (the trailing `_t` `TimeRnd` ramp). `Args`
still carries exactly one value per argument — for a `Rnd` slot the first bound,
an inert placeholder that keeps the positional slot count identical for every
structural/velocity consumer — because no consumer reads a `Rnd` slot's `Args`
value directly. Emit: the sole `Rnd`-value consumer, `resolveArg`, computes the
same `(Arg1Rnd.first + Arg1Rnd.second) / 2` (identical C++ truncation toward
zero) at the exact point it previously read the pre-collapsed midpoint, so every
downstream path — MIDI emission, the convert-time VM's operand reads (including
`randvar`'s further `op / 2`), the clamps, and the "Rnd argument approximated by
its range midpoint" notice — sees the same number as before. The `_t` `Rnd`
midpoint was never emitted (the ramp flattens to a notice), so `Arg2Rnd` is
retained purely for the round-trip and consumed by nothing today.

Verification: full-corpus A/B (`tools/ab-verify`, baseline built fresh from the
survey commit `96aef7a` in an isolated detached worktree, so the baseline
genuinely lacks the change) — 82 archives, **257,125 output files
byte-identical, stdout/stderr identical**, exit 0. (The harness's
vacuous-comparison guard mis-fires when the new exe is built in a git worktree
whose uncommitted edits the main checkout can't see; `-AllowVacuousComparison`
was the correct override — the compared binaries genuinely differ, which is the
guard's own binary-hash test.) Warning-clean MSVC build (CI is warnings-as-
errors). This clears the stage-1 round-trip's Cseq blocker; the survey's
secondary stage-1 prerequisite — VM diagnostics rebuilding raw source pointers
rather than storing offsets — remains open.

## Suite stage 0 — the ParseContext fold (2026-07-13)

The stage-0 sub-step the kickoff survey flagged as the *riskiest*, not the
safest: its ~550-site diff (271 `Common::` references + 280 `ReadFixLen`/
`ReadVarLen` calls) lands almost entirely on surfaces the default corpus A/B
never exercises — `-w` text, `Assert`/`Error` and exception text, multi-input
runs. Executed behind the diagnostics-goldens guard built for exactly this diff
(session 2), in three verified commits, each passing the full gate (warning-clean
MSVC build + 17-surface goldens byte-identical + 82-archive / 257,125-file corpus
A/B byte-identical with identical stdout/stderr, exit 0). The whole fold is
output-identical by construction; the goldens and the A/B confirmed it at every
boundary.

- **Commit 1 (`62582a9`) — the reference facade.** Introduced `struct
  ParseContext` holding the six mutable members of the parse state
  (`ShowWarnings`, `FileNames`, `Offsets`, `Buffers`, `Log`, `Notices`) and one
  process-lifetime instance `gParseContext`; turned `Common`'s six statics into
  references bound to that instance (instance defined before the bindings in the
  same TU, so single-TU static-init order guarantees construction-before-bind).
  Zero call sites touched — byte-identical by construction.
- **Commit 2 (`55674ab`) — helpers onto the context.** Moved the real bodies of
  the parse helpers (the `Assert`/`Error` templates, `Warning`, `FlushNotices`,
  `Push`/`Pop`/`Reset`, `RequireOpen`, `CheckBounds`, `Analyse`, `Dump`,
  `ReadFixLen`/`ReadVarLen`) onto `ParseContext`; `TypedName`, being
  context-free, became a plain free function. The `Common::` facade methods and
  the free read functions kept their signatures and forwarded to
  `gParseContext`, so all ~550 call sites stayed byte-identical. This isolated
  the one genuine byte-risk in the fold — relocating the diagnostic emission
  code — behind a zero-call-site change, verified in isolation, so the next
  commit's large call-site swap was a pure rename over a proven-identical base.
- **Commit 3 (this commit) — thread and delete.** Gave each format class a
  `ParseContext& Ctx` member (first member, initialised first, so no `-Wreorder`
  under warnings-as-errors) and a constructor parameter mirroring the existing
  `Options` injection; swapped every `Common::X` → `Ctx.X` and `ReadFixLen`/
  `ReadVarLen` → `Ctx.ReadFixLen`/`Ctx.ReadVarLen`. `Cseq`'s four file-static
  helpers (`emitCtrl`, `emitProgram`, `clampCtrl`, `ReadArgs`) took a
  `ParseContext&` first parameter threaded from `Cseq::Convert`; `combinePan` and
  `collectEntryTracks` are context-free and were left alone. `main` now creates
  one `ParseContext` and threads it (`Csar` → `Cgrp` → `Cbnk`/`Cwar`/`Cwav`/
  `Cseq`), with `-w`, `Reset` and `FlushNotices` moving onto it. The `Common`
  struct, the free `ReadFixLen`/`ReadVarLen`, `gParseContext` and every forwarder
  were deleted; the compiler's clean rebuild proves no call site was missed. The
  context's lifetime still spans the whole run, so cross-input behaviour — the
  pinned byte surface the survey enumerated (the multi-input `.log` bleed, the
  top-of-stack attribution on the Csar/Cgrp paths, the leaked `cerr` format
  flags) — is reproduced exactly, not cleaned up. Per-input scoping, which fixes
  the `.log` bleed and *changes* output, is the deliberate next commit and is now
  a localized change rather than a global one.

Execution notes for the record: each commit was gated by the goldens after every
rebuild and the corpus A/B before committing (dirty tree, baseline the parent
commit). Commit 3's class-by-class threading was done in the working tree with a
build + goldens checkpoint after each class (the `Common::` facade kept everything
compiling until the final delete step), then committed as one unit with a single
A/B — every intermediate working-tree state was byte-identical by construction
(one shared context object), so the risk was compile-correctness, which the fast
build loop caught, not output bytes. No latent behaviour was changed; two
pre-existing hazards the survey already filed under Known bugs (the multi-input
`.log` bleed and the group-path `-w` position nondeterminism) are untouched and
now cheaper to fix.

## Suite stage 0 — per-input ParseContext scoping (2026-07-13)

The deliberate, output-changing commit the fold intentionally deferred, and the
change that made it a localized one. `main` created a single `ParseContext`
spanning the whole run, so in `caesar a.bcsar b.bcsar` the analysis `Log`
accumulated across both inputs and was cleared only on the exception path (via
`Reset()`); `a`'s rows therefore survived into `b`'s `Dump`, and `b.log` was
`a`'s rows *followed by* `b`'s. (The per-input dropped/approximated `Notices`
summary never bled — `FlushNotices` already clears it per input.)

**Mechanism.** The `ParseContext` declaration moved *inside* the per-input
branch of the argv loop, so each top-level input constructs a fresh context and
discards it at the end of its iteration. `-w` is still parsed positionally in
that same loop, so it is accumulated into a `bool showWarnings` and each
per-input context is initialised from it — positional semantics unchanged (it
applies only to inputs after it on the command line). The exception-path
`Reset()` call, and the `Reset()` method itself, were removed: its sole purpose
was cross-input cleanup ("so a later input is not blamed on a stale filename"),
which per-input construction now provides structurally — leaving it would have
been dead code carrying a now-false comment. Untouched by design: the leaked
`cerr` format flags (hex/uppercase/fill), which live on the stream rather than
the context and so still carry across inputs, and the shared process exit code.

**The honest new semantics, stated plainly.** A multi-input run is now exactly N
independent single-input runs (modulo the two shared-stream facts above). With a
fresh context per input, an earlier input's soft-fail (`Extract` returning
false) or any residual diagnostic stack frames can no longer influence a later
input's `.log`, notice attribution, or warning positions. This is the intended
change, not a side effect.

**Verification.**
- Warning-clean MSVC Release build (CI is warnings-as-errors).
- Corpus A/B (`tools/ab-verify`, dirty tree, baseline the fold commit
  `9c72def`): **82 archives, 257,125 output files byte-identical, stdout/stderr
  identical, exit 0.** `ab-verify` runs one input per process, so the bleed
  never manifests there — its role here is to prove single-input behaviour is
  untouched, which it is.
- Diagnostics goldens (`tools/diag-goldens`): before recapture, **exit 1 with a
  single differing surface — `multi-bleed` `logs` — and nothing else** (its
  `stderr`/`stdout`/`exit` and all 16 other surfaces byte-identical). Side-by-
  side inspection confirmed the diff is precisely the intended one: the a-side
  `caravel.log` is byte-identical (177 rows), and the b-side `pksnd.log` dropped
  from 303 body rows (`caravel`'s entire 177-row log prepended to `pksnd`'s 126)
  to 126 rows — `pksnd`'s own, zero `caravel` rows. Recaptured
  (`-Capture -Force`) and re-compared → **exit 0, all 17 surfaces identical.**
- Manual two-archive end-to-end: `caravel` + `pksnd` in one process (`-o` into a
  scratch dir) versus each run alone. The multi-run `pksnd.log` is **byte-
  identical** to a lone `pksnd` run (0 `caravel` rows); the multi-run
  `caravel.log` is identical to a lone `caravel` run (same 5,884 bytes; only the
  `-o` output-base path segment differs, as it must).

Nothing relied on the cross-input lifetime except `Reset()` (removed). The
survey's twin filing, the `-w` positional-position nondeterminism, was *not*
fixed here: it is a heap-layout bug (positions subtracted across unrelated
allocations), independent of context lifetime, and now stands as its own Known-
bugs entry with the corrected broader scope (any wave/bank-decode warning, not
only group-resident conversions).

## Suite stage 0 — the per-file split, tranche 1: Cwar + Cwav span construction (2026-07-13)

The first tranche of the per-file parser/exporter split (step 3), which the
kickoff survey widened to also retire the *second* disk round-trip family the
plan never named: `Csar`/`Cgrp` write every embedded child (`.bcwar`/`.bcwav`/…)
to disk as user output and then immediately re-opened it through the child's
file-path constructor (open → `tellg` → `new` buffer → `read` → `close`). This
tranche gives the two easiest classes — `Cwar`, then `Cwav`, the settled order
by measured difficulty — a **span-based** construction path: the parent hands the
child its bytes directly (full output name + pointer + length into the parent's
already-loaded buffer), so the child no longer re-reads the file it was just
written from. The disk **write** stays untouched — the extracted `.bcwar`/
`.bcwav` files (and `Cwav`'s decoded `.wav`) are the tool's output. One class per
commit, each passing the full gate. The `FileName` member stays the full output
path in both classes (it composes the child-write directory for `Cwar` and the
`.bcwav`→`.wav` output name for `Cwav`), and the `Push` echo keeps deriving the
bare filename from it, so the stdout name stream is untouched.

**Borrow vs copy — decided per construction site by proven lifetime, not by
class.** Borrowing the parent's span (rather than copying) preserves the
diagnostic position arithmetic exactly (`pos − Offsets.top()` is relative, so it
is identical whether the base is a heap copy or a window into the parent) and
costs zero extra memory, but it is only sound if the parent buffer outlives the
child. The three sites split two ways:

- **`Cwav` (sole site, `Cwar::Extract`) — borrow.** Each `Cwav` is stored in
  `Cwar::Cwavs` and `~Cwar` deletes every `Cwav` *before* releasing its own
  `Data`, so the parent span outlives the child unconditionally — including when
  that `Data` is itself a borrowed window (the borrow chains safely because the
  destruction order is child-before-parent at every link). `Cwav::Data` is now
  always borrowed and the destructor never frees it. (Confirmed harmless beyond
  parse: `Cbnk` reads decoded `Channels`/`SampleMode`/`ChanCount`/`Converted`
  off the live `Cwav`, never `Cwav::Data`, so the borrowed span is dereferenced
  only during `Convert`, synchronously, while the parent buffer is alive.)
- **`Cwar` @ `Csar` (`Cwars[id]`) — borrow.** The `Cwar` lives in `Csar`'s own
  `Cwars` map and `~Csar` deletes each `Cwar` before freeing `Csar::Data`, so the
  parent outlives the child. `ownsData = false`.
- **`Cwar` @ `Cgrp` (`(*Cwars)[id]`) — owned copy.** This is the one site where
  borrow is unsafe: the group-resident `Cwar` is inserted into the
  **archive-lifetime shared** `Cwars` map (owned by `Csar`, read later by
  `Cbnk`), but it is built from the **stack-local** `Cgrp`'s `Data`, which is
  freed when that `Cgrp` is destroyed at the end of `Csar`'s group loop — so the
  child outlives the buffer it was built from. `ownsData = true` takes a private
  copy; `~Cwar` frees `Data` only when owned. (The copy is a `std::copy` of the
  encoded `.bcwar` bytes, smaller than the decoded PCM already retained by the
  in-memory handoff.) Correctness beats the copy: even though today the group
  `Cwar`'s `Data` is dereferenced only inside `Cgrp::Extract` (while the buffer is
  still alive) and so a borrow would not *currently* fault, leaving a dangling
  `Data` pointer in a long-lived object is exactly the latent trap the next
  tranche (Cgrp/Cbnk) would trip on, so it is copied now.

**Error path.** The file-path constructor's `RequireOpen` throw ("could not open
or read file (missing, empty, or unreadable): …") fired only if the just-written
file could not be re-read — an I/O case the corpus never exercises — but it *also*
covered a zero-length re-read (`length <= 0`). The span path reproduces that
second, reachable-in-principle condition with an explicit
`Ctx.RequireOpen(true, Length, FileName)` (stream-ok true, so only the
`length <= 0` branch can fire), reusing the identical error text and the full
output path, and placed **before** the `Push` echo exactly as the old order was —
so a degenerate empty embedded child throws before echoing its name, keeping the
stdout stream byte-identical. Not observed on the corpus.

**File-path constructors removed.** After the migration no caller of either class
uses the old `(const char*, ParseContext&)` constructor (the only sites were the
three migrated here), so both were deleted; the compiler's clean build confirms
no site was missed.

**One disclosed, corpus-invisible edge in the bounds net.** A borrowed child now
registers its `CheckBounds` range as a *sub-range* of the parent's still-registered
range, where the old re-read gave the child an independent heap buffer. Because
`CheckBounds` scans `Buffers` top-down and the child range is pushed last, every
in-bounds read matches the child range first and behaves identically. The only
divergence is a read whose `pos` lands entirely **past the child's declared
length**: the old isolated buffer threw "a file offset points outside the loaded
data"; the borrowed sub-range falls through to the parent range and, if `pos` is
within the parent, returns OK. This can only happen on a malformed/truncated
embedded file (a well-formed child never addresses past its own length), so it is
absent from the whole A/B corpus — and the A/B itself is the guard: any corpus
file that hit it would flip old-throw to new-succeed and show as a diff. It did
not. Flagged here as the inherent flip-side of borrowing; if it ever matters, the
fix is to copy that path too.

**Per-commit verification (each commit passed all three gates).**

- **Commit 1 — `Cwar` (`21e2e8c`).** Signature `Cwar(const std::string&, uint8_t*
  data, std::streamoff length, bool ownsData, ParseContext&)`; `Csar` borrows,
  `Cgrp` owns; `Cwav` construction inside `Cwar::Extract` left on the old path
  this commit. Warning-clean MSVC Release build; diag-goldens **17/17 surfaces
  byte-identical** (exit 0); corpus A/B (dirty tree, baseline `HEAD` = `ba4566b`)
  **82 archives / 257,125 files byte-identical, stdout/stderr identical, exit 0**
  (baseline extract 84 s, new 71 s).
- **Commit 2 — `Cwav` (this commit).** Signature `Cwav(const std::string&,
  uint8_t* data, std::streamoff length, ParseContext&)` (borrow-only); the sole
  site in `Cwar::Extract` migrated; tranche docs. Warning-clean build;
  diag-goldens **17/17 byte-identical** (exit 0); corpus A/B (baseline `HEAD` =
  `21e2e8c`, the `Cwar` commit) **82 archives / 257,125 files byte-identical,
  stdout/stderr identical, exit 0** (baseline 82 s, new 69 s).

Runtime effect, observed not formally measured: dropping the per-child re-read
makes extraction modestly faster (the A/B's own new-vs-baseline extract times ran
~13 s / ~16 % quicker on the 82-archive corpus, though that A/B also rebuilds and
caches so it is a soft signal, not a benchmark). No memory change of note — the
only new allocation is the group-resident `Cwar` copy (encoded bytes, rare path).

**For the next tranche's executor (Cgrp, then Cbnk).** The Cgrp→Cbnk→Csar→Cseq
order continues. Two things this tranche surfaced that bear on Cgrp/Cbnk:
(1) `Cgrp` is the lifetime-hazard class — it is a stack-local in `Csar::Extract`
that populates the *archive-lifetime shared* `Cwars` map and defers its `Cbnk`
conversions (constructs `Cbnk` heap objects into `Cgrp::Cbnks` during the file
loop, converts them all later in the same `Extract`), so any child a migrated
`Cgrp` hands a borrowed span must have the same own-vs-borrow analysis done
against `Cgrp::Data`'s stack lifetime, not assumed safe. (2) The group `.bcbnk`/
`.bcseq`/`.bcgrp` writes in `Cgrp::Extract` are the direct analogues of the
`.bcwar` write migrated here (same `pos += 8; len = read; pos -= 16; write(pos,
len)` shape), so the same span hand-off applies — and `Cbnk`/`Cseq` are
constructed there too, which is why their migrations are entangled with `Cgrp`'s.
The pre-existing `Cgrp` map-insert-by-assignment WARC-id leak (Known bugs) is
untouched and now also copies on the group path, but the leak is the overwrite,
not the copy.

## Suite stage 0 — the per-file split, tranche 2: Cbnk + Cseq + Cgrp span construction (2026-07-13)

The second and final tranche of the embedded-child per-file split (step 3),
finishing what tranche 1 (`Cwar`/`Cwav`) began: the three remaining classes the
parent writes to disk and then re-opened through a file-path constructor —
`Cbnk`, `Cseq`, and the group `Cgrp` — now take a **span** (full output name +
pointer + length into the parent's already-loaded buffer) instead of re-reading
the file they were just written from. The disk **write** stays untouched (the
extracted `.bcbnk`/`.bcseq`/`.bcgrp` are user output); only the re-read goes.
With this tranche the "children no longer re-read the file they were just
written from" line item is **complete** — every embedded child (`Cwar`, `Cwav`,
`Cbnk`, `Cseq`, `Cgrp`) is span-constructed; the only file reader left is the
root `Csar`, which opens the actual CLI input, not a child it wrote (so it is
correctly *not* migrated, despite an earlier note listing it in the order).
`FileName` stays the full output path in all three classes (it composes the
`.sf2`/`.mid` output name and, for the group, the archive extract directory),
and the `Push` echo keeps deriving the bare filename from it, so the stdout name
stream is untouched.

**Every site in this tranche borrows — no owned copy is needed anywhere.** The
one owned copy in the entire split remains the group-resident `Cwar` from
tranche 1 (it enters the archive-lifetime shared `Cwars` map yet is built from
the stack-local `Cgrp` buffer). None of this tranche's children escape into a
longer-lived container, so each is provably outlived by its parent's buffer:

- **`Cbnk` @ `Csar` (`Csar.cpp`, stack-local `cbnk`) — borrow.** Constructed
  from `[pos, pos + cbnkLength)` into `Csar::Data`, converted immediately, and
  destroyed at the end of the loop body while `Csar::Data` is alive.
- **`Cbnk` @ `Cgrp` (`Cgrp::Cbnks`, heap) — borrow.** This is the site the
  tranche-1 handoff flagged as the hazard to re-check: `Cgrp` *defers* its bank
  conversions (it pushes `new Cbnk` objects into `Cgrp::Cbnks` during the file
  loop and calls `Convert` on them all later in the same `Cgrp::Extract`). The
  borrow is nonetheless safe because a `Cbnk` never leaves `Cgrp::Cbnks`, and
  `~Cgrp` deletes every `Cbnk` (and `Cseq`) *before* releasing its own `Data`,
  so `Cgrp::Data` outlives each child for its whole lifetime — deferred
  conversion included. (Unlike the group `Cwar`, which *does* outlive the buffer
  by entering the shared map; that is why the `Cwar` copies and the `Cbnk` does
  not.)
- **`Cseq` @ `Csar` (`Csar.cpp`, stack-local `cseq`) — borrow.** From
  `[pos, pos + cseqLength)` into `Csar::Data`; `Convert(startOffset)` runs
  immediately, then the object is destroyed while `Csar::Data` lives.
  `startOffset` addresses *inside* the child's own span (it is relative to the
  sequence's `DATA+8`), so it is entirely unaffected by whether the bytes came
  from a fresh read or a borrowed window.
- **`Cseq` @ `Cgrp` (`Cgrp::Cseqs`, heap) — borrow.** Same deferred-conversion
  structure as the group `Cbnk`; `~Cgrp` frees `Cseqs` before `Data`, so the
  borrow outlives the deferral.
- **`Cgrp` @ `Csar` (`Csar.cpp`, stack-local `cgrp`) — borrow.** From
  `[pos, pos + cgrpLength)` into `Csar::Data`; `Extract()` runs immediately and
  the group is destroyed at the end of the loop body while `Csar::Data` is
  alive. Because `Cgrp::Data` is now itself a window into `Csar::Data`, the
  group's own borrowing children (`Cbnk`/`Cseq`) transitively borrow into
  `Csar::Data` — a two-link borrow chain that holds because destruction is
  child-before-parent at every link (`~Cgrp` frees the children, then the
  stack-local group unwinds, all before `~Csar` frees `Csar::Data`). Migrating
  `Cgrp` last made this whole chain provable inside one commit.

**Construction-site census (what actually exists).** Exactly five sites, all
found and migrated: `Cbnk` ×2 (`Csar.cpp` direct, `Cgrp.cpp` group), `Cseq` ×2
(same two parents), `Cgrp` ×1 (`Csar.cpp` only). **No nested-group path
exists** — `Cgrp::Extract`'s file loop handles only `CWAR`/`CBNK`/`CSEQ`/`CWSD`
records; there is no `CGRP`-inside-`CGRP` case and no other `Cgrp` constructor
call anywhere, so the earlier "check for nested groups" is settled as "none."
The order chosen was `Cbnk → Cseq → Cgrp` (a deliberate reorder of the handoff's
`Cbnk → Cseq → Cgrp` suggestion kept, and of the older `Cgrp`-first note
dropped): doing the two leaf children first means the final `Cgrp` commit could
state the complete `Csar::Data → Cgrp window → child span` borrow chain in one
place, rather than leaving a transient commit where a migrated group borrows
into `Csar::Data` while still handing file-reading children their bytes.

**Error path.** Each span constructor reproduces the old file-path
constructor's zero-length rejection with an explicit
`Ctx.RequireOpen(true, Length, FileName)` (stream-ok `true`, so only the
`length <= 0` branch can fire), reusing the identical error text and full output
path, placed **before** the `Push` echo exactly as the old order was — so a
degenerate empty embedded child throws before echoing its name and the stdout
stream stays byte-identical. Not observed on the corpus.

**File-path constructors removed; one dead include dropped.** After migration no
caller uses the old `(const char*, …)` constructors — the only sites were the
five migrated here — so all three were deleted (the clean build confirms none
was missed). `Cseq.cpp`'s `<fstream>` include went with it (the removed
`ifstream` was its only user; `Cseq` writes MIDI through libsmfc's `FILE*`, not
`fstream`). `Cbnk.cpp` and `Cgrp.cpp` keep `<fstream>` — they still write SF2 /
the embedded `.bcbnk`/`.bcseq`/`.bcgrp` output respectively.

**Bounds net.** The disclosed tranche-1 edge (a borrowed child's `CheckBounds`
sub-range can let a read past the child's declared length fall through to the
parent range on malformed input) now also covers `Cbnk`/`Cseq`/`Cgrp`, which are
all borrows. The Known-bugs entry's class list was extended accordingly; the
mechanism is identical and corpus-invisible (the A/B would flip old-throw to
new-succeed on any real file that hit it — it did not), so no new filing.

**Per-commit verification (each commit passed all three gates).**

- **Commit 1 — `Cbnk` (`e05ce0f`).** Signature `Cbnk(const std::string&,
  uint8_t* data, std::streamoff length, std::map<int, Cwar*>*, const Options&,
  ParseContext&)` (borrow-only); both sites (`Csar.cpp`, `Cgrp.cpp`) migrated.
  Warning-clean MSVC Release build; diag-goldens **17/17 byte-identical**
  (exit 0); corpus A/B (dirty tree, baseline `HEAD` = `df89578`) **82 archives /
  257,125 files byte-identical, stdout/stderr identical, exit 0** (baseline
  extract 85 s, new 69 s).
- **Commit 2 — `Cseq` (`1e4e910`).** Signature `Cseq(const std::string&,
  uint8_t* data, std::streamoff length, ParseContext&)` (borrow-only); both
  sites migrated; dead `<fstream>` dropped. Warning-clean build; diag-goldens
  **17/17 byte-identical** (exit 0); corpus A/B (baseline `HEAD` = `e05ce0f`)
  **82 archives / 257,125 files byte-identical, stdout/stderr identical,
  exit 0** (new 69 s).
- **Commit 3 — `Cgrp` (this commit).** Signature `Cgrp(const std::string&,
  uint8_t* data, std::streamoff length, std::map<int, Cwar*>*, const std::map<int,
  bool>&, const std::map<int, std::string>&, const Options&, ParseContext&)`
  (borrow-only); the sole site (`Csar.cpp`) migrated; tranche docs. Warning-clean
  build; diag-goldens **17/17 byte-identical** (exit 0); corpus A/B (baseline
  `HEAD` = `1e4e910`) **82 archives / 257,125 files byte-identical,
  stdout/stderr identical, exit 0** (new 70 s) — this A/B exercises the group
  path (embedded-group archives such as `ctr_dash`), so the full two-link borrow
  chain is corpus-verified.

**For the model/exporter-split executor (the next step).** The whole embedded
re-read family is gone; every child parser is handed its bytes as a borrowed (or,
for the one group `Cwar`, owned) `Data` span, and `FileName` is now purely an
*output* path (the child-write directory / `.sf2`/`.mid`/`.wav` name), never an
input handle. Things that bear on promoting the parse structs to a lossless
model: (1) each class's `Data` pointer is the read cursor's backing store —
splitting the reader from the emitter must keep the parsed model's lifetime
inside the parent buffer's lifetime, or copy at the model boundary (the same
borrow-vs-own analysis, one level up). (2) `Cgrp` defers `Cbnk`/`Cseq`
conversion within `Extract`; a reader/emitter split should preserve that a
group's children are fully *parsed* before any is *emitted* if it relies on the
deferral (today it does not depend on cross-child state, but the shared `Cwars`
map is populated across the file loop, so bank emission already assumes all wave
archives are present). (3) The stale top-of-stack `-w AT POSITION` attribution on
group paths (Known bugs, heap-layout nondeterministic) is untouched and still
rides the shared `Offsets` stack — a per-model offset base is the real fix and
overlaps the stage-1 drop-the-buffer work.

## Suite stage 0 — the model/exporter-split blueprint (2026-07-13 survey)

Read-only survey run after the span-construction tranches, producing the
execution plan for step 3's second half (promote the half-models to lossless;
split parse-to-model from emit-from-model) and the stage-1 groundwork map.

**The two framing facts.** Diagnostics are two-tier: `Warning` tallies
`Notices` unconditionally but prints positional lines only under `-w`, and
`FlushNotices` prints the summary *sorted by category* — so under the default
surface, warning ordering is irrelevant; only the sorted summary, stdout
echoes, `.log`, and output bytes are pinned. And `.log` is already deferred
(every `Analyse` is parse-phase; `Dump` fires once at the end of
`Csar::Extract`), so a split that preserves parse order cannot disturb it.

**The headline: no output-file blocker exists.** SF2 (sf2cute sorts
generators), WAV (linear from PCM), and MIDI (libsmfc's stable time-sort;
equal-tick insertion order is fully determined by the model + walk) are all
pure functions of the model plus deterministic writers. The genuinely
un-replayable surfaces are diagnostic/progress only: (1) **the parser performs
stdout I/O** — `Push` echoes fire from every child constructor during parse,
so the "parsers do no I/O" rule needs an explicit exemption for progress
echoes (or a thin driver visiting nodes in identical depth-first order);
(2) **`-w` positional stderr is emit-order-dependent** — a *global*
parse-all-then-emit-all would interleave differently than today's per-file
parse-then-emit, so **the phase boundary stays per-file, never global**;
(3) the `cerr` format-flag leakage means diagnostic *calls* must not reorder
relative to `FlushNotices`.

**Lossless-model gaps per class** (full field lists in the survey report,
summarized): Csar has no persistent record tree at all (everything is
`Extract`-local); the player (0x2102) and set (0x2104) tables are never
parsed and become opaque spans; four header words are read-and-discarded and
several INFO words are `Analyse`-logged then dropped. Cgrp's INFX chunk is
located but never parsed (opaque span). Cwar is the thinnest (offset table +
blob section). **Cwav is the largest gap**: after `Convert`, only the
SF2-path fields survive — `codec`, the per-channel `SampOffset`/`AdpcmType`/
DSP coefficients/contexts, and the raw DATA payload are all discarded, and
decoded PCM cannot be re-encoded losslessly, so round-trip needs the raw DATA
span retained (or the explicit decision that BCWAV rides as an archive-level
opaque blob — stage 1's list is BCSEQ/BCBNK/BCSAR). Cbnk's `CbnkCwav` is a
parse/emit boundary violation: the parser fills it by reaching into live
`Cwav` objects, and the SF2 build still reads `->SampleMode` live — the raw
record is just two dwords, so the model must shrink to the raw ref and
resolution must move into the exporter (taking the per-sample `<id>.wav`
stdout echo with it). Cseq's model is the most complete (the Rnd blocker
already resolved); what remains is `cseqVersion`, storing each command's own
source offset + `dataOffset`, and canonical re-encoding rules for suffix
prefix order and VarLen args.

**The Cseq offset prerequisite = the open `-w` nondeterminism bug.** The emit
walk reconstructs `here = Data + dataOffset + 8 + i->first` (Cseq.cpp:913 and
three siblings) for ~40 warning sites — position-by-pointer-subtraction
against the shared stack top, the same defect behind the heap-nondeterministic
`-w` positions. The fix (offset-taking `Warning` overload + stored command
offsets) unblocks stage-1 drop-the-buffer AND makes `-w` deterministic in one
commit — an intentional `-w` golden change, re-pinned via `-Capture -Force`.

**Execution order (one commit each, per-file phase boundary, full gate):**
1. **Cwav** — retain raw DATA + channel/DSP context + `codec`; extract the
   WAV writer from the decoder. Leaf; strongest default-on byte signal.
2. **Cwar** — model = cwav table + FILE span; exporter = dump + recurse.
3. **Cbnk** — decouple parser from live Cwav (raw refs + `SampleMode` in the
   model; resolution + echo into the SF2 exporter; retain the dropped words).
4. **Cseq** — stored offsets + offset-based Warning + extract the emit walk;
   the isolated intentional `-w` golden change.
5. **Csar + Cgrp** — persistent archive record tree with opaque spans; the
   stage-1 whole-archive offset/size recomputation lives here. Preserve
   depth-first construction order and `Dump`-last.

Stage-1 handoff: after these five, the round-trip serializer is a new
model→bytes exporter per format; the recompute set (every offset/size table)
vs copy-through set (strings, locations, blobs, ADPCM payloads) is enumerated
per format in the survey; inter-record alignment padding is modeled nowhere
today and must be reproduced by rule or stored as opaque gap-spans.

## Suite stage 0 — model/exporter split, commit 1: Cwav (2026-07-14)

First of the blueprint's five per-class splits. `Cwav::Convert` used to decode
the INFO/DATA sections and write the `.wav` in one pass, discarding everything
but the SF2-path fields after the walk. It is now two members: **`Parse`** (INFO
walk + PCM decode into the object, no file output) and **`ExportWav`** (the RIFF
+ optional `smpl` writer, reading only model fields). The wave archive
(`Cwar.cpp`) invokes them back to back per file — `if (!Parse()) return false;`
then `ExportWav();` — so the parse-failure `return false` and the I/O-failure
throw keep their exact original positions and the whole observable surface (the
`.wav` bytes, the write-failure message, the stdout echo emitted at construction,
the IMA-ADPCM notice, and every `Assert`/`Error` text and order) is unchanged.
`Convert` was the only public entry and its sole caller was this one site, so the
rename is coherent, not a compatibility break.

**What the model now retains** (previously function-local and dropped): the
`Codec`; the per-channel records (`ChannelInfo`, one `CwavChan` each) carrying
`SampOffset`/`AdpcmType`/`AdpcmOffset`, the 16 `DspCoeffs`, and both `DspContext`
records; the raw DATA-section span as `DataSpanOffset`/`DataSpanLength` (a window
into `Data`, **no bytes copied**); and the three previously read-and-discarded
header words — `Version` (cwavVersion), `UnalignedLoopStart`, and the DATA length
(kept as `DataSpanLength`). The pre-existing SF2-path fields (`SampleMode`,
`ChanCount`, `SampleRate`, `LoopStart`, `LoopEnd`, decoded `Channels`,
`Converted`) are unchanged and are what `Cbnk` still reads live.

**Offset-vs-pointer choice: converted outright, no parallel pointers.** The old
`CwavChan` held three raw `uint8_t*` fields (`Offset`, `SampOffset`,
`AdpcmOffset`). As retained state those became `uint32_t` **offsets relative to
the span base (`Data`)** — `InfoOffset`/`SampOffset`/`AdpcmOffset` — and parse
reconstructs each read cursor as `Data + <offset>`. This adds **no new
raw-pointer state** to the model (the blueprint's stage-1-drop-the-buffer rule)
and is arithmetically identical to the old pointers: each stored offset is the
exact value the old `Data + …` expression added, so every `Assert` still sees the
same `pos`. Decoded PCM is written straight into `Channels[i]` during Parse
(via `Channels.assign(chanCount, {})`) rather than into a throwaway
`PcmSamples` per channel and moved at the end, so the decoded bytes are stored
**once**, not doubled.

**Memory impact.** The retained per-channel metadata is tiny (~40 bytes/channel:
three offsets + 16 `int16_t` coeffs + two 5-byte contexts) and the raw DATA
payload is recorded as **offset+length only — the parent `Cwar` buffer already
holds those bytes, so nothing is copied**. Net growth over the prior in-memory
handoff is negligible; the large `Channels` PCM buffer is the same one that
already existed.

**Stage-1 note.** The raw DATA span is borrowed from the parent `Cwar` buffer
(freed after this child), so offset+length resolves for the object's whole life
today. When stage 1 drops the source buffer, `Cwav` needs an explicit
copy-or-keep decision for `[DataSpanOffset, DataSpanOffset + DataSpanLength)` —
flagged in the header comment beside the field.

**Verification (full gate, all green).** Warning-clean MSVC Release build (3
compilers' `-Werror` discipline honoured; `std::move` no longer needed on the
decode path). Diagnostics goldens **17/17 byte-identical** (exit 0). Corpus A/B
(dirty tree, baseline `HEAD` = `89a58d4`) **82 archives / 257,125 files
byte-identical, stdout/stderr identical, exit 0** (baseline 84 s, new 85 s) — the
`.wav` bytes are the strongest default-on signal for exactly this change.

**For commit 2 (`Cwar`) and commit 3 (`Cbnk`).** `Cwav` exposes `Parse()` (bool)
and `ExportWav()` (void, throws on write failure) separately now; `Convert()` is
gone. When `Cwar` splits its own parse/emit (commit 2), the natural seam is to
call `cwav->Parse()` in `Cwar`'s parse phase and `cwav->ExportWav()` in its emit
phase — but keep them per-file back to back until then, because a global
parse-all-then-emit-all would reorder `-w` stderr. `Cbnk` (commit 3) still reads
`Converted`/`ChanCount`/`SampleRate`/`Channels`/`SampleMode`/`LoopStart`/
`LoopEnd` off the live `Cwav`; those field names and semantics are untouched, so
commit 3 can migrate `CbnkCwav` without touching `Cwav`. `Converted` is now set
at the end of `Parse` (decode succeeded) rather than after the write; on the only
path where that differs — a write-failure throw — the process is already
unwinding fatally, so it is unobservable and the A/B confirms it.

## Suite stage 0 — model/exporter split, commits 2–3: Cwar + Cbnk (2026-07-14)

The blueprint's next two per-class splits. Commit 2 (`14fb9b5`) is the small one
(`Cwar`); commit 3 is the boundary-violation fix (`Cbnk`). Both are
output-identical; both cleared the full gate. Commit order was Cwar → Cbnk
because Cwar is the leaf-of-the-two and Cbnk depends on `Cwar::Cwavs` staying
exactly as before.

**Commit 2 — Cwar: model = cwav table + FILE span.** `Cwar::Extract` did two
jobs in one method: parse the CWAR/INFO/FILE headers, then in a second loop write
each `.bcwav` blob and drive the child `Cwav`'s `Parse`/`ExportWav`. It is now
`Parse` (headers → model) and `Export` (dump + recurse), with `Csar`/`Cgrp`
calling them back to back per wave archive. The retained model gained three
members: `Version` (the previously `[[maybe_unused]]` `cwarVersion`),
`FileSpanOffset`/`FileSpanLength` (the FILE section as an offset+length window
into `Data`), and `CwavRecords` (the INFO cwav table, previously the
function-local `vector<CwarCwav> cwavs`). `CwarCwav::Offset` changed from a raw
`uint8_t*` to a **span-relative `uint32_t`** (against `Data`), matching commit
1's convention — the record carries no raw-pointer state for the stage-1 buffer
drop. `Export` reconstructs `Data + Offset`, which is arithmetically the exact
value the old `Data + fileOffset + 8 + …` pointer held, so every
`CheckBounds`/blob-write/child-construct sees the same address and the `.bcwav`
bytes, stdout echoes, and diagnostics are unchanged. The per-file interleave
(blob write → child echo → child `Parse` → child `ExportWav`) is preserved inside
the one `Export` loop — never hoisted into two loops — so the stdout echo order
is byte-for-byte what it was.

**Commit 3 — Cbnk: the parser stops reaching into live Cwav objects.** The
violation the blueprint flagged: the CWAV-table walk (parse) filled `CbnkCwav`
with exporter-resolved data (`ChanCount`, `SampleRate`, `LeftSamples`,
`RightSamples`, `Loop`, `LoopStart`, `LoopEnd`) by dereferencing live `Cwav`
objects through the `Cwars` map, and emitted the per-sample `<id>.wav` stdout
echo there via a balanced empty-range `Push`/`Pop`. Restructure:
  - **`CbnkCwav` shrank to the raw record** — `{ Cwar, Id, Key }` (war id,
    sample id, and the note's root key, filled by the instrument walk). The seven
    resolved fields are gone from the model.
  - **Live-`Cwav` resolution moved into the SF2 sample-creation loop** (the
    exporter): the positional wave-archive lookup, the missing/absent/unconverted
    **guard-throw**, the `<id>.wav` **echo**, the PCM read (mono / stereo / the
    >2-channel frame-interleave reproduction), and the odd-`SampleMode` loop-point
    recovery all now run there, into locals, feeding `NewSample` (with
    `std::move` of the decoded PCM, since `SFSample`'s ctor takes the vector by
    value). The instrument-zone build reads `ChanCount` from the same live `Cwav`
    it already resolves for `SampleMode`, rather than from the (now-absent) model
    field.
  - **The logged-then-dropped note words are retained as typed `CbnkNote`
    fields** — `Word08`, `Word0C`, the 0x6001 quartet
    (`Word6001_10/14/18/1C`), the `Flags` word at 0x14, `Word28`, and the ADSHR
    `DataRef2C/30/34` chain. Each is read into a local, then `Analyse`d (the
    `.log` calls are byte-unchanged — same read order, same value), then stored.
    They are round-trip state, unused by today's exporter.

**The echo-relocation verification story (the one risk in commit 3).** Moving the
`<id>.wav` echo out of the parse walk (before the instrument walk) into the SF2
sample-creation loop (after it) relocates the *only* observable output inside a
single `Cbnk` conversion. Verified byte-safe three ways from the code, then
confirmed by the A/B:
  - **stdout:** `Push` is the only thing that writes stdout (`cout <<
    FileNames.top()`), and the sole `Push` inside `Cbnk::Convert` is this echo
    (Cbnk's own frame is pushed in the *constructor*, not `Convert`). So the echo
    is the only stdout in the whole conversion; relocating it keeps the same
    cwav-index order (0…N−1, skipping `Id ≥ 0xF000` both before and after), and
    with nothing else on stdout to interleave against, the stream is identical.
  - **`.log` (Analyse):** `Analyse` tags each row with `FileNames.top()`. Because
    the `<id>.wav` `Push`/`Pop` is balanced, the instrument walk's `Analyse` rows
    saw the Cbnk frame on top *before* the move (echo already popped) and still
    see it *after* (echo not yet pushed) — identical rows, identical order.
  - **`-w` stderr (Warning):** the substitution warning (out-of-range note→cwav
    ref) and the release-127 warning position via `pos - Offsets.top()`; the
    balanced `Push`/`Pop` means `Offsets.top()` is the Cbnk `Data` at both
    warning sites regardless of where the echo lives. Neither warning moved. The
    corpus A/B reports **CONSOLE (stdout/stderr): identical**, which settles it.
  - One deliberate, unobservable behaviour change: the missing-sample guard-throw
    now fires in the exporter (after the instrument walk) instead of the parse
    walk. On healthy data it never fires (confirmed by the whole-corpus A/B); on
    corrupt data the abort would surface a few parse warnings earlier than before,
    but the process aborts either way and the corpus has no such archive.

**Gate evidence (each commit independently).**
  - *Commit 2 (`14fb9b5`)*: warning-clean MSVC Release build; diagnostics goldens
    **17/17 byte-identical** (exit 0); corpus A/B vs `4dc3c12` (commit 1) **82
    archives / 257,125 files byte-identical, stdout/stderr identical, exit 0**.
  - *Commit 3 (this commit)*: warning-clean MSVC Release build (the `std::move`
    handoffs and the new `<utility>` include compile clean under the three
    compilers' `-Werror` discipline); diagnostics goldens **17/17 byte-identical**
    (exit 0) — the `multi-bleed` fixture runs the F-Zero `caravel` bank, so the
    `<id>.wav` echoes and the note-word `.log` rows are directly pinned; corpus
    A/B vs `14fb9b5` (commit 2) **82 archives / 257,125 files byte-identical,
    stdout/stderr identical, exit 0**.

**For commit 4 (`Cseq`), the executor must know:**
  - The `Cseq` model is already the most complete (the `Rnd` parse/emit split
    resolved the one lossless-model blocker earlier in stage 0). What remains per
    the blueprint: retain `cseqVersion`; store each command's own **source offset
    + `dataOffset`**; and settle canonical re-encoding rules (suffix/prefix order,
    VarLen args).
  - **The stored-offset work is also the fix for the open `-w` heap-nondeterminism
    Known bug.** The emit walk today reconstructs `here = Data + dataOffset + 8 +
    i->first` at ~40 `Warning` sites (Cseq.cpp:913 and three siblings) — a
    position-by-pointer-subtraction against the shared stack top. An
    offset-taking `Warning` overload plus stored command offsets fixes both at
    once. This is the one **intentional, isolated `-w` golden change** in the
    five-commit plan: unlike commits 1–3 (which are golden-identical), commit 4
    will change the `-w` positional goldens and must be re-pinned with
    `diag-goldens -Capture -Force`, with the diff reviewed as expected. The
    default-surface A/B (no `-w`) must stay byte-identical.
  - Keep the phase boundary **per-file, never global** — `Cseq::Convert` splitting
    into parse-then-emit must not let a global parse-all-then-emit-all reorder the
    `-w` stderr across sequences.
  - `Cwar::Parse`/`Export` and `Cwav::Parse`/`ExportWav` are the precedent for the
    method split; `Cseq`'s public entry is `Convert` (single caller sites in
    `Csar`/`Cgrp`, invoked back to back if split).

## Suite stage 0 — model/exporter split, commit 4: Cseq (2026-07-14)

The blueprint's fourth per-class split, and the one it flagged as *the* commit
that would intentionally change the `-w` goldens (because it fixes the open `-w`
heap-nondeterminism Known bug at its root). It splits `Cseq::Convert` into
`Parse`/`Export`, stores each command's source offset on the model, and converts
the emit walk's warning sites to an offset-taking `Warning` overload. **The
headline correction: on this corpus the change is output-identical on *every*
surface, `-w` included — the "intentional golden change" premise did not
materialise, because an empirical whole-corpus scan proved no sequence is
group-resident.** The fix is real and correct, but latent (see below).

**The three strands (all one commit).**

1. *Stored offsets on the model.* `CseqCmd` gains `uint32_t Offset` (its own
   DATA+8-relative source offset — the value the command map is already keyed on,
   now carried on the record so the model is self-locating for stage 1). `Cseq`
   gains `DataOffset` and `Version` (the `cseqVersion` 0x40-block word, formerly
   read-and-discarded), plus the command map itself as a retained member
   (`Commands`). `Parse` fills all of them; nothing else about parse changed
   (parse-phase pointer arithmetic is byte-for-byte the same, so the command map
   and every `Assert`/`Error` are identical).

2. *Offset-based diagnostics.* A new additive overload
   `ParseContext::Warning(uint32_t position, …)` (Common.hpp/.cpp) prints the
   `AT POSITION` value the caller hands it, with **no** `pos - Offsets.top()`
   subtraction — same `hex / setfill('0') / uppercase / setw(8)` formatting, so a
   site that already resolved against its own buffer prints identical bytes
   through either overload. The pointer overload is untouched (other classes'
   attribution quirks stay pinned, per the plan). The three static emit helpers
   (`emitCtrl` / `emitProgram` / `clampCtrl`) took a `uint8_t* pos`; they now take
   a `uint32_t position`.

3. *The parse/emit seam.* `Convert` is gone; `Parse` (headers → command map, no
   I/O, every `Assert`/`Error` fires here) and `Export(startOffset)` (the
   convert-time VM + control-flow interpreter + MIDI writer + `smfWriteFile`) are
   separate members. `Csar` (direct) and `Cgrp` (deferred second loop) call
   `Parse()` then `Export()` back to back per sequence — the per-file phase
   boundary, so `-w` ordering is unchanged. `startOffset` belongs to `Export`
   (the parse phase never used it).

**Every emit-walk `Data` read, and what it became.** The walk had exactly four
reads of the live buffer, all warning-position computations; after the split the
emit phase (`Export`, ~1,570 lines) reads `Data` **nowhere** (grep-verified —
only comments name it), running purely off `Commands` + `DataOffset`:

| Old (Cseq.cpp) | Site | New |
|---|---|---|
| `Ctx.Warning(Data + dataOffset + 8, …)` | start-offset-not-a-boundary | `Ctx.Warning(dataOffset + 8, …)` |
| `Ctx.Warning(Data + dataOffset + 8 + tieCmdOffset, …)` | `finalizeTie` velocity drop | `Ctx.Warning(dataOffset + 8 + tieCmdOffset, …)` |
| `uint8_t* here = Data + dataOffset + 8 + i->first;` | the ~40-site `here` cursor | `uint32_t here = dataOffset + 8 + i->first;` |
| `Ctx.Warning(Data + dataOffset + 8 + i->first, …)` | stray-`Return` end-of-track | `Ctx.Warning(here, …)` |

`here` becoming a `uint32_t` re-points all ~40 `Ctx.Warning(here, …)` /
`emitCtrl(…, here)` / `clampCtrl(…, here)` calls at the new overload. No emit
site re-parses args through `Data` (all values live in `i->second.Args`), so
nothing else needed converting; `dataOffset` in `Export` is a local copy of the
`DataOffset` member.

**Why the intentional golden change did not happen — the empirical finding.**
For a **direct-path** sequence (construct → push → `Parse` → `Export` → pop,
nothing pushed between), `Offsets.top()` *is* this sequence's own `Data`, so the
old `pos - Offsets.top()` already equalled `dataOffset + 8 + i->first` — exactly
the value the stored offset now produces. Only a **group-resident** sequence (a
CSEQ inside an embedded CGRP, whose `Parse`/`Export` is deferred to a second loop
while sibling child frames sit on top of the stack) hit the bug. A whole-corpus
scan (82 archives, old exe, run twice each, differing `AT POSITION` lines
categorised by message) settled it:

- **Zero** nondeterministic Cseq warnings exist anywhere in the corpus. Nine
  archives are nondeterministic under `-w`, but every differing line is a `Cbnk`
  (`instrument N note … release 127`), `Cgrp` (`Skipping INFX`/`CWSD`) or `Csar`
  (`… external .bcgrp`) message — never a sequence-command message.
- So **every** corpus sequence is direct-path. Confirmed the other way:
  OLD-vs-NEW `-w` stderr on the seq-heavy `dlplay`/`safe`/`newslist`/`menu` is
  byte-identical.

Therefore the Cseq slice of the `-w` Known bug is fixed **at the code level** but
is **latent** on this corpus (it would only change bytes for a group-resident
sequence, of which there are none). The nondeterminism that actually manifests
belongs to the `Cwav`/`Cbnk`/`Cgrp`/`Csar` sites this commit deliberately did not
touch — the bug stays open for them (ROADMAP), and the new overload is theirs to
adopt next. A **separate** residue also left untouched: the `WARNING IN <file>`
line reads `FileNames.top()`, so a deferred/group warning still names the wrong
file — but *deterministically* wrong, not heap-nondeterministic.

**Determinism evidence.** The bug's mechanism, on `ctr_dash` (Mario Kart 7 — the
corpus's one embedded-group archive, whose groups hold *banks*, not sequences):
two old-exe runs differ on 408 lines, e.g. a `Cbnk` release-127 warning prints
`AT POSITION 0xFFFFFFFFFF5021B0` then `0xFFFFFFFFFF534240` — a 64-bit
`pos - Offsets.top()` across two heap allocations, shifting per run. The NEW exe
run 3× is still nondeterministic on those *same 408* `Cbnk`/`Cgrp`/`Csar` lines
(correctly — untouched) while every Cseq warning in the file (all direct-path)
prints a stable, plausible in-file offset (e.g. `Rnd argument approximated …
AT POSITION 0x00000485`). This is the before/after: garbage 64-bit value → true
DATA-relative offset, for exactly the class of site the Cseq fix now covers.

**Golden inventory.** The pre-existing 17-surface diagnostics goldens are
**byte-identical** after the change (exit 0) — the two `-w` goldens `w-pksnd`
(42 blocks) and `w-queenstream` (1 block) are Csar external-stream warnings, not
Cseq, so the blueprint's expectation of a diff there was a misattribution. Since
the corpus A/B runs **without** `-w` and the existing goldens never touch Cseq,
the ~40 Cseq emit-walk warning sites this commit rewrote had **no** automated
coverage at all. Closed that gap: added a fourth source archive `dlplay` and a
`w-dlplay` `-w` golden (DetCheck, 5/5 byte-identical) — the smallest archive
whose whole `-w` run is deterministic *and* exercises the Cseq sites (its
warnings span Rnd-midpoint, ramped-`_t`, sustain-level, span, LFO-retarget and
the stray-`Return` site — one of the four converted). The golden set is now 18
surfaces; the harness self-test still passes. (Goldens are LOCAL only; the
harness script + README carry the change.)

**Gate (all green).** Warning-clean MSVC Release build. Corpus A/B vs `HEAD`
(`c308412`): **82 archives / 257,125 files byte-identical, stdout/stderr
identical, exit 0**. Diagnostics goldens: 18/18 byte-identical after
re-`Capture` (`w-dlplay` added), self-test green. Direct-path Cseq `-w`
byte-identical old-vs-new; whole-corpus scan confirms no group-resident sequence
exists.

**For commit 5 (`Csar` + `Cgrp`), the executor must know:**
  - `Cseq`'s public entry is now `Parse()` + `Export(startOffset)` (both `bool`);
    `Convert` is gone. Both call sites already use `if (!…Parse() || !…Export…)`.
    Preserve `Cgrp`'s two-loop shape (construct all children in the file-table
    walk, then `Parse`/`Export` per child in the second loop) — that deferral is
    what makes group-path warnings fire with a sibling frame on top, so a `Csar`
    persistent-record-tree refactor must keep the per-file phase boundary or it
    will reorder `-w` stderr.
  - The `WARNING IN <file>` misattribution (stale `FileNames.top()`) and the
    `Cgrp`/`Csar`/`Cbnk`/`Cwav` `AT POSITION` nondeterminism are the *remaining*
    slices of the `-w` Known bug. The `Warning(uint32_t, …)` overload exists and
    is the tool to fix them; doing so **would** change `-w` goldens (unlike the
    Cseq slice), and any such commit needs its own `-Capture -Force` + review.
  - Stored offsets now exist on `CseqCmd`/`Cseq` (`Offset`, `DataOffset`,
    `Version`) — the stage-1 round-trip serializer's Cseq inputs. `Csar`/`Cgrp`
    still have no persistent record tree; that is commit 5's job.

## Suite stage 0 — model/exporter split, commit 5: Csar + Cgrp (2026-07-14)

The blueprint's fifth and last per-class split, and the riskiest: the two
containers orchestrate every other class. `Csar::Extract` and `Cgrp::Extract`
each walked headers/INFO/STRG/FILE and, interleaved in the same pass, created
directories, wrote child blobs, constructed children (whose constructors echo to
stdout), and drove their `Parse`/`Export`/`Convert`. Each is now **`Parse`** (the
whole archive → a persistent record tree; no I/O, no child construction) and
**`Export`** (the child-dump/recurse walk that emits every output byte).
`Csar::Extract` survives as the public entry `main` calls — a thin
compose-dir → `Parse` → `Export` driver — so `caesar.cpp` is unchanged. **The
change is output-identical on every surface.**

**The record tree per class (all offsets span-relative — no new raw-pointer
state, the stage-1-drop-the-buffer rule).**

- *Csar* gained retained members where before **everything** was `Extract`-local:
  `Strgs`, `Files`, `CwarRecords`, `CbnkRecords`, `CseqRecords`, `CgrpRecords`,
  `NamesById`, `CseqsFromCsar`. `CsarStrg`/`CsarFile`/`CsarCbnk`/`CsarCseq`/
  `CsarCgrp` changed their `uint8_t* Offset` to a **`uint32_t` span-relative
  offset** (Export resolves `Data + Offset`), matching commits 1–4. Added a
  `CsarCwar` struct (the wave-archive table was inline before). The
  internal/external file discriminator — an `Offset == nullptr` sentinel — is now
  an explicit `CsarFile::Internal` bool, with `Location` carrying the external
  (`0x220D`) sibling path.
- *Cgrp* promoted its `CgrpFile` records to a retained `Files` member and made the
  same pointer→span-relative + explicit-`Present` change; its `Cbnks`/`Cseqs`
  child vectors were already retained.

**Opaque-span / dropped-field inventory retained for the round-trip.** The four
`[[maybe_unused]]` Csar header words (`fileLength`, `strgStringsOffset`,
`strgUnknownOffset`, `infoEndOffset`) and `csarVersion` are now typed members; the
never-parsed **player (`0x2102`)** and **set (`0x2104`)** tables are kept as
opaque spans — the section start plus the entry-offset arrays `Parse` already
walks (see the residue note below). Cgrp retains `cgrpVersion`, the `0x7801`
`fileLength`, and the **INFX (`0x7802`)** chunk as a clean offset+length opaque
span (both come straight from the chunk table). The Analyse-logged-then-dropped
INFO words (`Cwar 0x04`; `Cbnk 0x04/08/0C`; `Cseq 0x04/08/14`; the `0x220C`
reserved third word) are retained as typed record fields. **CSEQ INFO bank-tail
choice:** only the two fields the converter reaches beyond `CbnkOffset`
(`StartOffset`, `BankIndex`) are parsed; the rest of that sub-structure is
unparsed and is covered by each sequence's own `Files[Id]` data span for stage-1
copy-through.

**The `.log`-tagging finding — why Analyse had to move into the export walk (the
one deviation from the blueprint's "Analyse stays in the parse phase").** The
blueprint assumed the `.log` is safe if parse order is preserved. It is not,
because `Analyse` stamps each row with `FileNames.top()`, and for Csar that top is
**not** the archive's own frame: a direct wave archive lives in the archive-
lifetime shared `Cwars` map, so its constructor's `Push` frame stays on the stack
for the rest of `Extract`. Every `Cbnk 0x04`/`Cseq 0x04` row is therefore tagged
with the *last wave archive's* name, and the interleave with `Cbnk::Convert`'s own
`Note` rows (the only child that Analyses) is per-entry. A pure parse pass — which
pushes no child frames — would retag every row with the archive name and reorder
them. So `Parse` does **no** `Analyse`; it stores the words, and `Export` replays
each `Analyse` at the exact point in the walk where today's interleaved pass
emitted it, with the identical stack top. This reproduces both the row order and
the (quirky) filename column byte-for-byte, verified by the `caravel`/`multi-bleed`
goldens and the whole-corpus `.log` A/B.

**No interleaving needed a partial seam.** The skip warnings (external-stream/CWSD
in the Cseq walk, external-group in the Cgrp walk) fire from the export walk at
their original positions via the **pointer-form** `Warning(Data + storedOffset,
…)` — deliberately *not* the `uint32_t` overload — so their `pos − Offsets.top()`
attribution (deterministic for these Csar sites, since the archive frame tops the
stack when they fire, but heap-nondeterministic for the external-group site once a
prior group left its wave-archive frames on the stack) is preserved **exactly**,
nondeterminism included. Cgrp's two-loop shape (construct all children in the
file-table walk, then `Convert`/`Parse`/`Export` in the deferred loops) is kept
verbatim, so a group-resident `Cbnk`'s release-127 `-w` position keeps firing with
a sibling frame on top — the pinned `Cbnk`/`Cgrp`/`Csar` `-w` nondeterminism is
untouched. The shared `Cwars` map semantics (including the id-collision leak) are
unchanged.

**One latent, unobservable change on corrupt input (documented, arguably a fix).**
Parse-phase `Assert`/`Error` now fire with only the archive frame on the stack, so
a corrupt archive that fails a *late* table marker (`Cbnk`/`Cseq`/player/set/`Cgrp`
offsets, or an invalid music/file type) after at least one wave archive was built
prints a `Data`-relative `AT POSITION` instead of the old
`pos − <last-wave-frame>` garbage. Not in the corpus (healthy) and not in the
goldens (all seven corrupt fixtures fail **early** — header/STRG/INFO, before any
child is constructed), so both harnesses are byte-identical; and the old value was
heap-nondeterministic garbage, so nothing meaningful is lost.

**Gate (full battery, all green).** Warning-clean MSVC Release build. Diagnostics
goldens **18/18 byte-identical** (exit 0) — including `multi-bleed` (the caravel
bank's `Note` `.log` rows + `<id>.wav` echoes, the surface most exposed to
container restructuring) and the three `-w` surfaces. Corpus A/B vs `HEAD`
(`65901aa`): **82 archives / 257,125 files byte-identical, stdout/stderr
identical, exit 0** (baseline 74 s, new 59 s) — `ctr_dash` exercises the
embedded-group path (its groups hold banks, so the deferred-loop nondeterminism
and the group `.log` `Note` rows are both on that path).

**Stage-1 handoff — what the serializer still lacks after this commit.** The
model→bytes writer does not exist; every offset and size table must be recomputed
on the way out (never copied). The retained-vs-still-needed split: **retained** —
all record fields, span offsets, blob spans, symbol strings, the discarded header
words, the INFX span. **Still needs work** — (1) the player/set tables have their
section start + entry-offset arrays but **no section byte-length and no per-entry
record payload** (the header gives no direct length; stage 1 must bound them from
the sorted section layout / `InfoEndOffset`); (2) inter-record **alignment
padding** is modeled nowhere and must be reproduced by rule or captured as opaque
gap-spans; (3) an out-of-range `0x220C` file's raw offset/length are dropped (as
before — they were nulled), a corrupt-only edge. Step 3 of stage 0 (parser/
exporter split) is **complete across all six classes**; only the `caesar_core`
library split (step 4) remains.

## Suite stage 0 COMPLETE — the caesar_core library split (step 4, 2026-07-14)

Stage 0's final step, and the cheapest by far: a pure CMake restructure with
**no code changes at all** — `git diff` touches only `CMakeLists.txt` and docs.
The one `caesar` executable target that compiled all eight first-party TUs is
now two targets:

- **`caesar_core`** (`add_library(… STATIC)`) — the six BCSAR format classes
  (`Cbnk`/`Cgrp`/`Csar`/`Cseq`/`Cwar`/`Cwav`), their shared
  `Common`/`ParseContext`, and the header-only `Options`. It `PUBLIC`-links the
  two vendored writers, which stay their **own** static-lib targets with their
  SYSTEM / `-external:W0` include treatment intact — so the vendored C/C++ never
  inherits caesar's `-Werror`.
- **`caesar`** (`add_executable`) — just `src/caesar.cpp` (the CLI entry, arg
  parsing, `--version`), linking `caesar_core PRIVATE`.

Sources stay under `src/` (the ab-verify stale-exe guard watches only that
tree) and the exe still lands at `build/<config>/caesar.exe`.

**Usage-requirement plumbing (why the split is output-identical).** The old
single target received every usage requirement directly; the two new targets
must reproduce each one on the correct scope:

- **C++17** — `PUBLIC` compile-feature on `caesar_core`: the core TUs get it and
  the exe inherits it.
- **`CAESAR_VERSION`** — `PUBLIC` define on `caesar_core`. It is only *used* by
  `caesar.cpp`, but the old build defined it on **every** first-party TU;
  `PUBLIC` preserves that exact per-TU parity (core TUs directly, exe by
  inheritance).
- **`sf2cute` + `libsmfc`** — `PUBLIC` link on `caesar_core`. This re-exports
  libsmfc's `PUBLIC src/` include dir (which is where the old target's `-I…\src`
  actually came from — there was never an explicit include on caesar) and
  sf2cute's SYSTEM include to the core sources, and transitively to the exe.
- **`-Werror` / `/W3 /WX`** — `PRIVATE` on **each** of `caesar_core` and
  `caesar`. This is the trap the task flagged: an `INTERFACE`/`PUBLIC` here would
  leak `-Werror` onto every downstream consumer of the library (the whole
  suite), and dropping it from the lib would rot silently. `PRIVATE` applies it
  to every first-party TU exactly as before and to nobody else. `/utf-8` +
  `_CRT_SECURE_NO_WARNINGS` are directory-scope (`add_compile_*`) and reach
  `caesar_core` automatically.

**Flag parity — verified, not assumed.** Captured `compile_commands.json`
(RelWithDebInfo, `CMAKE_EXPORT_COMPILE_COMMANDS=ON`) **before and after** the
split and diffed the per-TU command lines for all eight first-party TUs. After
folding out the compiler path, `CMAKE_INTDIR`, and the `/Fd` PDB path, the flag
sets are **identical**. Per-TU presence was independently confirmed for
`-DCAESAR_VERSION`, `/W3`, `/WX`, `-std:c++17`, `_CRT_SECURE_NO_WARNINGS`,
`/utf-8`, the `-I…\src` include, and the sf2cute SYSTEM include on all seven
core TUs **and** `caesar.cpp`. The **only** difference is the PDB output
directory (`caesar_core.dir\` for the core TUs vs `caesar.dir\` for the exe) — an
inevitable, benign consequence of two targets owning separate object dirs; it
cannot change `caesar.exe`'s runtime output. The corpus A/B independently proves
this: any dropped optimization or define would have moved output bytes.

**CI needed nothing.** `build.yml` and `release.yml` run only generic
`cmake -S . -B build -DCMAKE_BUILD_TYPE=Release` + `cmake --build … --config
Release --parallel`, and locate the binary purely by **path** (`build/caesar`
single-config on Linux/macOS Unix Makefiles; `build/Release/caesar.exe` on the
Windows Visual Studio multi-config default) — never by target name. The `caesar`
exe keeps its name and output path; the new `caesar_core` archive is an
intermediate (`libcaesar_core.a` / `caesar_core.lib`) that lands elsewhere and
cannot shadow the exe path. Every CMake construct used is generator-agnostic, so
the VS and Unix Makefiles CI paths behave the same as the local Ninja
Multi-Config build.

**Gate (full battery, all green).**

- **Clean configure from scratch** (build dir deleted, reconfigured in place
  with `-G "Ninja Multi-Config"`): warning-clean MSVC Release build — `/WX`
  would have failed on any warning. Produced `caesar_core.lib` + `caesar.exe` at
  `build/Release/`.
- **Diagnostics goldens 18/18 byte-identical** (exit 0) — new exe vs goldens
  captured from the pre-split exe.
- **Corpus A/B vs `HEAD` (`fd831f7`)**: **82 archives / 257,125 files
  byte-identical, stdout/stderr identical, exit 0** (baseline 75 s, new 63 s),
  baseline built from HEAD's old single-target CMakeLists in a detached
  worktree.

**Stage 0 is complete.** All four steps shipped: the `.wav` in-memory handoff,
the `ParseContext` fold (+ per-input scoping), the per-class parser/exporter
model split across all six classes, and this `caesar_core` split. The parser is
now a linkable static library; the CLI is merely its first consumer.

**For stage 1's executor — the library boundary.** `caesar_core` is where the
model→bytes serializer lands: it already owns the retained record tree
(span-relative offsets, opaque blob spans, discarded header words) from step 3,
with **no** public API beyond the class headers under `src/`. A consumer in a
different directory cannot yet `#include "Csar.hpp"` by that bare name — the
`src/` include dir reaches consumers today only because it rides in on
**libsmfc**'s `PUBLIC` include, an accident of the vendored dep rather than an
intentional API surface. When stage 1 (or the first real suite consumer) needs
the headers, give `caesar_core` its own explicit
`target_include_directories(caesar_core PUBLIC src)` instead of leaning on that
libsmfc side effect. Nothing about the split constrains the writer; the stage-1
gaps recorded in commit 5's handoff (player/set section lengths, alignment
padding, the `0x220C` corrupt-input edge) are unchanged.

## Suite stage 1 — the round-trip serializer blueprint (2026-07-14 survey)

Read-only survey run immediately after stage-0 completion, settling the design
for the stage-1 milestone (parse → drop buffer → re-serialize → sha256 matches,
corpus-wide, for BCSEQ/BCBNK/BCSAR). Full anchor-indexed report in the survey
record; the decisions:

**The correction: Cbnk is not where the stage-0 docs said it is.** The
model/exporter split is real for five classes; `Cbnk` still has a single
one-pass `Convert()`, its `insts`/`cwavs` model is *function-local* (the
lossless fields commit 3 added die when Convert returns), and
`CbnkInst::Offset`/`CbnkNote::Offset` are the codebase's last raw-pointer model
fields. The retained-model promotion + Parse/Export split is therefore stage-1
work (commit 2 below), budgeted as its own output-identical refactor with the
full stage-0 gate.

**Writer architecture:** a `Serialize()` member per class, symmetric to
`Parse()`, additive (nothing on the default export path calls it — ab-verify
stays a clean no-regression net every commit). Composition: BCSEQ and BCBNK
prove **standalone deep**; BCSAR proves **container-deep, children
shallow-opaque** (recompute every STRG/INFO/FILE table and section offset; copy
child blobs through as spans — CWAV can never re-encode its DSP-ADPCM, which is
why BCWAV/BCWAR stay opaque); the optional capstone re-embeds deep-serialized
CBNK/CSEQ children so the container provably consumes *computed* child lengths
(the edit-safe property). The load-bearing rule: every child blob's offset AND
length are derived from the laid-out blob, never reused from the parse.

**Driver:** a new dev executable (`caesar-roundtrip`) linking `caesar_core` —
the library's first real consumer (which also forces the explicit
`target_include_directories(caesar_core PUBLIC src)` the stage-0 handoff
scheduled) — plus a `tools/` corpus fan-out wrapper mirroring ab-verify's
discipline and exit contract (0 all-match / 1 mismatch / 2 harness-error,
never-a-false-pass guards, self-test that mutates one byte and must see it).
The shipped `caesar` exe is untouched; public CI builds the new target but
never runs the corpus.

**The three sized gaps:** (a) player/set table bounds — recoverable from the
archive's own layout: sort all seven INFO sub-section offsets plus
`InfoEndOffset`, each section spans to the next; store the resolved spans at
parse. (b) Alignment padding — the two CBNK sites are parser-proven zero
(reproduce-by-rule); the CSAR/CGRP inter-blob and section gaps are unread and
unproven (capture as opaque gap-spans first; a later corpus scan may prove
zero-fill). (c) CSEQ canonicality — suffix/prefix order is canonical **by
construction** (any other order is a parse failure, so the model can never
hold a non-canonical order), but **VarLen is a genuine hazard**: ReadVarLen
accepts padded encodings and the model stores only the decoded value, in
exactly three slots (note gate time, 0x80 wait, 0x81 program). A corpus scan
decides: canonical-only proven → emit canonical; else retain the raw byte
length per slot. The scan is stage-1 commit 0.

**Field-level retention still missing (all Cbnk except one):** `cbnkVersion`
(the only discarded version word), the instrument-type discriminator
(0x6000 vs 1-note 0x6001 is not recoverable from NoteCount), the note-level
`id` gating the 0x6001 quartet, and the raw cwav index (the model holds a
resolved pointer; the substitution path loses the original index; Parse also
subtracts 0x5000000 from the war id, which Serialize must re-add). Csar's one
corrupt-only edge (out-of-range 0x220C raw words) is noted, not blocking.

**Execution order:** 0 — scans + harness scaffold (+ the include-dir fix);
1 — BCSEQ Serialize (harness proves N/N sha over every embedded .bcseq);
2 — Cbnk retained-model split (full stage-0 gate, output-identical);
3 — BCBNK Serialize; 4 — BCSAR container Serialize (**the stage-1 proof
criterion**); 5 — optional deep-re-embed capstone.

## Suite stage 1 commit 0 — scans + round-trip harness scaffold (2026-07-14)

The blueprint's commit 0: the two decision-gate corpus scans, the round-trip
verifier scaffold, and the `caesar_core PUBLIC src` include the stage-0 handoff
scheduled. The shipped `caesar` is untouched (output-identical on every surface);
everything here is a new dev binary + a new `tools/` wrapper + docs.

**The new target.** `caesar-roundtrip` (`src/roundtrip/main.cpp`) is `caesar_core`'s
first external consumer — which is why `caesar_core` now carries an explicit
`target_include_directories(caesar_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")`
instead of leaning on libsmfc's PUBLIC include side effect. That change is provably
output-neutral: `src/` is already on caesar's include path via that same libsmfc
route, so CMake dedupes the directory and Ninja re-links **only** `caesar-roundtrip`
on reconfigure — `caesar_core`/`caesar` objects are not even recompiled (their
compile commands are byte-identical), and the corpus A/B confirms the exe bytes'
output is unchanged. The source lives under `src/` so the ab-verify / diag-goldens
stale-exe guards see edits to it; the CMake target is separate, links `caesar_core`
PRIVATE under the same `/W3 /WX`, and the release workflow packages only `caesar`
(`cp "$BIN"`), so the new exe is built by CI but never shipped and cannot break the
zip. `.github/workflows/build.yml` and `release.yml` both run generic
`cmake --build … --config Release` (all targets, located purely by path), so
nothing there needed editing.

**The exe.** Read-only: it calls `Csar::Parse()` (no I/O, no directories, no
child construction), never `Extract`/`Export`, and keeps the archive in memory.
Three modes:

- `--verify` (default, the scaffold) enumerates every embedded child — BCSEQ /
  BCBNK (the deep targets), BCWAR / BCWAV / BCWSD / BCGRP (opaque), plus the BCSAR
  container — recursing into embedded groups and **de-duplicating by archive
  offset** (a grouped archive lists a file both as a top-level FILE entry and
  through its container's file table; both resolve to one offset). For each it
  **copies the source span out** and compares a re-serialisation against that copy,
  never the live buffer — so the future buffer-drop honesty guard is structural. A
  format with no `Serialize()` reports SKIPPED. Exit contract mirrors ab-verify:
  `0` all-match, `1` mismatch, `2` harness error. With zero serializers today every
  format is SKIPPED and the run exits `2` ("nothing verifiable") — the harness can
  never print a false pass before the serializers land. Whole-corpus scaffold run:
  82 archives, **44,825 children walked** (BCSEQ 20,791 · BCBNK 11,136 · BCWAR
  10,564 · BCWSD 1,157 · BCGRP 1,095 · BCSAR 82), all SKIPPED, every archive exit
  `2`. The `tools/roundtrip-verify/roundtrip-verify.ps1` fan-out (ab-verify-grade:
  Stop-harness funnel, `trap`, AST shadowed-helper guard, stale-exe guard,
  zero-children guard, `-SelfTest`) aggregates to exit `2` — never a false pass.
- `--scan-varlen` / `--scan-gaps` carry the two gate scans (below).

**Scan 1 — VarLen canonicality (the commit-1 gate).** `ReadVarLen` accepts padded
encodings but the model stores only the decoded value, in exactly three Arg1 slots
(note gate time for status `< 0x80`, the `0x80` wait, the `0x81` program) — and only
when no `Rnd`/`Var` prefix retyped Arg1, so `cmd.Arg1 == VarLen` marks them uniquely
(verified against `Cseq::Parse` — VarLen is assigned nowhere else). Method: for each
such command, replay its own prefix + status (+ velocity for a note) byte layout to
reach the VarLen slot, decode it, and compare the measured byte count to the
canonical (minimum) length; a non-canonical encoding is equivalently a leading `0x80`
continuation byte, and the scan asserts both definitions agree. Every decode is
**self-checked** against `Args.back()` (the stored value), which throws on any replay
drift — that invariant held for all 3.27M args, proving the replay correct.
**Verdict: canonical-only.** 82 archives, 20,791 sequences, **3,268,437** VarLen
args, **0 non-canonical**, 0 harness errors. → **Commit 1 emits canonical VarLen
with no model change** (no raw-length field on `CseqCmd`).

**Scan 2 — FILE-section gaps (the commit-4 gate).** Sites: CSAR inter-blob, CSAR
section boundaries (FILE-section leading + trailing pad), CGRP inter-file. The scan
first surfaced a structural fact that the naive "flat array of non-overlapping
blobs" model got wrong: **the CSAR FILE section nests.** In grouped archives
(GardenSound, and the ctr_dash class) a CGRP container blob physically holds its
CBNK/CSEQ/CWAR, and each contained file **also** appears as its own top-level FILE
entry whose data offset points *inside* the container — so "gap between consecutive
FILE entries" is meaningless (entries nest, and a naive scan reports huge overlaps
and non-zero "gaps" that are really other files' magic bytes). The corrected model
splits blobs into the **maximal (top-level)** set — a blob whose end does not exceed
the running max-end of everything sorted before it is contained in an earlier
(≥ start, ≥ end) blob — and measures gaps only between top-level blobs (extents from
the INFO-declared allocation length). CGRP file offsets are group-relative and were
lifted to archive-relative; ctr_dash's FILE-section length runs past its own end
(external content), so the trailing bound is clamped to the physical archive. A
standalone Python reimplementation of the corrected model cross-checked the C++
number-for-number.

**Gap verdict: every gap byte is zero — reproduce-by-rule is viable at all three
sites.** 82 archives: CSAR top-level inter-blob **11,050 gaps, 0 non-zero, 0
partial-overlap anomalies**; CSAR section pads (78–80 lead/trail) **0 non-zero**;
CGRP inter-file **509 gaps, 0 non-zero, 0 overlaps, 0 nesting**. **The load-bearing
caveat for commit 4:** **4,747** CBNK/CSEQ/CWAR are nested inside CGRP container
blobs (across the 11 grouped archives). The BCSAR serializer must recognise a FILE
entry whose data lies inside another (container) blob and **re-point** it into the
copied container span rather than copy it independently — copying both would
duplicate the data and desync every downstream offset. Blueprint default was opaque
gap-spans; the proven all-zero result **upgrades all three sites to reproduce-by-rule
(align + zero-fill)**, with the container-nesting handling as the real new work.

**Gate (all green).** Warning-clean MSVC Release build (`caesar-roundtrip` under
`/W3 /WX`). Corpus A/B vs `HEAD` (`fd76cc3`): **82 archives / 257,125 files
byte-identical, stdout/stderr identical, exit 0** (baseline 77 s, new 61 s).
Diagnostics goldens **18/18 byte-identical** (exit 0). `roundtrip-verify -SelfTest`
green (exit-2-when-nothing-verifiable, missing-archive → harness error, verdict maps
0/1/2 and vacuous→2 exactly); the corpus fan-out aggregates to exit 2.

**For commits 1 and 4.** Commit 1 (BCSEQ Serialize): go — emit canonical VarLen, no
`CseqCmd` change; the harness will flip BCSEQ from SKIPPED to a per-`.bcseq` sha
proof (20,791 sequences). Commit 4 (BCSAR container Serialize): the three
padding/section-gap sites are reproduce-by-rule (align + zero-fill), but it must
carry the container-nesting model — a nested FILE entry is re-pointed into the copied
container, never re-copied. When a serializer lands, extend `roundtrip-verify
-SelfTest` with the byte-flip proof (mutate one source byte of a verified child,
require exactly one mismatch), the one contract the self-test cannot exercise until
there is something to verify.

## Suite stage 1 commit 1 — `Cseq::Serialize()`, the BCSEQ round-trip serializer (2026-07-14)

The blueprint's commit 1: `std::vector<uint8_t> Cseq::Serialize()` on `caesar_core`,
the exact inverse of `Cseq::Parse`. It reconstructs the whole `.bcseq` — CSEQ header,
DATA command stream, LABL symbol section — from model state alone, never re-reading
`Data`, and the round-trip harness proves it byte-identical over the entire corpus.
Additive: nothing on the shipped export path calls it, so `caesar` stays
output-identical.

**Empirical method.** Before touching C++, a standalone Python re-implementation of
the parser AND a candidate serializer was iterated against real `.bcseq` blobs pulled
straight from the archives until it round-tripped **all 20,791 sequences byte-for-byte**;
that reference pinned every layout fact below and every serializer decision the C++
then mirrors. (Kept in the session scratchpad, not committed.)

**The byte layout, confirmed from a corpus hexdump.** A `.bcseq` is `[header 0x40]
[DATA][LABL]`, contiguous, DATA before LABL, every section length a multiple of `0x20`.
The header is the 0x2C meaningful bytes (magic/BOM/`0x40`/version/file-length/block-
count `2`/the two `0x5000`+`0x5001` section refs) zero-padded to `0x40`. The command
stream is strictly linear (Parse's `while pos < end` walk has no gaps), so emitting the
command map in offset order reproduces the DATA body — with two exceptions that are the
whole story of this commit:

**Finding 1 — DATA padding parses as phantom commands that spill into LABL.** DATA is
`0x20`-aligned with trailing **zero** padding, but Parse does not know that: it walks
the padding as note commands (`0x00` = note key 0), and the last such phantom reads its
VarLen gate byte from the *first byte of LABL* (`'L'` = `0x4C`, high bit clear, so it is
a single-byte value and the spill is at most two bytes). So re-emitting the parsed
command map yields slightly MORE bytes than the section holds. Because serialize is the
exact inverse of parse, those emitted bytes equal the original parsed range exactly, so
the fix is to **truncate the emitted command bytes to the retained `DataLength - 8`** —
the leading part is the true DATA content (real commands + zero pad), the spilled LABL
bytes are sliced off and LABL is rebuilt independently. This is why `DataLength` must be
*retained*, not recomputed: a phantom padding-note is byte-identical to a real key-0
note, so the true section boundary cannot be inferred from the model.

**Finding 2 — LABL carries duplicate-target labels the parse model dropped.** The LABL
entry table lists `count` records, each `[0x1F00, target-offset, name-length, name]`
with the name null-terminated and zero-filled so the next record starts 4-byte aligned;
the section is then `0x20`-padded. The entries are stored name-sorted in the corpus, but
Serialize reproduces the retained file order verbatim rather than assume it. The load-
bearing catch: Parse keys labels by target *pointer* (`labls[labl.Offset]`), so when two
distinct symbol names point at the SAME command offset (e.g. `plog.bcsar`: 24 entries,
two sharing offset `0xE7`), the map keeps only the last and the command carries one name
where the file listed two. The first C++ attempt rebuilt LABL from the per-command
`CseqCmd::Label` and therefore emitted a count of 23 — **2,583 sequences mismatched**,
all at the LABL count/entry-table bytes. Fix: retain the **full** label table
`std::vector<std::pair<std::string,uint32_t>> Cseq::Labels` (every entry, file order) at
parse, separate from the per-command label Export still uses for MIDI markers — so
Export (and the `.mid`) is untouched while Serialize is lossless. After that change:
0 mismatches.

**No BCSEQ-internal opaque gaps.** Every byte between DATA+8 and the section end is a
(possibly phantom) command; the only "unread" bytes are the section-alignment zero pad,
which is reproduced by rule (truncate-to-length for DATA, `0x20`-pad for LABL). The
model additions are the section-header words `DataLength`/`LablOffset`/`LablLength`
(retained like `DataOffset`/`Version` already were) plus the full `Labels` table; there
is **no `CseqCmd` change** — VarLen is emitted canonical, as the commit-0 scan proved
safe (3,268,437 args, 0 non-canonical).

**Writer plumbing (for commit 3).** The low-level emit primitives `WriteFixLen` /
`WriteVarLen` — exact inverses of `ParseContext::ReadFixLen` / `ReadVarLen`, appending
onto a `std::vector<uint8_t>` — live as free functions in `Common.hpp`/`Common.cpp`
alongside their read siblings, deliberately reusable by the Cbnk/Csar serializers.
CSEQ command-stream multi-byte args are big-endian (`WriteFixLen(..., littleEndian=false)`);
header/section words are little-endian; `Rnd` bounds are written verbatim in file order
from the retained `Arg1Rnd`/`Arg2Rnd` pairs. Two per-file static helpers
(`emitArg`, `serializeCmd`) mirror the Parse dispatch branch-for-branch.

**Harness wiring + the exit contract.** `caesar-roundtrip --verify`'s `trySerialize`
seam now parses a BCSEQ span (read-only borrow, name echo hushed) and returns
`Serialize()`; a mismatch prints a `MISMATCH … firstdiff=0x… got=… src=…` line pointing
at the exact byte to hexdump. The per-archive exit rule was tightened to the honest
floor: **exit 0 only when every child re-serialised AND matched (`skipped == 0`)**; a
partial verify — some matched, some still SKIPPED — is exit 2, never a pass. Because the
BCSAR container is itself a verify target and stays SKIPPED until commit 4 (and
BCWAR/BCWAV/BCWSD/BCGRP are permanently opaque), **every archive is partial today, so the
corpus aggregates to exit 2 with the BCSEQ row shown green at its full matched count** —
the documented contract (in the wrapper's `.DESCRIPTION`): the BCSEQ count is the proof,
exit 0 becomes reachable at commit 4. A new exe `--selftest` mode and the wrapper's
upgraded `-SelfTest` carry the **byte-flip proof** the commit-0 note scheduled:
re-serialise the first BCSEQ child, assert it reproduces the source, then flip one output
byte and assert the compare catches it — returning 0 only when both hold.

**Result + gate (all green).** `--verify` corpus-wide: **BCSEQ 20,791 / 20,791
byte-identical, 0 mismatched, 0 skipped** (82 archives; overall run exit 2 = PARTIAL, by
contract). Warning-clean MSVC Release build (`/W3 /WX`). Corpus A/B vs `HEAD` (`bd296f2`):
**82 archives / 257,125 files byte-identical, stdout/stderr identical, exit 0** (baseline
72 s, new 59 s) — the shipped `caesar` is untouched. Diagnostics goldens **18/18
byte-identical** (exit 0). `roundtrip-verify -SelfTest` green, including the byte-flip
proof on `caravel.bcsar` (`roundtrip=1 byteflip_caught=1`).

**For commit 3 (BCBNK, after the Cbnk model split).** Reuse `WriteFixLen`/`WriteVarLen`
from `Common`. The retain-the-header-words pattern applies (Cbnk's discarded
`cbnkVersion`, the inst-type discriminator, the note `id`, the raw cwav index — per the
blueprint). And the general lesson from Finding 2: any table the parse deduplicates or
resolves-through-a-pointer needs a separate file-order retention for a lossless
round-trip — check Cbnk's cwav/instrument references for the same collapse before
trusting a rebuild from the resolved model.

## Suite stage 1 commit 2 — the Cbnk retained-model + Parse/Export split (2026-07-14)

The blueprint's commit 2: the one class that never got the stage-0 model/exporter
split. `Cbnk::Convert` parsed the CBNK/INFO walk and emitted the SF2 in a single pass,
with the model living in `Convert`'s function locals (`insts`/`cwavs`), and
`CbnkInst::Offset`/`CbnkNote::Offset` were the codebase's last raw-pointer model fields.
Now `Convert` is split into `Parse` (the walk → retained model; every parse-phase
`Analyse`/`Warning`/`Assert` fires here) and `Export` (the live-`Cwav` sample resolution,
the `<id>.wav` echoes, the release-127 warning, the SF2 write). Csar (direct banks) and
Cgrp (deferred, group-resident banks) call `Parse` then `Export` back to back per bank,
so the output stream is byte-for-byte unchanged. **Pure refactor — additive retention,
no behaviour change.**

**The retained model (lossless, for the commit-3 serializer).** Promoted onto the object:
`Version` (the discarded `cbnkVersion`), `InfoOffset`/`InfoLength`/`CwavOffset`/`InstOffset`,
`Cwavs`, `Insts`. The two raw-pointer fields become span-relative `uint32_t BodyOffset`
(file offset relative to `Data`); the release-127 warning reconstructs `Data + BodyOffset`,
which is *exactly* the pointer the old field held, so its `-w` `AT POSITION` is unchanged
(the Csar direct case resolves to the bank's own frame; the Cgrp deferred case keeps the
same heap-relative value the old code produced — a latent nondeterminism inherited
verbatim, not introduced). Per-record retention the blueprint §4 called for: the
instrument-type discriminator (`CbnkInst::Type` — 0x6000 is not recoverable from a 1-note
`NoteCount`), the note `id` gating the layered-note quartet (`CbnkNote::Id`), the raw CWAV
index (`CbnkNote::CwavIndex`, kept beside the resolved `Cwav*` because the out-of-range
substitution path repoints the pointer to the first sample and would otherwise lose the
original index), and the raw instrument/note offset-table words (`TableMagic`/`TableOffset`,
so non-existent entries and the exact offsets round-trip). The war id is stored resolved
(`Cwar = raw − 0x5000000`); the serializer re-adds the constant (exact under uint32 wrap).

**Finding (deferred to commit 3): the CWAV/instrument references do NOT collapse, but the
body layout is out-of-order with gaps.** Checked for the Finding-2 pointer/dedup collapse
per the commit-1 lesson: the cwav table is a flat file-order list (no dedup), and each
note carries its own raw index, so a rebuild from the model is faithful — no separate
file-order retention needed there. The real Cbnk-internal trap (surfaced by a standalone
Python parser+serializer over all 11,136 corpus banks, the commit-1 empirical method):
instrument and note **bodies are placed at arbitrary offsets, out of index order, with
inter-body gaps**, because the offset tables are authoritative and the parser locates every
body through them. The read fields nonetheless tile each bank almost perfectly — corpus-wide
only **1,584 bytes are never read, all in 5 banks** (MeetSound, SoundData1: note-body tails
where a 0x6001 record strides 0x80 but the parser reads 0x50); the other 11,131 banks have
**zero** unread bytes. This settles the commit-3 serializer as **positional reconstruction
(each body written at its retained offset) + a retained unread-gap overlay**, not a linear
re-emit. That gap-capture and the `Serialize()` itself are commit 3; this commit only lands
the split + the lossless scalar model.

**Gate (all green).** Warning-clean MSVC Release build (`/W3 /WX`). Corpus A/B vs `HEAD`
(`5f5ae2a`): **82 archives / 257,125 files byte-identical, stdout/stderr identical, exit 0**
(baseline 77 s, new 60 s). Diagnostics goldens **18/18 byte-identical** (exit 0) — including
`multi-bleed` (the caravel bank's Note `.log` rows + `<id>.wav` echoes) and the `-w`
`w-pksnd`/`w-dlplay`/`w-queenstream` surfaces that carry Cbnk warnings, so the split's
diagnostic output is proven unchanged.

## Suite stage 1 commit 3 — `Cbnk::Serialize()`, the BCBNK round-trip serializer (2026-07-14)

The blueprint's commit 3: `std::vector<uint8_t> Cbnk::Serialize()` on `caesar_core`, the
inverse of `Cbnk::Parse`. It reconstructs the whole `.bcbnk` from model state alone, never
re-reading `Data`, and the round-trip harness proves it byte-identical over the entire
corpus. Additive: nothing on the shipped export path calls it, so `caesar` stays
output-identical.

**Empirical method (the commit-1 discipline).** Before touching C++, a standalone Python
parser + serializer was iterated against every embedded CBNK blob pulled straight from the
archives until it round-tripped **all 11,136 banks byte-for-byte**. That reference settled
the layout facts below — in particular it was the tool that discovered the out-of-order,
gapped body region and measured the exact unread-byte set — and the C++ then mirrors it.
(Kept in the session scratchpad, not committed.)

**The byte layout.** A `.bcbnk` is `[header 0x20][INFO …]`, with the INFO section spanning
the rest of the file. INFO is `magic + length + two sub-table pointers (0x100 CWAV, 0x101
inst)`, then the CWAV reference table (count + `(war word, sample id)` records), the
instrument offset table (count + `(0x5900 magic, offset)` entries), and the instrument and
note **bodies**. The header/tables are recomputed at their fixed positions; the war word is
the retained resolved index plus `0x5000000` (exact under uint32 wrap).

**Finding 1 — the body region is placed out of order, with gaps, so it cannot be re-emitted
linearly.** Every instrument body (located via the inst table, offset relative to
`InfoOffset + 24`) and every note body (via that instrument's note-offset table, offset
relative to the inst body + 8) sits at an offset the table dictates — and the corpus lays
them **out of index order**, interleaved across instruments, with padding between. The
serializer therefore writes the whole region **positionally**: allocate a `Length`-sized
zero buffer and write each instrument/note body at its retained `BodyOffset`. The three
instrument types serialize with different body headers (0x6000 implicit single note; 0x6001
note count + one `EndNote` byte per note + the parser-proven 4-byte-alignment zero pad;
0x6002 a big-endian note-count-1 half-word + a zero half-word); a note body is 0x40 bytes,
or 0x50 when its `id` is 0x6001 (the layered-note quartet). The `NoteBodyLength` /
`InstHeaderLength` rules are factored into one place so the parse-side gap capture and the
serialize-side write agree on every extent.

**Finding 2 — a few note-body tails and inter-body pads are never read; they must be
retained.** The read fields tile each bank almost perfectly, but a coverage scan (rebuilt
in the C++ `Parse` from the model extents) shows **1,584 bytes are never read corpus-wide,
all in 5 banks** (`MeetSound`, `SoundData1`): note-body tails where a 0x6001 record strides
0x80 while the parser reads only 0x50. The other **11,131 banks have zero unread bytes**.
So `Parse` now walks a coverage bitmap after building the model and retains each maximal
unread run that carries a non-zero byte (`Cbnk::GapSpans`, offset + bytes); `Serialize`
zero-fills the buffer and overlays those runs (all-zero runs are not stored — the fill
reproduces them). This is the CBNK analogue of the BCSEQ commit's two layout traps, and it
is why "reconstruct every field" alone is not lossless here.

**No table collapse.** Checked for the Finding-2-class pointer/dedup collapse the commit-1
write-up warned about: the CWAV table is a flat file-order list (no dedup), and each note
carries its own raw index (retained beside the resolved `Cwav*` the substitution path would
otherwise clobber), so a rebuild from the resolved model is faithful — no separate
file-order retention needed, unlike LABL.

**Harness wiring + the exit contract.** `--verify`'s `trySerialize` seam now parses a BCBNK
span (read-only borrow, name echo hushed, a scratch empty `Cwars` map + default `Options`
since `Parse` touches neither) and returns `Serialize()`. The exe's `--selftest` and the
wrapper's `-SelfTest` byte-flip proof were generalised from "the first BCSEQ child" to "the
first serialisable child of each deep format", so both BCSEQ and BCBNK are round-tripped and
have a planted one-byte diff caught (the wrapper walks the corpus until both formats are
proven). The per-archive exit rule is unchanged: BCBNK matching lifts `matched` but the
BCSAR container and the opaque BCWAR/BCWAV/BCWSD/BCGRP children stay SKIPPED, so every
archive is still PARTIAL → the corpus aggregates to exit 2, with BCSEQ and BCBNK both shown
green at their full matched counts. Exit 0 becomes reachable at commit 4.

**Result + gate (all green).** `--verify` corpus-wide: **BCBNK 11,136 / 11,136 byte-identical,
0 mismatched, 0 skipped** (BCSEQ stays 20,791 / 20,791; 82 archives; overall run exit 2 =
PARTIAL, by contract). Warning-clean MSVC Release build (`/W3 /WX`). Corpus A/B vs `HEAD`
(`d2ccb25`, commit 2): **82 archives / 257,125 files byte-identical, stdout/stderr identical,
exit 0** — the `Parse` gap-capture emits nothing and `Serialize` is dev-tool-only.
Diagnostics goldens **18/18 byte-identical** (exit 0). `roundtrip-verify -SelfTest` green,
including the byte-flip proof on `caravel.bcsar` for **both** BCSEQ (`roundtrip=1
byteflip_caught=1`) and BCBNK (`roundtrip=1 byteflip_caught=1`).

**For commit 4 (BCSAR container).** BCSEQ and BCBNK are now the two deep-serializable
children; the container serializer copies child blobs through as spans (recomputing every
offset AND length from the laid-out blob), and the commit-0 scan already settled the
reproduce-by-rule padding + the container-nesting re-point (a nested FILE entry lands inside
its CGRP container span, never re-copied). Once BCSAR lands and the opaque formats are the
only skips, the per-archive exit reaches 0 and the corpus aggregate flips from 2 to 0 — the
stage-1 proof criterion. One Cbnk-specific note: `Cbnk::Serialize` reconstructs bodies
positionally from retained offsets, so the optional deep-re-embed capstone (commit 5) that
re-lays-out children would need Cbnk to expose a relocation path — out of scope here, and
not required for the container round-trip, which consumes the child blob verbatim.

## Suite stage 1 commit 4 — `Csar::Serialize()`, the BCSAR container round-trip serializer (2026-07-14)

The blueprint's commit 4 and **the stage-1 proof criterion**: `std::vector<uint8_t>
Csar::Serialize()` on `caesar_core`, the inverse of `Csar::Parse`. It rebuilds the whole
`.bcsar` container — CSAR header, STRG string table, INFO section, FILE section — from the
retained model, reading the source buffer only through copy-through spans (opaque record
tails, the STRG lookup tree, the `0x220B` block, the child blobs), and the round-trip harness
proves it byte-identical over the entire corpus. With BCSEQ + BCBNK + BCSAR all serialising,
the milestone is reached. Additive: nothing on the shipped export path calls it, so `caesar`
stays output-identical.

**Empirical method (the commit-1/3 discipline).** Before touching C++, a standalone Python
parser + serializer of the CSAR/STRG/INFO/FILE layout was iterated against every corpus
archive until it round-tripped **all 82 byte-for-byte**. That reference pinned every layout
fact below and each of the four Finding-2-class surprises, and the C++ then mirrors it. (Kept
in the session scratchpad, not committed.)

**The byte layout.** A `.bcsar` is `[header 0x40][STRG][INFO][FILE]`, the three sections
contiguous (each section's offset = the previous section's end; lengths are `0x20`-aligned).
The header carries the version, the file-length word, and three `(id, offset, length)` section
references. STRG is `[0x18 header][string-offset table: count + `0x1F01` records + string
data][0x2401 lookup tree]`. INFO is `[8 header][8-entry reference block][seven sub-tables in
physical order][0x220B block]`; each sub-table is `count + entry-offset array + record region`.
FILE is `['FILE' + length][0x20-aligned blobs, zero-filled gaps]`.

**Finding 1 — `declaredLength` ≠ physical `Length` for archives with external content.** The
header's `0x0C` file-length word equals the physical file size for a self-contained archive,
but is *larger* when the archive references external files (Mario Kart 7's `ctr_dash`: declared
`0x19ECE3C`, physical `0x9B7C40` — the declared size is `FileOffset + FileLength`, counting the
external region the FILE table points past the archive's own end at). Parse validated it against
`Length` only for non-`0x02000000` versions and then discarded it; it is now retained
(`DeclaredLength`) and re-emitted verbatim, while the output is exactly `Length` bytes.

**Finding 2 — some archives carry no STRG symbol table.** Four corpus archives (safe,
niji_sound ×3) set `StrgOffset == 0xFFFFFFFF`; their bank/sequence names are numeric. Parse
already keyed the STRG walk and every symbol lookup on `strgOffset != 0xFFFFFFFF` (so the record
symbol-index word is not even read), which is exactly why the serializer treats each sub-table's
record region as an **opaque span** rather than re-emitting per-field: the record layout itself
varies with STRG presence. Serialize emits the header section refs unconditionally (`0xFFFFFFFF`
for the absent STRG) and skips the STRG body.

**Finding 3 — the `0x220B` "end" reference is a real trailing metadata block, not padding.**
Parse reads the 8th INFO reference (`0x220B`) as `InfoEndOffset` and treats it as the end of the
enumerated content. But `[InfoEndOffset, InfoLength)` holds a real archive-wide block (max
sequence/player counts and the like — `0x14` bytes in caravel, `0x2C` in ctr_dash), not zero
pad. It is copied through opaquely, exactly like the STRG lookup tree; the initial serializer
that zeroed it mismatched at `InfoEndOffset` on every archive.

**Finding 4 — the record payloads are opaque, so only the framing is recomputed.** The INFO
records carry structure Parse does not fully model: the CSEQ record has a large unparsed
bank-reference tail (the `CbnkOffset` sub-structure), the CBNK record an 8-aligned trailing word,
and the raw string index is folded into a `TypedName`. Rather than extend per-field retention for
all of that, each sub-table's **record region** (everything past its count + entry-offset array,
up to the next sub-table) is copied through as a span — the same treatment the player/set tables
already got. What Serialize *recomputes* is the framing: every section and sub-table offset/
length, each entry-offset array (from the retained record offsets), the STRG string-record
offsets, and the FILE table's `0x220C` data offset/length words. So the container structure is
provably understood while the not-yet-parsed record internals ride through losslessly — the
honest state of the model, and the same "opaque span for the unparsed region" pattern used at
every level.

**The nesting re-point (the blueprint's flagged new work).** In the 11 grouped archives a CGRP
container blob physically holds its CBNK/CSEQ/CWAR children, and each contained file *also*
appears as its own top-level FILE entry whose data offset points inside the container (4,747 such
nested entries corpus-wide). The FILE section lays out only the **maximal (top-level)** blobs —
the `splitMaximal` rule the commit-0 gap scan proved: sort by start ascending / length
descending, and a blob whose end does not exceed the running max-end of everything before it is
contained in an earlier one. Those are copied at their retained offsets (inter-blob gaps left as
the zero fill the scan proved). A nested entry is **not** copied independently — its bytes come
from the container copy — and its `0x220C` data offset is re-pointed to `f.Offset - (FileOffset
+ 8)`, which resolves inside the copied container. For commit 4 (blobs copied verbatim at their
original positions) that re-point equals the original word; it becomes non-trivial only when a
container is re-laid-out, which is the commit-5 capstone. The alignment rule (`0x20`) was
cross-checked to reproduce every original blob position, but the layout is done **positionally**
(from the retained offsets) so byte-identity does not depend on the rule holding.

**Retention extensions to `Csar::Parse` (all additive, output-identical).** `DeclaredLength`;
the three section placements `StrgOffset`/`StrgLength`/`InfoOffset`/`InfoLength`/`FileOffset`
(FileLength already retained); the 8-entry reference block's slot order (`InfoRefIds`); the five
sub-table start offsets (`Cseq/Cbnk/Cwar/Cgrp/FileTableOffset`, the analogues of the existing
`PlayerTableOffset`/`SetTableOffset`); and `CsarFile::RecordOffset` (each file's INFO record
position, for the `0x220C` re-point). No record-payload retention was needed — the opaque
record-region spans cover the unparsed tails, the CBNK trailing word, and the corrupt-only
out-of-range `0x220C` edge the blueprint noted.

**Harness wiring + the exit contract's final form.** `--verify`'s `trySerialize` seam gained a
`Csar*` parameter: for BCSAR it calls the already-parsed container's `Serialize()` directly (no
span re-construction — there is no span ctor and re-parsing would be redundant). The per-archive
exit rule reached its final stage-1 form: **exit 0 = every DEEP format present (BCSEQ/BCBNK/BCSAR)
matched (`deep_skipped == 0`)**; the permanently-opaque BCWAR/BCWAV/BCWSD/BCGRP children report
SKIPPED informationally and no longer hold an archive short of a pass (the old `skipped == 0`
gate could never be met, since those never re-encode). The exe's `--selftest` and the wrapper's
`-SelfTest` byte-flip proof were generalised to cover the container (a `proveOne` helper over
BCSAR + the first serialisable BCSEQ/BCBNK child); the wrapper's exit-2-contract self-test was
flipped to the exit-0 contract, and its `.DESCRIPTION`/README updated. The `tools/roundtrip-verify`
`README.md` "Status" section moved from "commit 0, everything SKIPPED, exit 2" to "stage-1
complete, exit 0".

**Result + gate (all green).** `--verify` corpus-wide: **BCSAR 82 / 82 whole archives
byte-identical, 0 mismatched** (BCSEQ 20,791 / 20,791, BCBNK 11,136 / 11,136; every archive exit
0; corpus aggregate exit 0 — the milestone). Warning-clean MSVC Release build (`/W3 /WX`). Corpus
A/B vs `HEAD` (`77437b0`, commit 3): **82 archives / 257,125 files byte-identical, stdout/stderr
identical, exit 0** (baseline 76 s, new 60 s) — the added `Parse` retention emits nothing and
`Serialize` is dev-tool-only. Diagnostics goldens **18/18 byte-identical** (exit 0).
`roundtrip-verify -SelfTest` green, including the byte-flip proof on real BCSAR (QueenStream),
BCSEQ and BCBNK children (`roundtrip=1 byteflip_caught=1` each).

**What still separates the model from stage 2's consumer.** The container now round-trips, but
the record payloads (CSEQ bank-reference tails, player/set entries, the `0x220B` block) are
opaque spans, not typed fields — a future stage that *edits* those (re-assigning a sequence's
bank, adding a player) must parse them, not just copy them. And child blobs are copied verbatim
at their original offsets: growing a child (stage 6 write-back) needs the commit-5 deep re-embed,
which re-lays-out children and consumes *computed* lengths — for which `Cbnk` (positional body
reconstruction) would need a relocation path. Neither is required for the byte-identical
round-trip that is the stage-1 proof; both are the natural next parses when a consumer needs to
change bytes rather than reproduce them.

## Suite stage 2 — the dry-player blueprint (2026-07-14 survey)

Read-only survey producing the stage-2 execution plan. The player is a
real-time reinterpretation of `Cseq::Export`'s emit walk consuming the stage-1
models; the seq → bank → wave-archive → sample resolution chain already exists
(`CsarCseq` → `CbnkRecords` → `Cwars`).

**Architecture:** a new `caesar_play` static library (linking `caesar_core`;
the engine stays out of the core so ab-verify/roundtrip-verify keep guarding it
unchanged) + a `caesar-play` offline-render exe. Components: SeqRuntime (the
play-time VM — variable/comparison/[If]/control-flow semantics reused verbatim
from the convert-time VM; the ONE structural change is concurrent tracks
against a shared frame clock instead of the sequential stand-in walk),
VoiceAlloc (24-voice priority pool, refuse-if-front-outranks, verbatim from
the disasm), the per-voice DSP chain (loop-aware fetch → interpolation →
NW4R EnvGenerator → gain/pan → 32,728 Hz float bus), the 160-sample frame
clock (4.889 ms), and one final sinc resample → WAV. Offline render first;
no audio device until the offline path is golden-pinned.

**The load-bearing envelope correction:** the player ports NW4R
`EnvGenerator`/`CalcRelease` directly (127→65535/ms instant; the
DecibelSquareTable/attackTable pair byte-confirmed in the MiiPlaza binary) and
must IGNORE Cbnk's Attack/Hold/DecayTable + ConvertTime — those are SF2
timecent approximations for sf2cute, not engine truth.

**Fidelity inventory** (full table in the survey): exact-already = the whole
VM command space; needs-native = envelopes, the ~462k-event `_t` ramp mass,
tie single-voice, sweep pitch, LFO (one persistent retargetable LfoParam,
pitch depth = depth×range cents), additive pan, bend, portamento, mono/poly,
biquad LPF, fx sends (buses stubbed until stage 3), velocity range, mute,
damper, priority, mid-sequence bank switch, program/Tune. Genuinely unknown:
the console interpolation filter (per-note Interpolation byte + 3dbrew
"polyphase select"; Azahar routes it to linear behind a TODO — ship linear,
capture the truth later via the teakra oracle), the mod2/3/4 curves (stage 4),
the 3DS UpdateTick frame period (160/32728 physically forced, unconfirmed),
player/set table params (default: priority 64, 24 voices).

**Verification:** Net A — deterministic golden-hash renders (seeded, fixed
accumulation order, goldens in %LOCALAPPDATA%, diag-goldens discipline incl.
byte-flip self-test) from the first .wav. Net B — console-capture tolerance
(surround-probe Welch-PSD + envelope-fit precedent), EXCEPT the reverb tail.
**Capture inventory verdict: the old music captures are gone** (scratchpad
casualties; only the surround-probe run.wav survives, and it isn't music).
Net B needs fresh New 3DS captures: BGM_MAIN_Mii_Only_One (the discriminating
1.6 s-gap track), per-instrument isolated notes (also closes the queued
decay-table console spot-check), and the MeetSound SE set.

**Commit order:** Phase I — C1 scaffold targets, C2 single-voice DSP + mix bus
+ WAV out + the golden harness, C3 sequencer spine (notes/rests/tempo/
control-flow/noteWait, concurrent tracks) = **first audible .wav**. Phase II —
C4 EnvGenerator, C5 voice allocator + priority + mono, C6 native pan/vol/
pitch/Tune. Phase III — C7 ramp synthesis (the reusable flattener stage 5
shares), C8 tie/sweep/portamento, C9 LFO, C10 bank switch + velocity range +
mute + LPF. Phase IV — C11 the console tolerance net (needs the new captures).
Explicitly deferred: reverb/delay/surround (stage 3), real LCG + mod curves
(stage 4), real-time device output, IMA-ADPCM/CWSD coverage.

## Suite stage 2 Phase I — the dry player's first audible .wav (2026-07-14)

Executed C1–C3 of the dry-player blueprint: the `caesar_play` engine and
`caesar-play` CLI now render a real BCSAR sequence to an audible `.wav`. Three
commits, each warning-clean on all targets with `caesar` itself byte-identical
(ab-verify baseline exit 0, diag-goldens exit 0 at every commit).

**Commits:** C1 `784d2ed` (scaffold + loader), C2 `9c32155` (single-voice DSP +
mix bus + WAV + Net-A goldens), C3 (this) — the sequencer spine.

### Architecture as built

A `caesar_play` STATIC library links `caesar_core` PUBLIC and lives *outside*
it, so the converter's byte-identical A/B and round-trip guards keep watching
`caesar_core` unchanged — the player is a parallel consumer of the same parsed
models, never a modifier of any export path. Five translation units:

- `Loader.cpp` — read-only archive load + seq→bank→wave-archive→sample resolution.
- `Dsp.cpp` — `resolveVoice` (note→sample), `renderVoice` (loop-aware fetch +
  linear interpolation + trivial gate → native bus), `finalizeToPcm` (final
  resample + 16-bit quantize), `renderSingleNote` (the C2 proof).
- `SeqRuntime.cpp` — the concurrent per-tick VM producing note events.
- `Wav.cpp` — the RIFF/WAVE writer (Cwav::ExportWav's shape, explicit LE).
- `main.cpp` — the CLI.

The rate pipeline follows SUITE-DESIGN: every voice resamples to a float stereo
bus at **32,728 Hz** (linear per-voice interpolation for now — Azahar routes the
console's polyphase to linear behind a TODO, and the blueprint says ship linear,
recover the truth later via the teakra oracle), and **one** final resample takes
the bus to `--rate` (default 48 kHz).

### The loader without Export

`Csar::Export` is the only place children get constructed, and it writes files
as it goes. The player needed the construction+Parse *without* the writes, so
`loadArchive` replicates just that skeleton against the live archive buffer:

- `Csar::Parse` builds the record tree (no I/O, no child construction).
- For each `CsarCwar`: locate the blob (`Files[id].Offset + 12` holds the length
  word; the data span starts 16 bytes before it — exactly Export's arithmetic),
  bounds-check, `new Cwar(borrowed span)`, `Cwar::Parse`, then **manually** loop
  its `CwavRecords` constructing borrowed `Cwav`s and `Cwav::Parse`ing them (which
  decodes PCM into `Channels` and sets `Converted`) — never `ExportWav`. Absent
  (external) wave archives are still recorded as **null slots** in `Csar::Cwars`,
  because a bank resolves a sample's wave archive by *advancing `Cwars.begin()` by
  the stored index* and that positional count must include the nulls.
- `resolveSequence` builds the chosen sequence's `Cbnk` (samples resolve live
  against the decoded `Cwars`, no `.wav` re-read) and its own `Cseq`.

`ParseContext` frames stay balanced by RAII: `LoadedArchive` declares
`ctx → csar → bank → seq`, so reverse destruction pops seq/bank first, then
`~Csar` frees the wave archives it built, then the context outlives them all.
`cout` (which the constructors echo filenames to) is silenced during the load
with a restoring `ostringstream` guard; `cerr` errors still surface. Loader
diagnostics are accepted collateral of a new surface — they are not pinned.

`resolveVoice` mirrors `Cbnk::Export`'s SF2 resolution exactly: the instrument's
key-split zone whose `[StartNote, EndNote]` contains the key (uniform over the
0x6000/0x6001/0x6002 instrument types), then the live `Cwav` via the *same*
positional `Cwars` index. Pitch = `2^((key − rootKey)/12) × Tune` folded into the
sample-rate ratio; gain = `velocity/127 × zoneVolume/127`; loop = `SampleMode`
odd with valid `[LoopStart, LoopEnd)`, else one-shot.

### The resample choice

A Blackman-Harris-windowed sinc, HALF = 16 (32 taps), evaluated through a
2048-phase precomputed kernel table, cutoff `min(1, outRate/32728)`. Rationale:
the mix bus is band-limited to the native Nyquist (16.364 kHz) *by construction*,
so for the common upsample (48/96 kHz) the interpolation is provably transparent;
Blackman-Harris gives ~ −92 dB sidelobes (no Bessel needed, unlike Kaiser); the
phase table keeps it fast and fully deterministic (no per-sample transcendentals
on the hot path). It sits far below the real accuracy ceiling (the per-voice
linear interpolation and the not-yet-native envelope), so it is not the limiter.
16-bit quantize is clamp-to-[−1,1] then `lround(x·32767)`.

### The sequencer spine (C3)

The one structural change from `Cseq::Export`'s sequential stand-in walk:
**concurrent tracks against a shared 160-sample frame clock.** Each frame
(4.889 ms) a fractional-tick accumulator advances by `tempoBPM/60 × timebase ×
160/32728` ticks; on each whole tick every open track is stepped until it blocks
on a note/rest. Note-ons are stamped at the frame-quantized sample position
(this *is* the console model — the sequence runtime updates once per DSP frame),
and gate length = `noteLength × samplesPerTick`. Phase A runs the whole VM to
produce note events; Phase B renders each event's voice into the bus in event
order (deterministic accumulation). Defaults: tempo 120 BPM, timebase 48 (the
converter's own fallbacks); noteWait **on**; per-track program 0; cmpFlag true.

The 48-slot variable file keeps the converter's scoping — slots 0–31 shared
across the single player, 32–47 per track — and here the concurrency makes global
writes naturally visible (Export's sequential walk was the stand-in for exactly
this). The `[If]` gate, the 12 arithmetic and 6 comparison ops, Var/Rnd argument
resolution (Rnd → range midpoint, PRNG-free), and the counted/spin-loop bounding
(vmVersion + per-jump-site retake budget) are ported near-verbatim from
`Cseq::Export`. An **unconditional** backward jump to already-played code is the
whole-song loop: the track renders its body once and ends (the max-seconds cap
catches everything else). Call/Return keep a per-track stack; a stray Return ends
the track, exactly as Export does.

**Commands executed:** notes 0x00–0x7F, 0x80 rest, 0x81 program, 0x88 OpenTrack,
0x89/0x8A/0xFD/0xFF jump/call/return/fin, 0xB0 timebase, 0xE1 tempo, 0xC7
note-wait, 0xFE alloc-mask (consumed), and the extended 0xF0 VM (0x80–0x8B,
0x90–0x95).

**Commands safe-skipped (and why — none bear time, so the cursor never
desyncs):** every parameter/effect command is instant, so skipping it only omits
audio, never mis-times the stream. In `BGM_DEN_RESULT`/`BGM_MAIN_Mii_Only_One`
the live skips were **0xC0 pan, 0xC1 track volume, 0xD5 expression, 0xD9 reverb
send**. Their homes: pan/vol/expression → **C6** (native pan/vol/pitch/Tune);
reverb send (0xD9/0xDA/0xDE) and 0xC2 master vol + 0xD7 span → **stage 3** (fx
buses/reverb/surround); 0xC3/0xC4/0xC5 bend/RPN and 0xE3 sweep + 0xC9/0xCE/0xCF
portamento → **C6/C8**; 0xCA–0xE0 LFO family → **C9**; 0xB6 mid-sequence bank +
0xB3 velocity range + 0xDD mute + 0xB4/0xB5/0xD8 biquad/LPF → **C10**;
0xB1/0xD0–0xD3/0xFB envelope stage overrides → **C4**; 0xC6 priority + 0xB2 mono/
poly → **C5**; the extended mod2–4/userproc family → **stage 4**. The CLI prints
the skipped set per render; `RenderStats::skippedOps` carries it for the report.

### C3 render evidence

`BGM_DEN_RESULT` (MeetSound.bcsar, MiiPlaza) is the pinned audible proof — chosen
because it **ends naturally** (a track's unconditional backward jump closes the
whole-song loop, so the body renders exactly once), sets a **real tempo**
(140 BPM, not the 120 default), and runs 10 concurrent tracks:

- 419 notes fired, **0 dropped**; 10 tracks; timebase 96; 6437 ticks.
- Rendered 29.20 s. Expected tick-length duration = `6437 / (140/60 × 96)` =
  **28.74 s**; the 0.46 s remainder is the final notes' gate/tail — **duration
  matches tick-length at tempo.**
- Audibility (programmatic): overall RMS **0.30**, per-second RMS swings 0.15–0.58
  (dynamic musical structure, not a drone), ~29 energy-onset transients. Peak
  clips at full-scale — expected for the dry polyphonic sum without C6 track/
  master volume or a stage-3 limiter; documented, does not affect determinism.

FluidSynth structural comparison: `SE_SQUARE_CONGRATULATION` rendered by
`caesar-play` is **2.61 s**, byte-for-byte the same *duration* as its FluidSynth
render in `caesar_AB_MiiPlaza/…__FULLFIX.wav` (2.61 s), with correlated early
onsets (caesar-play 0.06/0.16/0.26/0.36 s vs FluidSynth 0.06/0.22/0.34/0.42 s).
The sequence timing lines up; the onset-count difference is the missing native
envelope (C4) and the clipping, not a timing error.

`BGM_MAIN_Mii_Only_One` (the blueprint's Net-B discriminator) also renders
cleanly (591 notes, 6 tracks) but loops forever, so it hits the `--max-seconds`
cap rather than ending — kept out of the golden set in favour of the
finite-length `BGM_DEN_RESULT`.

### Golden inventory (Net A — `tools/play-goldens`, local under %LOCALAPPDATA%)

- `note-caravel` — `--render-note` on caravel (F-Zero): the C2 single-voice DSP,
  one note at its root key. sha stable through C3 (the DSP is untouched by the
  sequencer), which the harness confirms.
- `bgm-den-result` — `--render BGM_DEN_RESULT --max-seconds 120`: the C3 audible
  proof (finite ~29 s render).
- `se-square` — `--render SE_SQUARE_CONGRATULATION`: the small FluidSynth-
  comparison SE.

The harness runs each render **twice** and requires byte-identical output (the
determinism guard), verifies exit codes, and its `-SelfTest` plants a golden flip
and confirms detection. Nothing corpus-derived is committed — only the script +
README are in the repo, exactly like ab-verify/diag-goldens.

### Whole-song-loop / cap policy

Sequences loop forever by design. Policy: an **unconditional** backward jump to
already-played code ends that track (render the loop body once); when all tracks
end, the render stops with a short voice tail. A sequence with no such natural
end (or a loop longer than the cap) stops at `--max-seconds` (default 300) and
says so. This gives finite, deterministic renders for the common case and a hard
safety bound for the rest.

### Handoff for Phase II

- **C4 — NW4R `EnvGenerator`** is the load-bearing next step. `renderVoice` today
  applies only a ~2 ms linear declick at both gate edges (explicitly *not* an
  envelope). Port `EnvGenerator`/`CalcRelease` directly (127 → 65535/ms instant;
  the DecibelSquareTable/attackTable pair is byte-confirmed in the MiiPlaza
  binary) and **ignore** `Cbnk`'s Attack/Hold/Decay/ConvertTime — those are SF2
  timecent approximations, not engine truth (see the blueprint). The note record
  already carries raw Attack/Decay/Sustain/Hold/Release bytes; `resolveVoice`
  should hand them to the voice. This also fixes the current hard-gate one-shots.
- **C5 — the 24-voice priority allocator.** C3 allocates voices freely (one per
  note event, unbounded). Add the pool (24, confirmed), the priority-sorted active
  list, and the refuse-if-front-outranks steal rule (verbatim from the disasm).
  0xC6 priority and 0xB2 mono/poly feed this and are safe-skipped today.
- **C6 — native pan/vol/pitch/Tune.** Wire 0xC0/0xC1/0xC2/0xD5/0xDC and the
  combinePan logic into per-voice gain/pan; this also resolves the current dry-sum
  clipping (track/master volume attenuate the mix).
- **Deferred within Phase I scope (noted, not blocking a BGM render):** the
  re-roll/gatedExits loop-escape (matters only for a few Pokémon SE files, not
  BGM); tie (0xC8) single-voice legato → C8; mid-note tempo changes affecting an
  already-scheduled gate length (gate is computed at note-on); sub-frame note
  timing (frame-quantized by design). A lazy per-bank wave-archive decode (the
  loader decodes *all* internal wave archives up front, like Export) would cut
  load time on large archives — a clean optimization when it matters.

## Suite stage 2 Phase II — the "mostly right" milestone: envelope, pool, gain/pan/pitch (2026-07-14)

Executed C4–C6 of the dry-player blueprint. The player now shapes notes with the
real engine envelope, contends for the true 24-voice pool, and mixes with native
gain/pan/pitch — the blueprint's "mostly right" tier. Three commits, each
warning-clean on all targets with `caesar` itself byte-identical (ab-verify
257,125 files + diag-goldens 18/18 at every commit). play-goldens deliberately
recaptured per commit (renders change by design), with the diff inventoried below.

**Commits:** C4 `4f5da8b` (EnvGenerator), C5 `0e636e5` (24-voice pool), C6 (this).

### C4 — the NW4R EnvGenerator (the load-bearing correction)

`renderVoice` ported the NW4C/NW4R `EnvGenerator` in place of Phase I's ~2 ms
declick gate. Phases: Attack (per-ms `mValue *= attackTable[a]` toward 0, snap at
`> -1/32`), Hold (dwell at peak for `round((h+1)²/4)` ms), Decay (rate down to the
sustain target), Sustain (hold), Release (rate down on note-off), updated once per
DSP frame (4.889 ms), gain linearly ramped across the 160 samples of each frame.
The player **ignores** Cbnk's `Attack/Hold/Decay/ConvertTime` (those are sf2cute
timecent approximations).

**Constant provenance (every constant documented inline in `Dsp.cpp`):**

- `DecibelSquareTable[128]` (s16) and `attackTable[128]` (f32): **read
  byte-for-byte from StreetPass Mii Plaza `code.bin`** at vaddr `0x328844` /
  `0x328944` (file offset vaddr − `0x100000`) — the exact addresses
  `NW4C-disasm-handoff.md` records. Head/tail match its fingerprint
  (`-723,-722,-721,-651,…,-1,0`; `0.9992175…0.0`). This is the strongest possible
  provenance (the console binary itself), not a formula reconstruction.
- `CalcRelease`: ported verbatim (127 → 65535/ms instant; 126 → 24; x<50 →
  (2x+1)/128/5; else 60/(126−x)/5), **re-confirmed by this session's own capstone
  disasm at `0x201D60`/`0x201E3C`**. One curve serves decay and release.
- `SetAttack` = `mAttack = attackTable[a]` (disasm `0x201DD8`), `SetHold`
  = `round((h+1)²/4)` ms (disasm `0x201D40`) — both re-disassembled this session.
- **Amplitude conversion = `10^(mValue/400)`** (the decibel-square / *power*
  domain — the "square"). Derived numerically: `10^(DecibelSquareTable[s]/400)`
  tracks `s/127` to <1 % across all 128 sustain levels (e.g. s=16→0.1259 vs
  0.1260; s=32→0.2527 vs 0.2520), i.e. the sustain byte maps ~linearly to
  amplitude. The `/40`-vs-`/20` split of `GetValue()=mValue/10` is flagged for
  Net-B. `0x14AFC8` (the doc's "sustain calc") turned out to be the **pan** L/R
  sqrt calc, not the volume conversion — corrected here.

Per-track ADSHR overrides wired (converter drops them, no MIDI equivalent): `0xD0`
attack / `0xB1` hold / `0xD1` decay / `0xD2` sustain / `0xD3` release latch a track
override the next note uses; `0xFB` resets. **Proof:** an isolated note traces a
clean attack→hold→decay→sustain envelope; a `release`-127 note reaches Done in one
frame (4.9 ms) with no 3.5 s fake; `BGM_DEN_RESULT` extends 29.2 s → 34.9 s (the
new release tails).

**Flagged for Net-B (chosen, unconfirmed against this binary):** the attack-start
floor (`-2000`), the `-1/32` attack-done threshold, the per-frame vs integer-ms
update cadence, and the amplitude `/40`-vs-`/20`. Decay/sustain *timing* is
independent of the floor (it uses the fixed `DecibelSquareTable` range), so only
slow-attack rise-time and the release tail-to-silence carry that uncertainty.

### C5 — the single 24-voice priority pool (verbatim from the RE)

Replaced C3/C4's unbounded per-note allocation with one 24-voice pool
(`NW4C-disasm-handoff.md` session 3, "the Wii crib HOLDS", 0 refutations): reuse a
free voice; else take the **front** of the priority-sorted active list (lowest
*current* priority, released voices dropped to priority 1); **refuse if the front
outranks the requester** (the note silently does not sound); else evict the front.
Priority = playerPriority(64) + the track's `0xC6` value. `0xB2` mono re-triggers
the track's single voice (its previous note releases at the new note-on). The
allocator is an extracted, testable free function `play::allocateVoicePool` over a
public `PoolVoice`. Tie-break among equal priority: the **oldest** (lowest
allocation index) is stolen — a deterministic FIFO-within-priority choice, flagged
for Net-B (the sorted-insert tie order was not byte-traced).

**Stress evidence** (scratchpad harness driving `allocateVoicePool` directly):
30 simultaneous uniform-priority notes → exactly 24 survive, the 6 oldest dropped;
24 held priority-100 notes + a priority-50 latecomer → **refused** (front
outranks); 20×prio-100 + 4×prio-30 held + a prio-64 requester → steals a prio-30
voice, never a prio-100; 40 time-spaced notes → zero drops. Corpus:
`BGM_DEN_RESULT` peaks 24/24 and steals 42 voices — **all releasing tails (0 still
held)**, so no audible note is lost, only inaudible tails truncated at saturation
(RMS unchanged 0.2914). `BGM_MAIN_Mii_Only_One` peaks 18/24, no steals.

### C6 — native pan / volume / pitch / Tune

Track volume (`0xC1`), master volume (`0xC2`) and expression (`0xD5`) each convert
through the **same decibel-square domain as the envelope** —
`amp = 10^(DecibelSquareTable[byte]/400)` — and multiply into the voice gain
(multiplying per-source linear gains ≡ summing their decibel contributions, the
NW4R volume model). Velocity → `(vel/127)²` (linear-squared, the NW4R precedent per
the blueprint; flagged). Pan is additive — the note's own `CbnkNote.Pan` plus the
track `0xC0` + init `0xDC` pans as offsets from centre (the `combinePan` model) —
split into L/R by a standard **equal-power cos/sin** law; the engine's actual curve
is a sqrt polynomial (disasm `0x14AFC8`, `pan*0.008` normalisation), flagged for
Net-B. Pitch: `0xC4` bend scaled by the `0xC5` range (RPN 0,0; default 2 semitones)
plus `0xC3` coarse-tune (RPN 0,2) fold into the playback step as a one-shot offset
at note-on (continuous bend ramps are C7/C8). **Note the blueprint said "0xC4/0xC3
bend/range"; the converter's own RPN mapping makes `0xC5` the range (sensitivity)
and `0xC3` the coarse-tune transpose — wired per the code, not the label.**

**Clipping (before → after):** `BGM_DEN_RESULT` peak-clip fell from **21,444
samples (0.64 %)** at C4 to **11 samples (0.0003 %)** at C6; RMS 0.2914 → 0.1213
(≈ −18 dBFS); with a real stereo field (L/R RMS 0.098/0.141, 31 % spread). The
residual 11 samples are transient voice-alignment peaks the **console DSP also
hard-clamps** — the engine has no soft-clip, so none was added (`finalizeToPcm`'s
hard clamp is the faithful behaviour). Absolute output-level calibration is a
Net-B item.

### Golden diff inventory (`tools/play-goldens`, Net A)

- **C4:** all 3 renders move — the envelope replaces the declick gate on every
  note (`note-caravel`, `bgm-den-result`, `se-square`).
- **C5:** only `bgm-den-result` moves — the 42 release-tail truncations at pool
  saturation; `note-caravel` (single note) and `se-square` (small SE) are
  unchanged (no pool pressure). A clean inventory.
- **C6:** all 3 move — velocity², decibel-square volumes and equal-power pan
  change every note's gain/pan.

Every commit's renders are byte-identical run-to-run (the harness double-render
determinism guard), and `caesar` stays byte-for-byte unchanged throughout.

### Handoff for Phase III

- **C7 — ramp synthesis (`_t` suffix).** The ~462k `_t` events (volume/pan/pitch
  ramps) are still one-shot at note-on; C7 flattens them into per-frame parameter
  ramps (the reusable flattener stage 5's `.it` export shares). The per-voice mix
  params are currently latched once at note-on (`NoteEvent.volAmp`/`panOffset`/
  `pitchSemitones`); C7 will need them to evolve over the note's life.
- **C8 — tie / sweep / portamento.** `0xC8` tie (single-voice legato, one voice
  both edges), `0xE3` sweep pitch, `0xC9`/`0xCE`/`0xCF` portamento. The mono
  re-trigger (C5) is the nearest existing machinery.
- **C9 — LFO.** The `0xCA`–`0xCD` + `0xE0` family (still safe-skipped): one
  persistent retargetable `LfoParam`, pitch depth = depth×range cents (per the
  vibrato-gating memory). `0xCC` target routing already parsed by the converter.
- **C10 — bank switch + velocity range + mute + LPF.** `0xB6` mid-seq bank,
  `0xB3` velocity range, `0xDD` mute, `0xB4`/`0xB5`/`0xD8` biquad/LPF.
- **Still safe-skipped after Phase II:** `0xCA`/`0xCB`/`0xCC`/`0xCD`/`0xE0` (LFO →
  C9), `0xD9` reverb send (→ stage 3). Everything else a `BGM_DEN_RESULT` /
  `BGM_MAIN_Mii_Only_One` render touches is now native.
- **Net-B flagged unknowns accumulated:** envelope floor / attack-done threshold /
  update cadence / amplitude `/40`-vs-`/20`; velocity linear-vs-squared; the pan
  sqrt-polynomial vs equal-power; absolute output level; the pool sorted-insert
  tie order. All are calibration questions the console captures (Phase IV) settle;
  none blocks a structurally-correct render.

## Suite stage 2 Phase III — the fidelity mass: `_t` ramps, tie/sweep/portamento, LFO, track features (2026-07-14)

Executed C7–C10 of the dry-player blueprint. The per-track parameters became
**live**, tie/sweep/portamento/LFO render, and the remaining track features
(bank switch, velocity range, mute, LPF, damper) are native. Four commits, each
warning-clean on all targets with `caesar` itself byte-identical (ab-verify
257,125 files + diag-goldens 18/18 at every commit). play-goldens recaptured per
commit; the golden set grew from 3 to 7 with a repro pinned per feature.

**Commits:** C7 `be68c98` (ramp synthesis + live modulation), C8 `4f71097`
(tie/sweep/portamento), C9 `bb45c56` (LFO), C10 `19aa58d` (bank/velrange/mute/
LPF/damper).

### The one structural change: live per-frame modulation (C7)

Phase II latched volume/pan/pitch into each `NoteEvent` at note-on. C7 replaces
that with a **reusable timeline-flattener** (`play::ParamCurve`, the struct the
blueprint says stage 5's `.it` export shares): each track parameter is a
piecewise-linear function of absolute bus-sample position. A plain command is a
zero-duration step; a `_t`-suffixed command (`Suffix2` Time/TimeRnd/TimeVar, whose
trailing s16 is the duration in **ticks**, converted to samples at the current
tempo) glides from the curve's current value to the target. `renderVoice` now
samples the voice's `TrackTimeline` (+ the sequence-wide master-volume curve)
**every frame** through a new `VoiceMod`, so a mid-note parameter change follows
the note — the engine model — instead of being frozen at onset. The single-note
DSP proof (`VoiceMod` null) is byte-for-byte unchanged, so `note-caravel` stays
identical across all four commits; the sequence renders move only where a track
actually modulates a sounding voice.

**The ramp-domain finding (C7).** NW4R ramps the stored **control value** (the
0..127 byte) linearly and converts it through the console-read `DecibelSquareTable`
each frame — so a `_t` glide is linear in the byte domain, not in dB. Verified
numerically against the exact table (the same bytes read from the MiiPlaza binary
at C4): a linear-byte volume fade is amplitude-linear to **<1 %** across the range,
because the table is calibrated so `10^(table[b]/400) ≈ b/127` — *except at the
floor*, where byte 0 lands at **−36 dBFS** (the table minimum, `10^(−723/400)`),
not digital silence. So a volume fade to 0 is not silence; the envelope release is
what reaches silence. Evidence class: **NW4R precedent** (the MoveValue linear-in-
control-value smoothing) + a numeric check against the **binary-read** table; the
ramp routine itself was not byte-read (the disasm doc stopped at the variable VM),
so the *domain choice* is documented and flagged. Corpus `_t` ramps are sparse
per-track (the 462k are spread thin; the heaviest sampled track has ~13); the
render witness is `SE_BossVo_KaenAttack` — a single ~10 s (1000-tick) `0xC1` fade
that now glides smoothly to silence where at C6 the volume was frozen at note-on.

### Tie, sweep, portamento (C8) — evidence per feature

- **Tie (`0xC8`)** — one continuous voice across tied notes: the first tied note
  opens a region, each later one retunes the LIVE voice to its key (a stepped
  semitone offset on a per-region pitch curve) with **no re-attack**; both edges of
  `0xC8`, a Fin, and the track end close it (the v0.5.1-settled both-edges-release).
  Evidence: **document** (the converter's tie machinery, `Cseq.cpp:910-924,
  1384-1403`, and the NW4R `SeqTrack::NoteOn`/`UpdateChannelLength` semantics it
  cites). Measured on `SE_Map_WarpstarUp2`: 246 tied notes that at C7 each
  re-attacked and stole a voice (peak 24/24, 222 steals) collapse into **3
  continuous voices, 243 no-attack retunes, ZERO steals** — the continuous glide,
  at the voice level.
- **Sweep (`0xE3`)** — a signed 1/64-semitone intra-note ramp gliding to nominal
  over the note's gate; **portamento (`0xC9`/`0xCE`/`0xCF`)** — a glide from the
  origin key (0xC9's, else the previous note's) to the note's key. Independent and
  additive (the 2026-07-11 research). Evidence: **precedent, flagged** — the disasm
  doc records no sweep/portamento address, so the portamento time→duration mapping
  is a tick-count glide chosen against NW4R precedent and flagged for the capture;
  a 40-archive sample found **no clean 0xE3 sweep repro** (it is genuinely rare),
  so sweep is verified against the 1/64-semitone spec + the glide math, not a
  corpus render.

### The LFO (C9) — controlled proof

ONE `LfoParam` per track (depth `0xCA` / rate `0xCB` / range `0xCD` / delay `0xE0`
in 5 ms units / target `0xCC` = pitch|volume|pan), stored as live curves that
**persist across a retarget** — a value commanded on any target survives the switch
(the converter needed a wire/shadow model for this; the player just keeps the
values). Applied per frame by a **four-quadrant sine** (the high-resolution limit
of NW4R's 32-step quarter table). Evidence: **precedent, flagged** — the disasm doc
records no LFO/sine/rate address, so the rate→Hz constant and the sine resolution
are NW4R-precedent. The proof is a **controlled test** (a synthetic sine driven
through the REAL `renderVoice` with a known LFO): the vibrato rate is exactly linear
in the commanded rate — 64→5.01, 32→2.51, 96→7.52 Hz (5/64 Hz per unit) — the peak
pitch deviation is **depth × range cents** (10×5→±49, 20×5→±96, 10×10→±96), and the
targets route correctly (0 → 386-cent pitch FM; 1 → 20 % amplitude swing, no pan;
2 → 0.68 L/R balance swing). `depth × range` is clamped to ±1 octave defensively.

### The remaining track features (C10)

- **Bank switch (`0xB6`)** — the headline. The loader now builds + caches any
  `CbnkRecords` bank on demand (`getBank`); each track carries a current bank index;
  Phase B resolves every note against the track's live bank. Evidence:
  **binary-behaviour** — the 0xB6 arg is a **global `CbnkRecords` index**, confirmed
  empirically: `SEQ_M_ZUKAN_TEST_NG1` goes from 12/12 notes DROPPED (the switch
  target's instruments unreachable in the default bank) to **0 dropped** once the
  switch loads the right bank; `SEQ_M_BLACKBOARD1` resolves all 122 notes across 5
  switches, `SEQ_M_TONIGHT1` 276 across 3. A switch to an **external** (not-in-
  archive) bank honestly drops those notes rather than sound the wrong patch (so a
  few sequences drop MORE than at C9 — correct, not a regression).
- **Velocity range (`0xB3`)** scales note-on velocities (127 = identity);
  **mute (`0xDD`)** suppresses a track's notes while time still advances;
  **damper (`0xDF`, threshold ≥64)** defers a note's release until the pedal lifts
  (a gate extension). Evidence: **document** (the task spec + the converter's
  threshold note); simple, correct by construction.
- **LPF cutoff (`0xD8`) + biquad (`0xB4`/`0xB5`)** — a standard **RBJ low-pass
  biquad** (187.5 cents/unit, cutoff clamped to [0,1] of Nyquist per the converter,
  64 = open). Evidence: **chosen, flagged** — the disasm doc has no filter topology,
  so the RBJ topology + Butterworth Q are flagged; `0xB4`/`0xB5` (biquad type/value)
  fold into the same LPF path since the type mapping is unknown. Controlled proof:
  the high/low band-energy ratio falls **0.11 → 0.023 → 0.0022** as the cutoff drops
  64 → 48 → 32. `0xFB` envelope reset was already wired at C4.

### Golden inventory (Net A — `tools/play-goldens`, 7 renders, 4 source archives)

- `note-caravel` — the C2 single-voice DSP proof; **unchanged through C7–C10** (the
  `VoiceMod`-null path is untouched), which the harness confirms every commit.
- `bgm-den-result` — moved at C7 (live modulation of sustaining notes) and C9 (it
  drives the LFO); a finite ~35 s MeetSound render.
- `se-square` — a small MeetSound SE carrying 6 `_t` ramps; moved at C7.
- `ramp-kaen` (`SE_BossVo_KaenAttack`, Torte) — the C7 ramp witness (a ~10 s fade);
  also ties, so it moved again at C8, and drives the LFO, so again at C9.
- `tie-warpstar` (`SE_Map_WarpstarUp2`, Torte) — the C8 tie witness.
- `vibrato-zelda` (`SEQ_M_ZELDA1`, SoundData1) — the C9 LFO witness.
- `bank-blackboard` (`SEQ_M_BLACKBOARD1`, SoundData1) — the C10 bank-switch witness
  (122 notes, 5 switches, 0 dropped).

Every render is byte-identical run-to-run (the double-render determinism guard) and
the `-SelfTest` plant-a-flip check passes at each commit; nothing corpus-derived is
committed (only the script + README).

### Handoff for Phase IV

- **C11 — the console-tolerance net** is BLOCKED on fresh New 3DS captures (the old
  music captures are gone). Ask the user for: `BGM_MAIN_Mii_Only_One` (the
  discriminating 1.6 s-gap track), per-instrument isolated notes (also closes the
  queued decay-table spot-check), and the MeetSound SE set. Method precedent:
  Welch-PSD + envelope-fit against the capture, EXCEPT the reverb tail (stage 3).
- **Flagged unknowns the captures recalibrate** (all chosen-and-documented, single
  constants where possible, none structurally blocking a correct render): the LFO
  **rate→Hz** constant (`kLfoRateHz = 5/64`) and the sine resolution (continuous vs
  NW4R's 32-step table); the **portamento** time→duration mapping; the **LPF/biquad
  topology** (RBJ) + Q; the **velocity** `(vel/127)^2` law; the **pan** sqrt-
  polynomial vs equal-power; the envelope **floor / attack-done / update cadence /
  amplitude `/40`-vs-`/20`**; **absolute output level**; the pool **sorted-insert tie
  order**; and the console **interpolation filter** (ship linear; recover via the
  teakra oracle).
- **Known small approximations** (noted, not blocking): a re-opened track's timeline
  resets, so notes from its first opening see the reset curves (extremely rare);
  velocity retune inside a tie region is not modelled (pitch retune is); mute
  suppresses only NEW notes (a sounding voice is not retroactively silenced); a
  mid-ramp tempo change slightly mis-sizes a `_t` duration (converted once at the
  command tick). All are single-line fixes if a capture ever shows them.

## Suite stage 2 Phase IV (part 1) — the console-tolerance net, built, self-validated, and run against the real captures (2026-07-14)

Executed C11 of the dry-player blueprint: the Net-B console-tolerance harness
(`tools/console-tolerance/`), built and **self-validated before depending on any
capture**, then run against the two console captures that turned out still to
exist. No C++ changed — this is dev tooling, `caesar` byte-for-byte unchanged
(ab-verify + diag-goldens + play-goldens all exit 0; the harness adds no build
input, so the play-goldens/diag-goldens freshness gates see nothing stale).

### What it is

`console_tolerance.py` (numpy only — every DSP primitive is hand-rolled on
`numpy.fft`, exactly like `tools/surround-probe`)
ingests a New 3DS line-in capture of a sequence and a `caesar-play --render` of
the same sequence, and verdicts them to the stage-2 criterion: **match within
tolerance, EXCEPT the reverb tail.** A PowerShell driver
(`console-tolerance.ps1`) renders each captured sequence at the capture's own
sample rate and runs the analyzer, with the ab-verify/play-goldens discipline
(build-freshness gate, Stop-funnel, exit 0/1/2, `-AllowStaleExe`).

**Alignment** (captures have unknown lead-in / gain / clock): bring the capture
to the render rate; integer onset-lag; a **scale-search cross-correlation of the
two onset-strength envelopes** for the tempo/clock ratio (continuous, so it is
robust to the density/reverb mismatch that defeats discrete onset-peak matching);
a global gain offset over the trusted window.

**Metrics and tolerances** (each with a reasoned reverb exclusion):

| Metric | Validates | Pass tolerance | Reverb handling |
|---|---|---|---|
| envelope-fit | envelope shape; tracks output level | median-subtracted shape residual <= 3.0 dB (music) / 6.0 dB (short note); dB-slope in [0.85, 1.15] | trusted = render above floor+6 dB, below peak-1 dB, before the last shared onset; frames where the console sits > 4 dB above the render are reverb-dominated -> excluded |
| onset-timing | tempo / frame-period / clock | \|slope-1\| <= 1.0 %; xcorr >= 0.08 floor; needs >= 4 onsets over >= 1 s | onsets are attacks; a single note is not a tempo (N/A) |
| psd-distance | spectral fidelity (interp/pan/velocity) | per-channel MAGDEV <= 6.0 dB (median-subtracted, 100-14000 Hz, over the body) | body only; median-subtraction removes level |
| loudness | dynamics realism (EMPTY_LANDSCAPE precedent) | \|d(p95-p50)\| <= 4 dB, \|d(p95-p25)\| <= 6 dB over the trusted body | upper distribution only — reverb fills valleys, so a valley-depth range always reads the dry render as "more dynamic"; that is the reverb exception, not a fault |
| reverb residual | *report only — stage 3's target* | never fails | the console energy where the dry render is silent (trailing tail AND interior all-voices-off gaps), relative to body energy |

The reverb exception is realised three ways, all so the exception cannot mask a
real fault: (1) the trusted window's lower bound is the render's own floor, so the
render-silent tail is excluded by construction; (2) within the window, only frames
where the *console* exceeds the *render* are excluded (a padded/wrong envelope,
where the *render* is louder, still fails); (3) the reverb residual is computed and
reported separately over every render-silent frame, never contributing to pass/fail.
The envelope is lightly smoothed (~15 ms) so the fit measures the ADSHR-scale
shape, not 5 ms micro-structure a reverb reshapes.

**Per-flagged-unknown diagnostics** emitted alongside the verdict: output level
(the render-vs-console gain), pan (L/R RMS ratio -> sqrt-poly vs equal-power),
vibrato/tremolo rate (1-12 Hz modulation FFT -> `kLfoRateHz = 5/64`), exposed-tail
decay time (exp-grid fit aligned at the -25 dB crossing — the EMPTY_LANDSCAPE /
Only_One precedent — reported for console AND render since release+reverb are not
separable from the tail alone), and an interpolation HF-energy proxy. Velocity and
portamento are flagged as needing dedicated repros (>= 2 isolated notes / a glide SE).

### The fixture-realism discipline (the 2026-07-11 lesson)

`--self-validate` synthesizes a fake "console capture" from a real render by
applying the **whole capture chain** — resample to the capture rate, a -6 dB gain,
the surround-probe's measured **-85 dBFS** noise floor, a 37 ms lead-in, **+-50 ppm**
clock drift, and a synthetic exponential reverb tail (-20 dB send, tau 0.4 s) so the
reverb-exception path is exercised. This is a direct answer to the 2026-07-11
surround-probe lesson (the synthetic validation passed but the real capture broke
the segmenter because the fixture was unrealistic): an idealized fixture is
worthless. The synthetic noise is seeded, so the whole self-validate is
deterministic (byte-identical run to run).

**Self-validation evidence** (on two real `caesar-play` renders as the base,
`BGM_DEN_RESULT` and `BGM_DEN_MAP`, plus the short SE `SE_SQUARE_CONGRATULATION`):
the realistic fixture PASSES all applicable metrics (e.g. base_map envelope 1.11 dB,
tempo slope 1.0000, PSD 0.20 dB, loudness d<=0.2 dB), and the three negative controls
each FAIL their named metric — a **wrong-tempo** render (retimed 2 %) fails
onset-timing (slope 0.9805 = 1/1.02, correctly recovered), a **padded-release**
render fails envelope-fit (and ONLY envelope-fit on the music bases — clean
attribution), and a **different sequence** fails. Exit contract verified:
0 pass / 1 out-of-tolerance / 2 harness-error (bad input, missing numpy, any
exception -> 2, never a false pass).

Two design corrections found during self-validation (both real): a relative-to-max
onset threshold made the dry render's single-dominant-transient yield a sparse
clustered onset set while the reverb'd console yielded a dense spread one — the
scale-search cross-correlation replaced discrete peak-matching to fix it; and a
single percussive note's ~4 clustered strength peaks spuriously triggered
onset-timing, fixed by requiring the onsets to span >= 1 s.

### The real captures (the "gone" captures were not gone)

Mid-task the user surfaced the 2026-07-08 captures at
`...\MiiPlaza\sound\MeetSound\BANK_BGM\`: `BGM_MAIN_Mii_Only_One_console.wav` and
`EMPTY_LANDSCAPE_console.wav`, both **192 kHz / 16-bit stereo** New 3DS line-in.
The harness reads 16-bit at 192 kHz directly and its default `-CapturesDir` now
points there. First dry-player-vs-console comparison (tolerances were calibrated on
synthetic fixtures + the self-validate bases, NOT on these captures):

| Capture | envelope | onset (tempo) | psd | loudness | verdict | reverb residual |
|---|---|---|---|---|---|---|
| `BGM_MAIN_Mii_Only_One` (60.5 s) | 2.31 dB | slope **1.0000**, 450 onsets | L/R 0.81 dB | dmbp 1.2 / drange 0.5 dB | **PASS** | **-35.6 dB** over 3.08 s (the ~51 s gap) |
| `BGM_DEN_EMPTY_LANDSCAPE` (29.1 s) | 2.33 dB | slope **1.0000**, 132 onsets | L/R 2.59 dB | dmbp 1.1 / drange 0.9 dB | **PASS** | **-6.0 dB** over 4.61 s |

Both PASS all four metrics — a strong, honest first result (not tuned to these
files). What the numbers say about the flagged constants:

- **Tempo / frame-period: confirmed.** The onset-timing slope is exactly 1.0000 on
  both, so the 120 BPM default and the physically-forced 160/32728 frame period are
  right against hardware.
- **The reverb residual is stage 3's target, and it is quantitatively the
  2026-07-08 finding.** It is a modest -35.6 dB on the sparse `Only_One` (mostly the
  ~1.6 s all-voices-off gap at ~51 s, where the console rings and the dry render is
  silent) but a large **-6.0 dB** on the dense `EMPTY_LANDSCAPE` pads — the
  numerical form of "the console's sustain there is carried heavily by DSP reverb a
  soundfont cannot encode." The dry player is *correctly* dry; the gap is exactly
  the reverb stage 3 must model.
- **Interpolation filter: the capture shows HF energy the render lacks.** The
  high-band (> 0.6*Nyquist at 192 kHz) energy fraction is -42.9 dB (console) vs
  -90.9 dB (render) on `Only_One` — the render is band-limited to the native
  16.4 kHz Nyquist by construction and clean-upsampled, while the console output
  carries reconstruction/imaging energy far above it. The linear-vs-polyphase
  question is real and lives here (recover via the teakra oracle).
- **LFO rate: a first reading.** A clean 4.00 Hz modulation (SNR 19) is measured in
  `Only_One` -> a commanded rate byte ~= 51 at the current `kLfoRateHz = 5/64`
  (1.45 Hz, SNR 36, in `EMPTY_LANDSCAPE`). Consistent with the constant; an
  isolated vibrato note would pin it.
- **Absolute output level** reads -19.8 dB (`Only_One`) / -12.9 dB
  (`EMPTY_LANDSCAPE`) render-below-console — recording-gain-relative (the slider/
  interface gain set the console level), so only the ~7 dB *difference between
  tracks* is potentially meaningful, and only if the same gain was used.

### Still open (Phase IV part 2)

The per-instrument **isolated-note** captures a busy BGM cannot isolate — `docs/
CAPTURE-REQUEST.md` names `SE_NEW_DRUM01` (a percussive one-shot for the queued
decay-table spot-check), `SE_LEGEND_KEY_FLY` (a ~9 s sustained voice whose exposed
tail is the release-vs-reverb witness), and two optional short SEs. Those close the
envelope-floor / decay-table / pan-law / absolute-level constants; portamento and
the velocity-squared law need their own repros. The captures are the user's to take;
the harness verdicts whatever is present, so a partial set is immediately useful.

## Suite stage 3 — the reverb-oracle recon (2026-07-14)

Scratchpad reconnaissance run the same day the stage-2 proof landed, taking
the teakra feasibility question past research to a working build. Findings:

- **Tooling**: `ctrtool.exe` (at the dump root) produced the existing
  `re_extract` tree; the five system titles' `code.bin` were already
  extracted. Python 3.14 + capstone, CMake 4.3.4, and VS 2022 BuildTools are
  all present and sufficient.
- **Firmware**: all five titles' DSP1 segments re-sliced fresh with their
  embedded SHA-256 verified. Three distinct images (MiiPlaza `944b40b5`; the
  byte-identical eShop/Photos/SystemSettings triplet `8e213f3e`; the
  AAC-capable Sound app `5c03dd63`) — but the DATA coefficient tables are
  byte-identical across all five, so for reverb **one oracle firmware serves
  all**: MiiPlaza's 49.8 KB image, whose archives are already the project's
  EMPTY_LANDSCAPE repro set.
- **teakra builds and runs here today**: C++17, interpreter-only, CMake-4-safe,
  MSVC via the VS generator with no vcvars; `teakra.lib` + `dsp1_reader.exe`
  built clean, and `dsp1_reader` parsed all five segments of the real MiiPlaza
  firmware (24,531 disassembled lines). The API surface needed for the oracle
  exists: `GetDspMemory()`, `Run(cycles)`, the APBP mailbox, and
  `SetAudioCallback` (the final stereo mix, where the reverb tail emerges).
- **The port template is one file**: Azahar `src/audio_core/lle/lle.cpp` —
  DSP1 segment loading, the boot handshake (flags=3 → channel-2
  `pipe_base_waddr` reply), the `PipeStatus` circular-buffer pipe protocol,
  16384 cycles/slice. Porting it minus Citra's threading/services is the
  whole oracle harness.
- **The no-HLE ruling confirmed at the source**: Azahar's `shared_memory.h`
  maps `DelayEffect` fully (delay is codeable now from its known transfer
  function) but `ReverbEffect` is 52 bytes of
  `INSERT_PADDING_DSPWORDS(26); ///< TODO` — an 8-year opaque stub. HLE
  literally cannot produce the reverb; the real firmware under teakra can.
- **Riskiest unknown + de-risk**: a malformed reverb config is silently
  bypassed, so "off" and "misconfigured" both yield a dry capture. Before any
  parameter sweep, capstone-scan MiiPlaza's ARM11 driver for the site that
  writes the 52-byte `ReverbEffect` block and replay those exact bytes as the
  known-good "engaged" baseline.

Artifacts (scratchpad, session-local): the recon report, the extraction
script, five verified firmware images, the built teakra tree, and the
MiiPlaza DSP disassembly. First stage-3 code commit scoped on the roadmap.

## Suite stage 2 — first-listen artifact diagnosis: the steal-cut click and the missing per-sound volume stage (2026-07-14)

The first human listening pass over dry-player renders surfaced two artifacts:
a click ~8 s into `BGM_DEN_EMPTY_LANDSCAPE` (MeetSound) and bass distortion in
the eShop menu music (TigerSound `SEQ_TIGER_TOP_EF` — identified by exact
duration match, then confirmed SHA-identical to a fresh default render). The
question was whether they shared a root cause. A five-lane investigation
(waveform forensics on both files, an instrumented diagnostic render logging
steal timestamps + the pre-clamp native bus, a gain-stage audit, and a
click-source audit) answered it conclusively: **two independent defects.**

**The click = a voice-steal hard cut, proven to one sample.** The
discontinuity sits at output t=8.0616 s = native sample 263,840 — *exactly*
1649 × 160, a DSP frame boundary. A center-panned contribution of ~0.104 FS
vanishes in one native sample (sign flips across the step, so it is a voice
*removal*, not a gain change; the band split shows the low end dropping ~9×).
The instrumented render's steal log has the matching event: at t=263,840 the
24/24-full pool stole two of track 3's long pads (note-on at 0.010 s, note-off
at 7.822 s, only 0.24 s into their release and still clearly audible) to serve
new note-ons. A second, ~7× smaller instance of the same signature sits at
16.372 s — also exactly on a frame boundary (3349 × 160). The render never
exceeds |0.776| pre-clamp (zero clipped samples), so clipping is excluded on
this file. Mechanism: `allocateVoicePool` sets `victim.stopAt = t` and
`renderVoice` simply stops accumulating at that sample with the envelope gain
still nonzero — the in-source claim "no declick needed" is true only for
envelope-terminated voices. The audit found the same missing-final-ramp family
in two more paths: `voiceEndSample` breaks on `done()` *before* counting the
frame that performs the final ramp (so a release-127 instant-release note-off
drops its entire sustain→0 ramp and cuts hard — this also makes the mono
re-trigger click for release-127 instruments, though releases ≤126 ramp
cleanly), and the `--max-seconds`/renderCap cut ends the same way. One fix
covers all three: render one extra frame past stopAt/env-Done with the gain
ramped to zero — which is also the hardware behaviour (the DSP interpolates
per-voice gain across each 160-sample frame, so even a stolen voice gets a
~4.9 ms fade on console). Steal *frequency* is not the bug: both renders
saturate the confirmed 24-voice pool (EL: 62 steals/87 notes; eShop: 357/655,
all victims already releasing, none refused) — hardware steals just as much,
it just fades what it kills.

**The distortion = clamp clipping from a missing gain stage.** eshop.wav has
2,367 samples pinned at the rails (0.036%, 93 runs, longest flat-top 4.3 ms at
18.454 s), clustered exactly in the loud bass-dominated seconds 8–41 (sec 18:
98.3% of energy below 250 Hz). The instrumented bus scan measured pre-clamp
peaks to 1.479 (+3.4 dB over full scale, 1,618 native samples over |1.0|).
Loop-point buzz and every other mechanism were ruled out (no periodic
first-difference trains anywhere; loud-but-unclipped seconds are spectrally
clean; the loop-end convention audit found the Cwav→renderer→SF2 chain
self-consistently end-exclusive). The missing stage: **the CSAR INFO sound
entry's per-sound volume byte** (low byte of the retained `Word08`,
`Csar.cpp:401`) is parsed for round-trip but never reaches the player —
`SEQ_TIGER_TOP_EF` ships at 101 (−2.0 dB), `BGM_DEN_EMPTY_LANDSCAPE` at 120
(−0.5 dB), and retail archives almost never use 127 (TigerSound: 1 of 81
sequences; bytes range 0..150 corpus-side, and values >127 exist, so the
engine law is linear vol/127 with boost, not the 128-entry dB table). The
BCSAR PLAYER entries carry no volume field (dumped both archives' player
tables), so no further attenuation is statically recoverable; the runtime
`SoundPlayer::SetVolume` and the DSP master remain unknowable Net-B items.
The pan law was cleared as a headroom suspect: NW4C's own vsqrt pan calc is
the sqrt family with the same ~0.707 center as the render's cos/sin, max
divergence +0.56 dB at intermediate pans. Honesty note: −2.0 dB may not clear
*all* the observed overshoot (worst +3.4 dB measured; flat-top geometry
suggests +2.5..+5 dB) — and the console itself hard-clips with no soft-clip
(established in the Phase II entry), so exact parity is defined by the
console capture, not by zero rails. Calibration gift:
`BGM_MAIN_Mii_Only_One`'s volume byte is 64 (−5.95 dB) and its console
capture already exists, so the tolerance net's level-normalization offset
should move ~6 dB when the stage lands — directly confirming or refuting the
linear law and measuring the residual player/DSP gain in one shot.

Verification hygiene: the diagnostic build changed only stderr/stdout — both
diagnostic WAVs were `fc /b`-identical to the user's renders, and after
`git restore` + rebuild the pristine binary's fresh render was again
byte-identical. Analysis trap recorded for future clip censuses on caesar
output: `finalizeToPcm` maps −1.0 → `lround(−32767)`, so the negative rail is
**−32767, never −32768** — a census keyed to −32768 undercounts ~40%.
Secondary latent finding, filed not fixed: instant (non-`_t`)
volume/expression/pan sets step `mgL`/`mgR` once per 160-sample frame with no
intra-frame ramp — a full-scale step is possible in one sample (644 and 697
instant sets executed in these renders; none audible here, and the 8.06 s
event's sign-flip excludes gain-stepping as its cause).

## Suite stage 2 COMPLETE — the two first-listen fixes, verified end to end (2026-07-14)

Both defects from the first-listen diagnosis (previous entry) are fixed, and
with them stage 2 closes against its design-doc proof criterion ("rendered
sequence matches a console capture within tolerance, except the reverb tail",
SUITE-DESIGN stage table).

**Fix 1 — declick (d9f3703).** Two changes in `Dsp.cpp`, one defect family:
`voiceEndSample` now counts the frame whose `advance()` reaches Done (the frame
that renders the final sustain→0 ramp — excluding it cut every release-127
note-off dead at sustain gain), and `renderVoice` renders ONE extra frame past
a force-stop (`stopAt` steal / mono re-trigger / render cap), linearly faded to
zero — the hardware DSP interpolates per-voice gain across each 160-sample
frame, so a stolen voice fades ~4.9 ms on console. Verified on the diagnosed
events: the EMPTY_LANDSCAPE 8.0616 s step collapsed 1,942 → 368 int16 counts
(ordinary program-material slope) and the 16.3725 s sibling 504 → 313; render
stats identical (62/357 steals, 0 refused — pool behaviour untouched); every
render gains +160 native samples of final-ramp tail. A frame-alignment census
re-check also retired one over-claim from the diagnosis: eShop's 59.198 s step
is steep program material (82 aligned steps among 4,575 large ones ≈ the ~2%
chance rate), not a steal cut.

**Fix 2 — the per-sound volume stage (b124b65).** The CSAR INFO sound entry's
volume byte is now a typed `CsarCseq::Volume` (`Word08 & 0xFF`, still
round-tripped verbatim through the retained word), carried through
`SequenceInfo`/`LoadedArchive` and folded into the static per-voice gain as a
plain linear `vol/127` (bytes >127 exist in retail archives, so the law is
linear-with-boost, not a table lookup). Measured against prediction: eShop
(byte 101) shifted −1.98 dB vs −1.99 predicted and its clipped samples
collapsed 2,367 → 166; EMPTY_LANDSCAPE (byte 120) shifted −0.49 dB vs −0.49.
The 166 residual rail samples are the flagged absolute-level unknown — and the
console itself hard-clips with no soft-clip, so exact parity there is defined
by capture, not by zero rails.

**The verification battery (all exit 0, one run, post-both-fixes):**

- **ab-verify** (baseline 3a94c53): 257,125 files byte-identical corpus-wide,
  console axis identical — the converter never consumed the byte.
- **diag-goldens**: all 18 diagnostic surfaces byte-identical.
- **roundtrip-verify**: 82/82 BCSAR archives, 20,791 BCSEQ + 11,136 BCBNK
  children byte-identical, 0 mismatches — the typed field shadows, never
  replaces, the serialized word.
- **console-tolerance**: BOTH captures PASS all four metrics
  (`BGM_MAIN_Mii_Only_One`: envelope residual 2.65 dB, onset slope 1.0000,
  PSD 0.84/0.84 dB; `EMPTY_LANDSCAPE`: 2.33 dB, 1.0000, 3.34/3.11 dB; reverb
  residuals −35.0 / −5.9 dB re-quantified for stage 3).
- **play-goldens**: re-pinned on the deliberately-changed audio (7 renders,
  determinism enforced), immediate compare clean.

**The volume-law calibration closed.** The Phase IV "absolute output level"
diagnostic moved from −19.8 dB (`Only_One`) / −12.9 dB (`EMPTY_LANDSCAPE`) to
−13.95 / −12.43 — shifts of 5.85 and 0.47 dB against the bytes' predicted 5.95
and 0.49 dB (≤0.1 dB error on both, two independent data points). The
inter-track gap — the only recording-gain-independent quantity — collapsed
6.9 → 1.5 dB, exactly the predicted 5.46 dB relative attenuation. This
confirms the linear `vol/127` law against console captures and shrinks the
absolute-level unknown to a 1.5 dB residual (runtime `SoundPlayer` volume /
DSP master / capture-chain gain). Correction to the Phase IV entry's phrasing:
the diagnostic is the gain to APPLY to the render (negative = render hotter
than the line-in capture), so "render-below-console" there was a sign
mislabel — the render always sat above the capture level.

**Adversarial review + the byte-0 census.** An independent review of both
diffs (overflow/edge cases, fade-frame interactions, pool-accounting
consistency, serializer safety, the unqualified-move trap) confirmed zero
defects. Its one modeling question — does volume byte 0 exist in retail, and
is silence right? — was settled by a corpus census of all 92,135 INFO sound
entries: 1,241 sequences carry byte 0, and their names are self-describing
(`SE_SYS_SILENT`, `SE_SYS_WAITING_SILENT`, control/wait SEs, GardenSound's
game-triggered family, runtime-managed `SEQ_ABM_BGM*`) — deliberately
silent-at-rest sounds whose volume the game raises at runtime, the same
honest-silence stance as the VM's trigger-seed ruling. The census also
reinforced the law: 1,934 entries sit above 127 (max 255 = ×2.008), and the
most common retail bytes are 96 and 90, not 127. Distribution head:
96×19,611, 90×11,438, 127×10,873, 70×7,036, 100×5,743.

Stage 2's box closes on the roadmap; what remains around the player is
constant-refinement fed by the isolated-note captures (CAPTURE-REQUEST.md) and
the stage-3 oracle work (reverb, the interpolation filter, Surround) — polish
and successor-stage items, not stage-2 structure. The roadmap's stage-2 block
is compressed to a completion line in the same commit, per the docs rule.

## The capture cartridge — hands-free console calibration via LayeredFS (2026-07-14)

The stage-2 refinement plan asked for isolated-note console captures
(CAPTURE-REQUEST.md), but the user reported the trigger problem honestly: the
target SEs only fire during plaza music and cannot be requested on demand. No
existing homebrew plays BCSAR sequences (the NW4C runtime lives inside each
game's own code), and writing player homebrew would measure our
reimplementation instead of the console — worthless as ground truth. The
answer was to make the console's own engine play a probe: **patch the archive
it loads**.

`tools/capture-cartridge` (build_cartridge.py + build-cartridge.ps1 +
check_prediction.py) surgically patches a retail `MeetSound.bcsar` in three
same-size, in-place regions — the `BGM_MAIN_Mii_Only_One` INFO entry's volume
byte (64 → 127, a known reference level), its bank index (BANK_BGM →
BANK_MEET_SE), and its embedded `.bcseq` DATA payload (5,900-byte window,
rewritten with a 307-byte battery + phantom-note zero pad) — so the selectable
plaza tune becomes a **43.5 s hands-free calibration battery**, looping
forever via the retail backward-jump convention, played in silence because
the battery replaces the music itself. Delivery is a Luma3DS LayeredFS
whole-file override (`SD:/luma/titles/0004001000021800/romfs/sound/
MeetSound.bcsar`; USA base title CTR-N-HMEE, romfs copy SHA-verified
identical to the dump; "Game Patching" on; caveat: the plaza's v14 update
title needs a current Luma to intercept `ro2:` reads, and if the update ships
a different archive the builder re-targets a GodMode9 dump by name).

Recon was a four-Opus-agent fan-out: (1) the exact INFO/FILE byte-offset
recipes from Csar.cpp (the CbnkOffset-anchored sub-struct: start offset at
R+C+0x10, bank u16 at R+0x1C+C; no checksums anywhere; unchecked
file/bank-index lookups are the patcher's job to bound); (2) the CSEQ
authoring cheat-sheet from Cseq.cpp/SeqRuntime.cpp (varint/prefix/arg-table,
what the player renders vs safe-skips — counted loops D4/FC are skipped, so
the battery loops with 0x89); (3) MeetSound facts (the SEs are one-note
sequences in two shared .bcseq banks; entry volumes 30–75; Only_One = entry 3,
vol 64, standalone 5,920 B file); (4) the Luma path + title ID from the CIA
extract.

Design choices that mattered: the battery **replays the target SEs' own
command bytes**, lifted verbatim from the same archive by a strict
deterministic-replica walker (control flow, Rnd/Var/If, VM ops refused), so
the console executes exactly the retail commands; KEY_FLY's internal
volume-fade-to-0 forced the state-restore-after-ring-out rule (restoring
volume immediately would boost the release tail the capture exists to
witness); replica ADSHR overrides are cleared with 0xFB after each section;
KEY_FLY's notewait-off is restored after its run; the zero pad stays a
multiple of 3 (padded with 0xFB no-ops after the loop jump) so the parser
walks whole phantom notes to the exact DATA boundary and never overshoots
into LABL. Battery: 3× DRUM01 (decay/level, multi-take), KEY_FLY + 12 s ring
(release/reverb/LFO), pan L/R/C drum probes, MENU_CURSOR (attack) +
SLIDE_MAP (LPF), velocity ladder 96/64/32, and a monophonic portamento glide
(50→74, time byte 48) — the one flagged constant no capture has ever touched.

Verification, all green in one driver run: builder self-checks (by-name
re-parse of the patched bytes, whole-payload command-walk with
exact-boundary termination, diff ranges confined to the three intended
regions); converter parses the patched archive exit 0 with no new warnings;
**caesar-roundtrip re-serializes it byte-identically** (59 matched, 0
mismatched); `caesar-play` renders the prediction (14 notes fired, 4,177
ticks = the 43.50 s pass, loop detected); and the schedule check verdicts
the rendered audio numerically — every percussive onset within 10 ms of the
manifest, soft events verified by windowed energy, pan probes ±100.7 dB
hard-split / −0.11 dB centered, and the velocity ladder peaks 0.632/0.358/
0.159/0.040 matching the (vel/127)² law to three decimals. The prediction
WAV doubles as the tolerance-net reference once `BATTERY_console.wav`
exists. No `src/` change anywhere: converter and player outputs are
untouched by construction.

### Addendum, same day — the first deploy failed, and the cause was the update romfs

The cartridge was FTP-deployed to the console (3DS ftpd, SHA-verified
readback) at the base title's path and did nothing: plaza music unchanged,
Game Patching on, current Luma. Root cause, found in the user's
`MiiPlazaUpdate` dump: the v14 plaza update's romfs holds a **different,
larger archive at a different path** — `region_common/frame/sound/
MeetSound.bcsar`, 6,110,784 B vs the base's 3,521,880 — and the update romfs
has no top-level `sound/` at all, so the updated game never requests the
overridden path. Silent no-op, exactly as the recon caveat warned, just via
the path rather than Luma's `ro2:` interception.

The rebuild against the update archive surfaced a real design change: the
update **splits the target SEs across two banks** (`BANK_MEET_SE_MAIN` for
DRUM01/SLIDE_MAP, `BANK_MEET_LEGEND` for KEY_FLY/MENU_CURSOR), so the
single-INFO-bank-repoint design grew a per-section `0xB6` bank switch
(global-CbnkRecords-index form, retail-confirmed) — which makes the capture
double as a hardware test of that command's semantics. The SEs' lifted
command bytes are byte-identical between plaza versions (same tick counts,
identical schedule-check measurements), so the battery content is unchanged.
Builder/driver defaults now point at the update dump + update path
(`--romfs-rel`/`-RomfsRel` for future shifts); full verification chain green
against the update archive; redeployed to the correct path, stale old file
removed from the SD, SHA-verified readback. Awaiting `BATTERY_console.wav`.

### Addendum 2 — the battery went silent on hardware; 0xB6 is the suspect; two-track redesign

With the cartridge at the correct update path, the console DID load it —
and played total silence on "Main Theme 1". The sibling-entry theory died
on enumeration (the update's `BGM_MAIN_Mii_Only_One` owns file 11 alone, no
`_for_Soundlist` twin; the 2026-07-08 captures prove the music player plays
these exact entries), so the battery executed with the pokes in force and
still made no sound. Prime suspect: the very first sound-affecting command
in the stream, `0xB6 04`. caesar's player reads the argument as a GLOBAL
CbnkRecords index — "empirically confirmed" only from retail args that are
equally consistent with the OTHER reading, an index into the sound's
up-to-4 INFO bank SLOTS (caesar parses exactly one slot; the disasm handoff
has nothing on 0xB6). Under slot semantics, `B6 04` selects an invalid
slot before the first note and every subsequent note references nothing —
total silence, exactly as observed. **The two readings are
indistinguishable on all corpus data seen so far; only hardware can split
them** — filed on the roadmap.

The redesign removes 0xB6 entirely: TWO music-player tracks, one per SE
bank, each bank set through the hijacked entry's INFO record (the exact
retail mechanism): track A = `BGM_MAIN_Mii_Only_One` (drums, pans, slide,
ladder; BANK_MEET_SE_MAIN; 23.5 s/pass), track B = `BGM_DEN_EMPTY_LANDSCAPE`
(key-fly, cursor, portamento; BANK_MEET_LEGEND; 23 s/pass) — both hosts
proven playable by the 2026-07-08 captures. The split doubles as a
differential: both tracks silent => the BGM-player path doesn't load
non-BGM banks (the fallback battery would use BANK_BGM's own instruments);
one silent => partial load info; both audible => capture session proceeds.
Full verification chain green on both tracks (round-trip byte-identical;
schedule checks: onsets ≤10 ms, pan ±100.7 dB/−0.11 dB, ladder (vel/127)²
to three decimals); redeployed over ftpd, SHA-verified readback.

## The battery captures — every flagged constant measured (2026-07-14)

The user recorded both battery tracks (192 kHz/24-bit line-in, one full pass
each, noise floor −78 dBFS, zero clipping/hum/stray sounds). An 11-agent
analysis (2 alignment + 9 measurement, each comparing capture vs the dry
prediction so any difference = model error or reverb, never content)
returned. Alignment: every scheduled event found within ~10 ms; clock ratio
1.0000 again; battery t=0 pinned to ±3 ms on both tracks.

**Confirmed on hardware (no change):**
- **Velocity law (vel/127)²** — implied exponent 1.98–2.01 vs model 2.000;
  v64/v32 within 0.15 dB. (Isolated anomaly: the vel-96 hit reads ~1.2 dB
  low in capture vs model — single-point, orthogonal to the law; filed.)
- **Pan** — equal-power confirmed (center −2.86 dB vs extremes ≈ −3 dB,
  ruling out a linear −6 dB law); the byte-64 right-bias (−0.107 dB, byte 64
  ≠ true midpoint 63.5) reproduced in the capture to 0.002 dB; extremes are
  true digital zero in the model and analog-floor-limited in the capture.
  Bytes 0/64/127 still cannot discriminate cos/sin vs sqrt-poly — v2 needs
  probes at 32/96.
- **Absolute level / volume-law endpoint** — byte-127 point lands 0.17 dB
  from the byte-120 BGM point; the 1.5 dB cross-session residual does not
  widen (it is carried by the byte-64 Only_One capture); within-capture
  master gain uniform to 0.077 dB std across six vel-127 sections.
- **Attack + envelope cadence** — cursor rise 3.13 ms (capture) vs 2.32 ms
  (model), smooth at 192 kHz, no stepping: hardware interpolates gain
  within the DSP frame exactly like our per-frame linear ramp; the
  4.889 ms frame period stands.
- **Bonus**: prog-23 sample pitch confirmed to 0.5% via a 6.5 Hz
  partial-beating match (cap 6.53 / pred 6.50 Hz).

**Deviations (recalibrations filed on the roadmap):**
1. **Envelope decay/release dynamics ~2× too shallow** — drum tail:
   console −174 dB/s vs model −94 dB/s, ratio rock-stable 1.85–1.87 across
   fit windows, three takes std 0.2 dB/s; independently corroborated by the
   attack agent (cursor blip tail 38% too long in the model). Of the three
   degenerate candidates (amplitude divisor /400→/200; double calcRelease
   rates; halve kMsPerFrame), the divisor is disfavored (the validated
   volume law rides the same map) and the cadence is now pinned by the
   attack measurement — so the fix points at the **rate constants**
   (calcRelease ×2), with the disasm's time-unit interpretation as the
   suspected original error. Scoped to decay/release; attack-rate scaling
   for non-instant attacks remains unmeasured.
2. **Portamento ~17× too fast — and structurally wrong.** The measured
   glide is **linear in cents at a constant rate**: 2.841 st/s at time
   byte 48 (0.352 s/semitone), R²=0.99998, no pitch step at the note
   boundary, and it NEVER reaches key 74 — the note gate ends mid-glide.
   Our model glides the full distance in a fixed 0.5 s
   (portaTime×samplesPerTick, distance-independent). Fix = distance-
   proportional duration at the calibrated rate; the general
   portaTime→rate law needs one more capture point (different interval or
   time byte). This was the one constant flagged as a pure guess — now
   measured.
3. **LPF byte 48: corner ~4.1 kHz, ~6–7 dB/oct** (two independent methods
   agree) vs the model's 2,890 Hz 2nd-order Q=0.707 (~14 dB/oct) — half an
   octave too dark and twice too steep. Recalibrate corner ×~1.45 and
   soften toward 1-pole. Likely explains most of the linked finding: the
   slide SE renders ~9.5 dB quieter in the model than on console relative
   to the drum baseline.

**Inconclusive — the two constants that still need one more capture:**
- **Release table / reverb residual**: KEY_FLY's own internal volume fade
  hits the noise floor exactly at note-off — the byte-104 release tail and
  any reverb are sub-floor. A real behavioral finding in itself, and:
  **this SE bank is genuinely DRY** (post-event gaps = pre-onset floor to
  0.04 dB) — the DSP reverb send for BANK_MEET_SE_MAIN is ~0.
- **LFO rate 5/64**: KEY_FLY's LFO is a 0.47 Hz volume tremolo — one cycle
  inside the gate, unresolvable. TRAP recorded: the prominent 6.5 Hz
  modulation is instrument partial-beating (identical in the dry render);
  misreading it as the LFO would imply a 13.9× constant error.
  Battery v2 wants a fast pitch-vibrato instrument over many cycles, a
  loud unfaded sustain (release + reverb), pan 32/96, and a second porta
  point.

Also settled operationally: the two-track no-0xB6 cartridge played — the
INFO-bank mechanism carries the whole battery; 0xB6 slot-vs-global stays
open on the roadmap (the silent single-track battery remains weak evidence
for slot semantics).

## The decibel-divisor resolution — /400 was wrong, the pipeline is 10^(value/200) (2026-07-15)

**The report.** The user A/B'd `SEQ_SD_BGM_RESULT` (Mii Plaza DLC `mgExp`)
three ways — foo_midi/BASSMIDI over caesar's own SF2+MIDI, `caesar-play`,
and a New 3DS line-in capture — and heard the kick drum prominent in the
MIDI and on console but "too quiet and maybe even muffled" in the player.
That a track sounded MORE accurate through the converter's GM approximation
than through the accuracy-first player made it a hard discrepancy.

**Objective confirmation.** The kick is program 80, key 36, velocity 99 —
16 hits, and critically its track carries NO volume/expression commands, so
its level is purely velocity × instrument. Band analysis of all three WAVs:
kick low-band (35–130 Hz) prominence over the 300 Hz–5 kHz music bed came
out **BASSMIDI +4.6 dB, console +4.1 dB, caesar-play +0.7 dB** — the player
buried the kick by ~3.5 dB relative to both references. Kick fundamental is
80 Hz in all three (no pitch defect); the "muffled" impression was the
buried body plus masking, not a filter.

**The cause.** The accompaniment tracks ride expression bytes 74/83/59.
`gainFromValue` applied the byte-provenanced `DecibelSquareTable` as
amplitude `10^(value/400)` — under which the table (400·log10(v/127))
degenerates to BYTE-LINEAR amplitude — so expression 74 attenuated only
4.5 dB. The engine's actual law applies `value/10` as plain dB, i.e.
`10^(value/200)`, under which byte v maps to **(v/127)² amplitude** —
expression 74 = 9.4 dB. Every non-127 volume-class byte in the player was
too loud by 20·log10(127/v); the three music tracks each played 3.7–6.7 dB
hot, and the CC-less kick track alone stayed correct.

**Why this resolves three flagged unknowns at once:**
1. The `/40-vs-/20 GetValue split` flag (open since the envelope port) —
   settled: /20 (plain dB), i.e. the /200 divisor in amplitude form.
2. The battery's **"decay dynamics ×2"** finding (console −174 dB/s vs
   model −94, ratio stable 1.85–1.87): the divisor doubles every
   decay/release dB-rate — the model now runs −188 dB/s. The
   disasm-verbatim `calcRelease` rates were NEVER wrong, and the filed plan
   to alter them is cancelled. The remaining ~8% (188 vs 174) is a
   battery-v2 refinement question (measurement chain vs cadence), not a
   divisor candidate — no /200-adjacent value fits 174 exactly and the
   divisor is now pinned independently by the expression evidence.
3. The SF2/player split-brain: Cbnk's `ConvertVolume` has always written
   `(v/127)²` attenuation (why BASSMIDI matched console). Converter and
   player now share one volume law.

**Why the old "verification" didn't pin it.** The /400 reading was
"pinned by the validated volume law" — but the console-confirmed LINEAR
`vol/127` law belongs to the per-sound INFO volume byte, a CPU-side f32
multiply OUTSIDE the decibel pipeline. It never constrained this divisor.
The console-confirmed vel² law in fact SUPPORTS /200: velocity through
the same table under /200 gives exactly (v/127)².

**The fix.** One constant: `gainFromValue` 400 → 200 (`src/play/Dsp.cpp`),
comments corrected at both call-surface docs. Velocity keeps its explicit
`(v/127)²` (identical to table-under-/200 within table-rounding, <0.03 dB).

**Verification.**
- Patched render of `SEQ_SD_BGM_RESULT`: kick prominence **+5.07 dB** vs
  console +4.09 / BASSMIDI +4.61 (was +0.66). Within ~1 dB of console.
- `tools/console-tolerance`: **both** New 3DS captures still PASS
  (envelope-fit residuals 2.15 / 1.90 dB, onset slope 1.0000).
- `tools/play-goldens`: re-pinned (deliberate audio change), twice-run
  deterministic, 7/7.
- Converter untouched by construction — the full rebuild relinked only
  `caesar_play`/`caesar-play`; `caesar.exe` did not change.

### Addendum — the RESULT "kick punchiness" follow-up: the player is voice-exact; the gap is reverb (2026-07-15)

After the divisor fix, the user (listening on loudness-normalized copies)
still heard the kick's attack as "off" in the player, with BASSMIDI closest
to console. A long forensic chase produced two false leads before the truth:

**False leads (recorded as measurement traps):**
1. Threshold-based onset detection fires up to ~30 ms LATE on a quiet,
   slow-rising 80 Hz kick — and the bias differs per file with the kick's
   relative level. Every metric that inherited those onsets (band envelopes,
   matched-filter windows, spectrogram panels) showed a phantom "body cut at
   55 ms / 13 dB missing" in the renders. Template cross-correlation against
   the actual kick sample (WARC_48 wav 88) is the only trustworthy alignment.
2. Anchoring a hit grid to the STRONGEST template match picks a mid-song
   kick, and the sequence's groove rests (93/96/97 ticks) then produce
   phantom "+21 ms timing drift" against a grid extended from the wrong
   anchor. Anchor to the EARLIEST >=60%-of-max match.

**Verified findings (template-aligned, per-hit xcorr):**
- A solo-kick render (three OpenTrack offsets in a scratch copy of
  mgExp.bcsar retargeted to an immediate Fin — the player's first
  isolation-render trick) is IDENTICAL to the kick inside the full mix:
  no steal, no duck, level exact.
- The kick's 60–120 Hz envelope has the SAME shape in console, BASSMIDI and
  caesar-play: rise to ~40 ms, body plateau to the 130 ms gate, release
  cliff by ~150 ms. Kick-vs-accompaniment prominence: console 11.2 dB,
  BASSMIDI 12.0, caesar-play 13.9 — the player is CLOSE and slightly hot,
  though console's accompaniment reading is reverb-inflated, so the true
  overshoot is < 2.6 dB.
- The audible difference is AFTER the notes: console keeps ~10 dB of
  post-release low-band energy (the DSP reverb tail) that the dry player
  lacks; foo_midi/BASSMIDI applies its default GM reverb (CC91=40 on GM
  reset), which imitates console's glue — exactly why the user ranked
  midi closest. A dry kick against a wet mix reads as "less punchy" even
  at equal level.

**Outcome:** no player change. SEQ_SD_BGM_RESULT (MiiPlazaDLC mgExp) is
filed as a stage-3 validation track — its exposed, periodic kick + reverb
hump is a clean reverb-fit target.

## Suite stage 3 — commit 1: the DSP oracle boots the real firmware to the audio callback (2026-07-16)

The first stage-3 code commit, exactly as scoped by the 2026-07-14 recon: vendor
teakra, port the LLE boot/pipe/audio harness into a standalone `dsp_oracle`, boot
the MiiPlaza firmware to where the audio callback fires — paired with the de-risk
spike (statically recover the ARM11 driver's "reverb engaged" configuration).
Run as a three-lane fan-out; every lane landed.

**Lane 1 — vendoring + skeleton (`tools/dsp-oracle/`).** Teakra vendored at
upstream `3d697a18` (MIT — license-clean under caesar's GPLv3), 80 files, with
`.git`/CI/tests/hwtest/the 675 KB catch header excluded and **zero patches**:
as a subproject, teakra's own `MASTER_PROJECT` logic turns off tools, tests and
warnings-as-errors, and its `externals/CMakeLists.txt` only references the
removed catch directory inside the tests branch. `external/VENDOR.md` records
the commit, exclusions and re-vendor procedure. The build tree is **standalone
by design** (`cmake -S tools/dsp-oracle -B tools/dsp-oracle/build`) — the oracle
never enters the repo-root build or CI; only fitted coefficients + a golden IR
will ever ship into the player. `extract_dspfirm.py` regenerates the firmware
from local dumps with every DSP1 segment's embedded SHA-256 verified
(self-certifying); all five titles verified, MiiPlaza `944b40b5…` byte-identical
to the recon reference. `firmware/` is gitignored — the firmware is Nintendo
copyright and never committed.

**Lane 2 — the port (`src/`, 8 original C++ files + PORT-NOTES.md).** Original
code informed by (not copied from) Citra/Azahar `lle.cpp`/`dsp_dsp.cpp`, libctru
`ndsp.c`, and teakra's internals, with line-level citations recorded in
PORT-NOTES.md. The boot proof, reproduced independently after integration on the
repo tree's own build and firmware: DSP1 parse (5 segments, layout `0xDF03`,
`recv_data_on_start=1`) → handshake replies `1` on channels 0/1/2 →
`pipe_base_waddr = 0x0C9E` → Audio-pipe Initialize (`WritePipe(2, {0,0,0,0})` +
`SetSemaphore(0x4000)`, per ndsp.c) → the firmware replies with the 15-word
shared-region address table, **byte-for-byte equal to Citra's HLE exemplar**
(`frame_counter 0xBFFF, source_config 0x9E92, …, dsp_configuration 0x9430,
final_mix 0x8540`) — the real firmware and Citra agree on order AND concrete
addresses. A 5.00 s idle capture: 163,520 sample-pairs at **exactly 4096.00
cycles/sample = 32,728.3 Hz** (the native rate; DSP clock = half the 268 MHz
ARM11), zero nonzero samples, zero underruns, no stall, exit 0.

**The headline protocol fact** (the single answer the rest of stage 3 leans
on), settled by a 300-frame three-mode experiment counting BTDMP underruns:
teakra's I2S transmit **free-runs** — the audio callback fires regardless — but
with no per-frame ARM11 service the firmware stalls on its full DSP→ARM
channel-2 mailbox and the DAC emits underrun-silence (95,976 of 96,000
channel-samples underran). **Draining `RecvData(2)` each frame drops underruns
to zero**; the faithful full duty additionally bumps the write-bank frame
counter and calls `SetSemaphore(0x2000)` (ndsp.c's per-frame order), which is
what advances the double-buffer so the DSP re-reads config — not needed at
idle, mandatory for commits 2/3. `--service none|drain|full` keeps the
experiment reproducible.

**Lane 3 — the de-risk spike landed more than asked.** Verdict:
site-found-values-computed. The ARM11 write site (`FlushReverbEffect` at VA
`0x1368B4`) and the **full 26-word internal layout of the 52-byte
`ReverbEffect` block** — an ~8-year Citra/Azahar `INSERT_PADDING_DSPWORDS(26)`
TODO — are recovered, three-way-evidenced off the DspConfiguration setter
family (every scalar setter matches Azahar's field offset AND dirty bit), the
byte-for-byte delay-flush sibling, and a whole-.text only-writer scan. The
coefficient values themselves are runtime-computed from a heap reverb object's
floats (×255 gain packing, ×256 clamped delay-line length) — no static template
exists in `code.bin` — so the exact engaged bytes come later from a Luma 3GX
live read while `BGM_DEN_EMPTY_LANDSCAPE` plays (the analog-free capture
program's plugin) or a structured sweep with the recovered layout holding words
0–5 valid. Full addresses, evidence chain, layout table and the oracle replay
recipe: NW4C-disasm-handoff.md Session 5. Method trap for future capstone work:
`disasm()` over full `.text` halts silently at the first literal pool — build a
gap-tolerant disassembly (539,101 instructions) before trusting any scan.

**Verification.** Nothing outside `tools/dsp-oracle/` was touched (converter
untouched by construction; `git status` clean otherwise). The oracle was
rebuilt from the repo tree and re-run end-to-end by the orchestrator after
integration: same handshake, same table, same 4096.00/32728.3/0-nonzero stats,
exit 0. Roadmap effect: stage-3's "first code commit" milestone is done, and
the analog-free capture program's step 1 (`dsp_oracle` first — one artifact,
three consumers) is delivered. Next: commit 2 — one synthetic source playing a
click through AHBM-backed FCRAM, captured dry at the final mix (which also
answers route-a's `final_samples` readback question), then commit 3 — engage
reverb via the recovered layout.

## Suite stage 3 — commit 2: a dry click through the firmware, and route-a answered YES (2026-07-16)

The second stage-3 code commit, exactly as scoped by PORT-NOTES §6: feed one
minimal synthetic voice through the real MiiPlaza firmware under teakra, capture
it at the final mix, and settle the route-a feasibility question for the
analog-free capture program.

**The dry click (`--click`).** One PCM16-mono source: enable=1, unity gain to the
MAIN mixer's front L/R (gain[0][0]=gain[0][1]=1.0; the aux/effect buses gain[1]/
gain[2] stay 0 so nothing routes to reverb), rate_multiplier=1.0, interpolation
None (no SRC), an embedded buffer pointing at a `--click-len`-sample pulse of
`--click-amp` placed in AHBM-backed FCRAM (physical_address = 0x20008000). The
192-byte SourceConfiguration and a minimal 196-byte DspConfiguration
(master_volume=1.0, Stereo, aux buses disabled) are built byte-for-byte in
shared_mem.h with every field offset, dirty bit and the u32_dsp middle-endian
encoding cited line-level from Azahar's shared_memory.h. They are written into
the SAME double-buffer bank whose frame counter is about to be bumped
(buffer_cur_id; region-1 word = region-0 word | 0x10000), on ONE trigger frame
with the dirty bits set — so the DSP reads them that frame and clears the mask;
no re-assert, so a single clean click, not one per frame.

Measured: input amp A -> DAC peak A-1 (a consistent -1-LSB fixed-point
truncation; linear and unity otherwise) across A in {2000, 8192, 16000, 32000}.
A 64-sample click yields exactly 64 contiguous non-zero output pairs, L==R,
silence everywhere else, 0 underruns, exit 0. The DSP DMA fetches the buffer over
AHBM (ahbm_reads 0 -> 32; dma.cpp SrcSpace 7 -> ahbm.Read16/32). Onset latency
trigger->DAC is ~326 samples (~10 ms) — the DSP-mix + BTDMP-FIFO pipeline depth,
noted for commit-3/4 IR alignment. This also settles commit-1's open question:
the counter-bump + SetSemaphore(0x2000) "full" duty is what makes the DSP consume
NEW SourceConfiguration — the click renders only under full.

**Route a — YES.** Question: besides feeding the DAC (BTDMP), does the firmware
also write the final mix back into ARM11-visible shared memory (Azahar HLE
final_samples, region-table[6])? Method: snapshot BOTH banks of that region via
GetDspMemory() every DSP frame (region-0 word 0x8540 -> byte 0x50A80; region-1 ->
0x70A80; FinalMixSamples = s16 pcm16[160][2], 640 B, plain LE) and compare its
peak to the DAC peak. Result: the region carries the click at the SAME amplitude
as the DAC at every level (final_region_peak == btdmp_peak: 1999/1999, 8191/8191,
15999/15999, 31999/31999), is silent in every frame except the ~2 the click spans
(2 of 203), and is all-zero at idle. The DSP writes the mix into the bank it is
NOT currently reading (observed bank 0 — the double-buffer "results into the other
bank" rule), so both banks must be scanned. This confirms behaviourally, on the
real firmware, what Citra's HLE only comments ("Final mixed output ... what you
hear out of the speakers"). Route a of the analog-free capture program is now
live: a Luma 3GX plugin can read final_samples from the just-retired bank each
~4.9 ms frame for a bit-perfect digital console capture — no line-in, no
resampling. Commit 3/4 (reverb) will read the SAME region, so the wet tail is
capturable the same way.

**Verification.** New dsp_oracle_config_smoke asserts the config byte-offsets and
u32_dsp middle-endian without firmware (OK, exit 0); the teakra liveness smoke
still passes; the idle capture is byte-identical to commit 1 (the idle path is
untouched — all new behaviour is gated behind --click). Nothing outside
tools/dsp-oracle/ was touched. Original caesar code; Azahar shared_memory.h used
as protocol documentation only, cited line-level in src/shared_mem.h and
src/PORT-NOTES.md §6. Committed 17b3b25. Next: commit 3 — engage reverb via the
recovered 26-word ReverbEffect layout (replay the known-good config first, then
sweep), capturing the wet tail from the same final_samples path.

## Stage-2 constant recalibration — portamento + LPF (2026-07-16)

The two remaining battery-capture fixes landed as player-only commits (`aafb2f3`,
`e0b8713`), each gated on a warning-clean Release build, play-goldens re-pin, both
New 3DS BGM console-tolerance captures PASS, and (once, after both) an ab-verify
converter A/B byte-identical over 273,350 files.

**Portamento** (`aafb2f3`): the `0xCF` glide was a fixed full-distance glide over
`portaTime × samplesPerTick` (distance-independent, ~17× too fast). The battery
measured a constant-rate, linear-in-cents glide of 2.841 st/s at time byte 48
(0.352 s/semitone, R²=0.99998). Duration is now `|distance|/rate`; `glideOffset`
was already linear so its trajectory was already correct. The `portaTime→rate`
law is a provisional single-point fit — seconds-per-semitone linear in the time
byte (rate ∝ 1/byte), anchored at byte 48, tempo-independent — chosen as the
minimal reanchor of the old "duration ∝ portaTime" shape. Byte 0 stays instant.
Effect unverified on a concrete corpus render (no stock portamento sequence
identified; the golden set and both BGM captures don't glide) — battery v2's
portamento SE capture closes this.

**LPF** (`e0b8713`): the `0xD8` filter was an RBJ 2nd-order biquad at byte 48 =
2,890 Hz / 12 dB/oct. The battery measured byte 48 ≈ 4.1 kHz with a ~6–7 dB/oct
(1-pole) slope. The byte→corner curve was re-anchored on the measured point
(187.5-cents/unit slope kept, flagged) and the topology switched to a
bilinear-transform 1-pole reusing the biquad state (`b2 = a2 = 0`). Old-vs-new
render measurement: `SE_NEW_SLIDE_MAP` +5.69 dB RMS / +4.83 dB peak,
`SE_NEW_DRUM01` (no LPF) unchanged 0.00 dB — the slide-vs-drum gap closed from
−13.31 to −7.62 dB (RMS). A new `lpf-slide` play-goldens witness now pins the LPF
(it had no deterministic-net coverage before). The `--list` volume column shipped
alongside as `eea57c1` (output-identical).

## Console-capture harness built (2026-07-16)

`tools/console-capture/` is the hands-free New-3DS audio capture pipeline the
roadmap has wanted: independently-callable stages — preflight (ftpd + NTR health;
Rosalina volume-override re-apply hook), deploy (ftp_put → ftp_get → sha256
compare), navigate (data-driven plaza path with a pluggable screen-verifier),
record (ffmpeg/dshow N passes → level/noise assertion: peak window, min-window
noise floor, both channels present, loud fail on clip/silence), verdict (shells
`console-tolerance`), and a one-shot NTR-on/off perturbation A/B. It reuses
`n3ds-mcp` by import (no code copied) and runs entirely against the 3ds-mcp
simulators + a fake ffmpeg/ftp in tests — 26 offline tests green. The exact
capture command settled on is `ffmpeg -f dshow -i audio=<Focusrite> -t <s> -ac 2
-ar 48000 -c:a pcm_s16le`, argv-list (device-name spaces safe). Offline dev
tooling only; no caesar output touched. Open remainder = the live shakedown +
two live-nav fill-ins (the Rosalina volume-override menu sequence + its chosen
value → a rig constant; the HOME→plaza icon tap prefix). The ffmpeg dshow path,
device presence, and a −76 dBFS-RMS quiet-environment noise floor with both
channels matched were confirmed live on 2026-07-16 (rig healthy, cable connected).

## 3GX DSP-tap plugin — scaffold + license verdict (2026-07-16)

`tools/dsp-tap/` scaffolds the route-b console-capture side of the analog-free
program: a Luma 3GX plugin that runs *inside* MiiPlaza's process, reads the DSP
shared memory directly (DSP RAM already mapped at 0x1FF00000 via MiiPlaza's
exheader; data at 0x1FF40000 + W*2; NO `dsp::DSP` session/`dspInit`, which would
unload the running firmware and kill audio), snapshots the retired frame-parity
bank (seqlock: read counter, copy, re-read, reject tears), and streams per-voice
`SourceConfiguration` + `DspConfiguration` (+ `SourceStatus`; `final_samples`
gated on route-a, now YES) to a 4 MiB lock-free SPSC SD ring each ~4.9 ms frame.
**License verdict: barebones `.3gx`, not CTRPluginFramework** — the roadmap's
premise was factually wrong in a load-bearing way: CTRPF is NOT GPL but a bespoke
source-availability license, which under caesar's GPLv3 (GPLv3 §7 forbids added
restrictions) would form a non-GPL licensing island in the repo. A barebones 3gx
links only libctru (permissive/GPL-compatible), mirrors the teakra/MIT quarantine
discipline, and is right-sized for a headless tap. A versioned dump-format
contract (128-B header magic `DSPTAP01` binding firmware SHA + geometry; per-frame
records 5108 B, or 5748 B with final_samples) is the same-repo contract with the
future replay reader. devkitARM is an optional toolchain (detected, skips cleanly
if absent), never in caesar_core/CI. Uncompiled scaffold — every device-dependent
assumption is marked VERIFY (libctru link, barebones `_start`, `.plgInfo` keys,
the 0x1FF40000+W*2 read not faulting, frame budget under SD latency). Full design
in `tools/dsp-tap/DSP-TAP-DESIGN.md`.

## 0xB6 bank-select — CONFIRMED-SLOT (2026-07-16)

Disassembly of MiiPlaza's `code.bin` (base title, SDK-5.2, load base 0x00100000)
settled the long-open `0xB6` semantics: the argument is a **slot index into the
sound's own INFO bank slots** (MeetSound caps at 2), not a global `CbnkRecords`
index. Byte-traced end to end: `CommandProc` 0xB6 arm (0x2E3390) stores the raw
byte to `SeqTrack[+0x4D]`; `InitParam` (0x192028) zeroes it (default 0 = slot 0 =
the sound's primary bank — which is why corpus data fit both readings); `NoteOn`
(0x191BD0) reads it and dispatches through `[player+0x78]->vtable[2]`; the
player's banks are a per-sound slot array loaded by `SeqPlayer::Setup` (0x193EB8)
from the sound's own INFO (`StartInfo[+0x14 + i*0x30]`, count `[innerSeqPlayer+8]`,
filled by bound-checked `GetBankRef`), capped at 2 slots for this build. No global
bank table is consulted on the note-on path. This exactly predicts the silent
`0xB6` battery (a BGM host with one bank kept the SE's stream selecting slot ≥1 →
empty slot → NULL → note dropped), retiring the slot-vs-global battery diagnostic.
caesar's current global reading is wrong for any sound with ≥2 bank slots that
issues `0xB6 arg≥1`; the scoped fix (INFO parser reads all slots; player/VM treats
the arg as a slot index) is filed in the roadmap and detailed in
NW4C-disasm-handoff Session 6.

## Battery v2 cartridge built (2026-07-16)

Second surgically-patched MeetSound.bcsar closing the four still-open stage-2
constants + recalibration follow-ups (`tools/capture-cartridge/build_cartridge_v2.py`;
v1 left fully intact). Bank inspection (standalone Cbnk/Cwar/Cwav parsers) found
every MeetSound instrument is the `A127 D127 S127 H0 R127` default, so
release/decay probes must use sequence overrides (`0xD1`/`0xD3`), and prog 23 (the
shared SE_MAIN sid7 / LEGEND sid9 1.512 s loop) is the only clean sustained tone
in both banks — it carries the pilot (identical `81 17 3C 7F 60` bytes both
tracks), pan, LPF, velocity, release, decay, reverb and steal probes; LEGEND prog
9 (367-frame single-cycle, 261.7 Hz C4) carries vibrato + portamento
(FM-demodulable, and two rates 48/96 sidestep the 6.5 Hz partial-beat trap). Track
A (SE_MAIN, 36.1 s): pilot, pan 0/32/64/96/127, LPF 24/40/48/64, velocity 127…16,
30-voice steal (24 survive/6 stolen). Track B (LEGEND, 85.8 s): pilot, release
60/100/114/124 (114/124 = corrected DecayTable tail), R127 reverb residual, decay
122, vibrato 3.75/7.5 Hz, portamento distance (+3/+12 @48) + byte-rate (+12 @24/@96).
Windows 268/4693 and 177/4437 B (nothing dropped for budget). Gate all-green
including byte-identical round-trip (78/0). Prediction-validated (recalibrated
player): pan 32→+7.58 dB, velocity (vel/127)², release −20 dB after
2.04/0.86/0.42/0.10 s, vibrato FM 3.67/7.33 Hz. Open risk carried to ROADMAP:
`0xD1`/`0xD3`/`0xD9` override honoring in the BGM-player path is untested (B1r's
natural-R127 reverb residual is override-free and always valid).

## Battery v2 — console capture, analysis, and four more player fixes (2026-07-16)

The v2 cartridge was played on the New 3DS via Luma LayeredFS and both tracks
captured hands-free over the line-in rig. Full arc:

**Capture.** `tools/console-capture` navigation proven end-to-end: HOME → the
StreetPass Mii Plaza tile (4th app from the left) → walkable plaza → `Y` "Switch
Icons" → the Music Player feature (music-note icon) → track list. Track A = "Main
Theme 1" (`BGM_MAIN_Mii_Only_One`); track B = "Find Mii - Dark Room"
(`BGM_DEN_EMPTY_LANDSCAPE`). Battery-not-retail confirmed by the silence-gap loop
period: track A ~35.9 s, track B exactly 85.79 s. **Two rig defects, both invisible
to a naive peak check, were caught and fixed:** (1) the first take was **dual-mono**
— the Focusrite was capturing only input 1, so one 3DS channel duplicated to both
(L−R −92 dBFS); detected by `pan=c0-c1` and fixed by capturing both inputs. (2) the
Windows input was at 100%, putting the vel-127 pilot near −1 dBFS; **`astats`
flat-factor (0) + peak-count (2) proved the first take never actually clipped**, and
`AudioDeviceCmdlets` set the input to 50% (pilot ≈ −6 dBFS) for the re-capture. The
true-stereo re-captures (`BATTERY_A/B_v2_stereo.wav`) show full L/R separation
(max|L−R| = peak) and supersede the mono take.

**Track A (pan/LPF/velocity/steal).** Pan law = **constant-power sqrt** confirmed at
the split level (byte 32 −4.83 dB, byte 96 +4.82 dB; sqrt residual 0.10 dB vs cos/sin
2.91 dB), and the **direction is inverted** vs the player (console byte 0 → right).
LPF byte-48 corner ≈ **5.1 kHz** (crossing; the shipped 4100 anchor undershot);
1-pole order + 187.5 cents/unit slope confirmed off byte-24/40. Velocity `(vel/127)²`
confirmed to 0.09 dB over a 35 dB ladder (the filed vel-96 −1.2 dB anomaly REFUTED).
**Steal tie-order resolved:** the 6 lowest keys (48–53) are stolen, 54–77 survive —
confirming FIFO-within-priority steal-oldest and steal-on-priority-tie (the strict
`>` refuse guard). The center cluster fixes only the low survivor edge (HF aliasing) —
a distinct-pan steal-probe-v3 would make the upper edge bulletproof.

**Track B (release/decay/LFO/porta/reverb).** `0xD3`/`0xD1` overrides ARE honored in
the BGM-player path (not instant cuts). Release slopes byte 60/100/114/124 =
18.2/44.7/112.5/instant dB/s, matching calcRelease + the /200 divisor to ~3–7%.
**Decay byte-122 spot-check CONFIRMED** (plateau Δ 0.1 dB) — the first console exercise
of the 2026-07-08 DecayTable correction, closing that roadmap item. **LFO rate
REVISED:** rate ∝ byte holds (exact 2× byte48→96) but the console (19.17/38.31 Hz) is
**5.11× faster** than the model's `kLfoRateHz = 5/64`; the console constant is
byte/512 cycle per 160-sample frame @ 32728 (= 32728/81920 = 0.3995 Hz/unit).
**Portamento byte→rate REVISED:** rate ∝ **1/byte²** (byte 24/48/96 = 11.49/2.84/0.713
st/s; byte²·rate ≈ 6578 constant), not 1/byte; the distance law and the byte-48 anchor
(2.841 st/s) are both confirmed. Reverb residual (LEGEND send 127): wet return −7.8 dB,
T60 ≈ 4.0 s, bright (centroid ~9 kHz, not low-passed) — a stage-3 fit datapoint,
contrasting the dry SE bank.

**Independent verification.** A blind agent re-measured the two surprising revisions
from the stereo track B without being told the expected answers: LFO 19.17/38.31 Hz
(∝ setting), portamento byte²·rate ≈ 6578 (1/byte rejected). Both matched to within
tolerance — the revisions are real, not analysis artifacts.

**The four fixes (each a separately-gated commit; play-goldens re-pinned, both BGM
console-tolerance PASS, ab-verify byte-identical 273,350 files).**
- `9769a96` **pan** — equal-power cos/sin → constant-power sqrt (`mgL=√(panPos/127)`,
  `mgR=√(1−panPos/127)`) + inverted direction (byte 0 → R). The near-center BGM
  captures can't adjudicate direction (their ±0.2 dB lean flipped sign, psd within
  gate) — battery v2's ±4.8 dB hard-pan probes do.
- `8c55869` **LPF** — `kLpfByte48Hz` 4100 → 5150 Hz (slope + 1-pole unchanged).
- `f5082e4` **LFO** — `kLfoRateHz` → 32728/81920 = 0.39951 Hz/unit (the byte/512-cycle
  closed form), 5.11× faster. Coverage note: the `vibrato-zelda` golden is inert to the
  constant (short notes + `0xE0` mod-delay gate the LFO off per note); real coverage is
  `ramp-kaen` + `bgm-den-result` — the witness comment was corrected and a re-point filed.
- `4ac1393` **portamento** — rate 1/byte → 1/byte² (`rate = 2.841·(48/byte)²`). No
  golden/capture can discriminate the exponent on current content (the only porta,
  KEY_FLY, sits exactly on the byte-48 anchor where both laws coincide) — correct by
  verified algebra with the anchor unmoved.

**Pan direction — disassembly-settled (NW4C-disasm-handoff Session 7).** The direction
flip rested on the rig's ch0=3DS-left labeling, so it was re-derived purely from
MiiPlaza `code.bin`: the pan routine (0x14AFB8) writes the pan-growing gain to
front-L (`slot+0x3c`, channel 0) and the shrinking gain to front-R (`slot+0x3e`), so
pan 0 mutes front-L → **RIGHT**. Commit `9769a96` **CONFIRMED**. Two refinements fell
out: (a) the engine pan LAW is not literally sqrt but a cos-table linear crossfade
over an exponential position LUT (constant-*sum*) — sqrt is a validated approximation
at the 5 probed bytes but the curve may deviate elsewhere → a pan-fidelity follow-up;
(b) the real driver writes **s16** gains at `slot+0x3c`, NOT the Azahar-HLE-modeled
`f32 gain[3][4]` at `slot+0x04` — the Surround Part B reader address needs reconciling
(channel order L-before-R is unchanged).

---

## Console-in-the-loop automation — the live shakedown (2026-07-18)

The `tools/console-capture` harness (built offline 2026-07-16) had its live
shakedown, closing the roadmap's console-in-the-loop bullet: **every pipeline
stage ran against the real New 3DS, ending in a console-tolerance PASS** —
capture peaks −6.1/−6.2 dBFS, verdict "within tolerance (reverb tail
excepted)" against `PREDICTION_battery_A.wav`. Both live-nav fill-ins are now
measured constants, and the session banked a set of hard-won operational facts.
Offline test suite grew 26 → 32, all green throughout.

**The new console leg.** The n3ds-mcp fork now exposes the console *at boot*:
the Rosalina file service (TCP 4952, replaces launching ftpd), the Rosalina
**text readout** (UDP 4951 — reads the overlay as text with cursor + epoch,
which the video stream can never see because the menu freezes the GPU), and a
remote **menu-close pulse** (the `MENU_CLOSE` interface bit; never B at the
menu root — upstream Luma bug #1852 can hard-freeze the console). Session
prelude: three stale n3ds-mcp server pairs from earlier sessions were holding
UDP 8001 and had to be killed before the stream would bind.

**Fill-in 1 — the Rosalina volume override (rig constant: 65%).** The walk:
open chord → root cursor always resets to the top → `System configuration...`
→ `Control volume` → `Y` toggles ENABLED (the `Value:` row only exists while
enabled), DLEFT/DRIGHT step ±10, DUP/DDOWN ±1, `A` applies → `Success!`.
Measured on battery-v2 track A's vel-127 pilot with the **Windows recording
volume at 100%** (which now never needs touching — the override replaces both
the analog slider and the Windows-side attenuation):

| override | pilot peak |
|---|---|
| 70% | −4.10 dBFS |
| **65%** | **−6.39 dBFS** ← chosen (target −6 ± 3) |
| 60% | −7.60 dBFS |

Taper ≈ 0.35 dB/% (linear-in-dB); channels matched ≤ 0.09 dB; astats flat
factor 0 everywhere (no analog clipping). The harness's
`reapply_rosalina_volume()` was rewritten from the planned blind `Tap` list to
a **closed-loop `RosalinaMenuDriver`**: every press is verified from the
readout's cursor text, the value is read back from the `Value: [NN%]` row, and
the walk self-heals across menu reorderings (`seek_cursor`) — which also
retired the old "verify via an NTR frame region" TODO with something strictly
better. A `FakeRosalinaMenu` state machine in the tests lets the *real* driver
walk end-to-end offline.

**Fill-in 2 — the HOME→plaza prefix + the music-player path.** The HOME
layout had drifted from the calibration memory: leftmost is now an **NTR CFW**
tile, with StreetPass Mii Plaza the 4th tile. Encoded robustly: saturate
DLEFT ×12, DRIGHT ×3, verify the top-screen banner *before* the launching A.
The in-plaza path was corrected from the placeholder DLEFT-walk to the real
route: fresh launch (splash + "Please wait" ~11 s) → "Careful!" modal → A →
announcement cards (ONE A each) → **Y "Switch Icons"** (the games grid never
contains the Music Player) → **touch (52, 172)** (selects + names the tile on
the top screen without launching; `Tap` gained touch support) → A → track
list → DDOWN ×1 = "Main Theme 1" (battery A) → A plays.

**Input hazards measured live (all encoded as harness constants/comments):**
the open chord *leaks its DDOWN* into the app underneath; for ~1 s after the
close pulse the resuming app *drops inputs* (`POST_MENU_CLOSE_DEADZONE_S =
1.2`); the plaza *suspend animation swallows* an X sent ~1.5 s after HOME; and
a Y sent ~2.4 s after a card-dismiss A is swallowed by the dismissal animation
(the clear-modals settle is now 4 s and load-bearing).

**The six takes — what each failure taught.**
1–2. Preflight died with "No response from 4951". Diagnosis chased a wrong
   theory (file-service starvation — refuted by experiment) before take 5
   caught the real one.
3. Preflight PASSED (first full closed-loop walk in the pipeline); deploy died
   with `550 Writes are only permitted under /luma/staging/` — **the boot-time
   file service is write-confined by design** (the fork's firmware-safety
   allowlist). Deploy was reworked to **verify-first**: hash the remote via
   read-back; identical bytes = "already deployed + verified, no push" (works
   at boot); differing bytes push then re-verify, and a staging refusal gets
   an actionable ftpd hint. Bonus fact: the freshly rebuilt cartridge hashed
   identical to the SD copy — `build_cartridge_v2.py` is byte-deterministic.
4. Navigate "passed" its stub checkpoints but the Y had been swallowed — the
   whole tail ran against the games grid, and the record stage captured the
   *walkable plaza's ambient BGM* (itself battery-patched, loud enough to pass
   the level gate). The verdict stage refused (exit 2: the venv lacked numpy).
   Also proven here: the record level gate passes real content at
   the pinned override (−4.3/−5.6 dBFS).
5. The 4951 transient finally reproduced under instrumentation: **a
   concurrent `console_status` query from the MCP session collided with the
   walk** — the command channel serves one reader at a time, and the loser
   starves past `read_once`'s internal 3-try budget. Fix: an outer retry
   deadline on every driver read (`read(timeout_s=4)`), plus the standing rule
   *never query 4951 from the session while a walk is in flight*.
6. Full pipeline: preflight ✓ (clean walk), deploy ✓ (verified, no push),
   navigate ✓ blind, record ✓ (−7.5/−7.3 dBFS)… but the console was sitting in
   **Slot Car Rivals**: this entry drew a *different announcement-card count*,
   and with the D-pad dead during cards, the surplus A landed on the games
   grid (whose cursor position compounds across sessions). **The verdict gate
   correctly rejected the imposter audio ("out of tolerance")** — a
   mis-navigation cannot produce a false PASS. Conclusion filed on the
   roadmap: the modal boundary is un-navigable blind; it needs RegionMean/
   template verification, which requires the standalone NTR-owning
   configuration.
7. (Closing run.) Navigation driven with session eyes over the proven path,
   then harness `record` (78.2 s with a 6 s lead-in) + `stop_playback` +
   `verdict`: **PASS**. All three verdict exits (0/1/2) were exercised live
   across takes 4/6/7.

**Architecture facts for future runs.** The console streams NTR video to host
UDP 8001 only — a single bind — so the harness and an interactive n3ds-mcp
session can never both own frames. Shared-stream mode = inject a stub NTR eye
and let the session verify screens (the underlying `NTRClient` is the identical
class the MCP server runs live); standalone mode owns the stream and can run
real screen verification. Battery-v2 pass lengths are now module constants
(`SECONDS_PER_PASS_V2`: A 36.1 s, B 85.8 s). Close-suspended-software is
HOME → X → A.

**Collateral fix.** Rebuilding the v2 cartridge from a clean tree exposed a
stale gate: `check_prediction_v2.py`'s pan check still expected the
pre-inversion direction (it was written before player fix `9769a96` flipped
pan to the console-confirmed byte-0→RIGHT law) and failed the correct render.
The check now asserts the monotone-*increasing* L−R split; the build passes
all gates again.

### Addendum 2026-07-19 — the card-boundary conclusion named a prerequisite it did not have

Take 6 above concludes that RegionMean/template verification "requires the
standalone NTR-owning configuration." That conclusion was not wrong about the
*need* for screen verification — it was wrong about the cost. An NTR-free eye
already existed when it was written: Rosalina "Take screenshot" dumps the frozen
app framebuffers to `/luma/screenshots/`, fetchable over the boot-time file
service, documented in n3ds-mcp's `firmware/README.md` ("Eyes without NTR") at
2026-07-18 19:36 — 2h34m before this entry was filed. It was never cross-checked
against the shakedown's conclusion. Uncompressed BMP is in fact *higher* fidelity
than the JPEG-80 NTR stream `RegionMeanVerifier` was built to tolerate.

Left as a standing lesson, since it is the second instance of the same failure in
this project (the other: Surround Part B carried a "a human must hold the console"
blocker for a day after the menu became machine-drivable). **When a conclusion
names a prerequisite, re-check the dependency repo's log before the conclusion
hardens into a roadmap gate.** Both errors pointed the same way — toward more
expensive work than was actually required.

Not a retraction of the entry above; HISTORY records what was believed at the
time. The roadmap bullet has been corrected.

## Hardware-RE session — Surround Part B bound, the gain address settled, the console-in-the-loop legs closed (2026-07-19)

The New 3DS drove the whole session over `n3ds-mcp`: screenshot-eye orientation,
a cartridge deploy over the new file-service titles lane, the Surround Part B
live register read, and a Stereo-restore on the way out. Four offline workstreams
landed alongside it (three Opus agents + orchestrator edits), each adversarially
reviewed before commit.

### Surround Part B — `span` (0xD7) IS the DSP MAIN rear gain lanes, and the gain address is Candidate A

Part A proved (2026-07-11) that `span` is *audible* in Surround. Part B binds the
opcode to the register. The `build/partb` span-sweep stimulus cartridge
(`MeetSound.bcsar`, sha `bba32a3f`, byte-identical stage-1 round-trip gated) was
deployed to the real LayeredFS path, the console switched to **Surround**, the
Rosalina GDB stub enabled, MiiPlaza attached on **port 4000**, and
`gdb_read.py`'s dual-dump fired against the sustained span-sweep voice (voice 0).

The read is decisive on **both** open questions at once:

| span phase | MAIN frontL/R (f32 @ +0x04) | MAIN rearL/R | front²+rear² |
|---|---|---|---|
| span = 0 | 0.7071 | 0.0000 | 0.500 |
| span ~ mid | 0.6108 | 0.3563 | 0.500 |
| span ~ high | 0.3452 | 0.6171 | 0.500 |

The rear lanes `gain[0][2]/[0][3]` grow monotonically with `span` while the front
lanes fall, conserving power (= 0.7071² at every point) — a textbook
constant-power front↔rear crossfade. `output_format` read **2 (Surround)**
(the intermittent 0/Mono reads are a double-buffer race on the `output_format`
word alone — it is written to one bank per frame; the gains are stable across
banks). **Binding: `span` (0xD7) → `SourceConfiguration.gain[0][2]`/`[0][3]`,
the MAIN-bus rear lanes.**

The same dump settled the standing **"gain address is wrong in two tools"** bug.
On every voice, the s16 lanes at slot+0x3c (Candidate B, disasm Session 7) were a
*fixed constant* (FL=FR=0, RL=59910, RR=11793) that never tracked `span` and
failed the pan-law signature (FL+FR ≠ 32768), while the f32 gains at slot+0x04
(Candidate A, Azahar HLE) carried the entire constant-power signal. **Candidate A
(f32 @ slot+0x04) is the live DSP shared-memory gain layout; Candidate B (+0x3c)
is disproven as the shared-mem field — it is the ARM11-side intermediate the
disasm found, which the DSP-region read sees only as stale bytes.** This confirms
the oracle's own unity-click prediction (`dsp-oracle/PORT-NOTES.md` §6) and
vindicates the warning that Session 7's "DSP-RAM" label was an untraced-base
inference. The cross-tool authority `tools/dsp-shared/dsp_gain_geometry.h` was
flipped to `DSP_SRC_GAIN_SETTLED=1`, canonical = Candidate A,
`DSP_SRC_GAIN_DRV_DISPROVEN=1`; `shared_mem.h`, `dsp_regions.h`,
`DSP-TAP-DESIGN.md` and the partb README were reconciled to the settled verdict.

**Mechanism facts recorded for future GDB reads.** The Rosalina stub only halts a
process on the *first* connect after arming — selecting the process in the list
freezes it "waiting"; on GDB detach it runs free, so a later reconnect reads a
*running* process (garbage / `E0e` read error). Each snapshot therefore needs a
re-arm (deselect→reselect in the process list). Enabling the debugger requires
the process list to show `( )` checkboxes; if it shows bare names, "Enable
debugger" was reset (a dead process drops it) and `A` opens the memory viewer
instead of arming — re-enable it first.

### The deploy leg moved onto the file-service titles lane — and a hard NTR⊥STOR constraint

`console_capture.deploy()` now pushes over the boot file-service `/luma/titles/`
STOR lane (port 4952), retiring the ftpd:5000 dependency for cartridge deploy. It
refuses an over-16-MiB cartridge **client-side before any transfer** (an oversize
STOR is only rejected after streaming the whole file — ~149 s for 16 MiB), keeps
verify-first semantics (RETR+sha256, skip-if-identical, push-then-re-verify), and
on a STOR failure probes the parent directory to name a missing LayeredFS tree
(the lane has no MKD). The 6,110,784 B Part B cartridge round-tripped byte-exact
in ~45 s at 131 KB/s.

A new hard constraint surfaced live and is now guarded + documented: **while
NTR-HR streams video, any sustained STOR to the console dies within seconds**
(measured: the 6.1 MB push aborted at 8 KB, a 1 MB push at ~144 KB, WinError
10053 both; RETR of 6 MB is unaffected; small ~16 B STORs succeed). On a quiet
radio (post-reboot, no NTR) the same 6.1 MB STOR completed in 45.6 s. `deploy()`
now inspects the *existing* NTR client (never constructing one — that would itself
start streaming) and fails fast with a "stop the stream / reboot first" message
when a write is needed; the verify-only path (identical bytes → RETR) still
succeeds with NTR up. A second quirk: **NTR-HR does not survive a System Settings
launch** (the stream froze on the app-close and never recovered until BootNTR was
relaunched).

### The rest of the console-capture host trio, the regression gate, and the manifest reconciliation

Two more host-side seams landed (offline, 51 tests): a per-step **`ScreenSource`**
abstraction (NTR default; a `RosalinaScreenshotSource` that opens the menu, takes
a screenshot, closes, and fetches the newest `/luma/screenshots/*.bmp` by
set-difference of the directory listing to survive the bogus-future-dated litter
confirmed on the SD this session — with guards refusing it mid-record and unless a
step declares `menu_leak_safe`), and a **`SoundTestProfile`** dataclass lifting the
plaza constants (the HOME→plaza prefix corrected to the **3rd tile / 2× DRIGHT**
per the live layout; the banner checkpoint is the real guard).

The **regression gate** (`tools/gate/gate.ps1`) orchestrates the five offline nets
(ab-verify, play-goldens, diag-goldens, roundtrip-verify, console-tolerance)
cheapest-first as isolated `pwsh` children honouring the 0/1/2 (+ab-verify's 3)
exit contract, into one summary table with a 0/1/2/3 verdict (FULL PASS / FAILED /
ERROR / REDUCED). `-SkipCorpus` forces a loud REDUCED; a missing binary fails
fast BLOCKED with the exact VS 18 build command (it never builds); a
missing/altered gate-critical golden marks its net DEGRADED so
`console-tolerance`'s silent-skip can't shrink into a smaller PASS. A checked-in
`goldens-manifest.json` (hashes/provenance only) is verified first. A gate line
was added to `CLAUDE.md`.

The four "SE capture" manifest rows were **reconciled from `never-recorded` to
`obsolete-superseded`**: the isolated-note plan was abandoned 2026-07-14 because
those SEs only fire inside a music sequence, so a standalone isolated-SE WAV is
not physically capturable — their calibration targets are already exercised by the
present battery-v2 A/B rows (each obsolete row now names its `subsumedBy`). The
rig was confirmed live this session (a test capture returned real audio, clipping
at 0 dBFS because the 65 % volume override was not set), so the reframing is not a
capability gap — the isolation is impossible by construction. `gate.ps1` gained an
`obsolete` counter so the report stays honest and no longer emits a false "NEEDS
CONSOLE" gap for them.

### Battery B's track index, and the card boundary (content-gated)

Battery B ("Find Mii - Dark Room") is **22 DDOWN from the Music Player list top**
(Entrance 0, Main Theme 1–6, Salesbunny, StreetPass Birthdays, VIP Room, Puzzle
Swap ×4, then Find Mii Title/Palace Theme/Kidnapped!/Captive Mii/Venture Forth/To
Battle Heroes!/Current Results/Fight On Heroes!/**Dark Room**), walked with a
screenshot checkpoint on the highlighted row.

The **card-boundary reference frames** could not be captured: the fresh plaza
launch showed **no announcement cards** (they are pending-StreetPass-gated and
none were queued). The `ScreenSource` screenshot-eye is built and offline-tested,
ready to consume the frames whenever cards next appear — the item is content-gated,
not tooling-blocked.

## The DSP tap's first devkitARM build — five scaffold assumptions corrected against the real loader (2026-09-09)

The analog-free capture program's console side (`tools/dsp-tap/`, the Luma 3GX
plugin) had never been compiled — the 2026-07-16 authoring session had no
devkitARM. With the `debian-on-s1` dev VM ready (devkitARM 16.1.0, libctru
2.7.0 already installed), this session took it through the full build chain:
compile → link → pack → independently validate the packed `.3gx` against the
loader's own struct definitions.

**Tooling first: 3gxtool is not what the scaffold's comments guessed.** It does
not come from a PabloMK7 GitHub repo (dead link) — it is
[ThePixellizerOSS/3gxtool on GitLab](https://gitlab.com/thepixellizeross/3gxtool),
a small C++/CMake tool (permissive license; build-tool only, so it never taints
the GPLv3 plugin). devkitPro's pacman does not ship it. Built once on the VM
(`git clone --recursive` + `cmake .. && make`; the only build warning is a
harmless static-dlopen note about the unused encryption-lib feature). It is now
a permanent resident at `~/caesar-build/3gxtool/build/3gxtool`.

**The loader's real entry contract (read from upstream Luma3DS master:
`file_loader.c`, `memoryblock.c`, `pluginLoader.s`, `plgldr.h`):**

- The loader reserves the plugin memblock at `0x07000000` (LINEAR, size from the
  plgInfo `MemorySize`; 5 MiB for us), writes the 0x100-byte `PluginHeader`
  there, copies the segments to `memblock + 0x100` = **`0x07000100`**, remaps the
  whole block RWX, and patches the game's entry instruction to eventually
  **`blx 0x07000100` — a hardcoded address**. The ELF entry field is never used
  by the loader; 3gxtool merely requires `e_entry ==` first-segment base.
  So `_start` must be the physical first byte of `.text` (`.text.start` pin).
- The entry is called **on the game's own main thread, before the game's
  `main()`**. The scaffold ran the capture loop in the entry and never returned —
  that would have hung the game at boot forever. It now spawns the sampler with
  a raw `svcCreateThread` (static 16 KiB stack, game-main priority, any core),
  drops the handle, and **returns**.
- `CheckPluginCompatibility` matches the `_3gx_Targets` entries against the
  **low u32 of the running title's ID** — MiiPlaza's target is `0x00021800`
  (137216), not the full `0004001000021800` the scaffold had listed (which, as a
  bonus, could not survive 3gxtool's `as<u32>()` anyway).

**3gxtool-enforced shape — each a hard error the first build actually hit:**

| Error | Cause | Fix |
|---|---|---|
| `Too many segments!` risk | a 4th PT_ARM_EXIDX segment from `.ARM.exidx` content | `-fno-unwind-tables -fno-asynchronous-unwind-tables` (the plugin never unwinds) |
| `The segments is not word-aligned!` | `.rodata` ended at 49 bytes | pad each output section's **end** to 4 (segment `ALIGN` at the *next* section is not enough — the segment size itself must round) |
| `Non-contiguous segments!` | ld silently bumped `.bss` to a 32-byte boundary (the ring pool's `aligned(32)` input), leaving a 12-byte gap after `.rodata` | end `.rodata` on `ALIGN(32)` so the data segment starts flush |
| `Entrypoint should be zero!` (i.e. e_entry must equal the base) | — | satisfied by the `.text.start` pin: `_start` lands at `0x07000100` |

Region overflow (1 MiB region vs a 4 MiB `.bss` ring) was the other fix — the
linker region is now `ORIGIN 0x07000100, LENGTH 0x004FF000`, matching the
loader's 5 MiB memblock minus header and a page of slack.

**No crt0 runs** (`-nostartfiles`), which reshaped the runtime:

- No heap at all → the 4 MiB SD ring and its control struct are **static
  `.bss`** (free: the loader zeroes the whole memblock, and `bssSize` is
  accounted into `exeSize`), and libctru's allocating `threadCreate` is replaced
  by raw `svcCreateThread` + explicit `svcExitThread` (a return would run off
  the stack); joining is `svcWaitSynchronization` + `svcCloseHandle`.
- `__service_ptr` is normally provided by crt0 (the APT-injected service list);
  we define it as `NULL`, which makes every service resolve through our own
  `srvInit()` session — and `fsInit()` **must** follow `srvInit()` (the first
  rewrite dropped the scaffold's `fsInit()` entirely; the link then exposed the
  missing `__service_ptr` via libctru's `env.o`, and the review pass caught the
  missing `fsInit`).

**`.plgInfo` rewritten to 3gxtool v1.3's actual key set** (read from its
`main.cpp`): top-level `Version{Major,Minor,Revision}`, `Author`, `Title`,
`Summary`, `Description`, `Compatibility: console`, `MemorySize: 5mib`
(loader size index 0 → the 5 MiB slot), `EventsSelfManaged: true`,
`SwapNotNeeded: true`, `Targets: [137216]`. The scaffold's `Flags:` block with
`MemoryRegionSize: 5` was fiction — unknown keys are silently ignored, so it
would have defaulted to "Any" compatibility.

**Result:** `build/dsp-tap.3gx` (6,768 B; the >2 MiB pack warning is expected —
the 4 MiB is NOBITS `.bss`, costing no file bytes and no heap). Independent
validation, from the packed file alone: header magic `"3GX$0002"`, version
0.1.0, flags word 0xC3 (5 MiB region, console-only, events-self-managed,
swap-not-needed), target `[0x21800]`, section sizes summing exactly to the ELF
image bytes (0x17f8 + 0x48 + 0 + 0x40d76c = 0x40EFAC), the loader's built-in
checksum recomputing byte-exact (0xdb29f147), the loader-copy layout
(0x07000100 / 0x070018F8 / 0x07001940) matching the ELF VMAs, and the first
code word at 0x07000100 being `_start`'s `push {r0-r4, lr}` — the hardcoded
`blx` lands on it in ARM state.

Both sources compile warning-clean under `-Wall -Wextra` (the only compile
error ever produced was `ThreadFunc`'s `void*` argument). All changes are
quarantined to `tools/dsp-tap/` as designed — caesar_core, the CLI, and the
gate are untouched.

**Still on the console:** install to `sd:/luma/plugins/0004001000021800/`,
enable the Rosalina plugin loader, confirm `tap_probe()` sees the frame counter
advance, then validate a short dump against a caesar stage-2 render — the
hardware-side items in DSP-TAP-DESIGN.md §6, and the entry now required for the
program's item 5 (dumper-on/off A/B).

## One Uprising sequence pinned note for note in a CD master: `--zones`/`--trace`, `tools/sample-locate`, and the table-less bank-binding fix (2026-11-16)

Driven from a session in another project: the transition effect in a Smash 3DS
medley track had to be identified. Not roadmap work.

### What was found

The effect is one Kid Icarus: Uprising sound: shared archive `us/02.snd`,
sequence list index 286 (SEQ_12, record 419, bank file 35), tempo 75, timebase
48, 14 notes, no effect sends, root key 60 on all three waves of wave archive
file 62 (slot 14 = 22050 Hz 0.50 s, slot 39 = 22050 Hz 0.64 s, slot 35 =
20000 Hz 2.28 s):

| tick | wave | key (track pan) | vel |
|---|---|---|---|
| 0 | 14 | 60 (64) | 127 |
| 6 | 39 | 57 (27), 59 (100) | 127 |
| 26 | 14 | 60 (64) | 64 |
| 28 | 39 | 59 (27), 57 (100) | 70 |
| 52 | 14 | 60 (64) | 25 |
| 53 | 39 | 59 (27), 57 (100) | 40 |
| 64 | 35 | 60 (64) vel 100; 53 (27), 52 (100) | 115 |
| 142 | 35 | 55 (24), 53 (104), attack 64 | 95 |

The same sequence was located independently in a lossless CD master (Kid
Icarus: Uprising soundtrack, "Wrath of the Reset Bomb" medley) by matched
filtering the three waves at semitone speeds, per stereo channel:

- Every note-on sits on the engine frame grid (160/32728 s) within 0.105 ms:
  frames 0, 20, 88, 95, 177, 180, 218, 484 after the first note, i.e.
  `floor(tick * 16.667 ms / 4.889 ms)`. The recording came from the real
  engine.
- Speeds are exact semitones (refined to within half a cent; the booms cancel
  to -26 dB over 3 s, which bounds the speed error near 15 ppm).
- Levels follow `(vel/127)^2`: the wave-39 pair echoes sit 9.4 and 19.5 dB
  under the first pair (expected 10.3, 20.1), the wave-14 echoes 11.5 and
  29.6 dB under the first (expected 11.9, 28.2).
- Attack 64, measured per engine frame on the recording: -80, -29 x4, -16,
  -11 x2, -5 x5, then 0 dB.
- Length-0 notes (all five wave-35 notes) play the wave to its end.
- Panned notes are about 25 dB down in the opposite channel.

A rebuild from the three waves and that table cancels the music-free recording
by 26 to 28 dB on the wave-35 notes, 17 dB on the first wave-14 note and 15 dB
on the first wave-39 pair.

### What changed in the tree

- `caesar-play --zones` and `--trace` (`src/play`): read-only TSV diagnostics.
  `resolveVoice` and `getBank` report why a note cannot sound through optional
  out-parameters; no decision changed. Render identity: all 333 sequences of
  `us/02.snd` rendered with the old and new binary hash the same, and
  play-goldens passed ("ALL 8 render(s) byte-identical").
- `tools/sample-locate/sample_locate.py`: the matched-filter instruments used
  above as one tool (`speeds`, `semis`, `pursue`, `fit`, `all`); it reproduces
  the session's measured table.
- `src/Csar.cpp`: the sound record's symbol-index word is now consumed whether
  or not the archive has a string table. Before, a table-less archive left the
  bank reference 4 bytes short, `BankIndex` read the bank table's count
  (always 1), and every sequence bound to bank position 1. On `us/02.snd`:
  376 of 451 notes dropped as `program-range` before, 7 after (4
  `program-range`, 3 `no-zone`); extraction put all 246 sequences (`.bcseq` + `.mid`)
  under `BANK_24` before, 18 bank folders after.

### Gate, 2026-11-16 (working tree, baseline 83c0266)

diag-goldens PASS, play-goldens PASS, console-tolerance PASS, roundtrip-verify
PASS. ab-verify reports output FILE differences, all of them the intended
relocation: 93 archives, 0 files changed in place, 13,604 added, 12,356
removed, only `.bcseq`/`.mid`, console output identical. Exactly the four
corpus archives without a string table are touched (three Pokémon
`niji_sound.bcsar`, `3DSNand/sound/safe.bcsar`); the other 89 are
byte-identical. Every removed file reappears with the same name and content
under another bank folder (0 lost); each Pokémon archive gains 416 files that
used to overwrite one another in the single wrong folder. Re-run on the final
build (with the bank-index range check): same result to the file, so the check
rejects nothing in the corpus. The gate itself exits 1 on any file difference,
so this change cannot produce a full pass; the evidence above is what stands in
for it.

### Delegation log

- `scout`: caesar play/bank/sequence code facts for the brief. Useful; flagged
  the missing drop-reason plumbing and the unverified table-order assumption.
- `impl` (Sonnet), `--zones`/`--trace`: delivered, found the `Csar.cpp`
  binding bug on its own. Started at `impl`, not `implement_single`, because
  the work had to iterate against a game archive that is not in the repository.
- `impl` (Sonnet), `tools/sample-locate`: delivered, all six acceptance items
  matched. Started at `impl` for the same reason (reference audio and game
  waves outside the repository).
- Orchestrator: the measuring scripts themselves (written while measuring) and
  the three-line `Csar.cpp` fix (under the 30-line bar).
- `reviewer` (Haiku): no finding at high or medium on `src/play`, no path found
  where a render can differ from HEAD. Two mediums on `sample_locate.py`, both
  folded: peak listing blanked every pitch row around a pick, hiding a chord in
  one channel (now only rows within 50 cents); `semis` ignored
  `--tpl-offset-ms` in its reported time. Lows folded: bad-argument tracebacks
  now exit 2 with one line, a dead branch in the subtraction curve removed, the
  written-gate caveat documented in the `--trace` header.
- `review_fast` round 1 (snapshot before the `Csar.cpp` fix): GLM-flash refused
  on weekly quota, DeepSeek-flash stood in and finished; shop26 errored at
  35 min with partial text only (it had confirmed the `resolveVoice` decision
  order and a clean GCC `-Wall -Wextra -Werror` compile). DeepSeek ran a
  200k-case fuzz of `resolveVoice` against a verbatim HEAD copy and GCC 12 with
  extra warnings: no finding on `src/play`. Three findings on
  `sample_locate.py` (the `semis` time offset again, non-positive speed bounds,
  inverted ranges), all folded.
- `reviewer` (Haiku) on the `Csar.cpp` fix: pass with nits. The read is right
  for all three record types; the wave-archive, bank and group record parsers
  do not read past their own conditional word; with the fix the bank reference
  sits at record + CbnkOffset + 0x1C for both archive kinds, matching
  `tools/capture-cartridge/build_cartridge.py`. One medium, folded: Export
  indexed `CbnkRecords[BankIndex]` unchecked, and the fix lets a table-less
  archive carry a real (possibly malformed) index, so Parse now rejects an
  index past the bank table. The `-w` position of skipped stream/wave-sound
  records moves 4 bytes onto the type field for table-less archives.
- `review_fast` round 2 (snapshot with the `Csar.cpp` fix, before the range
  check): shop26 and DeepSeek-flash both finished (GLM-flash again refused on
  quota). Eight findings, all low, no disagreement with the fix. Folded: the
  two reviewers' shared note that the warning-position comments no longer held
  for table-less archives (comments updated), the unchecked export index (the
  range check above), a one-frame-short suppression slice, a placeholder row
  from `all` for a wave too short at every semitone, a docstring that said
  sample time for a playback-time offset, and a validation that refused a
  single-pitch scan.
- `review_fast` round 3 (final state: the range check, the comment edits, the
  last tool edits): shop26 and DeepSeek-flash both finished. shop26: no
  finding; it searched the docs and `build_cartridge.py` for a "no bank"
  sentinel in the bank-reference field and found none. DeepSeek-flash: one low
  (non-finite arguments slipped past the new tool validation), folded by the
  orchestrator without a further round. Not run by any reviewer: the corpus
  A/B and the real-archive traces (no game data in the review containers);
  those rest on the gate runs above.

## Issue-tracker pass: the tracker organised, CI repaired, the DSP tap brought up on the console (2026-11-26)

A session whose brief was the tracker itself: finish moving project state into
GitHub Issues, organise it, then work the queue. New finds were to be fixed in
place, not filed.

### The tracker

The 46 issues from the 2026-11-16 migration carried types but no milestones and
no native links; every dependency was a sentence in a body. Added the `v0.6.0`
milestone, six blocked-by links (#23 on #22; #26 and #27 on #25; #29 on #28;
#32 on #18 and #19) and grouped the capture-program issues (#24 to #27) under
stage 3 (#18). #12 (Linux and macOS presets) was already shipped in a517e66
and is closed after a fresh-clone preset build on Debian.

A 44-agent sweep then read HISTORY, the design docs, the tool docs, the source
comments, the changelog and the agent memory for open work no issue covers, and
audited each issue against the current code. 88 candidates came back. They were
verified one by one against the tree; what survived went onto the issue that
owns it as a note, or was fixed here. The audit's per-issue code facts are what
the implementation briefs of this session were written from.

### CI had been red for nine days: GCC 15

The sweep's audit of #11 turned up something no issue tracked: the Linux job
has failed on every push since the hosted runners moved to Ubuntu 26.04
(GCC 15.2). Two independent breaks, both in vendored code:

- `src/libsmfc/libsmfc.h` does `typedef int bool` whenever `bool` is not a
  macro. C23 makes `bool` a keyword and GCC 15 defaults to C23.
- About twenty sf2cute headers use `uint16_t` and friends with no `<cstdint>`.
  libstdc++ 15 stopped including it transitively.

Fixed in `CMakeLists.txt` without touching the vendored sources: libsmfc is
pinned to C99 (`C_STANDARD 99`; MSVC has no C99 switch and takes no flag), and
sf2cute's own translation units get `-include cstdint` on non-MSVC compilers.
Reproduced and verified in an `ubuntu:26.04` container on the dev VM (GCC
15.2.0): before, the errors CI shows; after, all three binaries build. On
Windows the change relinks nothing but the player (see the gate below).

`.mcp.json` and `.claude/` (machine-local agent tooling: an absolute path and a
LAN address) are now in `.gitignore`. Both outside reviewers of the next change
flagged them, because an untracked file rides along in every review snapshot.

### #36: `getBank` re-parsed a bank it already knew it could not build

`play::getBank` cached a built bank and nothing else, so a `0xB6` switch to a
bank that is external or does not parse ran the locate and the parse again on
every note. `LoadedArchive::switchBanks` is now a vector of
`{bank, failed}` slots: a slot holds the built bank or the reason it cannot be
built, and a remembered failure answers at once. Renders, `--trace` and
`--zones` are unchanged; the one visible difference is stderr, where a bank that
fails to parse prints its error block once per sequence instead of once per
note (all three reviewers pointed at the first wording of the changelog line,
which said output-identical without that caveat).

Gate, 2026-11-26, on the final tree (this fix plus the CMake change), baseline
a14ef4d: **full pass**. diag-goldens, play-goldens, console-tolerance and
roundtrip-verify pass; ab-verify is byte-identical and console-identical over
93 archives and 274,598 files.

### #25 and #27: the DSP tap on the console

The New 3DS was on stock Luma (its `boot.firm` had been swapped back on
2026-09-19 while chasing a boot problem that turned out to be unrelated), so
the remote file service, the menu readout and remote reboot were gone. With the
owner's go-ahead the fork build was put back over FTPD: staged, hash-checked,
then swapped in, with `boot.firm.stock` left beside it.

Six runs, each on a new build:

| run | build | how | records | missed | notes |
|---|---|---|---|---|---|
| 1 | first devkitARM build (2026-09-09) | captured from process entry until the game was closed | 65,237 | 3,988 + 1,111 dropped | plaza took about 4.5 min to load; one counter restart |
| 2 | GLM patch + sampler at priority 0x18 | armed, Part B cartridge | 18,410 | 2 | first clean capture |
| 3 | same | armed, battery v2 track A | 17,105 | 0 | the validation of record |
| 4 | review round 1 | armed, with an analog recording alongside | 18,410 | 0 | perturbation pair (#27) |
| 5 | review round 2 | armed BEFORE launch, across the plaza load | 18,410 | 5, plus 1 rebase | counter-restart fix checked |
| 6 | review round 3 (final) | armed, battery v2 track B, 120 s cap | 23,821 | 0 | reader reports it clean |

What run 1 taught, in the order it was read off the dump:

- The loader ABI and the no-crt0 runtime were right the first time: the game
  booted and a structurally valid file appeared. The probe passed at process
  entry, because the DSP's frame counters are already running before the game's
  sound system starts.
- Capturing from boot is the wrong mode. The first SD write stalled about 10 s
  behind the game's own loading, the 4 MiB ring overflowed twice, and with a
  flush on every chunk the plaza took minutes to load.
- The sampler ran at the main thread's priority. With nothing loading it lost
  nothing in 165 s; while the scene loaded it lost one frame in four, each after
  10 ms or more without a poll: on the app core a thread is not preempted by its
  equals.
- The game restarts its frame counter when it re-initialises sound (52824 to 4
  across 212 ms). The first reader counted that as 12,715 lost frames.
- Every voice slot is a delta. The raw bytes of a silent voice flipped between
  two unrelated images every 5 ms, because the two banks alternate and the game
  writes only the fields it flags in the slot's dirty word. Decoded through the
  dirty word, a 90-second capture of one held voice is 27 events.

What was built in response is in `tools/dsp-tap/DSP-TAP-DESIGN.md` (sections
3(c) to 3(e) and 6): the breadcrumb log, the waiting probe, the arm file in
`/luma/staging/` (the one folder the file service can both write and delete
in), batching, the priority ladder, and `dsptap_inspect.py`.

Run 3 is the stage-2 validation: battery v2 track A, 17,105 frames with no gap,
compared event by event with `caesar-play --trace` of the same sequence. All 19
onsets agree within 4 ms, every gate within a frame, the pass length is
36.059 s against 36.06, the octave-up probes read rate 2.0, and the velocity
ladder is (v/127)^2 to five decimals at all eight steps. The one disagreement
is the pan direction and the fine shape of the pan law, which the same day's
disassembly (handoff Session 8) had also contradicted: the console writes pan
byte 0 to DSP lane 0, and bytes 32 and 96 give 0.86828/0.49608, the 257-entry
sqrt table at index 63, not a continuous curve over pan/127. Fix tracked in
#29.

Run 4 is #27. One battery pass was recorded through the analog rig with the
tap capturing and one with it idle. Every probe matches within 0.003 dB except
the two quietest (0.03 and 0.11 dB), which sit a few dB above the -66.5 dBFS
floor, and the 20 ms envelopes correlate at 0.999998. The rig caveat: its
Windows input was delivering one channel duplicated to both that day, so the
pair proves the tap does not disturb the audio but says nothing about left and
right. The captured input carried lane 0 at the tap's levels to 0.03 dB.

Run 5 checks a defect found only in review: the sampler's "is this counter
newer" test was a signed 16-bit compare, so a restart from a counter in the
lower half of the range would have recorded nothing until the new counter
climbed back (up to 160 s). Armed before launch, starting from counter 0x0AD0:
18,410 records, 5 missed, 1 rebase, ring peak 14% of the pool, and the plaza
loaded at its normal speed.

Run 6 is the final code on the console: battery v2 track B (the LFO and
portamento probes) for 116 s, 23,821 records, none missed, none torn, no drops,
and `dsptap_inspect.py` exits 0. Its 6,705 decoded events (per-frame pitch and
gain on two voices) have not been compared with the model yet. Both battery
dumps and the two analog takes are kept in `tools/dsp-tap/captures/` on the dev
machine (gitignored).

Left on the console for the owner to know about: the plugin loader is enabled
(it survived a reboot, so Luma saved it), the volume override is at the rig's
65%, the battery v2 cartridge replaced the Part B one, and the plugin and its
last dump are in `/luma/plugins/0004001000021800/`.

### #29, #33, #39: three player fixes with the engine behind them, and what reviewing them turned up

Disassembly Session 8 (handoff document) and the tap's battery captures (above)
between them settled what three open issues had been guessing at. The player
fixes were written from those two sources (impl-opus, one patch per issue,
each gated on its own), reviewed by three readers, and extended where two of
them found the same gap.

**#29, the pan law.** `p = clamp((pan − 64) / 63, −1, 1)`; left =
`T[(int)((p+1)·128 + 0.5)]`, right = `T[(int)((1−p)·128 + 0.5)]`,
`T[i] = sqrt(1 − i/256)`; the track pan is clamped before the note pan and the
init pan are added. Pan byte 0 is hard left. The table reproduces the console's
gains at bytes 0/32/64/96/127 to five decimals. This reverses the direction
shipped in `9769a96`, which had rested on the analog rig's channel labelling
and on Session 7's misread routine. The console-tolerance net still passes
(its two captures are near-centre music: left/right balance moved from −0.11 /
−0.19 dB on the console to +0.00 / −0.10 in the render), so no capture needed
relabelling. Seven of the eight render goldens move, as they must: every
sequence voice goes through the pan path, panned voices swap sides, and the
centre moves from 0.70988/0.70432 to 0.70711/0.70711. `note-caravel`
(`--render-note`, which skips the pan path) is unchanged. All seven were
re-pinned on 2026-11-26.

*What "left" rests on.* The binary says pan byte 0 drives the DSP's first lane
at full gain; it does not say that lane is the left speaker, and the Haiku
reviewer was right to object to code comments that said "two witnesses" as if
it did. Two things carry the last step. The engine routes a stereo wave's
channel 0 to that lane. And the sound designers named their sounds: in every
LEFT/RIGHT pair the corpus has that carries a pan command, LEFT is below 64
and RIGHT above. Majora's Mask 3D `NA_SE_SY_WIN_SCROLL_LEFT` / `_RIGHT`: 0 and
127. Ocarina of Time 3D, same names: 24 and 104. Mii Plaza
`SE_MEET3_MOVE_MII_LEFT` / `_RIGHT`: 32 and 96; `SE_JOURNEY_PICTRUE_LEFT` /
`_RIGHT`: 34 and 94. WarioWare Gold `SEQ_S_BOSS_DANCING_LEFT1` / `RIGHT1`: 17
and 117. Five pairs, four archives, no counter-example. (Animal Crossing's
`SE_ENV_TRAIN_ARRIVE_*_L` / `_R` fit too, 0→64 and 127→64, but `_L` there
could mean the side or the heading.) Found by searching the gate's extracted
tree for names and reading CC10 from the `.mid` files. A capture on a
two-channel rig is still owed: the analog rig's Windows input records
dual-mono (ch0 − ch1 = 0.00 dB), so it cannot show a side at all today.

**#33, length-0 notes.** The engine gives such a note length −1: it is never
released on a timer. It sounds until its wave ends, its track ends, or a
release reaches it; with note-wait on, the track parks until every channel it
owns has stopped, one tick at least. A held damper does not extend it. Kid
Icarus: Uprising `us/02.snd` sequence 286, the case that opened the issue: the
wave-35 boom notes now ring 2.28, 3.42, 3.63, 3.05 and 3.42 s (the CD master
holds them 2.3 to 3.6 s) and the render runs 5.79 s instead of 2.38. No golden
contains a length-0 note, so none moved. The one-tick park was questioned in
review (the handoff quotes only the entry check); the loop is at `0x1919C4`
and reads `while (wait == 0 && noteFinishWait == 0) Parse()`, so a length-0
note under note-wait does end that tick's parsing.

**#39, the track allocation mask: player half.** The first correction is to the
issue itself and to Session 8's Q1: on normal playback the mask does not come
from the 0xFE command. A sound started from the archive takes it from its INFO
record (`AllocateTrackFlags`, now read by `Csar::Parse`), and its start offset
points past the 0xFE, which the engine reads only when a sound starts from a
label. Measured over the corpus's 34,994 sequences: 14,485 have a 0xFE just
before the start offset, and its mask equals the INFO word in all of them, give
or take track 0's bit (the INFO word adds it in 11,009); the other 20,509 have
no 0xFE there and an INFO mask of 0x0001. With that rule, **78 sounds open a
track their mask does not allocate** (37 in Luigi's Mansion 2's GreenCube, 24
in Majora's JokerSound, the rest scattered), and **1,360 open their own track**
(1,305 in the Pokémon Sun/Ultra Sun archives), which the engine ignores and
caesar-play had been treating as a restart that skipped a command. Both are now
no-ops in the player. Examples: `SE_MUTEKI` goes from 50 events on tracks 0 to
3 to 14 on track 0; `SD_MII_HAPPY4` from 388 events (an unallocated track kept
restarting another until 299 s) to 5.

The converter half is deliberately not done. Dropping those tracks from `.mid`
output changes 78 sounds' files, and the same rule would make 1,360 self-opens
no-ops there too. That is an output change the owner should see first; #39
stays open for it.

**Releases: the gap two reviewers found.** The length-0 fix released length-0
notes on the engine's release paths and left timed notes ringing, with a
comment saying so; and it left `0xDD` as an on/off switch. Haiku failed the
change for the mute half, GLM flash listed the timed-note half. Re-read in the
binary before changing anything:

- `SeqTrack::Close @ 0x201B68` walks the channel list (track `+0xC4`), calls
  `0x201DF8` on every active channel (it sets envelope state 4, release), then
  detaches them all and clears the track's active byte. The player loop (`0x193508..0x193584`: per track,
  `UpdateChannelLength` then `ParseNextTick`, tracks in index order) calls it
  when the parse returns −1, which is `Fin`.
- `0xC8` and `0xB2`-on reach `0x191A84` (ReleaseAllChannel(−1): the same call
  on every active channel) and then `0x1919E8` (FreeAllChannel).
- `SetMute @ 0x191EF8` is as Session 8 Q4 has it: 0, 1, 2 (release all), 3
  (stop all), 4 and above no-op.

So one helper now serves `Fin`, re-open, `0xC8`, `0xB2`-on and mute modes 2 and
3: every channel on the track's list is released at that sample (or stopped,
for mode 3, through the voice pool's stop path), leaves the damper's hold, and
the list is emptied. The player's own stops, which the engine does not have
(the loop point, the exec budget, a stray return, the end of the bank), keep
the old rule: only what would never end is released.

The first build of it moved four goldens, each by one or two notes and by 0.3
to 4 ms: the last note of a track, whose length runs out on the very tick of
`Fin`, was being "released early" because the tick grid is frame-quantised and
the written gate (`len × samplesPerTick`) is not. That is a rounding artefact,
not a release, so a note that is due on the release's own tick keeps its
written gate. With that rule all eight goldens are byte-identical.

What really changes, measured by diffing `--trace` before and after over four
whole archives (`gate_s` is the only column that differs, always shorter):

| archive | notes released earlier | sounds |
|---|---|---|
| Mii Plaza `MeetSound` | 8 of 90,233 | 5 |
| Kirby: Planet Robobot `Torte` | 14 of 15,553 | 14 |
| WarioWare Gold `SoundData1` | 55 of 170,133 | 37 |
| Kid Icarus: Uprising `us/02.snd` | 12 of 451 | 4 |

The largest is a 600-tick note in `SEQ_S_GHOSTSTREET_V_SURPRISE1` whose track
ends 1.3 s in. Seven Kirby sounds share one shape (a 150-tick note on track 1,
the track finishing about five ticks later), so on the console those notes are
their release tails. `SE_WAITING` in Mii Plaza has a note that is released the
tick it starts: its conductor re-opens that track for another routine.

Also from review, small: a bad `0x88` offset now still releases the target
track (the engine closes before it looks at the offset); a negative runtime
note length is documented as played as 0 (the engine would stall the track
for good; nothing in the corpus is known to do it).

**Vibrato depth (found by the tap, no issue).** Battery track B's two vibrato
probes (depth 64, range 1) swing the console's pitch exactly ±50.00 cents:
(depth / 128) × range semitones. The player used depth × range cents, 28% too
deep. One line in `lfoValue`. No golden exercises pitch vibrato (which is what
#30 says about its supposed witness), so it was checked on a render of the
battery sequence itself: 0.786 of the old swing, against 100/128 = 0.781.

**A crash on damaged archives (found by the smoke check, no issue).** An INFO
record's file id and symbol index were used as vector subscripts unchecked, in
all four record loops of `Csar::Parse` and again in `Export`. A large value was
an access violation with no message; a small overshoot read past the table and
could exit 0. Both are now checked while parsing (the file id only for records
that use it as an index: a stream or wave-sound record is skipped whatever its
id says). Two smoke-check fixtures were written first and failed with
0xC0000005 before the fix; the suite is 15 of 15 after. All 93 corpus archives
still parse.

**The gate's stale-binary guards.** Every net watched the whole of `src/`, so
a player-only edit made the converter and round-trip nets refuse binaries that
were current; the way past, `-AllowStaleExe`, also disables the guard for real
staleness. Each guard now ignores the other front ends' sources. It was needed
within the hour: the release fix above rebuilt only `caesar-play.exe`, and the
full gate then ran with no override.

Also confirmed by track B, with nothing to change: portamento (glides settle
after 1056.0 and 4223.0 ms against the model's 1.0560 and 4.2239 s, and the
long one covers 6.39 semitones in its 9 s gate, exactly 9/16.8955 of 12) and
the LFO rate (19.177 and 38.394 Hz against 19.176 and 38.35).

**The second review of the release change.** Haiku passed it with nits and two
of them were real. A tie's one voice could escape a release: closing a tie set
its gate but left it under the damper (so a tie closed with the pedal down rang
on), and an open tie's voice has no gate until the region closes, so the
note-wait parking check read it as ended and dropped it from the track's
channel list, out of reach of the next release. Both fixed (`cbeef85`); in the
four archives one note was caught, Kid Icarus `us/02.snd` SEQ_12, held 11.13 s
where its tie closes at 3.13 s. The Qwen reviewer on the slow lab lane then
found, with a compiled test of the pool, that a mode-3 stop handed to the pool
in advance switched off the mono re-trigger for that voice (`1119c96`).

**A one-shot's end at the pitch it is rendered at (`828bb46`).** The first Haiku
review had noticed that `voiceEndSample` sizes a one-shot from the note's base
pitch while the render advances by the modulated pitch. That is older than this
session, and length-0 notes made it matter, because their end *is* the wave's
end. Given to the first implementation tier (GLM-5.3 in the container) with a
brief; the patch came back in 14 minutes, applied, built clean under MSVC and
left the eight goldens byte-identical. It is not a small effect. Every sound of
three archives rendered with the build before and after:

| archive | sounds | identical | differ | longer / shorter / same length |
|---|---|---|---|---|
| Kirby: Planet Robobot `Torte` | 2,201 | 1,865 | 336 | 74 / 179 / 83 |
| Mii Plaza `MeetSound` | 256 | 241 | 15 | 5 / 7 / 3 |
| Kid Icarus: Uprising `us/02.snd` | 333 | 315 | 18 | 1 / 16 / 1 |

Thirteen of the shorter ones were opened and compared sample by sample: the
common part is identical and what the old file had beyond it is exact silence
(a wave pitched up runs out early; the player had kept the voice "sounding").
The longer ones contain wave that was being cut: `SE_Sub_CfBossOtakebi` differs
from 2.37 s on, where the old render stopped the pitched-down roar. Same-length
differences are a voice inside the sound, or a track that now leaves its
note-wait at the right moment.

**Found, and handed on: note lengths are not on the tick grid.** Reviewing the
"due on this tick" rule above, Haiku showed it keeps a wrong gate when the
tempo changes under a note. The cause is older than the rule: a timed note's
gate is fixed at note-on as `len × samplesPerTick` at the tempo of that moment,
where the engine counts the length down in ticks (`UpdateChannelLength`), so
the note ends on the tick grid whatever the tempo does. A trial build that
trusted the tick grid at `Fin` shortened 32 notes in 28 Kirby sounds, each a
note started at tick 0 before the sound sets its tempo (`SE_Zako_MetalJimen`:
0.798 s written, 0.562 s on the grid). The fix is to stamp every note-off on
the tick grid, which also replaces the damper look-ahead and the rule itself.
It moves every golden by up to a frame, so it is its own change; the brief went
to the first implementation tier at the end of this pass.

**Left open, on purpose.**
- The envelope's starting level: the engine starts an attack at −90.4 dB
  (Session 8 Q8), the player at −200. Raised by the Qwen reviewer. It moves
  every golden with a slow attack, so it wants a capture beside it (noted on
  #28 as a battery probe).
- The converter half of #39, what the converter should write for a length-0
  note (today a zero-length MIDI note), and the converter's version of "a note
  still sounding at `Fin` is released there" (noted on #3).
- A released tail keeps following its track's volume and pan; the engine
  detaches it. Mono notes are never pruned from a track's channel list (CPU
  only, on a parked mono track).
- The A/B harness (`tools/ab-verify`) is ignored by git, so the tracked gate
  has a fifth net a fresh clone does not have, and that harness lists only
  `*.bcsar`, which leaves Kid Icarus's 521 `.snd` archives outside the A/B.

**Gates.** Combined tree before the review fixes: full pass, converter output
byte-identical over 274,598 files. After the release change (report
`20261126-161101`): full pass, the eight goldens byte-identical, with
`caesar.exe` and `caesar-roundtrip.exe` not rebuilt and no override passed.
The three later commits are player-only; each was checked against the eight
goldens (byte-identical), and the converter binary has not changed since that
gate.

### Note lengths on the tick grid, and the tool that measured it

The item "found, and handed on" above, done the same evening (`deb5011`).

The player fixed a timed note's gate at note-on, as its length times the
samples per tick at the tempo of that moment. The engine keeps the length in
ticks on the channel; `UpdateChannelLength` (`0x191B54`) counts it down once
per sequencer tick, before that tick's commands are parsed, and while the
damper is down a spent counter stays at 0 until a tick finds the pedal up. The
brief went to the first implementation tier (GLM-5.3 in the container), which
returned a one-file patch in 32 minutes: every track gets the length update on
every tick, a timed note is open until the grid stamps its gate, a track's own
releases stamp whatever is still open, and the player's own stops and the end
of the sequencer phase finish an open note from the ticks it has left. The
damper look-ahead, the forced-release flag and the "due on this tick" rule all
went. The orchestrator added one thing, a per-track list of the notes still
counting, because the patch walked a track's whole channel history every tick
(a long render was 40% slower; with the list it is not, and the output is
byte-for-byte the same).

**What it changes, measured.** `--trace` with the build before and after, four
archives, 276,370 notes:

| archive | notes | every other column | gate equal | within a frame | beyond a frame |
|---|---|---|---|---|---|
| Mii Plaza `MeetSound` | 90,233 | identical | 864 | 89,276 | 93 (6 sounds) |
| Kirby: Planet Robobot `Torte` | 15,553 | identical | 2,828 | 12,566 | 159 (112 sounds) |
| WarioWare Gold `SoundData1` | 170,133 | identical | 3,818 | 166,279 | 36 (7 sounds) |
| Kid Icarus: Uprising `us/02.snd` | 451 | identical | 318 | 120 | 13 (3 sounds) |

No note-on moved. A frame is 160 samples, 4.889 ms; a note end inside it is the
tick grid's own quantisation. The 301 beyond it are what the change is for:

- **Tempo under a held note.** `BGM_DEN_EMPTY_LANDSCAPE` track 3 holds long
  notes across its tempo changes: one written at 7.81 s lasts 4.73 s, others
  written at 5.52 s and 4.75 s last 7.35 s and 5.53 s. `SEQ_M_MINI_PYORO_GAMEOVER1`
  slows down and its notes grow by up to 0.31 s. Dozens of Kirby sounds start a
  note at tick 0 and set their tempo after it: `SE_Zako_MetalJimen` 0.798 s
  written, 0.240 s on the grid.
- **The damper, read on ticks.** `SE_MBoss_GlrTornade` presses the damper at
  tick 0, plays a one-tick note and lifts the damper 600 ticks later. The
  look-ahead had released the note after its one tick (10 ms); the engine's
  update finds the pedal down at every tick until the lift, and the note now
  lasts 6.26 s. The converted `.mid` shows the same CC64 pair around it.
- **The first tick.** The Kid Icarus rows are all notes at tick 0 that end 5
  to 7 ms early: the tick clock banks a fraction of a tick at the default
  tempo before the sequence sets its own, so the first tick is short.

Eighteen one-tick notes, in `BGM_DEN_Battle_01`, `JINGLE_DEN2_SARAWARERU` and
`SEQ_S_REVERSE_FAILED1`, now start and end inside one audio frame (their tick
is 4.0 ms, shorter than a frame) and render silent. That is the engine's
behaviour as read: the release is set before the channel's first envelope
update, and a channel in release at the floor is stopped. It rests on the
player's tick clock having the console's phase, which no capture has checked
at that resolution.

**Against the console.** The console-tolerance net passes on both captures and
fits more closely than before: envelope residual 2.15 → 1.69 dB on
`BGM_MAIN_Mii_Only_One`, 1.90 → 1.85 dB on `EMPTY_LANDSCAPE` (the piece in the
first bullet). Six of the eight render goldens move and were re-pinned;
`tie-warpstar` and `note-caravel` do not.

**The tool.** The before/after comparisons of this pass were throwaway scripts
until here. They are now `tools/play-compare`: `trace_compare.py` (did notes
move, or only end elsewhere, and by how much) and `render_compare.py` (is the
audio identical, the same with more silence, the same with more tail, or
different). Its README says how to read each.

**Review of the four later commits** (`cbeef85`, `828bb46`, `1119c96`,
`deb5011`). Two of them were written by GLM, so the second opinions came from
other families. Haiku, on its third pass over this code: pass, with each of
the six areas it was pointed at traced. Qwen (shop26): approve. DeepSeek flash:
comments only. Both third-party reviewers built their own harnesses in the
container: DeepSeek ran 300 randomised cases of the one-shot walk against what
`renderVoice` writes (no disagreement), Qwen drove the sequencer end to end
over a hand-built command map and checked the tick rule, the damper read, the
releases and the mono re-trigger. They then found the same two things
independently, neither blocking, both fixed in the commit after: the damper
look-ahead in `finishOpenNote` could never find a lift (every damper segment
is written at or before the sample it was asked about), so a note left open at
one of the player's own stops with the pedal down rang to the render cap; and
the one-shot walk ran for every voice, bent or not. That commit changes no
output: all 276,370 trace rows and all 333 Kid Icarus renders are identical
before and after.

**Gate.** Full pass on `deb5011` (report `20261126-174830`), converter output
byte-identical against the last pushed commit over 274,598 files.

### #22: the plaza's announcement cards, cleared by looking

The cards the issue had been waiting for showed up on a fresh plaza launch
(one "new stock" card). Three frames were taken, and two small regions of the
top screen separate the three states:

| region `(x, y, w, h)` | title card | announcement card | walkable plaza |
|---|---|---|---|
| name label `(126, 221, 24, 14)` | (2, 46, 16) | (38, 81, 53) | (254, 255, 254) |
| card margin `(30, 40, 40, 150)` | (19, 45, 22) | (254, 254, 254) | (89, 185, 102) |

A navigation step can now be closed-loop (`NavStep.repeat_until_max`): it
checks the screen first and repeats its taps only until the expected screen is
there, so the card step presses A as many times as there are overlays and no
more. The brief carried the numbers, not the frames (which show a console's
screen and stay in the ignored `captures/` folder); GLM-5.3 wrote the change
and seven tests on synthetic frames, 59 of 59 pass on this machine, and the
predicate was then run on the three real frames: it accepts only the walkable
plaza (`870ac63`).

Two limits, both in the README. The loop has not met a real card boundary: the
cards were gone after the first visit. And a relaunch in the same session
opens straight into the quick plaza, which the predicate does not recognise,
so the step fails at its bound there instead of navigating blind.

### An off-boundary track-open offset skips one track, not the rest of the sequence (2026-11-26, #40)

`advanceToNextTrack` in the MIDI exporter moved to the next opened track by
looking its start offset up in the command map and handing the result to the
walk. A `0x88` OpenTrack whose target is not a command boundary (malformed input
only; no corpus archive has one) made that lookup miss, the walk's loop
condition ended it, and every later track was dropped with no notice. The
start-offset and jump-target fallbacks were already noticed; this path was not.

The lookup now happens before any per-track state is reset. A miss raises the
notice "OpenTrack target is not a command boundary; track skipped" (summary
category "OpenTrack targets off a command boundary (track skipped)") and the
scan carries on to the next opened track.

Check (one-off, not a kept test: it protects a malformed-input path nothing in
the corpus reaches): a copy of the battery-v3 cartridge archive with one
executed OpenTrack target moved by one byte (file offset 0x1664D, track 1,
0x329 to 0x32A), converted by the build before and after.

| | notice | `BGM_PEACE_PREVIEW.mid` |
|---|---|---|
| undamaged archive | none | 31,649 bytes, 16 track chunks |
| damaged, before | none | 1,181 bytes, 1 track chunk |
| damaged, after | 1 | 31,151 bytes, 16 track chunks |

The other 415 MIDIs of the archive are identical before and after. Gate: full
pass, converter output byte-identical over the corpus.

The wave-archive leak (#46) was tried in the same sitting and backed out: the
displaced object's destructor pops the top of the parser's shared file stack,
which belongs to someone else at that moment. That stack popping by position is
the common cause of #41, #45 and #46; filed as #49.

### The DSP tap answers the loader when the title exits (2026-11-26, #48)

Rebooting the console from the Luma overlay with Mii Plaza open and the tap
loaded ended in an exception screen twice (process MEET, prefetch abort at
`0x07001E30` and `0x07001F38`, both the instruction after a sleep call in the
plugin). Getting from there to a plugin that leaves cleanly took four builds and
one freeze, and the cause was in a different place each time.

**1. The plugin was never told.** `dsp-tap.plgInfo` had
`EventsSelfManaged: true`. With that flag the loader posts no event and waits
for no reply (`PLG__NotifyEvent` and `PLG__WaitForReply` both return at once),
but its unload task still unmaps the plugin up to 2.5 s after the title starts
to exit. A plugin thread that was asleep wakes into unmapped code. The first two
fix builds polled for an event that could never arrive. With the flag false and
every loop treating `PLG_ABOUT_TO_EXIT` as a stop condition, a normal close from
HOME logged `exit reason=title` for the first time.

**2. Not answering froze the console.** The third test (reboot, title open)
did not crash: the log ends with `exit reason=title`, no dump was written, and
the console sat on a frozen plaza frame until it was powered off. The source of
the Luma3DS fork the console runs (commit 35e5371; it differs from upstream,
which has a terminate hook this fork lacks) gives the sequence:

- the game's own `svcExitProcess` is hooked (`k11_extension/source/svc/ExitProcess.c`);
  the calling thread publishes notification 0x1001 and waits, with no timeout,
  for Rosalina to publish 0x1002 (`globals.c`, `PLG_SignalEvent`);
- Rosalina's handler (`plgloader.c`, `PluginLoader__HandleKernelEvent`) stores
  the event, then waits on its address arbiter for the plugin's reply for
  `waitForReplyTimeout`, read from the plugin's mapped header (10 s by default;
  the plugin had shortened it to 2 s), starts the unload task, and only then
  publishes 0x1002;
- on a reboot the process manager (`sysmodules/pm/source/termination.c`) gives
  every process its timeout ("3s, what NS is using"), force-terminates what is
  left, and then waits for those with no timeout. The same file carries a
  comment about a kernel deadlock between `svcExitProcess` and
  `svcTerminateProcess`.

A plugin that does not answer keeps the game inside its exit call for the whole
reply timeout, which on a reboot is most of the process manager's 3 s. This
reading matches the log, the missing dump and the frozen frame; it is not
confirmed by a run.

**3. Asking for the arbiter the wrong way hung the plugin at start.** The very
first fix build requested `plg:ldr` from the service manager. In this fork
`plg:ldr` is a kernel named port (`svcCreatePort`, one session), so the service
manager never learns the name and the request waited forever.

**What shipped.** At start the plugin connects to the named port, asks for the
loader's arbiter (command 9) and closes the port again (`loader connect`, then
`loader arbiter=1` or `loader arbiter=0 rc=…` in the log). On a title exit it
writes its log line, writes `PLG_OK` to the reply word, signals the arbiter and
exits its thread, with no other service call on that path. A capture in
progress is abandoned rather than drained: the writer drops what is queued,
counts it in `drop_bytes`, and the file is neither flushed nor closed
(`capture stop reason=title`). A capture that had already been stopped and was
still writing out is abandoned the same way. The reply timeout is 500 ms and is
only the fallback for a plugin that could not get the arbiter.

The first-tier implementer (GLM-5.3, no build in its container) wrote the reply
and the abandon from a brief; one line was wrong (it tested a join with
`R_SUCCEEDED`, which is true for the kernel's timeout result). Three review
rounds followed, and their findings are in the code: an ordinary stop that is
already draining did not notice a title exit (the close now joins in 25 ms
slices, asks again before its final flush, and gives up); `records` on an
abandoned capture counted what was queued, not what reached the file; a stop
that arrives during a write no longer runs a flush and an arm-file poll first;
a wait on the writer that fails outright is never reported as a join. One risk
is real and stays, and is now written down in `ring.h`: a writer stuck inside
one file-system call for longer than the 300 ms the abandon waits is left
behind, the loader is answered anyway, and if the unmap comes before that call
returns the writer faults.

**Console results** (New 3DS, final build b6006297, all without rebooting):

| test | log |
|---|---|
| start | `loader connect`, `loader arbiter=1` 11 ms later |
| stop by disarm | `capture stop reason=disarm records=1283 ... drop_bytes=0` |
| close during a capture | `capture stop reason=title records=5219 ... drop_bytes=40864`, `exit reason=title` 17 ms later |
| normal close, idle (first answering build) | `exit reason=title`; HOME back within 2.5 s of the confirm |

After the close during a capture the dump on the card was 26,658,780 bytes,
exactly the header plus 5,219 records: the kernel's close of the dying
process's handle committed everything that had been handed to the file. The
same held on the two earlier builds (7,975 and 22,160 records).

**The reboot itself still hangs, and it is not the plugin.** Two more runs,
with the console's owner present to power-cycle:

| plugin loader | title open | result |
|---|---|---|
| on, final build | Mii Plaza, music player | log ends `exit reason=title`; no crash dump; console frozen, never rebooted |
| off | Mii Plaza, music player | file service down after 1.5 s, back after 16.2 s: a clean reboot |

So with the plugin answering the loader within tens of milliseconds the reboot
still does not complete, and without a plugin it does. The 2 s stall of the
earlier build was not the cause, or not the only one. What is left is the
loader's own unload step, which runs only when a plugin was loaded.

The rule for this console and this Luma build: **close the title before
rebooting or powering off from the Luma overlay while the plugin loader is
on.** `tools/dsp-tap/README.md` says so.

The suspect, in the fork's Rosalina and not in this repo: `TaskRunner_Terminate`
sets its terminate flag and then queues a no-op, which first waits for the
runner to report ready. A runner that is mid-task when the flag is set leaves
its loop without reporting ready, so the caller waits forever. The
plugin-unload task polls the game process every 50 ms, and on a reboot the
process manager tells Rosalina to terminate the moment the game is gone, so
Rosalina's main thread arrives while that task is still inside its last poll.
Rosalina then never exits, and the process manager waits for it without a
timeout once its forced terminate has not taken. That fits all three outcomes
(a plugin that never left crashed at the unmap first; one that leaves hangs;
no plugin reboots), but no run has isolated it.

### Battery v3 through the DSP tap, and the envelope put on the console's clock (2026-11-26, #28)

Both battery-v3 tracks were played in the plaza's music player with the tap
armed and read against `caesar-play --trace` of the same cartridge with a new
tool, `tools/play-compare/tap_compare.py`. It pairs every predicted note with
the captured voice start nearest its time and reports onset, time at full
level, what followed (a release tail and its slope, or a cut), the DSP rate and
the two lane gains.

| | frames | lost | predicted notes found | worst onset | pitch at start | lane gains |
|---|---|---|---|---|---|---|
| track A | 14,010 | 0 | 48 of 48 | −5.6 ms | exact | within 0.00001 |
| track B | 12,215 | 2 | 17 of 17 | +24.9 ms (after two note-wait parks) | exact | within 0.00001 |

**What each probe said**

| probe | console | player before this |
|---|---|---|
| A1 pan sweep, 17 bytes | both lanes on the table law at every byte | same |
| A2 tempo doubled under a 192-tick note | ended after 997 ms | same (tick-grid lengths, `deb5011`) |
| A3 24 one-tick notes at 240 ticks/s | 4 started with every gain at zero (the 6th, 7th, 17th, 18th) | 2 silent (the 10th, 21st) |
| A4 one-tick note, damper down | held 2,024 ms, to the pedal lift | same |
| A5 length-0 note, then `0xC8` | released (884 ms tail) | same |
| A6 `0xDD` 2, then `0xDD` 3 | 2 releases (884 ms tail), 3 cuts | same |
| A7 second track reaches Fin, note sounding | released at Fin (885 ms tail) | same |
| B1 attack bytes 100, 110, 118, 124 | first level `10^(−904·m⁵/200)`, then `m⁵` per frame, on a 0.1 dB grid | started at −2000, `m^4.889` per frame, no grid |
| B2 one-shot wave, unbent / −6 / +5.9 semitones | 983 / 1,384 / 699 ms: plays to its end at the bent pitch | same, one or two frames shorter |
| B3 length-0 one-shot under note-wait | the next note starts when the wave ends | same, 8 to 15 ms earlier per park |
| B4 3-semitone glide at 120 and 240 bpm | 1,056.0 ms both times, linear in semitones | same |
| B5 vibrato depth 127, range 2 | ±1.984 semitones at 19.18 Hz | same |

Loop lengths: track A 38.058 s on the console, 38.070 s modelled; track B
34.778 s against 34.771 s.

**The envelope clock.** The release tails are per-frame gain writes, so they
give the release law directly. Bytes 60, 100, 114 and 124 fall 0.0909, 0.2308,
0.5000 and 3.0 dB per audio frame (v2 track B and v3 track A), and decay byte
122 falls exactly 1.5 on its way to a sustain level of −20.1 dB. Every one is
`calcRelease × 5`: the engine's `Channel::Update` calls
`EnvGenerator::Update(env, 5)` (`0x14A030`, handoff Q8) and, as the capture now
shows, does so once per audio frame. The envelope therefore advances 5 nominal
milliseconds every 4.889 ms and runs 2.27% fast against the clock. The player
advanced it by 4.889.

**The attack.** For byte 100 the console wrote, as tenths of a dB below the
final level: −547, −331, −200, −121, −73, −44, −26, −16, −9, −5, −3, −2. That
is −904 multiplied by `attackTable[100]⁵` once per frame, truncated toward zero
to a whole tenth of a dB (the engine's dB-to-amplitude table is indexed by
`(int)value + 904`). The first level written is already one update in; a start
at −2000 would have written silence there. A releasing voice is switched off
on the frame its value passes below −904: 180 falling frames at 0.5 dB, zero on
the 181st.

`src/play/Dsp.cpp` now has the three constants the binary has: the envelope
step is 5 per frame (five 1 ms multiplies for the attack, tested after each, as
the loop at `0x14B088` does), the start and floor are −904, a release ends when
the value passes below the floor, and the gain is taken from the truncated
value. `tap_compare.py` reads those constants and the attack table out of
`Dsp.cpp` and compares: all four attack curves equal the console's to 0.00001
frame by frame, and the release slopes are 0.0909, 0.2308, 0.5000 and 3.0000.

Effect on renders: seven of the eight pinned renders moved and were re-pinned
(`se-square`, an instant envelope throughout, did not). Against the two console
recordings the envelope-fit residuals are 1.68 dB and 1.85 dB (1.69 and 1.85
before): the change is too small for the analog comparison to see, which is why
it took the tap to find. Gate: full pass.

**The tick clock (measured, not yet in the player).** A clock that carries the
time to the next tick and re-reads the tempo after every tick, so that a tempo
change takes effect inside the frame it lands in, reproduces all 48 note-start
frames of track A and exactly its four silent one-tick notes. The player's
clock (accumulate at the frame's tempo, apply a change from the next frame)
gets 40 of the 48 and the wrong silent notes; no variant that defers the tempo
change does better than 42. The sub-tick phase at the start is not a constant:
track A fits 0.03 of a tick, v2 track B fits 0.08 to 0.11. Which one-tick notes
go silent therefore differs between plays; the rule and the rate (four of 24
here, 3.5 expected) are what can be modelled.

**Smaller things the captures show.** The console disables a one-shot voice one
or two frames after its last sample, and a track parked by note-wait resumes
then, not at the sample's end. A capture of the wrong track was made by
counting presses instead of reading the title (battery B is the row titled
"Find Mii / Dark Room"; the count was 22 in July and 23 now). It is kept:
2,511 voice starts of real plaza music.

### The player's tick clock follows the console's rule (2026-11-26, #28)

The section above measured the console's tick clock and left the player's
alone. This puts the rule in: the tick loop of `renderSequence` in
`src/play/SeqRuntime.cpp` now
carries the time left until the next tick, runs every tick that falls inside
the audio frame, and re-reads the tempo after each one, so a tempo command
takes effect inside the frame it lands in. The first tick runs in the first
frame. Before, the player added the frame's worth of ticks at the frame's
tempo, took the whole part, and applied a tempo change from the next frame; its
first tick ran in the third frame at 120 bpm.

Against the battery-v3 captures:

| | old clock | new clock | console |
|---|---|---|---|
| track A one-tick notes started silent (of 24) | the 10th and 21st | the 5th, 6th, 16th, 17th | the 6th, 7th, 17th, 18th |
| track A onset error, mean / worst | −0.82 / −5.60 ms | +0.27 / +5.60 ms | |
| track A gates within one frame | 42 of 44 | 43 of 44 | |
| track A note starts on the console's frame | 40 of 48 | 45 of 48 | |

The pairs of silent notes now come in the console's pattern, one note early.
That last note is the sub-tick phase at the start of a play, which the console
does not hold constant (0.03 of a tick on this capture, about 0.1 on the v2
track B capture); the player uses zero.

Against the analog recordings of real music the change is visible: the main
theme's envelope-fit residual goes from 1.68 dB to 1.15 dB (cross-correlation
0.279 to 0.307), and Empty Landscape's from 1.85 dB to 1.93 dB. Both pass.

Every render starts 9.8 ms earlier at 120 bpm (the first tick no longer waits
two frames), so seven of the eight pinned renders moved and are re-pinned; the
eighth is a single-note render with no clock in it. Gate: full pass.

### #39, converter half: the MIDI exporter honours the track allocation mask (2026-11-27)

The player has ignored a `0x88` aimed at a track the sound does not allocate
since `3eded5a`. The converter still converted every opened track, so some
`.mid` files held notes the console never plays. The earlier write-up left that
as a decision for the owner. It was explained to them with the numbers below;
this is the change, with a notice.

**The change.** `Cseq::Export` takes the sound's mask (`CsarCseq::AllocateTrackFlags`
with track 0's bit forced on, as in the player; the default is all sixteen, for
a group-resident sequence that has no INFO record at hand). A `0x88` to a track
outside the mask raises "OpenTrack to a track the sound does not allocate; track
not converted (the console does not play it)" and is not registered.
`collectEntryTracks`, which decides which track indices a sound uses for MIDI
channel assignment, neither marks nor follows such a target, so it and the
exporter still agree on which tracks exist.

**Corpus effect** (93 archives, 274,598 output files): 92 `.mid` files change, in
18 archives, and nothing else; the same 18 archives gain the notice line,
which counts 170 track-open commands between them.

| archive | changed `.mid` |
|---|---|
| Luigi's Mansion (`GreenCube`) | 37 |
| Majora's Mask 3D (`JokerSound`) | 30 |
| Tri Force Heroes (`Alice`) | 4 |
| Mii Plaza games (`MEET4_FSH`, `MEET5_NJA`, `mgSht`, `mgTrd`) | 3, 1, 1, 1 |
| Pokémon Sun, Ultra Sun (three dumps of `niji_sound`) | 2 each |
| Pokémon Omega Ruby (`sango_sound`) | 2 |
| A Link Between Worlds, Kirby Triple Deluxe, Team Kirby Clash, Mario Kart 7, Ocarina of Time 3D, `cplay` (two dumps) | 1 each |

Every one of the 92 was converted with both builds and compared chunk by chunk
(`MTrk` by `MTrk`): each changed chunk either lost all its notes or is no longer
written, and every other chunk is byte-identical. 144 tracks and 468 notes are
gone in total. No surviving track changed channel, which the relocation of
track 9 could in principle have caused. Koume's flying sound in Majora's Mask,
for one, went from four tracks to one.

**Repeated entries.** The exporter's path rule treats a second INFO entry with
the same name, file and start offset as an exact duplicate and lets it rewrite
the same `.mid`. With the mask now part of what a `.mid` is made from, two such
entries with different masks would have written different files to one path.
The first entry's mask is kept, so the rewrite stays identical, and the
difference raises its own notice.

**Gate.** The diagnostics, render, console-tolerance and round-trip nets pass.
The corpus A/B net reports the 92 files and 18 notice changes above, as it must
for a change that is meant to alter output; that report, with the chunk check,
is the evidence here rather than a pass.

**What it rests on.** The engine's OpenTrack arm (MiiPlaza `0x2E37E4`) finding no
track object for a clear bit, read in the binary and matched in two other
system titles. No console capture has yet shown a masked-off track staying
silent; that probe is listed on #28. Review also turned up that the exporter
has never honoured the tick or the track from which a `0x88` runs (#50).

### #50: the MIDI exporter opens tracks when and where the sequence does (2026-11-27)

Review of the track-mask change turned up that the exporter had never honoured
the tick at which a `0x88` (OpenTrack) runs, nor the track that runs it. Its
model was one target offset per track index: the last `0x88` to name an index
won, every opened track started at tick 0, and only indices above the current
one were ever walked.

**How wrong, measured first.** A temporary instrumented build, output
byte-identical, counted over the 93-archive corpus:

| what the `0x88` does | commands | archives |
|---|---|---|
| runs after tick 0: the opened track was converted from tick 0 anyway | 1,357 | 40 |
| targets an index opened earlier: only the last target was converted | 389 | 20 |
| is issued by a track other than track 0 | 102 | 14 |
| targets a lower index than the track issuing it: never converted | 50 | 9 |
| targets the track running it: ignored, correctly | 1,334 | 11 |

**A checker before a fix.** `tools/play-compare/mid_trace_compare.py` compares
each converted `.mid` with what the player's sequence VM schedules, per
sequence and per track, as multisets of (track, tick, key). The player is the
reference: its OpenTrack arm is the disassembled one. The tool pairs a
sequence with its file through name, start offset and bank folder, which
`caesar-play --trace` now prints in its `# seq` summary lines; an earlier
version paired by name alone and could not place 726 sequences whose names
repeat across banks, nor see a sequence that schedules no note. Verdicts per
track: `same`, `missing`, `extra`, `shifted` (same notes, same spacing,
another start tick), `fewer`, `more`, `differs`.

**The engine's rule** (the player's `openTrack`, the `0x88` arm of
`processTrack`, and `stepOneTick`): tracks run concurrently and are visited in
index order within a tick. A `0x88` closes its target if it is running, which
releases the notes it is sounding, and starts it at the new offset with fresh
parameters. So the target runs its first command in the same tick when its
index is higher than the opener's, and in the next tick when it is lower.

**The change.** The exporter still walks one track at a time, but over a list
of *runs*: every `0x88` records one (index, offset, start tick, and the tick of
the command itself). The next run walked is the pending one with the lowest
(index, start tick, discovery order); index first, because player and global
variables persist across the walk and that order is the old one for every
sequence the old model converted correctly. A run stops executing at the start
tick of the next run of its index, and a note or held tie it is still sounding
is shortened to the tick of that `0x88`, never to nothing: libsmfc sorts a
note-off ahead of a note-on at the same tick. A run of an index whose start
tick another run of the same index shares converts nothing, which is the old
"last target wins" for opens issued in one tick. The execution budget is
counted per index across its runs, so a re-opened runaway track gets no fresh
budget and the walk's worst case is unchanged; a sequence records at most 256
opens.

**Corpus effect.** 390 `.mid` files change, in 40 archives, and no other file
of 274,598 does:

| archive | changed `.mid` |
|---|---|
| Mii Plaza fishing game (`MEET4_FSH`) | 52 |
| Kirby: Planet Robobot (`Torte`) | 41 |
| Majora's Mask 3D (`JokerSound`) | 40 |
| Kirby: Triple Deluxe (`Parufe`) | 24 |
| Mii Plaza (`MeetSound`, four dumps) | 23, 23, 16, 16 |
| Mario Kart 7 (`ctr_dash`) | 23 |
| `mars_sound_data` | 18 |
| Luigi's Mansion (`GreenCube`) | 11 |
| Tri Force Heroes (`Alice`) | 10 |
| Ocarina of Time 3D (`QueenSound`) | 8 |
| 27 more archives | 1 to 7 each |

Against the player's schedule, over the 34,661 sequences the player can
trace (another 10,489 bind to banks that are not in the archive, the external
group files of #7, and are reported as `untraced`):

| verdict | before | after |
|---|---|---|
| match | 30,410 | 30,625 |
| a track shifted | 233 | 2 |
| a track missing | 21 | 13 |
| differs | 454 | 406 |
| fewer | 8 | 1 |
| more | 3,343 | 3,422 |
| extra | 192 | 192 |

No sequence left `match`. 195 went from `shifted` to `match`, 12 from
`differs`, 6 from `missing`, 2 from `fewer`; the rest of the movement is
sequences whose shifted track is now right while another track still disagrees
for its own reason.

**New notices.** "tracks opened more than once (the parts share one MIDI
channel; the console resets its state at each open)": 345 across 15 archives.
The console initialises a track's parameters at every open; the parts of a
re-opened track share one SMF track and channel, so volume, pan, program and
bend carry over from one part to the next in the `.mid`. "OpenTrack restarts
that overlap an earlier part of the same track": 61 across 12 archives. A
higher-indexed track re-opens a lower one, and the walk meets that `0x88` only
after it has converted the lower track past that tick, so it can no longer cut
it there. Neither limit can be lifted inside a one-track-at-a-time walk; the
exact answer is to export from the player's schedule (see #51). The open cap
fires nowhere.

"OpenTrack to unallocated tracks" rises from 152 to 162: tracks that were
never converted now run, and some of their opens are aimed outside the mask.

**What is left, and what the checker found besides.** The 2 `shifted` and 13
`missing` sequences that remain all contain a zero-length note, as do 98 of 99
`differs` sequences in a six-archive census. The console parks a track after a
zero-length note until the sound has finished; the exporter carries on at the
same tick, so everything after it is early, and a sound held indefinitely gets
no note at all. Filed as #51. `more` is almost always a tie: the player
schedules one note and retunes it, where a `.mid` needs a note per pitch (307
of 369 in the same census). The 192 `extra` are all in the three dumps of
`niji_sound` (Pokémon Sun and Ultra Sun): the `.mid` has notes on tracks the
player schedules none for. Not looked into.

**Gate.** The diagnostics, render, console-tolerance and round-trip nets pass.
The corpus A/B reports the 390 files and 15 archives of notice changes above.

**Review.** Two rounds on the exporter change and two on the checker, by
outside reviewers that each built a harness from the real sources; the
in-house reviewer was over its weekly quota for the second half. Round one on
the exporter (approve, and comment-only) produced: the note clamp cast an
unsigned difference to a signed length; a note cut by a lower-indexed re-open
ran one tick long; a sequence-wide budget let a re-opened runaway track burn a
budget per run; the cap accepted 255 opens under a message that said 256; the
channel notice's wording assumed walk order is time order. All fixed, and
round two (two approvals) confirmed each by harness. Round one on the checker
found the pairing gaps above. One known cost remains:
libsmfc inserts an event by scanning back from the end of its track, so a
part converted behind events already written (the 61 overlap cases) costs time
in proportion to those events. Real data is far too small for it to show.

### #49, first step: parse frames with identity (2026-11-27)

`ParseContext` kept three parallel containers, a stack of file names, a stack
of buffer bases and a vector of buffer ranges, that every model object pushed
in its constructor and popped in its destructor. `Pop()` removed whatever was
on top. That is only right when objects die in the reverse of the order they
were built, and they do not: a `Csar` keeps its wave archives alive in a map
while it goes on parsing, so their frames sit above its own; a stack-local
`Cgrp`'s wave archives are stored in the `Csar` and outlive it, so the dying
group popped one of theirs and left its own behind. Three open bugs are that
one defect seen from three sides (#41, #45, #46).

**The change.** One list of frames, each with an id that is never reused.
`Push` returns the id (and still echoes the file name to stdout); `Pop(id)`
retires that frame wherever it is and ignores an id it does not know; `Csar`,
`Cgrp`, `Cwar`, `Cwav`, `Cbnk` and `Cseq` each keep the id of the frame they
pushed. The pointer forms of `Warning`, `Assert` and `Error` resolve their
frame from the pointer: the newest frame whose buffer contains it, and only
failing that the newest frame. `CheckBounds` keeps its rule over the new list.

A retired frame is not erased. An archive destroys its children oldest first,
tens of thousands of wave frames at a time, and erasing from the front of a
vector would have made that quadratic (an outside reviewer measured 2.7 s for
40,000 frames on the first version). The frame is found by binary search on
its id, marked dead and stripped of its buffer so it contains no pointer;
dead frames are dropped from the end at once and squeezed out of the middle
when they outnumber the live ones.

**Evidence.** Corpus A/B without `-w`: all 274,598 output files and both
console streams of the 93 archives identical. With `-w`: output files
identical, stdout identical, stderr different in 80 archives, and a
line-by-line comparison of those 80 found 50,415 warning blocks changed on
their `WARNING IN` and `AT POSITION` lines and on nothing else. The old
position was a negative pointer difference printed as hex (`0xFFFFFFFFFFFF…`)
in 50,321 of them and a plausible but wrong number in 94; all 50,415 new
positions are small offsets, under an archive name (44,637), a bank (5,462)
or a group (316). Run to run: the old build, run twice over the corpus with `-w`, disagreed
with itself in 10 of the 93 archives; the new build, run twice, is identical
in all 93.

The diagnostics goldens' one changed surface was `w-dlplay`, which had pinned
four of those wrong lines ("`WARNING IN 9.bcwav`, `AT POSITION
0xFFFFFFFFFFFF4A48`" for a warning the archive raises about its own bytes at
`0xA28`); re-captured. The render, console-tolerance and round-trip nets pass.

**What this unblocks.** #46 (deleting a displaced wave archive no longer
removes somebody else's frame), the rest of #45 (pointer-form positions no
longer depend on what was opened last), and #41 once reads are checked
against the reader's own frame rather than the newest containing one. Each
stays open with its own synthetic input still to write.

**Review.** Round one: deepseek-flash built both versions, ran the smoke
fixtures under a sanitizer and found no regression, with three observations
(the quadratic teardown, an unguarded null base in an unreachable diagnostic
path, the harness README describing the old stacks), all acted on; shop26 ran
out of time building a synthetic group archive and filed nothing. Round
two (deepseek-flash; shop26 had no free slot) ran 800,000 randomized
push, pop, read and diagnostic operations against an erase-based model with
no difference, and timed the teardown of 200,000 frames at 9.5 ms. Its one
finding, a bounds test that compared a pointer with a dead frame's null
bounds, is fixed.

### #46: a displaced wave archive is freed, and the smoke check gets a group (2026-11-27)

A `Csar` keeps every wave archive, its own and those a group builds, in one
map keyed by file id. A store into an occupied slot overwrote the pointer
without freeing the object behind it, decoded PCM and all. No archive in the
corpus has such a collision. Freeing the displaced object was tried on
2026-11-26 and backed out, because its destructor then popped whatever parse
frame was newest and the group lost its bounds range; frames with identity
(#49) removed that obstacle.

**A fixture first.** `tools/diag-smoke`, the corpus-free check that runs in
the public CI, could not reach a group at all. It now builds one from
scratch: a `.bcgrp` embedded as the archive's one internal file, holding wave
archives of one four-sample PCM8 wave each. Three fixtures use it:
`group-control` (two wave archives, different ids, exit 0),
`group-warc-id-collision` (two share an id and a third follows, exit 0) and
`group-file-overrun` (after the collision the last one's length runs past the
group, exit 1, `archive damaged`). The collision fixture measures the fix:
built against a converter whose `Cwar` destructor retires the newest frame,
the old behaviour, it fails with "a file offset points outside the loaded
data" while the control still passes.

**The fix.** At each store that can displace an object the old pointer is
held, the replacement stored, and the old object deleted: the group's store in
`Cgrp::Export`, the archive's own in `Csar::Export` (two records naming one
file id), and the same loop in the player's loader. The order matters. Freed
before the replacement is constructed, an in-group collision would have
retired the right frames by coincidence even under the old pop rule, and the
fixture would have measured nothing. Nothing keeps a pointer into the map
past the statement that looks it up; a bank resolves each sample afresh when
it emits. The archive's branch for a record whose file is not internal stores
a null and frees nothing: whether a file is internal depends on the id alone,
so that slot never held an object.

**Evidence.** Under AddressSanitizer and LeakSanitizer, by the implementer and
by both outside reviewers independently: the unfixed converter leaks on the
collision fixture at `Cgrp::Export`, and on scratch archives at
`Csar::Export` and in the player's loader; the fixed builds run clean, with
the same exit codes and output. Corpus A/B: all 274,598 output files and both
console streams identical, with and without `-w`. The four other regression
nets pass. Smoke check: 18 of 18 on MSVC and on GCC.

**Review.** Two outside reviewers, both approve. One found the synthetic
wave-archive builder declared its INFO chunk four bytes short per wave
(hidden by padding for one wave, corrupt for two); both noticed that a
delete in the archive's not-internal branch could never free anything. The
builder is fixed and that delete removed.

**Still open on the same fixture.** #41 (a child's read that starts past its
own end is still judged against its parent) and #52 (an offset-form warning
from a group-resident sequence names the newest frame) both need a group with
a bank or a sequence in it, which this builder does not make yet.

### #41: a read is checked against the buffer of the object doing the reading (2026-11-27)

`CheckBounds` let the newest frame that contained a pointer decide whether a
read fit. Children borrow a span of their parent's buffer, so a child's frame
lies inside its parent's, and the parent's is still registered. A malformed
child whose read *starts* past its own end but inside the parent's buffer
found no child frame, found the parent's, and was accepted: it read a
sibling's bytes.

**A fixture that failed first.** `tools/diag-smoke` gained a wave archive
owned directly by the archive, followed by a second, complete wave file.
`direct-war-wave-past-end` re-points the wave archive's one wave record at
that neighbour. On the unfixed converter it exited 0 and wrote a `.wav` made
of the neighbour's samples (4352, 21760, -26368, -8960 where the wave's own
are 8192, 24576, -24576, -8192). `direct-war-control` is the same archive
unmutated.

**The change.** The context knows who is reading. `ParseContext` carries the
frame id of the reading object and a scope guard that sets it for the length
of a method and restores the previous one on the way out, exceptions
included. `Parse` and `Export` of the six model classes, `Cwav::ExportWav`,
and the two places where the player's loader checks a span on an object's
behalf open one. With a reader set, a read must lie in the reader's frame: a
position outside it is "a file offset points outside the loaded data", a read
that runs past its end is the existing overrun error. With no reader the old
rule applies. The reader's frame is found through a remembered index checked
against the id, with a binary search on a miss, so a read costs no more than
before; for a parent with thousands of live children it costs less, since the
old rule walked their frames to reach its own.

**One deliberate loosening.** A parent's read that starts inside an older
child's span and runs past that child's end used to be rejected, because the
child's frame was the newest one containing the pointer. It is now accepted
when it stays inside the parent. That rejection was an accident of the old
rule, not a check anybody wrote: the parent is reading its own buffer, and two
embedded files that overlap are not thereby unsafe to read.

**Evidence.** Corpus A/B with and without `-w`: all 274,598 output files and
both console streams of the 93 archives identical, so no well-formed archive
makes a read outside its reader's buffer. The four other regression nets
pass. Smoke check: 20 of 20. The implementer also built throwaway mutants for
the other scopes and compared old against new: a wave whose sample count runs
past its end (accepted before, `archive damaged` now), and wave-archive,
group, sequence and bank offsets past their own ends (a later, unrelated
error before; `archive damaged` now).

**Found on the way.** The DSP-ADPCM decoder reads the high nibble of every
other sample straight from the pointer, with no check; on a wave truncated at
that byte it reads one past the buffer. The reader rule cannot see a raw
dereference. Filed as #53.

**Review.** One outside reviewer (glm-flash; shop26 had no free slot): approve.
It built the parent and this commit, compared them on the four well-formed
smoke archives and on a stress archive of its own (40 wave archives, 40 banks
and a sequence, enough to fire the dead-frame compaction) and found files,
both streams and exit codes identical, with the new fixture the one deliberate
difference; all 20 fixtures were clean under AddressSanitizer and UBSan. Its
three findings are all older than this change: the ADPCM dereference (#53),
`caesar-roundtrip --verify` copying a blob's self-declared length before any
check (#55), and libsmfc never freeing its track structures (#54).

### #53 and #55: two unchecked reads, and a crash check for all three programs (2026-11-27)

Both were found while #41 was being fixed and reviewed, and both are reads the
bounds rules could not see.

**#53, the DSP-ADPCM decoder.** `Cwav::Parse` decodes two samples to the byte.
The first of each pair read its byte straight through the pointer and only the
second went through `ReadFixLen`. With an odd number of samples left in the
last frame the final read was the unchecked one, so a wave one byte short was
decoded from the byte after its buffer: a neighbour's, or one past the
archive's allocation when the wave is last in the file. A `CheckBounds` now
precedes that read.

The fixture came first. `tools/diag-smoke` gained a DSP-ADPCM wave builder and
two fixtures on the direct wave archive base; they differ in one byte, the
sample count (16 and 17), and the wave ends on the file's last byte. On the
unfixed converter `direct-adpcm-odd-sample-past-end` exited 0 and wrote a
17-sample `.wav`. Under AddressSanitizer on Linux the same run reported a
one-byte heap read, zero bytes after the archive's allocation, in
`Cwav::Parse`; `caesar-play --list` hit the same read. 270 random well-formed
ADPCM waves, 141 of them with an odd last frame, decode identically before
and after.

**#55, the round-trip tool.** `verifyOne` copied a source span before
anything was parsed, with the length taken from the embedded file's own
header. On the smoke fixtures that declare far more bytes than the archive
holds, the copy ran off the buffer and `caesar-roundtrip --verify` died with
an access violation. A helper that compares the bytes remaining, never a
pointer past the end, now guards that copy and four more places found the
same way: the same copy in `--selftest`, a group built over its own
overrunning length in `--verify` and in `--scan-gaps`, and a sequence in
`--scan-varlen`. A damaged unit prints a `DAMAGED` line and counts as skipped.

**A crash check.** `diag_smoke.py` takes `--roundtrip` and `--play`. After its
normal run it feeds every fixture to `caesar-roundtrip --verify` and
`caesar-play --list` and fails any run that crashes or hangs; ordinary exit
codes are not judged. Against the unfixed programs three round-trip runs
failed (`embedded-file-overrun`, `group-file-overrun`, and a new
`group-length-past-end`), all with 0xC0000005. The CI smoke step passes the
two extra programs on all three platforms.

**Evidence.** Smoke check on MSVC: 23 of 23 fixtures and 44 of 44 tool runs.
On Linux with AddressSanitizer: the old sources fail exactly five runs (the
ADPCM fixture in the converter and in the player, and the three round-trip
ones), the new sources none. Corpus A/B with and
without `-w`: all 274,598 output files and both console streams identical.
The round-trip net still re-serialises 33,790 parts byte-identically, and the
other regression nets pass.

**Left open.** `Csar::Serialize` writes each string at a placement taken from
the file, with nothing tying it to the output buffer (#56). `direct-war-control`
does not round-trip, because the neighbouring wave file in it is named by no
record; the crash check does not judge exit codes, so this is noted, not
fixed.

**Review.** shop26: approve, no findings. It built the parent and this change
with and without AddressSanitizer and confirmed both crashes where claimed,
the silent exit 0 of the old converter on the ADPCM fixture, and identical
output on well-formed input. glm-flash stopped with a lane error ten minutes
in and filed nothing. What a Linux container cannot check, the crash
check's reading of Windows exit codes and the placement of the three
programs in a Visual Studio build, was run here on Windows.

### #56: three placements the parser kept without checking (2026-11-27)

`Serialize` rebuilds an archive positionally: each part is written back at the
placement the parser kept for it, into a buffer the size of the source. That
is only safe if every placement was read through at parse time, and three were
not.

| placement | why the parser never read through it | what `Serialize` writes there |
|---|---|---|
| the first STRG string | it is read from where the records end; only strings 2..n are read from their placement | the string |
| the FILE block (`Csar`) | embedded files are reached through it only when a record needs one | the block's 8-byte header |
| the INFO chunk (`Cbnk`) | the chunk is read at the fixed position after the header; the word is used only to reach the two tables | the chunk's 24-byte header |

With a wild value in any of them the converter accepted the archive and
`caesar-roundtrip --verify` wrote outside its output buffer. The first was
found by the implementer of #55; the other two by the outside reviewer of the
fix for the first, who confirmed both under AddressSanitizer.

**Fixtures first.** `strg-first-offset-outside`, `file-offset-outside` and
`bank-info-placement-past-end`, the last on a new `bank-control`: a whole bank
with no samples and no instruments in place of the 16-byte stub, which
parses, converts and re-serialises. Before the checks the converter exited 0
on all three, and the round-trip tool crashed with 0xC0000005 on the first
two; the third overran by four bytes without crashing on Windows.

**The change.** A `CheckBounds` on each placement where it is read in
`Csar::Parse` and `Cbnk::Parse`. Nothing moves: every string is still read
from where it was read before.

**Evidence.** Smoke check: 27 of 27 fixtures, 52 of 52 tool runs ending on
their own. Corpus A/B with and without `-w`: all 274,598 output
files and both console streams identical, so no real archive or bank carries
a placement the checks reject. 33,790 parts still round-trip
byte-identically, and the other regression nets pass.

**Left alone.** `Cseq` never compares its DATA and LABL lengths with the
file; `Cseq::Serialize` grows a vector to them, so a wild length is a very
large allocation in the round-trip tool, not a write outside a buffer. And
`Csar::Serialize`'s copy-through helper is safe only because every caller
copies to the offset it reads from. Both are on #57.

**Review.** shop26, twice, both approve. The first round judged the string
check sufficient (the checked extent is exactly the extent written; a zero
length wraps and is rejected) and delivered the audit that found the other
two. The second, scoped to those, rebuilt parent and change under
AddressSanitizer, reproduced both writes on the parent, and found the checked
extents cover everything either `Serialize` writes at those placements.

### #58 and #28: what OpenTrack does on the console, and two rules both programs had wrong (2026-11-27)

Until today everything the player and the converter knew about `0x88`
(OpenTrack) came from reading the engine. Two capture batteries through the DSP
tap put it on the console, and two of the rules turned out to be wrong in both
programs.

**The batteries.** `tools/capture-cartridge/build_cartridge_v4.py` and
`build_cartridge_v5.py` patch probe sequences into two Mii Plaza music entries,
on a 50 ms tick so that one tick is ten audio frames. The opener plays a short
marker note in the tick of every `0x88`, on a key no routine uses, and every
routine note has its own key, so each captured voice pairs with one command.
`tools/play-compare/tap_compare.py` pairs the player's trace with the capture.
Battery v4 was built first and its capture exposed the first rule below, which
made four of its seven probes meaningless (they all re-opened a track that had
already ended); battery v5 asks those questions again, each on a track of its
own that is still running.

**What the console does.**

| question | answer | probe |
|---|---|---|
| an open after a wait | the track starts in the tick of the command | v4 A1 |
| an open to an index outside the sound's allocation mask | nothing plays | v4 A2 |
| two opens of one index in one tick | only the second routine plays | v4 A6 |
| an open to a track that has reached its Fin | **nothing, for the rest of the play**, the next loop pass included | v4 A3, A4, A5, A7; v5 A5 |
| an open in the very tick the target reaches its Fin | plays, in that tick, when the opener's index is lower; nothing when it is higher | v5 B1, B2 |
| a re-open of a running track | its sounding note is released at that tick, with its release tail | v5 A1, A2 |
| when the restarted track plays | the same tick when the opener's index is lower, one tick later when it is higher | v5 A1, A2 |
| a track opening itself | nothing: no second note, the first note not cut | v5 A3 |
| the track's parameters after a re-open | **kept**: a track set to volume 40 and pan 0 played its next routine at volume 40 and pan 0 | v5 A4 |

The first seven confirm the model of #50 and #39. The two in bold contradict
it. Both fit the engine once seen: the player loop closes a track that returns
"finished" and gives the track object back, so `GetPlayerTrack` finds nothing
afterwards; and OpenTrack on a live track is close, set the read position, open,
where open resets only the wait, the note-finish wait and the call stack. The
parameters are initialised once, when the sound starts.

**The player.** Reaching Fin clears the track's bit in the allocation mask, so
a later `0x88` finds no track, exactly like an index the mask never allocated.
`openTrack` initialises a track's parameters only if it has never run;
otherwise it keeps them and resets the wait, the note-finish wait, the call
stack and the player's own loop bookkeeping. Before, every open rebuilt the
track from defaults.

**The converter.** A run records whether it ended at its own Fin. Before a
pending run is converted, the walk finds the run of that index the open would
have met (the converted one that started last, at or before it); if that run
reached its Fin before this run's start tick, the open is not converted and
says so ("OpenTrack to tracks that had already ended"). A refused open closed
nothing on the console, so it cuts no other run and does not move its track's
end. The decision can be undone: the walk meets a re-open issued by a higher
track only after the lower track has been walked to its end, so when it records
an open of an index, every later open of that index it had already refused is
put back and judged again once the new run has been walked; the notice is
raised when the walk is over, for the opens still refused. The track-scoped state
of the walk (note-wait, pan and init pan, the modulation target and its
shadows, tie mode, the sixteen track-local variables, the compare flag) is
saved per index when a run ends and picked up by the index's next run, where it
used to be reset at every run. The notice #50 added, "tracks opened more than
once (the parts share one MIDI channel; the console resets its state at each
open)", is gone: the console does not reset, so the shared channel carrying its
state from one part to the next is the right behaviour, not a limit. That
supersedes the paragraph on it in the #50 section above.

**Against the captures.** With the rebuilt player:

| capture | predicted notes paired | absent on the console | onset, worst |
|---|---|---|---|
| battery v4, track A (13,967 frames) | 15 of 15 | 0 | +5.4 ms |
| battery v5, track A (11,997 frames, 1 missed) | 17 of 17 | 0 | +0.9 ms |
| battery v5, track B (8,716 frames) | 8 of 8 | 0 | +0.7 ms |

In each, the one voice captured inside the pass that the trace does not predict
is the pilot of the next loop pass. The re-opened track's second note in v5 A4
is predicted at volume 40 and pan 0, lane gains 0.07442 and 0; the console's
were 0.07442 and 0.00000. (An audio frame is 4.89 ms.)

**Corpus effect.** 42 `.mid` files change, in 14 archives, and no other file
of 274,598 does (the same 42 with and without `-w`).

| archive | changed `.mid` | because the track had ended | because state is kept |
|---|---|---|---|
| Majora's Mask 3D (`JokerSound`) | 17 | 15 | 3 |
| Luigi's Mansion (`GreenCube`) | 5 | 4 | 2 |
| Mii Plaza shooting game (`mgSht`) | 4 | 4 | |
| `CAVE_olive` (two dumps) | 3, 3 | 3, 3 | |
| Mario Kart 7 (`ctr_dash`) | 2 | | 2 |
| Mii Plaza (`MeetSound`, four dumps) | 1 each | 1 each | |
| `cplay` (two dumps) | 1 each | 1 each | |
| Mii Plaza fishing game (`MEET4_FSH`), `solv3_sound` | 1 each | 1 each | |

37 files lose notes the console never plays; 7 change because of kept state
(two files are in both columns). All seven were read event by event against a
build with the Fin rule alone, and in every one the state that carries is the
tie flag: a routine that never touches tie, started on a track whose earlier
routine left tie on, now holds each note to the next and joins a repeated
key and velocity into one, as the engine's tie does. One of them also carries a
pan setting. Only volume and pan were measured on the console, so the tie flag
rests on the binary: the engine's open routine (`0x14D8B0` in Mii Plaza) is four
stores, the note-finish wait, the call-stack depth, the wait and the open flag,
and the tie flag (`+0x26`), note-wait (`+0x25`), the compare flag (`+0x24`) and
the track variables (`+0xA0`) are written only by the init routine, which does
not run at an open. The player loop (`0x193550..0x19356C`) closes a finished
track, hands the object to the allocator and stores NULL in its slot.
`docs/NW4C-disasm-handoff.md` has both listings.

Notices, summed over the 15 archives whose stderr changes:

| notice | before | after |
|---|---|---|
| OpenTrack to tracks that had already ended | 0 | 55 |
| tracks opened more than once (removed) | 345 | 0 |
| OpenTrack restarts that overlap an earlier part of the same track | 61 | 53 |
| Rnd-valued arguments approximated | 18,242 | 18,185 |
| MIDI control/parameter values clamped to 127 | 245 | 215 |
| ramped changes flattened, sustain level, envelope hold, bank select, tie regions | | 20, 20, 11, 7 and 8 fewer |

Everything below the first three is the commands of the 55 unconverted opens no
longer raising their own notices.

**Against the player's schedule** (`mid_trace_compare.py`, 34,661 traceable
sequences):

| verdict | before | after |
|---|---|---|
| match | 30,625 | 30,629 |
| differs | 406 | 402 |
| missing, shifted, fewer, more, extra | 13, 2, 1, 3,422, 192 | unchanged |

Four sequences went from `differs` to `match` and no sequence changed verdict
in any other way. Of the seven tie cases, two bind to banks outside their
archive and cannot be traced; the other five stay `more` or `differs`, as tie
sequences do (one voice retuned in the player, a note per pitch in a `.mid`),
and in each the player's note count on the re-opened track fell together with
the `.mid`'s, so the two programs agree that the tie is on.

**Gate.** The diagnostics, render, console-tolerance and round-trip nets pass,
manifest fully verified; the eight render goldens are byte-identical, so none of
them re-opens a track or opens a finished one. The corpus A/B reports the 42
files and the 15 archives of notice changes above.

**Review.** Two rounds, by outside reviewers. The in-house reviewer was over its
weekly quota throughout, and in round one the gate's hosted leg was refused (the
plan's 5-hour window was empty) with its paid stand-in at its daily cap. Round
one: the fast lab reviewer ran out its clock building a synthetic archive and
filed nothing; the slow one asked for changes, with two defects in the
converter that it ran on a harness of its own. A refused open still cut an
earlier part of its track; and the refusal could rest on a Fin the console never
reached, when a higher track's re-open, discovered later, had taken the track
over first. Both were rebuilt here as a real archive (the player schedules the
routine at tick 253; the converter dropped it and raised the notice) and fixed
as described under "The converter". It also flagged four stale comments and the
changelog entry that still advertised the removed notice. Round two (the fast
lab reviewer, six hand-built command maps under AddressSanitizer and
UndefinedBehaviorSanitizer): approve. The reproduction passes, re-judging can
neither loop nor convert a run twice, and every exit of the walk reaches the
deferred notice. It left three comment notes, all taken, and one older defect
it met on the way, which is not part of this change: a track that runs off the
end of the sequence data ends the whole conversion, and every track not yet
converted is dropped without a word. The slow reviewer's second round was still
running at the commit.

**Still open on #28.** The distinct-pan steal probe, a tempo change during a
glide, the `0xC9` start key, the `0xE3` sweep, pan under a sounding note,
portamento bytes above 127, the voice biquad, left and right physically, and an
attack that completes inside one update. None of them is an OpenTrack question.

### #57, #52, #54: a sequence's label section, a warning's file name, two frees (2026-11-27)

Three small defects reviewers had turned up while looking at other changes,
done together because two of them needed the same thing first: a sequence in
the smoke check's synthetic archives, which had none.

**#57, the section lengths.** `Cseq::Parse` read the DATA and LABL offsets and
lengths from the header and never compared a length with the file;
`Cseq::Serialize` pads its output to the LABL length. A census first, over the
93 archives: 22,420 sequences (14,553 distinct), none with a DATA or LABL end
past its own file, the LABL section always ending exactly at the file's end.
So the rule is strict: both declared sections must lie inside the sequence's
own buffer, checked before the lengths reach the model. The fixture declares
the LABL section 4 GiB long in a 160-byte sequence (in the header and in the
section's own word, so the existing Assert that they agree still holds).
Before: the converter exited 0, and `caesar-roundtrip` wrote 4,294,967,136
bytes with a 6.7 GiB working set. After: `archive damaged` in both. A fixture
for the DATA length was written and dropped: the command walk already runs off
the buffer for it and fails the bounds check with or without the new line, so
it could not fail first.

**The label table, found on the way.** The implementer noticed that the same
function has a second way to inflate the output with every read in bounds:
label entries may point at one shared name record, `Parse` keeps a name per
entry, and `Serialize` writes a record per entry. 4,000 entries naming one
60 KB record turned a 92 KB archive into 240 MB. `Parse` now adds up what
`Serialize` will write for the labels (the count, the entry table, each
record with its terminator and fill) and refuses once that exceeds the
section. Every real sequence passes, since all 22,420 re-serialise byte for
byte and so write exactly what their section holds. Fixture: three entries on
one record; before, exit 0 and a 192-byte round-trip of a 160-byte sequence;
after, `archive damaged`.

**#52, the warning's file name.** The offset-taking `ParseContext::Warning`,
which `Cseq::Export` uses for all its warnings, named the newest live frame. A
sequence inside a group is exported while the group's wave archives sit above
it, so the line named the last of those. It now names the frame of the object
doing the reading (`Export` already declares itself the reader, for the bounds
checks of #41) and falls back to the newest frame when no reader is set.
Fixture: a group holding a sequence ahead of two wave archives, the sequence
carrying a command that warns under `-w`. Before: `WARNING IN 0.bcwav`. After:
`WARNING IN SEQ_7.bcseq`. The issue text mentions a `Cseq::Analyse`; there is
none. The `Analyse` callers are in `Csar::Export` and `Cbnk`, and tag `.log`
rows with the newest frame on purpose (the `.log` is a compared output), so
they are untouched.

**#54, libsmfc.** `smfTrackDelete` freed a track's events but not the track,
and `smfDelete` never freed the track pointer array. Two `free` calls, after
reading the three callers of `smfTrackDelete` (each drops or replaces the
pointer straight after). There is no leak checker on this toolchain; the
implementer measured it with a debug-heap count on a scratch program that
builds a sequence with events on three tracks, copies it and deletes both: 50
blocks (1,024 bytes) left before, none after, 48 with only the array freed and
2 with only the tracks.

**Checks.** The smoke check is at 32 fixtures and 62 tool runs across the
three programs, all passing; the three new failing-input fixtures fail on the
build without the fixes. Mutants: with the LABL check removed its fixture
fails; with the warning reverted its fixture fails; with the DATA check removed
nothing fails (stated above). Corpus A/B on a tree that also held the #58
change: the same 42 files with the same hashes and the same 15 notice streams
as that change alone, with and without `-w`, so these fixes add nothing on real
data. Gate: the four nets pass, 33,790 parts round-trip byte-identically.

**Review.** The outside review (the fast lab reviewer; the hosted lanes had no quota left when it was launched, and the slow lab lane was full) was still running at the commit. Its findings, if any, follow as their own commit.

### After #58's second review round: a track that runs off the end, and the rest of that review (2026-11-27)

The slow lab reviewer's second round on #58 came in after the commit. It asked
for changes again, this time from reading alone (it built nothing), so each
point was checked here before it was allowed to drive anything.

**A track that runs off the end of the sequence data** (both round-two
reviewers met it; older than #58). The walk loop ended when the track it was
on ran past the last command without a Fin, and any run still pending was
never converted and never mentioned. A synthetic archive shows it: track 0
opens tracks 1 and 2, track 1's routine has no Fin and is the last thing in the
data. The old build wrote track 1's note only, exit 0, nothing on stderr; the
new one writes both. The walk now ends that run where it stands and goes on to
the next pending one, which is what the player does with such a track. Corpus
A/B: byte-identical, with and without `-w`; no real sequence runs off the end
with a track still to convert. No fixture was added: the smoke check judges exit
codes and messages, and this defect had neither.

**"A run's notes are never released at its own Fin"** (medium, read only).
Checked and true, and older than #58 too: a 96-tick note written with note-wait
off, a 10-tick rest and a Fin leaves the note sounding to tick 96 in the `.mid`,
where the console releases it at tick 10 (battery v5, probe A3, measured that
release). #58 makes it more visible, because an open that used to be converted
by mistake also used to cut such a note. It needs the note's end moved after
the fact, which libsmfc has no call for, so it is its own change, not a
follow-up here.

**"The cut-off skip cannot fire for a run that was still pending"** (medium,
read only). Not a defect. A pending run is refused only when the run before it
reached its Fin first, and a run that reached its Fin was not cut by anything.
The one case where the two disagree is the late-discovered re-open, and there
the earlier run has too much in the `.mid`, not too little, which is what the
overlap notice already says. The comment on the `gone` flag now states the
ordering exactly.

**The rest.** The kept track state is handed from one part of a track to the
next in the walk's order, which differs from time order only in that same
late-discovery case; the comment says so now. The deferred "already ended"
notice prints after a sequence's other `-w` warnings; said in its comment.
`openTrack` set `tieRegion` to −1 after `releaseChannels` had already done it
through `closeTie`; the redundant line is gone. The overlap test's blind spot
(a third part of the track in between) was documented after round one.

**Checks.** Gate: the four nets pass, render goldens unchanged. The player
still pairs every predicted note with the three battery captures. Smoke check
32 of 32.

### Battery v6, two player corrections, and notes released at a track's Fin (2026-11-27, #28)

**The battery.** `tools/capture-cartridge/build_cartridge_v6.py` asks the
console the four things the #58 write-up could only take from the binary
(does a re-open keep tie mode, note-wait, an armed sweep, an armed portamento
start key), and four older questions the player answered from the disassembly
alone (pan and init pan under a sounding note, a portamento time byte above
127, a tempo change during a glide, a glide that is re-opened). As built, track
B's two long glides covered an octave and a pass ran 144.75 s; they were cut to
a fourth so a pass (82.75 s) fits one capture. Both tracks were captured through
the DSP tap with no frame missed (15,718 and 21,322 frames), and
`tap_compare.py` pairs 20 of 20 and 12 of 12 predicted notes, the worst onset
1.7 ms off. The glides were read frame by frame from the capture.

| question | the console | the player |
|---|---|---|
| tie mode across a re-open | kept: the re-opened routine's two notes are one voice, retuned after 0.499 s and held to its Fin | right |
| note-wait across a re-open | kept: both notes start in the same tick | right |
| an armed sweep (`0xE3`) across a re-open | kept: the next note starts 5 semitones up (rate 1.122462) | right |
| an armed start key (`0xC9`) across a re-open | kept: the next note starts at key 63 (rate 1.189207) | right |
| what `0xE3` does | the note reaches its key at the end of its written length, linearly in semitones, **one step per sequencer tick** (40 steps of 1/8 semitone for a 40-tick note) | right in start, end and time; glides smoothly where the console steps |
| what `0xC9` does | a constant-rate glide from the start key, updated every audio frame; 4 semitones in 978.0 ms | right (977.8 ms) |
| a `0xC0` under a sounding note | moves it in that frame | right |
| a `0xDC` under a sounding note | does **not** move it: the lanes stayed at 0.75020 / 0 for the second after it | **wrong**: read it live |
| a tempo change during a glide | no effect: 12 semitones in 7509.0 ms with the tempo doubled for two of those seconds | right (7509.1 ms) |
| a glide that is re-opened | the voice is released and goes on gliding through its tail; the next note glides from the previous note's key | right |
| a `0xCF` byte of 200 | **used whole**: 5 semitones in 30.535 s against 12.314 s at byte 127, a ratio of 2.480 = (200/127)² | **wrong**: clamped to 127 |

**The two corrections.** The mix now reads a track's init pan as of the voice's
note-on, which is what the engine's channel does (it is handed its init pan when
the note starts; the track pan is pushed to it every frame). And the portamento
time is held to 0..255 rather than 0..127; the 1/byte² law needed no change. A
render of battery track A with the new player holds left-only through the
second after the `0xDC` (the old one moved to a 1.714 ratio), and the trace now
gives the byte-200 glide 30.555 s. The sweep's per-tick stepping is not
modelled: the player's glide passes through the same pitches at the same times
and differs by at most one step in between.

**Notes released at a track's Fin.** The second review round on #58 pointed at
it, and battery v5 had already measured it (probe A3: a 100-tick note whose
track ran its Fin 60 ticks in was released at tick 60, with its release tail).
The converter wrote a note-wait-off note with its full written length, so the
`.mid` went on sounding a track the console had closed. libsmfc stores a note as
two events, so ending it early means moving the second: a new `smfMoveNoteEnd`
finds it from the tail of the track's list, inserts a copy at the new tick and
unlinks the original. `Cseq::Export` keeps the unwaited notes of the run it is
walking and, at the run's own Fin, moves the end of each one still sounding to
that tick (one tick at least, since a note-off at its own note-on tick sorts
ahead of it). Only at Fin: the other places a run ends are where the converter
stops, not where the console closes the track.

**Corpus effect.** 376 `.mid` files change, in 59 archives, and no other file of
274,598 does; both console streams are identical, with and without `-w`. Every
one of the 376 was converted with both builds and decoded: in all of them the
only difference is note ends that moved earlier, 772 in all (by a median of 20
ticks, at most 9,984), with every note-on, controller and meta event where it
was. The largest groups: Tri Force Heroes (`Alice`) 62, the Mii Plaza fishing
game 44, WarioWare Gold 36, Animal Crossing: New Leaf 20 and 17 (two dumps),
Fire Emblem Awakening 19 and 19, Kirby: Planet Robobot 14, Kirby: Triple Deluxe
13, Luigi's Mansion 11. The capture it rests on shows in the `.mid` of the
battery v5 archive itself: the note the console released 60 ticks in (2997 ms on
a 50 ms tick) was 100 ticks long before and is 60 now. A track's end-of-track
time comes down with the last note end where that note had been holding it up
(32 of the 376 files; see the review). The two player corrections change no
file here (the converter does not link the player).

**Gate.** The diagnostics, render, console-tolerance and round-trip nets pass,
manifest fully verified; the eight render goldens are byte-identical, so none
of them changes init pan under a note or sets a portamento time above 127. The
player still pairs every predicted note with all five battery captures (v4, v5
A and B, v6 A and B). The MIDI-against-player checker's totals do not move: it
compares where notes start, which this change leaves alone. Smoke check 32 of
32.

**Review.** Two rounds on the converter change. Round one, the gate: the lab
reviewer ran out its clock with nothing filed, though its sanitizer harness
around the new library function had passed; the hosted one asked for changes,
with one medium it had run. Moving a note's end left the track's end-of-track
time at the old tick: every insert pushes that time out, nothing brought it
back, and the walk's own end-timing call is refused when the last event lies
past the tick it asks for (a note kept to one tick past its Fin). Fixed in the
library function, which now brings the end-of-track time down to the last event
when it stood at the moved note's old end. The acceptance check was extended to
the track's end and failed on the build before the fix. The same reviewer
measured the per-note sweep of ended entries as quadratic in notes that are all
still sounding (16 s at 64,000); the sweep now runs when the list has doubled.
Round two (the same reviewer; an invariant harness under AddressSanitizer and
UndefinedBehaviorSanitizer, and six synthetic archives through the built
converter): approve. Its one remaining low is left as it is: releasing N notes
at one Fin still scans the tail of the track's list once per note, 27 ms at
4,000 notes. The two player corrections were read in round one with no finding;
no reviewer could render them, having no archive. The review of the three small
fixes of the commit before last came back as an approval too (rebuilt under
AddressSanitizer and LeakSanitizer, the whole smoke check clean under both);
its two documentation notes are in this commit.

**Still open on #28.** The distinct-pan steal probe, the voice biquad, left and
right physically, an attack that completes inside one update, and the sweep's
tick stepping in the player.

### #51, stage 1a: one sequencing VM, in the core library (2026-11-27)

The owner chose the second route for #51: export MIDI from the player's
schedule rather than keep a second walk of the command stream in the converter.
This is the first step, and it changes no output.

**The map, before any design.** Seventeen readers went through `Cseq::Export`
and `src/play/SeqRuntime.cpp` rule by rule; every claimed difference was re-read
by an independent one. Both engines walk the same object (`Cseq::Commands`; the
player builds a real `Cseq` and binds its map by reference). They agree on
almost every control-flow rule: OpenTrack and its tick rule, the Fin rule, the
[If] gate and its `0xFE` exemption, jumps and the whole-song loop, Call and
Return, every variable op and comparison, Rnd at the midpoint, both budgets,
running off the end, note-wait, rests. They differ in 13 places, in four groups:

| group | differences | what becomes of it |
|---|---|---|
| walk order | a re-open by a higher track met after the lower track was converted (the overlap notice, 53 in the corpus); shared variables visible in walk order, not tick order; a conditional loop that only sees its own track's writes | gone by construction in a tick-by-tick engine |
| the zero-length note | under note-wait the player parks the track until every channel it owns has ended (at least a tick); the converter spends no tick; the note's own length differs too | the question "is this track still sounding?" goes to the consumer |
| rules only one side has | the converter's one-shot escape from a random-gated whole-song loop; its cap of 256 opens; an open to an offset that is no command stops the old routine in the converter and not in the player | explicit policy on the engine, set by each consumer |
| how notes end | the damper, releases at `0xC8`/`0xB2`/`0xDD`, a tie's retune against a new MIDI note, the one-tick floor, the timebase | stay with each consumer |

**The structure.** The converter could not call the player's VM: it sat in an
anonymous namespace of `caesar_play`, which depends on `caesar_core`. It is now
`SeqVm` in core (`src/SeqVm.hpp`, `src/SeqVm.cpp`; 899 lines, no dependency on
`src/play/`, no global state). It owns what decides WHAT executes WHEN: each
track's read position, wait, note-finish wait, call stack, compare flag,
variables, note-wait flag, loop bookkeeping and execution count; the shared
variables and the allocation mask; the stepping of all sixteen tracks in index
order; argument resolution; every control-flow rule. It reports to a
`SeqVmSink`: every executed command it does not consume, with its arguments
resolved; every note; every open (first or re-open) and every stop with its
reason; the release that an open or a Fin implies, at the point the console
does it; and one question back, `trackSounding`. `SeqRuntime.cpp` (2,277 lines
down to 1,701) is the first sink: notes, timelines, ties, releases, the damper,
the tempo and sample clock, the render and the trace stay there. The three
one-sided rules are a `SeqVmPolicy` with only the player's side implemented;
asking for the other side throws, in every build.

**No output changes, checked five ways.** `caesar-play --trace` over the 93
archives against the program built before the change: stdout, stderr and exit
code identical for all 93 (1.66 million notes), run by the implementer and
again by the orchestrator. The eight render goldens byte-identical; the gate's
four nets pass. The three battery captures still pair 15 of 15, 17 of 17 and 8
of 8. The converter's corpus A/B is byte-identical with identical console
streams, with and without `-w` (its code is untouched). And an outside reviewer
built old and new and drove both with 35 synthetic archives through the paths
the corpus never takes (a stray Return, the execution budget across a re-open,
the retake budget, running off the end, every OpenTrack guard, dropped
variables): traces, stderr and exit codes identical, twelve renders identical.

**What stage 1b inherits.** The implementer listed what the interface does not
yet give a second consumer: no report of commands the VM consumes or gates off
(the converter writes a command's label at every visit, gated ones included);
the whole-song-loop stop does not carry the jump target or when it was last
reached (the loop-start marker goes there); reads of never-written variables
are not reported (the converter warns on them, and its loop escape keys on
them). A design panel for 1b ran alongside this stage.

**Review.** The gate ran degraded: the lab reviewer's slots were held by
another session and the paid stand-in was at its daily cap, so one outside
reviewer answered, with the 35-archive comparison above. Approve; one low (the
policy guard was an assert, which a Release build drops: now a throw) and a
note on the sink's contract (no re-entry; a stop is reported before the track
is marked inactive: both now stated in the header). A second outside reviewer
was still running at the commit.

### #51, stage 1b, step 1: the VM learns the converter's side (2026-11-28)

**The plan for 1b.** A panel of three designs, each attacked against the code
by a reviewer and then merged, worked out how `Cseq::Export` becomes the VM's
second consumer. The orchestrator cut the result down: the converter will run
the VM twice (a recording pass that learns where each track activation is
closed, then the emitting pass, so a note cut by a re-open is still written
short when it is written and an SMF track's bytes stay what they were wherever
the old walk was right). The panel's simulation of the old walk's pick order was
dropped: it existed to keep the order of `-w` warnings and two byte-level
curiosities, and the price was carrying the old walk's order inside the new
code for good. The steps are on #51: (1) the VM gains what the converter needs,
player unchanged; (2) the converter's emission moves into a sink while the old
walk still drives it, output unchanged; (3) the driver is swapped and every
changed file is classified.

**This step.** `SeqVmPolicy` gets two presets, `player()` and `exporter()`, and
the three rules only the converter has are implemented behind it: the one-shot
escape from a random-gated whole-song loop (ported from `Cseq::Export` with its
`lastCmpGameDriven` and gated-exit records), an open to an offset that is no
command stopping the target's routine, and the cap of 256 opens with the
converter's order of checks. A fourth switch, `zeroLengthNoteParks`, keeps a
zero-length note costing no tick for the converter until stage 1c. The VM now
keeps a finished mask apart from the allocation mask, so an open to a track the
sound never had and an open to one that has ended are told apart. The sink
gains reports with do-nothing defaults: every open with its outcome, every stop
with the command it happened at, every command reached (gated and consumed ones
too, for labels), every command executed with its resolved primary argument,
and the twelve events the converter raises notices for, at the points and in
the order it raises them. `run()` runs a sequence to its end without a per-tick
clock. The header states the determinism the two-pass design leans on.

**Checks.** The player is unchanged: its trace over the 93 archives is again
identical in stdout, stderr and exit code, the gate's four nets pass, the three
battery captures pair as before, and the converter's corpus A/B is
byte-identical with and without `-w` (nothing calls the new policy yet). The
converter's side cannot be reached through the player, so the implementer built
a scratch harness that runs the VM under `exporter()` on synthetic sequences
and prints every call, beside `caesar -w` on the same sequence: a zero-length
note spending no tick; the escape taken once and the loop then ending the
track; an open to a non-command offset on a running track; the 257th open
refused; an open to a finished track; an open to an unallocated one; a gated
and a consumed command both reported as reached; each notice kind. The eleven
notice kinds of one test sequence match the converter's eleven warnings in
order and position.

**Review.** The gate ran degraded again (the lab reviewer timed out with
nothing filed, having built a harness of its own). The hosted reviewer
approved, with an old-against-new comparison over synthetic command maps and a
rule-by-rule read against `Cseq::Export`. Four lows, all taken: the loop escape
decided whether it had been taken by looking at where the read position ended
up, which is wrong when an exit leads back to the very jump that closed the
loop (now an explicit flag, as the converter has; no note or tick differs
either way); three report comments said more or less than the code does. The
second reviewer of stage 1a reported after that commit: it confirmed the move
with 29 hand-built sequences, and its points (the assert, already fixed; a stop
report without a position, added in this step; two comments that still said
the engine lives outside the core library) are closed here.

### #51, stage 1b, step 2: the converter's emission becomes an object of its own (2026-11-28)

The last step before the driver is swapped, and again one that must change
nothing. What turns a command into MIDI events sat inline in `Cseq::Export`'s
walk loop and used locals whose lifetime was "the run being walked", saved to
and restored from `TrackKept` at run boundaries. A tick-by-tick driver has no
current run, so the emission had to stop depending on one.

It is now `CseqMidiSink` (same file, anonymous namespace): the SMF, the channel
map, the end ticks, and per track index, for the whole sequence, the pan terms,
the modulation target and its shadows, tie mode and the open tie segment, with
a handful of per-run fields (the unwaited notes, the loop-marker ticks, the
cut-off, the run's latest note end) reset where the walk used to clear them.
The emission arms moved with their comments, their text unchanged apart from
names bound to the per-index fields. The walk keeps the program counter, the
run list and cut-offs, the convert-time variables, the gate, argument
resolution and every control-flow decision, and calls the sink; arms that both
decide and emit were split (the `0x88` notices, the whole-song loop's markers,
Fin's note release, the label event, the note's time advance). `TrackKept`
shrank to note-wait, the track variables and the compare state.
`Cseq::Export` went from 2,121 lines to 1,174.

**Why per-index state equals the old save and restore.** A walked run of index
k used to start from what the last walked run of k had saved, or from defaults.
Now it starts from what the last walked run of k left in `emit[k]`, which only
sink calls made with that track index ever write, and runs are walked one at a
time. Nothing changed a saved field between the save and the end of a run, and
nothing emitted between two runs read track state. A skipped run (a target that
is no command, a track already ended, a spent budget, a cut at its own start)
never becomes the current run in either version.

**Checks.** The corpus A/B against the committed tree is byte-identical in all
274,598 files with identical console streams, with and without `-w`, run by the
implementer and again by the orchestrator on the final source; the gate's four
nets pass; the smoke check is 32 of 32; the Fin-release acceptance script is at
four passes; the player's trace net is unaffected.

**Review.** The outside gate was still reading this step at the commit; what
it finds follows as its own commit.

### #51, stage 1b, step 3: the exporter emits from the VM, and its own walk is deleted (2026-11-28)

The step the two before it were for, and the first one allowed to change
output. `Cseq::Export` no longer walks the command map. It runs `SeqVm` under
`SeqVmPolicy::exporter()` and writes what the VM reports, so the converter and
the player now execute a sequence with one implementation of the sequencing
rules, in the same order: all sixteen tracks, tick by tick, in index order.

**Two passes.** A note is written to the SMF with its length, and a note whose
track is opened again has to be cut at the re-open. The old walk knew its
cut-offs because it converted a whole run before picking the next; a tick
driver meets the re-open after the note. So the VM runs twice. The first pass
drives `SeqEventRecorder`, which writes nothing and raises nothing and logs
every open (target, opener, tick, offset, outcome, whether the target had
finished) and every stop. The second drives `CseqExportDriver`, which works
out from that log, before it starts, where each routine of each track is cut,
and passes the cut to `CseqMidiSink::beginRun` exactly as the walk did. The VM
is deterministic and neither sink feeds anything back into it, so the passes
meet the same events in the same order; the driver compares every event of the
second pass with the log anyway, and on a mismatch raises one internal notice
and applies no further cut-offs.

The design panel's plan had the driver simulate the old walk's pick order to
reproduce its output even where it was wrong. That was dropped before the
brief: where the old walk and the VM disagree, the VM is the console's order
(batteries v4 to v6), and reproducing the walk would have kept the defect the
issue is about.

**Warnings.** With `-w`, a sequence's per-item warnings used to come out in
walk order: all of one run, then the next. A tick driver raises them
interleaved. `ParseContext` gained a deferral (`DeferredWarningsScope`): while
it is open a warning is held with the reader's file name as it was when
raised and a (track, routine) tag the driver sets, and at the end the held
warnings are replayed sorted by track, then routine, then raise order. That is
the old order whenever tracks are opened in index order. Notice tallies are
counted when a warning is raised and do not depend on the deferral. The
start-offset warning is raised before the scope opens and the "already ended"
notices after it closes, so both keep their place.

**Deleted.** The run list (`TrackRun`, the pick loop, the cut-off scan,
`TrackKept`, the re-judging of refused opens, the overlap scan and its
notice), the walk's program counter and loop, the convert-time variables and
compare flag, its call stack, its loop bookkeeping and gated-exit records, its
budgets. Three files, 603 lines added and 1,179 removed. `Cseq::Export` is 71
lines (it was 1,174 after step 2 and 2,121 before it): the reader scope, the
start-offset check, the sink, the two passes, the gone-open notices, the write.

**What changed in the output, all of it.** Corpus A/B against the committed
tree, 274,598 files in 93 archives, with and without `-w`: 63 `.mid` differ,
nothing added or removed, stdout and exit codes unchanged, stderr differs for
13 archives. The implementer classified every changed file with a flagged
build of the converter (whose `.mid` output it showed to be byte-identical to
the real one over the 18 affected archives) and a decoder that lists, per SMF
track, the notes and events added, removed and moved:

| Cause | Files | Archives |
|---|---|---|
| A re-open the old walk met too late (all carried the overlap notice) | 31 | 11 |
| Variables shared between tracks, now in tick order | 32 | 14 |
| Anything else | 0 | 0 |

Ten of the late re-open files also share variables and are counted in the
first row. Three of them (JokerSound `NA_SE_EV_CLOCK_TOWER_UP`,
`NA_SE_EV_UFO_APPEAR`, `NA_SE_EV_UFO_FLY`) change on a track that is not
re-opened: the part of the lower track that the old walk converted past its
re-open had itself opened another track, and that open no longer happens.

- Late re-open, battery v5 `BGM_MAIN_Mii_Only_One` (probe A2, which the console
  was measured on): track 2's note ran from tick 372 to 472; it now ends at
  392, where track 3 re-opens track 2, the new routine starts at 393, and the
  end of the track moves from 572 to 513.
- Late re-open, JokerSound `NA_SE_EV_UFO_FLY`: track 1's note ran 48 to 32,048;
  it now ends at 32,000 and the routine the over-walk started at 32,048 is
  gone, on track 1 and on the track it opened.
- Shared variables, MeetSound `SE_LEGEND_ENEMY_HEAL`: track 2 sent CC6 62 at
  tick 21 and 63 at tick 28, track 1 CC6 63 at tick 24; now 60, 62 and 61. The
  tracks count in one variable, and each now sees the other's writes up to the
  tick it is on.

The notice counts move with the files. The overlap notice goes (53). "Rnd
midpoint" falls by 5,279, the two loop-break notices by 3,079 and 1,018, and a
dozen small categories by a few each: nearly all of that is one sequence,
GardenSound `SE_OBJ_GROUP_AUD_D`, whose over-walked routine looped to its
budget raising them. "Variables read before any write" rises by 18, 11 of them
in MEET4_FSH `SE_ANIM_CRUISER_JUMP_IN_MY_MII`, whose `.mid` is unchanged: the
read order across tracks changed and the value is 0 either way.

With `-w`, 40 sequences' warning blocks differ: 39 in content, following the
changes above, and one in order only (JokerSound `NA_SE_EV_FLOWER_ROLLING`,
`.mid` unchanged: track 2 re-opens track 1 long after it stopped, and the
second routine's three warnings now follow track 1's first routine instead of
sitting inside track 2's block). Every block is at the same place in its
archive's stream.

**Against the player.** `mid_trace_compare.py` over the corpus, old and new
converter, keyed by archive, sequence, name and start offset:

| Verdict | Old | New |
|---|---|---|
| match | 30,629 | 30,644 |
| differs | 402 | 394 |
| more | 3,422 | 3,415 |
| extra, fewer, missing, shifted, skipped, untraced | unchanged | |

Ten sequences go from `differs` to `match` (the CAVE_olive main loops, the
System Settings and mcopy `BGM_CTR_MSET_TWL`, `BGM_SOLV3_MAIN_LOOP`) and five
from `more` to `match` (MEET4_FSH `SE_CATCHED_*`). None leaves `match`. One
goes from `differs` to `more` (JokerSound `NA_SE_EN_MB_MOTH_FLY`), which is
closer. Three go from `more` to `differs`: MEET4_FSH `SE_ENV_09A`,
`SE_ENV_09C` and `SE_ENV_14D`. The orchestrator read `SE_ENV_09A`: its track 4
plays a zero-length note, which on the console holds the track until the
voice ends, so track 4 never reaches the commands that re-open tracks 2 and 3.
The converter does not make a track wait for a zero-length note yet, so its
track 4 goes on and the re-opens, which the old walk met too late to apply,
now really cut tracks 2 and 3. These three are worse until the last stage of
this issue gives the converter that wait; the checker row for them is the
acceptance check for that stage.

**Kept on purpose, because bytes depend on it.** A routine whose last command
is a waited note or rest ends at the tick after the wait, tie close and end
timing included, even past a re-open (its notes are still clipped at the
re-open). The room left for a clipped note never goes below one tick. A tie
closes at the later of its release and one tick after it started. The
end-of-track fold uses the routine's start tick, which is the open tick plus
one when the opener has the higher index. A routine that never executed a
command adds nothing to the end of track. The revisit-budget notice is raised
once per track, labelled with the command that tripped it.

**Checks.** By the implementer and again by the orchestrator on the final
source: the A/B numbers above in both modes; the gate's four other nets pass
with the goldens manifest fully verified (the corpus net is replaced by the
classified A/B, so this is a reduced pass by construction); the player's trace
net is 93 of 93 archives identical (the player only relinked); the smoke check
is 32 of 32 and 62 of 62; the Fin-release acceptance script is at four passes;
the three battery archives change only in the probes built to show these two
causes, and `BGM_DEN_EMPTY_LANDSCAPE` is unchanged in all three.

**Review.** glm-flash built old and new and compared about 95 synthetic
sequences (single-track and track-0-opens-the-rest cases across notes, ties,
loops, variables, Rnd, bad targets, the open cap, all sixteen tracks):
identical outside the named causes; approve, three lows. One was taken: the
comparison of the two passes now includes the open's target offset. One was
checked and needs nothing: a sequence whose data section holds no command at
all used to read the map's end position for its channel map, which is
undefined; the new code guards it. Run through both programs, such an archive
gives the same 26-byte file either way, so there is no output change to
record. The third (the execution budget can trip with the read position at the
end) is already guarded. shop26 was killed by its container while building.

dgx built both programs and compared `.mid`, both console streams and exit
codes, with and without `-w`, over about 640 synthetic archives (56 curated,
10 edge cases, 160 fuzzed without a higher track opening a lower one and with
track-local variables only, 420 fuzzed freely): no difference except two of
the free ones, both a higher track opening a lower one. Its verdict was
"request changes", for the documentation: it read the tree before this
section and the changelog entry existed, and it found an older entry in the
unreleased changelog still announcing the overlap notice as new. That entry
is corrected. Two smaller points were taken. The comment on the two-pass
comparison now says what the fallback leaves out: after a mismatch only the
clipping of notes is dropped, because a routine's close is always taken from
the open the emitting pass itself meets. And beginning a warning deferral
while one is open now prints what the open one holds instead of dropping it
(nothing nests them today). The rebuilt converter was compared with the
verified one over the whole corpus with `-w`: no difference.

**Left over.** The corpus conversion is about a quarter slower (283 s to 355 s
on eight workers), because the VM runs twice. The cheap way out is to emit on
the first pass and run a second only when the log shows an open that closes a
running track, which needs the warning deferral to be able to discard a pass
and the notice tallies to be counted once. No diagnostics golden covers a
sequence whose `-w` order changed, so a later ordering regression would pass
the gate.

### #9: INFX is the group's item list, and skipping it is settled (2026-11-28)

**Decision: INFX (`0x7802` in a `.bcgrp`) is not extracted, and that is a settled skip, not a gap.** The default notice ("INFX metadata chunks skipped") stays as the honest report that the chunk was seen and passed over; the chunk stays an opaque span in the model, and a stage-1 writer copies it through verbatim (its offsets are relative to the chunk, so a verbatim copy stays valid wherever the chunk lands).

**What the chunk is.** A scan of the 433 standalone `.bcgrp` files in the dumps folder (read-only, scripts kept in the session scratchpad as `infx/structure.py`, `infx/xtab.py`): 432 carry the chunk, and in all 432 the size word inside equals the chunk length from the header's table. The body is a reference table of N pairs (kind `0x7901`, chunk-relative offset; N from 1 to 32, 1,237 pairs in all), each pointing at an 8-byte record. Read as two little-endian words, a record is `type << 24 | index` followed by a flag word: types 1, 2 and 3 only, flag `0xFFFFFFFF` in about four records of five and otherwise 1 or 4. That is the shape of the NintendoWare group "item info ex" table: an item id (sound = 1, sound group = 2, bank = 3, in the index space of those tables, which is why about 1,177 of the indices match no file id of the group's INFO) and the load flags the group was built with (all, sequence = 1, bank = 4). In 431 files the pair count equals the record count but not the INFO file count, which fits: a group lists the items it was authored from, and one item pulls in several files.

**Why nothing is extracted.** It holds no audio, no names, no timing and no lengths; it is the authoring recipe of the group. Everything the converter writes from a group comes from INFO's file table and the files themselves, and the names come from the archive's string table. The one thing it could add, "which sounds this group was built for", is reachable from the archive's own sound records. The "47 INFX chunks" figure in the migrated roadmap text was the notice count of one run, not a corpus total.

### #5: IMA-ADPCM waves are decoded (2026-11-28)

`Cwav::Parse` knew codec 3 only as a notice. A wave of that codec came out of
the converter as a `.wav` with a header and no samples (44 bytes, or 112 with
the loop chunk), and as an empty SF2 sample; `caesar-play` found no samples
and dropped the voice (`EmptyChannel`). The player has no codec switch of its
own: it reads the decoded `Cwav::Channels`, so the one decoder serves the
converter, the SF2 path and the player.

**The format**, read off the fixtures and checked against vgmstream's
`bfwav.c` and `ima_decoder.c`. A channel record's ADPCM reference has type
`0x0301` and points at 8 bytes: a signed 16-bit predictor, a step index byte
and a padding byte, twice (the starting context, then the loop-point context).
Each channel's samples are its own run of bytes at its own sample offset, two
samples to a byte, the low nibble first. The arithmetic is the standard
shift-and-add IMA step: `delta = step/8`, plus `step/4`, `step/2` and `step`
for the three low code bits, negated by the fourth; predictor clamped to
16 bits, step index moved by `-1,-1,-1,-1,2,4,6,8` and held to 0..88.

**What the 33 fixtures pin.** The 33 standalone IMA waves in the corpus's
`3DSNand/sound` (all mono, 16 to 48 kHz, 86 to 67,367 samples, seven of them
looped) decode sample for sample equal to `vgmstream-cli -i` (r2023): no
sample differs in any of them, nor in length or format. The starting step
index is nonzero in 28 of the 33, and the starting predictor is zero in all 33.
In six of the seven looped waves the loop context's predictor equals the
decoded sample just before the loop start (`2091`, `1171`, `-585`, `-1029`,
`2133` and `-4075` against `pcm[loopStart - 1]`), which fixes the layout of
the context. The seventh carries a zeroed loop context (an encoder that was
given none). Three
decoder mutants the comparison catches: high nibble first (33 of 33 waves
differ, from sample 0), the multiply form of the step (33 of 33; it differs by
up to 11 LSB, so the shift-and-add form is the one), and the starting step
index ignored (28 of 33; the five waves that start at index 0 are
indistinguishable). The starting predictor's position in the record is not
pinned by an output, only by symmetry with the loop context and by vgmstream.

**What the decoder does not use.** The loop context, as the DSP-ADPCM path does
not: the decode runs straight from the starting context to `loopEnd`, which is
what the loop points index. The padding byte is read past, not asserted:
`Cwar::Export` ends the whole archive on a failed `Cwav::Parse`, and the codec
used to cost nothing. A step index past 88 is held to 88.

**Where IMA waves are.** A byte scan of every `.bcsar`, `.bcwar`, `.bcgrp`,
`.bcwav`, `.csar` and `.snd` in the corpus finds 53 CWAV headers of codec 3 and
none in any archive: 33 in `3DSNand/sound`, 10 in `3DSPhotos/sound` and 10 in
`Nintnedo/sound`, all standalone `.imaadpcm.bcwav` files (the 53 IMA-ADPCM waves of
`SUITE-DESIGN.md`'s codec survey). The other 102,515 headers are codec 2 (DSP-ADPCM),
332 codec 1 and 18 codec 0. LZ-compressed containers (`mint.bcwav.arc.lz`,
`csnd.LZ`) are not scanned. So the corpus A/B cannot move, and the real
end-to-end check is a synthetic archive: `diag-smoke`'s builder wraps three of
the fixtures (the two looped ones and one short one) as the one wave of a
direct wave archive. Old build against new, file by file: the three `.wav`s
change (from 44 or 112 bytes to 338, 10,532 and 52,752), every other file in
each output is byte-identical (`.log`, `.bcwar`, `.bcwav`), the PCM8 control
archive is byte-identical, and the notice line is gone. The new `.wav`s' data
chunks equal vgmstream's.

**Gate.** Full pass (exit 0) on the working tree against baseline 10b88e4:
diag-goldens, play-goldens, console-tolerance, roundtrip-verify and ab-verify
all pass, and the corpus A/B reads 93 archives, 274,598 files a side, none
changed, added or removed, no console difference. As the scan says it must:
no archive carries an IMA wave, so the A/B shows only that the change moves
nothing else.

**Bad input.** Through the same synthetic archive: a loop end of 1 Mi and of
4 Gi samples, an ADPCM-block offset outside the file and a sample offset
outside the file each stop with the `archive damaged` error and exit 1 (the
read is held to the wave's own buffer); a step index of 255 and a nonzero
padding byte both decode and exit 0.

**Not covered by any net.** The gate cannot see a change to the IMA decoder:
no archive carries one. The comparison above ran from a scratch harness that
links `Cwav.cpp` and `Common.cpp`; it is not committed. The decoder is not
checked against the console: vgmstream's formula is the standard one, and the
DSP firmware's own IMA could in principle differ in rounding.

### #35: the Kid Icarus silence is the randvar midpoint, and how far it reaches (2026-11-28)

**Closed as not a defect; the remedy is #1's opt-in roll.** The diagnosis was already on the issue: every one of the 86 silent sequences in Kid Icarus: Uprising's `us/02.snd` is `randvar v,100; cmp_le v,N; [If] note` with N from 5 to 45, and the fixed midpoint roll (50) fails each one, in the converter and in `caesar-play` alike. The census below measured how far the same cause reaches. It was run with the stage-1b build (`10b88e4`), `-w`, over the 93 corpus archives plus `us/02.snd` as a cross-check; the scripts were in the session scratchpad (`census35/`: `driver.sh`, `run_one.sh`, `analyze.py`).

- **Cross-check:** `us/02.snd` gives 318 `.mid`, 86 with no note-on, 86 randvar notices, and all 86 silent files executed randvar. The 86 files are 41 distinct sequence entries: the same entries are emitted under several banks.
- **Corpus (93 archives):** 45,019 `.mid`, 1,443 with no note-on. 274 of those executed randvar, all in six archive copies (GardenSound twice, GreenCube, niji_sound three times). The randvar notice counts executions, not sequences: 83,003 in all, about 78,000 of them from the three niji_sound copies.
- **Not explained by randvar:** 1,169 silent `.mid`, 743 with no channel event at all and 426 with channel events but no note. Name-level samples point at deliberately empty sequences (`SE_CTR_COMMON_SILENT`) and game-variable gating (#1's other half), but nothing classified them at command level; that is #60.
- **Two disagreements:** Ibiza_Sound `SEQ_SE_NINJA_KAGEBASHIRI` and JokerSound `NA_SE_EN_STALKIDS_HEADACHE` are silent in the `.mid` while the player's trace fires one note each (under a different bank id); filed as #61.
- **Limit:** the census checked that each silent sequence executed randvar, not that its note sits behind a compare on that variable; for Kid Icarus the issue's own reading of the bytes covers that.

### #30: render goldens for the portamento and pitch-LFO depth laws (2026-11-28)

The two console-validated player laws with no golden behind them now have one each, in `tools/play-goldens`. `porta-deamon` renders MeetSound `SE_LEGEND_DEAMON_ARM_LOS` (index 238): a 3-semitone glide at time byte 15 lasts 0.1031 s under the byte-squared law and 0.330 s under the superseded one, longer than the note's 0.308 s gate. `lfo-magic` renders MeetSound `SE_LEGEND_ENEMY_CLOSE_MAGIC` (index 209): two 2.08 s notes under pitch-target LFOs (depth 72 / rate 18 and depth 64 / rate 24, range 12, no delay), whose deepest swing (675 cents) stays under the 1,200-cent clamp; it was found by a scratch trace build with LFO columns run over the 93 archives (about 1,300 candidates). Mutation check: with the portamento law reverted only `porta-deamon` changed, with the depth law reverted only `lfo-magic`; before the new entries both mutants passed all eight old goldens, which was the gap. Recapturing all ten reproduced the eight old shas exactly; the full gate passed. `lfo-magic` also moves with the LFO rate constant. The `vibrato-zelda` golden stays as a plumbing witness only.

### #16: wave children serialize, and the round-trip proof is made honest (2026-11-28)

The stage-1 proof was weaker than its blueprint: `caesar-roundtrip --verify` re-serialized while the source buffer was alive, and the wave and group children were reported SKIPPED as permanently opaque. Both are fixed. `Cwav`, `Cwar` and `Cgrp` now have a `Serialize` that rebuilds headers, INFO tables and offsets from typed fields and copies only the payload it cannot know (a wave's DATA bytes, the wave archive's and the group's FILE payload, the group's INFX chunk) from a span the model owns, taken by an explicit `RetainSpans()`. Their `Parse` takes no copy, so the converter's memory is unchanged (`Cbnk` already copied its unread gap runs at parse, before this change). PCM is never re-encoded, so DSP- and IMA-ADPCM waves round-trip as they are; the old reason ("CWAV cannot round-trip its DSP-ADPCM") only ever applied to re-encoding from decoded PCM. `Csar` took the same shape (`Source`, filled by `RetainSpans()`), so its copy-through no longer reads the buffer Parse read.

The harness now poisons before every compare. Each child is parsed over a private copy, the model takes its owned spans, the copy is overwritten with its own complement (so every byte differs), and only then does `Serialize` run; the BCSAR container is the archive buffer itself and goes last. A control serializer that returns its input must match unpoisoned and fail poisoned, and the wrapper refuses any verdict where `poisoned != matched + mismatched`. BCSEQ and BCBNK already read model state only and survived unchanged; BCSAR's old copy-through would not have (restored, it failed 2 of 2). Corpus, 93 archives: BCSEQ 22,420, BCBNK 11,277, BCWAR 10,708, BCWAV 75,840 (every wave in every wave archive), BCGRP 1,259, BCSAR 93, none mismatched, none of these formats skipped, all poisoned. BCWSD is the one format left opaque (CWSD is not parsed, #6). Mutants caught: a wrong `Cwav` loop-start field (1634 of 1634 waves), a live-buffer read in each of the six serializers, and a harness that skips the poison (wrapper exit 2). The converter A/B is unchanged (274,598 files, console identical). Damaged records hold the exit too (#63, #64). A group record must place its file inside its own group, and a wave record inside its wave archive's FILE payload; the walk sums the group offset in 64 bits from the raw word, because `Cgrp` and `Cwar` lift records in 32 bits and a damaged word can wrap back into the container's own header, even onto its own, already-seen offset, where the dedup used to drop it silently. Such a record, a child of unknown magic (none in the corpus), and any span past the archive of any format (a damaged BCWSD used to print DAMAGED and still pass) all exit 2. Checked by hand on copies of KirbTeamClash `Lime.bcsar` with one offset word patched: the first group file at 0xFFFFFF00 (wraps onto unknown magic), at 0x10000000 (past the end), and at 2^32 minus its FILE offset plus 8 (wraps onto the group's own offset), and the first wave of the first wave archive wrapped the same way onto the archive's own offset; all four exit 2. The corpus run is unchanged. Not done: a damaged record's DAMAGED line prints the archive's end as its offset, not the record's, and `--scan-gaps` (advisory) still sums group offsets in 32 bits. Left on the issue: the deep re-layout, where `Csar::Serialize` consumes computed child lengths instead of copying child blobs at their original offsets, and the edit-after-parse guard.
### #23: Battery B in the track map, a title checkpoint on the row, and the profile as data (2026-11-28)

**The count is 23, read off the console.** The music player's list was walked on the console with a screenshot of the highlighted row at each stop, and then again with presses at the harness's own timing (80 ms hold, 300 ms wait, one `input_sequence` call): 22 presses from a freshly opened list landed on "Fight On, Heroes!", 23 on "Find Mii / Dark Room", twice from two fresh opens (the first of those was 22 and then one more press). The list: Entrance 0, Main Theme 1-6 (1-6), ???, Salesbunny, StreetPass Birthdays, VIP Room, Puzzle Swap Title / Collected Pieces / Panel Complete / All Panels Complete (11-14), Find Mii Title 15, Palace Theme, Kidnapped!, Captive Mii, Venture Forth, To Battle Heroes!, Current Results, Fight On Heroes! 22, Dark Room 23, Armored Fiend, Ultimate Ghost. The July note of 22 ("Battery B's track index", earlier in this file) lists the rows without the "???" between Main Theme 6 and Salesbunny; with it the count is 23. Short walks that day moved two rows too far, twice, once in this list and once in the Rosalina root menu (11 presses, cursor on the 13th entry); doubled presses are the suspect and nothing here proves it. So a count is never proof, as the 2026-11-26 wrong-track capture had already shown.

**A title checkpoint, because the count is not proof.** Once the list has scrolled, the highlighted row sits at one fixed place on the top screen, and `RegionMeanVerifier` gained a second predicate, `template`: a PNG the size of the region, with a limit on the mean per-channel absolute difference. `reference/track_find_mii_dark_room.png` is a 190x50 crop of a real frame at `(70, 96)`. Measured on four real frames (Dark Room twice, Fight On, Armored Fiend): the same row twice differs by 0.0, two different rows by 17 to 23, and the limit is 6. The `select-track` checkpoint carries it for Dark Room and runs before the play tap, so one row off stops the path with the track unplayed (`test_a_wrong_row_stops_the_path_before_the_play`, on a real crop of the Fight On row). Entrance, Main Theme 1 and 2 are in the first screen of the list where the highlight is elsewhere and keep the count only. `frame_tool.py` (`regions`, `means`, `crop`) is the re-runnable way to measure a frame or cut a reference; `screens_from_image` splits the 400x480 composite the MCP's `get_screen` saves.

**Is `PLAZA_PROFILE` already the abstraction? Half.** The data was there (tracks, prefix taps, stop tap, loop lengths, touch coordinates), but the path itself, the launch, card clear, view toggle, grid switch and music-player open, was code in `plaza_music_player_path`, so a second title would have needed a second path function. The profile now has `entry_steps` (a plain list of steps, or a callable that gets the profile and the per-call overrides), the track select (`next_track_tap`, `track_checks`) and the play (`play_taps`, `playing_expect`); `plaza_entry_steps` and `track_steps` are the pieces `plaza_music_player_path` is now composed of, so its steps are unchanged (the existing structure test passes untouched). `PROFILES` registers profiles by name and the CLI takes `--profile`, validating `--track` and `--battery` against the chosen one. A toy profile in the tests (fixed entry steps, its own buttons) builds a path, runs it through `navigate` and is selected from the command line. No second real title was added: the file says to add one only when its walk is verified on hardware.

**Also changed.** `tests/conftest.py` and the harness's `n3ds_mcp` bootstrap now look beside every ancestor of the repo root for the `3ds-mcp` checkout: under a git worktree (`caesar/.claude/worktrees/<name>`) the plain acceptance command used to fail at collection.

**Adjacent, found on the way.** The `select-plaza-tile` checkpoint has no predicate (prose only), so the README's "the banner checkpoint is the real guard against a wrong DRIGHT count" is not true today; it proves a frame arrived.

**Verification.** Mutants run against the new tests, each killed: the Dark Room count 23 to 22 (`test_the_dark_room_track_is_in_the_plaza_list_at_23`, `test_a_wrong_row_stops_the_path_before_the_play`); `plaza_path_for_track` dropping the track check (the same two); the template limit never failing (`test_track_row_predicate_tells_dark_room_from_its_neighbours`, `test_template_predicate_reports_a_size_mismatch_and_honours_the_limit`, the wrong-row test); the composite split taking the wrong bottom offset (`test_screens_from_image_splits_the_composite_the_mcp_saves`); the profile ignoring its track checks (`test_a_profile_track_check_becomes_the_select_checkpoint`); the play step placed before the select step (the path-structure, wrong-row and toy-profile tests).

### #47: the HOME start state from the process list, real-frame tests, and a crash we cannot yet explain (2026-11-28)

**The colour check refused a clean console.** The start-state look was the mean colour of the HOME menu's bottom bar (a range measured on a red theme). The console shuffles themes per boot; on the Kirby theme it had on 2026-11-28 the clean bar reads (242, 242, 253) against the range's red, and the suspended bar reads (65, 58, 126): the same predicate would have refused a clean console and could never have been re-measured to a theme-free number. A theme-free frame predicate was not found (the top screen's "Suspended Software" panel sits over whatever the selected tile's banner or the app's frozen screen shows, and the NTR CFW tile's banner is as dark as the panel).

**Rosalina's process list instead.** `RosalinaMenuDriver.list_processes` opens the overlay, seeks "Process list" by name, and pages with DRIGHT (18 rows a page; it wraps to the first page, which is how the read knows it is done), then closes. The rows are `<pid> <name> <start>ms`. Read on the console: 39 processes with nothing suspended (fs, loader, pm, sm, pxi, rosalina, ns, ptm, cfg, gpio, i2c, mcu, pdn, spi, ps, menu, hid, codec, dsp, am, gsp, qtm, camera, csnd, mic, ir, nwm, socket, http, ssl, cecd, friends, ac, boss, act, news, ndm, nim, dlp); with the plaza suspended the same plus `MEET` and an `nfc` helper; after closing the plaza both were gone again, so the helper is not a resident. `SYSTEM_PROCESS_NAMES` is that list, and any other name refuses, naming it; a list that cannot be read refuses too (the next tap is the HOME press that resumes a suspended title). The look is a new kind of step, `NavStep.state_check`, evaluated by the session instead of a frame, so it needs neither the NTR stream nor any screen. The process list shows no title ID, so the allowlist is by name; an unknown system module costs a refused run and a one-line edit.

**Live: the refusal.** With the plaza suspended the harness (`--eye-dir`, no frames needed for this step) refused at `home-ready` in 7 s, naming `MEET (pid 47)` and `nfc (pid 48)`, and the console was left on the HOME menu with the plaza still suspended. The look sends Rosalina-only input (the open chord, whose DDOWN reaches the HOME menu underneath, then DDOWN, A and DRIGHT presses the overlay consumes, then the close pulse); it sent no HOME press and no touch.

**Real-frame tests.** `tests/fixtures/real/` holds crops of real frames at the predicate regions (four name-label crops: title card, announcement card, walkable view, quick plaza; two switch-icons-tab crops: walkable, quick; three track rows), cut with `frame_tool.py`; whole frames show the owner's HOME screen and stay out of the tree. A second frame of the title card and of the walkable view, from another day, cut crops byte-identical to the first (the regions are uniform there), so those duplicates were dropped rather than counted. The tests run the plaza-main and quick-plaza predicates on them (each with at least one accepting and one refusing frame), the clear loop on title card then card then plaza, the quick-plaza start (nothing pressed or touched), and the walkable start (one touch). The process rows in the tests are the real readouts above. The Rosalina overlay fake gained a paged process-list screen.

**Not done: a frame of the "Careful!" modal.** It did not appear in the three fresh launches that finished that day (quick plaza with an announcement card, quick plaza bare, walkable with the title card), so there is nothing to capture; what shows it is unknown. The loop's evidence is stated in the README: every overlay seen dims the top screen at the label, and `enter-quick-plaza` is the second gate.

**Also new: `--eye-dir`.** The console streams to one host port and an MCP session holds it, so a harness run beside an agent had no frames (the 2026-11-26 note on this issue). `DirectoryScreenSource` takes, at each checkpoint, the next PNG that lands in a directory after the checkpoint began (the MCP's `get_screen` saves one per call; `both` is a 400x480 composite, split by `screens_from_image`), and `-v` prints every checkpoint. The whole path then runs as the harness's own code with the session's screen as the only substitute.

**The whole-path run crashed the console, and the cause is not established.** The second run (HOME clean, `navigate --track "Find Mii - Dark Room"`, frames dropped by `get_screen`) got through `home-ready`, the HOME press, 12 DLEFT, 2 DRIGHT and the launching A; the splash was the last frame, 12 s later the console had left the network, and it came back after a restart. The newest Luma dump is `crash_dump_00000006.dmp` (of seven on the card): process `pm`, core 1, a prefetch abort in supervisor mode with the program counter (`0xff41de78`) on the kernel stack of the thread (`sp 0xff41de60`, `lr 0xfff06668`, kernel space). That is a fault in the process manager's kernel context, not in the plaza or the plugin. The dumps before it are older: `MEET` prefetch aborts at `0x07001e30` and `0x07001f38` (the 3GX plugin's mapping), `rosalina` (data abort, address `0x34`, core 1), `3dsx_app`, `menu`, `UNIV Upd`. Nothing in the dump names an input. What this run did that the by-hand launches earlier that day had not: it read the process list twice in a minute (the Luma screen re-reads every process, opening and closing a handle on each, every 50 ms while it is open, and the second read ended in a MENU_CLOSE from that screen like the first), and it pressed HOME at the HOME menu before the prefix. Three earlier by-hand reads that day, each followed by a plaza launch or close, caused nothing. So the process-list read is a suspect only by being new; it was not reproduced and not cleared. Rebooting after the crash was not asked of the console by the agent; the console restarted on its own. To settle it, with the owner present: repeat the read-then-launch sequence by hand (open the list, close, launch) and then the harness's prefix alone without the read.

**Verification.** Mutants run against the new tests, each killed: `unknown_processes` always empty (`test_known_system_modules_cover_a_real_clean_home_menu`, `test_home_check_refuses_a_suspended_plaza_and_names_it`, `test_path_refuses_before_any_navigation_input_when_software_is_suspended`); the process-list read never detecting the wrap (`test_list_processes_reads_every_page_then_closes_the_overlay` and five more); an unreadable list passing (`test_home_check_refuses_when_the_list_cannot_be_read`); `navigate` ignoring a failed state check (that test and the refusal-before-input one); a known module (`mic`) dropped from `SYSTEM_PROCESS_NAMES` (`test_known_system_modules_cover_a_real_clean_home_menu`, `test_home_check_passes_when_nothing_is_suspended`); the directory eye accepting a stale frame (`test_directory_eye_uses_only_a_frame_saved_after_the_grab_began`). That last test was FLAKY at first (2 failures in 12 runs of the fixed code): the eye compared file times with the process clock, which disagree on Windows by tens of milliseconds, so a frame saved a moment before the grab sometimes read as newer. The eye now decides by set difference against a directory snapshot taken when the grab begins, and the test stamps the stale frame an hour in the future and the new one a day in the past; 0 failures in 15 runs after.

### #47, review round 1: a short list, a blind press, and an opt-out (2026-11-28)

Reviewers found two ways the first version could press without evidence, one of them older than the change. Each was shown failing on `cfce184` before it was fixed.

- **A lost page press read as the end of the list.** `list_processes` took "the first pid is not above the last pid read" as the wrap, and `press_and_wait` returns the unchanged screen on a timeout without raising, so one lost DRIGHT ended the read early: with the plaza suspended and the second DRIGHT lost, the read returned 36 of 41 rows, no unknown process, and the check said clear (the reviewer's script; the new tests `test_a_lost_page_press_is_an_unreadable_list_not_a_short_one` for each of the three presses and `test_a_lost_page_press_makes_the_home_check_refuse`, which failed with "DID NOT RAISE" and `assert not True`). Now a DRIGHT that does not move the readout epoch refuses; the wrap must come back to the first pid and only after a short page; pages that go backwards or continue past a short page refuse; a torn snapshot is read again; a truncated or row-overflowed readout and any row that does not parse (the parser is strict for this reader) refuse.
- **A missing frame was answered with presses.** In a closed-loop step a `None` frame (an eye timeout) was verified as "predicate false" and the loop pressed again: nine A presses with no frame ever seen (`test_a_missing_frame_is_an_eye_error_and_presses_nothing`, which saw nine A presses on `cfce184`). This predates the work but became reachable with `--eye-dir`, whose timeout returns None. A missing frame is now an eye error: the checkpoint fails and nothing is pressed.
- **A state check runs before its step's taps** (it ran after them, so a future check-and-act step would have pressed first), and the check stays under the fixed-count `modal_clear_a_presses` override (it needs no eye).
- **An explicit opt-out**, `--no-home-check` / `home_check=False` / `SoundTestProfile.home_check`, default on. The process-list read is the suspected crash trigger; the owner decides whether it stays the default after a supervised repro.
- Wording: the look sends Rosalina-only input and the chord's DDOWN reaches the HOME menu (the README and the first section above said "nothing"/"no D-pad"). Tests that pinned message text, press counts and the track literal were removed or made structural; the deprecated `getdata` calls are gone.

### #47, review round 2: the chord's leaked DDOWN, and a path that cannot run (2026-11-28)

- **The leaked DDOWN was never undone** (found by glm-flash). `home-ready` sends the open chord through the same input client navigation uses, `open()` notes that the chord's DDOWN reaches the app underneath and callers must re-anchor, and the plaza prefix (HOME, 12 DLEFT, 2 DRIGHT) is row-relative: a leak that left the HOME cursor a row down would launch the wrong tile, and the banner checkpoint only proves a frame arrived. The driver now counts the chords it sends and the check ends by sending one compensating DUP per chord, after the overlay has closed, whatever the verdict (a refusal that left the cursor lower would add up over refused runs). The tests count what the SESSION'S shared input client sent in production wiring (the session builds its own driver over its client, the reader is the fake overlay), not the fake overlay's private sink: after a pass, after a refusal, after a failed read, with a lost first chord (two chords sent, two DUPs), and ahead of the path's first HOME press. The assumption underneath, that a DUP is a no-op from the top HOME row, is the owner's account and was not measured; it is in the README with the case that would need a row-absolute prefix. The preflight's volume walk has the same leak and was not changed.
- **A path that cannot run is refused before its first tap.** A `template` hint whose PNG was missing raised FileNotFoundError out of `navigate` mid-path, after earlier steps had pressed; a wrongly sized template was only noticed when compared; an unknown `state_check` name only failed when reached. `navigate` now pre-flights the whole path (closed-loop predicates, every template loaded through the same function the verifier uses and checked against its region, every state-check name) and raises ValueError naming the step before any input.
- Failing first on `5709517`: the three re-anchor tests (no DUP among the shared client's presses), the missing-template test (FileNotFoundError, after the first tap had pressed), the wrong-size test (did not raise), the unknown-state-check test (the first step had pressed). The test that loads every committed plaza template through the pre-flight is a guard and could not fail first (the function it calls did not exist).
- Mutants run against the new tests, each killed: the check never re-anchoring (the pass, refusal, lost-chord and path-order tests); one DUP whatever the number of chords (`test_every_chord_sent_is_undone_even_when_the_first_was_lost`); a re-anchor only after a pass (`test_a_refused_or_failed_home_check_undoes_it_too`); the pre-flight skipping state-check names (`test_an_unknown_state_check_is_refused_before_any_input`); skipping every template (the missing-file and wrong-size tests); skipping the size check (the wrong-size test); the driver not counting a re-sent chord (the lost-chord test).
- The real-frame fixture set had byte-identical duplicate pairs (the second title-card, walkable-view name-label and walkable tab crops, cut from frames of another day, equal the first: the regions are uniform there). The duplicates were dropped and the counts corrected; each predicate test keeps at least one accepting and one refusing distinct frame (name label: walkable and quick accept, title card and announcement card refuse; tab: quick accepts, walkable refuses).

### #47, review round 3: the preflight's leaked DDOWN, a skipped page, zombies (2026-11-28)

Two outside reviewers and an internal one went over `319c27b`. Every item below was shown failing on that commit's production code (the new tests were run against it unchanged) before it was fixed. Nothing here has run on the console: the offline fakes are the only evidence, and the README now says so.

- **The preflight's volume walk leaked the same DDOWN and never undid it** (both outside reviewers). The walk opens the same chord over the same HOME menu, so `preflight` then `navigate` started the row-relative plaza prefix one row low whenever the home check was off (or whenever the chord's DDOWN landed, with it on, since only the look re-anchored). One shared helper, `ConsoleCaptureSession._undo_overlay_leak`, now wraps both round-trips: one compensating DUP per chord the driver sent, after the overlay has closed, on every exit. Failing first: `test_the_preflight_volume_walk_undoes_the_chords_leaked_ddown_too` (no DUP among the shared client's presses), `test_a_failed_volume_walk_undoes_the_leak_too`, `test_preflight_then_navigate_re_anchors_before_the_prefix` (no DUP before the HOME press). The stale comments that called the leak harmless on HOME, or re-anchored by the DLEFT saturation (which only fixes the column), are rewritten in the module header, `list_processes` and `reapply_rosalina_volume`.
- **A skipped page could read as a clean list.** A DRIGHT that lands twice skips a page; the order check (`<=`) lets a later page through, and a short last page then ends the read as an ordinary wrap with the title never seen. What the readout offers, read from the fork's `process_list.c` and 3ds-mcp's patch 0012: no page indicator (the screen draws a title, the rows, and the IP while the GDB server runs), and an epoch that is bumped per glyph drawn on a screen that redraws only on a key press or a process change, so it says "the press did something", not how many presses landed. The detector that costs no read is the pids themselves: they only increase down the list, so a skipped full page leaves a gap of at least 19, and a page that starts more than 18 pids after the last one read refuses. A skipped page that is the last one wraps and already refused as "first page after a full page". Residual risk, stated in the README: it holds while the pids really increase and are not already far apart at a page boundary (0..38 with nothing between on the one console read). Failing first: `test_a_doubled_page_press_that_skips_a_page_is_not_a_clean_list` (a four-page list with a title on the second page: the read came back clean).
- **A driver that cannot be built escaped `navigate()` as a raw exception** (a regression from round 1, which moved the construction out of the try). With no console IP the home check now answers "could not tell", a failed checkpoint before any input. Failing first: `test_a_driver_that_cannot_be_built_refuses_the_path_before_any_input` (RuntimeError out of `navigate`).
- **After a torn re-read the next press was measured from the wrong epoch.** `_read_process_page` returned only the rows, so `list_processes` kept the torn screen and its older epoch; a lost DRIGHT then looked like it had moved the screen. It now returns the screen it read. Failing first: `test_a_lost_press_after_a_torn_reread_is_still_a_lost_press` (the read returned instead of refusing).
- **A `Zombie` row refused the whole check.** Luma prints `Zombie` where the start time goes for an exited process; the strict parser took it for garbage. The row now parses (`ProcessRow.started_ms` is None) and is a process like any other: its name is still tested against `SYSTEM_PROCESS_NAMES`, so a zombie of an unknown name still refuses by name (a refusal costs one opt-out; letting an unknown process through costs a resumed title). Failing first: `test_a_zombie_row_is_a_process_not_an_unreadable_list` (ValueError on the row).
- **The pre-flight now also refuses an unknown `NavStep.source`** (it failed only when reached, after earlier steps had pressed) and **a step carrying both a `state_check` and an `expect`** (navigate ran the check and skipped the frame without a word; rejected rather than run both, because a state-check step has no frame by design). Failing first: `test_an_unknown_screen_source_is_refused_before_any_input`, `test_a_step_with_a_state_check_and_a_frame_expectation_is_refused` (neither raised).
- The refusal for a list that returns to its first page after a full page now says that a count that is an exact multiple of 18 looks the same as a screen that never moved, and names `--no-home-check`. No logic change.
- Tests: the assertions of the two home-check tests that used `all(...)` over the sink log (true with no presses at all) now also require the re-anchor press to exist; the tests that pinned the literal step names `home-ready` and `clear-modals` look the step up by its state-check identity or by the step object instead.
- **A candidate cause for the 2026-11-28 crash, found outside this repo.** The process-list row formatter in the fork (`sysmodules/rosalina/source/menus/process_list.c` line 97, upstream Luma code) `sprintf`s `"%lums"` plus 15 spaces and a newline into a 24-byte stack buffer: `digits + 19` bytes with the NUL, so a start time of six or more digits overflows it and `MEET`'s eight digits write three bytes past the end. Every list read draws such rows. The dump names `pm`, not `rosalina`, so this is a candidate, not a verdict; it is in the README's crash note.
- README: the how-to and limits stay in it (the start-state contract is rewritten to say what the look sends, including the DUP, what is unmeasured, and that nothing since `cfce184` has run on hardware); the rationale and dated narrative (the colour check that refused a clean console, why a compensating DUP and not a row-absolute prefix, why the read is paranoid about being short) live in the three #47 sections above. The "three track rows" fixture count was wrong (two crops are in `tests/fixtures/real/`; Dark Room's own crop is the `reference/` template).
- Mutants run against the new tests, each killed: the gap check off (`test_a_doubled_page_press_that_skips_a_page_is_not_a_clean_list`); the next press measured from the torn screen (`test_a_lost_press_after_a_torn_reread_is_still_a_lost_press`); the parser not knowing `Zombie` (`test_a_zombie_row_is_a_process_not_an_unreadable_list`); a state check allowed beside an expectation (`test_a_step_with_a_state_check_and_a_frame_expectation_is_refused`); an unknown source allowed (`test_an_unknown_screen_source_is_refused_before_any_input`); the driver built outside the try (`test_a_driver_that_cannot_be_built_refuses_the_path_before_any_input`); the volume walk not wrapped (the three preflight re-anchor tests); the volume walk re-anchored only on success (`test_a_failed_volume_walk_undoes_the_leak_too`); one DUP whatever the number of chords (`test_every_chord_sent_is_undone_even_when_the_first_was_lost`).
- Adjacent, not changed: the strict parser refuses the checkbox column Luma prints while its GDB server runs (`( ) `, `(x) `, `(A) `, `(W) `) and a release build's rows with no start time; both are refusals, never a false clear, and neither is on the owner's console in normal use. A re-anchor `DUP` that itself fails to send (a dead input client) escapes as an exception rather than a refusal.

### #51 stage 1c: a zero-length note lasts as long as its sound (2026-11-29)

With note-wait on, the console holds a track at a note of length 0 until that note's sound ends; the converter wrote such a note with no length and moved straight on. It now asks the player's own voice model. `src/VoiceModel.hpp` (caesar_core) declares the model, a per-archive set and a factory; `caesar.cpp` installs `play::voiceModelFactory()`, so `caesar` links `caesar_play`, while a consumer of caesar_core alone installs nothing, passes no binding and is told nothing. `play::borrowArchive` borrows the converter's parsed archive and wave archives and parses banks on demand into a private context, failures cached and output streams silenced and restored. The player's phase A moved into a `Sequencer` class with a tick clock (render output bit-identical: trace A/B 93 of 93 archives identical). Only a sequence that runs a zero-length note reruns both VM passes with parking (`SeqVm::trackParked`), each on a fresh model; the model rides along with the converter's VM, so tracks park and resume on the player's ticks. Rules settled where the brief was silent: same-key zero-length notes overlap to their shared release, as the player's gates do; a note with no wave ends at its release, else after one tick; a note with no sound scheduled (muted track, velocity outside 1-127, a tie retune) gets one tick; a held tie never released closes at the last tick, at least four beats in; the model ignores the 24-voice pool's steals; it runs up to an hour or 2^24 ticks. Verification: `zero_length_check.py` 4 of 4 (0 of 4 on the stage-1b exe); corpus A/B 13,255 `.mid` changed, 0 other files, stdout identical, stderr in 47 archives, and the changed set is exactly the set of sequences that ran a zero-length note (a flagged build matched it file for file); classes: 12,580 files with a zero-length note given a length, 690 held sounds now written, 50 tie segments given a length, 108 with notes moved later behind a parked note, 4 with tracks opened later, 402 with notes no longer reached (track parked for good). 48 sequences lose existing warnings and none gain any, all from commands a parked track no longer reaches. `mid_trace_compare` against the player: differs 394 to 3, missing 13 to 0, shifted 2 to 0, fewer 1 to 0, match 30,644 to 31,035 (the remaining 3 differs predate this: two Torte sequences whose notes the player drops, one tie segment at its retuned key). New notices: 898 sounds held until the game stops them (37 archives), 439 zero-length notes whose wave is not in the archive, 6,075 of unknown length (banks outside the archive, 7 archives). Gate: diag, play, console and roundtrip nets pass; ab-verify differs by exactly the set above. Left: the 6,075 notes in external-bank sequences (external `.bcgrp` loading); niji SEQ_1382, a runaway conditional loop, now stops at the clock bound instead of the revisit budget.

### #42 item B: the bank-to-wave-archive lookup (2026-11-28)

A bank's CWAV table stores a wave-archive index (the engine's item id with the type byte removed). `Cbnk::Export` (both walks) and the player's `findWarByPosition` advanced a file-id-ordered map by it, assuming file-id order equals the INFO wave-archive record order. Census, run twice. (1) `caesar-play --zones` over the 93 archives: 93 of 93 match the record order, map size equals record count everywhere (11,301 records, 819 external, no duplicate file id). (2) An instrumented scratch converter (not committed) resolving every sample reference of every bank three ways, rank walk, record position and file id: 41,091 references in 85 archives (31,777 in INFO-table banks, 9,314 in group-resident banks of 12 archives; the other 8 archives have no bank that reaches the exporter). Rank and record position name the same map key in all 41,091; no index is past the record table; group-resident wave archives add no key no record names; reading the index as a file id finds 0 of 41,091 (record id differs from index in every reference). Verdict: the index is a record position (the same item-id scheme as the CSEQ bank index, which `Csar` already checks against `CbnkRecords`); the old walk was right only because the two orders coincide in this data, and would break on out-of-order file ids, duplicate ids or a group-resident wave archive with no record. Change: `WarTable` (live archives by file id plus `RecordIds`, filled by `Csar::Parse`) with `Find(index)` as the single lookup for both exporter walks and the player; `Cbnk::Parse` rejects a non-sentinel sample whose index is past the table (a bank with no archive behind it, as in the round-trip tool, is unchecked). A bank patched to index 0xFFFF fails at parse naming offset 0x880 where the old build threw at export; a sentinel sample with a garbage archive word is still accepted. Verified: ab-verify 93 archives / 274,598 files byte-identical with identical console output; `--zones` rows identical over the corpus; gate full pass. Left open: item A (the 0x6001 quartet). Merged after #51 stage 1c with a guard on the instrument walk's lookup (it read the result unchecked), `caesar-play` now refusing a bank with an out-of-range index where it used to silence the zone, and a diag-smoke fixture (`bank-war-index-past-table`) that wants the parse-time error.

### #61: the two sequences silent in the .mid but playing in caesar-play were the #51 tie case (2026-11-29)

**Closed with no code change; stage 1c of #51 had already fixed them.** The #35 census listed Ibiza_Sound `SEQ_SE_NINJA_KAGEBASHIRI` and JokerSound `NA_SE_EN_STALKIDS_HEADACHE` as converting to a `.mid` with no note-on while `caesar-play --trace` fires one note each, under "a different bank id". Both sides run the same entry: the converter and the player read the same `CseqRecords` entry (`StartOffset`, `BankIndex`).

- **Ibiza:** record 113 at INFO 0x1AACC, `StartOffset` 0, `BankIndex` 0 = BANK_Main, item id 0x293 = 659 (the trace's `bank_id`). Entry `81 15 c8 01 d4 00 48 7f 00 fc ff ff`: program 21, tie on, an endless loop of note 72 vel 127 length 0.
- **Joker:** record 1836 at INFO 0x63D5C, `StartOffset` 0x5167, `BankIndex` 4 = BANK_ENEMY, item id 0x24 = 36. Entry `81 7e c8 01 0f 00 1a 0f 5a 00 ff`: program 126, tie on, a silent 26-tick note, then note 15 vel 90 length 0, then Fin.

The trace's `bank_id` is the bank's item id; the converter's folder is its symbol name. The numbers differed, the bank did not. At 10b88e4 the converter closed a tie region on the tick it opened, and `closeTie` skips regions with `end <= start`, so no note-on was written. Stage 1c gives the zero-length note the player's length: Ibiza now 72 vel 127, ticks 0-192 (the four-beat rule for a looped wave nothing releases); Joker now 15 vel 90, ticks 26-96 (the player's 0.7284 s gate).

`mid_trace_compare`, stage-1b converter vs current player: both `missing`, plus 7 more Joker sequences with the same signature (9 in the two archives; the census listed 2). Current converter: both `match`, nothing missing (Ibiza 844 match / 2 more, Joker 2381 match / 251 more).

Added `zero_length_check.py` cases e (tie on, zero-length note on a one-shot, then Fin; length checked against the player's own gate) and f (tie on, zero-length note on a looped wave in an endless loop, the Ibiza shape). Cases a-d never turned tie on. Current build: 6 of 6 pass; stage-1b converter: 0 of 6, e and f as `missing`.

### #4: 0xB6 bank select indexes the sound's own bank slots (2026-11-29)

Session 6 of the disassembly (NW4C-disasm-handoff) settled that the `0xB6` argument is a slot of the bank list in the sound's INFO record, 0 being the primary bank, not an index into the archive's bank table. caesar read only slot 0 and used the argument as an archive index, so `0xB6 0` sent a track to archive bank 0 and a higher argument reached an unrelated bank.

`Csar::Parse` now reads the whole counted slot table, which sits behind a fixed reference (0x100, 0x18, always) at the head of the bank-reference tail, into `CsarCseq::BankSlots`; `BankIndex` stays slot 0. INFO census over all 49,351 internal sequence records in the 93 archives: counts 1/2/3/4 = 45,921 / 2,653 / 623 / 154, never 0 or above 4. 67 slots (slot 1+, only in Torte, JokerSound and GreenCube) hold `0xFFFFFFFF`; slot 0 is never empty; 112 records list the same bank twice. A count of 0 reads as 1 (synthetic fixtures), above 4 clamps with a Warning that never fires, a slot id past the bank table becomes `NoBankSlot`. MeetSound, where the disassembled build caps stored slots at 2, declares at most 2, so honouring up to 4 never conflicts with a measured cap; other titles' caps are unverified.

The player keeps a slot per track (default 0, raw `arg & 0xFF`; reset on first open, kept on re-open, as before) and resolves it at note-on; a slot past the count or empty drops the note (`bank-slot-empty`), as the engine's NULL bank does. The converter's voice model (zero-length-note measurement) takes the same list through `SeqVoiceModels::make` / `SeqVoiceBinding`.

Execution census (`caesar-play --trace`, 93 archives): 2,768 sequences execute a `0xB6`, arguments only 0-3 (4,065 / 3,816 / 1,094 / 196 executions) - the maximum matches the 4-slot maximum. Three groups change: 2,232 with 2+ slots and argument 1+; 49 with one slot and argument 1+ (engine drops); 858 running `0xB6 0` with a primary bank other than archive bank 0.

Trace A/B (old vs new `caesar-play --trace`, 45,150 sequences): 2,159 change in 35 archives, every one executing a `0xB6`; nothing else changes in rows, exit codes or messages. 12 predicted sequences did not change (checked one: no note follows its select). 51 sequences now drop 189 of 625 notes on an empty slot; only 2 lose every note, both named DUMMY.

Converter: ab-verify changed 269 `.mid` in 11 archives, all in sequences that execute a `0xB6` and whose trace changed; 0 `.sf2` or other files; stdout identical; stderr in 14 archives, notice counts only. `mid_trace_compare` over the 35 archives: no new `differs` (5 `match`->`more`, a track parked on a held looped sound as documented; 2 `more`->`match`). Render goldens: only `bank-blackboard` moved (4 of 122 notes, track 4's `0xB6 0`, now stay on the sound's primary bank 2), re-pinned. `zero_length_check.py` cases g and h (renamed from the implementer's e/f on merge after #61 took those letters) use a three-bank archive with a two-slot sound; both fail on the previous build, and two mutants (slot past count falls back to 0; slot ids read a word late) are caught.

Left: a `.mid` cannot switch banks (#66); drum kits off channel 9 (#65); a count word larger than the record's slot words reads up to 12 bytes of the next INFO subtable as slots (bounds-checked, accepted only if it happens to be a valid bank index; never seen on the corpus); records sharing one `.bcseq` entry export the same `.mid`, so the zero-length measurement follows whichever exported last (pre-existing for `BankIndex`).

### #59: loose child files are accepted as input (2026-11-29)

caesar required a CSAR at offset 0, so a loose `.bcwav` failed with "EXPECTED 0x43534152 INSTEAD GOT 0x43574156". That left the codec-3 decoder (#5) out of the command line's reach: all 53 IMA-ADPCM waves of the corpus are loose `.imaadpcm.bcwav` files. main now reads a file's first four bytes (never its name) and routes a CWAV, CWAR, CBNK, CSEQ or CGRP to `ExtractChild` (`src/Standalone.cpp`); anything else takes the archive path unchanged, so an unreadable, empty or bad-magic file reports exactly as before.

**Outputs.** A wave writes `<name>.wav`; a sequence `<name>.mid` from the top of its data with no bank binding (what `Cgrp::Export` does for a group-resident sequence); a wave archive a folder `<name>/` of `N.bcwav` + `N.wav`; a group a folder laid out as inside an archive; a bank `<name>.sf2` only if it names no sample. A bank's samples are indices into the owning archive's wave-archive table, which a loose file lacks; guessing one would write a SoundFont of the wrong samples, so a sample-naming bank is refused (one `MESSAGE`, exit 1). In a loose group such banks are dumped as `.bcbnk`, parsed, and reported in the default notice (`Cgrp::Standalone`, off on every archive path); sample-free banks convert (`Cbnk::NamedSampleCount`). No `.log` for a loose file.

**IMA against vgmstream.** All 53 loose IMA waves equal `vgmstream-cli -i` r2023 (WinGet; the r1810 copy on disk disagrees from the first sample) in channels, rate and PCM. diag-smoke `standalone-cwav-ima` converts a synthetic 406-code wave against a vgmstream-r2023 literal that equals a textbook decoder; the codes visit all 89 step sizes, every index adjustment and both predictor rails (a first, shorter fixture missed step[44]+1: a predictor on a rail hides a one-count difference). Eleven decoder mutants (five step-table entries, nibble order, two index adjustments, predictor clamp, the `step>>3` term, the starting index) each fail only that fixture.

**Corpus census** (1,236,376 files scanned; 35,836 begin with a child magic): CWAV 13,749/13,749, CWAR 3,063/3,063, CSEQ 14,966/14,966 converted; CBNK 44 converted, 3,455 refused; CGRP 506 converted, 53 refused, all in `MKart7/Sound/extData`, where the header length word exceeds the file by 20 (30 files) or 4 (23 files) bytes and `Cgrp::Parse`'s existing assert rejects them. Loose waves and wave archives dumped from `3DSNand/Main.bcsar` convert byte-identically to the archive's own output.

**Never overwrite an input (three review rounds plus an orchestrator fix).** The input is read into memory first, so a write over it reports success and destroys the file. Round 1 (Haiku `reviewer`): a loose wave archive or group extracted with `-o` over its own folder overwrote the input, and two loose `0.bcwav` from different folders silently replaced each other's `out/0.wav`. The fix is a run-wide `OutputClaims`: every input is registered before any conversion, each loose output file or folder is claimed just before it is written, and a refusal is that input's failure (one `refusing to write ...` line, later inputs still run, exit 1). Round 2: the registry compared spellings only, so a hard link (and case-insensitive APFS) slipped through, and an archive could still extract over a loose input lying in its folder; fixed by an identity check (`std::filesystem::equivalent` against inputs of the same size and mtime) and by an archive claiming its whole output folder (`Csar::OutputFolder`). Round 3 found that claim refused an archive re-extracted into the folder it lies in, a run that worked before. The orchestrator made the archive its folder's owner (it does not count against the inside rule when it lies directly in it) and claimed its `.log` as a file; the final review (glm-flash, deepseek-flash, Haiku) showed the premise "writes only its `.log` beside itself" was false (groups' `.bcgrp` dumps and their `.bcseq`/`.mid`, and a nameless child's dump, also land directly in the folder, so `out/G/G.bcgrp` with CSAR magic and a group named G would be truncated) and that the exemption keyed on the spelled parent let a symlinked archive defeat the count. The exemption now needs the owner's canonical key directly in the folder and a `.bcsar` extension read from that key, which no file an archive writes there carries (a child folder named from a symbol "x.bcsar" can, but creating it on top of the input fails loudly and writes nothing over it); a fixture pins that a second input beside the archive still refuses. The same review found that a duplicate key skipped identity registration; every input now registers its identity, and a duplicate key skips the folder count only when it is the same file. Loose wave archives and groups get no exemption, because their wave and copy names can equal an input's. Every refusal case has a diag-smoke fixture that fails on the binary before its fix (diag-smoke 50/50 on the merged build). Policy, stated in the code and CHANGELOG: a folder is refused when any input lies anywhere inside it, even one no output name could collide with; two same-named archives under `-o`, or one archive named twice, now refuse the second instead of merging. A hard link planted inside an archive's own folder is not detected (an archive's files are not claimed one by one).

**Nets.** ab-verify against 24827be: 93 archives, 274,598 files a side, byte-identical, console identical (re-run after round 3). diag-goldens 18/18 (including `multi-bleed`, two archives in one run), play-goldens 10/10, console-tolerance pass, roundtrip-verify 121,597 matched.

Left: a loose multi-entry `.bcseq` converts only its first entry; loose banks need a way to pass their wave archives; the 53 MKart7 `extData` groups (probably the CSAR's external-group references) fail the length assert; the usage text does not mention loose files because diag-goldens pins it.

### #6: wave sounds (CWSD) are converted, and BCWSD round-trips (2026-11-29)

Most sound effects live in `.bcwsd` files, which caesar skipped with a notice (38,581 blocks corpus-wide) and the round-trip tool counted as skipped (1,166). New `Cwsd` class (`src/Cwsd.cpp`): Parse builds the model, Export writes one `.wav` per wave sound, Serialize rebuilds the file byte-exactly with any unread byte kept as a gap span.

**Format, settled on the corpus** (1,166 of 1,166 files parse).
- Header 0x20 bytes: `CWSD`, BOM `FF FE`, header size 0x20, version (0x01000000 in 350 files, 0x01000100 in 816), file size, one block. The only block is 0x6800 INFO.
- INFO: two refs relative to the body. 0x0100 is the wave-id table: u32 count, then {item id, wave index}; all 37,215 ids are type 5 (`0x05000000 | wave-archive record position`), resolved through `WarTable::Find` like a bank's. 0x0101 is the wave sound table.
- Wave sound item 0x4900: refs to info 0x4901, a track table, a note table. Info flags: 0x1 pan word (YY pan, 0x40 centre; XX surround), 0x2 f32 pitch, 0x4 biquad word (ZZ = low-pass, 0x40 none), 0x100 offset to 4 send bytes [main, fx1, fx2, fx3], 0x200 self-relative ref to 5 ADSHR bytes (order by analogy with CBNK; only the fifth varies, so it is release). Seen: 0x307 (27,592), 0x303 (10,347), 0x103 (36). Sends 127,2,0,0 in 37,689 of 37,975.
- Track 0x4903 -> event table 0x4904 -> 12-byte events (f32 position, f32 length, u32 note index) + 4 zero bytes. Note 0x4902: s32 wave index, u32 flags, optional fields in bit order (0x1 key, 0x2 volume, 0x4 pan, 0x8 f32 pitch, 0x200 ADSHR).
- Every one of the 37,975 corpus items has 1 track, 1 event at 0.0 / 0.0, 1 note with flags 0; the note-level fields and event timing are never exercised and are checked only by round-trip (fixture `direct-wsd-note-fields-roundtrip`).
- CSAR sound record 0x2202: detail +0 is the wave sound ITEM index (not a wave index), settled three ways: all 36,113 embedded records index below the file's item count; each of 1,034 files' records cover items 0..N-1 exactly once; 344 records index at or above the wave-id count. Detail +4 always 1; +8 flags 0x1 (27,950) or 0x101 (10,473).

**Rendering.** Pitch scales the sample rate exactly (no resampling). Note volume through the engine's decibel-square table, shared with the player (`src/EngineLaws.hpp`, extracted from `src/play/Dsp.cpp`; render goldens byte-identical). Pan: a centred byte (64) or a byte past 127 leaves the wave untouched, mono at full level; any other byte applies the player's constant-power curve (byte 0 hard left), about 0.70 per side near centre, so a centred sound is ~3 dB hotter than its off-centre neighbours and than the player's own mix (a deliberate export choice, stated in the CHANGELOG). Effect sends, low-pass, envelope and the sound record's own volume byte are not applied.

**Placement and resolution.** `<archive>/WSD_<file id>/WSD_<id>.bcwsd` plus `<sound symbol>.wav`. A group's CWSD files are converted at the end of that group's walk against its own wave archives; a wave sound its table cannot resolve waits for `CwsdSet::Finish` and resolves against the finished table, as do the archive's own files. The same physical file is converted once; byte-identical copies in different places resolve against different tables and get their own folders (`WSD_<id>_2`, ...). Census: no wave-archive file id is stored with differing bytes anywhere in the corpus, so 0 of 37,975 wave sounds depend on which group's copy they see; the group-local rule is for correctness, guarded by `group-wsd-own-war` (fails on round 1).

**One file's trouble is a notice.** A refused or unreadable file keeps its raw `.bcwsd` and writes no wave sounds; a record naming a non-CWSD file, a file running past its archive or group, and a wave whose rate cannot fit a WAV header are skipped; the archive's exit is unchanged (none occurs in the corpus). Five fixtures pin it (exit 0, the other outputs written).

**Review rounds.** Round 1 (Haiku FAIL): a damaged CWSD failed the whole archive; deferred jobs rendered against the last group's copy of a wave archive; the pan law clipped `sqrt(2)*cos` and was not the player's; glm-flash added the volume law. Round 2 (Haiku FAIL): archive-plus-group copies written twice against comments saying once (kept, comments fixed); the 3 dB centre step undisclosed; a group's CWSD could no longer reach a later group's wave archive (deferred to `Finish`). Round 3 (Haiku FAIL, adjudicated by the orchestrator): a wave whose own rate cannot be written also tripped the pitch notice; fixed by testing the wave's own rate first. deepseek-flash on round 3 (medium): the deferral also caught a wave sound whose group holds the wave archive but not the referenced wave (index past the archive, or an empty wave), which then rendered a later group's wave under the same file id without a notice; the orchestrator now defers only an ABSENT wave archive and reports the rest at once. Declined: running `Finish` when a later group fails (the archive fails loudly anyway); the five failure fixtures' `\S` markers (their files/absent checks prove the behaviour).

**Nets.** roundtrip-verify: BCWSD 1,166 matched, 0 mismatched, 1,166 poisoned (byte-flip caught). ab-verify against 24827be: 39,141 files added (37,975 `.wav` + 1,166 `.bcwsd`), 0 changed, 0 removed; stdout gains one echo per new file; stderr loses the CWSD-skipped notice and gains written-dry 37,975, files-not-embedded 511, low-pass 55. Five mutants (pitch word written as 0, gap overlay removed, note key/volume swapped, Serialize reading the live buffer, plus the control) each caught by the corpus or a fixture. diag-goldens recaptured for `w-dlplay` and `multi-bleed`, whose CWSD skip warnings became output lines.

Left: event timing, extra events, note and surround pan, sends, filter and envelope are not rendered (every corpus item is one note at time 0); the sound record's volume byte is left to the player; WSDSET sound-group folders are not used for naming.

### #67: a loose multi-entry `.bcseq` writes one `.mid` per label (2026-11-29)

A loose `.bcseq` converted from offset 0 only, but most are shared banks whose entries start at offsets an archive's INFO record carries. The file's own LABL section names the same entry points, as DATA+8-relative targets, the unit `Cseq::Export`'s `startOffset` and command map use (`Cseq::Parse` stores the raw target). `ExtractChild` now claims a `<stem>/` folder and exports each distinct label target into `<label>.mid` (`TypedName(label, "SEQ")`; the first label in file order names a shared target; safe names that collide, case folded on every platform as a wave sound's are, get `_2`, `_3`). A file with no labels keeps `<stem>.mid`. `Cseq::Export` takes an optional output path; it reads only model state, so one Parse feeds every entry. `CseqMidiSink::write` now throws when `smfWriteFile` fails (a label can name an over-long file; a Windows device name such as `NUL` still opens and is not caught), as `WriteWav` does. An empty label falls back to its index. This closes the first item of #59's "Left" list.

**Evidence.** A real three-label bank (`IRON15_sound/BANK_SE_MYCASTLE/SE_MYCASTLE_COWS_LV1.bcseq`) converted loose: each label's `.mid` has the same note-on schedule as the archive's conversion of that entry (the bytes differ only where the archive's bank binding measures zero-length notes). diag-smoke 70/70: `standalone-cseq` (one label, now under the folder) and `standalone-cseq-two-entries` fail on 7bab784; `standalone-cseq-case-collision` (labels "Main"/"main") fails on the first patch (on Windows and macOS it wrote `Main.mid` and then refused the second name as an earlier write; elsewhere `main_2.mid` is simply missing); `standalone-cseq-label-refused` (a 300-character label) exits 0 with no `.mid` on the first patch and now fails loudly; `standalone-cseq-no-labels` is the unchanged control. ab-verify byte-identical for archives.

### #65: drum kits are reachable from any channel (2026-11-29)

A kit (instrument type 0x6002) was written to SF2 bank 128 + index/128 only, while a 0x81 program change emits CC0 = index/128 and program index%128 on the track's channel. Off channel 9 the preset (index/128, index%128) did not exist, and FluidSynth 2.1 substituted instrument 0 (bank 0, program 0). FluidSynth's source and renders on a synthetic bank (a melodic instrument and a 128-key kit, caesar's own SF2 patched into each layout, rendered in the gm, gs, xg and mma bank-select modes) settled the design. Option A (reach bank 128 from the .mid) cannot be done: CC0 is seven bits, FluidSynth ignores it on channel 9 and forces bank 128 there, and the only encodings that reach 128 are xg-mode drum MSBs or mma-mode MSB 1/LSB 0, neither the default. Option B alone (move the kit to melodic space) breaks channel 9, which forces bank 128 and finds nothing. The fix is both: `Cbnk::Export` writes a kit at (index/128, index%128), reached from any channel, and keeps the bank-128 preset for a drum channel. Renders then pick the kit from channel 3 and channel 9 in every mode on 2.1.2 and 2.1.4. The melodic twin cannot collide: that address is the kit's own instrument index.

**Evidence.** Corpus (`tools/play-compare/kit_census.py`): 5,014 kit program changes off channel 9, none reaching a preset before and all after (246 at index 128+); 26 on channel 9 reach the kit through bank 128 before and after. `mgSht.bcsar` under FluidSynth 2.1.4: 23 of 23 kit program changes substituted before, 0 after. ab-verify: 228 of 10,577 `.sf2` change (exactly the files with a bank 128+ preset), 287 melodic twins added, no other chunk differs, no `.mid` or other file, stdout and stderr identical. mid_trace_compare on the 31 changed archives is byte-identical. diag-smoke `kit-program-change-off-the-drum-channel` fails on the previous build; three mutants of its output SF2 are each caught.

Left: FluidSynth 2.1 ignores the GS rhythm-off SysEx the saturated-16-track case relies on (its changelog gives 2.2, untested), so a melodic track 9 in those sequences still plays as drums there; a kit at index 128+ on channel 9 is reachable only by a player that honours CC0 there; caesar's phdr list is not sorted by (bank, program) (pre-existing; players look up by address).

### #60: the silent .mid are empty by authoring, trigger-gated, random, or an unmeasurable held tie (2026-11-29)

**Closed with no code change.** On master 7bab784 the 93 archives give 45,019 `.mid`, 1,432 with no note-on (974 with no channel events, 458 with channel events but no note); Kid Icarus `us/02.snd` gives 318 and 86. The 11 fewer than the #35 census all came from stage 1c and none is new. Classification used a scratch classifier (never in the tree; it needs hooks inside `SeqVm`) that reran `SeqVm` under the exporter policy and searched, per silent sequence, for an assignment of its unknown inputs (variables read before any write, randvar results, Rnd-prefixed variable operands, game-writable variables) under which a note of velocity 1-127 executes; winners were minimised. The instrumented converter's 45,337 `.mid` were byte-identical to the clean build's by sha1.

- **Empty by authoring: 992.** 635 are a lone `fin`, 338 set parameters and then `fin`, 11 write a variable and then `fin`, 6 are note-less loops, 2 open tracks that hold no note. No silent sequence has notes only on tracks outside its allocation mask, and none has only silent-velocity notes.
- **Game variable: 283.** 281 read a never-written variable, 252 of them the GardenSound HNW family waiting on v10=1. 2 are `SE_TV_05_BG` in both GardenSound copies, which write v1 and v2 to 0 and then poll them. Seed list posted on #1.
- **Random: 64, plus the 86 Kid Icarus ones.** 60 are randvar-gated; 4 are Rnd-prefixed operands where the midpoint of 0..1 is 0 and takes the `fin`.
- **Game variable and random together: 10.**
- **Held tie of unknown length: 83** (ctr_dash 81, FloSnd 2). The bank lives outside the archive (#7), so the voice model cannot measure the note and `closeTie` drops the zero-span region, though the notice says "written with length 0". Filed as #69 (blocked by #7).
- **Correction to #35:** of the 274 randvar-executing files, 60 are decided by the randvar, 10 by a game variable and a randvar together, and 204 by a game variable alone (nearly all GardenSound), so "explained by randvar" was overstated there.

### #37: bank, wave-archive and group output names (2026-11-29)

**Problem.** Folder and file names for wave archives, banks and groups came from the INFO symbol alone, through `TypedName`. Two records of one symbol, or two differing only in case, wrote into one folder or one `.bcgrp`, and the later ones overwrote the earlier ones' `.bcwar`, `.wav`, `.bcbnk`, `.sf2` and `.bcgrp`; the same names reached group-resident files through the id-to-name table. `TypedName` passed `.` and `..` through (a `..` symbol sent the dump above the archive's folder), an empty symbol dropped a bank's files loose in the archive folder, and a Windows device name or a trailing dot or space stopped the run on a stream error or landed under another name. The #59 review raised the `..` case.

**Census first.** A throwaway instrumented build printed every INFO record's id, raw symbol and `TypedName`, and every group-resident file's resolved name, over the 93 archives (11,301 wave archives, 10,841 banks, 1,313 groups, 95,523 sequence-type records, 7,188 group-resident files; 126,166 records). Collisions: none of any same kind, none between a wave-archive and a bank folder, none against a `WSD_<id>` folder. Unsafe symbols: none (longest 53 bytes). One case-only pair in Jack.bcsar is a wave sound against a sequence, which write to different folders. So the fix is a defence for crafted or future archives.

**Fix.** `TypedName` never returns an empty name, `.`/`..`, trailing dots or spaces (replaced by `_`, since `_..` would lose its dots on Windows) or a device name (CON, PRN, AUX, NUL, COM/LPT 0-9 and the superscript digits, CONIN$, CONOUT$, with or without extension; prefixed `_`). `UniqueNames` runs once per kind at the end of `Csar::Parse`: ASCII case folded, records of one file id never collide, the first claimant keeps its name, a later one gets `<name>_<file id>` then `_2`, `_3`; every bare name is reserved first, so a suffix never displaces a kept name. The id-to-name table is filled after the pass, so a group's banks and wave archives follow the suffixed names. An empty INFO symbol keeps the record's id as its name.

**Evidence.** Ten diag-smoke fixtures, each failing on 7bab784 (`..` escapes, three-way collisions keeping one of three, empty symbols writing loose, the device and trailing-dot pair stopping on a stream error; the last two only discriminate on Windows). ab-verify byte-identical over 313,739 files with identical console; roundtrip-verify 122,763 matched; the post-fix census shows 0 of 126,166 names changed. Reviews: Haiku pass with nits; shop26 and glm-flash approve, each fuzzing a port of `UniqueNames` (200k and 20k trials) with no suffix ever equal to a kept name.

Left: a group's fallback names (`WARC_<id>`/`BANK_<id>` for ids no INFO record names) bypass `UniqueNames`, so a crafted symbol equal to such a fallback can still share its folder (filed as a follow-up); external records take part in the pass though never written, so they can force a needless suffix (0 in the corpus); sequence-side bank-folder claims and group-resident sequences have no case-folded collision scheme (0 cases); ASCII-only folding; a symbol equal to a literal `WSD_<id>` is not guarded.

### #71: group fallback names join the collision pass (2026-11-29)

Two gaps #37 left. A group-resident file no INFO record names fell back to `WARC_<id>`/`BANK_<id>` outside `UniqueNames`, so a crafted symbol equal to that fallback shared its folder and the group's later write destroyed the direct `.bcwar`. `Cgrp::nameFor` now probes the fallback against the kind's settled names (`Csar::NamesTakenByKind`, folded with the new shared `FoldedName`), suffixes it apart, and records it by kind and file id (`Csar::FallbackNames`) so two groups holding one unnamed file agree on its name. External group records, never written, no longer claim names.

The first patch (GLM-5.3, `no_build`; one leftover `fold()` call fixed by the orchestrator to compile) also excluded external wave-archive records, on the premise that nothing is written for them. All three round-1 reviewers (Haiku, deepseek-flash, shop26) showed that premise false: a wave archive held in a group has no internal top-level file yet the group writes it under its record's name, so a group's W and a direct W wrote one `W/W.bcwar` -- a regression from #37. Wave archives claim again; the fixture that pinned the wrong premise was replaced by `group-warc-symbol-collision`, which fails on the first patch.

**Evidence.** diag-smoke 84/84; `warc-fallback-collision` fails on da7b58f, `group-warc-symbol-collision` on 29e43e8. Gate full pass at b238b9b (ab-verify byte-identical, console identical). Left, filed as #72: the id-to-name table is kind-blind (a group's wave archive can take a bank's symbol), and group-resident sequences have no collision scheme. Absent wave-archive records whose group is an unloaded external `.bcgrp` still claim, so an internal record of the same symbol is suffixed although nothing is written for the absent one (no data lost).

### caesar-play: counted repeats and `--loops <n>` (#17), 2026-11-29

The player skipped `0xD4` loop start and `0xFC` loop end, so a counted loop played once and a track read on past the `0xFC`. For a loop whose count is 0 (forever) that meant into whatever code follows it; the old player hit a stray Return in 85 sequences that way. The sequence VM now runs both commands when a consumer asks (the player does, the converter does not). The count is total plays, 0 is forever, and a loop of 0 is a whole-song loop point like the unconditional jump back. Each track takes its own loop points `n` times under `--loops n` (default 0, so the body plays once), then its voices ring out.

A taken loop point rewinds what the pass reached so forward jumps to code an earlier pass ran are not read as jumps back, and `[If]` retake counts start afresh. Round 1 rewound only the loop's address span; the Haiku reviewer reproduced two failures with jumps past it, so round 2 keeps a per-track reach log (one stamp per reached command, popped back to the pass's mark on a rewind) and erases exactly what the pass reached, inside the span or past it. Each repeat and each whole-song pass starts the track's 1M-command budget over, so a legitimate 255 x 255 nest (about 1.04M commands) finishes; a 16M-command per-track ceiling that nothing refills ends a runaway (a thousand passes of a body that takes no time), and the render summary counts the tracks that ended at either limit. No corpus sequence reaches either. The reach log is bounded by that ceiling: a hostile archive can grow one track's log to about 64 MB, which was accepted as documented behaviour for a local render tool (glm-flash r2 finding).

The converter does not unroll counted loops: it writes the body once with EMIDI CC116 (count) and CC117 markers, so `mid_trace_compare` runs the player with the new `--no-counted-repeats`. With that flag the player's `--trace` is identical to the old build's over 45,150 sequences. Under default flags 1,721 sequences change, all of which execute a counted loop. The ten play-goldens are byte-identical, console-tolerance passes, the converter is byte-identical over 313,739 files, and `tools/play-compare/loop_check.py` holds 21 synthetic cases to the track, tick and key of every note (fails first on the old build; mutants caught). Gate: FULL PASS on the merged tree. One more corpus sequence now reaches the 300 s `--max-seconds` render cap, since a count-0 loop no longer reads on into a stray end.

Left out: per-pass synchronisation to the longest-looping track (189 of 1,628 sequences with two or more looping tracks have unequal loop lengths, and their shorter loops end early), the optional fade, and real-time device output. Two round-2 Haiku guesses (stamp erase order, retake mark placement) were reviewed and left as nits with no failing case. Not hardware-checked: the loop count semantics (from the Gota/EMIDI notes) and keeping loop frames on their own stack rather than sharing the call stack.

### Bank notes read through the engine's references and flags (#42 item A), 2026-11-29

The engine's bank-note read path was disassembled from Mii Plaza's code.bin (full notes in NW4C-disasm-handoff.md Session 9): the region reader at 0x2E1E00, the table lookups at 0x2E4148 and 0x2E441C, the bit-flag slot lookup at 0x2119A8, and NoteOn at 0x2E3100. The table lookup and the fast path are byte-identical in eShop (SDK 11.2), Camera and System Settings.

A caesar "note" is a key region: a reference to a velocity table, which is direct (0x6000), range (0x6001) or index (0x6002). Each velocity region is a wave index, a flags word, and one slot per set bit. Bits 0, 1, 2, 3, 4 and 9 are read; an absent bit takes the engine default. The envelope is found by a reference from its slot, except when the flags word is exactly 0x21F: the engine's fast path then reads the curve at region + 0x28. Any other table type gives the lookup no region, so the engine drops that note-on; caesar now drops the note with a notice instead of refusing the bank (review fix at merge).

The 0x6001 notes turned out to be two-region velocity splits. The "quartet" was their region references, and the bytes that were round-tripped as gaps were the second regions.

A census of the 93-archive corpus found 68,085 direct notes and 46 range notes, 68,177 regions in all. Every region has flags 0x21F and the standard envelope reference. 7,208 set ignore-note-off, 731 a key group, and 598 an interpolation byte.

Cbnk::Parse now follows the chain and keeps every region, and the round-trip writer is driven by the same field description (PutNoteFields) as the unread-byte capture. The corpus A/B is byte-identical (313,739 files, console identical) and the round-trip matches 11,277/11,277 banks; the gate passed in full on the merged tree. The new diag-smoke fixture, a note with flags 0x21D, fails on the old build and passes on the new one.

Still open: choosing the region by velocity, plus ignore-note-off, key group and interpolation in the SF2 and the player (all audible; #73, #74), the instrument-level 0x6002 first-key bug, and the player's zone lookup, which skips a dropped zone and can take a later overlapping one where the engine would drop the note-on (needs a non-monotonic range table; none in the corpus).

### Non-ASCII paths, long output paths and unchecked output writes (#43), 2026-11-29

Three separate faults, one change.

**Non-ASCII names.** On Windows, argv, `ifstream`/`fopen` and `std::filesystem::path` built from a `std::string` all read the process's ANSI code page (MSVC's `path` converts through `__std_fs_code_page()`, which is `CP_ACP`). A Japanese input path therefore reached caesar as `??\???.bcsar` and could not be opened. An archive symbol in non-ASCII text became mojibake folder names: UTF-8 bytes read as Windows-1252 gave `BANK_CTR_共通`.

The fix is an application manifest on `caesar`, `caesar-play` and `caesar-roundtrip` declaring `activeCodePage` UTF-8, which needs Windows 10 1903 or later. I rejected `wmain` with `u8path` everywhere: it would touch every `path(string)` and `ifstream(string)` and the vendored libsmfc `fopen`.

A stored symbol is bytes. `TypedName` keeps it if it is well-formed UTF-8 (Unicode Table 3-7) and replaces each other byte with `_`, so the name is the same on every platform and a Windows build never has to refuse one. A scan of all 98,037 STRG symbol strings in the 93-archive corpus found none with a byte of 0x80 or above, so corpus output is unchanged.

**Long paths.** The manifest also declares `longPathAware`. It only works where `LongPathsEnabled` is set, as it is on this machine. The old binary lost files here because it had no manifest.

Measured on MiiPlaza `MeetSound.bcsar` with an archive folder of 218 characters: the pre-change exe stopped after 564 of 1,073 files (exit 1), because the `.mid` write had been checked recently and the earlier `.bcseq` dump was not. The new exe writes all 1,073. 236 of those have paths of 260 or more characters, matching the 236 missing files in the original report, and the longest is 273. Names, sha256 and sizes are identical to a shallow-root run, and console output is identical after normalising the root. With the manifest swapped back to the old one, the same run exits 1 naming the first refused `.bcseq`, so a machine without the setting gets a loud failure instead of a silent drop.

**Unchecked writes.** The `.log`, every `.bcwar`, `.bcwav`, `.bcbnk`, `.bcseq` and `.bcgrp` dump (in `Csar`, `Cgrp` and `Cwar`) and the `.sf2` used raw `ofstream` calls whose state was never read. They now go through `WriteFileBytes` / `RequireWritten`, which throw a `runtime_error` naming the file, so the input fails and the exit is nonzero. The `.wav`, `.mid` and `.bcwsd` were already checked and now share the helper's message. The `.sf2` used to stop with sf2cute's bare stream error naming no file; its open is now checked before sf2cute is called.

With a directory standing where a file must go, the old build exited 0 and wrote nothing for the `.log`, `.bcwar`, `.bcwav`, `.bcbnk`, `.bcseq` and group dumps. The new build exits 1 naming the file for all ten sites.

**Tests.** diag-smoke gains 13 fixtures: 10 refused writes (an empty directory standing where the file must go) and 3 for non-ASCII names. The pre-change exe passes 82 of the 95; the new build passes on Windows (95/95) and Linux (95/95, also under the C locale).

**Verification.** Corpus A/B against `da7b58f`: 93 archives, 313,739 files, byte-identical, stdout and stderr identical. Gate nets diag, play, console and roundtrip: PASS. Linux GCC 14 `-Werror` build clean.

**Left.** A non-UTF-8 console shows non-ASCII names as mojibake (display only). `UniqueNames` and `KeyOf` fold ASCII case only, while NTFS and APFS fold Unicode case, so non-ASCII symbols differing only in case can still collide. The `.log` records the absolute input path.

**Fixed at merge.** All three reviewers (Haiku, deepseek-flash, and glm-flash on the commit) caught that sf2cute's `RIFF::Write` leaves the stream's exception mask armed after a successful write, so a flush that failed in `close()` still threw a bare `ios_base::failure` naming no file. The mask is now cleared before `close()` and `RequireWritten` reads the state. The `.mid` write message now matches the helper's. Diag-smoke 98/98 and the full gate on the merged tree. Left: a non-stream exception from sf2cute (its >4 GiB `length_error`) still skips the named check.

### Drum kits whose keys start above 0 (#73), 2026-11-29

Found in the #42 item A disassembly: an instrument-level `0x6002` (drum kit) table is the first key and last key, a byte each, then a zero half-word, the same form as a note's index velocity table (read by the engine's 0x2E4148 key lookup). `Cbnk::Parse` read the two bytes as one big-endian half-word holding the note count less one, which is right only while the first key is 0 (all 317 corpus kits). A kit over keys 36..39 read as 9,256 notes and was refused as a damaged bank. The kit now keeps its first and last key (`KitFirstKey`/`KitLastKey`, written back by `Serialize`), note j plays key first + j, and a last key below the first gives no zone and a notice (the engine's lookup finds nothing). Every consumer (the SF2 key ranges, the player's zone lookup, `--zones`) already keyed on the note's own key range, so nothing else changed.

Fixture `kit-first-key` (a kit over keys 36..39, SF2 zones checked one a key) fails on the pre-change exe and passes; diag-smoke 99/99; gate FULL PASS (A/B byte-identical, roundtrip all banks). The reviewer's read-only scan of 1,883 corpus `.bcbnk` found 17 kits (by file), all starting at key 0. Left: a kit (or a `0x6001` end key) past key 127 writes an SF2 key range outside MIDI (pre-existing, crafted input only), and the instrument body still requires its offset word to be 8 rather than following it.

### Group files name themselves from their own record kind; group sequences claim their names (#72), 2026-11-29

Two pre-existing gaps in the name handoff between an archive and its groups, found in the #71 round-2 review (crafted archives only). The file-id-to-symbol table `Csar` hands its groups was keyed by file id alone and filled wave archives, then banks, then sequences, so a bank record naming file id N overwrote a wave-archive slot of the same id; a group holding a wave archive under N took the bank's symbol and wrote its `.bcwar` over a direct wave archive the archive had named that. The table is now keyed by (kind, id) (`NamesByKindAndId`) and `Cgrp::nameFor` reuses a symbol only from a record of the kind it asks for, else the numeric fallback (which #71 already suffixes against the kind's taken names). And group-resident sequences, which write `<archive>/<name>.bcseq/.mid`, had no claim scheme: the direct pass's `claimedSeqFiles` is now shared with every group, a group sequence claims its path (folded, as Windows and macOS compare) and is suffixed apart from a different (id, offset), and the same file id met in two groups keeps one name. Direct and group keys never meet, since a direct sequence sits one folder deeper (inside its bank's). In review, all three reviewers found that the last suffix step (`_<id>`) was written without a lookup, so a symbol spelling a suffixed name (`S_0x0_3`) could still take another sequence's file; both passes now continue with `_2`, `_3`, ... until the name is free.

Fixtures `group-warc-takes-bank-symbol` and `group-seq-symbol-collision` fail on the pre-change exe and pass (diag-smoke 101/101); gate FULL PASS with the corpus A/B byte-identical. Left: the direct pass compares exact paths, so case-variant sequence symbols in one bank collide on Windows and macOS (#81); the four-step suffix ladder exists twice (group and direct) and could be one helper; a group file table listing one id twice is not rejected.

### The converter follows track mute, velocity range and envelope reset (#3), 2026-11-29

The player had run these commands since the Session 8 disassembly; the converter dropped them. Track mute `0xDD` is a mode, as `SeqTrack::SetMute` runs it. Mode 0 unmutes. Mode 1 mutes, so the notes after it are not written while the ones sounding keep their length. Mode 2 mutes and ends the notes the track wrote without waiting for, and a held tie, at that tick; a waited note the damper keeps held past its length is not ended (approximated). Mode 3 does the same and sends All Sound Off (CC120) on the track's channel. Values of 4 and above do nothing. A muted track writes no notes and no GS rhythm-off SysEx, and keeps its timing.

Mode 3 stops only the channels still on the track's channel list, and mode 2, mode 3, a tie edge, mono on and a re-open all empty that list. The converter keeps a per-routine flag, set by a written note and cleared by those, and sends CC120 only while it is set, so a mode 3 over a mode-2 release tail leaves the tail ringing, as the console does (round-1 Haiku finding, reproduced by trace against the disassembly and the player). The remaining approximation: CC120 cuts every voice of the channel, so a new note beside an older detached tail still cuts that tail. A track owns its channel (one to one; track 9 moves to a channel no track of the entry uses), and MIDI cannot cut one voice.

Velocity range `0xB3` scales each later note-on velocity of the track by range/127 in integers, clamped to 0..127 like the player. It does not split a tie segment when it changes under a tie (the player's tie ignores velocity). A velocity of 1..127 it scales to 0 is not written (a velocity-0 note-on is a note-off, and raising it to 1 would sound a note the console keeps silent) and is reported. Envelope reset `0xFB` sends CC73, CC75 and CC72 back to 64, the neutral value of the `(arg / 2) + 64` mapping, for each controller whose last wire value was away from 64. The length-0 notices are now raised only for a note that is written.

The Fin release for notes the track did not wait for was already in (`86315ae`); it now shares one function with the mute release, and a moved note keeps its new end. Two commands stay unwritten with notices that now say why: `0xDB` main send has no MIDI dry-send controller, and `0xDE` fx send C is a no-op on this engine build.

Corpus census: mute modes 1 to 3 and `0xB3` never occur; the 256 `0xDD` executions are all mode 0 on track 15 in the two GardenSound archives, so the synthetic fixtures are the only coverage for those paths. `0xFB` occurs 64 times in JokerSound (1), mgSht (14) and mgZmb (49). The A/B over 93 archives and 313,739 files on the final binary changed 39 of 45,019 `.mid` and nothing else; parsing all 3,569 `.mid` of those archives showed 103 added control changes (CC72 43, CC73 21, CC75 39) and no change to any note, other event or end-of-track tick. Stderr changed in 6 archives, notice lines only. `mid_trace_compare.py` on the three changed archives is identical before and after; on synthetic archives the mute fixtures move from "more" to "match" in modes 1 to 3. Thirteen diag-smoke fixtures cover the rules, with twenty mutants each caught by a named fixture; the gate passes and `zero_length_check.py` passes 8 of 8.

Left: release at `0xC8` and `0xB2` on (#80), and the damper under a release.

### A tie edge and mono on release the notes a track did not wait for (#80), 2026-11-29

On the console either edge of the tie command `0xC8` (whether or not it changes the flag) and mono on (`0xB2` with a nonzero value) run `ReleaseAllChannel` + `FreeAllChannel`: a note a track wrote without note-wait that is still sounding ends there, and a held tie closes there. The player has done this since `dcf7179`. The converter followed only the channel-list bookkeeping mute mode 3 uses (#3) and wrote the note at its full length. It now ends such notes at that tick with the release Fin and mute modes 2 and 3 use, and mono on also closes a held tie (a tie edge already closed its segment). Mono off releases nothing. A waited note the damper keeps past its length is still not ended (approximated). Found in the #3 round-2 review, where a fixture had pinned the gap.

No corpus effect: the A/B over 93 archives and 313,739 files on the final binary changed the same 39 `.mid` as #3 alone, with identical hashes, so no corpus sequence has an unwaited note still sounding at either command. Four diag-smoke fixtures cover it (the updated mute-mode-3-after-detach, now expecting the notes released at 6 and 18; the tie edge including a tie-off while already off; mono on releasing and mono off not; a held tie closing at mono on), all failing on the #3 round-2 build, with five mutants each caught by a named fixture. Left: the damper under a release, and the mode-3 attachment flag not cleared when a voice ends by itself (accepted, documented).

### Archive sequences whose names differ only in case get their own files (#81), 2026-11-29

Left over from #72: `Csar::Export`'s own sequence pass claimed output paths by exact string, while the group side of the same shared table compared folded keys, so two sequence symbols differing only in A-Z case (`Bgm`, `bgm`) wrote one file on Windows and macOS and two on Linux. Every lookup and insert of the claim table and of the per-path track-mask table now uses `FoldedName`, as the wave-archive, bank and group passes do. A side effect, intended: two duplicate INFO entries of one (file id, start offset) whose symbols differ only in case now share one mask slot, so the second takes the first's track mask and the mask-difference notice fires, as for exact-name duplicates. `FoldedName` folds ASCII only (non-ASCII case pairs still collide on Windows; inherited, shared by every pass; the corpus has no non-ASCII symbols).

Fixture `direct-seq-case-collision` (a new `direct_seqs` option of `build_named_archive`) fails on the pre-change exe on Windows and passes (diag-smoke 118/118); it passed on Linux before the fix, since only a case-insensitive file system shows the overwrite. Gate FULL PASS, corpus A/B byte-identical. A read-only scan of the 93 archives found one case-only symbol pair (Jack.bcsar), a wave sound against a sequence, which the sequence pass never claims.

### A converted `.mid` ends at a loop that never ends (#76), 2026-11-30

A loop start `0xD4` whose count is 0 never ends on the console, so its `0xFC` is the track's whole-song loop point and nothing after it on that track runs. The converter does not unroll counted loops; it wrote the two EMIDI controllers and walked on, into whatever followed the `0xFC`, which in a bank several sounds share is the next sound's code. That code wrote notes that are not the sound's, raised notices about commands that never play, and in places opened tracks of its own, which cut the sound's real tracks short. The VM now keeps its loop frames under both policies, and a walk that does not run the repeats ends the track at a `0xFC` whose `0xD4` counted 0, as at a jump back (`SeqVmStop::LoopBack`). The converter marks the span with `loopStart` at the tick of the `0xD4` and `loopEnd` at the `0xFC`. `caesar-play --no-counted-repeats` ends the track there too.

Three cases at that `0xFC` came out of reading the output, not out of the first design. Two A/B runs taken either side of the first review round differed in 23 files, and decoding them (a scratch SMF event dump and a command lister written to Cseq::Parse's framing) showed what the round's fix, offering `LoopBack::EscapeOnce` at the `0xFC`, did in practice. Where the skipped conditional jump goes to the code after the loop it is a real exit: Majora's `NA_SE_EN_STALKIDS_FLOAT` loops until a variable is set and then plays a second phase, and the exit writes that phase. Where it goes to a later command of the same loop it is a branch, and taking it wrote the end of the body twice. Where it goes past the `0xFC` to another variant of the body with a `0xFC` of its own (Luigi's Mansion's ghost voices pick one of two or three variants per pass) it wrote two variants under one span. So an exit must now leave the loop: `takeEscapeOnce` refuses a target inside [the `0xD4`, the `0xFC`] and one whose straight-line code runs into an unmatched `0xFC` (`runsIntoLoopEnd`, a reading of the bytes that follows loops opened on the way and unconditional jumps, stops at a Fin, a Return or a count-0 loop of its own, and gives up after 512 commands or 16 jumps, in which case the exit is taken). The jump-back site keeps its old rule (#91).

The third case is a loop that only waits. The system applets' `CAVE_olive` music (`BGM_CAVE_MAIN_LOOP` and its relatives) has one track that jumps back over the song and three that finish their part and sit in `0xD4 0; rest; 0xFC`. Marking those gave the file four spans. Three players that read the markers were looked up at source (a Haiku `researcher`, 2026-11-30, quotes paraphrased): kode54's `midi_processing` loops from the earliest start to the latest end, OpenMPT takes the last pair, and BW_MidiSequencer refuses a loop once it sees a second `loopStart`. With the one pair the file had, OpenMPT and BW loop the song; with four, OpenMPT loops a silent stretch and BW loops nothing, and kode54's rule ends the loop 205 ticks late (its controller pass reads CC116/CC117 by the same rule, so the waiting loops' controllers may have stretched that end in the old file already; none of the three was run). The VM now counts what a track runs that a sink hears (notes, opens, commands; not rests, flow, variable commands or the loop commands), a loop frame keeps the count it opened at, and `countedLoopEnd` reports a body that did nothing; the converter ends the track and writes no span. Per-track spans that differ remain for loops with bodies (775 of the changed files, 26 before); that is the format's own shape and is #90.

Measured on the final build against `fea8f92`, 93 archives and 313,739 files: 1,865 `.mid` change and nothing else. 1,434 only gain the two markers, the 8-bit music of Tri Force Heroes and Mii Plaza's `SD_BGM09` among them, which loop by count-0 loops and had no loop points. 393 also lose the code past the loop (81 end a sounding note at the loop end, 4 lose a track only that code opened). In 34 a track differs before its loop end as well: in each one read (the applet music, `SE_WAITING`, `NA_SE_PL_GORON_BALL_CHARGE`, Mario Kart 7's `SE_ENV_MAGMA`) the foreign code had re-opened the track index and cut its run. 4 (the Animal Crossing mosquito) have their loop start at the `0xD4` where the old walk reached a jump back after the loop and marked the start of the sound. Notices change in 58 archives and only downward, except one more exit taken: 8,200 "conditional loops broken (revisit budget exhausted)" become 0 and 4,104 "MIDI loop repeat counts clamped" become 23. `mid_trace_compare` with the old and the new converter against the same player: 274 sequences move to `match` (267 from `more`, 6 from `differs`, 1 from `extra`), none leaves it, and the totals are 31,122 match, 3 differs, 3,344 more and 192 extra of 34,661 compared. That run was on the build before the waiting-loop rule, which moved markers only (318 files back to identical with `fea8f92`, 62 smaller by whole marker pairs).

A reviewer's main finding was that a loop left by a jump stays on the stack, so a `0xFC` meant for a loop around it would close the inner one and, if that one counted 0, end the track. The frame is kept on purpose: a taken exit that turns out to come back to a `0xFC` then ends the track there instead of walking past it. A probe build (removed) printed every such end over the corpus: of 10,373 tracks that end at a count-0 loop none has a counted loop open beneath it, every `0xFC` that pops a counted loop is that loop's own, and 39 end at a `0xFC` that is not the first after the `0xD4`, which are the loops with one end per variant. Two outside reviewers read the converter's CC117 as written from the VM's `command` callback and drew opposite conclusions about the pass that takes an exit; it is written from `executed`, which runs first, and the new exit fixture pins it. With the exit taken the `.mid` has CC116, the body, CC117 and then the code after the loop, as the old converter wrote for these sounds, so an EMIDI player loops there and never plays that code.

Six diag-smoke fixtures hold the rule to notes, ticks, controllers, the track's end and the markers (`seq-counted-loop-forever`, `-finite`, `-forever-exit`, `-forever-branch`, `-forever-variant`, `-forever-idle`); branch, variant and idle each failed on the build before its rule, and diag-smoke is 124/124. `loop_check.py` gained a count-0 case under `--no-counted-repeats` (22/22). The diag-goldens were recaptured: `w-dlplay` loses the twelve warnings of `SE_CTR_COMMON_WAIT`'s code past its loop, a stray Return three times among them, and `multi-bleed` loses nine notices the same way. Gate: diag, play, console and round-trip pass; the corpus A/B differs by design and is the classification above.

Not hardware-checked: that a jump out of a loop leaves its frame open on the console (it is how the player's stack already behaved, #17), and the exit rule itself, which is a reading of the code and not a run. The player takes no exit, so with `--no-counted-repeats` it ends at a loop the converter leaves. Left as they are from round 3, with no corpus case known for either: a target inside the loop is refused by its position even if its code then jumps out, and the reading passes over a `0xD4` gated by `[If]`, so it can refuse an exit whose code holds a gated count-0 loop. An OpenTrack counts as the body doing something whether or not it opens a track.

The final review of 703c30d (dgx, qwen-max; both pass, lows only) left a follow-up commit: `takeEscapeOnce` runs its cheap tests before the reading (same result), the `Track::activity` comment names the two commands the VM consumes itself, and `tools/play-compare/README.md` no longer says the converter writes the code after a count-0 loop. dgx asked whether an exit that targets code before the loop's own `0xD4` is taken: it would be (the reading passes the `0xD4` and stops at its `0xFC`), and the walk would then run that code and the body again. A second probe build over the corpus answered it: an exit is taken at a count-0 loop end six times in all, at two loops of Majora's `JokerSound`, and each target is the command right after the loop. The shape is recorded on #91.

### A logo for the rebrand (#31), 2026-11-30

`assets/logo/caesar-salad.svg` is the mark: a bowl seen slightly from above, a mass of greens, two orange half-moon slices. `assets/logo/caesar-salad-small.svg` is a second drawing of it for 32 px and under. Both are hand-written SVG with flat fills only (no gradient, stroke, opacity, filter or text) on a 512 viewBox. `bash assets/logo/logo.sh build` writes every other image (PNGs from 1024 to 16 px, `caesar-salad.ico` with six sizes, a 1280x640 `social-preview.png`) into `assets/logo/out/`, which the `out/` ignore rule already covers; nothing generated is committed. `logo.sh look <svg>...` renders a drawing on white and on GitHub's dark page colour, for judging it by eye. The README header uses the SVG directly.

How it was chosen. The owner's brief: flat, no shading, a white-ish, grey-leaning plate or bowl, holding either three half-moon slices (orange, lemon, lime, lemon in the middle) or orange slices with green filler. Four mockups were drawn, each content as a bowl from the side and as a dish from above. The trio lost on the drawings: from the side the lemon hides the other two, from above three half-moons leave an empty wedge in a round dish, and either way it reads as a fruit bowl, not a salad. The owner picked orange and greens in the side-on bowl, then asked for a view from slightly above and for the leaf and slice detail to go. A version with one lighter tone inside each slice was offered as easier to read as citrus; the owner chose fully solid, one flat colour per shape.

What the drawing depends on:

- With the segments gone, the straight cut edge is the only thing that says "slice". The slices are tilted (-48 and +14 degrees) so both cut edges show; upright half-moons read as whole oranges.
- The bowl is three flat greys (rim `#ECE9E3`, body `#CFCBC2`, foot `#AFAAA0`). The first mockups' body tone was 1.4:1 against white and went faint at small sizes.
- At 16 px the full mark smears. The small drawing drops the back leaves and the foot, keeps one front leaf, enlarges the slices and darkens the body. The icon takes 16, 24 and 32 px from it and 48 px up from the mark.
- `rim-front` covers everything below the rim line at the two ends of the rim, so a front leaf lying on the rim there is cut along that line and shows as a spur. Review found one at 1024 px, and at the other end a grey wedge of an interior ellipse that has since been removed.

`.gitattributes` now pins `*.sh` and `.githooks/**` to LF. `logo.sh` is the repository's first tracked `.sh`, and under `* text=auto` a default Git for Windows clone would check it out as CRLF, which bash cannot run.

Not done, and the owner's to do or decide: renaming the repository on GitHub, uploading the social card in the repository settings, a wordmark. The rejected mockups are not in the tree.

### Delegation log (2026-11-26)

- `scout` x25 (sweep readers and issue auditors), x18 and x43 (verifiers): good.
  Every claim came with file:line; several dropped items they could see were
  closed later.
- `scout` x1 as the merge step: failed. Handed 88 candidates, it returned 18 and
  an empty drop list; about 45 real ones were neither merged nor listed, and
  were recovered from the workflow journal.
- Orchestrator: the CMake fix (config edit), the #36 fix (25 lines), the README
  section, and the review fixes to the tap. Not started at `implement_single`
  because each was under the 30-line bar or a fix for a finding on a change in
  hand.
- `implement_single` glm-5.3 `no_build`, the tap brief: delivered in 29 minutes.
  All fifteen brief files read in full, nothing out of scope, compiled on
  devkitARM first time with one warning. It split the probe into read and wait
  so the log line lands before the wait, and said so.
- `implement_single` glm-5.3, the diagnostics smoke check (#13): refused,
  `sandbox_required` (the container host did not answer). Went to `impl`.
- `impl` (Sonnet), #13: delivered, 13 of 13 fixtures, three vacuity runs, and it
  found a real crash in caesar on the way (an unchecked string-table index).
- `impl-opus`, disassembly Session 8: all eleven questions answered from the
  binary with a second witness in sibling apps, and it found that Session 7 had
  read the low-pass filter as the pan law.
- `reviewer` (Haiku) on #36: pass with nits, three folded. On the tap: fail, on a
  real defect (an autostart capture could be overwritten by an armed one), plus
  a medium and eight minors; all folded.
- `review_fast` on #36: shop26 and glm-flash both approve; the changelog wording
  they and the Haiku reviewer all flagged was corrected.
- `review_fast` on the tap: no verdict (shop26 busy with another session's runs,
  deepseek-flash timed out at 49 s). Replaced by `review_single` on dgx
  (qwen3.8-flash): request-changes, one high (the counter-restart wedge) that no
  other reviewer found, five mediums, seven lows. The high and four mediums
  were fixed and the high re-tested on the console; the light-primitive finding
  was right for a different reason than it gave (no leak, but no arbiter).
- `impl-opus`, the three player fixes (#29, #33, the player half of #39):
  delivered as three patches, each gated on its own, with the corpus
  measurement behind the mask fix and a correction to the issue and to its own
  Session 8 (the mask comes from the INFO record, not from 0xFE). Started at
  `impl-opus` because the work was writing player code from a disassembly it
  had just produced. One gap: on the engine's release paths it released only
  length-0 notes and left a comment saying timed notes "keep their gates, as
  before", and it left `0xDD` as a switch although the brief listed the modes.
- `reviewer` (Haiku) on the five fixes: fail, on the mute modes, plus eleven
  more findings. One was refuted by reading the binary (the one-tick park is
  real), four were comments that overclaimed and were rewritten, one is a real
  older defect (a one-shot's end is computed from its base pitch). Its
  objection to "two witnesses" is what sent the orchestrator looking for the
  LEFT/RIGHT sound names.
- `review_fast` on the five fixes (shop26 qwen3.8-27b + glm-flash, written by
  another family): both approve. glm-flash's five lows included the same
  timed-note gap the Haiku reviewer found, so two families agreed on it;
  shop26's one low is the envelope floor (−904 against −2000), left open.
- Orchestrator: the record-index checks in `Csar::Parse` (the fix for the crash
  three reviewers of #13 reproduced), the one-line vibrato depth, the release
  helper and mute modes (the fix for the two reviewers' finding), the tie and
  mono follow-ups, and the gate guards (one-line filters). None started at
  `implement_single`: each was a fix for a finding on a change in hand, or a
  config-sized edit.
- `reviewer` (Haiku) on the release change: pass with nits. Two were real (a
  tie's voice escaping a release, in two ways) and one opened the tick-grid
  finding. It also asked whether a stray return ends a track in the engine;
  left as the player has it, unverified.
- `review_fast` on the release change: no verdict. shop26 was full with another
  session's reviews, the glm-flash run was killed while compiling (exit 137 in
  a 1 GiB container), and the paid stand-in was at its daily cap. Replaced by
  `review_single` on dgx (qwen3.8-flash, 28 minutes): request-changes, one
  medium proved with a compiled test (the mono re-trigger), one low (stale
  READMEs). Both fixed.
- `implement_single` glm-5.3, the one-shot end: delivered in 14 minutes. All
  four brief files read in full, nothing out of scope (one comment correction,
  declared), a synthetic harness of its own. Applied, built clean under MSVC
  and matched the goldens first time. Its report said which claims it could
  not verify; the corpus render comparison then verified them.
- Gate, combined tree before the review fixes: full pass, converter output
  byte-identical over 274,598 files, 15 of 15 smoke fixtures.
- Gate, after the release change (report `20261126-161101`): full pass, all
  eight render goldens byte-identical, converter output byte-identical.
  `caesar.exe` and `caesar-roundtrip.exe` were not rebuilt for it and no
  override was passed: the scoped guards at work.
- Not yet reviewed by a second family at the time of writing: `cbeef85`,
  `828bb46`, `1119c96` (the tie, one-shot end and mono commits). They go to
  review together with the tick-grid change, which touches the same file.
- `implement_single` glm-5.3, note lengths on the tick grid: delivered in 32
  minutes, one file, with a scratch harness of its own (constant tempo, a tempo
  drop, the damper, the player's stops, the cap). Built clean under MSVC first
  time, and every property the brief asked for held on the corpus. It walked a
  track's whole channel list every tick; the orchestrator added the list of
  notes still counting (a review-sized edit on a change in hand).
- `implement_single` glm-5.3 `no_build`, the plaza card loop (#22): delivered
  in about 40 minutes with seven tests written first. It could run 44 of the
  59 tests in its container and named the 15 it could not; all 59 pass on this
  machine, with no existing test touched. It made three judgement calls beyond
  the brief (refuse a predicate-less loop before any tap, stop pressing when
  the eye errors, a `repeats` key on every checkpoint) and listed them.
- `reviewer` (Haiku), third pass, on the four later player commits: pass. It
  applies a rule of its own on a third review and reports only fail-level
  items, so it withheld whatever nits it had ("comment leftovers exist") and
  did not name them. A grep for the removed model's names found none in code.
- `review_fast` on the same four commits, told GLM wrote two of them (shop26
  qwen3.8-27b + deepseek-flash): approve and comment. Both built harnesses in
  the container and agreed on the two lows fixed in `7afbff2`. Two families
  agreeing, and neither is the implementer's.
- Orchestrator: the fix for those two lows (dead damper look-ahead removed, a
  per-frame scan before the per-sample walk), and `tools/play-compare`.
- Gate on `deb5011` (report `20261126-174830`, `-AbBaseline 6e4267e` because a
  clean tree against HEAD is refused as a vacuous comparison): full pass.
  `7afbff2` after it is output-identical by the comparison tool and the eight
  goldens; it has not had a gate run or a second-family review of its own.
- orchestrator: #40 off-boundary OpenTrack (17 lines in `src/Cseq.cpp`). Not started at `implement_single`: under the 30-line threshold. Gate full pass.
- orchestrator: #46 wave-archive leak, attempted and reverted (the fix needs #49 first). No delegation.
- `researcher`: the loader's exit protocol from upstream Luma3DS. Useful on the kernel hook and the reply wait, but its quotes came through a summarising fetcher, and upstream differs from the fork the console runs (upstream has a terminate hook). The fork's source was on this machine the whole time; the orchestrator should have sent a `scout` there first.
- `reviewer` + `review_fast` (shop26, glm-flash) on the first exit fix (orchestrator-written): all three found the unbounded capture drain; the `reviewer` also found the local Luma source and used it.
- `implement_single` (glm-5.3, `no_build`): loader reply, `ring_abandon`, stop reasons, docs, from a brief. Accepted on the first attempt with one orchestrator fix (a join tested with `R_SUCCEEDED`). Cross-built warning-free.
- `review_fast` with `implemented_by: glm`: deepseek-flash only (shop26 had no free slot, so the group ended degraded). Twelve findings, three medium, all acted on.
- `reviewer` twice more (the whole change, then the three edits made after it): pass with nits both times; the nits that were defects are fixed. Round three ended the loop.
- orchestrator: the first exit fix (events as stop conditions) and the three rounds of review fixes. Not started at `implement_single`: defect fixes on code already in hand, each under 30 lines.
- orchestrator: `tools/play-compare/tap_compare.py` (about 300 lines). Not delegated, against the ladder: it grew a column at a time while the captures were being read, each addition answering what the last run showed. A brief would have had to be rewritten after every run.
- orchestrator: the envelope constants in `src/play/Dsp.cpp`. Not started at `implement_single`: three constants and one loop, with the evidence already in hand; the brief would have been longer than the edit. Gate full pass.
- orchestrator: the tick clock in `src/play/SeqRuntime.cpp`. Not started at `implement_single`: one loop of about fifteen lines, written from a simulation that had already been fitted to the capture. Gate full pass.
- `reviewer` + `review_fast` (glm-flash only: shop26 had no free slot and deepseek-flash was at its daily cap, so the group ended degraded) on the envelope and tick-clock commits, after they were committed on the gate and the console data: no correctness defect from either; three comments and one clamp followed. One false nit from the `reviewer` (a correct frame-duration label).
- `scout`: where the track mask is parsed and how per-sequence data reaches the MIDI exporter (#39). Complete and exact; it also pointed out that group-resident sequences get no mask and that the exporter only walks forward through track indices.
- orchestrator: #39 converter half (about 25 lines of code in `src/Cseq.cpp` and `src/Csar.cpp`). Not started at `implement_single`: under the 30-line threshold with the scout's facts in hand.
- `reviewer` on #39: pass with nits; caught a changelog line the change made false and the forward-only track walk (filed as #50).
- `review_fast` on #39: deepseek-flash, standing in for shop26 (no free slot), built its own harness and found that two repeated entries with different masks would overwrite one `.mid` (fixed: first mask kept, with a notice; it fires nowhere in the corpus). glm-flash was cut off by a rate limit part-way and filed nothing, so the group ended degraded.
- `implement_single` (glm-5.3): `tools/play-compare/mid_trace_compare.py`, the measuring tool for #50. Complete in one pass. The brief staged its sample `.mid` files under a folder name `.gitignore` excludes, so they never reached the container (the orchestrator's fault); it generated its own fixtures from the sample trace instead.
- `reviewer` + `review_fast` on the checker (deepseek-flash; shop26 failed at once and got no stand-in, so the group ended degraded): both found that pairing fell back to the bare-name file after several suffixed candidates, and that sequences with no note rows were never compared; the reviewer also found the `--mid-dir` form pairing across archives, and deepseek-flash that candidates ignored the bank folder.
- orchestrator: the checker rework after that review (pairing by bank folder, the `# seq` summary fields in the player's trace, `fewer`/`more`, `--list`/`--jobs`; about 200 lines). Not sent down the ladder: fixes for review findings on a change in hand, and the pairing rule came out of reading the converter's naming code in this session.
- `review_fast` round two on the checker (glm-flash; shop26 had no free slot and its stand-in was refused as session-busy, so degraded again): approve; one stale comment fixed, one over-strict pairing case left as it is (it reports `unpaired` rather than guess).
- `implement_single` (glm-5.3, `no_build`): the #50 exporter change. Complete in one pass; it linked the real sources into a harness and checked itself on 15 synthetic sequences. Applied cleanly and built on MSVC at the first try.
- orchestrator, on that patch before review: the entry run's record dereferenced the start iterator (undefined on an empty command map), and the channel-state notice fired for any earlier open rather than for an earlier part that was actually converted.
- `review_fast` round one on #50 (shop26: approve; deepseek-flash: comment; both built harnesses from the real sources): eight low findings, six acted on, listed in the write-up above. Left alone: an off-boundary re-open cuts the earlier part where the player keeps it running (malformed input only, and the console closes the track), and the too-late notice still fires for a part that ended in rests.
- `review_fast` round two on #50 (shop26 and deepseek-flash, both approve): all six fixes confirmed by harness; a stale comment and a diagnostic that counted notes the writer drops, both fixed by the orchestrator.
- `reviewer` (Haiku) was not available after the first checker round: the launches for the checker's second round and for #50 both stopped on the weekly limit. Those rounds rest on the outside reviewers and the orchestrator's own reading.
- orchestrator: the facts for #49 (the six push/pop pairs, the echo-only frame, who else reads the stacks). Not `scout`: Haiku was over its weekly limit.
- `implement_single` (glm-5.3) on #49, first step: complete in one pass. It linked all three programs with warnings as errors and compared old against new on the 14 smoke fixtures in both modes. Applied cleanly; built on MSVC at the first try.
- `review_fast` round one on #49 (deepseek-flash: comment, three observations, all acted on; shop26 timed out building a synthetic group archive and filed nothing).
- orchestrator: the fixes for that round (a retired frame is marked dead and found by binary search instead of erased; the null-base guard; the diagnostics-harness README). About 40 lines; fixes for review findings on a change in hand.
- `review_fast` round two on #49 (deepseek-flash only: shop26 had no free slot and no stand-in was left, so degraded): a differential harness over 800,000 operations found no difference from an erase-based model; one low finding (a null guard in `CheckBounds`) fixed.
- orchestrator: `tools/ab-verify` (local, untracked) kept its lock handle until garbage collection, so a second run chained in the same PowerShell session refused to start; it now lets go of the previous run's handle first.
- `implement_single` (glm-5.3) on #46: complete in one pass, with both measurements the brief asked for (the collision fixture fails against a converter with the old pop rule; LeakSanitizer shows the leak before and nothing after). It also found the two equivalent stores in `Csar::Export` and reported the player's loader, outside its scope, has the same one.
- orchestrator: the same hold, store, delete in the player's loader (8 lines).
- `review_fast` on #46 (shop26 and deepseek-flash, both approve, both under AddressSanitizer and LeakSanitizer, deepseek-flash with two scratch archives of its own): a wrong INFO length in the synthetic wave-archive builder for two waves, and a delete that can never free anything; both fixed by the orchestrator.
- `review_single` (shop26) on those last edits: timed out after building the converter and passing all 18 fixtures, with nothing filed. The orchestrator checked the one edit a run could decide, the two-wave builder, by converting a group whose wave archives hold two waves each (exit 0, all four decoded); the other two edits remove deletes both first-round reviewers had shown can never run.
- `impl` (Sonnet) on #41: complete in one pass. Not started at `implement_single`: the Z.ai quota gate refused the launch (5-hour window at 90%). It wrote the fixture first and showed it failing on the unfixed converter (exit 0, a `.wav` made of the neighbouring file's samples), then built a baseline from `git archive` and compared old against new over all fixtures in both modes, plus throwaway mutants for every other scope. It corrected two claims in the brief (the round-trip tool does not call `CheckBounds`; `Cbnk::Export` makes no context reads).
- `review_fast` on #41 (glm-flash; shop26 had no free slot, so degraded): approve, no defect in the change, three older ones filed as #53, #54, #55.
- `implement_single` (glm-5.3) on #53 and #55: the run died with a lane error after ten minutes, while still building the unfixed programs, and left no patch. Not a failed attempt by the model; escalated as the ladder says.
- `impl` (Sonnet) on #53 and #55: complete in one pass, fixtures and crash check written and shown failing first. It built old and new with AddressSanitizer on the Linux VM (five failing runs before, none after), compared 270 random well-formed ADPCM waves, and found and fixed three more unchecked spans of the same kind in the round-trip tool beyond the one in the brief, plus a destination-offset write in `Csar::Serialize` it rightly left alone (#56).
- orchestrator: the one remaining unchecked span it listed, in `--scan-varlen` (4 lines).
- `review_fast` on #53 and #55 (shop26: approve, no findings; glm-flash: lane error, nothing filed; degraded).
- orchestrator: #56 (three `CheckBounds` calls in `Csar::Parse` and `Cbnk::Parse`, an empty-bank builder and four fixtures; about 20 lines of C++ and 70 of Python). Not sent down the ladder: each fix is one line once the placement is identified, and the identification was the work.
- `review_single` (shop26) on the first check: approve, plus an audit of the three `Serialize` methods that found two more unvalidated placements, both confirmed by it under AddressSanitizer.
- `review_single` (shop26) on the two added checks: approve, one note, no change.
- `impl` (Sonnet), the battery v4 builder: complete in one pass, its traces matched its table. Not started at `implement_single`: every probe had to be checked against `caesar-play --trace` of a patched retail archive, which is not in the repository. Four of its seven probes turned out void on the console; that was the brief's fault, not the builder's (they all re-opened a track that had already ended, the rule nobody knew yet).
- `impl` (Sonnet), the battery v5 builder: complete in one pass. Same reason for the starting tier.
- orchestrator: the #58 player and converter changes, about 250 lines by the end. Not sent down the ladder, and past the 30-line limit it should have been: it began as a three-line fix to what the v4 capture showed and grew with each capture and each review round.
- `review_fast` on #58, round one: no verdict. shop26 timed out with nothing filed (it spent the session building a synthetic archive), glm-flash was refused by the quota gate (5-hour window empty), and the deepseek-flash stand-in by the daily cap.
- `review_single` (dgx) on #58, round one: request changes. Two medium findings, both run on its own harness and both confirmed here on a real archive; two low and two notes on stale text. All taken.
- `review_single` (shop26) on #58, round two: approve, on a harness under AddressSanitizer and UndefinedBehaviorSanitizer; one low and three notes, the comment ones taken.
- `review_single` (dgx) on #58, round two: still running at the commit.
- The Haiku `reviewer` ran on no round of #58: over its weekly limit until 2026-12-03.
- `impl` (Sonnet) on #57, #52 and #54: complete in one pass. Not started at `implement_single`: the Z.ai quota gate was refusing every GLM launch at the time (5-hour window empty). It ran the census first, wrote the fixtures before the fixes and showed each failing, dropped a DATA-length fixture that could not fail first and said so, ran three mutants, and found a fourth defect of the same family (label entries that share a record). Its worktree had been cut from the pushed commit rather than local HEAD, so it lacked the #56 commit and its smoke-check edits needed a three-way merge (three union conflicts, resolved by the orchestrator).
- orchestrator: the label-total check in `Cseq::Parse` (15 lines), a builder parameter and one fixture, shown failing first (a 160-byte sequence round-tripped to 192 bytes).
- `review_single` (shop26) on these fixes: still running at the commit.
- `review_single` (dgx) on #58, round two: request changes, from reading alone (it ran nothing). Two mediums: one true and older than the change (notes not released at a track's own Fin; confirmed here by a run, taken as its own piece of work), one not a defect (argued in the section above). Three lows and two notes: one already fixed (the run-off exit), the others answered in comments, one redundant line removed.
- orchestrator: the run-off fix (12 lines) and the comment edits from both round-two reviews.
- `implement_single` (glm-5.3) on the Fin-release change: the container killed the run after five minutes (exit 137) while it was still building the unfixed programs; empty patch. Not a failed attempt by the model. Went to `impl`.
- `impl` (Sonnet), the battery v6 builder: complete in one pass, with guard mutants and a decoded-stream check of its own. Not started at `implement_single`: every probe has to be checked against `caesar-play --trace` of a patched retail archive that is not in the repository. It flagged, rightly, that track B as specified ran 144.75 s a pass; the orchestrator shortened the two long glides from an octave to a fourth (one constant) before deploying.
- `implement_single` (glm-5.3) on the Fin-release change: the container killed the run after five minutes (exit 137) while it was still building the unfixed programs; empty patch. Not a failed attempt by the model. Logged above with the run-off commit; repeated here because this is the change it was for.
- `impl` (Sonnet) on the Fin-release change: complete in one pass. It showed the acceptance check failing first, wrote the library function with its own edge-case harness, compared two real archives event by event, and counted with an instrumented copy that the path ran (89,681 unwaited notes in one archive, 8 still sounding at a Fin).
- orchestrator: the two player corrections from battery v6 (init pan read at note-on, one line; the portamento time held to 0..255, one line) and their comments.
- `review_fast` on the Fin-release change and the player corrections: degraded. shop26 timed out with nothing filed (its sanitizer harness had passed every edge case and it was building an end-to-end fixture); glm-flash asked for changes, with one medium it had run (the end-of-track time left at a moved note's old end) and three lows (the per-note prune quadratic in notes all still sounding, measured; a comment that said "exactly like Fin"; identical end events being interchangeable). All four taken by the orchestrator.
- `review_single` (glm-flash) on the end-of-track fix and the amortised sweep: approve, on a harness of its own; one low left as it is.
- `review_single` (shop26) on #57, #52 and #54, in after their commit: approve. It rebuilt the fixes plain and under AddressSanitizer and LeakSanitizer, ran the whole smoke check under both, and rebuilt the parent to see the three failing-input fixtures fail. Two documentation notes taken; three older observations left (sections that overlap inside the file pass the new checks, bounded at twice the input; two paths in libsmfc and `Export` that only an allocation failure reaches).
- Workflow `map-sequencing-engines` for #51: four Sonnet readers (the exporter's walk, the player's VM, the data model and build, the divergences) and thirteen Sonnet verifiers, one per claimed divergence. All thirteen divergences stood, most with corrections to the claim. Sonnet rather than the Haiku `scout`: Haiku is over its weekly limit until 2026-12-03.
- `impl-opus` on stage 1a (the VM lifted into core): complete in one pass, all six acceptance checks run and passed, the trace net among them. Started at `impl-opus`, not at `implement_single`: a refactor of a 2,277-line subsystem whose acceptance check is the player's trace over a corpus that is not in the repository, on the Windows toolchain.
- Workflow `design-exporter-as-sink` for stage 1b: three Opus designers under three lenses, a Sonnet critic for each, one Opus synthesis. Read-only. Opus for the designs because the plan decides a 2,100-line function's structure.
- `review_fast` on stage 1a: degraded. glm-flash approved after building old and new and comparing 35 synthetic archives; shop26 was not admitted (both slots held by another session) and the deepseek-flash stand-in was at the daily cap. One low and one note, both taken by the orchestrator (9 lines).
- `review_single` (dgx) on stage 1a: still running at the commit.
- `review_single` (dgx) on stage 1a, in after its commit: request changes, on four points. The move itself it confirmed with 29 hand-built sequences through old and new. One point was already fixed (the assert), one was added by the next step (a position on the stop report), two were stale comments, corrected by the orchestrator.
- `impl-opus` on stage 1b step 1 (the VM's converter side), the same agent continued: complete in one pass, with a scratch harness for the exporter policy and its seven checks run.
- `review_fast` on step 1: degraded. glm-flash approve, four lows, all taken by the orchestrator (the escape flag, 6 lines; three comments). shop26 timed out with nothing filed.
- `impl-opus` on stage 1b step 2 (the emission hoisted into `CseqMidiSink`), the same agent continued: complete in one pass, the corpus A/B run by the agent itself as the brief allowed (zero difference, both modes), with the equivalence argument for the state hand-off written out case by case.
- `review_fast` on step 2: still running at the commit.
- `review_fast` on step 2, in after its commit: degraded. The deepseek-flash stand-in approved after about 3,000 differential cases through old and new; glm-flash was killed by its container; shop26 timed out with nothing filed.
- `impl-opus` on stage 1b step 3 (the driver swap), the same agent continued: complete in one pass, 63 changed files all classified, with its own flagged build to attribute causes. It restarted its A/B once after editing a comment mid-run and reported that itself.
- `review_fast` on step 3: degraded. glm-flash approve after about 95 synthetic sequences through old and new, three lows; one taken by the orchestrator (6 lines), one checked by a run and left, one already guarded. shop26 was killed by its container (exit 137) while building.
- `review_single` (dgx) on step 3: request changes, all of it documentation or comment. No behavioural finding after about 640 synthetic archives through old and new. One medium (a stale changelog sentence) and two smaller points, all taken by the orchestrator (about 15 lines); its note on the doubled VM cost is the follow-up already recorded.
- orchestrator: #9 (INFX), a docs-only decision from the scout's corpus scan, re-run before writing.
- `impl` (Sonnet) on #5 (IMA-ADPCM): complete in one pass, 33 fixtures sample-exact against vgmstream, three decoder mutants caught. Not started at `implement_single`: the layout had to be pinned against local fixtures and vgmstream, not in the repository.
- `review_fast` on #5: shop26 approve (independent IMA reference on 200 random streams), glm-flash approve; one low each (offset-sum wrap, pre-existing; no committed IMA fixture, moved to #59's acceptance). Haiku `reviewer`: pass with nits; the changelog's corpus claim, the mono-only evidence and a stale design-doc line fixed by the orchestrator.
- `scout` (Haiku) on the #35 census: complete and cross-checked, but while clearing a stuck process it ran `taskkill /F /IM python.exe` and killed every Python process on the machine, other sessions' included (logged in the agent-complaints file).
- `impl` (Sonnet) on #30: complete in one pass, both mutants shown failing only their own golden. Not started at `implement_single`: the witness had to be found and captured from corpus archives not in the repository.
- `review_fast` on #30: shop26 approve, no findings; glm-flash approve, two comment lows and a changelog note, taken. Haiku `reviewer`: pass with nits; the isolation doubt was already settled by the mutation runs, the rest taken by the orchestrator.
- `impl` (Sonnet) on #16: complete in one pass with six serializer mutants and a skipped-poison mutant caught. Not started at `implement_single`: acceptance is a corpus run over archives not in the repository.
- `review_fast` on #16: glm-flash and shop26 approve; lows taken by the orchestrator (dedup of a wrapped offset sum, a missing-field coalesce and an absolute poison count in the wrapper, re-parse clearing in `Cgrp`, two comments). Haiku `reviewer`: pass with nits, taken.
- `review_fast` on the #16 fixups (eb1788f): shop26 approve, glm-flash request changes; with the Haiku `reviewer` (pass with nits), all three flagged the group-file offset sum that the wave fix had left unguarded (filed as #63). The orchestrator fixed it together with #64 (unknown magic as damage), plus a comment on BCBNK's gap copies, the wrapper's NOT PROVEN wording and a scoped "none skipped".
- Haiku `reviewer` and `review_fast` (glm-flash, shop26) on 93f5ffa, round 3 for #16: all three showed the wrap that remains inside `Cgrp`/`Cwar`'s own 32-bit lift (a record wrapping onto its container's own offset is dropped by the dedup), and the Haiku reviewer also showed a damaged BCWSD passing. Adjudicated by the orchestrator, no further round: both closed (container bounds for group and wave records; any span past the archive holds the exit), each with a hand-patched witness.
- `impl` (Sonnet) on #23 and #47 together (console-capture): started at `impl`, not `implement_single`, because both needed the live console. #23 complete: the count was walked and read, the title checkpoint and the profile are in with mutants run against them (12 mutants across both changes, all killed). #47: the process-list start check and its refusal ran live and correct; the whole-path run from a clean HOME menu crashed the console at the launch (cause not established, written up in the #47 section), so the clean-start and quick-plaza whole-path runs and the "Careful!" frame are not done. The commit messages name the Sonnet 5.5 co-author, not the Opus line the brief spelled out.
- `review_fast` on #23/#47 round 3 (c12fd33): glm-flash request changes, one medium shown by execution (a process exiting mid-read re-paginates the list, and the wrap check, which compared only the first pid, ended a short read as clean), two notes; deepseek-flash approve with three lows (shop26 lane busy, deepseek its stand-in). Adjudicated by the orchestrator after round 3, no further round: the medium fixed (after the wrap the read takes a second lap over every page and refuses unless each page matches the first lap pid for pid; witnessed by tests that fail on c12fd33), the header's overclaim about the screenshot eye corrected, the volume-walk test given its fake input client so the re-anchor no longer builds a real one. Left as disclosed: a re-anchor DUP sent while a failed close leaves the overlay open, an overlay already open at entry (no chord counted, no DUP), and a failing re-anchor send escaping as an exception (all fail safe, none a false clear).
- Haiku `reviewer` on the first form of that fix (abd4819, which compared only the wrapped page with page 1): FAIL, shown by execution. An exit behind the cursor on page 2 or later still passed a short read. The orchestrator replaced it with the second lap; four exit timings (each DRIGHT after page 2 is read, across both laps) refuse, and all four pass on abd4819. Also taken: "exited" not "exited or started" (an insert only duplicates rows, which the order check refuses), "pid for pid" not "row for row", and no pinned message text in the test.
- Haiku `reviewer` on 0503e1e (the second lap): pass with nits; a sweep of 5,045 single-event and 25,940 two-event cases (exits at every press and read, lost and doubled presses in both laps, lists of 1 to 60 pids) found no silent short read, against 288 on abd4819. Correction to the line above: an insert does not always duplicate rows; one ahead of the cursor is simply listed, and one behind it is caught by the second lap. Also corrected: the docstring and README now say an exit after its page is read is what differs, and a list of p pages costs 2p-1 page presses, not twice p.
- `review_fast` on 0503e1e: glm-flash and deepseek-flash approve (shop26 lane busy); taken: the second lap also compares start times (a "Zombie" start time still matches), so a recycled pid would differ (glm low), and the test comment now describes each exit timing (deepseek note). Left: no test drops a press in the second lap (the Haiku sweep showed it refuses).
- Haiku `reviewer` on b66e7a0: pass with nits, all wording: an exit that leaves a Zombie row matches (only a removed row differs), and a recycled pid differs only if its page is re-read after the recycle, so "a recycled pid would differ" in the line above overclaims; docstring, README and test comment corrected.
- `impl` (Sonnet) on #51 stage 1c: complete, with 7 acceptance checks run; resumed from a previous session's partial work after a rate-limit stop. Not started at `implement_single`: the acceptance is corpus A/B and player-trace runs over archives not in the repository. It worked in the main tree while five commits landed under it (its own report flags this), and its runs collided with a shared goldens re-capture and the ab-verify lock.
- `review_fast` on stage 1c: glm-flash request changes (one medium: a caesar_core-only caller got zero-length notices because Csar passed a binding with no models; lows: changelog line, unbounded per-tick vector under a crafted tempo, dumps folder swept into the snapshot); shop26 lane busy. Haiku `reviewer`: FAIL on the same medium, minors on muted zero-length notes taking one tick (kept: the player schedules no sound for them) and the check script's exit codes. The orchestrator fixed the medium (no binding without a factory), added the changelog line, bounded the model at 2^24 ticks, and made any script error exit 2; the A/B set was re-checked identical.
- Haiku `reviewer` on the committed stage 1c (5b81a6d): pass with nits; taken: held-tie length computed in 64 bits, the pass-1 model freed before pass 2, the check script's no-trace paths exit 2, the bound described as an hour or a tick count, the changelog names the stderr change. Left: a note whose sound outlasts a tick-bound stop is marked held (only at tempos where 2^24 ticks fall inside the hour).
- `impl` (Sonnet) on #42 item B: complete with a two-way corpus census (93 archives by `--zones`, 41,091 sample references by an instrumented converter). Not started at `implement_single`: the verdict needed a census over archives not in the repository.
- `review_fast` on #42 item B: glm-flash and deepseek-flash approve; Haiku `reviewer` pass with nits. The orchestrator merged it after #51 stage 1c (conflicts in the round-trip tool and the changelog), guarded the instrument walk's lookup, stated the player's refusal in the changelog, and added the diag-smoke fixture.
- `impl` (Sonnet) on #61: complete, no code change (already fixed by #51 stage 1c), a tie-case regression check added. Not started at `implement_single`: investigation against corpus archives and an older build. Orchestrator reviewed the tools-only diff and ran the check (6/6).
- `impl` (Sonnet) on #4: complete with an INFO + execution census, trace A/B over 45,150 sequences, ab-verify, mid_trace_compare and per-net gate runs. Not started at `implement_single`: acceptance is corpus censuses and A/B over archives not in the repository.
- `review_fast` on #4: shop26 and glm-flash approve (lows: warning position one word early, an overstated count reads into the next subtable); Haiku `reviewer` pass with nits. Taken: warning position, changelog rewritten with the render impact and the evidence moved here, handoff plan marked implemented. Left: the overstated-count read (recorded above).
- `impl` (Sonnet) on #59: complete with a vgmstream comparison, a 35,836-file census, eleven decoder mutants and per-net gate runs, then two review-fix rounds by the same agent. Not started at `implement_single`: acceptance needed vgmstream and corpus runs the container lacks.
- Reviews on #59: round 1 Haiku `reviewer` FAIL (input overwrite by a folder route; `-o` cross-input clobber), shop26 and glm-flash approve (glm low: output over another input); round 2 Haiku FAIL (identity check lost: hard link, APFS case), glm high (archive extracts over a loose input), shop26 lows; round 3 Haiku FAIL (an archive in its own output folder refused), deepseek-flash medium on the same plus the folder-claim hard-link limit (accepted, documented), glm low (changelog example). The orchestrator fixed round 3 itself (owner exemption, `.log` claim, fixture, changelog), per the after-round-three rule.
- `impl` (Sonnet) on #6: complete across three rounds (format census, corpus round-trip, A/B, mutants, the stale-copy census). Not started at `implement_single`: acceptance needed the corpus and a format census the container lacks.
- Reviews on #6: round 1 Haiku FAIL (archive-fatal damage, last-copy resolution), glm-flash request changes (pan law, volume law), shop26 approve; round 2 Haiku FAIL (duplicate writes vs comments, undisclosed centre step, later-group resolution lost), glm-flash lows, shop26 approve; round 3 Haiku FAIL on one notice-ordering bug, fixed by the orchestrator under the after-round-three rule.
- `implement_single` (GLM-5.3, `no_build`) on #67: patch applied clean, built first time, fixtures failed first. Reviews: deepseek-flash request changes (medium: case-only label collision refused mid-loop; lows: unchecked SMF write, missing fixture and docs), shop26 lane busy (degraded), Haiku `reviewer` in parallel. The orchestrator fixed the findings (case fold, write check, fixture, README/CHANGELOG/HISTORY). Round 2 on the fix: deepseek-flash and glm-flash approve (shop26 busy); lows taken by the orchestrator (fclose checked in `smfWriteFile`, refused-label fixture, CHANGELOG states the archive stop, header and HISTORY wording); Final Haiku `reviewer` on 1185017+936f524: pass with nits; taken (comment no longer claims reserved names are refused, empty label falls back to its index, README fixture list, the #59 HISTORY line restored per append-only); left: the fixtures pin the documented `_2` file name (that name is the contract), non-ASCII case pairs fold unequal (same limit as `KeyOf` and the wave-sound fold) and the unchecked `.bcseq` dump ofstreams in Csar/Cgrp (pre-existing).
- `impl` (Sonnet) on #65: complete (FluidSynth source + render experiment across four bank-select modes, corpus census tool, mutants, per-net runs). Not started at `implement_single`: the design question needed FluidSynth renders and corpus runs the container lacks. Reviews: shop26 and glm-flash approve (lows: HISTORY section missing, census archive check taken; reader robustness and phdr order left, pre-existing or caesar-output-only); Haiku `reviewer` in parallel.
- `impl` (Sonnet) on #60: complete, no code change (classifier in scratch, byte-identical instrumented run, per-class table). Not started at `implement_single`: a corpus classification needs the corpus and a build. Follow-ups filed: #69; seed list on #1.
- `impl` (Sonnet) on #37: complete (instrumented census, ten fails-first fixtures, A/B, roundtrip). Not started at `implement_single`: the census needed the corpus and a build. Reviews: Haiku pass with nits, shop26 and glm-flash approve; the orchestrator took the HISTORY section, the ASCII qualifier and the contract wording, and filed the group-fallback bypass.
- `implement_single` (GLM-5.3, `no_build`) on #71: patch applied clean; one compile error (leftover call) fixed by the orchestrator, no relaunch needed. Round 1: Haiku FAIL, deepseek-flash and shop26 request changes, all on the same external-wave-archive premise; fixed by the orchestrator (review fix on a change in hand). Round 2: Haiku pass with nits, glm-flash approve, shop26 comment; pre-existing findings filed as #72.
- `impl` (Sonnet) on #17: complete (VM loop frames, `--loops`, `--no-counted-repeats`, `loop_check.py`). Not started at `implement_single`: it needed corpus trace digests and renders the container lacks. Round 1: Haiku FAIL with two reproduced rewind bugs, third-party approve; the same `impl` fixed them with a reach log. Round 2: Haiku pass with nits, glm-flash approve (lows: "runs out" wording taken, summary wording taken, reach-log memory bound accepted and documented); shop26 still running at commit.
- `impl-opus` on #42 item A: complete (Session 9 disassembly, census, PutNoteFields, fixture fails first). Started at `impl-opus`: reverse-engineering class. Reviews: glm-flash and shop26 approve (lows: unknown table type dropped instead of failing the bank, pad position, stale comment, README; taken by the orchestrator at merge); Haiku `reviewer` on the fixes: pass with nits (taken; player zone fall-through left, recorded).
- `impl` (Sonnet) on #43: complete (manifest, checked writes, 13 fixtures, long-path measurement, Linux build). Not started at `implement_single`: it needed live iteration on a Windows build, the manifest and file-system behaviour, and corpus runs. Reviews: Haiku FAIL and deepseek-flash request changes on the same `.sf2` close gap, glm-flash approve; fixed by the orchestrator at merge; Haiku on the fix: pass with nits (left: a non-stream sf2cute exception, a duplicated message literal).
- Orchestrator on #73 (about 30 changed lines with the fixture, under the brief threshold). Reviews: glm-flash and shop26 approve (lows: stale handoff line, comment address; the untracked console dumps swept into the snapshot, now excluded locally); Haiku `reviewer` pass with nits (empty-range notice, line lengths; taken).
- Orchestrator on #79 (play-goldens invocation list and manifest rows; a harness config edit). Haiku `reviewer`: pass with nits (two stale counts, taken).
- `implement_single` (GLM-5.3, `no_build`) on #72: patch applied clean, built first time, both fixtures failed first. Reviews: deepseek-flash comment and shop26 approve, Haiku `reviewer` pass with nits, all on the unchecked last suffix step; fixed by the orchestrator (review fix on a change in hand) with the CHANGELOG and comment trims; Haiku round 2: pass with nits (stale comment taken). Follow-up filed: #81.
- #3 (2026-11-29): impl (Sonnet) in a worktree; not started at implement_single because it needed corpus A/B iteration and disassembly cross-checks in the worktree. Round 1 Haiku FAIL (mode 3 over a release tail), round 2 FAIL (a fixture pinned the tie/mono release gap, folded in as #80), round 3 pass with nits; review_fast (glm-flash + shop26) approve each round.
- #80 (2026-11-29): impl (Sonnet) in the same #3 worktree; not started at implement_single because it continued the #3 corpus A/B iteration in place. Haiku pass, review_fast approve.
- #81 (2026-11-29): orchestrator (about 15 lines of C++ plus a fixture, under the brief threshold). reviewer (Haiku) pass with nits (it also ran caesar on a corpus archive without -o; litter removed, complaint logged); review_fast shop26 + glm-flash approve (stale Cgrp comment fixed).
- #76 (2026-11-29 to 11-30): implementation and review round 1 by an earlier session (uncommitted patch; Haiku `reviewer`, deepseek-flash and shop26, fixes applied). This session, orchestrator: the three exit and span rules with their fixtures (each a fix to output of the change in hand, found by decoding the A/B), a removed probe build, the classification scripts, docs. Not at `implement_single`: every step needed the corpus A/B and decoded `.mid` pairs. Round 2: Haiku FAIL on the stale loop frame (settled by the probe: 0 corpus cases), deepseek-flash request changes on two mediums that misread where CC117 is written, shop26 approve; lows taken (comment, player-side case, wording). Round 3 on the final code: Haiku pass (eight notes, all taken: one malformed-jump fix in the reading, seven wordings), shop26 approve, deepseek-flash comment; lows taken or recorded above. `researcher` (Haiku) on how players read several marker pairs: sourced table for three players, two unconfirmed and said so; it became #90.
- #76 `review_final` on 703c30d (2026-11-30): qwen-max approve, dgx comment, four lows between them; neither built or ran the project (it does not build in the container), and both hand-traced the fixtures. Taken by the orchestrator in a follow-up commit (a reorder of two tests, a comment, a stale README paragraph); the fourth was a question, answered by a probe build (no corpus case) and recorded on #91.
- #31 logo (2026-11-30): `art-sonnet` twice, in parallel, for the four mockups (side-on pair 38 min / 343k tokens, top-down pair 33 min / 320k tokens); both done first try, no escalation. Started at an art agent, not `implement_single`: drawing is judged by eye from rendered PNGs, which the container cannot make. The revision the owner asked for, the small-size drawing and `logo.sh` were the orchestrator's (about 30 lines of SVG each; a brief would have cost more than the drawing). Three gate rounds, each `review_fast` (shop26, glm-flash) beside the Haiku `reviewer`. Round 1: glm-flash request changes (medium, run: no `eol=lf` for `.sh`, a CRLF checkout breaks the script), Haiku pass (medium, run: `look` wrote into a folder git does not ignore; lows: a grey wedge and a spur at the rim ends at 1024 px, a wrong INKSCAPE silently replaced, Inkscape's output discarded), shop26 approve; all taken. Rounds 2 and 3: every reviewer approve or pass, lows only (suffix check, exit codes, an empty log line, `.githooks/**`, comment wording), all taken; the two after round 3 (one exit code, one comment) adjudicated by the orchestrator. Out-of-scope find by the Haiku reviewer: the pre-commit hook is mode 100644 in the index (#93).
