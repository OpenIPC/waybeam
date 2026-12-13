# Star6E single-PID (in-process) reinit — findings

**Status: solved (2026-12-13, 0.96.29).** The in-process rebuild failure was a
userspace bug, not a driver requirement. `MI_VIF_SetDevAttr` reads 52 bytes and
our `i6_vif_dev` was 48 (fixed in 0.96.26), so the last word, `multiDevMap`,
came from the stack. Since 0.96.29 Star6E rebuilds the pipeline in-process for
pipeline-only config changes (`src/star6e_runtime.c`, "Reinit") and keeps the
fork+exec respawn (`src/venc_respawn.c`) for everything else.

The 2026-06-07 negative result is kept below because its failure signature is
exactly this bug's.

## Root cause

- `MI_VIF_SetDevAttr` copies 52 bytes from its argument; the disassembly is in
  `MI_STRUCT_SIZES.md`. Before 0.96.26, `i6_vif_dev` was 48 bytes.
- In the shipped build, nothing in `star6e_pipeline_start` writes the stack
  slot just past `dev` before the call. Its value is whatever the caller's
  frames left there.
- On a cold start that happened to be a value the driver takes. On the
  in-process path, called from a different frame, it was a library pointer.
  The driver refuses it:
  `MI_VIF_IMPL_SetDevAttr: workmode 3, multidevmap -1229060940, not support`
  (`0xb6be04b4`). It only prints `multidevmap` when it refuses the value, so
  a healthy start never shows it.
- With the VIF device never set up, everything after follows: ISP readiness
  timeout, `CmdLoadBinFile failed -1`, VIF `layout type 2, bindmode 4 not sync
  err`, no frames. `star6e_pipeline_start` still returns success.

## Evidence (IMX415 on SSC338Q, 2026-12-13)

Bench spike: on reinit, stop the pipeline and start it again in the same
process (MI_SYS, the MI libraries and httpd kept). The mode cycled 0→1→2→3
through `/api/v1/set?sensor.mode=`, with a reboot before each arm.

| arm | build | result |
|---|---|---|
| (a) | master (48-byte struct) | fails on the first rebuild, with the signature above |
| (b) | with the 52-byte struct | 24/24 pass, 453–617 ms each; fds and RSS flat; picture clean. 8/8 with audio and dual recording on. |
| (c′) | (b) without the VIF field (the RcParam and AE-status fixes kept) | fails on the first rebuild; the kernel prints the `multidevmap` line |
| (c) | (b) with `multiDevMap` forced to `0xb6be04b4`, fresh process | no frames; without the forced value it streams again |

The shipping code (0.96.29) was verified through its real paths:
- 12 `sensor.mode` switches;
- `video0.size` 1280x720 → 1920x1080 → back;
- SIGHUP and `/api/v1/restart` with nothing changed;
- a live bitrate write followed by a mode switch.

Each one rebuilt in 434–650 ms, the same process with flat fds and RSS, and
the first frame 0.7–0.85 s after the request. A respawn takes ~20 s.

The same board with an IMX335 (venc's `sensor_imx335_star6e`), from a cold
boot: 24 `sensor.mode` switches over all six modes (2560x1920@30 to
1600x900@144, including 1920x1080@120). Each one rebuilt in 357–609 ms with
the first frame 431–820 ms after the request, the same process, fds and RSS
flat, and no VIF/ISP error in dmesg. The picture was clean afterwards.

## What still respawns, and why

The rebuild covers what was tested: `sensor`, `image`, `video0`, `isp` and
`record` keys, with audio on or off but unchanged. These still respawn:

- **`audio.*`**: the AI device persists across the stop.
- **`record.mode`**: adds or removes the dual channel; untested in-process.
- **`outgoing`, `system`, `discovery`, `debug`, `fpv` and `snapshot`**: untested in-process.
- **Any change while detect is or was active**: IPU state; see the comment at `star6e_controls_service_detect_reload()`.

The decision reloads the config from disk and compares it with the config
the pipeline was built from. A key outside the list that was changed live
since then also forces one respawn, and the respawned process starts a new
baseline.

Two guards cover a rebuild that goes wrong:
- **No frame within 3 s of the rebuilt pipeline starting:** a cold-VIF respawn. Verified by forcing the bad
  `multiDevMap` into one rebuild: the rebuild took 4955 ms, the respawn
  followed, and it streamed.
- **Stop plus start not done in 10 s:** a deadline thread reboots
  (`sysrq-b`), the teardown watchdog's own last resort. Not triggered in any
  run.

**Not covered:** other sensors (only IMX415 and IMX335 were run), and
in-process rebuilds with dual recording turned on or off (`record.mode`
respawns).

## The 2026-06-07 investigation (historical, imx335 @ 192.168.1.13)

That investigation reset every lever it could reach, and none helped,
because the struct was still 48 bytes:

| Reset strategy | Result then |
|---|---|
| `MI_ISP_DisableUserspace3A(0)` before VPE destroy | No wedge; fd/RSS flat over 14 reinits, but the stream was dead from cycle 2 (ISP readiness timeout, VIF not sync). |
| `MI_SYS_Exit` + `MI_SYS_Init` in the same PID | Re-inits cleanly (the old `MI_DEVICE_Open` hang is gone), but ISP/VIF still fail. |
| Close `/dev/mi_vif` + `/dev/mi_vpe` in-process | Does not deadlock (the PR #120 deadlock is `/dev/mi_sys`-specific), but the rebuild still wedges. |
| `dlclose` + `dlopen` all MI vendor libs | Completes, but `star6e_pipeline_start` still hangs. |

Its conclusion, that the VIF/VPE/ISP channel state is pinned to the task and
only `execv` releases it, is withdrawn. These corrections from it still hold:
- The MMU read-fault storm (`ClientId=0x15`) is fixed (PR #126).
- A second `MI_SYS_Init` in one PID no longer hangs.
- The `/dev/mi_*` close deadlock is `/dev/mi_sys`-specific.
