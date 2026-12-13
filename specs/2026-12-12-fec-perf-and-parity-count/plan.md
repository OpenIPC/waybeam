# Plan: RS parity encoder speed, and the parity amount as a packet count

Status: **Part 2 decided and implemented** (venc 0.96.24): a percent, not a
count, with a one-parity floor and a 60 % cap; see "Decision" at the end.
**Part 1 awaits hardware numbers.**  The parity drop counting fix that came
out of the same review is in the same release (`fecParityDrops`).

## Part 1: encoder speed

### What costs time

`rs_fec_encode()` runs on the real-time send thread after a frame's video
has gone out.  Ordinary P frames (about 6 sources + 1-2 parity) cost tens of
µs.  Keyframes are the problem: 0.88.3 measured a 40+10 block at 3780 B at
**4.0 ms** on a Cortex-A7, about half a frame interval at 120 fps, so the
frame after every keyframe is late.

Disassembly of the `-Os` Star6E build gives the shipped inner loop per 16 B
per (source, row) pair: one source load, one parity load, one store, 4
`vtbl`, 2 `vand`, 2 `vshr`, 3 `veor`, and no unrolling.  Findings:

- **The 1 KB tile fits L1 for every normal block.**  Each source tile is
  used for all r rows in a row, so the hot set is (r + 1) KB: 11 KB for
  40+10.  Only r >= ~30 (40+40) gets past a 32 KB L1.  *(The first review
  wrongly said the tile overflowed L1; it does not.)*
- **The likelier cost on an in-order A7 is dependency stalls.**  Nothing is
  unrolled at `-Os`, so each 16 B chunk's `vand -> vtbl -> veor -> vst`
  chain waits on the previous result.  `-O2 -funroll-loops` unrolls it 4x
  (16 `vtbl` per iteration instead of 4).
- **Each (source, row) pair reads and writes the parity row.**  Combining
  2 sources per pass halves that traffic.  4 sources per pass needs 16 table
  registers, and GCC then reloads 13 of them from the stack every 16 B:
  probably no gain.
- **The `memset` of the parity rows is a whole extra pass** that writing
  the first source's product directly (no XOR) removes.

### Candidates (in `tools/rs_bench.c`)

| # | Variant | Changes |
|---|---|---|
| v0 | shipped | baseline |
| v1 | 1 KB, 1 source, no memset | first source stores instead of XOR |
| v2 | 512 B tile, no memset | smaller tile |
| v3 | 1 KB, 2 sources per pass | half the parity-row traffic |
| v4 | 1 KB, 4 sources per pass | GCC spills the tables (see above) |
| v5 | 512 B, 4 sources | |
| v6 | adaptive tile, 2 sources | tile = 16 KB / (k + r), 256..1024 |
| v7 | adaptive tile, 4 sources | |
| v8 | 1 KB, 1 source, 2x unrolled, no memset | hand-unrolled 32 B per iteration |
| v9 | shipped source built `-O2 -funroll-loops` | compiler-unrolled 4x, no code change |

Configs: 6+1/1402, 6+2/3002, 12+2/1402, 12+3/3782, 20+5/3782, 40+10/1402,
40+10/3782, 40+40/3782.

**Verified so far:** every variant is byte-identical to the shipped encoder
on every config, both as host scalar code (x86) and as NEON under
`qemu-arm -cpu cortex-a7` with all three toolchains (Star6E gnueabihf,
Maruko musleabihf, CV610 musleabi).  **Not yet measured:** speed.  qemu and
x86 timings say nothing about a Cortex-A7, so the numbers have to come from
the bench camera.

### Run on hardware

```sh
specs/2026-12-12-fec-perf-and-parity-count/tools/build.sh   # -> out/rs_bench/
scp -O out/rs_bench/rs_bench_star6e root@192.168.1.13:/tmp/
ssh root@192.168.1.13 'killall waybeam; sleep 2; /tmp/rs_bench_star6e 300'
# once more with waybeam running, for numbers under real load
```

The same for CV610 (`rs_bench_cv610`) and Maruko (`rs_bench_maruko`).  A
run prints a median/min table and `RESULT: all variants byte-identical`, or
`MISMATCH` and exits 1.

### Decision rule

Take the fastest variant that is **>= 15 % faster on 40+10/3782 B** (the
keyframe case) and **no slower on 6+1/1402 B** (the common case), on Star6E
and CV610 both.  Expected order of preference, cheapest first:

1. **v9: build `rs_fec.c` at `-O2 -funroll-loops`.**  A per-file flag in
   the Makefile (or `#pragma GCC optimize` in `rs_fec.c`).  No logic change.
2. **v1/v8: drop the memset.**  About 15 lines in `rs_fec.c`.
3. **v3/v6: 2 sources per pass.**  Only if the hardware shows it beats 1-2.

Leave out the 4-source and tile-size changes unless the hardware says
otherwise (spills; L1 already fits).

### Implementation, once a winner is picked

- `src/rs_fec.c` (and the Makefile for v9).  `tests/test_rs_fec.c` checks
  the spec's byte vectors, but those are at most 42 B: they barely touch the
  16 B NEON loop and never cross a 1 KB tile edge.  Add a random 40+10 /
  3782 B block checked against a plain one-row-at-a-time reference.
- HISTORY with the before/after numbers from the bench.  No API change.

### Not planned now

