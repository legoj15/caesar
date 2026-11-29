"""Offline unit tests for the console-capture harness.

Everything runs against the n3ds-mcp simulators (SimInputSink / SimNTR), fake ftp
+ fake ffmpeg, and canned verdict runners -- NO live console, NO real ffmpeg.
Run with the n3ds-mcp venv Python (see conftest.py):

    E:\\GitHub\\3ds-mcp\\.venv\\Scripts\\python.exe -m pytest tools/console-capture/tests -q

Coverage mirrors the task's required cases: deploy hash-mismatch detection,
navigation checkpoint failure aborts, record level-assertion catches silence +
clipping (+ dead channel, hot, noisy floor), the pass-count -> seconds math, the
verdict exit-code mapping, and the NTR-on/off perturbation A/B.
"""

from __future__ import annotations

import math
import socket
import struct
import wave
from array import array
from pathlib import Path

import pytest

import console_capture as cc
from console_capture import (
    CaptureConfig,
    ConsoleCaptureSession,
    ExpectScreen,
    NavStep,
    RosalinaMenuDriver,
    Tap,
    analyze_levels,
    assert_capture_levels,
    build_ffmpeg_cmd,
    plaza_path_for_track,
    record_seconds,
)

from n3ds_mcp.input_redirect import InputClient
from n3ds_mcp.ntr import NTRClient
from n3ds_mcp.rosalina_read import RosalinaRow, RosalinaScreen
from sim_input import SimInputSink
from sim_ntr import SimNTR


# --------------------------------------------------------------------------- #
# Synthetic WAV fixtures (model the real capture chain: quiet lead-in + body)
# --------------------------------------------------------------------------- #
def _clip16(x: float) -> int:
    return max(-32768, min(32767, int(round(x))))


def write_synth_wav(path: Path, kind: str = "good", rate: int = 48000) -> Path:
    """Deterministic stereo 16-bit fixture. A ~0.3 s quiet lead-in (the analog
    noise floor) + a ~0.5 s body, so the minimum-window noise-floor metric reads
    the lead-in and the peak/RMS read the body -- exactly like a battery capture.
    """
    import random

    rng = random.Random(1234)
    lead, body = int(0.3 * rate), int(0.5 * rate)
    floor_dbfs = -48.0 if kind == "noisy" else -70.0

    def noise(nsamp: int, dbfs: float) -> list[float]:
        amp = (10.0 ** (dbfs / 20.0)) * math.sqrt(3.0) * 32768.0  # uniform -> rms
        return [rng.uniform(-amp, amp) for _ in range(nsamp)]

    def sine(nsamp: int, amp: float, freq: float = 440.0) -> list[float]:
        return [amp * 32768.0 * math.sin(2.0 * math.pi * freq * i / rate) for i in range(nsamp)]

    left = noise(lead, floor_dbfs)
    right = noise(lead, floor_dbfs)
    if kind == "good":
        left += sine(body, 0.5); right += sine(body, 0.5)
    elif kind == "good_lo":                       # a hair quieter, still in-window
        left += sine(body, 0.4); right += sine(body, 0.4)
    elif kind == "hot":                           # too hot: outside window, not clipping
        left += sine(body, 0.9); right += sine(body, 0.9)
    elif kind == "clipping":                      # over the rail
        left += sine(body, 1.5); right += sine(body, 1.5)
    elif kind == "dead_right":                    # right channel absent
        left += sine(body, 0.5); right += noise(body, floor_dbfs)
    elif kind == "noisy":                         # good body but a lifted floor
        left += sine(body, 0.5); right += sine(body, 0.5)
    elif kind == "silence":                       # nothing but floor everywhere
        left += noise(body, floor_dbfs); right += noise(body, floor_dbfs)
    else:
        raise ValueError(f"unknown fixture kind {kind!r}")

    buf = array("h")
    for l, r in zip(left, right):
        buf.append(_clip16(l)); buf.append(_clip16(r))
    with wave.open(str(path), "wb") as w:
        w.setnchannels(2); w.setsampwidth(2); w.setframerate(rate)
        w.writeframes(buf.tobytes())
    return path


# --------------------------------------------------------------------------- #
# Fakes
# --------------------------------------------------------------------------- #
class FakeFtp:
    """In-memory ftp store with n3ds devtools signatures. ``corrupt`` mutates on
    STOR so the readback hash won't match (a bad push)."""

    def __init__(self, corrupt: bool = False, unreachable: bool = False) -> None:
        self.store: dict[str, bytes] = {}
        self.corrupt = corrupt
        self.unreachable = unreachable
        self.puts = 0

    def put(self, ip, local, remote, port=5000):
        if self.unreachable:
            raise RuntimeError("Could not reach ftpd")
        self.puts += 1
        data = Path(local).read_bytes()
        self.store[remote] = data + (b"\x00" if self.corrupt else b"")
        return remote

    def get(self, ip, remote, local, port=5000):
        if remote not in self.store:
            raise RuntimeError(f"no such remote {remote}")
        Path(local).parent.mkdir(parents=True, exist_ok=True)
        Path(local).write_bytes(self.store[remote])
        return str(Path(local).resolve())

    def list(self, ip, path="/", port=5000):
        if self.unreachable:
            raise RuntimeError("Could not reach ftpd")
        return ["luma/", "3ds/"]


class FakeRecorder:
    """Writes a synthetic WAV instead of running ffmpeg. ``kinds`` may be a single
    kind or a per-call list; records the seconds/out of every call."""

    def __init__(self, kinds="good") -> None:
        self.kinds = [kinds] if isinstance(kinds, str) else list(kinds)
        self.calls: list[tuple[float, str]] = []

    def record(self, cfg, seconds, out_path):
        kind = self.kinds[min(len(self.calls), len(self.kinds) - 1)]
        self.calls.append((seconds, str(out_path)))
        write_synth_wav(Path(out_path), kind, cfg.sample_rate)


class FakeFrame:
    """Minimal stand-in for a PIL frame (AcceptingVerifier only checks non-None)."""


class FakeNTR:
    def __init__(self) -> None:
        self.starts = 0
        self.stops = 0
        self._connected = True

    def start(self):
        self.starts += 1
        self._connected = True

    def stop(self):
        self.stops += 1
        self._connected = False

    def get_frame(self, screen="top"):
        return (FakeFrame(), 0.01)

    def status(self):
        return {"connected": self._connected, "fps": 30.0, "top_age_s": 0.01, "bottom_age_s": 0.01}


class FailAtVerifier:
    """Rejects the frame at a given (0-based) checkpoint index."""

    def __init__(self, fail_index: int) -> None:
        self.fail_index = fail_index
        self._i = -1

    def verify(self, step, frame):
        self._i += 1
        if self._i == self.fail_index:
            return False, f"forced failure at step '{step.name}'"
        return True, "ok"


