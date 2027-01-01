# Goggles 2 (`zv900`) Pigeon analog path

The Goggles 2 uses a Pigeon radio with CEVA X1643/XC4500 DSPs, not the
Sparrow2 radio this mod drives on the Goggles 3 and N3. The Tinkerglass G2
runtime now supports both verified data-only firmware builds
(`10.00.81.84` / `01.12.0000` and `10.00.81.98` / `01.15.0000`), and this mod
contains an early G2 display implementation (`analog_g2` +
`analog_g2_daemon`), but the Pigeon radio still needs a **host-assisted
volatile image bringup and Pigeon-side sender**. No permanent firmware,
partition, `/system`, `/vendor` or `/cali` write is performed; the radio path
is receive-only.

The working host tools and full bench record live in OpenDJI branch
`perf/g2-analog-60fps-stable`: `sdr/g2_analog_start.sh`,
`sdr/pigeon_bringup.py`, `tools/pigeon/pigeon_patch_analog.py`,
`docs/guides/g2-analog.md` and
`findings/sdr/g2-pigeon-analog-rx-and-display.md`.

## Using G2 analog with Tinkerglass

1. Install Tinkerglass on the G2 and make sure this `analog` mod (`zv900` in
   `platforms`) is installed. Open **Analog FPV** on the goggles (or
   `tg dev open analog --adb`). The mod starts `analog_g2`, which owns the
   direct VIDEO0 plane; it retries starting `analog_g2_daemon` when the Pigeon
   USB device appears.
2. From an OpenDJI checkout on the host, run the companion in this repository
   (it writes `freq_mhz`/`standard` into
   `/data/tinkerglass/data/analog/analog.conf`, then calls OpenDJI's
   `sdr/g2_analog_start.sh --pigeon-only`):

   ```sh
   python3 tools/g2_host.py start --opendji /path/to/OpenDJI \
       --transport <g2-adb-transport> --freq 5658 --std ntsc
   ```

   Without `--vendor-dir`, the companion pulls the unit's stock
   `/vendor/modem_firmware/pigeon/{normal,cp,info}.img` read-only into a local
   output directory and patches them against the unit's own active CP
   container (`wm169` or `za530` auto-detected). Pass `--vendor-dir` to reuse
   local dumps, `--cp-img` for the unit's active `cp.img`, optional
   `--rf-gain`/`--rf-nvram-file` for a per-unit fixed-gain volatile rf_nvram
   copy, and `--transport` to select the G2 when another DJI unit shares a
   serial. `--skip-bringup` only restarts the Pigeon sender against an already
   loaded volatile image.
3. `python3 tools/g2_host.py status ...` prints the mod status and Pigeon USB
   state. `python3 tools/g2_host.py stop ...` stops the Pigeon sender and
   restores 100% stock Pigeon through `pigeon_bringup.py --restore` while
   leaving the Tinkerglass runtime untouched; live bench validation confirmed
   both the stop restore and the `start --pigeon-only` reload with the display
   app already open.

The companion never embeds the Pigeon sender: `pigeon_iq_tx` contains the
Pigeon `/dev/usb-ffs` path and is built, pushed and started by OpenDJI's
host-side launcher. The Tinkerglass mod artifact stays clear of G2-forbidden
USB-mode and permanent-write symbols.

## What runs on the goggles

- **Volatile Pigeon images.** OpenDJI's patcher builds plaintext volatile
  `normal.img`/`cp.img`/`info.img` from the unit's own stock firmware and
  loads them through host LK mode 0 without `modem-pub_key`. `cp.img` carries
  the read-only RTA7 IQ-ring hook, cacheable RXDFE ring descriptor, frozen
  X164 AGC updates, `DMI_10_TX` priority 24->30, wake-path `DMI_10_RX`/`HLC`
  priority 21 (guarded; keeps short wake-frame processing above normal CP
  tasks), and redirects CP `Sys_monitor`'s high-rate `0x100`/`0x103` monitor
  messages to its cleanup/free path while keeping the other handlers (without
  this, those handlers preempt the hook in 20-150 s bursts and occasionally
  drop 1.5 ms RXDFE halves; messages are still freed). A CP reboot returns to
  stock.
