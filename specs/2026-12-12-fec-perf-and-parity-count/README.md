# FEC encoder speed and the parity amount (2026-12-12)

- `plan.md`: the plan (awaiting approval).
- `tools/rs_bench.c`, `tools/build.sh`: RS encoder benchmark, the shipped
  encoder against 9 candidates, byte-identical check included.  Static ARM
  binaries to copy to a camera.
- `tools/fec_sim.py`: parity-amount simulation (percent vs count, random
  and bursty loss).  `python3 tools/fec_sim.py`.
