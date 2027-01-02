#!/usr/bin/env python3
"""Host companion for the Goggles 2 (zv900) / Pigeon analog receive path.

The Tinkerglass G2 analog mod (`analog_g2` + `analog_g2_daemon` on E3T) only
displays the FM-CVBS stream.  Pigeon's CEVA radio needs volatile patched
images loaded through host LK mode 0 plus the Pigeon-side AP0 sender.  Those
pieces live in the OpenDJI checkout (`sdr/g2_analog_start.sh`,
`sdr/pigeon_bringup.py`, `sdr/pigeon_iq_tx`); this companion drives its
`--pigeon-only` mode so the Tinkerglass display runtime is left untouched.

Receive-only; no permanent firmware/partition/system/vendor writes.  Stop
with `g2_host.py stop` to restore stock Pigeon via `dji.sdrs_agent`.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

ANALOG_DIR = "/data/tinkerglass/data/analog"
ANALOG_CONF = f"{ANALOG_DIR}/analog.conf"
STOCK_VENDOR_DIR = "/vendor/modem_firmware/pigeon"
STOCK_IMAGES = ("normal.img", "cp.img", "info.img")


def die(msg: str) -> "NoReturn":
    print(f"g2_host: {msg}", file=sys.stderr)
    raise SystemExit(2)


def run(argv: list[str], *, check: bool = True, capture: bool = False) -> subprocess.CompletedProcess:
    proc = subprocess.run(argv, text=True, stdout=subprocess.PIPE if capture else None,
                          stderr=subprocess.PIPE if capture else None)
    if check and proc.returncode != 0:
        detail = (proc.stdout or "") + (proc.stderr or "")
        raise RuntimeError(f"command failed ({proc.returncode}): {' '.join(argv)}\n{detail}".rstrip())
    return proc


def verify_g2(adb: list[str]) -> bool:
    p = run(adb + ["shell", "getprop", "ro.product.device"], check=False, capture=True)
    return p.returncode == 0 and (p.stdout or "").strip() == "e3t_zv900"


def adb_prefix(args: argparse.Namespace) -> list[str]:
    # A G3 can share the G2 serial. Pin the verified transport for every step.
    if args.serial and args.transport:
        die("select a serial or a transport, not both")
    try:
        out = run(["adb", "devices", "-l"], capture=True).stdout
    except FileNotFoundError:
        die("adb not found in PATH")
    matches = []
    for line in out.splitlines():
        tokens = line.split()
        if len(tokens) < 3 or tokens[1] != "device":
            continue
        if args.serial and tokens[0] != args.serial:
            continue
        tid = next((t.partition(":")[2] for t in tokens if t.startswith("transport_id:")), "")
        if not tid.isdecimal() or (args.transport and tid != str(args.transport)):
            continue
        adb = ["adb", "-t", tid]
        if verify_g2(adb):
            matches.append(adb)
    if len(matches) != 1:
        die("expected one connected e3t_zv900, select the G2 with --transport")
    return matches[0]


def write_analog_conf(args: argparse.Namespace, adb: list[str], freq: int, std: str) -> None:
    """Merge freq_mhz/standard into the mod's analog.conf without touching tuning keys."""
    if not verify_g2(adb):
        die("G2 disconnected before config access")
    remote = ANALOG_CONF
    vals: dict[str, str] = {}
    order: list[str] = []
    p = run(adb + ["shell", f"if [ -f {shlex.quote(remote)} ]; then cat {shlex.quote(remote)}; fi"], capture=True)
    for line in (p.stdout or "").splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            if k and k not in vals:
                order.append(k)
            vals[k] = v
        elif line.strip():
            order.append(line)
    for k, v in (("freq_mhz", str(freq)), ("standard", std)):
        if k not in vals:
            order.append(k)
        vals[k] = v
    body = "\n".join((f"{k}={vals[k]}" if k in vals else k) for k in order) + "\n"
    run(adb + ["shell", f"mkdir -p {shlex.quote(ANALOG_DIR)}"])
    with tempfile.TemporaryDirectory(prefix="g2_host_") as td:
        local = Path(td) / "analog.conf"
        local.write_text(body)
        tmp_remote = f"{ANALOG_DIR}/.analog.conf.new"
        if not verify_g2(adb):
            die("G2 disconnected before config upload")
        run(adb + ["push", str(local), tmp_remote])
        run(adb + ["shell", f"mv {shlex.quote(tmp_remote)} {shlex.quote(remote)}"])
    print(f"[g2_host] wrote {remote}: freq_mhz={freq} standard={std}")


