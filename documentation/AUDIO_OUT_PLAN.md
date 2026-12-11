# Speaker playback (audio out)

Status: **implemented, device-tested and heard on a Hi3516CV610 + IMX335
camera.** Everything the SDK and the kernel report was measured without a
speaker; a speaker was attached afterwards and tones and a voice clip were
heard clean. No microphone was attached at any point. Opus files, the RTP
stream and the `CV610_AUDIO_OUT=1` loader path were then measured on a
Hi3516CV610 + IMX662 board, where WAV, Opus files and the stream were heard on
2026-12-11. The open items are listed under "Still to verify".

First target is the CV610. The design is meant to be reused unchanged for
Star6E and Star6C.

## Goal

Let waybeam play sound through the camera's speaker: short WAV or Ogg Opus
clips (recorded voice) and generated tones, triggered over the HTTP API, and a
live RTP Opus stream from the network (talkback). Waybeam already
captures the microphone on CV610 (48 kHz mono Opus over RTP, `src/cv610_audio.c`);
this adds the output direction. The feature is off by default and changes
nothing for a build or a boot that does not turn it on.

## Design goals

1. **Small footprint in existing files.** Two calls in the runtime, five config
   keys, the Makefile lists and the module loader. No handler code in
   `venc_api.c`, no new `VencApplyCallbacks` slots, no change to
   `cv610_audio.c`.
2. **One SoC-neutral module, one small file per SoC.** Everything that is not an
   SDK call is written once.
3. **Few new files.** Five source files and two tests.

## Shape

The same arrangement the snapshot path uses: `src/venc_jpeg.c` is neutral and
calls `venc_jpeg_backend_*` hooks that each SoC file implements. The hooks are
resolved at link time; there is no function-pointer table.

| File | Holds | Lines |
|---|---|---|
| `include/audio_out.h` | public calls, and the three hooks a SoC implements | 82 |
| `src/audio_out.c` | sources (tone, WAV, Ogg Opus, RTP stream), playback thread, amplifier pin, routes | 774 |
| `src/ogg_opus.c` + `include/ogg_opus.h` | Ogg Opus demuxer; no libopus | 203 |
| `src/audio_opus_dec.c` + `include/audio_opus_dec.h` | Opus decoder (libopus via `dlopen`) and the sample buffer | 188 |
| `src/cv610_audio_out.c` | the three hooks on `ss_mpi_ao_*` | 156 |
| `tests/test_audio_out.c` | host test with fake hooks | 486 |
| `tests/test_ogg_opus.c` + `.h` | demuxer and decoder tests, Opus fixtures | 352 |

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
- **Config**: five keys in the existing `audio` section, all restart-only:

  | JSON key | Default | Meaning |
  |---|---|---|
  | `audio.speaker` | `false` | turn the output path on |
  | `audio.speakerVolume` | `80` | 0..100, used when a request gives no volume |
  | `audio.speakerGpio` | `-1` | amplifier enable pin; -1 = no pin |
  | `audio.speakerGpioInverted` | `true` | true = the pin is active low |
  | `audio.speakerPort` | `0` | UDP port for an RTP Opus stream; 0 = off |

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
- **Docs**: `HTTP_API_CONTRACT.md` (contract 0.47.0), README,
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
- **Files are streamed**, 20 ms at a time. Only regular files are opened,
  non-blocking, so a FIFO or a device path cannot stall the HTTP handler.
- **The output device is opened per clip** and closed once the clip has drained.
  On CV610 the driver reports a frame as played once it is in its 80 ms DMA
  ring, and closing drops the ring, so the close waits 80 ms more. (The ring
  and what is in it were read from the driver's code and `/proc/umap/ao`; the
  end of a clip has not been compared by ear.)
- **Amplifier pin**: `/sys/class/gpio`, switched to its active level before the
  first sample and back after the last. The direction is written as `high` or
  `low`, which sets direction and level in one step, so the pin never passes
  through the active level.
