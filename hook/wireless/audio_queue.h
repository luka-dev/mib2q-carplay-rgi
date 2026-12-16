#ifndef CP_WIRELESS_AUDIO_QUEUE_H
#define CP_WIRELESS_AUDIO_QUEUE_H
#include "audio_codec.h"
typedef struct cp_audio_queue cp_audio_queue;
#define CP_AUDIO_QUEUE_BUFFERED_MIN_MS 250u /* >=250 ms uses 2.0 s buffered ride-out */
#define CP_AUDIO_QUEUE_MAX_LATENCY_MS  1200u
struct cp_audio_queue_stats {
    uint32_t resets;
    uint32_t late_drops;
    uint32_t reanchors;
    uint32_t max_lead_ms;
    uint32_t gap_events;
    uint32_t gap_frames;
    uint32_t empty_events;
    /* Instantaneous payload sum of queued AUs plus remaining non-PLC PCM frames
     * (does not span timestamp gaps; may include 1 undecoded AAC priming AU;
     * truncated toward zero). */
    uint32_t queued_ms;
    /* Trailing emitted near-zero PCM (|sample| <= 4, ~-78.3 dBFS) since the last
     * audible frame in this segment (retained across internal re-anchors, cleared
     * by explicit cp_audio_queue_reset). */
    uint32_t tail_silence_ms;
    uint8_t had_audio;
};
cp_audio_queue *cp_audio_queue_create(uint64_t format, unsigned latency_ms);
void cp_audio_queue_destroy(cp_audio_queue *queue);
void cp_audio_queue_reset(cp_audio_queue *queue);
void cp_audio_queue_get_stats(const cp_audio_queue *queue, struct cp_audio_queue_stats *out);
/* Timestamps are in negotiated sample-rate units, time in monotonic ns.
 * Calls are serialized by the owning stream, never by an audio device lock. */
int cp_audio_queue_put(cp_audio_queue *queue, uint32_t timestamp,
                       const void *au, size_t length, uint64_t now_ns);
int cp_audio_queue_read(cp_audio_queue *queue, int16_t *pcm, size_t samples,
                        uint64_t now_ns);
#endif