def ensure_vendor_dir(args: argparse.Namespace, adb: list[str], out_imgs: Path) -> Path:
    if args.vendor_dir:
        vd = Path(args.vendor_dir)
        missing = [n for n in STOCK_IMAGES if not (vd / n).is_file() or not (vd / n).stat().st_size]
        if missing:
            die(f"--vendor-dir {vd} is missing {', '.join(missing)}")
        return vd
    vd = out_imgs / "vendor_stock"
    vd.mkdir(parents=True, exist_ok=True)
    missing = []
    for name in STOCK_IMAGES:
        dest = vd / name
        if not dest.is_file() or not dest.stat().st_size:
            print(f"[g2_host] pulling read-only {STOCK_VENDOR_DIR}/{name} -> {dest}")
            # An interrupted pull must never be reused as the cached input.
            with tempfile.TemporaryDirectory(dir=vd) as tmp:
                part = Path(tmp) / name
                r = run(adb + ["pull", f"{STOCK_VENDOR_DIR}/{name}", str(part)], check=False, capture=True)
                if r.returncode != 0 or not part.is_file() or not part.stat().st_size:
                    missing.append(name)
                else:
                    part.replace(dest)
    if missing:
        die("could not pull stock Pigeon images from the goggles: " + ", ".join(missing)
            + " (pass --vendor-dir with the unit's stock normal.img, cp.img and info.img)")
    return vd


def opendji_launcher(args: argparse.Namespace) -> Path:
    root = Path(args.opendji).expanduser().resolve() if args.opendji else None
    if root is None:
        for cand in (os.environ.get("ODJI_HOME"), os.getcwd()):
            if not cand:
                continue
            p = Path(cand).expanduser().resolve()
            if (p / "sdr" / "g2_analog_start.sh").is_file():
                root = p
                break
    if root is None or not (root / "sdr" / "g2_analog_start.sh").is_file():
        die("OpenDJI checkout not found; pass --opendji <OpenDJI path> or set ODJI_HOME")
    launcher = root / "sdr" / "g2_analog_start.sh"
    if not os.access(launcher, os.X_OK):
        die("OpenDJI launcher is not executable")
    # Parse case labels. Flags in help text do not establish support.
    if subprocess.run(["bash", "-n", str(launcher)], env={"PATH": os.defpath}).returncode:
        die("invalid OpenDJI launcher syntax")
    labels = re.findall(r"^[ \t]*(--[\w-]+(?:\|--[\w-]+)*)\)", launcher.read_text(), re.M)
    options = {opt for label in labels for opt in label.split("|")}
    cmd = getattr(args, "cmd", "start")
    required = ["--transport"]
    if cmd in ("status", "stop"):
        required.append("--" + cmd)
        if cmd == "stop":
            required.append("--pigeon-only")
    else:
        required += ["--pigeon-only", "--phase-i8", "--strips", "--std", "--freq",
                     "--vendor-dir", "--out-imgs"]
        if not getattr(args, "no_lock_5g8_search", False):
            required.append("--lock-5g8-search")
    missing = [opt for opt in required if opt not in options]
    if missing:
        die("incompatible OpenDJI companion, missing " + ", ".join(missing))
    return launcher


