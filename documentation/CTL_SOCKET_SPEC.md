# Control socket (`system.ctlSocket`): spec

<!-- version: 0.2.0 (draft, reviewed, awaiting approval) -->

Status: **Phase 1 spec, not implemented.** Target: `0.97.0`, opening the 0.97
series. This file is a plan. When the feature merges, the contract part
(§4, §5) moves into `HTTP_API_CONTRACT.md` and this file is deleted in the
same PR.

## 1. What and why

An optional Unix datagram socket that serves the JSON routes of the HTTP API
with the same handlers, the same field rules and the same JSON bodies. It is
for local programs that write to venc often, chiefly waybeam-now's `wbn_venc`
(a bitrate, payload size or FEC write each time the capacity statement moves).
The HTTP API stays, unchanged, and remains the only way to reach venc off the
camera.

What it fixes in today's path, all read from `src/venc_httpd.c`:

1. **Slow readers stall writers.** One thread accepts, reads and answers every
   request in turn. `parse_request()` reads until the end of the headers with
   a 2 s timeout *per read* (`SO_RCVTIMEO`), so a client that connects and
   sends nothing holds the thread for 2 s, and one that trickles a byte
   every 2 s holds it until its ~10 KiB buffer fills. `wbn_venc`'s write
   waits behind it.
2. **Per-write cost.** Every write is a TCP connect, an HTTP request line and
   headers to parse, a response with headers, and a close.
3. **Open to the network.** The HTTP server binds every interface, with no
   authentication. A socket file is reachable only by local processes that
   the file mode admits.

What it does **not** fix, on purpose (see §3, D3): a request still waits for an
HTTP handler that is already running, because both transports share the one
dispatch lock. A recording download (`httpd_send_file`, no send timeout) or a
`snapshot.jpg` encode holds it today and will still hold it. If the bench
(§8) shows that this is the latency that matters, that is a follow-up, not
part of this change.

## 2. Configuration

| Field | File key | Type | Default | Mutability |
|---|---|---|---|---|
| `system.ctl_socket` | `system.ctlSocket` | string (path) | `""` (off) | restart |

- Empty: no socket, nothing changes. The default configs keep it empty.
- Suggested value: `/var/run/waybeam.ctl` (tmpfs on OpenIPC images).
- The path must be absolute and at most 107 bytes (`sun_path`). The field is
  stored as `char[VENC_CONFIG_STRING_MAX]` (256), not 108: string fields are
  stored with a truncating `snprintf`, so a 108-byte field would cut a long
  path before the check could see it. `/api/v1/set` refuses a bad path with
  `409 validation_failed`, through `validate_field_cfg()`. A bad value in the file is not refused at load (a failed load check stops
  venc: `venc_config_load()` returns -1 and `main` exits), so the field is
  not in the load-check list: venc starts, logs why the socket did not open,
  and runs without it. A
  craft must not lose video over a side channel (the 0.96.9 rule for audio).
- Supported on all three backends (it lives in the shared httpd). CV610's
  supported-field list in `venc_api.c` gains the entry.
- No WebUI control and no default-config line: it is an integrator's
  setting, written into the file by whoever installs the client, and an
  absent key is off.

## 3. Design decisions

**D1. Datagram, not stream or seqpacket.** One request, one reply, no
connection state. A single thread can serve every client and no client can
hold it: a connection-oriented socket would bring the slow-client problem
back into a single-threaded server. It also matches the ecosystem's existing
`unix://` video output and `wbn_venc`'s own sockets.

**D2. The HTTP path and query, as text; the HTTP body, as text.** No new
schema and no new field names: the request is exactly what follows the host
in today's URL, and the reply body is byte-for-byte what HTTP returns. Every
existing document, test and example applies. The cost being removed is
TCP, the headers and the shared thread's blocking reads, not text parsing.

**D3. One dispatch lock for both transports.** The control thread dispatches
under the same `g_dispatch_mu` as the HTTP thread. Every handler was written
for "at most one dispatch in flight" (the comment above `g_dispatch_mu`), and
`venc_httpd_pause()` drains by taking that lock. A second lock would need an
audit of every handler and backend callback for concurrency. With one lock,
the invariant holds and pause drains both transports with no new code.