- **Pigeon sender.** The companion starts OpenDJI's `pigeon_iq_tx` in
  continuous spin mode (`cont wake budget=8 wakecredit credits=8`,
  main/writer nice `-10`/`-15`) before starting `analog_g2_daemon`. Credit
  return uses the hook's wake-entry counter (`mb[28]`, plus parsed ACK bytes
  across split reads) instead of relying only on ACK packets, with a bounded
  one-credit-per-second reclaim safety net; a lost ACK cannot strand the
  credit pipeline. The sender quiesces 250 ms at startup before resetting
  counters. Pigeon is single-core: `console_hb` and the stock DJI background
  services (`dji_sys`, `dji_monitor`, `dji_wlm_slave`, `dji_sec`, `dji_amt`,
  `sdrs_log`) are stopped at sender start (volatile runtime state;
  `--restore` resets them). Pigeon's `nanosleep` granularity is ~10 ms, so the
  sender spins instead of using `idlenap` bursts.
- **E3T daemon/display.** `analog_g2` runs the route-C VIDEO0 plane directly
  on CPU3 in SCHED_FIFO 50 (nice -10 fallback, strips-8 in-place changed-band
  updates with scanline deferral) and spawns `analog_g2_daemon` as a sibling
  process. Its log uses a lock-free 512-slot ring drained by a low-priority
  logger thread (`g2v_log_thread`, nice 19) so worker filesystem writes cannot
  stall the field loop. The daemon pins CPU0 (USB reaper SCHED_FIFO 40,
  nice 0), CPU2 (demod SCHED_FIFO 60, nice -20) and CPU1 (pixel worker
  SCHED_FIFO 55, nice -15); it consumes phase-I8 via 32 URBs and a 2 MiB
  phase ring. It reads the unit's Pigeon USB node (`2ca3:5002`, interface 10)
  directly and publishes rolling bands. Captures use `g2_canvas_mon` on CPU3
  SCHED_FIFO 45 with nice -20 fallback (below the display worker, above
  background tasks) so a monitor is not starved past a strip boundary.
- **Config and status.** `freq_mhz` and `standard` are read from
  `/data/tinkerglass/data/analog/analog.conf` at daemon start; status and
  commands are under `/tmp/tinkerglass-analog/` (`analog.status`,
  `analog.cmd`). The bench G2 also sets the runtime-only flag
  `/data/tinkerglass/run/analog/g2-video0-nostrip`; it switches `g2_display`
  from strips-8 rolling bands to legacy full-frame VIDEO0 updates, which
  removed user-visible horizontal rolling lines and wrong-pixel artifacts on
  the panel while holding ~59.5-60 VIDEO0 frames/s. The strips-8 strict soaks
  and their offline latency model describe the default strips path, not this
  legacy full-frame configuration.

## Bench results (LIVE, 2027-01-01)

The G2 mod was installed and run live on the `10.00.81.98` (Android 39158)
bench unit with the unit's own patched `za530` volatile image at 5658 MHz,
`--phase-i8 --strips 8 --freq 5658 --std ntsc --pq sharp --deemph off
--despiker off`, and the continuous spin sender/service-stop configuration
above.

- **Final clean 60 s strict gate PASS** (Tinkerglass analog app/daemon):
  canvas 59.94 fps (3597 frames, `fid_span=3596`, `gaps100=0`), published
  59.945/s, VIDEO0 strips 59.946 fields/s over 61,722 ms, `anomalies=0`,
  `disp_frames=0`, `disp_rows_max=0`, `corrupt_frames=0`, `disp_valid_min=15`,
  `strip_missing=0`, `strip_incomplete=0`, `strip_retries=0`,
  `strip_repairs=0`, `gap_len_held=0`, `gap_unavailable=0`, `gap_stat` all
  zeros, sender `halves=1667`/window, `ovr_sum=0`, `zw_sum=0`, `wp=8`,
  `wrs=0`, `gap_ms=0`, `wake_err=0`. The volatile za530 CP image built from
  the clean hook by the OpenDJI patcher has SHA-256 `3d814057…` (6,318,496 B;
  hook 3746 B, SHA-256 `fa67f44c…`).
