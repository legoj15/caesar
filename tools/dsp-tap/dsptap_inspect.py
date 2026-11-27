#!/usr/bin/env python3
"""dsptap_inspect.py — PC-side validator/summariser for a dsp-tap dump.

Usage:
    python dsptap_inspect.py <dump> [--log <dsptap.log>] [--json]
    python dsptap_inspect.py --selftest

Parses a dump per tools/dsp-tap/include/dsptap_format.h (little-endian; every
size is derived from the file header: header_bytes, record_bytes,
section_flags) and reports the header fields, record count and trailing bytes,
frame_index continuity, dsp_frame_counter deltas with 16-bit wrap, TORN /
DROP_BEFORE counts, the frame period from tick deltas, per-source enable counts
(from the SourceStatus section) and the first/last f32[3][4] gain matrix of
every source that is ever enabled (slot offset +0x04 per
tools/dsp-shared/dsp_gain_geometry.h, the settled live layout).

With --log, also prints the log's `probe` and `capture stop` lines and checks
the capture-stop `records=` figure against the dump.

Exit codes: 0 structurally sound, 1 parsed but has gaps / torn / dropped
records (everything is still printed), 2 cannot be parsed.

Standard library only; Python 3.9 or later.

caesar (GPLv3).
"""

import argparse
import json
import struct
import sys

# --- format constants (dsptap_format.h) --------------------------------------

MAGIC = b"DSPTAP01"
FORMAT_VERSION = 1
HEADER_BYTES = 128        # sizeof(DspTapFileHeader), _Static_assert'ed there
REC_HDR_BYTES = 16        # sizeof(DspTapFrameRecord), _Static_assert'ed there

SECT_SOURCE_CONFIG = 1 << 0
SECT_DSP_CONFIG = 1 << 1
SECT_SOURCE_STATUS = 1 << 2
SECT_FINAL_SAMPLES = 1 << 3
SECT_NAMES = (
    (SECT_SOURCE_CONFIG, "SOURCE_CONFIG"),
    (SECT_DSP_CONFIG, "DSP_CONFIG"),
    (SECT_SOURCE_STATUS, "SOURCE_STATUS"),
    (SECT_FINAL_SAMPLES, "FINAL_SAMPLES"),
)

# Fixed section payload sizes implied by the flags (dsptap_format.h geometry).
SOURCE_CONFIG_BYTES = 192 * 24   # 4608
DSP_CONFIG_BYTES = 196
SOURCE_STATUS_BYTES = 12 * 24    # 288
FINAL_SAMPLES_BYTES = 160 * 2 * 2  # 640

REC_TORN = 1 << 0
REC_DROP_BEFORE = 1 << 1
REC_REBASE = 1 << 2

# Header field offsets. uint64 fields land 8-aligned under the ARM EABI the
# plugin is built with (arm-none-eabi-gcc aligns long long to 8): with 4-byte
# alignment sizeof(DspTapFileHeader) would be 120, but the header's own
# _Static_assert requires 128 and the devkitARM build accepted it — so
# start_tick sits at 48 (4 bytes of padding after section_flags at 42) and
# tap_version at 56, with 4 bytes of tail padding.
H = {
    "magic": (0, "8s"),
    "format_version": (8, "<H"),
    "header_bytes": (10, "<H"),
    "record_bytes": (12, "<I"),
    "title_id": (16, "<Q"),
    "firmware_sha_prefix": (24, "<I"),
    "native_sample_rate": (28, "<I"),
    "samples_per_frame": (32, "<H"),
    "source_config_stride": (34, "<H"),
    "num_sources": (36, "<H"),
    "dsp_config_bytes": (38, "<H"),
    "source_status_stride": (40, "<H"),
    "section_flags": (42, "<H"),
    "start_tick": (48, "<Q"),
    "tap_version": (56, "<I"),
}

TICK_RATE = 268111856  # SYSCLOCK_ARM11 (libctru os.h)
EXPECTED_FRAME_MS = 160.0 / 32728.0 * 1000.0  # ~4.889 ms per audio frame

# Gain layout — tools/dsp-shared/dsp_gain_geometry.h, SETTLED 2026-07-19 by the
# live read: Candidate A, float_le gain[3][4] at slot offset +0x04 of the
# 192-byte SourceConfiguration slot (Candidate B, s16 @ +0x3c, is disproven as
# the shared-mem field).
GAIN_OFF = 0x04
GAIN_COUNT = 12