def check_receiver(launcher: Path) -> None:
    """Validate local inputs before selecting a transport or writing analog.conf."""
    sdr = launcher.parent
    tools = sdr.parent / "tools" / "pigeon"
    for path in (sdr / "pigeon_bringup.py", tools / "pigeon_patch_analog.py",
                 tools / "pigeon_repack.py", tools / "pigeon_unpack.py"):
        if not path.is_file() or not path.stat().st_size:
            die(f"missing companion source {path}")
    hook = sdr / "pigeon_rta7_hook.bin"
    if not hook.is_file() or not 0 < hook.stat().st_size <= 4096:
        die(f"missing or invalid companion artifact {hook}")
    # ELF class, little-endian byte order, version and e_machine.
    for name, bits, machine in (("pigeon_iq_tx", 1, 40), ("pigeon_adb", 2, 183),
                                ("pigeon_sdr_daemon", 2, 183)):
        path = sdr / name
        if not path.is_file():
            die(f"missing companion binary {path}")
        with path.open("rb") as stream:
            header = stream.read(64)
        if (len(header) != 64 or header[:7] != b"\x7fELF" + bytes((bits, 1, 1))
                or int.from_bytes(header[18:20], "little") != machine):
            die(f"invalid ELF header or wrong architecture for {path}")


def cmd_check(args: argparse.Namespace) -> int:
    launcher = opendji_launcher(args)
    check_receiver(launcher)
    hook = (launcher.parent / "pigeon_rta7_hook.bin").read_bytes()
    digest = hashlib.sha256(hook).hexdigest()
    print(f"Local Pigeon hook: {len(hook)} bytes, SHA-256 {digest}")
    if args.expect_hook_sha256 is not None and digest != args.expect_hook_sha256.lower():
        die("local Pigeon hook does not match the expected SHA-256")
    print(f"Offline companion check passed for {launcher} (no device contacted)")
    return 0


def cmd_start(args: argparse.Namespace) -> int:
    launcher = opendji_launcher(args)
    check_receiver(launcher)
    adb = adb_prefix(args)
    out_imgs = Path(args.out_imgs).expanduser().resolve()
    out_imgs.mkdir(parents=True, exist_ok=True)
    argv = [str(launcher), "--pigeon-only", "--phase-i8", "--strips", "8",
            "--freq", str(args.freq), "--std", args.std.lower(), "--out-imgs", str(out_imgs)]
    if args.skip_bringup:
        argv.append("--skip-bringup")
    else:
        vd = ensure_vendor_dir(args, adb, out_imgs)
        argv += ["--vendor-dir", str(vd)]
    if not args.no_config:
        write_analog_conf(args, adb, args.freq, args.std.lower())
    if args.cp_img:
        argv += ["--cp-img", str(Path(args.cp_img).expanduser().resolve())]
    if args.rf_gain is not None:
        argv += ["--rf-gain", str(args.rf_gain)]
        if args.rf_edge is not None:
            argv += ["--rf-edge", str(args.rf_edge), "--rf-edge-level", str(args.rf_edge_level)]
    if args.rf_nvram_file:
        argv += ["--rf-nvram-file", str(Path(args.rf_nvram_file).expanduser().resolve())]
    argv += ["--transport", adb[-1]]
    # The validated G2 image pins the CP/X164 5.8 GHz search lists together
    # with the fixed frequency; --no-lock-5g8-search keeps the stock sweep for
    # bench triage only.
    if not args.no_lock_5g8_search:
        argv.append("--lock-5g8-search")
    if args.no_freeze_agc:
        argv.append("--no-freeze-agc")
    if args.key_hex:
        argv += ["--key-hex", args.key_hex]
    if args.ogs_path:
        argv += ["--ogs-path", str(Path(args.ogs_path).expanduser().resolve())]
    print("[g2_host] running companion for verified Goggles 2")
    if not verify_g2(adb):
        die("G2 disconnected before companion launch")
    rc = subprocess.call(argv)
    if rc == 0:
        print("[g2_host] Companion returned success. Open Analog FPV and check"
              " receiver status for live samples and video lock.")
    return rc


def cmd_stop(args: argparse.Namespace) -> int:
    launcher = opendji_launcher(args)
    adb = adb_prefix(args)
    argv = [str(launcher), "--pigeon-only", "--stop"]
    argv += ["--transport", adb[-1]]
    print("[g2_host] running companion for verified Goggles 2")
    if not verify_g2(adb):
        die("G2 disconnected before companion launch")
    return subprocess.call(argv)


