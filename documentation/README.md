# Documentation Index

The canonical place for waybeam project documentation. Plans and worklogs do
not stay here once their work is done or dropped: what they established goes
into one of the documents below, and `HISTORY.md` records the change.

Where a document and the code disagree, the code is right; fix the document.

## Contracts

- `documentation/HTTP_API_CONTRACT.md`: the HTTP API (endpoints, payloads,
  status codes, mutability). Updated in the same PR as any API change.
- `documentation/RTP_SIDECAR_PROTOCOL.md`: the sidecar telemetry wire format.
- `documentation/CONVENTIONS.md`: coding style and naming rules.

## Backends

- `docs/CV610_BACKEND.md`: the CV610 backend (sensors, modes, build, the
  supported control surface, the device matrix and release gate).
- `documentation/SSC338Q_CV610_ENCODER_CAPABILITIES.md`: the SigmaStar and
  CV610 encoder APIs compared, by evidence tier.
- `documentation/SIGHUP_REINIT.md`: SIGHUP respawn and the Star6E in-process
  rebuild.
- `documentation/STAR6E_SINGLE_PID_REINIT_FINDINGS.md`: why Star6E rebuilds in
  one process, and what it must release.
- `documentation/DUAL_VENC_TEARDOWN.md`: Star6E teardown ordering with a
  second encoder channel.
- `documentation/MI_STRUCT_SIZES.md`: SigmaStar MI struct sizes and the
  asserts that pin them.
- `documentation/PROC_MI_MODULES_REFERENCE.md`: reading Star6E `/proc/mi_modules`.
- `documentation/MAJESTIC_MI_IOCTL_MAP.md`: Maruko MI ioctls, decoded from majestic.

## Sensors and modes

- `documentation/CV610_IMX335_2LANE_FPS_TESTS.md`: IMX335 two-lane modes on
  CV610 and the measured limits behind them.
- `documentation/STAR6E_IMX335_MODES.md`, `documentation/STAR6E_IMX415_MODES.md`,
  `documentation/STAR6E_IMX415_HEADROOM.md`: Star6E mode tables and timing.
- `documentation/MARUKO_IMX335_MODES.md`, `documentation/MARUKO_IMX415_1485_MODES.md`:
  Maruko mode tables.
- `documentation/SENSOR_UNLOCK_IMX415_IMX335.md`: the cold-boot unlock for
  IMX415/IMX335 high-FPS modes.

## Features

- `documentation/SD_CARD_RECORDING.md`: recording, rotation, dual and
  dual-stream modes.
- `documentation/AUDIO_UDP_OUTPUT_FEASIBILITY.md`: audio capture and its RTP
  output (older defaults in places; the code wins).
- `documentation/AUDIO_OUT_PLAN.md`: speaker playback (CV610).
- `documentation/ROI_INVESTIGATION.md`: the FPV ROI QP band.
- `documentation/PRECROP_ASPECT_RATIO.md`: the aspect-ratio precrop.
- `documentation/LIVE_FPS_CONTROL.md`: live FPS on Star6E (bind decimation).
- `documentation/AE_AWB_CPU_TUNING.md`: AE/AWB runtime knobs and their CPU cost.
- `documentation/DEBUG_OSD_PLAN.md`: the debug OSD's drawing API.
- `documentation/MARUKO_IPU_DETECTION.md`: YOLO detection on Maruko.
- `documentation/STAR6E_CPU_PROFILE.md`: reading Star6E CPU use.

## Operations

- `documentation/KNOWN_ISSUES.md`: open issues and hardware limits.
- `documentation/CRASH_LOG.md`: SoC crashes and hangs, and how to log one.

## In review

- `documentation/CTL_SOCKET_SPEC.md`: the control socket spec. Deleted when the
  feature merges; its contract moves to `HTTP_API_CONTRACT.md`.

## Elsewhere

- `HISTORY.md`: the changelog. `VERSION`: the current version.
- Default configs: `config/waybeam.default.json`,
  `config/waybeam.default.maruko.json`, `config/waybeam.default.cv610.json`.
- [SigmaStar Pudding SDK documentation](https://wx.comake.online/doc/doc/SigmaStarDocs-Pudding-0120/):
  SENSOR, VIF, VPE, VENC, SYS and ISP.
