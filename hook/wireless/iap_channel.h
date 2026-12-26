/* Wi-Fi iAP2-over-CarPlay channel (AirPlay feature "iAPChannel", stream 130 +
 * iAPSendMessage). Relays raw iAP2 link bytes between iPhone and wireless-daemon
 * on 127.0.0.1:57344 so BT can be disabled during active 2.4 GHz CarPlay while
 * RGI, PASCD, VehicleStatus, NowPlaying and CoverArt continue over Wi-Fi. */
#ifndef CARPLAY_WIRELESS_IAP_CHANNEL_H
#define CARPLAY_WIRELESS_IAP_CHANNEL_H

#include "../framework/hook_framework.h"
#include <stddef.h>
#include <stdint.h>

#define CP_IAP_STREAM_TYPE      130
#define CP_IAP_DATASTREAM_UUID  "E9459FD0-BCAD-4C45-820F-1E72447EF2F2"
#define CP_IAP_PKG_HEADER       32u
#define CP_IAP_MSG_TYPE_COMM    UINT32_C(0x636f6d6d) /* 'comm' */
#ifndef CP_IAP_DAEMON_PORT
#define CP_IAP_DAEMON_PORT      57344u
#endif

/* Testable framing helpers (pure byte-buffer state machines, no CF/socket deps). */
typedef int (*cp_iap_open_fn)(const uint8_t key[32], const uint8_t nonce[8],
                              const void *aad, size_t aad_len,
                              const void *cipher, size_t length,
                              const uint8_t tag[16], void *plain);
typedef int (*cp_iap_deliver_fn)(const uint8_t *bytes, size_t length, void *ctx);

struct cp_iap_parser {
    uint8_t key[32];
    uint64_t read_ctr;
    uint8_t *cipher_buf;
    size_t cipher_len, cipher_cap;
    uint8_t *plain_buf;
    size_t plain_len, plain_cap;
    cp_iap_open_fn open_fn;
};

void cp_iap_parser_init(struct cp_iap_parser *p, const uint8_t key[32], cp_iap_open_fn open_fn);
void cp_iap_parser_free(struct cp_iap_parser *p);
/* Feed encrypted stream bytes from DataStream 130 TCP socket.
 * Invokes deliver() for every APTransportPackage with messageType == 'comm'.
 * Returns 0 on success, -1 on auth failure or malformed package. */
int cp_iap_parser_feed(struct cp_iap_parser *p, const uint8_t *data, size_t len,
                       cp_iap_deliver_fn deliver, void *ctx);

/* Integration hooks called by wireless_hook.c / media.c. */
int cp_iap_channel_stage(void *session, const uint8_t read_key[32], uint64_t seed);
void cp_iap_channel_clear_staged(void *session);
void cp_iap_channel_on_setup_response(hook_setup_ctx_t *setup);
void cp_iap_channel_on_record(void *session);
void cp_iap_channel_on_control(hook_control_ctx_t *control);
void cp_iap_channel_teardown(void *session, void *request);
void cp_iap_channel_shutdown(void);
int cp_iap_channel_is_negotiated(void *session);
void cp_iap_channel_set_tick_fn(void (*fn)(void));
void cp_iap_channel_set_async_http_fn(int (*fn)(void (*)(void *), void *));

#endif