# tools/dsp-oracle/src/shared_mem.h documents the SourceStatus section only as
# "Status[24], 12 B each (DSP-written)" — it does NOT settle the is_enabled
# offset inside the 12-byte entry, so this reader treats the FIRST BYTE of each
# entry as the enable flag (nonzero = enabled) and also reports the raw first
# bytes it saw, keeping the evidence in the output.
STATUS_ENABLE_NOTE = (
    "enable = first byte of each SourceStatus entry "
    "(shared_mem.h does not pin the field offset; raw bytes reported)"
)


class DumpError(Exception):
    """The dump cannot be parsed (one-line reason, exit code 2)."""


def record_bytes_for_flags(flags):
    n = REC_HDR_BYTES
    if flags & SECT_SOURCE_CONFIG:
        n += SOURCE_CONFIG_BYTES
    if flags & SECT_DSP_CONFIG:
        n += DSP_CONFIG_BYTES
    if flags & SECT_SOURCE_STATUS:
        n += SOURCE_STATUS_BYTES
    if flags & SECT_FINAL_SAMPLES:
        n += FINAL_SAMPLES_BYTES
    return n


def section_offset(flags, which):
    """Byte offset of `which` inside a record (after the record header), or
    None if absent — same fixed order as dsptap_section_offset()."""
    off = REC_HDR_BYTES
    for bit, size in (
        (SECT_SOURCE_CONFIG, SOURCE_CONFIG_BYTES),
        (SECT_DSP_CONFIG, DSP_CONFIG_BYTES),
        (SECT_SOURCE_STATUS, SOURCE_STATUS_BYTES),
        (SECT_FINAL_SAMPLES, FINAL_SAMPLES_BYTES),
    ):
        if flags & bit:
            if bit == which:
                return off
            off += size
    return None