- **Volume** goes through `ss_mpi_ao_set_volume` (100 = 0 dB, 50 = -20 dB), not
  `/dev/acodec`, so playback never touches the codec settings the microphone
  side owns. The one codec call the CV610 file makes is the sample rate, and
  only when capture is off (see "Measured on the camera").
- **Accepted input**: mono 16-bit PCM WAV, or Ogg Opus, told apart by the
  first four bytes. CV610 plays 48 kHz only; a WAV at another rate is
  reported in `error` by `/api/v1/audio/playback`. Opus always decodes to
  48 kHz mono, so it has no such limit. To make a clip:
  `ffmpeg -i voice.mp3 -ac 1 -c:a libopus -b:a 24k voice.opus` (a minute of
  voice is about 180 KB, against 5.6 MB as WAV).
- **Works with capture off.** `audio.speaker` and `audio.enabled` are
  independent.

### Out of scope

Other compressed formats, a clip queue, uploading clips over HTTP (the request body
limit is 8 KB), the SDK resampler, and muting the microphone during a clip.

## Opus files and the RTP stream

Both are SoC-neutral and reach the device through the same three hooks at
48 kHz, so a new SoC gets them with no extra work.

- **Decoder** (`audio_opus_dec.c`): libopus is loaded with `dlopen`, as
  `audio_codec.c` loads it for the encoder, so `audio_out.c` does not link it
  and a firmware without libopus only loses Opus playback (the file is
  refused with `400`). It tries `libopus.so` (the firmware's has no SONAME)
  and then `libopus.so.0`. The decoder is mono at 48 kHz whatever the stream
  carries; libopus downmixes stereo. Decoded samples sit in a buffer between
  packets of 2.5..120 ms and the 20 ms chunks the device takes.
- **Ogg demuxer** (`ogg_opus.c`): reads page by page and packet by packet
  from the open file, so nothing is loaded whole; follows the first logical
  stream and skips others; skips a tags packet too large for its 7.5 KB
  buffer (cover art) and refuses an audio packet that large as damage; takes mapping family 0 only (mono and
  stereo). It applies the header's pre-skip and output gain and trims the
  end by the last page's granule, so the clip is exactly as long as encoded.
  The page CRC is not checked: a damaged packet is the decoder's to refuse,
  and it then adds nothing.
- **RTP stream**: the socket is bound at start when `audio.speakerPort` is
  set; a bind failure is a warning and clips still play. The playback
  thread, idle, waits on the socket and on requests together.
  A packet with no clip playing starts the stream as a clip of its own
  (`source` `stream udp/<port>`).
  - **Priority:** clips win. A `play` request cuts the stream; packets that
    queued up during the clip are dropped when it ends, and the stream
    carries on from the live packets. `stop` mutes a running stream until it
    pauses for 500 ms, also when a clip is playing over it, so `stop` always silences the
    speaker. (A stream that starts within 500 ms of a stopped clip is muted
    the same way.)
  - **Jitter:** 60 ms is buffered before the first sample, and that 60 ms
    (less the 10 ms margin below) is the slack: decoded audio goes to the
    device as soon as it is there, so at first the device's 160 ms queue
    holds about the 60 ms. A packet later than the slack is covered by
    concealment (Loss), and that concealment stays in the queue as added
    delay (Delay).
  - **Sender:** only RTP version 2 with a dynamic payload type counts; the
    stream locks to the SSRC of its first packet, so a stray datagram or a
    second sender neither mixes in nor keeps the stream alive. A sequence
    jump of more than 6 ahead (5 lost) or 64 back is taken as a restarted
    sender and followed, not dropped as late (which would have muted it for
    minutes).
  - **Loss:** a gap of up to 5 packets is covered: the last lost packet is
    rebuilt from the next one's in-band FEC (libopus conceals when there is
    none), the others concealed (`opus_decode` with no data). A longer gap
    is skipped. Late and repeated packets are dropped. The concealment runs
    on the device's clock: the thread keeps track of when the device will
    have played everything written to it, and a packet still missing 10 ms
    before then is concealed at once, up to 5 in a row; after that the
    thread waits for a packet or the 500 ms end. The sequence number does
    not move for it. A packet that was lost is skipped when the one after it
    arrives (no second concealment); one that was only late still plays, and
    the delay grows by what was concealed for it, until the stream pauses
    (Delay). So a burst does not empty the device, and a delay spike costs
    delay rather than leaving the stream with no slack.
  - **A stream that cannot play** (no decoder, device refuses) sets `error`
    and is muted until it pauses, so it is not retried on every packet.
  - **Bounded work:** each read takes in at most 64 queued packets and a
    flush drops at most 1024, and the socket is never read under the lock,
    so a flood can neither stall the API nor hold up `stop`.
  - **Delay:** whatever has queued is decoded on every read, and the buffer
    keeps only the newest 120 ms plus the packet being decoded; with the
    device's 160 ms queue and the driver's 80 ms DMA ring the delay on the
    camera is at most about 380 ms with 20 ms packets. Delay added by late packets lands in the device
    queue and is not shed: after delay spikes the stream can run near that
    bound until it pauses (measured in review: about 59 ms to 154 ms after
    two spikes). A sender running faster than the camera's
    DAC clock, or one that bursts, loses its oldest samples rather than
    building up delay. A sender must therefore send in real time: ffmpeg
    reading a generated source sent about 0.5 s at once at the start, and
    that burst was cut. A whole recording should go through `play?file=`.
  - **End:** 500 ms without a packet ends the stream; the device drains and
    closes and the amplifier pin goes back to idle. The end cannot be told
    from a burst, so up to 100 ms of concealment (5 packets, fading) plays
    after the last packet first.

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
| Codec still powering up (capture off, clip right after boot) | Found in review, not reproduced: acodec.ko powers the codec up in a kernel thread, and the rate ioctl fails with `EPERM` until it finishes, which capture already retries. Since 0.96.19 playback uses the same retry (`cv610_acodec_set_rate_48k()`, 20 tries 100 ms apart). |
| Heard with a speaker (capture off, fresh boot) | 1 kHz tones at 5, 10, 20 and 30 % volume, then a voice clip: a clean tone at 10 %, clear playback at 70 %. 13 clips, no reset, no kernel message, the pin back at idle after each. The speaker's impedance is not known, which is why the test started low. |