**D4. Inside `venc_httpd.c`, not a new module.** The route table, `dispatch()`,
the pause gate and the response helpers are private to that file. The
control listener needs all four. Exporting them for a second file would
widen the httpd's interface for one caller. Expected size: about 200 lines.

**D5. Capture by sentinel fd, in one helper.** Handlers keep their signature
`(int client_fd, const HttpRequest *, void *)` and are not touched; every
handler uses its fd only through the `httpd_send_*` helpers (checked), and
every JSON reply goes through `httpd_send_json()` (`httpd_send_ok()` and
`httpd_send_error()` call it). So:
- the control thread passes a sentinel fd (`HTTPD_CTL_FD`, -2) to
  `dispatch()`;
- `httpd_send_json()` sees the sentinel and copies status and body into one
  static capture buffer; the first capture wins, a second returns -1;
- `write_socket_all()` returns -1 for any fd below 0, which stops every other
  helper (text, HTML, gzip HTML, binary, file) at its first write.

`send_response()` is not touched. The buffer needs no lock of its own: only
the control thread passes the sentinel. No thread-local storage is needed,
so the uClibc toolchain is not a concern.

**D6. JSON routes only, decided after dispatch.** If nothing was captured
when the handler returns, the reply is `415 not_json`. That covers (the dashboard, `snapshot.jpg`, recording downloads, the IQ
`.bin` export, `/metrics` text). This is one rule
in one place, with no route list to keep in step. The cost: a binary route
asked over the socket still runs its handler once (a JPEG encode for
`snapshot.jpg`), then gets 415.

**D7. GET only.** The one POST route (`/api/v1/iq/import`) takes a body of up
to 8 KiB; it stays HTTP-only. A request names no method; the control thread
fills `method = "GET"`.

**D8. Socket file: replace stale, never steal live.** At start, if something
exists at the path:
- not a socket: refuse to open the control socket and log why (venc itself
  still starts, like a failed `webPort` bind today);
- a socket: `connect()` to it. Refused (`ECONNREFUSED`) means stale, from a
  crash: unlink it. Accepted means another live program owns it: refuse and
  log, so a misconfigured path never deletes someone else's socket.

After `bind`, `chmod 0660`. At stop, unlink the path. No inode bookkeeping is
needed: a SIGHUP respawn's child waits for the old process to exit before it
execs (`venc_respawn.c`, the `kill(parent_pid, 0)` loop), so the old and new
images never hold the path at once, and `main.c` refuses a second instance.
The fd is `SOCK_CLOEXEC`.

**D9. Stopped by `venc_httpd_stop()`, by timeout and join.** The control
thread waits in `poll()` with a 200 ms timeout and re-checks the running
flag; `venc_httpd_stop()` clears it, joins the thread, closes the socket and
unlinks the path. There is no separate stop call, so the stop sites are not
touched. `poll()` and `recvfrom()` retry on `EINTR` (a SIGHUP can land
there). (The HTTP thread is detached at stop because `accept()` is not
reliably woken by `close()` on these kernels; `poll()` with a timeout
avoids that problem.) The join waits for a dispatch in flight, so stop is
called after `venc_httpd_pause()`, as every teardown site already does for
HTTP, and never from a handler.

**D10. The reply goes out before the lock is released.** The control thread
sends the captured reply (non-blocking, see §5) while it still holds
`g_dispatch_mu`. A `/api/v1/set` that restarts venc only requests the restart
(`venc_api_request_reinit()`); the runner's `venc_httpd_pause()` waits for
the lock, so the reply is already sent and is never lost.

## 4. Wire format

All text, ASCII, no terminator. One datagram per request and per reply.

### Request

```
[<id> SP] <path>[?<query>]
```

- `<path>[?<query>]` is what follows the host in the HTTP URL, percent-encoded
  the same way, e.g. `/api/v1/live/set?video0.bitrate=4000`.