- **Final clean 1200 s strict gate/soak PASS**: canvas 59.94 fps (71,935
  frames, `fid_span=71,934`, `gaps100=0`), published 59.946/s, VIDEO0 strips
  59.947 fields/s over 1,200,664 ms, `anomalies=0`, `disp_frames=0`,
  `disp_rows_max=0`, `corrupt_frames=0`, `disp_valid_min=15`,
  `disp_reprime=0`, `strip_missing=0`, `strip_incomplete=0`,
  `strip_retries=0`, `strip_repairs=0`, `gap_len_held=0`,
  `gap_unavailable=0`, `gap_stat` `0,0,0,0,0,0,1,0,0,0` unchanged (early=1;
  unverified/fuse `0->0`); sender 484 windows avg 15,362 kB/s, `ovr_sum=0`,
  `dup_last=0`, `bk_max=20`, `zw_sum=0`, `gap_ms_sum=0`, `wake_err_last=0`,
  final window `halves=1667`, `wp=8`, `wrs=0`; status sampler ring
  3.0/23.1/3.27 ms min/max/avg (1197 samples) with no field loss and no CP
  reset.
- **Earlier 600 s strict gate/soak PASS** (pre-final build with credits=4 and
  before the wake-credit recovery/monitor/logging updates): canvas 59.94 fps
  (35,968 frames), published 59.95/s, VIDEO0 strips 59.947 fields/s over
  601,753 ms, `anomalies=0`, `disp_frames=0`, `strip_missing=0`,
  `strip_incomplete=0`, sender `ovr_sum=0`, `bk_max=16`, `zw_sum=0`,
  `gap_ms=0`, `wake_err=0`; earlier image SHA-256 `f9798bd4…`.
- **Sharp chroma filtering (LIVE, 2027-01-01).** The `--pq sharp` pixel path
  (`view/g2/cvbs_neon.h`) now applies an NTSC line comb, luma-edge cross-colour
  suppression on the raw chroma before the zero-phase chroma low-pass (with
  edge-rejected replacement samples and low-level target fade), and chroma
  coring. On the bench unit at 5658 MHz NTSC this removed the dark-gray chroma
  speckle and grey-edge colour fringe seen in the RedMagic phone recording of
  the G2 and absent in the Eachine reference recording: a 5 s live framebuffer
  capture (39 frames) measured dark-patch 8-bit U/V std 0.054/0.000, boundary
  chroma 0 median / 1.0 code worst, and preserved saturated colour bars and
  moving colour boxes (5.25% of the grey-field chroma area >20 codes),
  while the daemon held `fps=60` (raw log 60-61 fields/s) and `locked=1
  color=1`.

- **Latency boundary.** The in-place strip path's measured software
  ready-to-push latency is sub-millisecond; the offline strips-8 model gives
  mean 15.09 / p95 21.83 / worst 24.49 ms at the measured 9.992 ms panel, but
  optical glass-to-glass below 25 ms still requires synchronized high-speed
  camera/photodiode measurements.

## Why the host step remains

- The Pigeon CP hook/AGC/priority patches live in a volatile image loaded by
  host LK fastboot; a CP reboot returns to stock. There is no validated
  runtime upload path from inside G2, and mod compatibility rules correctly
  forbid writing `/vendor`/boot/partition data.
- The Pigeon sender needs `/dev/usb-ffs` on Pigeon, which the G2 mod
  compatibility rules reject inside a mod artifact; it stays in OpenDJI's
  host tooling.
- The mod uses direct `libduml`/VIDEO0 calls rather than `core.display`, and
  the G2 channel is fixed by the volatile Pigeon image; changing frequency
  needs a companion restart/bringup (no live X164 tuning path is exposed).

## Follow-up work

1. Optical glass-to-glass latency and panel tearing measurement with a
   synchronized camera/photodiode (the in-place scanline deferral relies on
   the panel vsync callback timing).
2. A verified in-goggle or runtime-owned Pigeon bringup flow, if the
   platform constraints ever allow it, and live channel tuning.
3. Broader hardware validation across G2 builds, antennas, weak signals and
   recordings before marking G2 support stable.
