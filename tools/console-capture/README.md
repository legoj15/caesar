# console-capture — hands-free New-3DS audio capture harness

Turns the capture loop that has cost a human session each time — build → SD →
navigate → record → hand over WAVs — into a scriptable pipeline. Reuses the
`n3ds-mcp` server (`E:\GitHub\3ds-mcp`) **by import, never by copy**: input
injection (Rosalina InputRedirection), NTR screen capture, the Rosalina text
readout (the fork's command channel), and file-service transfer. The audio side
is `ffmpeg`/dshow off the Scarlett 2i2 line feed; the loop ends by handing the
captured WAV to `tools/console-tolerance` for a PASS/FAIL verdict.

This is the engine for the roadmap's *Console-in-the-loop automation* item.
**Live shakedown run 2026-07-18** — the volume override, the HOME→plaza
prefix, the plaza music-player path and the deploy semantics below are all
console-verified facts, not transcriptions.

## Pipeline stages

Each stage is independently callable on `ConsoleCaptureSession` and returns a
`StageResult` (truthy iff it succeeded, with a machine-readable `.data`):

| Stage | Method | What it does |
| --- | --- | --- |
| 1. preflight | `preflight()` | File service reachable + NTR stream healthy; re-applies the Rosalina volume-override pin **closed-loop against the text readout** (every press verified from the cursor text, the value read back from the `Value: [NN%]` row). |
| 2. deploy | `deploy(bcsar)` | **Verify-first**, straight over the file service (`/luma/titles/` content lane, port 4952 — **no ftpd**): `ftp_get` the remote back and sha256-compare — identical bytes = "already deployed, verified" with no write; differing bytes are pushed then re-verified. Refuses a >16 MiB cartridge **before** transferring, and names a missing LayeredFS directory (the lane has no MKD). |
| 3. navigate | `navigate(path, verifier)` | Data-driven plaza navigation; sends input + grabs an NTR frame per step, aborts at the first checkpoint the verifier rejects. A step with `repeat_until_max > 0` is **closed-loop**: it verifies first, repeats its taps until the expectation holds (at most that many times), and its checkpoint records how many repeats were pressed; a frame that never arrives (the eye timed out) is an eye error there and sends no press. A step with a `state_check` asks the session a question no screen answers reliably instead of grabbing a frame, BEFORE its own taps (the path's first step: is software suspended under HOME?). Before the first tap the whole path is pre-flighted and refused with a `ValueError` naming the step if a closed-loop step has no predicate, a `template` picture will not load or does not match its region, a `state_check` name is unknown, a `state_check` shares its step with an `expect` (the frame would be skipped without a word), or a `source` names no eye. |
| 4. record | `record(out, passes, ...)` | ffmpeg/dshow capture of N passes' seconds, then a **level/noise assertion** (peak window, noise floor, both channels present; loud fail on clipping/silence). |
| 5. verdict | `verdict(capture, render)` | Runs `console_tolerance.py`; maps exit 0/1/2 → PASS / out-of-tolerance / harness-error. |
| 6. perturbation A/B | `perturbation_ab(...)` | Records the same pass twice, NTR streaming **on** then **off**, and reports whether the audio moved beyond noise (proves the stream doesn't perturb the DAC). |

## Rig constants (calibration memory + live measurements 2026-07-18)

- Device `Analogue 1 + 2 (Focusrite USB Audio)`, 48 kHz / 16-bit stereo.
- ch0 = 3DS **LEFT**, ch1 = 3DS **RIGHT** (NOT reversed); knob mismatch +0.045 dB.
- **Rosalina volume override = 65 %** (`ROSALINA_VOLUME_OVERRIDE`), measured
  with the **Windows recording volume at 100 %** (which never needs touching
  again): battery-v2 pilot peaks −6.4 dBFS, channels matched ≤0.09 dB, zero
  clipping. Taper ≈0.35 dB/% around the operating point (70 % → −4.1, 60 % →
  −7.6). The override replaces the analog slider entirely.
- Peaks target ~−6 dBFS (±3 dB window); noise floor −67.8 dBFS-rms measured →
  assertion fails a quietest-window floor above −55 dBFS (hum guard).
- Battery pass: v1 ≈ 23.5 s both tracks; **battery v2: A ≈ 36.1 s, B ≈ 85.8 s**
  (`SECONDS_PER_PASS_V2`).

## Console facts the harness encodes (live-verified 2026-07-18)

- **The Rosalina volume walk**: open chord → root cursor resets to the top →
  `System configuration...` → `Control volume` → `Y` toggles the override
  (the `Value:` row only exists while ENABLED), DLEFT/DRIGHT step ±10,
  DUP/DDOWN ±1, `A` applies (screen shows `Success!`). Driven closed-loop by
  `RosalinaMenuDriver` over the readout; `get_screen` cannot see the overlay
  at all (the menu freezes the GPU), which is why the readout is the only eye.
- **Two input hazards around the overlay**: the open chord **leaks its DDOWN**
  into the app underneath (re-anchor navigation after any menu round-trip; the
  session does so for its own two, the preflight's volume walk and the
  process-list look, with one compensating `DUP` per chord, see the start-state
  contract below), and for ~1 s after the close pulse the resuming app
  **drops inputs** (`POST_MENU_CLOSE_DEADZONE_S` waits it out). The readout can also stall past
  its own retry budget during open/close transitions — the driver's tolerant
  reads absorb that.
- **HOME→plaza prefix**: saturate DLEFT (12×), then 2× DRIGHT — StreetPass
  Mii Plaza is the **3rd tile** in the 2026-07-19 layout (leftmost = NTR CFW,
  then Homebrew Utils, then Plaza; it was the 4th tile / 3× DRIGHT on 07-18).
  The HOME layout is **user-mutable** (tiles move as software is added/removed),
  so the DRIGHT count is best-effort — the top-screen **plaza-banner checkpoint
  is the real guard**, and a wrong count fails there loudly rather than
  launching the wrong tile. The checkpoint fires *before* the launching A.
  (Today that checkpoint is prose-only — it proves a frame arrived, not that
  the banner is the plaza's; see the follow-ups.) Fresh
  launch: splash + "Please wait" (~11 s), then whichever of a "Careful!"
  modal ("Play" preselected; seen in July, **not in the three fresh launches
  that finished on 2026-11-28** — quick plaza with a card, quick plaza bare,
  walkable with the title card — so what shows it is unknown and no frame of
  it exists), a
  **title card** (it belongs to entering the walkable view) and the
  **announcement cards** (ONE `A` each; the count varies per launch, so no
  fixed press list can know it — an
  extra `A` past the last card opens your own Mii's menu, `B` backs out) is
  due — often none.
  `clear-modals` therefore runs **closed-loop** (`NavStep.repeat_until_max`,
  bound 9: the "Careful!" modal, the title card and seven cards): it grabs a
  frame and verifies FIRST — a plaza that is already there presses nothing —
  then presses one `A` per repeat (2500 ms after each A), re-verifying after
  each, failing at its bound if the plaza never shows. The modal is part of
  this loop and not a press of its own, because it is not always there: a
  launch into the quick plaza on 2026-11-26 showed no modal and no cards, and
  an unconditional `A` would have opened the game under the cursor.
  **The predicate** (measured 2026-11-26 from three real-console frames off
  the NTR/JPEG stream, so "white" tolerates 225–255 per channel): the
  top-screen **name-label region `(126, 221, 24, 14)`** reads white only on
  the walkable plaza (title card ≈ (2, 46, 16), card ≈ (38, 81, 53)), and the
  **card-margin region `(30, 40, 40, 150)`** reads white only while a card is
  up (plaza ≈ (89, 185, 102)). The step targets the walkable plaza through the
  name-label region (`PLAZA_MAIN_EXPECT`; the engine default verifier,
  `RegionMeanVerifier` wrapping `AcceptingVerifier`, identity-checks any step
  carrying a `mean_rgb` hint). Passing an integer `modal_clear_a_presses`
  keeps the old fixed-count press list, for a caller with no usable eye.
  **The "Careful!" modal is not in the predicate's evidence.** The loop passes
  only when the name label reads white, and every overlay seen dims the whole
  top screen (title card, announcement card and the "Please wait" box all read
  dark there), so a modal of the same family keeps the loop pressing. A modal
  that drew a white box exactly over `(126, 221, 24, 14)` would pass it early
  (nobody can say, with no frame of it). The next step, `enter-quick-plaza`,
  is a second gate: its tab region reads white only in the quick plaza, so a
  path still behind a modal (whose input swallows the toggle touches) fails
  there after two touches instead of reaching `Y`.
  `tests/fixtures/real/` holds crops of REAL frames at the predicate regions
  (cut with `frame_tool.py`; four distinct name-label crops: title card,
  announcement card, walkable view, quick plaza; two tab crops: walkable,
  quick; two track rows, the neighbours of Dark Room, whose own crop is the
  `reference/` template) and the tests run the predicates and the clear loop
  on them.
  **Two plaza views (measured 2026-11-26).** The plaza opens either in the
  walkable view (the crowd; top-right "Y Mii Filter") or in the quick plaza
  (your Mii alone; a "Y Switch Icons" tab on the bottom screen), and it
  appears to remember which. The name-label region is white in BOTH (the
  label reads your Mii's name in one and "Plaza" in the other), so the clear
  step passes in either. The step after it, `enter-quick-plaza`, looks at the
  bottom screen at `(60, 6, 24, 10)`: (233, 233, 233) in the quick plaza,
  (61, 133, 118) in the walkable view. If it reads walkable it touches the
  green button on the bottom screen's left edge, which enters the quick plaza
  in one touch (run by hand on the console; from the quick plaza the same
  button needs touch then `A`, and the walkable view it leads to opens with
  the title card). Only then is `Y` "Switch Icons"; in the walkable view it
  opens the Mii filter. The closed-loop steps have run against real-frame
  crops and by hand, step by step. The one run of the whole path on the
  console (2026-11-28, below) ended in a console crash at the launch.
- **Music Player**: press `Y` ("Switch Icons") to swap the bottom grid from
  StreetPass GAMES to plaza FEATURES — the games grid never contains it —
  then touch (52, 172) (row 3 col 1, the music note): touching a tile selects
  + names it on the top screen *without* launching; `A` opens it.
- **Track list and the DDOWN counts** (walked and read on the console
  2026-11-28; the cursor starts on Entrance; `PLAZA_TRACKS`): Entrance 0,
  **Main Theme 1 = battery A** 1, Main Theme 2 2, … Main Theme 6, ???,
  Salesbunny, StreetPass Birthdays, VIP Room, Puzzle Swap ×4, then the Find Mii
  tracks (Title, Palace Theme, Kidnapped!, Captive Mii, Venture Forth, To
  Battle Heroes!, Current Results, Fight On Heroes!), and **"Find Mii - Dark
  Room" = battery B at 23**, then Armored Fiend, Ultimate Ghost. At the
  harness's own timing (80 ms hold, 300 ms wait) 22 presses landed on "Fight On,
  Heroes!" and 23 on "Dark Room", twice. The July count of 22 was wrong, and
  no count is proof (two short walks that day moved two rows further than the
  presses sent), so `PLAZA_TRACK_CHECKS` gives Dark Room a **real checkpoint on
  the highlighted row** — `RegionMeanVerifier`'s `template` predicate against
  `reference/track_find_mii_dark_room.png`, a crop of a real frame — verified
  BEFORE the A that plays: one row off stops the path with the track unplayed.
  Measured on four real frames, the same row twice differs by 0.0 and two
  different rows by 17–23 (mean per-channel absolute difference), against a
  limit of 6. The first three rows sit in the first screen of the list, where
  the highlight is elsewhere; they keep the count only.
  `navigate --track "Find Mii - Dark Room"` takes it.
- **Start-state contract**: the HOME menu with **no suspended software**. The
  path's first step (`home-ready`, a `NavStep.state_check`) checks it before any
  navigating input, because the path's next tap is the HOME press, which
  **resumes** suspended software. The check reads Rosalina's process list
  (`RosalinaMenuDriver.list_processes`: text, 18 rows a page, DRIGHT pages and
  wraps; no screen is read, so the HOME theme does not matter). Nothing
  suspended means every process is one of the 39 known system modules
  (`SYSTEM_PROCESS_NAMES`, read off a clean console). Any other name refuses,
  naming it (a suspended plaza shows as `MEET` plus an `nfc` helper), and so does
  a list that cannot be read whole: "could not tell" must stop the path too.
  Close suspended software with HOME → `X` → `A`; resuming a suspended plaza
  skips the splash and modals, which the encoded path does not model.
  **It is on by default**, also under the fixed-count `modal_clear_a_presses`
  override (it needs no eye); `--no-home-check` (`home_check=False` on the path
  builders, `SoundTestProfile.home_check`) skips it, and then the path starts
  with the HOME press and you own the precondition.
  - *What it sends:* the overlay's own input (the open chord L+DDOWN+SELECT, then
    DDOWN, A and DRIGHT presses the overlay consumes, then the close pulse) and,
    once the overlay has closed, **one compensating `DUP` per chord sent** to the
    HOME menu (next point). No HOME press and no touch, so a refusal leaves a
    suspended title suspended. The list is read from text, and refused rather
    than read short: a DRIGHT that does not move the screen, a wrap that does not
    return to the first pid or comes before a short page, pages that go backwards
    or past a short page, a page that starts more than a page of pids after the
    last one (a skipped page, below), a torn snapshot that stays torn, a
    truncated or row-overflowed readout, and any row that does not parse. A
    `Zombie` row (an exited process, printed where the start time goes) is a
    process like any other, not an error. The cost is a refused run where a retry
    might have worked; in particular a console holding an exact multiple of 18
    processes always refuses, because the wrap after a full last page cannot be
    told from a screen that never moved (the message says so; check by hand and
    use `--no-home-check`).
  - *Re-anchor:* the overlay's open chord reaches the HOME menu underneath, DDOWN
    included, and the prefix that follows (HOME, 12 DLEFT, 2 DRIGHT) is
    row-relative (DLEFT saturation fixes the column only), so a cursor left a row
    down would launch the wrong tile. Both overlay round-trips the session makes,
    the look and the preflight's volume walk, therefore end with one `DUP` per
    chord the driver sent (a re-sent chord is undone twice), through the shared
    input client, whatever the outcome. **Unmeasured:** that a `DUP` from the top
    row of HOME is a no-op is the owner's account, and has not been tried on the
    console; if it moved the cursor (a wrap to the bottom row, say) every run
    would start a row off. A HOME layout with the plaza on a lower row needs the
    prefix made row-absolute instead.
  - *Residual risk, a skipped page:* a DRIGHT that landed twice skips a page, and
    the list offers no cheap way to see it: Luma draws only a title and the rows
    (and the console's IP while its GDB server runs), so there is no page
    indicator, and the readout epoch counts glyphs drawn (the screen redraws only
    on a key press or a process change), so it can tell that a press did nothing
    but not how many presses landed. What the read uses instead costs no extra
    read: pids only increase down the list, so a skipped full page leaves a gap
    of at least 19 pids, which refuses. That holds only while the pids really
    do increase and the gap is not already large at a page boundary; on the one
    console read the system modules held pids 0..38 with nothing between them.
    A console whose pids jump by more than a page exactly at a page boundary
    would be refused (use the opt-out).
  - *A list that changes mid-read:* a process that exits during the read
    re-paginates the list and slides the row after its page boundary into a
    page already read, with every page-to-page check still holding. So after
    the wrap the read takes a second lap over every page and compares it with
    the first by pid and start time (a start time turned "Zombie" still
    matches); any difference, or a lost press, refuses. An exit that removes a
    row already read shows, because the second lap reads the list as it stands
    after the exit. A recycled pid shows only if its page is re-read after the
    recycle. The cost is 2p-1 page presses
    for a list of p pages, instead of p.
  - *Not run on the console:* only the first version of this look (commit
    `cfce184`: a lenient row parser, the first-pid wrap test alone, no
    torn/truncated checks, no `DUP`) has run on hardware, once, and it refused a
    suspended plaza correctly. **Nothing added since — the strict row parser, the
    torn/truncated checks, the page-order and gap checks, the lost-press check
    that reads the screen it re-read, the compensating `DUP` — has been run on
    the console.**
    The strict parser refuses any row it does not recognise, so a row layout the
    offline fakes do not model would refuse every run; from the fork's
    `process_list.c`, two such layouts exist (a `( ) ` / `(x) ` checkbox column
    while Luma's GDB server runs, and no start time at all on a Luma release
    build); neither is accepted. Those are refusals, not false clears.
- **Running beside an n3ds MCP session**: the video port is a single bind
  (below), so a run with an agent's MCP attached has no NTR frames. `--eye-dir
  DIR` swaps the checkpoint eye for `DirectoryScreenSource`: each checkpoint
  waits for the next PNG that lands in DIR (the MCP's `get_screen` saves one
  per call — `both` as a 400x480 image, which `screens_from_image` splits) and
  verifies it with the normal predicates. A frame saved before the checkpoint
  began is never used. `-v` prints every checkpoint. The agent keeps calling
  `get_screen` while the run waits; nothing else touches port 4951 meanwhile.
- **Crash at the first whole-path run (2026-11-28, cause not established).**
  Driving the whole path once (the look, the HOME→plaza prefix, the launching
  `A`) ended with the console leaving the network about 12 s after the launch
  and restarting; Luma's newest dump was a fault in the process manager's kernel
  context (`pm`), not in the plaza or the plugin. That run had read the process
  list twice in a minute, which three earlier by-hand reads that day did not
  cross; so the read is a suspect only by being new. Not reproduced, not
  cleared. The dump details are in `docs/HISTORY.md` (#47).
  **A candidate cause, found in the fork's source and not a verdict:** the
  process-list row formatter (`sysmodules/rosalina/source/menus/process_list.c`
  line 97, upstream Luma code) `sprintf`s `"%lums"` plus 15 spaces and a newline
  into a 24-byte stack buffer, which overflows for any start time of six or more
  digits (`MEET`'s eight-digit time writes 3 bytes past the end). Every list
  read draws such rows. The crash dump names `pm`, not `rosalina`, so the link
  between the two is unproven.
  **Decision for the owner:** the look has an explicit opt-out
  (`--no-home-check`) and is on by default only until it has been tried under
  supervision. After an owner-present repro (read, close, launch by hand; then
  the harness's prefix alone), keep it default or flip the default
  (`SoundTestProfile.home_check`, `plaza_entry_steps`).
- **Deploy semantics** (hardware-verified 2026-07-19): the boot-time Rosalina
  file service (TCP 4952, on at boot in dev mode) now has a **STOR-only
  `/luma/titles/` content lane** (16 MiB ceiling), so `deploy` pushes the
  cartridge straight over it — **ftpd on :5000 is retired** (still reachable via
  `N3DS_FTP_PORT=5000`, but nothing requires it). STOR streams into
  `<target>.n3dstmp` and publishes by delete-then-rename, so a dropped link no
  longer destroys the installed cartridge; RETR (the verify read) is always
  allowed. Two lane facts `deploy` guards for you: **the 16 MiB ceiling is
  checked client-side before any bytes move** — an oversize STOR is otherwise
  only refused *after* streaming the whole file (≈149 s for 16 MiB; a slow STOR
  is not a hang) — and **there is no MKD**: the lane replaces bytes at an
  existing path only, so the LayeredFS directory tree must already exist on the
  SD; a STOR that fails on a missing parent directory is reported with that
  explicit cause. The content lane is also **overwrite-only forever** (STOR-only,
  no remote delete) — fine for a fixed cartridge path.
- **Deploy and NTR are mutually exclusive** (live-measured 2026-07-19): a
  sustained STOR **dies within seconds while NTR-HR is streaming** — a 6.1 MB
  push aborted at 8 KB, a 1 MB staging push at ~144 KB after 3 s, `WinError
  10053` both times; the same 6.1 MB push on a quiet radio (post-reboot, no NTR)
  finished in 45.6 s at 131 KB/s. Tiny (~16 B) STORs survive, and **RETR of a
  6 MB file works fine under NTR**. So `deploy` guards the *write* path: when
  bytes differ and a push is needed while the NTR stream is up, it **refuses
  fast** with a "stop the stream / reboot first" message instead of streaming a
  few KB and dying on a bare socket error. The verify-only path (identical bytes)
  still succeeds with the stream up, since RETR is unaffected. **Workflow
  implication:** deploy on a quiet radio — push the cartridge *before* bringing
  NTR up, or stop NTR / reboot, then deploy, then start streaming.
- **NTR stream is a single bind**: the console always streams video to host
  UDP 8001, so the harness and an interactive n3ds-mcp session can never both
  own frames. Standalone runs own the stream; running *alongside* an MCP
  session means injecting a stub NTR eye (`ntr_client=`) and letting the
  session verify screens independently — the underlying `NTRClient` is the
  identical class the MCP server runs (`--eye-dir` is that: see "Running beside
  an n3ds MCP session"). Related: **the 4951 command channel
  serves one reader at a time** — a concurrent `console_status` /
  `read_rosalina_menu` from the MCP session can starve the harness's readout
  for >1 s (live-observed). The driver's outer read retries absorb it, but
  don't query 4951 from the session while a volume walk is in flight.
- **Per-step screen sources (the `ScreenSource` seam)**: each `NavStep` names
  the eye that grabs its checkpoint frame via `NavStep.source`, defaulting to
  `"ntr"` (live video, non-invasive). It is a **per-step opt-in, never a global
  swap**. The one alternative is `"rosalina-screenshot"`: open the Rosalina
  menu → "Take screenshot" (dumps the frozen app framebuffers as uncompressed
  BMP to `/luma/screenshots/`, named `YYYY-MM-DD_HH-MM-SS.mmm_top.bmp` / `_bot`
  / `_top_right` when 3D is on) → close → fetch the BMP over the file service →
  decode (higher fidelity than the JPEG NTR stream; ~30 s/look). The file is
  found by **set difference** (list the dir before, take what *appeared* after),
  **not** newest-by-name — the directory accumulates litter stamped with bogus
  future dates (RTC weirdness, 2030/2031) that a name sort would pick first; if
  no new BMP appears, the eye returns `None` rather than guessing. It is driven
  blind by the same `RosalinaMenuDriver` over the 4951 readout the volume walk
  uses. Three constraints are **enforced as code guards**, not just prose:
  (a) opening the menu freezes the app, so the eye **refuses mid-record**
  (wired to the session's record state); (b) the open combo leaks its buttons
  into the app underneath (DDOWN is inert at the plaza card boundary; L/SELECT
  there are unverified), so a step must set **`menu_leak_safe=True`** before this
  eye may run at its position; (c) it drives the *shared* 4951 reader, so it
  relocates the single-bind exclusivity off NTR rather than removing it.
- **Sound-test profile (`SoundTestProfile`)**: everything true of one title's
  sound test lives in a profile, as data, so a new title is one more instance
  and no change to the navigation code. A path is three parts and the profile
  supplies each: `entry_steps` (start state → the track list showing: a plain
  list of `NavStep`s for a title whose way in is fixed, or a callable for one
  that depends on settings — the plaza's, `plaza_profile_entry`, reads the
  HOME→launch prefix, the modal-clear mode and the music-player touch), the
  track select (`tracks` name → presses of `next_track_tap`, plus optional
  `track_checks` giving a track a real checkpoint on its highlighted row), and
  the play (`play_taps`, `playing_expect`). `stop_playback_tap` (`A` stops is
  a *plaza* law; None = no single-tap stop) and `seconds_per_pass` complete it.
  Register it in `PROFILES` and select it with `--profile NAME` (the track and
  battery names are validated against the chosen profile). `cfg.profile` is
  what `stop_playback()` and the CLI read. `PLAZA_PROFILE` is the default and
  the only real one; it builds exactly the steps the pre-profile code did. The
  plaza-specific steps (the card clear, the view toggle, the grid switch) are
  the plaza's `entry_steps`, not part of the generic path. Don't add other
  titles' profiles speculatively — fill one in only when its walk is actually
  verified on hardware. `frame_tool.py` measures and crops real frames for the
  predicates a new profile needs.

## The exact ffmpeg command

```
ffmpeg -hide_banner -loglevel error -nostdin -y \
  -f dshow -i audio=Analogue 1 + 2 (Focusrite USB Audio) \
  -t <seconds> -ac 2 -ar 48000 -c:a pcm_s16le <out.wav>
```

(`-ac/-ar/-c:a` pin dshow's default 48 kHz/16-bit stereo negotiation explicitly so
a driver-format surprise can't change the container.) Built by
`build_ffmpeg_cmd()`; `seconds = passes × seconds_per_pass (+ lead_in)`.

## Usage

Scriptable API (the primary deliverable):

```python
from console_capture import (CaptureConfig, ConsoleCaptureSession,
                             SECONDS_PER_PASS_V2, plaza_path_for_track)

cfg = CaptureConfig()            # reads N3DS_IP from the environment
cfg.n3ds.ip = "192.168.0.71"
with ConsoleCaptureSession(cfg) as s:
    assert s.preflight()         # includes the readout-verified volume pin
    assert s.deploy(r"build\cartridge-v2\sd\luma\...\MeetSound.bcsar")
    assert s.navigate(plaza_path_for_track("Main Theme 1"))
    rec = s.record("BATTERY_A_console.wav", passes=2,
                   seconds_per_pass=SECONDS_PER_PASS_V2["A"])
    assert rec, rec.message
    s.stop_playback()
    print(s.verdict(rec.data["out"], r"...\PREDICTION_battery_A.wav").summary())
```

Thin CLI:

```
python console_capture.py --ip 192.168.0.71 preflight
python console_capture.py deploy path\to\MeetSound.bcsar
python console_capture.py navigate --track "Main Theme 1"
python console_capture.py navigate --track "Find Mii - Dark Room"        # battery B
python console_capture.py navigate --track "Find Mii - Dark Room" --no-home-check   # skip the process-list look
python console_capture.py --eye-dir <get_screen PNG folder> -v navigate --track "Find Mii - Dark Room"   # beside an MCP session
python console_capture.py record BATTERY_A.wav --passes 2 --seconds-per-pass 36.1
python console_capture.py verdict capture.wav render.wav
python console_capture.py ab --passes 1
```

## Tests

Fully offline — the n3ds-mcp simulators (`SimInputSink`/`SimNTR`), a
state-machine fake of the Rosalina overlay (`FakeRosalinaMenu`, which the REAL
`RosalinaMenuDriver` walks end-to-end), fake ftp + fake ffmpeg + canned verdict
runners. **No live console, no real ffmpeg.** Run with the n3ds-mcp venv Python
(it has pytest + Pillow + mcp + `n3ds_mcp`; the system Python lacks them):

```
E:\GitHub\3ds-mcp\.venv\Scripts\python.exe -m pytest tools\console-capture\tests -q
```

Covers: pass-count→seconds math, the ffmpeg command shape, the level assertion
(good / silence / clipping / dead-channel / too-hot / noisy-floor), **file-service
deploy** (identical-skip, hash-mismatch, titles-lane targeting, missing-directory
hint, generic lane hint, oversize client-side refusal, exactly-at-ceiling,
NTR-streaming write refusal + verify-only-still-works), navigation
checkpoint-failure abort, the live-verified path structure, the **closed-loop
card clear** (one A per overlay then stop, already-at-plaza → 0 presses, stuck
card → fails at the bound naming the step, hint-less closed-loop step refused
before any tap, fixed-count override intact, the predicate ignores the caller's
verifier, the engine default checks `mean_rgb` on open-loop steps), the
**`ScreenSource`**
seam (Rosalina-screenshot set-difference fetch that survives future-dated
litter + BMP decode, no-new-BMP → None, mid-record refusal, leak-unsafe refusal,
NTR default, per-step opt-in, unknown-source error), the **`SoundTestProfile`**
(plaza path reproduced byte-for-byte, constant composition, config default,
stop-tap send, no-stop-tap no-op), the volume walk (happy / arbitrary start /
close-on-failure / step law / screen parse), the verdict exit-code mapping, and
the NTR on/off perturbation A/B. Added with #23 and #47: the **Process-list
start check** (page reading and wrap, real process rows of a clean and a
suspended console, refusal of a suspended plaza, a lost page press / a torn,
truncated or unparsable readout refused rather than read short, the check
run before a step's own taps and kept under the fixed-count override, the
`--no-home-check` opt-out, refusal before any navigation input, the chord's
leaked DDOWN undone by one DUP per chord sent, for the look and for the
preflight's volume walk — counted on the session's own shared input client,
not the fake overlay's private sink; a doubled DRIGHT that skips a page, a
`Zombie` row, a lost press after a torn re-read, a driver that cannot be built),
the **pre-flight** (missing or wrong-sized template, unknown state check or
screen source, a state check sharing a step with an expectation: refused before
the first tap), a **frame
that never arrives presses nothing** in a closed-loop step, the **plaza predicates on real-frame
crops** (`tests/fixtures/real/`), the **title checkpoint** on the Dark Room
row (a neighbouring row stops the path before the play), the `template`
predicate, `screens_from_image`, `DirectoryScreenSource`, and
`SoundTestProfile` as data (a toy title with fixed entry steps, selected by
`--profile`). `N3DS_MCP_ROOT` is no longer needed under a git worktree.

## Open follow-ups

- **Screen-verification predicates — reference data.** The engine default
  verifier (`RegionMeanVerifier` wrapping `AcceptingVerifier`) asserts a frame
  arrived at each checkpoint and identity-checks the steps that carry a
  `mean_rgb` or `template` hint. `plaza-main` (measured 2026-11-26; see the
  closed-loop card clear above) made the variable card boundary navigable
  closed-loop; the Dark Room row is the first `template` predicate. The
  remaining plaza `ExpectScreen`s still carry prose-only `note`s. **Needs
  console** to capture reference frames for them (e.g. the features grid, the
  playing state), cut with `frame_tool.py`.
  The `"rosalina-screenshot"` eye and the offline `ScreenSource` seam
  prerequisite are **done**.
- **Whole-path runs from each start state on the console.** Only the refusal
  with the plaza suspended has run (2026-11-28, correct), and with the first
  version of the look: the later changes to it (strict parser, torn/order/gap
  checks, the compensating `DUP`, the preflight's `DUP`) have not. The full
  path from a clean HOME menu crashed the console at its launch (see the crash
  note above), and the quick-plaza start has not run. **Needs console**, and the
  crash understood first. Also unmeasured: that a `DUP` from the top row of
  HOME does nothing.
- **A frame of the "Careful!" modal.** Never seen in the three fresh launches
  that finished on 2026-11-28 (it showed in July); see what shows it, capture
  it, and add its label region to the real-frame fixtures. **Needs console.**
- **The `select-plaza-tile` checkpoint is prose-only** (it proves a frame
  arrived, not that the top screen shows the plaza's banner), although the
  notes above call it the real guard against a wrong DRIGHT count. The banner
  is the tile's own art, so a `template` predicate on a crop of it (taken with
  `frame_tool.py`) would make the claim true.
- **The other track rows.** Main Theme 1 and 2 and Entrance keep the count
  only (the highlight is not on the fixed row there); the rest of the list has
  no row references. Only battery B has a title checkpoint.

## Notes

- `n3ds_mcp` is imported, not copied: works out of the box under the n3ds-mcp
  venv; otherwise found via `N3DS_MCP_SRC` or the sibling `..\3ds-mcp\src`.
- No numpy in-process — level analysis is stdlib `wave` (numpy is an optional
  accelerator only). The `console-tolerance` verdict runs as a subprocess, so its
  numpy dependency stays out of this harness.