def parse_dump(data):
    """Parse + analyse; returns a report dict (see print_report/json output).
    Raises DumpError with a one-line reason when the file is not a dump."""
    if len(data) < HEADER_BYTES:
        raise DumpError("file too short for the %d-byte header (%d bytes)"
                        % (HEADER_BYTES, len(data)))
    magic = data[0:8]
    if magic != MAGIC:
        raise DumpError("bad magic %r (expected %r)" % (magic, MAGIC))

    header = {}
    for name, (off, fmt) in H.items():
        (value,) = struct.unpack_from(fmt, data, off)
        header[name] = value.decode("ascii", "replace") if fmt == "8s" else value

    if header["format_version"] != FORMAT_VERSION:
        raise DumpError("format_version %d != %d"
                        % (header["format_version"], FORMAT_VERSION))
    if header["header_bytes"] != HEADER_BYTES:
        raise DumpError("header_bytes %d != %d (the fixed header size)"
                        % (header["header_bytes"], HEADER_BYTES))
    flags = header["section_flags"]
    expect_rec = record_bytes_for_flags(flags)
    if header["record_bytes"] != expect_rec:
        raise DumpError("record_bytes %d disagrees with section_flags 0x%04x "
                        "(flags imply %d)" % (header["record_bytes"], flags, expect_rec))

    # The section sizes are fixed by the format; a header whose geometry does
    # not fill them exactly would send the per-source loops out of a record.
    if flags & SECT_SOURCE_CONFIG and (
            header["num_sources"] * header["source_config_stride"] != SOURCE_CONFIG_BYTES):
        raise DumpError("num_sources %d x source_config_stride %d != %d"
                        % (header["num_sources"], header["source_config_stride"],
                           SOURCE_CONFIG_BYTES))
    if flags & SECT_SOURCE_STATUS and (
            header["num_sources"] * header["source_status_stride"] != SOURCE_STATUS_BYTES):
        raise DumpError("num_sources %d x source_status_stride %d != %d"
                        % (header["num_sources"], header["source_status_stride"],
                           SOURCE_STATUS_BYTES))

    rbytes = header["record_bytes"]
    body_len = len(data) - HEADER_BYTES
    count = body_len // rbytes
    trailing = body_len % rbytes

    recs = []
    for i in range(count):
        base = HEADER_BYTES + i * rbytes
        frame_index, counter, parity, status = struct.unpack_from("<IHBB", data, base)
        (tick,) = struct.unpack_from("<Q", data, base + 8)
        recs.append((frame_index, counter, parity, status, tick))

    # frame_index continuity (must step by 1).
    fi_gaps = []
    for i in range(1, count):
        if recs[i][0] != recs[i - 1][0] + 1:
            fi_gaps.append([i, recs[i - 1][0], recs[i][0]])

    # dsp_frame_counter deltas, 16-bit wrap.
    #
    # A step the elapsed time cannot explain is not a loss: the game restarted
    # its counter (the first console run showed 52824 -> 4 across 212 ms when
    # the plaza scene re-initialised its sound system). Such a "rebase" is
    # reported on its own and never counted as lost frames; what was lost
    # across it is estimated from the ticks instead. The slack is generous
    # because `tick` is when the sampler noticed the frame, which jitters by
    # milliseconds under load.
    delta1 = 0
    gaps = 0
    frames_lost = 0
    non_positive = 0
    rebases = []
    for i in range(1, count):
        d = (recs[i][1] - recs[i - 1][1]) & 0xFFFF
        if d == 1:
            delta1 += 1
            continue
        if d == 0:
            non_positive += 1  # the counter stood still between two records
            continue
        dt_ms = (recs[i][4] - recs[i - 1][4]) / TICK_RATE * 1000.0
        by_time = dt_ms / EXPECTED_FRAME_MS
        # The plugin flags a restart itself (REC_REBASE); the rule here is the
        # same one, kept so an older dump classifies the same way.
        if (recs[i][3] & REC_REBASE) or d >= 0x8000 or d > 2.0 * by_time + 8.0:
            rebases.append({"record": i, "prev": recs[i - 1][1], "next": recs[i][1],
                            "dt_ms": dt_ms,
                            "frames_by_time": max(int(round(by_time)) - 1, 0)})
        else:
            gaps += 1
            frames_lost += d - 1

    # Time that passed without records, whatever the counter says: two records
    # one counter step apart but seconds apart is a stalled sampler, and a
    # restart that lands near the 16-bit wrap looks like a small gap. Both show
    # up as far more elapsed frames than the counter step accounts for.
    time_gaps = []
    for i in range(1, count):
        d = (recs[i][1] - recs[i - 1][1]) & 0xFFFF
        if d >= 0x8000:
            continue  # a backwards step is reported as a rebase above
        by_time = (recs[i][4] - recs[i - 1][4]) / TICK_RATE * 1000.0 / EXPECTED_FRAME_MS
        if by_time - d > max(2.0, 0.05 * d):
            time_gaps.append({"record": i, "counter_step": d,
                              "frames_by_time": int(round(by_time))})

    torn = sum(1 for r in recs if r[3] & REC_TORN)
    dropped = sum(1 for r in recs if r[3] & REC_DROP_BEFORE)

    # Frame period from tick deltas.
    tick_deltas = [recs[i][4] - recs[i - 1][4] for i in range(1, count)]
    tick_non_positive = sum(1 for d in tick_deltas if d <= 0)
    periods_ms = [d / TICK_RATE * 1000.0 for d in tick_deltas]
    if periods_ms:
        srt = sorted(periods_ms)
        n = len(srt)
        median = srt[n // 2] if n % 2 else (srt[n // 2 - 1] + srt[n // 2]) / 2.0
        period = {"min": min(periods_ms), "median": median, "max": max(periods_ms),
                  "expected": EXPECTED_FRAME_MS}
    else:
        period = None

    sources, source_note = analyse_sources(data, header, recs)

    anomalies = []
    if trailing:
        anomalies.append("file ends %d bytes past the last record boundary" % trailing)
    if fi_gaps:
        anomalies.append("frame_index steps != 1 at %d record pair(s)" % len(fi_gaps))
    if gaps:
        anomalies.append("%d counter gap(s), %d frame(s) lost" % (gaps, frames_lost))
    rebase_frames = sum(rb["frames_by_time"] for rb in rebases)
    if rebase_frames:
        anomalies.append("%d counter rebase(s) with about %d frame(s) unrecorded by time"
                         % (len(rebases), rebase_frames))
    if time_gaps:
        anomalies.append("%d stretch(es) where more time passed than the counter step explains "
                         "(about %d frame(s) by time)"
                         % (len(time_gaps), sum(g["frames_by_time"] - g["counter_step"]
                                                for g in time_gaps)))
    if non_positive:
        anomalies.append("%d non-positive counter delta(s)" % non_positive)
    if tick_non_positive:
        anomalies.append("%d non-positive tick delta(s)" % tick_non_positive)
    if torn:
        anomalies.append("%d torn record(s)" % torn)
    if dropped:
        anomalies.append("%d record(s) with DROP_BEFORE" % dropped)

    return {
        "header": header,
        "section_names": [name for bit, name in SECT_NAMES if flags & bit],
        "records": {
            "count": count,
            "trailing_bytes": trailing,
            "frame_index_gaps": fi_gaps,
            "counter": {"delta1": delta1, "gaps": gaps, "frames_lost": frames_lost,
                        "non_positive": non_positive, "rebases": rebases,
                        "time_gaps": time_gaps},
            "torn": torn,
            "drop_before": dropped,
            "tick_non_positive": tick_non_positive,
            "period_ms": period,
        },
        "sources": {"note": source_note, "list": sources},
        "anomalies": anomalies,
        "status": "anomalies" if anomalies else "clean",
    }


def analyse_sources(data, header, recs):
    """Per-source enable counts + first/last gain matrices."""
    flags = header["section_flags"]
    st_off = section_offset(flags, SECT_SOURCE_STATUS)
    cfg_off = section_offset(flags, SECT_SOURCE_CONFIG)
    rbytes = header["record_bytes"]
    n_sources = header["num_sources"]
    stride_s = header["source_status_stride"] or 12
    stride_c = header["source_config_stride"] or 192

    if st_off is None:
        return ([{"index": s, "enabled_records": None} for s in range(n_sources)],
                "SourceStatus section absent — enable counts unavailable")
    # Clamp to what the fixed section sizes can actually index, so a corrupt
    # num_sources cannot make us read past a record.
    n_scan = min(n_sources, SOURCE_STATUS_BYTES // stride_s)
    n_gain = min(n_scan, SOURCE_CONFIG_BYTES // stride_c) if cfg_off is not None else 0
    note = STATUS_ENABLE_NOTE
    if n_scan < n_sources:
        note += "; num_sources %d clamped to %d (section too small)" % (n_sources, n_scan)
    if cfg_off is None:
        note += "; SourceConfig section absent — gains unavailable"

    sources = []
    for s in range(n_sources):
        enabled = 0
        first_bytes = {}
        gain_first = None
        gain_last = None
        for i, (_fi, _c, _p, _st, _t) in enumerate(recs):
            base = HEADER_BYTES + i * rbytes
            b = data[base + st_off + s * stride_s]
            if not b:
                continue
            enabled += 1
            first_bytes[b] = first_bytes.get(b, 0) + 1
            if s < n_gain:
                matrix = struct.unpack_from("<%df" % GAIN_COUNT, data,
                                            base + cfg_off + s * stride_c + GAIN_OFF)
                if gain_first is None:
                    gain_first = list(matrix)
                gain_last = list(matrix)
        entry = {"index": s, "enabled_records": enabled, "first_bytes": first_bytes}
        if enabled and gain_first is not None:
            entry["gain_first"] = gain_first
            entry["gain_last"] = gain_last
        sources.append(entry)
    return sources, note


def fmt_matrix(m):
    rows = [m[i * 4:(i + 1) * 4] for i in range(3)]
    return ["[ %s ]" % "  ".join("%+.6f" % v for v in row) for row in rows]


# --- Decoded events ----------------------------------------------------------
#
# A SourceConfiguration slot is a DELTA, not a state. The game sets a bit in the
# slot's dirty word for each field it wrote this frame; every other field in the
# slot is whatever that bank last held (the two banks alternate, so a raw slot
# flips between two unrelated stale images from frame to frame). Found on the
# first console captures, 2026-11-26. Read a field only in a record whose dirty
# word marks it: that is what the DSP does, and what a replay must do.
#
# Bit names follow the DSP protocol's SourceConfiguration dirty word. Only
# enable (16), rate (18), gain0/1/2 (25-27) and embedded_buffer (30) are
# documented in tools/dsp-oracle/src/shared_mem.h, and only those are decoded
# into fields below. The other names are the protocol's own, kept as labels so
# an event line says what else the game touched; nothing is read for them.
DIRTY_BITS = (
    (0, "format"), (1, "mono_stereo"), (2, "adpcm_coef"), (3, "partial_buffer"),
    (4, "partial_reset"), (16, "enable"), (17, "interpolation"), (18, "rate"),
    (19, "buffer_queue"), (20, "loop"), (21, "play_position"),
    (22, "filters_enabled"), (23, "simple_filter"), (24, "biquad"),
    (25, "gain0"), (26, "gain1"), (27, "gain2"), (28, "sync"), (29, "reset"),
    (30, "embedded_buffer"),
)
RATE_OFF = 0x34      # float_le rate multiplier
ENABLE_OFF = 0xA0    # u8
BUF_ADDR_OFF = 0xAC  # u32, the DSP's two-word order: high 16 bits first
BUF_LEN_OFF = 0xB0   # u32, same order; length in samples


def u32_dsp(data, off):
    hi, lo = struct.unpack_from("<HH", data, off)
    return (hi << 16) | lo


def decode_events(data, header, source=None):
    """Yield one dict per (record, source) whose dirty word is nonzero, holding
    only the fields that record marks dirty."""
    flags = header["section_flags"]
    cfg_off = section_offset(flags, SECT_SOURCE_CONFIG)
    if cfg_off is None:
        return
    rb = header["record_bytes"]
    stride = header["source_config_stride"]
    count = (len(data) - header["header_bytes"]) // rb
    tick0 = None
    for i in range(count):
        base = header["header_bytes"] + i * rb
        tick = struct.unpack_from("<Q", data, base + 8)[0]
        if tick0 is None:
            tick0 = tick
        for s in range(header["num_sources"]):
            if source is not None and s != source:
                continue
            slot = base + cfg_off + s * stride
            dirty = struct.unpack_from("<I", data, slot)[0]
            if not dirty:
                continue
            ev = {"record": i, "t": (tick - tick0) / TICK_RATE, "source": s,
                  "dirty": dirty,
                  "fields": [n for b, n in DIRTY_BITS if dirty >> b & 1]}
            if dirty >> 16 & 1:
                ev["enable"] = data[slot + ENABLE_OFF]
            if dirty >> 18 & 1:
                ev["rate"] = struct.unpack_from("<f", data, slot + RATE_OFF)[0]
            for mixer, bit in ((0, 25), (1, 26), (2, 27)):
                if dirty >> bit & 1:
                    ev["gain%d" % mixer] = list(struct.unpack_from(
                        "<4f", data, slot + GAIN_OFF + mixer * 16))
            if dirty >> 30 & 1:
                ev["buffer_addr"] = u32_dsp(data, slot + BUF_ADDR_OFF)
                ev["buffer_samples"] = u32_dsp(data, slot + BUF_LEN_OFF)
            yield ev


def print_events(data, header, source=None):
    n = 0
    for ev in decode_events(data, header, source):
        parts = ["%9.3f s" % ev["t"], "src %2d" % ev["source"]]
        if "buffer_addr" in ev:
            parts.append("buffer 0x%08x %d samples"
                         % (ev["buffer_addr"], ev["buffer_samples"]))
        if "enable" in ev:
            parts.append("enable=%d" % ev["enable"])
        if "rate" in ev:
            parts.append("rate=%.6f" % ev["rate"])
        for mixer in (0, 1, 2):
            g = ev.get("gain%d" % mixer)
            if g is not None and (mixer == 0 or any(g)):
                parts.append("gain%d=[%s]" % (mixer, " ".join("%.5f" % x for x in g)))
        parts.append("(" + "+".join(ev["fields"]) + ")")
        print("  ".join(parts))
        n += 1
    print("%d event(s)" % n)


def print_report(rep):
    h = rep["header"]
    print("header:")
    print("  magic: %s" % h["magic"])
    print("  format_version: %d" % h["format_version"])
    print("  header_bytes: %d" % h["header_bytes"])
    print("  record_bytes: %d" % h["record_bytes"])
    print("  title_id: 0x%016x" % h["title_id"])
    print("  firmware_sha_prefix: 0x%08x" % h["firmware_sha_prefix"])
    print("  native_sample_rate: %d" % h["native_sample_rate"])
    print("  samples_per_frame: %d" % h["samples_per_frame"])
    print("  source_config_stride: %d" % h["source_config_stride"])
    print("  num_sources: %d" % h["num_sources"])
    print("  dsp_config_bytes: %d" % h["dsp_config_bytes"])
    print("  source_status_stride: %d" % h["source_status_stride"])
    print("  section_flags: 0x%04x (%s)"
          % (h["section_flags"], "|".join(rep["section_names"]) or "none"))
    print("  start_tick: %d" % h["start_tick"])
    print("  tap_version: %d" % h["tap_version"])

    r = rep["records"]
    print("records: count=%d trailing_bytes=%d" % (r["count"], r["trailing_bytes"]))
    if r["frame_index_gaps"]:
        print("  frame_index: GAPS (record, prev, next): %s" % r["frame_index_gaps"])
    else:
        print("  frame_index: continuous (steps by 1)")
    c = r["counter"]
    print("  counter deltas: delta1=%d gaps=%d frames_lost=%d non_positive=%d"
          % (c["delta1"], c["gaps"], c["frames_lost"], c["non_positive"]))
    for rb in c["rebases"]:
        print("  counter rebase at record %d: %d -> %d across %.1f ms"
              " (about %d frame(s) unrecorded by time; not counted as lost)"
              % (rb["record"], rb["prev"], rb["next"], rb["dt_ms"], rb["frames_by_time"]))
    print("  torn=%d drop_before=%d" % (r["torn"], r["drop_before"]))
    if r["period_ms"]:
        p = r["period_ms"]
        print("  period_ms: min=%.3f median=%.3f max=%.3f"
              % (p["min"], p["median"], p["max"]))
        print("  expected period: %.3f ms (160/32728 s)" % p["expected"])
    else:
        print("  period_ms: n/a (<2 records)")

    print("sources (%s):" % rep["sources"]["note"])
    for s in rep["sources"]["list"]:
        line = "  source %2d: enabled_records=%s" % (s["index"], s["enabled_records"])
        if s.get("first_bytes"):
            line += " first_bytes=%s" % dict(sorted(s["first_bytes"].items()))
        print(line)
        if "gain_first" in s:
            print("    RAW slot gain at the first enabled record (f32[3][4] @ slot+0x04;"
                  " not dirty-decoded, see --events):")
            for row in fmt_matrix(s["gain_first"]):
                print("      %s" % row)
            print("    RAW slot gain at the last enabled record:")
            for row in fmt_matrix(s["gain_last"]):
                print("      %s" % row)

    log = rep.get("log")
    if log is not None:
        print("log:")
        if log.get("note"):
            print("  %s" % log["note"])
        for line in log.get("lines", []):
            print("  %s" % line)
        if log.get("records_reported") is not None:
            verdict = "OK" if log["match"] else "MISMATCH"
            print("  records check: log records=%s dump records=%d -> %s"
                  % (log["records_reported"], log["records_in_dump"], verdict))

    if rep["anomalies"]:
        print("status: anomalies")
        for a in rep["anomalies"]:
            print("  ! %s" % a)
    else:
        print("status: clean")


def read_log_relevant(path):
    """The log's `probe ...` and `capture stop ...` lines, verbatim."""
    lines = []
    with open(path, "r", errors="replace") as f:
        for raw in f:
            line = raw.rstrip("\r\n")
            toks = line.split()
            if len(toks) >= 2 and toks[1] == "probe":
                lines.append(line)
            elif len(toks) >= 3 and toks[1] == "capture" and toks[2] == "stop":
                lines.append(line)
    return lines


def attach_log(rep, log_path):
    try:
        lines = read_log_relevant(log_path)
    except OSError as e:
        rep["log"] = {"lines": [], "note": "cannot read %s: %s" % (log_path, e),
                      "records_reported": None, "records_in_dump": rep["records"]["count"],
                      "match": None}
        return
    reported = None
    reason = None
    for line in lines:
        toks = line.split()
        if len(toks) >= 3 and toks[1] == "capture" and toks[2] == "stop":
            for tok in toks[3:]:
                if tok.startswith("records="):
                    try:
                        reported = int(tok[8:])
                    except ValueError:
                        pass
                elif tok.startswith("reason="):
                    reason = tok[7:]
    count = rep["records"]["count"]
    # A capture abandoned on a title exit (reason=title) logs what had been
    # handed to the file; the unflushed end of that may not have reached the
    # card, so fewer records in the dump is expected. More never is.
    abandoned = reason == "title"
    match = None
    if reported is not None:
        match = (count <= reported) if abandoned else (reported == count)
    rep["log"] = {"lines": lines, "records_reported": reported,
                  "records_in_dump": count, "stop_reason": reason, "match": match}
    if match is False:
        rep["anomalies"].append("log records=%d %s dump records=%d" % (
            reported, "<" if abandoned else "!=", count))
        rep["status"] = "anomalies"


# --- selftest ----------------------------------------------------------------

def build_selftest_dump():
    """Header + 50 records: one counter gap, one torn record, source 5 enabled
    (records 10..19) with a known gain matrix (A for 10..14, B for 15..19)."""
    n = 50
    flags = SECT_SOURCE_CONFIG | SECT_DSP_CONFIG | SECT_SOURCE_STATUS
    rb = record_bytes_for_flags(flags)
    cfg_off = section_offset(flags, SECT_SOURCE_CONFIG)
    st_off = section_offset(flags, SECT_SOURCE_STATUS)
    frame_ticks = round(TICK_RATE * 160 / 32728)
    gain_a = [0.70710678, 0.0, 0.0, 0.0,
              0.70710678, 0.0, 0.0, 0.0,
              0.0, 0.0, 0.0, 0.0]
    gain_b = [0.5, 0.5, 0.0, 0.0,
              0.5, 0.5, 0.0, 0.0,
              0.0, 0.0, 1.0, 0.0]

    hdr = bytearray(HEADER_BYTES)
    hdr[0:8] = MAGIC
    struct.pack_into("<H", hdr, H["format_version"][0], FORMAT_VERSION)
    struct.pack_into("<H", hdr, H["header_bytes"][0], HEADER_BYTES)
    struct.pack_into("<I", hdr, H["record_bytes"][0], rb)
    struct.pack_into("<Q", hdr, H["title_id"][0], 0x0004001000021800)
    struct.pack_into("<I", hdr, H["firmware_sha_prefix"][0], 0x944B40B5)
    struct.pack_into("<I", hdr, H["native_sample_rate"][0], 32728)
    struct.pack_into("<H", hdr, H["samples_per_frame"][0], 160)
    struct.pack_into("<H", hdr, H["source_config_stride"][0], 192)
    struct.pack_into("<H", hdr, H["num_sources"][0], 24)
    struct.pack_into("<H", hdr, H["dsp_config_bytes"][0], 196)
    struct.pack_into("<H", hdr, H["source_status_stride"][0], 12)
    struct.pack_into("<H", hdr, H["section_flags"][0], flags)
    struct.pack_into("<Q", hdr, H["start_tick"][0], 1_000_000)
    struct.pack_into("<I", hdr, H["tap_version"][0], 0)

    out = bytearray(hdr)
    for i in range(n):
        counter = 1000 + i + (1 if i >= 30 else 0)  # gap between records 29/30
        status = REC_TORN if i == 17 else 0
        rec = bytearray(rb)
        struct.pack_into("<IHBBQ", rec, 0, i, counter, i & 1, status,
                         1_000_000 + i * frame_ticks)
        if 10 <= i < 20:
            rec[st_off + 5 * 12] = 1  # source 5 enabled (first byte of entry 5)
            struct.pack_into("<12f", rec, cfg_off + 5 * 192 + GAIN_OFF,
                             *(gain_a if i < 15 else gain_b))
        out += rec

    expected = {
        "record_bytes": rb,
        "count": n,
        "trailing_bytes": 0,
        "frame_index_gaps": 0,
        "delta1": n - 2,        # 49 pairs, one of which is the gap
        "gaps": 1,
        "frames_lost": 1,
        "non_positive": 0,
        "torn": 1,
        "drop_before": 0,
        "source5_enabled": 10,
        "source5_first_bytes": {1: 10},
        "gain_first": gain_a,
        "gain_last": gain_b,
        "period_ms": frame_ticks / TICK_RATE * 1000.0,
        "status": "anomalies",  # the gap + torn record are anomalies by design
    }
    return bytes(out), expected


def approx_list(a, b, eps=1e-5):
    return len(a) == len(b) and all(abs(x - y) <= eps for x, y in zip(a, b))


def selftest():
    data, want = build_selftest_dump()
    try:
        rep = parse_dump(data)
    except DumpError as e:
        print("selftest FAIL: parser rejected the generated dump: %s" % e)
        return 1

    r = rep["records"]
    c = r["counter"]
    src = rep["sources"]["list"]
    checks = [
        ("record_bytes", rep["header"]["record_bytes"], want["record_bytes"]),
        ("count", r["count"], want["count"]),
        ("trailing_bytes", r["trailing_bytes"], want["trailing_bytes"]),
        ("frame_index_gaps", len(r["frame_index_gaps"]), want["frame_index_gaps"]),
        ("delta1", c["delta1"], want["delta1"]),
        ("gaps", c["gaps"], want["gaps"]),
        ("frames_lost", c["frames_lost"], want["frames_lost"]),
        ("non_positive", c["non_positive"], want["non_positive"]),
        ("torn", r["torn"], want["torn"]),
        ("drop_before", r["drop_before"], want["drop_before"]),
        ("period_ms.max", r["period_ms"]["max"], want["period_ms"]),
        ("period_ms.min", r["period_ms"]["min"], want["period_ms"]),
        ("source5_enabled", src[5]["enabled_records"], want["source5_enabled"]),
        ("source5_first_bytes", dict(sorted(src[5]["first_bytes"].items())),
         want["source5_first_bytes"]),
        ("status", rep["status"], want["status"]),
    ]
    for name, got, want_v in checks:
        if got != want_v:
            print("selftest FAIL: %s: got %r, want %r" % (name, got, want_v))
            return 1
    for s in range(24):
        if s != 5 and src[s]["enabled_records"] != 0:
            print("selftest FAIL: source %d enabled_records: got %r, want 0"
                  % (s, src[s]["enabled_records"]))
            return 1
    if not approx_list(src[5]["gain_first"], want["gain_first"]):
        print("selftest FAIL: gain_first: got %r, want %r"
              % (src[5]["gain_first"], want["gain_first"]))
        return 1
    if not approx_list(src[5]["gain_last"], want["gain_last"]):
        print("selftest FAIL: gain_last: got %r, want %r"
              % (src[5]["gain_last"], want["gain_last"]))
        return 1

    # Refusal paths must exit-2 with a one-line reason.
    for label, bad in (("bad magic", b"XSPTAP01" + data[8:]),
                       ("short file", data[:100]),
                       ("bad version", data[:8] + b"\x02\x00" + data[10:]),
                       ("record_bytes/flags mismatch",
                        data[:12] + struct.pack("<I", 1234) + data[16:])):
        try:
            parse_dump(bad)
        except DumpError:
            continue
        print("selftest FAIL: %s was not refused" % label)
        return 1

    print("selftest ok")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Validate and summarise a dsp-tap dump.")
    ap.add_argument("dump", nargs="?", help="path to the dsptap.bin dump")
    ap.add_argument("--log", help="path to the plugin's dsptap.log")
    ap.add_argument("--json", action="store_true",
                    help="print the same facts as one JSON object")
    ap.add_argument("--selftest", action="store_true",
                    help="build a dump in memory and check every reported figure")
    ap.add_argument("--events", action="store_true",
                    help="print the decoded voice events (dirty fields only) instead "
                         "of the summary")
    ap.add_argument("--source", type=int,
                    help="with --events, only this source index")
    args = ap.parse_args(argv)

    if args.selftest:
        return selftest()

    if not args.dump:
        print("error: a dump path is required (or --selftest)", file=sys.stderr)
        return 2
    try:
        with open(args.dump, "rb") as f:
            data = f.read()
    except OSError as e:
        print("error: cannot read %s: %s" % (args.dump, e), file=sys.stderr)
        return 2

    try:
        rep = parse_dump(data)
    except DumpError as e:
        print("error: %s" % e, file=sys.stderr)
        return 2

    if args.log:
        attach_log(rep, args.log)

    if args.events:
        print_events(data, rep["header"], args.source)
        return 1 if rep["anomalies"] else 0

    if args.json:
        print(json.dumps(rep, indent=2))
    else:
        print_report(rep)

    return 1 if rep["anomalies"] else 0


if __name__ == "__main__":
    sys.exit(main())
