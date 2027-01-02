#!/usr/bin/env python3
"""Read-only G2 phase-I8 and VIDEO0 diagnostics. Never starts a receiver."""
import argparse
import json
import re
import subprocess
import sys
import time
from pathlib import Path

STATUS = "/tmp/tinkerglass-analog/analog.status"
DISPLAY = "/data/tinkerglass/run/analog/g2-video0.log"
RX = "epoch status_mono_ms freq_mhz fields published vsync locked lock_duty_pct color rows".split()
VIDEO = "epoch mono_ms pushed field fields_done fields_incomplete last_rc fail".split()


def parse(text):
    status, sep, log = text.partition("---VIDEO0---")
    if not sep:
        raise ValueError("missing status or display log")
    pairs = [s.split("=", 1) for s in status.splitlines() if "=" in s]
    raw = dict(pairs)
    if len(pairs) != len(raw) or raw.get("mode") != "ANALOG" or raw.get("die") != "pigeon":
        raise ValueError("unexpected receiver status")
    if raw.get("std") not in ("ntsc", "pal", "auto") or not re.fullmatch(r"[0-9]+[.][0-9]", raw.get("mbps", "")):
        raise ValueError("invalid format or input rate")
    row = {k: int(raw[k]) for k in RX}
    if (not row["epoch"] or any(not 0 <= n <= 0xffffffff for n in row.values())
            or max(row["locked"], row["color"]) > 1 or row["lock_duty_pct"] > 100):
        raise ValueError("invalid receiver counters")
    row.update(std=raw["std"], phase_MB_s=float(raw["mbps"]))
    if not 0 <= row["phase_MB_s"] <= 1000:
        raise ValueError("invalid phase rate")
    samples = []
    for line in log.splitlines():
        if not re.match(r"^\[g2-video0\] strip (inplace )?pushed=", line):
            continue
        values = dict(re.findall(r"\b(\w+)=(-?\d+)(?=\s|$)", line))
        if values.get("epoch") != str(row["epoch"]):
            continue
        sample = {k: int(values[k]) for k in VIDEO}
        sample["inplace"] = "strip inplace " in line
        samples.append(sample)
    return {"rx": row, "video": samples}


def diff(end, start):
    return (end - start) & 0xffffffff


