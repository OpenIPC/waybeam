#ifndef VENC_HTTPD_H
#define VENC_HTTPD_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum sizes for parsed HTTP requests */
#define HTTPD_MAX_METHOD    8
#define HTTPD_MAX_PATH      256
#define HTTPD_MAX_QUERY     512
#define HTTPD_MAX_BODY      8192
#define HTTPD_MAX_ROUTES    64

/* Parsed HTTP request passed to route handlers */
typedef struct {
	char method[HTTPD_MAX_METHOD];
	char path[HTTPD_MAX_PATH];
	char query[HTTPD_MAX_QUERY];
	char body[HTTPD_MAX_BODY];
	int body_len;
} HttpRequest;

/* Handler function signature.  Writes response to client_fd.
 * Return 0 on success (response already sent), -1 on error. */
typedef int (*httpd_handler_fn)(int client_fd, const HttpRequest *req, void *ctx);

/* Register a route.  method is "GET", "POST", "PATCH", etc.
 * path_prefix is matched as a prefix (e.g. "/api/v1/config").
 * ctx is passed through to the handler. */
int venc_httpd_route(const char *method, const char *path_prefix,
	httpd_handler_fn handler, void *ctx);

/* Start the HTTP server on the given port, on every interface.  Spawns a
 * listener thread.  Returns 0 on success, -1 on error. */
int venc_httpd_start(uint16_t port);

/* The same, on one IPv4 address (network byte order). */
int venc_httpd_start_on(uint32_t addr, uint16_t port);

/* Serve the JSON GET routes on a Unix datagram socket too (system.ctlSocket).
 * Request "[<id> ]<path>[?<query>]", reply "[<id> ]<status> <json>", one
 * datagram each; a route that does not answer JSON gets 415.  The wire format
 * is in documentation/HTTP_API_CONTRACT.md, "Control Socket Transport".
 *
 * Runs a thread that dispatches under the same lock as HTTP, so handlers never
 * run concurrently and venc_httpd_pause() covers both (503 while paused).
 * An empty path is off and returns 0.  Returns -1, with the reason logged, for
 * a bad path, a path in use or one that is not a socket; a stale socket is
 * replaced.  venc runs on without it. */
int venc_httpd_ctl_start(const char *path);

/* Stop the HTTP server: closes the socket and detaches the listener thread.
 * Stops the control socket first, joining its thread, so do not call this from
 * a route handler; pause first, or it waits for the handler in flight. */
void venc_httpd_stop(void);

/* Pause request dispatch.
 *
 * After this returns, any new request the worker accepts is answered
 * with 503 instead of being dispatched to a route handler.  The call
 * blocks until the in-flight handler (if any) finishes — so once it
 * returns, the caller may safely tear down state that route handlers
 * dereference (vendor SDK channels, control contexts, ring buffers).
 *
 * Pauses nest (see venc_httpd_resume).  Safe to call before
 * venc_httpd_start() or after venc_httpd_stop() — in either case the depth
 * is just raised with no worker contention.
 *
 * Lock ordering: do NOT call while holding any mutex that a route
 * handler might also acquire (e.g. g_cfg_mutex), since handlers take
 * their mutexes after passing the dispatch gate.  In practice, the
 * runner never holds those mutexes during teardown / reinit, so this
 * constraint is trivially satisfied. */
void venc_httpd_pause(void);

/* Undo one venc_httpd_pause().  Pauses nest: dispatch resumes once every
 * pause is undone, so code that pauses may run inside another pause (a
 * reinit holds one around the whole rebuild).  A resume with no pause is a
 * no-op. */
void venc_httpd_resume(void);

/* ── Response helpers ────────────────────────────────────────────────── */

/* Send a raw HTTP response with the given status code and JSON body string. */
int httpd_send_json(int client_fd, int status_code, const char *json_str);

/* Send a plain-text response body. */
int httpd_send_text(int client_fd, int status_code, const char *text_str);

/* Send an HTML response body. */
int httpd_send_html(int client_fd, int status_code, const char *html_str);

/* Send a pre-compressed gzip HTML response. */
int httpd_send_html_gz(int client_fd, int status_code,
	const void *gz_data, int gz_len);

/* Send a raw binary response with the caller-supplied Content-Type.
 * Use for JPEG snapshots and other in-memory binary payloads.
 * Returns 0 on success, -1 if headers or body failed to send. */
int httpd_send_binary(int client_fd, int status_code,
	const char *content_type, const void *data, int len);

/* Send a JSON success envelope: {"ok":true,"data":{...}} */
int httpd_send_ok(int client_fd, const char *data_json);

/* Send a JSON error envelope: {"ok":false,"error":{"code":"...","message":"..."}} */
int httpd_send_error(int client_fd, int status_code,
	const char *code, const char *message);

/* Extract a named parameter from req->query, URL-decoding the value
 * (percent-encoded octets and '+' → ' ').  Writes NUL-terminated value
 * into out (truncated if needed).  Returns 0 if the key was present,
 * -1 otherwise. */
int httpd_query_param(const HttpRequest *req, const char *key,
	char *out, size_t out_sz);

/* Stream a file as an HTTP response with the given content type.  When
 * download_name is non-NULL, adds a Content-Disposition attachment
 * header with the given filename.  Responds with 404 if the file does
 * not exist, 500 on open/read failure.  Returns 0 on success, -1 on
 * error (headers or body failed to send). */
int httpd_send_file(int client_fd, const char *path,
	const char *content_type, const char *download_name);

/* Parse Content-Length anchored at the start of a header line.  An
 * unanchored substring search would also match values like
 *   X-Foo: content-length: 9999
 * which is a request-smuggling vector.  headers_start points to the
 * first byte of the first header line.  headers_end points to the
 * byte just past the last header line's terminator (i.e. the first
 * byte of the trailing empty CRLF that delimits the body).  Returns
 * the parsed value, clamped to [0, HTTPD_MAX_BODY-1]; returns 0 if
 * no Content-Length header is present.  Exposed for unit testing. */
int httpd_parse_content_length(const char *headers_start,
	const char *headers_end);

#ifdef __cplusplus
}
#endif

#endif /* VENC_HTTPD_H */
