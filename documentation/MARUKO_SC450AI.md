# Maruko SC450AI (SSC377D)

Status: device-verified 2026-12-25 on an Anjoy MTJ40D camera, SSC377D
(Infinity6C) + SmartSens SC450AI, 4-lane MIPI, 128 MB RAM, 16 MB NOR,
OpenIPC 2.6.12.24 (kernel 5.10.61). One board, indoor light.

The SC450AI needs no code in venc and no driver of ours. It runs on the stock
OpenIPC driver, and this repo adds only its ISP tuning files.

## Driver

Stock `sensor_sc450ai_mipi.ko`, built by the OpenIPC firmware from
`sigmastar/infinity6c/sensor_sc450ai_mipi.c` in OpenIPC/sensors and loaded by
`load_sigmastar` with `chmap=1`. There is no `drivers/sensor_sc450ai_maruko.c`
and nothing under `sensors/maruko/`: the stock modes are the ones wanted, so a
copy would differ from the stock file by nothing that venc uses.

| Idx | Mode name | fps | Line time | VTS | VIF->ISP bind |
|---|---|---|---|---|---|
| 0 | `2688x1520@30fps` | 3-30 | 21.367 µs | 1560 | REALTIME |
| 1 | `2688x1520@60fps` | 3-60 | 10.683 µs | 1560 | REALTIME |

Both read the whole 4 MP area, 10-bit, Bayer BG. The sensor's HDR mode is not
used. `sensor.mode: -1` picks index 0 for `video0.fps` up to 30 and index 1
above.

## Measured

`waybeam` built from this tree, H.265 CBR 8192 kbps, `video0.size: auto`.
Frame rates are from `/proc/mi_modules` (sensor, VIF, ISP, VENC agree).

| Test | Result |
|---|---|
| Mode 1 at 60, cold boot (venc the first user of the sensor) | 60.09 fps |
| Mode 0 at 30, cold boot | 30.00 fps |
| Mode 0 <-> 1 by SIGHUP and by stop/start, 7 switches | every one came up at its rate |
| Mode 1 at 60 for 4 minutes (14 906 frames) | 60.09 fps, ISP `DropCnt` 0, `fifofullcnt` 0, VIF `DropCnt` 0 |
| Live `video0.fps` 30, 45, 50, 25, 60 in mode 1 | delivered as set |
| `image.mirror`, `image.flip` | applied (sensor register `0x3221` follows) |
| RTP stream on a PC, mode 0 | decodes as HEVC 2688x1520 at 30 fps, 0 packets lost in 6 s |

The encoder drops about 10 frames while the pipeline starts and none after.
With venc at 60 fps Linux has about 35 MB of its 54 MB available (the other
70 MB are the media heap, as on the stock firmware); venc itself holds 2.4 MB.
The chip read 52-59 °C on the open bench.

Which mode ran was read from the start-up log (`Sensor pad selected`) and from
`/proc/mi_modules/mi_sensor/mi_sensor0`: on Maruko `/api/v1/modes` lists the
modes but does not mark the selected one.

## Frame-rate ceiling

How far the full 2688x1520 readout goes on this chip. This is a measurement,
not a mode: nothing of it is in this tree, and both stock modes stay as they
are. The line length (HTS, registers `0x320c/0d`, 936 in the 60 fps mode) was
shortened in the running sensor over I2C; the frame length (VTS) needed a test
build of the driver, because the stock one writes it again at every exposure
change.

| HTS | VTS | Frame rate | Result |
|---|---|---|---|
| 936 | 1560 | 60.09 fps | stock mode 1, clean |
| 870 | 1560 | 64.64 fps | clean for 5 minutes (20 097 frames) |
| 870 | 1550 | 65.08 fps | clean for 3 minutes, snapshot is a whole frame |
| 866 | 1560 | 64.84 fps | ISP stops finishing frames within seconds |
| 870 | 1540 | 65.5 fps | ISP never finishes a frame |

