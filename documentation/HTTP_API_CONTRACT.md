# HTTP API Contract

## Purpose
- This document is the source of truth for the runtime HTTP API.
- Any added, changed, or removed HTTP endpoint behavior must be reflected here.

## Design Principles
- Keep endpoints lean and focused on direct operational value.
- Accepted `/api/v1/set` and `/api/v1/defaults` changes are persisted to the
  registered config path before the response returns. Manual `/api/v1/restart`
  still reloads exactly what is already on disk. `/api/v1/live/set` is the
  deliberate exception: it applies live fields to the running config without
  touching disk (for high-cadence automated writers).
- Keep JSON payloads simple and descriptive.
- Keep mutability semantics explicit:
  - `live` — applied immediately without pipeline restart.
  - `restart_required` — triggers automatic pipeline reinit (teardown + rebuild).
  - `read_only` — cannot be changed via API.

## Contract Version
- `contract_version`: `0.52.0`
- `status`: `active`

## Per-Backend Field Support

`supported` in `/api/v1/capabilities` is per backend and is not cosmetic — a
`false` field is rejected by `GET /api/v1/set` and `/api/v1/live/set` with
`501 not_implemented` rather than accepted and ignored.

| Field | Star6E | Maruko | CV610 |
|---|---|---|---|
| `video0.qpDelta` | true | true | **false** |
| `video0.minQp` / `maxQp` | true | true | true |
| `video0.intraRefreshQp` | **false** | **false** | true |
| `video0.frameGateCloseSlots` / `frameGateMaxClosedMs` | true | true | true (**from 0.85.4**) |
| `outgoing.sidecarPort` | true | true | true (**from 0.74.0**) |
| `outgoing.fec` | true | true (**from 0.89.0**) | true (**from 0.88.0**) |
| `outgoing.fecPercent` | true (**from 0.96.24**) | true (**from 0.96.24**) | true (**from 0.96.24**) |
| `image.mirror` / `image.flip` | true | true | true (**from 0.75.0**) |
| `image.rotate` | true | true | **false** |
| `audio.speaker` / `speakerVolume` / `speakerGpio` / `speakerGpioInverted` / `speakerPort` | **false** | **false** | true (**from 0.96.18**) |
| `fpv.roiEnabled` / `roiQp` / `roiSteps` / `roiCenter` | true | true | true (**from 0.25.0**) |
| `isp.gainMax` / `isp.shutterMaxUs` | true | true | true (**from 0.78.0**) |
| `isp.sensorBin` | true | true | true (**from 0.81.0**, PQTools `.bin` via libbin.so) |
| `fpv.roiQp` accepted range | ±20 | ±20 | ±20 (**±30 before 0.79.0**) |
| a negative `fpv.roiQp` can overrun the bitrate target | no (**from 0.96.12**) | no (**from 0.96.12**) | no (**from 0.96.12**; 25x measured before) |
| `isp.gainMin` / `isp.shutterMinUs` / `isp.awbMode` / `isp.awbCt` | true | true | **false** |
| `outgoing.server` / `outgoing.enabled` mutability | live | live | **live from 0.26.0** (restart_required before) |
| `outgoing.server` that cannot be brought up | inert output, craft runs (**from 0.82.0**) | same | same |

`video0.qpDelta` is `false` on CV610 and `video0.intraRefreshQp` is `false` on
the SigmaStar backends because in each case the encoder accepts the value and
does not act on it. Clients should read `supported` rather than assume a field
present in the schema is live on the craft in front of them.

## Governance Rules
- Non-breaking changes: add optional fields, add new endpoints, extend enum values.
- Breaking changes: remove endpoints, rename fields, change required field semantics.
- For every breaking change: increment contract major version, add migration note, update `HISTORY.md`.
- For every non-breaking change: increment contract minor/patch version, update this file.

## Transport And Format
- HTTP/1.0, all methods use `GET` (compatible with BusyBox wget)
- Default port: 80 (configurable via `system.web_port` in config)
- Response content type: `application/json; charset=UTF-8`
- Query parameters: field name is the key, value (if any) follows `=`

## Control Socket Transport

`system.ctlSocket` (restart, default `""` = off) names a Unix datagram socket
that serves the JSON routes below to programs on the camera, with the same
handlers, rules and bodies as HTTP. It is for a local program that writes
often: no TCP connection per request, and no waiting behind an HTTP client that
is slow to send its request. Suggested path: `/var/run/waybeam.ctl`.

```
request:  [<id> SP] <path>[?<query>]
reply:    [<id> SP] <status> SP <json>

-> 17 /api/v1/live/set?video0.bitrate=4000
<- 17 200 {"ok":true,"data":{...}}
```

- One datagram per request and per reply, printable ASCII, no terminator.
- `<path>[?<query>]` is what follows the host in the HTTP URL, encoded the same
  way: at most 255 and 511 bytes. The method is always GET.
- `<id>` is optional, 1 to 16 characters from `[A-Za-z0-9_-]`, and is echoed. Use
  one to recognise a late reply to a request you gave up on.
- `<status>` is the HTTP status and `<json>` the HTTP body. The socket adds
  `400 invalid_request` for a malformed or over-long request (HTTP truncates),
  `413 too_large` and `415 not_json`. A route that answers 415 has still run.
- A reply is at most 64 KiB, id and status included.
- **The client must be bound**, to a path or by autobind (`bind()` with only
  `sun_family`). A request from an unbound socket is executed, but there is
  nowhere to send the reply.
- **Read every reply.** venc never waits for a client: a reply it cannot queue is
  dropped, though the request has run. Unread replies use up one send buffer
  shared by all clients, so a client that sends and never reads ends up stopping
  the replies to everyone, until it reads or closes its socket. venc logs the
  first dropped reply.
- **Use a send and a receive timeout.** A send waits while the socket's request
  queue is full, as a long download can make it. A dropped reply gives no
  error, nor does a request still queued when venc stops. No reply means the
  outcome is unknown: reconnect and ask again.
- Requests run in arrival order, and one at a time with HTTP requests: a
  recording download, a `snapshot.jpg` in progress, or an HTTP client slow to
  read a large response delays both.
- A request that restarts venc is answered first. While the pipeline is being
  rebuilt the answer is `503 paused`; across a respawn the socket is closed and
  made anew, so a connected client must reconnect on `ECONNREFUSED`, `ENOTCONN`
  or `ENOENT`, and retry until `connect()` succeeds. One that sends each
  request with `sendto()` has nothing to reconnect: there, those errors mean no
  answer, try again.
- The path must be absolute and at most 107 bytes; `/api/v1/set` refuses
  anything else with `409 validation_failed`. A bad path in the config file, a
  path in use or one that is not a socket does not stop venc: it logs why and
  runs without the socket. A stale socket is replaced. The file mode is `0660`.

`tools/venc_ctl.c` (`make venc-ctl`) is a small client and the bench for it.

## Standard Response Envelope

### Success
```json
{
  "ok": true,
  "data": {}
}
```

### Error
```json
{
  "ok": false,
  "error": {
    "code": "string_code",
    "message": "human readable message"
  }
}
```

## Error Codes
| Code | HTTP Status | Meaning |
|------|-------------|---------|
| `invalid_request` | 400 | Missing or malformed parameters |
| `validation_failed` | 400/409 | Value rejected by field or config validation |
| `not_found` | 404 | Unknown field or route |
| `record_active` | 409 | Action blocked while recording is in progress |
| `not_implemented` | 501 | Apply callback not available for this field |
| `internal_error` | 500 | Server-side failure |
| `paused` | 503 | The pipeline is being rebuilt; retry |
| `too_large` | 413 | Control socket only: the reply exceeds 64 KiB; use HTTP |
| `not_json` | 415 | Control socket only: the route does not answer JSON; use HTTP |

## Endpoints

### `GET /api/v1/version`

Return app, backend, schema, and contract version information.

```bash
curl http://<device-ip>/api/v1/version
```

Response `200`:
```json
{
  "ok": true,
  "data": {
    "app_version": "0.98.0",
    "contract_version": "0.52.0",
    "config_schema_version": "1.0.0",
    "backend": "star6e"
  }
}
```

### `GET /api/v1/config`

Return the full active runtime config.

```bash
curl http://<device-ip>/api/v1/config
```

Response `200`:
```json
{
  "ok": true,
  "data": {
    "config": {
      "system": { "webPort": 80, "ctlSocket": "", "overclockLevel": 2, "verbose": false },
      "sensor": { "index": -1, "mode": -1 },
      "isp": { "sensorBin": "/etc/sensors/imx415_greg_fpvXVIII-gpt200.bin", "aeFps": 15, "gainMax": 0, "awbMode": "auto", "awbCt": 5500, "keepAspect": true },
      "image": { "mirror": false, "flip": false, "rotate": 0 },
      "video0": { "rcMode": "cbr", "fps": 90, "size": "auto", "bitrate": 8192, "gopSize": 1.0, "qpDelta": 0, "sliceCount": 1, "resilience": "off", "intraRefreshQp": 0, "zoomX": 0.5, "zoomY": 0.5, "framing": "off", "frameGateCloseSlots": 0, "frameGateMaxClosedMs": 0 },
      "outgoing": { "enabled": true, "server": "udp://192.168.2.20:5600", "maxPayloadSize": 1400, "connectedUdp": false, "allowUnixEncoderStall": false },
      "fpv": { "roiEnabled": false, "roiQp": -20, "roiSteps": 2, "roiCenter": 0.4, "noiseLevel": 0 },
      "record": { "enabled": false, "mode": "off", "dir": "/tmp/sdcard", "format": "ts", "maxSeconds": 300, "maxMB": 500 },
      "debug": { "showOsd": false }
    },
    "runtime": {
      "active_precrop": { "x": 0, "y": 240, "w": 2560, "h": 1440 },
      "vpe_taps": { "port0": ["main", "jpeg"], "port1": "detect" }
    }
  }
}
```

The `runtime` block is read-only and reports pipeline state that is not
part of the editable config:

- `active_precrop` — VIF crop rectangle currently programmed (includes
  any sensor overscan offsets or SCL crop origin). Present whenever a
  Star6E or Maruko pipeline has been started; absent before pipeline start
  or after pipeline stop.
- `vpe_taps` — VPE scaler-output ownership (Star6E only; absent on Maruko
  and before pipeline start). `port0` is the main SCL output, a 1:N-shareable
  buffer listing its consumers (`main` — the H.265 encoder, always present;
  plus `jpeg` when the snapshot channel is up and `record` when a dual/record
  channel is bound — these bind alongside on the same buffer, not a second
  scaler). `port1` is the **single** second scaler output: a string naming its
  sole owner (`"stab"` or `"detect"`), or `null` when free. The arbiter refuses
  a second `port1` claim, so `stab` and `detect` are mutually exclusive on the
  hardware; `stab-fill` rides `port0` only (no `port1` tap) but stays mutually
  exclusive with `detect` by resource policy.

### `GET /api/v1/capabilities`

Return per-field mutability and backend support.

```bash
curl http://<device-ip>/api/v1/capabilities
```

Response `200`:
```json
{
  "ok": true,
  "data": {
    "fields": {
      "video0.bitrate": { "mutability": "live", "supported": true },
      "video0.fps": { "mutability": "live", "supported": true },
      "video0.gop_size": { "mutability": "live", "supported": true },
      "video0.qp_delta": { "mutability": "live", "supported": true },
      "video0.size": { "mutability": "restart_required", "supported": true },
      "video0.slice_count": { "mutability": "restart_required", "supported": true },
      "video0.low_latency": { "mutability": "restart_required", "supported": false },
      "video0.resilience": { "mutability": "restart_required", "supported": true },
      "video0.intra_refresh_qp": { "mutability": "restart_required", "supported": false },
      "video0.zoom_x": { "mutability": "live", "supported": true },
      "video0.zoom_y": { "mutability": "live", "supported": true },
      "video0.framing": { "mutability": "restart_required", "supported": true },
      "system.verbose": { "mutability": "live", "supported": true },
      "outgoing.enabled": { "mutability": "live", "supported": true },
      "outgoing.server": { "mutability": "live", "supported": true },
      "outgoing.connected_udp": { "mutability": "restart_required", "supported": true },
      "outgoing.allow_unix_encoder_stall": { "mutability": "restart_required", "supported": true },
      "discovery.enabled": { "mutability": "restart_required", "supported": true },
      "discovery.service_type": { "mutability": "restart_required", "supported": true },
      "discovery.name": { "mutability": "restart_required", "supported": true },
      "discovery.bare_alias": { "mutability": "restart_required", "supported": true },
      "fpv.roi_qp": { "mutability": "live", "supported": true },
      "video0.stab_crop_pct": {
        "mutability": "restart_required", "supported": true,
        "ui": {
          "group": "Stabilization", "label": "Stab crop %", "control": "number",
          "min": 60, "max": 100, "step": 1, "tooltip": "Kept-frame percentage ..."
        }
      },
      "video0.pause_stab": {
        "mutability": "live", "supported": true,
        "ui": {
          "group": "Stabilization", "label": "Pause stab", "control": "toggle",
          "tooltip": "Live pause for framing=stab and stab-fill ..."
        }
      }
    }
  }
}
```
(truncated — all fields listed in actual response)

`video0.slice_count` / JSON `video0.sliceCount` requests 1–32 H.265 slices
per picture; 1 disables splitting. Star6E, Maruko and CV610 advertise the
field. The request is mapped to backend row geometry, so delivered counts may
quantize or saturate; startup performs vendor Set/Get verification and fails
an explicit multi-slice request when the backend cannot apply it. Slice NALs
remain one whole access unit for RTP, recording and frame-SHM, unless
`video0.low_latency` is on.

`video0.low_latency` / JSON `video0.lowLatency` (CV610 only, restart-only,
default `false`) sends each slice's RTP packets as soon as the encoder
finishes that slice, and lets VPSS release rows to the encoder after one slice
height (32 px × LCU rows per slice: 128 lines at 720p with 6 slices, 192 at
1080p) instead of after the whole frame. Packets on the wire are the same as
whole-frame output (marker on the last NAL, one RTP timestamp per frame, FEC
parity after the marker); only their timing moves. Measured on IMX662 with 6
slices: frame end 15.5 → 9.4 ms at 720p100 and 27.2 → 15.2 ms at 1080p60. It
requires `sliceCount >= 2`, a `udp://` or `unix://` server, and no SVC-T
(a resilience preset with `refBase`); other configurations are refused with a
message. Star6E and Maruko advertise it unsupported. Recording and the
sidecar still see one whole access unit per frame.

`data.routes` (added 0.18.4) reports which optional routes the running
backend actually services, so a client does not have to call an expensive
endpoint just to discover whether it exists:

```json
{"ok":true,"data":{"routes":{"iq":true,"iq_import":false},"fields":{ ... }}}
```

| key | meaning |
|---|---|
| `iq` | `/api/v1/iq` and `/api/v1/iq/set` are serviced (the backend registers **both** `query_iq_info` and `apply_iq_param`). |
| `iq_import` | `/api/v1/iq/import` is compiled in (Star6E/Maruko only). |
| `iq_export_bin` | `/api/v1/iq/export_bin` is serviced (the backend registers `export_isp_bin`; CV610 only). |

Absent `routes` means an older build: treat every route as possibly present
and fall back to calling it.

`supported` is backend-specific. Current Star6E and Maruko builds both expose
the digital zoom fields, and drive intra refresh from the
`video0.resilience` preset — but `video0.intraRefreshQp` is advertised on
CV610 only, because the SigmaStar encoder stores it and ignores it. See the
per-backend table above.

A field MAY carry an optional `ui` object (data-driven field schema): when
present the dashboard renders a control for it generically — no `dashboard.html`
edit or webui-blob rebuild is needed to surface a new module field.  Keys:
`group` (collapsible section title), `label`, `control`
(`toggle`|`number`|`select`|`text`), `min`/`max`/`step` (for `number`),
`options` (array, for `select`), `tooltip`.  Fields without `ui` use the
dashboard's static schema.  The entire **Stabilization** section is data-driven:
the four persisted `video0.stab_*` knobs (`stab_crop_pct`, `stab_kalman_q`,
`stab_kalman_r`, `stab_recenter_speed`) plus the runtime-only `video0.pause_stab`
(the live stab pause — not in `/api/v1/config`) are all surfaced this way.  So
is the **Snapshot** section (`snapshot.enabled`, `snapshot.quality`,
`snapshot.width`, `snapshot.height`) — the switch for both snapshot endpoints,
which was API-only before.

### `GET /api/v1/config.json`

Majestic-compatible alias of `/api/v1/config`.

```bash
curl http://<device-ip>/api/v1/config.json
```

### `GET /api/v1/get?<field_name>`

Read a single config field. The field name is the query parameter key (no value needed).

```bash
# Read current bitrate
curl "http://<device-ip>/api/v1/get?video0.bitrate"

# Read current qpDelta
curl "http://<device-ip>/api/v1/get?video0.qp_delta"

# Read current resilience preset
curl "http://<device-ip>/api/v1/get?video0.resilience"

# Read a string field
curl "http://<device-ip>/api/v1/get?isp.sensor_bin"
```

Response `200`:
```json
{"ok":true,"data":{"field":"video0.bitrate","value":8192}}
```
```json
{"ok":true,"data":{"field":"video0.resilience","value":"off"}}
```
```json
{"ok":true,"data":{"field":"video0.qp_delta","value":0}}
```
```json
{"ok":true,"data":{"field":"isp.sensor_bin","value":"/etc/sensors/imx415_greg_fpvXVIII-gpt200.bin"}}
```

Error `400` — missing field name:
```json
{"ok":false,"error":{"code":"invalid_request","message":"missing query parameter (field name)"}}
```

Error `404` — unknown field:
```json
{"ok":false,"error":{"code":"not_found","message":"unknown config field"}}
```

Majestic-style camelCase aliases are also accepted for selected fields,
including `fpv.roiQp`, `fpv.roiEnabled`, `fpv.roiSteps`, `fpv.roiCenter`,
`fpv.noiseLevel`, `isp.sensorBin`, `isp.awbMode`, `isp.awbCt`,
`isp.keepAspect`, `isp.shutterRule180`,
`video0.rcMode`, `video0.gopSize`, `video0.qpDelta`,
`video0.intraRefreshMode`, `video0.intraRefreshLines`,
`video0.intraRefreshQp`, `video0.zoomX`, `video0.zoomY`, `video0.framing`,
`outgoing.maxPayloadSize`,
`outgoing.audioPort`, `system.webPort`, and `system.overclockLevel`.

### `GET /api/v1/set?<field_name>=<value>`

Write a config field. The field name is the query key, the new value follows `=`.

**Live fields** (`mutability: "live"`) are applied immediately without pipeline restart:

```bash
# Change bitrate to 4096 kbps
curl "http://<device-ip>/api/v1/set?video0.bitrate=4096"

# Change FPS
curl "http://<device-ip>/api/v1/set?video0.fps=60"

# Swap ISP tuning bin (empty = auto-detect /etc/sensors/<sensor>.bin)
curl "http://<device-ip>/api/v1/set?isp.sensorBin=/etc/sensors/imx415_fpv.bin"

# Change GOP interval (seconds between keyframes; 0 = all-intra)
curl "http://<device-ip>/api/v1/set?video0.gop_size=0.5"

# Bias relative I-frame QP (Majestic-compatible range: -12..12)
curl "http://<device-ip>/api/v1/set?video0.qp_delta=-4"

# Pan within the active digital zoom crop
curl "http://<device-ip>/api/v1/set?video0.zoomX=0.25&video0.zoomY=0.75"

# Apply multiple live fields atomically in one request
curl "http://<device-ip>/api/v1/set?video0.bitrate=4096&system.verbose=true"

# Coupled live timing changes can be sent together
curl "http://<device-ip>/api/v1/set?video0.fps=30&video0.gopSize=1.0"
```

If a `GET /api/v1/set` request contains multiple `key=value` pairs joined by
`&`, every field must be live. Mixed live + restart requests are rejected.
Duplicate fields are also rejected after alias canonicalization, so
`video0.qp_delta` and `video0.qpDelta` cannot appear in the same batch.

Response `200`:
```json
{"ok":true,"data":{"field":"video0.bitrate","value":4096}}
```

Response `200` for multi-set:
```json
{"ok":true,"data":{"applied":[{"field":"video0.bitrate","value":4096},{"field":"system.verbose","value":true}]}}
```

**Restart-required fields** (`mutability: "restart_required"`) trigger an automatic
pipeline reinit (sensor→VIF→VPE→VENC teardown and rebuild):

