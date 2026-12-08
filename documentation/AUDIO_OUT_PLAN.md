# Speaker playback (audio out)

Status: **implemented, device-tested and heard on a Hi3516CV610 + IMX335
camera.** Everything the SDK and the kernel report was measured without a
speaker; a speaker was attached afterwards and tones and a voice clip were
heard clean. No microphone was attached at any point. The open items are listed
under "Still to verify".

First target is the CV610. The design is meant to be reused unchanged for
Star6E and Star6C.

## Goal

Let waybeam play sound through the camera's speaker: short WAV clips (recorded
voice) and generated tones, triggered over the HTTP API. Waybeam already
captures the microphone on CV610 (48 kHz mono Opus over RTP, `src/cv610_audio.c`);
this adds the output direction. The feature is off by default and changes
nothing for a build or a boot that does not turn it on.

## Design goals

1. **Small footprint in existing files.** Two calls in the runtime, four config
   keys, the Makefile lists and the module loader. No handler code in
   `venc_api.c`, no new `VencApplyCallbacks` slots, no change to
   `cv610_audio.c`.
2. **One SoC-neutral module, one small file per SoC.** Everything that is not an
   SDK call is written once.
3. **Few new files.** Three source files and one test.

## Shape

The same arrangement the snapshot path uses: `src/venc_jpeg.c` is neutral and
calls `venc_jpeg_backend_*` hooks that each SoC file implements. The hooks are
resolved at link time; there is no function-pointer table.

| File | Holds | Lines |
|---|---|---|
| `include/audio_out.h` | public calls, and the three hooks a SoC implements | 82 |
| `src/audio_out.c` | WAV header reader, tone generator, playback thread, amplifier pin, routes | 431 |
| `src/cv610_audio_out.c` | the three hooks on `ss_mpi_ao_*` | 156 |
| `tests/test_audio_out.c` | host test with fake hooks | 241 |

The hooks (all PCM is mono, 16-bit, native endian):

```c
/* Implemented once per SoC, in src/<soc>_audio_out.c. */
int  audio_out_hw_open(void *hw_ctx, uint32_t sample_rate, int volume_pct);
int  audio_out_hw_write(void *hw_ctx, const int16_t *pcm, size_t samples);
void audio_out_hw_close(void *hw_ctx, int drain);  /* drain=0 on stop/replace */
```

- `hw_ctx` is whatever the runtime passes to `audio_out_start()`; the neutral
  code only carries it. CV610 passes its capture state and uses it as a flag
  (see "Who owns the audio module").
- `open` returns -1 for a sample rate the device does not take, so each SoC
  decides which rates it plays.
- The neutral module always writes 20 ms chunks (`sample_rate / 50` samples,
  the last one padded with silence), so a SoC file never re-frames.

### Adding another SoC

One new file with the three hooks on that SDK (`MI_AO_*` for Star6E and
Star6C), one Makefile line, the start and stop calls in that runtime, and the
`audio.speaker*` keys removed from that backend's unsupported rule in
`venc_api_field_supported_for_backend()`. `audio_out.c`, the routes and the
config keys do not change.

## Changes to existing files

- **`src/cv610_runtime.c`**: `audio_out_start(&ctx->config, ctx->audio)` right
  after `cv610_audio_start()` in `cv610_init()`, which is before
  `venc_httpd_start()`; `audio_out_stop()` right before `cv610_audio_stop()` in
  `cv610_teardown()`, which is after `venc_httpd_pause()`. One pointer field in
  the context.
- **Config**: four keys in the existing `audio` section, all restart-only:

  | JSON key | Default | Meaning |
  |---|---|---|
  | `audio.speaker` | `false` | turn the output path on |
  | `audio.speakerVolume` | `80` | 0..100, used when a request gives no volume |
  | `audio.speakerGpio` | `-1` | amplifier enable pin; -1 = no pin |
  | `audio.speakerGpioInverted` | `true` | true = the pin is active low |

  Touched: `VencConfigAudio`, `venc_config_defaults`, `load_audio`,
  `render_audio`, `config_to_cjson`, the field and alias tables, the CV610
  supported list, one range check, and the three `config/waybeam.default*.json`
  files.