Moving the parity encode to a worker thread on the second core (SSC338Q is
dual-core) takes the keyframe cost off the send thread entirely.  But it
needs a double-buffered arena and changes the timing of parity against the
next frame.  Revisit only if the kernel work leaves keyframes over about
1 ms.

## Part 2: the parity amount, a percentage or a packet count

### Why the percentage is a packet count already

A block's parity is a whole number of packets, r.  The shipped scheme turns
25 % into r with a byte credit carried between frames.  With `outgoing.fec`
on, the RTP payload is sized to about one slice per datagram, so a P frame
is about `sliceCount` packets (6 on the bench).  25 % of 6 is 1.5 packets,
so the credit gives r = 1 on most frames and r = 2 on some, about 1.24 on
average.  A setting of 30 % or 35 % changes only how often a frame gets the
second packet.  No frame is protected "30 %".

### What the simulation shows (`tools/fec_sim.py`)

8 Mbit/s total, 6 slices, keyframe every 120 frames, 60 and 120 fps:

| Scheme | Parity / video | Broken frames, 1 % random | Broken frames, ~1 % in bursts of ~3 |
|---|---|---|---|
| no FEC | 0 % | 6.0 % | 3.6 % |
| percent 25 % (now) | 25 % | 0.15-0.18 % | 1.5-1.7 % |
| percent 40 % | 40 % | 0.02 % | 0.9-1.0 % |
| count N = 1 | 20 % | 0.20-0.22 % | 1.7 % |
| count N = 2 | 42 % | 0.02 % | 0.85-0.93 % |
| count N = 3 | 63 % | 0.00 % | 0.6 % |

1. **At the same overhead the two protect about equally.**  The choice is
   about predictability and how it reads, not robustness.
2. **The steps are coarse whichever way it is set:** each extra parity
   packet is about 20 % more of the video at 6 slices.  The fine-grained
   knob is packets per frame (`sliceCount`): more slices make N = 1 cheaper
   (about 1.3 N / slices of the video), but cost a datagram each.
3. **Bursts are the real limit.**  With bursts of about 3, even 40 % only
   takes broken frames from 3.6 % to about 0.9 %, because a 6 + r block
   cannot absorb a burst longer than r.  No per-frame setting fixes that;
   only blocks across frames (a frame of latency) or spreading a frame's
   datagrams out in time would.

### Recommendation: an integer count per frame

`outgoing.fecParity` = **N, the lost packets a typical frame survives**
(1..8, live, default 1; `outgoing.fec` stays the on/off switch).

- **Per block:** `r = clamp(round(N * k / k_ref), N, k)`, where `k_ref` is
  an EWMA of packets per non-IRAP frame (like `slice_avg`).  P frames get
  exactly N.  A keyframe of 30 packets gets about 5N, so keyframes keep
  their protection share; a plain fixed r would leave them with N.
- **Bitrate split:** parity is about `N * (longest / mean packet) / k_ref`
  of the video.  `video0.bitrate` stays the wire total.  The encoder share
  is worked out from that estimate whenever the encoder is re-programmed
  anyway (bitrate write, FEC toggle, N change), so no extra keyframes.
  Costs: the total is then accurate to about 10 % instead of exactly on
  average, and a safety cap (parity never over 60 % of the video) keeps a
  bad estimate from flooding the link.
- **Why not keep percent:** it says something (25 %) the wire never does
  per frame.  A count says what a ground operator needs: how many losses a
  frame survives.  It also maps 1:1 onto the protocol's r, so the ground's
  recovered/unrecoverable stats read against it directly.
- **Default N = 1** costs about 20 % (today 25 %) and protects random loss
  slightly less (0.20 % vs 0.15 % broken at 1 %).  N = 2 is the burst
  setting.

### Open questions for approval

1. Count (recommended) or percent?  A percent setting would be about the
   same amount of work.
2. Default N = 1, or keep today's average (about 1.24) by defaulting to the
   percent scheme until someone sets N?
3. Is a safety cap at 60 % right for the links in use?

### Files (Part 2)

`include/venc_config.h` (drop `VENC_FEC_PARITY_DIV`), `src/venc_config.c`
(parse/save), `src/venc_api.c` (field, validation, live group with
`outgoing.fec`), `include/venc_fec.h` / `src/venc_fec.c` (r rule, N latched
per frame), `src/star6e_controls.c`, `src/maruko_controls.c`,
`src/cv610_runtime.c` (split + apply), `src/star6e_pipeline.c`,
`src/maruko_pipeline.c` (startup split), a `FieldUi` entry in
`venc_api.c` (the dashboard builds from it), tests
(`test_star6e_output`, `test_maruko_video`, `test_venc_api`,
`test_venc_config`), `documentation/HTTP_API_CONTRACT.md`, HISTORY.
**No wire or receiver change:** every parity datagram already carries k and
its index.

### Decision (2026-12-12)

The count was dropped for **`outgoing.fecPercent`** (5..60, default 25) with
a **floor of one parity datagram per block** and a **cap at 60 %** of the
video.  At matched overhead the two protect alike (table above); a percent
keeps the overhead fixed as bitrate, fps and slice count change, and the
floor covers the count's one advantage, that no frame goes unprotected.
The floor is borrowed against later frames' budget, so the average stays
at the percent.  Where it cannot be repaid (frames of a few packets, one
parity costing more than the percent) it holds up to the 60 % cap, and the
encoder split follows what the floor really costs (measured, or estimated
from the config before the stream has run), so `video0.bitrate` stays the
wire total.  See HISTORY 0.96.24 and `HTTP_API_CONTRACT.md`.