def cmd_status(args: argparse.Namespace) -> int:
    launcher = opendji_launcher(args)
    adb = adb_prefix(args)
    p = run(adb + ["shell", f"cat {shlex.quote(ANALOG_CONF)} 2>/dev/null; echo ---; "
                             "cat /tmp/tinkerglass-analog/analog.status 2>/dev/null | "
                             "grep -E '^(freq_mhz|std|fps|mbps|fields|published|status_mono_ms|locked|color|"
                             "rows|rows_held|rows_interp|snr_db|vsync_gap|lock_duty_pct|gap_len_held|"
                             "gap_unavailable|gap_stat|ring_ms_max)=' || true"],
            check=False, capture=True)
    print(p.stdout or "(no Tinkerglass analog status yet)")
    argv = [str(launcher), "--status"]
    argv += ["--transport", adb[-1]]
    if not verify_g2(adb):
        die("G2 disconnected before companion launch")
    return subprocess.call(argv)


def common(p: argparse.ArgumentParser) -> None:
    p.add_argument("--opendji", help="OpenDJI checkout (default: $ODJI_HOME or cwd)")
    p.add_argument("-t", "--transport", help="ADB transport_id of the G2 (e3t_zv900)")
    p.add_argument("-s", "--serial", help="ADB serial of the G2")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sp = sub.add_parser("check", help="check local companion files without contacting ADB")
    sp.add_argument("--opendji", help="OpenDJI checkout (default: $ODJI_HOME or cwd)")
    sp.add_argument("--expect-hook-sha256", help="require an exact local hook SHA-256")
    sp.set_defaults(func=cmd_check)
    sp = sub.add_parser("start", help="load volatile Pigeon images and start the Pigeon sender")
    common(sp)
    sp.add_argument("--freq", type=int, default=5658, help="5.8 GHz channel frequency in MHz (default 5658)")
    sp.add_argument("--std", choices=("ntsc", "pal", "auto"), default="ntsc",
                    help="Video standard on receiver startup. Use auto to diagnose an unknown camera format.")
    sp.add_argument("--vendor-dir", type=Path, help="directory with stock normal.img, cp.img, info.img")
    sp.add_argument("--cp-img", type=Path, help="unit's own active cp.img (auto-detected by OpenDJI patcher)")
    sp.add_argument("--rf-gain", type=int, help="optional fixed RF gain copy (pulls /cali rf_nvram read-only)")
    sp.add_argument("--rf-edge", type=int)
    sp.add_argument("--rf-edge-level", type=int)
    sp.add_argument("--rf-nvram-file", type=Path, help="prebuilt per-unit fixed-gain rf_nvram.bin")
    sp.add_argument("--out-imgs", type=Path, default=Path("/tmp/pigeon_analog_imgs"))
    sp.add_argument("--skip-bringup", action="store_true", help="reuse the already loaded volatile Pigeon image")
    sp.add_argument("--no-config", action="store_true", help="do not update /data/tinkerglass/data/analog/analog.conf")
    sp.add_argument("--lock-5g8-search", action="store_true", help="accepted for compatibility; 5.8 GHz search lock is on by default")
    sp.add_argument("--no-lock-5g8-search", action="store_true", help="do not pass --lock-5g8-search (bench triage only)")
    sp.add_argument("--no-freeze-agc", action="store_true")
    sp.add_argument("--key-hex", help="32-hex TBIE key for OpenDJI's patcher (or set PIGEON_TBIE_KEY)")
    sp.add_argument("--ogs-path", type=Path, help="o-gs checkout with dji_imah_fwsig.py keys (or set PIGEON_TBIE_KEY)")
    sp.set_defaults(func=cmd_start)
    sp = sub.add_parser("stop", help="stop the Pigeon sender and restore stock Pigeon")
    common(sp)
    sp.set_defaults(func=cmd_stop)
    sp = sub.add_parser("status", help="print Tinkerglass analog status and Pigeon USB state")
    common(sp)
    sp.set_defaults(func=cmd_status)
    args = ap.parse_args(argv)
    try:
        return args.func(args)
    except RuntimeError as e:
        die(str(e))
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
