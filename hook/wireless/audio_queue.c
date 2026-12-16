/* Bounded AU reorder before decoding: predictive codecs must never be decoded
 * in UDP arrival order. Native QSA consumes the resulting S16 frame timeline. */
#include "audio_queue.h"
#include <stdlib.h>
#include <string.h>
#define AU_COUNT 192u /* ~4.46 s @ 44.1 kHz / ~4.09 s @ 48 kHz; fits uint8_t order[] */
#define RAMP_FRAMES 64u /* ~1.3 ms @ 48 kHz micro-fade on jitter silence */
#define SILENCE_LSB 4 /* ~-78.3 dBFS: absorbs AAC-LC/Opus dither and rounding tail */
#define OPUS_PLC_MAX_FRAMES 3u /* up to 60 ms of Opus PLC before silence fade-out */
/* Require ~2.1-2.2 s of distinct advancing late AUs before reset so the escape
 * hatch never fights the 2.0 s buffered hold and duplicate retransmits of one
 * stale timestamp can never anchor playout. */
#define CONSEC_LATE_RESET_LIMIT 96u
struct au { uint32_t timestamp; unsigned length; uint8_t data[CP_AUDIO_AU_MAX]; };
struct cp_audio_queue {
    cp_audio_codec *codec;
    cp_audio_geometry geometry;
    unsigned count, latency_ms, started, have_input, empty_frames, in_gap;
    unsigned fade_in, consec_late_drops, have_last_late, plc_frames;
    unsigned stutter_events, played_since_empty;
    unsigned had_nonzero;
    uint32_t last_late_ts, tail_silence_frames;
    struct cp_audio_queue_stats stats;
    int16_t last_sample[2];
    uint64_t deadline;
    uint32_t cursor, input_end;
    unsigned pcm_frames, pcm_offset;
    uint32_t pcm_stamp;
    int16_t pcm[CP_AUDIO_SAMPLES_MAX];
    struct au au[AU_COUNT];
    /* A permutation of all slots: [0,count) is timestamp ordered, the
     * remainder is free. Moving one-byte indices never relocates AU data. */
    uint8_t order[AU_COUNT];
};
static int32_t distance(uint32_t a,uint32_t b) { return (int32_t)(a-b); }
cp_audio_queue *cp_audio_queue_create(uint64_t format,unsigned latency_ms)
{
    cp_audio_queue *q=calloc(1,sizeof(*q));
    if (!q || cp_audio_geometry_for(format,&q->geometry)) goto failed;
    q->codec=cp_audio_codec_create(format,0);
    if (!q->codec) goto failed;
    for (unsigned i=0;i<AU_COUNT;++i) q->order[i]=(uint8_t)i;
    /* Wireless MainHigh AAC-LC (type 102) arrives in bursts with audioLatencyMs=1000;
     * allow up to 1200 ms buffering (192 slots = ~4.46 s @ 44.1 kHz). */
    q->latency_ms=latency_ms>CP_AUDIO_QUEUE_MAX_LATENCY_MS?CP_AUDIO_QUEUE_MAX_LATENCY_MS:latency_ms;
    return q;
failed:
    cp_audio_queue_destroy(q); return NULL;
}
void cp_audio_queue_destroy(cp_audio_queue *q)
{ if (q) { cp_audio_codec_destroy(q->codec); free(q); } }
static void reset_state(cp_audio_queue *q)
{
    q->count=q->started=q->have_input=q->empty_frames=q->in_gap=q->pcm_frames=q->pcm_offset=0;
    q->fade_in=0; q->consec_late_drops=0; q->have_last_late=0; q->last_late_ts=0;
    q->plc_frames=0;
    q->stutter_events=0; q->played_since_empty=0;
    q->last_sample[0]=0; q->last_sample[1]=0;
    q->deadline=0;
    cp_audio_codec_reset(q->codec);
}
void cp_audio_queue_reset(cp_audio_queue *q)
{
    if (!q) return;
    reset_state(q);
    q->had_nonzero=0;
    q->tail_silence_frames=0;
}
void cp_audio_queue_get_stats(const cp_audio_queue *q, struct cp_audio_queue_stats *out)
{
    if (!out) return;
    if (!q) { memset(out, 0, sizeof(*out)); return; }
    *out = q->stats;
    if (q->geometry.rate) {
        uint64_t queued_frames = (uint64_t)q->count * (uint64_t)q->geometry.frames;
        if (!q->plc_frames && q->pcm_frames > q->pcm_offset)
            queued_frames += (uint64_t)(q->pcm_frames - q->pcm_offset);
        uint64_t qms = (queued_frames * 1000u) / q->geometry.rate;
        uint64_t tsms = ((uint64_t)q->tail_silence_frames * 1000u) / q->geometry.rate;
        out->queued_ms = qms > UINT32_MAX ? UINT32_MAX : (uint32_t)qms;
        out->tail_silence_ms = tsms > UINT32_MAX ? UINT32_MAX : (uint32_t)tsms;
        out->had_audio = q->had_nonzero ? 1u : 0u;
    } else {
        out->queued_ms = 0;
        out->tail_silence_ms = 0;
        out->had_audio = 0;
    }
}
static void pop(cp_audio_queue *q)
{
    uint8_t slot=q->order[0];
    --q->count;
    memmove(q->order,q->order+1,q->count);
    q->order[q->count]=slot;
}
int cp_audio_queue_put(cp_audio_queue *q,uint32_t timestamp,const void *au,
                       size_t length,uint64_t now)
{
    unsigned i;
    if (!q || !au || !length || length>CP_AUDIO_AU_MAX) return -1;
    if (q->started && distance(timestamp+q->geometry.frames,q->cursor)<=0) {
        if (!q->count && q->pcm_offset>=q->pcm_frames) {
            /* Only count strictly advancing late timestamps (never repeated
             * retransmits of one stale packet). */
            if (!q->have_last_late || distance(timestamp, q->last_late_ts) > 0) {
                q->have_last_late = 1;
                q->last_late_ts = timestamp;
                if (++q->consec_late_drops >= CONSEC_LATE_RESET_LIMIT) {
                    q->stats.resets++;
                    reset_state(q);
                    /* Fall through to accept this advancing AU as fresh anchor. */
                } else {
                    q->stats.late_drops++;
                    return 0;
                }
            } else {
                q->stats.late_drops++;
                return 0;
            }
        } else {
            q->stats.late_drops++;
            return 0;
        }
    }
    if (q->have_input && distance(timestamp+q->geometry.frames,q->input_end)<=0) {
        if (!q->started && !q->count && q->pcm_offset>=q->pcm_frames) {
            /* Zero-latency stream after underrun (started==0, have_input==1):
             * allow the same advancing-late escape hatch so a timestamp reset
             * never blackholes audio indefinitely while duplicates stay dropped. */
            if (!q->have_last_late || distance(timestamp, q->last_late_ts) > 0) {
                q->have_last_late = 1;
                q->last_late_ts = timestamp;
                if (++q->consec_late_drops >= CONSEC_LATE_RESET_LIMIT) {
                    q->stats.resets++;
                    reset_state(q);
                    /* Fall through to accept this advancing AU as fresh anchor. */
                } else {
                    q->stats.late_drops++;
                    return 0;
                }
            } else {
                q->stats.late_drops++;
                return 0;
            }
        } else {
            q->stats.late_drops++;
            return 0;
        }
    }
    q->consec_late_drops=0;
    q->have_last_late=0;
    for (i=0;i<q->count;++i) if (q->au[q->order[i]].timestamp==timestamp) return 0;
    /* Forward lead window scales with latency_ms (+2000 ms burst headroom) so
     * MainHigh audioLatencyMs=1000 bursts never wipe the queue at 2.0 s. */
    int32_t fwd_limit=(int32_t)(((uint64_t)q->geometry.rate*(uint64_t)(q->latency_ms+2000u))/1000u);
    int32_t lead=(q->started || q->have_input)?distance(timestamp,q->cursor):0;
    if (lead > 0) {
        uint32_t lead_ms=(uint32_t)(((uint64_t)(uint32_t)lead*1000u)/q->geometry.rate);
        if (lead_ms > q->stats.max_lead_ms) q->stats.max_lead_ms=lead_ms;
    }
    if (q->count==AU_COUNT || ((q->started || q->have_input) && lead>fwd_limit)) {
        q->stats.resets++;
        reset_state(q);
    }
    uint8_t slot=q->order[q->count];
    for (i=q->count;i && distance(timestamp,q->au[q->order[i-1]].timestamp)<0;--i)
        q->order[i]=q->order[i-1];
    q->order[i]=slot;
    q->au[slot].timestamp=timestamp; q->au[slot].length=(unsigned)length;
    memcpy(q->au[slot].data,au,length); ++q->count;
    if (!q->deadline) q->deadline=now+(uint64_t)q->latency_ms*1000000u+1;
    return 0;
}
static void emit_gap_silence(struct cp_audio_queue *q, int16_t *out,
                             unsigned n, unsigned channels)
{
    if (!q->in_gap) {
        q->in_gap = 1;
        q->stats.gap_events++;
    }
    q->stats.gap_frames += n;
    if (n && (q->last_sample[0] || q->last_sample[1])) {
        unsigned ramp = n < RAMP_FRAMES ? n : RAMP_FRAMES;
        for (unsigned f = 0; f < ramp; ++f) {
            int32_t scale = (int32_t)(ramp - 1u - f);
            for (unsigned c = 0; c < channels; ++c) {
                int32_t v = q->last_sample[c < 2u ? c : 0u];
                out[f * channels + c] = (int16_t)((v * scale) / (int32_t)ramp);
            }
        }
        q->last_sample[0] = 0;
        q->last_sample[1] = 0;
    }
    q->fade_in = RAMP_FRAMES;
}
static void add_tail_silence(struct cp_audio_queue *q, size_t frames)
{
    if (!q->had_nonzero || !frames) return;
    q->tail_silence_frames = frames >= (size_t)(UINT32_MAX - q->tail_silence_frames)
        ? UINT32_MAX
        : q->tail_silence_frames + (uint32_t)frames;
}
static void track_tail_silence(struct cp_audio_queue *q, const int16_t *buf,
                               size_t total_frames, unsigned channels)
{
    size_t trailing = 0, f = total_frames;
    while (f > 0) {
        size_t i = f - 1u;
        int audible = 0;
        for (unsigned c = 0; c < channels; ++c) {
            int32_t s = buf[i * channels + c];
            if (s < -SILENCE_LSB || s > SILENCE_LSB) { audible = 1; break; }
        }
        if (audible) break;
        ++trailing;
        --f;
    }
    if (f > 0) {
        q->had_nonzero = 1;
        q->tail_silence_frames = trailing > UINT32_MAX ? UINT32_MAX : (uint32_t)trailing;
    } else {
        add_tail_silence(q, total_frames);
    }
}
int cp_audio_queue_read(cp_audio_queue *q,int16_t *out,size_t samples,uint64_t now)
{
    int16_t *base;
    size_t total_frames, remaining;
    unsigned channels;
    if (!q || !out || samples>65536 || samples%q->geometry.channels) return -1;
    memset(out,0,samples*sizeof(*out));
    base=out;
    channels=q->geometry.channels; total_frames=remaining=samples/channels;
    if (!q->started) {
        if (!q->count || now<q->deadline) { add_tail_silence(q,total_frames); return 0; }
        q->cursor=q->au[q->order[0]].timestamp;
        q->started=1;
        q->empty_frames=0;
        q->in_gap=0;
    }
    while (remaining) {
        unsigned n;
        if (q->pcm_offset<q->pcm_frames) {
            int32_t gap=distance(q->pcm_stamp+q->pcm_offset,q->cursor);
            n=q->pcm_frames-q->pcm_offset;
            if(gap<0) {
                unsigned skip=0u-(uint32_t)gap;if(skip>n)skip=n;
                q->pcm_offset+=skip;continue;
            }
            if(gap>0) {
                n=(uint32_t)gap;if(n>remaining)n=(unsigned)remaining;
                emit_gap_silence(q,out,n,channels);
                q->cursor+=n;out+=n*channels;remaining-=n;continue;
            }
            if (!q->plc_frames) q->in_gap=0;
            if (n>remaining) n=(unsigned)remaining;
            memcpy(out,q->pcm+q->pcm_offset*channels,n*channels*sizeof(*out));
            if (q->fade_in) {
                unsigned ramp = n < q->fade_in ? n : q->fade_in;
                for (unsigned f = 0; f < ramp; ++f) {
                    unsigned pos = (RAMP_FRAMES - q->fade_in) + f + 1u;
                    for (unsigned c = 0; c < channels; ++c) {
                        int32_t v = out[f * channels + c];
                        out[f * channels + c] = (int16_t)((v * (int32_t)pos) / (int32_t)RAMP_FRAMES);
                    }
                }
                q->fade_in -= ramp;
            }
            if (n) {
                q->last_sample[0] = out[(n - 1u) * channels];
                q->last_sample[1] = channels > 1u ? out[(n - 1u) * channels + 1u] : out[(n - 1u) * channels];
            }
            q->pcm_offset+=n; q->cursor+=n;
            if (n && !q->plc_frames) {
                q->played_since_empty += n;
                if (q->played_since_empty >= 4u * q->geometry.rate)
                    q->stutter_events = 0;
            }
        } else if (!q->count) {
            /* A zero-latency queue has no jitter ride-out window; drop straight
             * back to rebuffer so the next AU re-locks cleanly. */
            if (!q->latency_ms) {
                q->started=0; q->deadline=0; q->empty_frames=0; q->in_gap=0;
                q->fade_in=0; q->last_sample[0]=0; q->last_sample[1]=0;
                q->stutter_events=0; q->played_since_empty=0;
                track_tail_silence(q,base,total_frames,channels);
                return 0;
            }
            /* Ride out transient Wi-Fi jitter with silence for this read rather
             * than stalling a full latency_ms rebuffer on a single late packet.
             * On full audio periods (>= RAMP_FRAMES), micro-ramp out/in over 64
             * frames (~1.3 ms) to avoid clicks; drop back to rebuffer after 2.0 s
             * of continuous emptiness OR if 3 separate underrun episodes occur
             * without 4 s of clean playback (escapes zero-cushion stutter loops). */
            if (!q->empty_frames) {
                q->stats.empty_events++;
                if (q->latency_ms >= CP_AUDIO_QUEUE_BUFFERED_MIN_MS) {
                    if (q->played_since_empty >= 4u * q->geometry.rate)
                        q->stutter_events = 1;
                    else
                        q->stutter_events++;
                    q->played_since_empty = 0;
                }
            }
            if (remaining && (q->last_sample[0] || q->last_sample[1])) {
                unsigned ramp = remaining < RAMP_FRAMES ? (unsigned)remaining : RAMP_FRAMES;
                for (unsigned f = 0; f < ramp; ++f) {
                    int32_t scale = (int32_t)(ramp - 1u - f);
                    for (unsigned c = 0; c < channels; ++c) {
                        int32_t v = q->last_sample[c < 2u ? c : 0u];
                        out[f * channels + c] = (int16_t)((v * scale) / (int32_t)ramp);
                    }
                }
                q->last_sample[0] = 0;
                q->last_sample[1] = 0;
            }
            q->fade_in = RAMP_FRAMES;
            q->plc_frames = 0;
            q->cursor+=(uint32_t)remaining;
            q->empty_frames+=(unsigned)remaining;
            /* Short-latency streams re-anchor after 200 ms; buffered MainHigh
             * (>= 250 ms) holds timeline up to 2.0 s across a single stall,
             * or re-anchors earlier once repeated underruns show 0 ms cushion. */
            unsigned empty_limit = q->latency_ms < CP_AUDIO_QUEUE_BUFFERED_MIN_MS ? (q->geometry.rate / 5u) : (2u * q->geometry.rate);
            if (q->empty_frames >= empty_limit ||
                (q->latency_ms >= CP_AUDIO_QUEUE_BUFFERED_MIN_MS && q->stutter_events >= 3u)) {
                q->stats.reanchors++;
                reset_state(q);
            }
            track_tail_silence(q,base,total_frames,channels);
            return 0;
        } else {
            struct au *a=&q->au[q->order[0]];
            int32_t ahead=distance(a->timestamp,q->cursor);
            unsigned frames=0;
            q->empty_frames=0;
            /* Never pop/decode a future AU while missing packets precede it:
             * advancing input_end early would reject RTCP retransmissions for
             * the remaining gap slots that still have time before playout.
             * For Opus voice/prompt streams (which have no RTCP retransmit),
             * conceal up to OPUS_PLC_MAX_FRAMES (60 ms) of whole lost packets
             * with Opus PLC instead of punching silence holes into speech,
             * while still advancing input_end by only one frame at a time. */
            if (ahead>0) {
                if (q->geometry.opus && q->have_input &&
                    (uint32_t)ahead >= q->geometry.frames &&
                    q->plc_frames < OPUS_PLC_MAX_FRAMES &&
                    !cp_audio_codec_conceal(q->codec, q->pcm,
                                            CP_AUDIO_SAMPLES_MAX, &frames) &&
                    frames == q->geometry.frames) {
                    if (!q->in_gap) {
                        q->in_gap = 1;
                        q->stats.gap_events++;
                    }
                    q->stats.gap_frames += frames;
                    q->plc_frames++;
                    q->pcm_stamp = q->cursor;
                    q->input_end = q->cursor + frames;
                    q->pcm_frames = frames;
                    q->pcm_offset = 0;
                    continue;
                }
                n=(uint32_t)ahead;if(n>remaining)n=(unsigned)remaining;
                emit_gap_silence(q,out,n,channels);
                q->cursor+=n;out+=n*channels;remaining-=n;continue;
            }
            /* Never feed a retransmitted/overlapping AU to a predictive
             * decoder after a later source timestamp. */
            if(q->have_input && distance(a->timestamp,q->input_end)<0) { pop(q);continue; }
            q->pcm_stamp=a->timestamp;
            q->have_input=1;q->input_end=a->timestamp+q->geometry.frames;
            int err=cp_audio_codec_decode(q->codec,a->data,a->length,q->pcm,
                                          CP_AUDIO_SAMPLES_MAX,&frames);
            pop(q);
            if(err || (frames && frames!=q->geometry.frames)) {
                q->plc_frames=0;
                cp_audio_codec_reset(q->codec);continue;
            }
            q->plc_frames=0;
            /* The native AAC canary suppresses the first priming AU. An
             * independent FFmpeg decode confirms the next output belongs
             * to the CURRENT AU, not to the suppressed predecessor. Keep
             * its own RTP timestamp; any missing interval stays silence. */
            q->pcm_frames=frames;q->pcm_offset=0;
            continue;
        }
        out+=n*channels; remaining-=n;
    }
    track_tail_silence(q,base,total_frames,channels);
    return 0;
}
