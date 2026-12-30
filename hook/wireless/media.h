#ifndef CARPLAY_WIRELESS_MEDIA_H
#define CARPLAY_WIRELESS_MEDIA_H
#include "pairing.h"
#include "../framework/hook_framework.h"
int cp_media_enabled(void);
int cp_media_available(void);
struct cp_media_audio_info {
    uint64_t format;
    unsigned latency_ms;
    int is_alt;
    int is_main_high;
    int is_speech;       /* main stream set up with audioType=speechRecognition (Siri) */
};
/* Atomic snapshot of the active (non-retired) wireless audio stream owning jitter. */
int cp_media_audio_lookup(void *jitter, struct cp_media_audio_info *out);
#ifdef CARPLAY_WIRELESS_ALT
int cp_media_alt_available(void);
int cp_media_alt_claim(void *session, uint64_t connection_id, uint8_t key[32]);
#endif
int cp_media_normalize_setup(void *message);
int cp_media_prepare(void *owner, void *session, void *request, cp_pair_connection *pair);
void cp_media_setup_response(hook_setup_ctx_t *setup);
void cp_media_teardown_request(void *session,void *request,int reason);
void cp_media_teardown(void *session, void *request, int reason);
/* Per phase: writing the request, then waiting for its response. */
#define CP_EVENTS_RECOVERY_MS UINT64_C(10000)
struct cp_events_stall_info {
    int fd;
    int write_done;
    uint32_t seq;
    uint32_t tx_eagain;
    uint32_t rx_eagain;
    uint32_t completed;
    uint64_t age_ms;
    uint64_t write_ms;
    char kind[40];
};
int cp_media_shutdown_screen(void *session);
int cp_media_shutdown_events(void *session);
void cp_media_evict_event_fd(int fd);
void cp_media_forget(void *owner);
int cp_media_event_read(int fd, void *message, int *result);
int cp_media_event_write(int fd, struct iovec **vectors, int *count, int *result);
void cp_media_events_check_stall(void);
int cp_media_events_take_recovery(void *session, uint64_t now_ms,
                                  struct cp_events_stall_info *out);
#endif
