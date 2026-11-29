#!/usr/bin/env python3
"""console_capture.py -- the hands-free New-3DS audio capture harness.

Turns the capture loop that has cost a human session each time (build -> SD ->
navigate -> record -> hand over WAVs) into a scriptable pipeline. Every stage is
independently callable and returns a :class:`StageResult` with an explicit
success/failure and a machine-readable ``data`` payload:

  1. preflight   -- file service reachable + NTR stream healthy, and re-apply
                    the Rosalina volume-override pin (closed-loop against the
                    Rosalina text readout; live-verified 2026-07-18).
  2. deploy      -- push a cartridge .bcsar straight over the file service
                    (/luma/titles/ STOR-only content lane, port 4952; no ftpd),
                    verify-first: ftp_get the remote back and hash-compare, skip
                    if identical, else push then re-verify. Refuses a >16 MiB
                    cartridge before transferring; names a missing LayeredFS dir.
  3. navigate    -- frame-liveness-verified plaza navigation to a named track,
                    driven by InputRedirection input + a per-step NTR frame
                    check. Steps carrying a ``mean_rgb`` hint are
                    identity-checked through RegionMeanVerifier (the engine
                    default wraps AcceptingVerifier); steps without one only
                    assert the stream produced a frame -- that gap is what
                    caused take 6. A step with ``repeat_until_max > 0`` is
                    closed-loop: it verifies first and repeats its taps until
                    the expectation holds (see NavStep); a frame that never
                    arrives fails the checkpoint and presses nothing. A step
                    with a ``state_check`` asks the session instead of a frame,
                    BEFORE its taps: the plaza path starts with one that reads
                    Rosalina's process list and refuses if software is (or may
                    be) suspended under HOME (``--no-home-check`` opts out).
                    Checkpoint frames come from the NTR stream, or from PNGs
                    an outside agent saves (``--eye-dir``, see
                    DirectoryScreenSource).
  4. record      -- ffmpeg/dshow capture of N passes' worth of seconds, then a
                    level/noise assertion (peak window, noise floor, both
                    channels present; fail loudly on clipping or silence).
  5. verdict     -- hand the WAV(s) to tools/console-tolerance for PASS/FAIL.
  6. perturb_ab  -- record the same pass twice, NTR streaming ON then OFF, and
                    report whether the audio moved beyond noise (proves the NTR
                    stream doesn't perturb the DAC).

This module REUSES ``n3ds_mcp`` (E:\\GitHub\\3ds-mcp) by import, never by copy:
InputClient (input_redirect), NTRClient (ntr), RosalinaReader (rosalina_read),
ftp_put/ftp_get/ftp_list (devtools), and Config (config). The only in-process
dependency beyond n3ds_mcp is the standard library; numpy is used ONLY as an
optional accelerator for the level analysis and is never required (the
console-tolerance verdict, which does need numpy, runs as a subprocess). Rig
constants and the plaza navigation path are transcribed from the
``capture-rig-calibration`` memory and live-verified 2026-07-18 (the volume
override, the HOME->plaza prefix and the Y/switch-icons music-player path).

OFFLINE-safe: nothing here sends to a live console until a stage method is
called with real clients. Every stage takes injectable dependencies so the whole
pipeline is exercisable against the n3ds-mcp simulators with no hardware.
"""

from __future__ import annotations

import contextlib
import hashlib
import math
import os
import re
import subprocess
import sys
import time
import wave
from array import array
from dataclasses import dataclass, field, replace
from pathlib import Path
from typing import Callable, Optional, Protocol, Sequence


# --------------------------------------------------------------------------- #
# n3ds_mcp bootstrap -- reuse the server package by import, not by copy.
# --------------------------------------------------------------------------- #
def _bootstrap_n3ds_mcp() -> None:
    """Make ``n3ds_mcp`` importable.

    Works out of the box when this runs under the n3ds-mcp venv (the package is
    installed editable there). Otherwise it locates the source tree from
    ``N3DS_MCP_SRC`` or the conventional sibling checkout ``../3ds-mcp/src`` next
    to this repo, and inserts it on ``sys.path``. No copy of n3ds_mcp code lives
    in this repo -- it is always the single source at E:\\GitHub\\3ds-mcp.
    """
    try:
        import n3ds_mcp  # noqa: F401
        return
    except ImportError:
        pass
    candidates: list[Path] = []
    env = os.environ.get("N3DS_MCP_SRC")
    if env:
        candidates.append(Path(env))
    # tools/console-capture/console_capture.py -> repo root is parents[2]; the
    # n3ds-mcp checkout is a sibling of the caesar repo (E:\GitHub\{caesar,3ds-mcp}).
    # A git worktree sits deeper (caesar\.claude\worktrees\<name>), so look
    # beside every ancestor of the repo root, nearest first.
    repo_root = Path(__file__).resolve().parents[2]
    for parent in repo_root.parents:
        candidates.append(parent / "3ds-mcp" / "src")
    for cand in candidates:
        if (cand / "n3ds_mcp" / "__init__.py").is_file():
            sys.path.insert(0, str(cand))
            return
    raise ImportError(
        "Could not import n3ds_mcp. Run under the n3ds-mcp venv "
        "(E:\\GitHub\\3ds-mcp\\.venv) or set N3DS_MCP_SRC to its src directory."
    )


_bootstrap_n3ds_mcp()

from n3ds_mcp import devtools  # noqa: E402
from n3ds_mcp.config import DEFAULT_FTP_PORT, Config, config_from_env  # noqa: E402
from n3ds_mcp.input_redirect import InputClient  # noqa: E402
from n3ds_mcp.ntr import NTRClient  # noqa: E402
from n3ds_mcp.rosalina_read import RosalinaReader, RosalinaScreen  # noqa: E402


# =========================================================================== #
# Rig constants (transcribed from the capture-rig-calibration memory, 2026-07-15)
# =========================================================================== #

# The dshow audio device the Scarlett 2i2 presents. Confirmed present on the dev
# machine; 48 kHz / 16-bit stereo is dshow's default negotiation.
AUDIO_DEVICE = "Analogue 1 + 2 (Focusrite USB Audio)"
SAMPLE_RATE = 48000
CHANNELS = 2

# The Luma LayeredFS path the capture-cartridge MeetSound.bcsar is pushed to
# (the plaza's v14 UPDATE romfs -- the base title path is a silent no-op). It is
# under /luma/titles/, the file service's STOR-only content lane (see deploy()).
LUMA_BCSAR_PATH = (
    "/luma/titles/0004001000021800/romfs/region_common/frame/sound/MeetSound.bcsar"
)

# The /luma/titles/ content-lane write ceiling, mirroring the firmware constant
# FS_MAX_CONTENT_BYTES (sysmodules/rosalina/include/fileservice.h; the n3ds-mcp
# sim pins the same number as MAX_CONTENT_BYTES). FTP STOR carries no size
# upfront, so the firmware can only refuse an oversize write AFTER streaming the
# whole file -- 16 MiB took 149 s to reach the ceiling on hardware (2026-07-19).
# The local file size is known, so deploy() refuses over-ceiling cartridges
# BEFORE any bytes go on the wire rather than paying that cost to fail.
FS_MAX_CONTENT_BYTES = 16 * 1024 * 1024

# Level calibration (memory: slider set so peaks land ~-6.2 dBFS; noise floor
# -67.8 dBFS-rms at 48 kHz/16-bit dshow). ch0 = 3DS LEFT, ch1 = 3DS RIGHT (NOT
# reversed); inter-channel knob mismatch +0.045 dB (negligible).
TARGET_PEAK_DBFS = -6.0
PEAK_MARGIN_DB = 3.0            # accept peaks in [target-margin, target+margin]
CLIP_DBFS = -0.10              # a channel peaking at/above this reads as clipping
SILENCE_DBFS = -40.0          # a channel below this on peak reads as absent/silent
NOISE_FLOOR_MAX_DBFS = -55.0  # quietest-window RMS must sit below this (hum guard;
                              # measured floor -67.8 gives ~13 dB headroom)
KNOB_MISMATCH_DB = 0.045      # constant L/R gain offset; subtract only if needed

# One battery pass, seconds, per cartridge generation. v1: both tracks ~23.5 s
# (roadmap: "passes exactly 23.50 s apart"). Battery v2 lengthened the tracks:
# A ~36.1 s, B ~85.8 s (console-confirmed loop periods 35.9 / 85.79 s) -- the
# CLI resolves these via `record --battery A|B`; API callers pass
# seconds_per_pass=SECONDS_PER_PASS_V2[letter].
SECONDS_PER_PASS = 23.5
SECONDS_PER_PASS_V2 = {"A": 36.1, "B": 85.8}

# --- Rosalina volume override (rig v2; console-measured 2026-07-18) --------- #
# The digitally-exact volume override that replaces the frozen analog slider.
# Measured live (plaza music player, battery-v2 track A -- its vel-127 pilot is
# the loudest battery element -- with the Windows recording volume at 100%,
# which now never needs touching):
#     override 70% -> pilot peak -4.10 dBFS
#     override 65% -> pilot peak -6.39 dBFS   <-- chosen (target -6.0 +/- 3.0)
#     override 60% -> pilot peak -7.60 dBFS
# Taper ~0.35 dB/% in this region (linear-in-dB); channels matched to <=0.09 dB;
# astats flat factor 0 at every point (no analog clipping). The camera-shutter
# path can silently reset the override, which is exactly why the capture
# preflight re-applies it every run.
ROSALINA_VOLUME_OVERRIDE: Optional[int] = 65

# The overlay menu walk (Luma3DS v13.5, n3ds-mcp fork; verified live): the open
# chord brings up the root menu with the cursor RESET to the top entry, then
# "System configuration..." -> A lands the cursor on "Control volume" -> A opens
# the volume screen ("Y: Toggle volume slider override", "Current status:",
# "Value: [NN%]"). Y enables the override, DLEFT/DRIGHT step the value +/-10 and
# DUP/DDOWN +/-1, A applies (the screen shows "Success!"). The walk is driven
# CLOSED-LOOP against the Rosalina text readout (RosalinaReader, the fork's UDP
# command channel): every press is confirmed from the actual cursor/row text and
# the applied value is read back from the "Value:" row -- which retires both the
# old blind-tap-list design and its "verify via an NTR frame region" TODO
# (get_screen cannot see the overlay at all; the menu freezes the GPU).
ROSALINA_SYSCONFIG_ENTRY = "System configuration..."
ROSALINA_VOLUME_ENTRY = "Control volume"

# Two live-measured input hazards around the overlay (2026-07-18):
#   * the open chord LEAKS its DDOWN into the app underneath (the plaza music
#     player's list cursor moved down one entry) -- navigation state must be
#     re-anchored after any menu round-trip, never assumed. On the HOME menu
#     the leak can leave the cursor a row down, which the HOME->plaza prefix
#     (a DLEFT saturation, which only fixes the column) does not undo; so the
#     two overlay round-trips the session makes itself (the volume walk, the
#     process-list look) end with one compensating DUP per chord sent
#     (ConsoleCaptureSession._undo_overlay_leak). The screenshot eye does not;
#     a step that uses it declares menu_leak_safe instead.
#   * for ~1 s after the close pulse the resuming app DROPS inputs (a play tap
#     vanished without a trace); POST_MENU_CLOSE_DEADZONE_S waits it out.
POST_MENU_CLOSE_DEADZONE_S = 1.2

# The Rosalina root-menu entry that lists every running process (live-read
# 2026-11-28: five DDOWN from the top on this Luma fork; the driver seeks it by
# name instead of counting). The list shows "<pid>  <name>  <start>ms" rows,
# 18 to a page; DRIGHT pages forward and wraps back to the first page.
ROSALINA_PROCESS_LIST_ENTRY = "Process list"
PROCESS_LIST_PAGE_ROWS = 18
PROCESS_LIST_MAX_PAGES = 12

# The processes present on the HOME menu with NOTHING suspended: the 3DS system
# modules plus Luma's own "rosalina" and the HOME menu itself ("menu"). Read
# from the Rosalina process list on a New 3DS (Luma3DS v13.5 fork, 2026-11-28,
# 39 processes, pid 0..38, in creation order). Any other name is software: a
# title running or SUSPENDED under the HOME menu (the plaza shows up as "MEET",
# plus an "nfc" helper that exits with it -- both gone again after a close).
# Unlike the bottom-bar colours this replaced, a process name does not depend on
# the HOME theme. An unknown name is refused, which is the safe direction: a
# module this firmware adds later costs a refused run and a one-line edit here,
# never a HOME press that resumes a suspended title.
SYSTEM_PROCESS_NAMES: frozenset[str] = frozenset({
    "fs", "loader", "pm", "sm", "pxi", "rosalina", "ns", "ptm", "cfg", "gpio",
    "i2c", "mcu", "pdn", "spi", "ps", "menu", "hid", "codec", "dsp", "am",
    "gsp", "qtm", "camera", "csnd", "mic", "ir", "nwm", "socket", "http", "ssl",
    "cecd", "friends", "ac", "boss", "act", "news", "ndm", "nim", "dlp",
})


# =========================================================================== #
# Data model
# =========================================================================== #

@dataclass
class StageResult:
    """The outcome of one pipeline stage. Truthy iff the stage succeeded."""

    stage: str
    ok: bool
    message: str = ""
    data: dict = field(default_factory=dict)

    def __bool__(self) -> bool:
        return self.ok

    def summary(self) -> str:
        tag = "OK  " if self.ok else "FAIL"
        return f"[{tag}] {self.stage}: {self.message}"


@dataclass
class Tap:
    """One input tap in a navigation step. ``buttons`` may include HID buttons
    (A, DLEFT, DDOWN, ...) and/or interface strings (HOME, POWER) -- InputClient
    routes each to the correct wire field. ``touch`` is an optional bottom-screen
    (x, y) tap sent BEFORE the buttons (the plaza feature grid is selected by
    touch: touching a tile selects + names it on the top screen without
    launching). ``wait_ms`` is the settle delay AFTER the release, before the
    next tap (menu animations)."""

    buttons: tuple[str, ...]
    hold_ms: int = 80
    wait_ms: int = 350
    touch: Optional[tuple[int, int]] = None


@dataclass
class ExpectScreen:
    """A checkpoint assertion hook passed to the pluggable screen verifier.

    ``label`` names the expected screen; ``screen`` selects top/bottom; ``region``
    is an optional (x, y, w, h) ROI hint; ``hints`` carries verifier-specific data
    (a template path, an expected mean-colour range, etc.). Deliberately generic
    so a real verifier can be dropped in without touching the navigation data.
    """

    label: str
    screen: str = "top"
    region: Optional[tuple[int, int, int, int]] = None
    hints: dict = field(default_factory=dict)


@dataclass
class NavStep:
    """One navigation step: run ``taps``, wait ``settle_ms``, grab a frame for
    ``expect.screen`` and hand (step, frame) to the verifier.

    ``source`` names the :class:`ScreenSource` (the "eye") that grabs this step's
    checkpoint frame; it defaults to ``"ntr"`` (the live video stream) and is a
    PER-STEP opt-in -- never a global swap. A step may point at the NTR-free
    ``"rosalina-screenshot"`` eye instead (higher-fidelity BMP, but it freezes
    the app while the menu is open). ``menu_leak_safe`` is the step's declaration
    that opening the Rosalina menu HERE is safe: the open combo leaks its buttons
    into the app underneath, so the screenshot eye REFUSES to run on a step that
    has not asserted the leaked press is inert at this position (constraint (b)
    of :class:`RosalinaScreenshotSource`). It is meaningless for the NTR eye.

    ``repeat_until_max`` closes the loop. With 0 (the default) the taps run once
    and the frame is verified once -- the original open-loop behaviour. With
    N > 0 the step means "repeat the taps until the expectation holds, at most N
    times": the frame is grabbed and verified FIRST, so an expectation already
    satisfied presses nothing (this is what lets the variable number of plaza
    announcement cards be dismissed without ever over-pressing into the
    player's own Mii menu); each round then runs the taps, waits ``settle_ms``
    and re-verifies, succeeding as soon as the expectation holds, and failing
    the checkpoint after N rounds. A closed-loop step needs a REAL predicate --
    a ``mean_rgb`` hint on ``expect``; navigate() refuses one without it before
    pressing anything, and always evaluates that predicate through a
    :class:`RegionMeanVerifier` regardless of the verifier the caller passed.

    ``state_check`` names a precondition the SESSION evaluates instead of a
    frame (see :meth:`ConsoleCaptureSession._run_state_check`). The session runs
    it BEFORE the step's taps: if it fails the checkpoint fails and no tap is
    sent; if it passes the taps (if any) run and the step is done. It is for a
    fact no screen shows reliably (software suspended under the HOME menu),
    so the step has no ``expect`` frame and, being a look, normally no taps:
    navigate() refuses, before any tap, a step that carries both a
    ``state_check`` and an ``expect`` (it would run the check and skip the
    frame checkpoint without saying so).
    """

    name: str
    taps: tuple[Tap, ...]
    expect: Optional[ExpectScreen] = None
    settle_ms: int = 500
    source: str = "ntr"
    menu_leak_safe: bool = False
    repeat_until_max: int = 0
    state_check: Optional[str] = None