"Clean" is ISP `DropCnt` 0, `fifofullcnt` 0, VIF `DropCnt` 0, no MIPI error
in `csi_ints`, and VIF, ISP and VENC at the same rate. 52-55 °C.

- **The ISP sets the ceiling.** It needs about 9.9 µs for a 2688-pixel line
  (3.7 ns per pixel) and 30 or more blank rows between frames. Its clock is
  384 MHz, the highest the kernel offers (`isp_clk` refuses more). The limit
  was the same under majestic, with `fpv.noiseLevel` 0 and 2, and with
  `video0.size` 1920x1080, so it is not the encoder. The sensor and its MIPI
  link (720 Mbit/s a lane) showed no error up to that point.
- **Against the model in `MARUKO_IMX335_MODES.md`.** `1.7 ms + 3.65 ns/px`
  gives 60.2 fps for this pixel count. The per-pixel part matches; the fixed
  part here was the 0.3-0.4 ms of blank rows, not 1.7 ms.
- **Scaler clock.** With the clock venc sets (`mscl/clk` index 1, 533 MHz) the
  ISP input overflowed earlier: clean to HTS 905 (62.2 fps), `ISP P0 FIFO
  FULL` at HTS 900. A test build that set index 4 (384 MHz, what majestic
  uses), 0 (320 MHz) or 5 (288 MHz) reached HTS 870 each time. The stock
  60 fps mode is about 3 % under that earlier limit and ran clean. Measured on this
  board only.
- **Stopping a stalled pipeline resets the board.** Once the ISP has stopped
  finishing frames, the unbind at shutdown waits for ever and the camera does
  a hard reset. Both runs at VTS 1540 ended that way; one earlier reset, after
  an overflow at the 533 MHz scaler clock, was probably the same. Putting HTS
  and VTS back over I2C first lets the pipeline stop normally.
- The 64.64 fps point is 0.5 % in line time from the failing one. A mode this
  close to the limit was not built.

## Tuning files

OpenIPC has no measured tuning for this sensor (its `sc450ai.ini` is the
SC850SL tuning with a few values changed, and venc loads only `.bin`). The two
files in `iq-profiles/maruko-bin/` are the camera vendor's, taken unchanged
from the stock firmware, where they are misnamed `gc4023_*.bin`:

| File | Stock name | Use |
|---|---|---|
| `sc450ai.bin` | `/config/iqfile/gc4023_day.bin` | colour; found by itself at `/etc/sensors/sc450ai.bin` |
| `sc450ai_night.bin` | `/config/iqfile/gc4023_night.bin` | black-and-white; only through `isp.sensorBin` |

Both load (`ISP file loaded successfully`) and keep 60 fps. Without a file the
picture has a purple cast towards the edges and more noise; `sc450ai.bin`
removes both. Nothing switches between the two files by itself.

The stock firmware holds no other file for this sensor. Its third file,
`imx307_iqfile.bin`, is an SDK leftover from 2022 for another sensor.

## Notes

- **Gain read-back.** The stock driver's `pCus_GetAEGain()` returns nothing,
  so `sensor_plane.sensor_gain_x1024` in `/api/v1/ae` is not a gain. The other
  gain fields there (`exposure_info`, `metrics`) come from the ISP and are
  right. The fix belongs in OpenIPC/sensors.
- **Kernel log at start.** `cmd id 35 err` is the stock driver declining the
  IMX unlock command, which venc sends to every sensor. One
  `HAL_SCL_CHIP_WaitCmdqIdle ... timeout` also appears, as it does under
  majestic on this board. Neither affects the picture.
- **Installing on this board.** The 16 MB flash leaves about 1.1 MB writable
  and the MI libraries in `vendor-libs/maruko/` are 2.7 MB, so
  `scripts/maruko_direct_deploy.sh push-libs` was not tried. The tests ran
  with the binary and libraries in `/tmp` (`LD_LIBRARY_PATH`); a lasting
  install needs them in the firmware image.