- `<id>` is optional: 1 to 16 characters from `[A-Za-z0-9_-]`, then a single
  space. A request that starts with `/` has no id. The reply echoes the id,
  so a client can match replies when it has more than one request out, and
  can drop a late reply to a request it already gave up on. A malformed id
  gets `400` with no id.
- The path must fit `HttpRequest.path` (255 bytes) and the query
  `HttpRequest.query` (511 bytes). HTTP truncates longer ones silently; the
  socket refuses them. Too long, empty or malformed: `400 invalid_request`.
  The datagram is read into a buffer one byte larger than the largest valid
  request, so an oversize datagram is seen as such (`MSG_TRUNC`), not cut.

### Reply

```
[<id> SP] <status> SP <json>
```

- `<status>`: the three-digit HTTP status the handler returned, or one of the
  socket's own: 413, 415.
- `<json>`: the body HTTP would have returned, unchanged, including the
  standard `{"ok":...}` envelope.
- At most 64 KiB in total. A larger body is replaced by
  `413 {"ok":false,"error":{"code":"too_large","message":"reply exceeds 64 KiB; use HTTP"}}`.
  A client's receive buffer must hold 64 KiB plus the id prefix.

### Example

```
-> 17 /api/v1/live/set?video0.bitrate=4000
<- 17 200 {"ok":true,"data":{...}}

-> /api/v1/get?video0.bitrate
<- 200 {"ok":true,"data":{"field":"video0.bitrate","value":4000}}

-> /api/v1/snapshot.jpg
<- 415 {"ok":false,"error":{"code":"not_json","message":"route does not answer JSON; use HTTP"}}
```

## 5. Behaviour

- **Replies need a bound client.** A client gets a reply only if its socket
  has an address: a path, or Linux autobind (`bind()` with only
  `sun_family`). A request from an unbound socket is still executed, and its
  reply is dropped. This is datagram semantics and is documented, not
  prevented.
- **No blocking on clients.** Replies are sent with `MSG_DONTWAIT`. A client
  whose queue is full or that has gone loses its reply; the next request is
  served at once.
- **Pause.** While the httpd is paused (a pipeline reinit), requests are
  answered `503 paused`, as on HTTP.
- **Order.** Requests are served in arrival order, interleaved with HTTP
  requests through the dispatch lock. No request is retried.
- **Same rules.** `/api/v1/set` persists and may restart venc,
  `/api/v1/live/set` does not; the 409 and 501 cases are those of HTTP.
  A request that restarts venc gets its reply first (D10).

## 6. Changes by file