@dataclass(frozen=True)
class ProcessRow:
    """One row of Rosalina's process list: kernel pid, the process's name, and
    the start time in ms the list prints beside it. A process that has exited
    shows "Zombie" there instead (Luma's process_list.c); ``started_ms`` is None
    for such a row."""

    pid: int
    name: str
    started_ms: Optional[int]


_PROCESS_ROW_RE = re.compile(
    r"^\s*>?\s*(\d+)\s+(\S.*?)\s+(?:(\d+)ms|(Zombie))\s*$")


def parse_process_rows(rows: Sequence[str], *, strict: bool = False) -> list[ProcessRow]:
    """The process rows among a Rosalina screen's text lines (the cursor row's
    leading ``>`` is accepted).

    A row is ``<pid> <name> <N>ms``, or ``<pid> <name> Zombie`` for a process
    that has exited. Lenient by default: the title row, blank rows and anything
    else that is not a row are skipped. With ``strict`` a non-blank row that does
    not parse raises ValueError instead -- for a reader that must account for
    every row, because skipping a row there is skipping a process."""
    out: list[ProcessRow] = []
    for text in rows:
        m = _PROCESS_ROW_RE.match(text)
        if m:
            started = int(m.group(3)) if m.group(3) is not None else None
            out.append(ProcessRow(int(m.group(1)), m.group(2), started))
        elif strict and text.strip():
            raise ValueError(f"unparsable process-list row {text!r}")
    return out


def unknown_processes(processes: Sequence[ProcessRow],
                      system_names: frozenset[str] = SYSTEM_PROCESS_NAMES
                      ) -> list[ProcessRow]:
    """The processes that are not known system modules: running or suspended
    software (an empty result means the HOME menu has nothing under it)."""
    return [p for p in processes if p.name not in system_names]


@dataclass
class LevelReport:
    """Per-channel level metrics from one captured WAV (dBFS)."""

    sample_rate: int
    channels: int
    peak_dbfs: list[float]
    rms_dbfs: list[float]
    noise_floor_dbfs: list[float]
    clipped_fraction: list[float]
    duration_s: float

    def channel_present(self, ci: int, silence_dbfs: float = SILENCE_DBFS) -> bool:
        return ci < self.channels and self.peak_dbfs[ci] > silence_dbfs


@dataclass
class CaptureConfig:
    """Everything the harness needs, composed over the n3ds-mcp Config.

    The n3ds ``Config`` carries the console IP + ports (input UDP 4950, the
    fork's command/readout channel UDP 4951, NTR control TCP 8000, video UDP
    8001, and the file service TCP 4952 -- the Rosalina file service is on at
    boot in dev mode and is the deploy transport (STOR to the /luma/titles/
    content lane; no ftpd needed). Legacy ftpd is still reachable via
    N3DS_FTP_PORT=5000 but is no longer required. The capture-specific rig
    constants default from the calibration memory and are all overridable.
    """

    n3ds: Config = field(default_factory=config_from_env)

    audio_device: str = AUDIO_DEVICE
    sample_rate: int = SAMPLE_RATE
    channels: int = CHANNELS

    luma_bcsar_path: str = LUMA_BCSAR_PATH
    # The /luma/titles/ STOR ceiling; deploy() refuses a larger cartridge before
    # transferring (see FS_MAX_CONTENT_BYTES). Overridable so tests can pin a
    # tiny ceiling without writing a 16 MiB fixture.
    max_content_bytes: int = FS_MAX_CONTENT_BYTES
    captures_dir: Path = field(default_factory=lambda: Path.cwd() / "captures")

    # The sound-test navigation contract (default: the StreetPass Mii Plaza
    # music player). stop_playback() and the CLI navigate/record commands read
    # the plaza track map, HOME->plaza prefix, stop tap and battery lengths from
    # here; see SoundTestProfile.
    profile: SoundTestProfile = field(default_factory=lambda: PLAZA_PROFILE)

    seconds_per_pass: float = SECONDS_PER_PASS
    lead_in_s: float = 0.0

    # level assertion thresholds
    target_peak_dbfs: float = TARGET_PEAK_DBFS
    peak_margin_db: float = PEAK_MARGIN_DB
    clip_dbfs: float = CLIP_DBFS
    silence_dbfs: float = SILENCE_DBFS
    noise_floor_max_dbfs: float = NOISE_FLOOR_MAX_DBFS
    ab_level_tol_db: float = 1.0   # perturbation A/B: max |dRMS|,|dPeak| per channel

    # Rosalina volume override (rig constant, measured 2026-07-18). None
    # disables the re-apply (the preflight then SKIPS it with a notice).
    rosalina_volume: Optional[int] = ROSALINA_VOLUME_OVERRIDE

    # external tools
    ffmpeg_exe: str = "ffmpeg"
    python_exe: str = field(default_factory=lambda: sys.executable)
    console_tolerance_py: Path = field(
        default_factory=lambda: Path(__file__).resolve().parents[1]
        / "console-tolerance"
        / "console_tolerance.py"
    )


# =========================================================================== #
# WAV level analysis (stdlib; numpy is an optional accelerator only)
# =========================================================================== #

def _dbfs(amp: float) -> float:
    """Normalised amplitude (0..1) -> dBFS, floored at -120 dB for silence."""
    return -120.0 if amp <= 1e-9 else 20.0 * math.log10(amp)


def _read_wav_channels(path: str | Path):
    """Decode a PCM WAV into (rate, sampwidth, [channel arrays], full_scale).

    Handles 8/16/32-bit PCM (the ffmpeg capture forces pcm_s16le). Channels are
    returned de-interleaved as ``array`` objects of signed ints centred on 0.
    """
    with wave.open(str(path), "rb") as w:
        nch = w.getnchannels()
        sw = w.getsampwidth()
        rate = w.getframerate()
        nframes = w.getnframes()
        raw = w.readframes(nframes)
    if sw == 2:
        samples = array("h")
        samples.frombytes(raw)
        scale = 32768.0
    elif sw == 4:
        samples = array("i")
        samples.frombytes(raw)
        scale = 2147483648.0
    elif sw == 1:
        # 8-bit WAV PCM is UNSIGNED, offset 128; recentre to signed.
        u = array("B")
        u.frombytes(raw)
        samples = array("h", (b - 128 for b in u))
        scale = 128.0
    else:
        raise ValueError(f"unsupported PCM sample width {sw} bytes in {path}")
    channels = [samples[c::nch] for c in range(nch)] if nch else []
    return rate, sw, channels, scale


def _channel_metrics(ch, scale: float, rate: int, window_ms: float = 50.0):
    """Peak dBFS, RMS dBFS, noise-floor dBFS, clipped-fraction for one channel.

    The noise floor is the MINIMUM per-window RMS -- the quietest sustained
    moment. A real battery capture always has quiet regions (the 1 s silent
    lead-in + inter-note gaps), so the minimum reads the true analog floor
    (~-67.8 dBFS here) while a ground-loop hum lifts even the quietest window
    above threshold. (A percentile would false-fail a gapless dense loop, which
    has no quiet window at all.) Uses numpy if importable (fast path) and a
    pure-Python fallback otherwise; both give the same numbers, so tests exercise
    the fallback and real captures get the speed.
    """
    n = len(ch)
    if n == 0:
        return -120.0, -120.0, -120.0, 0.0
    win = max(1, int(window_ms / 1000.0 * rate))
    clip_thresh = scale - 1.0  # a sample at the rail

    try:
        import numpy as np  # optional accelerator

        a = np.asarray(ch, dtype=np.float64)  # array.array -> float64 via buffer
        peak = float(np.max(np.abs(a))) / scale
        rms = math.sqrt(float(np.mean(a * a))) / scale
        clipped = float(np.count_nonzero(np.abs(a) >= clip_thresh)) / n
        nwin = n // win
        if nwin >= 2:
            trimmed = a[: nwin * win].reshape(nwin, win)
            wrms = np.sqrt(np.mean(trimmed * trimmed, axis=1)) / scale
            floor = float(np.min(wrms))
        else:
            floor = rms
    except ImportError:
        peak_amp = max(max(ch), -min(ch))
        peak = peak_amp / scale
        ss = 0.0
        clip_n = 0
        for s in ch:
            f = float(s)
            ss += f * f
            if f >= clip_thresh or f <= -clip_thresh:
                clip_n += 1
        rms = math.sqrt(ss / n) / scale
        clipped = clip_n / n
        wrms: list[float] = []
        nwin = n // win
        for i in range(nwin):
            seg = ch[i * win : (i + 1) * win]
            s2 = 0.0
            for s in seg:
                s2 += float(s) * float(s)
            wrms.append(math.sqrt(s2 / win) / scale)
        floor = min(wrms) if len(wrms) >= 2 else rms

    return _dbfs(peak), _dbfs(rms), _dbfs(floor), clipped


def analyze_levels(path: str | Path) -> LevelReport:
    """Full per-channel :class:`LevelReport` for a captured WAV."""
    rate, _sw, channels, scale = _read_wav_channels(path)
    peaks, rmss, floors, clips = [], [], [], []
    dur = 0.0
    for ch in channels:
        p, r, f, c = _channel_metrics(ch, scale, rate)
        peaks.append(p)
        rmss.append(r)
        floors.append(f)
        clips.append(c)
        dur = max(dur, len(ch) / float(rate) if rate else 0.0)
    return LevelReport(
        sample_rate=rate,
        channels=len(channels),
        peak_dbfs=peaks,
        rms_dbfs=rmss,
        noise_floor_dbfs=floors,
        clipped_fraction=clips,
        duration_s=dur,
    )


def assert_capture_levels(report: LevelReport, cfg: CaptureConfig) -> StageResult:
    """The level/noise assertion: peak in the target window, noise floor below
    threshold, both channels present; loud fail on clipping or silence."""
    reasons: list[str] = []
    lo = cfg.target_peak_dbfs - cfg.peak_margin_db
    hi = cfg.target_peak_dbfs + cfg.peak_margin_db

    if report.channels < 2:
        reasons.append(f"not stereo ({report.channels} channel(s)); both channels required")

    for ci in range(report.channels):
        tag = "L" if ci == 0 else ("R" if ci == 1 else f"ch{ci}")
        peak = report.peak_dbfs[ci]
        clipped = report.clipped_fraction[ci]
        floor = report.noise_floor_dbfs[ci]
        if clipped > 1e-4 or peak >= cfg.clip_dbfs:
            reasons.append(f"{tag} clipping (peak {peak:.1f} dBFS, {clipped*100:.3f}% at rail)")
            continue
        if peak <= cfg.silence_dbfs:
            reasons.append(f"{tag} silent/absent (peak {peak:.1f} dBFS)")
            continue
        if not (lo <= peak <= hi):
            reasons.append(f"{tag} peak {peak:.1f} dBFS outside window [{lo:.1f}, {hi:.1f}]")
        if floor > cfg.noise_floor_max_dbfs:
            reasons.append(f"{tag} noise floor {floor:.1f} dBFS above {cfg.noise_floor_max_dbfs:.1f}")

    data = {
        "peak_dbfs": report.peak_dbfs,
        "rms_dbfs": report.rms_dbfs,
        "noise_floor_dbfs": report.noise_floor_dbfs,
        "clipped_fraction": report.clipped_fraction,
        "duration_s": report.duration_s,
        "window": [lo, hi],
    }
    if reasons:
        return StageResult("levels", False, "; ".join(reasons), data)
    peaks = ", ".join(f"{p:.1f}" for p in report.peak_dbfs)
    return StageResult("levels", True, f"levels OK (peaks {peaks} dBFS in [{lo:.1f},{hi:.1f}])", data)


# =========================================================================== #
# ffmpeg / dshow recorder
# =========================================================================== #

def build_ffmpeg_cmd(cfg: CaptureConfig, seconds: float, out_path: str | Path) -> list[str]:
    """The exact ffmpeg dshow command, as an argv list (no shell).

    -f dshow -i audio=<device> captures the Scarlett line feed; -t bounds the
    take; -ac/-ar/-c:a force 48 kHz 16-bit stereo (dshow's default negotiation,
    pinned explicitly so a driver-format surprise can't change the container).
    """
    return [
        cfg.ffmpeg_exe,
        "-hide_banner",
        "-loglevel", "error",
        "-nostdin",
        "-y",
        "-f", "dshow",
        "-i", f"audio={cfg.audio_device}",
        "-t", f"{seconds:.3f}",
        "-ac", str(cfg.channels),
        "-ar", str(cfg.sample_rate),
        "-c:a", "pcm_s16le",
        str(out_path),
    ]


class Recorder(Protocol):
    """A pluggable audio recorder so tests inject a fake ffmpeg."""

    def record(self, cfg: CaptureConfig, seconds: float, out_path: str | Path) -> None:
        ...


class FfmpegRecorder:
    """Default recorder: spawns ffmpeg/dshow and waits for the take to finish."""

    def record(self, cfg: CaptureConfig, seconds: float, out_path: str | Path) -> None:
        cmd = build_ffmpeg_cmd(cfg, seconds, out_path)
        # ffmpeg runs for ~`seconds`; give it a generous margin to flush + exit.
        timeout = seconds + 30.0
        try:
            proc = subprocess.run(
                cmd, capture_output=True, text=True, timeout=timeout
            )
        except FileNotFoundError as exc:
            raise RuntimeError(
                f"ffmpeg not found ({cfg.ffmpeg_exe}). Install ffmpeg and ensure "
                f"it is on PATH, or set CaptureConfig.ffmpeg_exe."
            ) from exc
        except subprocess.TimeoutExpired as exc:
            raise RuntimeError(
                f"ffmpeg capture timed out after {timeout:.0f}s (device "
                f"'{cfg.audio_device}' -- is it present and free?)."
            ) from exc
        if proc.returncode != 0 or not Path(out_path).is_file():
            raise RuntimeError(
                f"ffmpeg capture failed (exit {proc.returncode}). Is the device "
                f"'{cfg.audio_device}' present?\n{proc.stderr.strip()}"
            )


def record_seconds(pass_count: int, seconds_per_pass: float, lead_in_s: float = 0.0) -> float:
    """Pass-count -> capture seconds. Pure so the arithmetic is directly tested."""
    if pass_count < 1:
        raise ValueError("pass_count must be >= 1")
    return lead_in_s + pass_count * seconds_per_pass


# =========================================================================== #
# Screen verification (pluggable predicate over an NTR frame)
# =========================================================================== #

class ScreenVerifier(Protocol):
    """Verifies that a captured frame matches a navigation checkpoint.

    Returns (ok, note). The frame is a PIL ``Image`` (upright) or None if no
    frame was available. A real implementation does template/region matching;
    the default only asserts the stream produced a frame at the checkpoint.
    """

    def verify(self, step: NavStep, frame) -> tuple[bool, str]:
        ...


class AcceptingVerifier:
    """Frame-presence fallback: a checkpoint passes iff a frame was captured.

    This proves the NTR stream is alive and the console is responding at each
    step (the single most common live failure), WITHOUT brittle pixel checks.
    It is the fallback inside the engine's default verifier
    (``RegionMeanVerifier(AcceptingVerifier())``), used for steps without a
    ``mean_rgb`` hint; drop in a template/region verifier for stricter
    identification -- the ExpectScreen hints (label / region / template path)
    are the interface for it.
    """

    def verify(self, step: NavStep, frame) -> tuple[bool, str]:
        label = step.expect.label if step.expect else step.name
        if frame is None:
            return False, f"no frame at checkpoint '{label}'"
        return True, f"frame present at '{label}' (screen identity unchecked -- stub verifier)"


#: Where ``hints['template']`` paths resolve when they are not absolute: the
#: committed reference crops of real console frames (see ``frame_tool.py``).
REFERENCE_DIR = Path(__file__).resolve().parent / "reference"


def has_real_predicate(expect: Optional["ExpectScreen"]) -> bool:
    """True when an expectation carries a predicate :class:`RegionMeanVerifier`
    evaluates (a ``mean_rgb`` range or a ``template`` crop) -- not just the
    frame-is-present fallback."""
    return expect is not None and ("mean_rgb" in expect.hints
                                   or "template" in expect.hints)


def screens_from_image(img) -> dict:
    """Split a saved frame into the harness's per-screen images.

    The n3ds MCP's ``get_screen`` saves ``both`` as ONE 400x480 image (top
    screen above, the 320x240 bottom screen centred under it), and one screen
    alone as 400x240 / 320x240. Returns ``{"top": ..., "bottom": ...}`` with
    whichever screens the image carries, in the per-screen coordinates every
    region constant here uses.
    """
    img = img.convert("RGB")
    w, h = img.size
    if (w, h) == (400, 480):
        return {"top": img.crop((0, 0, 400, 240)),
                "bottom": img.crop((40, 240, 360, 480))}
    if (w, h) == (400, 240):
        return {"top": img}
    if (w, h) == (320, 240):
        return {"bottom": img}
    raise ValueError(f"not a 3DS frame: {w}x{h} (expected 400x480, 400x240 or 320x240)")


