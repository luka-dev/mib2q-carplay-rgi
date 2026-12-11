/*
 * media_route.h -- stock-main priority and buffered CarPlay route ownership.
 *
 * Stock type-100 releases the stock Media route after its QSA worker has
 * stopped.  If type-103 keeps the QSA handle alive, the hook must request the
 * route again, but only after that stock release has had time to be queued.
 * Keeping the decision pure makes the stock -> detached ownership edge
 * regression-testable without loading dio_manager on the host.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#ifndef MEDIA_ROUTE_H
#define MEDIA_ROUTE_H

#include <stdint.h>
#include <stddef.h>

#define SPA_MEDIA_ROUTE_REACQUIRE_DELAY_NS UINT64_C(50000000)
#define SPA_MEDIA_ROUTE_RETRY_DELAY_NS     UINT64_C(1000000000)
/* If iOS leaves a speech stream (audioType=4) un-torn-down across a subsequent
 * buffered media SETUP + SETRATE(rate=1) for longer than this grace window
 * while not actively recognizing mic input, let buffered media reclaim the MMI
 * route instead of deadlocking on Dialog System until disconnect. Alerts (2),
 * telephony (3), and active speech recognition are never preempted. */
#define SPA_MEDIA_ROUTE_SPEECH_GRACE_NS    UINT64_C(2500000000)

/* Stock owns the global main-audio route from BEFORE Prepare's type callback
 * until AFTER Stop's teardown callback. Track objects, not just the latest
 * audioType: an old media Stop must not unblock a newer phone/Siri Prepare.
 * All access, including the corresponding DIO callback, is serialized by the
 * dedicated routeLock, never a QSA I/O lock. Never hold it across Prepare/Stop (HMI wait and
 * worker joins re-enter the QSA interposers).
 *
 * Eight concurrent main objects exceeds the stock main-stream capacity. An
 * overflow disables hook route claims fail-closed for the process lifetime;
 * it never prevents stock telephony from proceeding. No heap or audio-thread
 * allocation, and no stale entry after an ordinary Stop. */
#define SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS 8u
typedef struct {
    const void *main_streams[SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS];
    int faulted;
    int hook_owned;
    uint64_t reacquire_after_ns;
    int main_types[SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS];
    int main_superseded[SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS];
    uint64_t epoch;
    uint64_t media_demand_since_ns;
    int speech_recognizing;
} spa_media_route_t;

static inline int spa_media_route_nonmedia(const spa_media_route_t *route)
{
    size_t i;
    if (route->faulted) return 1;
    for (i = 0; i < SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS; ++i)
        if (route->main_streams[i] && !route->main_superseded[i] &&
            route->main_types[i] != 1)
            return 1;
    return 0;
}

/* Stock get_audio_path @ 0x49398 routes both audioType 1 (media) and 2
 * (alert: iPhone alarm clock, timer, ringtone) to mpl5_dio_ent, while 3
 * (telephony) opens tel2_dio_phone and 4 (speechRecognition) opens
 * ann4_dio_voice.  Direct stock type-100 writes to mpl5_dio_ent must therefore
 * proceed for 1 and 2 (with 2 expanded as plain L/R without 5.1 upmix) and
 * abort only when a non-ent stream (3, 4, unknown 0) or overflow is active. */
static inline int spa_media_route_non_ent(const spa_media_route_t *route)
{
    size_t i;
    if (route->faulted) return 1;
    for (i = 0; i < SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS; ++i)
        if (route->main_streams[i] && !route->main_superseded[i] &&
            route->main_types[i] != 1 && route->main_types[i] != 2)
            return 1;
    return 0;
}

/* A response obtained across any route transition has ambiguous ownership,
 * even if a complete telephone call began AND ended during the stock query. */
static inline int spa_media_route_feedback_allowed(const spa_media_route_t *route,
                                                    uint64_t epoch, int nonmedia)
{
    return !nonmedia && !spa_media_route_nonmedia(route) && route->epoch == epoch;
}