```bash
# Change resolution (single call, triggers one pipeline reinit)
curl "http://<device-ip>/api/v1/set?video0.size=1280x720"

# Use sensor native resolution (default — no downscaling)
curl "http://<device-ip>/api/v1/set?video0.size=auto"

# Preset shortcuts also work
curl "http://<device-ip>/api/v1/set?video0.size=720p"
curl "http://<device-ip>/api/v1/set?video0.size=1080p"

# Enable 2x digital zoom (encoded resolution becomes half width/height)
curl "http://<device-ip>/api/v1/set?video0.framing=zoom-2x"
```

Response `200` (includes `"reinit_pending": true`):
```json
{"ok":true,"data":{"field":"video0.size","value":"1280x720","reinit_pending":true}}
```

Restart/reinit writes stay single-field by design. Even though the main loop
debounces reinit requests, clients should send restart-required changes one at
a time and let each accepted write schedule the pipeline rebuild.

**Validation errors** — some values are rejected before being applied:

```bash
# Attempt to set the retired video0.codec field
curl "http://<device-ip>/api/v1/set?video0.codec=h264"
```

Error `404`:
```json
{"ok":false,"error":{"code":"not_found","message":"unknown config field"}}
```

Video codec is hardcoded H.265; the field was retired with the
resilience-preset consolidation (see HISTORY 0.10.12).

Error `501` — apply callback not available:
```json
{"ok":false,"error":{"code":"not_implemented","message":"apply callback not available"}}
```

Error `400` — multi-set included a restart-required field:
```json
{"ok":false,"error":{"code":"invalid_request","message":"multi-set only supports live fields; restart-required fields must be set one at a time"}}
```

The same camelCase aliases listed above are accepted here for
Majestic-oriented clients.

### `GET /api/v1/live/set?<field_name>=<value>`

`/api/v1/set`'s field surface, applied to the **running config only — no
write to `/etc/waybeam.json`**. Built for high-cadence automated writers
(waybeam-link adaptive bitrate/caps/fps actuation), where persist-on-set
would wear flash and boot into the last adaptive transient.

```bash
# Volatile bitrate change: applied live, gone after restart
curl "http://<device-ip>/api/v1/live/set?video0.bitrate=4096"

# Multi-set works identically (all fields must be live)
curl "http://<device-ip>/api/v1/live/set?video0.minQp=28&video0.maxQp=44"
```

Semantics:
- **Live fields only.** Restart-required fields are rejected with `400`
  (`"restart-class field requires persistence; use /api/v1/set"`) — a
  pipeline reinit reloads from disk, which would silently discard a volatile
  value.
- Responses (success and error) are byte-identical in shape to
  `/api/v1/set`.
- A later persisting `/api/v1/set` or `/api/v1/defaults` snapshots the
  **whole running config, earlier volatile changes included** — one config
  struct, by design. Deployments that must keep a field volatile should
  route all writers of that field through `/live/set` (waybeam-link's
  single-bitrate-authority rule).
- Detection: builds without this endpoint answer `404 no matching route`,
  so clients can probe once and fall back to `/api/v1/set`.

### `video0.qp_delta`

- Type: signed integer
- Range: `-12..12`
- Mutability: `live`
- Alias: `video0.qpDelta`
- Semantics: adjusts I-frame QP relative to P-frame. Note the sign: negative
  values **raise** the I-frame's QP relative to P, making I-frames **smaller**;
  positive values lower it, making them larger. Delivered rate does not move —
  it is a redistribution knob, not a rate knob. See the measured sweep under
  "Rate-control QP knobs" in `README.md`.

### `video0.framing`, `video0.zoom_x`, `video0.zoom_y`, `video0.stab_crop_pct`, `video0.stab_kalman_q`, `video0.stab_kalman_r`, `video0.stab_recenter_speed`

- `video0.framing`: string preset — the single knob for what the VPE crop does.
  - Values: `off` | `stab` (image stabilization, crop+shrink, Star6E only) |
    `stab-fill` (image stabilization, floating image on a black border, Star6E
    only; encode stays full-res, `stabCropPct` sets the shift/border budget) |
    `zoom-1.25x` | `zoom-1.50x` | `zoom-1.75x` | `zoom-2x` | `zoom-3x` |
    `zoom-4x` (digital zoom, both backends).
  - Mutability: `restart_required` (changes encoded resolution / pipeline).
- `video0.pauseStab`: bool, live (`stab` **and** `stab-fill`) — glide the
  stabilized window (`stab`: HW crop) / floating image (`stab-fill`) back to
  centre via a software ramp, no rebind.  Runtime-only: not persisted, always
  boots `false`.  No effect under `framing=off` or zoom.
- `video0.stabCropPct`: the stab crop / shift budget; clamped to **[60, 100]**
  for a stab preset (a smaller value is rejected by the API and floored on
  load).
  - The preset expands internally into the zoom crop fraction (zoom presets) or
    the stabilization crop/recenter (`stab`); the two are mutually exclusive.
    There is no settable continuous `zoom_pct` — use a zoom preset.
- `video0.stab_crop_pct`, `video0.stab_kalman_q`, `video0.stab_kalman_r`,
  `video0.stab_recenter_speed`: mutability `restart_required`. Aliases
  `video0.stabCropPct`, `video0.stabKalmanQ`, `video0.stabKalmanR`,
  `video0.stabRecenterSpeed`. Tuning for the shared Kalman stabilization control
  law — read *after* preset expansion so an explicit value wins, while a plain
  `framing=stab`/`stab-fill` keeps the preset defaults. Re-selecting the preset
  resets them, so set framing first. Inert under `off`/`zoom-*`. **Both presets
  use the same law, so identical values give identical behaviour.**
  - `stab_crop_pct`: uint. `0` = preset default (80); else `60..100` kept-frame %
    (`stab`) / shift+border budget (`stab-fill`). Clamped to **[60, 100]** for an
    active stab preset (smaller is rejected by the API and floored on load).
    Smaller % = larger dead border = more motion headroom, tighter/more-bordered
    frame.
  - `stab_kalman_q`: double, `0.001..1.0` (default 0.03). Process noise / **pan
    response** — higher = the view follows slow pans sooner (weaker hold); lower
    = holds tighter and more locked. The estimate eases the offset back to centre
    on its own (no separate recenter).
  - `stab_kalman_r`: double, `0.1..50.0` (default 2.0). Measurement noise /
    **smoothness** — higher = smoother but laggier; lower = snappier, more jitter
    passes through. Primary feel knob.
  - `stab_recenter_speed`: uint, `0..3600`. Only the `pauseStab` glide-home rate
    (`0` = default ramp); inert during normal stabilization.
- `video0.zoom_x`, `video0.zoom_y`: double, `0.0..1.0`, mutability `live`.
  Aliases `video0.zoomX`, `video0.zoomY`.
- Semantics: digital zoom uses a 1:1 crop — the crop window and encoded output
  resolution shrink together (1920×1080 → `zoom-2x` 960×528, `zoom-3x` 640×352,
  `zoom-4x` 480×256); no SCL upscale, no extra output bandwidth, so the deep
  3×/4× crops are not bound by the SCL ~2× upscale ceiling. `zoom_x`/`zoom_y`
  move the crop center
  live inside the active aspect-ratio-corrected source surface. Under `stab`
  the crop is always centered (`zoom_x`/`zoom_y` are ignored).

### `GET /api/v1/fps/config`

Return the configured target FPS from the active runtime config.

```bash
curl http://<device-ip>/api/v1/fps/config
```

Response `200`:
```json
{"ok":true,"data":{"fps":60}}
```

### `GET /api/v1/fps/live`

Return the live/applied FPS reported by the active backend. If a backend does
not expose a distinct live value, this falls back to the configured FPS.

```bash
curl http://<device-ip>/api/v1/fps/live
```

Response `200`:
```json
{"ok":true,"data":{"fps":60}}
```

### Output Enable/Disable

The `outgoing.enabled` field controls whether encoded frames are sent over UDP.

```bash
# Enable output (starts sending, restores FPS, issues IDR)
curl "http://<device-ip>/api/v1/set?outgoing.enabled=true"

# Disable output (stops sending, reduces FPS to 5fps idle)
curl "http://<device-ip>/api/v1/set?outgoing.enabled=false"
```

**Behavior when disabled:**
- FPS is reduced to 5fps (idle rate) to minimize sensor/ISP power draw.
- Encoder keeps running at the reduced rate; frames are encoded and discarded.
- The previous FPS is stored and restored when output is re-enabled.
- An IDR keyframe is issued on re-enable for immediate stream sync.

### A destination that cannot be brought up

From **0.82.0**, on all three backends, an `outgoing.server` the craft cannot
bring up is handled differently depending on *when* it is seen:

- **At boot** it is **not fatal**. The craft starts with the output inert: an
  `ERROR` naming the URI goes to the log, `GET /api/v1/transport/status`
  reports `"active": false`, and the HTTP API is reachable. Setting a working
  `outgoing.server` recovers the output **live, with no restart**. Before
  0.82.0 the daemon brought the whole pipeline up and then exited, leaving no
  video *and* no API — so a one-line config error could only be corrected over
  ssh.
- **On a live change** it is **refused**: `/api/v1/set?outgoing.server=…`
  returns an error, the running transport is untouched, and the previous value
  stays both in memory and on disk. The asymmetry is deliberate — a live
  retarget has a working output to lose, a boot does not.

Note that names are not resolved: a destination is `udp://<IPv4>:<port>` or
`unix://<path>`, so `udp://somehost:5600` is refused at both points.

**Default:** `false` — output must be explicitly enabled. Configure `outgoing.server`
before enabling.

### Live Destination Redirect

The `outgoing.server` field can be changed at runtime to redirect the stream.

```bash
# Redirect stream to a different GCS
curl "http://<device-ip>/api/v1/set?outgoing.server=udp://<receiver-ip>:5600"
```

- Accepted URI schemes:
  - `udp://HOST:PORT` — standard UDP datagram output
  - `unix://NAME` — Linux abstract Unix datagram socket `@NAME`
  - `frame-shm://NAME` — shared-memory **whole-frame** ring buffer (Annex-B
    frames, no RTP); for a same-host FEC consumer. Wire format:
    `protocols/frame-shm.md` in the coordination repo.