_REFERENCE_CACHE: dict[str, object] = {}


def load_reference_template(ref: str):
    """The reference picture a ``template`` hint names, as an RGB image.

    A relative path resolves against :data:`REFERENCE_DIR`. Loaded once and
    cached. Raises OSError (missing/unreadable) or whatever PIL raises for a bad
    file. Shared by :class:`RegionMeanVerifier` and the session's pre-flight, so
    "the pre-flight loaded it" and "the verifier will find it" are one fact.
    """
    path = Path(ref)
    if not path.is_absolute():
        path = REFERENCE_DIR / path
    key = str(path)
    if key not in _REFERENCE_CACHE:
        from PIL import Image
        img = Image.open(path)
        img.load()
        _REFERENCE_CACHE[key] = img.convert("RGB")
    return _REFERENCE_CACHE[key]


class RegionMeanVerifier:
    """Concrete verifier: checks a region of the frame against ``expect.hints``.

    Two predicates, either or both on one expectation:

    * ``mean_rgb`` = ((rlo,rhi),(glo,ghi),(blo,bhi)) -- the region's mean colour
      lies in the range. A tolerant mean, so JPEG noise and small layout shifts
      don't cause false negatives.
    * ``template`` = a PNG (path relative to :data:`REFERENCE_DIR`, or absolute)
      the same size as the region, with ``max_mean_abs_diff`` (default 8.0) the
      largest mean per-channel absolute difference that still counts as the same
      picture. This is how a row of TEXT is told from its neighbours (the track
      list's highlighted title), which no colour mean can do.

    Falls back to AcceptingVerifier behaviour when neither hint is present on
    the step. This is also the eye navigate() evaluates a CLOSED-LOOP step's
    predicate through (the ``repeat_until_max`` loop needs a real predicate
    whatever verifier the caller passed -- see :class:`NavStep`).
    """

    DEFAULT_MAX_MEAN_ABS_DIFF = 8.0

    def __init__(self, fallback: Optional[ScreenVerifier] = None) -> None:
        self._fallback = fallback or AcceptingVerifier()

    def _template(self, ref: str):
        return load_reference_template(ref)

    def _verify_template(self, exp: "ExpectScreen", img) -> tuple[bool, str]:
        from PIL import ImageChops, ImageStat

        ref = self._template(exp.hints["template"])
        if ref.size != img.size:
            return False, (f"'{exp.label}' template is {ref.size[0]}x{ref.size[1]} "
                           f"but the region is {img.size[0]}x{img.size[1]}")
        diff = ImageChops.difference(img, ref)
        mad = sum(ImageStat.Stat(diff).mean) / 3.0
        limit = float(exp.hints.get("max_mean_abs_diff", self.DEFAULT_MAX_MEAN_ABS_DIFF))
        if mad > limit:
            return False, (f"'{exp.label}' region differs from its reference picture "
                           f"(mean abs diff {mad:.1f} > {limit:g})")
        return True, f"'{exp.label}' region matches its reference picture (mean abs diff {mad:.1f})"

    def verify(self, step: NavStep, frame) -> tuple[bool, str]:
        exp = step.expect
        if exp is None or not has_real_predicate(exp):
            return self._fallback.verify(step, frame)
        if frame is None:
            return False, f"no frame at checkpoint '{exp.label}'"
        img = frame.convert("RGB")
        if exp.region:
            x, y, w, h = exp.region
            img = img.crop((x, y, x + w, y + h))
        notes: list[str] = []
        if "template" in exp.hints:
            ok, note = self._verify_template(exp, img)
            if not ok or "mean_rgb" not in exp.hints:
                return ok, note
            notes.append(note)
        if img.size[0] * img.size[1] == 0:
            return False, f"empty region at '{exp.label}'"
        from PIL import ImageStat
        means = tuple(ImageStat.Stat(img).mean[:3])
        want = exp.hints["mean_rgb"]
        for i, ch in enumerate("RGB"):
            lo, hi = want[i]
            if not (lo <= means[i] <= hi):
                return False, (
                    f"'{exp.label}' region mean {ch}={means[i]:.0f} outside [{lo},{hi}]"
                )
        notes.append(f"'{exp.label}' region mean RGB {tuple(round(m) for m in means)} in range")
        return True, "; ".join(notes)


# =========================================================================== #
# Rosalina overlay driver (closed-loop over the fork's text readout)
# =========================================================================== #