static inline int spa_media_route_has_media(const spa_media_route_t *route)
{
    size_t i;
    for (i = 0; i < SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS; ++i)
        if (route->main_streams[i] && !route->main_superseded[i] &&
            route->main_types[i] == 1)
            return 1;
    return 0;
}

static inline int spa_media_route_has_speech_stream(const spa_media_route_t *route)
{
    size_t i;
    for (i = 0; i < SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS; ++i)
        if (route->main_streams[i] && route->main_types[i] == 4) return 1;
    return 0;
}

static inline int spa_media_route_blocked(const spa_media_route_t *route)
{
    size_t i;
    if (route->faulted) return 1;
    for (i = 0; i < SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS; ++i)
        if (route->main_streams[i] && !route->main_superseded[i]) return 1;
    return 0;
}

/* 1 = newly tracked, 0 = already tracked, -1 = fail-closed overflow. */
static inline int spa_media_route_stock_begin_type(spa_media_route_t *route,
                                               const void *stream, int audio_type)
{
    size_t i, empty = SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS;
    if (!stream) return 0;
    route->hook_owned = 0; /* transfer, NOT a global tornDown */
    route->reacquire_after_ns = 0;
    route->media_demand_since_ns = 0;
    if (audio_type != 4) route->speech_recognizing = 0;
    for (i = 0; i < SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS; ++i) {
        if (route->main_streams[i] == stream) {
            if (route->main_types[i] != audio_type || route->main_superseded[i])
                ++route->epoch;
            route->main_types[i] = audio_type;
            route->main_superseded[i] = 0;
            return 0;
        }
        if (!route->main_streams[i]) empty = i;
    }
    if (empty == SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS) {
        if (!route->faulted) ++route->epoch;
        route->faulted = 1;
        return -1;
    }
    route->main_streams[empty] = stream;
    route->main_types[empty] = audio_type;
    route->main_superseded[empty] = 0;
    ++route->epoch;
    return 1;
}

static inline int spa_media_route_stock_begin(spa_media_route_t *route,
                                               const void *stream)
{
    return spa_media_route_stock_begin_type(route, stream, 1);
}

static inline int spa_media_route_stock_end(spa_media_route_t *route,
                                             const void *stream,
                                             uint64_t now_ns)
{
    size_t i;
    if (!stream) return 0;
    for (i = 0; i < SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS; ++i) {
        int was_superseded;
        if (route->main_streams[i] != stream) continue;
        was_superseded = route->main_superseded[i];
        route->main_streams[i] = NULL;
        route->main_superseded[i] = 0;
        ++route->epoch;
        /* Stock AudioStreamStop invokes s_audioTornDownCallback(-1), clearing any
         * route the hook reclaimed while a stale speech stream stayed open. */
        if (was_superseded) route->hook_owned = 0;
        if (!spa_media_route_has_speech_stream(route)) {
            route->speech_recognizing = 0;
            route->media_demand_since_ns = 0;
        }
        if (!spa_media_route_blocked(route))
            route->reacquire_after_ns = now_ns + SPA_MEDIA_ROUTE_REACQUIRE_DELAY_NS;
        return 1;
    }
    return 0; /* repeated Stop cannot postpone resume or release a newer owner */
}

/* Supersede stale unclosed type-4 (speech) stream(s) when buffered media has
 * been playing + primed continuously beyond SPA_MEDIA_ROUTE_SPEECH_GRACE_NS
 * while speech is not recognizing. Returns 1 when at least one speech slot
 * was newly superseded so the hook can claim kAudioTypeMedia. */