- No pipeline restart required.
- An IDR keyframe is issued after the change for stream continuity.
- If `connectedUdp` is enabled, the UDP socket is re-connected to the new destination.
- Live redirects support `udp://` and `unix://`. Live switch to/from `frame-shm://` is not supported (restart required).
- `connectedUdp` applies only to `udp://`.
- `frame-shm://` is video-only. It cannot share audio; use a nonzero `audioPort` for separate UDP audio. With audio and output enabled, `audioPort=0` on `frame-shm://` has no audio destination. On every backend `/api/v1/set` refuses to create it (`409 validation_failed`; a set on a config that already carries it is not refused), and a config file carrying it starts with audio record-only (captured into recordings, never streamed) plus one `[venc_config] WARNING` line — video always comes up, and the config is not changed, so a later save persists nothing new (since venc 0.96.9; before, CV610 refused to start and Star6E and Maruko recorded audio and failed every send).
- On every backend, `audioPort=0` sends audio to the active video destination for both `udp://` and `unix://`, always as RTP with the same payload types as a dedicated port (Maruko sent an `AA 01`-framed raw chunk over `unix://` until venc 0.96.7). Audio keeps its own SSRC and sequence and is never covered by RS parity; the receiver splits the streams by payload type.
- On Star6E and Maruko, a nonzero `audioPort` keeps audio on a dedicated UDP port. With `unix://` or `frame-shm://` video output, that dedicated audio port is sent to `127.0.0.1:<audioPort>`.
- `frame-shm://` publishes whole Annex-B frames into an 8-slot SPSC ring (384 KB per slot on Star6E and Maruko, 512 KB on CV610 — 16 × 512 KB is the ring *format*'s default, not what any venc backend creates); each slot is prefixed with an 8-byte `VencFrameMeta` (`pts`, `codec`, `flags`; `flags` bit 0 = IDR). On a full ring the encoder drops the frame and keeps running (never blocks). `outgoing.maxPayloadSize` does not apply (no packetization). `GET /api/v1/transport/status` reports `"transport":"frame-shm"` with `framesSent`/`fillPct`/`transportDrops`/`oversizeDrops`.

### Payload Size and Send Feedback

```bash
# Live: change max payload size on the fly (576..4000)
curl "http://<device-ip>/api/v1/set?outgoing.maxPayloadSize=4000"

# Restart-only
curl "http://<device-ip>/api/v1/set?outgoing.connected_udp=true"
curl "http://<device-ip>/api/v1/set?outgoing.allowUnixEncoderStall=true"
```

- `outgoing.max_payload_size`: Maximum RTP packet payload in bytes. Default `1400`.
  `MUT_LIVE` — applies on the next encoded frame; in-flight packetization for the
  current frame keeps the old size. Range `[576, 4000]`. Values above ~1472 require
  end-to-end MTU support (e.g. Realtek's 3993-byte jumbo-frame links); on a
  standard 1500-MTU path the kernel will IP-fragment, defeating the point.
  Composes with other live fields in a single multi-set request — for example
  `?video0.bitrate=8000&outgoing.maxPayloadSize=4000` applies both atomically.
  Live updates are accepted on the RTP transports (`udp://`, `unix://`).
- `outgoing.fec`: Live boolean, default `false`. Star6E, CV610 from 0.88.0 and
  Maruko from 0.89.0 (Maruko: the main stream only, never the dual-stream
  second channel). Before that a backend without parity advertised it
  unsupported, ignored a configured value and, from 0.87.4, did not validate
  it; every backend now validates it, so a Maruko config pairing `fec:true`
  with a `frame-shm://` server no longer loads. All backends send identical parity. Sends Reed–Solomon parity after each frame's
  packets on the same socket, per `protocols/venc-fec.md` in the coordination repo:
  PT 100, its own SSRC and sequence space, at most 3800 B per datagram,
  `outgoing.fecPercent` of the video. `video0.bitrate` stays the **total** on
  the wire: the encoder is programmed with its video share (at startup and on
  every live write), parity takes the rest.
  Requires a `udp://` or `unix://` server (or none yet), and
  `maxPayloadSize <= 3780`; those combinations are rejected, including a live
  `maxPayloadSize` above 3780 while it is on. The rule is checked on the whole
  request, so `fec=true&maxPayloadSize=1400` is accepted in either order, and on
  the config file at startup: a file pairing `fec:true` with a `frame-shm://`
  server (CV610's usual transport) or `maxPayloadSize` above 3780 does not load.
  A live toggle re-programs the encoder bitrate (one IDR on Star6E, none on
  CV610, where the GOP cadence runs straight through; one on Maruko) and parity
  starts or stops at the next frame boundary; a toggle never splits a frame.
- `outgoing.fecPercent` / `outgoing.fec_percent` (from venc 0.96.24): Live
  integer 5..60, default `25` (the fixed ratio before 0.96.24). RS parity as
  a percentage of the video's datagram bytes, held by a byte budget carried
  between frames. Every block (every frame up to 40 packets) gets at least
  one parity datagram: one the budget cannot pay for is borrowed and repaid
  by later frames, so the average stays at the percent. On frames of only a
  few packets one parity datagram costs more than the percent (about
  130/packets %); then the floor wins, parity never exceeds 60 % of the
  video, and a block the 60 % cannot pay for goes without
  (`fecUnprotected`). The encoder is given `total x 100 / (100 + p)`, where
  `p` is the percent or, when more, what the floor costs: the larger of its
  cost measured on the stream (once it has sent parity for 16 frames) and
  its estimate from the current `video0.bitrate`, `fps`, `sliceCount` and
  `maxPayloadSize`, at most 60. It is re-worked out on every `video0.bitrate` write, so
  `video0.bitrate` stays the wire total. A whole number outside 5..60 gets
  409; one that is not an unsigned 16-bit number (negative, over 65535, not
  a number) gets 400, as for every unsigned field. A config file value is
  clamped. A change while `outgoing.fec` is on
  re-programs the encoder bitrate (one IDR on Star6E and Maruko, none on
  CV610); while it is off it is only stored. Same live group as
  `outgoing.fec`, so `fec=true&fecPercent=40` applies as one change.
- `outgoing.connected_udp`: When `true`, calls `connect()` on the UDP socket so the kernel
  returns ICMP port-unreachable errors via `sendmsg()`. Useful for detecting that a receiver
  is down. Default `false` (fire-and-forget).
- `outgoing.allow_unix_encoder_stall`: Restart-required boolean, default `false`.
  When `false`, `unix://` sends use the 2 ms socket timeout and cumulative
  approximately 4 ms RTP frame budget; sustained pressure drops the unsent
  remainder of the frame so the encoder stays live. On CV610 the first send
  that times out drops the rest of the frame: at most one timeout per frame.
  When `true`, those two
  bounds are disabled for `unix://` only: a full consumer queue blocks the
  encoder output thread until the consumer resumes, preserving the legacy
  behavior. UDP and `frame-shm://` are unaffected. The 256-datagram
  queue recommendation remains active in both modes.

### Live FPS Control — Behavior Details

Setting `video0.fps` via the API applies **hardware-level frame decimation** within the
active sensor mode. The sensor runs at the rate it was last programmed to (at startup,
`video0.fps`); the MI_SYS bind layer between VPE and VENC drops frames to match a lower
requested rate. On Star6E (since 0.87.3) and Maruko (since 0.87.5) a request above the
programmed rate re-programs the sensor first (`MI_SNR_SetFps`, up to the mode's `maxFps`),
except on a fallback sensor rate, with the dual stream, under Maruko `stab`/`stab-fill`
framing, or after the sensor once refused; then the rate stays at what the sensor runs.
The RTP timestamp step follows the delivered rate.

```bash
# On a 90fps sensor mode started at 90: set output to 30fps (sensor stays at 90, VENC receives 30)
curl "http://<device-ip>/api/v1/set?video0.fps=30"

# Set output to 60fps
curl "http://<device-ip>/api/v1/set?video0.fps=60"

# Restore full sensor rate
curl "http://<device-ip>/api/v1/set?video0.fps=90"
```

**Clamping:** If the requested FPS exceeds the current sensor mode's `maxFps`, the value
is silently clamped to the mode maximum. For example, requesting 120fps on a 90fps mode
sets the output to 90fps. To access a higher sensor mode, edit `/etc/waybeam.json` and
restart the process.

**What happens under the hood:**
1. On a raise above the programmed rate (see above), the exposure cap moves and the
   sensor is re-programmed
2. VPE→VENC bind is torn down and re-established with `src_fps:dst_fps` ratio
3. VENC rate control `fpsNum` is updated for correct bitrate allocation
4. No pipeline restart — latency is sub-second

**Mode switching:** a live fps change cannot change sensor mode (e.g. 90fps→120fps). That
takes a pipeline rebuild: set `sensor.mode` or `video0.size` (restart-class), or edit
`/etc/waybeam.json` and call `/api/v1/restart`. On Star6E (from 0.96.29) a rebuild whose
changes are all `sensor`/`image`/`video0`/`isp`/`record` keys (not `record.mode`) runs in
the same process in ~0.5 s; other changes, and every Maruko and CV610 rebuild, still
respawn the process (~20 s). Either way a restart-class set answers `"reinit_pending": true`
and `/api/v1/restart` answers `"reinit": true`.

### `GET /api/v1/restart`

Reload `/etc/waybeam.json` from disk and rebuild the pipeline. Equivalent to sending
`SIGHUP`. This endpoint does NOT write the in-memory config back to disk, so a manual
file swap (editor, scp, json_cli) followed by `/api/v1/restart` reloads exactly what
was placed on disk.

In v0.7.8 persistence moved into the `/api/v1/set` layer — every set (LIVE or RESTART)
now saves to disk before returning, so the WebUI "Save & Restart" flow (applyChanges
→ /api/v1/restart) ends with the on-disk copy already matching memory before the
reload runs.

```bash
curl http://<device-ip>/api/v1/restart
```

Response `200`:
```json
{"ok":true,"data":{"reinit":true}}
```

### `GET /api/v1/defaults`

Overwrite the in-memory config with compiled-in defaults, persist to `/etc/waybeam.json`,
then trigger a full pipeline reinit. Drives the "Restore Defaults" button in the WebUI.

Added in v0.7.8. The `saved` field in the response reflects whether persistence
actually succeeded — `false` means the runtime is at defaults but the on-disk copy is
stale (e.g. disk full, readonly FS, permission error); check the venc log for the
`[venc_config] ERROR:` line.

```bash
curl http://<device-ip>/api/v1/defaults
```

Response `200`:
```json
{"ok":true,"data":{"defaults":true,"reinit":true,"saved":true}}
```

### `GET /api/v1/ae`

Return live AE diagnostics from the active backend.

```bash
curl http://<device-ip>/api/v1/ae
```

Response `200`:
```json
{
  "ok": true,
  "data": {
    "sensor_plane": { "ret": 0, "pad": 0, "shutter_us": 1112, "sensor_gain_x1024": 10240, "comp_gain_x1024": 1024 },
    "exposure_limit": { "ret": 0, "min_shutter_us": 150, "max_shutter_us": 10000, "min_sensor_gain": 1024, "max_sensor_gain": 30000, "min_isp_gain": 1024, "max_isp_gain": 1024 },
    "exposure_info": { "ret": 0, "stable": true, "reach_boundary": false, "long_us": 9999, "long_sensor_gain_x1024": 1673, "long_isp_gain_x1024": 1024, "luma_y": 236, "avg_y": 247 },
    "state": { "ret": 0, "raw": 0, "name": "normal" },
    "expo_mode": { "ret": 0, "raw": 0, "name": "auto" },
    "metrics": { "exposure_us": 9999, "sensor_gain_x1024": 1673, "isp_gain_x1024": 1024, "fps": 90 },
    "runtime": { "sensor_fps": 90, "active_precrop": { "x": 0, "y": 240, "w": 2560, "h": 1440 } }
  }
}
```

`runtime.active_precrop` is included on both backends whenever the
pipeline has been started; it is omitted before the first start and
after a stop.

Error `501`:
```json
{"ok":false,"error":{"code":"not_implemented","message":"AE query not available"}}
```

### `GET /api/v1/awb`

Return live AWB diagnostics from the active backend.

```bash
curl http://<device-ip>/api/v1/awb
```

Error `501`:
```json
{"ok":false,"error":{"code":"not_implemented","message":"AWB query not available"}}
```

### `GET /api/v1/iq`

Query all ISP IQ parameter values. Star6E and Maruko share the SigmaStar
response shape shown below. CV610 also serves this route, using the
self-describing response documented under "CV610 IQ response shape".

```bash
curl http://<device-ip>/api/v1/iq
```

Response `200`:
```json
{
  "ok": true,
  "data": {
    "lightness": {"ret": 0, "enabled": true, "op_type": "auto", "value": 50},
    "contrast": {"ret": 0, "enabled": true, "op_type": "manual", "value": 70},
    "color_to_gray": {"ret": 0, "value": false},
    "demosaic": {"ret": 0, "enabled": true, "value": 45}
  }
}
```

Each parameter reports:
- `ret`: MI_ISP return code (0 = success)
- `enabled`: bEnable flag
- `op_type`: `"auto"` or `"manual"` (omitted for bool-only and manual-only params)
- `value`: current primary value (backward-compat scalar)
- `fields`: (multi-field params only) object with all named sub-fields and arrays
- `available`: `false` if the dlsym symbol was not found

Multi-field example (colortrans):
```json
"colortrans": {
  "ret": 0, "enabled": true, "value": 200,
  "fields": {
    "y_ofst": 200, "u_ofst": 0, "v_ofst": 0,
    "matrix": [23, 45, 9, 1005, 987, 56, 56, 977, 1015]
  }
}
```

Error `501` when the active backend does not register an IQ query callback:
```json
{"ok":false,"error":{"code":"not_implemented","message":"IQ query not available"}}
```

### `GET /api/v1/iq/set?<param>=<value>`

Set a single IQ parameter. The parameter is switched to manual mode (for
auto/manual params) and the value is written to the primary manual field.

Supports dot-notation for multi-field params, comma-separated arrays, and
enable/disable toggling via the `.enabled` virtual field:

```bash
# Simple scalar
curl "http://<device-ip>/api/v1/iq/set?contrast=70"

# Dot-notation for sub-field
curl "http://<device-ip>/api/v1/iq/set?colortrans.y_ofst=200"

# Array value (comma-separated)
curl "http://<device-ip>/api/v1/iq/set?colortrans.matrix=23,45,9,1005,987,56,56,977,1015"

# Enable/disable toggle (non-bool params only)
curl "http://<device-ip>/api/v1/iq/set?colortrans.enabled=0"
curl "http://<device-ip>/api/v1/iq/set?crosstalk.enabled=1"

# Bool toggle
curl "http://<device-ip>/api/v1/iq/set?color_to_gray=1"
```

Response `200`:
```json
{"ok":true,"data":{"param":"colortrans.y_ofst","value":200}}
{"ok":true,"data":{"param":"colortrans.matrix","value":[23,45,9,1005,987,56,56,977,1015]}}
```

### `GET /api/v1/iq/export_bin`

**CV610 only** (`501 not_implemented` elsewhere — the SigmaStar backends
round-trip IQ as JSON through `/api/v1/iq` and `/api/v1/iq/import`).

Serializes the **live** ISP state into a PQTools `.bin` through the vendor
`libbin.so`, at the fixed path `/tmp/isp_export.bin`. The destination is fixed
deliberately: the endpoint is unauthenticated, and a caller-supplied path would
make it a write-anywhere primitive. Copy the file off with `scp` afterwards.

The written file has the same shape PQTools produces — an ISP parameter image
of exactly `OT_PQ_GetISPDataTotalLen()` bytes followed by an `OTPQNRX` 3DNR
section — so it can be fed back through `isp.sensorBin`.

The payload is integrity-checked by the vendor library: a `.bin` cannot be
edited or spliced in place (one flipped byte returns `0xcb000005`). Produce
files with PQTools or with this endpoint, and treat them as opaque.

A `.bin` also carries the ISP frame rate and window of the mode it was
captured in. On CV610 the import keeps the running ones (from 0.86.4): a tune
captured at another rate still applies its tuning, the running sensor mode's
rate and capture window stay in force, and a warning names both. Before,
a 100 fps tune under a 1080p30 pipeline switched the sensor mode underneath
it and the stream stopped.

```bash
curl http://<device-ip>/api/v1/iq/export_bin
scp root@<device-ip>:/tmp/isp_export.bin .
```

Response `200`:
```json
{"ok":true,"data":{"path":"/tmp/isp_export.bin","bytes":144774}}
```

`bytes` is the length actually written, so a caller can confirm the write
without a second round trip; `path` is a constant and on its own is no evidence
the export happened. The value is `OT_PQ_GetISPDataTotalLen()` plus the 3DNR
section, which is 144774 on the shipping SDK but is queried, not fixed. If the
vendor library cannot supply 3DNR parameters the ISP half is exported alone and
`bytes` is correspondingly smaller.

The file is created with `O_NOFOLLOW` and rejected unless it is a plain,
single-linked regular file: the path is predictable, `/tmp` is world-writable
and the endpoint is unauthenticated, so a planted symlink must not be able to
redirect the daemon's write.

### `POST /api/v1/iq/import`

Import IQ parameters from a JSON body (output of `GET /api/v1/iq`).
Partial imports are supported — only parameters present in the JSON are applied.
The `enabled` field is respected during import — parameters with `"enabled":false`
will be disabled on the ISP.

```bash
# Full import from exported file
curl -X POST -H "Content-Type: application/json" \
  -d @my_tuning.json http://<device-ip>/api/v1/iq/import

# Partial import — only specific params
echo '{"lightness":{"value":75},"demosaic":{"fields":{"dir_thrd":30}}}' | \
  curl -X POST -H "Content-Type: application/json" -d @- http://<device-ip>/api/v1/iq/import
```

Response `200`:
```json
{"ok":true,"data":{"imported":true}}
```

### `GET /api/v1/snapshot.jpg`

Capture one JPEG frame from the snapshot subsystem and return it as
`image/jpeg`.  Gated by `snapshot.enabled`; returns `503`
(`snapshot_disabled`) when the subsystem is off or the pipeline is not
running, `504` (`snapshot_timeout`) if no frame arrives, `500`
(`snapshot_failed`) on backend error.  Not a JSON endpoint on success.

The MJPEG channel is created once at pipeline start and pulse-encoded per
capture (`StartRecvPic → GetStream → StopRecvPic`) — rapid back-to-back
captures are safe.  Frame geometry follows `snapshot.width`/`snapshot.height`
(0 = inherit the main stream).

Registered on **all three** backends since `0.20.0`. On CV610 the JPEG channel
is a second bind target on the same VPSS output the H.265 channel consumes
(the SDK allows up to four destinations per source), pulse-encoded with
`start_chn(recv_pic_num = 1)` -> `get_stream` -> `stop_chn`. Because it shares
the main stream's VPSS channel it inherits that geometry: `snapshot.width` and
`snapshot.height` report `supported:false` on CV610 rather than being accepted
and ignored. `snapshot.enabled`, `snapshot.quality` and `snapshot.channel` are
honoured; quality maps to `ss_mpi_venc_set_jpeg_param(qfactor)`.

> **Retired:** `GET /api/v1/snapshot.pgm` (grayscale P5 PGM, added 0.59.0)
> was removed in 0.60.0 and now answers `404`.  It captured through a
> short-lived per-request VPE/SCL tap, and device stress-testing showed the
> tap's enable/disable cycle can race an in-flight MHAL buffer and wedge the
> whole VPE — up to a kernel panic or hard hang.  The MJPEG channel above has
> no such cycle; consumers that want grayscale decode the JPEG's luma plane.

```bash
curl -s http://<device-ip>/api/v1/snapshot.jpg -o frame.jpg
```

### `GET /` (Web Dashboard)

Serves a self-contained HTML dashboard (gzip-compressed, ~14KB). The dashboard
provides Settings, API Reference, and Image Quality tabs. All modern browsers
decompress the gzip response automatically.

**Available parameters (62 total, Star6E):**

| Parameter | Type | Range | Description |
|-----------|------|-------|-------------|
| `lightness` | u32 | 0-100 | Lightness level |
| `contrast` | u32 | 0-100 | Contrast level |
| `brightness` | u32 | 0-100 | Brightness level |
| `saturation` | u8 | 0-127 | Color saturation (32=1X) |
| `sharpness` | u8 | 0-255 | Overshoot gain |
| `hsv` | u8 | 0-64 | Hue LUT first entry |
| `nr3d` | u8 | 0-255 | 3D NR motion threshold |
| `nr3d_ex` | u32 | 0-1 | 3D NR extended AR enable |
| `nr_despike` | u8 | 0-15 | De-spike blend ratio |
| `nr_luma` | u8 | 0-255 | Luma NR strength |
| `nr_luma_adv` | u32 | 0-1 | Advanced luma NR debug enable |
| `nr_chroma` | u8 | 0-127 | Chroma NR match ratio |
| `nr_chroma_adv` | u8 | 0-255 | Advanced chroma NR strength |
| `false_color` | u8 | 0-255 | False color frequency threshold |
| `crosstalk` | u8 | 0-31 | Cross-talk correction strength |
| `demosaic` | u8 | 0-63 | Demosaic direction threshold |
| `obc` | u16 | 0-255 | Optical black correction R value |
| `dynamic_dp` | u8 | 0-1 | Hot pixel detection enable |
| `dp_cluster` | u32 | 0-1 | Cluster dead pixel edge mode |
| `r2y` | u16 | 0-1023 | R2Y matrix first coefficient |
| `colortrans` | u16 | 0-2047 | Color transform Y offset |
| `rgb_matrix` | u16 | 0-8191 | CCM first coefficient |
| `wdr` | u8 | 0-4 | WDR box number |
| `wdr_curve_adv` | u16 | 0-16384 | WDR curve slope |
| `pfc` | u8 | 0-255 | Phase focus correction strength |
| `pfc_ex` | u32 | 0-1 | Extended PFC debug enable |
| `hdr` | u8 | 0-1 | HDR NR enable |
| `hdr_ex` | u16 | 0-65535 | HDR sensor exposure ratio |
| `shp_ex` | u32 | 0-1 | Extended sharpness debug enable |
| `rgbir` | u8 | 0-7 | RGBIR position type |
| `iq_mode` | u32 | 0-1 | IQ mode (0=day, 1=night) |
| `lsc` | u16 | 0-65535 | Lens shading center X |
| `lsc_ctrl` | u8 | 0-255 | LSC R ratio by CCT |
| `alsc` | u8 | 0-255 | Adaptive LSC grid X |
| `alsc_ctrl` | u8 | 0-255 | ALSC R ratio by CCT |
| `obc_p1` | u16 | 0-255 | OBC phase 1 R value |
| `stitch_lpf` | u16 | 0-256 | Stitch LPF first coefficient |
| `rgb_gamma` | bool | 0/1 | RGB gamma enable |
| `yuv_gamma` | bool | 0/1 | YUV gamma enable |
| `wdr_curve_full` | bool | 0/1 | WDR full curve enable |
| `dummy` | bool | 0/1 | Dummy tuning enable |
| `dummy_ex` | bool | 0/1 | Extended dummy enable |
| `defog` | bool | 0/1 | Defogging enable |
| `color_to_gray` | bool | 0/1 | Grayscale mode |
| `nr3d_p1` | bool | 0/1 | 3D NR phase 1 enable |
| `fpn` | bool | 0/1 | Fixed pattern noise enable |

**Hardware test results (SSC30KQ, imx335):**
- 45/46 symbols resolved (`stitch_lpf` not present)
- 40/45 params roundtrip correctly (set → query reads same value)
- 3 offset mismatches: `nr_despike`, `pfc`, `hdr` (set succeeds but readback differs — struct padding)
- 2 ISP-rejected: `nr3d_p1`, `fpn` (set succeeds but ISP ignores on this sensor)

### `GET /api/v1/audio/status`

Return live observability for the audio capture/encode pipeline.  Useful for
diagnosing silent audio failures (missing `libmi_ai.so` on Maruko, missing
`libopus.so`, capture thread not running, codec mismatch).

```bash
curl http://<device-ip>/api/v1/audio/status
```

Response `200` (Star6E with audio enabled):
```json
{
  "ok": true,
  "data": {
    "enabled": true,
    "backend": "star6e",
    "lib_loaded": true,
    "device_enabled": true,
    "channel_enabled": true,
    "running": true,
    "codec": "opus",
    "sample_rate": 48000,
    "channels": 1,
    "opus_loaded": true
  }
}
```

Response `200` (Maruko with audio enabled):
```json
{
  "ok": true,
  "data": {
    "enabled": true,
    "backend": "maruko",
    "lib_loaded": true,
    "device_opened": true,
    "group_enabled": true,
    "running": true,
    "codec": "opus",
    "sample_rate": 48000,
    "channels": 1,
    "opus_loaded": true
  }
}
```

Response `200` (CV610 with audio enabled):
```json
{
  "ok": true,
  "data": {
    "enabled": true,
    "backend": "cv610",
    "running": true,
    "codec": "opus",
    "sample_rate": 48000,
    "channels": 1,
    "muted": false,
    "frames": 1486,
    "bytes": 60966,
    "packets": 1486,
    "drops": 0
  }
}
```

CV610 reports a different field set on purpose. It has no dlopened audio
library to report on (the MPI is linked), and its 48 kHz mono Opus
configuration is compiled in rather than read from config, so the useful
observability there is throughput: `frames` / `bytes` / `packets` / `drops`
are lifetime counters from the audio thread. A client must treat the field
set as backend-specific and key off `backend`.

Response `200` when `audio.enabled=false`:
```json
{"ok":true,"data":{"enabled":false,"backend":"maruko"}}
```

Field reference:

| Field | Meaning |
|---|---|
| `enabled` | `audio.enabled=true` and `*_audio_init` reached the run state |
| `lib_loaded` | The MI audio shared library (`libmi_audio.so` Star6E / `libmi_ai.so` Maruko) was found and dlopened |
| `device_enabled` / `device_opened` | The capture device handle is open |
| `channel_enabled` / `group_enabled` | The capture channel / group is enabled |
| `running` | Capture and encode threads are alive |
| `codec` | `"g711a"`, `"g711u"`, `"opus"`, `"pcm"`, or `"unknown"` |
| `sample_rate` | Configured audio sample rate (Hz) |
| `channels` | 1 (mono) or 2 (stereo) |
| `opus_loaded` | When `codec="opus"`, the Opus encoder was successfully initialized.  `false` here while `codec="opus"` means audio falls back to raw PCM with a startup warning. |

Error `501` — backend has no audio observability hook (`query_audio_status`
not registered):
```json
{"ok":false,"error":{"code":"not_implemented","message":"audio status not available on this backend"}}
```

### `GET /api/v1/audio/play`

Speaker playback (CV610 only). Registered only when `audio.speaker=true`;
otherwise, and on Star6E and Maruko, the three playback routes answer `404`.

Play a WAV file, an Ogg Opus file or a sine tone through the camera's speaker.
One clip plays at
a time: a new request replaces the clip that is playing. The reply is sent as
soon as the request is accepted, not when the clip ends.

| Query | Meaning |
|---|---|
| `file=<path>` | A regular file on the camera: mono 16-bit PCM WAV (CV610 plays 48000 Hz only), or Ogg Opus (`.opus`, mono or stereo, any rate: it decodes to 48 kHz mono). Told apart by the first bytes, not the name. Opus needs `libopus.so` on the camera. A FIFO or device is refused. |
| `tone=<hz>` | Sine tone, 20..20000 Hz. Used when `file` is absent. |
| `ms=<n>` | Tone length, 1..60000. Default 1000. |
| `volume=<0..100>` | This clip only. Default `audio.speakerVolume`. |

```bash
curl "http://<device-ip>/api/v1/audio/play?tone=1000&ms=1000"
curl "http://<device-ip>/api/v1/audio/play?file=/mnt/mmcblk0p1/clips/hello.wav&volume=60"
```

Response `200`:
```json
{"ok":true,"data":{"queued":true}}
```

Error `400 invalid_request`: neither a file nor a tone in range, a value that
is not a number, `volume` above 100, a file that cannot be opened, or a file
that is not mono 16-bit PCM WAV or mono/stereo Ogg Opus, or an Opus file with
no `libopus.so` on the camera. The message names the cause. A WAV at a
sample rate the device does not take is accepted here and reported in
`error` by `/api/v1/audio/playback`.

### RTP Opus stream (`audio.speakerPort`)

With `audio.speakerPort` set (restart-only, 0 = off, the default), the camera
listens on that UDP port for an RTP Opus stream (RFC 7587, dynamic payload
type 96..127, mono or stereo) and plays it, for example talkback from the
ground station. No route starts it: packets arriving is what starts it. Other
datagrams on the port are ignored.

- The stream plays whenever no clip is playing. A `play` request cuts it off;
  when the clip ends the stream carries on from the packets arriving then.
- The stream follows the sender (SSRC) of its first packet; packets from any
  other sender are ignored until it ends. A jump in sequence numbers of more
  than 6 ahead (5 lost) or 64 back (a sender that restarted) is picked up, not dropped.
- 60 ms is buffered before the first sample. Up to 5 lost packets in a row
  are covered: the last one rebuilt from the next packet's forward error
  correction when the sender sends it (ffmpeg: `-fec:a 1 -packet_loss:a 10`;
  a bare `-fec 1` goes to ffmpeg's RTP muxer, which then refuses to open),
  the others concealed. Late and repeated packets are dropped. A packet
  still missing when the device has 10 ms left to play is concealed then
  (up to 5 in a row), so a burst does not empty the output. If it was only
  late it still plays when it comes, and the delay grows by what was
  concealed for it. That added delay is not shed until the stream pauses.
- 500 ms without a packet ends the stream; the device closes and the
  amplifier pin goes back to idle. The next packet starts it again. Up to
  100 ms of fading concealment plays after the last packet first.
- The sender must send in real time. A burst is cut to the newest 120 ms
  (plus the packet being decoded), so the delay cannot build up without
  bound; to play a whole recording use `play?file=`. The delay on the camera
  is at most that plus the output device's buffers (240 ms), about 380 ms with
  20 ms packets. After delay spikes it can stay near that bound until the
  stream pauses.
- If the stream cannot play (no `libopus.so` with a decoder, or the output
  device refuses), the reason goes to `error` once and the stream is ignored
  until it pauses for 500 ms.
- Volume is `audio.speakerVolume` (restart-only).
- The port is not authenticated: anyone who can reach it can play sound
  through the camera, as anyone who can reach the HTTP API can.

```bash
ffmpeg -f alsa -i default -ac 1 -c:a libopus -b:a 32k -f rtp rtp://<device-ip>:<speakerPort>
```

### `GET /api/v1/audio/stop`

Stop the clip that is playing and drop one that is waiting. An RTP stream
that is running, also behind that clip, is muted until it pauses for 500 ms.
Always `200`:
```json
{"ok":true,"data":{"stopped":true}}
```

### `GET /api/v1/audio/playback`

Playback state.

```json
{"ok":true,"data":{"playing":true,"source":"tone 1000 Hz","position_ms":520,"duration_ms":1000,"clips":3,"error":""}}
```

| Field | Meaning |
|---|---|
| `playing` | A clip is playing or waiting to start |
| `source` | The file path, `tone <hz> Hz` or `stream udp/<port>` of the current or last clip |
| `position_ms` / `duration_ms` | Progress of that clip; `duration_ms` is 0 when the length is not known up front (an Opus file, the stream, a streamed WAV) |
| `clips` | Clips handled since start, including failed ones |
| `error` | Why the last clip did not play; empty when it did |

### `GET /metrics/isp`

Return a compact Prometheus-style ISP metrics snapshot.

```bash
curl http://<device-ip>/metrics/isp
```

Response `200`:
```text
# HELP isp_again Analog Gain
# TYPE isp_again gauge
isp_again 1673
# HELP isp_dgain Digital Gain
# TYPE isp_dgain gauge
isp_dgain 1024
# HELP isp_fps Sensor fps
# TYPE isp_fps gauge
isp_fps 90
```

### `GET /api/v1/record/start`

Start SD card recording. Optional `?dir=/path` query parameter overrides the
default recording directory (from config `record.dir`, default `/media`).

```bash
# Start recording with default dir
wget -q -O- "http://<device-ip>/api/v1/record/start"

# Start with custom directory
wget -q -O- "http://<device-ip>/api/v1/record/start?dir=/media/clips"
```

Response `200`:
```json
{"ok":true,"data":{"action":"start","dir":"/media"}}
```

Recording format is determined by `record.format` config: `"ts"` (default, MPEG-TS
with audio) or `"hevc"` (raw HEVC NAL stream). File rotation is controlled by
`record.maxSeconds` and `record.maxMB` config fields.

Backend gating: **all three backends** run the runtime poll that honours
HTTP-driven start/stop — Star6E and Maruko in their encode loops, CV610 in its
drain loop.  A backend that does not register the poll answers
`/api/v1/record/start` with

```json
{"ok":false,"error":{"code":"not_implemented","message":"HTTP record control not available on this backend"}}
```

and HTTP `501`, rather than the older behaviour of returning `{"ok":true}`
while no recording started.  No shipped backend takes that path today.

### `GET /api/v1/record/stop`

Stop SD card recording.

```bash
wget -q -O- "http://<device-ip>/api/v1/record/stop"
```

Response `200`:
```json
{"ok":true,"data":{"action":"stop"}}
```

Same backend gating applies — Maruko returns `501 not_implemented`.

### `GET /api/v1/record/status`

Query recording status.

```bash
wget -q -O- "http://<device-ip>/api/v1/record/status"
```

Response `200`:
```json
{
  "ok": true,
  "data": {
    "active": true,
    "format": "ts",
    "path": "/media/rec_01h23m45s_abcd.ts",
    "frames": 1500,
    "bytes": 12345678,
	"elapsed_ms": 25000,
    "segments": 1,
    "stop_reason": "none"
  }
}
```

`elapsed_ms` is the elapsed duration of the active or most recently stopped
recording. `stop_reason` values: `"none"` (currently recording), `"manual"`,
`"disk_full"`, `"size_limit"` (**from 0.30.0**), `"write_error"`.

**From 0.31.0**, `segments` is meaningful for `format: "hevc"` too — that
recorder rotates on `maxSeconds`/`maxMB` like the TS one. Earlier builds
ignored both thresholds on that path and reported `segments` as `0` (Star6E,
CV610) or a hardcoded `1` (Maruko) while a single unrotated file grew without
bound.

`"size_limit"` means a file-size ceiling was reached, not a fault: the
recorder stopped on a frame boundary and the file is intact and closed. It is
reported separately from `"write_error"` because the two call for different
responses — a ceiling is answered by lowering `record.maxMB`, an I/O error by
looking at the card.

**From 0.30.0**, when `active` is `false` because the recorder stopped by
itself, `path`, `frames`, `bytes` and `segments` describe the recording that
ended rather than being zero. They come from the recorder `record.format`
selects; since that field is `restart_required`, only one recorder can have
run in a given process, so there is no ambiguity about which recording is
being described. Earlier builds answered `{"path":"","frames":0,
"bytes":0,"segments":0}` for every non-manual stop, which left a client with
no way to tell which file was cut short or how far it got. `elapsed_ms` is
still `0` while inactive.

### `GET /api/v1/recordings`

List `.ts` and `.hevc` files in the configured `record.dir` along with
disk-usage totals.

```bash
wget -q -O- "http://<device-ip>/api/v1/recordings"
```

Response `200`:
```json
{
  "ok": true,
  "data": {
    "dir": "/mnt/mmcblk0p1",
    "free_bytes": 1234567890,
    "total_bytes": 15000000000,
    "files": [
      { "name": "rec_01h00m00s_abcd.ts", "size": 12345678, "mtime": 1713600000 }
    ],
    "truncated": false
  }
}
```

Error `503 not_available` — directory not mounted.
Error `500 internal_error` — cannot read directory or out of memory.

The listing is capped at 512 entries; `truncated` is `true` when the
cap was hit and older recordings were not included.  `free_bytes` /
`total_bytes` are `-1` when `statvfs` is unavailable.

### `GET /api/v1/recordings/download?file=<name>`

Stream a single recording as an `attachment` download.  `file` must be
a plain name from the listing — leading `.`, path separators and
control bytes are rejected.

```bash
wget "http://<device-ip>/api/v1/recordings/download?file=rec_01h00m00s_abcd.ts"
```

`Content-Type` is `video/mp2t` for `.ts` files and
`application/octet-stream` for `.hevc`.

Error `400 invalid_request` — missing or unsafe `file` parameter.
Error `404 not_found` — file does not exist in `record.dir`.

### `GET /api/v1/recordings/delete?file=<name>`

Remove a recording from `record.dir`.

```bash
wget -q -O- "http://<device-ip>/api/v1/recordings/delete?file=rec_01h00m00s_abcd.ts"
```

Response `200`:
```json
{"ok":true}
```

Error `400 invalid_request` — missing or unsafe `file` parameter.
Error `404 not_found` — file already gone.
Error `409 record_active` — file is currently being written; stop
recording first.
Error `500 delete_failed` — filesystem error.

### `GET /api/v1/intra/status`

Report the intra-refresh (GDR) state the encoder actually applied, as opposed
to what was requested. Served by Star6E, Maruko and CV610.

On Star6E and Maruko the stripe (`lines.effective`) is re-sized for `target_ms`
after every change of the encoder's rate (a live `video0.fps` write, the idle
drop and its return), in whole rows and frames. This endpoint reports the last
stripe the SDK accepted, not the startup one (0.97.1); if it refuses a change,
that is the old one with `apply_ok:false`. The frame ring's `gdr_len` follows it.
The Star6E encoder refreshes rows in pairs, so an odd stripe, requested or
derived, is reported as the next even one, unless it already covers the whole
picture (0.97.2).

```bash
curl http://<device-ip>/api/v1/intra/status
```

```json
{"ok":true,"data":{
  "mode":"gdr","active":true,"mi_supported":true,"apply_ok":true,
  "target_ms":500,"total_rows":34,
  "lines":{"requested":0,"effective":2,"clamped":false},
  "qp":{"requested":0,"effective":0},
  "gop":{"explicit_sec":0.000,"effective_sec":2.000,"auto":true}}}
```

| field | meaning |
|---|---|
| `mode` | resolved refresh mode name (`off`, `gdr`, …). |
| `active` | the encoder is refreshing now. |
| `mi_supported` | the vendor library exports the refresh setter. |
| `apply_ok` | the setter was accepted; CV610 also reads it back. `active` with `apply_ok:false` means requested-but-not-delivered. |
| `target_ms` | intended full-refresh cycle duration. |
| `total_rows` | picture height in refresh rows. |
| `lines.requested` / `.effective` | rows per P-frame asked for vs applied; `clamped` when geometry forced a change. |
| `qp.requested` / `.effective` | refresh QP offset asked for vs applied. |
| `gop.explicit_sec` / `.effective_sec` | configured GOP vs the one in force; `auto` when derived rather than configured. |

Always `200`. A backend with no intra-refresh support reports `mode:"off"`,
`active:false`, `mi_supported:false`.

### `GET /api/v1/resilience/status`

Report the resolved `video0.resilience` preset and both mechanisms it drives.
Served by Star6E, Maruko and CV610.

```bash
curl http://<device-ip>/api/v1/resilience/status
```

```json
{"ok":true,"data":{
  "preset":"rally",
  "intra":{"mode":"gdr","active":true,"mi_supported":true,"apply_ok":true,
           "effective_lines":2,"effective_qp":0},
  "refPred":{"active":true,"mi_supported":true,"apply_ok":true,
             "base":1,"enhance":3,"pred":true},
  "gop":{"effective_sec":2.000,"auto":true}}}
```

| field | meaning |
|---|---|
| `preset` | resolved `video0.resilience` value. |
| `intra.*` | the intra-refresh subset of `/api/v1/intra/status`. |
| `refPred.active` | base/enhance reference structure is in force. |
| `refPred.mi_supported` | the vendor library exports the reference-parameter setter. |
| `refPred.apply_ok` | the setter was called and read back clean. |
| `refPred.base` / `.enhance` | applied base layer and enhancement period. |
| `refPred.pred` | non-reference enhancement frames are being marked. |
| `gop.effective_sec` / `.auto` | GOP in force, and whether it was derived. |

Always `200`. Read `apply_ok` on both mechanisms before trusting `preset`: a
preset names an intent, and only `apply_ok` says the encoder took it.

### `GET /request/idr`

Request an IDR (keyframe) from the encoder.

```bash
curl http://<device-ip>/request/idr
```

Response `200`:
```json
{"ok":true,"data":{"idr":true}}
```

If `outgoing.sidecar_port` is enabled at the same time, the sidecar `FRAME`
packets carry the ENC_INFO trailer (per-frame size, type and
frames-since-IDR). That is the intended external interface for per-frame
observations.

### `GET /api/v1/dual/status`

Query the secondary VENC channel status. Always returns 200; the `active`
field tells you whether dual or dual-stream mode is currently running.

```bash
wget -q -O- "http://<device-ip>/api/v1/dual/status"
```

Response `200` — dual VENC active:
```json
{"ok":true,"data":{"active":true,"awake":true,"channel":1,"bitrate":20000,"fps":120,"gop":240}}
```

`awake` (from contract 0.49.0) is `false` while ch1 sleeps
(`/api/v1/dual/set?awake=0`). Every start of the pipeline registers ch1
awake.

Response `200` — dual VENC not active (off, mirror, or any non-dual mode):
```json
{"ok":true,"data":{"active":false}}
```

### `GET /api/v1/dual/set?<param>=<value>`

Live-change secondary VENC channel parameters. Supported parameters:

| Parameter | Type | Description |
|-----------|------|-------------|
| `bitrate` | uint | Bitrate in kbps, applied immediately via `MI_VENC_SetChnAttr`. No IDR is *requested*; `dual_apply_bitrate()` only updates the channel attribute. Note that on Star6E `MI_VENC_SetChnAttr` emits an IDR of its own (measured 2026-08-23), so a rate change still produces a keyframe — it is simply not one venc asked for and it is not counted in `/api/v1/idr/stats`. For an explicit ch1 resync point use `/api/v1/dual/idr`. |
| `gop` | double | GOP interval in seconds, above 0 and at most 20 (converted to frames using ch1 fps) |
| `awake` | 0 or 1 | From contract 0.49.0 (Star6E; CV610 from 0.50.0), `dual-stream` only. `0` puts ch1 to sleep: it stops taking pictures (`MI_VENC_StopRecvPic`; on CV610 `ss_mpi_venc_stop_chn`) but keeps its bind (Star6E: VPE; CV610: VPSS), so it costs no encoder time and sends nothing. `1` wakes it. On Star6E that is `MI_VENC_StartRecvPic`, and the SDK emits an IDR on that resume, so a receiver joining ch1 gets a keyframe without asking for one. CV610's start does not emit one, so there the wake resets the channel first (`ss_mpi_venc_reset_chn`): the next picture is an IDR and nothing buffered before the sleep goes out. Repeating the current state is a no-op. Runtime state only: never written to the config, and every pipeline start (boot, SIGHUP rebuild, respawn) brings ch1 back awake. In `dual` mode ch1 is the recorder, so `awake` is refused with `409`. |

```bash
# Change ch1 bitrate to 10 Mbps
wget -q -O- "http://<device-ip>/api/v1/dual/set?bitrate=10000"

# Change ch1 GOP to 1 second (120 frames at 120fps)
wget -q -O- "http://<device-ip>/api/v1/dual/set?gop=1.0"

# Put ch1 to sleep, and wake it again (dual-stream only)
wget -q -O- "http://<device-ip>/api/v1/dual/set?awake=0"
wget -q -O- "http://<device-ip>/api/v1/dual/set?awake=1"
```

Response `200`:
```json
{"ok":true,"data":{"field":"bitrate","value":10000}}
{"ok":true,"data":{"field":"gop","value":1.00,"frames":120}}
{"ok":true,"data":{"field":"awake","value":false}}
```

Error `400` — missing or invalid parameter:
```json
{"ok":false,"error":{"code":"missing_param","message":"Usage: /api/v1/dual/set?bitrate=N, ?gop=N or ?awake=0|1"}}
```

Error `404` — dual VENC not active.

Error `409` — `awake` in `dual` mode (`not_dual_stream`).

Error `501` — backend does not support live dual/set (Maruko).  The Star6E
binding owns the low-level `MI_VENC_*ChnAttr` write path; a Maruko port has
not landed yet.  CV610 serves it from contract 0.50.0.

### `GET /api/v1/dual/idr`

Request an IDR keyframe on the secondary VENC channel.

```bash
wget -q -O- "http://<device-ip>/api/v1/dual/idr"
```

Response `200`:
```json
{"ok":true,"data":{"idr":true}}
```

Error `404` — dual VENC not active.

Error `409` — ch1 is asleep (`asleep`, from contract 0.49.0). The SDK
refuses an IDR on a stopped channel; `dual/set?awake=1` wakes ch1 with one.

### `GET /api/v1/idr/stats`

Return per-channel IDR-rate-limit counters.  The encoder enforces a minimum
spacing between honored IDRs to keep bitrate predictable when many sources
(HTTP `/request/idr` and `/api/v1/dual/idr`, recorder
segment rotation) ask for keyframes simultaneously.  This endpoint reports
how many requests were honored vs. coalesced (dropped) per channel.

```bash
curl http://<device-ip>/api/v1/idr/stats
```

Response `200`:
```json
{
  "ok": true,
  "data": {
    "min_spacing_us": 100000,
    "channels": [
      {"idx": 0, "honored": 47, "dropped": 3},
      {"idx": 1, "honored": 12, "dropped": 0}
    ]
  }
}
```

`min_spacing_us` is the compile-time minimum spacing in microseconds.
Channels with both counters at zero are omitted.  Available on both
backends; always returns a valid response (even when no IDR has been
requested yet — `channels` is then an empty array).

### `GET /api/v1/transport/status`

Return live observability for the active video transport (UDP / Unix /
frame-SHM).  Used by the WebUI status bar and by external link controllers
that need to detect output backpressure.

```bash
curl http://<device-ip>/api/v1/transport/status
```

Response `200` (frame-shm ring):
```json
{
  "ok": true,
  "data": {
    "active": true,
    "transport": "frame-shm",
    "fillPct": 25,
    "inPressure": false,
    "transportDrops": 0,
    "pressureDrops": 0,
    "framesSent": 41207,
    "oversizeDrops": 0,
    "slotCount": 8,
    "usedSlots": 2,
    "ringLowWaterSlots": 1,
    "otherDrops": 0,
    "badAuDrops": 0,
    "gateClosed": false,
    "gateCloseEvents": 0,
    "gateEscapeEvents": 0,
    "gateClosedMs": 0
  }
}
```

Response `200` (UDP/Unix kernel-buffer fill_pct):
```json
{
  "ok": true,
  "data": {
    "active": true,
    "transport": "udp",
    "fillPct": 4,
    "inPressure": false,
    "pressureDrops": 0,
    "transportDrops": 0,
    "packetsSent": 184523,
    "fecParityPkts": 0,
    "fecParityDrops": 0,
    "fecUnprotected": 0,
    "rtpPayload": 1400,
    "badAuDrops": 0,
    "frameEndLatencyUs": 9380,
    "frameEndLatencyMaxUs": 12740
  }
}
```

Response `200` (output disabled or no socket open):
```json
{"ok":true,"data":{"active":false,"transport":"none"}}
```

Field reference:

| Field | Meaning |
|---|---|
| `transport` | `"frame-shm"`, `"udp"`, `"unix"`, or `"none"` |
| `fillPct` | Current fill ratio `0..100`.  For frame-shm, ring fill.  For UDP, kernel send-buffer fill.  For Unix, fill against the peer's datagram queue — see the note below |
| `inPressure` | Point-in-time HTTP snapshot: true when the current `fillPct >= 75`, false otherwise. The RTP sidecar field uses 75/50 hysteresis |
| `transportDrops` | Lifetime drops: ring-full for frame-shm; unsent video datagrams after `EAGAIN`/`ENOBUFS` or frame-budget exhaustion for UDP/Unix. RS parity the socket refuses is `fecParityDrops`, never counted here |
| `pressureDrops` | Frames dropped by the in-process backpressure path while a sidecar probe was subscribed |
| `packetsSent` | Lifetime sends accepted: datagrams on `udp://`/`unix://`.  Absent on `frame-shm://`, which reports whole frames as `framesSent` instead |
| `fecParityPkts` | (`udp`/`unix` only) Lifetime RS parity datagrams that reached the socket (`outgoing.fec`); included in `packetsSent`. No parity is built for a frame whose video flush already gave up |
| `fecParityDrops` | (`udp`/`unix` only) Lifetime RS parity datagrams the socket refused (`EAGAIN`/`ENOBUFS`, a send error, or the frame's flush budget running out during parity) after the frame's video went out. Before 0.48.0 these were counted in `transportDrops` |
| `fecUnprotected` | (`udp`/`unix` only) Lifetime source packets sent with no parity: blocks whose one-parity floor the 60 % cap could not pay for (frames of one or two packets), packets past the 256-per-frame cap (the first 256 stay protected), or frames that went out whole after the 4 ms flush budget ran out (no parity is built then). Packets the socket refused are `transportDrops`, never counted here |
| `rtpPayload` | (`udp`/`unix` only) RTP payload size of the last video frame. `outgoing.maxPayloadSize` with `outgoing.fec` off; with it on, venc derives it: 3/2 of the smoothed mean non-IRAP slice, between 1400 (or a lower `maxPayloadSize`) and `maxPayloadSize`. Raise `maxPayloadSize` to the link's limit (at most 3780) to let it grow |
| `frameEndLatencyUs` / `frameEndLatencyMaxUs` | (CV610 only) Capture to the frame's last encoded slice, in µs: mean and max over the last second of frames (`0` until the first second closes). Capture time is the encoder's PTS on the monotonic clock. With `video0.low_latency` the frame's earlier slices are already on the wire by then |
| `framesSent` | (`frame-shm` only) Lifetime whole frames written into the ring.  The `frame-shm` counterpart of `packetsSent`: this transport carries one access unit per slot, not packets |
| `oversizeDrops` | (frame-shm only) Frames rejected for exceeding slot capacity |
| `slotCount` / `usedSlots` | (frame-shm only) Ring sizing; `usedSlots` is a snapshot |
| `otherDrops` | (frame-shm only, all three backends) Frames the producer discarded for a reason **other than a full ring** — an access unit it could not build at all (oversize, or a malformed SDK packet table).  Kept apart from `transportDrops` on purpose: that one is congestion the consumer is causing and a rate controller should slow down for it, this one is not congestion and slowing down fixes nothing.  Mirrored into the ring header at offset 96 so the consumer sees it too |
| `gateClosed` | Adaptive frame gate state right now. `true` means the backend is not draining the encoder's output FIFO because the egress ring is backed up. **frame-shm only** — the gate arms itself on a frame ring and nothing else, so these four fields are absent on every other transport |
| `gateCloseEvents` | Gate closes since bring-up. A steadily climbing count under load is normal — that is the gate doing its job |
| `gateEscapeEvents` | Reopens forced by the `frameGateMaxClosedMs` safety escape rather than by the consumer draining. Climbing on its own means the consumer is dead or wedged, not merely slow, and `transportDrops` should be climbing with it |
| `gateClosedMs` | Cumulative time gated, including the interval in progress. Against `t_ms` this is the duty cycle |
| `badAuDrops` | Access units discarded because the SDK's packet table was incomplete or invalid.  Transport-independent — this happens on RTP as well — and a subset of `otherDrops` on `frame-shm`.  **Star6E and Maruko only:** the CV610 stream path has no packet-table validation, so the field is absent there rather than reported as a permanent zero |
| `ringLowWaterSlots` | (frame-shm only, all three backends) Lowest ring occupancy reached in the last 200 ms window, **in slots**.  `<= 1` is the healthy band and `>= 2` sustained is standing backlog — venc samples just after writing, so a consumer that is keeping up still leaves exactly one frame queued.  Raw slots rather than a fraction of `slotCount`, because whether a fraction round-trips that 1 depends on the geometry — at the 8 slots venc creates it does (125 permille exactly), at 16 it does not (62.5 truncates to 62, back to 0: a healthy ring indistinguishable from a drained one) — and the header does not fix `slotCount`.  A **measurement, not an actuator** — venc publishes it and changes nothing in response |

On `unix://`, `fillPct` is measured against the *peer's* datagram queue,
which is the limit that actually blocks a sender — not the local
`SO_SNDBUF`.  The producer cannot read the peer's queue depth, so the
denominator is calibrated from the first send that saturates the queue and
is an estimate from `net.unix.max_dgram_qlen` before that.  `fillPct` may
therefore read low until the transport has been pushed once.

With `outgoing.allowUnixEncoderStall=false`, `transportDrops` rising on
`unix://` means the consumer is not keeping up: a frame's packets exhausted
the cumulative flush budget and the remainder was dropped rather than
stalling the encoder. With the compatibility option enabled, ordinary queue
pressure blocks instead and does not increment `transportDrops`; status reads
may show a full queue while the consumer is paused. The usual cause of
unexpected pressure is a shallow `net.unix.max_dgram_qlen` — see the
`unix://` notes in the README.

A `ringLowWaterSlots` of `2` or more means the ring never got back down to
its one-frame idle occupancy inside the window; at `slotCount` it never
dropped below full and frames are being discarded after encode.  venc does
not act on this — it is published for the rate controller, which on a
`frame-shm://` deployment is co-located on the same SoC and reads the same
value from the ring header.

**The healthy reading is 1, not 0.**  The measurement is taken immediately
after the frame is written, so even a consumer draining perfectly leaves the
frame just written in the ring.  `0` means the consumer emptied the ring
between the write and the sample; `1` is the ordinary steady state.  Treat
`<= 1` as clean.

**Low-water, not peak, and the distinction is what makes it usable.**
Measured on a Star6E at 100 fps into an 8-slot ring with a perfectly healthy
consumer, the ring routinely spikes to 2-3 slots inside a 200 ms window and
drains again — the consumer reads one frame per event-loop iteration, so short
bursts are normal.  A peak-based reading calls those bursts congestion 15-25%
of the time with nothing wrong.  Low-water asks whether the ring failed to
drain at *any* point in the window, which is the question that discriminates
a transient burst from standing backlog.

**Why venc no longer clamps its own rate (0.19.0).** Through 0.18.7 venc ran a
ring-fill bitrate clamp here.  It was a *second* rate controller: on a
`frame-shm://` craft waybeam-link already owns `video0.bitrate` and already
reads the egress ring, so two loops with different time constants acted on one
actuator — and every actuation costs an IDR, because `MI_VENC_SetChnAttr`
keyframes whenever the programmed rate changes. That was **measured on
Star6E** (2026-08-23); Maruko is assumed to behave the same way and is
labelled as an assumption in the code, not a measurement.  Measured
2026-08-24 on a Star6E at 720p120: with the clamp engaged the receiver saw
6.5 IDR/s and 100-143 ms glass-to-glass; with it off, 0.2 IDR/s and 15-37 ms.
Ring-full drops remain the backpressure signal, readable from the ring header
(`full_drops`, `low_water_slots`), and a GDR stream heals a chain break
within one refresh cycle.

Error `501` — backend has no transport observability hook.

### `GET /api/v1/modes`

Return the table of sensor pads and resolution modes the underlying SDK
reports for the currently-loaded sensor driver.  Used to populate the
WebUI sensor-mode dropdown and to validate `sensor.mode` writes.

```bash
curl http://<device-ip>/api/v1/modes
```

Response `200`:
```json
{
  "ok": true,
  "data": {
    "selected_pad": 0,
    "selected_mode": 1,
    "encode_width": 1920,
    "encode_height": 1080,
    "pads": [
      {
        "pad": 0,
        "modes": [
          {"index": 0, "width": 1920, "height": 1080, "min_fps": 1, "max_fps": 60,  "desc": "1080p60",  "selected": false},
          {"index": 1, "width": 1920, "height": 1080, "min_fps": 1, "max_fps": 90,  "desc": "1080p90",  "selected": true},
          {"index": 2, "width": 1472, "height": 816,  "min_fps": 1, "max_fps": 120, "desc": "1472x816@120", "selected": false}
        ]
      }
    ]
  }
}
```

`selected_pad` / `selected_mode` reflect the currently-active pipeline
selection.  The full `pads[].modes[]` list always shows every mode the
driver enumerates so callers can show an "available modes" UI.

`encode_width` / `encode_height` are the size the main encoder channel was
created at: `video0.size` after the clamp to the selected sensor mode, zoom
and framing — the resolution in the stream's SPS. `0` until a channel has
been created; after that, the last created channel's size. Use these, not `video0.size`, for anything that must match the
encoded picture (an overlay region, a receiver's expectations):
`video0.size` is what was *requested*, and a request larger than the sensor
mode is clamped silently (`video0.size=1920x1080` on a 1728x972 mode encodes
1728x972 while `/api/v1/config` still reports 1920x1080). Neither
`pads[].modes[].width/height` nor `desc` is a substitute: the clamp uses the
mode's usable output, which can be smaller than its capture `width`.

**CV610 note — every advertised mode is selectable, but only against a
sys_config that exposes the runtime sensor clock.** The IMX662 runs 30/60/90
fps on a 37.125 MHz input clock and 50/94/95/100 fps on 27 MHz (27 MHz fed while the
sensor selects its 24 MHz INCK profile). The daemon sets the SoC-side clock
to match the requested mode during MIPI bring-up, by writing
`/sys/module/open_sys_config/parameters/sns0_clk_hz`.

Against an older `open_sys_config` without that parameter the daemon logs a
warning and continues, and the clock stays at whatever
`CV610_SENSOR_PROFILE` selected at insmod — correct for exactly one mode.
Every other mode then runs at the wrong rate, scaled by the clock ratio
(measured: `video0.fps=60` on the 27 MHz profile delivers 43.6 fps =
60 x 27/37.125) while `/api/v1/modes` and `/api/v1/fps/live` still report
60. Neither endpoint measures anything, so a client must not treat a
`selected` mode as proof of the delivered rate — measure it from
`framesSent` in `/api/v1/transport/status`.

CV610 preserves the same envelope and `selected_pad` / `selected_mode` /
`pads[].modes[]` shape. It reports one synthetic pad holding the fixed-rate
modes of the sensor `$SENSOR` names (see `docs/CV610_BACKEND.md`, "Sensor
selection"); each entry has equal `min_fps` and `max_fps`. IMX662 lists seven,
not in rate order: 1080p30/60 RAW12, 1080p90/100 RAW10, then 1080p95 RAW10 at
index 4 (0.92.0), 1080p94 RAW10 at index 5 (0.93.0) and "1080p50 RAW10 fast
readout" at index 6 (0.94.0), appended so the earlier indices kept their
meaning; IMX335 lists eight (2592x1944p30
RAW12, 1296x972p60 binned, 1080p90 crop, 2592x1944p40, 2592x1520p30 crop,
and from 0.98.0 three centred windows at indices 5 to 7: 2512x1884p50,
2288x1716p60 and 2560x1440p61);
its two-lane row `imx335_2l` lists four (2592x1944p30, p40 and p45 and a
2560x1440p60 window, RAW10).

From 0.98.0 each CV610 entry also carries `"available"` (boolean). It is
`false` when the entry needs a mode the fitted sensor library does not have:
the three IMX335 windows on a `libsns_imx335.so` that does not export
`g_sns_imx335_mode_count`, or exports a count that stops short of the mode.
`video0.fps` never selects such an entry; `sensor.mode` naming it is accepted
and bring-up then fails in the ISP. Every other entry is `true`. The SigmaStar
backends do not send the field.

`selected_pad` / `selected_mode` are what bring-up **actually selected**, not
what the config asks for — the backend publishes them once the pipeline is
resolved, so a forced `sensor.mode`, a substituted rate and a failed bring-up
are all reported honestly. Both read `-1` until bring-up completes, which in a
healthy daemon is never observable: the HTTP server starts after the backend
prepares.

The `width` / `height` of a CV610 entry is what the **sensor captures**, not
what is encoded (every IMX662 entry captures 1920x1080; IMX335 entries
differ), and `video0.size` is the encoded geometry VPSS scales that capture
down to.

**Aspect ratio is preserved by cropping, gated on `isp.keepAspect`** (default
`true`), the same rule and the same shared code Star6E and Maruko use. A
`video0.size` whose aspect differs from the capture takes a centred crop of
the capture first, then scales: `1440x1080` out of `1920x1080` uses a
1440x1080 window at x=240 and scales 1:1, so 4:3 is framed rather than
squashed. A matching aspect crops nothing. Setting `isp.keepAspect=false`
restores the plain stretch-to-fit.

**Selecting a CV610 mode uses the same two knobs as SigmaStar.** An explicit
`sensor.mode` is an index into this list and wins outright; the mode's rate
becomes the pipeline rate and `video0.fps` is left as written. With
`sensor.mode` at `-1` (or any negative value, meaning auto) `video0.fps` is a
**target** rather than a command, matched among the modes whose capture
covers `video0.size` (all of them for `auto`, or when none does): an exact
match is used, otherwise the slowest mode still faster than the target, and
a target above every mode clamps to the fastest. `sensor.index` accepts only `-1` or `0` — one synthetic
pad — and anything else is `409`, as is a `sensor.mode` past the end of the
list.

A substituted rate is announced on the daemon's log
(`Requested 55 fps, using 60 fps (sensor mode 1: 1080p60 RAW12)`) and is
visible over HTTP as `/api/v1/fps/live` disagreeing with
`/api/v1/fps/config`. Neither endpoint measures anything, so that pair states
the *intended* rate, not the delivered one. A client must not read a mode's `width` / `height` as the stream
resolution — `video0.size` in `/api/v1/config` is the encoded size, and
`auto` there means the mode's capture geometry.

Error `500 modes_failed` — `MI_SNR_QueryResCount` failed (e.g. sensor
driver not loaded yet during a brief startup window). This SigmaStar query
failure does not apply to CV610's static per-sensor tables.

## SIGHUP Pipeline Reinit

In addition to the `/api/v1/restart` endpoint, the pipeline can be reinited by sending
`SIGHUP` to the venc process:

```bash
# From the device shell
killall -HUP waybeam

# Remotely via SSH
ssh root@<device-ip> "killall -HUP waybeam"
```

Behavior:
- Tears down the full pipeline (VENC→VPE→VIF→sensor, unbinds, closes socket)
- Reloads `/etc/waybeam.json` from disk
- Rebuilds the pipeline with the new config
- The HTTP server survives reinit cycles (no port re-bind)
- Stress-tested: 10+ consecutive SIGHUPs without failure

## Important Safety Notes

1. **Accepted config writes are persistent.** `/api/v1/set` persists accepted
   live and restart-required field changes to the registered config path before
   returning. `/api/v1/defaults` persists compiled defaults. `/api/v1/restart`
   reloads the on-disk config and does not synthesize new changes by itself.

2. **Video codec is hardcoded H.265.** The `video0.codec` field was
   retired in 0.10.12. Setting it via `/api/v1/set` returns `404`
   `unknown config field`. Legacy configs containing
   `"codec": "h264"` or `"h265"` load cleanly — the key is ignored
   and HEVC is used unconditionally.

3. **BusyBox compatibility.** All endpoints use `GET` method so they work with
   BusyBox `wget` (which only supports GET):
   ```bash
   # On-device with BusyBox wget
   wget -q -O- "http://127.0.0.1/api/v1/get?video0.fps"
   wget -q -O- "http://127.0.0.1/api/v1/set?video0.bitrate=4096"
   ```

## Backend Compatibility Notes
- Star6E is the reference behavior for API-touching features.
- Maruko may return `not_implemented` for specific apply paths until parity work is complete.
- Shared `GET` endpoints remain consistent across backends. Platform-specific
  routes are listed explicitly in the matrix below.

### Backend Support Matrix

Endpoints that behave the same on all three backends are omitted. The table
compares the two SigmaStar implementations; CV610 differences are called out
in Notes. As of `contract_version: 0.29.0`:

| Feature / Endpoint | Star6E | Maruko | Notes |
|---|---|---|---|
| `/api/v1/record/{start,stop}` | yes | yes | Maruko has polled the start/stop flags since it registered `venc_api_set_record_http_control_supported(true)`; the older **501** row was stale. Config-driven recording (`record.enabled=true` + `record.mode="mirror"\|"dual"`) works on both. **CV610 from 0.20.0**, `record.mode=mirror` only: the drain loop polls the same flags. `dual` (ch1 to the card) is refused with a warning rather than silently recording ch0; `dual-stream` records nothing and runs on CV610 from contract 0.50.0 (see `/api/v1/dual/*`). |
| `/api/v1/record/status` | live counters | live counters | Both backends register a status callback against the live `Star6eTsRecorderState`; Maruko reflects daemon-config-driven recording (mirror/dual). **CV610 from 0.20.0** registers the same callback. |
| `/api/v1/recordings*` | yes | yes | File listing/download/delete works against `record.dir` regardless of which backend wrote the file. |
| `/api/v1/audio/status` | yes | yes | Both backends register `query_audio_status`. |
| `/api/v1/audio/play`, `/stop`, `/playback` | **404** | **404** | **CV610-only from 0.96.18**, and only with `audio.speaker=true`. Speaker playback of WAV and Ogg Opus clips, tones and an RTP Opus stream. |
| `/api/v1/dual/status`, `/dual/idr` | yes | yes | `/dual/status` always 200 (`active:false` when off, `active:true,awake,channel,bitrate,fps,gop` when on; `awake` from contract 0.49.0).  `/dual/idr` returns 200 when active, 404 when not, 409 while ch1 is asleep. Maruko HTTP registration landed in 0.10.4 — earlier Maruko builds returned 404 from these even when `record.mode=dual` was running. **CV610 from contract 0.50.0**, `dual-stream` only (ch1 is a second H.265 channel on the main stream's VPSS output, `udp://` only); before that `/dual/idr` returned 501 there. |
| `/api/v1/dual/set` | yes | **501** | The underlying `MI_VENC_*ChnAttr` write path binds to `i6_venc_chn`, but Maruko's venc library expects `i6c_venc_chn` (different layout). Maruko returns 501 until the call path is ported. **CV610 from contract 0.50.0**: `bitrate`, `gop` and `awake`, through `ss_mpi_venc_*_chn_attr` and stop/reset/start of ch1. |
| `/api/v1/iq` and `/api/v1/iq/set` | full (≈45 params) | full (parity in `maruko_iq.c`) | Star6E/Maruko share one IQ table schema. **CV610 also serves these from 0.18.4, in a DIFFERENT shape** — see "CV610 IQ response shape" below. `/api/v1/iq/import` stays Star6E/Maruko-only and 501s on CV610 (advertised as `routes.iq_import:false`). |
| `/api/v1/iq/export_bin` | **501** | **501** | **CV610-only from 0.81.0** (advertised as `routes.iq_export_bin`). Serializes the live ISP to a PQTools `.bin` through the vendor `libbin.so`, at the fixed path `/tmp/isp_export.bin`. The SigmaStar backends round-trip IQ as JSON instead, so they register no `export_isp_bin` callback. |
| `isp.sensorBin` (`.bin` import) | live, `MI_ISP_*CmdLoadBinFile` | live, same | **CV610 from 0.81.0**, but a DIFFERENT format and library: HiSilicon PQ images via `OT_PQ_BIN_ImportBinData`. The two families are not interchangeable despite the shared field and extension. On CV610 an empty value is a no-op — there is no `/etc/sensors/<sensor>.bin` fallback. |
| `/api/v1/awb` | live | live | All three backends register `query_awb_info`. CV610 serves `ot_isp_wb_info` plus `ot_isp_exp_info` (the AE's own applied `exp_time`, `a_gain`, `isp_d_gain`, `ave_lum`) — a different payload from the SigmaStar one, and the instrument the `isp.gainMax`/`isp.shutterMaxUs` mapping was verified against. |
| `/api/v1/ae` | live + `runtime.active_precrop` | live + `runtime.active_precrop` | Both backends now include `runtime.active_precrop` in the AE response (Maruko parity landed in `0.8.4`). |
| RTP sidecar (`outgoing.sidecarPort`, UDP :5602) | yes | yes | **CV610 from 0.74.0**; before that `src/rtp_sidecar.c` was not compiled into the CV610 binary at all, so the field was accepted, persisted and silently did nothing. CV610 emits the base FRAME plus TRANSPORT_INFO. It has no detector, so the DETECT trailer is never appended (ATTITUDE has no producer on any backend since 0.96.5); ENC_INFO carries `frame_size_bytes`, `frame_type`, `qp` (the encoder's `h265_info.start_qp`) and `frames_since_idr`; `complexity`, `scene_change`, `gop_state` **and `idr_inserted`** are 0 on all three backends since 0.96.4, when the SigmaStar scene detector (their only writer) was removed; Star6E and Maruko now fill ENC_INFO the same way CV610 does, minus `qp`. **`idr_inserted` is deliberately not produced** (corrected on CV610 in 0.81.0, which briefly set it): the field means "the controller *requested* an IDR after this frame", and no backend has such a controller. Setting it on every IDR would duplicate `frame_type` and `FLAG_KEYFRAME` — a ground consumer summing it as "IDR insertions" would read a once-per-GOP static scene as one insertion per second. **`qp` is CV610-only**: the SigmaStar encoder populates only `refType` in its H.265 stream-info struct — `size`, all eight CU counts, `updAttrCnt` and `startQual` read 0 on the device (dumped on i6 at 0.79.0; the struct offset is correct, since `refType` lands exactly where the header says). Reading `startQual` into the trailer was tried and shipped zeros, so Star6E and Maruko leave `qp` at 0 rather than advertise a value that is always 0. Recovering a per-frame QP there means parsing `slice_qp_delta` out of the slice header. Under `frame-shm://` only `seq_count` is 0 on every backend (the packetizer never runs, so no sequence numbers are consumed); `ssrc`, `rtp_timestamp` and `seq_first` are seeded and non-zero, because the RTP session is seeded for every transport. The trailer carries the ring state. |
| `/api/v1/transport/status` | yes | yes | Two distinct field sets by transport: `frame-shm://` (ring fields plus `ringLowWaterSlots`/`otherDrops`) and UDP/Unix (socket subset). `badAuDrops` appears on every transport. **CV610** serves the same endpoint but emits no `badAuDrops` (no packet-table validation in its stream path); its `frame-shm` branch does carry `ringLowWaterSlots` and `otherDrops`, and from 0.88.0 its `udp`/`unix` branch carries `fecParityPkts`, `fecUnprotected` and `rtpPayload`. **Maruko** carries those three from 0.89.0. All three backends carry `fecParityDrops` from contract 0.48.0. |
| `/api/v1/idr/stats` | yes | yes | Identical schema; values reflect each backend's IDR rate-limit. |
| `video0.codec=h264` | 404 unknown_field | 404 unknown_field | Field retired in 0.10.12; codec is hardcoded H.265 on both backends. |
| `video0.framing` / `zoom_x` / `zoom_y` | yes | partial | `framing` requires reinit; zoom presets work on both backends, the `stab` preset is Star6E-only (no-op on Maruko); `zoom_x/y` are live pan controls (ignored under `stab`). |
| `detect.model_path` / `model_id` / `conf_thresh` / `nms_iou` | **live** | **live** | Both backends hot-swap the NPU detector on the pipeline thread without respawning video. Star6E uses VPE port 1; Maruko uses SCL port 3 and its drain-while-disable teardown. A model whose reported input geometry disagrees with the configured tap is refused and leaves detection off. |
| `detect.net_width` / `net_height` | restart | restart | Tap geometry is fixed when the VPE/SCL detector port is created. |
| `video0.min_qp` / `max_qp` | live | live | RC QP bounds, live and from config at startup on all three. **Maruko gained them in 0.73.0**; before that it reported unsupported. **CV610 from 0.18.4** — it sets the P bounds and the I-frame ceiling, but the I-frame floor is not steerable there (`video0.qp_delta` is not offered on CV610; see Per-Backend Field Support). |
| `fpv.roi_enabled` / `roi_qp` / `roi_steps` / `roi_center` | live | live | Centre-priority horizontal delta-QP bands. **CV610 from 0.76.0** (`ss_mpi_venc_set_roi_attr`); before that the fields were accepted by a config parse, reported `supported:false` and never reached the encoder. All three backends share one band geometry (`pipeline_common_roi_band`), programmed through `pipeline_common_roi_region`. `roi_qp == 0` clears every region regardless of `roi_enabled` — a zero delta is not a region worth programming — and the disabled log line names which of the two caused it. **A negative `roi_qp` only ever raises QP (from 0.96.12).** The whole map is lifted by `|roi_qp|`: the innermost band is programmed at delta 0, the outer bands at `|roi_qp|` minus their taper, and a full-frame region at index 0 puts everything outside the bands at `+|roi_qp|` (so `roi_steps + 1` regions, at most 5). The centre is still `|roi_qp|` sharper than the edges, but CBR now pays for it by *lowering* the frame QP instead of raising it. Before 0.96.12 the delta was subtracted from the frame QP, CBR raised the base QP roughly 1:1 to compensate and pinned at the RC ceiling once `base_qp + |roi_qp|` passed it, and the target was missed by multiples: on CV610 (OS02K10 1080p100, `roiQp -20`) **25x** a 1000 kbps target with every frame at QP 51, and 1.4x / 5.8x / 12.0x with `max_qp` 45/40/35. With the lift the same bench held 98-100% of target at 1000, 4000, 10000 and 20000 kbps while the frame QP fell by 2-3 (45.5 -> 42.7 at 1000 kbps). `video0.max_qp` no longer interacts with `roi_qp` that way: a frame QP already at the ceiling only leaves the edges no room to get coarser. Since 0.80.0 a sustained overrun from any cause is reported in the log rather than left silent. The shipped pair is `roiEnabled:false, roiQp:-20` (**-25 in 0.76.0-0.78.0**), so the flag reads true only when ROI is really running; it previously shipped `true`/`0`, which read as on while every region was cleared. **Maruko applied it only on a live write until 0.76.0** — a value already in the config file was never programmed at boot. |

## Change Log (Contract)
- `0.52.0` (additive; from venc 0.98.0): on CV610 each `/api/v1/modes` entry
  gains `"available"` (boolean), false for a mode the fitted sensor library
  does not have, and the `imx335` sensor lists three more modes at indices 5
  to 7. No existing index or key changed.
- `0.51.0` (additive; from venc 0.97.0): the control socket, an optional Unix
  datagram transport for the JSON GET routes ("Control Socket Transport"), and
  its restart-only config field `system.ctlSocket` (default `""`, off) on every
  backend.
- `0.50.0` (additive; from venc 0.96.33): `record.mode=dual-stream` on
  CV610. `record.bitrate`, `record.fps`, `record.gopSize` and
  `record.server` are supported there now, and `/api/v1/dual/set`
  (`bitrate`, `gop`, `awake`) and `/api/v1/dual/idr` serve ch1 instead of
  answering 501. `record.server` must be `udp://`.
- `0.49.0` (additive; from venc 0.96.32): `GET /api/v1/dual/set?awake=0|1`
  puts the `dual-stream` ch1 to sleep and wakes it (Star6E; Maruko keeps
  `dual/set` at 501). `GET /api/v1/dual/status` gains `awake`;
  `/dual/idr` answers `409` while ch1 is asleep. Runtime state only; ch1
  starts awake as before. `record.gopSize` must be 0-20 s (load and
  `/api/v1/set` refuse anything outside that), and `dual/set?gop=` takes
  above 0 up to 20.
- `0.48.0` (additive, with a narrower counter; from venc 0.96.24):
  new live `outgoing.fecPercent` (5..60, default 25) on every backend: RS
  parity as a percentage of the video, at least one parity datagram per
  block, at most 60 %. `GET /api/v1/transport/status` on `udp://` and
  `unix://` gains `fecParityDrops` on every backend: RS parity datagrams the
  socket refused. They are no longer counted in `transportDrops`, which (and
  the RTP sidecar's `transport_drops`) now counts video datagrams only.
- `0.47.0` (additive; from venc 0.96.18): speaker playback on CV610.
  `GET /api/v1/audio/play`, `/api/v1/audio/stop` and
  `/api/v1/audio/playback`, registered when `audio.speaker=true`; files are
  WAV or Ogg Opus. New restart-only config fields `audio.speaker`,
  `audio.speakerVolume`, `audio.speakerGpio`, `audio.speakerGpioInverted`
  and `audio.speakerPort` (RTP Opus stream input); Star6E and Maruko report
  them unsupported.
- `0.46.0` (**breaking**, narrower validation; from venc 0.96.9):
  `audio.enabled` + `outgoing.enabled` + `outgoing.audioPort=0` with a
  `frame-shm://` server: an `/api/v1/set` that would create it returns
  `409 validation_failed` on every backend (a set on a config that already
  carries it is not refused) (CV610 already did; Star6E and
  Maruko accepted it and silently sent no audio). A config file carrying it
  now starts on every backend with video up, audio record-only and one
  warning (CV610 refused to start before); the config is not changed.
- `0.45.0` (**breaking**, IMU removed; from venc 0.96.8): the whole `imu.*`
  section (`enabled`, `i2c_device`, `i2c_addr`, `sample_rate_hz`,
  `gyro_range_dps`, `cal_file`, `cal_samples`) is gone with its
  `imu.i2cDevice` / `i2cAddr` / `sampleRateHz` / `gyroRangeDps` / `calFile` /
  `calSamples` aliases and capabilities entries. `/api/v1/set` of any of them
  returns 404 and an `imu` section in a config file is ignored. Stabilization
  (`video0.framing=stab` / `stab-fill`) is optical-only and unchanged; the
  sidecar ATTITUDE layout (with `imu_age_ms`) stays reserved.
- `0.44.0` (**breaking**, QR scanning removed; from venc 0.96.6):
  `GET /api/v1/qr/scan`, `/qr/stop`, `/qr/status` and `/qr/tap.pgm` are
  gone (404), as is the whole `qr.*` section (`tapEnabled`, `tapWidth`,
  `tapHeight`, `windowMs`) with its aliases and capabilities entries.
  `/api/v1/set` of any of them returns 404 and a `qr` section in a config
  file is ignored. `runtime.vpe_taps.port1` can only name `stab` or
  `detect`. `GET /api/v1/snapshot.jpg` is unchanged.
- `0.43.0` (**breaking**, attitude estimator removed; from venc 0.96.5):
  `GET /api/v1/attitude` and `GET /api/v1/attitude/calibrate_level` are
  gone (404), as is the whole `attitude.*` section (`enabled`, `mountDeg`,
  `invertRoll`, `invertPitch`, `axisFwd`, `axisDown`, `trimRollDeg`,
  `trimPitchDeg`) with its aliases and capabilities entries. `/api/v1/set`
  of any of them returns 404 and an `attitude` section in a config file is
  ignored. The sidecar never sets flag `0x08`; the ATTITUDE layout stays
  reserved. `imu.*` and stabilization are unchanged.
- `0.42.0` (**breaking**, scene detector removed; from venc 0.96.4):
  `video0.scene_threshold` / `video0.scene_holdoff`, their
  `video0.sceneThreshold` / `video0.sceneHoldoff` aliases and their
  capabilities entries are gone. `/api/v1/set` of any of them returns 404
  and the keys in a config file are ignored. A live `video0.fps` /
  `video0.gop_size` write now always re-derives the GOP (it was skipped
  while `scene_threshold > 0`). Sidecar ENC_INFO `complexity`,
  `scene_change` and `idr_inserted` are always 0; `frames_since_idr` is
  produced on all three backends.
- `0.41.0` (**breaking**, `outgoing.stream_mode` removed; from venc 0.96.3):
  the field, its `outgoing.streamMode` alias and its capabilities entry are
  gone, along with the `compact` raw-NAL video mode it selected; video is
  always RTP. `/api/v1/set?outgoing.stream_mode=…` now returns 404 and a
  stray `streamMode` in a config file is ignored. `outgoing.fec` no longer
  names `streamMode` among its requirements.
- `0.40.0` (**breaking**, packet `shm://` output removed; from venc 0.96.2):
  `outgoing.server` no longer accepts `shm://NAME`; it is an unknown scheme
  and is rejected like any other. `GET /api/v1/transport/status` loses its
  `"transport":"shm"` field set (`packetsSent` from ring writes, packet-ring
  `slotCount`/`usedSlots`). `frame-shm://` is unchanged.
- `0.39.0` (**breaking**, `isp.ae_engine` removed; from venc 0.96.1): the
  field, its `isp.aeEngine` alias and its capabilities entry are gone.
  `"sdk"` had been its only accepted value since 0.47.0, so it selected
  nothing. `/api/v1/set?isp.ae_engine=…` now returns 404 and a stray
  `aeEngine` in a config file is ignored.
- `0.38.0` (additive; from venc 0.95.0): `video0.resilience` accepts
  `sweep`. On Star6E and Maruko it expands exactly like `racing`. On CV610
  the GOP is one intra-refresh sweep instead of `racing`'s 2 s, and
  `GET /api/v1/intra/status` reports `gop.explicit_sec` 0 with
  `gop.auto` true.
- `0.37.0` (additive; from venc 0.91.0): `video0.low_latency` /
  `video0.lowLatency` (CV610 only, restart-only): early per-slice output,
  VPSS low delay at one slice height and per-slice RTP send. Star6E and
  Maruko report it unsupported. CV610's `GET /api/v1/transport/status`
  gains `frameEndLatencyUs` and `frameEndLatencyMaxUs` on every transport.
- `0.36.1` (patch; from venc 0.89.1): CV610 accepts `outgoing.audioPort=0`
  with a `unix://` video server and sends audio to that socket, as Star6E
  and Maruko do. Before, the config was refused. `frame-shm://` with
  `audioPort=0` is still refused.
- `0.36.0` (additive; from venc 0.89.0): `outgoing.fec` is supported on
  Maruko (main stream only), with the same rules and wire as Star6E.
  Maruko's `GET /api/v1/transport/status` on `udp://` and `unix://` gains
  `fecParityPkts`, `fecUnprotected` and `rtpPayload`.
- `0.35.0` (additive; from venc 0.88.0): `outgoing.fec` is supported on
  CV610, with the same rules and wire as Star6E. CV610's
  `GET /api/v1/transport/status` on `udp://` and `unix://` gains
  `fecParityPkts`, `fecUnprotected` and `rtpPayload`.
- `0.34.0` (additive; from venc 0.87.2): with `outgoing.fec` on, the RTP
  payload size is derived from the slice size, with `outgoing.maxPayloadSize`
  as its ceiling. `GET /api/v1/transport/status` gains `rtpPayload` on
  `udp://` and `unix://`.
- `0.33.0` (additive; from venc 0.87.0): new live
  `outgoing.fec` (Star6E only) — RS parity after each frame per the
  coordination repo's `protocols/venc-fec.md`; `video0.bitrate` becomes the
  wire total while it is on. `GET /api/v1/transport/status` gains
  `fecParityPkts` and `fecUnprotected` on `udp://` and `unix://`.
- `0.32.0` (breaking — the adaptive frame gate loses its switch, frame-shm
  transport status gains gate fields; from venc 0.85.0): removes the
  `video0.frameGate` switch — `GET /api/v1/set` now rejects it and
  `/api/v1/config` no longer carries it. `GET /api/v1/transport/status` gains
  `gateClosed`, `gateCloseEvents`, `gateEscapeEvents` and `gateClosedMs` on
  frame-shm outputs. Two restart-required `video0` fields remain —
  `frameGateCloseSlots` and `frameGateMaxClosedMs` — and CV610 advertises them
  from venc 0.85.4.
- `0.29.0` (additive — CV610 gains PQTools `.bin` import and export):
    Adds `GET /api/v1/iq/export_bin`, which writes the live ISP state to a
    PQTools `.bin` at the fixed path `/tmp/isp_export.bin` and answers
    `{"path":...,"bytes":N}`. CV610-only; the SigmaStar backends register no
    `export_isp_bin` callback and return **501**, advertised as the new
    `routes.iq_export_bin` capability flag. The destination is fixed rather
    than caller-supplied because the endpoint is unauthenticated.
    Also flips `isp.sensorBin` from unsupported to **live** on CV610 — the
    field, its mutability and its payload are unchanged, only the set of
    backends that honour it, so `capabilities.fields[].supported` moves from
    `false` to `true` there. Device-verified on a Hi3516CV610 + IMX662 bench:
    a tune built for a different sensor imports cleanly (the format is locked
    to the chip register map and SDK ISP version, not to the sensor), and an
    exported file re-imported restores an identical `/api/v1/iq` read-back.
    A `.bin` is integrity-checked by the vendor library and cannot be edited
    or spliced in place.
- `0.28.0` (**narrowing** — `fpv.roi_qp` accepted range `[-30, 30]` -> `[-20, 20]`):
    a client that sends `±21..±30` now gets **400** where it previously got 200.
    `roi_qp` is a *relative* delta and H.265 caps QP at 51, so past ±20 it stops
    being honoured at both ends — and the negative end is expensive rather than
    merely truncated: CBR pays for the ROI discount by raising the frame's base
    QP roughly 1:1 with `|roiQp|`, so once `base + |roiQp|` passes 51 the rate
    controller saturates and loses authority. Measured on a CV610 bench at
    720p60: `roiQp -30` pinned every frame at `qp 51/51/51` and delivered
    16976 kbps against a 2829 kbps target (**6.0x**), while `-20` sat at qp 45
    and held 2802. Reproduced at three targets — the cliff is exactly
    `base_qp + |roiQp| > 51`. The band width does not move it, only its
    severity (at `-30`, `roiCenter` 0.6/0.4/0.2 all pinned at 51 and delivered
    17661/12520/6977 kbps), so there is nothing to bound on that axis instead.
    Positive `roiQp` is the benign end but truncates just as quietly: at `+30`
    the base sat at 21.5, so the region wanted 51.5 and got 51.
  - **A config file is clamped, not rejected.** `load_fpv()` clamps to the new
    bound at parse time, so a craft already carrying `-30` still boots and
    lands on `-20`. Only the API path returns 400, so an operator typing `-30`
    is told rather than reading back a value they did not write.
  - Shipped default `fpv.roiQp` `-25` -> **`-20`**, so the default is inside
    the range it documents.
  - NOT reproduced on Star6E: 1080p60 at both a 19092 and a forced 1500 kbps
    target held rate at `roiQp` 0/-15/-25/-30. Its sidecar reports `qp=0`, so
    its rate controller could not be watched directly — treat SigmaStar as
    unreproduced rather than immune. The bound is applied on all three
    backends regardless, because the QP ceiling it derives from is an H.265
    limit, not a vendor one.
- `0.27.0` (additive — the portable AE ceilings reach CV610): `isp.gain_max`
    and `isp.shutter_max_us` change from `supported:false` to `supported:true`
    on CV610 only; both were already `MUT_LIVE` in the shared table, so no
    mutability changes. They map onto the exposure group `/api/v1/iq` already
    exposes, with **no unit conversion** — `exp_time_range` is documented
    "unit: us" and `a_gain_range` "Format:22.10 ... unit: times, 10bit
    precision", i.e. 1024 == 1x, the same scale the SigmaStar supervisory AE
    uses. `isp.gain_max` maps to `auto.a_gain_max` (the *analog* ceiling, which
    is what the name means on the other backends) rather than
    `auto.sys_gain_max` (the product of analog, sensor-digital and ISP-digital
    gain).
  - `0` still means "use the sensor plugin's default" and now restores it: the
    default is snapshotted before the first write, so clearing a ceiling is not
    a one-way door.
  - Both also apply at cold boot, not only on a live write — the ISP is seeded
    by the sensor plugin, which never sees the config file.
  - `isp.gain_min`, `isp.shutter_min_us`, `isp.awb_mode` and `isp.awb_ct` stay
    `supported:false` on CV610 and still return **501**. The floors were simply
    not measured in this slice. For the AWB pair that is a two-call flow rather
    than a missing capability: where SigmaStar has one call
    (`MI_ISP_AWB_SetCTMwbAttr(ct)`), this SDK has
    `ss_mpi_isp_cal_gain_by_temp()`, which converts Kelvin to r/gr/gb/b gains
    against the current `ot_isp_wb_attr`; those gains then go back through
    `set_wb_attr` with `op_type` manual. Calibration-dependent, so it needs the
    same device measurement every other CV610 field had to clear. Manual white
    balance on CV610 is reachable today, under its own name, through
    `/api/v1/iq`'s `wb` group.
- `0.26.0` (additive — live output retarget reaches CV610): `outgoing.server`
    and `outgoing.enabled` change from `restart_required` to `live` on CV610
    only. Both SigmaStar backends already reported `live`; CV610 read the URI
    once in `cv610_prepare()` and ran `cv610_output_start()` once, so the
    fields were honestly advertised restart-class. They are now backed by
    `cv610_apply_server()` / `cv610_apply_output_enabled()`. The callbacks
    landed BEFORE the mutability widened, not after: the live-apply gate keys
    on the callback being present, so the reverse order would have advertised
    `live` while every write was refused.

    **Socket transports switch live; ring transports stay restart-class.** A
    `udp://` <-> `unix://` change takes effect in place. A write naming
    `shm://` or `frame-shm://` (or made while a ring is running) is COMMITTED
    and answered `200` with `"reinit_pending": true`, and the craft respawns
    onto it — the ring is created once at start and cannot move in place.
    CV610 deliberately differs from Star6E and Maruko here, which refuse such
    a write: on this backend `outgoing.server` was restart-required until
    0.26.0, so refusing would have made the fleet's normal production
    transport unreachable through the API.

    Clients should therefore treat a `200` with `reinit_pending` on
    `outgoing.server` as "accepted, applying after respawn", exactly as they
    already do for restart-class fields.

    **One deliberate divergence:** Star6E drops the encoder to 5 fps while
    output is disabled. CV610 cannot — `video0.fps` is restart-only there — so
    a disable gates the send and the encoder keeps running at its configured
    rate.
- `0.25.0` (additive — centre-priority ROI reaches CV610): `fpv.roi_enabled`,
    `fpv.roi_qp`, `fpv.roi_steps` and `fpv.roi_center` flip from
    `supported:false` to `true` on CV610, which had no `apply_roi_qp` at all —
    every craft carried an `fpv` block nothing on the board read. Programmed
    through `ss_mpi_venc_set_roi_attr()`; `ot_venc_roi_attr` is field-for-field
    `MI_VENC_RoiCfg_t`, so the three backends now share one band geometry.
    Verified in the bitstream **on CV610 itself**, not by return code and not
    by inference from a sibling SoC — the SDK call differs per part, and issue
    #259 is the counter-example where a QP control returned success, logged as
    applied and read back clean while the picture never moved. CV610 720p100
    CBR: in-band detail drops 7.4x between `roiQp` -30 and +30, the columns
    just outside the band move the opposite way, and a repeat of the -30 arm
    lands within 8.8%. Measured separately on Maruko for the shared band
    geometry. No wire or field-name change; a client that already renders the
    CV610 capability map sees four controls ungrey.

    Shipped **defaults** also change, which `/api/v1/defaults` actuates and a
    freshly provisioned craft reads back: `fpv.roiEnabled` `true` -> **false**
    and `fpv.roiQp` `0` -> **-25**. The old pair read as "ROI on" while the
    apply cleared every region (a zero delta is not a region worth
    programming). Existing crafts are unaffected — their own config values
    win.
- `0.24.0` (additive — sensor orientation reaches CV610): `image.mirror` and
    `image.flip` flip from `supported:false` to `true` on CV610. Both were
    hardcoded `TD_FALSE` on the VI channel attribute, so an inverted lens mount
    had no software fix on that board. They are now applied at the **sensor**,
    through the plugin's `pfn_mirror_flip`, which is where both SigmaStar
    backends already apply orientation (`MI_SNR_SetOrien`) — so `image.*` means
    one thing across the fleet and the encoder is never asked to do geometry.
    Mutability is unchanged (`restart_required` on all three; the sensor is
    programmed once at bring-up). `image.rotate` does **not** flip and stays
    `supported:false` on CV610: the decomposition it relies on —
    `venc_config`'s `load_image()` turning `rotate: 180` into `mirror + flip` —
    runs on a **file parse and nowhere else**, so a value arriving through
    `/api/v1/set` is never decomposed and never read by any backend.
    Advertising it was measured to turn a clean `501` into: accept `90`,
    persist `90`, raise `reinit_pending`, restart the encoder, then read back
    `0`. A config file carrying `rotate: 180` still works on all three
    backends. The SigmaStar backends report it `true` only because they have no
    per-backend allowlist.
- `0.23.0` (additive — the RTP sidecar reaches CV610): `outgoing.sidecarPort`
    flips from `supported:false` to `true` on CV610. `src/rtp_sidecar.c` was
    never compiled into that binary, so the field was accepted, validated and
    persisted while no datagram was ever sent — the ground station's attitude
    and link-log consumers had no source on a CV610 craft, and the per-frame
    timing probe had nothing to read. No wire change: CV610 emits the same
    FRAME the SigmaStar backends do. ENC_INFO carries `frame_size_bytes`,
    `frame_type`, `qp` and `frames_since_idr` (`idr_inserted` is not produced
    on this backend — see the Backend Support Matrix); `complexity` and
    `scene_change` stay 0 because the shared scene detector is not compiled in
    here; `gop_state` is 0 on all three backends, as nothing writes it. ATTITUDE and DETECT are never appended (no IMU, no detector), so a
    consumer whose only input is the ATTITUDE trailer has no source here. Under `frame-shm://` `seq_count` is 0 on every
    backend and the other RTP identifiers are seeded non-zero; the session is
    independent of transport.
- `0.21.0` (**breaking**, `video0.maxIBytes`/`video0.maxPBytes` removed): the
    per-frame size caps are gone from the config, the capabilities payload and
    both SigmaStar backends. They never imposed the ceiling they named.
    Device-measured on a SSC338Q (1280x720@60, H.265 CBR, GDR): across
    `maxPBytes` 33144 -> 25000 -> 16000 -> 10000 -> 6000 the delivered rate
    moved under 0.3%, and at the 6000 B step an AU census found all 863 access
    units over the cap (mean 40247 B). `maxIBytes` 91788 -> 26000 -> 8000 ->
    2000 left IDR size at 66-81 KB across 16 sampled IDRs — the weaker of the
    two arms, since a GDR stream's IDRs are requested on demand rather than
    being a natural population; corroborated by #111's 42-44 KB at caps
    2000 / 26000 / 8. Scope: one SSC338Q, one SDK build, 720p60 H.265 CBR, GDR
    — Maruko was not measured, and removal there is taken on parity.
    **Bounded claim.** `0.45.0` recorded `maxPBytes=2000` moving a Star6E from
    5619 to 1868 kbps — real influence, 3x below this sweep's floor. But 1868
    kbps at 60 fps is ~3892 B/frame against a 2000 B cap, ~1.95x over, and the
    Maruko datum in #111 (`maxIBytes=2000` -> IDR median 12195 -> 5866) is ~3x
    over. The caps influence below ~6000 B; they do not bind anywhere they have
    been measured, which is what disqualifies them as a ceiling.
    A config file still carrying the keys loads fine (unknown keys are ignored)
    and they disappear on the next config write, but a `GET /api/v1/set` **or**
    `GET /api/v1/live/set` **naming** them now fails the whole request with
    `404 unknown config field` — and `/api/v1/live/set` is the path a
    volatile-first controller hits first. Strip them from saved batches and
    from any controller that pushes them.
    For I-frame size use `video0.qpDelta` — a 68x range on the same rig, and
    it does not keyframe. **Fix #255 before depending on it:** applied from
    venc's own startup path it logs success without reaching the encoder, so
    only a live write takes effect today. That is the same
    logs-success-without-taking-effect shape as the caps removed here.
    For **P-frame** size there is no direct replacement; `video0.minQp` is the
    surviving rate lever and is Star6E-only, so this removal leaves Maruko
    without a per-frame size control.
- `0.20.1` (`/api/v1/record/status` — `droppedFrames` widened and scoped):
  - **`droppedFrames` now counts every recording frame that did not reach the
    file, not only the ones the queue refused.** An access unit the SDK-typed
    flatten rejects — an incomplete `packetInfo` table, or one over the queue's
    byte cap — never reaches the queue at all, and counting only the queue's
    refusals let those pass silently. The field's promise is that a damaged
    recording cannot look like a clean one, so it has to include them.
    Widening, not narrowing: no frame that used to be counted stops being.
  - **`droppedFrames` and `writerPeakDepth` are per-RECORDING, not
    per-process.** All three backends now create the recorder writer when a
    recording opens and destroy it when the recording closes, so the counters
    are scoped by construction rather than reset by an operation. Previously
    the SigmaStar writer outlived any one recording and both accumulated for
    the life of the daemon: a clean recording reported the previous one's
    drops, and one shed frame poisoned every recording that followed.
  - Note the denominators still differ slightly by backend: CV610 hands the
    transport's already-flattened buffer to the recorder and so has no flatten
    step of its own to fail.
- `0.20.0` (additive — snapshot and recording reach CV610):
  - **`/api/v1/record/status` gains `droppedFrames` and `writerPeakDepth`.**
    Recording writes now run on their own thread behind a bounded 4 MB queue,
    so a stalling disk sheds recording frames instead of stalling the live
    video path. `droppedFrames` counts what the queue refused — a silent drop
    would make a damaged recording look like a clean one. (Widened in `0.20.1`
    to every frame that did not reach the file.) `writerPeakDepth` is
    the high-water queue depth, which reads 0-1 when storage keeps up.
    Both are 0 on backends that still write synchronously.
  - **`record.max_seconds` / `max_mb` now work on a GDR craft.** Segment
    rotation can only cut on an IRAP; under `resilience=racing` the stream
    emits none, so rotation was silently inert and the file grew unbounded.
    The recorder now requests one when rotation is due, rate-limited to one
    request per second. Device-measured on CV610: `max_seconds=15` over 50 s
    gave **1** segment before and **4** after, with `/api/v1/idr/stats`
    showing exactly 4 honored requests (one start + three rotations).
  - **`GET /api/v1/snapshot.jpg` is now registered on CV610.** It was the one
    route a backend omitted entirely; all three now serve it. The CV610 JPEG
    channel binds as a second destination on the main stream's VPSS output, so
    it inherits that geometry — `snapshot.width` / `snapshot.height` report
    `supported:false` there.
  - **`record.*` reaches CV610 in `mirror` mode.** `record.enabled`, `dir`,
    `format` (`ts` | `hevc`), `mode`, `max_seconds` and `max_mb` are now
    advertised supported, and `/api/v1/record/{start,stop,status}` act on a
    real recorder. `record.bitrate` / `fps` / `gop_size` / `server` stay
    `supported:false`: they describe the second VENC channel that `dual` and
    `dual-stream` would need, which this backend does not create.
  - Record start on CV610 forces an **un-coalescible** IDR. The shipped
    configuration is `resilience=racing` (GDR, no periodic IDR), so a
    rate-limited request would produce a file with no IRAP access unit
    anywhere in it.
  - No field was removed, renamed or given a new meaning. A client written
    against `0.19.0` sees strictly more capability and no changed response
    shape.
- `0.19.0` (**breaking** — venc stops actuating on its own egress, and the
  frame-SHM ring header goes to v2):
  - **Removed `outgoing.shm_throttle`** (alias `outgoing.shmThrottle`) and the
    ring-fill bitrate clamp behind it.  venc no longer writes the encoder rate
    in response to ring pressure at all.  On a `frame-shm://` craft the rate
    controller (waybeam-link) is co-located, already reads the egress ring, and
    already owns `video0.bitrate` — the clamp was a second controller on the
    same signal, and its only actuator keyframes.  Measured 2026-08-24 on a
    Star6E at 720p120: clamp on, 6.5 IDR/s and 100-143 ms glass-to-glass; clamp
    off, 0.2 IDR/s and 15-37 ms.
    **Config files tolerate the key; the API does not.**  A
    `waybeam.json` still carrying `outgoing.shmThrottle` loads fine — the
    parser ignores unknown keys, and the key disappears on the next config
    write.  A `POST /api/v1/set` naming it is a different matter: the
    multi-field preflight rejects the **whole batch** `404 unknown config
    field` on the first unrecognised key, so a stored ground-side "apply my
    profile" batch that still carries it now applies *none* of its other
    fields.  Strip it from any saved batch before upgrading.
  - **Removed the ring-full recovery IDR entirely.**  Through 0.18.7 a
    `frame-shm://` ring-full drop asked the encoder for an IDR on a plain-GOP
    stream.  That request fired precisely when the ring was full, so the
    largest frame in the stream could not be delivered anyway — measured on a
    SSC338Q with the consumer stopped, 13 IDRs in 12 s, none of which reached
    anyone.  Recovery is now the operator-selected GOP cadence, or an explicit
    request: `/request/idr`, or waybeam-link's §3.9 `RECOVERY_REQUEST`.  Every
    remaining venc-issued IDR is either explicitly asked for (the endpoints,
    the opt-in scene detector) or structural bootstrap (recorder start, live
    fps rebind, output enable, new destination) — a receiver that has never
    seen a parameter set has nothing to start from.
  - **`GET /api/v1/transport/status`**: `throttlePermille` and
    `effectiveBitrateKbps` are **removed**; `ringLowWaterSlots` is added on the
    `frame-shm` branch.  Note the polarity is inverted — a LOW number is
    healthy here (`<= 1`), where `1000` was healthy for the clamp.  Read
    `video0.bitrate` from `/api/v1/config`; there is no longer a scaled
    "effective" rate, because nothing scales it.
  - **Bootstrap IDRs bypass the 100 ms spacing gate.** Output enable, a
    destination change, a live fps rebind and recorder start hand the stream (or
    a new file) to a receiver that has seen no parameter set, so they are
    honored unconditionally rather than coalesced — still counted in
    `/api/v1/idr/stats`, and they re-arm the window so an ordinary request
    behind one still coalesces. Every *other* source, including
    `/api/v1/idr` and the scene detector, is paced exactly as before. A failed
    bootstrap IDR is logged, not fatal: the apply it accompanies has already
    succeeded.
  - **New `other_drops` at ring header offset 96** (u64, producer cumulative):
    frames the producer discarded for a reason other than a full ring.  Only
    `full_drops` was ever published, so a consumer was structurally blind to an
    oversize or malformed access unit — the frame simply vanished.  Deliberately
    separate from `full_drops` because the two demand opposite responses from a
    rate controller.  `transport/status` gains `otherDrops` and `badAuDrops`.
  - **Frame-SHM ring header is now version `2`.**  Offset 88 changed meaning:
    it carried `throttle_permille` (`1000` = unclamped) and now carries
    `low_water_slots` (ring occupancy in slots, `<= 1` healthy).  `sizeof` stays 192 and
    nothing before offset 88 moves, but the polarity inverts, so this is a
    hard version break by design — every consumer validates `version` and
    refuses to attach on a mismatch rather than silently misreading the field.
    **A v2 producer will not serve a v1 consumer:** waybeam-link, waybeam-hub
    and radeon-vrx must be rebuilt alongside.
  - Sidecar `TRANSPORT_INFO` trailer: `throttle_permille` returns to `_pad[2]`.
    Trailer stays 16 bytes and later trailers keep their offsets.

- **`0.18.7` was never a servable contract version.**  It was staged during
  review and folded into `0.19.0` above; no device ever reports
  `contract_version: 0.18.7`, so do not match against it.  Most of what it
  described — a ring-full recovery IDR kept for plain GOP, and a deadband on
  the ring-fill clamp — was superseded outright: `0.19.0` removed both the
  recovery IDR and the clamp.  Three things it introduced do survive, and are
  in force as of `0.19.0`:
  - **Rate-control writes no longer request an IDR.** `video0.bitrate`,
    `video0.qpDelta` and `video0.maxIBytes`/`maxPBytes` no longer request one
    after applying, on Star6E and Maruko.  A controller wanting a resync point
    calls `/request/idr` (ch0) or `/api/v1/dual/idr` (ch1) explicitly.  CV610
    never IDR'd on these paths.  Device-measured on a SSC338Q, 2026-08-23, ten
    live writes spaced 300 ms, counted as IRAP access units in the encoder's
    own bitstream: `qpDelta` and `maxIBytes` fell from 11 to 1, `bitrate`
    stayed at 11.  The bitrate path is unchanged **on the wire** because
    `MI_VENC_SetChnAttr` emits an IDR by itself and `MI_VENC_RcParam_t`
    carries no bitrate field, leaving no rate-only actuator to switch to; what
    the removal fixes there is the shared 100 ms IDR gate, which a bitrate
    write used to consume — a genuine recovery request arriving inside that
    window was swallowed — and `/api/v1/idr/stats`, which counted an IDR per
    bitrate write that the write did not cause.
  - Maruko's `/request/idr`, output-enable and server-change IDRs now go
    through the shared per-channel gate, so every Maruko IDR source is paced
    and counted in `/api/v1/idr/stats`.  Previously none of these were.
  - Two corrections with no code change: the `/api/v1/dual/set` `bitrate` row
    no longer claims venc requests an IDR (it never did), and the
    `/api/v1/idr/stats` example reports `min_spacing_us: 100000`, matching
    `IDR_RATE_LIMIT_MIN_SPACING_US`.
- `0.18.6` (documentation + correctness; no shipped response changes):
  `GET /api/v1/intra/status` and `GET /api/v1/resilience/status` are now
  documented — both have been served for several releases and the CV610
  branch added in 0.18.5 made them report live device state, but neither had
  a contract entry. `data.routes.iq` now requires the backend to register
  **both** `query_iq_info` and `apply_iq_param`, matching its documented
  meaning that `/api/v1/iq` *and* `/api/v1/iq/set` are serviced; every
  shipped backend registers both, so no response changes.
- `0.18.5` (additive — resilience and slices reach three-backend parity):
  CV610 now advertises `video0.resilience` and `video0.slice_count` and serves
  the existing intra/resilience status routes. Maruko now advertises and
  applies `video0.slice_count`. Explicit multi-slice requests use pre-start
  vendor Set/Get verification on all three backends; no field or response key
  was removed.
- `0.18.4` (additive — CV610 gains the IQ surface and RC QP bounds):
  `/api/v1/capabilities` gains `data.routes` (`iq`, `iq_import`) so a client can
  discover optional routes without calling them. `/api/v1/iq` and
  `/api/v1/iq/set` go from 501 to live on CV610, in a second response shape
  documented under "CV610 IQ response shape" — group-keyed, self-describing via
  `_schema`, and rejecting out-of-range values rather than clamping.
  `video0.min_qp` / `video0.max_qp` become live on CV610. No field was removed
  and no existing response key changed, so 0.18.3 clients keep working.
- `0.18.3` (additive — CV610 sensor-mode selection reaches SigmaStar parity):
  - **`sensor.index` and `sensor.mode` are now supported on CV610**, both
    `restart_required`, the same `mutability` the shared table gives them on
    Star6E and Maruko. They parsed before but were read by nothing, so
    `/api/v1/set` answered `409` for a field the config file carried. A
    client that renders sensor controls from `/api/v1/capabilities` now gets
    the same surface on all three backends.
  - **`video0.fps` is a target on CV610, not a command.** With `sensor.mode`
    auto, an exact match is used, otherwise the slowest mode still faster
    than the target, and a target above every mode clamps to the fastest.
    Rates that are not in the table were `409` before and are now honoured
    with a substitution — see `/api/v1/modes`. `video0.fps=0` remains `409`.
  - **`/api/v1/modes` reports the achieved selection.** `selected_pad` /
    `selected_mode` were recomputed from `video0.fps` per request, so they
    described the configured mode even when another one was running. They are
    now published by the backend at bring-up, and read `-1` before it
    completes. Shape unchanged.
  - **`isp.keepAspect` is now supported on CV610** (`restart_required`), and
    a non-native `video0.size` is centre-cropped before scaling instead of
    stretched. The field was in the config file and defaulted `true`, but
    CV610 advertised no `isp.*` field and read none, so it was a knob that
    did nothing — `1440x1080` validated and then squashed 16:9 into 4:3.
    CV610 now calls the same `pipeline_common_compute_precrop()` Star6E and
    Maruko use. No shape changed and no request that used to succeed now
    fails; the pixels are different.
  - **CV610 now runs the shared field validation at config load**, which it
    had been skipping entirely: `venc_api_validate_loaded_config()` dispatched
    to the CV610 backend validator *instead of* the shared
    `validate_field_cfg()` sweep, so sixteen shared rules never ran on that
    backend. The HTTP `/api/v1/set` path always applied them, so the same
    value was accepted from `/etc/waybeam.json` at boot and rejected with
    `409` over HTTP. A CV610 config carrying e.g. `isp.awbMode:"bogus"` used
    to load and now fails with the same message Star6E gives. Configs that
    were valid on Star6E are unaffected.
  - `video0.gopSize` is validated against the **selected** mode's rate. The
    encoder has always derived its GOP length from that rate; the check used
    `video0.fps`, which the two knobs above can now separate from it. A
    `gopSize` that was accepted and then exceeded the encoder's 65536-frame
    limit is now rejected at `409`.
- `0.18.2` (additive — CV610 `video0.size` becomes a real control):
  - **`video0.size` on CV610 now accepts any geometry the mode can be scaled
    down to**, not just the capture size. VI has no scaler, so the backend
    previously bound VI straight to VENC and `1920x1080` was the only value
    that validated. A VPSS group now sits between them (VI chn → VPSS grp →
    VPSS chn → VENC) and does the scaling, so `video0.size` is the encoded
    geometry and `video0.fps` alone selects the sensor mode — the same split
    Star6E has. Rejections are `409`: not a multiple of 8, below 128x128, or
    larger than the mode's capture size (VPSS does not invent detail, and
    upscaling would spend encoder bandwidth for no information).
  - `/api/v1/modes` keeps its shape, but a CV610 entry's `width` / `height`
    is now explicitly the **capture** geometry rather than the stream
    resolution, and `selected` follows `video0.fps` alone. Previously a
    client could infer the two were the same, because they were.
  - **A CV610 sensor clock that cannot be set is now fatal to bring-up**, so
    a mode either delivers its nominal rate or the daemon does not start. The
    two failures are answered differently: a `sys_config` with no
    `sns0_clk_hz` parameter predates it, and that stays a warning with the
    clock left as loaded (one mode then runs correctly, the rest do not).
    A parameter that *is* present and rejects the write means the line timing
    is known to be running against the wrong MCLK, and the delivered rate
    would be wrong while `/api/v1/modes` and `/api/v1/fps/live` both report
    nominal — so bring-up aborts rather than serve a rate nothing reports.
  - **Correction to `0.18.1`**, which stated that `video0.fps` on CV610 is
    "honoured only within the sensor clock profile the kernel modules were
    loaded with". That shipped alongside the runtime sensor clock in the same
    release and was stale on arrival: the daemon sets the clock for the
    selected mode at bring-up. The boot-time profile matters only against a
    `sys_config` too old to expose `sns0_clk_hz`, which is what the caveat
    under `/api/v1/modes` describes.
- `0.18.1` (additive — CV610 control surface reaches what the backend reads):
  - CV610 now advertises `video0.fps`, `video0.size`, `outgoing.enabled`,
    `outgoing.server`, `outgoing.connected_udp`,
    `outgoing.allow_unix_encoder_stall`, `audio.enabled` and `audio.mute` as
    supported. All were already read by the backend; the capability set
    under-reported them, so `/api/v1/set` answered `501` for a value the
    daemon would have honoured on the next start.
  - **`mutability` is now per backend.** It may only be downgraded from the
    shared table, never widened. CV610 reports `video0.fps`,
    `outgoing.enabled`, `outgoing.server` and `audio.mute` as
    `restart_required` where Star6E and Maruko report `live`, because the
    CV610 slice reads them once at start. `/api/v1/live/set` rejects them
    with `400 invalid_request` on CV610 and still applies them on Star6E.
    A client must therefore read `mutability` from the target device rather
    than assuming it per field.
  - `/api/v1/audio/status` is implemented on CV610, reporting the fixed
    48 kHz mono Opus configuration plus live `frames` / `bytes` / `packets` /
    `drops` counters. It answered `501 not_implemented` before while audio
    was in fact streaming.
  - `video0.fps` on CV610 is honoured only within the sensor clock profile
    the kernel modules were loaded with — see the CV610 caveat under
    `/api/v1/modes`. No contract shape changed; the constraint is documented
    because the mode list cannot express it.
  - Still unsupported on CV610, and deliberately so: `audio.sample_rate`,
    `audio.channels`, `audio.codec`, `audio.volume` (hardcoded in
    `src/cv610_audio.c`) and `video0.rc_mode` (hardcoded H.265 CBR). The
    shipped defaults coincide with the hardcoded values; that is not support.
- `0.18.0` (additive — Unix encoder-stall compatibility):
  - Added restart-required `outgoing.allow_unix_encoder_stall` with camelCase
    alias `outgoing.allowUnixEncoderStall`. Default `false` retains bounded
    send/drop behavior; `true` restores blocking `unix://` sends.
  - Added Star6E-only inline QR scan routes and the `qr.*` configuration
    surface. `qr.window_ms` applies live to the next scan; Maruko advertises
    all QR fields unsupported and does not register the routes.
  - Added live Star6E `video0.min_qp` / `video0.max_qp` RC bounds. Maruko
    advertises these fields unsupported.
  - `/api/v1/record/status` now includes `elapsed_ms` on both backends.
- `0.17.0` (additive — socket transport telemetry):
  - The UDP/Unix response from `/api/v1/transport/status` now reports
    `transportDrops` and `packetsSent`, matching the existing SHM field names.
  - Unix `fillPct` is calibrated against the peer's observed full datagram
    queue rather than the sender's `SO_SNDBUF`.
- `0.16.1` (non-breaking):
  - `isp.keepAspect` is now **supported on Maruko** — capabilities report
    `supported:true` and `/api/v1/set` accepts it (previously rejected with
    `not_implemented`). `false` passes the full sensor frame through and the
    I6C SCL scales both axes non-uniformly (stretch-to-fill). Exception: a
    single-axis squeeze (one axis already matching the output) stalls the
    SCL, so that geometry is centre-cropped regardless, with a startup note.
- `0.16.0` (breaking — snapshot.pgm retired):
  - `GET /api/v1/snapshot.pgm` removed; answers `404`. Its per-request VPE/SCL
    tap could wedge the SoC (device-verified: `DisablePort … mhal not return
    buffer` → `EnsureInputPortFifoEmpty` storm). QR scanning now consumes
    `GET /api/v1/snapshot.jpg`; `qr_decode` reads JPEG natively. Error codes
    `bad_crop`, `bad_max_dim`, `snapshot_gray_busy` and
    `snapshot_gray_unsupported` are gone with it.
  - The `snapshot.*` config section is dashboard-visible (FieldUi group
    "Snapshot", rendered from capabilities).
- `0.15.0` (additive — Maruko detector parity):
  - Maruko now implements the ABI-3 detector host on SCL port 3, including
    live enable/disable and model reload, `detect.osd`, and the unchanged RTP
    sidecar DETECT trailer. Detect fields no longer return 501 on Maruko.
  - Detection is refused while Maruko stabilization or zoom is active until
    the independent SCL-port crop can be mapped to encoded-frame coordinates.
  - The default Maruko deployment uses an 800x448 I6C model. Small-flash
    systems may store it as `/root/models/<name>.img.xz`; the init script
    inflates the configured `/tmp/<name>.img` before startup.
- `0.14.0` (additive — detector live model swap):
  - `detect.model_path` changed from `MUT_RESTART` to `MUT_LIVE`, and
    `detect.model_id` / `detect.conf_thresh` / `detect.nms_iou` are now
    settable (`MUT_LIVE`).  Changing any of them re-creates only the NPU
    detector plugin + VPE port1 tap on the pipeline thread — the video0
    encode/RTP path keeps running, so there is no pipeline respawn, keyframe
    reset, reconnect, or transport drop.  A **`model_path` change is not free**,
    though: the NPU graph load runs on the pipeline thread (that is what makes
    the swap atomic against the per-frame `DETECT` snapshot), so frame output
    stalls while it runs.  Measured on Star6E .232 at 100 fps: **~100-450 ms**
    on some runs, **~2.2-2.5 s** on others, with nothing in between and the
    trigger not isolated (not memory pressure, not file I/O, not accumulation
    across reloads).  Budget for **~2.5 s**.
  - `model_id` / `conf_thresh` / `nms_iou` do **not** reload the graph: when the
    requested `model_path` matches what is loaded, the label and thresholds are
    applied in place (thresholds via the plugin's optional `set_thresholds()`,
    falling back to a full reload if the backend lacks it).  Measured cost:
    ~50 ms for a threshold change, ~0 ms for `model_id`, versus ~2300 ms before.
    So live threshold tuning is cheap; only swapping the `.img` is expensive.
    The sidecar `model_id` flips to the new value in lockstep with the first
    new-model `DETECT` trailer.  Star6E only; Maruko returns `501` (no
    `apply_detect_reload`).
  - The host now verifies the loaded model's **real** input geometry (reported
    by the plugin via the new ABI-2 `model_dims()`) against the VPE port1 tap
    it created, and refuses a mismatch — `net_width`/`net_height` are config,
    not evidence of what a `.img` expects.  Because `model_path` is live but
    the dims are restart-scope, pointing `model_path` at a different-geometry
    model used to be accepted silently and left an "active" detector that
    never detected (the backend rejects every frame and `process()` errors are
    not logged).  A refused swap logs both geometries and the exact
    `netWidth`/`netHeight` to set, leaves detection off, and releases the
    port1 claim (`runtime.vpe_taps.port1` reads `null`); the stream is
    unaffected.  Note `/set` still returns `200` — the reload is serviced
    asynchronously on the pipeline thread, so the stored value is accepted
    even when the model is then rejected; check `runtime.vpe_taps` or the log
    for the outcome.
  - `detect.net_width` / `detect.net_height` are now settable as
    `MUT_RESTART` (a tap-geometry change needs the VPE port recreated).
    Both must be `0` (default) or a multiple of 32 (`>=64`).
  - `detect.confThresh` / `nmsIou` accept `[0, 1)` (0 = plugin default);
    `netWidth` / `netHeight` accept `0` or a `>=64` multiple of 32.
- `0.57.0` (additive — new config field + new response fields; numbered on an earlier fork line and unrelated to the current numbering).  **All of it
  removed again in `0.19.0`; kept here so a reader of an older device can
  still decode what it sees.**
  - Added `outgoing.shm_throttle` (boolean, default `true`, `MUT_LIVE`,
    alias `outgoing.shmThrottle`).  Enables the `frame-shm://` ring-fill
    bitrate clamp; inert on every other transport.  Both backends.
  - `GET /api/v1/transport/status` gains `throttlePermille` and
    `effectiveBitrateKbps` on the `frame-shm` branch only.
  - The clamp never writes `video0.bitrate`, so `GET /api/v1/config` and
    every `set` response are unaffected by it.  Read the effective rate
    from `transport/status`, not from the config.
  - Sidecar `TRANSPORT_INFO` trailer: `_pad[2]` became
    `throttle_permille` (u16, network order).  Trailer stays 16 bytes and
    later trailers keep their offsets; `0` means "not reported".
- `0.46.0` (additive — new config fields; numbered on an earlier fork line and unrelated to the 0.46.0 at the top of this log):
  - Added `isp.gain_min` (min sensor gain floor) and `isp.shutter_min_us`
    (min exposure floor, µs) to the config schema.  Both default `0` =
    "use the ISP bin's calibrated floor" (no override), symmetric with the
    existing `isp.gain_max` / `isp.shutter_max_us` ceilings.  The
    supervisory cus3a thread writes them into `minSensorGain` /
    `minShutterUs` of the ISP exposure limit; each floor is clamped to not
    exceed its ceiling, and `isp.shutter_rule_180` (min==max pin) overrides
    a manual `shutter_min`.  `MUT_LIVE`, both backends.
  - Added `isp.gainMin` / `isp.shutterMinUs` camelCase aliases.
- `0.12.1` (additive — new config field):
  - Added `isp.shutter_rule_180` (boolean, default `false`) to config
    schema.  When `true`, pins exposure to exactly 1/(2×fps) — sets
    `minShutterUs == maxShutterUs` in the ISP exposure limit so the AE
    shutter is locked while gain still auto-adjusts.  The supervisory
    cus3a thread continuously enforces the pin.  `MUT_RESTART`.  Both
    backends.
  - Added `isp.shutterRule180` camelCase alias (`isp.shutter_rule_180`).
- `0.12.0` (additive — new endpoints):
  - `GET /api/v1/attitude` — live fused attitude snapshot (Star6E only;
    `{"valid":false}` until `attitude.enabled` + `imu.enabled` are on).
  - `GET /api/v1/attitude/calibrate_level` — level-pose boresight
    calibration: averages the level-pose accel (ODR-independent sample
    window), solves and persists `attitude.trimRollDeg`/`trimPitchDeg`,
    returns them with `restartRequired:true`. 409 when the IMU is off or
    gravity is implausible; 501 on Maruko.
  - New `attitude.*` config section (0.39.1/0.40.0): `enabled`,
    `axisFwd`, `axisDown`, `trimRollDeg`, `trimPitchDeg`, `mountDeg`,
    `invertRoll`, `invertPitch` — all restart-required.
- `0.11.0` (breaking — field removed):
  - Removed `video0.frameLost` (and its `frame_lost` canonical / alias). The
    SDK VENC frame-lost strategy it drove is gone: on Star6E (i6e) it never
    fired as a bandwidth throttle — device tests showed a threshold set to ⅛ of
    the CBR target dropped zero frames — and the `pskip` variant returns
    `E_MI_ERR_NOT_SUPPORT`.  It only ever acted as an I-frame overshoot guard
    that the CBR rate controller already covers.  Bandwidth backpressure is
    driven by `video0.bitrate` (smooth) and `video0.fps` (temporal); a client
    that still sends `video0.frameLost`/`frameLostMode`/`frameLostThreshold`/
    `frameLostGap` now gets an unknown-field error instead of a silent accept.
- `0.10.1` (additive, no version bump):
  - Re-exposed `video0.stab_crop_pct` + `video0.stab_recenter_speed`
    (aliases `stabCropPct`/`stabRecenterSpeed`, both `restart_required`) as
    advanced overrides of the `stab` preset.  Read after preset expansion so
    `framing=stab` alone keeps 80/180; explicit values win.  `0`/`0` =
    stick-to-patch (demo).  Inert under `off`/`zoom-*`.
  - `video0.framing` gained `zoom-3x` (1080p → 640×352) and `zoom-4x`
    (480×256) digital-zoom presets.  Additive enum extension; existing
    values unchanged.  Approach-C still shrinks crop+output 1:1, so the
    deep crops are not bound by the SCL ~2× upscale ceiling.
  - `video0.framing` stabilization collapsed to a single `stab` preset
    (was the never-shipped `low`/`medium`/`high`).  Those names are now
    unknown values that fall back to `off` on load; `SET` accepts `stab`.
    There is no settable `zoom_pct`/`zoomPct` — the preset is the only knob.
  - `GET /api/v1/dual/status` always returns `200` now.  When dual VENC
    is not active the body is `{"ok":true,"data":{"active":false}}`
    instead of the previous `404` + `not_active` error envelope.
    `/dual/set` and `/dual/idr` keep the `404` + `not_active` semantics
    — those are write endpoints that need a live ch1 to operate on.
  - Maruko: `/api/v1/dual/{status,idr}` now actually reflect the live
    dual VENC state.  Before this version Maruko started chn 1 when
    `record.mode = "dual"` or `"dual-stream"` but never registered the
    handle with the HTTP API, so all three endpoints returned `404`
    even when dual was running.  Star6E behaviour unchanged.
  - `/api/v1/dual/set` returns `501` on Maruko (was: silent 404).
    Star6E behaviour unchanged.  See "Backend Support Matrix".
- `0.10.0`:
  - Added digital zoom fields: `video0.zoom_pct` (`zoomPct` alias,
    restart-required) plus live pan fields `video0.zoom_x` / `video0.zoom_y`
    (`zoomX` / `zoomY` aliases).
  - Added validation for zoom API writes: `zoom_pct` must be `0.0` or
    `[0.25, 1.0]`; `zoom_x/y` must be finite values in `[0.0, 1.0]`.
  - Updated WebUI-facing field metadata examples for intra refresh and zoom.
  - Corrected the persistence note: accepted `/api/v1/set` writes have been
    persisted since v0.7.8.
- `0.8.4`:
  - `GET /api/v1/record/status` now reflects daemon-config-driven recording
    on Maruko (mirror/dual): previously the response was zero-fill
    (`active:false`, all counters 0) even when a TS file was being written.
    The Maruko runtime now registers a status callback against the same
    `Star6eTsRecorderState` the recorder uses.  No schema change.
  - `GET /api/v1/ae` on Maruko now includes `runtime.active_precrop`,
    matching Star6E.  The precrop was already being reported via
    `/api/v1/config`; only the AE response was missing it.
  - **Internal** (no API surface change): the `/api/v1/record/start|stop`
    501 gate now keys off an explicit
    `venc_api_set_record_http_control_supported(true)` opt-in instead of
    the status-callback presence.  This decoupling is what allowed Maruko
    to add status visibility without accidentally re-enabling the
    HTTP-driven control endpoints (which it still doesn't consume).
- `0.8.3`:
  - Added `GET /api/v1/audio/status` — live observability for the audio
    capture/encode pipeline (lib loaded, capture running, codec, rate,
    channels, Opus encoder available).  Available on both backends; returns
    `501` when the backend has no audio observability hook.
  - `GET /api/v1/record/start` and `GET /api/v1/record/stop` now return
    `501 not_implemented` on backends without a runtime record poll
    (currently only Maruko).  Previously the requests appeared to succeed
    with `{"ok":true}` but did nothing.  Star6E behaviour is unchanged.
  - Documented three pre-existing routes that had landed in code without
    contract entries: `GET /api/v1/modes` (sensor pad/mode introspection),
    `GET /api/v1/transport/status` (output transport observability), and
    `GET /api/v1/idr/stats` (per-channel IDR rate-limit counters).  No
    behavioural change.
  - Added a Backend Support Matrix table covering Star6E vs Maruko
    divergence post-Phase-5 (audio), Phase-6 (recording), Phase-7 (dual
    VENC), and Phase-9 (`isp.aeMode`).
  - In-binary `/api/v1/version` now reports `contract_version=0.8.3`
    (previously the constant was stuck at `0.3.0` while the doc moved
    forward to `0.8.2`).
- `0.8.2`:
  - `outgoing.max_payload_size` is now `MUT_LIVE` (was `MUT_RESTART`) and
    can be batched with other live fields in a single `/api/v1/set` call,
    e.g. `?video0.bitrate=8000&outgoing.maxPayloadSize=4000`.
  - Validation range tightened to `[576, 4000]` (boot will refuse a config
    outside that range).
  - SHM ring slot is sized at startup to fit the validated ceiling
    (4000 + 12 RTP header = 4012 bytes per slot, 8-byte aligned), so
    `shm://` accepts the full live range with no restart-to-grow caveat,
    matching `udp://` and `unix://` behavior. Costs ~1.3 MiB extra SHM
    per ring.
- `0.6.3`:
  - Added `GET /api/v1/recordings` — list files with size/mtime plus
    `free_bytes` / `total_bytes` for the configured `record.dir`.
  - Added `GET /api/v1/recordings/download?file=<name>` — stream a
    recording as an attachment download.
  - Added `GET /api/v1/recordings/delete?file=<name>` — delete a file;
    refuses the currently-active recording with `409 record_active`.
  - New error code `record_active` (409) for actions blocked while
    recording.
  - Browser UI for the above endpoints lives in the `Recordings` tab on
    the dashboard at `/`; there is no separate HTML route.
- `0.6.2`:
  - Added `isp.keepAspect` (boolean, default `true`) to config schema.
    When `false`, VIF captures the full sensor area and VPE scales without
    aspect-ratio cropping (image is stretched if sensor and encode AR
    differ). `MUT_RESTART` — applied on SIGHUP / Save & Restart.
    Star6E only; Maruko reads but ignores the field until SCL crop port
    lands as a follow-up.
  - Added `isp.keepAspect` camelCase alias (`isp.keep_aspect`).
  - `GET /api/v1/config` response gains a `runtime` block with
    `active_precrop` ({x,y,w,h}) — the VIF crop currently programmed
    (includes any sensor overscan offsets).  Omitted when the pipeline
    has not started or after stop.  Available on both backends.
  - `GET /api/v1/ae` Star6E response includes `runtime.active_precrop`
    with the same rectangle.
- `0.5.0`:
  - Added `GET /api/v1/iq` — query all ISP IQ parameter values (46 params).
  - Added `GET /api/v1/iq/set?param=value` — set individual IQ parameters live.
  - Always enabled on Star6E (no config toggle needed — zero runtime overhead).
  - Params cover image quality, noise reduction, corrections, dynamic range,
    lens calibration, LUT enables, and ISP mode controls.
  - Star6E: 45/46 symbols resolved, Maruko returns 501.
- `0.4.0`:
  - Added `GET /api/v1/dual/status` — query secondary VENC channel state.
  - Added `GET /api/v1/dual/set?bitrate=N` — live ch1 bitrate change.
  - Added `GET /api/v1/dual/set?gop=N` — live ch1 GOP change (in seconds).
  - Added `GET /api/v1/dual/idr` — request IDR on secondary channel.
  - All dual endpoints return 404 when dual VENC is not active.
  - Config `record` section expanded: `mode` ("off"/"mirror"/"dual"/"dual-stream"),
    `bitrate`, `fps`, `gopSize` for ch1 config, `server` for dual-stream.
- `0.3.0`:
  - Added `GET /api/v1/record/start` — start SD card recording (optional `?dir=`).
  - Added `GET /api/v1/record/stop` — stop SD card recording.
  - Added `GET /api/v1/record/status` — query recording status (active, format, bytes, segments, stop_reason).
  - Config `record` section expanded: `format` ("hevc" or "ts"), `maxSeconds`, `maxMB`.
  - MPEG-TS muxer: HEVC video + PCM audio in power-loss safe container.
  - File rotation at IDR boundaries by time (default 300s) or size (default 500MB).
  - RTP streaming and recording operate concurrently.
- `0.2.3`:
  - Added `GET /api/v1/ae` for live AE diagnostics.
  - Added `GET /api/v1/awb` for live AWB diagnostics.
  - Added `GET /metrics/isp` for compact ISP metrics export.
  - Added Majestic-compatible `GET /api/v1/config.json` alias.
  - Added `GET /api/v1/fps/config` for configured FPS queries.
  - Added `GET /api/v1/fps/live` for live/applied FPS queries.
  - Added support for selected Majestic-style camelCase field aliases on
    `GET /api/v1/get` and `GET /api/v1/set`.
- `0.2.1`:
  - `outgoing.max_payload_size` now applies to RTP mode (was only used by compact mode).
    Default 850. Set to 0 to disable adaptive sizing.
- `0.2.0`:
  - Added `outgoing.enabled` (MUT_LIVE): enable/disable UDP output with FPS idle.
  - Added `outgoing.server` changed from MUT_RESTART to MUT_LIVE: live destination redirect.
  - Added `outgoing.streamMode` (MUT_RESTART): explicit stream mode selection.
  - Added `outgoing.connectedUdp` (MUT_RESTART): connected UDP error reporting.
  - IDR keyframe issued on output enable, destination change, and bitrate change.
  - Server URIs now accept `udp://`, `unix://`, and `shm://`.
- `0.1.3`:
  - Documented live FPS control behavior (hardware bind decimation, clamping, mode switching limitation).
  - `video0.fps` set via API now uses MI_SYS_BindChnPort2 rebind instead of /proc write.
  - Removed `isp.exposure` config field, capability, and Prometheus metric.
    Auto-cap to frame period (1/fps) is now the only exposure mode.
  - Changed `video0.size` default from `"1920x1080"` to `"auto"` (use sensor
    native resolution). Added `"auto"` preset to size parser.
  - Removed `"4MP"` size preset (sensor-specific, not a standard resolution).
- `0.1.2`:
  - Updated to reflect actual implemented API (was draft, now active).
  - All endpoints use GET method (BusyBox wget compatibility).
  - Documented query parameter format: `?field_name` for get, `?field_name=value` for set.
  - Added `/api/v1/restart` endpoint (replaces planned `POST /api/v1/actions/restart`).
  - Added `/request/idr` endpoint.
  - Removed unimplemented `PUT /api/v1/config` and `PATCH /api/v1/config` (future work).
  - Added curl examples for all endpoints.
  - Added SIGHUP reinit documentation.
  - Added safety notes (in-memory only, codec restriction).
- `0.1.1`:
  - Updated examples to use `video.capture_resolution` restart semantics.
- `0.1.0`:
  - Initial draft contract and endpoint definitions.


## CV610 IQ response shape (0.18.4)

`/api/v1/iq` on CV610 is a **second, structurally different form** from the
Star6E/Maruko one documented above.  A client written against that shape reads
`data["contrast"].value` and gets `undefined` on CV610 — branch on
`data._schema` being present, not on backend name.

```json
{"ok":true,"data":{
  "_schema":[{"name":"saturation","fields":[
      {"name":"manual.saturation","count":1,"min":0,"max":255,"domain":"manual"}]}],
  "saturation":{"ret":0,"fields":{"op_type":0,"manual.saturation":128}},
  "module_ctrl":{"ret":0,"bypass":{"drc":1,"dehaze":1}}}}
```

- Keyed by ISP **group**, not by parameter. Each group has `ret` (the MPI
  return, 0 on success) and `fields`, whose keys are dotted field names.
- No `value`, `enabled`, `op_type` or `available` at group level, and no
  `_diag` block.
- `_schema` describes the whole surface — name, element `count`, `min`/`max`,
  and `domain` (`direct` | `manual` | `auto`).  The WebUI renders from it, so
  the field table lives only in the backend.
- `domain` is load-bearing: writing a `manual.*` or `auto.*` field also selects
  that `op_type`, because a value in the other half is ignored by the ISP and
  an ignored write is indistinguishable from a broken setter.
- `module_ctrl` is read-only and reports which ISP blocks the hardware is
  bypassing.
- Values out of a field's declared range are **rejected**, not clamped, so the
  value echoed by `/api/v1/iq/set` is the value applied.