- **`Makefile`**: the two sources in `CV610_SRC`; the test and `audio_out.c` in
  the host test lists.
- **`init.d/load-cv610-online`, `init.d/S95waybeam.cv610`,
  `config/waybeam-cv610-platform.conf`**: `CV610_AUDIO_OUT=1` loads `open_ao`
  with `open_aio` and `open_acodec`. Default 0. `open_adec` is not needed for
  WAV. **Not hardware-tested** (see below).
- **Docs**: `HTTP_API_CONTRACT.md` (contract 0.39.0), README,
  `docs/CV610_BACKEND.md`, `VERSION`, `HISTORY.md`.

## Behaviour

### Routes

Registered by `audio_out.c` itself, the way `venc_recordings.c` registers its
own, with the module state as the route context. All `GET`.

| Route | Does |
|---|---|
| `/api/v1/audio/play?file=<path>` | play a WAV file |
| `/api/v1/audio/play?tone=<hz>&ms=<n>` | play a sine tone |
| `/api/v1/audio/stop` | stop the current clip |
| `/api/v1/audio/playback` | state: playing, source, position, clips, last error |

`play` takes an optional `&volume=0..100`. With `audio.speaker` false the
routes are not registered and answer `404`.

Playback state has its own route and is not folded into
`/api/v1/audio/status`: that reply is built per backend inside the runtime file.

`audio_out_play()` and `audio_out_cancel()` are the same two operations as
plain C calls, for code inside waybeam that wants to make a sound.

### Rules

- **One clip at a time; a new request replaces the current one.**
- **Handlers never block.** A handler checks its arguments (for a file: the WAV
  header, so a bad file is refused in the reply), hands the clip to the
  playback thread and returns.
- **Files are streamed**, 20 ms at a time.
- **The output device is opened per clip** and closed once the clip has drained.
- **Amplifier pin**: `/sys/class/gpio`, switched to its active level before the
  first sample and back after the last. The direction is written as `high` or
  `low`, which sets direction and level in one step, so the pin never passes
  through the active level.
- **Volume** goes through `ss_mpi_ao_set_volume` (100 = 0 dB, 50 = -20 dB), not
  `/dev/acodec`, so playback never touches the codec settings the microphone
  side owns. The one codec call the CV610 file makes is the sample rate, and
  only when capture is off (see "Measured on the camera").
- **Accepted input**: mono 16-bit PCM WAV. CV610 plays 48 kHz only; another
  rate is reported in `error` by `/api/v1/audio/playback`. To make a clip:
  `ffmpeg -i voice.mp3 -ac 1 -ar 48000 -c:a pcm_s16le voice.wav`
- **Works with capture off.** `audio.speaker` and `audio.enabled` are
  independent.

### Out of scope

Compressed clips, a clip queue, uploading clips over HTTP (the request body
limit is 8 KB), the SDK resampler, and muting the microphone during a clip.

## Who owns the audio module (CV610)

`ss_mpi_audio_init()` / `ss_mpi_audio_exit()` are per process and cover capture
and output together, and `cv610_audio_stop()` calls the exit. So the output file
must not call either while capture runs. `hw_ctx` tells it which case it is in:

- **Capture running** (`hw_ctx` non-NULL): the output file calls neither. It
  uses the module capture initialised, and capture's `cv610_audio_preclean()`
  has already cleared whatever a killed predecessor left.
- **Capture off** (`hw_ctx` NULL): each clip calls `ss_mpi_audio_init()` before
  it opens the device and `ss_mpi_audio_exit()` after it closes it. If the
  device answers `OT_ERR_AO_NOT_PERM`, a predecessor was killed in the middle
  of a clip; the output file then runs the same exit/init pair the capture
  pre-clean uses and tries again.

## Measured on the camera

Hi3516CV610 + IMX335, MPP V1.0.2.0 B051, modules loaded by the OpenIPC stock
script, 1080p30, microphone RTP to a PC over Wi-Fi. No speaker, no microphone;
the last two rows were done afterwards with a speaker attached.