class FakeRosalinaMenu:
    """Offline state machine of the Rosalina overlay's volume walk.

    Implements BOTH collaborator surfaces of :class:`RosalinaMenuDriver` -- the
    reader (``read_once``; the driver polls it directly and never calls the
    library's ``wait_for_change``) and the input client (``press`` /
    ``set_state`` / ``neutral``) -- so the REAL driver code runs end-to-end
    against it. Mirrors the live-observed layout (2026-07-18): the
    root cursor resets to the top entry on open, "System configuration..." leads
    to a submenu whose first entry is "Control volume", Y toggles ENABLED (the
    Value row only exists while enabled), DLEFT/DRIGHT step +/-10 and DUP/DDOWN
    +/-1 (clamped 0..100), A applies and shows "Success!", and the MENU_CLOSE
    interface bit closes from any depth.
    """

    ROOT = ["Take screenshot", "Screen filters...", "Cheats...",
            "Plugin Loader: [Disabled]", "New 3DS menu...", "Process list",
            "Debugger options...", "System configuration...",
            "Miscellaneous options...", "n3ds-mcp development mode",
            "Save settings", "Return To HOME Menu", "Power off / reboot",
            "System info", "Credits", "Debug info"]
    SYSCONFIG = ["Control volume", "Control Wireless connection", "Toggle LEDs",
                 "Toggle Wireless", "Toggle Power Button",
                 "Toggle power to card slot", "Change screen brightness"]

    PAGE = 18   # process-list rows per page (live-read 2026-11-28)

    def __init__(self, enabled: bool = False, value: int = 85,
                 on_screenshot=None, processes=None) -> None:
        self.state = "closed"   # closed | root | sysconfig | volume | process-list
        self.cursor = 0
        self.enabled = enabled
        self.value = value
        self.success = False
        self.epoch = 100
        self.press_log: list[frozenset] = []
        # Fired when A activates "Take screenshot" -- models the SD write of the
        # framebuffer BMPs (the real menu writes them to /luma/screenshots/).
        self._on_screenshot = on_screenshot
        self.screenshots_taken = 0
        # (pid, name, started_ms) rows behind "Process list" (started_ms None =
        # a zombie row); the screen lists PAGE of them, DRIGHT/DLEFT page and
        # wrap, as the real one does.
        self.processes = list(processes) if processes is not None else []

    # -- input-client surface ----------------------------------------------- #
    def press(self, buttons, hold_ms: int = 120) -> None:
        keys = {str(b).upper() for b in buttons}
        self.press_log.append(frozenset(keys))
        self._apply(keys)

    def set_state(self, pressed=frozenset(), touch=None, circle=(0.0, 0.0),
                  cstick=(0.0, 0.0), interface=frozenset()) -> None:
        if "MENU_CLOSE" in interface and self.state != "closed":
            self.state = "closed"
            self.epoch += 1

    def neutral(self) -> None:
        pass

    def _apply(self, keys: set) -> None:
        if self.state == "closed":
            if {"L", "DDOWN", "SELECT"} <= keys:
                self.state = "root"
                self.cursor = 0
                self.epoch += 1
            return
        self.epoch += 1
        if self.state == "root":
            if "DDOWN" in keys:
                self.cursor = min(self.cursor + 1, len(self.ROOT) - 1)
            elif "DUP" in keys:
                self.cursor = max(self.cursor - 1, 0)
            elif "A" in keys and self.ROOT[self.cursor] == "System configuration...":
                self.state = "sysconfig"
                self.cursor = 0
            elif "A" in keys and self.ROOT[self.cursor] == "Process list":
                self.state = "process-list"
                self.cursor = 0
            elif "A" in keys and self.ROOT[self.cursor] == "Take screenshot":
                self.screenshots_taken += 1
                if self._on_screenshot is not None:
                    self._on_screenshot()
        elif self.state == "process-list":
            n = len(self.processes)
            if "DDOWN" in keys:
                self.cursor += 1
            elif "DUP" in keys:
                self.cursor -= 1
            elif "DRIGHT" in keys:
                self.cursor += self.PAGE
            elif "DLEFT" in keys:
                self.cursor -= self.PAGE
            elif "B" in keys:
                self.state = "root"
                self.cursor = 5
            if n:
                self.cursor = (n - 1 if self.cursor < 0
                               else 0 if self.cursor >= n else self.cursor)
        elif self.state == "sysconfig":
            if "DDOWN" in keys:
                self.cursor = min(self.cursor + 1, len(self.SYSCONFIG) - 1)
            elif "DUP" in keys:
                self.cursor = max(self.cursor - 1, 0)
            elif "A" in keys and self.SYSCONFIG[self.cursor] == "Control volume":
                self.state = "volume"
                self.success = False
        elif self.state == "volume":
            if "Y" in keys:
                self.enabled = not self.enabled
                self.success = False
            elif self.enabled and keys & {"DLEFT", "DRIGHT", "DUP", "DDOWN"}:
                step = (10 if "DRIGHT" in keys else -10 if "DLEFT" in keys
                        else 1 if "DUP" in keys else -1)
                self.value = max(0, min(100, self.value + step))
                self.success = False
            elif "A" in keys:
                self.success = True

    # -- reader surface ------------------------------------------------------ #
    def read_once(self, planes: int = 0, **kw) -> RosalinaScreen:
        rows: list[RosalinaRow] = []
        if self.state == "root":
            rows.append(RosalinaRow(10, "   Rosalina menu"))
            for i, e in enumerate(self.ROOT):
                rows.append(RosalinaRow(30 + 11 * i,
                                        ("  >  " if i == self.cursor else "     ") + e))
        elif self.state == "process-list":
            rows.append(RosalinaRow(10, "   Process list"))
            first = (self.cursor // self.PAGE) * self.PAGE
            for k, (pid, name, started) in enumerate(
                    self.processes[first:first + self.PAGE]):
                mark = "  >  " if first + k == self.cursor else "     "
                # Luma prints "Zombie" in place of the start time for a process
                # that has exited (process_list.c, ProcessListMenu_FormatInfoLine)
                when = "Zombie" if started is None else f"{started}ms"
                rows.append(RosalinaRow(
                    30 + 11 * k, f"{mark}{pid:<7d} {name:<11s} {when}"))
        elif self.state == "sysconfig":
            rows.append(RosalinaRow(10, "   System configuration menu"))
            for i, e in enumerate(self.SYSCONFIG):
                rows.append(RosalinaRow(30 + 11 * i,
                                        ("  >  " if i == self.cursor else "     ") + e))
        elif self.state == "volume":
            rows.append(RosalinaRow(10, "   System configuration menu"))
            rows.append(RosalinaRow(30, "  Y: Toggle volume slider override."))
            rows.append(RosalinaRow(41, "  DPAD/CPAD: Adjust the volume level."))
            rows.append(RosalinaRow(52, "  A: Apply"))
            rows.append(RosalinaRow(63, "  B: Go back"))
            rows.append(RosalinaRow(85, "  Current status: "
                                    + ("ENABLED" if self.enabled else "DISABLED")))
            if self.enabled:
                rows.append(RosalinaRow(96, f"     Value: [{self.value}%]"))
            if self.success:
                rows.append(RosalinaRow(107, "  Success!"))
        return RosalinaScreen(overlay_active=self.state != "closed",
                              epoch=self.epoch, torn=False,
                              rows_overflowed=False, truncated=False, rows=rows)


def _make_bmp_bytes(size=(4, 4), color=(20, 40, 60)) -> bytes:
    """A real, PIL-decodable uncompressed BMP -- stands in for what Rosalina's
    'Take screenshot' writes to /luma/screenshots/."""
    import io

    from PIL import Image

    buf = io.BytesIO()
    Image.new("RGB", size, color).save(buf, format="BMP")
    return buf.getvalue()


class FakeScreenshotFtp:
    """Path-aware fake for the Rosalina screenshot fetch: lists BMP basenames
    under /luma/screenshots and serves their bytes on RETR. Records every get."""

    DIR = "/luma/screenshots"

    def __init__(self, bmps: dict) -> None:
        self.bmps = dict(bmps)          # {basename: bytes}
        self.gets: list[str] = []

    def add(self, name: str, data: bytes) -> None:
        """Materialise a screenshot BMP (what the menu's 'Take screenshot' does)."""
        self.bmps[name] = data

    def list(self, ip, path="/", port=4952):
        if path.rstrip("/") == self.DIR:
            return sorted(self.bmps)
        raise RuntimeError(f"no such dir {path}")

    def get(self, ip, remote, local, port=4952):
        name = remote.rsplit("/", 1)[-1]
        if name not in self.bmps:
            raise RuntimeError(f"no such remote {remote}")
        Path(local).parent.mkdir(parents=True, exist_ok=True)
        Path(local).write_bytes(self.bmps[name])
        self.gets.append(remote)
        return str(Path(local).resolve())


def _rosa_source(tmp_path, menu, ftp, *, is_recording=lambda: False):
    """A RosalinaScreenshotSource driving the fake menu + fake screenshot ftp,
    with the SD-write settle zeroed so tests don't sleep."""
    drv = RosalinaMenuDriver(menu, menu)
    return cc.RosalinaScreenshotSource(
        drv, ftp.get, ftp.list, "127.0.0.1", 4952,
        screenshots_dir=tmp_path / "shots",
        is_recording=is_recording, screenshot_settle_s=0.0)


def free_udp_port() -> int:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class SimRig:
    """Real InputClient + NTRClient wired to the n3ds-mcp simulators."""

    def __init__(self, ntr_program=None) -> None:
        self.sink = SimInputSink(port=0)
        self.video_port = free_udp_port()
        self.sim = SimNTR(tcp_port=0, target_udp_port=self.video_port)
        (ntr_program or (lambda s: s.default_program()))(self.sim)
        self.sim.start()
        self.input = InputClient("127.0.0.1", self.sink.port)
        self.ntr = NTRClient("127.0.0.1", control_port=self.sim.tcp_port,
                             video_port=self.video_port)
        self.ntr.start()

    def wait_first_frame(self, timeout=6.0) -> bool:
        import time
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.ntr.get_frame("top") is not None:
                return True
            time.sleep(0.02)
        return False

    def close(self):
        self.ntr.stop()
        self.input.close()
        self.sim.stop()
        self.sink.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


def _cfg(tmp_path, **kw) -> CaptureConfig:
    cfg = CaptureConfig(captures_dir=tmp_path)
    cfg.n3ds.ip = "127.0.0.1"
    for k, v in kw.items():
        setattr(cfg, k, v)
    return cfg


# =========================================================================== #
# Pure helpers
# =========================================================================== #
def test_record_seconds_math():
    assert record_seconds(2, 23.5) == pytest.approx(47.0)
    assert record_seconds(3, 23.5, lead_in_s=1.0) == pytest.approx(71.5)
    assert record_seconds(1, 10.0) == pytest.approx(10.0)
    with pytest.raises(ValueError):
        record_seconds(0, 23.5)


def test_ffmpeg_command_shape(tmp_path):
    cfg = _cfg(tmp_path)
    cmd = build_ffmpeg_cmd(cfg, 47.0, tmp_path / "out.wav")
    assert cmd[0] == "ffmpeg"
    # the dshow device is passed as a single `audio=<name>` argv token
    assert "-f" in cmd and cmd[cmd.index("-f") + 1] == "dshow"
    assert f"audio={cc.AUDIO_DEVICE}" in cmd
    assert cmd[cmd.index("-t") + 1] == "47.000"
    assert cmd[cmd.index("-ar") + 1] == "48000"
    assert cmd[cmd.index("-ac") + 1] == "2"
    assert cmd[cmd.index("-c:a") + 1] == "pcm_s16le"
    assert str(tmp_path / "out.wav") == cmd[-1]


# =========================================================================== #
# Level analysis / assertion
# =========================================================================== #
def test_levels_good_passes(tmp_path):
    w = write_synth_wav(tmp_path / "g.wav", "good")
    rep = analyze_levels(w)
    assert rep.channels == 2
    res = assert_capture_levels(rep, _cfg(tmp_path))
    assert res.ok, res.message
    # both channels around -6 dBFS, floor well below the threshold
    for p in rep.peak_dbfs:
        assert -9.0 <= p <= -3.0
    assert max(rep.noise_floor_dbfs) < -55.0


def test_levels_silence_fails(tmp_path):
    w = write_synth_wav(tmp_path / "s.wav", "silence")
    res = assert_capture_levels(analyze_levels(w), _cfg(tmp_path))
    assert not res.ok
    assert "silent" in res.message.lower()


def test_levels_clipping_fails(tmp_path):
    w = write_synth_wav(tmp_path / "c.wav", "clipping")
    res = assert_capture_levels(analyze_levels(w), _cfg(tmp_path))
    assert not res.ok
    assert "clip" in res.message.lower()


def test_levels_dead_channel_fails(tmp_path):
    w = write_synth_wav(tmp_path / "d.wav", "dead_right")
    rep = analyze_levels(w)
    res = assert_capture_levels(rep, _cfg(tmp_path))
    assert not res.ok
    assert "R silent" in res.message or "absent" in res.message
    assert rep.channel_present(0) and not rep.channel_present(1)


def test_levels_too_hot_fails_window(tmp_path):
    w = write_synth_wav(tmp_path / "h.wav", "hot")
    res = assert_capture_levels(analyze_levels(w), _cfg(tmp_path))
    assert not res.ok
    assert "outside window" in res.message


def test_levels_noisy_floor_fails(tmp_path):
    w = write_synth_wav(tmp_path / "n.wav", "noisy")
    rep = analyze_levels(w)
    res = assert_capture_levels(rep, _cfg(tmp_path))
    assert not res.ok
    assert "noise floor" in res.message
    # peaks are still fine -- only the floor is the problem
    for p in rep.peak_dbfs:
        assert -9.0 <= p <= -3.0


# =========================================================================== #
# Stage 2: deploy (hash verify)
# =========================================================================== #
def _write_bcsar(tmp_path, name="cart.bcsar", body=b"BCSAR\x00fake-cartridge-bytes") -> Path:
    p = tmp_path / name
    p.write_bytes(body)
    return p


def test_deploy_happy_path_hash_matches(tmp_path):
    ftp = FakeFtp()
    cfg = _cfg(tmp_path)
    sess = ConsoleCaptureSession(cfg, ftp_put=ftp.put, ftp_get=ftp.get, ftp_list=ftp.list)
    local = _write_bcsar(tmp_path)
    res = sess.deploy(local)
    assert res.ok, res.message
    assert res.data["local_sha256"] == res.data["remote_sha256"]
    assert cfg.luma_bcsar_path in ftp.store


def test_deploy_detects_hash_mismatch(tmp_path):
    ftp = FakeFtp(corrupt=True)
    sess = ConsoleCaptureSession(_cfg(tmp_path), ftp_put=ftp.put, ftp_get=ftp.get, ftp_list=ftp.list)
    res = sess.deploy(_write_bcsar(tmp_path))
    assert not res.ok
    assert "mismatch" in res.message.lower()
    assert res.data["local_sha256"] != res.data["remote_sha256"]


def test_deploy_missing_local_file_fails(tmp_path):
    sess = ConsoleCaptureSession(_cfg(tmp_path), ftp_put=FakeFtp().put, ftp_get=FakeFtp().get)
    res = sess.deploy(tmp_path / "does-not-exist.bcsar")
    assert not res.ok
    assert "not found" in res.message.lower()


def test_deploy_verify_first_skips_push_when_identical(tmp_path):
    # The boot-time file service is write-confined to /luma/staging/, so an
    # already-installed identical cartridge must verify WITHOUT a push.
    ftp = FakeFtp()
    cfg = _cfg(tmp_path)
    local = _write_bcsar(tmp_path)
    ftp.store[cfg.luma_bcsar_path] = local.read_bytes()  # pre-installed, identical
    sess = ConsoleCaptureSession(cfg, ftp_put=ftp.put, ftp_get=ftp.get, ftp_list=ftp.list)
    res = sess.deploy(local)
    assert res.ok, res.message
    assert res.data["pushed"] is False
    assert "no push needed" in res.message
    assert ftp.puts == 0


def test_deploy_targets_the_titles_lane_on_the_file_service_port(tmp_path):
    # deploy pushes over the file service (default port 4952) to a /luma/titles/
    # content-lane path -- no ftpd:5000 leg, no staging confinement.
    ftp = FakeFtp()
    cfg = _cfg(tmp_path)
    assert cfg.n3ds.ftp_port == 4952
    assert cfg.luma_bcsar_path.startswith("/luma/titles/")
    sess = ConsoleCaptureSession(cfg, ftp_put=ftp.put, ftp_get=ftp.get, ftp_list=ftp.list)
    res = sess.deploy(_write_bcsar(tmp_path))
    assert res.ok, res.message
    assert cfg.luma_bcsar_path in ftp.store


def test_deploy_missing_titles_dir_gets_actionable_hint(tmp_path):
    # The /luma/titles/ lane has no MKD: a STOR into a path whose parent dir was
    # never created fails, and listing that parent fails too. The hint must name
    # the missing directory and the no-MKD constraint (NOT the retired ftpd:5000).
    class NoDirFtp(FakeFtp):
        def put(self, ip, local, remote, port=4952):
            raise RuntimeError("552 Write failed")

        def list(self, ip, path="/", port=4952):
            raise RuntimeError("550 Not a directory")  # the parent dir is absent

    ftp = NoDirFtp()
    sess = ConsoleCaptureSession(_cfg(tmp_path), ftp_put=ftp.put, ftp_get=ftp.get,
                                 ftp_list=ftp.list)
    res = sess.deploy(_write_bcsar(tmp_path))
    assert not res.ok
    assert "does not exist" in res.message and "MKD" in res.message
    assert "N3DS_FTP_PORT=5000" not in res.message  # ftpd is retired for deploy


def test_deploy_stor_failure_with_existing_dir_gets_lane_hint(tmp_path):
    # STOR fails but the parent directory lists fine -> not a missing-dir case;
    # the generic content-lane hint is shown, with no misleading ftpd advice.
    class StorFailFtp(FakeFtp):
        def put(self, ip, local, remote, port=4952):
            raise RuntimeError("552 Write failed")

    ftp = StorFailFtp()  # .list returns a non-empty listing -> dir "exists"
    sess = ConsoleCaptureSession(_cfg(tmp_path), ftp_put=ftp.put, ftp_get=ftp.get,
                                 ftp_list=ftp.list)
    res = sess.deploy(_write_bcsar(tmp_path))
    assert not res.ok
    assert "/luma/titles/" in res.message
    assert "5000" not in res.message  # on the default port, no legacy-ftpd advice


def test_deploy_refuses_oversize_before_transfer(tmp_path):
    # The 16 MiB content-lane ceiling is enforced CLIENT-SIDE, before any bytes
    # move -- an oversize STOR would otherwise stream the whole file (~149 s for
    # 16 MiB) only to be refused. Nothing hits the wire here.
    ftp = FakeFtp()
    cfg = _cfg(tmp_path, max_content_bytes=16)       # tiny ceiling for the test
    local = _write_bcsar(tmp_path, body=b"X" * 64)   # 64 B > 16 B ceiling
    sess = ConsoleCaptureSession(cfg, ftp_put=ftp.put, ftp_get=ftp.get, ftp_list=ftp.list)
    res = sess.deploy(local)
    assert not res.ok
    assert "over the" in res.message and "ceiling" in res.message
    assert ftp.puts == 0                # never streamed
    assert res.data["size_bytes"] == 64


def test_deploy_allows_cartridge_exactly_at_ceiling(tmp_path):
    # The guard is strictly greater-than: a cartridge exactly at the ceiling
    # deploys normally.
    ftp = FakeFtp()
    cfg = _cfg(tmp_path, max_content_bytes=64)
    local = _write_bcsar(tmp_path, body=b"X" * 64)
    sess = ConsoleCaptureSession(cfg, ftp_put=ftp.put, ftp_get=ftp.get, ftp_list=ftp.list)
    res = sess.deploy(local)
    assert res.ok, res.message
    assert ftp.puts == 1


def test_deploy_refuses_write_while_ntr_streaming(tmp_path):
    # A sustained STOR dies within seconds under an active NTR stream; when a push
    # is actually needed and NTR is up, deploy refuses fast rather than streaming
    # a few KB and dying with a socket reset.
    ftp = FakeFtp()  # empty store -> RETR fails -> bytes "differ" -> write path
    sess = ConsoleCaptureSession(_cfg(tmp_path), ntr_client=FakeNTR(),
                                 ftp_put=ftp.put, ftp_get=ftp.get, ftp_list=ftp.list)
    res = sess.deploy(_write_bcsar(tmp_path))
    assert not res.ok
    assert "NTR" in res.message and "stream" in res.message.lower()
    assert res.data["ntr_streaming"] is True
    assert ftp.puts == 0  # never streamed a byte


def test_deploy_verify_only_succeeds_while_ntr_streaming(tmp_path):
    # RETR is unaffected by NTR, so an already-deployed cartridge still verifies
    # with the stream up -- the guard is only on the write path.
    ftp = FakeFtp()
    cfg = _cfg(tmp_path)
    local = _write_bcsar(tmp_path)
    ftp.store[cfg.luma_bcsar_path] = local.read_bytes()  # pre-installed, identical
    sess = ConsoleCaptureSession(cfg, ntr_client=FakeNTR(),
                                 ftp_put=ftp.put, ftp_get=ftp.get, ftp_list=ftp.list)
    res = sess.deploy(local)
    assert res.ok, res.message
    assert res.data["pushed"] is False
    assert ftp.puts == 0


# =========================================================================== #
# Stage 3: navigate (against the real sims)
# =========================================================================== #
def _short_path(n_steps=3, screen="top"):
    return [
        NavStep(f"step{i}", (Tap(("A",), hold_ms=5, wait_ms=3),),
                ExpectScreen(f"cp{i}", screen), settle_ms=3)
        for i in range(n_steps)
    ]


def test_navigate_composes_against_sims_and_reaches_all_checkpoints(tmp_path):
    with SimRig() as rig:
        assert rig.wait_first_frame(), "sim never streamed a frame"
        sess = ConsoleCaptureSession(_cfg(tmp_path), input_client=rig.input, ntr_client=rig.ntr)
        path = _short_path(3)
        res = sess.navigate(path)
        assert res.ok, res.message
        assert len(res.data["checkpoints"]) == 3
        assert all(c["ok"] for c in res.data["checkpoints"])
        # every tap reached the input sink: 3 steps x (press + release) = 6 packets
        assert rig.sink.wait_for(6, timeout=2.0), f"only {rig.sink.count()} packets"
        pressed = [p["pressed"] for p in rig.sink.packets if p["pressed"]]
        assert pressed == [{"A"}, {"A"}, {"A"}]


def test_navigate_checkpoint_failure_aborts(tmp_path):
    with SimRig() as rig:
        assert rig.wait_first_frame()
        sess = ConsoleCaptureSession(_cfg(tmp_path), input_client=rig.input, ntr_client=rig.ntr)
        path = _short_path(3)
        res = sess.navigate(path, verifier=FailAtVerifier(fail_index=1))
        assert not res.ok
        assert res.data["failed_index"] == 1
        assert res.data["failed_step"] == "step1"
        # steps 0 and 1 ran (2 taps -> 4 packets); step 2 never fired
        assert rig.sink.wait_for(4, timeout=2.0)
        import time
        time.sleep(0.15)  # give any stray packet time to (not) arrive
        assert rig.sink.count() == 4, "aborted nav must not run the step after the failure"


def test_plaza_path_structure_for_battery_a():
    # "Main Theme 1" is battery A -> one DDOWN into the track list.
    path = plaza_path_for_track("Main Theme 1")
    names = [s.name for s in path]
    assert names == ["home-ready", "select-plaza-tile", "launch-plaza",
                     "clear-modals", "enter-quick-plaza", "switch-icons",
                     "select-music-player", "open-music-player", "select-track",
                     "play"]
    all_taps = [tap for s in path for tap in s.taps]
    all_buttons = [tap.buttons for tap in all_taps]
    # HOME opens the menu; DLEFT saturates to the leftmost tile; 2x DRIGHT
    # lands on the plaza tile (3rd tile in the 2026-07-19 layout -- the HOME
    # layout is user-mutable, the banner checkpoint is the real guard)
    assert ("HOME",) in all_buttons
    assert sum(1 for b in all_buttons if b == ("DLEFT",)) == 12
    assert sum(1 for b in all_buttons if b == ("DRIGHT",)) == 2
    # Y switches the bottom grid to features; the Music Player is a touch tap
    assert sum(1 for b in all_buttons if b == ("Y",)) == 1
    # the view toggle (touched only if the plaza is in its walkable view), then
    # the Music Player tile
    touches = [tap.touch for tap in all_taps if tap.touch is not None]
    assert touches == [cc.PLAZA_VIEW_TOGGLE_TOUCH_XY, cc.MUSIC_PLAYER_TOUCH_XY]
    # the track is one DDOWN
    assert sum(1 for b in all_buttons if b == ("DDOWN",)) == 1

    # "Entrance" is the top of the list -> no select-track step (0 DDOWN)
    entrance = plaza_path_for_track("Entrance")
    assert "select-track" not in [s.name for s in entrance]

    with pytest.raises(KeyError):
        plaza_path_for_track("No Such Track")


# =========================================================================== #
# Closed-loop navigation (NavStep.repeat_until_max): the plaza card boundary
# =========================================================================== #
# The number of plaza announcement cards varies per launch, so the clear-modals
# step repeats its A until the walkable plaza is VERIFIED -- pressing one time
# too many opens the player's own Mii menu and the rest of the path walks into a
# different game. The frames here are built synthetically from the region-mean
# table next to PLAZA_NAME_LABEL_REGION (measured 2026-11-26), so the predicate
# is exercised without a console.
_PLAZA_STATE_MEANS = {
    # state: (name-label mean RGB, card-margin mean RGB) from the measured table
    "title-card": ((2, 46, 16), (19, 45, 22)),
    "card": ((38, 81, 53), (254, 254, 254)),
    "plaza": ((254, 255, 254), (89, 185, 102)),
}


def _plaza_frame(state: str):
    """A synthetic 400x240 top screen for one measured plaza state: a base
    colour with the two measured regions painted at their measured means."""
    from PIL import Image

    name_rgb, margin_rgb = _PLAZA_STATE_MEANS[state]
    img = Image.new("RGB", (400, 240), (12, 12, 12))
    for (x, y, w, h), rgb in (
        (cc.PLAZA_NAME_LABEL_REGION, name_rgb),
        (cc.PLAZA_CARD_MARGIN_REGION, margin_rgb),
    ):
        img.paste(rgb, (x, y, x + w, y + h))
    return img


class ScriptedEye:
    """A ScreenSource fake serving a scripted frame per grab, HOLDING the last
    one when the script runs out (a screen that stops changing)."""

    name = "scripted"

    def __init__(self, frames) -> None:
        self.frames = list(frames)
        self.grabs = 0

    def grab(self, step, screen="top"):
        self.grabs += 1
        return self.frames[min(self.grabs, len(self.frames)) - 1]


class CountingSink:
    """An InputClient fake that records button presses (the closed-loop tests
    need the press COUNT, not the packets the sims deliver)."""

    def __init__(self) -> None:
        self.press_log: list[tuple[str, ...]] = []
        self.touch_log: list[tuple[int, int]] = []

    def press(self, buttons, hold_ms=80) -> None:
        self.press_log.append(tuple(buttons))

    def touch(self, x, y, hold_ms=80) -> None:
        self.touch_log.append((x, y))

    def close(self) -> None:
        pass


def _no_settle(monkeypatch):
    """No-op every harness sleep: the closed-loop tests drive the REAL
    clear-modals step (2500 ms after each A + MODAL_CLEAR_SETTLE_MS per repeat),
    which must not cost real seconds offline."""
    monkeypatch.setattr(cc.time, "sleep", lambda _s: None)


def _eye_sess(tmp_path, frames):
    """A session with the scripted eye on the NTR slot and the counting sink on
    the input slot -- no sims, no console."""
    eye = ScriptedEye(frames)
    sink = CountingSink()
    sess = ConsoleCaptureSession(_cfg(tmp_path), input_client=sink,
                                 screen_sources={"ntr": eye})
    return sess, eye, sink


def _clear_modals_step():
    """The default (closed-loop) clear-modals step of the plaza path."""
    return next(s for s in plaza_path_for_track("Entrance")
                if s.name == "clear-modals")


def test_clear_modals_presses_a_once_per_overlay_then_stops(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    # title card -> one announcement card -> walkable plaza: exactly two A
    # presses (one per overlay) and then stop -- one press more opens the
    # player's own Mii menu.
    sess, eye, sink = _eye_sess(tmp_path, [_plaza_frame("title-card"),
                                           _plaza_frame("card"),
                                           _plaza_frame("plaza")])
    res = sess.navigate([_clear_modals_step()])
    assert res.ok, res.message
    assert sink.press_log == [("A",), ("A",)]
    assert res.data["checkpoints"][0]["repeats"] == 2


def test_clear_modals_presses_nothing_when_already_at_the_plaza(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    # The loop verifies FIRST: a plaza already reached presses nothing at all.
    sess, eye, sink = _eye_sess(tmp_path, [_plaza_frame("plaza")])
    res = sess.navigate([_clear_modals_step()])
    assert res.ok, res.message
    assert sink.press_log == []
    assert eye.grabs == 1
    assert res.data["checkpoints"][0]["repeats"] == 0


# =========================================================================== #
# HOME start state: the Rosalina process list (theme-independent)
# =========================================================================== #
# The process rows below are REAL: read off a New 3DS's Rosalina "Process list"
# on 2026-11-28 with the HOME menu showing nothing suspended (39 processes, three
# pages of 18) and again with the StreetPass Mii Plaza suspended (the plaza is
# "MEET", and an "nfc" helper starts with it; both were gone after the close).
# Nothing in them depends on the HOME theme, which is the point: the colour
# check they replace refused a clean console on the next theme.
REAL_HOME_PROCESSES = [
    (0, "fs", 329), (1, "loader", 330), (2, "pm", 331), (3, "sm", 331),
    (4, "pxi", 332), (5, "rosalina", 336), (6, "ns", 4681), (7, "ptm", 4750),
    (8, "cfg", 4875), (9, "gpio", 5064), (10, "i2c", 5135), (11, "mcu", 5205),
    (12, "pdn", 5282), (13, "spi", 5346), (14, "ps", 5420), (15, "menu", 6085),
    (16, "hid", 6265), (17, "codec", 6348), (18, "dsp", 6428), (19, "am", 6519),
    (20, "gsp", 6631), (21, "qtm", 6801), (22, "camera", 6880), (23, "csnd", 6963),
    (24, "mic", 9071), (25, "ir", 9206), (26, "nwm", 9398), (27, "socket", 9664),
    (28, "http", 9867), (29, "ssl", 10085), (30, "cecd", 10241),
    (31, "friends", 10451), (32, "ac", 10624), (33, "boss", 11320),
    (34, "act", 11594), (35, "news", 11804), (36, "ndm", 11917),
    (37, "nim", 12051), (38, "dlp", 12296),
]
REAL_PLAZA_SUSPENDED_PROCESSES = REAL_HOME_PROCESSES + [
    (43, "MEET", 88988871), (44, "nfc", 88988992),
]


def _home_check_step(path):
    """The step that carries the HOME start-state check, found by the check's
    identity rather than by what the step happens to be called."""
    return next(s for s in path if s.state_check == cc.HOME_CLEAR_CHECK)


def _home_sess(tmp_path, processes):
    """A session whose Rosalina driver reads a fake overlay with these processes,
    plus a counting sink for navigation input and an eye that counts grabs: the
    HOME check must use neither."""
    menu = FakeRosalinaMenu(processes=processes)
    eye = ScriptedEye([])
    sink = CountingSink()
    sess = ConsoleCaptureSession(_cfg(tmp_path), input_client=sink,
                                 rosalina_driver=RosalinaMenuDriver(menu, menu),
                                 screen_sources={"ntr": eye})
    return sess, menu, eye, sink


def test_parse_process_rows_takes_rows_and_skips_the_rest():
    rows = cc.parse_process_rows([
        "   Process list",
        "   >  0       fs          329ms",     # the cursor row keeps its marker
        "      15      menu        6085ms",
        "      43      MEET        88988871ms",
        "",
        "      not a process row",
    ])
    assert [(r.pid, r.name, r.started_ms) for r in rows] == [
        (0, "fs", 329), (15, "menu", 6085), (43, "MEET", 88988871)]


def test_known_system_modules_cover_a_real_clean_home_menu():
    rows = [cc.ProcessRow(*r) for r in REAL_HOME_PROCESSES]
    assert cc.unknown_processes(rows) == []
    # every module in the known set was actually seen on the console
    assert {r.name for r in rows} == set(cc.SYSTEM_PROCESS_NAMES)
    suspended = [cc.ProcessRow(*r) for r in REAL_PLAZA_SUSPENDED_PROCESSES]
    assert [p.name for p in cc.unknown_processes(suspended)] == ["MEET", "nfc"]


def test_list_processes_reads_every_page_then_closes_the_overlay(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    menu = FakeRosalinaMenu(processes=REAL_HOME_PROCESSES)
    rows = RosalinaMenuDriver(menu, menu).list_processes()
    assert [(r.pid, r.name, r.started_ms) for r in rows] == REAL_HOME_PROCESSES
    assert menu.state == "closed"


def test_list_processes_of_a_single_page_ends_at_the_wrap(monkeypatch):
    _no_deadzone(monkeypatch)
    few = REAL_HOME_PROCESSES[:7]
    menu = FakeRosalinaMenu(processes=few)
    rows = RosalinaMenuDriver(menu, menu).list_processes()
    assert [(r.pid, r.name, r.started_ms) for r in rows] == few


class ExitMidReadMenu(FakeRosalinaMenu):
    """A process exits after the first page is read: the list re-paginates."""

    def __init__(self, exiting_pid, on_dright=1, **kw) -> None:
        super().__init__(**kw)
        self._exiting_pid = exiting_pid
        self._on_dright = on_dright

    def _apply(self, keys: set) -> None:
        if self.state == "process-list" and "DRIGHT" in keys:
            self._on_dright -= 1
            if self._on_dright == 0:
                self.processes = [r for r in self.processes if r[0] != self._exiting_pid]
        super()._apply(keys)


def test_a_process_exit_mid_read_is_an_unreadable_list_not_a_short_one(monkeypatch):
    _no_deadzone(monkeypatch)
    # A suspended title at the top of page 2. When pid 5 exits after page 1 is
    # read, the title slides up into page 1, every page-to-page check still
    # holds, and the wrapped page (which holds the title) is the only witness.
    rows = ([r for r in REAL_HOME_PROCESSES if r[0] < 18] + [(18, "MEET", 88988871)]
            + [(p + 1, n, t) for p, n, t in REAL_HOME_PROCESSES if p >= 18])
    menu = ExitMidReadMenu(5, processes=rows)
    with pytest.raises(RuntimeError):
        RosalinaMenuDriver(menu, menu).list_processes()
    assert menu.state == "closed"


@pytest.mark.parametrize("on_dright", [2, 3, 4, 5])
def test_an_exit_on_any_page_of_either_lap_refuses(monkeypatch, on_dright):
    _no_deadzone(monkeypatch)
    # pid 20 (page 2 of 3) exits at each DRIGHT after page 2 is read. Exiting
    # before page 3 is read slides pid 36 into page 2, already read, and the
    # wrap re-reads an unchanged page 1; only the second lap sees it. (An exit
    # on the first DRIGHT, before page 2 is read, leaves a complete read of the
    # list as it then stands, and passes.)
    menu = ExitMidReadMenu(20, on_dright=on_dright, processes=REAL_HOME_PROCESSES)
    with pytest.raises(RuntimeError):
        RosalinaMenuDriver(menu, menu).list_processes()
    assert menu.state == "closed"


def test_list_processes_closes_the_overlay_when_the_read_fails(monkeypatch):
    _no_deadzone(monkeypatch)
    menu = FakeRosalinaMenu(processes=[])   # "Process list" shows no rows at all
    with pytest.raises(RuntimeError):
        RosalinaMenuDriver(menu, menu).list_processes()
    assert menu.state == "closed"           # never left the console frozen


def test_home_check_passes_when_nothing_is_suspended(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    sess, menu, eye, sink = _home_sess(tmp_path, REAL_HOME_PROCESSES)
    ok, note = sess.check_no_suspended_software()
    assert ok, note


def test_home_check_refuses_a_suspended_plaza(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    sess, menu, eye, sink = _home_sess(tmp_path, REAL_PLAZA_SUSPENDED_PROCESSES)
    ok, note = sess.check_no_suspended_software()
    assert not ok
    assert menu.state == "closed"


def test_home_check_refuses_when_the_list_cannot_be_read(tmp_path):
    # "Could not tell" must stop the path as firmly as "suspended": the next tap
    # is the HOME press that resumes a suspended title.
    class DeadDriver:
        def list_processes(self):
            raise RuntimeError("no reply on the command channel")

    sess = ConsoleCaptureSession(_cfg(tmp_path), input_client=CountingSink(),
                                 rosalina_driver=DeadDriver())
    ok, note = sess.check_no_suspended_software()
    assert not ok
    # and through navigate(): the same refusal at the home-ready checkpoint
    path = plaza_path_for_track("Entrance")
    res = sess.navigate(path[:1])
    assert not res.ok and res.data["failed_step"] == _home_check_step(path).name


def test_path_refuses_before_any_navigation_input_when_software_is_suspended(
        tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    _no_settle(monkeypatch)
    # With software suspended the path's first tap (HOME) would resume it, so
    # the refusal has to come before any navigation input.
    path = plaza_path_for_track("Entrance")
    sess, menu, eye, sink = _home_sess(tmp_path, REAL_PLAZA_SUSPENDED_PROCESSES)
    res = sess.navigate(path)
    assert not res.ok
    assert res.data["failed_step"] == _home_check_step(path).name
    # no HOME, no DLEFT, no touch: the only thing the shared client sent is the
    # re-anchor that undoes the chord's leaked DDOWN (and it did send that)
    assert sink.press_log and all(keys == ("DUP",) for keys in sink.press_log)
    assert sink.touch_log == []
    assert eye.grabs == 0                                   # and it never looked at a screen
    # the only input was the overlay's own: the chord and the menu's presses
    assert all("HOME" not in keys for keys in menu.press_log)
    assert frozenset({"L", "DDOWN", "SELECT"}) in menu.press_log
    assert menu.state == "closed"


def test_path_starts_when_nothing_is_suspended(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    _no_settle(monkeypatch)
    path = plaza_path_for_track("Entrance")
    sess, menu, eye, sink = _home_sess(tmp_path, REAL_HOME_PROCESSES)
    res = sess.navigate(path[:1])
    assert res.ok, res.message
    assert sink.press_log and all(keys == ("DUP",) for keys in sink.press_log)
    assert sink.touch_log == []
    assert res.data["checkpoints"][0]["step"] == _home_check_step(path).name


def test_unknown_state_check_name_is_an_error(tmp_path):
    sess, menu, eye, sink = _home_sess(tmp_path, REAL_HOME_PROCESSES)
    with pytest.raises(ValueError):
        sess.navigate([NavStep("look", (), settle_ms=0, state_check="no-such-check")])


# --- a list that cannot be trusted is refused, never read short ----------------
# The look must never say "clear" for a list it did not read whole: a short read
# that misses a suspended MEET/nfc would pass, and the HOME press that follows
# resumes the title. Each way the read can come back wrong is a fake below.
class FlakyListMenu(FakeRosalinaMenu):
    """The process list as a bad link or a busy console would show it."""

    def __init__(self, *a, drop_dright=None, double_dright=None, truncated=False,
                 rows_overflowed=False, garble_row=None, garble_page=None,
                 torn_first=False, redraw_on_torn=False, **k):
        super().__init__(*a, **k)
        self.drop_dright = drop_dright        # 1-based DRIGHT press that is lost
        self.double_dright = double_dright    # 1-based DRIGHT press that lands twice
        self.redraw_on_torn = redraw_on_torn  # the torn screen finishes redrawing
        self.dright_seen = 0
        self.truncated = truncated
        self.rows_overflowed = rows_overflowed
        self.garble_row = garble_row          # index of a page row to mangle
        self.garble_page = garble_page        # only on this 0-based page (None: all)
        self.torn_first = torn_first          # first read of every page is torn
        self._torn_epoch = None

    def press(self, buttons, hold_ms: int = 120) -> None:
        if ({str(b).upper() for b in buttons} == {"DRIGHT"}
                and self.state == "process-list"):
            self.dright_seen += 1
            if self.dright_seen == self.drop_dright:
                self.press_log.append(frozenset({"DRIGHT"}))   # sent, never arrived
                return
            if self.dright_seen == self.double_dright:
                super().press(buttons, hold_ms)                # arrives twice
        super().press(buttons, hold_ms)

    def read_once(self, planes: int = 0, **kw):
        scr = super().read_once(planes, **kw)
        if self.state == "process-list":
            scr.truncated = self.truncated
            scr.rows_overflowed = self.rows_overflowed
            on_page = (self.garble_page is None
                       or self.cursor // self.PAGE == self.garble_page)
            if self.garble_row is not None and on_page and len(scr.rows) > self.garble_row + 1:
                row = scr.rows[self.garble_row + 1]
                row.text = row.text.rsplit(None, 1)[0]       # the start time is gone
            if self.torn_first and self._torn_epoch != scr.epoch:
                self._torn_epoch = scr.epoch                 # torn once per screen
                scr.torn = True
                if self.redraw_on_torn:
                    # the redraw that tore this read has finished by the re-read:
                    # the re-read carries a newer epoch than the torn screen
                    self.epoch += 1
                    self._torn_epoch = self.epoch
        return scr


def _flaky_sess(tmp_path, processes, **flaky):
    menu = FlakyListMenu(processes=processes, **flaky)
    sess = ConsoleCaptureSession(_cfg(tmp_path), input_client=CountingSink(),
                                 rosalina_driver=RosalinaMenuDriver(menu, menu))
    return sess, menu


@pytest.mark.parametrize("dropped", [1, 2, 3])
def test_a_lost_page_press_is_an_unreadable_list_not_a_short_one(tmp_path, monkeypatch, dropped):
    _no_deadzone(monkeypatch)
    # 41 processes = three pages. Whichever DRIGHT is lost the screen does not
    # move; reading it as the end of the list would drop the suspended plaza.
    sess, menu = _flaky_sess(tmp_path, REAL_PLAZA_SUSPENDED_PROCESSES, drop_dright=dropped)
    with pytest.raises(RuntimeError):
        sess.rosalina_driver().list_processes()
    assert menu.state == "closed"


def test_a_lost_page_press_makes_the_home_check_refuse(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    sess, menu = _flaky_sess(tmp_path, REAL_PLAZA_SUSPENDED_PROCESSES, drop_dright=2)
    ok, _ = sess.check_no_suspended_software()
    assert not ok
    # a clean console with the same loss is refused too: it cannot be told apart
    sess, menu = _flaky_sess(tmp_path, REAL_HOME_PROCESSES, drop_dright=2)
    ok, _ = sess.check_no_suspended_software()
    assert not ok


@pytest.mark.parametrize("flag", ["truncated", "rows_overflowed"])
def test_a_truncated_readout_is_an_unreadable_list(tmp_path, monkeypatch, flag):
    _no_deadzone(monkeypatch)
    sess, menu = _flaky_sess(tmp_path, REAL_PLAZA_SUSPENDED_PROCESSES, **{flag: True})
    with pytest.raises(RuntimeError):
        sess.rosalina_driver().list_processes()
    ok, _ = sess.check_no_suspended_software()
    assert not ok
    assert menu.state == "closed"


@pytest.mark.parametrize("page", [None, 2])
def test_a_row_that_does_not_parse_is_an_unreadable_list(tmp_path, monkeypatch, page):
    _no_deadzone(monkeypatch)
    # Skipping the row would be skipping a process. On the LAST page (page 2,
    # row 3 there is the suspended MEET) a skipped row leaves a short page that
    # looks like an ordinary end of list, so only a strict parse refuses it.
    sess, menu = _flaky_sess(tmp_path, REAL_PLAZA_SUSPENDED_PROCESSES,
                             garble_row=3, garble_page=page)
    with pytest.raises(RuntimeError):
        sess.rosalina_driver().list_processes()
    ok, _ = sess.check_no_suspended_software()
    assert not ok
    with pytest.raises(ValueError):
        cc.parse_process_rows(["      3       sm"], strict=True)


def test_a_torn_page_is_read_again(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    sess, menu = _flaky_sess(tmp_path, REAL_PLAZA_SUSPENDED_PROCESSES, torn_first=True)
    rows = sess.rosalina_driver().list_processes()
    assert [(r.pid, r.name, r.started_ms) for r in rows] == REAL_PLAZA_SUSPENDED_PROCESSES


def test_a_lost_press_after_a_torn_reread_is_still_a_lost_press(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    # The page was torn mid-redraw, so it is read again and the re-read carries a
    # newer epoch. The "did the screen move" test for the next DRIGHT must start
    # from the screen that was actually read, not the torn one before it: from
    # the torn screen's older epoch a lost press looks like it moved the screen.
    # One page, so the repeated page would otherwise read as an ordinary wrap.
    one_page = REAL_HOME_PROCESSES[:7]
    sess, menu = _flaky_sess(tmp_path, one_page, torn_first=True,
                             redraw_on_torn=True, drop_dright=1)
    with pytest.raises(RuntimeError):
        sess.rosalina_driver().list_processes()
    assert menu.state == "closed"
    # the same list with the press delivered reads fine
    sess, menu = _flaky_sess(tmp_path, one_page, torn_first=True, redraw_on_torn=True)
    rows = sess.rosalina_driver().list_processes()
    assert [(r.pid, r.name, r.started_ms) for r in rows] == one_page


def test_a_zombie_row_is_a_process_not_an_unreadable_list(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    # Luma prints "Zombie" where the start time goes for a process that has
    # exited. It has a pid and a name and is no title the HOME menu can resume,
    # so it must not refuse the whole check on a console that is otherwise clean.
    rows = cc.parse_process_rows(["      5       rosalina    Zombie"], strict=True)
    assert [(r.pid, r.name) for r in rows] == [(5, "rosalina")]
    assert rows[0].started_ms is None
    with_zombie = [(pid, name, None if name == "rosalina" else ms)
                   for pid, name, ms in REAL_HOME_PROCESSES]
    sess, menu, eye, sink = _home_sess(tmp_path, with_zombie)
    ok, note = sess.check_no_suspended_software()
    assert ok, note
    # and software is still found next to a zombie
    with_software = [(pid, name, None if name == "rosalina" else ms)
                     for pid, name, ms in REAL_PLAZA_SUSPENDED_PROCESSES]
    sess, menu, eye, sink = _home_sess(tmp_path, with_software)
    ok, note = sess.check_no_suspended_software()
    assert not ok and "MEET" in note


# Four pages, and a suspended title sitting on the SECOND one: a skipped page 2
# hides it. Every other row is a known system module, so only the pids can tell.
def _four_page_list_with_a_title_on_page_two():
    names = sorted(cc.SYSTEM_PROCESS_NAMES)
    rows = [(pid, names[pid % len(names)], 1000 + pid) for pid in range(66)]
    rows[20] = (20, "MEET", 1020)
    return rows


def test_a_doubled_page_press_that_skips_a_page_is_not_a_clean_list(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    # One DRIGHT that lands twice skips the whole second page. Its pids are
    # strictly increasing, so a full skipped page leaves a gap of more than a
    # page of pids between what was read and what came next; the order check
    # alone (pid above the last) lets it through, and the short last page then
    # ends the read as an ordinary wrap with the title never seen.
    rows = _four_page_list_with_a_title_on_page_two()
    sess, menu = _flaky_sess(tmp_path, rows)
    assert [p.pid for p in cc.unknown_processes(sess.rosalina_driver().list_processes())] == [20]
    for doubled in (1, 2):
        sess, menu = _flaky_sess(tmp_path, rows, double_dright=doubled)
        with pytest.raises(RuntimeError):
            sess.rosalina_driver().list_processes()
        assert menu.state == "closed"
    sess, menu = _flaky_sess(tmp_path, rows, double_dright=1)
    ok, _ = sess.check_no_suspended_software()
    assert not ok


def test_a_state_check_runs_before_its_steps_taps(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    _no_settle(monkeypatch)
    gate = NavStep("gate", (Tap(("A",),),), settle_ms=0, state_check=cc.HOME_CLEAR_CHECK)
    sess, menu, eye, sink = _home_sess(tmp_path, REAL_PLAZA_SUSPENDED_PROCESSES)
    res = sess.navigate([gate])
    assert not res.ok
    assert ("A",) not in sink.press_log  # the refused step pressed none of its own taps
    sess, menu, eye, sink = _home_sess(tmp_path, REAL_HOME_PROCESSES)
    res = sess.navigate([gate])
    assert res.ok, res.message
    assert sink.press_log[-1] == ("A",)  # and a passed one then acts, after the check


def test_the_fixed_count_override_keeps_the_home_check():
    # the check needs no eye, so a caller with no usable eye still gets it
    steps = cc.plaza_music_player_path(0, modal_clear_a_presses=2)
    assert steps[0].state_check == cc.HOME_CLEAR_CHECK       # and it comes first


def test_the_home_check_is_on_by_default_and_can_be_opted_out(monkeypatch, tmp_path):
    def checks(path):
        return [s.state_check for s in path if s.state_check is not None]

    assert checks(plaza_path_for_track("Entrance")) == [cc.HOME_CLEAR_CHECK]
    assert checks(cc.PLAZA_PROFILE.path_for_track("Entrance", home_check=False)) == []
    assert checks(cc.plaza_music_player_path(0, home_check=False)) == []
    seen = {}

    def fake_navigate(self, path, **kw):
        seen["path"] = path
        return cc.StageResult("navigate", True, "ok", {"checkpoints": []})

    monkeypatch.setattr(cc.ConsoleCaptureSession, "navigate", fake_navigate)
    assert cc.main(["--ip", "127.0.0.1", "navigate", "--track", "Entrance"]) == 0
    assert checks(seen["path"]) == [cc.HOME_CLEAR_CHECK]
    assert cc.main(["--ip", "127.0.0.1", "navigate", "--track", "Entrance",
                    "--no-home-check"]) == 0
    assert checks(seen["path"]) == []


def test_a_missing_frame_is_an_eye_error_and_presses_nothing(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    # An eye that times out hands back None. That is no evidence the card is
    # still up, so the closed loop must not answer it with more presses.
    sess, eye, sink = _eye_sess(tmp_path, [None])
    step = _clear_modals_step()
    res = sess.navigate([step])
    assert not res.ok and res.data["failed_step"] == step.name
    assert sink.press_log == []
    assert res.data["checkpoints"][0]["repeats"] == 0


# --- the overlay chord's leaked DDOWN is undone, in PRODUCTION wiring ----------
# The open chord (L+DDOWN+SELECT) reaches the app under the overlay, DDOWN
# included, and RosalinaMenuDriver.open() says callers must re-anchor. On the HOME
# menu a leaked DDOWN can leave the cursor a row down, and the plaza prefix
# (HOME, 12 DLEFT, 2 DRIGHT) is row-relative. These tests use the session's OWN
# shared input client (the one navigation uses), wired to the fake overlay, and
# read what that client sent -- not the fake menu's private press log.
class WiredSink(CountingSink):
    """A shared input client wired to the fake overlay: every press is recorded
    with the overlay's state at that moment and forwarded, so the overlay walks
    as it would on the console while the test counts what the client sent."""

    def __init__(self, menu) -> None:
        super().__init__()
        self.menu = menu
        self.trace: list[tuple[tuple[str, ...], str]] = []   # (buttons, overlay state)

    def press(self, buttons, hold_ms=80) -> None:
        self.trace.append((tuple(buttons), self.menu.state))
        super().press(buttons, hold_ms)
        self.menu.press(buttons, hold_ms)

    def set_state(self, *a, **k) -> None:
        self.menu.set_state(*a, **k)

    def neutral(self) -> None:
        self.menu.neutral()


def _wired_sess(tmp_path, monkeypatch, processes, menu_cls=FakeRosalinaMenu,
                sess_kw=None, **menu_kw):
    """A session in production wiring: it builds its own RosalinaMenuDriver over
    its shared input client (the sink) and a reader (the fake overlay).
    ``sess_kw`` adds session collaborators (the preflight needs an NTR and a
    file service)."""
    _no_deadzone(monkeypatch)
    menu = menu_cls(processes=processes, **menu_kw)
    sink = WiredSink(menu)
    monkeypatch.setattr(cc, "RosalinaReader", lambda ip, port: menu)
    sess = ConsoleCaptureSession(_cfg(tmp_path), input_client=sink,
                                 screen_sources={"ntr": ScriptedEye([_plaza_frame("plaza")])},
                                 **(sess_kw or {}))
    return sess, menu, sink


def _chord_indexes(sink):
    return [i for i, (keys, _) in enumerate(sink.trace) if set(keys) == {"L", "DDOWN", "SELECT"}]


def _reanchor_indexes(sink):
    # a DUP sent while the overlay is closed: the volume walk's own DUP steps
    # are overlay input and are not re-anchors
    return [i for i, (keys, state) in enumerate(sink.trace)
            if keys == ("DUP",) and state == "closed"]


def _assert_reanchored(sink):
    chords, dups = _chord_indexes(sink), _reanchor_indexes(sink)
    assert chords, "the overlay was never opened through the shared client"
    # one compensating DUP per chord sent, each sent after the overlay had closed
    # and after every press the overlay consumed, as the very last input
    assert len(dups) == len(chords)
    assert all(sink.trace[i][1] == "closed" for i in dups)
    assert dups == list(range(len(sink.trace) - len(dups), len(sink.trace)))


def test_a_passing_home_check_undoes_the_chords_leaked_ddown(tmp_path, monkeypatch):
    sess, menu, sink = _wired_sess(tmp_path, monkeypatch, REAL_HOME_PROCESSES)
    ok, note = sess.check_no_suspended_software()
    assert ok, note
    _assert_reanchored(sink)


def test_a_refused_or_failed_home_check_undoes_it_too(tmp_path, monkeypatch):
    # The chord leaked whatever the verdict: a refusal that left the HOME cursor
    # a row lower would add up over refused runs.
    sess, menu, sink = _wired_sess(tmp_path, monkeypatch, REAL_PLAZA_SUSPENDED_PROCESSES)
    ok, _ = sess.check_no_suspended_software()
    assert not ok
    _assert_reanchored(sink)
    sess, menu, sink = _wired_sess(tmp_path, monkeypatch, REAL_PLAZA_SUSPENDED_PROCESSES,
                                   menu_cls=FlakyListMenu, drop_dright=2)
    ok, _ = sess.check_no_suspended_software()
    assert not ok                                  # the read failed half way
    _assert_reanchored(sink)


class LostChordMenu(FakeRosalinaMenu):
    """The first open chord never arrives, so open() sends a second one."""

    def __init__(self, *a, **k):
        super().__init__(*a, **k)
        self._chord_lost = False

    def press(self, buttons, hold_ms: int = 120) -> None:
        if {str(b).upper() for b in buttons} >= {"L", "DDOWN", "SELECT"} and not self._chord_lost:
            self._chord_lost = True
            self.press_log.append(frozenset(str(b).upper() for b in buttons))
            return
        super().press(buttons, hold_ms)


def test_every_chord_sent_is_undone_even_when_the_first_was_lost(tmp_path, monkeypatch):
    sess, menu, sink = _wired_sess(tmp_path, monkeypatch, REAL_HOME_PROCESSES,
                                   menu_cls=LostChordMenu)
    ok, note = sess.check_no_suspended_software()
    assert ok, note
    assert len(_chord_indexes(sink)) == 2       # the driver re-sent it
    _assert_reanchored(sink)                    # one compensating DUP per chord sent


def test_the_path_re_anchors_before_its_row_relative_prefix(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    sess, menu, sink = _wired_sess(tmp_path, monkeypatch, REAL_HOME_PROCESSES)
    res = sess.navigate(plaza_path_for_track("Entrance")[:2])   # home-ready, select-plaza-tile
    assert res.ok, res.message
    first_nav = next(i for i, (keys, _) in enumerate(sink.trace) if keys == ("HOME",))
    assert _reanchor_indexes(sink) and max(_reanchor_indexes(sink)) < first_nav


def _preflight_kw():
    return {"ntr_client": FakeNTR(), "ftp_list": FakeFtp().list}


def test_the_preflight_volume_walk_undoes_the_chords_leaked_ddown_too(tmp_path, monkeypatch):
    # The volume walk opens the very same chord over the very same HOME menu, so
    # its leaked DDOWN needs the same compensating DUP: without it, preflight
    # then navigate starts the row-relative prefix one row low.
    sess, menu, sink = _wired_sess(tmp_path, monkeypatch, [], sess_kw=_preflight_kw())
    res = sess.preflight()
    assert res.ok, res.message
    assert menu.value == sess.cfg.rosalina_volume       # the walk really ran
    _assert_reanchored(sink)


def test_a_failed_volume_walk_undoes_the_leak_too(tmp_path, monkeypatch):
    class BrokenApply(FakeRosalinaMenu):
        def _apply(self, keys):
            if self.state == "volume" and "A" in keys:      # Apply never confirms
                self.epoch += 1
                return
            super()._apply(keys)

    sess, menu, sink = _wired_sess(tmp_path, monkeypatch, [], menu_cls=BrokenApply,
                                   sess_kw=_preflight_kw())
    res = sess.preflight()
    assert not res.ok
    _assert_reanchored(sink)


def test_preflight_then_navigate_re_anchors_before_the_prefix(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    # No home check on this path (the opt-out), so the preflight's walk is the
    # only overlay round-trip before the HOME press that starts the prefix.
    path = cc.PLAZA_PROFILE.path_for_track("Entrance", home_check=False)[:1]
    sess, menu, sink = _wired_sess(tmp_path, monkeypatch, [], sess_kw=_preflight_kw())
    assert sess.preflight().ok
    res = sess.navigate(path)
    assert res.ok, res.message
    first_nav = next(i for i, (keys, _) in enumerate(sink.trace) if keys == ("HOME",))
    dups = _reanchor_indexes(sink)
    assert dups and max(dups) < first_nav
    assert min(dups) > max(_chord_indexes(sink))        # after the overlay round-trip


def test_a_driver_that_cannot_be_built_refuses_the_path_before_any_input(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    # No console IP: building the Rosalina driver raises. The home check must
    # answer "could not tell" (a failed checkpoint), not let the exception out
    # of navigate() -- and nothing may have been pressed.
    cfg = _cfg(tmp_path)
    cfg.n3ds.ip = None
    sink = CountingSink()
    sess = ConsoleCaptureSession(cfg, input_client=sink,
                                 screen_sources={"ntr": ScriptedEye([_plaza_frame("plaza")])})
    path = plaza_path_for_track("Entrance")
    res = sess.navigate(path[:1])
    assert not res.ok
    assert res.data["failed_step"] == _home_check_step(path).name
    assert sink.press_log == [] and sink.touch_log == []


# --- a path that cannot run is refused before its first tap -------------------
def _tap_then(step):
    """A path whose FIRST step presses: the proof that a bad later step was
    caught before any input, not when reached."""
    return [NavStep("tap", (Tap(("A",), wait_ms=0),), settle_ms=0), step]


def test_a_missing_template_file_is_refused_before_any_input(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    sess, eye, sink = _eye_sess(tmp_path, [_plaza_frame("plaza")])
    look = NavStep("look", (), ExpectScreen("x", "top", region=(0, 0, 4, 4),
                                            hints={"template": "no_such_reference.png"}),
                   settle_ms=0)
    with pytest.raises(ValueError):
        sess.navigate(_tap_then(look))
    assert sink.press_log == [] and eye.grabs == 0


def test_a_template_of_the_wrong_size_is_refused_before_any_input(tmp_path, monkeypatch):
    from PIL import Image
    _no_settle(monkeypatch)
    ref = tmp_path / "ref.png"
    Image.new("RGB", (4, 4), (1, 2, 3)).save(ref)
    sess, eye, sink = _eye_sess(tmp_path, [_plaza_frame("plaza")])
    look = NavStep("look", (), ExpectScreen("x", "top", region=(0, 0, 9, 9),
                                            hints={"template": str(ref)}), settle_ms=0)
    with pytest.raises(ValueError):
        sess.navigate(_tap_then(look))
    assert sink.press_log == []


def test_an_unknown_state_check_is_refused_before_any_input(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    sess, eye, sink = _eye_sess(tmp_path, [_plaza_frame("plaza")])
    with pytest.raises(ValueError):
        sess.navigate(_tap_then(NavStep("look", (), settle_ms=0, state_check="no-such-check")))
    assert sink.press_log == [] and eye.grabs == 0


def test_an_unknown_screen_source_is_refused_before_any_input(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    # A step naming an eye that does not exist used to fail only when reached,
    # after the earlier steps had pressed.
    sess, eye, sink = _eye_sess(tmp_path, [_plaza_frame("plaza")])
    look = NavStep("look", (), ExpectScreen("x", "top"), settle_ms=0, source="no-such-eye")
    with pytest.raises(ValueError):
        sess.navigate(_tap_then(look))
    assert sink.press_log == [] and eye.grabs == 0
    # the two built-in eyes and an injected one are known names
    for name in ("ntr", "rosalina-screenshot"):
        sess._preflight_path([NavStep("look", (), ExpectScreen("x", "top"), source=name)])
    sess._sources["injected"] = eye
    sess._preflight_path([NavStep("look", (), ExpectScreen("x", "top"), source="injected")])


def test_a_step_with_a_state_check_and_a_frame_expectation_is_refused(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    # navigate() runs a state-check step as a precondition only and never takes
    # its frame, so an expectation on the same step would be silently skipped.
    sess, menu, eye, sink = _home_sess(tmp_path, REAL_HOME_PROCESSES)
    both = NavStep("look", (), ExpectScreen("x", "top"), settle_ms=0,
                   state_check=cc.HOME_CLEAR_CHECK)
    with pytest.raises(ValueError):
        sess.navigate(_tap_then(both))
    assert sink.press_log == [] and eye.grabs == 0


def test_every_template_the_plaza_paths_name_loads(tmp_path):
    # the committed references are what the real paths point at: a path builder
    # must never ship one the pre-flight cannot load
    sess, eye, sink = _eye_sess(tmp_path, [])
    for name in cc.PLAZA_PROFILE.tracks:
        sess._preflight_path(cc.PLAZA_PROFILE.path_for_track(name))


def _plaza_bottom_frame(view: str):
    """A synthetic 320x240 bottom screen for one of the plaza's two views, with
    the switch-icons tab region painted at its measured mean."""
    from PIL import Image

    tab_rgb = {"walkable": (61, 133, 118), "quick": (233, 233, 233)}[view]
    img = Image.new("RGB", (320, 240), (12, 12, 12))
    x, y, w, h = cc.PLAZA_SWITCH_ICONS_TAB_REGION
    img.paste(tab_rgb, (x, y, x + w, y + h))
    return img


def _enter_quick_plaza_step():
    return next(s for s in plaza_path_for_track("Entrance")
                if s.name == "enter-quick-plaza")


def test_enter_quick_plaza_touches_the_toggle_once_from_the_walkable_view(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    # Walkable view -> one touch on the view toggle -> quick plaza, then stop:
    # a second touch would switch straight back.
    sess, eye, sink = _eye_sess(tmp_path, [_plaza_bottom_frame("walkable"),
                                           _plaza_bottom_frame("quick")])
    res = sess.navigate([_enter_quick_plaza_step()])
    assert res.ok, res.message
    assert sink.touch_log == [cc.PLAZA_VIEW_TOGGLE_TOUCH_XY]
    assert sink.press_log == []


def test_enter_quick_plaza_touches_nothing_when_already_quick(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    sess, eye, sink = _eye_sess(tmp_path, [_plaza_bottom_frame("quick")])
    res = sess.navigate([_enter_quick_plaza_step()])
    assert res.ok, res.message
    assert sink.touch_log == []


def test_clear_modals_stuck_card_fails_at_the_bound(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    # A card that never goes away: exactly repeat_until_max presses, then the
    # checkpoint fails and names the step.
    bound = _clear_modals_step().repeat_until_max
    sess, eye, sink = _eye_sess(tmp_path, [_plaza_frame("card")])
    res = sess.navigate([_clear_modals_step()])
    assert not res.ok
    assert res.data["failed_step"] == "clear-modals"
    assert sink.press_log == [("A",)] * bound
    assert res.data["checkpoints"][0]["repeats"] == bound


def test_closed_loop_step_without_mean_rgb_refused_before_any_tap(tmp_path):
    # With only the frame-is-present check the loop would "succeed" at once and
    # press nothing -- so it is refused outright, before any grab or tap.
    sess, eye, sink = _eye_sess(tmp_path, [])
    hintless = [NavStep("look", (Tap(("A",),),), ExpectScreen("cp", "top"),
                        repeat_until_max=3)]
    with pytest.raises(ValueError, match="mean_rgb"):
        sess.navigate(hintless)
    assert sink.press_log == [] and eye.grabs == 0
    # a closed-loop step with no expectation at all is the same trap
    with pytest.raises(ValueError, match="mean_rgb"):
        sess.navigate([NavStep("bare", (Tap(("A",),),), repeat_until_max=3)])
    assert sink.press_log == [] and eye.grabs == 0


def test_modal_clear_a_presses_override_keeps_the_fixed_step():
    # None (the new default) builds the closed-loop step; an integer keeps the
    # old fixed-count step verbatim, for a caller with no usable eye.
    loop_step = next(s for s in cc.plaza_music_player_path(0)
                     if s.name == "clear-modals")
    fixed_step = next(s for s in cc.plaza_music_player_path(
        0, modal_clear_a_presses=2) if s.name == "clear-modals")
    assert loop_step.repeat_until_max > 0             # closed-loop, whatever its bound
    assert len(loop_step.taps) == 1 and loop_step.taps[0].buttons == ("A",)
    assert loop_step.taps[0].wait_ms == 2500          # kept after each A
    assert loop_step.settle_ms == cc.MODAL_CLEAR_SETTLE_MS
    assert loop_step.expect == cc.PLAZA_MAIN_EXPECT
    assert loop_step.expect.region == cc.PLAZA_NAME_LABEL_REGION
    assert loop_step.expect.hints["mean_rgb"] == cc.MEAN_RGB_WHITE
    assert fixed_step.repeat_until_max == 0 and len(fixed_step.taps) == 2
    assert all(t.buttons == ("A",) for t in fixed_step.taps)
    assert "mean_rgb" not in fixed_step.expect.hints  # the old prose-only step
    assert cc.PLAZA_PROFILE.modal_clear_a_presses is None


def test_closed_loop_predicate_ignores_the_callers_verifier(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    # The predicate is evaluated through a RegionMeanVerifier even when the
    # caller passed a frame-presence-only verifier: an AcceptingVerifier would
    # "hold" on the title-card frame at once and the loop would press nothing.
    sess, eye, sink = _eye_sess(tmp_path, [_plaza_frame("title-card"),
                                           _plaza_frame("card"),
                                           _plaza_frame("plaza")])
    res = sess.navigate([_clear_modals_step()], verifier=cc.AcceptingVerifier())
    assert res.ok, res.message
    assert sink.press_log == [("A",), ("A",)]


def test_engine_default_verifier_checks_mean_rgb_open_loop(tmp_path):
    # The engine default wraps AcceptingVerifier in RegionMeanVerifier: an
    # open-loop step carrying a mean_rgb hint is identity-checked by the default
    # session, and a hint-less step keeps the frame-is-present behaviour.
    sess, eye, sink = _eye_sess(tmp_path, [_plaza_frame("card")])
    card_margin_white = NavStep("card-margin-white", (), ExpectScreen(
        "cards-up", "top", region=cc.PLAZA_CARD_MARGIN_REGION,
        hints={"mean_rgb": cc.MEAN_RGB_WHITE}), settle_ms=0)
    name_label_white = NavStep("name-label-white", (), ExpectScreen(
        "plaza-main", "top", region=cc.PLAZA_NAME_LABEL_REGION,
        hints={"mean_rgb": cc.MEAN_RGB_WHITE}), settle_ms=0)
    assert sess.navigate([card_margin_white]).ok   # a card's margin IS white
    res = sess.navigate([name_label_white])        # a card's name label is not
    assert not res.ok and res.data["failed_step"] == "name-label-white"
    prose = NavStep("prose", (), ExpectScreen("cp", "top"), settle_ms=0)
    assert sess.navigate([prose]).ok               # unchanged hint-less default


# =========================================================================== #
# The plaza predicates on REAL console frames
# =========================================================================== #
# tests/fixtures/real holds crops of real frames at exactly the regions the
# predicates read (cut with frame_tool.py from frames the n3ds MCP saved on
# 2026-11-26 and 2026-11-28; the whole frames stay out of the tree, they show the
# owner's HOME screen). A test frame is a blank screen with the real crop pasted
# at its region, so the predicate sees real pixels, JPEG noise included, where it
# looks and nothing anywhere else.
_REAL = Path(__file__).parent / "fixtures" / "real"


def _real_frame(screen: str, region, fixture: str):
    from PIL import Image

    size = (400, 240) if screen == "top" else (320, 240)
    img = Image.new("RGB", size, (12, 12, 12))
    x, y = region[0], region[1]
    img.paste(Image.open(_REAL / fixture).convert("RGB"), (x, y))
    return img


def _name_label(state: str):
    return _real_frame("top", cc.PLAZA_NAME_LABEL_REGION, f"name_label__{state}.png")


def _switch_tab(view: str):
    return _real_frame("bottom", cc.PLAZA_SWITCH_ICONS_TAB_REGION, f"switch_tab__{view}.png")


def _track_row(name: str):
    return _real_frame("top", cc.PLAZA_TRACK_ROW_REGION, f"track_row__{name}.png")


def _dark_room_row():
    """The highlighted Dark Room row: the reference crop itself, pasted."""
    from PIL import Image

    img = Image.new("RGB", (400, 240), (12, 12, 12))
    img.paste(Image.open(cc.REFERENCE_DIR / "track_find_mii_dark_room.png").convert("RGB"),
              cc.PLAZA_TRACK_ROW_REGION[:2])
    return img


@pytest.mark.parametrize("state, white", [
    ("title_card", False),
    ("announcement_card", False),
    ("walkable_plaza", True),
    ("quick_plaza", True),
])
def test_plaza_main_predicate_on_real_frames(state, white):
    # White only with no card or title card over the plaza -- in BOTH of its views.
    ok, note = cc.RegionMeanVerifier().verify(
        NavStep("look", (), cc.PLAZA_MAIN_EXPECT), _name_label(state))
    assert ok is white, note


@pytest.mark.parametrize("view, quick", [
    ("walkable_plaza", False), ("quick_plaza", True),
])
def test_quick_plaza_predicate_on_real_frames(view, quick):
    ok, note = cc.RegionMeanVerifier().verify(
        NavStep("look", (), cc.QUICK_PLAZA_EXPECT), _switch_tab(view))
    assert ok is quick, note


def test_clear_modals_on_real_frames_title_card_then_card_then_plaza(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    # The walkable view's entry as the console showed it: title card, an
    # announcement card, then the plaza. Two A presses, then stop.
    sess, eye, sink = _eye_sess(tmp_path, [_name_label("title_card"),
                                           _name_label("announcement_card"),
                                           _name_label("walkable_plaza")])
    res = sess.navigate([_clear_modals_step()])
    assert res.ok, res.message
    assert sink.press_log == [("A",), ("A",)]


def test_quick_plaza_start_presses_and_touches_nothing_before_the_music_player(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    # A launch that opens straight into the quick plaza (the plaza remembers its
    # view): the clear step sees a white name label and the toggle step sees the
    # quick plaza's tab at once -- neither sends a thing.
    sess, eye, sink = _eye_sess(tmp_path, [_name_label("quick_plaza"),
                                           _switch_tab("quick_plaza")])
    res = sess.navigate([_clear_modals_step(), _enter_quick_plaza_step()])
    assert res.ok, res.message
    assert sink.press_log == [] and sink.touch_log == []
    assert [c["repeats"] for c in res.data["checkpoints"]] == [0, 0]


def test_walkable_start_takes_one_touch_to_the_quick_plaza(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    sess, eye, sink = _eye_sess(tmp_path, [_name_label("walkable_plaza"),
                                           _switch_tab("walkable_plaza"),
                                           _switch_tab("quick_plaza")])
    res = sess.navigate([_clear_modals_step(), _enter_quick_plaza_step()])
    assert res.ok, res.message
    assert sink.press_log == [] and sink.touch_log == [cc.PLAZA_VIEW_TOGGLE_TOUCH_XY]


def test_a_modal_that_hides_the_label_is_never_passed_early(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    # Whatever stands over the plaza and is not white at the label (every real
    # overlay seen so far dims it) keeps the loop pressing -- and a plaza whose
    # BOTTOM screen is not the quick plaza's is caught by the next step, which
    # touches the toggle rather than letting the path go on to Y.
    sess, eye, sink = _eye_sess(tmp_path, [_name_label("title_card")])
    res = sess.navigate([_clear_modals_step()])
    assert not res.ok and res.data["failed_step"] == "clear-modals"
    sess, eye, sink = _eye_sess(tmp_path, [_switch_tab("walkable_plaza")])
    res = sess.navigate([_enter_quick_plaza_step()])
    assert not res.ok and res.data["failed_step"] == "enter-quick-plaza"
    assert sink.touch_log == [cc.PLAZA_VIEW_TOGGLE_TOUCH_XY] * 2


# --- the track list: a count is not proof, the highlighted title is ------------
def test_the_dark_room_track_is_in_the_plaza_list_with_its_row_check():
    n = cc.PLAZA_TRACKS["Find Mii - Dark Room"]
    path = plaza_path_for_track("Find Mii - Dark Room")
    select = next(s for s in path if s.name == "select-track")
    assert [t.buttons for t in select.taps] == [("DDOWN",)] * n
    assert select.expect is cc.PLAZA_TRACK_CHECKS["Find Mii - Dark Room"]
    # the check comes before the A that plays
    names = [s.name for s in path]
    assert names.index("select-track") + 1 == names.index("play")
    # the profile builds the very same path
    prof = cc.PLAZA_PROFILE.path_for_track("Find Mii - Dark Room")
    assert [(s.name, s.taps, s.expect) for s in prof] == [(s.name, s.taps, s.expect) for s in path]
    # tracks without a known row keep the prose-only expectation
    entrance = plaza_path_for_track("Main Theme 1")
    assert "template" not in next(s for s in entrance if s.name == "select-track").expect.hints


def test_navigate_accepts_the_dark_room_track_on_the_command_line(monkeypatch, tmp_path):
    seen = {}

    def fake_navigate(self, path, **kw):
        seen["path"] = path
        return cc.StageResult("navigate", True, "ok", {"checkpoints": []})

    monkeypatch.setattr(cc.ConsoleCaptureSession, "navigate", fake_navigate)
    code = cc.main(["--ip", "127.0.0.1", "navigate", "--track", "Find Mii - Dark Room"])
    assert code == 0
    select = next(s for s in seen["path"] if s.name == "select-track")
    assert len(select.taps) == cc.PLAZA_TRACKS["Find Mii - Dark Room"]
    with pytest.raises(SystemExit):   # an unknown track is refused, naming the known ones
        cc.main(["--ip", "127.0.0.1", "navigate", "--track", "Nope"])


def test_track_row_predicate_tells_dark_room_from_its_neighbours():
    verifier = cc.RegionMeanVerifier()
    step = NavStep("look", (), cc.PLAZA_TRACK_CHECKS["Find Mii - Dark Room"])
    ok, note = verifier.verify(step, _dark_room_row())
    assert ok, note
    for neighbour in ("fight_on_heroes", "armored_fiend"):
        ok, note = verifier.verify(step, _track_row(neighbour))
        assert not ok, neighbour
    # a screen that is not the track list at all
    from PIL import Image
    ok, note = verifier.verify(step, Image.new("RGB", (400, 240), (255, 255, 255)))
    assert not ok


def test_a_wrong_row_stops_the_path_before_the_play(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    path = plaza_path_for_track("Find Mii - Dark Room")
    tail = [s for s in path if s.name in ("select-track", "play")]
    # one row short (the cursor is on "Fight On, Heroes!"): the presses went out,
    # the checkpoint fails, and the A that plays is never sent
    n = cc.PLAZA_TRACKS["Find Mii - Dark Room"]
    sess, eye, sink = _eye_sess(tmp_path, [_track_row("fight_on_heroes")])
    res = sess.navigate(tail)
    assert not res.ok and res.data["failed_step"] == "select-track"
    assert sink.press_log == [("DDOWN",)] * n
    assert ("A",) not in sink.press_log
    # on the right row it goes on to play
    sess, eye, sink = _eye_sess(tmp_path, [_dark_room_row(), _plaza_bottom_frame("quick")])
    res = sess.navigate(tail)
    assert res.ok, res.message
    assert sink.press_log == [("DDOWN",)] * n + [("A",)]


def test_template_predicate_reports_a_size_mismatch_and_honours_the_limit(tmp_path):
    from PIL import Image
    ref = tmp_path / "ref.png"
    Image.new("RGB", (4, 4), (100, 100, 100)).save(ref)
    exp = ExpectScreen("t", "top", region=(0, 0, 4, 4),
                       hints={"template": str(ref), "max_mean_abs_diff": 10.0})
    step = NavStep("look", (), exp)
    v = cc.RegionMeanVerifier()
    assert v.verify(step, Image.new("RGB", (8, 8), (105, 105, 105)))[0]       # diff 5 <= 10
    ok, note = v.verify(step, Image.new("RGB", (8, 8), (120, 120, 120)))      # diff 20 > 10
    assert not ok
    small = ExpectScreen("t", "top", region=(0, 0, 2, 2), hints={"template": str(ref)})
    ok, note = v.verify(NavStep("look", (), small), Image.new("RGB", (8, 8)))
    assert not ok
    # a closed-loop step may rest on a template alone
    sess = ConsoleCaptureSession(_cfg(tmp_path))
    sess._require_closed_loop_predicates(
        [NavStep("loop", (Tap(("A",),),), exp, repeat_until_max=2)])


# --- frames from a directory (the harness beside an MCP session) --------------
def test_screens_from_image_splits_the_composite_the_mcp_saves():
    from PIL import Image
    both = Image.new("RGB", (400, 480), (0, 0, 0))
    both.paste((255, 0, 0), (0, 0, 400, 240))        # top screen
    both.paste((0, 0, 255), (40, 240, 360, 480))     # bottom screen, centred
    shots = cc.screens_from_image(both)
    assert shots["top"].size == (400, 240) and shots["bottom"].size == (320, 240)
    assert shots["top"].getpixel((0, 0)) == (255, 0, 0)
    assert shots["bottom"].getpixel((0, 0)) == (0, 0, 255)
    assert shots["bottom"].getpixel((319, 239)) == (0, 0, 255)
    assert set(cc.screens_from_image(Image.new("RGB", (400, 240)))) == {"top"}
    assert set(cc.screens_from_image(Image.new("RGB", (320, 240)))) == {"bottom"}
    with pytest.raises(ValueError):
        cc.screens_from_image(Image.new("RGB", (123, 45)))


def test_directory_eye_uses_only_a_frame_saved_after_the_grab_began(tmp_path):
    import threading
    import time as real_time
    from PIL import Image

    import os

    old = tmp_path / "before.png"
    Image.new("RGB", (400, 480), (9, 9, 9)).save(old)     # a look of an earlier screen
    # File times and this process's clock disagree on Windows (a frame saved a
    # moment before the grab sometimes read as newer than it), so "after the
    # grab began" must not be a clock comparison: even a frame stamped far in
    # the future is stale if it was already there.
    future = real_time.time() + 3600
    os.utime(old, (future, future))
    eye = cc.DirectoryScreenSource(tmp_path, timeout_s=0.3, poll_s=0.02)
    assert eye.grab(NavStep("x", ()), "top") is None       # stale frames never pass

    def drop():
        real_time.sleep(0.15)
        both = Image.new("RGB", (400, 480), (0, 0, 0))
        both.paste((10, 200, 30), (0, 0, 400, 240))
        both.save(tmp_path / "after.png")
        past = real_time.time() - 86400                    # and a new frame is new
        os.utime(tmp_path / "after.png", (past, past))     # whatever its file time says

    eye = cc.DirectoryScreenSource(tmp_path, timeout_s=3.0, poll_s=0.02)
    t = threading.Thread(target=drop)
    t.start()
    frame = eye.grab(NavStep("x", ()), "top")
    t.join()
    assert frame is not None and frame.size == (400, 240)
    assert frame.getpixel((5, 5)) == (10, 200, 30)
    assert eye.last_used.endswith("after.png")


def test_directory_eye_skips_a_file_that_lacks_the_requested_screen(tmp_path):
    import threading
    import time as real_time
    from PIL import Image

    eye = cc.DirectoryScreenSource(tmp_path, timeout_s=0.3, poll_s=0.02)

    def drop_top_only():
        real_time.sleep(0.1)
        Image.new("RGB", (400, 240), (1, 2, 3)).save(tmp_path / "top.png")

    t = threading.Thread(target=drop_top_only)
    t.start()
    assert eye.grab(NavStep("x", ()), "bottom") is None    # only a top screen arrived
    t.join()


# =========================================================================== #
# A new title is a data entry: SoundTestProfile with its own entry steps
# =========================================================================== #
def _toy_profile(**kw):
    entry = (NavStep("boot-toy", (Tap(("A",),),), ExpectScreen("toy-menu", "top"),
                     settle_ms=0),
             NavStep("open-sound-test", (Tap(("START",),),),
                     ExpectScreen("toy-list", "top"), settle_ms=0))
    return cc.SoundTestProfile(
        name="toy", tracks={"First": 0, "Third": 2},
        home_to_target_taps=(), seconds_per_pass={"A": 10.0},
        entry_steps=entry, next_track_tap=Tap(("DRIGHT",), wait_ms=10),
        play_taps=(Tap(("B",),), Tap(("A",),)),
        stop_playback_tap=Tap(("B",),), **kw)


def test_a_profile_with_fixed_entry_steps_builds_its_whole_path_from_data():
    prof = _toy_profile()
    path = prof.path_for_track("Third")
    assert [s.name for s in path] == ["boot-toy", "open-sound-test", "select-track", "play"]
    assert [t.buttons for t in path[2].taps] == [("DRIGHT",), ("DRIGHT",)]
    assert [t.buttons for t in path[3].taps] == [("B",), ("A",)]
    # the top row needs no select step
    assert [s.name for s in prof.path_for_track("First")] == [
        "boot-toy", "open-sound-test", "play"]
    with pytest.raises(TypeError):
        prof.path_for_track("Third", launch_taps=())
    with pytest.raises(KeyError):
        prof.path_for_track("Fifth")


def test_a_profile_track_check_becomes_the_select_checkpoint():
    check = ExpectScreen("third-row", "top", region=(0, 0, 4, 4),
                         hints={"mean_rgb": ((0, 255),) * 3})
    prof = _toy_profile(track_checks={"Third": check})
    assert next(s for s in prof.path_for_track("Third") if s.name == "select-track").expect is check
    assert next(s for s in prof.path_for_track("First") if s.name == "play")


def test_a_profile_with_callable_entry_gets_the_overrides():
    seen = {}

    def entry(profile, **overrides):
        seen.update(overrides)
        return [NavStep("go", (Tap(("A",),),), settle_ms=0)]

    prof = cc.SoundTestProfile(name="called", tracks={"x": 0}, home_to_target_taps=(),
                               seconds_per_pass={}, entry_steps=entry)
    assert [s.name for s in prof.path_for_track("x", flavour=3)] == ["go", "play"]
    assert seen == {"flavour": 3}


def test_a_toy_profile_navigates_end_to_end(tmp_path, monkeypatch):
    _no_settle(monkeypatch)
    prof = _toy_profile()
    sess, eye, sink = _eye_sess(tmp_path, [_plaza_frame("plaza")])
    res = sess.navigate(prof.path_for_track("Third"))
    assert res.ok, res.message
    assert sink.press_log == [("A",), ("START",), ("DRIGHT",), ("DRIGHT",), ("B",), ("A",)]


def test_a_registered_profile_is_selectable_by_name_on_the_command_line(tmp_path, monkeypatch):
    assert cc.PROFILES[cc.PLAZA_PROFILE.name] is cc.PLAZA_PROFILE   # the default
    monkeypatch.setitem(cc.PROFILES, "toy", _toy_profile())
    seen = {}

    def fake_navigate(self, path, **kw):
        seen["path"] = path
        return cc.StageResult("navigate", True, "ok", {"checkpoints": []})

    monkeypatch.setattr(cc.ConsoleCaptureSession, "navigate", fake_navigate)
    argv = ["--ip", "127.0.0.1"]
    assert cc.main(argv + ["--profile", "toy", "navigate", "--track", "Third"]) == 0
    assert [s.name for s in seen["path"]] == ["boot-toy", "open-sound-test",
                                               "select-track", "play"]
    # the track names belong to the profile: the plaza's are not the toy's
    with pytest.raises(SystemExit):
        cc.main(argv + ["--profile", "toy", "navigate", "--track", "Main Theme 1"])


# =========================================================================== #
# Stage 4: record (level assertion inline)
# =========================================================================== #
def test_record_good_passes_and_uses_correct_seconds(tmp_path):
    rec = FakeRecorder("good")
    sess = ConsoleCaptureSession(_cfg(tmp_path), recorder=rec)
    res = sess.record("take.wav", passes=2, seconds_per_pass=23.5)
    assert res.ok, res.message
    assert res.data["seconds"] == pytest.approx(47.0)
    assert rec.calls and rec.calls[0][0] == pytest.approx(47.0)
    assert Path(res.data["out"]).is_file()


def test_record_catches_silence(tmp_path):
    sess = ConsoleCaptureSession(_cfg(tmp_path), recorder=FakeRecorder("silence"))
    res = sess.record("take.wav", passes=1, seconds_per_pass=1.0)
    assert not res.ok
    assert "silent" in res.message.lower()


def test_record_catches_clipping(tmp_path):
    sess = ConsoleCaptureSession(_cfg(tmp_path), recorder=FakeRecorder("clipping"))
    res = sess.record("take.wav", passes=1, seconds_per_pass=1.0)
    assert not res.ok
    assert "clip" in res.message.lower()


def test_record_can_skip_level_assertion(tmp_path):
    sess = ConsoleCaptureSession(_cfg(tmp_path), recorder=FakeRecorder("clipping"))
    res = sess.record("take.wav", passes=1, seconds_per_pass=1.0, assert_levels=False)
    assert res.ok  # clipping ignored when the assertion is off


# =========================================================================== #
# Stage 5: verdict (exit-code mapping)
# =========================================================================== #
def _verdict_sess(tmp_path, exit_code, captured):
    def runner(argv):
        captured.append(argv)
        return exit_code, f"stdout for exit {exit_code}", "stderr"
    return ConsoleCaptureSession(_cfg(tmp_path), verdict_runner=runner)


def test_verdict_pass(tmp_path):
    captured: list = []
    sess = _verdict_sess(tmp_path, 0, captured)
    res = sess.verdict(tmp_path / "cap.wav", tmp_path / "render.wav")
    assert res.ok and "PASS" in res.message
    # the analyzer was invoked with capture + render paths
    assert str(tmp_path / "cap.wav") in captured[0]
    assert str(tmp_path / "render.wav") in captured[0]


def test_verdict_out_of_tolerance(tmp_path):
    sess = _verdict_sess(tmp_path, 1, [])
    res = sess.verdict(tmp_path / "cap.wav", tmp_path / "render.wav")
    assert not res.ok and "out of tolerance" in res.message.lower()


def test_verdict_harness_error_is_not_a_pass(tmp_path):
    sess = _verdict_sess(tmp_path, 2, [])
    res = sess.verdict(tmp_path / "cap.wav", tmp_path / "render.wav")
    assert not res.ok
    assert "harness error" in res.message.lower()


# =========================================================================== #
# Stage 1: preflight + the Rosalina volume-override walk
# =========================================================================== #
def test_preflight_healthy_skips_volume_when_unconfigured(tmp_path):
    ftp = FakeFtp()
    ntr = FakeNTR()
    # rosalina_volume=None -> the analog slider is authoritative; the re-apply
    # SKIPS with a notice and never fails the preflight.
    sess = ConsoleCaptureSession(_cfg(tmp_path, rosalina_volume=None),
                                 ntr_client=ntr, ftp_list=ftp.list)
    res = sess.preflight()
    assert res.ok, res.message
    assert res.data["volume"]["skipped"] is True
    assert res.data["volume"]["applied"] is False


def test_preflight_file_service_unreachable_fails(tmp_path):
    ftp = FakeFtp(unreachable=True)
    sess = ConsoleCaptureSession(_cfg(tmp_path), ntr_client=FakeNTR(), ftp_list=ftp.list)
    res = sess.preflight()
    assert not res.ok
    assert "file service unreachable" in res.message.lower()


def _no_deadzone(monkeypatch):
    # the post-close input deadzone is a live-console fact; don't sleep in tests
    monkeypatch.setattr(cc, "POST_MENU_CLOSE_DEADZONE_S", 0.0)


def test_preflight_applies_volume_when_configured(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    menu = FakeRosalinaMenu(enabled=False, value=85)
    cfg = _cfg(tmp_path, rosalina_volume=80)
    # the menu is also the input client, so the re-anchor DUP reaches the fake
    sess = ConsoleCaptureSession(cfg, ntr_client=FakeNTR(), ftp_list=FakeFtp().list,
                                 input_client=menu,
                                 rosalina_driver=RosalinaMenuDriver(menu, menu))
    res = sess.preflight()
    assert res.ok, res.message
    assert res.data["volume"]["applied"] is True
    assert res.data["volume"]["volume"] == 80
    # the fake console really was walked there: enabled, pinned, and closed
    assert menu.enabled is True
    assert menu.value == 80
    assert menu.success is True
    assert menu.state == "closed"


def test_volume_walk_from_arbitrary_start(monkeypatch):
    _no_deadzone(monkeypatch)
    # already ENABLED at 42 -> no Y press, closed-loop step to 65
    menu = FakeRosalinaMenu(enabled=True, value=42)
    drv = RosalinaMenuDriver(menu, menu)
    out = drv.set_volume_override(65)
    assert out == {"value": 65, "enabled": True, "applied": True}
    assert menu.value == 65 and menu.state == "closed"
    # no Y was pressed (it was already enabled)
    assert frozenset({"Y"}) not in menu.press_log


def test_volume_walk_closes_overlay_even_on_failure(monkeypatch):
    _no_deadzone(monkeypatch)

    class BrokenApply(FakeRosalinaMenu):
        def _apply(self, keys):
            # the A on the volume screen never confirms (no Success! row)
            if self.state == "volume" and "A" in keys:
                self.epoch += 1
                return
            super()._apply(keys)

    menu = BrokenApply(enabled=True, value=65)
    drv = RosalinaMenuDriver(menu, menu)
    with pytest.raises(RuntimeError, match="apply not confirmed"):
        drv.set_volume_override(65)
    # the overlay must NOT be left open (the console would stay frozen)
    assert menu.state == "closed"


def test_volume_step_buttons_minimal_walks():
    f = RosalinaMenuDriver.volume_step_buttons
    assert f(65, 65) == []
    assert f(85, 65) == ["DLEFT", "DLEFT"]
    assert f(60, 65) == ["DUP"] * 5
    # -5: plain ones beat a tens overshoot (5 presses, not 6)
    assert f(70, 65) == ["DDOWN"] * 5
    # +17: overshoot by tens then walk back (5 presses, not 8)
    assert f(48, 65) == ["DRIGHT", "DRIGHT", "DDOWN", "DDOWN", "DDOWN"]


def test_parse_volume_screen():
    parse = RosalinaMenuDriver.parse_volume_screen
    menu = FakeRosalinaMenu(enabled=True, value=65)
    menu.state = "volume"
    assert parse(menu.read_once()) == (True, 65)
    menu.enabled = False
    assert parse(menu.read_once()) == (False, None)  # no Value row while disabled
    menu.state = "root"
    assert parse(menu.read_once()) == (None, None)   # not the volume screen


# =========================================================================== #
# Stage 6: perturbation A/B (NTR streaming on/off)
# =========================================================================== #
def test_perturbation_ab_pass_when_identical(tmp_path):
    ntr = FakeNTR()
    rec = FakeRecorder("good")  # both takes identical -> no perturbation
    sess = ConsoleCaptureSession(_cfg(tmp_path), ntr_client=ntr, recorder=rec)
    res = sess.perturbation_ab(passes=1, seconds_per_pass=1.0)
    assert res.ok, res.message
    assert res.data["worst_db"] == pytest.approx(0.0, abs=1e-6)
    assert ntr.stops >= 1, "NTR stream must be stopped for the OFF pass"
    assert len(rec.calls) == 2


def test_perturbation_ab_fails_when_audio_moves(tmp_path):
    ntr = FakeNTR()
    # ON take at -6 dBFS, OFF take ~2 dB quieter -> beyond the 1 dB tolerance
    rec = FakeRecorder(["good", "good_lo"])
    sess = ConsoleCaptureSession(_cfg(tmp_path), ntr_client=ntr, recorder=rec)
    res = sess.perturbation_ab(passes=1, seconds_per_pass=1.0)
    assert not res.ok
    assert "perturb" in res.message.lower()
    assert res.data["worst_db"] > 1.0


# =========================================================================== #
# ScreenSource seam: per-step opt-in eyes (NTR default + Rosalina screenshot)
# =========================================================================== #
def test_rosalina_screenshot_source_fetches_appeared_bmp_not_litter(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    # /luma/screenshots/ holds litter, including a BOGUS FUTURE-dated file that a
    # newest-by-name pick would wrongly choose. The source must instead fetch the
    # file that APPEARED after the screenshot (set difference), and for "top" the
    # plain framebuffer, not the 3D right-eye.
    ftp = FakeScreenshotFtp({
        "2020-01-01_00-00-00.000_top.bmp": b"old-litter",
        "2031-09-09_09-09-09.999_top.bmp": b"future-litter",  # sorts last by name
    })
    ts = "2026-07-19_10-00-00.123"
    real_top = _make_bmp_bytes((6, 4), (10, 20, 30))
    menu = FakeRosalinaMenu(on_screenshot=lambda: (
        ftp.add(f"{ts}_top.bmp", real_top),
        ftp.add(f"{ts}_top_right.bmp", _make_bmp_bytes((2, 2))),  # 3D on
        ftp.add(f"{ts}_bot.bmp", _make_bmp_bytes((5, 3))),
    ))
    src = _rosa_source(tmp_path, menu, ftp)
    frame = src.grab(NavStep("look", (), menu_leak_safe=True), "top")
    assert frame is not None
    assert frame.size == (6, 4)              # decoded THIS capture's top BMP
    assert menu.screenshots_taken == 1
    assert menu.state == "closed"            # menu opened for the shot, then closed
    # fetched the appeared top framebuffer -- not the 3D right-eye, not the 2031 litter
    assert ftp.gets and ftp.gets[-1].endswith(f"{ts}_top.bmp")
    assert "2031" not in ftp.gets[-1] and "_top_right" not in ftp.gets[-1]


def test_rosalina_screenshot_source_returns_none_when_no_new_bmp(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    # The walk runs but no BMP materialises (e.g. the SD write failed). The source
    # must NOT fall back to the dir's future-dated litter -- it returns None,
    # which the verifier turns into a clean "no frame" checkpoint failure.
    ftp = FakeScreenshotFtp({"2031-01-01_00-00-00.000_top.bmp": b"future-litter"})
    menu = FakeRosalinaMenu()  # no on_screenshot -> nothing appears
    src = _rosa_source(tmp_path, menu, ftp)
    frame = src.grab(NavStep("look", (), menu_leak_safe=True), "top")
    assert frame is None
    assert menu.screenshots_taken == 1   # the walk did activate "Take screenshot"
    assert ftp.gets == []                # nothing fetched -- litter untouched


def test_rosalina_screenshot_source_returns_none_when_baseline_list_fails(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    # If the BASELINE (before) directory listing FAILS transiently, the source must
    # NOT proceed with an empty baseline -- that would make the set difference
    # degrade to the whole directory and fetch the future-dated litter. It bails to
    # None (do-not-guess) before even opening the menu.
    ftp = FakeScreenshotFtp({"2031-01-01_00-00-00.000_top.bmp": b"future-litter"})
    orig_list = ftp.list
    calls = {"n": 0}
    def flaky_list(ip, path="/", port=4952):
        calls["n"] += 1
        if calls["n"] == 1:
            raise RuntimeError("Could not reach the file service")  # baseline fails
        return orig_list(ip, path, port)
    ftp.list = flaky_list
    menu = FakeRosalinaMenu(on_screenshot=lambda: ftp.add(
        "2026-07-19_10-00-00.000_top.bmp", _make_bmp_bytes()))
    src = _rosa_source(tmp_path, menu, ftp)
    frame = src.grab(NavStep("look", (), menu_leak_safe=True), "top")
    assert frame is None
    assert menu.screenshots_taken == 0   # bailed before opening the menu -- no guess
    assert ftp.gets == []                # the 2031 litter is never fetched


def test_rosalina_screenshot_source_refuses_mid_record(tmp_path):
    # Opening the menu freezes the app; the eye must refuse while a take is live.
    ftp = FakeScreenshotFtp({"a_top.bmp": _make_bmp_bytes()})
    menu = FakeRosalinaMenu()
    src = _rosa_source(tmp_path, menu, ftp, is_recording=lambda: True)
    with pytest.raises(RuntimeError, match="mid-record"):
        src.grab(NavStep("look", (), menu_leak_safe=True), "top")
    assert menu.state == "closed"            # the menu was never opened
    assert ftp.gets == []


def test_rosalina_screenshot_source_refuses_leak_unsafe_step(tmp_path):
    # The open combo leaks buttons into the app; a step must vouch it is inert.
    ftp = FakeScreenshotFtp({"a_top.bmp": _make_bmp_bytes()})
    menu = FakeRosalinaMenu()
    src = _rosa_source(tmp_path, menu, ftp)
    with pytest.raises(RuntimeError, match="menu_leak_safe"):
        src.grab(NavStep("look", ()), "top")  # menu_leak_safe defaults to False
    assert menu.state == "closed"
    assert ftp.gets == []


def test_navigate_defaults_to_ntr_source(tmp_path):
    # No step opts out -> every checkpoint uses the NTR eye, exactly as before.
    with SimRig() as rig:
        assert rig.wait_first_frame()
        sess = ConsoleCaptureSession(_cfg(tmp_path), input_client=rig.input, ntr_client=rig.ntr)
        res = sess.navigate(_short_path(2))
        assert res.ok, res.message
        assert all(s.source == "ntr" for s in _short_path(2))


def test_navigate_per_step_rosalina_opt_in(tmp_path, monkeypatch):
    _no_deadzone(monkeypatch)
    with SimRig() as rig:
        assert rig.wait_first_frame()
        ftp = FakeScreenshotFtp({"2030-01-01_00-00-00.000_top.bmp": b"future-litter"})
        ts = "2026-07-19_11-11-11.111"
        menu = FakeRosalinaMenu(
            on_screenshot=lambda: ftp.add(f"{ts}_top.bmp", _make_bmp_bytes((5, 5))))
        rosa = _rosa_source(tmp_path, menu, ftp)
        sess = ConsoleCaptureSession(
            _cfg(tmp_path), input_client=rig.input, ntr_client=rig.ntr,
            screen_sources={"rosalina-screenshot": rosa})
        path = [
            NavStep("ntr-step", (Tap(("A",), hold_ms=5, wait_ms=3),),
                    ExpectScreen("cp0", "top"), settle_ms=3),  # default: NTR
            NavStep("rosa-step", (Tap(("A",), hold_ms=5, wait_ms=3),),
                    ExpectScreen("cp1", "top"), settle_ms=3,
                    source="rosalina-screenshot", menu_leak_safe=True),
        ]
        res = sess.navigate(path)
        assert res.ok, res.message
        assert len(res.data["checkpoints"]) == 2
        # the rosalina step drove the screenshot eye and fetched THIS capture's BMP
        assert ftp.gets and ftp.gets[-1].endswith(f"{ts}_top.bmp")
        assert menu.state == "closed"


def test_navigate_rosalina_step_without_leak_safe_fails_that_checkpoint(tmp_path):
    # A step opting into the screenshot eye but not declaring the leak safe fails
    # its own checkpoint (source error), not crashes the run.
    ftp = FakeScreenshotFtp({"x_top.bmp": _make_bmp_bytes()})
    menu = FakeRosalinaMenu()
    rosa = _rosa_source(tmp_path, menu, ftp)
    with SimRig() as rig:
        assert rig.wait_first_frame()
        sess = ConsoleCaptureSession(
            _cfg(tmp_path), input_client=rig.input, ntr_client=rig.ntr,
            screen_sources={"rosalina-screenshot": rosa})
        path = [NavStep("rosa", (Tap(("A",), hold_ms=5, wait_ms=3),),
                        ExpectScreen("cp", "top"), settle_ms=3,
                        source="rosalina-screenshot")]  # menu_leak_safe False
        res = sess.navigate(path)
        assert not res.ok
        assert res.data["failed_step"] == "rosa"
        assert "menu_leak_safe" in res.data["checkpoints"][0]["note"]


def test_unknown_screen_source_raises(tmp_path):
    sess = ConsoleCaptureSession(_cfg(tmp_path))
    with pytest.raises(ValueError, match="unknown screen source"):
        sess.screen_source("does-not-exist")


# =========================================================================== #
# SoundTestProfile: the plaza-specific navigation contract as a seam
# =========================================================================== #
def test_plaza_profile_reproduces_the_module_path_exactly():
    prof = cc.PLAZA_PROFILE.path_for_track("Main Theme 1")
    mod = plaza_path_for_track("Main Theme 1")
    assert [s.name for s in prof] == [s.name for s in mod]
    assert [s.taps for s in prof] == [s.taps for s in mod]
    assert [s.settle_ms for s in prof] == [s.settle_ms for s in mod]


def test_plaza_profile_composes_the_module_constants():
    assert cc.PLAZA_PROFILE.tracks == cc.PLAZA_TRACKS
    assert cc.PLAZA_PROFILE.seconds_per_pass == cc.SECONDS_PER_PASS_V2
    assert cc.PLAZA_PROFILE.stop_playback_tap == cc.STOP_PLAYBACK_TAP
    assert cc.PLAZA_PROFILE.stop_playback_tap.buttons == ("A",)  # "A stops" (plaza law)
    with pytest.raises(KeyError):
        cc.PLAZA_PROFILE.path_for_track("No Such Track")


def test_config_defaults_to_the_plaza_profile(tmp_path):
    assert _cfg(tmp_path).profile is cc.PLAZA_PROFILE


def test_stop_playback_sends_the_profile_tap(tmp_path):
    with SimRig() as rig:
        sess = ConsoleCaptureSession(_cfg(tmp_path), input_client=rig.input, ntr_client=rig.ntr)
        sess.stop_playback()  # plaza profile -> A
        assert rig.sink.wait_for(2, timeout=2.0)  # press + release
        pressed = [p["pressed"] for p in rig.sink.packets if p["pressed"]]
        assert pressed == [{"A"}]


def test_stop_playback_is_a_noop_when_profile_has_no_stop_tap(tmp_path):
    import time

    prof = cc.SoundTestProfile(name="no-single-tap-stop", tracks={"x": 0},
                               home_to_target_taps=(), seconds_per_pass={},
                               stop_playback_tap=None)
    with SimRig() as rig:
        sess = ConsoleCaptureSession(_cfg(tmp_path, profile=prof),
                                     input_client=rig.input, ntr_client=rig.ntr)
        sess.stop_playback()
        time.sleep(0.15)  # give any stray packet time to (not) arrive
        assert rig.sink.count() == 0  # nothing sent when there is no stop tap
