#ifndef MOD_UPDATE_HTTP_H
#define MOD_UPDATE_HTTP_H

#include <stddef.h>
#include <stdint.h>

struct http;
enum http_phase {
    HTTP_PAIRING, HTTP_APPROVE, HTTP_READY, HTTP_RECEIVING,
    HTTP_RECEIVED, HTTP_CANCELLED, HTTP_FAILED
};

/* One explicitly opened phone session, driven by one thread. Supply fresh
 * credentials on each open. Non-NULL history is a trusted JSON array and
 * makes the entire session read-only. All input strings are copied.
 * begin transfers an empty writable temporary fd to the receiver, or -1.
 * Retain a dup for subsequent verification and rewind it after receipt. */
struct http *http_open(const char *ip, const char *webdir, const char *pin,
                       const char *secret, const char *token, const char *version,
                       const char *history, int (*begin)(void *, size_t), void *context);
uint16_t http_port(const struct http *h);
/* Pass monotonic milliseconds, starting immediately after open. Ignore
 * SIGPIPE in the owning process. Close on every terminal result or local exit. */
int http_poll(struct http *h, uint64_t now_ms);
int http_approve(struct http *h);
/* Revalidate the snapshot before serving read-only history. */
void http_history_guard(struct http *h, int (*check)(void *));
size_t http_total(const struct http *h);
size_t http_received(const struct http *h);
void http_close(struct http *h);

#endif
