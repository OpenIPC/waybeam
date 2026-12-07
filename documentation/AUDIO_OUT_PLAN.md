# Speaker playback (audio out)

Status: **plan, not implemented.** No code exists yet. The design below was
checked against the source at `63317c0`; everything under "Measured on the
camera first" is still open and decides a few lines each.

First target is the CV610 (TipoMan H5SVX board). The design is meant to be
reused unchanged for Star6E and Star6C later.

## Goal

Let waybeam play sound through the camera's speaker: short WAV clips (recorded
voice) and generated tones, triggered over the HTTP API. Waybeam already
captures the microphone on CV610 (48 kHz mono Opus over RTP, `src/cv610_audio.c`);
this adds the output direction. The feature is off by default and changes
nothing for a build or a boot that does not turn it on.

## Design goals

1. **Small footprint in existing files.** Two calls in the runtime, four config
   keys, the Makefile lists and the module loader. No new handler code in
   `venc_api.c`, no new `VencApplyCallbacks` slots.
2. **One SoC-neutral module, one small file per SoC.** Everything that is not an
   SDK call is written once.
3. **Few new files, no speculative code.** Three source files and one test.

## Shape

The same arrangement the snapshot path already uses: `src/venc_jpeg.c` is
neutral and calls `venc_jpeg_backend_*` hooks that `cv610_jpeg.c`,
`star6e_jpeg.c` and `maruko_jpeg.c` each implement. The hooks are resolved at
link time; there is no function-pointer table.

| New file | Holds | Rough size |
|---|---|---|
| `include/audio_out.h` | public start/stop, and the three hooks a SoC implements | 60 lines |
| `src/audio_out.c` | WAV header reader, tone generator, playback thread, amplifier pin, HTTP routes | 350 lines |
| `src/cv610_audio_out.c` | the three hooks on `ss_mpi_ao_*` | 120 lines |
| `tests/test_audio_out.c` | host test with fake hooks | 150 lines |

The hooks (all PCM is mono, 16-bit, native endian):

```c
/* Implemented once per SoC, in src/<soc>_audio_out.c. */
int  audio_out_hw_open(uint32_t sample_rate, int volume_pct); /* -1: rate not supported */
int  audio_out_hw_write(const int16_t *pcm, size_t samples);  /* blocks until queued */
void audio_out_hw_close(int drain);                           /* drain=0 on stop/replace */
```

The neutral module always writes 20 ms chunks (`sample_rate / 50` samples; the
last one is padded with silence), so a SoC file never has to re-frame.

### Adding another SoC later

One new file with the three hooks on that SDK (`MI_AO_*` for Star6E/Star6C,
whose `libmi_ao.so` is already vendored for Maruko), one Makefile line, the two
start/stop calls in that runtime, and the config keys added to that backend's
supported list. `audio_out.c`, the routes and the config keys do not change.

## Changes to existing files

This is the whole list.

- **`src/cv610_runtime.c`**: `audio_out_start(&ctx->config)` right after
  `cv610_audio_start()` in `cv610_init()`, which is before
  `venc_httpd_start()`; `audio_out_stop()` right before `cv610_audio_stop()` in
  `cv610_teardown()`, which is after `venc_httpd_pause()`. One pointer field in
  the context. The stop must come first because `cv610_audio_stop()` calls
  `ss_mpi_audio_exit()`.
- **Config**: four keys in the existing `audio` section, all restart-only
  (`MUT_RESTART`), so there is no live-apply plumbing:

  | JSON key | Default | Meaning |
  |---|---|---|
  | `audio.speaker` | `false` | turn the output path on |
  | `audio.speakerVolume` | `80` | 0..100, default for requests that give no volume |
  | `audio.speakerGpio` | `-1` | amplifier enable pin; -1 = no pin |
  | `audio.speakerGpioInverted` | `true` | true = the pin is active low |

  About four lines each in `include/venc_config.h` (`VencConfigAudio`),
  `src/venc_config.c` (`venc_config_defaults`, `load_audio`, `render_audio`,
  `config_to_cjson`), `src/venc_api.c` (`g_fields`, `g_field_aliases`, the CV610
  `supported[]` list, a range check) and the three `config/waybeam.default*.json`
  files, whose layout the tests compare byte for byte. `FIELD_UI` entries keep
  `web/dashboard.html` untouched.
- **`Makefile`**: `src/audio_out.c` and `src/cv610_audio_out.c` in `CV610_SRC`;
  the test and `src/audio_out.c` in the host test lists.
- **`init.d/load-cv610-online`**: the loader says today "AI capture only:
  open_ao/open_adec are playback-side and stay out" and loads neither. Add
  `open_ao` behind a new `CV610_AUDIO_OUT=1` switch (default 0, so the
  hardware-verified module set of every existing boot is unchanged), add it to
  the unload list in `stop_modules`, and extend the "modules are up but were
  loaded without audio; reboot" check to it. `open_adec` is not needed for WAV.
  `config/waybeam-cv610-platform.conf` gets the commented switch.
- **Docs, in the code PR**: `documentation/HTTP_API_CONTRACT.md` with
  `VENC_CONTRACT_VERSION`, the README audio section, `docs/CV610_BACKEND.md`,
  `VERSION` and `HISTORY.md`.

`src/cv610_audio.c` is not changed unless measurements 1 or 3 below require it.

## Behaviour

### HTTP routes

