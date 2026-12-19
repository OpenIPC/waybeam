# Known Issues

## Maruko: encoder stall after output disable/re-enable

**Status:** Open
**Backend:** Maruko only (Star6E unaffected)
**Discovered:** 2026-04-11 during API test suite run

### Symptom

When `outgoing.enabled` is set to `false` (output disable) and then back
to `true` (re-enable), the Maruko encoder stops producing frames. The
stream loop logs `waiting for encoder data...` repeatedly and eventually
aborts with `ERROR: no encoder data received; aborting stream loop`.

After this failure, the MI VENC kernel module is left in a bad state —
subsequent venc restarts (without device reboot) also fail to produce
frames.

### Impact

- API test suite section 11 ("Output Enable/Disable Toggle") fails on Maruko
- The test suite's cleanup/restore logic cannot run after the failure,
  leaving `outgoing.enabled=false` and `verbose=false` in the live config
- Requires device reboot to recover

### Root cause (preliminary)

The Maruko output disable path reduces FPS to 5 (idle mode) and unbinds
the VENC channel. On re-enable, the rebind or FPS restore does not
properly restart the encoder pipeline. The MI_VENC_StartRecvPic call
may succeed but the SCL→VENC bind is not re-established, so no frames
flow to the encoder.

Star6E does not have this issue because its VPE→VENC bind path handles
the rebind correctly.

### Workaround

Reboot the device after encountering this failure:
```
reboot
```

### Reproduction

```bash
# With venc running on Maruko (192.168.2.12):
wget -q -O- 'http://192.168.2.12:80/api/v1/set?outgoing.enabled=false'
sleep 2
wget -q -O- 'http://192.168.2.12:80/api/v1/set?outgoing.enabled=true'
# Stream will not resume — check /tmp/waybeam.log for "waiting for encoder data"
```

## Star6E: pipeline latency limits (hardware, not bugs)

**Status:** Closed (hardware limit)
**Backend:** Star6E only (Maruko's H26x core accepts a ring bind)

- **The VENC input port takes FRAME_BASE only.** The i6e MHE H.264/H.265
  core reports `SupportRing=0`, so its input bind mask is `0x01`; the VPE
  output mask is `0x1d`. A VPE->VENC REALTIME or HW_RING bind therefore fails
  with `MI_ERR_SYS_NOT_SUPPORT` (`0xA0092008`), whatever the call order or
  `u32BindParam`. Do not retry it unless SigmaStar ships MHE firmware with
  ring input. The VPE->VENC bind stays `I6_SYS_LINK_FRAMEBASE`
  (`star6e_pipeline.c`).
- **VENC `RING_ONE_FRM` input with a FRAMEBASE bind stalls the pipeline.**
  `MI_VENC_SetInputSourceConfig` accepts the mode (returns 0), but the
  combination is invalid.
- **Baseline:** FRAMEBASE capture-to-wire latency is 5.9 ms at 1440x1080@90
  (SSC30KQ, IMX335, H.265 CBR 8192 kbps), measured as
  `monotonic_us() - stream->packet[0].timestamp` at RTP send, averaged per
  second. Setting VIF `frameLineCnt` alone gave 5.8 ms, no gain.

(from the former LOW_DELAY_PIPELINE.md and REALTIME_PIPELINE_INVESTIGATION.md)

## Star6E: stabilization limits

**Status:** By design
**Backend:** Star6E only

- **Dual recording is downgraded.** With `video0.framing` set to a stab
  preset, `record.mode=dual` starts no ch1. The recorder still runs, and
  writes one recording of the stabilized main stream (ch0) at the main-stream
  bitrate, not `record.bitrate`. The log says `dual recording downgraded to
  single-channel` (`star6e_pipeline_start_dual()`).
- **The debug OSD moves with the picture under `framing=stab-fill`.** It
  composites on VPE port0, before the compose shifts the frame. For an OSD
  fixed to the screen use waybeam_hub's `osd_render`, which composites after
  the shift. Both use the single `MI_RGN` device, so run one or the other.

(from the former STABILIZATION_TEST_PLAN.md)
