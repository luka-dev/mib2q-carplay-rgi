# Temporary phone receiver

[http.c](http.c) serves the unchanged [phone page](../tools/update_manager/web/phone.html).
The owner calls [http_open](http.h) after a local transfer or history request. It loads
only the five named assets (up to 64 KiB each) from a trusted local directory, then
binds a new ephemeral port on the supplied RFC 1918 IPv4 address or `127.0.0.1`.
Opening fails for missing assets, aliases at the file leaf or invalid credentials.
Use fresh random credentials on each open. The receiver makes no outbound requests,
logs no headers and has no control or installation route.

| Phone action | Required state and result |
| --- | --- |
| `GET /`, `/phone.html`, `/phone.js`, `/messages.js`, `/ui.js`, `/style.css` | Fixed contents, no directory browsing |
| `POST /api/pair` | JSON with a six-digit PIN or 32-hex invitation in `code`. One admission, five failed attempts. Returns the PIN for comparison and a 64-hex session token |
| `GET /api/state` | Same peer IPv4 and `X-Session`. The user must confirm on the local screen through `http_approve` before the ready response can contain history. Samples are disabled |
| `POST /api/upload` | Approved, writable session and matching peer and token. One binary stream, 1 byte to 16 MiB. No filename or path |
| `POST /api/cancel` | Same peer and token with an empty JSON object. Ends the session even during reception |

Every request uses HTTP/1.1 with the exact numeric Host and port. Origin is required
on POST and must match whenever present. No CORS, transfer encodings, Expect,
compression, repeated framing or authorization fields, or connection reuse.
Headers are capped at 8 KiB. POST needs a decimal Content-Length. JSON bodies
are limited to 1024 bytes and the two literal shapes used by the page. History
is a trusted JSON array up to 64 KiB supplied by the local caller. The version
uses up to 128 printable ASCII characters excluding double quote and backslash.

Call `http_poll` on one thread with monotonic milliseconds starting immediately
after open. Ignore SIGPIPE in the host process. The listener and up to eight
peers are nonblocking. Each poll can write up to 64 KiB of upload data.
The session lasts at most five minutes. Headers, small requests, replies and idle
connections have an eight-second limit, and the upload has a 90-second deadline.
A broken upload closes the temporary descriptor immediately. For one second the
phone may still post an authenticated cancellation after aborting its XHR. A new
upload requires a fresh session.

The caller supplies an empty private descriptor, retains a duplicate and owns
cleanup of that duplicate on all paths. Regular file writes and fsync run
synchronously and can delay the poll loop. After exact length, fsync, size check
and close, the receiver queues the complete success reply before returning
`HTTP_RECEIVED`. That result only means the transport accepted the data. A late
connection failure can still leave the phone uncertain. Rewind the duplicate
and verify the package separately. Call `http_close` on all terminal results,
local cancellation, sleep or a lost safety observation.

Plain HTTP provides no confidentiality or server authentication. Use inert data
on an isolated trusted bench. Local pairing and address checks cannot protect
against an active network peer. The [wireless PF rules](../docs/wireless-carplay/FIREWALL.md)
may block the ephemeral port. This code leaves them unchanged. Validate reachability,
filesystem latency and availability, memory, process isolation and coexistence
with CarPlay on a separate bench before any device trial.

## Host verification

From the repository root, with local loopback sockets available, run

```sh
out="$(mktemp -d)"
cc -std=c99 -O2 -Wall -Wextra -Werror -pedantic update/http.c update/test_http.c -o "$out/test_http"
"$out/test_http" tools/update_manager/web
```

For the sanitizer pass replace `-O2` with
`-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all`.
The test uses the real assets and loopback TCP, private host files, a synthetic clock
and explicit local approval. It checks the full 16 MiB payload byte for byte,
competing peers, malformed requests, write and size errors, cancellation and expiry.
It does not run Safari, QNX or a vehicle.