| Question | Result |
|---|---|
| Does the output path run? | Yes. `/proc/umap/ao`: device 0, inner codec, I2S master, 48 kHz, 960 points, frame time 19.96..20.03 ms, `buf_empty_cnt` 0. Clip position tracks real time. |
| Does it disturb capture? | No, at packet level. 16 open/close cycles in 20 s: 1001 packets, 0 lost, worst spacing 37 ms (39 ms with no playback). A 4 s file and a replace/stop sequence: 0 lost. |
| Second `ss_mpi_audio_init()` needed with capture on? | No. The output device opens on the module capture initialised. |
| Capture off | `ss_mpi_ao_set_pub_attr` = `0xa0168018` (`OT_ERR_AO_NOT_READY`) until this process calls `ss_mpi_audio_init()`. With the per-clip init/exit: three clips in a row play. |
| `kill -9` mid-clip, capture on | `/proc/umap/ao` still shows the channel enabled. The next start plays: the capture pre-clean's exit/init pair clears the AO claim; no `ss_mpi_ao_disable` line was needed there. |
| `kill -9` mid-clip, capture off | The next clip was refused: `ss_mpi_ao_set_pub_attr` = `0xa016800d` (`OT_ERR_AO_NOT_PERM`), on every later start too. With the exit/init pair in the output file the first clip after the restart plays, twice in a row. No kernel warning from the AO side. |
| Amplifier pin | `/sys/class/gpio` is present. GPIO 12 reads 1 idle, 0 for the length of the clip, 1 after. After a hard kill it stays 0 until the next start parks it. |
| Bad requests | Missing file, stereo file, a non-WAV file, tone 5 Hz, volume 200, no arguments: `400`. 16 kHz file: accepted, then `error` in the playback state. |
| Codec on a fresh boot, capture off | `/proc/umap/acodec` showed `i2s1_fs` unset while the device played: the AO device does not configure the codec, and capture, which normally sets the rate, had never run. The output file now sets the 48 kHz rate itself when capture is off (`OT_ACODEC_SET_I2S1_FS`); after that `i2s1_fs` reads 48 kHz. No soft reset: the DAC defaults are what playback needs. |
| Heard with a speaker (capture off, fresh boot) | 1 kHz tones at 5, 10, 20 and 30 % volume, then a voice clip: a clean tone at 10 %, clear playback at 70 %. 13 clips, no reset, no kernel message, the pin back at idle after each. The speaker's impedance is not known, which is why the test started low. |

Seen on the way, not caused by this change: after a `kill -9` with capture on,
the existing capture pre-clean and the later teardown each log a kernel warning
in `open_aenc` (`aenc_notify`: "Trying to vfree() bad address").

## Still to verify

1. **Pops or hiss around a clip.** Sound comes out and is clean during the
   clip; nobody has yet listened for the switch-on and switch-off. The
   amplifier is switched on 30 ms before the first sample and off after the
   device closes; both may need tuning.
2. **Amplifier polarity.** Sound is heard with GPIO 12 low for the clip, which
   agrees with the stock firmware's config (`speak_gpio = 12,0,0,1`). That the
   speaker is silent with the pin high has not been confirmed by ear.
3. **Feedback** from the speaker into the microphone stream.
4. **Speaker load.** The impedance the board's amplifier expects is not known.
   The listening test went from 5 % to 70 % volume with no reset and no kernel
   message; 100 % was not tried.
5. **The loader change.** The test camera loads its modules with the OpenIPC
   stock script, which already loads `open_ao`. `CV610_AUDIO_OUT=1` in
   `load-cv610-online` has only passed a shell syntax check.

## Tests

Host (`make test`): WAV header parsing (good file with an extra chunk before
the data, 16 kHz, stereo, 8-bit, compressed, not RIFF, truncated, file position
after the header), the tone generator, and the playback thread against fake
hooks: sample counts for a tone and a file, replace, stop, a device that does
not open, stopping in the middle of a clip, and the per-backend support of the
config keys.
