#!/usr/bin/env python3
"""Compare what caesar-play predicts for a sequence with what the console did.

    tap_compare.py TRACE.tsv CAPTURE.dsptap [--pilot N] [--tol-ms MS]
                   [--pass-seconds S] [--out FILE]

TRACE.tsv is `caesar-play --trace` for one sequence (one pass). CAPTURE.dsptap
is a DSP-tap dump of the console playing it (tools/dsp-tap). The tap records
what every DSP voice was told each audio frame, so a note on the console is a
voice start (a buffer queued with enable=1) and its end is the frame the voice
was disabled or its gains went to zero.

The two clocks are aligned on the pilot: trace row --pilot (default 0, the
first note) and the first captured voice start. Every later trace note is then
paired with the captured start nearest its predicted time, within --tol-ms
(default 60). For each pair the report gives:

  onset   captured minus predicted start, ms
  gate    captured and predicted time at full level, ms: start to the frame
          before the voice's gain first fell (or to its end when it was cut)
  tail    what followed the gate: its length in ms and its slope in dB per
          audio frame, beside the slope the trace row's release byte gives
          under the player's law. A release is told from a stop, and the
          release rate is measured. A level that falls while the gate is
          still open is the decay phase, and is compared with the decay byte.
  rate    captured DSP rate at the start against the predicted one: the
          `speed` column, moved to the portamento origin, times the wave's
          sample rate over 32728
  gain    captured lane 0/1 gains at the start against the pan and velocity
          laws (lane0 = T[(p+1)*128], lane1 = T[(1-p)*128], T[i] = sqrt(1 -
          i/256), p = (pan-64)/63, both times (vel/127)^2); only meaningful
          when every volume byte in the trace row is 127, which the row says

A voice the console started with all gains at zero is reported as a SILENT
start: the note was released in the frame it began. A voice whose gain RISES
after its start (a slow attack) has no gate here; its first levels are listed
under "rising start" beside the levels the player's envelope gives for that
attack byte. The envelope constants (step, floor, attack table) are read from
src/play/Dsp.cpp, so the comparison is with the player as it is now.

The report also lists predicted notes with no captured start at all and
captured starts no prediction claims. Captured starts after one predicted pass
are the sequence looping; they are counted, not listed.

Reads the capture through dsptap_inspect.py (tools/dsp-tap), so the dirty-word
rule lives in one place. Standard library only.
"""

import argparse
import csv
import math
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
INSPECT = HERE.parent / "dsp-tap" / "dsptap_inspect.py"

EVENT_RE = re.compile(r"^\s*([0-9.]+) s\s+src\s+(\d+)\s+(.*)$")
GAIN_RE = re.compile(r"gain0=\[([-0-9. ]+)\]")
RATE_RE = re.compile(r"rate=([0-9.]+)")
FRAME_MS = 160.0 / 32728.0 * 1000.0
INSTANT = float("inf")


def pan_table(i):
    i = max(0, min(256, i))
    return math.sqrt(1.0 - i / 256.0)


def predicted_lanes(pan, vel):
    p = (pan - 64) / 63.0
    amp = (vel / 127.0) ** 2
    return (amp * pan_table(int((p + 1.0) * 128.0 + 0.5)),
            amp * pan_table(int((1.0 - p) * 128.0 + 0.5)))


DSP_CPP = HERE.parent.parent / "src" / "play" / "Dsp.cpp"


def player_envelope_law():
    """The player's envelope constants, read from src/play/Dsp.cpp so this tool
    compares the console with the law the player has today, not a copy of it."""
    text = DSP_CPP.read_text(encoding="utf-8", errors="replace")
    ms = int(re.search(r"kEnvMsPerUpdate\s*=\s*(\d+)", text).group(1))
    floor = float(re.search(r"kEnvFloor\s*=\s*(-?[0-9.]+)f", text).group(1))
    body = re.search(r"attackTable\[128\]\s*=\s*\{(.*?)\};", text, re.S).group(1)
    table = [float(x) for x in re.findall(r"[0-9]+\.[0-9]+(?:e-?[0-9]+)?", body)]
    if len(table) != 128:
        raise SystemExit("attackTable in %s parsed to %d entries, not 128" % (DSP_CPP, len(table)))
    return ms, floor, table


ENV_MS, ENV_FLOOR, ATTACK_TABLE = player_envelope_law()


