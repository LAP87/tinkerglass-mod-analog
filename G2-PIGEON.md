# Goggles 2 (`zv900`) Pigeon analog path — status and integration notes

The Goggles 2 uses a Pigeon radio with CEVA X1643/XC4500 DSPs, not the
Sparrow2 radio this mod drives on the Goggles 3 and N3. The OpenDJI patcher
now auto-detects both Pigeon CP layouts (`wm169` 10.00.81.84 and `za530`
10.00.81.98/39158), rejects mixed layouts, and was live-validated on this
bench unit with its own active `za530` `/vendor/modem_firmware/pigeon/cp.img`
(`--cp-img` remains available for the wm169 container). An in-goggle analog
mod for G2 is not part of this build yet. This document records the validated
host-assisted G2 solution and the blockers for packaging it as a standalone
Tinkerglass mod.

The working G2 implementation lives on OpenDJI branch
`perf/g2-analog-60fps-stable` (latest `9d48e0a`, including the live `za530`
validation and strip-retry fixes), with the full bench record in
`findings/sdr/g2-pigeon-analog-rx-and-display.md`
(`2026-12-31-live-dmi_10_tx-priority-fix-90-s-strict-gate-and-600-s-soak`,
`2027-01-01-live-strips-8-strict-gate-pass`) and the operator guide in
`docs/guides/g2-analog.md`.

## What runs today (host-assisted, receive-only)

1. **Volatile Pigeon images from the unit's own firmware.** From stock
   `normal.img`, `cp.img`, `info.img`, the OpenDJI patch builder creates
   plaintext volatile images loaded through LK mode 0 with no `modem-pub_key`
   and no permanent writes to `/vendor`, partitions, `/system` or `/cali`.
   The `za530` active image was live-patched from the unit's own dump
   (`sha256 1caa2b3c…`, 6,318,496 B; `--freq 5658 --lock-5g8-search
   --freeze-agc`) and locked at 5658 MHz. `cp.img` carries:
   - the read-only RTA7 IQ-ring mailbox hook (3426 B, 4 KiB window
     zero-filled and size-guarded; relocated to the `za530` cave on `za530`);
   - the cacheable RXDFE ring descriptor;
   - the X164 AGC update NOPs (`--freeze-agc`), removing the 2 ms DFE pauses;
   - `DMI_10_TX` task priority 24 -> 30 (`0x00180004` -> `0x001E0004`),
     keeping stock HLC priority 27. This stops the continuous stream hook
     from starving CP channel tasks and exhausting the shared DMI message
     pool (`p_out_sig` NULL assertion after ~70–100 s on the earlier image).
2. **G2-side daemon and display.** `pigeon_sdr_daemon` consumes the 15.36
   MSPS phase-I8 USB stream, publishes the 640×360 canvas, and runs the
   bounded 1.5/2.0 ms deletion repair. `mod_display_hook` plus
   `mod_g2_video0` render directly to VIDEO0 (NV12, 2048-byte stride) under
   the stock UI; the daemon builds with bit-exact fast blit on by default.
   Rolling-strip mode (`--strips 8` + `g2-video0-inplace`) offloads band
   publication to the pixel worker, retries torn band reads at field
   boundaries, and lets the mod write only changed bands in place.
3. **Bench results (2026-12-31 and 2027-01-01, LIVE).** 60 s and 90 s strict
   gates passed at ~59.9–60 fps with zero placement/corruption anomalies, and
   a 600 s strict gate passed full-frame (35,893 canvas frames, field-ID rate
   59.92 fps, published 59.93/s, VIDEO0 59.825/s over 596.7 s,
   `gap_len_held=0`, `gap_unavailable=0`, `gap_stat.unverified=0`,
   `gap_stat.fuse=0`; Pigeon up 779 s, CP message pool free space unchanged).
   Strips-8/in-place strict gates then passed on both containers:
   - `wm169`, 60 s (`strip_strict60_consolehb2.json`): canvas 59.93 fps
     (3597 fields), published 59.951/s, VIDEO0 strips 59.944 fields/s over
     60,974 ms, `anomalies=0`, `disp_frames=0`, `corrupt_frames=0`,
     `disp_valid_min=15`, `strip_missing=0`, `strip_incomplete=0`,
     `strip_retries=0`, `strip_repairs=16`, `gap_unavailable=0`, sender
     `ovr_sum=0`, `bk_max=39`, `to=0`.
   - active `za530`, 60 s (`strip_strict60_za530_3.json`): canvas 59.94 fps
     (3597 fields), published 59.934/s, VIDEO0 strips 59.939 fields/s over
     60,745 ms, `anomalies=0`, `disp_frames=0`, `corrupt_frames=0`,
     `disp_valid_min=15`, `strip_missing=0`, `strip_incomplete=0`,
     `strip_retries=0`, `strip_repairs=31`, `gap_len_held=1` unchanged,
     `gap_unavailable=0`, `gap_stat.unverified=4`/`fuse=0` unchanged,
     sender `ovr_sum=0`, `bk_max=38`, `to=0`, `ring_ms_max=12.6 ms`.
   Audio was kept muted and `/cali` read-only; stock Pigeon/`dji_glasses` was
   restored after each run.
