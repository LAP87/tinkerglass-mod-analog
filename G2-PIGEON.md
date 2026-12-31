# Goggles 2 (`zv900`) Pigeon analog path — status and integration notes

The Goggles 2 uses a Pigeon radio with CEVA X1643/XC4500 DSPs, not the
Sparrow2 radio this mod drives on the Goggles 3 and N3. The validated bench
image is built from the `10.00.81.84` `pigeon_wm169` layout, which matches the
unit's own `10.00.81.98` `/vendor/modem_firmware/pigeon_wm169/cp.img`; pass it
with `--cp-img` together with the unit's normal/info images (the active
`za530` cp.img layout is still unsupported). An in-goggle analog mod for G2 is
not part of this build yet. This document records the validated host-assisted
G2 solution and the blockers for packaging it as a standalone Tinkerglass mod.

The working G2 implementation lives on OpenDJI branch
`perf/g2-analog-60fps-stable` (`bffb7d0` and earlier commits), with the full
bench record in
`findings/sdr/g2-pigeon-analog-rx-and-display.md#2026-12-31-live-dmi_10_tx-priority-fix-90-s-strict-gate-and-600-s-soak`
and the operator guide in `docs/guides/g2-analog.md`.

## What runs today (host-assisted, receive-only)

1. **Volatile Pigeon images from the unit's own firmware.** From stock
   `normal.img`, `cp.img`, `info.img`, the OpenDJI patch builder creates
   plaintext volatile images loaded through LK mode 0 with no `modem-pub_key`
   and no permanent writes to `/vendor`, partitions, `/system` or `/cali`.
   `cp.img` carries:
   - the read-only RTA7 IQ-ring mailbox hook at `0x10230c00` (3426 B, 4 KiB
     window zero-filled and size-guarded);
   - the cacheable RXDFE ring descriptor (`0x00014c32`);
   - the X164 AGC update NOPs (`--freeze-agc`), removing the 2 ms DFE pauses;
   - `DMI_10_TX` task priority 24 -> 30 at RTOS VA `0x102602ec`
     (`0x00180004` -> `0x001E0004`), keeping stock HLC priority 27. This stops
     the continuous stream hook from starving CP channel tasks and exhausting
     the shared DMI message pool (`p_out_sig` NULL assertion after ~70–100 s
     on the earlier image).
2. **G2-side daemon and display.** `pigeon_sdr_daemon` consumes the 15.36
   MSPS phase-I8 USB stream, publishes the 640×360 canvas, and runs the
   bounded 1.5/2.0 ms deletion repair. `mod_display_hook` plus
   `mod_g2_video0` render directly to VIDEO0 (NV12, 2048-byte stride) under
   the stock UI; the daemon builds with bit-exact fast blit on by default.
3. **Bench result (2026-12-31, LIVE).** 60 s and 90 s strict gates passed at
   ~59.9–60 fps with zero placement/corruption anomalies. A 600 s strict gate
   passed: 35,893 canvas frames, field-ID rate 59.92 fps, published 59.93/s,
   VIDEO0 59.825/s over 596.7 s, `gap_len_held=0`, `gap_unavailable=0`,
   `gap_stat.unverified=0`, `gap_stat.fuse=0`; Pigeon stayed up 779 s with no
   CP crash and pool 1 free space matched baseline. Audio was kept muted and
   `/cali` was read-only; stock Pigeon/`dji_glasses` was restored after the
   run.
4. **Latency boundary.** Full-frame live `age_us` (canvas ready -> VIDEO0
   push) averaged ~8.5 ms (max 19–27 ms), excluding panel latch/scanout and
   optics. The offline model gives full-frame worst 32.85 ms and strips-8
   worst 24.49 ms at the measured 9.992 ms panel. A live strips-8 run overloaded
   the G2 under observer load (sender overruns, 54 fields/s, repair
   `gap_len_held=4`/`unverified=8`) and was reverted; optical glass-to-glass
   below 25 ms still needs synchronized high-speed camera/photodiode capture.

## Why it is not yet a standalone Tinkerglass mod

- The Pigeon CP hook/AGC/priority patches are in a **volatile image loaded by
  host LK fastboot**; a CP reboot otherwise returns to stock. There is no
  validated runtime upload path from inside G2 and the mod compatibility rules
  correctly forbid writing `/vendor`/boot/partition data.
- The Tinkerglass G2 runtime (`users/LAP87/g2-support` in the main repository)
  is a data-only layout with no `/vendor` writes, no USB mode, and G2
  compatibility rules reject `/dev/mem`/`devmem` in mod sources. The current
  G2 implementation also runs a raw-usbfs sender/daemon on the Pigeon AP and
  uses `pigeon_adb`, which is outside the current mod SDK surface.
- Tinkerglass G2 documentation marks fullscreen/video-plane applications as
  not yet validated; the OpenDJI G2 display path uses its own preload hook
  (`mod_display_hook` + `mod_g2_video0`) and stock libduml calls rather than
  the current `core.display` path.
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
