# AE/AWB CPU Tuning (Star6E + Maruko)

This document describes the 3A (AE/AWB) processing strategy in the standalone
`venc` encoder.

## Supervisory AE Thread

There is one AE path per backend: the SDK firmware/bin AE drives
convergence, and a supervisory thread beside it enforces the gain/shutter
limits at `aeFps` Hz. On Maruko the vendor AE+AWB is additionally paced at
sensor fps/3 after convergence. The historical `isp.aeEngine` selector
(`"custom"` userspace AE) was retired in 0.22.0 (Maruko) / 0.47.0 (Star6E)
and the key removed in 0.96.1; a stray `aeEngine` in a config is ignored.

### How It Works

The ISP's internal AE stays in NORMAL state at all times.  The supervisory
thread monitors HW statistics and enforces constraints via
`MI_ISP_AE_SetExposureLimit()`:

1. **Startup**: Reads the ISP bin's default exposure limits as a baseline.
   If `gainMax` or `shutter_max_us` are configured, tightens the limits
   via a single `SetExposureLimit` call.
2. **Loop** (at `aeFps` Hz, default 15): Reads HW stats for avg_y
   monitoring.  If `shutter_max_us` or `gainMax` have changed at runtime
   (e.g. via the HTTP API), reads current limits, updates the changed
   field, and writes back.  Only calls `SetExposureLimit` when a limit
   actually changes — never spams it.
3. **Logging**: Every 5 seconds, logs avg_y, current shutter/gain, and
   ISP AE state (should always be "normal").

The CUS3A handoff (`enable(1,1,1)` -> 1s delay -> `enable(0,0,0)`) fires
normally after ISP bin load.  After handoff, the ISP's internal AE runs
autonomously in firmware at near-zero ARM CPU cost.  The supervisory thread
adds only the overhead of reading stats and (rarely) writing limits.

AWB is handled entirely by the ISP's internal AWB.  The `awbMode` control
(`auto` / `ct_manual`) in `star6e_controls.c` works independently of this
thread via direct ISP AWB API calls.

### Configuration

All settings are in the `isp` section of `/etc/waybeam.json`:

| Field | Default | Description |
|-------|---------|-------------|
| `aeFps` | `15` | Supervisory thread rate in Hz (0 = thread off) |
| `gainMax` | `0` | Max sensor gain cap (0 = use ISP bin default) |

Shutter cap is auto-derived from sensor FPS (`1000000 / fps`) and can be
overridden at runtime via the `isp.exposure` API control.

Example — supervisory AE with gain cap:
```json
{
  "isp": {
    "aeFps": 15,
    "gainMax": 10000
  }
}
```

### Interaction with Exposure API

Setting `isp.exposure` via the HTTP API updates both the ISP's exposure
limit (via `cap_exposure_for_fps`) and the supervisory thread's shutter cap
in real time.  Setting `isp.exposure=0` resets to the FPS-derived default.

### Interaction with Gain Max API

Setting `isp.gainMax` via the HTTP API updates the supervisory thread's gain
cap.  The thread picks up the change on its next cycle and writes it via
`SetExposureLimit`.  A value of 0 means "use ISP bin default" (no cap).

### Monitoring

The thread logs status every 5 seconds:
```
[cus3a] 300 frames, 2 limit writes, shutter=1306us gain=10240 avgY=132 isp_ae=normal
```

At startup it reads the ISP bin baseline and logs initial constraints:
```
[cus3a] ISP bin limits: gain 1024-32768, isp_gain max 1024, shutter 150-33333us
[cus3a] ISP AE state: NORMAL
[cus3a] initial limits: maxShutter=8333us maxGain=10000
[cus3a] supervisory thread started: 15 Hz, shutter cap 8333us, gain cap 10000
```

### Why Not Custom AE?

The previous implementation (pre-supervisory) used `MI_ISP_CUS3A_SetAeParam()`
to drive exposure directly from the thread.  Live hardware testing proved this
API does NOT write to sensor registers — the sensor stays frozen at whatever
the ISP set before the custom thread took over.  The ISP's internal AE in
NORMAL state is the only thing that actually drives the sensor.

`MI_ISP_AE_SetExposureLimit()` is the only working API for influencing exposure
— it modifies the bounds the ISP's internal AE operates within.

## SDK AE handoff (Star6E)

1. CUS3A is enabled (1,1,1) at startup
2. After 1 second, CUS3A is disabled (0,0,0) — the "handoff"
3. The ISP's internal AE continues running autonomously
4. AWB runs via the ISP's internal callbacks at frame rate

## Maruko Backend

Maruko keeps CUS3A enabled (1,1,1) permanently — the ISP pipeline requires
it for frame processing at >=60fps (without it, the ISP FIFO stalls).

> **Correction (2026-07):** the sentence that used to follow — "The
> supervisory thread is Star6E-only; Maruko uses the ISP's internal AE/AWB at
> all times" — was **wrong** at the time. With the since-removed
> `isp.aeEngine=custom` Maruko DID run a
> supervisory thread that drove AE in userspace (a hand-rolled 15 Hz loop in
> `src/maruko_cus3a.c`). That custom path was the CPU-saving "throttle" measured in
> `MARUKO_CPU_PROFILE.md`, and its quality defects (colour shift + AE steps)
> and fixes are in `MARUKO_AE_IMPROVEMENT_BRAINSTORM.md`.

## Automatic Exposure Cap

Both backends automatically cap `maxShutterUs` to `1000000 / fps` after ISP
bin load.  This prevents the ISP bin's default shutter limit (often 10ms)
from throttling high-fps modes.  The cap applies regardless of AE mode
(supervisory or legacy).

```
> Exposure cap: maxShutter 10000us -> 8333us (for 120 fps)
```

## Notes

- The supervisory thread uses ~90 KB heap (AE stats buffer only — no AWB
  stats needed).
- All ISP symbols are resolved via `dlsym` — no build-time dependency on
  specific SDK versions.
- AE struct layout was verified via hex dump on Star6E imx335.  The
  `CusAEInfo_t` struct has 3 reserved u32s before actual fields (SDK-specific).