static inline int spa_media_route_update_media_demand(spa_media_route_t *route,
                                                      int media_active,
                                                      uint64_t now_ns)
{
    size_t i;
    int has_active_speech = 0;

    if (!route || !media_active || route->faulted || route->speech_recognizing) {
        if (route) route->media_demand_since_ns = 0;
        return 0;
    }
    for (i = 0; i < SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS; ++i) {
        if (!route->main_streams[i] || route->main_superseded[i]) continue;
        if (route->main_types[i] == 4) {
            has_active_speech = 1;
        } else {
            /* Never preempt media (1), alert/ringtone (2), telephony (3), or unknown (0). */
            route->media_demand_since_ns = 0;
            return 0;
        }
    }
    if (!has_active_speech) {
        route->media_demand_since_ns = 0;
        return 0;
    }
    if (!now_ns) now_ns = 1;
    if (!route->media_demand_since_ns) {
        route->media_demand_since_ns = now_ns;
        return 0;
    }
    if (now_ns < route->media_demand_since_ns ||
        now_ns - route->media_demand_since_ns < SPA_MEDIA_ROUTE_SPEECH_GRACE_NS)
        return 0;
    for (i = 0; i < SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS; ++i) {
        if (route->main_streams[i] && !route->main_superseded[i] &&
            route->main_types[i] == 4)
            route->main_superseded[i] = 1;
    }
    route->hook_owned = 0;
    route->reacquire_after_ns = 0;
    route->media_demand_since_ns = 0;
    ++route->epoch;
    return 1;
}

/* Track modesChanged speech recognizing state; returns 1 when mic recognition
 * resumes on a previously superseded type-4 stream so MMI Dialog routes back. */
static inline int spa_media_route_set_speech_recognizing(spa_media_route_t *route,
                                                         int recognizing)
{
    size_t i;
    int restored = 0;

    if (!route) return 0;
    route->speech_recognizing = recognizing ? 1 : 0;
    if (!route->speech_recognizing) return 0;
    route->media_demand_since_ns = 0;
    if (route->faulted) return 0;
    for (i = 0; i < SPA_MEDIA_ROUTE_MAX_MAIN_STREAMS; ++i) {
        if (route->main_streams[i] && route->main_types[i] == 4 &&
            route->main_superseded[i]) {
            route->main_superseded[i] = 0;
            restored = 1;
        }
    }
    if (restored) {
        route->hook_owned = 0;
        route->reacquire_after_ns = 0;
        ++route->epoch;
    }
    return restored;
}

static inline int spa_media_route_can_request(const spa_media_route_t *route,
                                               uint64_t now_ns)
{
    return !spa_media_route_blocked(route) &&
           (!route->reacquire_after_ns ||
            (now_ns && now_ns >= route->reacquire_after_ns));
}

/* Called immediately before the global tornDown, under the SAME routeLock as
 * stock_begin. Clearing a flag and calling tornDown after unlocking is unsafe. */
static inline int spa_media_route_take_release(spa_media_route_t *route)
{
    int release = route->hook_owned && !spa_media_route_blocked(route);
    route->hook_owned = 0;
    return release;
}

/* pending is the renderer's PLAYING + primed snapshot, not receiver lifetime.
 * A paused receiver with queued PCM must pass zero here. */
static inline int spa_media_route_buffered_ready(const spa_media_route_t *route,
                                                   size_t pending,
                                                   size_t period,
                                                   uint64_t now_ns)
{
    return period && pending >= period && spa_media_route_can_request(route, now_ns);
}

/* Realtime (type-100) stereo upmix of one QSA period.  Only while the period
 * really comes from the realtime timeline (never inside a type-103 pause or
 * shortage), only 2 -> 6 or 2 -> 8 (height channels zero-padded), and only
 * while every tracked main object is media: a phone/Siri/alert owner anywhere
 * means plain L/R.  No tracked main object at all (before Prepare) is not
 * media either. */
static inline int spa_media_route_realtime_upmix_allowed(const spa_media_route_t *route,
                                                         int period_from_realtime,
                                                         unsigned source_channels,
                                                         unsigned output_channels,
                                                         int upmixer_ready)
{
    return upmixer_ready && period_from_realtime &&
           source_channels == 2u && (output_channels == 6u || output_channels == 8u) &&
           spa_media_route_has_media(route) && !spa_media_route_nonmedia(route);
}

#endif /* MEDIA_ROUTE_H */