Seen on the way, not caused by this change: after a `kill -9` with capture on,
the existing capture pre-clean and the later teardown each log a kernel warning
in `open_aenc` (`aenc_notify`: "Trying to vfree() bad address").

### Opus, the stream and the loader (2026-12-10)

Hi3516CV610 + IMX662 board, MPP V1.0.2.0 B051, modules loaded by
`load-cv610-online` with `CV610_AUDIO=1` and `CV610_AUDIO_OUT=1`, 1280x720@50
H.265 at 4000 kbit/s, video and microphone RTP to a PC over wired Ethernet,
`speakerGpio` -1. The measurements in the two tables below were made without
anyone hearing the result; the listening test came a day later (see "The
IMX662 board's audio out"). Packet loss was simulated by a relay on the
PC that dropped and held back packets; there was no Wi-Fi in the path.

| Question | Result |
|---|---|
| Does the firmware's libopus decode? | Yes. `/usr/lib/libopus.so` (no SONAME, needs only `libc.so`) exports `opus_decoder_create`, `opus_decoder_ctl`, `opus_decode` and `opus_decoder_destroy` (`nm -D` on a copy; the camera has no `nm`). The camera's copy differs from the firmware package's, which exports them too. |
| `CV610_AUDIO_OUT=1` loader path | Two cold boots: `open_ao` loaded with `open_aio`, `open_ai`, `open_aenc` and `open_acodec`, and the daemon logged the speaker ready with the stream on its port. |
| Opus file | A 6.0 s clip: `position_ms` tracked real time and stopped at 6000, `clips` went up by one, `duration_ms` 0 as documented. `/proc/umap/ao`: device 0, inner codec, I2S master, 48 kHz, 960 points, frame time 19.99..20.01 ms, `buf_empty_cnt` 0. |
| CPU | The daemon's threads (`schedstat`, 5 s windows): 1.85..2.03 s without a clip, 2.22..2.31 s while an Opus file plays. Decoding costs about 0.3 s in 5 s, 6..7 % of one of the two cores. |
| Clean stream (15 s) | Played to the end; device `buf_empty_cnt` 0; the channel's own `buf_empty` count read 2 from the open and did not move. The stream ended about 0.5 s after the sender stopped. |
| Microphone during talkback | A 15 s stream: 1100 microphone packets, 0 lost, worst spacing 24.0 ms (20.9 ms without playback); video 0 lost. During the Opus file: 601 packets, 0 lost. |
| Loss | Device `buf_empty_cnt` stayed 0 and no stream ended early. The channel `buf_empty` count, over 10 s: 10 % single losses 0; 10 % in bursts of 3, 9; bursts of 5, 5; 25 % in bursts of 6, 106; 13 % in bursts of 15, 37. Each stream end adds another 10..12 while the 500 ms timeout runs. After the prebuffer each read waits for one 20 ms frame, and a gap is seen only when the packet after it arrives, so the channel runs dry during the gap and the concealed packets arrive late. Whether that is audible was not checked. |
| A clip cutting in | A 1.5 s tone during the stream took over; the stream was back about 0.2 s after the tone ended. |
| `stop` against the stream | Muted it. ffmpeg (no DTX) stayed muted until it quit, as documented; the next stream after the pause played. |
| Sender restart | After a 1.5 s pause: a new stream, plays. Back to back (a new SSRC, about 0.3 s of ffmpeg start-up between them): the new sender played within 0.5 s. |
| `kill -9` mid-clip, capture on | As on the IMX335 board: the channel stays enabled, a plain start plays, twice in a row. The `open_aenc` `vfree()` warning above appeared again. |
| `kill -9` mid-clip, capture off | The next start logged `audio out pre-clean: set_pub_attr=0x0`; two clips in a row played; no kernel message. |
| Capture off | Tone, tone at volume 30, Opus file and stream all play. On a fresh boot `i2s1_fs` read `(null)` before the first clip and 48 kHz during it. |
| The sender command | `-fec 1 -packet_loss 10` does not work: ffmpeg's RTP muxer has an `-fec` option of its own, takes the `1`, and refuses to open ("Unsupported FEC protocol 1"). `-fec:a 1 -packet_loss:a 10` sends it to the encoder. |
| Kernel warnings on a respawn | Every encoder respawn (an API `set` of a restart-only field) logs two warnings, `aenc_notify` in `open_aenc` ("Trying to vfree() bad address") and `free_contig_range` from `rgn_exit` in `open_rgn`. The released 0.96.13 build, respawned through `/api/v1/restart` on the same board, logs the same two, so they are not from this change. |

Concealment on the device's clock, against a control build of the same
source with it switched off, the same relay with the same random seed, 12 s
of an ffmpeg Opus stream each. Underruns are the AO channel's `buf_empty`
count (it reads 2 from the open); position is where playback was at the end.

| Loss | Underruns, with / without | Position, with / without |
|---|---|---|
| none | 0 / 0 | 11.34 / 11.34 s |
| 10 %, single packets | 0 / 0 | 11.32 / 11.34 s |
| 10 %, bursts of 3 | 0 / 9 | 11.34 / 11.16 s |
| 25 %, bursts of 6 (past the 5 concealed) | 20 / 141 | 10.82 / 8.36 s |
| 100 ms hold every 2 s | 0 / 0 | 11.36 / 11.34 s |
| 5 % in pairs, 60 ms hold every 1 s | 0 / 0 | 11.36 / 11.32 s |

#### The IMX662 board's audio out

The board's 5-pin "function interface" carries Audio In, Audio Out, GND,
reset/alarm out and alarm in. A bare speaker on Audio Out and GND (impedance
unknown) was silent at first, and was heard on 2026-12-11:

| Played | Volume | Heard? |
|---|---|---|
| Sine tones (2026-12-10; 440 and 1500 Hz on 2026-12-11) | 10..100 % the first day, 20, 50 and 80 % the second | No |
| WAV, full-scale square wave at 1 and 3 kHz | 100 % | Yes |
| WAV and Ogg Opus melody, Ogg Opus music, mixed loud | 100 % | Yes |
| RTP Opus stream, 35 s of the same music from ffmpeg on a PC on the LAN | 100 % | Yes; device `buf_empty_cnt` 0, no error |

Nothing in the code changed between the silent and the heard runs. The tone
generator plays a half-scale sine (-6 dBFS) and the volume takes off another
0.4 dB per percent, so 80 % peaks at -14 dBFS and even 100 % at -6.
The likely reason is that Audio Out is a line-level output with no amplifier
behind it; the level on the pin was not measured. Put an amplified speaker on
this board. An unidentified active device on the pin was also silent on
2026-12-10, which that does not explain.

There is no amplifier pin to set. HiSilicon's reference `sys_config`
(`amp_unmute_pin_mux`) and the vendor's `sys_config.ko` drive GPIO1_4
(GPIO 12) high at boot, but the vendor application then reads it as the alarm
input (its `Read Alm In` routine), so on this board it is the connector's
Alarm In pin. `speakerGpio` stays -1.

The vendor application sets three things this code does not: both outputs to
the left track (`ss_mpi_ao_set_track_mode`), the codec's output volume to 5 dB
and the DAC volumes. None is needed for sound here. The track mode was tried
and made no difference; the volume calls were not tried.

## Still to verify

Opus files and the stream have been heard (above), on a bare speaker and over
a LAN. Still open:

1. **Delay end to end** of the stream, from the sender's microphone to the
   speaker. The 380 ms upper bound above is reasoned, not measured.
2. **How loss sounds**, over a real Wi-Fi link: concealment, FEC, and the
   concealment on the device's clock added after the loss table above.

Known limits of the stream, left for later:

- **Echo:** capture keeps running during talkback, so the operator hears
  themselves back. Muting or ducking the microphone while the stream plays
  would need a change in `cv610_audio.c`; real echo cancellation (AI VQE on
  CV610, `MI_AI_SetVqeAttr` on SigmaStar) needs the output device kept open
  while the stream is armed, not opened per clip.
- **Stream volume** is restart-only (`audio.speakerVolume`).
- **`stop` against a sender that never pauses** (no DTX) mutes it for good;
  the sender has to pause for 500 ms.
- **`file=`** takes any regular file; a clip directory like `record.dir`'s
  plain-filename rule would narrow it.

The WAV and tone path, measured earlier:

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

The loader change (`CV610_AUDIO_OUT=1` in `load-cv610-online`) is no longer
open: it was measured on the IMX662 board.

## Tests

Host (`make test`), Opus: the demuxer (not Ogg, no OpusHead, surround
refused, header fields, tags larger than the buffer, a page of another
stream in between, a packet spanning two pages, the end granule, a file cut
off inside a page); the decoder (exact length after pre-skip and end trim,
mono and stereo files, one concealed packet, a bad packet adding nothing, the
120 ms cap); playback of an Opus file through `audio_out_play()`; and the RTP
stream over loopback (a lost packet concealed, the pause that ends it, a clip
cutting in and the stream coming back, `stop` muting it until it pauses).
The decode tests use the host's libopus and report SKIP without one.


Host (`make test`): WAV header parsing (good file with an extra chunk before
the data, 16 kHz, stereo, 8-bit, compressed, not RIFF, truncated, file position
after the header), the tone generator, and the playback thread against fake
hooks: sample counts for a tone and a file, replace, stop, a device that does
not open, stopping in the middle of a clip, and the per-backend support of the
config keys.
