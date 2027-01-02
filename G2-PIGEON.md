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
  on CPU2 in SCHED_FIFO 50 (nice -10 fallback, default strips-8 in-place
  changed-band updates with scanline deferral) and spawns
  `analog_g2_daemon` as a sibling process. Its log uses a lock-free 512-slot
  ring drained by a low-priority logger thread (`g2v_log_thread`, nice 19) so
  worker filesystem writes cannot stall the field loop. The daemon pins the
  USB reaper to CPU0 (SCHED_FIFO 40), the demod thread to CPU2 (nice -20,
  SCHED_FIFO 60), and the two NEON pixel workers to CPU1 and CPU3 (nice -15,
  SCHED_FIFO 55; width split 364/276 with a 52-pixel halo; worker 1 performs
  the post-batch temporal copy and rolling-band blit). Both workers always
  consume every batch slot, so switching between SHARP and AUTO/RESCUE keeps
  the two-worker queue aligned. It consumes phase-I8 via 32 URBs and a 2 MiB
  phase ring, reads the unit's Pigeon USB node (`2ca3:5002`, interface 10)
  directly and publishes rolling bands. The display seeds a clean shadow and
  consumes the next complete strip field instead of reading the in-place base
  payload without a sequence lock (the strip writer holds the legacy sequence
  odd for the whole field); it uses the row-buffered NEON NV12 scaler.
  Display main and raw demod share CPU2 at RT priorities 50/60.
- **Config and status.** `freq_mhz` and `standard` are read from
  `/data/tinkerglass/data/analog/analog.conf` at daemon start; status and
  commands are under `/tmp/tinkerglass-analog/` (`analog.status`,
  `analog.cmd`). The final live configuration uses default strips-8 in-place
  updates (no `g2-video0-nostrip` flag) and passes `--despiker neighbor`; the
  runtime flag `/data/tinkerglass/run/analog/g2-video0-nostrip` remains as a
  fallback selector for legacy full-frame VIDEO0 updates.

## Bench results (LIVE, 2027-01-01)

The G2 mod was installed and run live on the `10.00.81.98` (Android 39158)
bench unit with the unit's own patched `za530` volatile image at 5658 MHz,
`--phase-i8 --strips 8 --freq 5658 --std ntsc --pq sharp --deemph off
--despiker neighbor`, and the continuous spin sender/service-stop configuration
above. Earlier 2027-01-01 soaks used `--despiker off`; the final sharp
configuration passes `--despiker neighbor` (wrapper default).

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

- **Final sharp-decoder quality and strip-display pass (LIVE + HOST + REPLAY,
  2027-01-02).** The final G2 sharp path adds pre-box17 horizontal luma-edge
  cross-colour suppression, a 17-tap symmetric chroma boxcar, edge-guided
  chroma reconstruction, a pre-suppression detail-recovery gate with full-band
  luma restoration in neutral areas, darkness-adaptive luma coring, a 9-tap
  equalizer, a hybrid dark flat-field 17-tap boxcar with a dark 2-pixel notch
  clamp, dark-plateau de-ringing relaxation, chroma coring 0.15-0.20,
  center-sample Catmull-Rom cubic interpolation, and the neighbor despiker.
  The colour pass fixes the G3-style burst/ACC gain (`BURST_NOM_AMP 0.2`,
  factor `2.04`), enables the explicit `--ntsc-setup` gate in sharp, uses
  hue/luma-preserving Rec.601 gamut compression instead of hard RGB clipping,
  and keeps the live colour default setup-off for FPV sources. Worker passes
  fuse step-1 cubic/linear comb with the NTSC line comb, cross-colour
  averaging, the 9-tap equalizer, plateau/RGBA conversion and reciprocal
  reconstruction; the display retains the single-row luma + two-pass UV NEON
  NV12 scaler and per-row acquire fence.
  Offline replay on the canonical phase-I8 fixture (`--despiker neighbor`)
  improves multiburst relative contrast from old v41
  `1.0/0.60/0.32/0.14/0.043/0.041` to
  `1.0/0.904/0.848/0.833/0.855/0.520`; staircase RGB is
  `20.0/65.9/116.5/164.3/212.8/255.0` with luma std `0.08/1.27/0.60/0.63/0.71/0.0`;
  cyan-green chroma 10-90 width is `3.9/4.3` source samples and W75 neutral
  chroma is 0. The 1->2 seam undershoot mean/max improves from 1.6/9.7 to
  `0.1/9.3` per-frame (per-row 1->2 under mean/max `0.28/27`), black->W75
  edge width is `1.63` src samples, and dark step-1 chroma blotches drop from
  66 max spread / 1.84 % >5 codes to `9 / 0.01 %`. 75% bar saturation ratios
  (Y/C/G/M/R/B) are `0.80/0.94/1.08/1.19/1.03/1.26` with red clip fraction
  `0.0` (was `1.0`); the live source itself carries RXDFE 10 MHz filter/DC
  gain and phase distortion, so a bench-specific trim is intentionally not
  enabled. Residual gaps vs N3/G3: full-width cubic vs center-only cubic,
  direct N3/G3 decode comparison on the same fixture unavailable host-side,
  and optical glass-to-glass/tearing still requires external measurement.
  Live E3T measurements with two pixel workers (split 364, halo 52): daemon
  threads ~22 % USB main, ~89 % worker 0, ~87 % worker 1, ~70 % raw demod;
  display main ~18 % on CPU2 with in-place strip scaling. The display tracks
  `fields_done` at 60 fields/s with `fields_incomplete=0`, `fail=0`,
  `fps=60`, `locked=1`, `rows=240`, and daemon fields/published matched over
  the final soak. Final canonical `tg dev build --platform=zv900 --only=analog`
  artifacts: `analog_g2` 44,000 B SHA-256 `7962e913...` and
  `analog_g2_daemon` 207,568 B SHA-256 `2ef8f019...`.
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
