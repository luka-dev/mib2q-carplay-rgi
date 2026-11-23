#ifndef CARPLAY_WIRELESS_MAINHIGH_CONTROL_H
#define CARPLAY_WIRELESS_MAINHIGH_CONTROL_H

#include <stddef.h>
#include <stdint.h>

/* Production MainHigh (type 102) UDP RTCP control/clock/retransmission engine.
 * - PT 212 (0xD4): AirPlay Audio Sync -> validates & records NTP/RTP clock anchor
 *                  and learns peer RTCP address.
 * - PT 213 (0xD5): Bounded Retransmit Request emitted on small RTP sequence gaps
 *                  (1..8 packets, <=2 retries per seq, >=15ms spacing, zero DoS).
 * - PT 214 (0xD6): Retransmit Response -> authenticates encapsulated RTP packet
 *                  with stream read_key (ChaCha20-Poly1305) and delivers AU to
 *                  audio_queue via the registered receive callback.
 *
 * Concurrency: owns its own UDP socket and joinable control worker thread; never
 * takes media_rx_lock or media_tx_lock. Destroy joins thread and erases keys. */

#define CP_MH_RETX_MAX_COUNT    8u
#define CP_MH_RETX_MAX_RETRIES  2u
#define CP_MH_RETX_MIN_GAP_NS   UINT64_C(15000000)
#define CP_MH_RETX_SLOTS        16u
#define CP_MH_MAX_JUMP          64u

typedef struct cp_mainhigh_control cp_mainhigh_control;

typedef int (*cp_mh_open_fn)(const uint8_t key[32], const uint8_t nonce[8],
                             const void *aad, size_t aad_len,
                             const void *ct, size_t len,
                             const uint8_t tag[16], void *pt);

typedef int (*cp_mh_deliver_fn)(void *jitter, uint32_t timestamp,
                                const void *au, size_t length);

struct cp_mh_clock_sync {
    uint32_t rtp_minus_latency;
    uint64_t ntp_timestamp;
    uint32_t rtp_at_ntp;
    uint64_t local_monotonic_ns;
    uint32_t sync_packets;
    int valid;
};

struct cp_mh_stats {
    uint32_t sync_rx;
    uint32_t retx_req_tx;
    uint32_t retx_resp_rx;
    uint32_t retx_auth_fail;
    uint32_t malformed_rx;
};

cp_mainhigh_control *cp_mainhigh_control_create(
    uint64_t stream_generation,
    const uint8_t read_key[32],
    void *jitter,
    cp_mh_open_fn open_fn,
    cp_mh_deliver_fn deliver_fn);

void cp_mainhigh_control_destroy(cp_mainhigh_control *ctrl);
uint16_t cp_mainhigh_control_port(const cp_mainhigh_control *ctrl);

/* Notify the engine of an authenticated MainHigh RTP data packet sequence number.
 * Detects small sequence gaps and sends bounded PT 213 retransmit requests. */
void cp_mainhigh_control_on_rtp_seq(cp_mainhigh_control *ctrl, uint16_t seq, uint64_t now_ns);

/* Optional: inspect clock sync state & counters (thread-safe snapshot). */
void cp_mainhigh_control_snapshot(cp_mainhigh_control *ctrl,
                                  struct cp_mh_clock_sync *sync_out,
                                  struct cp_mh_stats *stats_out);

/* Deterministic packet processor exposed for host fuzzing/unit tests. */
int cp_mainhigh_control_handle_packet(cp_mainhigh_control *ctrl,
                                      const uint8_t *packet, size_t length,
                                      const void *peer_addr, size_t peer_len,
                                      uint64_t now_ns);

#endif