class RosalinaMenuDriver:
    """Drives the Rosalina overlay via InputClient + the text readout.

    The overlay freezes the game AND the GPU, so the NTR stream stalls and
    frame-based verification is impossible while it is open -- the fork's text
    readout (RosalinaReader, UDP command channel) is the only eye. Every press
    here is verified against it: press -> wait_for_change(epoch) -> check the
    cursor/rows, so a dropped input or a menu-layout surprise fails loudly at
    the exact step instead of a blind tap list silently running to the end.

    Closing NEVER presses B at the menu root (a remote B there can hard-freeze
    the console, upstream Luma bug #1852); it sends the fork's MENU_CLOSE
    interface bit, which closes from any depth.
    """

    def __init__(self, input_client, reader,
                 menu_combo: Sequence[str] = ("L", "DDOWN", "SELECT")) -> None:
        self._ic = input_client
        self._reader = reader
        self._combo = tuple(menu_combo)
        # Every open chord reaches the app under the overlay, DDOWN included (see
        # open()); the caller that must leave the app as it found it undoes one
        # DDOWN per chord sent.
        self.chords_sent = 0

    # -- primitives --------------------------------------------------------- #
    def read(self, timeout_s: float = 4.0) -> RosalinaScreen:
        """read_once with an OUTER retry deadline on top of the reader's own.

        The command channel can go quiet for >1 s -- during overlay open/close
        transitions, and when a concurrent reader claims the reply tick (both
        live-observed 2026-07-18; an n3ds-mcp session's console_status query
        collided with a walk and starved it past read_once's internal 3-try
        budget). A missing reply inside the deadline means "ask again", not
        "channel dead".
        """
        deadline = time.monotonic() + timeout_s
        while True:
            try:
                return self._reader.read_once()
            except RuntimeError:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.25)

    def _read_tolerant(self, deadline: float) -> Optional[RosalinaScreen]:
        """Like :meth:`read`, but returns None at ``deadline`` instead of
        raising (for open/close polls that have their own failure message)."""
        while time.monotonic() < deadline:
            try:
                return self.read(timeout_s=max(0.3, min(1.0, deadline - time.monotonic())))
            except RuntimeError:
                time.sleep(0.2)
        return None

    def _wait_change(self, after_epoch: int, timeout_s: float = 2.0) -> RosalinaScreen:
        """Poll (tolerantly) until the epoch moves past ``after_epoch``.

        Inner reads are scoped to the remaining budget so a stalled channel
        cannot blow the caller's timeout via read()'s own larger default.
        """
        deadline = time.monotonic() + timeout_s
        scr = self.read(timeout_s=timeout_s)
        while scr.epoch == after_epoch and time.monotonic() < deadline:
            time.sleep(0.05)
            scr = self.read(timeout_s=max(0.3, deadline - time.monotonic()))
        return scr

    def press_and_wait(self, buttons: Sequence[str], timeout_s: float = 2.0,
                       after_epoch: Optional[int] = None) -> RosalinaScreen:
        """One verified press: press, then wait for the redraw past the epoch.

        Callers that already hold the current screen pass its epoch via
        ``after_epoch`` to skip the redundant pre-press read (one UDP
        round-trip per press adds up over a 15+-press walk).
        """
        if after_epoch is None:
            after_epoch = self.read().epoch
        self._ic.press(list(buttons), hold_ms=80)
        return self._wait_change(after_epoch, timeout_s=timeout_s)

    def open(self, timeout_s: float = 6.0) -> RosalinaScreen:
        """Open the overlay with the menu chord (idempotent; one re-send).

        NOTE: the chord leaks its DDOWN into the app underneath -- callers must
        re-anchor any app-side navigation after the round-trip.
        """
        scr = self.read()
        if scr.overlay_active:
            return scr
        deadline = time.monotonic() + timeout_s
        resend_at = time.monotonic() + timeout_s / 2.0
        self.chords_sent += 1
        self._ic.press(list(self._combo), hold_ms=150)
        while time.monotonic() < deadline:
            # Poll only up to the resend point so a quiet channel can't hold
            # the loop past it -- otherwise the one re-send below never fires
            # in exactly the lost-packet case it exists for.
            scr = self._read_tolerant(min(resend_at, deadline))
            if scr is not None and scr.overlay_active:
                return scr
            if time.monotonic() >= resend_at:
                # UDP input is fire-and-forget; one lost chord packet must not
                # fail the walk. Re-send once at half the deadline.
                resend_at = deadline
                self.chords_sent += 1
                self._ic.press(list(self._combo), hold_ms=150)
            time.sleep(0.1)
        raise RuntimeError("Rosalina overlay did not open on the menu chord")

    def close(self, timeout_s: float = 3.0) -> None:
        """MENU_CLOSE pulse (fork feature), then wait out the input deadzone."""
        self._ic.set_state(interface=frozenset({"MENU_CLOSE"}))
        time.sleep(0.2)
        self._ic.neutral()
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            scr = self._read_tolerant(deadline)
            if scr is not None and not scr.overlay_active:
                # The resuming app drops inputs for ~1 s -- wait it out so the
                # caller's next tap actually lands (live-measured 2026-07-18).
                time.sleep(POST_MENU_CLOSE_DEADZONE_S)
                return
            time.sleep(0.1)
        raise RuntimeError(
            "Rosalina overlay still active after the close pulse -- is the "
            "n3ds-mcp Luma3DS fork installed? (Stock Luma ignores the bit.)"
        )

    def seek_cursor(self, entry: str, max_steps: int = 20) -> RosalinaScreen:
        """DDOWN until the cursor sits on ``entry`` (prefix match), one verified
        press at a time -- self-healing across menu reorderings.

        ``cursor_text`` keeps the readout's leading ">" marker (the live wire
        format is e.g. '>  Take screenshot'), so strip it before matching.
        """
        scr = self.read()
        for _ in range(max_steps):
            cur = scr.cursor_text
            if cur is not None and cur.lstrip("> ").startswith(entry):
                return scr
            scr = self.press_and_wait(("DDOWN",), after_epoch=scr.epoch)
        raise RuntimeError(f"cursor never reached {entry!r} within {max_steps} DDOWN steps")

    # -- the process list ---------------------------------------------------- #
    def _read_process_page(self, scr: RosalinaScreen
                           ) -> tuple[list[ProcessRow], RosalinaScreen]:
        """One screen of the process list as ``(rows, screen)``, or RuntimeError.

        ``screen`` is the readout the rows were taken from: after a torn read it
        is the re-read, not the one passed in, and the caller must measure the
        next press against ITS epoch (the torn one is older).

        A page that cannot be trusted whole is refused, never read short: a torn
        snapshot is read again (a few times), a truncated or row-overflowed
        readout is refused, and every row that is not the title must parse --
        skipping a row would be skipping a process."""
        for _ in range(3):
            if not scr.torn:
                break
            scr = self.read()
        if scr.torn:
            raise RuntimeError("the readout stayed torn (mid-redraw) after three reads")
        if scr.truncated or scr.rows_overflowed:
            raise RuntimeError(
                "the readout of the process list was cut short "
                f"(truncated={scr.truncated}, rows_overflowed={scr.rows_overflowed})")
        body = [r.text for r in scr.rows
                if r.text.strip() and not r.text.strip().startswith("Process list")]
        try:
            page = parse_process_rows(body, strict=True)
        except ValueError as exc:
            raise RuntimeError(f"{exc}") from exc
        if not page:
            raise RuntimeError(f"did not land on the process list (rows: {scr.text!r})")
        return page, scr

    def list_processes(self) -> list[ProcessRow]:
        """Every running process, read off the overlay's "Process list" screen.

        Opens the overlay, seeks the entry by name, enters it, and pages with
        DRIGHT until the list wraps back to its first page, then closes the
        overlay. The rows are text, so the result does not depend on the HOME
        theme or on what the screens show. Like the volume walk it leaves the
        overlay closed on every path. The chord's DDOWN leaks into whatever is
        under the overlay, which this method does not undo: a caller that must
        leave the app as it found it does (see
        :meth:`ConsoleCaptureSession._undo_overlay_leak`).

        The caller treats the result as "these are ALL the processes", so
        anything that could make it short raises RuntimeError instead:

        * a page advance that does not move the screen (the readout epoch is
          unchanged: a lost press -- the list would otherwise read as ended);
        * the wrap, which must come back to the very first pid and only after a
          short page (the last page of a list is the only short one), and pages
          that go backwards or continue past a short page;
        * a page that starts more than a page of pids after the last one read:
          the pids are strictly increasing, so a whole 18-row page skipped by a
          DRIGHT that landed twice leaves a gap of at least 19, while a normal
          page boundary on a console whose system modules hold consecutive pids
          (0..38 on the one measured) leaves 1. It costs no read: the list has
          no page indicator to read (Luma draws a title and the rows, and the IP
          while its GDB server runs) and the readout epoch counts glyphs, so it
          cannot count presses. A skipped page that is the last one wraps to the
          first page and refuses as "first page after a full page";
        * a list that changed mid-read. A process that exits re-paginates the
          list and slides the row after its page boundary into a page already
          read, which no page-to-page check sees. So after the wrap the read
          takes a second lap over every page and compares it row by row with
          the first, by pid and start time (a start time that turns into
          "Zombie" still matches: an exited process may keep its row). Any
          difference, or a lost press, refuses. An exit that removes a row
          already read differs, because the second lap reads the list as it
          stands after the exit; one that removes a row before its page is read
          leaves it unlisted, which is a true read. A list of p pages takes
          2p-1 page presses instead of p;
        * a torn, truncated or row-overflowed readout, or a row that does not
          parse (see :meth:`_read_process_page`).

        The cost is a refused run where a retry might have worked. A list whose
        count is an exact multiple of 18 ends on a full page, so its wrap cannot
        be told from a screen that never moved, and always refuses (the message
        says so and names ``--no-home-check``).
        """
        processes: list[ProcessRow] = []
        prev_full = False
        try:
            self.open()
            scr = self.seek_cursor(ROSALINA_PROCESS_LIST_ENTRY)
            scr = self.press_and_wait(("A",), after_epoch=scr.epoch)
            for _ in range(PROCESS_LIST_MAX_PAGES):
                page, scr = self._read_process_page(scr)
                if processes:
                    if page[0].pid == processes[0].pid:     # back at the first page
                        if prev_full:
                            raise RuntimeError(
                                "the process list returned to its first page after a "
                                "full page. That is what a list with an exact multiple "
                                f"of {PROCESS_LIST_PAGE_ROWS} processes looks like, and "
                                "also what a screen that never moved looks like, and the "
                                "two cannot be told apart. If the console really holds "
                                f"{len(processes)} processes, check that by hand and run "
                                "with --no-home-check")
                        self._second_lap(page, scr, processes)
                        break
                    if not prev_full:
                        raise RuntimeError(
                            "the process list went on past a short page without wrapping")
                    if page[0].pid <= processes[-1].pid:
                        raise RuntimeError(
                            f"process-list pages out of order (pid {page[0].pid} after "
                            f"{processes[-1].pid})")
                    if page[0].pid - processes[-1].pid > PROCESS_LIST_PAGE_ROWS:
                        raise RuntimeError(
                            f"the process list jumped from pid {processes[-1].pid} to "
                            f"{page[0].pid}, more than a page of pids: a page may have "
                            "been skipped (a press that landed twice)")
                processes.extend(page)
                prev_full = len(page) >= PROCESS_LIST_PAGE_ROWS
                before = scr.epoch
                scr = self.press_and_wait(("DRIGHT",), after_epoch=before)
                if scr.epoch == before:
                    raise RuntimeError(
                        "the process list did not move on DRIGHT (the press was lost); "
                        "the list read so far may be short")
            else:
                raise RuntimeError(
                    f"the process list did not wrap within {PROCESS_LIST_MAX_PAGES} pages")
        except BaseException:
            try:
                self.close()
            except Exception:
                pass
            raise
        self.close()
        return processes

    def _second_lap(self, page: list[ProcessRow], scr: RosalinaScreen,
                    processes: list[ProcessRow]) -> None:
        """Re-read every page after the wrap and refuse unless each one is, pid
        for pid, the page the first lap read there (see :meth:`list_processes`).
        ``page`` is the wrapped page already on screen."""
        n = PROCESS_LIST_PAGE_ROWS
        laps = [processes[i:i + n] for i in range(0, len(processes), n)]
        for k, want in enumerate(laps):
            if k:
                before = scr.epoch
                scr = self.press_and_wait(("DRIGHT",), after_epoch=before)
                if scr.epoch == before:
                    raise RuntimeError(
                        "the process list did not move on DRIGHT during the second "
                        "lap (the press was lost); the list cannot be confirmed")
                page, scr = self._read_process_page(scr)
            # pid for pid, and the start time too unless either reads "Zombie": an
            # exited process may keep its row as a zombie, while a recycled pid
            # carries a different start time (seen only if its page is re-read
            # after the recycle)
            if len(page) != len(want) or any(
                    r.pid != w.pid or (r.started_ms is not None and w.started_ms is not None
                                       and r.started_ms != w.started_ms)
                    for r, w in zip(page, want)):
                raise RuntimeError(
                    "the process list changed while it was being read (page "
                    f"{k + 1} reads differently on the second lap); the list read "
                    "may be short")

    # -- the volume-override walk ------------------------------------------- #
    @staticmethod
    def parse_volume_screen(scr: RosalinaScreen) -> tuple[Optional[bool], Optional[int]]:
        """(enabled, value%) from the volume screen's rows; None when absent."""
        enabled: Optional[bool] = None
        value: Optional[int] = None
        for row in scr.rows:
            m = re.search(r"Current status:\s*(ENABLED|DISABLED)", row.text)
            if m:
                enabled = m.group(1) == "ENABLED"
            m = re.search(r"Value:\s*\[(\d+)%\]", row.text)
            if m:
                value = int(m.group(1))
        return enabled, value

    @staticmethod
    def volume_step_buttons(current: int, target: int) -> list[str]:
        """The minimal D-pad walk from one value to another.

        DLEFT/DRIGHT step +/-10, DUP/DDOWN +/-1 (live-verified). Chooses the
        tens count that minimises total presses (e.g. +15 = 2x DRIGHT + 5x
        DDOWN over 1x DRIGHT + 5x DUP -- both 10-adjacent splits are tried).
        """
        delta = target - current
        best: Optional[list[str]] = None
        for tens in (delta // 10, -((-delta) // 10)):  # floor and ceil of delta/10
            ones = delta - tens * 10
            steps = ["DRIGHT" if tens > 0 else "DLEFT"] * abs(tens)
            steps += ["DUP" if ones > 0 else "DDOWN"] * abs(ones)
            if best is None or len(steps) < len(best):
                best = steps
        return best or []

    def set_volume_override(self, target: int) -> dict:
        """Open the overlay, walk to Control volume, pin the override to
        ``target`` %, apply, verify from the readout, and close.

        Returns {"value", "enabled", "applied"} on success; raises RuntimeError
        with the exact failing step otherwise. Root-menu fact (live-verified):
        the cursor RESETS to the top entry on a fresh open, and seek_cursor
        re-verifies it per press anyway.
        """
        if not (0 <= target <= 100):
            raise ValueError(f"volume override must be 0..100, got {target}")
        try:
            self.open()
            scr = self.seek_cursor(ROSALINA_SYSCONFIG_ENTRY)
            scr = self.press_and_wait(("A",), after_epoch=scr.epoch)
            scr = self.seek_cursor(ROSALINA_VOLUME_ENTRY)
            scr = self.press_and_wait(("A",), after_epoch=scr.epoch)
            enabled, value = self.parse_volume_screen(scr)
            if enabled is None:
                raise RuntimeError(
                    f"did not land on the volume screen (rows: {scr.text!r})")
            if not enabled:
                # While DISABLED there is no "Value:" row (live-observed); Y
                # enables the override and the row appears with its last value.
                scr = self.press_and_wait(("Y",), after_epoch=scr.epoch)
                enabled, value = self.parse_volume_screen(scr)
                if not enabled or value is None:
                    raise RuntimeError("Y did not ENABLE the volume override")
            if value is None:
                raise RuntimeError(
                    f"override ENABLED but no Value row (rows: {scr.text!r})")
            for b in self.volume_step_buttons(value, target):
                scr = self.press_and_wait((b,), after_epoch=scr.epoch)
            _, value = self.parse_volume_screen(scr)
            if value != target:
                raise RuntimeError(
                    f"stepped to {value}%, wanted {target}% -- readout disagrees")
            scr = self.press_and_wait(("A",), after_epoch=scr.epoch)  # Apply -> "Success!"
            _, value = self.parse_volume_screen(scr)
            if "Success!" not in scr.text or value != target:
                raise RuntimeError(
                    f"apply not confirmed (value {value}%, text {scr.text!r})")
        except BaseException:
            # Never leave the console frozen -- but a secondary close failure
            # must not mask the original walk error.
            try:
                self.close()
            except Exception:
                pass
            raise
        self.close()
        return {"value": value, "enabled": True, "applied": True}


# =========================================================================== #
# Screen sources -- the per-step "eye" that grabs a checkpoint frame
# =========================================================================== #

# The eyes ConsoleCaptureSession.screen_source builds itself (an injected source
# may add more names).
BUILTIN_SCREEN_SOURCES = ("ntr", "rosalina-screenshot")


class ScreenSource(Protocol):
    """A pluggable eye that produces a checkpoint frame for one NavStep.

    ``grab(step, screen)`` returns a PIL ``Image`` (upright) or ``None`` when no
    frame was available; the result is handed straight to a :class:`ScreenVerifier`
    (so both eyes must yield the same frame type the verifiers expect). Two
    implementations ship: :class:`NtrScreenSource` (the default -- live video,
    non-invasive) and :class:`RosalinaScreenshotSource` (NTR-free BMP over the
    file service). The source is chosen PER STEP via ``NavStep.source``; the
    default is always NTR, and no step ever swaps the default globally.
    """

    name: str

    def grab(self, step: "NavStep", screen: str):  # pragma: no cover - Protocol
        ...


class NtrScreenSource:
    """The default eye: a fresh frame from the live NTR video stream.

    Non-invasive -- it never touches the app or the Rosalina menu, so it is
    valid at every checkpoint including mid-navigation. This is exactly what
    ``ConsoleCaptureSession._wait_frame`` has always done; it is now one
    :class:`ScreenSource` among (currently two) rather than a hard-wired call.
    """

    name = "ntr"

    def __init__(self, wait_frame: Callable[[str, float], object], timeout: float = 6.0) -> None:
        self._wait_frame = wait_frame
        self._timeout = timeout

    def grab(self, step: "NavStep", screen: str):
        return self._wait_frame(screen, self._timeout)


class RosalinaScreenshotSource:
    """An NTR-free eye: a Rosalina "Take screenshot" BMP over the file service.

    The Rosalina menu's "Take screenshot" writes uncompressed BMPs of the
    *underlying frozen framebuffers* (the app/HOME screen, not the overlay) to
    ``/luma/screenshots/``; the menu is fully navigable blind over the 4951 text
    readout and the BMPs are fetchable on 4952, so an agent can *see* the console
    with NTR not running at all: open menu -> Take screenshot -> close -> fetch
    the BMP that just appeared -> decode (~30 s/look). Uncompressed BMP is HIGHER
    fidelity than the JPEG NTR stream that :class:`RegionMeanVerifier` was built
    to tolerate. (firmware/README.md, "Eyes without NTR".)

    Naming (confirmed against a real dump 2026-07-19):
    ``YYYY-MM-DD_HH-MM-SS.mmm_top.bmp`` / ``_bot.bmp`` (plus ``_top_right.bmp``
    when 3D is on). The file to fetch is found by set difference (list the dir
    BEFORE the screenshot, take what APPEARED after) -- NOT by newest-by-name:
    the directory accumulates litter stamped with bogus FUTURE dates (RTC
    weirdness, 2030/2031), so a name sort over the whole dir picks the wrong
    file. When no new BMP is detected, grab returns None rather than guessing.

    THREE hard constraints, all enforced here as code guards, not just prose:

      (a) Opening the menu FREEZES the app and the GPU. This eye is therefore
          unusable mid-record -- opening the menu would freeze playback and
          destroy the capture. ``grab`` refuses when ``is_recording()`` is true
          (the session wires that to its own record state), so recording code
          can never accidentally reach for it.
      (b) The open combo LEAKS its buttons into the app underneath (DDOWN is
          known-inert at the plaza card boundary; L/SELECT there are UNVERIFIED).
          A NavStep must therefore DECLARE ``menu_leak_safe=True`` before this
          eye may run at its position; otherwise ``grab`` refuses, because the
          leaked press would silently corrupt navigation state.
      (c) The 4951 readout serves ONE reader at a time. This eye drives the menu
          over the SAME :class:`RosalinaMenuDriver` (hence the same 4951 reader)
          that the volume walk uses -- it relocates the single-bind exclusivity
          off NTR onto 4951 rather than removing it. Do not point it at a second,
          independent reader; a concurrent 4951 query starves the walk.
    """

    name = "rosalina-screenshot"
    SCREENSHOT_ENTRY = "Take screenshot"
    SCREENSHOT_DIR = "/luma/screenshots"

    def __init__(self, driver: "RosalinaMenuDriver", ftp_get: Callable,
                 ftp_list: Callable, ip: str, port: int, *,
                 screenshots_dir: Path,
                 is_recording: Callable[[], bool] = lambda: False,
                 decode: Optional[Callable[[Path], object]] = None,
                 screenshot_settle_s: float = 1.0) -> None:
        self._driver = driver
        self._ftp_get = ftp_get
        self._ftp_list = ftp_list
        self._ip = ip
        self._port = port
        self._dir = Path(screenshots_dir)
        self._is_recording = is_recording
        self._decode = decode or self._default_decode
        self._settle = screenshot_settle_s
        self.last_fetched: Optional[str] = None

    def grab(self, step: "NavStep", screen: str = "top"):
        # (a) never open the menu while a recording is running -- it freezes the
        # app the capture is measuring.
        if self._is_recording():
            raise RuntimeError(
                "the Rosalina screenshot eye opens the menu, which FREEZES the "
                "app -- it cannot be used mid-record (constraint a). Grab NTR "
                "frames during a take, or take the screenshot before/after it.")
        # (b) the step must have vouched that the open combo's button leak is
        # inert at this position.
        if not getattr(step, "menu_leak_safe", False):
            raise RuntimeError(
                f"step {step.name!r} did not declare menu_leak_safe; the Rosalina "
                "open combo leaks its buttons into the app underneath, so the "
                "screenshot eye refuses to run where the leak is unverified "
                "(constraint b). Set NavStep.menu_leak_safe=True only where the "
                "leaked press is known inert.")

        # The BASELINE listing must succeed: if it FAILS (vs an empty dir),
        # `before` would be empty and the set difference below would degrade to
        # the whole directory -- litter included -- silently defeating the litter
        # guard. A failed baseline => bail (the same do-not-guess policy used when
        # no new BMP appears), never proceed on an empty baseline.
        before_list = self._list_bmps()
        if before_list is None:
            return None  # could not establish a baseline; do NOT guess from litter
        before = set(before_list)

        self._driver.open()  # NOTE: leaks the open combo into the app (see (b))
        scr = self._driver.seek_cursor(self.SCREENSHOT_ENTRY)
        self._driver.press_and_wait(("A",), after_epoch=scr.epoch)
        # The framebuffer dump lands a moment after the press; give the SD write
        # a beat before we list for the new file.
        time.sleep(self._settle)
        self._driver.close()

        # Fetch the file that APPEARED (set difference), never newest-by-name --
        # the dir carries future-dated litter that a name sort would pick first.
        # A failed AFTER listing is safe: it yields no `appeared`, so we return
        # None below rather than guessing.
        after_list = self._list_bmps() or []
        appeared = sorted(set(after_list) - before)
        picked = self._select(appeared, screen)
        if picked is None:
            return None  # no new screenshot detected; do NOT guess from litter
        local = self._fetch(picked)
        return self._decode(local)

    # -- fetch helpers ------------------------------------------------------ #
    def _list_bmps(self) -> Optional[list[str]]:
        """List the `.bmp` files in the screenshot dir. Returns ``None`` if the
        listing itself FAILED (so callers can distinguish a failed listing from a
        genuinely empty directory); an empty but successful listing returns
        ``[]``. The baseline listing in ``grab()`` must not treat a failure as an
        empty directory -- that would defeat the set-difference litter guard."""
        try:
            entries = self._ftp_list(self._ip, self.SCREENSHOT_DIR, self._port)
        except Exception:
            return None
        return [e.rstrip("/") for e in entries if e.lower().rstrip("/").endswith(".bmp")]

    @staticmethod
    def _select(appeared: list[str], screen: str) -> Optional[str]:
        """Choose the requested screen's BMP among the files that appeared.

        One "Take screenshot" writes ``<ts>_top.bmp`` and ``<ts>_bot.bmp`` (plus
        ``<ts>_top_right.bmp`` when 3D is on). For "top" prefer the plain top
        framebuffer, NOT the 3D right-eye. ``appeared`` holds only files from THIS
        capture (set difference), so a max-by-name tiebreak inside it is safe --
        the future-dated litter is never in this set. Returns None if empty.
        """
        if not appeared:
            return None
        low = [(n, n.lower()) for n in appeared]
        if screen == "bottom":
            tagged = [n for n, l in low if "_bot" in l]
        else:
            tagged = [n for n, l in low if "_top" in l and "_top_right" not in l]
            if not tagged:  # only the 3D right-eye landed
                tagged = [n for n, l in low if "_top" in l]
        return max(tagged) if tagged else max(appeared)

    def _fetch(self, name: str) -> Path:
        remote = f"{self.SCREENSHOT_DIR}/{name}"
        self._dir.mkdir(parents=True, exist_ok=True)
        local = self._dir / name
        self._ftp_get(self._ip, remote, str(local), self._port)
        self.last_fetched = str(local)
        return local

    @staticmethod
    def _default_decode(path: Path):
        try:
            from PIL import Image  # the harness env (n3ds-mcp venv) ships Pillow
        except ImportError as exc:  # pragma: no cover - env-dependent
            raise RuntimeError(
                "Pillow is required to decode Rosalina BMP screenshots; install "
                "it into the harness env (the n3ds-mcp venv already has it).") from exc
        img = Image.open(path)
        img.load()  # force the decode so the file handle can be released
        return img


class DirectoryScreenSource:
    """An eye fed from outside: the first frame file that lands in a directory
    AFTER the grab was asked for.

    The console streams video to ONE host port (UDP 8001), and an n3ds MCP
    session holds it, so a harness run alongside an agent's session has no NTR
    frames of its own. The session can still see: every ``get_screen`` call
    saves its frame as a PNG (``both`` as one 400x480 image, see
    :func:`screens_from_image`). Point this eye at that folder
    (``--eye-dir``) and ``navigate`` blocks at each checkpoint until the
    session takes its next look, then verifies that frame with the normal
    predicates -- the whole path runs as the harness's code, with the
    session's screen as the only substitute. A frame saved before the grab
    began is never used (a stale look of an earlier screen would pass a
    checkpoint the console has not reached). ``timeout_s`` expiring returns
    None, which the verifier reports as "no frame".
    """

    name = "directory"

    def __init__(self, directory, *, pattern: str = "*.png",
                 timeout_s: float = 120.0, poll_s: float = 0.25,
                 decode: Optional[Callable[[Path], object]] = None) -> None:
        self._dir = Path(directory)
        self._pattern = pattern
        self._timeout = timeout_s
        self._poll = poll_s
        self._decode = decode or RosalinaScreenshotSource._default_decode
        self.last_used: Optional[str] = None

    def _snapshot(self) -> dict:
        """{path: (mtime_ns, size)} of every candidate file right now."""
        seen = {}
        for p in self._dir.glob(self._pattern):
            try:
                st = p.stat()
            except OSError:
                continue
            seen[p] = (st.st_mtime_ns, st.st_size)
        return seen

    def grab(self, step: "NavStep", screen: str = "top"):
        # "Saved after the grab began" is decided by SET DIFFERENCE against what
        # the directory held when it began (a new name, or the same name with a
        # new mtime/size), never by comparing file times with this process's
        # clock: the two disagree by tens of milliseconds on Windows, and a
        # frame saved just before the grab would sometimes read as newer.
        before = self._snapshot()
        deadline = time.monotonic() + self._timeout
        while True:
            now = self._snapshot()
            fresh = sorted((key[0], p) for p, key in now.items()
                           if before.get(p) != key)
            for _, p in reversed(fresh):
                try:
                    screens = screens_from_image(self._decode(p))
                except Exception:
                    continue  # half-written, or not a 3DS frame: ask again
                if screen in screens:
                    self.last_used = str(p)
                    return screens[screen]
            if time.monotonic() >= deadline:
                return None
            time.sleep(self._poll)


# =========================================================================== #
# Plaza navigation path (live-verified on the console, 2026-07-18)
# =========================================================================== #

# Music-player track order in the plaza: Entrance, Main Theme 1 (= battery A),
# Main Theme 2-6, ???, Salesbunny, StreetPass Birthdays, VIP Room, Puzzle Swap
# (Title, Collected Pieces, Panel Complete, All Panels Complete), then the Find
# Mii tracks (Title, Palace Theme, Kidnapped!, Captive Mii, Venture Forth, To
# Battle Heroes!, Current Results, Fight On Heroes!, Dark Room, Armored Fiend,
# Ultimate Ghost, ...). The value is the number of DDOWN presses from the top
# of the list (the cursor starts on Entrance) to that track.
#
# "Find Mii - Dark Room" = capture-cartridge battery B (BGM_DEN_EMPTY_LANDSCAPE)
# is 23. Walked and READ on the console 2026-11-28: a 22-press burst at the
# harness's own timing (80 ms hold, 300 ms wait) landed on "Fight On, Heroes!",
# 23 on "Dark Room", twice from a freshly opened list. The July count of 22 was
# wrong, and a count is never proof anyway: that day two short walks (one in
# this list, one in the Rosalina menu) moved two rows further than the presses
# sent, cause unknown (doubled presses are the suspect), and a whole capture of
# the wrong track was made once by counting. So the Dark Room entry also carries
# a checkpoint on the highlighted row's title (:data:`PLAZA_TRACK_CHECKS`),
# which fails the path before the A that plays. Main Theme 1/2 and Entrance sit
# in the first screen of the list, where the highlight is not on that row; they
# keep the count only.
PLAZA_TRACKS: dict[str, int] = {
    "Entrance": 0,
    "Main Theme 1": 1,   # = capture-cartridge battery A (BGM_MAIN_Mii_Only_One)
    "Main Theme 2": 2,
    "Find Mii - Dark Room": 23,  # = capture-cartridge battery B (BGM_DEN_EMPTY_LANDSCAPE)
}

# The highlighted row of the track list (top screen, 400x240): once the list has
# scrolled (every track past the third) the highlight sits at the same place, a
# light-green bar with the two-line title ("Find Mii" / "Dark Room") in it. The
# region is the title block. Measured 2026-11-28 on four real frames: the same
# track twice differs by 0.0, two different tracks by 17-23 (mean per-channel
# absolute difference over this region), so the 6.0 limit has room both ways for
# JPEG noise from the NTR stream.
PLAZA_TRACK_ROW_REGION: tuple[int, int, int, int] = (70, 96, 190, 50)
PLAZA_TRACK_ROW_MAX_DIFF = 6.0

PLAZA_TRACK_CHECKS: dict[str, ExpectScreen] = {
    "Find Mii - Dark Room": ExpectScreen(
        "track-find-mii-dark-room", "top",
        region=PLAZA_TRACK_ROW_REGION,
        hints={
            "template": "track_find_mii_dark_room.png",
            "max_mean_abs_diff": PLAZA_TRACK_ROW_MAX_DIFF,
            "note": "the highlighted row reads 'Find Mii / Dark Room' (crop of a "
                    "real frame, reference/track_find_mii_dark_room.png)",
        },
    ),
}

# The HOME-menu -> plaza-tile prefix. The HOME layout is USER-MUTABLE (it
# shifts as software is added/moved), so the DRIGHT count is a best-effort
# starting point, NOT a fixed truth -- the plaza-banner checkpoint (the top
# screen names the selected tile BEFORE the launching A) is the real guard, and
# a wrong count fails there loudly rather than launching the wrong tile.
# Layout on 2026-07-19: leftmost = "NTR CFW", then Homebrew Utils, then
# StreetPass Mii Plaza as the 3rd tile -> saturate DLEFT (12 exceeds any
# plausible row length; extra presses no-op at the edge) then 2x DRIGHT. (It was
# the 4th tile / 3x DRIGHT on 07-18; the user removed/moved a tile since --
# exactly why the count is not trusted and the banner checkpoint exists.)
# Start-state contract: the HOME menu with NO suspended software -- the path's
# first step looks (the Rosalina process list, below) and refuses before any
# input otherwise, because the HOME press that opens this prefix RESUMES a
# suspended title. A fresh launch shows splash -> "Please wait" and then
# whichever of the "Careful!" modal, the title card and announcement cards are
# due (none of them is always there); resuming a suspended plaza skips all of
# it, which this path does not model.
DEFAULT_HOME_TO_PLAZA_TAPS: tuple[Tap, ...] = (
    Tap(("HOME",), wait_ms=1500),
) + tuple(
    Tap(("DLEFT",), wait_ms=250) for _ in range(12)
) + tuple(
    Tap(("DRIGHT",), wait_ms=250) for _ in range(2)
)

# Live-measured navigation timings (2026-07-18) -- named next to the other
# calibrated waits so a future retune finds them all in one place.
PLAZA_LAUNCH_WAIT_MS = 12000    # splash + "Please wait" took ~11 s live
MODAL_CLEAR_SETTLE_MS = 4000    # shakedown take-4: a Y sent ~2.4 s after the
                                # last card-dismiss A was SWALLOWED by the
                                # dismissal animation -- this settle is
                                # load-bearing, not cosmetic

# The Music Player tile on the plaza FEATURES grid (4x3, bottom screen):
# row 3 col 1 (bottom-left, the music note) -> touch center. The features grid
# only exists after Y ("Switch Icons") toggles away from the StreetPass GAMES
# grid -- the games grid never contains the Music Player. Touching a tile
# selects + names it on the top screen WITHOUT launching (the reliable
# identify trick); the following A opens it.
MUSIC_PLAYER_TOUCH_XY: tuple[int, int] = (52, 172)

# --- Plaza screen predicates (measured 2026-11-26, three real-console frames)
# Mean RGB of two small top-screen (400x240) regions across the three states the
# plaza presents on entry, off the NTR video stream (JPEG -- hence the wide
# "white" range below):
#
#   region (x, y, w, h)       | title card   | announcement card | walkable plaza
#   name label (126, 221, ..) | (2, 46, 16)  | (38, 81, 53)      | (254, 255, 254)
#   card margin (30, 40, ..)  | (19, 45, 22) | (254, 254, 254)   | (89, 185, 102)
#
# So the walkable plaza is the only state whose name-label region reads white,
# and an announcement card is the only one whose card-margin region reads white.
# The shared plaza-main expectation keys on the NAME LABEL (the walkable-plaza
# target); the card-margin region is kept here for a future "cards still up"
# predicate. Both are shared by the path builder and the tests so the synthetic
# test frames and the live predicate cannot drift apart.
PLAZA_NAME_LABEL_REGION: tuple[int, int, int, int] = (126, 221, 24, 14)
PLAZA_CARD_MARGIN_REGION: tuple[int, int, int, int] = (30, 40, 40, 150)
MEAN_RGB_WHITE: tuple[tuple[int, int], tuple[int, int], tuple[int, int]] = (
    (225, 255), (225, 255), (225, 255),
)

# The walkable-plaza expectation: the name-label region reads white (table
# above). This is the closed-loop clear-modals step's target -- see
# :func:`plaza_music_player_path`.
PLAZA_MAIN_EXPECT = ExpectScreen(
    "plaza-main", "top",
    region=PLAZA_NAME_LABEL_REGION,
    hints={
        "mean_rgb": MEAN_RGB_WHITE,
        "note": "walkable plaza, 'Plaza' label, no card overlay (name-label "
                "region reads white; measured 2026-11-26)",
    },
)


# The plaza has two views and appears to remember the one it was left in
# (measured 2026-11-26, two more frames): the walkable view (the crowd; top-right
# "Y Mii Filter") and the quick plaza (your Mii alone; a "Y Switch Icons" tab at
# the top of the BOTTOM screen). The name-label region above is white in BOTH
# (the label reads the Mii's name in one, "Plaza" in the other), so it cannot
# tell them apart; this bottom-screen (320x240) region can:
#
#   region (x, y, w, h)          | walkable view   | quick plaza
#   switch-icons tab (60, 6, ..) | (61, 133, 118)  | (233, 233, 233)
#
# Y is "Switch Icons" only in the quick plaza. The green button on the bottom
# screen's left edge switches views (run live 2026-11-26): from the walkable view
# ONE touch on it enters the quick plaza; from the quick plaza a touch only
# selects it ("Go to Plaza") and A then enters the walkable view, which opens
# with the title card.
PLAZA_SWITCH_ICONS_TAB_REGION: tuple[int, int, int, int] = (60, 6, 24, 10)
PLAZA_VIEW_TOGGLE_TOUCH_XY: tuple[int, int] = (22, 125)

QUICK_PLAZA_EXPECT = ExpectScreen(
    "quick-plaza", "bottom",
    region=PLAZA_SWITCH_ICONS_TAB_REGION,
    hints={
        "mean_rgb": MEAN_RGB_WHITE,
        "note": "quick plaza: the 'Y Switch Icons' tab on the bottom screen "
                "(tab region reads white; measured 2026-11-26)",
    },
)


# --- HOME-menu start state ---------------------------------------------------
# The harness must start at the HOME menu with no software suspended. With
# something suspended, the path's first tap (HOME) RESUMES it, and every tap
# after that lands in that software. The first step therefore LOOKS, through
# the state check below, and refuses before any HOME press.
#
# The first version of this look was a colour on the HOME menu's bottom bar
# (plain bar with nothing suspended, Close / Manual / Resume with a darker left
# end when something is). It was tied to the HOME THEME: the console shuffles
# themes per boot, and on the 2026-11-28 theme the nothing-suspended bar reads
# (242, 242, 253) where the range wanted a red (250, 65, 100) -- a false refusal
# on a clean console. The Rosalina process list is text, so it does not care:
# nothing suspended = every process is a known system module
# (:data:`SYSTEM_PROCESS_NAMES`); a suspended plaza adds "MEET" and "nfc".
HOME_CLEAR_CHECK = "no-suspended-software"

# One of these per overlay chord the check sent, after the overlay has closed:
# the chord's DDOWN reaches the HOME menu underneath (see
# ConsoleCaptureSession.check_no_suspended_software). The wait is the settle
# before the next input, which is the path's HOME press.
HOME_CHORD_REANCHOR_TAP = Tap(("DUP",), hold_ms=80, wait_ms=500)


def plaza_entry_steps(
    *,
    launch_taps: Sequence[Tap] = DEFAULT_HOME_TO_PLAZA_TAPS,
    modal_clear_a_presses: Optional[int] = None,
    music_player_touch: tuple[int, int] = MUSIC_PLAYER_TOUCH_XY,
    home_check: bool = True,
) -> list[NavStep]:
    """The plaza's steps from the HOME menu to the open track list.

    Flow (live-verified 2026-07-18 with fixed presses; the closed-loop steps
    have run against real-frame crops and, step by step, by hand -- the one
    whole-path run on the console, 2026-11-28, ended in a console crash at the
    launch, see README): HOME -> select the
    plaza tile (banner checkpoint) -> A launches (splash + "Please wait",
    ~11 s) -> clear whatever stands before the plaza -> make sure the plaza is
    in its quick view -> Y switches the bottom grid to FEATURES -> touch selects
    Music Player (top screen names it) -> A opens the track list (cursor on
    Entrance). Selecting and playing a track follow (:func:`track_steps`).

    The clear is CLOSED-LOOP by default (``modal_clear_a_presses=None``). What
    stands before the plaza varies per launch: a "Careful!" modal, a title
    card, zero or more announcement cards, or nothing at all. Each takes one A.
    The clear-modals step verifies first and presses one A per repeat only
    while the plaza is not there (see :class:`NavStep.repeat_until_max`),
    through :data:`PLAZA_MAIN_EXPECT`. An A too many would open the player's
    own Mii's menu, or the game under the cursor. The enter-quick-plaza step
    then checks which of its two views the plaza is in
    (:data:`QUICK_PLAZA_EXPECT`) and touches the view toggle only if it is the
    walkable one. Pass an integer to keep the old fixed-count steps instead,
    for a caller with no usable eye.

    The first step looks at the start state (:data:`HOME_CLEAR_CHECK`): ON by
    default and under the fixed-count override too, because it needs no eye.
    ``home_check=False`` leaves it out -- the opt-out for a run where the owner
    has decided the process-list read is not wanted (see the README's crash
    note); the path then starts with the HOME press that resumes any suspended
    title, so the caller owns that precondition.

    Every step is a checkpoint so a wrong count/layout fails loudly at its step
    rather than silently mis-navigating. Steps without a ``mean_rgb`` hint only
    prove the stream produced a frame; the plaza-main expectation carries the
    measured hint (see the region table above :data:`PLAZA_MAIN_EXPECT`).
    """
    steps: list[NavStep] = []
    if home_check:
        # Look before the first tap: that tap is HOME, which resumes suspended
        # software instead of opening the menu. The look sends the overlay's
        # own input: the open chord (L+DDOWN+SELECT, whose DDOWN reaches the
        # HOME menu underneath), then DDOWN, A and DRIGHT presses the overlay
        # consumes, then the close pulse; and, once the overlay has closed, one
        # compensating DUP per chord to undo that leaked DDOWN. It sends no HOME
        # press and touches nothing, so a refusal leaves a suspended title
        # suspended.
        steps.append(NavStep("home-ready", (), settle_ms=0,
                             state_check=HOME_CLEAR_CHECK))
    steps.append(NavStep(
        "select-plaza-tile",
        tuple(launch_taps),
        ExpectScreen("plaza-tile-selected", "top",
                     hints={"note": "top screen shows the StreetPass Mii Plaza banner"}),
        settle_ms=500,
    ))
    steps.append(NavStep(
        "launch-plaza",
        (Tap(("A",), wait_ms=PLAZA_LAUNCH_WAIT_MS),),
        ExpectScreen("careful-modal", "top",
                     hints={"note": "'Careful!' modal ('Play' preselected), or the "
                                    "plaza itself when it opens without one"}),
        settle_ms=1000,
    ))
    if modal_clear_a_presses is None:
        # Closed loop: look first (a plaza that is already there presses
        # nothing), then one A per repeat until the name-label region reads
        # white. One A each clears the "Careful!" modal, the title card and
        # every announcement card -- and NONE of them is always there: a launch
        # into the quick plaza on 2026-11-26 showed no modal and no cards, where
        # an unconditional A would have opened the game under the cursor. The
        # bound is the modal, the title card and seven cards. settle_ms is the
        # wait after EACH A before the re-grab, and on the last press it is also
        # the load-bearing pause before the next step's taps (a tap sent sooner
        # is swallowed; see MODAL_CLEAR_SETTLE_MS).
        steps.append(NavStep(
            "clear-modals",
            (Tap(("A",), wait_ms=2500),),
            PLAZA_MAIN_EXPECT,
            settle_ms=MODAL_CLEAR_SETTLE_MS,
            repeat_until_max=9,
        ))
        # The next step's Y is "Switch Icons" only in the quick plaza; in the
        # walkable view it opens the Mii filter. Look first, and touch the view
        # toggle only while the bottom screen is not the quick plaza's. This is
        # also the gate that stops the path if the step above was satisfied by
        # anything other than a plaza.
        steps.append(NavStep(
            "enter-quick-plaza",
            (Tap((), touch=PLAZA_VIEW_TOGGLE_TOUCH_XY, hold_ms=120, wait_ms=1500),),
            QUICK_PLAZA_EXPECT,
            settle_ms=1000,
            repeat_until_max=2,
        ))
    else:
        # Explicit override: the old fixed-count steps, for a caller with no
        # usable eye (prose-only -- they cannot verify screen identity, and
        # they assume the "Careful!" modal and the quick plaza).
        steps.append(NavStep(
            "enter-plaza",
            (Tap(("A",), wait_ms=5000),),
            ExpectScreen("plaza-cards", "top",
                         hints={"note": "unverified -- title card, announcement "
                                        "card(s) or the plaza; see the table above "
                                        "PLAZA_MAIN_EXPECT"}),
            settle_ms=1000,
        ))
        steps.append(NavStep(
            "clear-modals",
            tuple(Tap(("A",), wait_ms=2500) for _ in range(modal_clear_a_presses)),
            ExpectScreen("plaza-main", "top",
                         hints={"note": "walkable plaza, 'Plaza' label, no card overlay"}),
            settle_ms=MODAL_CLEAR_SETTLE_MS,
        ))
    steps.append(NavStep(
        "switch-icons",
        (Tap(("Y",), hold_ms=120, wait_ms=1200),),
        ExpectScreen("features-grid", "bottom",
                     hints={"note": "features grid (music note bottom-left)"}),
        settle_ms=1000,
    ))
    steps.append(NavStep(
        "select-music-player",
        (Tap((), touch=music_player_touch, hold_ms=120, wait_ms=1000),),
        ExpectScreen("music-player-named", "top",
                     hints={"note": "top screen names 'Music Player'"}),
        settle_ms=500,
    ))
    steps.append(NavStep(
        "open-music-player",
        (Tap(("A",), wait_ms=2500),),
        ExpectScreen("track-list", "top",
                     hints={"note": "track list visible, cursor on Entrance"}),
        settle_ms=800,
    ))
    return steps


# The tap that moves the track-list cursor one row, and the one that plays the
# highlighted track ("A plays, A stops" -- plaza laws, see SoundTestProfile).
NEXT_TRACK_TAP = Tap(("DDOWN",), wait_ms=300)
PLAZA_PLAY_TAPS: tuple[Tap, ...] = (Tap(("A",), wait_ms=500),)
PLAZA_PLAYING_EXPECT = ExpectScreen(
    "playing", "bottom",
    hints={"note": "bottom bar shows 'A: Stop' (playing state)"},
)


def track_steps(
    count: int,
    *,
    next_track_tap: Tap = NEXT_TRACK_TAP,
    track_check: Optional[ExpectScreen] = None,
    play_taps: Sequence[Tap] = PLAZA_PLAY_TAPS,
    playing_expect: ExpectScreen = PLAZA_PLAYING_EXPECT,
) -> list[NavStep]:
    """Select a track in the open list, then play it.

    ``count`` presses of ``next_track_tap`` (none for the top row), then a
    checkpoint, then the play taps. ``track_check`` is the checkpoint's
    expectation: a real predicate on the highlighted row's title where one is
    known (the press count alone is not proof, see :data:`PLAZA_TRACKS`), and
    prose only otherwise. The check is verified BEFORE the play taps, so a
    wrong row stops the path with the track unplayed.
    """
    steps: list[NavStep] = []
    if count > 0:
        steps.append(NavStep(
            "select-track",
            tuple(next_track_tap for _ in range(count)),
            track_check or ExpectScreen(
                "track-highlighted", "top",
                hints={"note": f"track {count} down highlighted"}),
            settle_ms=400,
        ))
    steps.append(NavStep("play", tuple(play_taps), playing_expect, settle_ms=600))
    return steps


def plaza_music_player_path(
    ddown_count: int,
    *,
    launch_taps: Sequence[Tap] = DEFAULT_HOME_TO_PLAZA_TAPS,
    modal_clear_a_presses: Optional[int] = None,
    music_player_touch: tuple[int, int] = MUSIC_PLAYER_TOUCH_XY,
    track_check: Optional[ExpectScreen] = None,
    home_check: bool = True,
) -> list[NavStep]:
    """The whole plaza path to a music-player track: :func:`plaza_entry_steps`,
    then ``ddown_count`` presses to the track and the play (:func:`track_steps`)."""
    return plaza_entry_steps(
        launch_taps=launch_taps,
        modal_clear_a_presses=modal_clear_a_presses,
        music_player_touch=music_player_touch,
        home_check=home_check,
    ) + track_steps(ddown_count, track_check=track_check)


def plaza_path_for_track(track_name: str, **kwargs) -> list[NavStep]:
    """Navigation path for a named track (see :data:`PLAZA_TRACKS`)."""
    if track_name not in PLAZA_TRACKS:
        raise KeyError(
            f"unknown plaza track {track_name!r}; known: {sorted(PLAZA_TRACKS)}"
        )
    kwargs.setdefault("track_check", PLAZA_TRACK_CHECKS.get(track_name))
    return plaza_music_player_path(PLAZA_TRACKS[track_name], **kwargs)


# The A tap that stops playback (memory: "A plays, A stops"). This is a PLAZA
# law, not a universal one -- see SoundTestProfile.stop_playback_tap.
STOP_PLAYBACK_TAP = Tap(("A",), wait_ms=300)


# =========================================================================== #
# Sound-test profile -- the per-title navigation contract
# =========================================================================== #

def plaza_profile_entry(profile: "SoundTestProfile", **overrides) -> list[NavStep]:
    """The plaza's entry steps (:func:`plaza_entry_steps`) with the profile's own
    prefix / touch / modal-clear settings, each overridable per call."""
    return plaza_entry_steps(
        launch_taps=overrides.pop("launch_taps", profile.home_to_target_taps),
        modal_clear_a_presses=overrides.pop("modal_clear_a_presses",
                                            profile.modal_clear_a_presses),
        music_player_touch=overrides.pop("music_player_touch",
                                         profile.music_player_touch),
        home_check=overrides.pop("home_check", profile.home_check),
        **overrides,
    )


@dataclass
class SoundTestProfile:
    """A title's sound-test navigation contract: everything the harness needs to
    reach a track and play it, as data.

    A path is three parts, and the profile supplies each:

    * ``entry_steps`` -- from the start state to the track list showing. Either
      a plain sequence of :class:`NavStep` (a title whose way in is fixed) or a
      callable ``(profile, **overrides) -> steps`` (the plaza's, which depends
      on the launch prefix and the modal-clear settings; see
      :func:`plaza_profile_entry`). ``home_to_target_taps`` is the HOME ->
      launch prefix such a callable reads.
    * the track select -- ``tracks`` maps a track name to the number of
      ``next_track_tap`` presses from the top of the list, and ``track_checks``
      optionally gives a track a REAL checkpoint on the highlighted row
      (:class:`RegionMeanVerifier`'s ``template`` predicate), because a press
      count is not proof the cursor is where it should be.
    * the play -- ``play_taps`` with the ``playing_expect`` checkpoint, and
      ``stop_playback_tap`` for afterwards ("A stops" is a plaza law; another
      title might use B or START, or have no single-tap stop: None).

    ``seconds_per_pass`` is the loop length per battery letter. A new title is
    one more instance of this class registered in :data:`PROFILES` -- the CLI
    picks it by ``--profile``. :data:`PLAZA_PROFILE` is the only real one and
    reproduces today's behavior exactly. (Do not speculatively add other
    titles' profiles -- fill one in only when its walk is actually verified on
    hardware.)
    """

    name: str
    tracks: dict[str, int]
    home_to_target_taps: tuple[Tap, ...]
    seconds_per_pass: dict[str, float]
    # Tap is a (by-convention immutable) mutable dataclass, so the default comes
    # via a factory returning the shared singleton. None => no single-tap stop.
    stop_playback_tap: Optional[Tap] = field(default_factory=lambda: STOP_PLAYBACK_TAP)
    music_player_touch: tuple[int, int] = MUSIC_PLAYER_TOUCH_XY
    # None (the default) builds the closed-loop clear-modals step -- repeat the
    # A until the walkable plaza verifies, at most 9 times (see
    # :func:`plaza_entry_steps`). An integer keeps the fixed-count press list,
    # for a caller with no usable eye.
    modal_clear_a_presses: Optional[int] = None
    track_checks: dict[str, ExpectScreen] = field(default_factory=dict)
    entry_steps: object = plaza_profile_entry  # Sequence[NavStep] | Callable
    next_track_tap: Tap = field(default_factory=lambda: NEXT_TRACK_TAP)
    play_taps: tuple[Tap, ...] = PLAZA_PLAY_TAPS
    playing_expect: ExpectScreen = field(default_factory=lambda: PLAZA_PLAYING_EXPECT)
    # Whether the plaza's entry steps begin with the process-list look at the
    # HOME menu (default ON; see HOME_CLEAR_CHECK). Read by plaza_profile_entry;
    # a fixed-entry profile carries its own steps and ignores it.
    home_check: bool = True

    def path_for_track(self, track_name: str, **overrides) -> list[NavStep]:
        """Navigation path to ``track_name``: the entry steps, the track select
        (with this track's check, if it has one), the play.

        ``overrides`` go to a callable ``entry_steps`` (the plaza's launch
        prefix, modal-clear count, music-player touch); a fixed ``entry_steps``
        takes none. For the plaza profile the result is exactly what
        :func:`plaza_path_for_track` always built.
        """
        if track_name not in self.tracks:
            raise KeyError(
                f"unknown track {track_name!r} for profile {self.name!r}; "
                f"known: {sorted(self.tracks)}")
        if callable(self.entry_steps):
            entry = list(self.entry_steps(self, **overrides))
        else:
            if overrides:
                raise TypeError(
                    f"profile {self.name!r} has fixed entry steps and takes no "
                    f"overrides (got {sorted(overrides)})")
            entry = list(self.entry_steps)
        return entry + track_steps(
            self.tracks[track_name],
            next_track_tap=self.next_track_tap,
            track_check=self.track_checks.get(track_name),
            play_taps=self.play_taps,
            playing_expect=self.playing_expect,
        )


# The default profile: the StreetPass Mii Plaza music player, the only title the
# harness has ever driven. Composed from the live-verified plaza constants above
# so behavior is identical to the pre-profile harness.
PLAZA_PROFILE = SoundTestProfile(
    name="streetpass-mii-plaza",
    tracks=PLAZA_TRACKS,
    home_to_target_taps=DEFAULT_HOME_TO_PLAZA_TAPS,
    seconds_per_pass=SECONDS_PER_PASS_V2,
    stop_playback_tap=STOP_PLAYBACK_TAP,
    music_player_touch=MUSIC_PLAYER_TOUCH_XY,
    modal_clear_a_presses=None,  # closed-loop card clear (see the field above)
    track_checks=PLAZA_TRACK_CHECKS,
    entry_steps=plaza_profile_entry,
)

# Every profile the CLI can drive, by name (`--profile`). A new title is one
# more entry; nothing in the navigation code changes.
PROFILES: dict[str, SoundTestProfile] = {PLAZA_PROFILE.name: PLAZA_PROFILE}


# =========================================================================== #
# Verdict runner (shells out to tools/console-tolerance)
# =========================================================================== #

VerdictRunner = Callable[[list[str]], tuple[int, str, str]]


def _subprocess_verdict_runner(argv: list[str]) -> tuple[int, str, str]:
    """Run console_tolerance.py and return (exit, stdout, stderr)."""
    proc = subprocess.run(argv, capture_output=True, text=True, timeout=600)
    return proc.returncode, proc.stdout, proc.stderr


# =========================================================================== #
# The pipeline
# =========================================================================== #

class ConsoleCaptureSession:
    """Orchestrates the capture pipeline over reusable, injectable dependencies.

    Every collaborator can be injected for offline testing against the n3ds-mcp
    simulators: an ``InputClient`` (real, pointed at SimInputSink), an
    ``NTRClient`` (real, pointed at SimNTR), the ftp callables (fake ftp store),
    the recorder (fake ffmpeg) and the verdict runner (canned exit codes). With
    nothing injected it lazily builds real clients from the config.
    """

    def __init__(
        self,
        cfg: CaptureConfig,
        *,
        input_client: Optional[InputClient] = None,
        ntr_client: Optional[NTRClient] = None,
        ftp_put: Optional[Callable] = None,
        ftp_get: Optional[Callable] = None,
        ftp_list: Optional[Callable] = None,
        recorder: Optional[Recorder] = None,
        verifier: Optional[ScreenVerifier] = None,
        verdict_runner: Optional[VerdictRunner] = None,
        rosalina_driver: Optional[RosalinaMenuDriver] = None,
        screen_sources: Optional[dict[str, ScreenSource]] = None,
    ) -> None:
        self.cfg = cfg
        self._input = input_client
        self._ntr = ntr_client
        self._ntr_started = ntr_client is not None
        self._ftp_put = ftp_put or devtools.ftp_put
        self._ftp_get = ftp_get or devtools.ftp_get
        self._ftp_list = ftp_list or devtools.ftp_list
        self._recorder = recorder or FfmpegRecorder()
        # Default verifier: region-mean identity checks where a step carries a
        # mean_rgb hint, frame-presence-only otherwise (AcceptingVerifier kept
        # as the wrapped fallback so hint-less steps behave exactly as before).
        self._verifier = verifier or RegionMeanVerifier(AcceptingVerifier())
        self._verdict_runner = verdict_runner or _subprocess_verdict_runner
        self._rosalina = rosalina_driver
        # Per-step screen "eyes"; seeded from injection (tests), otherwise built
        # lazily by screen_source(). NTR is always the default.
        self._sources: dict[str, ScreenSource] = dict(screen_sources or {})
        # True only while a take is in flight -- the Rosalina screenshot eye
        # reads this to refuse opening the (app-freezing) menu mid-record.
        self._recording = False

    # -- lazy real clients -------------------------------------------------- #
    def input_client(self) -> InputClient:
        if self._input is None:
            ip = self.cfg.n3ds.require_ip()
            self._input = InputClient(ip, self.cfg.n3ds.input_port)
        return self._input

    def ntr_client(self) -> NTRClient:
        if self._ntr is None:
            ip = self.cfg.n3ds.require_ip()
            self._ntr = NTRClient(
                ip,
                control_port=self.cfg.n3ds.control_port,
                video_port=self.cfg.n3ds.video_port,
                quality=self.cfg.n3ds.quality,
                priority_screen=self.cfg.n3ds.priority_screen,
            )
        if not self._ntr_started:
            self._ntr.start()
            self._ntr_started = True
        return self._ntr

    def _ntr_is_streaming(self) -> bool:
        """True iff an NTR video stream is currently up on THIS session.

        Only inspects the already-built client -- it never constructs or starts
        one, because doing so would itself begin streaming (and the whole point
        of the caller, deploy(), is that a sustained STOR dies under an active
        stream). A started client that reports ``connected`` is streaming; if
        status can't be read, assume up (refusing the write is the safe side).
        """
        if self._ntr is None or not self._ntr_started:
            return False
        try:
            return bool(self._ntr.status().get("connected"))
        except Exception:
            return True

    def rosalina_driver(self) -> RosalinaMenuDriver:
        if self._rosalina is None:
            ip = self.cfg.n3ds.require_ip()
            self._rosalina = RosalinaMenuDriver(
                self.input_client(),
                RosalinaReader(ip, self.cfg.n3ds.cmd_port),
                menu_combo=sorted(self.cfg.n3ds.menu_combo),
            )
        return self._rosalina

    def _known_screen_sources(self) -> set[str]:
        """The names :meth:`screen_source` resolves: the built-in eyes and any
        injected one."""
        return set(BUILTIN_SCREEN_SOURCES) | set(self._sources)

    def screen_source(self, name: str) -> ScreenSource:
        """Resolve a NavStep's ``source`` name to a :class:`ScreenSource`.

        Sources are built lazily and cached. ``"ntr"`` wraps the always-present
        NTR frame grab; ``"rosalina-screenshot"`` drives the SHARED Rosalina
        menu driver (one 4951 reader; see constraint (c)) plus the file service,
        and is wired to this session's record state so it refuses to open the
        menu mid-record. Unknown names raise -- a step opting into a source that
        does not exist is a wiring bug, not a silent NTR fallback.
        """
        src = self._sources.get(name)
        if src is not None:
            return src
        if name == "ntr":
            src = NtrScreenSource(self._wait_frame)
        elif name == "rosalina-screenshot":
            ip = self.cfg.n3ds.require_ip()
            src = RosalinaScreenshotSource(
                self.rosalina_driver(), self._ftp_get, self._ftp_list,
                ip, self.cfg.n3ds.ftp_port,
                screenshots_dir=self.cfg.captures_dir / "screenshots",
                is_recording=lambda: self._recording,
            )
        else:
            raise ValueError(
                f"unknown screen source {name!r}; known: "
                f"{sorted(self._known_screen_sources())}")
        self._sources[name] = src
        return src

    def close(self) -> None:
        if self._ntr is not None and self._ntr_started:
            try:
                self._ntr.stop()
            except Exception:
                pass
        if self._input is not None:
            try:
                self._input.close()
            except Exception:
                pass

    def __enter__(self) -> "ConsoleCaptureSession":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    # -- helpers ------------------------------------------------------------ #
    def _wait_frame(self, screen: str, timeout: float = 6.0):
        """Poll the NTR client until a fresh frame for ``screen`` decodes."""
        ntr = self.ntr_client()
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            got = ntr.get_frame(screen)
            if got is not None:
                return got[0]
            time.sleep(0.05)
        return None

    def _run_taps(self, taps: Sequence[Tap]) -> None:
        ic = self.input_client()
        for tap in taps:
            if tap.touch is not None:
                ic.touch(tap.touch[0], tap.touch[1], hold_ms=tap.hold_ms)
            if tap.buttons:
                ic.press(list(tap.buttons), hold_ms=tap.hold_ms)
            if tap.wait_ms > 0:
                time.sleep(tap.wait_ms / 1000.0)

    # -- state checks (NavStep.state_check) -------------------------------- #
    def check_no_suspended_software(self) -> tuple[bool, str]:
        """Is the HOME menu clear: no title running or suspended under it?

        Reads Rosalina's process list (:meth:`RosalinaMenuDriver.list_processes`)
        and refuses on any process that is not a known system module
        (:data:`SYSTEM_PROCESS_NAMES`). It cannot be answered from a screen: the
        HOME menu's cues (a "Suspended Software" panel, a Close / Manual /
        Resume bar) are drawn in the console's HOME theme, which shuffles per
        boot, and a colour range on them gave a false refusal on a clean
        console. If the list cannot be read at all the answer is also no -- the
        path's next tap is the HOME press that resumes suspended software, so
        "could not tell" must stop it too.

        The overlay's open chord leaks a DDOWN into the HOME menu underneath, so
        the check ends with the compensating DUP per chord (see
        :meth:`_undo_overlay_leak`), whatever the verdict. A driver that cannot
        even be built (no console IP configured) is a refusal too, before any
        input.
        """
        try:
            driver = self.rosalina_driver()
        except Exception as exc:
            return False, (
                f"could not set up the Rosalina driver ({exc}); not starting, "
                "because the HOME press that begins the path would RESUME a "
                "suspended title and nothing was read to rule one out.")
        with self._undo_overlay_leak(driver):
            return self._home_verdict(driver)

    @contextlib.contextmanager
    def _undo_overlay_leak(self, driver):
        """Around an overlay round-trip: undo the chord's leaked DDOWN after it.

        The overlay's open chord (L+DDOWN+SELECT) reaches the app underneath,
        DDOWN included, and on the HOME menu a leaked DDOWN can leave the cursor
        a row lower -- while the plaza prefix that follows (12 DLEFT, 2 DRIGHT)
        is row-relative (the DLEFT saturation fixes the column only). So on every
        exit of the block, normal or not, one compensating DUP per chord the
        driver sent inside it (:attr:`RosalinaMenuDriver.chords_sent`; a re-sent
        chord counts twice) goes out through the shared input client, after the
        overlay has closed. Both overlay round-trips the session makes use this:
        the process-list look and the volume walk.

        Safe whether or not the leak landed, given what the path already assumes
        -- that the cursor starts on the plaza tile's row, the TOP row: if the
        DDOWN moved the cursor down one row, the DUP moves it back; if the DDOWN
        did nothing (a one-row HOME menu), a DUP from the top row does nothing
        either. That a DUP is a no-op from the top row is the owner's account of
        the HOME menu and has NOT been measured. A HOME layout with the plaza on
        a lower row needs the prefix made row-absolute instead (see the README).
        """
        chords_before = getattr(driver, "chords_sent", 0)
        try:
            yield
        finally:
            leaked = getattr(driver, "chords_sent", 0) - chords_before
            if leaked > 0:
                self._run_taps([HOME_CHORD_REANCHOR_TAP] * leaked)

    def _home_verdict(self, driver) -> tuple[bool, str]:
        try:
            processes = driver.list_processes()
        except Exception as exc:
            return False, (
                f"could not read the Rosalina process list ({exc}); not starting, "
                "because the HOME press that begins the path would RESUME a "
                "suspended title. Needs the n3ds-mcp Luma fork's text readout "
                "(port 4951).")
        found = unknown_processes(processes)
        if found:
            names = ", ".join(f"{p.name} (pid {p.pid})" for p in found)
            return False, (
                f"software is running or suspended under the HOME menu: {names}. "
                "Close it first (HOME, then X, then A on the suspended-software "
                "bar), and start again. If this is a system module the list "
                "does not know, add its name to SYSTEM_PROCESS_NAMES.")
        return True, f"no software under the HOME menu ({len(processes)} system processes)"

    def _state_checks(self) -> dict:
        return {HOME_CLEAR_CHECK: self.check_no_suspended_software}

    def _run_state_check(self, name: str) -> tuple[bool, str]:
        checks = self._state_checks()
        if name not in checks:
            raise ValueError(f"unknown state check {name!r}; known: {sorted(checks)}")
        return checks[name]()

    # -- stage 1: preflight ------------------------------------------------- #
    def preflight(self, *, reapply_volume: bool = True) -> StageResult:
        """File service reachable + NTR stream healthy, and (optionally)
        re-apply the Rosalina volume-override pin."""
        data: dict = {}

        # File service reachable: a directory listing round-trips. (Default =
        # the Rosalina file service, port 4952, on at boot in dev mode.)
        try:
            entries = self._ftp_list(self.cfg.n3ds.require_ip(), "/", self.cfg.n3ds.ftp_port)
            data["ftp_entries"] = len(entries)
        except Exception as exc:
            return StageResult(
                "preflight", False,
                f"file service unreachable (port {self.cfg.n3ds.ftp_port}): {exc}", data)

        # NTR stream healthy: a frame arrives and status reports connected.
        try:
            frame = self._wait_frame("top", timeout=6.0)
            st = self.ntr_client().status()
            data["ntr"] = st
            if frame is None or not st.get("connected"):
                return StageResult(
                    "preflight", False,
                    f"NTR stream not healthy (connected={st.get('connected')}, "
                    f"frame={'yes' if frame is not None else 'no'})", data)
        except Exception as exc:
            return StageResult("preflight", False, f"NTR stream error: {exc}", data)

        # Re-apply the Rosalina volume-override pin (readout-verified).
        vol = self.reapply_rosalina_volume() if reapply_volume else None
        if vol is not None:
            data["volume"] = vol.data
            if not vol.ok:
                return StageResult("preflight", False, f"volume re-apply failed: {vol.message}", data)

        return StageResult("preflight", True,
                           f"file service + NTR healthy (fps {data['ntr'].get('fps', 0):.1f})", data)

    def reapply_rosalina_volume(self) -> StageResult:
        """Re-apply the Rosalina volume-override pin (readout-verified).

        The camera-shutter path can silently reset the override, so the capture
        preflight re-applies it every run. The walk is closed-loop over the
        Rosalina text readout (see :class:`RosalinaMenuDriver`): every press is
        confirmed from the cursor text and the applied value is read back from
        the "Value: [NN%]" row, so a drifted menu or a dropped input FAILS the
        preflight instead of silently mis-pinning the level. Run this while the
        console sits on the HOME menu. The walk's open chord leaks a DDOWN into
        whatever is under the overlay, so the walk ends with the compensating DUP
        (:meth:`_undo_overlay_leak`), whether it succeeded or not.
        """
        if self.cfg.rosalina_volume is None:
            return StageResult(
                "volume", True,
                "SKIPPED: no Rosalina volume override configured "
                "(CaptureConfig.rosalina_volume is None); the analog slider "
                "position is authoritative for this run.",
                {"applied": False, "volume": None, "skipped": True},
            )
        try:
            driver = self.rosalina_driver()
            with self._undo_overlay_leak(driver):
                result = driver.set_volume_override(self.cfg.rosalina_volume)
        except Exception as exc:
            return StageResult(
                "volume", False,
                f"volume-override walk failed: {exc}",
                {"applied": False, "volume": self.cfg.rosalina_volume, "todo": False},
            )
        return StageResult(
            "volume", True,
            f"Rosalina volume override pinned at {result['value']}% (readout-verified)",
            {**result, "volume": result["value"], "todo": False},
        )

    # -- stage 2: deploy ---------------------------------------------------- #
    def deploy(self, local_bcsar: str | Path, *, remote: Optional[str] = None) -> StageResult:
        """Verify-first cartridge deploy over the file service (no ftpd).

        Pushes straight over the boot-time Rosalina file service (port 4952,
        ``cfg.n3ds.ftp_port``) to the ``/luma/titles/`` STOR-only content lane --
        the ftpd-on-:5000 leg is retired (legacy ftpd still works if you set
        N3DS_FTP_PORT=5000, but nothing requires it). Verify-first is preserved:
        RETR the remote back and sha256-compare; identical bytes skip the push;
        differing/absent bytes are pushed, then re-verified.

        Two content-lane facts are guarded up front, before any bytes move:

          * **16 MiB ceiling** (``cfg.max_content_bytes`` / FS_MAX_CONTENT_BYTES).
            FTP STOR carries no size upfront, so the firmware can only refuse an
            oversize write AFTER streaming the whole file (16 MiB took 149 s on
            hardware). The local size is known, so an over-ceiling cartridge is
            refused here without touching the wire.
          * **no MKD.** The titles lane replaces bytes at an existing path only;
            there is no MKD/RNFR, so the LayeredFS directory tree must already
            exist on the SD. A STOR that fails because the parent directory is
            missing is diagnosed with an explicit hint (see _titles_deploy_hint).
          * **not while NTR streams.** A sustained STOR dies within seconds under
            an active NTR-HR video stream; when a push is actually needed and the
            stream is up, deploy refuses fast (see _ntr_is_streaming) instead of
            streaming a few KB and dying with a socket reset. The verify-only
            path is unaffected -- RETR works fine under NTR -- so an already-
            deployed cartridge still verifies with the stream up.
        """
        local_bcsar = Path(local_bcsar)
        if not local_bcsar.is_file():
            return StageResult("deploy", False, f"local .bcsar not found: {local_bcsar}", {})
        remote = remote or self.cfg.luma_bcsar_path

        # Client-side size guard -- refuse BEFORE any network I/O (see docstring).
        size = local_bcsar.stat().st_size
        if size > self.cfg.max_content_bytes:
            mib = self.cfg.max_content_bytes / (1024 * 1024)
            return StageResult(
                "deploy", False,
                f"cartridge is {size:,} B, over the /luma/titles/ content-lane "
                f"ceiling of {self.cfg.max_content_bytes:,} B ({mib:.0f} MiB) -- "
                f"refusing before transfer (an oversize STOR is only refused "
                f"after streaming the whole file: ~149 s for 16 MiB).",
                {"remote": remote, "size_bytes": size,
                 "max_content_bytes": self.cfg.max_content_bytes})

        ip = self.cfg.n3ds.require_ip()
        port = self.cfg.n3ds.ftp_port

        local_hash = hashlib.sha256(local_bcsar.read_bytes()).hexdigest()
        readback = self.cfg.captures_dir / (local_bcsar.stem + ".readback.bcsar")
        readback.parent.mkdir(parents=True, exist_ok=True)

        def remote_sha256() -> str:
            self._ftp_get(ip, remote, str(readback), port)
            return hashlib.sha256(readback.read_bytes()).hexdigest()

        # Read-back first: if the remote already carries these exact bytes the
        # push is a no-op. RETR is always allowed, so this works even before a
        # first deploy (a missing remote just raises and falls through).
        preread_error: Optional[str] = None
        try:
            if remote_sha256() == local_hash:
                return StageResult(
                    "deploy", True,
                    f"already deployed + verified (sha256 {local_hash[:12]}, no push needed)",
                    {"remote": remote, "local_sha256": local_hash,
                     "remote_sha256": local_hash, "readback": str(readback),
                     "pushed": False})
        except Exception as exc:
            # A missing remote (fresh install) falls through to the push; keep
            # the error so a transport failure stays diagnosable if the push
            # then fails too.
            preread_error = str(exc)

        # A write is now needed. NTR streaming and a sustained STOR are mutually
        # exclusive: live-measured 2026-07-19, a multi-MB push dies within
        # seconds under an active NTR-HR stream (6.1 MB aborted at 8 KB, a 1 MB
        # staging push at ~144 KB after 3 s; WinError 10053 both times), while
        # the same push on a quiet radio completed in 45.6 s. RETR is unaffected
        # (so the verify-only path above already returned OK even with the stream
        # up). Refuse the write up front rather than streaming a few KB and dying
        # with a bare socket error.
        if self._ntr_is_streaming():
            return StageResult(
                "deploy", False,
                "NTR video stream is up -- a sustained STOR dies within seconds "
                "under NTR-HR (the write and the stream are mutually exclusive; "
                "a multi-MB push aborts after a few KB with a socket reset). "
                "Stop the NTR stream (or reboot to a quiet radio) and retry. The "
                "verify-first read-back is unaffected, so an already-deployed "
                "cartridge still verifies with the stream up -- only a NEW push "
                "is refused here.",
                {"remote": remote, "local_sha256": local_hash,
                 "ntr_streaming": True, "pushed": False})

        try:
            self._ftp_put(ip, str(local_bcsar), remote, port)
        except Exception as exc:
            hint = self._titles_deploy_hint(ip, remote, port)
            return StageResult("deploy", False, f"ftp_put failed: {exc}{hint}",
                               {"remote": remote, "local_sha256": local_hash,
                                "preread_error": preread_error})

        try:
            remote_hash = remote_sha256()
        except Exception as exc:
            return StageResult("deploy", False, f"ftp_get readback failed: {exc}",
                               {"remote": remote, "local_sha256": local_hash})

        data = {"remote": remote, "local_sha256": local_hash,
                "remote_sha256": remote_hash, "readback": str(readback),
                "pushed": True}
        if remote_hash != local_hash:
            return StageResult("deploy", False,
                               f"hash mismatch after push (local {local_hash[:12]} != "
                               f"remote {remote_hash[:12]}) -- the push did not land intact", data)
        return StageResult("deploy", True,
                           f"cartridge pushed + verified (sha256 {local_hash[:12]})", data)

    def _titles_deploy_hint(self, ip: str, remote: str, port: int) -> str:
        """Diagnose a failed titles-lane STOR into an actionable hint.

        The most common fresh-deploy failure is a missing parent directory: the
        titles lane has no MKD, and FS_OPEN_CREATE will not make a directory, so
        STOR into a path whose LayeredFS tree was never created on the SD fails
        fast. RETR/LIST are always allowed, so we probe the parent directory --
        if it does not list, that is the cause and we say so. Otherwise fall back
        to a generic content-lane note (dev mode off, path outside /luma/titles/,
        transient link).
        """
        parent = remote.rsplit("/", 1)[0] or "/"
        try:
            self._ftp_list(ip, parent, port)
            dir_ok = True
        except Exception:
            dir_ok = False
        if not dir_ok:
            return (f" -- the remote directory {parent} does not exist on the SD "
                    f"card. The /luma/titles/ content lane has no MKD (it replaces "
                    f"bytes at an existing path only), so the LayeredFS tree must "
                    f"already exist -- create it via a card reader / an installed "
                    f"cartridge, then redeploy.")
        note = (f" -- writes go to the /luma/titles/ STOR-only content lane on the "
                f"file service (port {port}); confirm the console is in dev mode "
                f"and the target is under /luma/titles/.")
        if port != DEFAULT_FTP_PORT:
            note += (f" (You are on port {port}, not the file service default "
                     f"{DEFAULT_FTP_PORT} -- legacy ftpd is not required for deploy.)")
        return note

    # -- stage 3: navigate -------------------------------------------------- #
    @staticmethod
    def _require_closed_loop_predicates(path: Sequence[NavStep]) -> None:
        """Refuse a closed-loop step with no real predicate BEFORE any tap.

        A closed-loop step drives its repeats from its ExpectScreen's
        ``mean_rgb`` hint. With only the frame-is-present check the loop would
        "succeed" on the first look and press nothing -- silently skipping the
        step -- so a missing hint (or missing expectation) is a wiring error,
        raised before the path drives anything.
        """
        for i, step in enumerate(path):
            if step.repeat_until_max > 0 and not has_real_predicate(step.expect):
                raise ValueError(
                    f"closed-loop step '{step.name}' (#{i}) needs a mean_rgb hint "
                    "on its ExpectScreen: without a region predicate the loop "
                    "would pass the frame-is-present check and press nothing. "
                    "Add hints={'mean_rgb': ...} (or a 'template'; see "
                    "RegionMeanVerifier) or set repeat_until_max=0.")

    def _preflight_path(self, path: Sequence[NavStep]) -> None:
        """Refuse, BEFORE any tap, a path that cannot run to its end.

        Everything a later step needs that can be checked now is checked now: a
        closed-loop step needs a real predicate; a ``template`` hint's picture
        must load and match the region it is compared with; a ``state_check``
        must name a check this session has, and must not share its step with an
        ``expect`` (navigate() would run the check and skip the frame); a
        ``source`` must name an eye this session has. Any of them failing
        mid-path would stop it after the earlier steps had already pressed (or,
        for the state check with a frame, pass it unchecked). Raises ValueError
        naming the step."""
        self._require_closed_loop_predicates(path)
        known = self._state_checks()
        sources = self._known_screen_sources()
        for i, step in enumerate(path):
            if step.state_check is not None and step.state_check not in known:
                raise ValueError(
                    f"step '{step.name}' (#{i}) names an unknown state check "
                    f"{step.state_check!r}; known: {sorted(known)}")
            if step.state_check is not None and step.expect is not None:
                raise ValueError(
                    f"step '{step.name}' (#{i}) has both a state_check and an "
                    "expect: navigate() runs the state check as a precondition "
                    "only and never takes the step's frame, so the expectation "
                    "would be skipped without a word. Split it into two steps.")
            if step.source not in sources:
                raise ValueError(
                    f"step '{step.name}' (#{i}) names an unknown screen source "
                    f"{step.source!r}; known: {sorted(sources)}")
            exp = step.expect
            if exp is not None and "template" in exp.hints:
                ref = exp.hints["template"]
                try:
                    picture = load_reference_template(ref)
                except Exception as exc:
                    raise ValueError(
                        f"step '{step.name}' (#{i}) names a template picture that "
                        f"cannot be loaded ({ref!r}): {exc}") from exc
                if exp.region is not None and picture.size != (exp.region[2], exp.region[3]):
                    raise ValueError(
                        f"step '{step.name}' (#{i}): template {ref!r} is "
                        f"{picture.size[0]}x{picture.size[1]} but its region is "
                        f"{exp.region[2]}x{exp.region[3]}")

    def navigate(self, path: Sequence[NavStep], *,
                 verifier: Optional[ScreenVerifier] = None) -> StageResult:
        """Drive a data-driven navigation path, verifying a frame at each step.

        Aborts at the first checkpoint whose verifier rejects the frame, reporting
        the failed step name + index so a wrong path is diagnosable without a
        human watching the screen. Each step's checkpoint frame comes from the
        eye it names in ``NavStep.source`` (default ``"ntr"``); a source error --
        e.g. a step that opts into the Rosalina screenshot eye without declaring
        the menu-open leak safe -- fails that checkpoint rather than crashing.

        A step with ``repeat_until_max > 0`` is CLOSED-LOOP (see
        :class:`NavStep`): it verifies first and repeats its taps until its
        expectation holds, at most that many times. Its predicate is always
        evaluated through a :class:`RegionMeanVerifier` -- the loop needs the
        mean_rgb hint, not whatever verifier the caller passed -- and its
        checkpoint records how many repeats were pressed (``repeats``; 0 for the
        open-loop steps). Every checkpoint carries that key. A frame that never
        arrives (the eye returns None) is an eye error in a closed-loop step: it
        fails the checkpoint and sends no press.

        A step with a ``state_check`` asks the session instead of the eye (see
        :class:`NavStep`); the check runs before the step's taps.
        """
        self._preflight_path(path)
        verifier = verifier or self._verifier
        checkpoints: list[dict] = []
        for i, step in enumerate(path):
            if step.repeat_until_max > 0:
                failure = self._navigate_closed_loop(step, i, checkpoints)
                if failure is not None:
                    return failure
                continue
            if step.state_check is not None:
                # A precondition: asked BEFORE the step's taps, so a refused
                # step presses nothing. A passing one then runs its taps (and
                # settle), and the step ends -- it has no frame to verify.
                ok, note = self._run_state_check(step.state_check)
                checkpoints.append({"step": step.name, "index": i, "ok": ok,
                                    "note": note, "repeats": 0})
                if not ok:
                    return StageResult(
                        "navigate", False,
                        f"checkpoint '{step.name}' (#{i}) failed: {note}",
                        {"checkpoints": checkpoints, "failed_step": step.name,
                         "failed_index": i},
                    )
                self._run_taps(step.taps)
                if step.settle_ms > 0:
                    time.sleep(step.settle_ms / 1000.0)
                continue
            self._run_taps(step.taps)
            if step.settle_ms > 0:
                time.sleep(step.settle_ms / 1000.0)
            screen = step.expect.screen if step.expect else "top"
            try:
                frame = self.screen_source(step.source).grab(step, screen)
            except Exception as exc:
                note = f"screen source {step.source!r} error: {exc}"
                checkpoints.append({"step": step.name, "index": i, "ok": False,
                                    "note": note, "repeats": 0})
                return StageResult(
                    "navigate", False,
                    f"checkpoint '{step.name}' (#{i}) failed: {note}",
                    {"checkpoints": checkpoints, "failed_step": step.name, "failed_index": i},
                )
            ok, note = verifier.verify(step, frame)
            checkpoints.append({"step": step.name, "index": i, "ok": ok,
                                "note": note, "repeats": 0})
            if not ok:
                return StageResult(
                    "navigate", False,
                    f"checkpoint '{step.name}' (#{i}) failed: {note}",
                    {"checkpoints": checkpoints, "failed_step": step.name, "failed_index": i},
                )
        return StageResult("navigate", True,
                           f"reached target through {len(path)} checkpoints",
                           {"checkpoints": checkpoints})

    def _navigate_closed_loop(self, step: NavStep, i: int,
                              checkpoints: list[dict]) -> Optional[StageResult]:
        """Run one closed-loop step: verify FIRST, then repeat the taps until
        the expectation holds, at most ``repeat_until_max`` times.

        The verify-first pre-check is what prevents the one-press-too-many
        failure (e.g. an A past the last plaza card opens the player's own Mii
        menu). The predicate always runs through a :class:`RegionMeanVerifier`
        -- a closed-loop step was required to carry a ``mean_rgb`` hint, and the
        loop must see the region truth even when the caller passed a looser
        verifier. Appends the checkpoint (with the pressed-repeat count) and
        returns a failure StageResult once the bound is exhausted or the eye
        errors; None on success.
        """
        predicate = RegionMeanVerifier()
        screen = step.expect.screen if step.expect else "top"
        repeats = 0
        while True:
            source_error = False
            try:
                frame = self.screen_source(step.source).grab(step, screen)
            except Exception as exc:
                source_error = True
                ok, note = False, f"screen source {step.source!r} error: {exc}"
            else:
                if frame is None:
                    # No frame at all (the eye timed out) is no evidence that
                    # the screen still needs a press: it is the eye failing.
                    source_error = True
                    ok, note = False, (f"no frame from screen source "
                                       f"{step.source!r} at '{step.name}'")
                else:
                    ok, note = predicate.verify(step, frame)
            # A failed eye must not be answered with more presses.
            if ok or source_error or repeats >= step.repeat_until_max:
                break
            self._run_taps(step.taps)
            repeats += 1
            if step.settle_ms > 0:
                time.sleep(step.settle_ms / 1000.0)
        checkpoints.append({"step": step.name, "index": i, "ok": ok,
                            "note": note, "repeats": repeats})
        if not ok:
            return StageResult(
                "navigate", False,
                f"checkpoint '{step.name}' (#{i}) failed after {repeats} "
                f"repeat(s): {note}",
                {"checkpoints": checkpoints, "failed_step": step.name, "failed_index": i},
            )
        return None

    def stop_playback(self, *, profile: Optional[SoundTestProfile] = None) -> None:
        """Send the profile's stop-playback tap after a recording.

        For the plaza profile this is A ("A plays, A stops" -- a plaza law, not
        a universal one). A profile whose ``stop_playback_tap`` is None has no
        single-tap stop, and this is a no-op.
        """
        profile = profile or self.cfg.profile
        if profile.stop_playback_tap is not None:
            self._run_taps((profile.stop_playback_tap,))

    # -- stage 4: record ---------------------------------------------------- #
    def record(self, out_name: str, *, passes: int = 2,
               seconds_per_pass: Optional[float] = None,
               assert_levels: bool = True) -> StageResult:
        """Record ``passes`` worth of seconds to ``captures_dir/out_name`` and run
        the level/noise assertion on the result."""
        spp = self.cfg.seconds_per_pass if seconds_per_pass is None else seconds_per_pass
        seconds = record_seconds(passes, spp, self.cfg.lead_in_s)
        self.cfg.captures_dir.mkdir(parents=True, exist_ok=True)
        out_path = self.cfg.captures_dir / out_name
        # Mark the record window so the Rosalina screenshot eye (which opens the
        # app-freezing menu) refuses to fire while a take is running.
        self._recording = True
        try:
            self._recorder.record(self.cfg, seconds, out_path)
        except Exception as exc:
            return StageResult("record", False, f"recording failed: {exc}",
                               {"seconds": seconds, "passes": passes, "out": str(out_path)})
        finally:
            self._recording = False
        if not out_path.is_file():
            return StageResult("record", False, "recorder produced no file",
                               {"seconds": seconds, "out": str(out_path)})

        base = {"seconds": seconds, "passes": passes, "out": str(out_path)}
        if not assert_levels:
            return StageResult("record", True, f"recorded {seconds:.1f}s -> {out_path.name}", base)
        try:
            report = analyze_levels(out_path)
        except Exception as exc:
            return StageResult("record", False, f"level analysis failed: {exc}", base)
        verdict = assert_capture_levels(report, self.cfg)
        base.update(verdict.data)
        return StageResult("record", verdict.ok,
                           f"recorded {seconds:.1f}s -> {out_path.name}; {verdict.message}", base)

    # -- stage 5: verdict --------------------------------------------------- #
    def verdict(self, capture_wav: str | Path, render_wav: str | Path) -> StageResult:
        """Hand the capture + a caesar-play render to console-tolerance and map
        its exit code (0 PASS, 1 out-of-tolerance, 2 harness error)."""
        tol = self.cfg.console_tolerance_py
        if not Path(tol).is_file():
            return StageResult("verdict", False, f"console_tolerance.py not found: {tol}", {})
        argv = [self.cfg.python_exe, str(tol), str(capture_wav), str(render_wav)]
        try:
            code, out, err = self._verdict_runner(argv)
        except Exception as exc:
            return StageResult("verdict", False, f"could not run console-tolerance: {exc}", {})
        data = {"exit": code, "stdout_tail": out[-2000:], "stderr_tail": err[-1000:]}
        if code == 0:
            return StageResult("verdict", True, "PASS: within tolerance (reverb tail excepted)", data)
        if code == 1:
            return StageResult("verdict", False, "FAIL: out of tolerance", data)
        return StageResult("verdict", False,
                           f"HARNESS ERROR from console-tolerance (exit {code}) -- NOT a pass", data)

    # -- stage 6: perturbation A/B ----------------------------------------- #
    def perturbation_ab(self, *, passes: int = 1,
                        seconds_per_pass: Optional[float] = None,
                        on_name: str = "ntr_on.wav",
                        off_name: str = "ntr_off.wav",
                        restart_ntr: bool = True) -> StageResult:
        """Record the same pass twice -- NTR streaming ON then OFF -- and report
        whether the audio moved beyond noise. A DAC-perturbation check: if the two
        recordings' per-channel peak/RMS agree within ``ab_level_tol_db``, the NTR
        stream does not disturb the analog output.

        NOTE: this is a level-domain proxy. A finer spectral A/B is the
        console-tolerance-grade follow-up; this cheap check is the go/no-go gate.
        """
        # Pass 1: NTR streaming ON (ensure it is up).
        self.ntr_client()
        on = self.record(on_name, passes=passes, seconds_per_pass=seconds_per_pass)
        if not on.ok:
            return StageResult("perturb_ab", False, f"NTR-ON record failed: {on.message}", {"on": on.data})

        # Stop the NTR stream, then Pass 2 with streaming OFF.
        if self._ntr is not None and self._ntr_started:
            self._ntr.stop()
            self._ntr_started = False
        off = self.record(off_name, passes=passes, seconds_per_pass=seconds_per_pass)

        if restart_ntr:
            try:
                self.ntr_client()  # re-arm for any following stages
            except Exception:
                pass
        if not off.ok:
            return StageResult("perturb_ab", False, f"NTR-OFF record failed: {off.message}",
                               {"on": on.data, "off": off.data})

        # Compare per-channel peak + RMS.
        r_on = analyze_levels(on.data["out"])
        r_off = analyze_levels(off.data["out"])
        nch = min(r_on.channels, r_off.channels)
        deltas = []
        worst = 0.0
        for ci in range(nch):
            dpk = abs(r_on.peak_dbfs[ci] - r_off.peak_dbfs[ci])
            drms = abs(r_on.rms_dbfs[ci] - r_off.rms_dbfs[ci])
            deltas.append({"channel": ci, "d_peak_db": dpk, "d_rms_db": drms})
            worst = max(worst, dpk, drms)
        data = {"deltas": deltas, "worst_db": worst, "tol_db": self.cfg.ab_level_tol_db,
                "on": on.data["out"], "off": off.data["out"]}
        if worst > self.cfg.ab_level_tol_db:
            return StageResult("perturb_ab", False,
                               f"NTR streaming PERTURBS the audio (worst {worst:.2f} dB > "
                               f"{self.cfg.ab_level_tol_db} dB tolerance)", data)
        return StageResult("perturb_ab", True,
                           f"NTR streaming does not perturb the audio (worst {worst:.2f} dB <= "
                           f"{self.cfg.ab_level_tol_db} dB)", data)


# =========================================================================== #
# CLI (thin; the importable API above is the real deliverable)
# =========================================================================== #

def _build_cli():
    import argparse

    ap = argparse.ArgumentParser(
        prog="console-capture",
        description="Hands-free New-3DS audio capture pipeline (reuses n3ds-mcp).",
    )
    ap.add_argument("--ip", help="Console IP (overrides N3DS_IP).")
    ap.add_argument("--captures-dir", help="Host directory for captured WAVs.")
    ap.add_argument("--profile", default=PLAZA_PROFILE.name, choices=sorted(PROFILES),
                    help="Sound-test profile (the title's navigation contract).")
    ap.add_argument("--eye-dir", metavar="DIR",
                    help="Take navigation checkpoint frames from PNGs that land "
                         "in DIR (see DirectoryScreenSource) instead of the NTR "
                         "stream -- for a run alongside an n3ds MCP session, "
                         "which owns the video port.")
    ap.add_argument("--eye-pattern", default="*.png", metavar="GLOB",
                    help="Which files in --eye-dir are frames (default *.png).")
    ap.add_argument("--eye-timeout", type=float, default=120.0, metavar="S",
                    help="Seconds a checkpoint waits for the next frame.")
    ap.add_argument("-v", "--verbose", action="store_true",
                    help="Print every navigation checkpoint, not just the summary.")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("preflight", help="File-service + NTR health and volume re-apply.")

    d = sub.add_parser("deploy", help="Push a cartridge .bcsar and hash-verify it.")
    d.add_argument("bcsar")

    n = sub.add_parser("navigate", help="Navigate to a sound-test track (frame-liveness-verified; screen identity checked where a step carries a predicate).")
    # The track names belong to the chosen --profile, so main() validates them.
    n.add_argument("--track", default="Main Theme 1",
                   help="Track name in the profile's list, e.g. "
                        + ", ".join(repr(t) for t in sorted(PLAZA_PROFILE.tracks)) + ".")
    n.add_argument("--no-home-check", action="store_true",
                   help="Skip the start-state look (Rosalina's process list: is "
                        "software suspended under the HOME menu?). On by default; "
                        "without it the path's first HOME press resumes any "
                        "suspended title, so you own that precondition.")

    r = sub.add_parser("record", help="Record N passes and level-check.")
    r.add_argument("out")
    r.add_argument("--passes", type=int, default=2)
    r.add_argument("--seconds-per-pass", type=float, default=None)
    r.add_argument("--battery", default=None,
                   help="Battery-v2 track letter (A or B for the plaza); sets the "
                        "pass length from the profile's seconds_per_pass unless "
                        "--seconds-per-pass is given.")

    v = sub.add_parser("verdict", help="console-tolerance verdict of a capture vs a render.")
    v.add_argument("capture")
    v.add_argument("render")

    ab = sub.add_parser("ab", help="NTR streaming on/off perturbation A/B.")
    ab.add_argument("--passes", type=int, default=1)
    return ap


def main(argv: Optional[list[str]] = None) -> int:
    ap = _build_cli()
    args = ap.parse_args(argv)

    cfg = CaptureConfig()
    cfg.profile = PROFILES[args.profile]
    if args.cmd == "navigate" and args.no_home_check:
        cfg.profile = replace(cfg.profile, home_check=False)
    if args.ip:
        cfg.n3ds.ip = args.ip
    if args.captures_dir:
        cfg.captures_dir = Path(args.captures_dir)
    if args.cmd == "navigate" and args.track not in cfg.profile.tracks:
        ap.error(f"unknown track {args.track!r} for profile {cfg.profile.name!r}; "
                 f"known: {sorted(cfg.profile.tracks)}")
    if args.cmd == "record" and args.battery is not None \
            and args.battery not in cfg.profile.seconds_per_pass:
        ap.error(f"unknown battery {args.battery!r} for profile {cfg.profile.name!r}; "
                 f"known: {sorted(cfg.profile.seconds_per_pass)}")

    sources = None
    if args.eye_dir:
        sources = {"ntr": DirectoryScreenSource(
            args.eye_dir, pattern=args.eye_pattern, timeout_s=args.eye_timeout)}

    with ConsoleCaptureSession(cfg, screen_sources=sources) as sess:
        if args.cmd == "preflight":
            res = sess.preflight()
        elif args.cmd == "deploy":
            res = sess.deploy(args.bcsar)
        elif args.cmd == "navigate":
            res = sess.navigate(cfg.profile.path_for_track(args.track))
            if args.verbose:
                for c in res.data.get("checkpoints", []):
                    print(f"  #{c['index']} {c['step']}: {'ok' if c['ok'] else 'FAIL'}"
                          f" (repeats {c['repeats']}) {c['note']}")
        elif args.cmd == "record":
            spp = args.seconds_per_pass
            if spp is None and args.battery:
                spp = cfg.profile.seconds_per_pass[args.battery]
            res = sess.record(args.out, passes=args.passes, seconds_per_pass=spp)
        elif args.cmd == "verdict":
            res = sess.verdict(args.capture, args.render)
        elif args.cmd == "ab":
            res = sess.perturbation_ab(passes=args.passes)
        else:  # pragma: no cover - argparse enforces choices
            ap.error(f"unknown command {args.cmd}")
            return 2
        print(res.summary())
        return 0 if res.ok else 1


if __name__ == "__main__":
    sys.exit(main())
