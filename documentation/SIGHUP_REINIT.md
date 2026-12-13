# SIGHUP Reinit and Live Reload (Star6E)

## Overview

`venc` reloads `/etc/venc.json` and rebuilds its full pipeline without
operator intervention.  Sensor mode, codec, resolution, FPS, output
settings — all are honored by reload.

| Trigger | Behaviour |
|---------|-----------|
| `killall -1 waybeam` (SIGHUP) | Reload from disk, then rebuild in-process or respawn (below) |
| `GET /api/v1/restart` | Same as SIGHUP |
| `GET /api/v1/defaults` | Save defaults to disk, then the same |
| `GET /api/v1/set?<MUT_RESTART>` | Save field to disk, then the same |
| `GET /api/v1/set?<MUT_LIVE>` | In-place via `star6e_controls.c`, no rebuild |

Every reinit reloads the config from disk and compares it with the config
the running pipeline was built from (`star6e_runtime_try_rebuild()`):

- **In-process rebuild (since 0.96.29):** when every changed key is under
  `sensor`, `image`, `video0`, `isp` or `record` (not `record.mode`), and
  detect is off. The pipeline is stopped and started again in the same
  process; MI_SYS, the MI libraries and httpd (paused for the ~0.5 s) stay.
  Measured on IMX415: 434–650 ms, first frame ~0.8 s after the request.
- **Process-level respawn (fork+exec, the cycle below):** everything else,
  including any `audio.*` change. The log names the key:
  `> Reinit: audio.enabled changed, respawning`.
- **Fallbacks:** a rebuild with no frame within 3 s of its start-up respawns (cold VIF/VPE).
  A rebuild that hangs past 10 s reboots (`sysrq-b`).

## Why rebuilds used to respawn

The in-process rebuild failed on Star6E until 0.96.26, and the respawn below
was the workaround. The cause was `MI_VIF_SetDevAttr` reading 52 bytes from a
48-byte struct; see `STAR6E_SINGLE_PID_REINIT_FINDINGS.md`. The earlier
analysis here put it down to per-PID driver state, and that is withdrawn.
Process restart still works for any number of cycles, and it remains the path
for every change the rebuild does not cover.

## Cycle

```
star6e_runtime_handle_reinit()
  1. venc_respawn_request()
  2. set g_running = 0  ── exits the main run loop

star6e_runner_run() returns ──► backend_execute returns to main()
  3. backend_ops->teardown(ctx)  ── normal clean shutdown:
       cus3a stop, pipeline_stop, recorder/audio teardown,
       MI_SYS_Exit, VPE SCL preset, mi_deinit, watchdog fork
  4. main() checks venc_respawn_pending()  ── true
  5. venc_respawn_after_exit():
       fork() → child polls kill(parent, 0) until the parent is gone
       (after 30 s it gives up and exits: no successor), resets
       signal mask, reopens /tmp/waybeam.log,
       execv("/proc/self/exe", {"waybeam", NULL})
  6. parent returns from main() → process exits cleanly

  Child becomes the new venc with a fresh PID, runs the normal cold-
  start sequence (mi_init, MI_SYS_Init, sensor unlock, ISP bin load,
  pipeline_start, apply_startup_controls).
```

The fork happens **after** the parent's full teardown, not before.  If
the child were created earlier it would inherit the parent's MI device
fds and the kernel's per-PID cleanup wouldn't fully fire when the
parent calls `MI_SYS_Exit`.

The watchdog forked inside `star6e_runner_teardown` renames itself via
`prctl(PR_SET_NAME, "venc-wd")` so the new venc's
`is_another_venc_running()` skips it.  Without this rename the
respawned process sees a still-alive `comm == "venc"` watchdog and
exits with "venc already running".

## Bench-validated working envelope

Verified on Star6E SSC338Q + IMX335 @ `192.168.1.13`:

| Pattern | Result |
|---|---|
| Single mode change SIGHUP | works |
| Cross-mode rotation 0→1→2→3, 3 rounds (12 cycles) | 100 % pass |
| Cross-mode rotation 0→1→2→3, 6 rounds (24 cycles) | 100 % pass |
| Cycle time (SIGHUP → "Respawning" log line) | 393–795 ms |
| Cycle time (SIGHUP → new venc HTTP up) | ~13 s (cold init) |
| `dmesg` faults | 0 |

Cold init dominates the respawn latency: the HTTP API is unreachable for
~13 seconds. Pipeline-only changes avoid it with the in-process rebuild
(above). Its envelope is in `STAR6E_SINGLE_PID_REINIT_FINDINGS.md`.

## Persist hacks (still required)

`g_ai_persist` in `star6e_audio.c` keeps the kernel AI device alive
across the audio teardown call inside `pipeline_stop`.  Cycling
`MI_AI_Disable` on a kernel-tracked device deadlocks `CamOsMutexLock`,
which would hang `pipeline_stop` past the watchdog window and trigger
a sysrq-b reboot.  The kernel cleans up AI state on process exit
regardless of whether userspace called `MI_AI_Disable`, so the persist
guard is safe.

`g_isp_initialized` and `g_last_isp_bin_path` in `star6e_pipeline.c`
are cleared in `pipeline_stop`.  No load-bearing reason to skip — the
ISP/CUS3A subsystem is always paired with `MI_SYS_Exit` in the same
shutdown.

## ISP channel readiness

`MI_VPE_CreateChannel` starts ISP channel initialisation
asynchronously.  Any ISP API call before the kernel logs
`MhalCameraOpen` returns `[MS_CAM_IspApiGet][ERROR - ISP channel [0]
have NOT been created.`  Two guards prevent this:

1. `star6e_pipeline_wait_isp_channel()` polls
   `MI_ISP_IQ_GetParaInitStatus` for up to 2000 ms after a new VIF→VPE
   bind is established.
2. `star6e_pipeline_wait_isp_ready()` polls again before the ISP bin
   load writes registers.

Both timeouts kept at the original SDK-tested values — bench testing
showed cuts to 500 ms cause "ISP channel readiness timeout" warnings
on some imx335 modes.

## GCC `flatten` attribute

`star6e_pipeline_start()` is annotated with `__attribute__((flatten))`.
The SigmaStar I6E ISP driver inspects the call-stack layout at the
moment `MI_VPE_CreateChannel` is called.  At `-Os`, GCC may emit
`start_vpe()` as a separate out-of-line function, changing the stack
layout and causing `MI_ISP_IQ_GetParaInitStatus` to return error 6.
`flatten` forces all static callees inline, restoring the monolithic
stack frame the driver expects.

## Recovery

If a respawn flow somehow gets wedged (e.g. the parent's watchdog
escalates to sysrq-b because pipeline_stop hung in a kernel D-state),
the device reboots cleanly and S95venc starts a fresh venc.  See
`documentation/CRASH_LOG.md` for the `echo b > /proc/sysrq-trigger`
remote-recovery trick used during bring-up of this design.
