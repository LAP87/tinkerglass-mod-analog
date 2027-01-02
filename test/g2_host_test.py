"""Offline transport and configuration checks. Never call ADB."""
import hashlib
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

    def companion_fixture(self):
        root = Path(self.enterContext(TemporaryDirectory()))
        sdr = root / "sdr"
        sdr.mkdir()
        tools = root / "tools/pigeon"
        tools.mkdir(parents=True)
        for path in [sdr / "pigeon_bringup.py", tools / "pigeon_patch_analog.py",
                     tools / "pigeon_repack.py", tools / "pigeon_unpack.py"]:
            path.write_text("# fixture\n")
        flags = ("transport", "phase-i8", "pigeon-only", "strips", "std", "freq",
                 "vendor-dir", "out-imgs", "lock-5g8-search", "stop|--restore", "status")
        launcher = sdr / "g2_analog_start.sh"
        launcher.write_text("case $1 in\n" + "".join(f"--{f}) : ;;\n" for f in flags) + "esac\n")
        launcher.chmod(0o700)
        (sdr / "pigeon_rta7_hook.bin").write_bytes(b"fixture")
        for name, bits, machine in [("pigeon_iq_tx", 1, 40), ("pigeon_adb", 2, 183),
                                    ("pigeon_sdr_daemon", 2, 183)]:
            header = bytearray(64)
            header[:7] = b"\x7fELF" + bytes((bits, 1, 1))
            header[18] = machine
            (sdr / name).write_bytes(header)
        return root

    def test_offline_check(self):
        root = self.companion_fixture()
        self.assertEqual(host.main(["check", "--opendji", str(root)]), 0)
        self.assertFalse(self.calls)
        self.launch.assert_not_called()

    def test_offline_check_pins_hook_bytes(self):
        root = self.companion_fixture()
        args = ["check", "--opendji", str(root), "--expect-hook-sha256",
                hashlib.sha256(b"fixture").hexdigest().upper()]
        self.assertEqual(host.main(args), 0)
        (root / "sdr/pigeon_rta7_hook.bin").write_bytes(b"changed")
        with self.assertRaises(SystemExit):
            host.main(args)
        self.assertFalse(self.calls)
        self.launch.assert_not_called()

    def test_commented_option_is_not_support(self):
        root = self.companion_fixture()
        path = root / "sdr/g2_analog_start.sh"
        path.write_text(path.read_text().replace("--strips)", "# --strips)"))
        with self.assertRaises(SystemExit):
            host.main(["start", "--opendji", str(root)])
        self.assertFalse(self.calls)

    def test_missing_input_preserves_config(self):
        root = self.companion_fixture()
        with self.assertRaises(SystemExit):
            host.main(["start", "--opendji", str(root), "--vendor-dir", str(root),
                       "--out-imgs", str(root / "out")])
        self.assertIsNone(self.upload)
        self.launch.assert_not_called()

    def test_interrupted_pull_never_becomes_cached_input(self):
        def interrupted(argv, **kwargs):
            Path(argv[-1]).write_bytes(b"partial")
            return SimpleNamespace(returncode=1)
        root = self.companion_fixture()
        with patch.object(host, "run", interrupted), self.assertRaises(SystemExit):
            host.ensure_vendor_dir(SimpleNamespace(vendor_dir=None), ["adb", "-t", "7"], root)
        self.assertEqual(list((root / "vendor_stock").iterdir()), [])

    def test_start_pins_companion_to_verified_transport(self):
        root = self.companion_fixture()
        for name in host.STOCK_IMAGES:
            (root / name).write_bytes(b"fixture")
        self.assertEqual(host.main(["start", "--opendji", str(root), "--vendor-dir", str(root),
                                    "--out-imgs", str(root / "out"), "--no-config"]), 0)
        argv = self.launch.call_args.args[0]
        self.assertEqual(argv[1:5], ["--pigeon-only", "--phase-i8", "--strips", "8"])
        self.assertEqual(argv[argv.index("--transport") + 1], "7")
        self.assertIsNone(self.upload)

    def test_auto_video_format_reaches_viewer_config(self):
        root = self.companion_fixture()
        for name in host.STOCK_IMAGES:
            (root / name).write_bytes(b"fixture")
        self.assertEqual(host.main(["start", "--opendji", str(root), "--vendor-dir", str(root),
                                    "--out-imgs", str(root / "out"), "--std", "auto"]), 0)
        self.assertEqual(self.upload, "custom=42\nstandard=auto\nfreq_mhz=5658\n")
        argv = self.launch.call_args.args[0]
        self.assertEqual(argv[argv.index("--std") + 1], "auto")

    def test_incomplete_or_wrong_target_stops_before_adb(self):
        root = self.companion_fixture()
        sdr = root / "sdr"
        tx = sdr / "pigeon_iq_tx"
        for data in ((sdr / "pigeon_adb").read_bytes(), b"\x7fELF", None):
            if data is None:
                tx.unlink()
            else:
                tx.write_bytes(data)
            with self.assertRaises(SystemExit):
                host.main(["start", "--opendji", str(root)])
            self.assertFalse(self.calls)
        for cmd in ("stop", "status"):
            self.assertEqual(host.main([cmd, "--opendji", str(root)]), 0)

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
