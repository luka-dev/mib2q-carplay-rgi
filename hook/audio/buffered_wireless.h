#ifndef SPA_BUFFERED_WIRELESS_H
#define SPA_BUFFERED_WIRELESS_H
#include <stdint.h>
/* The audio module owns the entire buffered103 contract and its shk.
 * Wireless supplies authenticated control admission, never a second decoder
 * or DataStream-key derivation for APAP. */
extern int spa_buffered_wireless_offer(void *session) __attribute__((weak));
extern int spa_buffered_wireless_validate(void *session,const void *descriptor) __attribute__((weak));
extern int64_t spa_audio_reported_output_latency_us(void) __attribute__((weak));
extern unsigned spa_audio_realtime_output_latency_ms(unsigned rate, unsigned channels) __attribute__((weak));
#endif
