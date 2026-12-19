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

The CUS3A handoff fires 1 s after ISP bin load: AE goes back to the ISP's
internal algorithm, which runs in firmware at near-zero ARM CPU cost, and AWB
stays in the CUS3A engine (`star6e_pipeline_cus3a_tick()`). The supervisory
thread adds only the overhead of reading stats and (rarely) writing limits.

AWB in `auto` mode is the userspace loop in `src/star6e_awb.c`, paced by
`isp.awbFps` (default 15). With `isp.awbFps` 0, or if the loop fails to start,
a fresh start leaves AWB on the ISP-internal algorithm. An in-process rebuild
does not: ownership set by an earlier loop is kept, so nothing drives AWB and
white balance stays where it was until the process restarts (known bug:
`g_awb_userspace` in `src/star6e_pipeline.c` is not reset). The i6e
ISP-internal AWB latches its first estimate and never tracks, which is why the
loop exists (HISTORY 0.56.0; the old `[MI_ISP_CUS3A_Enable] AE = 1, AWB = 0`
log line meant exactly that). `ct_manual` pins a colour temperature through the
ISP AWB API and turns the loop off.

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

1. At ISP bin load, CUS3A is enabled for AE and AWB (`{1,1,0}`)
2. After 1 second, the handoff: `{0, awb_userspace, 0}`, i.e. AE returns to
   the ISP's internal algorithm. `awb_userspace` is 1, and AWB stays in CUS3A,
   only in `auto` with `isp.awbFps` above 0 and the AWB loop started
3. The ISP's internal AE runs autonomously within the supervisory limits
4. With `awb_userspace` 1, the userspace AWB loop (`src/star6e_awb.c`) owns
   white balance

## Maruko Backend

Maruko runs one AE mode, paced native 3A (HISTORY 0.22.0):

1. `MI_ISP_CUS3A_Enable(1,1,0)` brings up the vendor AE and AWB (AF off),
   then `MI_ISP_EnableUserspace3A` starts the stock userspace-3A stack
   (CUS3A framework, native vendor algorithms and the ISP-API agent). The
   agent feeds the IQ bin calibration to the algorithms and carries every
   apply to the hardware (`maruko_enable_cus3a()` in `maruko_pipeline.c`).
2. AE and AWB converge at full rate for about 3 s.
3. The pacer thread calls `CUS3A_SetRunMode(OFF)` to stop the per-frame
   auto-run, then ticks the same converged algorithm with `CUS3A_RunOnce`
   at sensor fps/3, floor 30 Hz (`maruko_ae_pacer_thread()`).

If a CUS3A symbol the pacer needs is missing, or its thread does not start, the
vendor auto-run stays on: the image is right, but at the full-rate CPU cost.
The startup log says which one runs: `AE mode: paced native 3A` or `AE mode:
native full-rate`.

Measured at 1080p100: 70.0% of the core with full-rate native 3A, 39.4%
paced, at full vendor image quality. The supervisory limits thread
(`isp.aeFps`, `isp.gainMax`) runs beside it as on Star6E.

Dead ends, measured on I6C:

- **CUS3A INJECT run-mode.** `MI_ISP_CUS3A_InjectModeEnable(1)` makes the
  ISP-API agent's mid-layer silently drop every exposure apply. Removing the
  agent instead (inject mode without `EnableUserspace3A`) cut CPU but lost
  AWB and broke metering. Paced `RunOnce` in run-mode OFF keeps the agent's
  apply path and gets the CPU saving. (from the former
  MARUKO_CUS3A_INJECT_MIGRATION.md; HISTORY 0.22.0)
- **IQ-API NR/WDR bypass.** Turning off `nr3d`, `nr_despike`, `nr3d_ex` and
  `wdr` through the IQ API at 100 fps moved system busy from 66.2% to 65.3%
  and `IspMidThreadWq` from 13.0% to 12.9%, within noise. The IQ enable flags
  set a module's strength, not the per-frame ISP control-plane work. (from the
  former MARUKO_CPU_PROFILE.md; HISTORY 0.22.0)

The userspace AE that used to run under `isp.aeEngine=custom` (a 15 Hz loop
in `src/maruko_cus3a.c`) was removed in 0.22.0.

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