Registered by `audio_out.c` itself, the way `venc_recordings.c` registers its
own. All `GET`, like the rest of the API. The module state is passed as the
route context, so no new global is needed.

| Route | Does |
|---|---|
| `/api/v1/audio/play?file=<path>` | play a WAV file |
| `/api/v1/audio/play?tone=<hz>&ms=<n>` | play a sine tone |
| `/api/v1/audio/stop` | stop the current clip |
| `/api/v1/audio/playback` | state: playing, source, position, clips played, last error |

`play` takes an optional `&volume=0..100`. All three answer `501` when
`audio.speaker` is false.

Playback state has its own route and is not folded into
`/api/v1/audio/status`: that reply is built per backend inside the runtime file,
so extending it would add main-code changes now and again for each later SoC.

### Rules

- **One clip at a time; a new request replaces the current one.** The newest
  announcement is the one heard, and it needs no queue.
- **Handlers never block.** A handler checks its arguments, hands the request to
  the playback thread and returns. All HTTP handlers share one thread, so a
  handler that waited for a clip would stall the whole API.
- **Files are streamed**, 20 ms at a time. 48 kHz mono 16-bit is about 96 KB per
  second, so nothing is loaded whole.
- **The output device is opened per clip** and closed once the clip has drained.
  An idle camera has no open output device.
- **Amplifier pin**: switched to its active level before the first sample and
  back a short time after the last one, so the speaker does not hiss when idle.
  Driven through `/sys/class/gpio`, which is the same on every SoC.
- **Volume** goes through the SDK's output volume call
  (`ss_mpi_ao_set_volume`), not `/dev/acodec`, so playback never touches the
  codec settings the microphone side owns.
- **Accepted input**: mono 16-bit PCM WAV at 48 kHz. Anything else gets a clear
  error. The `open` hook already carries the sample rate, so a SoC file can
  accept more rates later (on CV610: `ss_mpi_ao_enable_resample`) without a
  change to the neutral code. To make a clip on a PC:
  `ffmpeg -i voice.mp3 -ac 1 -ar 48000 -c:a pcm_s16le voice.wav`
- **Works with capture off.** `audio.speaker` and `audio.enabled` are
  independent.
- **Playback thread stack** is set explicitly, as `venc_rec_writer.c` does:
  musl gives a new thread only 128 KB.

### Out of scope for the first version

Compressed clips (MP3, AAC, Opus), a clip queue, uploading clips over HTTP (the
request body limit is 8 KB), and muting or ducking the microphone while a clip
plays.

## What is known about the CV610 side

- The SDK headers the build already includes declare the whole output API
  (`ss_mpi_audio.h`: `ss_mpi_ao_set_pub_attr`, `_enable`, `_enable_chn`,
  `_send_frame`, `_query_chn_status`, `_set_volume`, `_enable_resample` and the
  matching disable calls), and `libss_mpi_audio` is already linked. No new
  header or library.
- The capture side sets `clk_share = 1` on the AI device, which the SDK header
  describes as "AI and AO clock is inseparate, AI use AO's clock". The output
  device therefore gets the same attributes: device 0, 48 kHz, 16-bit, mono,
  I2S master, inner codec.
- The usual SDK order: set the public attributes, enable the device, enable the
  channel, send frames, wait for the channel to drain, disable the channel,
  disable the device.
- Amplifier enable on this board: GPIO 12 (GPIO1_4), active low, driven high at
  boot. This comes from the stock firmware's config (`speak_gpio = 12,0,0,1`)
  and has not been confirmed by ear.

## Measured on the camera first

None of these can be settled from the source.

1. **Module init ownership.** Does a second `ss_mpi_audio_init()` in the same
   process succeed, and with capture off, must the output side call
   `ss_mpi_audio_exit()` itself? The capture code notes that a skipped exit
   leaks a `/dev` descriptor across the respawn. Fallback if the two sides
   cannot each call the pair: a small shared init/exit counter in
   `cv610_audio.c`.
2. **Does enabling output disturb capture?** The microphone RTP stream must keep
   running, without a gap, while a clip starts, plays and ends.
3. **Claim left by a killed process.** `cv610_audio_preclean()` exists because a
   venc killed with SIGKILL leaves the AI device claimed. If the AO device is
   left claimed the same way: one `ss_mpi_ao_disable` line beside the existing
   `ss_mpi_ai_disable` there, and the same exit/init pair in the output file
   when capture is off.
4. **Codec setup with capture off.** Capture does the codec soft reset and sets
   the 48 kHz sample rate. Does output alone need either?
5. **Amplifier pin.** Is `/sys/class/gpio` present on this kernel, and is GPIO 12
   low the audible "on" state?
6. **Feedback.** Is the speaker loud enough to be heard in the microphone
   stream?

## Test steps

0. `lsmod` on the camera: `open_ao` is loaded with `CV610_AUDIO_OUT=1`, and
   `/dev/ao` exists.
1. Amplifier on by hand, then a 1 kHz tone for one second. This proves the
   output path before any file handling matters.
2. A 48 kHz mono speech WAV from the SD card.
3. The microphone RTP stream keeps running during playback.
4. The amplifier pin is back at its idle level after the clip ends.
5. A second play request during a clip replaces it; `stop` ends it.
6. Playback with `audio.enabled` false.
7. `kill -9` during a clip, restart, play again.

Host tests (`make test`): WAV header parsing (good file, wrong rate, stereo,
8-bit, truncated header, data chunk after extra chunks), the tone generator, and
the replace and stop paths against fake hooks.