| File | Change |
|---|---|
| `include/venc_httpd.h` | `venc_httpd_ctl_start(const char *path)`; the wire format and pause behaviour in its comment; `venc_httpd_stop()`'s comment says it stops the socket too |
| `src/venc_httpd.c` | the control listener (D4), capture in `httpd_send_json()` and the fd guard in `write_socket_all()` (D5), request parse, reply format, 413/415, socket file handling (D8), poll loop, join from `venc_httpd_stop()` (D9) |
| `include/venc_config.h`, `src/venc_config.c` | `system.ctl_socket` (`char[VENC_CONFIG_STRING_MAX]`, default `""`): load, and both renderers, `pp_field` and `config_to_cjson` (the second also feeds Star6E's rebuild compare) |
| `src/venc_api.c` | the `FIELD()` row (`MUT_RESTART`), the `system.ctlSocket` alias, path check in `validate_field_cfg()`, CV610 supported-field entry |
| `src/star6e_runtime.c`, `src/maruko_runtime.c`, `src/cv610_runtime.c` | call `venc_httpd_ctl_start()` after `venc_httpd_start()` when the field is set (stopping needs no change, D9) |
| `tools/venc_ctl.c`, `Makefile` | a small client (§7), built like `unix_dgram_consumer` |
| `tests/test_venc_api.c` | the tests in §7 |
| `documentation/HTTP_API_CONTRACT.md`, `include/venc_api.h` | a "Control socket transport" section (§4, §5); contract `0.50.0` → `0.51.0` (additive), in the doc and in `VENC_CONTRACT_VERSION` |
| `VERSION`, `HISTORY.md` | `0.97.0` |

Not in this PR: `wbn_venc` in waybeam-now gains `--venc unix:PATH` and then
uses the socket instead of HTTP, with no automatic fallback (the operator
picks one transport). That is a separate waybeam-now PR after this one
merges.

## 7. Tests and tools

**Host unit tests** in `tests/test_venc_api.c`, which already has the HTTP
harness and the real routes (`tests/test_venc_httpd.c` has no server, and its
route-overflow test fills the global route table). Also run by the ASan and
TSan runners, which check the two threads against the shared lock.

1. `/api/v1/get` and `/api/v1/live/set` over the socket answer the same status
   and body as over HTTP.
2. The id is echoed; no id gives a reply with no id; a malformed id gives
   `400` with no id.
3. Unknown path: `404`. Too-long path or query, oversize datagram: `400`.
4. Non-JSON routes: `GET /` (gzip HTML) and `/metrics/isp` with a stub
   callback (text) answer `415`.
5. A test route with a reply over 64 KiB: `413`.
6. Paused: `503 paused`; resumed: served again.
7. A `/api/v1/live/set` from an unbound client takes effect (read back by a
   bound client).
8. At the path: a stale socket is replaced; a live socket (another bound
   datagram socket) and a regular file make `venc_httpd_ctl_start()` fail and
   are left alone; `venc_httpd_stop()` removes the path.
9. HTTP and socket requests in parallel from two threads (TSan).

**`tools/venc_ctl`**: the reference client and the bench instrument.

```
venc_ctl [--socket PATH] /api/v1/get?video0.bitrate      # one request, print the reply
venc_ctl --bench N [--socket PATH] [--http HOST:PORT] PATH_QUERY
                                                         # N round trips each way; p50/p99/max
```

## 8. Bench: what must be shown before anyone quotes a gain

On a CV610 camera, `/api/v1/live/set?video0.bitrate=<alternating>` round
trips, 1000 each, over HTTP (127.0.0.1) and over the socket, all from
`venc_ctl --bench`. Report p50, p99 and max for both transports in each cell,
from the raw per-request lines, not a summary.

| Cell | Load beside the writer |
|---|---|
| C1 | none |
| C2 | the dashboard open in a browser (its normal polling) |
| C3 | a client that connects to port 80 every 2 s and sends nothing |
| C4 | `snapshot.jpg` fetched in a loop |

Expected: C1 a small gain (no TCP, no headers); C3 the large one (HTTP waits up
to 2 s, the socket does not); C4 no gain on either (D3: both wait for the
running JPEG handler). C4 is the counterpart to quote beside any C3 number.

Kill line: if the socket's p99 in C2 and C3 is not at least 5x lower than
HTTP's, and C1 is under 1 ms apart, the feature is not worth its 200 lines.
The operator then decides whether to merge.

## 9. Risks and open questions

1. **Reply size.** `/api/v1/config` and `/api/v1/capabilities` must fit
   in 64 KiB. Measure both on all three backends in the unit tests (host build
   of the real handlers via the test runner), and record the sizes here. If
   either is close, raise the cap; the socket's send buffer is sized to
   match.
2. **Download holds the lock.** A recording download over HTTP holds
   `g_dispatch_mu` until the transfer ends, with no send timeout, and blocks
   both transports. Pre-existing, out of scope (D3); the bench's C4 shows the
   kind of wait it causes. Open question for later: stream files outside the
   dispatch lock.
3. **File mode.** `0660`, group root. If `wbn_venc` ever runs as non-root,
   the operator sets the group; venc does not chown.
4. **Abstract-namespace names** (`@name`) are not supported: no file mode,
   so no access control. Could be added later if a read-only root ever
   needs it.
5. **Should `GET /api/v1/version` report the socket path?** Proposed: no;
   `/api/v1/get?system.ctl_socket` already does.