def assess(records, freq, input_only=False):
    """Review one steady section. A pass describes counters only."""
    rx = []
    fresh_at = None
    for record in records:
        r = record["rx"]
        polled = record["host_ms"]
        if not r["epoch"] or r["freq_mhz"] != freq:
            return "frequency changed or wrong channel"
        if rx and r["epoch"] != rx[0]["epoch"]:
            return "receiver restarted"
        if rx and r["status_mono_ms"] == rx[-1]["status_mono_ms"]:
            if r != rx[-1]:
                return "conflicting receiver snapshots"
            if polled - fresh_at > 1600:
                return "receiver reports stopped"
            continue
        if fresh_at is not None and not 0 < polled - fresh_at <= 1800:
            return "host observation gap"
        fresh_at = polled
        rx.append(r)
    if len(rx) < 4:
        return "insufficient fresh receiver reports"
    start = rx[0]["status_mono_ms"]
    dt = diff(rx[-1]["status_mono_ms"], start)
    if any(not 500 <= diff(b["status_mono_ms"], a["status_mono_ms"]) <= 1600
           for a, b in zip(rx, rx[1:])) or dt < 2500:
        return "receiver timing discontinuity"
    if any(not 0 < r["phase_MB_s"] <= 1000 for r in rx):
        return "phase input stalled"
    if input_only:
        return "counters advancing at receiver input only, RF sync and display untested"
    if len({r["std"] for r in rx}) != 1 or rx[0]["std"] not in ("ntsc", "pal"):
        return "video standard unsettled"
    hz = 60 if rx[0]["std"] == "ntsc" else 50
    def cadence(n, ms):
        return .9 * hz * ms <= n * 1000 <= 1.1 * hz * ms
    for a, b in zip(rx, rx[1:]):
        elapsed = diff(b["status_mono_ms"], a["status_mono_ms"])
        if b["locked"] != 1 or not 95 <= b["lock_duty_pct"] <= 100 or not cadence(b["vsync"]-a["vsync"], elapsed):
            return "input flowing without sustained sync"
        if not all(cadence(b[k]-a[k], elapsed) for k in ("fields", "published")):
            return "decoded fields or canvas publication stalled"
    # Each poll includes overlapping tails. Compare only commits in this epoch and time range.
    rows = {}
    for record in records:
        for v in record["video"]:
            t = diff(v["mono_ms"], start)
            if v["epoch"] != rx[0]["epoch"] or t > dt:
                continue
            if t in rows and rows[t] != v:
                return "conflicting display reports"
            rows[t] = v
    stamps = sorted(rows)
    if (len(stamps) < 2 or stamps[-1]-stamps[0] < .6*dt or stamps[0] > 1200
            or dt-stamps[-1] > 1200):
        return "canvas advancing, insufficient matching VIDEO0 evidence"
    for x, y in zip(stamps, stamps[1:]):
        a, b = rows[x], rows[y]
        if (a["last_rc"] or b["last_rc"] or b["fail"] != a["fail"]
                or b["fields_incomplete"] != a["fields_incomplete"]):
            return "VIDEO0 failed push or incomplete field"
        advance = b["fields_done"] - a["fields_done"]
        if (a["inplace"] != b["inplace"] or not advance <= b["pushed"]-a["pushed"] <= 100
                or advance <= 0 or diff(b["field"], a["field"]) != advance):
            return "VIDEO0 discontinuity"
    if not cadence(rows[stamps[-1]]["fields_done"] - rows[stamps[0]]["fields_done"],
                   stamps[-1]-stamps[0]):
        return "VIDEO0 field rate outside expected range"
    return "counters advancing together, check optical picture and OSD separately"


def collect(args):
    # Use the same verified transport selection as the companion. No launcher, writes or radio commands.
    import g2_host
    adb = g2_host.adb_prefix(args)
    end = time.monotonic() + args.seconds
    while time.monotonic() < end:
        command = f'cat {STATUS} && echo ---VIDEO0--- && (tail -n 32 {DISPLAY} || true)'
        p = subprocess.run(adb + ["shell", command], capture_output=True, text=True, timeout=3)
        if p.returncode:
            raise ValueError("could not read receiver status")
        record = parse(p.stdout)
        record["host_ms"] = time.monotonic_ns() // 1000000
        print(json.dumps(record, separators=(",", ":")), flush=True)
        time.sleep(.45)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="action", required=True)
    read = sub.add_parser("observe", help="read an already running G2 session, output JSON lines")
    read.add_argument("--seconds", type=int, choices=range(4, 61), default=6, metavar="4..60")
    read.add_argument("--transport")
    read.add_argument("--serial")
    review = sub.add_parser("review", help="offline review of one steady interval")
    review.add_argument("file", type=Path)
    review.add_argument("--freq", type=int, default=5658)
    review.add_argument("--input-only", action="store_true", help="VTX-off transport check, ignores sync and display")
    args = ap.parse_args()
    try:
        if args.action == "observe":
            collect(args)
        else:
            records = [json.loads(line) for line in args.file.read_text().splitlines()]
            result = assess(records, args.freq, args.input_only)
            print(result)
            if records:
                rates = [s["rx"]["phase_MB_s"] for s in records]
                print(f"Phase input range {min(rates):.1f} to {max(rates):.1f} MB/s")
            return 0 if result.startswith("counters advancing") else 1
    except (KeyError, ValueError, TypeError, OSError, subprocess.TimeoutExpired, RuntimeError) as exc:
        print(f"Observation unavailable ({type(exc).__name__})", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