4. **A first volatile bringup is not always stable.** On `za530`, a first
   volatile LK load can race the stock `dji.sdrs_agent`/USB re-enumeration
   and fall back to a stock re-flash. The same transient occurred with the
   unpatched stock `za530` container and with a retry staying online; verify
   the Pigeon ADB node before treating the image as bad.
5. **Latency boundary.** Full-frame live `age_us` (canvas ready -> VIDEO0
   push) averaged ~8.5 ms (max 19–27 ms), excluding panel latch/scanout and
   optics. The offline model gives full-frame worst 32.85 ms and strips-8
   worst 24.49 ms at the measured 9.992 ms panel. Optical glass-to-glass
   below 25 ms still needs synchronized high-speed camera/photodiode capture.
   A rare host/E3T USB backpressure outlier (`ovr=101`, `bk=105`,
   `usb_wait_ms=185` with `console_hb` absent) was seen under observer
   polling; a follow-up E3T daemon revision adds a separate status thread,
   real-time thread priorities, a 32-deep phase URB ring and a 2 MiB phase
   ring to absorb transient stalls.

## Why it is not yet a standalone Tinkerglass mod

- The Pigeon CP hook/AGC/priority patches are in a **volatile image loaded by
  host LK fastboot**; a CP reboot otherwise returns to stock. There is no
  validated runtime upload path from inside G2 and the mod compatibility rules
  correctly forbid writing `/vendor`/boot/partition data. A host-assisted
  companion step (pull the unit's own Pigeon images, patch locally, load
  volatile images through LK) is still required.
- The Tinkerglass G2 runtime (`users/LAP87/g2-support` in the main repository)
  is a data-only layout with no `/vendor` writes, no USB mode, and G2
  compatibility rules reject `/dev/mem`/`devmem` in mod sources. It currently
  supports only build `10.00.81.84` (`01.12.0000`); this bench unit is
  `10.00.81.98` (`01.15.0000`), so its runtime refuses the unit read-only
  until that build is added and validated.
- The current G2 implementation runs a raw-usbfs daemon on E3T and a L1-LUT
  sender on Pigeon AP0, using `pigeon_adb` to reach Pigeon; that is outside
  the current mod SDK surface (`g2.usb-mode` also rejects `/dev/usb-ffs`
  strings in built mod artifacts, while the Pigeon-side sender targets it).
- Tinkerglass G2 documentation marks fullscreen/video-plane applications as
  not yet validated; the OpenDJI G2 display path uses its own preload hooks
  (`mod_display_hook` + `mod_g2_video0`) and stock libduml calls rather than
  the current `core.display`/`tg_ui` path.
- The Sparrow2 hook in this repository (`hook/hook.c`) targets a different
  radio/DSP architecture and cannot be reused for Pigeon X1643.

## Follow-up integration work

1. Certify VIDEO0/full-screen rendering inside the Tinkerglass G2 runtime and
   expose it through the mod SDK (or port `mod_g2_video0` to the SDK).
2. Decide a supported Pigeon image-bringup flow: either a host-assisted
   companion step (as in OpenDJI) or a verified runtime load path that does
   not touch permanent storage.
3. Port the G2 daemon/channel/UI pieces into this mod's preload/bins layout,
   respecting the G2 static compatibility rules (`tg dev check --target=g2`),
   audio/inactivity mute requirements, and receive-only constraints.
4. Re-run the strict 60 fps/placement gate, long soak and synchronized optical
   latency measurement on G2 before declaring a platform in `mod.json`.