def model_release_db_per_frame(byte):
    """The player's decay/release law (calcRelease x the envelope step), per audio frame."""
    if byte == 127:
        return INSTANT
    if byte == 126:
        per_ms = 24.0
    elif byte < 50:
        per_ms = (byte * 2 + 1) / 128.0 / 5.0
    else:
        per_ms = 60.0 / (126 - byte) / 5.0
    return per_ms * ENV_MS / 10.0        # envelope units are tenths of a dB


def model_attack_levels(byte, final, count):
    """The first `count` levels of an attack: the value starts at the floor, is
    multiplied once per envelope millisecond, and is truncated to a whole
    tenth of a dB when it becomes a gain."""
    mul = ATTACK_TABLE[byte & 0x7F]
    value, out = ENV_FLOOR, []
    for _ in range(count):
        for _ in range(ENV_MS):
            value *= mul
            if value > -1.0 / 32.0:
                value = 0.0
                break
        out.append(final * 10.0 ** (math.trunc(value) / 200.0))
    return out


def read_trace(path):
    rows = []
    with open(path, encoding="utf-8", newline="") as f:
        lines = [ln for ln in f if not ln.startswith("#") and ln.strip()]
    for r in csv.DictReader(lines, delimiter="\t"):
        if r.get("status") != "fired":
            continue
        rows.append({
            "t": float(r["t_s"]), "gate": float(r["gate_s"]), "track": int(r["track"]),
            "key": int(r["key"]), "vel": int(r["vel"]), "pan": int(r["trk_pan"]),
            "speed": float(r["speed"]), "rel": int(r["rel"]), "atk": int(r["atk"]),
            "dec": int(r["dec"]), "sus": int(r["sus"]),
            # What the DSP is told at the start: the note's pitch ratio, moved
            # to its portamento origin, on a wave of this sample rate.
            "dsp_rate": float(r["speed"]) * 2.0 ** (float(r["porta_semis"]) / 12.0)
                        * float(r["wave_rate"]) / 32728.0,
            "flat_volume": all(r[k] == "127" for k in ("zone_vol", "seq_vol", "trk_vol", "trk_expr"))
                           and r["zone_pan"] == "64",
        })
    return rows


def read_capture(path):
    """Voice notes from the capture: one dict per voice start, any source."""
    out = subprocess.run([sys.executable, str(INSPECT), str(path), "--events"],
                         capture_output=True, text=True, errors="replace")
    # dsptap_inspect exits non-zero for a capture with lost frames too; that is
    # a capture to read with care, not one to refuse. Only no events at all is fatal.
    if not any(EVENT_RE.match(line) for line in out.stdout.splitlines()):
        raise SystemExit("dsptap_inspect gave no events:\n" + out.stdout[-2000:] + out.stderr[-2000:])
    if out.returncode != 0:
        sys.stderr.write("note: dsptap_inspect reports anomalies in this capture (exit %d); "
                         "run it without --events for the list\n" % out.returncode)
    notes, open_by_src = [], {}
    for line in out.stdout.splitlines():
        m = EVENT_RE.match(line)
        if not m:
            continue
        t, src, rest = float(m.group(1)), int(m.group(2)), m.group(3)
        gain = GAIN_RE.search(rest)
        lanes = tuple(float(x) for x in gain.group(1).split()) if gain else None
        if "buffer " in rest and "enable=1" in rest:
            rate = RATE_RE.search(rest)
            note = {"t": t, "src": src, "end": None, "lanes": lanes, "levels": [], "rates": [],
                    "rate": float(rate.group(1)) if rate else None}
            cur = open_by_src.get(src)
            if cur is not None and cur["end"] is None:
                cur["end"] = t          # restarted before it was closed
            open_by_src[src] = note
            notes.append(note)
            continue
        cur = open_by_src.get(src)
        if cur is None or cur["end"] is not None:
            continue
        rate = RATE_RE.search(rest)
        if rate:
            cur["rates"].append((t, float(rate.group(1))))
        if "enable=0" in rest or (lanes is not None and not any(lanes)):
            cur["end"] = t
        elif lanes is not None:
            cur["levels"].append((t, max(lanes)))
    return notes


