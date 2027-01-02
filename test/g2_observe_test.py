"""Synthetic telemetry only. The transport is mocked even for the capture test."""
import io
import json
import sys
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import g2_observe as bench
import g2_host


def packet(i, hz=60, start=1000):
    t = (start + i * 1000) & 0xffffffff
    return f"""mode=ANALOG
die=pigeon
freq_mhz=5658
std={'ntsc' if hz == 60 else 'pal'}
mbps=15.3
fields={hz*i}
vsync={hz*i}
published={hz*i}
status_mono_ms={t}
locked=1
color=1
rows=230
lock_duty_pct=100
epoch=123
---VIDEO0---
[g2-video0] strip inplace pushed={100*i} last_rc=0 field={hz*i} epoch=123 mono_ms={t} fields_done={hz*i} fields_incomplete=0 fail=0
"""


def trace(hz=60, start=1000):
    return [dict(bench.parse(packet(i, hz, start)), host_ms=i*1000) for i in range(1, 6)]


class Observer(unittest.TestCase):
    def test_formats_wrap_and_overlapping_logs(self):
        for hz in (50, 60):
            records = trace(hz, 0xffffffff - 1200)
            records[2]["video"] = records[1]["video"] + records[2]["video"]
            records.insert(1, dict(records[0], host_ms=1450))
            self.assertIn("advancing together", bench.assess(records, 5658))

    def test_parser_rejects_ambiguous_or_wrong_source(self):
        for p in (packet(1).replace("pigeon", "other"), packet(1).replace("15.3", "nan"),
                  packet(1).replace("epoch=123", "epoch=0"), "locked=0\n"+packet(1)):
            with self.assertRaises(ValueError):
                bench.parse(p)

    def test_receiver(self):
        for change, reason in [
            (dict(epoch=77), "restarted"), (dict(freq_mhz=5700), "frequency"),
            (dict(status_mono_ms=55), "timing"), (dict(phase_MB_s=0), "input stalled"),
            (dict(locked=0), "sync"), (dict(lock_duty_pct=90), "sync"),
            (dict(vsync=0), "sync"), (dict(published=0), "canvas publication"),
            (dict(std="pal"), "unsettled")
        ]:
            with self.subTest(change=change):
                rows = trace()
                rows[2]["rx"].update(change)
                self.assertIn(reason, bench.assess(rows, 5658))

    def test_stale(self):
        rows = trace()
        self.assertIn("insufficient", bench.assess(rows[:2], 5658))
        self.assertIn("stopped", bench.assess(rows + [dict(rows[-1], host_ms=6800)], 5658))
        rows[3]["host_ms"] += 2000
        self.assertIn("observation gap", bench.assess(rows, 5658))

    def test_off_baseline_cannot_pass_video(self):
        rows = trace()
        for row in rows:
            row["rx"].update(locked=0, vsync=0, fields=0, published=0)
            row["video"] = []
        self.assertIn("input only", bench.assess(rows, 5658, input_only=True))
        self.assertIn("without sustained sync", bench.assess(rows, 5658))
        rows[-1]["rx"]["phase_MB_s"] = 0
        self.assertIn("stalled", bench.assess(rows, 5658, input_only=True))

    def test_display(self):
        for change in [dict(fields_incomplete=1), dict(last_rc=-1), dict(fail=1),
                       dict(fields_done=1), dict(pushed=555), dict(inplace=False), dict(field=1)]:
            with self.subTest(change=change):
                rows = trace()
                rows[2]["video"][0].update(change)
                self.assertIn("VIDEO0", bench.assess(rows, 5658))
        rows = trace()
        for row in rows:
            row["video"][0]["epoch"] = 121
        self.assertIn("insufficient matching", bench.assess(rows, 5658))

    def test_read_only_and_allowlist(self):
        out = io.StringIO()
        sample = SimpleNamespace(stdout="ignore=irrelevant\n"+packet(1), returncode=0)
        with patch.object(g2_host, "adb_prefix", return_value=["adb","-t","7"]), \
             patch.object(bench.subprocess, "run", return_value=sample) as adb, \
             patch.object(bench.time, "monotonic", side_effect=[0,1,9]), \
             patch.object(bench.time, "sleep"), redirect_stdout(out):
            bench.collect(SimpleNamespace(seconds=5))
        argv = adb.call_args.args[0]
        self.assertEqual(argv[:4], ["adb","-t","7","shell"])
        self.assertNotRegex(argv[4], "push|chmod|mkdir|setenforce|>|start|stop")
        self.assertEqual(json.loads(out.getvalue())["rx"]["epoch"], 123)
        self.assertNotIn("irrelevant", out.getvalue())


if __name__ == "__main__":
    unittest.main()
