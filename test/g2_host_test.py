"""Offline transport and configuration checks. Never call ADB."""
from contextlib import redirect_stderr
from importlib.util import module_from_spec, spec_from_file_location
from io import StringIO
from pathlib import Path
from types import SimpleNamespace
from unittest import TestCase, main
from unittest.mock import patch
from tempfile import TemporaryDirectory

spec = spec_from_file_location("g2_host", Path(__file__).resolve().parents[1] / "tools/g2_host.py")
host = module_from_spec(spec)
spec.loader.exec_module(host)


class Companion(TestCase):
    def setUp(self):
        self.devices = {"5": "e3t_zv902", "7": "e3t_zv900"}
        self.args = SimpleNamespace(serial=None, transport=None)
        self.calls = []
        self.upload = None
        self.enterContext(patch.object(host, "run", self.fake))
        self.launch = self.enterContext(patch.object(host.subprocess, "call", return_value=0))
        self.enterContext(redirect_stderr(StringIO()))

    def fake(self, argv, **kwargs):
        self.calls.append(argv)
        output = ""
        if argv == ["adb", "devices", "-l"]:
            output = "".join(f"same device product:e3t_zv900 transport_id:{k}\n" for k in self.devices)
        elif argv[-1] == "ro.product.device":
            output = self.devices[argv[2]] + "\n"
        elif argv[3] == "push":
            self.upload = Path(argv[4]).read_text()
        elif argv[-1].startswith("if ["):
            output = "custom=42\nstandard=pal\n"
        return SimpleNamespace(stdout=output, returncode=0)

    def test_same_serial(self):
        for serial in ("same", None):
            self.args.serial = serial
            self.assertEqual(host.adb_prefix(self.args), ["adb", "-t", "7"])

    def test_wrong_explicit_target(self):
        self.args.transport = "5"
        with self.assertRaises(SystemExit):
            host.adb_prefix(self.args)

    def test_two_goggles(self):
        self.devices["5"] = "e3t_zv900"
        with self.assertRaises(SystemExit):
            host.adb_prefix(self.args)

    def test_stale_launcher(self):
        with TemporaryDirectory() as d:
            path = Path(d) / "sdr/g2_analog_start.sh"
            path.parent.mkdir()
            path.write_text("#!/bin/sh\nexit 1\n")
            path.chmod(0o700)
            self.args.opendji = d
            with self.assertRaises(SystemExit):
                host.cmd_start(self.args)
        self.assertFalse(self.calls)
        self.launch.assert_not_called()

    def test_changed_target(self):
        adb = host.adb_prefix(self.args)
        self.devices["7"] = "e3t_zv902"
        with self.assertRaises(SystemExit):
            host.write_analog_conf(self.args, adb, 5658, "ntsc")
        self.assertIsNone(self.upload)

    def test_keeps_config(self):
        adb = host.adb_prefix(self.args)
        host.write_analog_conf(self.args, adb, 5658, "ntsc")
        self.assertEqual(self.upload, "custom=42\nstandard=ntsc\nfreq_mhz=5658\n")

    def test_status_and_stop_pin_transport(self):
        with patch.object(host,"opendji_launcher",return_value="test"):
            for cmd in (host.cmd_status,host.cmd_stop):
                self.assertEqual(cmd(self.args), 0)
                self.assertEqual(self.launch.call_args.args[0][-2:], ["--transport","7"])


if __name__ == "__main__":
    main()