def shape(note):
    """(gate_ms, tail_ms, tail_db_per_frame, rising) of a captured note."""
    if note["end"] is None or note["lanes"] is None:
        return None, None, None, False
    start_level = max(note["lanes"])
    total = (note["end"] - note["t"]) * 1000.0
    if start_level <= 0.0 and not note["levels"]:
        return 0.0, 0.0, None, False
    peak = max([start_level] + [lv for _, lv in note["levels"]])
    if peak > start_level * 1.001:
        return None, None, None, True            # a slow attack: no gate to read here
    falling = [(t, lv) for t, lv in note["levels"] if lv < start_level * 0.999]
    if not falling:
        return total, 0.0, None, False
    # The gate ended one frame before the first lower level was written.
    gate = (falling[0][0] - note["t"]) * 1000.0 - FRAME_MS
    # Slope over the first run of strictly falling levels (at most 40 frames),
    # so a decay that lands on its sustain level is not averaged with the
    # plateau after it.
    run = [falling[0]]
    for t, lv in falling[1:41]:
        if lv <= 0.0 or lv >= run[-1][1]:
            break
        run.append((t, lv))
    slope = None
    if len(run) >= 3:
        frames = (run[-1][0] - run[0][0]) * 1000.0 / FRAME_MS
        if frames >= 1.0:
            slope = 20.0 * math.log10(run[-1][1] / run[0][1]) / round(frames)
    return gate, total - gate, slope, False


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("trace")
    ap.add_argument("capture")
    ap.add_argument("--pilot", type=int, default=0, help="trace row the first captured start is aligned to")
    ap.add_argument("--tol-ms", type=float, default=60.0)
    ap.add_argument("--pass-seconds", type=float, default=None,
                    help="length of one pass; captured starts later than this are the loop "
                         "(default: the end of the last predicted note, which a length-0 "
                         "note can push past the real loop point)")
    ap.add_argument("--out")
    args = ap.parse_args(argv)

    trace = read_trace(args.trace)
    cap = read_capture(args.capture)
    if not trace or not cap:
        raise SystemExit("nothing to compare: %d predicted notes, %d captured starts" % (len(trace), len(cap)))

    shift = cap[0]["t"] - trace[args.pilot]["t"]     # capture clock minus trace clock
    pass_end = args.pass_seconds - 0.5 if args.pass_seconds else max(r["t"] + r["gate"] for r in trace)
    lines = []
    say = lines.append
    say("predicted notes: %d   captured voice starts: %d   clock shift: %.3f s" % (len(trace), len(cap), shift))
    say("")
    say("%4s %3s %8s %4s %4s | %8s %8s %8s | %8s %9s %9s | %8s %8s | %-17s %-17s" % (
        "row", "trk", "t_pred", "key", "pan", "onset_ms", "gate_cap", "gate_prd",
        "tail_ms", "dB/frame", "model", "rate_cap", "rate_prd", "gain_cap", "gain_pred"))

    used = set()
    absent, onsets, gain_err, rate_err, zero_starts, gate_err, slopes, rising = [], [], [], [], [], [], [], []
    for i, r in enumerate(trace):
        want = r["t"] + shift
        best, best_d = None, None
        for j, c in enumerate(cap):
            if j in used:
                continue
            d = (c["t"] - want) * 1000.0
            if abs(d) <= args.tol_ms and (best_d is None or abs(d) < abs(best_d)):
                best, best_d = j, d
        if best is None:
            absent.append(i)
            say("%4d %3d %8.3f %4d %4d | %8s %8s %8.1f | %8s %9s %9s | %8s %8.6f | %-17s" % (
                i, r["track"], r["t"], r["key"], r["pan"], "-", "ABSENT", r["gate"] * 1000.0,
                "-", "-", "-", "-", r["dsp_rate"], "-"))
            continue
        used.add(best)
        c = cap[best]
        onsets.append(best_d)
        gate, tail, slope, rises = shape(c)
        zero_start = c["lanes"] is not None and not any(c["lanes"]) and not rises
        pred = predicted_lanes(r["pan"], r["vel"]) if r["flat_volume"] else None
        if c["lanes"] is None:
            gain_cap = "-"
        elif zero_start:
            gain_cap = "SILENT start"
        elif rises:
            gain_cap = "rising"
        else:
            gain_cap = "%.5f %.5f" % c["lanes"][:2]
        gain_pred = "(volume not flat)" if pred is None else "%.5f %.5f" % pred
        if zero_start:
            zero_starts.append(i)
        elif rises:
            rising.append((i, r, c))
        elif pred is not None and c["lanes"] is not None:
            gain_err.append(max(abs(c["lanes"][0] - pred[0]), abs(c["lanes"][1] - pred[1])))
        if c["rate"] is not None:
            rate_err.append(abs(c["rate"] - r["dsp_rate"]))
        if gate is not None and not zero_start:
            gate_err.append((gate - r["gate"] * 1000.0, i))
        # A level that falls while the gate is still open is the decay phase.
        decaying = r["sus"] != 127 and gate is not None and gate < r["gate"] * 1000.0 - 2.0 * FRAME_MS
        byte = r["dec"] if decaying else r["rel"]
        model = model_release_db_per_frame(byte)
        if slope is not None:
            slopes.append(("decay" if decaying else "release", byte, slope, model))
        say("%4d %3d %8.3f %4d %4d | %+8.1f %8s %8.1f | %8s %9s %9s | %8s %8.6f | %-17s %-17s" % (
            i, r["track"], r["t"], r["key"], r["pan"], best_d,
            "-" if gate is None else "%.1f" % gate, r["gate"] * 1000.0,
            "-" if tail is None else "%.1f" % tail,
            "-" if slope is None else "%.4f" % slope,
            "cut" if model == INSTANT else "%.4f" % -model,
            "-" if c["rate"] is None else "%.6f" % c["rate"], r["dsp_rate"], gain_cap, gain_pred))

    extra = [(j, c) for j, c in enumerate(cap) if j not in used]
    in_pass = [(j, c) for j, c in extra if c["t"] - shift <= pass_end + 0.5]
    looped = len(extra) - len(in_pass)
    say("")
    say("paired: %d of %d predicted" % (len(onsets), len(trace)))
    if onsets:
        say("onset error: mean %+.2f ms, worst %+.2f ms (one audio frame is %.2f ms)" % (
            sum(onsets) / len(onsets), max(onsets, key=abs), FRAME_MS))
    if gate_err:
        worst = max(gate_err, key=lambda e: abs(e[0]))
        say("gate error: worst %+.1f ms (row %d); %d of %d within one frame" % (
            worst[0], worst[1], sum(1 for e in gate_err if abs(e[0]) <= FRAME_MS + 0.5), len(gate_err)))
    if gain_err:
        say("gain error: worst %.5f over %d notes with flat volume" % (max(gain_err), len(gain_err)))
    if rate_err:
        say("rate error at the start: worst %.6f" % max(rate_err))
    if zero_starts:
        say("started silent on the console (released in the frame they began): rows %s" % (
            ", ".join(str(i) for i in zero_starts)))
    for phase, byte in sorted(set((s[0], s[1]) for s in slopes)):
        got = [s[2] for s in slopes if (s[0], s[1]) == (phase, byte)]
        model = [s[3] for s in slopes if (s[0], s[1]) == (phase, byte)][0]
        say("%s byte %d: captured %.4f dB/frame (mean of %d), player's law %s" % (
            phase, byte, sum(got) / len(got), len(got), "cut" if model == INSTANT else "%.4f" % -model))
    for i, r, c in rising:
        got = [max(c["lanes"])] + [lv for _, lv in c["levels"][:11]]
        final = max(lv for _, lv in c["levels"])
        want = model_attack_levels(r["atk"], final, len(got))
        say("rising start, row %d (attack byte %d), levels by frame:" % (i, r["atk"]))
        say("    console  %s" % " ".join("%.5f" % lv for lv in got))
        say("    player   %s" % " ".join("%.5f" % lv for lv in want))
        say("    worst difference %.5f of a final level %.5f" % (
            max(abs(a - b) for a, b in zip(got, want)), final))
    say("predicted but absent on the console: %d%s" % (
        len(absent), "" if not absent else " (rows %s)" % ", ".join(str(i) for i in absent)))
    say("captured within the pass but not predicted: %d" % len(in_pass))
    for j, c in in_pass:
        length = "open" if c["end"] is None else "%.1f ms" % ((c["end"] - c["t"]) * 1000.0)
        say("  at %.3f s (trace clock), source %d, length %s, rate %s, gain %s" % (
            c["t"] - shift, c["src"], length, c["rate"],
            "-" if c["lanes"] is None else "%.5f %.5f" % c["lanes"][:2]))
    say("captured after the predicted pass (the sequence looping): %d" % looped)

    text = "\n".join(lines) + "\n"
    sys.stdout.write(text)
    if args.out:
        Path(args.out).write_text(text, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
