/*
 * audio_hook.c — CarPlay buffered APAC/AAC receive and fixed-width PCM rendering
 * for the MHI2Q six-channel DIO media rail. See audio_hook.h and
 * docs/audio/DISCRETE_5_1_ROUTING.md for the accepted vehicle path.
 *
 * The canonical AUDIO_SPATIAL policy advertises buffered APAC/5.1 index 65 plus
 * AAC-LC/stereo index 23. A changed inline APAP cookie selects the decoder;
 * decoded geometry/layout then selects either the measured native-5.1 reorder
 * or the optional stereo ambience/LFE renderer. The QSA, SAD, CSD and MOST
 * contracts remain fixed at PCM6/48 kHz/S16 for the session.
 *
 * The earlier realtime-format interposers and SPATIAL_* controls are retained as
 * migration/debug paths. The checked-in deployment uses AUDIO_SPATIAL=1; the
 * already vehicle-confirmed deva/mixer provisioning must be present before it is
 * armed.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#include "audio_hook.h"
#ifdef CARPLAY_CABIN_LAB
#include "../../tools/cabin-lab/pcm.h"
#endif
#include "apac_codec_loader.h"
#include "apap_crypto.h"
#include "buffered_wireless.h"
#include "apap_lifecycle.h"
#include "feedback_clock.h"
#include "scene_mask_worker.h"
#include "pcm_period.h"
#include "pcm_io.h"
#include "receiver_wait.h"
#include "soundcheck.h"
#include "spatial_downmix.h"
#include "stereo_upmix.h"
#include "native_height.h"
#include "media_route.h"
#include "rt_upmix_guard.h"
#include "media_transport.h"
#include "../framework/logging.h"
#include "../framework/state_trace.h"
#include "../framework/http210_seams.h"
#include "../media/media_nav_hook.h"

#include <dlfcn.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <sched.h>
#include <time.h>
#include <sys/asoundlib.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

/* MMI "CarPlay settings" controls delivered over CarplayBus (127.0.0.1:19810):
 *   - upmix=<0..2> (enum spa_upmix_level), CMD_UPMIX (replayed on connect + live)
 *   - spatial=<0|1> (1 = allow discrete 5.1 APAC/PCM, 0 = force 2.0 stereo), CMD_SPATIAL
 * On cold start before the first AirPlay /info or stream, wait briefly (<=300 ms,
 * at most once) for Java's connect-time replay so /info never races the bus. */
volatile int spa_upmix_level = SPA_UPMIX_LEVEL_INTENSE;
volatile int spa_spatial_enable = 1;
volatile int spa_height_20 = 1;
volatile int spa_height_51 = 0;
volatile int spa_height_bm_512 = -1;     /* -1 = env/default, 0 = off, 1 = on */
volatile int spa_centre_mgmt_51 = 1;
volatile int spa_centre_mgmt_512 = 1;
volatile int spa_trim_c_20 = 0;
volatile int spa_trim_r_20 = 0;
volatile int spa_trim_c_51 = 0;
volatile int spa_trim_r_51 = 0;
volatile int spa_trim_c_512 = 0;
volatile int spa_trim_r_512 = 0;

/* 20 ms linear slew at 48 kHz for click-free live trim and HBM toggles. */
#define SPA_TRIM_RAMP_FRAMES    960.0f
#define SPA_TRIM_STEP_PER_FRAME (1.0f / SPA_TRIM_RAMP_FRAMES)

static inline float spa_trim_db_to_gain(int db)
{
    static const float kLut[13] = {
        0.50118723f, 0.56234133f, 0.63095734f, 0.70794578f,
        0.79432823f, 0.89125094f, 1.00000000f, 1.12201845f,
        1.25892541f, 1.41253754f, 1.58489319f, 1.77827941f,
        1.99526231f
    };
    if (db < -6) db = -6;
    if (db > 6) db = 6;
    return kLut[db + 6];
}

static inline int32_t spa_scale_s32_sat(int32_t s, float g)
{
    double v = (double)s * (double)g;
    if (v >= 2147483647.0) return INT32_MAX;
    if (v <= -2147483648.0) return INT32_MIN;
    return (int32_t)v;
}

static pthread_mutex_t g_spa_fmt_lock = PTHREAD_MUTEX_INITIALIZER;
static void (*g_spa_fmt_cb)(uint8_t fmt) = NULL;
static uint8_t g_spa_fmt_last = SPA_BUS_FMT_NONE;

void spa_audio_format_set_notifier(void (*cb)(uint8_t fmt))
{
    pthread_mutex_lock(&g_spa_fmt_lock);
    g_spa_fmt_cb = cb;
    if (cb) cb(g_spa_fmt_last);
    pthread_mutex_unlock(&g_spa_fmt_lock);
}

static void spa_audio_format_notify(uint8_t fmt)
{
    pthread_mutex_lock(&g_spa_fmt_lock);
    if (g_spa_fmt_last == fmt) {
        pthread_mutex_unlock(&g_spa_fmt_lock);
        return;
    }
    g_spa_fmt_last = fmt;
    if (g_spa_fmt_cb) g_spa_fmt_cb(fmt);
    pthread_mutex_unlock(&g_spa_fmt_lock);
}

static pthread_mutex_t g_spa_settings_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_spa_settings_cond = PTHREAD_COND_INITIALIZER;
static int g_spa_settings_mask = 0;      /* bit 0 = upmix, bit 1 = spatial, bit 2 = audio_cfg */
static int g_spa_settings_timed_out = 0;

void spa_settings_mark_received(int bit)
{
    pthread_mutex_lock(&g_spa_settings_lock);
    __atomic_fetch_or(&g_spa_settings_mask, bit, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&g_spa_settings_cond);
    pthread_mutex_unlock(&g_spa_settings_lock);
}

static int spa_settings_wait(int need_mask, unsigned timeout_ms)
{
    int cur = __atomic_load_n(&g_spa_settings_mask, __ATOMIC_ACQUIRE);
    if ((cur & need_mask) == need_mask) return cur;

    pthread_mutex_lock(&g_spa_settings_lock);
    if ((__atomic_load_n(&g_spa_settings_mask, __ATOMIC_RELAXED) & need_mask) != need_mask &&
        !g_spa_settings_timed_out) {
        struct timespec ts;
        if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
            ts.tv_sec  += (time_t)(timeout_ms / 1000u);
            ts.tv_nsec += (long)((timeout_ms % 1000u) * 1000000u);
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            while ((__atomic_load_n(&g_spa_settings_mask, __ATOMIC_RELAXED) & need_mask) != need_mask) {
                int rc = pthread_cond_timedwait(&g_spa_settings_cond, &g_spa_settings_lock, &ts);
                if (rc == ETIMEDOUT) {
                    g_spa_settings_timed_out = 1;
                    break;
                }
                if (rc != 0 && rc != EINTR) break;
            }
        }
    }
    cur = __atomic_load_n(&g_spa_settings_mask, __ATOMIC_ACQUIRE);
    pthread_mutex_unlock(&g_spa_settings_lock);
    return cur;
}

/* Bitmask of loaded keys: bit 0 = upmix, bit 1 = spatial, bit 2 = audio_cfg. */
int spa_settings_reload(void)
{
    return spa_settings_wait(7, 300u);
}

int spa_upmix_level_reload(void)
{
    return (spa_settings_wait(1, 300u) & 1) != 0;
}

int spa_spatial_reload(void)
{
    return (spa_settings_wait(2, 300u) & 2) != 0;
}

DEFINE_LOG_MODULE(audio);

/* The probe files are diagnostic-only; none participates in negotiation,
 * decoding, timing, or rendering.  They follow the hook log: compiled out with it
 * in a trace build (ENABLE_LOGGING=0), and at runtime written only with
 * carplay_verbose (log_verbose()). */
#ifndef ENABLE_AUDIO_DIAGNOSTICS
#define ENABLE_AUDIO_DIAGNOSTICS ENABLE_LOGGING
#endif

/* ---- the format we emit ---------------------------------------------------------------------
 * Rate/depth are fixed by the hardware: every media device in deva is 48000-only, 16-bit on the wire
 * (measured on-unit, AUDIO.md §21a/§24). Only the channel count is variable, and 6 is the ceiling —
 * deva's `voices > 2` branch is hardcoded to 6 channels (§16).
 * Channel order = Apple canonical 5.1 (L R C LFE Ls Rs). CONFIRMED correct: deva's multichannel stream
 * map is 01 02 03 06 08 09 = FL FR FC LFE LB RB = exactly that (§16) — no reorder needed. */
#define SPA_SR        48000
#define SPA_BITS      16
#define SPA_CHANNELS  6

/* Vehicle runtime exposes one stereo-upmix switch.  ON always means the sole
 * production scene renderer; OFF is the exact safety bypass. */

/* ---- gating -------------------------------------------------------------------------------- */

enum {
    SPA_ATMOS_DOWNMIX = 1,
    SPA_ATMOS_DROP = 2,
    SPA_ATMOS_PASSTHROUGH = 3
};

typedef struct {
    int externalAmp;
    int rateUpgrades;              /* 24 kHz voice / 48 kHz nav: needs the patched deva */
    int realtimePCM;
    int buffered;
    int atmos;
    int atmosMode;
    int heightBassMgmt;            /* 5.1.2 <450 Hz height->L/R bass mgmt (8ch passthrough only) */
    enum spa_stereo_upmix_backend stereoUpmixBackend;
    int stereoLfeAssist;
    int realtimeUpmix;
    uint32_t stereoLfeGainQ15;     /* calibrated 11585 Q15 */
    uint32_t voiceGainQ13;         /* ann3/ann4 boost in Q13 (+5.0 dB = 14568) */
    uint32_t micGainQ13;           /* mic2_dio optional gain in Q13 (default 8192 = 0 dB) */
    spa_soundcheck_config_t soundCheck;
} spa_audio_config_t;

static spa_audio_config_t spa_audio_config_value;
static pthread_once_t spa_audio_config_once = PTHREAD_ONCE_INIT;

static int spa_parse_bool(const char *name, int *present)
{
    const char *value = getenv(name);

    *present = value != 0;
    if (!value || !value[0] || !strcasecmp(value, "0") ||
        !strcasecmp(value, "false") || !strcasecmp(value, "no") ||
        !strcasecmp(value, "off"))
        return 0;
    if (!strcasecmp(value, "1") || !strcasecmp(value, "true") ||
        !strcasecmp(value, "yes") || !strcasecmp(value, "on"))
        return 1;
    LOG_ERROR(LOG_MODULE,
              "audio config: invalid %s='%s'; expected 0/1/true/false; treating as false",
              name, value);
    return 0;
}

static uint32_t spa_parse_mic_gain_q13(void)
{
    const char *v = getenv(SPA_AUDIO_MIC_GAIN_DB_ENV);
    char *end = 0;
    double db;
    uint32_t q13;

    if (!v || !v[0]) return SPA_VOICE_GAIN_Q13_UNITY;
    db = strtod(v, &end);
    if (end == v || *end != '\0' || !isfinite(db)) {
        LOG_WARN(LOG_MODULE,
                 "audio config: invalid %s='%s'; keeping 0 dB mic bypass",
                 SPA_AUDIO_MIC_GAIN_DB_ENV, v);
        return SPA_VOICE_GAIN_Q13_UNITY;
    }
    if (db < -6.0) db = -6.0;
    if (db > 12.0) db = 12.0;
    if (db > -0.05 && db < 0.05) return SPA_VOICE_GAIN_Q13_UNITY;
    q13 = (uint32_t)floorf(8192.0f * expf((float)(db * 0.11512925464970229)) + 0.5f);
    if (!q13) q13 = SPA_VOICE_GAIN_Q13_UNITY;
    LOG_WARN(LOG_MODULE,
             "audio config: %s=%.1f dB (micGainQ13=%u, soft-knee above -2.5 dBFS)",
             SPA_AUDIO_MIC_GAIN_DB_ENV, db, (unsigned)q13);
    return q13;
}

static void spa_audio_config_init_once(void)
{
    const char *modeValue;
    int present;
    int spatial = spa_parse_bool(SPA_AUDIO_ENV, &present);
    int atmos = spa_parse_bool(SPA_AUDIO_ATMOS_ENV, &present);
    int externalAmp = spa_parse_bool(SPA_AUDIO_EXTERNAL_AMP_ENV, &present);
    int externalAmpPresent = present;
    int devaPatched = spa_parse_bool(SPA_AUDIO_DEVA_PATCHED_ENV, &present);
    int rateUpgrades = !present || devaPatched;

    memset(&spa_audio_config_value, 0, sizeof(spa_audio_config_value));
    spa_audio_config_value.rateUpgrades = rateUpgrades;
    if (!rateUpgrades)
        LOG_WARN(LOG_MODULE,
                 "audio config: %s=0 (deva-ctrl-qc.so is stock); keeping the stock "
                 "16 kHz voice and navigation formats", SPA_AUDIO_DEVA_PATCHED_ENV);
    spa_audio_config_value.atmosMode = SPA_ATMOS_DOWNMIX;
    spa_audio_config_value.externalAmp = externalAmp;
    spa_audio_config_value.voiceGainQ13 = SPA_VOICE_GAIN_Q13_UNITY;
    spa_audio_config_value.micGainQ13 = spa_parse_mic_gain_q13();
    spa_soundcheck_default_config(&spa_audio_config_value.soundCheck);
    if (!externalAmp) {
        /* Keep format/rate improvements, but do not alter internal-amp PCM.
         * This hardware veto also wins over old MMI settings or forced spatial
         * environment flags. Missing/invalid amplifier evidence is bypass --
         * but never a silent one: a startup script deployed without the
         * installer has no such line, and on a B&O car that turns off 5.1,
         * UpMix, SoundCheck and the voice boost at once. */
        if (!externalAmpPresent)
            LOG_WARN(LOG_MODULE,
                     "audio config: %s is not set (startup script not written by the "
                     "installer?); treating the amplifier as unknown -> no 5.1, UpMix, "
                     "SoundCheck or voice boost",
                     SPA_AUDIO_EXTERNAL_AMP_ENV);
        spa_audio_config_value.stereoUpmixBackend = SPA_STEREO_UPMIX_OFF;
        spa_audio_config_value.soundCheck.enabled = 0;
        return;
    }
    /* Stereo upmix (buffered type 103 and realtime type 100) is always armed on
     * the SCENE renderer; the user-facing MMI "CarPlay UpMix" menu controls
     * OFF bypass vs active upmix levels (CMD_UPMIX / CMD_AUDIO_CFG). */
    spa_audio_config_value.stereoUpmixBackend = SPA_STEREO_UPMIX_SCENE;
    spa_audio_config_value.stereoLfeAssist = 1;
    spa_audio_config_value.realtimeUpmix = 1;
    spa_audio_config_value.stereoLfeGainQ15 = SPA_STEREO_UPMIX_LFE_Q15_DEFAULT;
    spa_audio_config_value.voiceGainQ13 = SPA_VOICE_GAIN_Q13_DEFAULT;

    spa_audio_config_value.atmos = atmos;
    spa_audio_config_value.buffered = spatial || atmos;
    spa_audio_config_value.realtimePCM = spatial || atmos;

    modeValue = getenv(SPA_AUDIO_ATMOS_MODE_ENV);
    if (modeValue && modeValue[0]) {
        if (!strcasecmp(modeValue, "downmix"))
            spa_audio_config_value.atmosMode = SPA_ATMOS_DOWNMIX;
        else if (!strcasecmp(modeValue, "drop"))
            spa_audio_config_value.atmosMode = SPA_ATMOS_DROP;
        else if (!strcasecmp(modeValue, "passthrough"))
            spa_audio_config_value.atmosMode = SPA_ATMOS_PASSTHROUGH;
        else
            LOG_ERROR(LOG_MODULE,
                      "audio config: invalid %s='%s'; expected downmix/drop/passthrough; "
                      "using downmix",
                      SPA_AUDIO_ATMOS_MODE_ENV, modeValue);
    }

    /* Small-height bass management (<450 Hz LR4 from TopL/TopR into L/R) applies
     * only to upgraded 5.1.2 external amps in 8ch Atmos passthrough mode (stock
     * 5.1/internal amps stay completely untouched). Default ON, env overridable. */
    if (spa_audio_config_value.atmos &&
        spa_audio_config_value.atmosMode == SPA_ATMOS_PASSTHROUGH) {
        int hbm = spa_parse_bool(SPA_AUDIO_HEIGHT_BASS_MGMT_ENV, &present);
        spa_audio_config_value.heightBassMgmt = present ? hbm : 1;
    }
}

static const spa_audio_config_t *spa_audio_config(void)
{
    pthread_once(&spa_audio_config_once, spa_audio_config_init_once);
    return &spa_audio_config_value;
}

int spa_audio_external_amp(void)
{
    return spa_audio_config()->externalAmp;
}

static int spa_enabled(void)
{
    return spa_audio_config()->realtimePCM;
}

/* The advertised main-audio PCM bit and channel count are fixed: bit 44 =
 * PCM/48000/16/5.1 (iOS 27 descriptor table), six channels. */
static void spa_tune(unsigned *bit, unsigned *channels)
{
    *bit = SPA_DEFAULT_BIT;
    *channels = SPA_CHANNELS;
}

/*
 * The AirPlayAudioFormat bit for 5.1 PCM (PCM/48000/16/5.1), extracted statically from iOS 27
 * AirPlaySupport `_APAudioFormatCopyAudioFormatsToReadableString` (bit->string table) = bit 44.
 * Other useful bits from the same table: PCM/48000/32f/5.1 = 1<<47; PCM/48000/16/5.1.2 = 1<<38;
 * DDPLUS/48000/5.1 = 1<<50; DDPLUS/48000/9.1.6 = 1<<53. SPA_FMT_5_1 is defined in audio_hook.h.
 * Channel order = Apple canonical 5.1 (L R C LFE Ls Rs). CONFIRMED correct: deva's multichannel
 * stream map is 01 02 03 06 08 09 = FL FR FC LFE LB RB = exactly that (AUDIO.md §16) — no reorder.
 * Note also (§16): deva's `voices > 2` branch is hardcoded to 6 channels, so 6 is the hard ceiling. */
/* ---- format probe -------------------------------------------------------------------------
 * Decode a negotiated AirPlayAudioFormat (uint64) to a human string so ONE connect reveals whether
 * iOS chose multichannel PCM (our path) or a Dolby/EC3 bitstream (Atmos → needs the decode path).
 * Bit map from iOS 27 AirPlaySupport (AUDIO.md §9): 38=PCM 5.1.2, 44=PCM 5.1, 47=PCM 32f 5.1,
 * 50=DDP/EC3 5.1, 53=DDP/EC3 9.1.6. Stock low bits (<=31) = stereo/mono PCM + AAC. */
static const char *spa_fmt_desc(uint64_t fmt)
{
    if (fmt == 0) return "0 (invalid/none)";
    if (__builtin_popcountll(fmt) == 1) {
        switch (__builtin_ctzll(fmt)) {
            case 4:  return "bit4 PCM 16k/16/1 (stock voice/nav)";
            case 6:  return "bit6 PCM 24k/16/1 (wideband voice/call/mic)";
            case 14: return "bit14 PCM 48k/16/1 (48k mono nav/alt)";
            case 15: return "bit15 PCM 48k/16/2 (stereo media)";
            case 38: return "bit38 PCM 48k/16/5.1.2 (multichannel PCM)";
            case 44: return "bit44 PCM 48k/16/5.1 (multichannel PCM = our target)";
            case 47: return "bit47 PCM 48k/32f/5.1 (multichannel PCM)";
            case 50: return "bit50 DDP/EC3 48k/5.1 (Dolby Atmos BITSTREAM -> needs decode)";
            case 53: return "bit53 DDP/EC3 48k/9.1.6 (Dolby Atmos BITSTREAM -> needs decode)";
            default: break;
        }
        /* single bit, not in the table */
        return __builtin_ctzll(fmt) <= 31 ? "low-bit (stock stereo/mono PCM or AAC)"
                                          : "high-bit (multichannel? not in known table)";
    }
    return "multi-bit mask (see hex)";
}

/* ---- AudioSessionGetSupportedInputFormats & AudioSessionGetSupportedOutputFormats -----------
 * The 64-bit capability masks the AirPlay negotiation offers the phone in /info audioFormats. */
typedef int64_t (*fn_get_formats_t)(int /*streamType*/);

HOOK_EXPORT int64_t AudioSessionGetSupportedInputFormats(int streamType)
{
    static fn_get_formats_t real;
    if (!real) real = (fn_get_formats_t)dlsym(RTLD_NEXT, "AudioSessionGetSupportedInputFormats");
    int64_t base = real ? real(streamType) : 0x10;
    /* Stock libairplay.so @ 0x493fc returns 0x10 (bit 4 = PCM/16000/16/1).
     * iOS AirPlaySender (_carPlayAudioFormat_getFormatsKeyForAudioType @ 0x2277f318c)
     * uses "audioInputFormats" to negotiate the symmetric format for BOTH mic input
     * and speaker output on duplex MainAudio (streamType=100) voice streams:
     *   - "telephony" (tel2_dio_phone + mic2_dio, iOS mask 0x8003c000154)
     *   - "speechRecognition" / "spokenAudio" (ann4_dio_voice + mic2_dio, iOS mask 0x28000040)
     *   - "default" (iOS mask 0x1fc004550)
     * Advertising 0x40 (bit 6 = PCM/24000/16/1) upgrades Siri, dictation, phone calls,
     * and microphone capture from 16 kHz to native 24 kHz wideband. */
    int64_t caps = 0x40;
    if (!spa_audio_config()->rateUpgrades) return base;   /* stock driver: stock formats */
    LOG_INFO(LOG_MODULE, "getSupportedInputFormats(type=%d): stock=%#llx offered=%#llx (24kHz/16b/1ch)",
             streamType, (unsigned long long)base, (unsigned long long)caps);
    return caps;
}

HOOK_EXPORT int64_t AudioSessionGetSupportedOutputFormats(int streamType)
{
    static fn_get_formats_t real;
    if (!real) real = (fn_get_formats_t)dlsym(RTLD_NEXT, "AudioSessionGetSupportedOutputFormats");
    int64_t base = real ? real(streamType) : 0;
    int64_t caps = base;
    unsigned bit, channels;

    if (streamType == 101 /* AltAudio -> ann3_dio_ann navigation announcements */) {
        /* iOS AirPlaySender table (0x27d0eed08) masks AltAudio (101) with 0x1c300cc00
         * (44.1 kHz / 48 kHz only). Stock 0x10 (16 kHz) only worked via zero-intersection
         * fallback. Offer bit 14 (0x4000 = PCM/48000/16/1) to match patched ann3_dio_ann (48 kHz). */
        if (!spa_audio_config()->rateUpgrades) return base;   /* stock driver: stock formats */
        caps = 0x4000;
        LOG_INFO(LOG_MODULE, "getSupportedFormats(type=%d): stock=%#llx offered=%#llx (48kHz/16b/1ch)",
                 streamType, (unsigned long long)base, (unsigned long long)caps);
        return caps;
    }

    (void)spa_spatial_reload();
    spa_tune(&bit, &channels);
    if (spa_enabled() && __atomic_load_n(&spa_spatial_enable, __ATOMIC_RELAXED) &&
        streamType == 100 /* main audio only */)
        caps |= (int64_t)((uint64_t)1 << bit);

    /* PROBE (always): what we advertise to the phone, per stream type. */
    if (caps != base)
        LOG_INFO(LOG_MODULE, "getSupportedFormats(type=%d): stock=%#llx offered=%#llx (+bit%u, %uch)",
                 streamType, (unsigned long long)base, (unsigned long long)caps, bit, channels);
    else
        LOG_INFO(LOG_MODULE, "getSupportedFormats(type=%d): stock=%#llx offered=%#llx",
                 streamType, (unsigned long long)base, (unsigned long long)caps);
    return caps;
}

/* ---- AirPlayAudioFormatToASBD --------------------------------------------------------------
 * Stock (0x2bda0) maps a 64-bit AirPlayAudioFormat to a 36-byte / 9-dword ASBD and returns -6735 for
 * anything outside its exact-match stereo/mono table (incl. every high bit). We intercept our 5.1 bit
 * and fill the ASBD ourselves; everything else falls through to stock unchanged.
 *
 * ASBD dword layout (CONFIRMED from the stock decompile — NON-standard, sampleRate is UInt32):
 *   [0]=sampleRate [1]='lpcm'(1819304813) [2]=formatFlags(0xC=signed+packed) [3]=bytesPerPacket
 *   [4]=framesPerPacket(1) [5]=bytesPerFrame [6]=channelsPerFrame [7]=bitsPerChannel [8]=reserved(0)
 * The optional 3rd arg (`bits_out`) receives bitsPerChannel when non-NULL (stock's LABEL_24). */
typedef uint32_t (*fn_fmt_to_asbd_t)(uint64_t /*fmt*/, uint32_t * /*asbd*/, uint32_t * /*bits_out*/);

HOOK_EXPORT uint32_t AirPlayAudioFormatToASBD(uint64_t fmt, uint32_t *asbd, uint32_t *bits_out)
{
    extern int cp_wireless_audio_asbd(uint64_t,uint32_t *,uint32_t *);
    if (cp_wireless_audio_asbd(fmt,asbd,bits_out)) return 0;
    /* PROBE (always): the phone's NEGOTIATED format arrives here during SETUP/_UpdateStreams. This is
     * the decisive line — it says exactly what iOS chose. A bit50/53 here = Dolby Atmos bitstream (we
     * must decode, not PCM). A bit44/etc = multichannel PCM (our path works). NOTE: if the phone picks
     * an EC3/passthrough format that libairplay routes WITHOUT calling ToASBD, you'll see it in the
     * offered caps above but NOT here — absence of a main-audio ToASBD call is itself the EC3 signal. */
    LOG_INFO(LOG_MODULE, "ToASBD(fmt=%#llx) => %s", (unsigned long long)fmt, spa_fmt_desc(fmt));

    {
        unsigned bit, channels;
        spa_tune(&bit, &channels);
        if (spa_enabled() && fmt == ((uint64_t)1 << bit) && asbd) {
            uint32_t bpf = channels * (SPA_BITS / 8);
            asbd[0] = SPA_SR;             /* sampleRate      */
            asbd[1] = 1819304813;         /* 'lpcm'          */
            asbd[2] = 0xC;                /* signed + packed */
            asbd[3] = bpf;                /* bytesPerPacket  */
            asbd[4] = 1;                  /* framesPerPacket */
            asbd[5] = bpf;                /* bytesPerFrame   */
            asbd[6] = channels;           /* channelsPerFrame*/
            asbd[7] = SPA_BITS;           /* bitsPerChannel  */
            asbd[8] = 0;                  /* reserved        */
            if (bits_out) *bits_out = SPA_BITS;
            LOG_INFO(LOG_MODULE, "ASBD MULTICH: %u Hz, %u ch, %u-bit, bpf=%u (bit%u, fmt=%#llx)",
                     SPA_SR, channels, SPA_BITS, bpf, bit, (unsigned long long)fmt);
            return 0;
        }
    }

    static fn_fmt_to_asbd_t real;
    if (!real) real = (fn_fmt_to_asbd_t)dlsym(RTLD_NEXT, "AirPlayAudioFormatToASBD");
    if (!real) { LOG_ERROR(LOG_MODULE, "AirPlayAudioFormatToASBD real==NULL"); return (uint32_t)kUnsupportedErr; }
    return real(fmt, asbd, bits_out);
}

/* ================= type-103 buffered-media negotiation probe (see audio_hook.h) ==================
 * CFLite is linked INTO libairplay.so and every symbol below is GLOBAL there, so plain dlsym works.
 * ARITIES VERIFIED AGAINST THE DISASSEMBLY — this stack's CFLite is not stock CoreFoundation:
 *   CFStringGetCString(str, buf, size, enc)     4 args (CFLite CFCompat.c ignores enc)
 *   CFArrayAppendCString(arr, cstr, len)        3 args, len == SIZE_MAX (-1) means strlen
 *   CFDictionarySetCString(dict, key, cstr,len) 4 args, len == SIZE_MAX (-1) means strlen
 *   CFDictionarySetInt64(dict, key, int64)      3 C args (rides two ARM regs)
 *   CFNumberCreateInt64(int64)                  1 arg  — NOT (alloc, type, ptr)
 * Getting an arity wrong here puts register garbage into CFLite; see the CFLite ABI trap note. */
#define SPA_CFENC_UTF8  134217984u   /* kCFStringEncodingUTF8, the literal libairplay itself passes */

typedef void *(*cf_str_t)(void *, const char *, unsigned);
typedef uint8_t (*cf_equal_t)(const void *, const void *);
typedef void *(*cf_dictm_t)(void *, int, const void *, const void *);
typedef void *(*cf_arrm_t)(void *, int, const void *);
typedef void  (*cf_arrapp_t)(void *, const void *);
typedef int   (*cf_arrappc_t)(void *, const char *, size_t);
typedef int   (*cf_arrcount_t)(const void *);
typedef void *(*cf_arridx_t)(const void *, int);
typedef void  (*cf_dictset_t)(void *, const void *, const void *);
typedef int   (*cf_dictseti_t)(void *, const void *, int64_t);
typedef int   (*cf_dictsetd_t)(void *, const void *, double);
typedef int   (*cf_dictsetc_t)(void *, const void *, const char *, size_t);
typedef void *(*cf_dictget_t)(const void *, const void *);
typedef int64_t (*cf_dictgeti_t)(const void *, const void *, int32_t *);
typedef double (*cf_dictgetd_t)(const void *, const void *, int32_t *);
typedef unsigned long (*cf_typeof_t)(const void *);
typedef unsigned long (*cf_numtype_t)(void);
typedef uint8_t (*cf_strgetc_t)(const void *, char *, int, uint32_t);
typedef int   (*cf_plwrite_t)(const void *, const char *, FILE *);
typedef const void *(*cf_retain_t)(const void *);
typedef void  (*cf_rel_t)(const void *);

static cf_str_t      cfa_str;
static cf_equal_t    cfa_equal;
static cf_dictm_t    cfa_dictm;
static cf_arrm_t     cfa_arrm;
static cf_arrapp_t   cfa_arrapp;
static cf_arrappc_t  cfa_arrappc;
static cf_arrcount_t cfa_arrcount;
static cf_arridx_t   cfa_arridx;
static cf_dictset_t  cfa_dictset;
static cf_dictseti_t cfa_dictseti;
static cf_dictsetd_t cfa_dictsetd;
static cf_dictsetc_t cfa_dictsetc;
static cf_dictget_t  cfa_dictget;
static cf_dictgeti_t cfa_dictgeti;
static cf_dictgetd_t cfa_dictgetd;
static cf_typeof_t   cfa_typeof;
static cf_numtype_t  cfa_numtype;
static cf_strgetc_t  cfa_strgetc;
static cf_plwrite_t  cfa_plwrite;
static cf_retain_t   cfa_retain;
static cf_rel_t      cfa_rel;
static void         *cfa_arr_cb, *cfa_dk_cb, *cfa_dv_cb;
static const void   *cfa_bool_true;
static pthread_mutex_t cfa_lock = PTHREAD_MUTEX_INITIALIZER;
static int           cfa_ready = -1;
static int spa103_private_image_compatible(void);
static int spa_pcm_sink_detached_feedback_rate(double *rateHz, int *measured);
static int spa_pcm_sink_bootstrap_buffered(void);
static void spa103_retry_now_playing_after_media(void);

/* AirPlaySender validates enabledFeatures against /info after control SETUP. In particular,
 * negotiated mainBuffered requires a top-level mainBufferedInfo key and rejects the entire CarPlay
 * session when the key is absent (-16720 in iOS 27's validator). Remember the exact session whose
 * response we changed so an unrelated/stale /info can never inherit the contract. */
static pthread_mutex_t spa_contract_lock = PTHREAD_MUTEX_INITIALIZER;
static void            *spa_mainbuffered_session;
static uint32_t         spa_contract_sequence;
static const void      *spa_mainbuffered_info_key;
static const void      *spa_mainbuffered_info_value;
static int              spa_mainbuffered_dcx;

/* updateFeedback belongs to the stock realtime stream, but iOS deliberately
 * tears that stream down when the phone/app leaves the foreground while the
 * buffered media hose is still playing.  Retain the last stock clock as a
 * compatibility fallback.  The detached writer normally publishes the same
 * observed shape, {streams:[{type:100,sr:<rate>}]}, using either the 48-kHz
 * contract during measurement warmup or its own measured QSA cadence.
 *
 * The accepted MHI2Q libairplay.so (sha256 01c116b...) exports
 * CFDictionarySetDouble at 0x56ad0.  Its ARM body consumes the double in r2/r3,
 * passes kCFNumberFloat64Type (13) to CFNumberCreate, then inserts that object
 * with CFDictionarySetValue.  This is the recovered constructor contract used
 * below; no opaque object layout is dereferenced. */
static pthread_mutex_t spa_feedback_lock = PTHREAD_MUTEX_INITIALIZER;
static void            *spa_feedback_session;
static const void      *spa_feedback_response;

static int spa_set_mainbuffered_contract(void *session, int enabled, uint32_t sequence,
                                          const void *infoKey, const void *infoValue, int dcx)
{
    const void *oldKey = 0, *oldValue = 0;
    int current = 0;
    pthread_mutex_lock(&spa_contract_lock);
    if ((int32_t)(sequence - spa_contract_sequence) >= 0) {
        oldKey = spa_mainbuffered_info_key;
        oldValue = spa_mainbuffered_info_value;
        spa_contract_sequence = sequence;
        spa_mainbuffered_session = enabled ? session : 0;
        spa_mainbuffered_info_key = enabled ? cfa_retain(infoKey) : 0;
        spa_mainbuffered_info_value = enabled ? cfa_retain(infoValue) : 0;
        spa_mainbuffered_dcx = enabled ? dcx : 0;
        current = 1;
    }
    pthread_mutex_unlock(&spa_contract_lock);
    if (oldKey) cfa_rel(oldKey);
    if (oldValue) cfa_rel(oldValue);
    return current;
}

static int spa_cf_resolve(void)
{
    int ready = __atomic_load_n(&cfa_ready, __ATOMIC_ACQUIRE);
    if (ready >= 0) return ready;
    pthread_mutex_lock(&cfa_lock);
    ready = __atomic_load_n(&cfa_ready, __ATOMIC_RELAXED);
    if (ready < 0) {
        cfa_str      = (cf_str_t)      dlsym(RTLD_DEFAULT, "CFStringCreateWithCString");
        cfa_equal    = (cf_equal_t)    dlsym(RTLD_DEFAULT, "CFEqual");
        cfa_dictm    = (cf_dictm_t)    dlsym(RTLD_DEFAULT, "CFDictionaryCreateMutable");
        cfa_arrm     = (cf_arrm_t)     dlsym(RTLD_DEFAULT, "CFArrayCreateMutable");
        cfa_arrapp   = (cf_arrapp_t)   dlsym(RTLD_DEFAULT, "CFArrayAppendValue");
        cfa_arrappc  = (cf_arrappc_t)  dlsym(RTLD_DEFAULT, "CFArrayAppendCString");
        cfa_arrcount = (cf_arrcount_t) dlsym(RTLD_DEFAULT, "CFArrayGetCount");
        cfa_arridx   = (cf_arridx_t)   dlsym(RTLD_DEFAULT, "CFArrayGetValueAtIndex");
        cfa_dictset  = (cf_dictset_t)  dlsym(RTLD_DEFAULT, "CFDictionarySetValue");
        cfa_dictseti = (cf_dictseti_t) dlsym(RTLD_DEFAULT, "CFDictionarySetInt64");
        cfa_dictsetd = (cf_dictsetd_t) dlsym(RTLD_DEFAULT, "CFDictionarySetDouble");
        cfa_dictsetc = (cf_dictsetc_t) dlsym(RTLD_DEFAULT, "CFDictionarySetCString");
        cfa_dictget  = (cf_dictget_t)  dlsym(RTLD_DEFAULT, "CFDictionaryGetValue");
        cfa_dictgeti = (cf_dictgeti_t) dlsym(RTLD_DEFAULT, "CFDictionaryGetInt64");
        cfa_dictgetd = (cf_dictgetd_t) dlsym(RTLD_DEFAULT, "CFDictionaryGetDouble");
        cfa_typeof   = (cf_typeof_t)   dlsym(RTLD_DEFAULT, "CFGetTypeID");
        cfa_numtype  = (cf_numtype_t)  dlsym(RTLD_DEFAULT, "CFNumberGetTypeID");
        cfa_strgetc  = (cf_strgetc_t)  dlsym(RTLD_DEFAULT, "CFStringGetCString");
        cfa_plwrite  = (cf_plwrite_t)  dlsym(RTLD_DEFAULT, "CFPropertyListWriteToANSIFile");
        cfa_retain   = (cf_retain_t)   dlsym(RTLD_DEFAULT, "CFRetain");
        cfa_rel      = (cf_rel_t)      dlsym(RTLD_DEFAULT, "CFRelease");
        cfa_arr_cb   = dlsym(RTLD_DEFAULT, "kCFLArrayCallBacksCFLTypes");
        cfa_dk_cb    = dlsym(RTLD_DEFAULT, "kCFLDictionaryKeyCallBacksCFLTypes");
        cfa_dv_cb    = dlsym(RTLD_DEFAULT, "kCFLDictionaryValueCallBacksCFLTypes");
        {
            /* libairplay.so exports kCFLBooleanTrue as a 4-byte CFLBooleanRef pointer
             * (same indirection as Apple's kCFBooleanTrue; verified in CFBooleanGetValue
             * and AirPlayCopyServerInfo), so dereference once to get the singleton ref. */
            const void * const *bt = (const void * const *)dlsym(RTLD_DEFAULT, "kCFLBooleanTrue");
            if (!bt) bt = (const void * const *)dlsym(RTLD_DEFAULT, "kCFBooleanTrue");
            cfa_bool_true = bt ? *bt : 0;
        }

        ready = (cfa_str && cfa_equal && cfa_dictm && cfa_arrm && cfa_arrapp && cfa_arrcount &&
                 cfa_arridx && cfa_dictset && cfa_dictseti && cfa_dictsetd && cfa_dictsetc && cfa_dictget &&
                 cfa_dictgeti && cfa_retain && cfa_rel && cfa_arr_cb && cfa_dk_cb &&
                 cfa_dv_cb) ? 1 : 0;
        if (!ready)
            LOG_ERROR(LOG_MODULE, "probe103: CFLite symbol resolution FAILED — probe disabled");
        __atomic_store_n(&cfa_ready, ready, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&cfa_lock);
    return ready;
}

static int spa_feedback_has_realtime_clock(const void *response)
{
    void *streamsKey = 0, *typeKey = 0, *srKey = 0, *streams;
    long i, count;
    int found = 0;

    if (!response || !spa_cf_resolve()) return 0;
    streamsKey = cfa_str(0, "streams", SPA_CFENC_UTF8);
    typeKey = cfa_str(0, "type", SPA_CFENC_UTF8);
    srKey = cfa_str(0, "sr", SPA_CFENC_UTF8);
    if (!streamsKey || !typeKey || !srKey) goto done;
    streams = cfa_dictget(response, streamsKey);
    count = streams ? cfa_arrcount(streams) : 0;
    for (i = 0; i < count; i++) {
        void *desc = cfa_arridx(streams, i);
        int32_t err = 0;
        int64_t type;
        if (!desc) continue;
        type = cfa_dictgeti(desc, typeKey, &err);
        if (!err && type == 100 && cfa_dictget(desc, srKey)) {
            found = 1;
            break;
        }
    }

done:
    if (srKey) cfa_rel(srKey);
    if (typeKey) cfa_rel(typeKey);
    if (streamsKey) cfa_rel(streamsKey);
    return found;
}

/* Build the exact two-field clock descriptor observed in every captured stock
 * response.  Fresh containers avoid mutating a retained stock plist that a
 * concurrent control caller may still own. */
static void *spa_feedback_create_realtime_clock(double rateHz)
{
    void *response = 0, *streams = 0, *stream = 0;
    void *streamsKey = 0, *typeKey = 0, *srKey = 0;

    if (!spa_cf_resolve() || rateHz <= 0.0 || rateHz != rateHz) return 0;
    response = cfa_dictm(0, 0, cfa_dk_cb, cfa_dv_cb);
    streams = cfa_arrm(0, 0, cfa_arr_cb);
    stream = cfa_dictm(0, 0, cfa_dk_cb, cfa_dv_cb);
    streamsKey = cfa_str(0, "streams", SPA_CFENC_UTF8);
    typeKey = cfa_str(0, "type", SPA_CFENC_UTF8);
    srKey = cfa_str(0, "sr", SPA_CFENC_UTF8);
    if (!response || !streams || !stream || !streamsKey || !typeKey || !srKey)
        goto fail;

    cfa_dictseti(stream, typeKey, 100);
    if (cfa_dictsetd(stream, srKey, rateHz) != 0) goto fail;
    cfa_arrapp(streams, stream);
    cfa_dictset(response, streamsKey, streams);
    if (!spa_feedback_has_realtime_clock(response)) goto fail;

    cfa_rel(srKey);
    cfa_rel(typeKey);
    cfa_rel(streamsKey);
    cfa_rel(stream);
    cfa_rel(streams);
    return response;

fail:
    if (srKey) cfa_rel(srKey);
    if (typeKey) cfa_rel(typeKey);
    if (streamsKey) cfa_rel(streamsKey);
    if (stream) cfa_rel(stream);
    if (streams) cfa_rel(streams);
    if (response) cfa_rel(response);
    return 0;
}

static void spa_feedback_cache(void *session, const void *response)
{
    const void *retained;
    const void *old;

    if (!session || !response || !spa_feedback_has_realtime_clock(response)) return;
    retained = cfa_retain(response);
    if (!retained) return;
    pthread_mutex_lock(&spa_feedback_lock);
    old = spa_feedback_response;
    spa_feedback_session = session;
    spa_feedback_response = retained;
    pthread_mutex_unlock(&spa_feedback_lock);
    if (old) cfa_rel(old);
}

/* Caller owns the returned reference, exactly as if stock had populated
 * responseOut itself. */
static void *spa_feedback_copy_cached(void *session)
{
    const void *response = 0;

    pthread_mutex_lock(&spa_feedback_lock);
    if (session && spa_feedback_session == session && spa_feedback_response)
        response = cfa_retain(spa_feedback_response);
    pthread_mutex_unlock(&spa_feedback_lock);
    return (void *)response;
}

static void spa_feedback_forget(void *session, int anySession)
{
    const void *old = 0;

    pthread_mutex_lock(&spa_feedback_lock);
    if (spa_feedback_response &&
        (anySession || (session && spa_feedback_session == session))) {
        old = spa_feedback_response;
        spa_feedback_response = 0;
        spa_feedback_session = 0;
    }
    pthread_mutex_unlock(&spa_feedback_lock);
    if (old) cfa_rel(old);
}

/* Installed once at server creation whenever buffered support is configured. */
static int spa_probe103_can_install_dispatcher(void)
{
    return spa_audio_config()->buffered && spa103_private_image_compatible();
}

/* Type-103 is offered in /info and negotiated in SETUP when buffered mode is
 * armed and the MMI "Spatial Audio" setting is ON. When OFF, media falls back
 * to realtime type-100/102 where UpMix still runs independently. */
static int spa_probe103(void)
{
    (void)spa_spatial_reload();
    return spa_probe103_can_install_dispatcher() &&
           __atomic_load_n(&spa_spatial_enable, __ATOMIC_RELAXED);
}

/* Both halves of the buffered-audio contract (the /info descriptor and the
 * mainBuffered feature) are advertised together whenever type 103 is armed. */
static unsigned spa_probe103_mode(void)
{
    return spa_probe103() ? SPA_103_MODE_BOTH : 0;
}

/* Primary buffered format index: APAC/48k 5.1 (or 5.1.2 when Atmos is enabled),
 * or AAC-LC/48k/stereo (23) when the user disables Spatial Audio in the MMI. */
static int spa_probe103_index(void)
{
    (void)spa_spatial_reload();
    if (!__atomic_load_n(&spa_spatial_enable, __ATOMIC_RELAXED))
        return SPA_AAC_LC_48K_STEREO;
    return spa_audio_config()->atmos ? SPA_APAC_48K_5_1_2 : SPA_APAC_48K_5_1;
}

/* Secondary buffered format index: AAC-LC/48k/stereo (23) so non-spatial tracks
 * arrive in the same buffered session at native 48 kHz without resampling. */
static int spa_probe103_extra_index(int primaryIndex)
{
    return primaryIndex == SPA_AAC_LC_48K_STEREO ? -1 : SPA_AAC_LC_48K_STEREO;
}

/* iOS repackages every bit in the legacy mask into one buffered-engine codec family. On wired
 * CarPlay its local support filter leaves bits 11 (PCM) and 22 (AAC-LC) from the old 0x1440800
 * transport-family mask, then rejects the mixed family with -6705 before endpoint activation.
 * Advertise the single AAC-LC compatibility bit. */
static uint32_t spa_probe103_legacy_mask(void)
{
    return SPA_BUFFERED_AAC_MASK;
}

/* Returns 1 if key exists and CFLite coerces it to int64 (writes *value; note
 * CFDictionaryGetInt64 also coerces CFBoolean/CFNull/etc., relied on by
 * spa103_read_packet_format_apap), 0 if absent, -1 if non-coercible or
 * CFString allocation failed. */
static int spa_cf_try_get_i64(const void *dict, const char *name, int64_t *value)
{
    void *key;
    int32_t err = 0;
    if (!dict || !name || !value) return 0;
    key = cfa_str(0, name, SPA_CFENC_UTF8);
    if (!key) return -1;
    if (!cfa_dictget(dict, key)) {
        cfa_rel(key);
        return 0;
    }
    *value = cfa_dictgeti(dict, key, &err);
    cfa_rel(key);
    return err == 0 ? 1 : -1;
}

static int spa_cf_try_get_strict_i64(const void *dict, const char *name, int64_t *value)
{
    void *key;
    const void *raw;
    int32_t err = 0;
    if (!dict || !name || !value) return 0;
    key = cfa_str(0, name, SPA_CFENC_UTF8);
    if (!key) return -1;
    raw = cfa_dictget(dict, key);
    if (!raw) {
        cfa_rel(key);
        return 0;
    }
    if (cfa_typeof && cfa_numtype && cfa_typeof(raw) != cfa_numtype()) {
        cfa_rel(key);
        return -1;
    }
    *value = cfa_dictgeti(dict, key, &err);
    if (err != 0) {
        cfa_rel(key);
        return -1;
    }
    /* Reject fractional CFNumber reals (e.g. -0.5 -> 0) and NaN/Inf. */
    if (cfa_dictgetd &&
        *value > -(INT64_C(1) << 53) && *value < (INT64_C(1) << 53)) {
        int32_t derr = 0;
        double d = cfa_dictgetd(dict, key, &derr);
        if (derr != 0 || !(d == d) || d != (double)(*value)) {
            cfa_rel(key);
            return -1;
        }
    }
    cfa_rel(key);
    return 1;
}

static int spa_cf_get_i64(const void *dict, const char *name, int64_t *value)
{
    return spa_cf_try_get_i64(dict, name, value) == 1;
}

static int spa_cf_get_string(const void *dict, const char *name,
                             char *buffer, size_t capacity)
{
    void *key, *value;
    int result = 0;

    if (!dict || !name || !buffer || !capacity || !cfa_strgetc) return 0;
    key = cfa_str(0, name, SPA_CFENC_UTF8);
    if (!key) return 0;
    value = cfa_dictget(dict, key);
    if (value) result = cfa_strgetc(value, buffer,
                                    capacity > (size_t)INT_MAX ? INT_MAX : (int)capacity,
                                    SPA_CFENC_UTF8) != 0;
    cfa_rel(key);
    return result;
}

/* SETUP carries a dictionary mapping media-kind numbers (as strings) to a
 * signed target dB.  Do not dereference CFLite objects: use only the recovered
 * dictionary/string/int accessor ABI. */
static int spa103_read_soundcheck_target(const void *streamDesc,
                                         uint8_t *mediaKind, int *targetDb)
{
    void *outerKey, *targets;
    unsigned kind;

    if (!streamDesc || !mediaKind || !targetDb) return 0;
    outerKey = cfa_str(0, "soundCheckMediaKind", SPA_CFENC_UTF8);
    if (!outerKey) return 0;
    targets = cfa_dictget(streamDesc, outerKey);
    cfa_rel(outerKey);
    if (!targets) return 0;

    for (kind = 0; kind <= 255; kind++) {
        char name[4];
        void *key;
        int32_t err = 0;
        int64_t value;

        snprintf(name, sizeof(name), "%u", kind);
        key = cfa_str(0, name, SPA_CFENC_UTF8);
        if (!key) continue;
        if (!cfa_dictget(targets, key)) {
            cfa_rel(key);
            continue;
        }
        value = cfa_dictgeti(targets, key, &err);
        cfa_rel(key);
        if (!err && value >= -128 && value <= 127) {
            *mediaKind = (uint8_t)kind;
            *targetDb = (int)value;
            return 1;
        }
    }
    return 0;
}

static int spa103_index_supported_on_fixed_48k(int64_t index)
{
    return index == SPA_AAC_LC_48K_STEREO ||
           index == SPA_APAC_48K_STEREO ||
           index == SPA_APAC_48K_5_1 ||
           index == SPA_APAC_48K_5_1_2;
}

static int spa103_read_packet_format_apap(const void *streamDesc, int *isApap)
{
    int64_t value = 0;

    if (!streamDesc || !spa_cf_get_i64(streamDesc, "packetFormatAPAP", &value))
        return 0;
    if (isApap) *isApap = value ? 1 : 0;
    return 1;
}

static int spa103_validate_setup_stream(const void *streamDesc,
                                        int64_t formatIndex, int haveKey)
{
    int64_t value = -1;
    int packetFormatAPAP = 1;
    char text[32] = { 0 };

    if (!spa103_index_supported_on_fixed_48k(formatIndex)) {
        LOG_ERROR(LOG_MODULE,
                  "buffer103: rejecting SETUP index=%lld: fixed 48-kHz rail supports 23/64/65/66",
                  (long long)formatIndex);
        return 0;
    }
    if (!haveKey) {
        LOG_ERROR(LOG_MODULE, "buffer103: rejecting SETUP without a 32-byte shk");
        return 0;
    }
    if (!spa103_read_packet_format_apap(streamDesc, &packetFormatAPAP)) {
        LOG_ERROR(LOG_MODULE,
                  "buffer103: rejecting SETUP without packetFormatAPAP");
        return 0;
    }
    if (!packetFormatAPAP && formatIndex != SPA_AAC_LC_48K_STEREO) {
        LOG_ERROR(LOG_MODULE,
                  "buffer103: rejecting SETUP packetFormatAPAP=false with non-AAC index=%lld",
                  (long long)formatIndex);
        return 0;
    }
    value = -1;
    if (!spa_cf_get_i64(streamDesc, "spf", &value) ||
        value != 1024) {
        LOG_ERROR(LOG_MODULE,
                  "buffer103: rejecting SETUP spf=%lld; only %u is implemented",
                  (long long)value, 1024u);
        return 0;
    }
    /* New senders may omit this redundant flag on a typed media stream.
     * Explicit false/malformed values still contradict the contract. */
    void *mediaKey=cfa_str(0,"isMedia",SPA_CFENC_UTF8);
    if(!mediaKey)return 0;
    int mediaPresent=cfa_dictget(streamDesc,mediaKey)!=NULL;
    cfa_rel(mediaKey);
    if (mediaPresent && (!spa_cf_get_i64(streamDesc, "isMedia", &value) || !value)) {
        LOG_ERROR(LOG_MODULE, "buffer103: rejecting SETUP with contradictory isMedia");
        return 0;
    }
    if(!mediaPresent)LOG_INFO(LOG_MODULE,"buffer103: SETUP omits isMedia; validating explicit audioType=media");
    if (!spa_cf_get_string(streamDesc, "audioType", text, sizeof(text)) ||
        strcmp(text, "media")) {
        LOG_ERROR(LOG_MODULE,
                  "buffer103: rejecting SETUP audioType='%s'",
                  text[0] ? text : "<absent>");
        return 0;
    }
    /* iOS APSenderSessionUtilityGetAudioModeForEndpointStream returns exactly
     * "default", "spokenAudio", or "moviePlayback" from the endpoint/session
     * (never codec-binding; AirPlayReceiver only maps it to AVAudioSessionMode).
     * Podcasts and Music transitions can send spokenAudio, and video apps send
     * moviePlayback. audioType, not audioMode, owns routing. */
    if (spa_cf_get_string(streamDesc, "audioMode", text, sizeof(text)) &&
        !(strcmp(text, "default") == 0 ||
          strcmp(text, "spokenAudio") == 0 ||
          strcmp(text, "moviePlayback") == 0)) {
        LOG_WARN(LOG_MODULE,
                 "buffer103: unfamiliar audioMode='%s' accepted for compatibility", text);
    }
    value = -1;
    if (!spa_cf_get_i64(streamDesc, "audioFormat", &value) ||
        value != (formatIndex == SPA_AAC_LC_48K_STEREO ?
                  INT64_C(0x800000) : 0)) {
        LOG_ERROR(LOG_MODULE,
                  "buffer103: rejecting SETUP index=%lld audioFormat=%#llx",
                  (long long)formatIndex, (unsigned long long)value);
        return 0;
    }
    if (spa_cf_get_i64(streamDesc, "ct", &value)) {
        int64_t expected = formatIndex == SPA_AAC_LC_48K_STEREO ? 4 : 0;
        if (value != expected) {
            LOG_ERROR(LOG_MODULE,
                      "buffer103: rejecting SETUP index=%lld ct=%lld expected=%lld",
                      (long long)formatIndex, (long long)value,
                      (long long)expected);
            return 0;
        }
    }
    return 1;
}

static void *spa_find_setup_stream(const void *request, int64_t wantedType)
{
    void *kStreams, *streams, *found = 0;
    long count, i;
    int64_t type;

    kStreams = cfa_str(0, "streams", SPA_CFENC_UTF8);
    if (!kStreams) return 0;
    streams = cfa_dictget(request, kStreams);
    cfa_rel(kStreams);
    if (!streams) return 0;

    count = cfa_arrcount(streams);
    for (i = 0; i < count; i++) {
        void *desc = cfa_arridx(streams, i);
        if (desc && spa_cf_get_i64(desc, "type", &type) && type == wantedType) {
            found = desc;
            break;
        }
    }
    return found;
}

#if ENABLE_LOGGING
/* Keep each SETUP on one line, including when a sender supplies whitespace. */
static const char *spa_log_token(char *text)
{
    char *p;
    if (!*text) return "<empty>";
    for (p = text; *p; ++p)
        if ((unsigned char)*p <= ' ' || *p == 0x7f) *p = '?';
    return text;
}

static const char *spa_setup_log_string(const void *desc, const char *name,
                                        char *buf, int size)
{
    void *key = cfa_str(0, name, SPA_CFENC_UTF8);
    const void *value;
    const char *result = "<unreadable>";
    if (!key) return result;
    value = cfa_dictget(desc, key);
    if (!value) result = "<absent>";
    else if (cfa_strgetc && (!cfa_typeof || cfa_typeof(value) == cfa_typeof(key)) &&
             cfa_strgetc(value, buf, size, SPA_CFENC_UTF8))
        result = spa_log_token(buf);
    cfa_rel(key);
    return result;
}

static void spa_log_audio_setup(const void *request, uint32_t sequence)
{
    void *key, *streams;
    int i, count;
    if (!request || !spa_cf_resolve()) return;
    key = cfa_str(0, "streams", SPA_CFENC_UTF8);
    if (!key) return;
    streams = cfa_dictget(request, key);
    cfa_rel(key);
    count = streams ? cfa_arrcount(streams) : 0;
    for (i = 0; i < count; ++i) {
        const void *desc = cfa_arridx(streams, i);
        int64_t type, index, format;
        char mode[96], audio_type[96], client[MEDIA_NAV_BUNDLE_MAX];
        char player[MEDIA_NAV_BUNDLE_MAX] = { 0 }, fmt[32] = "<absent>";
        if (!desc || !spa_cf_get_i64(desc, "type", &type) || type < 100 || type > 103)
            continue;
        if (!spa_cf_get_i64(desc, "audioFormatIndex", &index)) index = -1;
        if (spa_cf_get_i64(desc, "audioFormat", &format))
            snprintf(fmt, sizeof(fmt), "%#llx", (unsigned long long)format);
        /* Now Playing can still name the previous app. Never fill in a
         * missing stream clientID from the independently updated iAP2 cache. */
        media_nav_get_bundle_id(player, sizeof(player));
        LOG_WARN(LOG_MODULE, "audio SETUP seq=%u type=%lld audioFormatIndex=%lld "
                 "audioFormat=%s audioType=%s audioMode=%s clientID=%s nowPlayingBundleID=%s",
                 (unsigned)sequence, (long long)type, (long long)index, fmt,
                 spa_setup_log_string(desc, "audioType", audio_type, sizeof(audio_type)),
                 spa_setup_log_string(desc, "audioMode", mode, sizeof(mode)),
                 spa_setup_log_string(desc, "clientID", client, sizeof(client)),
                 *player ? spa_log_token(player) : "<unknown>");
    }
}
#endif

static void spa_log_setup_i64(const void *desc, const char *key)
{
    int64_t value;
    if (spa_cf_get_i64(desc, key, &value))
        LOG_INFO(LOG_MODULE, "probe103: request stream.%s=%lld (%#llx)", key,
                 (long long)value, (unsigned long long)value);
}

static void spa_log_setup_string(const void *desc, const char *keyName)
{
    void *key, *value;
    char buf[96];
    if (!cfa_strgetc) return;
    key = cfa_str(0, keyName, SPA_CFENC_UTF8);
    if (!key) return;
    value = cfa_dictget(desc, key);
    cfa_rel(key);
    if (value && cfa_strgetc(value, buf, (int)sizeof(buf), SPA_CFENC_UTF8))
        LOG_INFO(LOG_MODULE, "probe103: request stream.%s=%s", keyName, buf);
}

static int spa_write_plist_path(const void *object, const char *path)
{
#if !ENABLE_AUDIO_DIAGNOSTICS
    (void)object;
    (void)path;
    return 1;
#else
    int fd, err;
    FILE *file;

    if (!log_verbose()) { (void)object; (void)path; return 1; }   /* captures need carplay_verbose */
    if (!object || !cfa_plwrite) {
        LOG_ERROR(LOG_MODULE, "probe103: cannot dump %s — CFPropertyListWriteToANSIFile unavailable",
                  path ? path : "plist");
        return 0;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        LOG_ERROR(LOG_MODULE, "probe103: open(%s) failed", path);
        return 0;
    }
    file = fdopen(fd, "wb");
    if (!file) {
        close(fd);
        LOG_ERROR(LOG_MODULE, "probe103: fdopen(%s) failed", path);
        return 0;
    }
    err = cfa_plwrite(object, "binary1", file);
    if (fflush(file) != 0 && err == 0) err = -1;
    fclose(file);
    if (err != 0) {
        LOG_ERROR(LOG_MODULE, "probe103: plist writer failed for %s (err=%d)", path, err);
        return 0;
    }
    LOG_INFO(LOG_MODULE, "probe103: captured %s", path);
    return 1;
#endif
}

static int spa_write_setup103_plist(const void *object, const char *kind, uint32_t sequence)
{
#if !ENABLE_AUDIO_DIAGNOSTICS
    (void)object;
    (void)kind;
    (void)sequence;
    return 1;
#else
    char path[128];
    snprintf(path, sizeof(path), "/tmp/spatial_setup103_%u_%s.bplist",
             (unsigned)sequence, kind);
    return spa_write_plist_path(object, path);
#endif
}

static int spa_write_control_plist(const void *object, const char *kind, uint32_t sequence)
{
#if !ENABLE_AUDIO_DIAGNOSTICS
    (void)object;
    (void)kind;
    (void)sequence;
    return 1;
#else
    char path[128];
    snprintf(path, sizeof(path), "/tmp/spatial_control_%u_%s.bplist",
             (unsigned)sequence, kind);
    return spa_write_plist_path(object, path);
#endif
}

static int spa_array_contains_value(const void *array, const void *needle)
{
    long count, i;
    if (!array || !needle) return 0;
    count = cfa_arrcount(array);
    for (i = 0; i < count; i++) {
        void *value = cfa_arridx(array, i);
        if (value && cfa_equal(value, needle)) return 1;
    }
    return 0;
}

static int spa_array_contains_string(const void *array, const char *wanted)
{
    void *needle;
    int found;
    if (!array || !wanted) return 0;
    needle = cfa_str(0, wanted, SPA_CFENC_UTF8);
    if (!needle) return 0;
    found = spa_array_contains_value(array, needle);
    cfa_rel(needle);
    return found;
}

#if ENABLE_STATE_TRACE
/* Summarise the known CFLite SETUP schema without serialising it.  Values are
 * copied through the same verified accessor ABI used by the live receiver;
 * no opaque object is dereferenced and no UUID/cookie/payload is logged. */
static void spa_state_trace_setup(const void *object, uint32_t sequence,
                                  const char *phase, int result)
{
    void *features_key = 0, *enabled_key = 0, *streams_key = 0;
    void *features = 0, *enabled = 0, *streams = 0;
    long stream_count = 0, i;

    if (!object || !spa_cf_resolve()) {
        STATE_TRACE("AUDIO_SETUP_SUMMARY",
                    "phase=%s setup_seq=%u result=%d object=%d cf_ready=%d",
                    phase, (unsigned)sequence, result, object ? 1 : 0,
                    cfa_ready > 0 ? 1 : 0);
        return;
    }
    features_key = cfa_str(0, "features", SPA_CFENC_UTF8);
    enabled_key = cfa_str(0, "enabledFeatures", SPA_CFENC_UTF8);
    streams_key = cfa_str(0, "streams", SPA_CFENC_UTF8);
    if (features_key) features = cfa_dictget(object, features_key);
    if (enabled_key) enabled = cfa_dictget(object, enabled_key);
    if (streams_key) streams = cfa_dictget(object, streams_key);

    if (features)
        STATE_TRACE("AIRPLAY_FEATURES",
                    "phase=%s setup_seq=%u kind=proposed count=%d "
                    "mainBuffered=%d result=%d",
                    phase, (unsigned)sequence, cfa_arrcount(features),
                    spa_array_contains_string(features, "mainBuffered"), result);
    if (enabled)
        STATE_TRACE("AIRPLAY_FEATURES",
                    "phase=%s setup_seq=%u kind=enabled count=%d "
                    "mainBuffered=%d result=%d",
                    phase, (unsigned)sequence, cfa_arrcount(enabled),
                    spa_array_contains_string(enabled, "mainBuffered"), result);

    stream_count = streams ? cfa_arrcount(streams) : 0;
    STATE_TRACE("AUDIO_SETUP_SUMMARY",
                "phase=%s setup_seq=%u result=%d control=%d streams=%ld",
                phase, (unsigned)sequence, result, features ? 1 : 0,
                stream_count);
    for (i = 0; i < stream_count; i++) {
        void *stream = cfa_arridx(streams, i);
        int64_t type = -1, format_index = -1, format = -1;
        int64_t sample_rate = -1, spf = -1, stream_id = -1;
        int64_t data_port = -1, buffer_size = -1;
        if (!stream) continue;
        (void)spa_cf_get_i64(stream, "type", &type);
        (void)spa_cf_get_i64(stream, "audioFormatIndex", &format_index);
        (void)spa_cf_get_i64(stream, "audioFormat", &format);
        (void)spa_cf_get_i64(stream, "sampleRate", &sample_rate);
        (void)spa_cf_get_i64(stream, "spf", &spf);
        (void)spa_cf_get_i64(stream, "streamID", &stream_id);
        (void)spa_cf_get_i64(stream, "dataPort", &data_port);
        (void)spa_cf_get_i64(stream, "audioBufferSize", &buffer_size);
        STATE_TRACE("AUDIO_SETUP_STREAM",
                    "phase=%s setup_seq=%u ordinal=%ld type=%lld "
                    "format_index=%lld format=%lld sample_rate=%lld spf=%lld "
                    "stream_id=%lld data_port=%lld buffer_size=%lld",
                    phase, (unsigned)sequence, i,
                    (long long)type, (long long)format_index,
                    (long long)format, (long long)sample_rate,
                    (long long)spf, (long long)stream_id,
                    (long long)data_port, (long long)buffer_size);
    }

    if (streams_key) cfa_rel(streams_key);
    if (enabled_key) cfa_rel(enabled_key);
    if (features_key) cfa_rel(features_key);
}
#else
#define spa_state_trace_setup(object, sequence, phase, result) ((void)0)
#endif

static void spa_log_feature_array(const char *label, const void *array)
{
    long count, i;
    char value[96];

    if (!array) {
        LOG_INFO(LOG_MODULE, "probe103: %s absent", label);
        return;
    }
    count = cfa_arrcount(array);
    LOG_INFO(LOG_MODULE, "probe103: %s count=%ld", label, count);
    if (!cfa_strgetc) return;
    for (i = 0; i < count; i++) {
        void *item = cfa_arridx(array, i);
        if (item && cfa_strgetc(item, value, (int)sizeof(value), SPA_CFENC_UTF8))
            LOG_INFO(LOG_MODULE, "probe103: %s[%ld]=%s", label, i, value);
    }
}

static int spa_inspect_setup_request(void *request, uint32_t sequence)
{
    void *desc;
    if (!request || !spa_probe103_mode() || !spa_cf_resolve()) return 0;
    desc = spa_find_setup_stream(request, 103);
    if (!desc) return 0;

    LOG_INFO(LOG_MODULE, "probe103: intercepted type-103 SETUP before stock (sequence=%u)",
             (unsigned)sequence);
    spa_log_setup_i64(desc, "type");
    spa_log_setup_i64(desc, "audioFormat");
    spa_log_setup_i64(desc, "audioFormatIndex");
    spa_log_setup_i64(desc, "streamConnectionID");
    spa_log_setup_i64(desc, "controlPort");
    spa_log_setup_i64(desc, "timingPort");
    spa_log_setup_i64(desc, "eventPort");
    spa_log_setup_i64(desc, "dataPort");
    spa_log_setup_i64(desc, "audioLatencyMs");
    spa_log_setup_i64(desc, "supportsDynamicStreamID");
    spa_log_setup_string(desc, "audioType");
    spa_write_setup103_plist(request, "request", sequence);
    return 1;
}

static void spa_note_setup_result(int has103, int result, void *response, uint32_t sequence)
{
    if (!has103) return;
    if (result == 0) {
        LOG_WARN(LOG_MODULE,
                 "probe103: stock libairplay returned success for unsupported type-103 SETUP; "
                 "hook must supply the missing response/transport (sequence=%u)",
                 (unsigned)sequence);
        if (response) spa_write_setup103_plist(response, "response", sequence);
    } else {
        LOG_INFO(LOG_MODULE,
                 "probe103: stock libairplay rejected type-103 SETUP as expected: err=%d (sequence=%u); "
                 "type-100 fallback remains available through the QSA sink bridge",
                 result, (unsigned)sequence);
    }
}

/* ---- self-contained type-103 capture receiver ----------------------------------------------
 *
 * Stock MHI2Q logs "Unsupported stream type: 103" but still returns err=0 with an empty response.
 * AirPlaySender treats that as a fatal SETUP failure and tears the complete CarPlay session down.
 * The iOS 27 sender's legacy contract for the request we captured requires
 *
 *     response["streams"] += {
 *         type:103, dataPort:<TCP listener>,
 *         audioBufferSize:<format-specific receiver default>, arrivalToRenderLatencyMs:0,
 *         streamID:<unique nonzero ID>
 *     }
 *
 * dataPort and audioBufferSize are mandatory in AirPlaySender's no-streamConnections branch. The
 * iOS 27 receiver's matching legacy response can return controlPort as well.  The current CarPlay
 * sender, however, uses legacy APAP (not APAT), never connected to 6033 in the hardware trace, and
 * sends its codec cookies as SETMAGICCOOKIE on the existing RTSP control connection.  Therefore a
 * fresh build opens only the APAP data listener. Latency is optional (zero is the sender's own
 * fallback) and streamID is returned because this request explicitly advertises
 * supportsDynamicStreamID. APAC is decoded into the bounded PCM rail below and drained through the
 * existing type-100-owned DIO5/QSA handle; type 100 remains the fallback scheduler/source until
 * the buffered decoder reaches RUNNING.
 */
#define SPA_103_STREAM_TYPE       103
#define SPA_103_PREFERRED_PORT   (-6032) /* -6030 main screen, -6031 alt screen */
#define SPA_103_CAPTURE_LIMIT    (2u * 1024u * 1024u)
/* Dormant compatibility branch in the capture thread; fresh setup never creates this listener. */
#define SPA_103_CONTROL_CAPTURE_LIMIT (512u * 1024u)
#ifndef SPA_103_TEARDOWN_WAIT_MS
#define SPA_103_TEARDOWN_WAIT_MS 2500
#endif
#define SPA_103_APAP_PREFILL_FRAMES 32u
#define SPA_103_APAP_FRAME_NS 21333333L /* 1024 samples / 48000 Hz */
#define SPA_103_APAP_MAX_FRAME (1024u * 1024u)
#define SPA_103_MAX_MAGIC_COOKIES 16u
#define SPA_103_MAX_MAGIC_COOKIE_SIZE (1024u * 1024u)
#define SPA_103_MAX_MAGIC_COOKIE_BODY_SIZE (SPA_103_MAX_MAGIC_COOKIE_SIZE + 65536u)

#define SPA_103_ANCHOR_LEAD_MS           150u

/* The public type-103 hooks are portable, but the HTTP dispatcher, request
 * layout and session-clock bridge use private libairplay addresses.  Keep all
 * of those values in one fingerprinted firmware profile instead of embedding
 * a release name in common SPA103 logic. Each supported image has its own
 * reviewed profile; the CN firmware addresses differ from the 210.81 image.
 *
 * This check is first reached from a real interposed call.  No hook-owned ELF
 * constructor may call dlsym, inspect code bytes, log, or create a thread. */
typedef struct {
    const char *name;
    uintptr_t ensureCreatedVA;
    uintptr_t setPlistResponseVA;
    uintptr_t httpProcessVA;
    uintptr_t serverGlobalVA;
    size_t httpProcessSlotOffset;
    size_t sessionClockOffset;
    size_t sessionFamilyOffset;
    size_t audioStreamTypeOffset;
    size_t audioStreamAudioTypeOffset;
    size_t httpMethodPointerOffset;
    size_t httpMethodLengthOffset;
    size_t httpBodyPointerOffset;
    size_t httpBodyLengthOffset;
    uint8_t ensureCreatedPrologue[12];
    uint8_t setPlistResponsePrologue[12];
} spa103_private_profile_t;

static const spa103_private_profile_t spa103_private_profiles[] = {
    {
        "MHI2Q AirPlay 210.81",
        0x0002e9acu, 0x0002f040u, 0x000302e0u, 0x000babccu,
        0x64u, 5072u, 85u, 108u, 112u,
        0x201cu, 0x2020u, 0x209cu, 0x20a8u,
        { 0xf0, 0x45, 0x2d, 0xe9, 0xdc, 0x41, 0x9f, 0xe5,
          0xdc, 0x61, 0x9f, 0xe5 },
        { 0xf0, 0x41, 0x2d, 0xe9, 0xc8, 0x50, 0x90, 0xe5,
          0x03, 0x70, 0xa0, 0xe1 }
    },
    {
        /* K1004 MU1003: independently checked against stock libairplay.so
         * ea2c64202f41fe8ad1fbd3cdf9b3ce2b7a2889a333d5e9b49b1b3aaf83be3950.
         * HTTP delegate, request, session and AudioStream field layouts match;
         * functions and the AirTunes server global have different addresses. */
        "MHI2Q CN K1004",
        0x0002e94cu, 0x0002efe0u, 0x00030280u, 0x000b948cu,
        0x64u, 5072u, 85u, 108u, 112u,
        0x201cu, 0x2020u, 0x209cu, 0x20a8u,
        { 0xf0, 0x45, 0x2d, 0xe9, 0xdc, 0x41, 0x9f, 0xe5,
          0xdc, 0x61, 0x9f, 0xe5 },
        { 0xf0, 0x41, 0x2d, 0xe9, 0xc8, 0x50, 0x90, 0xe5,
          0x03, 0x70, 0xa0, 0xe1 }
    },
    {
        /* P1404 MU1404, stock libairplay.so SHA-256:
         * 3173d2fdc4133890ef91fe4a93fa1962cdb2aa3a4ecfd303a52992b9a9deb9fb.
         * Independently verified functions, server global and private fields. */
        "MHI2Q CN P1404",
        0x0002e934u, 0x0002efc8u, 0x00030268u, 0x000b948cu,
        0x64u, 5072u, 85u, 108u, 112u,
        0x201cu, 0x2020u, 0x209cu, 0x20a8u,
        { 0xf0, 0x45, 0x2d, 0xe9, 0xdc, 0x41, 0x9f, 0xe5,
          0xdc, 0x61, 0x9f, 0xe5 },
        { 0xf0, 0x41, 0x2d, 0xe9, 0xc8, 0x50, 0x90, 0xe5,
          0x03, 0x70, 0xa0, 0xe1 }
    }
};

static const spa103_private_profile_t *spa103_private_profile(void)
{
    static const spa103_private_profile_t *selected;
    static volatile int checked; /* 0 unknown, 1 selected, -1 rejected */
    uintptr_t ensureAddress;
    size_t i;

    if (checked) return checked > 0 ? selected : 0;

    ensureAddress = (uintptr_t)dlsym(RTLD_NEXT, "AirTunesServer_EnsureCreated");
    for (i = 0; i < sizeof(spa103_private_profiles) / sizeof(spa103_private_profiles[0]); i++) {
        const spa103_private_profile_t *profile = &spa103_private_profiles[i];
        uintptr_t imageBase;

        if (ensureAddress < profile->ensureCreatedVA) continue;
        imageBase = ensureAddress - profile->ensureCreatedVA;
        if ((imageBase & 0xfffu) == 0 &&
            memcmp((const void *)(imageBase + profile->ensureCreatedVA),
                   profile->ensureCreatedPrologue,
                   sizeof(profile->ensureCreatedPrologue)) == 0 &&
            memcmp((const void *)(imageBase + profile->setPlistResponseVA),
                   profile->setPlistResponsePrologue,
                   sizeof(profile->setPlistResponsePrologue)) == 0) {
            selected = profile;
            __sync_synchronize();
            checked = 1;
            LOG_INFO(LOG_MODULE, "probe103: selected private profile '%s'", profile->name);
            return profile;
        }
    }

    checked = -1;
    LOG_WARN(LOG_MODULE,
             "probe103 requested but no reviewed private libairplay profile matched; "
             "disabled fail-closed");
    return 0;
}

static int spa103_private_image_compatible(void)
{
    return spa103_private_profile() != 0;
}

typedef int (*spa_srv_sockopen_t)(int, int, int, int, int *, int, int *);
typedef int (*spa_sock_accept_t)(int, int, int *, void *);
typedef int (*spa_http_process_t)(void *, void *);
typedef void *(*spa_cf_create_plist_bytes_t)(const void *, size_t, uint32_t, uint32_t, int32_t *);
typedef uint32_t (*spa_cf_type_id_t)(void);
typedef void *(*spa_cf_dict_get_typed_t)(const void *, const void *, uint32_t, int32_t *);
typedef int (*spa_cf_data_length_t)(const void *);
typedef const uint8_t *(*spa_cf_data_bytes_t)(const void *);
/* Stock 210 libairplay.so @ 0x6b2fc takes 2 args (r2 is overwritten with r1);
 * SDK 280/410.8 HTTPServer.h:424 takes 3 args. Gated by spa103_private_profile(). */
typedef int (*spa_http_init_response_t)(void *, int);
typedef int (*spa_http_send_response_t)(void *);
typedef int (*spa_http_set_plist_response_t)(void *, void *, void *, int *);
typedef uint64_t (*spa_up_ticks_t)(void);
/* TickUtils.h and the ARM EABI body both take uint64_t. Declaring this as uint32_t leaves r1
 * undefined, turning the intended +150 ms anchor into a random 64-bit interval. */
typedef uint64_t (*spa_milliseconds_to_up_ticks_t)(uint64_t);

/* AirTunesTime for the supported profiles, verified from
 * AirTunesClock_GetSynchronizedTimeNearUpTicks @ 0x2dc30 (210.81),
 * 0x2dbd0 (K1004), 0x2dbb8 (P1404):
 * seconds at +0, reserved padding at +4, and 64-bit fractional seconds at +8. Unlike the newer
 * 32-byte Pioneer structure, this target image does not return a timeline ID here. */
typedef struct {
    uint32_t secs;
    uint32_t reserved;
    uint64_t frac;
} spa103_air_tunes_time_t;

typedef void (*spa_air_tunes_clock_get_near_ticks_t)(
    void *, spa103_air_tunes_time_t *, uint64_t);

typedef struct {
    int valid;
    int64_t rtpTime;
    int64_t mediaTimeValue;
    int64_t mediaTimeScale;
} spa103_transport_time_t;

typedef struct {
    int valid;
    int64_t secs;
    int64_t frac;
    int64_t timelineID;
    int64_t flags;
} spa103_network_time_t;

typedef struct {
    int64_t id;
    uint8_t *bytes;
    size_t size;
} spa103_magic_cookie_t;

typedef struct {
    void *session;
    int listenSock;
    int clientSock;
    pthread_t thread;
    int threadCreated;
    int threadExited;
    int controlListenSock;
    int controlClientSock;
    pthread_t controlThread;
    int controlThreadCreated;
    int controlThreadExited;
    int settingUp;
    int joining;                   /* one teardown owns joins/cleanup */
    int failed;                    /* unexpected transport exit; needs new SETUP */
    volatile int stop;
    uint32_t generation;
    uint32_t sequence;
    spa103_magic_cookie_t magicCookies[SPA_103_MAX_MAGIC_COOKIES];
    size_t magicCookieCount;
    int64_t latestCookieId;
    int haveLatestCookieId;
    /* Bumped whenever a stored cookie's CONTENT changes.  The id stays the same across a track
     * change, so it cannot be what tells the decoder to reconfigure. */
    uint32_t cookieGeneration;
    int64_t rate;
    spa103_transport_time_t anchor;
    spa103_transport_time_t firstAudible;
    spa103_network_time_t networkTime;
    uint32_t controlRequestCount;
    uint32_t nowPlayingRetryAttempts;
    uint64_t nowPlayingRetryAfterNs;
    int nowPlayingRetryQueued;
    /* The type-103 SETUP `shk`, copied verbatim: it IS the ChaCha20-Poly1305 key,
     * with no HKDF anywhere on this path.  Cleared on every teardown. */
    uint8_t shk[SPA_APAP_KEY_SIZE];
    int haveKey;
    int packetFormatAPAP;            /* 1 = APAP (BE32+TLVs), 0 = RTPBuffered 'bufa' (BE16+0x80) */
    int64_t formatIndex;
    int haveSoundCheckTarget;
    uint8_t soundCheckMediaKind;
    int8_t soundCheckTargetDb;
} spa103_receiver_t;

typedef struct {
    uint32_t generation;
    uint32_t sequence;
    int listenSock;
    int isControl;
    int packetFormatAPAP;
} spa103_thread_arg_t;

static pthread_mutex_t spa103_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  spa103_cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t spa103_http_lock = PTHREAD_MUTEX_INITIALIZER;
static spa103_receiver_t spa103_receiver = {
    .listenSock = -1,
    .clientSock = -1,
    .controlListenSock = -1,
    .controlClientSock = -1
};
static spa_srv_sockopen_t spa103_srv_sockopen;
static spa_sock_accept_t  spa103_sock_accept;
static spa_http_process_t spa103_original_http_process;
static void **spa103_http_process_slot;
static spa_cf_create_plist_bytes_t spa103_cf_create_plist_bytes;
static spa_cf_type_id_t spa103_cf_dictionary_type_id;
static spa_cf_type_id_t spa103_cf_data_type_id;
static spa_cf_dict_get_typed_t spa103_cf_dict_get_typed;
static spa_cf_data_length_t spa103_cf_data_length;
static spa_cf_data_bytes_t spa103_cf_data_bytes;
static spa_http_init_response_t spa103_http_init_response;
static spa_http_send_response_t spa103_http_send_response;
static spa_http_set_plist_response_t spa103_http_set_plist_response;
static spa_up_ticks_t spa103_up_ticks;
static spa_milliseconds_to_up_ticks_t spa103_milliseconds_to_up_ticks;
static spa_air_tunes_clock_get_near_ticks_t spa103_clock_get_near_ticks;

static int spa103_http_process(void *connection, void *request);
static int spa103_resolve(void);
static size_t spa103_write_capture(int fd, const uint8_t *data, size_t size);
static int spa103_response_set_i64(void *responseDesc, const char *name, int64_t value);
static int64_t spa103_media_time_to_rtp(int64_t mediaValue, int64_t mediaScale);

/* ---- decode / render ------------------------------------------------------------------------
 *
 * The APAP receiver decodes every buffered frame using the codec selected by
 * the inline magic cookie:
 *
 *   BE32-inclusive framing -> ChaCha20-Poly1305 open -> TLV split -> APAC/AAC decode
 *   -> S16 -> native 5.1 reorder / experimental 5.1.2 policy / stereo upmix
 *   -> bounded PCM6 ring
 *
 * The ring is where the existing PCM6/DIO5 rail collects it: while type 103 is
 * carrying media the type-100 read path hands out these samples instead of its
 * own. That seam is vehicle-proven for APAC 5.1 and AAC stereo in both switch
 * directions. If type 100 disappears, this file's existing APAP thread becomes
 * a one-period-at-a-time QSA render pump; with no consumer the producer remains
 * paced and the bounded ring may still drop its oldest data.
 *
 * Failure policy.  A frame that will not authenticate or decode is counted and dropped; it does
 * not stop the receiver, because the drain has to keep the phone's session alive whatever the
 * codec does.  Unsupported formats retain a distinct status.  Native 5.1 remains on its measured
 * reorder; ordinary stereo stays on fixed PCM6 geometry and may add only bounded Ls/Rs ambience.
 */
#define SPA_103_RENDER_MAX_CHANNELS SPA_PCM_5_1_2_CHANNELS
#define SPA_103_RENDER_FRAMES     1024u
/* Where the framing probe writes raw access units, and how much it will write. */
#define SPA_103_ES_DUMP_PATH      "/tmp/spatial_aac_es.bin"
#define SPA_103_ES_DUMP_LIMIT     (6u * 1024u * 1024u)
#define SPA_103_RENDER_MAX_SAMPLES (SPA_103_RENDER_MAX_CHANNELS * SPA_103_RENDER_FRAMES)
/* Half a second of 48 kHz 5.1: 288 KB.  Big enough to absorb the phone's burst between two
 * reads of the sink, small enough that a stalled sink cannot hide a minute of latency. */
#define SPA_103_RING_FRAMES       24000u
/* Above this the producer paces itself.  With no consumer the ring sits full and every frame
 * pauses, which is the backpressure the capture-only build faked with an unconditional sleep. */
#define SPA_103_RING_HIGH_FRAMES  (spa103_ring_frames() / 2u)
#define SPA_PCM_SINK_PERIOD_MS 16u
#define SPA_PCM_SINK_PERIOD_FRAMES ((SPA_SR * SPA_PCM_SINK_PERIOD_MS) / 1000u)
#define SPA_PCM_SINK_MIN_FRAGS 8
#define SPA_103_QSA_HARDWARE_LATENCY_MS \
    (((unsigned)SPA_PCM_SINK_MIN_FRAGS * SPA_PCM_SINK_PERIOD_FRAMES * 1000u) / SPA_SR)
#define SPA_103_CSD_DSP_LATENCY_MS 52u
#define SPA_103_OUTPUT_LATENCY_US \
    ((int64_t)(SPA_103_QSA_HARDWARE_LATENCY_MS + SPA_103_CSD_DSP_LATENCY_MS) * 1000)
#define SPA_STOCK_INPUT_LATENCY_US  INT64_C(95000)
#define SPA_STOCK_OUTPUT_LATENCY_US INT64_C(80000)

static uint64_t spa_monotonic_ns(void);
static int spa103_report_real_latency_enabled(void);
/* Serving the sink from an almost-empty ring is what the car heard.  The stock
 * type-100 write cadence, not the phone's buffered delivery, decides when a
 * fragment must be handed over; starting at fill=0 meant the first second of
 * every session was padded with silence -- roughly 50 frames missing out of each
 * 768, a ~1 ms hole every 16 ms, which is a 62 Hz buzz rather than a dropout.
 * Wait for a cushion before the first serve.  400 ms is 25 fragments of head
 * start and four fifths of the 24000-frame ring. */
#define SPA_103_PRIME_FRAMES      ((SPA_SR * 400u) / 1000u)
/* After an explicit FLUSHBUFFERED the old item is invalid and must be dropped,
 * but waiting for the full cold-start cushion adds avoidable silence.  Ten
 * measured 16-ms device fragments are enough to satisfy QSA START_FULL; the
 * persistent high-water pump grows the software cushion from there. */
#define SPA_103_REPRIME_FRAMES    ((SPA_SR * 160u) / 1000u)

/* The three numbers above are a latency/robustness trade the car is the only judge of:
 * steady-state delay is set by the high-water mark, time-to-first-sound by the prime cushion.
 * They are tunable at runtime so a value can be tried on the unit without a rebuild, because
 * guessing them from a desk is how the 400 ms cushion got picked in the first place.
 *
 *   AUDIO_RING_MS  ring capacity        default 500
 *   AUDIO_HIGH_MS  backpressure mark    default 250
 *   AUDIO_PRIME_MS first-serve cushion  default 400
 *   AUDIO_REPRIME_MS post-flush cushion default 160
 *
 * Clamped so a typo cannot produce a ring smaller than its own cushion. */
/* AUDIO_UPMIX_REAR_FLOOR_DB in carplay_startup.sh: the INTENSE rear floor, set by ear in the car
 * (0 = off, 3..20 dB under the front per band; unset = the library default). */
static void spa_env_rear_floor(struct spa_stereo_upmix_config *upmix)
{
    const char *v = getenv("AUDIO_UPMIX_REAR_FLOOR_DB");
    if (v && *v) spa_stereo_upmix_config_set_scene_rear_floor_db(upmix, (float)atof(v));
}

/* AUDIO_SCENE_CENTRE_GATE: the section gate on the centre move (0 = the guitars
 * stay-centred behaviour off; unset or nonzero = on), for an in-car A/B without a rebuild. */
static void spa_env_centre_gate(struct spa_stereo_upmix_config *upmix)
{
    const char *v = getenv("AUDIO_SCENE_CENTRE_GATE");
    if (v && *v) spa_stereo_upmix_config_set_scene_centre_gate(upmix, (float)atof(v));
}

/* AUDIO_UPMIX_PROFILE: amplifier calibration profile ("stock_51" default,
 * "clear_512" for patched J525 5.1.2 firmware).  Enables native 8ch TFL/TFR
 * height synthesis only when clear_512 runs on an 8-channel output path;
 * stock_51 stays on the bit-exact 6-channel renderer. */
static void spa_env_upmix_profile(struct spa_stereo_upmix_config *upmix,
                                  unsigned outputChannels)
{
    const char *v = getenv(SPA_AUDIO_UPMIX_PROFILE_ENV);
    enum spa_upmix_profile profile = SPA_UPMIX_PROFILE_STOCK_51;
    uint32_t upmixChannels = SPA_PCM_5_1_CHANNELS;

    if (v && *v) {
        if (strcasecmp(v, "clear_512") == 0 || strcasecmp(v, "clean_512") == 0) {
            profile = SPA_UPMIX_PROFILE_CLEAR_512;
        } else if (strcasecmp(v, "stock_51") != 0) {
            LOG_WARN(LOG_MODULE,
                     "audio upmix: unknown %s='%s'; defaulting to stock_51",
                     SPA_AUDIO_UPMIX_PROFILE_ENV, v);
        }
    }
    spa_stereo_upmix_config_set_profile(upmix, profile);
    if (profile == SPA_UPMIX_PROFILE_CLEAR_512 &&
        outputChannels == SPA_PCM_5_1_2_CHANNELS) {
        upmixChannels = SPA_PCM_5_1_2_CHANNELS;
    }
    spa_stereo_upmix_config_set_output_channels(upmix, upmixChannels);
}

/* AUDIO_UPMIX_BLEED_CANCEL: optional debug override after AUDIO_UPMIX_PROFILE
 * (0/off or numeric 0.0..0.5). */
static void spa_env_bleed_cancel(struct spa_stereo_upmix_config *upmix)
{
    const char *v = getenv(SPA_AUDIO_UPMIX_BLEED_CANCEL_ENV);
    char *end = NULL;
    double val;
    if (!v || !*v) return;
    if (strcasecmp(v, "0") == 0 || strcasecmp(v, "false") == 0 ||
        strcasecmp(v, "no") == 0 || strcasecmp(v, "off") == 0) {
        spa_stereo_upmix_config_set_scene_bleed_cancel(upmix, 0.0f);
        return;
    }
    if (strcasecmp(v, "1") == 0 || strcasecmp(v, "true") == 0 ||
        strcasecmp(v, "yes") == 0 || strcasecmp(v, "on") == 0) {
        return;
    }
    val = strtod(v, &end);
    if (end != v && *end == '\0' && isfinite(val)) {
        spa_stereo_upmix_config_set_scene_bleed_cancel(upmix, (float)val);
    }
}

/* Buffered media only: the realtime rail has no matching latency negotiation.
 * Unset/invalid keeps today's timing. Read at SETUP, never during rendering. */
static int spa_env_scene_lookahead_value(void)
{
    const char *v = getenv("AUDIO_SCENE_LOOKAHEAD");
    char *end;
    unsigned long controls;
    if (!v || !*v || *v < '0' || *v > '9') return -1;
    controls = strtoul(v, &end, 10);
    if (*end || controls > SPA_SCENE_LOOKAHEAD_MAX) return -1;
    return (int)controls;
}

static void spa_env_scene_lookahead(struct spa_stereo_upmix_config *upmix)
{
    const int controls = spa_env_scene_lookahead_value();
    if (controls >= 0) spa_stereo_upmix_config_set_scene_lookahead(upmix, (uint32_t)controls);
}

static int spa103_is_wireless_owner(void)
{
    const char *mode = getenv("CARPLAY_DIO_OWNER_MODE");
    return mode && strcmp(mode, "wireless") == 0;
}

static unsigned spa103_ms_env(const char *name, unsigned defMs)
{
    const char *v = getenv(name);
    char *end;
    unsigned long n;
    if (!v || !*v) return defMs;
    n = strtoul(v, &end, 0);
    if (*end || n < 20u || n > 4000u) return defMs;
    return (unsigned)n;
}

static unsigned spa103_ring_frames(void)
{
    static unsigned cached;
    if (!cached) {
        const int look = spa_env_scene_lookahead_value();
        const unsigned defMs = spa103_is_wireless_owner() ? 1000u : 500u;
        cached = (SPA_SR * spa103_ms_env("AUDIO_RING_MS", defMs)) / 1000u;
        /* Extra capacity, not extra steady-state fill: leave the configured
         * prime/high-water targets alone. A bypass transition can publish
         * the complete delayed tail plus one decoder packet under this lock. */
        if (look > 0) cached += SPA_SCENE_LATENCY_FRAMES + (unsigned)look * SCENE_MASK_HOP;
    }
    return cached;
}

static unsigned spa103_high_frames(void)
{
    static unsigned cached;
    if (!cached) {
        unsigned ring = spa103_ring_frames();
        const unsigned defMs = spa103_is_wireless_owner() ? 600u : 250u;
        cached = (SPA_SR * spa103_ms_env("AUDIO_HIGH_MS", defMs)) / 1000u;
        if (cached >= ring) cached = ring / 2u;
    }
    return cached;
}

static unsigned spa103_prime_frames(void)
{
    static unsigned cached;
    if (!cached) {
        unsigned ring = spa103_ring_frames();
        cached = (SPA_SR * spa103_ms_env("AUDIO_PRIME_MS", 400u)) / 1000u;
        if (cached >= ring) cached = (ring * 4u) / 5u;
    }
    return cached;
}

static unsigned spa103_reprime_frames(void)
{
    static unsigned cached;
    if (!cached) {
        unsigned ring = spa103_ring_frames();
        const unsigned defMs = spa103_is_wireless_owner()
            ? 280u
            : (SPA_103_REPRIME_FRAMES * 1000u / SPA_SR);

        cached = (SPA_SR * spa103_ms_env("AUDIO_REPRIME_MS", defMs)) / 1000u;
        /* QSA only accepts complete periods.  Round up so crossing this
         * threshold can always seed an integral START_FULL queue. */
        cached = ((cached + SPA_PCM_SINK_PERIOD_FRAMES - 1u) /
                  SPA_PCM_SINK_PERIOD_FRAMES) * SPA_PCM_SINK_PERIOD_FRAMES;
        if (cached > ring)
            cached = (ring / SPA_PCM_SINK_PERIOD_FRAMES) *
                     SPA_PCM_SINK_PERIOD_FRAMES;
        if (!cached) cached = ring;
    }
    return cached;
}

#define SPA_103_RESUME_RAMP_FRAMES (7680u) /* 160 ms synchronized fade-in on start/resume/post-mic */
#define SPA_103_SEEK_RAMP_FRAMES   (480u)  /* 10 ms micro-ramp on prefix seek/flush */

enum {
    SPA_103_RENDER_IDLE = 0,        /* not started, or type 103 not active */
    SPA_103_RENDER_WAITING = 1,     /* have the key, waiting for a magic cookie */
    SPA_103_RENDER_RUNNING = 2,
    SPA_103_RENDER_NO_KEY = 3,      /* SETUP carried no usable shk */
    SPA_103_RENDER_UNSUPPORTED_FORMAT = 4,  /* an index this rail cannot carry at all */
    SPA_103_RENDER_UNSUPPORTED_LAYOUT = 5,  /* index 66: decodable, order unmeasured */
    SPA_103_RENDER_COOKIE_FAILED = 6,       /* the cookie would not configure a decoder */
    SPA_103_RENDER_NO_MEMORY = 7,
    SPA_103_RENDER_NO_DECODER = 8,
    SPA_103_RENDER_TRANSPORT_FAILED = 9
};

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t readDone;
    int state;
    uint32_t generation;           /* control effects must match under this lock */
    const spa_apac_codec_api_t *codec;
    spa_apac_decoder_t *decoder;
    int64_t cookieId;               /* the cookie the decoder was built from */
    int haveCookieId;
    /* The cookie the decoder last refused: a refusal is about that cookie, so
     * the next one (another id, or a new SETMAGICCOOKIE) gets a fresh try. */
    int64_t rejectedCookieId;
    int haveRejectedCookieId;
    uint32_t rejectedCookieGeneration;
    /* The stereo upmixer holds its last 1024 output frames (21 ms).  Live =
     * it was fed since its last reset, so that tail is real audio; pending =
     * a decoder change asked for a reset that the render loop performs, after
     * it decided what to do with the tail. */
    int upmixLive;
    int upmixResetPending;
    float upmixLastGain;            /* programme gain of the last frame it was given */
    float foldReduction;            /* held gain reduction of the 5.1 -> stereo fold */
    float railReduction;            /* held > 0 dBFS peak guard ahead of S32_LE quantization */
    uint32_t cookieGeneration;      /* ...and which revision of its bytes */
    int32_t *ring;                  /* spa103_ring_frames() * outputChannels S32_LE samples */
    uint32_t *ringSequence;         /* authenticated APAP owner of each PCM frame */
    uint32_t *ringRTP;
    uint32_t *ringSampleOffset;     /* sample index within the owning packet's rendered PCM */
    uint8_t *ringMediaValid;        /* 1 = real media frame, 0 = SPA_DELAY_LANE_NONE padding */
    size_t head;                    /* frame index of the oldest buffered frame */
    size_t fill;                    /* frames buffered */
    size_t reservedReadFrames;      /* copied to QSA scratch, not accepted yet */
    uint32_t qsaCutPendingGen;      /* generation with an active prefix QSA discard in flight */
    unsigned qsaCutPendingCount;    /* reference count guarding new peek reservations */
    uint64_t framesIn;
    uint64_t framesOut;
    uint64_t dropped;               /* frames overwritten because nothing drained */
    uint64_t authFailed;
    uint64_t tlvFailed;
    uint64_t decodeCalls;
    uint64_t decodeFailed;
    uint64_t zeroFrameDecodes;      /* non-empty AU accepted, but no PCM released */
    uint64_t stateOnlyPackets;      /* authenticated APAP extension with no audio AU */
    uint64_t sequenceGaps;          /* authenticated 24-bit APAP sequence discontinuities */
    uint32_t lastSequence;
    int haveLastSequence;
    uint64_t upmixFailed;
    uint64_t formatAnnouncements;
    uint64_t formatSwitches;
    uint64_t samplesPerFrameMismatches;
    uint64_t transitionAnnouncements;
    uint64_t sourceFormatAnnouncements;
    uint64_t tracerAnnouncements;
    uint64_t unknownExtensionFields;
    spa_apap_lifecycle_t lifecycle; /* rate, paused compressed queue and FLUSH window */
    int primed;                      /* ring reached the start cushion at least once */
    size_t primeTargetFrames;        /* cold 400 ms; post-FLUSH START_FULL depth */
    size_t rampFrames;               /* synchronized output gain ramp length (0 = unity) */
    size_t rampPos;                  /* committed frames in active ramp [0..rampFrames] */
    uint64_t statsFrames;
    uint64_t statsAbs[SPA_103_RENDER_MAX_CHANNELS];
    uint64_t statsZeroCrossings[SPA_103_RENDER_MAX_CHANNELS];
    uint32_t statsPeak[SPA_103_RENDER_MAX_CHANNELS];
    int32_t statsPrevious[SPA_103_RENDER_MAX_CHANNELS];
    int statsHavePrevious;
    int statsSilent;
    uint32_t sampleRate;
    unsigned decoderChannels;       /* what the cookie asked the decoder to produce */
    const spa_apac_codec_api_t *apacCodec;  /* the dlopen'd APAC port, kept across a switch */
    int probeFraming;               /* negotiated a codec we cannot decode: open one packet,
                                     * report how it is framed, decode nothing */
    uint32_t sourceChannels;
    uint32_t outputChannels;
    uint32_t channelLayoutTag;
    int packetFormatAPAP;          /* 1 = APAP, 0 = RTPBuffered 'bufa' */
    uint32_t currentPacketRTP;     /* RTP timestamp of packet currently draining from head */
    uint32_t inPacketOffset;       /* sample index committed within currentPacketRTP */
    uint32_t lastCommittedRTP;     /* next unplayed RTP sample after last QSA commit */
    int haveCommittedRTP;
    spa103_transport_time_t apapSeed; /* latest unwrapped APAP (value,scale,rtp) for epoch conversion */
    uint32_t apapSeedSeq;          /* 24-bit APAP sequence that populated apapSeed */
    int apapSeedPruned;            /* 1 if apapSeed's owner was pruned (epoch-only, not available media) */
    uint64_t lastCommitNs;         /* monotonic timestamp of last QSA period commit */
    int qsaDrained;                /* 1 right after confirmed QSA timeline/pause discard */
    uint32_t qsaSpanHead;
    uint32_t qsaSpanCount;
    uint64_t qsaSpanTotalFrames;
    uint64_t qsaElapsedRemNs;
    struct {
        uint32_t frames;
        uint32_t startRTP;
        uint8_t mediaValid;
    } qsaSpans[32];
    int64_t formatIndex;           /* active TLV-2 / SETUP index, corrected by cookie/PCM geometry */
    enum spa_decoded_pcm_kind decodedPcmKind;
    int64_t ignoredFormatIndex;    /* last announcement we had no decoder for, to log it once */
    uint64_t lastTransitionId;
    int haveLastTransitionId;
    uint64_t lastSourceFormatIndex;
    int haveLastSourceFormatIndex;
    uint8_t extensionMediaKind;
    int haveExtensionMediaKind;
    float extensionLoudness[3];
    int haveExtensionLoudness;
    int atmosMode;
    int heightBassMgmtEnabled;
    int heightBassMgmtLive;
    int heightBassMgmtInit;
    float heightBassMgmtMix;
    float centreFeedMix;
    float centreFeedHeadroom;
    uint8_t centreFeedProfile;
    spa_height_bass_mgmt_state_t heightBassMgmt;
    float trimCGain;
    float trimRGain;
    uint8_t lastDecodedFmt;
    /* Fixed buffered session clock (D = 1024 + 512*lookahead for SCENE, 0 for OFF)
     * plus unified SoundCheck gain timeline, packet provenance tags, and dedicated
     * 4ch native 5.1->5.1.2 height kernel. */
    uint32_t sessionDelayFrames;
    uint32_t nativeClockPos;
    uint32_t nativeClockFill;
    uint32_t upmixTailRem;
    uint32_t nativeHeightTailRem;
    float nativeDirectRing[(SPA_SCENE_LATENCY_FRAMES + SPA_SCENE_LOOKAHEAD_MAX * SCENE_MASK_HOP) * SPA_PCM_5_1_2_CHANNELS];
    float nativeGainRing[SPA_SCENE_LATENCY_FRAMES + SPA_SCENE_LOOKAHEAD_MAX * SCENE_MASK_HOP];
    uint8_t delayLane[SPA_SCENE_LATENCY_FRAMES + SPA_SCENE_LOOKAHEAD_MAX * SCENE_MASK_HOP];
    uint32_t delayTagSeq[SPA_SCENE_LATENCY_FRAMES + SPA_SCENE_LOOKAHEAD_MAX * SCENE_MASK_HOP];
    uint32_t delayTagRtp[SPA_SCENE_LATENCY_FRAMES + SPA_SCENE_LOOKAHEAD_MAX * SCENE_MASK_HOP];
    uint32_t delayTagOffset[SPA_SCENE_LATENCY_FRAMES + SPA_SCENE_LOOKAHEAD_MAX * SCENE_MASK_HOP];
    uint8_t delayTagPruned[SPA_SCENE_LATENCY_FRAMES + SPA_SCENE_LOOKAHEAD_MAX * SCENE_MASK_HOP];
    uint32_t stereoGainPos;
    float stereoGainRing[SPA_SCENE_LATENCY_FRAMES];
    struct spa_native_height nativeHeight;
    struct spa_stereo_upmix stereoUpmix;
    struct spa_scene_mask_worker sceneMaskWorker;
    int sceneMaskWorkerStarted;
    spa_soundcheck_state_t soundCheck;
    float soundCheckGain[SPA_STEREO_UPMIX_MAX_FRAMES];
} spa103_render_t;

#define SPA_HEIGHT51_MAX_DELAY_FRAMES (SPA_SCENE_LATENCY_FRAMES + SPA_SCENE_LOOKAHEAD_MAX * SCENE_MASK_HOP)

enum spa103_delay_lane {
    SPA_DELAY_LANE_NONE = 0,
    SPA_DELAY_LANE_DIRECT = 1,
    SPA_DELAY_LANE_DIRECT_NH = 2,
    SPA_DELAY_LANE_UPMIX = 3,
    SPA_DELAY_LANE_DIRECT_51 = 4,
    SPA_DELAY_LANE_DIRECT_512 = 5
};

/* Restore just the stock J525 front-to-centre feed on the clean matrix.
 * Stock L/R -> bus C is -8 dB per input. The remaining C -> bus C path
 * already supplies -3 dB, so the digital contribution is -5 dB per side.
 * Use the emitted lane: the decoder may already have switched formats. */
static inline void spa103_centre_feed(spa103_render_t *state, float *dst,
                                      uint8_t lane, int enable51, int enable512,
                                      float centreTrim)
{
    uint8_t profile;
    float target, extra, room, gain;
    if (lane == SPA_DELAY_LANE_DIRECT_512) {
        profile = SPA_BUS_FMT_5_1_2;
        target = enable512 ? 1.0f : 0.0f;
    } else if (lane == SPA_DELAY_LANE_DIRECT_51 || lane == SPA_DELAY_LANE_DIRECT_NH) {
        profile = SPA_BUS_FMT_5_1;
        target = enable51 ? 1.0f : 0.0f;
    } else {
        state->centreFeedProfile = 0;
        return;
    }
    if (state->centreFeedProfile != profile) {
        state->centreFeedProfile = profile;
        state->centreFeedMix = target;
        state->centreFeedHeadroom = 1.0f;
    } else if (state->centreFeedMix < target) {
        state->centreFeedMix += SPA_TRIM_STEP_PER_FRAME;
        if (state->centreFeedMix > target) state->centreFeedMix = target;
    } else if (state->centreFeedMix > target) {
        state->centreFeedMix -= SPA_TRIM_STEP_PER_FRAME;
        if (state->centreFeedMix < target) state->centreFeedMix = target;
    }
    if (state->centreFeedMix == 0.0f) {
        state->centreFeedHeadroom = 1.0f;
        return;
    }

    /* Native C is already trimmed. Limit only the added feed, with fast
     * attack and a 20 ms return to unity. No lookahead or linked ducking. */
    extra = (dst[0] + dst[1]) * spa_trim_db_to_gain(-5) * centreTrim * state->centreFeedMix;
    gain = state->centreFeedHeadroom + SPA_TRIM_STEP_PER_FRAME;
    if (gain > 1.0f) gain = 1.0f;
    room = 0.985f - (extra < 0.0f ? -dst[2] : dst[2]);
    if (extra != 0.0f) {
        float magnitude = extra < 0.0f ? -extra : extra;
        if (magnitude * gain > room)
            gain = room > 0.0f ? room / magnitude : 0.0f;
        dst[2] += extra * gain;
    }
    state->centreFeedHeadroom = gain;
}

static spa103_render_t spa103_render = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .readDone = PTHREAD_COND_INITIALIZER,
    .state = SPA_103_RENDER_IDLE
};

static void spa103_stereo_gain_reset_locked(void)
{
    size_t i;
    for (i = 0; i < SPA_SCENE_LATENCY_FRAMES; i++)
        spa103_render.stereoGainRing[i] = 1.0f;
    spa103_render.stereoGainPos = 0u;
}

static void spa103_qsa_spans_reset_locked(void)
{
    spa103_render.qsaSpanHead = 0u;
    spa103_render.qsaSpanCount = 0u;
    spa103_render.qsaSpanTotalFrames = 0u;
    spa103_render.qsaElapsedRemNs = 0u;
}

static void spa103_qsa_spans_age_locked(uint64_t nowNs)
{
    const uint32_t kCap = (uint32_t)(sizeof(spa103_render.qsaSpans) /
                                     sizeof(spa103_render.qsaSpans[0]));
    uint64_t dtNs, dtSec, dtSubNs, scaled, elapsedFrames;

    if (spa103_render.qsaDrained || !spa103_render.qsaSpanCount ||
        !spa_apap_lifecycle_playing(&spa103_render.lifecycle) ||
        !spa103_render.lastCommitNs || nowNs <= spa103_render.lastCommitNs)
        return;

    dtNs = nowNs - spa103_render.lastCommitNs;
    dtSec = dtNs / UINT64_C(1000000000);
    dtSubNs = dtNs % UINT64_C(1000000000);
    scaled = dtSubNs * SPA_SR + spa103_render.qsaElapsedRemNs;
    elapsedFrames = dtSec * SPA_SR + scaled / UINT64_C(1000000000);
    spa103_render.qsaElapsedRemNs = scaled % UINT64_C(1000000000);

    if (elapsedFrames >= spa103_render.qsaSpanTotalFrames) {
        spa103_qsa_spans_reset_locked();
        return;
    }
    while (elapsedFrames > 0u && spa103_render.qsaSpanCount > 0u) {
        uint32_t headIdx = spa103_render.qsaSpanHead;
        if (elapsedFrames >= spa103_render.qsaSpans[headIdx].frames) {
            elapsedFrames -= spa103_render.qsaSpans[headIdx].frames;
            spa103_render.qsaSpanTotalFrames -= spa103_render.qsaSpans[headIdx].frames;
            spa103_render.qsaSpanHead = (headIdx + 1u) % kCap;
            spa103_render.qsaSpanCount--;
        } else {
            spa103_render.qsaSpans[headIdx].frames -= (uint32_t)elapsedFrames;
            if (spa103_render.qsaSpans[headIdx].mediaValid)
                spa103_render.qsaSpans[headIdx].startRTP += (uint32_t)elapsedFrames;
            spa103_render.qsaSpanTotalFrames -= elapsedFrames;
            elapsedFrames = 0u;
        }
    }
}

static void spa103_qsa_spans_push_locked(uint32_t frames, uint32_t startRTP, uint8_t mediaValid)
{
    const uint32_t kCap = (uint32_t)(sizeof(spa103_render.qsaSpans) /
                                     sizeof(spa103_render.qsaSpans[0]));
    const uint64_t qsaMax = (uint64_t)SPA_PCM_SINK_MIN_FRAGS * SPA_PCM_SINK_PERIOD_FRAMES;
    if (!frames) return;
    if (spa103_render.qsaSpanCount > 0u) {
        uint32_t lastIdx = (spa103_render.qsaSpanHead + spa103_render.qsaSpanCount - 1u) % kCap;
        if (spa103_render.qsaSpans[lastIdx].mediaValid == mediaValid &&
            (!mediaValid ||
             spa103_render.qsaSpans[lastIdx].startRTP +
                 spa103_render.qsaSpans[lastIdx].frames == startRTP)) {
            spa103_render.qsaSpans[lastIdx].frames += frames;
            spa103_render.qsaSpanTotalFrames += frames;
        } else {
            if (spa103_render.qsaSpanCount == kCap) {
                spa103_render.qsaSpanTotalFrames -=
                    spa103_render.qsaSpans[spa103_render.qsaSpanHead].frames;
                spa103_render.qsaSpanHead = (spa103_render.qsaSpanHead + 1u) % kCap;
                spa103_render.qsaSpanCount--;
            }
            {
                uint32_t idx = (spa103_render.qsaSpanHead + spa103_render.qsaSpanCount) % kCap;
                spa103_render.qsaSpans[idx].frames = frames;
                spa103_render.qsaSpans[idx].startRTP = startRTP;
                spa103_render.qsaSpans[idx].mediaValid = mediaValid;
                spa103_render.qsaSpanCount++;
                spa103_render.qsaSpanTotalFrames += frames;
            }
        }
    } else {
        spa103_render.qsaSpanHead = 0u;
        spa103_render.qsaSpans[0].frames = frames;
        spa103_render.qsaSpans[0].startRTP = startRTP;
        spa103_render.qsaSpans[0].mediaValid = mediaValid;
        spa103_render.qsaSpanCount = 1u;
        spa103_render.qsaSpanTotalFrames = frames;
    }
    while (spa103_render.qsaSpanTotalFrames > qsaMax && spa103_render.qsaSpanCount > 0u) {
        uint64_t excess = spa103_render.qsaSpanTotalFrames - qsaMax;
        uint32_t headIdx = spa103_render.qsaSpanHead;
        if (excess >= spa103_render.qsaSpans[headIdx].frames) {
            spa103_render.qsaSpanTotalFrames -= spa103_render.qsaSpans[headIdx].frames;
            spa103_render.qsaSpanHead = (headIdx + 1u) % kCap;
            spa103_render.qsaSpanCount--;
        } else {
            spa103_render.qsaSpans[headIdx].frames -= (uint32_t)excess;
            if (spa103_render.qsaSpans[headIdx].mediaValid)
                spa103_render.qsaSpans[headIdx].startRTP += (uint32_t)excess;
            spa103_render.qsaSpanTotalFrames -= excess;
        }
    }
}

static int spa_audio_spoken_content(void);
static int spa_audio_effective_upmix_level(void);

static void spa103_reset_upmix_locked(void)
{
    spa_stereo_upmix_set_level(&spa103_render.stereoUpmix,
                               spa_audio_effective_upmix_level());
    spa_stereo_upmix_set_height_enabled(&spa103_render.stereoUpmix,
                                        __atomic_load_n(&spa_height_20, __ATOMIC_RELAXED));
    (void)spa_stereo_upmix_reset(&spa103_render.stereoUpmix);
}

static void spa103_height51_reset_locked(int resetUpmix)
{
    size_t i;
    if (spa103_render.nativeClockFill || spa103_render.nativeClockPos) {
        memset(spa103_render.nativeDirectRing, 0, sizeof(spa103_render.nativeDirectRing));
        memset(spa103_render.delayLane, 0, sizeof(spa103_render.delayLane));
        memset(spa103_render.delayTagSeq, 0, sizeof(spa103_render.delayTagSeq));
        memset(spa103_render.delayTagRtp, 0, sizeof(spa103_render.delayTagRtp));
        memset(spa103_render.delayTagOffset, 0, sizeof(spa103_render.delayTagOffset));
        memset(spa103_render.delayTagPruned, 0, sizeof(spa103_render.delayTagPruned));
    }
    for (i = 0; i < SPA_HEIGHT51_MAX_DELAY_FRAMES; i++)
        spa103_render.nativeGainRing[i] = 1.0f;
    spa103_stereo_gain_reset_locked();
    spa103_render.nativeClockPos = 0u;
    spa103_render.nativeClockFill = 0u;
    spa103_render.upmixTailRem = 0u;
    spa103_render.nativeHeightTailRem = 0u;
    spa103_render.centreFeedProfile = 0;
    spa103_render.trimCGain = 1.0f;
    spa103_render.trimRGain = 1.0f;
    spa_native_height_reset(&spa103_render.nativeHeight);
    if (resetUpmix)
        spa103_reset_upmix_locked();
}

static inline float spa103_sanitize_gain(const float *gain, size_t f)
{
    if (!gain) return 1.0f;
    {
        const float g = gain[f];
        return (g == g && g <= 1.0e6f && g >= -1.0e6f) ? g : 0.0f;
    }
}

/* Base-delay SoundCheck gain by SPA_SCENE_LATENCY_FRAMES (1024) for stereo SCENE routes;
 * stereo_upmix's internal look_gain_ring adds 512*lookahead -> exact D alignment. */
static const float *spa103_delay_stereo_gain_locked(const float *gain, size_t run,
                                                    float *outGain)
{
    size_t f;
    if (spa103_render.sessionDelayFrames == 0u ||
        spa103_render.stereoUpmix.config.backend != SPA_STEREO_UPMIX_SCENE)
        return gain;
    for (f = 0; f < run; f++) {
        const uint32_t pos = spa103_render.stereoGainPos;
        outGain[f] = spa103_render.stereoGainRing[pos];
        spa103_render.stereoGainRing[pos] = spa103_sanitize_gain(gain, f);
        if (++spa103_render.stereoGainPos >= SPA_SCENE_LATENCY_FRAMES)
            spa103_render.stereoGainPos = 0u;
    }
    return outGain;
}

/* Advance the fixed D-frame buffered session clock by `run` frames (strict 1-in, 1-out):
 * pushes unscaled direct/fallback PCM, SoundCheck gain, lane id and packet tags, and emits
 * the aligned [n - D] direct PCM (scaled by g[n - D]), lane id, tags, pruned flags and gain. */
static void spa103_clock_advance_locked(const float *directIn, unsigned channels, size_t run,
                                        const float *rawGain, uint8_t curLane,
                                        uint32_t packetSequence, uint32_t packetRTP,
                                        uint32_t sourceOffsetBase,
                                        float *directOut, float *alignedGainOut,
                                        uint8_t *outLane, uint32_t *outSeq,
                                        uint32_t *outRtp, uint32_t *outOffset,
                                        uint8_t *outMediaValid, uint8_t *outPruned)
{
    uint32_t D = spa103_render.sessionDelayFrames;
    size_t f;
    unsigned c;
    if (D == 0u) {
        for (f = 0; f < run; f++) {
            const float g = spa103_sanitize_gain(rawGain, f);
            if (alignedGainOut) alignedGainOut[f] = g;
            outLane[f] = curLane;
            outSeq[f] = packetSequence;
            outRtp[f] = packetRTP;
            if (outOffset) outOffset[f] = sourceOffsetBase + (uint32_t)f;
            if (outMediaValid) outMediaValid[f] = curLane != (uint8_t)SPA_DELAY_LANE_NONE ? 1u : 0u;
            outPruned[f] = 0u;
            for (c = 0; c < channels; c++)
                directOut[f * channels + c] = directIn[f * channels + c] * g;
        }
        return;
    }
    if (D > SPA_HEIGHT51_MAX_DELAY_FRAMES) D = SPA_HEIGHT51_MAX_DELAY_FRAMES;
    for (f = 0; f < run; f++) {
        const float *s = directIn + f * channels;
        float *d = directOut + f * channels;
        const uint32_t pos = spa103_render.nativeClockPos;
        float *slot = spa103_render.nativeDirectRing + pos * SPA_PCM_5_1_2_CHANNELS;
        const int ready = spa103_render.nativeClockFill >= D;
        const float g_out = ready ? spa103_render.nativeGainRing[pos] : 1.0f;
        const float g_in = spa103_sanitize_gain(rawGain, f);
        const uint8_t emittedLane = ready ? spa103_render.delayLane[pos]
                                          : (uint8_t)SPA_DELAY_LANE_NONE;

        if (alignedGainOut) alignedGainOut[f] = g_out;
        outLane[f] = emittedLane;
        outSeq[f] = ready ? spa103_render.delayTagSeq[pos] : packetSequence;
        outRtp[f] = ready ? spa103_render.delayTagRtp[pos] : packetRTP;
        if (outOffset) outOffset[f] = ready ? spa103_render.delayTagOffset[pos] : 0u;
        if (outMediaValid)
            outMediaValid[f] = (ready && emittedLane != (uint8_t)SPA_DELAY_LANE_NONE) ? 1u : 0u;
        outPruned[f] = ready ? spa103_render.delayTagPruned[pos] : 0u;
        for (c = 0; c < channels; c++) {
            const float delayed = ready ? slot[c] : 0.0f;
            slot[c] = s[c];
            d[c] = delayed * g_out;
        }
        for (; c < SPA_PCM_5_1_2_CHANNELS; c++) slot[c] = 0.0f;
        spa103_render.nativeGainRing[pos] = g_in;
        spa103_render.delayLane[pos] = curLane;
        spa103_render.delayTagSeq[pos] = packetSequence;
        spa103_render.delayTagRtp[pos] = packetRTP;
        spa103_render.delayTagOffset[pos] = sourceOffsetBase + (uint32_t)f;
        spa103_render.delayTagPruned[pos] = 0u;
        if (++spa103_render.nativeClockPos >= D) spa103_render.nativeClockPos = 0u;
        if (spa103_render.nativeClockFill < D) spa103_render.nativeClockFill++;
    }
}

static void spa103_report_format_locked(uint8_t fmt)
{
    spa103_render.lastDecodedFmt = fmt;
    spa_audio_format_notify(fmt);
}

/* FLUSH and generation teardown may rewrite/free the ring, so they wait until
 * the in-flight QSA call commits or releases its reservation.  pthread_cond_wait
 * releases render.lock while QSA runs; the audio path never enters QSA while
 * holding this mutex. */
static void spa103_render_wait_for_read_locked(void)
{
    while (spa103_render.reservedReadFrames)
        pthread_cond_wait(&spa103_render.readDone, &spa103_render.lock);
}

/* SCENE: the mask net's weight blob, AUDIO_SCENE_MASK_BLOB (default: none =
 * spatial only).  The file is the memory image of struct scene_mask_weights
 * (scene_mask.h): exact size and magic here, the dimensions again in the
 * config setter.  Loaded once from audio_init(), never
 * from the sink params path. */
static struct scene_mask_weights spa_scene_mask_blob_value;
static int spa_scene_mask_blob_status = -1;

static void spa_scene_mask_blob_init_once(void)
{
    const char *path = getenv(SPA_AUDIO_SCENE_MASK_BLOB_ENV);
    unsigned char hdr[36];
    FILE *file;
    size_t got = 0;
    int extra = EOF;
    int embedded = 0;

    if (!path || !path[0]) return;
    file = fopen(path, "rb");
    if (!file) {
        LOG_ERROR(LOG_MODULE, "SCENE: mask blob unreadable path=%s errno=%d; running without a mask",
                  path, errno);
        return;
    }
    if (fread(hdr, 1, sizeof(hdr), file) == sizeof(hdr) &&
        (memcmp(hdr, SVOC_MAGIC, 8) == 0 || memcmp(hdr, SVOC2_MAGIC, 8) == 0)) {
        /* Unified SCNSPLT1/SCNSPLT2 carrier embeds the exact 32,544-byte SMSKNET1 trunk at offset 36. */
        embedded = 1;
        got = fread(&spa_scene_mask_blob_value, 1, sizeof(spa_scene_mask_blob_value), file);
    } else {
        rewind(file);
        got = fread(&spa_scene_mask_blob_value, 1, sizeof(spa_scene_mask_blob_value), file);
        extra = fgetc(file);
    }
    if (ferror(file)) {
        fclose(file);
        memset(&spa_scene_mask_blob_value, 0, sizeof(spa_scene_mask_blob_value));
        LOG_ERROR(LOG_MODULE, "SCENE: mask blob read error path=%s; running without a mask", path);
        return;
    }
    fclose(file);
    /* weights_valid also refuses NaN/Inf weights and a zero feat_std: a
     * corrupt file of the right size would otherwise stick NaN into the net. */
    if (got != sizeof(spa_scene_mask_blob_value) || (!embedded && extra != EOF) ||
        !scene_mask_weights_valid(&spa_scene_mask_blob_value)) {
        LOG_ERROR(LOG_MODULE, "SCENE: mask blob rejected path=%s bytes=%u%s (expected %u bytes of %s or embedded trunk with finite weights); running without a mask",
                  path, (unsigned)got, (!embedded && extra != EOF) ? "+" : "",
                  (unsigned)sizeof(spa_scene_mask_blob_value), SMASK_MAGIC);
        memset(&spa_scene_mask_blob_value, 0, sizeof(spa_scene_mask_blob_value));
        return;
    }
    spa_scene_mask_blob_status = 0;
    LOG_WARN(LOG_MODULE, "SCENE: mask net ready path=%s bytes=%u%s",
             path, (unsigned)got, embedded ? " (embedded trunk)" : "");
}

static const struct scene_mask_weights *spa_scene_runtime_mask_blob(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, spa_scene_mask_blob_init_once);
    return spa_scene_mask_blob_status == 0 ? &spa_scene_mask_blob_value : NULL;
}

/* SCENE: the single split net's blob, AUDIO_SCENE_VOC_BLOB (default: none = net c's own
 * vocal row drives the centre).  Read once; every worker builds its own net from it
 * (scene_voc_init validates magic, widths, size and finiteness). */
static unsigned char spa_scene_voc_blob_value[SVOC_BLOB_BYTES] SMASK_ALIGN16;
static size_t spa_scene_voc_blob_len = 0;
static int spa_scene_voc_blob_status = -1;

static void spa_scene_voc_blob_init_once(void)
{
    const char *path = getenv(SPA_AUDIO_SCENE_VOC_BLOB_ENV);
    FILE *file;
    size_t got;
    int extra;

    if (!path || !path[0]) return;
    file = fopen(path, "rb");
    if (!file) {
        LOG_ERROR(LOG_MODULE, "SCENE: vocal net blob unreadable path=%s errno=%d; the centre keeps net c's vocal row", path, errno);
        return;
    }
    got = fread(spa_scene_voc_blob_value, 1, sizeof(spa_scene_voc_blob_value), file);
    if (ferror(file)) {
        fclose(file);
        LOG_ERROR(LOG_MODULE, "SCENE: vocal net blob read error path=%s; the centre keeps net c's vocal row", path);
        return;
    }
    extra = fgetc(file);
    if (ferror(file)) {
        fclose(file);
        LOG_ERROR(LOG_MODULE, "SCENE: vocal net blob trailing read error path=%s; the centre keeps net c's vocal row", path);
        return;
    }
    fclose(file);
    if (got < 36u || extra != EOF) {
        LOG_ERROR(LOG_MODULE, "SCENE: vocal net blob rejected path=%s bytes=%u%s (max %u); the centre keeps net c's vocal row",
                  path, (unsigned)got, extra != EOF ? "+" : "", (unsigned)sizeof(spa_scene_voc_blob_value));
        return;
    }
    spa_scene_voc_blob_len = got;
    spa_scene_voc_blob_status = 0;
    LOG_WARN(LOG_MODULE, "SCENE: vocal net blob read path=%s bytes=%u", path, (unsigned)got);
}

static struct scene_voc spa_scene_voc_103, spa_scene_voc_rt;   /* caller-owned stream state */

/* An initialised vocal net in `voc` (one per worker: it holds stream state), or NULL. */
static struct scene_voc *spa_scene_voc_for_worker(struct scene_voc *voc,
                                                 const struct spa_stereo_upmix_config *upmix,
                                                 const char *path)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, spa_scene_voc_blob_init_once);
    if (spa_scene_voc_blob_status != 0) return NULL;
    if (scene_voc_init(voc, spa_scene_voc_blob_value, spa_scene_voc_blob_len) != 0) {
        LOG_ERROR(LOG_MODULE, "SCENE: vocal net blob is not one this build runs (magic, widths or a non-finite weight); the centre keeps net c's vocal row");
        return NULL;
    }
    if (voc->version == 2 && upmix->profile != SPA_UPMIX_PROFILE_CLEAR_512) {
        LOG_WARN(LOG_MODULE, "SCENE: SCNSPLT2 vocal net is clear_512-only; %s keeps net c on stock_51", path);
        return NULL;
    }
    if (voc->late && (!strcmp(path, "rt") || upmix->scene_lookahead < (uint32_t)voc->late + 3u)) {
        LOG_WARN(LOG_MODULE, "SCENE: split net K=%d requires buffered look-ahead >=%d controls; %s keeps net c",
                 voc->late, voc->late + 3, path);
        return NULL;
    }
    return voc;
}

/* SCENE: the blob onto an upmix config (NULL = no mask); the setter validates. */
static void spa_apply_scene_mask_blob(struct spa_stereo_upmix_config *upmix)
{
    const struct scene_mask_weights *blob = spa_scene_runtime_mask_blob();

    spa_stereo_upmix_config_set_scene_mask_blob(upmix, blob, blob ? sizeof(*blob) : 0u);
}

/* SCENE: the mask net on its worker (scene_mask_worker.h; priority 17)
 * when a blob is loaded.  A worker already running (the realtime path keeps its
 * one across re-params) is reused; one that fails to start falls back to
 * spatial-only (never running the 193 KB net on the audio thread).  Not on the
 * audio thread (scene_mask_init builds tables). */
static void spa_scene_mask_worker_attach(struct spa_scene_mask_worker *worker, int *started,
                                         struct spa_stereo_upmix_config *upmix,
                                         const char *path, struct scene_voc *voc)
{
    if (!*started) {
        struct scene_voc *split = spa_scene_voc_for_worker(voc, upmix, path);
        if (!upmix->scene_mask_blob && !split) return;
        if (spa_scene_mask_worker_start_voc(worker, upmix->scene_mask_blob, split, 1u, 17) != 0) {
            LOG_WARN(LOG_MODULE,
                     "audio upmix %s: scene mask worker failed to start; "
                     "running spatial-only without mask net",
                     path);
            upmix->scene_mask_blob = NULL;
            return;
        }
        *started = 1;
    }
    spa_stereo_upmix_config_set_scene_mask_provider(upmix, spa_scene_mask_worker_provider(worker));
    upmix->scene_mask_blob = NULL;
}

static void spa_scene_mask_worker_log_stop(struct spa_scene_mask_worker *worker, const char *path)
{
    struct spa_scene_mask_worker_stats stats;

    spa_scene_mask_worker_get_stats(worker, &stats);
    if (!stats.submitted && !stats.busy) return;
    LOG_WARN(LOG_MODULE,
             "audio upmix %s: scene mask worker stopped rows=%u/%u skipped=%u stale=%u superseded=%u resets=%u",
             path, (unsigned)stats.completed, (unsigned)stats.submitted, (unsigned)stats.busy,
             (unsigned)stats.stale_discarded, (unsigned)stats.superseded, (unsigned)stats.resets);
}

static const char *spa103_render_state_name(int state)
{
    switch (state) {
    case SPA_103_RENDER_IDLE:                return "idle";
    case SPA_103_RENDER_WAITING:             return "waiting-for-cookie";
    case SPA_103_RENDER_RUNNING:             return "running";
    case SPA_103_RENDER_NO_KEY:              return "no-key";
    case SPA_103_RENDER_UNSUPPORTED_FORMAT:  return "unsupported-format";
    case SPA_103_RENDER_UNSUPPORTED_LAYOUT:  return "unsupported-layout";
    case SPA_103_RENDER_COOKIE_FAILED:       return "cookie-failed";
    case SPA_103_RENDER_NO_MEMORY:           return "no-memory";
    case SPA_103_RENDER_NO_DECODER:          return "decoder-unavailable";
    case SPA_103_RENDER_TRANSPORT_FAILED:    return "transport-failed";
    default:                                 return "?";
    }
}

static const char *spa_stereo_upmix_backend_name(enum spa_stereo_upmix_backend backend)
{
    switch (backend) {
    case SPA_STEREO_UPMIX_OFF:           return "off";
    case SPA_STEREO_UPMIX_SCENE:         return "scene";
    default:                             return "?";
    }
}

static const char *spa103_decoded_pcm_kind_name(enum spa_decoded_pcm_kind kind)
{
    switch (kind) {
    case SPA_DECODED_PCM_STEREO:       return "stereo";
    case SPA_DECODED_PCM_APAC_5_1:     return "APAC-5.1";
    case SPA_DECODED_PCM_APAC_5_1_2:   return "APAC-5.1.2";
    default:                           return "other";
    }
}

static const spa_apac_codec_api_t *spa103_alternate_codec(const spa_apac_codec_api_t *current);

static const spa_apac_codec_api_t *spa103_codec_for_index(int64_t index);

/* Called with the receiver lock NOT held. Returns kNoMemoryErr if any ring or
 * tag allocation failed so SETUP cleans up instead of publishing a dead port. */
static int spa103_render_start(uint32_t generation, int64_t formatIndex, int haveKey,
                                int packetFormatAPAP,
                                size_t compressedBufferBytes,
                                int haveSoundCheckTarget,
                                uint8_t soundCheckMediaKind,
                                int soundCheckTargetDb)
{
    const spa_audio_config_t *config = spa_audio_config();
    const char *codecPath = 0;
    struct spa_stereo_upmix_config upmixConfig;
    enum spa_stereo_upmix_backend activeUpmixBackend;
    uint32_t activeFrontGainQ15, activeLfeGainQ15;
    int activeLfeAssist;
    uint32_t outputChannels =
        config->atmos && config->atmosMode == SPA_ATMOS_PASSTHROUGH ?
        SPA_PCM_5_1_2_CHANNELS : SPA_PCM_5_1_CHANNELS;
    int state, upmixStatus;

    /* SETUP owns one complete render generation.  The preceding receiver is
     * already stopped, so retire its controller before publishing a new one. */
    spa_scene_mask_worker_stop(&spa103_render.sceneMaskWorker);
    spa103_render.sceneMaskWorkerStarted = 0;

    pthread_mutex_lock(&spa103_render.lock);
    spa103_render_wait_for_read_locked();
    spa103_render.generation = generation;
    if (spa103_render.decoder && spa103_render.codec) {
        spa103_render.codec->destroy(spa103_render.decoder);
        spa103_render.decoder = 0;
    }
    /* Two decoders, chosen by the negotiated index.  APAC comes from the optional library that
     * is dlopen'd; AAC-LC is compiled in, because libNmeSDK is already in dio_manager's
     * DT_NEEDED and exports every Cinemo entry point by name. */
    spa103_render.apacCodec = spa_apac_runtime_load(&codecPath);
    spa103_render.codec = spa103_codec_for_index(formatIndex);
    if (spa103_render.codec && spa103_render.codec != spa103_render.apacCodec)
        codecPath = "built-in (Cinemo AAC-LC)";
    free(spa103_render.ring);
    free(spa103_render.ringSequence);
    free(spa103_render.ringRTP);
    free(spa103_render.ringSampleOffset);
    free(spa103_render.ringMediaValid);
    spa_apap_lifecycle_dispose(&spa103_render.lifecycle);
    spa103_render.ring = (int32_t *)malloc((size_t)spa103_ring_frames() *
                                           outputChannels * sizeof(int32_t));
    spa103_render.ringSequence = (uint32_t *)malloc(
        (size_t)spa103_ring_frames() * sizeof(uint32_t));
    spa103_render.ringRTP = (uint32_t *)malloc(
        (size_t)spa103_ring_frames() * sizeof(uint32_t));
    spa103_render.ringSampleOffset = (uint32_t *)malloc(
        (size_t)spa103_ring_frames() * sizeof(uint32_t));
    spa103_render.ringMediaValid = (uint8_t *)malloc(
        (size_t)spa103_ring_frames() * sizeof(uint8_t));
    spa_apap_lifecycle_init(&spa103_render.lifecycle,
                            compressedBufferBytes);
    LOG_INFO(LOG_MODULE,
             "buffer103: ring %u frames (%u ms), backpressure at %u (%u ms), "
             "first serve after %u (%u ms), post-flush after %u (%u ms)",
             spa103_ring_frames(), spa103_ring_frames() * 1000u / SPA_SR,
             spa103_high_frames(), spa103_high_frames() * 1000u / SPA_SR,
             spa103_prime_frames(), spa103_prime_frames() * 1000u / SPA_SR,
             spa103_reprime_frames(), spa103_reprime_frames() * 1000u / SPA_SR);
    spa103_render.head = 0;
    spa103_render.fill = 0;
    spa103_render.reservedReadFrames = 0;
    spa103_render.qsaCutPendingGen = 0;
    spa103_render.qsaCutPendingCount = 0;
    spa103_render.apapSeedSeq = 0;
    spa103_render.apapSeedPruned = 0;
    spa103_render.qsaDrained = 1;
    spa103_qsa_spans_reset_locked();
    spa103_render.primed = 0;
    spa103_render.primeTargetFrames = spa103_prime_frames();
    spa103_render.rampFrames = SPA_103_RESUME_RAMP_FRAMES;
    spa103_render.rampPos = 0;
    spa103_render.framesIn = 0;
    spa103_render.framesOut = 0;
    spa103_render.dropped = 0;
    spa103_render.authFailed = 0;
    spa103_render.tlvFailed = 0;
    spa103_render.decodeCalls = 0;
    spa103_render.decodeFailed = 0;
    spa103_render.zeroFrameDecodes = 0;
    spa103_render.stateOnlyPackets = 0;
    spa103_render.sequenceGaps = 0;
    spa103_render.lastSequence = 0;
    spa103_render.haveLastSequence = 0;
    spa103_render.upmixFailed = 0;
    spa103_render.formatAnnouncements = 0;
    spa103_render.formatSwitches = 0;
    spa103_render.samplesPerFrameMismatches = 0;
    spa103_render.transitionAnnouncements = 0;
    spa103_render.sourceFormatAnnouncements = 0;
    spa103_render.tracerAnnouncements = 0;
    spa103_render.unknownExtensionFields = 0;
    spa103_render.statsFrames = 0;
    memset(spa103_render.statsAbs, 0, sizeof(spa103_render.statsAbs));
    memset(spa103_render.statsZeroCrossings, 0,
           sizeof(spa103_render.statsZeroCrossings));
    memset(spa103_render.statsPeak, 0, sizeof(spa103_render.statsPeak));
    memset(spa103_render.statsPrevious, 0, sizeof(spa103_render.statsPrevious));
    spa103_render.statsHavePrevious = 0;
    spa103_render.statsSilent = 0;
    spa103_render.foldReduction = 0.0f;
    spa103_render.railReduction = 0.0f;
    spa103_render.cookieId = 0;
    spa103_render.haveCookieId = 0;
    spa103_render.sampleRate = 0;
    spa103_render.sourceChannels = 0;
    spa103_render.outputChannels = outputChannels;
    spa103_render.channelLayoutTag = 0;
    spa103_render.packetFormatAPAP = packetFormatAPAP ? 1 : 0;
    spa103_render.currentPacketRTP = 0;
    spa103_render.inPacketOffset = 0;
    spa103_render.lastCommittedRTP = 0;
    memset(&spa103_render.apapSeed, 0, sizeof(spa103_render.apapSeed));
    spa103_render.apapSeedSeq = 0;
    spa103_render.apapSeedPruned = 0;
    spa103_render.haveCommittedRTP = 0;
    spa103_render.lastCommitNs = 0;
    spa103_render.qsaDrained = 1;
    spa103_qsa_spans_reset_locked();
    spa103_render.formatIndex = formatIndex;
    spa103_render.decodedPcmKind = SPA_DECODED_PCM_OTHER;
    spa103_render.ignoredFormatIndex = -1;
    spa103_render.haveLastTransitionId = 0;
    spa103_render.haveLastSourceFormatIndex = 0;
    spa103_render.haveExtensionMediaKind = 0;
    spa103_render.haveExtensionLoudness = 0;
    spa103_render.probeFraming = 0;
    spa103_render.atmosMode = config->atmosMode;
    spa103_render.heightBassMgmtEnabled =
        (outputChannels == SPA_PCM_5_1_2_CHANNELS && config->heightBassMgmt) ? 1 : 0;
    spa103_render.heightBassMgmtLive = 0;
    spa103_render.heightBassMgmtInit = 0;
    spa103_render.heightBassMgmtMix = 0.0f;
    spa_height_bass_mgmt_reset(&spa103_render.heightBassMgmt);
    spa103_render.lastDecodedFmt = SPA_BUS_FMT_NONE;
    spa103_height51_reset_locked(0);
    spa_soundcheck_init(&spa103_render.soundCheck, &config->soundCheck,
                        haveSoundCheckTarget, soundCheckMediaKind,
                        soundCheckTargetDb);

    spa_stereo_upmix_default_config(&upmixConfig);
    upmixConfig.backend = config->stereoUpmixBackend;
    upmixConfig.lfe_gain_q15 = config->stereoLfeGainQ15;
    spa_stereo_upmix_config_set_vehicle_scene(&upmixConfig);
    spa_env_upmix_profile(&upmixConfig, outputChannels);
    spa_env_rear_floor(&upmixConfig);
    spa_env_centre_gate(&upmixConfig);
    spa_env_bleed_cancel(&upmixConfig);
    spa_env_scene_lookahead(&upmixConfig);
    (void)spa_settings_reload();
    upmixConfig.level = spa_audio_effective_upmix_level();
    if (upmixConfig.backend == SPA_STEREO_UPMIX_SCENE) {
        spa_apply_scene_mask_blob(&upmixConfig);
        spa_scene_mask_worker_attach(&spa103_render.sceneMaskWorker,
                                     &spa103_render.sceneMaskWorkerStarted,
                                     &upmixConfig, "103", &spa_scene_voc_103);
    }
    spa_stereo_upmix_config_set_lfe(
        &upmixConfig,
        config->stereoLfeAssist &&
        upmixConfig.backend != SPA_STEREO_UPMIX_OFF);
    /* OFF is an exact compatibility bypass, including the front samples. */
    if (upmixConfig.backend == SPA_STEREO_UPMIX_OFF) {
        upmixConfig.front_gain_q15 = 32768u;
    }
    upmixStatus = spa_stereo_upmix_init(&spa103_render.stereoUpmix,
                                        &upmixConfig);
    if (upmixStatus != SPA_STEREO_UPMIX_OK) {
        spa_scene_mask_worker_stop(&spa103_render.sceneMaskWorker);
        spa103_render.sceneMaskWorkerStarted = 0;
        upmixConfig.backend = SPA_STEREO_UPMIX_OFF;
        spa_stereo_upmix_config_set_lfe(&upmixConfig, 0);
        upmixConfig.front_gain_q15 = 32768u;
        (void)spa_stereo_upmix_init(&spa103_render.stereoUpmix,
                                    &upmixConfig);
    }
    spa_stereo_upmix_set_height_enabled(&spa103_render.stereoUpmix,
                                        __atomic_load_n(&spa_height_20, __ATOMIC_RELAXED));
    /* Freeze buffered session delay D at SETUP (never changes on live height/level toggles). */
    spa103_render.sessionDelayFrames =
        (spa103_render.stereoUpmix.config.backend == SPA_STEREO_UPMIX_SCENE)
        ? spa_stereo_upmix_scene_latency_frames(&spa103_render.stereoUpmix.config) : 0u;
    spa_native_height_init(&spa103_render.nativeHeight,
                           spa103_render.stereoUpmix.config.scene_lookahead);
    spa103_height51_reset_locked(0);
    activeUpmixBackend = spa103_render.stereoUpmix.config.backend;
    activeFrontGainQ15 = spa103_render.stereoUpmix.config.front_gain_q15;
    activeLfeAssist = spa103_render.stereoUpmix.config.lfe_enabled != 0;
    activeLfeGainQ15 = activeLfeAssist ?
        spa103_render.stereoUpmix.config.lfe_gain_q15 : 0;

    if (!spa103_render.ring || !spa103_render.ringSequence ||
        !spa103_render.ringRTP || !spa103_render.ringSampleOffset ||
        !spa103_render.ringMediaValid)
        state = SPA_103_RENDER_NO_MEMORY;
    else if (formatIndex != SPA_AAC_LC_44K_STEREO &&
             formatIndex != SPA_AAC_LC_48K_STEREO &&
             formatIndex != SPA_APAC_48K_STEREO &&
             formatIndex != SPA_APAC_48K_5_1 &&
             formatIndex != SPA_APAC_48K_5_1_2)
        state = SPA_103_RENDER_UNSUPPORTED_FORMAT;
    else if (!spa103_render.codec)
        state = SPA_103_RENDER_NO_DECODER;
    else if (!haveKey)
        state = SPA_103_RENDER_NO_KEY;
    else
        state = SPA_103_RENDER_WAITING;
    spa103_render.state = state;
    pthread_mutex_unlock(&spa103_render.lock);

    LOG_INFO(LOG_MODULE,
             "buffer103: render %s formatIndex=%lld key=%s output=%uch atmosMode=%s heightBm=%s "
             "stereoUpmix=%s profile=%s/%uch frontGainQ15=%u sceneMask=%s stereoLfe=%s lfeGainQ15=%u "
             "soundCheck=%s target=%s%ddB/kind%u "
             "fallback=%d limiter=%d compressedQueueLimit=%u initialRate=0",
             spa103_render_state_name(state), (long long)formatIndex,
             haveKey ? "yes" : "no", (unsigned)outputChannels,
             config->atmosMode == SPA_ATMOS_DOWNMIX ? "downmix" :
             config->atmosMode == SPA_ATMOS_DROP ? "drop" : "passthrough",
             spa103_render.heightBassMgmtEnabled ? "on" : "off",
             spa_stereo_upmix_backend_name(activeUpmixBackend),
             spa_upmix_profile_name(spa103_render.stereoUpmix.config.profile),
             (unsigned)spa103_render.stereoUpmix.config.output_channels,
             (unsigned)activeFrontGainQ15,
             activeUpmixBackend != SPA_STEREO_UPMIX_SCENE ? "off" :
             spa103_render.stereoUpmix.config.scene_mask_provider ? "worker" :
             spa103_render.stereoUpmix.config.scene_mask_blob ? "sync" : "none",
             activeLfeAssist ? "assist" : "off",
             (unsigned)activeLfeGainQ15,
             config->soundCheck.enabled ? "on" : "off",
             haveSoundCheckTarget ? "" : "absent/",
             soundCheckTargetDb, (unsigned)soundCheckMediaKind,
             config->soundCheck.fallbackMode,
             config->soundCheck.limiterMode,
             (unsigned)compressedBufferBytes);
    STATE_TRACE("BUFFERED_RENDER_START",
                "setup_index=%lld state=%s key=%d output_channels=%u "
                "upmix=%s lfe=%d soundcheck=%d "
                "soundcheck_target_present=%d soundcheck_target_db=%d "
                "soundcheck_media_kind=%u initial_rate=0 "
                "compressed_limit=%u",
                (long long)formatIndex, spa103_render_state_name(state),
                haveKey ? 1 : 0, (unsigned)outputChannels,
                spa_stereo_upmix_backend_name(activeUpmixBackend),
                activeLfeAssist ? 1 : 0,
                config->soundCheck.enabled ? 1 : 0,
                haveSoundCheckTarget ? 1 : 0, soundCheckTargetDb,
                (unsigned)soundCheckMediaKind,
                (unsigned)compressedBufferBytes);
    if (upmixStatus != SPA_STEREO_UPMIX_OK)
        LOG_ERROR(LOG_MODULE,
                  "buffer103: stereo upmix init failed status=%d; exact L/R passthrough retained",
                  upmixStatus);
    if (state == SPA_103_RENDER_NO_DECODER)
        LOG_ERROR(LOG_MODULE,
                  "buffer103: optional APAC codec unavailable/rejected at %s; capture continues",
                  codecPath ? codecPath : "<unknown>");
    return state == SPA_103_RENDER_NO_MEMORY ? kNoMemoryErr : 0;
}

static void spa103_render_stop(void)
{
    uint64_t formatAnnouncements, formatSwitches;
    uint64_t framesIn, framesOut, dropped, authFailed, tlvFailed;
    uint64_t decodeCalls, decodeFailed, zeroFrameDecodes;
    uint64_t stateOnlyPackets, sequenceGaps, upmixFailed;
    uint64_t spfMismatches, transitions, sourceFormats, tracers, unknownFields;
    uint64_t soundCheckUpdates, soundCheckRejected, legacySoundCheck;
    uint64_t fallbackUpdates, limitedFrames;
    uint64_t flushDropped, queueAllocationFailures;
    size_t compressedPackets, compressedBytes;
    int64_t finalFormatIndex;

    pthread_mutex_lock(&spa103_render.lock);
    spa103_render.generation = 0;
    pthread_cond_broadcast(&spa103_render.readDone);
    spa103_render_wait_for_read_locked();
    formatAnnouncements = spa103_render.formatAnnouncements;
    formatSwitches = spa103_render.formatSwitches;
    framesIn = spa103_render.framesIn;
    framesOut = spa103_render.framesOut;
    dropped = spa103_render.dropped;
    authFailed = spa103_render.authFailed;
    tlvFailed = spa103_render.tlvFailed;
    decodeCalls = spa103_render.decodeCalls;
    decodeFailed = spa103_render.decodeFailed;
    zeroFrameDecodes = spa103_render.zeroFrameDecodes;
    stateOnlyPackets = spa103_render.stateOnlyPackets;
    sequenceGaps = spa103_render.sequenceGaps;
    upmixFailed = spa103_render.upmixFailed;
    spfMismatches = spa103_render.samplesPerFrameMismatches;
    transitions = spa103_render.transitionAnnouncements;
    sourceFormats = spa103_render.sourceFormatAnnouncements;
    tracers = spa103_render.tracerAnnouncements;
    unknownFields = spa103_render.unknownExtensionFields;
    soundCheckUpdates = spa103_render.soundCheck.metadataUpdates;
    soundCheckRejected = spa103_render.soundCheck.metadataRejected;
    legacySoundCheck = spa103_render.soundCheck.legacyRecords;
    fallbackUpdates = spa103_render.soundCheck.fallbackUpdates;
    limitedFrames = spa103_render.soundCheck.limitedFrames;
    flushDropped = spa103_render.lifecycle.total_flush_dropped;
    queueAllocationFailures = spa103_render.lifecycle.allocation_failures;
    compressedPackets = spa103_render.lifecycle.queued_packets;
    compressedBytes = spa103_render.lifecycle.queued_bytes;
    finalFormatIndex = spa103_render.formatIndex;
    if (spa103_render.decoder && spa103_render.codec) {
        spa103_render.codec->destroy(spa103_render.decoder);
        spa103_render.decoder = 0;
    }
    spa103_reset_upmix_locked();
    spa103_render.upmixLive = spa103_render.upmixResetPending = 0;
    spa103_height51_reset_locked(0);
    spa103_report_format_locked(SPA_BUS_FMT_NONE);
    free(spa103_render.ring);
    free(spa103_render.ringSequence);
    free(spa103_render.ringRTP);
    free(spa103_render.ringSampleOffset);
    free(spa103_render.ringMediaValid);
    spa_apap_lifecycle_dispose(&spa103_render.lifecycle);
    spa103_render.ring = 0;
    spa103_render.ringSequence = 0;
    spa103_render.ringRTP = 0;
    spa103_render.ringSampleOffset = 0;
    spa103_render.ringMediaValid = 0;
    spa103_render.head = 0;
    spa103_render.fill = 0;
    spa103_render.reservedReadFrames = 0;
    spa103_render.qsaCutPendingGen = 0;
    spa103_render.qsaCutPendingCount = 0;
    spa103_render.apapSeedSeq = 0;
    spa103_render.apapSeedPruned = 0;
    spa103_render.qsaDrained = 1;
    spa103_qsa_spans_reset_locked();
    spa103_render.primed = 0;
    spa103_render.primeTargetFrames = 0;
    spa103_render.state = SPA_103_RENDER_IDLE;
    pthread_mutex_unlock(&spa103_render.lock);
    spa_scene_mask_worker_stop(&spa103_render.sceneMaskWorker);
    spa103_render.sceneMaskWorkerStarted = 0;
    spa_scene_mask_worker_log_stop(&spa103_render.sceneMaskWorker, "103");
    LOG_INFO(LOG_MODULE,
             "buffer103: render stopped finalFormatIndex=%lld formatAnnouncements=%llu "
             "formatSwitches=%llu soundCheck=%llu/%llu fallback=%llu limited=%llu "
             "queued=%u/%uB flushDropped=%llu queueAllocFail=%llu",
             (long long)finalFormatIndex, (unsigned long long)formatAnnouncements,
             (unsigned long long)formatSwitches,
             (unsigned long long)soundCheckUpdates,
             (unsigned long long)soundCheckRejected,
             (unsigned long long)fallbackUpdates,
             (unsigned long long)limitedFrames,
             (unsigned)compressedPackets, (unsigned)compressedBytes,
             (unsigned long long)flushDropped,
             (unsigned long long)queueAllocationFailures);
    STATE_TRACE("BUFFERED_RENDER_STOP",
                "final_index=%lld format_announcements=%llu format_switches=%llu "
                "frames_in=%llu frames_out=%llu dropped=%llu auth_fail=%llu "
                "tlv_fail=%llu decode_calls=%llu decode_fail=%llu zero_pcm=%llu "
                "state_only=%llu sequence_gaps=%llu upmix_fail=%llu "
                "spf_mismatch=%llu transitions=%llu source_formats=%llu "
                "tracers=%llu unknown_tlvs=%llu soundcheck_updates=%llu "
                "soundcheck_rejected=%llu legacy_soundcheck_records=%llu "
                "fallback_updates=%llu limited_frames=%llu "
                "queued_packets=%u queued_bytes=%u flush_dropped=%llu "
                "queue_alloc_fail=%llu",
                (long long)finalFormatIndex,
                (unsigned long long)formatAnnouncements,
                (unsigned long long)formatSwitches,
                (unsigned long long)framesIn,
                (unsigned long long)framesOut,
                (unsigned long long)dropped,
                (unsigned long long)authFailed,
                (unsigned long long)tlvFailed,
                (unsigned long long)decodeCalls,
                (unsigned long long)decodeFailed,
                (unsigned long long)zeroFrameDecodes,
                (unsigned long long)stateOnlyPackets,
                (unsigned long long)sequenceGaps,
                (unsigned long long)upmixFailed,
                (unsigned long long)spfMismatches,
                (unsigned long long)transitions,
                (unsigned long long)sourceFormats,
                (unsigned long long)tracers,
                (unsigned long long)unknownFields,
                (unsigned long long)soundCheckUpdates,
                (unsigned long long)soundCheckRejected,
                (unsigned long long)legacySoundCheck,
                (unsigned long long)fallbackUpdates,
                (unsigned long long)limitedFrames,
                (unsigned)compressedPackets, (unsigned)compressedBytes,
                (unsigned long long)flushDropped,
                (unsigned long long)queueAllocationFailures);
}

static uint32_t spa103_packet_sequence(const uint8_t *packet, int isApap);

/* Keep anomaly traffic bounded even if a damaged stream fails continuously:
 * the first occurrence and powers of two preserve onset and growth without
 * turning the compact trace into another high-volume audio log. */
static int spa103_trace_milestone(uint64_t count)
{
    return count != 0 && (count == 1 || (count & (count - 1u)) == 0);
}

static void spa103_trace_packet_anomaly(const char *stage, uint64_t count,
                                        int status)
{
    (void)stage;
    (void)status;
    if (!spa103_trace_milestone(count)) return;
    STATE_TRACE("BUFFERED_PACKET_ANOMALY",
                "stage=%s count=%llu status=%d",
                stage, (unsigned long long)count, status);
}

/* Sequence is in the authenticated APAP or RTPBuffered ('bufa') header.  TCP cannot
 * legitimately lose one complete record, so a discontinuity names a framing/sender
 * boundary, not a QSA problem.  FLUSHBUFFERED clears the baseline below because it may
 * intentionally move to a later inclusive boundary. */
/* Caller holds spa103_render.lock and has already verified this packet is not
 * rejected by an intervening FLUSHBUFFERED. */
static void spa103_note_authenticated_sequence_locked(uint32_t sequence,
                                                      uint32_t *expectedOut,
                                                      uint64_t *gapsOut)
{
    uint32_t expected = 0;
    uint64_t gaps = 0;

    if (spa103_render.haveLastSequence) {
        expected = (spa103_render.lastSequence + 1u) & 0x00ffffffu;
        if (sequence != expected) {
            gaps = ++spa103_render.sequenceGaps;
            /* The decoded stream breaks here (seek through a bounded FLUSH, or
             * a lost packet): the renderer must not splice the 21 ms it still
             * holds of the old position onto the new one.  Same lock as the
             * render, same reset a prefix FLUSH or a cookie change does. */
            spa103_reset_upmix_locked();
            spa103_render.upmixLive = spa103_render.upmixResetPending = 0;
            spa103_height51_reset_locked(0);
            spa_height_bass_mgmt_reset(&spa103_render.heightBassMgmt);
            spa103_render.heightBassMgmtLive = 0;
            spa103_render.heightBassMgmtInit = 0;
            spa103_render.heightBassMgmtMix = 0.0f;
            spa103_render.foldReduction = spa103_render.railReduction = 0.0f;
            spa_soundcheck_discontinuity(&spa103_render.soundCheck);
            spa103_render.haveExtensionMediaKind = 0;
            spa103_render.haveExtensionLoudness = 0;
        }
    }
    spa103_render.lastSequence = sequence;
    spa103_render.haveLastSequence = 1;
    if (expectedOut) *expectedOut = expected;
    if (gapsOut) *gapsOut = gaps;
}

static void spa103_trace_sequence_gap(uint32_t expected, uint32_t sequence,
                                      uint64_t gaps)
{
    (void)expected;
    (void)sequence;
    if (gaps && spa103_trace_milestone(gaps))
        STATE_TRACE("BUFFERED_SEQUENCE_GAP",
                    "expected=%u actual=%u count=%llu",
                    (unsigned)expected, (unsigned)sequence,
                    (unsigned long long)gaps);
}

#if ENABLE_STATE_TRACE
typedef struct {
    int state;
    int playing;
    int primed;
    size_t primeTargetFrames;
    size_t fill;
    size_t compressedPackets;
    size_t compressedBytes;
    size_t compressedLimit;
    int flushPending;
    uint64_t flushDropped;
    uint64_t framesIn;
    uint64_t framesOut;
    uint64_t dropped;
    uint64_t authFailed;
    uint64_t tlvFailed;
    uint64_t decodeCalls;
    uint64_t decodeFailed;
    uint64_t zeroFrameDecodes;
    uint64_t stateOnlyPackets;
    uint64_t sequenceGaps;
    uint64_t upmixFailed;
} spa103_health_snapshot_t;

static void spa103_health_snapshot(spa103_health_snapshot_t *snapshot)
{
    memset(snapshot, 0, sizeof(*snapshot));
    pthread_mutex_lock(&spa103_render.lock);
    snapshot->state = spa103_render.state;
    snapshot->playing = spa_apap_lifecycle_playing(&spa103_render.lifecycle);
    snapshot->primed = spa103_render.primed;
    snapshot->primeTargetFrames = spa103_render.primeTargetFrames;
    snapshot->fill = spa103_render.fill;
    snapshot->compressedPackets = spa103_render.lifecycle.queued_packets;
    snapshot->compressedBytes = spa103_render.lifecycle.queued_bytes;
    snapshot->compressedLimit = spa103_render.lifecycle.byte_limit;
    snapshot->flushPending = spa103_render.lifecycle.flush_pending;
    snapshot->flushDropped = spa103_render.lifecycle.total_flush_dropped;
    snapshot->framesIn = spa103_render.framesIn;
    snapshot->framesOut = spa103_render.framesOut;
    snapshot->dropped = spa103_render.dropped;
    snapshot->authFailed = spa103_render.authFailed;
    snapshot->tlvFailed = spa103_render.tlvFailed;
    snapshot->decodeCalls = spa103_render.decodeCalls;
    snapshot->decodeFailed = spa103_render.decodeFailed;
    snapshot->zeroFrameDecodes = spa103_render.zeroFrameDecodes;
    snapshot->stateOnlyPackets = spa103_render.stateOnlyPackets;
    snapshot->sequenceGaps = spa103_render.sequenceGaps;
    snapshot->upmixFailed = spa103_render.upmixFailed;
    pthread_mutex_unlock(&spa103_render.lock);
}

static void spa103_trace_buffered_health(uint64_t apapFrames,
                                         uint64_t intervalMaxGapNs,
                                         uint64_t frameGaps)
{
    spa103_health_snapshot_t health;

    spa103_health_snapshot(&health);
    STATE_TRACE("BUFFERED_HEALTH",
                "apap_frames=%llu interval_max_gap_ms=%llu frame_gaps=%llu "
                "state=%s playing=%d primed=%d prime_target=%u "
                "ring_fill=%u ring_capacity=%u compressed_packets=%u "
                "compressed_bytes=%u compressed_limit=%u flush_pending=%d "
                "flush_dropped=%llu "
                "frames_in=%llu frames_out=%llu dropped=%llu auth_fail=%llu "
                "tlv_fail=%llu decode_calls=%llu decode_fail=%llu zero_pcm=%llu "
                "state_only=%llu sequence_gaps=%llu upmix_fail=%llu",
                (unsigned long long)apapFrames,
                (unsigned long long)(intervalMaxGapNs / UINT64_C(1000000)),
                (unsigned long long)frameGaps,
                spa103_render_state_name(health.state),
                health.playing, health.primed,
                (unsigned)health.primeTargetFrames,
                (unsigned)health.fill, spa103_ring_frames(),
                (unsigned)health.compressedPackets,
                (unsigned)health.compressedBytes,
                (unsigned)health.compressedLimit, health.flushPending,
                (unsigned long long)health.flushDropped,
                (unsigned long long)health.framesIn,
                (unsigned long long)health.framesOut,
                (unsigned long long)health.dropped,
                (unsigned long long)health.authFailed,
                (unsigned long long)health.tlvFailed,
                (unsigned long long)health.decodeCalls,
                (unsigned long long)health.decodeFailed,
                (unsigned long long)health.zeroFrameDecodes,
                (unsigned long long)health.stateOnlyPackets,
                (unsigned long long)health.sequenceGaps,
                (unsigned long long)health.upmixFailed);
}

static void spa103_trace_apap_gap(uint64_t apapFrame, uint64_t gapNs,
                                  uint64_t gapCount)
{
    spa103_health_snapshot_t health;

    spa103_health_snapshot(&health);
    STATE_TRACE("APAP_FRAME_GAP",
                "apap_frame=%llu gap_ms=%llu count=%llu ring_fill_before=%u "
                "playing=%d primed=%d prime_target=%u compressed_packets=%u "
                "compressed_bytes=%u frames_in=%llu frames_out=%llu "
                "decode_fail=%llu zero_pcm=%llu",
                (unsigned long long)apapFrame,
                (unsigned long long)(gapNs / UINT64_C(1000000)),
                (unsigned long long)gapCount, (unsigned)health.fill,
                health.playing, health.primed,
                (unsigned)health.primeTargetFrames,
                (unsigned)health.compressedPackets,
                (unsigned)health.compressedBytes,
                (unsigned long long)health.framesIn,
                (unsigned long long)health.framesOut,
                (unsigned long long)health.decodeFailed,
                (unsigned long long)health.zeroFrameDecodes);
}

static void spa103_trace_qsa_ring_wait(uint64_t gapNs, size_t pending,
                                       uint64_t waitCount)
{
    spa103_health_snapshot_t health;

    spa103_health_snapshot(&health);
    STATE_TRACE("QSA_RING_WAIT",
                "owner=detached gap_ms=%llu pending=%u wait_count=%llu "
                "playing=%d primed=%d ring_fill=%u frames_in=%llu "
                "frames_out=%llu auth_fail=%llu tlv_fail=%llu decode_fail=%llu "
                "zero_pcm=%llu state_only=%llu",
                (unsigned long long)(gapNs / UINT64_C(1000000)),
                (unsigned)pending, (unsigned long long)waitCount,
                health.playing, health.primed, (unsigned)health.fill,
                (unsigned long long)health.framesIn,
                (unsigned long long)health.framesOut,
                (unsigned long long)health.authFailed,
                (unsigned long long)health.tlvFailed,
                (unsigned long long)health.decodeFailed,
                (unsigned long long)health.zeroFrameDecodes,
                (unsigned long long)health.stateOnlyPackets);
}

static void spa103_trace_qsa_gap(uint64_t gapNs, uint64_t writes,
                                 uint64_t clockResets, int autoRecovery)
{
    spa103_health_snapshot_t health;

    spa103_health_snapshot(&health);
    STATE_TRACE("QSA_CADENCE_GAP",
                "owner=detached gap_ms=%llu writes=%llu clock_resets=%llu "
                "auto_recovery=%d playing=%d primed=%d ring_fill=%u "
                "frames_in=%llu frames_out=%llu decode_fail=%llu zero_pcm=%llu",
                (unsigned long long)(gapNs / UINT64_C(1000000)),
                (unsigned long long)writes,
                (unsigned long long)clockResets, autoRecovery,
                health.playing, health.primed, (unsigned)health.fill,
                (unsigned long long)health.framesIn,
                (unsigned long long)health.framesOut,
                (unsigned long long)health.decodeFailed,
                (unsigned long long)health.zeroFrameDecodes);
}

static void spa103_trace_qsa_health(const char *owner, uint64_t writes,
                                    uint64_t zeroWrites, uint64_t shortWrites,
                                    uint64_t recoveries, int deviceStatus,
                                    uint64_t deviceUnderruns,
                                    uint64_t oddSizeWrites,
                                    uint64_t ringWaits,
                                    uint64_t clockResets,
                                    uint64_t ringFallbacks,
                                    uint64_t softwareUnderrunFrames)
{
    spa103_health_snapshot_t health;

    spa103_health_snapshot(&health);
    STATE_TRACE("QSA_HEALTH",
                "owner=%s writes=%llu zero=%llu short=%llu recoveries=%llu "
                "status=%d device_underruns=%llu odd_periods=%llu "
                "ring_waits=%llu clock_resets=%llu ring_fallbacks=%llu "
                "software_underrun_frames=%llu ring_fill=%u "
                "frames_in=%llu frames_out=%llu decode_fail=%llu zero_pcm=%llu",
                owner, (unsigned long long)writes,
                (unsigned long long)zeroWrites,
                (unsigned long long)shortWrites,
                (unsigned long long)recoveries, deviceStatus,
                (unsigned long long)deviceUnderruns,
                (unsigned long long)oddSizeWrites,
                (unsigned long long)ringWaits,
                (unsigned long long)clockResets,
                (unsigned long long)ringFallbacks,
                (unsigned long long)softwareUnderrunFrames,
                (unsigned)health.fill,
                (unsigned long long)health.framesIn,
                (unsigned long long)health.framesOut,
                (unsigned long long)health.decodeFailed,
                (unsigned long long)health.zeroFrameDecodes);
}
#endif

static int64_t spa103_apap_media_value(const uint8_t *packet)
{
    uint64_t value = ((uint64_t)packet[0] << 56) | ((uint64_t)packet[1] << 48) |
                     ((uint64_t)packet[2] << 40) | ((uint64_t)packet[3] << 32) |
                     ((uint64_t)packet[4] << 24) | ((uint64_t)packet[5] << 16) |
                     ((uint64_t)packet[6] << 8) | (uint64_t)packet[7];
    return (int64_t)value;
}

static int32_t spa103_apap_media_scale(const uint8_t *packet)
{
    uint32_t value = ((uint32_t)packet[8] << 24) | ((uint32_t)packet[9] << 16) |
                     ((uint32_t)packet[10] << 8) | (uint32_t)packet[11];
    return (int32_t)value;
}

static uint32_t spa103_packet_sequence(const uint8_t *packet, int isApap)
{
    if (isApap)
        return ((uint32_t)packet[12] << 16) | ((uint32_t)packet[13] << 8) |
               (uint32_t)packet[14];
    return ((uint32_t)packet[0] << 16) | ((uint32_t)packet[1] << 8) |
           (uint32_t)packet[2];
}

static uint32_t spa103_packet_rtp(const uint8_t *packet, int isApap)
{
    if (isApap)
        return (uint32_t)spa103_media_time_to_rtp(
            spa103_apap_media_value(packet), spa103_apap_media_scale(packet));
    return ((uint32_t)packet[3] << 24) | ((uint32_t)packet[4] << 16) |
           ((uint32_t)packet[5] << 8) | (uint32_t)packet[6];
}

/* Decrypt and parse either APAP (packetFormatAPAP=1) or RTPBuffered 'bufa'
 * (packetFormatAPAP=0).  *stageOut is 0 on auth/decrypt failure and 1 on TLV
 * parse failure. */
static int spa103_open_packet(const uint8_t *key, const uint8_t *packet, size_t length,
                              int isApap, uint8_t *plaintext, size_t plaintextCapacity,
                              spa_apap_extension_t *ext, const uint8_t **audioOut,
                              size_t *audioLenOut, int *stageOut)
{
    size_t plainLength = 0;
    int variant = 0;

    memset(ext, 0, sizeof(*ext));
    *audioOut = 0;
    *audioLenOut = 0;
    *stageOut = 0;

    if (isApap) {
        if (!spa_apap_open(key, packet, length, plaintext, plaintextCapacity,
                           &plainLength, &variant))
            return 0;
        if (variant == SPA_APAP_AAD_EXTENSION) {
            if (!spa_apap_parse_extension(plaintext, plainLength, ext,
                                          audioOut, audioLenOut)) {
                *stageOut = 1;
                return 0;
            }
        } else {
            *audioOut = plaintext;
            *audioLenOut = plainLength;
        }
        return 1;
    }

    if (!spa_bufa_open(key, packet, length, plaintext, plaintextCapacity, &plainLength))
        return 0;
    *audioOut = plaintext;
    *audioLenOut = plainLength;
    if (packet[7] != 0) {
        ext->hasFormatIndex = 1;
        ext->formatIndex = packet[7];
    }
    return 1;
}

static int spa_pcm_sink_drain_buffered_qsa(uint32_t generation, int skipIfNonMedia,
                                           int *drainedOut);
static int spa_pcm_sink_flush_buffered_timeline(uint32_t generation, int *drainedOut);
static int spa_pcm_sink_pause_drain(uint32_t generation, int *drainedOut);
static void spa_pcm_sink_check_speech_preempt(size_t playingFrames, uint64_t nowNs);

static void spa103_render_arm_ramp_locked(size_t frames)
{
    /* Preserve an already-pending longer swell (e.g. pause->flush->resume). */
    if (frames == 0) {
        spa103_render.rampFrames = 0;
        spa103_render.rampPos = 0;
        return;
    }
    if (spa103_render.rampFrames > spa103_render.rampPos &&
        spa103_render.rampFrames - spa103_render.rampPos >= frames)
        return;
    spa103_render.rampFrames = frames;
    spa103_render.rampPos = 0;
}

static void spa103_deadline_after_ms(struct timespec *deadline, int milliseconds)
{
    clock_gettime(CLOCK_REALTIME, deadline);
    deadline->tv_sec += milliseconds / 1000;
    deadline->tv_nsec += (long)(milliseconds % 1000) * 1000000L;
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_sec++;
        deadline->tv_nsec -= 1000000000L;
    }
}

/* A codec can hold render.lock across decode. A stock writer may already
 * hold the sink mutex when stop begins, so a check before a blocking lock
 * alone would still deadlock teardown. Stop closes admission before taking
 * the sink mutex and keeps it closed until the old workers are joined. */
static int spa103_render_stopping;

static int spa103_lock_for_sink(void)
{
    while (!__atomic_load_n(&spa103_render_stopping, __ATOMIC_ACQUIRE)) {
        int rc = pthread_mutex_trylock(&spa103_render.lock);
        if (rc == EBUSY) {
            /* Wake immediately on normal decoder completion, while still
             * rechecking the stop flag promptly on a wedged codec. */
            struct timespec deadline;
            spa103_deadline_after_ms(&deadline, 1);
            rc = pthread_mutex_timedlock(&spa103_render.lock, &deadline);
        }
        if (!rc) {
            if (!__atomic_load_n(&spa103_render_stopping, __ATOMIC_ACQUIRE)) return 1;
            pthread_mutex_unlock(&spa103_render.lock);
            return 0;
        }
        if (rc != ETIMEDOUT && rc != EINTR) return 0;
    }
    return 0;
}

static void spa103_render_arm_ramp(size_t frames)
{
    if (!spa103_lock_for_sink()) return;
    spa103_render_arm_ramp_locked(frames);
    pthread_mutex_unlock(&spa103_render.lock);
}

static int spa103_render_set_rate(uint32_t generation, int64_t rate)
{
    int previous, shouldPauseDrain;
    size_t packets, bytes;

    pthread_mutex_lock(&spa103_render.lock);
    if (!generation || spa103_render.generation != generation) {
        pthread_mutex_unlock(&spa103_render.lock);
        return 0;
    }
    previous = spa_apap_lifecycle_playing(&spa103_render.lifecycle);
    shouldPauseDrain = previous && rate == 0;
    /* A pause is not a discontinuity in the decoded stream: the phone resumes
     * from the anchor it stopped at, so the renderer stays warm and the frames
     * it still holds (the SCENE FIFO's last 1024 = 21 ms before the pause
     * point) play first at resume, seamlessly into the re-sent packets.  Until
     * 2026-10-09 the state was reset here, which replaced those frames with
     * 1024 zeros and put a 21 ms hole between the pre-pause tail and the
     * resumed audio.  A real break (prefix FLUSH, cookie change, a sequence
     * gap = seek or loss) still resets: spa103_render_flush(),
     * spa103_render_decode_locked(), spa103_note_authenticated_sequence(). */
    spa_apap_lifecycle_set_rate(&spa103_render.lifecycle, rate);
    if (rate == 1) {
        if (!previous) spa103_render_arm_ramp_locked(SPA_103_RESUME_RAMP_FRAMES);
        if (spa103_render.lastDecodedFmt != SPA_BUS_FMT_NONE) {
            uint8_t resumeFmt = spa103_render.lastDecodedFmt;
            if (!__atomic_load_n(&spa_spatial_enable, __ATOMIC_RELAXED) &&
                (resumeFmt == SPA_BUS_FMT_5_1 || resumeFmt == SPA_BUS_FMT_5_1_2)) {
                resumeFmt = SPA_BUS_FMT_2_0;
            }
            spa_audio_format_notify(resumeFmt);
        }
    }
    packets = spa103_render.lifecycle.queued_packets;
    bytes = spa103_render.lifecycle.queued_bytes;
    pthread_mutex_unlock(&spa103_render.lock);
    if (rate == 0) spa_pcm_sink_check_speech_preempt(0, 0);

    /* Stop any queued DMA audio immediately when pausing instead of letting up to
     * ~128 ms of pre-pause music play out to underrun, while keeping ring and
     * SCENE FIFO continuity intact for resume. */
    if (shouldPauseDrain) {
        int drained = 0;
        if (spa_pcm_sink_pause_drain(generation, &drained) && drained) {
            pthread_mutex_lock(&spa103_render.lock);
            if (spa103_render.generation == generation &&
                !spa_apap_lifecycle_playing(&spa103_render.lifecycle)) {
                spa103_render.qsaDrained = 1;
                spa103_qsa_spans_reset_locked();
                if (spa103_render.fill < spa103_reprime_frames()) {
                    spa103_render.primed = 0;
                    spa103_render.primeTargetFrames = spa103_reprime_frames();
                }
            }
            pthread_mutex_unlock(&spa103_render.lock);
        }
    }

    (void)packets;
    (void)bytes;
    STATE_TRACE("BUFFERED_RATE_GATE",
                "old_playing=%d new_playing=%d queued_packets=%u queued_bytes=%u",
                previous, rate == 1, (unsigned)packets, (unsigned)bytes);
    return 1;
}

/* Remove the exact FLUSH range from decoded PCM without destroying later
 * frames which Pioneer keeps.  Source tags are copied with every decoder
 * output frame, so the compressed and decoded queues use one boundary rule. */
static size_t spa103_ring_prune_locked(const spa_apap_flush_range_t *range)
{
    size_t offset, kept = 0, removed = 0;
    size_t oldFill = spa103_render.fill;
    const size_t capacity = spa103_ring_frames();
    const unsigned channels = spa103_render.outputChannels;

    if (spa103_render.ring && spa103_render.ringSequence &&
        spa103_render.ringRTP && oldFill && channels) {
        for (offset = 0; offset < oldFill; offset++) {
            size_t source = (spa103_render.head + offset) % capacity;
            size_t destination;

            if (spa_apap_flush_range_contains(
                    range, spa103_render.ringSequence[source],
                    spa103_render.ringRTP[source]))
                continue;
            destination = (spa103_render.head + kept) % capacity;
            if (destination != source) {
                memmove(spa103_render.ring + destination * channels,
                        spa103_render.ring + source * channels,
                        channels * sizeof(int32_t));
                spa103_render.ringSequence[destination] =
                    spa103_render.ringSequence[source];
                spa103_render.ringRTP[destination] = spa103_render.ringRTP[source];
                if (spa103_render.ringSampleOffset)
                    spa103_render.ringSampleOffset[destination] =
                        spa103_render.ringSampleOffset[source];
                if (spa103_render.ringMediaValid)
                    spa103_render.ringMediaValid[destination] =
                        spa103_render.ringMediaValid[source];
            }
            kept++;
        }
        spa103_render.fill = kept;
        removed += oldFill - kept;
    }
    /* Also invalidate matching pending frames still inside the D-frame session delay ring
     * so bounded FLUSH cannot let an already-decoded excluded packet emerge later. */
    if (spa103_render.sessionDelayFrames > 0u && spa103_render.nativeClockFill > 0u) {
        uint32_t D = spa103_render.sessionDelayFrames;
        uint32_t fill = spa103_render.nativeClockFill;
        uint32_t k, start;
        if (D > SPA_HEIGHT51_MAX_DELAY_FRAMES) D = SPA_HEIGHT51_MAX_DELAY_FRAMES;
        if (fill > D) fill = D;
        start = (spa103_render.nativeClockPos + D - fill) % D;
        for (k = 0; k < fill; k++) {
            uint32_t slot = (start + k) % D;
            if (!spa103_render.delayTagPruned[slot] &&
                spa103_render.delayLane[slot] != (uint8_t)SPA_DELAY_LANE_NONE &&
                spa_apap_flush_range_contains(range,
                                              spa103_render.delayTagSeq[slot],
                                              spa103_render.delayTagRtp[slot])) {
                spa103_render.delayTagPruned[slot] = 1u;
                removed++;
            }
        }
    }
    return removed;
}

/* Defined beside the QSA ownership state below.  A prefix FLUSH is a new
 * media timeline, so pruning the software queues is not enough: periods which
 * were already accepted by QSA must be discarded as well. */
static int spa_pcm_sink_flush_buffered_timeline(uint32_t generation, int *drainedOut);

/* Pioneer treats FLUSHBUFFERED as an inclusive range over both its compressed
 * packet queue and decoded output.  An until-only request is a prefix reset;
 * a bounded from..until request prunes just that interval and retains decoder
 * continuity outside it. */
static int spa103_render_flush(uint32_t generation, const spa_apap_flush_range_t *range)
{
    size_t removedPackets = 0, removedBytes = 0, removedFrames = 0;
    size_t queuedPackets = 0, queuedBytes = 0;
    size_t oldFill = 0, fillAfter = 0, primeTargetAfter = 0;
    int prefixReset, reprimed = 0, primedAfter = 0;
    int qsaCutArmed = 0;

    if (!range || !generation) return 0;
    prefixReset = !range->have_from_sequence && !range->have_from_rtp;
    pthread_mutex_lock(&spa103_render.lock);
    if (spa103_render.generation != generation) {
        pthread_mutex_unlock(&spa103_render.lock);
        return 0;
    }
    if (prefixReset) {
        if (spa103_render.qsaCutPendingGen != generation) {
            spa103_render.qsaCutPendingGen = generation;
            spa103_render.qsaCutPendingCount = 0u;
        }
        spa103_render.qsaCutPendingCount++;
        qsaCutArmed = 1;
    }
    /* Waiting releases render.lock: teardown/start may replace the generation
     * before QSA returns its reservation. Recheck on EVERY wake, not just entry. */
    while (spa103_render.generation == generation && spa103_render.reservedReadFrames)
        pthread_cond_wait(&spa103_render.readDone, &spa103_render.lock);
    if (spa103_render.generation != generation) {
        if (qsaCutArmed && spa103_render.qsaCutPendingGen == generation &&
            spa103_render.qsaCutPendingCount > 0u) {
            spa103_render.qsaCutPendingCount--;
            if (!spa103_render.qsaCutPendingCount)
                spa103_render.qsaCutPendingGen = 0u;
        }
        pthread_mutex_unlock(&spa103_render.lock);
        return 0;
    }
    if (!spa_apap_lifecycle_reserve_flush(&spa103_render.lifecycle, range)) {
        if (qsaCutArmed && spa103_render.qsaCutPendingGen == generation &&
            spa103_render.qsaCutPendingCount > 0u) {
            spa103_render.qsaCutPendingCount--;
            if (!spa103_render.qsaCutPendingCount)
                spa103_render.qsaCutPendingGen = 0u;
        }
        pthread_mutex_unlock(&spa103_render.lock);
        return -1;
    }
    oldFill = spa103_render.fill;
    spa_apap_lifecycle_begin_flush(&spa103_render.lifecycle, range,
                                   &removedPackets, &removedBytes);
    removedFrames = spa103_ring_prune_locked(range);
    if (spa103_render.apapSeed.valid &&
        spa_apap_flush_range_contains(range, spa103_render.apapSeedSeq,
                                      (uint32_t)spa103_render.apapSeed.rtpTime)) {
        spa103_render.apapSeedPruned = 1;
    }
    /* The next authenticated packet reasserts its item loudness. Preserve the
     * audible gain itself so a seek cannot jump to unity between packets, and
     * leave loudness/extension state undisturbed on an unrelated no-hit flush. */
    if (prefixReset || removedPackets || removedFrames) {
        spa_soundcheck_discontinuity(&spa103_render.soundCheck);
        spa103_render.haveExtensionMediaKind = 0;
        spa103_render.haveExtensionLoudness = 0;
    }
    if (prefixReset) {
        if (spa103_render.decoder && spa103_render.codec)
            spa103_render.codec->reset(spa103_render.decoder);
        spa103_reset_upmix_locked();
        spa103_render.upmixLive = spa103_render.upmixResetPending = 0;
        spa103_height51_reset_locked(0);
        spa_height_bass_mgmt_reset(&spa103_render.heightBassMgmt);
        spa103_render.heightBassMgmtLive = 0;
        spa103_render.heightBassMgmtInit = 0;
        spa103_render.heightBassMgmtMix = 0.0f;
        spa103_render.lastDecodedFmt = SPA_BUS_FMT_NONE;
        spa103_render.foldReduction = spa103_render.railReduction = 0.0f;
        spa103_render.haveLastSequence = 0;
        spa103_render.currentPacketRTP = 0;
        spa103_render.inPacketOffset = 0;
        spa103_render.lastCommittedRTP = 0;
        spa103_render.haveCommittedRTP = 0;
        if (spa103_render.fill == 0u && spa103_render.lifecycle.queued_packets == 0u) {
            memset(&spa103_render.apapSeed, 0, sizeof(spa103_render.apapSeed));
            spa103_render.apapSeedSeq = 0;
            spa103_render.apapSeedPruned = 0;
        }
        spa103_render.lastCommitNs = 0;
        spa103_render_arm_ramp_locked(SPA_103_SEEK_RAMP_FRAMES);
    }
    /* Preserve a running prime across bounded edits that leave valid PCM in the
     * ring; only re-arm reprime on a prefix reset or when a bounded edit
     * actually empties a non-empty ring. */
    reprimed = prefixReset || (oldFill != 0u && spa103_render.fill == 0u);
    if (reprimed) {
        spa103_render.primed = 0;
        spa103_render.primeTargetFrames = spa103_reprime_frames();
    }
    fillAfter = spa103_render.fill;
    primedAfter = spa103_render.primed;
    primeTargetAfter = spa103_render.primeTargetFrames;
    queuedPackets = spa103_render.lifecycle.queued_packets;
    queuedBytes = spa103_render.lifecycle.queued_bytes;
    pthread_mutex_unlock(&spa103_render.lock);
    /* Keep the global lock order ioLock -> sink.lock -> render.lock.  In
     * particular, never enter QSA while holding render.lock: a concurrent
     * stock/detached write may already own ioLock and be reading this ring. */
    if (prefixReset) {
        int drained = 0;
        int flushed = spa_pcm_sink_flush_buffered_timeline(generation, &drained);
        pthread_mutex_lock(&spa103_render.lock);
        if (flushed && spa103_render.generation == generation && drained) {
            spa103_render.qsaDrained = 1;
            spa103_qsa_spans_reset_locked();
        }
        if (spa103_render.qsaCutPendingGen == generation &&
            spa103_render.qsaCutPendingCount > 0u) {
            spa103_render.qsaCutPendingCount--;
            if (!spa103_render.qsaCutPendingCount)
                spa103_render.qsaCutPendingGen = 0u;
        }
        pthread_mutex_unlock(&spa103_render.lock);
        if (!flushed) return 0;
    }
    LOG_WARN(LOG_MODULE,
             "buffer103: flush %s removed compressed=%u/%uB PCM=%u; "
             "queued=%u/%uB fill=%u %s %u frames (%u ms)",
             prefixReset ? "prefix-reset" : "bounded",
             (unsigned)removedPackets, (unsigned)removedBytes,
             (unsigned)removedFrames, (unsigned)queuedPackets,
             (unsigned)queuedBytes, (unsigned)fillAfter,
             primedAfter ? "continuing primed target" : "restart after",
             (unsigned)(primedAfter ? primeTargetAfter
                                    : (primeTargetAfter ? primeTargetAfter
                                                        : spa103_prime_frames())),
             (unsigned)((primedAfter ? primeTargetAfter
                                     : (primeTargetAfter ? primeTargetAfter
                                                         : spa103_prime_frames())) *
                        1000u / SPA_SR));
    STATE_TRACE("BUFFERED_FLUSH_APPLIED",
                "kind=%s removed_packets=%u removed_bytes=%u "
                "removed_pcm_frames=%u queued_packets=%u queued_bytes=%u",
                prefixReset ? "prefix" : "bounded",
                (unsigned)removedPackets, (unsigned)removedBytes,
                (unsigned)removedFrames, (unsigned)queuedPackets,
                (unsigned)queuedBytes);
    return 1;
}

static void spa103_invalidate_extension_meta_locked(void)
{
    spa_soundcheck_discontinuity(&spa103_render.soundCheck);
    spa103_render.haveExtensionMediaKind = 0;
    spa103_render.haveExtensionLoudness = 0;
}

/* Caller holds spa103_render.lock.  Rejects a taken queued packet marked by a
 * concurrent FLUSHBUFFERED (including from-only requests with no pending upper
 * edge) as well as any packet caught by flush windows installed since
 * `startLifecycleEpoch`. */
static int spa103_render_packet_flushed_locked(int fromQueue,
                                               uint32_t startLifecycleEpoch,
                                               uint32_t sequence, uint32_t rtp)
{
    if (fromQueue && spa_apap_lifecycle_inflight_discarded(&spa103_render.lifecycle)) {
        spa103_invalidate_extension_meta_locked();
        return 1;
    }
    if (spa103_render.lifecycle.flush_epoch != startLifecycleEpoch) {
        int crossed = 0;
        if (spa_apap_lifecycle_observe(&spa103_render.lifecycle,
                                       sequence, rtp, &crossed)) {
            spa103_invalidate_extension_meta_locked();
            return 1;
        }
        if (spa_apap_lifecycle_matched_since(&spa103_render.lifecycle,
                                             startLifecycleEpoch,
                                             sequence, rtp)) {
            spa_apap_lifecycle_note_drop(&spa103_render.lifecycle);
            spa103_invalidate_extension_meta_locked();
            return 1;
        }
    }
    return 0;
}

/* Called only after the packet authenticated, so an unauthenticated header cannot move the flush
 * window. Returns 1 while the packet is rejected by an active or intervening FLUSH range (including
 * a from-only request that marked an inflight packet or landed since startLifecycleEpoch). */
static int spa103_render_drop_for_flush(int fromQueue, uint32_t *lifecycleEpoch,
                                        uint32_t sequence, uint32_t rtp)
{
    uint64_t discarded = 0;
    int drop = 0, crossed = 0;

    pthread_mutex_lock(&spa103_render.lock);
    if (fromQueue && spa_apap_lifecycle_inflight_discarded(&spa103_render.lifecycle)) {
        drop = 1;
    } else {
        drop = spa_apap_lifecycle_observe(&spa103_render.lifecycle,
                                          sequence, rtp, &crossed);
        if (!drop && lifecycleEpoch &&
            spa103_render.lifecycle.flush_epoch != *lifecycleEpoch &&
            spa_apap_lifecycle_matched_since(&spa103_render.lifecycle,
                                             *lifecycleEpoch,
                                             sequence, rtp)) {
            spa_apap_lifecycle_note_drop(&spa103_render.lifecycle);
            drop = 1;
        }
    }
    if (drop)
        spa103_invalidate_extension_meta_locked();
    discarded = spa103_render.lifecycle.current_flush_dropped;
    if (lifecycleEpoch) *lifecycleEpoch = spa103_render.lifecycle.flush_epoch;
    pthread_mutex_unlock(&spa103_render.lock);

    if (crossed) {
        LOG_INFO(LOG_MODULE,
                 "buffer103: flush boundary crossed at seq=%u rtp=%u discarded=%llu",
                 (unsigned)sequence, (unsigned)rtp, (unsigned long long)discarded);
        STATE_TRACE("BUFFERED_FLUSH_BOUNDARY",
                    "sequence=%u rtp=%u discarded=%llu",
                    (unsigned)sequence, (unsigned)rtp,
                    (unsigned long long)discarded);
    }
    return drop;
}

/* Copy of the magic cookie for `id`, or the only stored cookie when the stream never named one.
 * The caller owns the returned block. */
static uint8_t *spa103_copy_cookie(int haveId, int64_t id, size_t *sizeOut)
{
    uint8_t *copy = 0;
    size_t i;

    pthread_mutex_lock(&spa103_lock);
    for (i = 0; i < spa103_receiver.magicCookieCount; i++) {
        const spa103_magic_cookie_t *slot = &spa103_receiver.magicCookies[i];
        if (haveId && slot->id != id) continue;
        if (!haveId && spa103_receiver.magicCookieCount != 1) {
            if (!spa103_receiver.packetFormatAPAP &&
                spa103_receiver.haveLatestCookieId) {
                if (slot->id != spa103_receiver.latestCookieId) continue;
            } else {
                break;
            }
        }
        if (!slot->bytes || !slot->size) break;
        copy = (uint8_t *)malloc(slot->size);
        if (copy) {
            memcpy(copy, slot->bytes, slot->size);
            *sizeOut = slot->size;
        }
        break;
    }
    pthread_mutex_unlock(&spa103_lock);
    return copy;
}

/* Push one decoded packet, already in the DECLARED channel order, into the ring.  Overwrites the
 * oldest frames when nothing is draining; that is preferable to unbounded growth and to blocking
 * the socket reader, and it is counted. */
static void spa103_ring_push_ex_locked(const int32_t *pcm, size_t frames,
                                       uint32_t sequence, uint32_t rtp,
                                       uint32_t sampleOffsetBase, int mediaValid)
{
    size_t at = 0;

    if (!spa103_render.ring || !spa103_render.ringSequence ||
        !spa103_render.ringRTP || !frames)
        return;
    if (frames > spa103_ring_frames()) {
        const size_t skip = frames - spa103_ring_frames();
        pcm += skip * spa103_render.outputChannels;
        sampleOffsetBase += (uint32_t)skip;
        spa103_render.dropped += skip;
        frames = spa103_ring_frames();
    }
    /* Normally a full ring keeps the newest audio by overwriting its oldest
     * frames.  Never overwrite the prefix currently offered to QSA: until the
     * write returns those frames still belong to the ring.  This branch lasts
     * for one QSA call and drops only excess new input if the ring is already
     * completely full. */
    if (spa103_render.reservedReadFrames &&
        frames > spa103_ring_frames() - spa103_render.fill) {
        const size_t keep = spa103_ring_frames() - spa103_render.fill;

        spa103_render.dropped += frames - keep;
        frames = keep;
    }
    while (at < frames) {
        const size_t tail = (spa103_render.head + spa103_render.fill) % spa103_ring_frames();
        size_t run = spa103_ring_frames() - tail;
        if (run > frames - at) run = frames - at;
        memcpy(spa103_render.ring + tail * spa103_render.outputChannels,
               pcm + at * spa103_render.outputChannels,
               run * spa103_render.outputChannels * sizeof(int32_t));
        {
            size_t tag;
            for (tag = 0; tag < run; tag++) {
                spa103_render.ringSequence[tail + tag] =
                    sequence & UINT32_C(0x00ffffff);
                spa103_render.ringRTP[tail + tag] = rtp;
                if (spa103_render.ringSampleOffset)
                    spa103_render.ringSampleOffset[tail + tag] =
                        sampleOffsetBase + (uint32_t)(at + tag);
                if (spa103_render.ringMediaValid)
                    spa103_render.ringMediaValid[tail + tag] =
                        mediaValid ? 1u : 0u;
            }
        }
        if (spa103_render.fill + run > spa103_ring_frames()) {
            const size_t lost = spa103_render.fill + run - spa103_ring_frames();
            spa103_render.head = (spa103_render.head + lost) % spa103_ring_frames();
            spa103_render.fill = spa103_ring_frames();
            spa103_render.dropped += lost;
        } else {
            spa103_render.fill += run;
        }
        at += run;
    }
}

static void spa103_ring_push_locked(const int32_t *pcm, size_t frames,
                                    uint32_t sequence, uint32_t rtp)
{
    spa103_ring_push_ex_locked(pcm, frames, sequence, rtp, 0u, 1);
}

/* Bounded, privacy-preserving PCM telemetry.  Mean absolute level, peak and zero-crossing rate are
 * enough to spot a misplaced LFE channel or a decoder that has shifted the spectrum, without
 * retaining any playable audio.  Called with spa103_render.lock held. */
static void spa103_pcm_stats_locked(const int32_t *pcm, size_t frames)
{
    size_t frame;
    unsigned channels = spa103_render.outputChannels;
    unsigned channel;

    if (!pcm || !frames || !channels || channels > SPA_103_RENDER_MAX_CHANNELS) return;
    for (frame = 0; frame < frames; frame++) {
        for (channel = 0; channel < channels; channel++) {
            int32_t sample = pcm[frame * channels + channel];
            uint64_t abs32 = sample < 0 ? (uint64_t)(-(int64_t)sample) :
                                          (uint64_t)sample;
            uint32_t magnitude = (uint32_t)((abs32 + 32768u) >> 16);
            spa103_render.statsAbs[channel] += magnitude;
            if (magnitude > spa103_render.statsPeak[channel])
                spa103_render.statsPeak[channel] = magnitude;
            if (spa103_render.statsHavePrevious &&
                ((sample < 0) != (spa103_render.statsPrevious[channel] < 0)))
                spa103_render.statsZeroCrossings[channel]++;
            spa103_render.statsPrevious[channel] = sample;
        }
        spa103_render.statsHavePrevious = 1;
    }
    spa103_render.statsFrames += frames;

    if (spa103_render.statsFrames >= 192u * SPA_103_RENDER_FRAMES && channels >= 6) {
        uint64_t count = spa103_render.statsFrames;
        unsigned logCh = channels >= SPA_PCM_5_1_2_CHANNELS ? SPA_PCM_5_1_2_CHANNELS : SPA_PCM_5_1_CHANNELS;
        uint32_t mean[SPA_103_RENDER_MAX_CHANNELS] = { 0 };
        uint32_t zcHz[SPA_103_RENDER_MAX_CHANNELS] = { 0 };
        int allSilent = 1;
        for (channel = 0; channel < logCh; channel++) {
            mean[channel] = (uint32_t)(spa103_render.statsAbs[channel] / count);
            zcHz[channel] = (uint32_t)((spa103_render.statsZeroCrossings[channel] * SPA_SR) /
                                       (2u * count));
            if (spa103_render.statsPeak[channel] != 0u) allSilent = 0;
        }
        if (allSilent && !spa103_render.statsSilent) {
            spa103_render.statsSilent = 1;
            LOG_WARN(LOG_MODULE,
                     "buffer103: decoded PCM silent for %llu frames fill=%u in=%llu out=%llu drop=%llu",
                     (unsigned long long)count, (unsigned)spa103_render.fill,
                     (unsigned long long)spa103_render.framesIn,
                     (unsigned long long)spa103_render.framesOut,
                     (unsigned long long)spa103_render.dropped);
        } else if (!allSilent && spa103_render.statsSilent) {
            spa103_render.statsSilent = 0;
            LOG_WARN(LOG_MODULE,
                     "buffer103: decoded PCM resumed after silent window fill=%u in=%llu out=%llu",
                     (unsigned)spa103_render.fill,
                     (unsigned long long)spa103_render.framesIn,
                     (unsigned long long)spa103_render.framesOut);
        }
        if (logCh == SPA_PCM_5_1_2_CHANNELS) {
            LOG_INFO(LOG_MODULE,
                     "buffer103: pcm stats frames=%llu fill=%u in=%llu out=%llu drop=%llu "
                     "meanAbs=[%u,%u,%u,%u,%u,%u,%u,%u] peak=[%u,%u,%u,%u,%u,%u,%u,%u] "
                     "zcHz=[%u,%u,%u,%u,%u,%u,%u,%u]",
                     (unsigned long long)count, (unsigned)spa103_render.fill,
                     (unsigned long long)spa103_render.framesIn,
                     (unsigned long long)spa103_render.framesOut,
                     (unsigned long long)spa103_render.dropped,
                     mean[0], mean[1], mean[2], mean[3], mean[4], mean[5], mean[6], mean[7],
                     spa103_render.statsPeak[0], spa103_render.statsPeak[1],
                     spa103_render.statsPeak[2], spa103_render.statsPeak[3],
                     spa103_render.statsPeak[4], spa103_render.statsPeak[5],
                     spa103_render.statsPeak[6], spa103_render.statsPeak[7],
                     zcHz[0], zcHz[1], zcHz[2], zcHz[3], zcHz[4], zcHz[5], zcHz[6], zcHz[7]);
        } else {
            LOG_INFO(LOG_MODULE,
                     "buffer103: pcm stats frames=%llu fill=%u in=%llu out=%llu drop=%llu "
                     "meanAbs=[%u,%u,%u,%u,%u,%u] peak=[%u,%u,%u,%u,%u,%u] "
                     "zcHz=[%u,%u,%u,%u,%u,%u]",
                     (unsigned long long)count, (unsigned)spa103_render.fill,
                     (unsigned long long)spa103_render.framesIn,
                     (unsigned long long)spa103_render.framesOut,
                     (unsigned long long)spa103_render.dropped,
                     mean[0], mean[1], mean[2], mean[3], mean[4], mean[5],
                     spa103_render.statsPeak[0], spa103_render.statsPeak[1],
                     spa103_render.statsPeak[2], spa103_render.statsPeak[3],
                     spa103_render.statsPeak[4], spa103_render.statsPeak[5],
                     zcHz[0], zcHz[1], zcHz[2], zcHz[3], zcHz[4], zcHz[5]);
        }
        spa103_render.statsFrames = 0;
        memset(spa103_render.statsAbs, 0, sizeof(spa103_render.statsAbs));
        memset(spa103_render.statsZeroCrossings, 0,
               sizeof(spa103_render.statsZeroCrossings));
        memset(spa103_render.statsPeak, 0, sizeof(spa103_render.statsPeak));
    }
}

/* Push rendered frames with per-frame delayed provenance tags (skipping any frames
 * invalidated by a bounded FLUSH while they were inside the D-frame delay ring). */
static void spa103_ring_push_tagged_locked(const int32_t *pcm,
                                           const uint32_t *seq,
                                           const uint32_t *rtp,
                                           const uint32_t *sampleOffset,
                                           const uint8_t *mediaValid,
                                           const uint8_t *pruned,
                                           size_t frames)
{
    const unsigned out = spa103_render.outputChannels;
    size_t i = 0;

    while (i < frames) {
        size_t j;
        uint32_t baseOff;
        int valid;
        if (pruned && pruned[i]) {
            i++;
            continue;
        }
        baseOff = sampleOffset ? sampleOffset[i] : 0u;
        valid = mediaValid ? (mediaValid[i] != 0u) : 1;
        j = i + 1u;
        while (j < frames && !(pruned && pruned[j]) &&
               seq[j] == seq[i] && rtp[j] == rtp[i] &&
               ((mediaValid ? (mediaValid[j] != 0u) : 1) == valid) &&
               (!valid || !sampleOffset || sampleOffset[j] == baseOff + (uint32_t)(j - i))) {
            j++;
        }
        spa103_pcm_stats_locked(pcm + i * out, j - i);
        spa103_ring_push_ex_locked(pcm + i * out, j - i, seq[i], rtp[i],
                                   baseOff, valid);
        spa103_render.framesIn += (j - i);
        i = j;
    }
}

/* One whole APAP packet (the bytes after the BE32 length prefix).  Returns nothing: a frame that
 * cannot be decoded is counted and dropped, never fatal to the receiver. */
/* Which decoder serves an index.  APAC comes from the optional library that was dlopen'd at
 * stream start; AAC-LC is compiled in.  Returning 0 means we cannot play that index. */
/* The two codecs the buffered path can hold.  A cookie names its format only implicitly, so
 * when one codec rejects it the other is tried: an AAC cookie is an MPEG-4 ES_Descriptor and an
 * APAC one is not, and each create() already validates what it is handed. */
static const spa_apac_codec_api_t *spa103_alternate_codec(const spa_apac_codec_api_t *current)
{
    extern const spa_apac_codec_api_t *spa_aac_codec_api(void);
    const spa_apac_codec_api_t *aac = spa_aac_codec_api();
    if (current == spa103_render.apacCodec) return aac;
    if (current == aac)                     return spa103_render.apacCodec;
    return 0;
}

static const spa_apac_codec_api_t *spa103_codec_for_index(int64_t index)
{
    extern const spa_apac_codec_api_t *spa_aac_codec_api(void);
    if (index == SPA_AAC_LC_44K_STEREO || index == SPA_AAC_LC_48K_STEREO)
        return spa_aac_codec_api();
    if (index == SPA_APAC_48K_STEREO || index == SPA_APAC_48K_5_1 ||
        index == SPA_APAC_48K_5_1_2)
        return spa103_render.apacCodec;
    return 0;
}

static int64_t spa103_verified_index(const spa_apac_codec_api_t *codec,
                                     uint32_t channels, uint32_t sampleRate)
{
    if (codec == spa103_render.apacCodec && sampleRate == SPA_SR) {
        if (channels == 2) return SPA_APAC_48K_STEREO;
        if (channels == 6) return SPA_APAC_48K_5_1;
        if (channels == 8) return SPA_APAC_48K_5_1_2;
    } else if (codec && sampleRate == SPA_SR && channels == 2) {
        return SPA_AAC_LC_48K_STEREO;
    } else if (codec && sampleRate == 44100 && channels == 2) {
        return SPA_AAC_LC_44K_STEREO;
    }
    return -1;
}

/* Plain geometry adapter used by the OFF path and as the audible fail-safe if
 * the optional ambience renderer ever rejects a block.  Mono is duplicated to
 * the two fronts; all other absent channels are digital zero. */
static void spa103_widen_f32(const float *input, unsigned inputChannels,
                             float *output, unsigned outputChannels,
                             size_t frames)
{
    size_t frame;

    for (frame = 0; frame < frames; frame++) {
        const float *src = input + frame * inputChannels;
        float *dst = output + frame * outputChannels;
        unsigned channel;

        for (channel = 0; channel < outputChannels; channel++) {
            if (channel < inputChannels)
                dst[channel] = src[channel];
            else if (inputChannels == 1 && channel == 1)
                dst[channel] = src[0];
            else
                dst[channel] = 0.0f;
        }
    }
}

/* APAC index 65 is decoded as C,L,R,Ls,Rs,LFE.  Normalise it directly into
 * the ring stride so the rare 8-wide passthrough session can also switch back
 * to 65 without exposing decoder order in its first six positions. */
static void spa103_reorder_5_1_f32(const float *input, float *output,
                                   unsigned outputChannels, size_t frames)
{
    static const unsigned kFromDeclared[SPA_PCM_5_1_CHANNELS] = {
        1, 2, 0, 5, 3, 4
    };
    size_t frame;

    for (frame = 0; frame < frames; frame++) {
        const float *src = input + frame * SPA_PCM_5_1_CHANNELS;
        float *dst = output + frame * outputChannels;
        unsigned channel;

        for (channel = 0; channel < outputChannels; channel++)
            dst[channel] = channel < SPA_PCM_5_1_CHANNELS ?
                           src[kFromDeclared[channel]] : 0.0f;
    }
}

static int32_t spa103_f32_to_s32_sample(float v)
{
    double scaled;

    if (!(v == v)) return 0;
    if (v >= 1.0f) return INT32_MAX;
    if (v <= -1.0f) return INT32_MIN;
    scaled = (double)v * 2147483648.0;
    scaled += (scaled >= 0.0) ? 0.5 : -0.5;
    if (scaled >= 2147483647.0) return INT32_MAX;
    if (scaled <= -2147483648.0) return INT32_MIN;
    return (int32_t)scaled;
}

/* Single float32 -> Q1.31 S32_LE quantization stage at the ring boundary.
 * Signals within [-1.0, 1.0] (including SoundCheck-attenuated APAC > 0 dBFS
 * peaks and cabin-guarded UpMix outputs) are quantized untouched.  Any residual
 * > 0 dBFS overshoot is limited cleanly with a ~150 ms release instead of
 * flat-topping S32. */
static void spa103_quantize_f32_to_s32_locked(const float *input,
                                              int32_t *output,
                                              unsigned channels,
                                              size_t frames)
{
    float reduction = spa103_render.railReduction;
    size_t frame;

    for (frame = 0; frame < frames; frame++) {
        const float *src = input + frame * channels;
        int32_t *dst = output + frame * channels;
        float keep = 1.0f - reduction;
        float peak = 0.0f;
        unsigned ch;

        for (ch = 0; ch < channels; ch++) {
            float v = src[ch];
            float av;

            if (!(v == v)) v = 0.0f;
            av = (v < 0.0f ? -v : v) * keep;
            if (av > peak) peak = av;
        }
        if (peak > 1.0f) {
            keep /= peak;
            reduction = 1.0f - keep;
        }
        if (keep == 1.0f) {
            for (ch = 0; ch < channels; ch++)
                dst[ch] = spa103_f32_to_s32_sample(src[ch]);
        } else {
            for (ch = 0; ch < channels; ch++)
                dst[ch] = spa103_f32_to_s32_sample(src[ch] * keep);
            reduction -= reduction * (1.0f / 7200.0f);
            if (reduction < 1.0e-5f) reduction = 0.0f;
        }
    }
    spa103_render.railReduction = reduction;
}

enum spa103_render_frame_result {
    SPA103_RENDER_FRAME_CONSUMED = 0,
    SPA103_RENDER_FRAME_RETRY = 1,
    SPA103_RENDER_FRAME_DROPPED_FLUSH = 2
};

static uint32_t spa103_cookie_generation_snapshot(void)
{
    uint32_t generation;

    pthread_mutex_lock(&spa103_lock);
    generation = spa103_receiver.cookieGeneration;
    pthread_mutex_unlock(&spa103_lock);
    return generation;
}

/* Apply metadata state before deciding whether the packet also carries audio.
 * State-only transition packets therefore remain observable without inventing
 * a decoder reset (the Pioneer build also treats field 10 as informational). */
static void spa103_observe_extension_locked(const spa_apap_extension_t *ext)
{
    if (!ext) return;
    if (ext->hasFormatIndex) spa103_render.formatAnnouncements++;
    if (ext->hasSamplesPerFrame &&
        ext->samplesPerFrame != SPA_103_RENDER_FRAMES)
        spa103_render.samplesPerFrameMismatches++;
    if (ext->hasTransitionId) {
        if (!spa103_render.haveLastTransitionId ||
            spa103_render.lastTransitionId != ext->transitionId) {
            spa103_render.transitionAnnouncements++;
            /* A new buffered item: the SCENE renderer's song memory fades
             * (stereo_upmix.h spa_stereo_upmix_scene_track_change; a no-op
             * for the other backends).  Same lock and thread as the render. */
            if (spa103_render.haveLastTransitionId)
                (void)spa_stereo_upmix_scene_track_change(&spa103_render.stereoUpmix);
            spa103_render.lastTransitionId = ext->transitionId;
            spa103_render.haveLastTransitionId = 1;
            STATE_TRACE("BUFFERED_TRANSITION",
                        "transition_id=%llu",
                        (unsigned long long)ext->transitionId);
        }
    }
    if (ext->hasSourceFormatIndex) {
        if (!spa103_render.haveLastSourceFormatIndex ||
            spa103_render.lastSourceFormatIndex != ext->sourceFormatIndex) {
            spa103_render.sourceFormatAnnouncements++;
            spa103_render.lastSourceFormatIndex = ext->sourceFormatIndex;
            spa103_render.haveLastSourceFormatIndex = 1;
            STATE_TRACE("BUFFERED_SOURCE_FORMAT",
                        "source_index=%llu transport_index=%lld",
                        (unsigned long long)ext->sourceFormatIndex,
                        (long long)spa103_render.formatIndex);
        }
    }
    if (ext->hasSbufTracer) spa103_render.tracerAnnouncements++;
    if (ext->hasSbufTracerExtended) spa103_render.tracerAnnouncements++;
    spa103_render.unknownExtensionFields += ext->unknownFieldCount;

    if (ext->soundCheckRecordCount)
        spa_soundcheck_note_legacy(&spa103_render.soundCheck,
                                   ext->soundCheckRecordCount);
    if (ext->hasMediaKind) {
        spa103_render.extensionMediaKind = ext->mediaKind;
        spa103_render.haveExtensionMediaKind = 1;
    }
    if (ext->hasLoudnessParameters) {
        memcpy(spa103_render.extensionLoudness, ext->loudnessParameters,
               sizeof(spa103_render.extensionLoudness));
        spa103_render.haveExtensionLoudness = 1;
    }
    if (spa103_render.haveExtensionMediaKind &&
        spa103_render.haveExtensionLoudness &&
        spa_soundcheck_update_main(&spa103_render.soundCheck,
                                   spa103_render.extensionMediaKind,
                                   spa103_render.extensionLoudness)) {
        STATE_TRACE("BUFFERED_SOUNDCHECK",
                    "kind=%u target_db=%d gain_milli=%u updates=%llu",
                    (unsigned)spa103_render.extensionMediaKind,
                    (int)spa103_render.soundCheck.setupTargetDb,
                    (unsigned)(spa103_render.soundCheck.targetGain * 1000.0f + 0.5f),
                    (unsigned long long)spa103_render.soundCheck.metadataUpdates);
    }
}

/* Explicit end-of-stream drain helper (retained for unit tests; live route switches
 * now preserve tails 1-for-1 inside the unified D-frame clock without adding delay). */
static int __attribute__((unused))
spa103_upmix_drain_locked(float *renderedF32, int32_t *rendered,
                          uint32_t packetSequence, uint32_t packetRTP)
{
    static const float silence[SPA_STEREO_UPMIX_MAX_FRAMES * 2];
    static float drain6[SPA_STEREO_UPMIX_MAX_FRAMES * SPA_PCM_5_1_CHANNELS];
    size_t left = spa103_render.stereoUpmix.config.backend == SPA_STEREO_UPMIX_SCENE
        ? spa_stereo_upmix_scene_latency_frames(&spa103_render.stereoUpmix.config) : 0u;
    const unsigned out = spa103_render.outputChannels;
    const unsigned upCh = spa103_render.stereoUpmix.config.output_channels;
    const int direct = (upCh == out);
    if ((out != SPA_PCM_5_1_CHANNELS && out != SPA_PCM_5_1_2_CHANNELS) ||
        (!direct && upCh != SPA_PCM_5_1_CHANNELS)) return -1;
    while (left) {
        size_t f, run = left > SPA_STEREO_UPMIX_MAX_FRAMES ? SPA_STEREO_UPMIX_MAX_FRAMES : left;
        float *upDst = direct ? renderedF32 : drain6;
        for (f = 0; f < run; f++)
            spa103_render.soundCheckGain[f] = spa103_render.upmixLastGain;
        if (spa_stereo_upmix_process_gain_f32(&spa103_render.stereoUpmix, silence,
                run, upDst, run, spa103_render.soundCheckGain) != SPA_STEREO_UPMIX_OK)
            return -1;
        if (!direct)
            spa103_widen_f32(drain6, upCh, renderedF32, out, run);
        spa_soundcheck_limit_f32(&spa103_render.soundCheck, renderedF32, run, out);
        spa103_quantize_f32_to_s32_locked(renderedF32, rendered, out, run);
        spa103_ring_push_locked(rendered, run, packetSequence, packetRTP);
        spa103_render.framesIn += run;
        left -= run;
    }
    return 0;
}

static int spa103_render_frame_ex(const uint8_t *packet, size_t length, int fromQueue,
                                  int haveStartEpoch, uint32_t initialStartEpoch)
{
    static uint8_t plaintext[SPA_103_APAP_MAX_FRAME];
    static float decoded[SPA_103_RENDER_MAX_SAMPLES];
    static float renderedF32[SPA_103_RENDER_MAX_SAMPLES];
    static int32_t rendered[SPA_103_RENDER_MAX_SAMPLES];
    uint8_t key[SPA_APAP_KEY_SIZE];
    spa_apap_extension_t ext;
    const uint8_t *audio = 0;
    size_t audioLength = 0;
    uint32_t frames = 0;
    uint32_t packetSequence = 0, packetRTP = 0;
    uint32_t cookieGeneration;
    uint32_t startLifecycleEpoch = 0;
    uint32_t gapExpected = 0;
    uint64_t gapCount = 0;
    uint64_t anomalyCount = 0;
    int openStage = 0, isApap = 1, rc, state;

    pthread_mutex_lock(&spa103_render.lock);
    state = spa103_render.state;
    isApap = spa103_render.packetFormatAPAP;
    startLifecycleEpoch = haveStartEpoch ? initialStartEpoch
                                         : spa103_render.lifecycle.flush_epoch;
    if (fromQueue && spa_apap_lifecycle_inflight_discarded(&spa103_render.lifecycle)) {
        spa103_invalidate_extension_meta_locked();
        pthread_mutex_unlock(&spa103_render.lock);
        return SPA103_RENDER_FRAME_DROPPED_FLUSH;
    }
    pthread_mutex_unlock(&spa103_render.lock);
    if (state != SPA_103_RENDER_WAITING && state != SPA_103_RENDER_RUNNING &&
        state != SPA_103_RENDER_COOKIE_FAILED && state != SPA_103_RENDER_UNSUPPORTED_LAYOUT)
        return SPA103_RENDER_FRAME_CONSUMED;

    pthread_mutex_lock(&spa103_lock);
    memcpy(key, spa103_receiver.shk, sizeof(key));
    pthread_mutex_unlock(&spa103_lock);

    if (!spa103_open_packet(key, packet, length, isApap, plaintext,
                            sizeof(plaintext), &ext, &audio, &audioLength,
                            &openStage)) {
        memset(key, 0, sizeof(key));
        pthread_mutex_lock(&spa103_render.lock);
        anomalyCount = openStage == 0 ? ++spa103_render.authFailed
                                      : ++spa103_render.tlvFailed;
        pthread_mutex_unlock(&spa103_render.lock);
        spa103_trace_packet_anomaly(openStage == 0 ? "auth" : "extension",
                                    anomalyCount, SPA_APAC_ERR_DECODE);
        return SPA103_RENDER_FRAME_CONSUMED;
    }
    memset(key, 0, sizeof(key));

    packetSequence = spa103_packet_sequence(packet, isApap);
    packetRTP = spa103_packet_rtp(packet, isApap);
    if (spa103_render_drop_for_flush(fromQueue, &startLifecycleEpoch,
                                     packetSequence, packetRTP))
        return SPA103_RENDER_FRAME_DROPPED_FLUSH;

    /* A refused cookie used to end the session's audio: the state stuck and
     * every later packet was swallowed here, so one transient decoder failure
     * or one unsupported item silenced all the tracks after it until the next
     * SETUP.  The refusal belongs to that cookie only. */
    if (state == SPA_103_RENDER_COOKIE_FAILED || state == SPA_103_RENDER_UNSUPPORTED_LAYOUT) {
        uint32_t generationNow = spa103_cookie_generation_snapshot();
        int retry;

        pthread_mutex_lock(&spa103_render.lock);
        if (spa103_render_packet_flushed_locked(fromQueue, startLifecycleEpoch,
                                                packetSequence, packetRTP)) {
            pthread_mutex_unlock(&spa103_render.lock);
            return SPA103_RENDER_FRAME_DROPPED_FLUSH;
        }
        retry = spa103_render.state == state &&
                ((ext.hasMagicCookieId &&
                  (!spa103_render.haveRejectedCookieId ||
                   spa103_render.rejectedCookieId != (int64_t)ext.magicCookieId)) ||
                 spa103_render.rejectedCookieGeneration != generationNow);
        if (retry) spa103_render.state = SPA_103_RENDER_WAITING;
        pthread_mutex_unlock(&spa103_render.lock);
        if (!retry) return SPA103_RENDER_FRAME_CONSUMED;
        LOG_WARN(LOG_MODULE,
                 "buffer103: new cookie after a refused one (%s); trying the decoder again",
                 spa103_render_state_name(state));
    }

    pthread_mutex_lock(&spa103_render.lock);
    if (spa103_render_packet_flushed_locked(fromQueue, startLifecycleEpoch,
                                            packetSequence, packetRTP)) {
        pthread_mutex_unlock(&spa103_render.lock);
        return SPA103_RENDER_FRAME_DROPPED_FLUSH;
    }
    state = spa_apap_lifecycle_playing(&spa103_render.lifecycle);
    pthread_mutex_unlock(&spa103_render.lock);
    if (!state)
        return SPA103_RENDER_FRAME_RETRY; /* authenticated AU remains receiver-owned */

    if (!audioLength) {
        pthread_mutex_lock(&spa103_render.lock);
        if (spa103_render_packet_flushed_locked(fromQueue, startLifecycleEpoch,
                                                packetSequence, packetRTP)) {
            pthread_mutex_unlock(&spa103_render.lock);
            return SPA103_RENDER_FRAME_DROPPED_FLUSH;
        }
        if (!spa_apap_lifecycle_playing(&spa103_render.lifecycle)) {
            pthread_mutex_unlock(&spa103_render.lock);
            return SPA103_RENDER_FRAME_RETRY;
        }
        spa103_note_authenticated_sequence_locked(packetSequence, &gapExpected, &gapCount);
        spa103_observe_extension_locked(&ext);
        spa103_render.stateOnlyPackets++;
        pthread_mutex_unlock(&spa103_render.lock);
        spa103_trace_sequence_gap(gapExpected, packetSequence, gapCount);
        return SPA103_RENDER_FRAME_CONSUMED;
    }

    if (spa103_render.probeFraming) {
        pthread_mutex_lock(&spa103_render.lock);
        if (spa103_render_packet_flushed_locked(fromQueue, startLifecycleEpoch,
                                                packetSequence, packetRTP)) {
            pthread_mutex_unlock(&spa103_render.lock);
            return SPA103_RENDER_FRAME_DROPPED_FLUSH;
        }
        if (!spa_apap_lifecycle_playing(&spa103_render.lifecycle)) {
            pthread_mutex_unlock(&spa103_render.lock);
            return SPA103_RENDER_FRAME_RETRY;
        }
        spa103_note_authenticated_sequence_locked(packetSequence, &gapExpected, &gapCount);
        pthread_mutex_unlock(&spa103_render.lock);
        spa103_trace_sequence_gap(gapExpected, packetSequence, gapCount);
#if ENABLE_AUDIO_DIAGNOSTICS
        static int reported;
        /* Elementary-stream dump for offline decoder work: 4-byte little-endian length, then
         * that many bytes of raw access unit, repeated.  Only under an index we cannot decode,
         * so it never touches a working audio path, and bounded so a long session cannot fill
         * /dev/shmem.  This is decrypted audio on disk -- fine for debugging one's own unit,
         * but delete it when done and do not ship a build that writes it. */
        static FILE *es;
        static size_t esBytes;
        if (log_verbose() && audio && audioLength && esBytes < SPA_103_ES_DUMP_LIMIT) {
            if (!es) {
                es = fopen(SPA_103_ES_DUMP_PATH, "wb");
                if (es) setvbuf(es, 0, _IOFBF, 32768);
            }
            if (es) {
                uint8_t len[4];
                len[0] = (uint8_t)(audioLength & 0xff);
                len[1] = (uint8_t)((audioLength >> 8) & 0xff);
                len[2] = (uint8_t)((audioLength >> 16) & 0xff);
                len[3] = (uint8_t)((audioLength >> 24) & 0xff);
                fwrite(len, 1, 4, es);
                fwrite(audio, 1, audioLength, es);
                esBytes += audioLength + 4;
                if (esBytes >= SPA_103_ES_DUMP_LIMIT) {
                    fflush(es);
                    LOG_WARN(LOG_MODULE,
                             "buffer103: elementary-stream dump full at %u bytes: %s",
                             (unsigned)esBytes, SPA_103_ES_DUMP_PATH);
                } else if ((esBytes & 0x3ffff) < (unsigned)audioLength) {
                    fflush(es);
                }
            }
        }
        if (!reported && audio && audioLength) {
            size_t n = audioLength < 24 ? audioLength : 24;
            char hex[3 * 24 + 1];
            size_t i;
            reported = 1;
            for (i = 0; i < n; i++) sprintf(hex + i * 3, "%02x ", audio[i]);
            hex[n * 3 - 1] = 0;
            LOG_WARN(LOG_MODULE,
                     "buffer103: framing probe, index %lld, access unit %u bytes, first: %s"
                     " -- ADTS starts ff f?, a raw AU does not; elementary stream -> %s",
                     (long long)spa103_render.formatIndex, (unsigned)audioLength, hex,
                     SPA_103_ES_DUMP_PATH);
        }
#endif
        return SPA103_RENDER_FRAME_CONSUMED;
    }

    /* Bring the decoder up on the first frame that names a cookie we hold.  Doing it here rather
     * than at SETUP is not laziness: SETMAGICCOOKIE arrives asynchronously on the RTSP control
     * connection and may land after the first APAP frame. */
    cookieGeneration = spa103_cookie_generation_snapshot();
    pthread_mutex_lock(&spa103_render.lock);
    if (spa103_render_packet_flushed_locked(fromQueue, startLifecycleEpoch,
                                            packetSequence, packetRTP)) {
        pthread_mutex_unlock(&spa103_render.lock);
        return SPA103_RENDER_FRAME_DROPPED_FLUSH;
    }
    if (!spa_apap_lifecycle_playing(&spa103_render.lifecycle)) {
        pthread_mutex_unlock(&spa103_render.lock);
        return SPA103_RENDER_FRAME_RETRY;
    }
    if (!spa103_render.decoder ||
        (ext.hasMagicCookieId && spa103_render.haveCookieId &&
         spa103_render.cookieId != (int64_t)ext.magicCookieId) ||
        spa103_render.cookieGeneration != cookieGeneration) {
        uint8_t *cookie = 0;
        size_t cookieSize = 0;
        spa_apac_stream_info_t info;
        enum spa_decoded_pcm_kind decodedPcmKind = SPA_DECODED_PCM_OTHER;
        uint32_t channels = 0, frameLength = 0, sampleRate = 0;
        int64_t verifiedIndex = -1;
        const char *codecName;

        pthread_mutex_unlock(&spa103_render.lock);
        /* Every packet carries the cookie for the format it is in, so a track that changes
         * codec brings its own configuration and there is nothing to wait for.  Fall back to
         * the stored one only for a stream that does not repeat it. */
        if (ext.magicCookie && ext.magicCookieLength) {
            cookie = (uint8_t *)malloc(ext.magicCookieLength);
            if (cookie) {
                memcpy(cookie, ext.magicCookie, ext.magicCookieLength);
                cookieSize = ext.magicCookieLength;
            }
        }
        if (!cookie)
            cookie = spa103_copy_cookie(ext.hasMagicCookieId, (int64_t)ext.magicCookieId,
                                        &cookieSize);
        if (!cookie) {
            pthread_mutex_lock(&spa103_render.lock);
            if (spa103_render_packet_flushed_locked(fromQueue, startLifecycleEpoch,
                                                    packetSequence, packetRTP)) {
                pthread_mutex_unlock(&spa103_render.lock);
                return SPA103_RENDER_FRAME_DROPPED_FLUSH;
            }
            pthread_mutex_unlock(&spa103_render.lock);
            return SPA103_RENDER_FRAME_RETRY;
        }

        pthread_mutex_lock(&spa103_render.lock);
        if (spa103_render_packet_flushed_locked(fromQueue, startLifecycleEpoch,
                                                packetSequence, packetRTP)) {
            pthread_mutex_unlock(&spa103_render.lock);
            free(cookie);
            return SPA103_RENDER_FRAME_DROPPED_FLUSH;
        }
        if (!spa_apap_lifecycle_playing(&spa103_render.lifecycle)) {
            pthread_mutex_unlock(&spa103_render.lock);
            free(cookie);
            return SPA103_RENDER_FRAME_RETRY;
        }
        spa103_note_authenticated_sequence_locked(packetSequence, &gapExpected, &gapCount);
        spa_soundcheck_discontinuity(&spa103_render.soundCheck);
        spa103_render.haveExtensionMediaKind = 0;
        spa103_render.haveExtensionLoudness = 0;
        spa103_observe_extension_locked(&ext);
        if (ext.hasFormatIndex &&
            !spa103_codec_for_index((int64_t)ext.formatIndex)) {
            if (spa103_render.ignoredFormatIndex != (int64_t)ext.formatIndex) {
                spa103_render.ignoredFormatIndex = (int64_t)ext.formatIndex;
                LOG_WARN(LOG_MODULE,
                         "buffer103: ignoring unsupported format announcement %llu; staying on %lld",
                         (unsigned long long)ext.formatIndex,
                         (long long)spa103_render.formatIndex);
            }
            ext.hasFormatIndex = 0;
        }
        /* A new decoder/cookie is a discontinuity even when its index happens
         * to stay the same.  Never let rear-filter history cross it.  The
         * reset itself is done by the render loop: when the new item goes
         * around the upmixer (discrete 5.1), the 21 ms it still holds of the
         * outgoing item are played out first instead of being thrown away. */
        spa103_render.upmixResetPending = 1;
        spa_height_bass_mgmt_reset(&spa103_render.heightBassMgmt);
        spa103_render.heightBassMgmtLive = 0;
        spa103_render.heightBassMgmtInit = 0;
        spa103_render.heightBassMgmtMix = 0.0f;
        spa103_render.foldReduction = 0.0f;
        spa103_render.railReduction = 0.0f;
        spa103_render.decodedPcmKind = SPA_DECODED_PCM_OTHER;
        if (ext.hasFormatIndex && (int64_t)ext.formatIndex != spa103_render.formatIndex) {
            const spa_apac_codec_api_t *next = spa103_codec_for_index((int64_t)ext.formatIndex);
            const spa_apac_codec_api_t *previous = spa103_render.codec;
            LOG_WARN(LOG_MODULE,
                     "buffer103: stream switched format index %lld -> %llu; %s",
                     (long long)spa103_render.formatIndex,
                     (unsigned long long)ext.formatIndex,
                     next ? "rebuilding the decoder" : "no decoder for it, muting");
            STATE_TRACE("BUFFERED_FORMAT_SWITCH",
                        "old_index=%lld new_index=%llu decoder_available=%d",
                        (long long)spa103_render.formatIndex,
                        (unsigned long long)ext.formatIndex, next ? 1 : 0);
            /* The decoder handle belongs to the API which created it.  Destroy it before
             * publishing the next API: AAC and APAC intentionally share one opaque interface,
             * but their handle layouts and destructors are unrelated. */
            if (spa103_render.decoder && previous) {
                previous->destroy(spa103_render.decoder);
                spa103_render.decoder = 0;
            }
            spa103_render.formatSwitches++;
            spa103_render.formatIndex = (int64_t)ext.formatIndex;
            spa103_render.codec = next;
        }
        if (!spa103_render.codec) {
            pthread_mutex_unlock(&spa103_render.lock);
            free(cookie);
            spa103_trace_sequence_gap(gapExpected, packetSequence, gapCount);
            return SPA103_RENDER_FRAME_CONSUMED;
        }
        if (spa103_render.decoder && spa103_render.codec) {
            spa103_render.codec->destroy(spa103_render.decoder);
            spa103_render.decoder = 0;
        }
        rc = spa103_render.codec->create(cookie, cookieSize, &spa103_render.decoder,
                                         &channels, &frameLength, &sampleRate);
        /* Apple changes codec inside one type-103 session -- stereo AAC-LC for ordinary tracks,
         * APAC for spatial ones. TLV 2 announces the transport index, but the inline cookie is
         * still authoritative: if the announced decoder rejects it, try the alternate and retain
         * only the API which accepted the cookie. */
        if (rc != SPA_APAC_OK) {
            const spa_apac_codec_api_t *alt = spa103_alternate_codec(spa103_render.codec);
            if (alt) {
                spa_apac_decoder_t *other = 0;
                uint32_t altChannels = 0, altFrameLength = 0, altSampleRate = 0;
                int altRc = alt->create(cookie, cookieSize, &other,
                                        &altChannels, &altFrameLength, &altSampleRate);
                if (altRc == SPA_APAC_OK) {
                    if (spa103_render.decoder)
                        spa103_render.codec->destroy(spa103_render.decoder);
                    spa103_render.decoder = other;
                    spa103_render.codec   = alt;
                    channels = altChannels; frameLength = altFrameLength; sampleRate = altSampleRate;
                    rc = SPA_APAC_OK;
                    spa103_render.formatSwitches++;
                }
            }
        }
        codecName = spa103_render.codec == spa103_render.apacCodec ? "APAC" : "AAC-LC";
        spa103_render.cookieGeneration = cookieGeneration;
        {
            char cookieHex[129];
            size_t hexBytes = cookieSize < 64u ? cookieSize : 64u;
            static const char kHex[] = "0123456789abcdef";
            size_t hi;
            for (hi = 0; hi < hexBytes; hi++) {
                cookieHex[hi * 2u]     = kHex[(cookie[hi] >> 4) & 0xfu];
                cookieHex[hi * 2u + 1u] = kHex[cookie[hi] & 0xfu];
            }
            cookieHex[hexBytes * 2u] = '\0';
            free(cookie);
            cookie = 0;
            memset(&info, 0, sizeof(info));
            if (rc == SPA_APAC_OK)
                rc = spa103_render.codec->getInfo(spa103_render.decoder, &info);
            if (rc == SPA_APAC_OK)
                decodedPcmKind = spa_classify_decoded_pcm(
                    spa103_render.codec == spa103_render.apacCodec,
                    channels, sampleRate, info.channelLayoutTag);
            if (rc == SPA_APAC_OK)
                verifiedIndex = spa103_verified_index(spa103_render.codec,
                                                      channels, sampleRate);
            /* A track that is not natively spatial may decode to a narrower layout,
             * including AAC-LC stereo. The sender's preferred buffered list starts
             * there, so this is ordinary content, not an error. Refusing it destroyed
             * the decoder, so nothing played and the phone skipped the item; that is
             * why only natively-Atmos tracks worked. Take
             * anything from mono up to our output width and widen it below. */
            {
                int allowAtmos512 =
                    spa_audio_config()->atmos ||
                    spa103_render.outputChannels == SPA_PCM_5_1_2_CHANNELS ||
                    spa103_render.formatIndex == SPA_APAC_48K_5_1_2;
                int narrower = channels >= 1 && channels < SPA_PCM_5_1_CHANNELS;
                int nativeSpatial =
                    decodedPcmKind == SPA_DECODED_PCM_APAC_5_1 ||
                    (decodedPcmKind == SPA_DECODED_PCM_APAC_5_1_2 && allowAtmos512);
                if (rc != SPA_APAC_OK ||
                    frameLength != SPA_103_RENDER_FRAMES || sampleRate != SPA_SR ||
                    (!narrower && !nativeSpatial)) {
                int64_t rejectedFormatIndex = spa103_render.formatIndex;
                if (spa103_render.decoder) {
                    spa103_render.codec->destroy(spa103_render.decoder);
                    spa103_render.decoder = 0;
                }
                if (rc == SPA_APAC_OK)
                    spa103_render.state = SPA_103_RENDER_UNSUPPORTED_LAYOUT;
                else
                    spa103_render.state = SPA_103_RENDER_COOKIE_FAILED;
                spa103_render.rejectedCookieId = (int64_t)ext.magicCookieId;
                spa103_render.haveRejectedCookieId = ext.hasMagicCookieId;
                spa103_render.rejectedCookieGeneration = cookieGeneration;
                pthread_mutex_unlock(&spa103_render.lock);
                LOG_ERROR(LOG_MODULE,
                          "buffer103: %s decoder setup rejected status=%d cookie=%u bytes (%s) "
                          "setupIndex=%lld geometry=%uHz/%uch/%u layout=%#x kind=%s; "
                          "capture continues",
                          codecName, rc, (unsigned)cookieSize, cookieHex,
                          (long long)rejectedFormatIndex,
                          (unsigned)sampleRate, (unsigned)channels, (unsigned)frameLength,
                          (unsigned)info.channelLayoutTag,
                          spa103_decoded_pcm_kind_name(decodedPcmKind));
                STATE_TRACE("BUFFERED_DECODER_REJECT",
                            "codec=%s status=%d cookie_bytes=%u setup_index=%lld "
                            "rate=%u channels=%u frame_length=%u layout=0x%x kind=%s",
                            codecName, rc, (unsigned)cookieSize,
                            (long long)rejectedFormatIndex,
                            (unsigned)sampleRate, (unsigned)channels,
                            (unsigned)frameLength, (unsigned)info.channelLayoutTag,
                            spa103_decoded_pcm_kind_name(decodedPcmKind));
                spa103_trace_sequence_gap(gapExpected, packetSequence, gapCount);
                return SPA103_RENDER_FRAME_CONSUMED;
                }
            }
            if (verifiedIndex >= 0 && verifiedIndex != spa103_render.formatIndex) {
                LOG_WARN(LOG_MODULE,
                         "buffer103: cookie/geometry corrected active index %lld -> %lld",
                         (long long)spa103_render.formatIndex,
                         (long long)verifiedIndex);
                STATE_TRACE("BUFFERED_FORMAT_VERIFIED",
                            "announced_index=%lld verified_index=%lld",
                            (long long)spa103_render.formatIndex,
                            (long long)verifiedIndex);
                spa103_render.formatIndex = verifiedIndex;
                spa103_render.formatSwitches++;
            }
            spa103_render.decoderChannels = channels;
            spa103_render.cookieId = (int64_t)ext.magicCookieId;
            spa103_render.haveCookieId = ext.hasMagicCookieId;
            spa103_render.sampleRate = sampleRate;
            spa103_render.sourceChannels = channels;
            spa103_render.channelLayoutTag = info.channelLayoutTag;
            spa103_render.decodedPcmKind = decodedPcmKind;
            spa103_render.state = SPA_103_RENDER_RUNNING;
            {
                char elemBuf[80];
                char remapBuf[64];
                size_t epos = 0, rpos = 0;
                unsigned ei;
                elemBuf[0] = '\0';
                for (ei = 0; ei < info.numElements && epos + 8u < sizeof(elemBuf); ei++) {
                    const char *tname =
                        info.elementTypes[ei] == 0 ? "SCE" :
                        info.elementTypes[ei] == 1 ? "CPE" :
                        info.elementTypes[ei] == 3 ? "LFE" : "?";
                    epos += (size_t)snprintf(elemBuf + epos, sizeof(elemBuf) - epos,
                                             "%s%s(%u)", ei ? "," : "", tname,
                                             (unsigned)info.elementTypes[ei]);
                }
                if (info.hasRemap) {
                    unsigned nc = channels < SPA_APAC_MAX_CHANNELS ? channels : SPA_APAC_MAX_CHANNELS;
                    remapBuf[0] = '\0';
                    for (ei = 0; ei < nc && rpos + 6u < sizeof(remapBuf); ei++) {
                        rpos += (size_t)snprintf(remapBuf + rpos, sizeof(remapBuf) - rpos,
                                                 "%s%u", ei ? "," : "",
                                                 (unsigned)info.remap[ei]);
                    }
                } else {
                    snprintf(remapBuf, sizeof(remapBuf), "none");
                }
                LOG_INFO(LOG_MODULE,
                         "buffer103: %s decoder up setupIndex=%lld id=%lld %u Hz %u ch "
                         "%u frames/packet layout=%#x kind=%s elements=[%s] remap=%s "
                         "cookie(%u)=%s%s",
                         codecName, (long long)spa103_render.formatIndex,
                         (long long)spa103_render.cookieId, (unsigned)sampleRate,
                         (unsigned)channels, (unsigned)frameLength,
                         (unsigned)info.channelLayoutTag,
                         spa103_decoded_pcm_kind_name(decodedPcmKind),
                         elemBuf, remapBuf, (unsigned)cookieSize, cookieHex,
                         channels < spa103_render.outputChannels ? " -- widened to the sink width" : "");
            }
            STATE_TRACE("BUFFERED_DECODER_READY",
                        "codec=%s setup_index=%lld cookie_id=%lld rate=%u "
                        "channels=%u frame_length=%u layout=0x%x kind=%s "
                        "output_channels=%u",
                        codecName, (long long)spa103_render.formatIndex,
                        (long long)spa103_render.cookieId, (unsigned)sampleRate,
                        (unsigned)channels, (unsigned)frameLength,
                        (unsigned)info.channelLayoutTag,
                        spa103_decoded_pcm_kind_name(decodedPcmKind),
                        (unsigned)spa103_render.outputChannels);
        }
    } else {
        spa103_note_authenticated_sequence_locked(packetSequence, &gapExpected, &gapCount);
        spa103_observe_extension_locked(&ext);
        if (ext.hasFormatIndex &&
            !spa103_codec_for_index((int64_t)ext.formatIndex)) {
            if (spa103_render.ignoredFormatIndex != (int64_t)ext.formatIndex) {
                spa103_render.ignoredFormatIndex = (int64_t)ext.formatIndex;
                LOG_WARN(LOG_MODULE,
                         "buffer103: ignoring unsupported format announcement %llu; staying on %lld",
                         (unsigned long long)ext.formatIndex,
                         (long long)spa103_render.formatIndex);
            }
            ext.hasFormatIndex = 0;
        }
    }

    spa103_render.decodeCalls++;
    rc = spa103_render.codec->decodeF32(spa103_render.decoder, audio, audioLength,
                                        decoded, SPA_103_RENDER_MAX_SAMPLES, &frames);
    if (rc != SPA_APAC_OK) {
        anomalyCount = ++spa103_render.decodeFailed;
        pthread_mutex_unlock(&spa103_render.lock);
        spa103_trace_sequence_gap(gapExpected, packetSequence, gapCount);
        spa103_trace_packet_anomaly("decode", anomalyCount, rc);
        return SPA103_RENDER_FRAME_CONSUMED;
    }
    if (!frames) {
        anomalyCount = ++spa103_render.zeroFrameDecodes;
        pthread_mutex_unlock(&spa103_render.lock);
        spa103_trace_sequence_gap(gapExpected, packetSequence, gapCount);
        spa103_trace_packet_anomaly("zero-pcm", anomalyCount, rc);
        return SPA103_RENDER_FRAME_CONSUMED;
    }
    if (frames) {
        unsigned dch = spa103_render.decoderChannels;
        unsigned out = spa103_render.outputChannels;
        size_t sourceStart = 0, renderFrames = frames, at = 0;

        if (!dch || dch > SPA_103_RENDER_MAX_CHANNELS ||
            !out || out > SPA_103_RENDER_MAX_CHANNELS ||
            frames > SPA_103_RENDER_MAX_SAMPLES / dch) {
            anomalyCount = ++spa103_render.decodeFailed;
            pthread_mutex_unlock(&spa103_render.lock);
            spa103_trace_sequence_gap(gapExpected, packetSequence, gapCount);
            spa103_trace_packet_anomaly("decode-output", anomalyCount,
                                        SPA_APAC_ERR_OUTPUT_SPACE);
            return SPA103_RENDER_FRAME_CONSUMED;
        }

        /* Observe source PCM before channel synthesis.  In particular, an
         * optional metadata-free fallback must measure the stereo programme,
         * not a six-wide buffer containing synthesized/zero channels. */
        spa_soundcheck_observe_f32(&spa103_render.soundCheck, decoded,
                                   frames, dch);

        /* APAP fields 4/5 are CMTime durations, not decoder commands.  Match
         * Pioneer: decode the complete compressed access unit first, then
         * remove whole interleaved PCM frames before reorder/upmix/ring.  In
         * particular, trimmed stereo never enters the upmixer's history. */
        spa_apap_trim_window(&ext, spa103_render.sampleRate, frames,
                             &sourceStart, &renderFrames);

        /* Cinemo may release several AAC callbacks for one access unit (up to
         * 4096 stereo frames).  The former backwards in-place widening then
         * wrote beyond decoded[8192].  Keep decoded as the source and render
         * bounded, chronological blocks into a separate PCM8-sized buffer. */
        while (at < renderFrames) {
            static const float silenceStereo[SPA_STEREO_UPMIX_MAX_FRAMES * 2];
            static const float silenceBed[SPA_STEREO_UPMIX_MAX_FRAMES * SPA_PCM_5_1_2_CHANNELS];
            static float foldedStereo[SPA_STEREO_UPMIX_MAX_FRAMES * 2];
            static float directIn[SPA_STEREO_UPMIX_MAX_FRAMES * SPA_PCM_5_1_2_CHANNELS];
            static float directOut[SPA_STEREO_UPMIX_MAX_FRAMES * SPA_PCM_5_1_2_CHANNELS];
            static float upmixOut[SPA_STEREO_UPMIX_MAX_FRAMES * SPA_PCM_5_1_2_CHANNELS];
            static float upmix6[SPA_STEREO_UPMIX_MAX_FRAMES * SPA_PCM_5_1_CHANNELS];
            static float nhOut[SPA_STEREO_UPMIX_MAX_FRAMES * SPA_PCM_5_1_2_CHANNELS];
            static float alignedGain[SPA_STEREO_UPMIX_MAX_FRAMES];
            static float stereoGainBuf[SPA_STEREO_UPMIX_MAX_FRAMES];
            static float unityGain[SPA_STEREO_UPMIX_MAX_FRAMES];
            static uint8_t outLane[SPA_STEREO_UPMIX_MAX_FRAMES];
            static uint32_t outSeq[SPA_STEREO_UPMIX_MAX_FRAMES];
            static uint32_t outRtp[SPA_STEREO_UPMIX_MAX_FRAMES];
            static uint32_t outOffset[SPA_STEREO_UPMIX_MAX_FRAMES];
            static uint8_t outMediaValid[SPA_STEREO_UPMIX_MAX_FRAMES];
            static uint8_t outPruned[SPA_STEREO_UPMIX_MAX_FRAMES];
            const float *src = decoded + (sourceStart + at) * dch;
            enum spa_decoded_pcm_action action = spa_select_decoded_pcm_action(
                spa103_render.decodedPcmKind, dch, out,
                spa103_render.sampleRate);
            size_t run = renderFrames - at;
            size_t f;
            int ranHeightBassMgmt = 0;
            const int curSpatialEnable = __atomic_load_n(&spa_spatial_enable, __ATOMIC_RELAXED);
            const int curUpmixLevel    = spa_audio_effective_upmix_level();
            const int curHeight20      = __atomic_load_n(&spa_height_20, __ATOMIC_RELAXED);
            const int curHeight51      = __atomic_load_n(&spa_height_51, __ATOMIC_RELAXED);
            const uint32_t D           = spa103_render.sessionDelayFrames;
            const int upmixOutOk       = (out == SPA_PCM_5_1_CHANNELS || out == SPA_PCM_5_1_2_CHANNELS);
            const int is512Input       =
                spa103_render.decodedPcmKind == SPA_DECODED_PCM_APAC_5_1_2 &&
                dch == SPA_PCM_5_1_2_CHANNELS;
            const int spatialFold      =
                (action == SPA_DECODED_PCM_ACTION_REORDER_5_1 || is512Input) &&
                !curSpatialEnable && upmixOutOk;
            const float *rawGain;
            const float *upmixSrc = NULL;
            const float *nhSrc = NULL;
            uint8_t curLane = (uint8_t)SPA_DELAY_LANE_DIRECT;
            int upmixOk = 0;
            int resetUpmixAfter = 0;
            int resetNhAfter = 0;

            if (run > SPA_STEREO_UPMIX_MAX_FRAMES)
                run = SPA_STEREO_UPMIX_MAX_FRAMES;

#ifdef CARPLAY_CABIN_LAB
            /* Trimmed decoder samples, before fold, gain, delay and mapping. */
            cabin_push(CABIN_BUFFERED, src, run, dch, spa103_render.sampleRate,
                       spa103_render.decodedPcmKind == SPA_DECODED_PCM_OTHER ? CABIN_UNKNOWN : 0,
                       spa103_render.decodedPcmKind);
#endif
            /* Contiguous decoder/cookie change: reset song-level upmix state without
             * discarding any pending D-frame tail or adding extra silence frames. */
            if (spa103_render.upmixResetPending) {
                (void)spa_stereo_upmix_scene_track_change(&spa103_render.stereoUpmix);
                spa103_render.upmixResetPending = 0;
            }

            rawGain = spa_soundcheck_take_gains(
                &spa103_render.soundCheck, spa103_render.soundCheckGain, run);

            /* 1. Prepare current-timestamp direct/fallback PCM and select the active lane. */
            if (spatialFold) {
                const int is512 = (dch == SPA_PCM_5_1_2_CHANNELS);
                spa103_report_format_locked(SPA_BUS_FMT_2_0);
                for (f = 0; f < run; f++) {
                    const float *s = src + f * dch;
                    const float kM3db = 0.70710678f;
                    float keep = 1.0f - spa103_render.foldReduction;
                    float l, r;
                    if (is512) {
                        /* APAC-5.1.2 order: L, R, C, LFE, Ls, Rs, Tl, Tr */
                        float c_m3db = s[2] * kM3db;
                        l = (s[0] + c_m3db + s[4] * kM3db + s[6] * kM3db) * keep;
                        r = (s[1] + c_m3db + s[5] * kM3db + s[7] * kM3db) * keep;
                    } else {
                        /* APAC-5.1 decoder order: C, L, R, Ls, Rs, LFE */
                        float c_m3db  = s[0] * kM3db;
                        float ls_m3db = s[3] * kM3db;
                        float rs_m3db = s[4] * kM3db;
                        l = (s[1] + c_m3db + ls_m3db) * keep;
                        r = (s[2] + c_m3db + rs_m3db) * keep;
                    }
                    {
                        float al = l < 0.0f ? -l : l;
                        float ar = r < 0.0f ? -r : r;
                        float peak = al > ar ? al : ar;
                        if (peak > 1.0f) {
                            const float k = 1.0f / peak;
                            l *= k; r *= k;
                            keep *= k;
                        }
                    }
                    spa103_render.foldReduction = (1.0f - keep) * (1.0f - 1.0f / 7200.0f);
                    if (spa103_render.foldReduction < 1.0e-5f)
                        spa103_render.foldReduction = 0.0f;
                    foldedStereo[f * 2 + 0] = l;
                    foldedStereo[f * 2 + 1] = r;
                }
                spa103_widen_f32(foldedStereo, 2u, directIn, out, run);
                curLane = (uint8_t)SPA_DELAY_LANE_UPMIX;
                upmixSrc = foldedStereo;
            } else if (action == SPA_DECODED_PCM_ACTION_REORDER_5_1) {
                const int canHeight51 =
                    D > 0u &&
                    out == SPA_PCM_5_1_2_CHANNELS &&
                    spa103_render.stereoUpmix.config.profile == SPA_UPMIX_PROFILE_CLEAR_512 &&
                    spa103_render.stereoUpmix.config.output_channels == SPA_PCM_5_1_2_CHANNELS &&
                    spa103_render.nativeHeight.initialized;
                spa103_report_format_locked(SPA_BUS_FMT_5_1);
                if (out == SPA_PCM_5_1_CHANNELS)
                    spa_reorder_5_1_decoder_to_declared_f32(src, run, directIn);
                else
                    spa103_reorder_5_1_f32(src, directIn, out, run);
                curLane = (uint8_t)(canHeight51 ? SPA_DELAY_LANE_DIRECT_NH : SPA_DELAY_LANE_DIRECT_51);
                if (canHeight51) nhSrc = directIn;
            } else if (action == SPA_DECODED_PCM_ACTION_STEREO_UPMIX) {
                spa103_report_format_locked(SPA_BUS_FMT_2_0);
                spa103_widen_f32(src, dch, directIn, out, run);
                curLane = (uint8_t)SPA_DELAY_LANE_UPMIX;
                upmixSrc = src;
            } else if (dch < out) {
                spa103_report_format_locked(dch >= SPA_PCM_5_1_CHANNELS ? SPA_BUS_FMT_5_1 : SPA_BUS_FMT_2_0);
                spa103_widen_f32(src, dch, directIn, out, run);
                curLane = (uint8_t)(dch >= SPA_PCM_5_1_CHANNELS ? SPA_DELAY_LANE_DIRECT_51 : SPA_DELAY_LANE_DIRECT);
            } else if (spa103_render.decodedPcmKind ==
                           SPA_DECODED_PCM_APAC_5_1_2 &&
                       spa103_render.formatIndex == SPA_APAC_48K_5_1_2 &&
                       dch == SPA_PCM_5_1_2_CHANNELS &&
                       out == SPA_PCM_5_1_CHANNELS) {
                spa103_report_format_locked(SPA_BUS_FMT_5_1);
                if (spa103_render.atmosMode == SPA_ATMOS_DOWNMIX)
                    spa_downmix_5_1_2_f32(src, run, directIn);
                else
                    spa_drop_5_1_2_f32(src, run, directIn);
                curLane = (uint8_t)SPA_DELAY_LANE_DIRECT_51;
            } else if (dch == out) {
                const int isAtmos512 =
                    (out == SPA_PCM_5_1_2_CHANNELS &&
                     spa103_render.decodedPcmKind == SPA_DECODED_PCM_APAC_5_1_2);
                spa103_report_format_locked(out == SPA_PCM_5_1_2_CHANNELS ? SPA_BUS_FMT_5_1_2 : SPA_BUS_FMT_5_1);
                memcpy(directIn, src, run * out * sizeof(*directIn));
                if (isAtmos512) {
                    const int busHbm = __atomic_load_n(&spa_height_bm_512, __ATOMIC_RELAXED);
                    const int wantHbm = (busHbm >= 0) ? (busHbm != 0) : (spa103_render.heightBassMgmtEnabled != 0);
                    const float targetMix = wantHbm ? 1.0f : 0.0f;
                    if (!spa103_render.heightBassMgmtInit) {
                        spa103_render.heightBassMgmtMix = targetMix;
                        spa103_render.heightBassMgmtInit = 1;
                    }
                    if (spa103_render.heightBassMgmtMix == 1.0f && targetMix == 1.0f) {
                        spa_height_bass_mgmt_5_1_2_f32(&spa103_render.heightBassMgmt,
                                                       directIn, run);
                        spa103_render.heightBassMgmtLive = 1;
                        ranHeightBassMgmt = 1;
                    } else if (spa103_render.heightBassMgmtMix > 0.0f || targetMix > 0.0f) {
                        static float hbmWet[SPA_STEREO_UPMIX_MAX_FRAMES * SPA_PCM_5_1_2_CHANNELS];
                        float mix = spa103_render.heightBassMgmtMix;
                        memcpy(hbmWet, directIn, run * SPA_PCM_5_1_2_CHANNELS * sizeof(float));
                        spa_height_bass_mgmt_5_1_2_f32(&spa103_render.heightBassMgmt,
                                                       hbmWet, run);
                        for (f = 0; f < run; f++) {
                            float *d = directIn + f * SPA_PCM_5_1_2_CHANNELS;
                            const float *w = hbmWet + f * SPA_PCM_5_1_2_CHANNELS;
                            if (mix < targetMix) {
                                mix += SPA_TRIM_STEP_PER_FRAME;
                                if (mix > targetMix) mix = targetMix;
                            } else if (mix > targetMix) {
                                mix -= SPA_TRIM_STEP_PER_FRAME;
                                if (mix < targetMix) mix = targetMix;
                            }
                            if (mix > 0.0f) {
                                const float dry = 1.0f - mix;
                                /* spa_height_bass_mgmt_5_1_2_f32 modifies L(0) and R(1) only. */
                                d[0] = d[0] * dry + w[0] * mix;
                                d[1] = d[1] * dry + w[1] * mix;
                            }
                        }
                        spa103_render.heightBassMgmtMix = mix;
                        if (mix > 0.0f || targetMix > 0.0f) {
                            spa103_render.heightBassMgmtLive = 1;
                            ranHeightBassMgmt = 1;
                        }
                    }
                }
                curLane = (uint8_t)(isAtmos512 ? SPA_DELAY_LANE_DIRECT_512 : SPA_DELAY_LANE_DIRECT_51);
            } else {
                spa103_report_format_locked(SPA_BUS_FMT_2_0);
                spa103_widen_f32(src, dch, directIn, out, run);
                curLane = (uint8_t)SPA_DELAY_LANE_DIRECT;
            }

            /* 2. Advance the unified D-frame session clock (1-in, 1-out across ALL routes). */
            spa103_clock_advance_locked(directIn, out, run, rawGain, curLane,
                                        packetSequence, packetRTP, (uint32_t)at,
                                        directOut, alignedGain,
                                        outLane, outSeq, outRtp, outOffset,
                                        outMediaValid, outPruned);

            /* 3. Advance stereo upmix lane while active OR draining its outgoing D-frame tail. */
            if (curLane == (uint8_t)SPA_DELAY_LANE_UPMIX || spa103_render.upmixTailRem > 0u) {
                const unsigned upCh = spa103_render.stereoUpmix.config.output_channels;
                const int directCh = (upCh == out);
                float *upDst = directCh ? upmixOut : upmix6;
                const float *feedSrc;
                const float *feedGain;

                if (curLane == (uint8_t)SPA_DELAY_LANE_UPMIX) {
                    feedSrc = upmixSrc;
                    feedGain = spa103_delay_stereo_gain_locked(rawGain, run, stereoGainBuf);
                    spa103_render.upmixTailRem = D;
                    spa103_render.upmixLive = 1;
                } else {
                    for (f = 0; f < run; f++) unityGain[f] = 1.0f;
                    feedSrc = silenceStereo;
                    /* Drain queued base gains out of stereoGainRing + look_gain_ring cleanly. */
                    feedGain = spa103_delay_stereo_gain_locked(unityGain, run, stereoGainBuf);
                    if (spa103_render.upmixTailRem > (uint32_t)run) {
                        spa103_render.upmixTailRem -= (uint32_t)run;
                    } else {
                        spa103_render.upmixTailRem = 0u;
                        spa103_render.upmixLive = 0;
                        resetUpmixAfter = 1;
                    }
                }
                spa_stereo_upmix_set_level(&spa103_render.stereoUpmix, curUpmixLevel);
                spa_stereo_upmix_set_height_enabled(&spa103_render.stereoUpmix, curHeight20);
                rc = (directCh || upCh == SPA_PCM_5_1_CHANNELS)
                    ? spa_stereo_upmix_process_gain_f32(&spa103_render.stereoUpmix,
                                                        feedSrc, run, upDst, run,
                                                        feedGain)
                    : SPA_STEREO_UPMIX_ERROR_CONFIG;
                if (rc == SPA_STEREO_UPMIX_OK) {
                    if (!directCh)
                        spa103_widen_f32(upmix6, upCh, upmixOut, out, run);
                    upmixOk = 1;
                } else {
                    spa103_render.upmixFailed++;
                    if (spa103_render.upmixFailed == 1)
                        LOG_ERROR(LOG_MODULE,
                                  "buffer103: stereo upmix failed status=%d; "
                                  "falling back to D-aligned dry widening",
                                  rc);
                    upmixOk = 0;
                }
            }

            /* 4. Advance dedicated 4ch native height kernel while active OR draining its tail. */
            if (curLane == (uint8_t)SPA_DELAY_LANE_DIRECT_NH || spa103_render.nativeHeightTailRem > 0u) {
                const float *feedBed;
                if (curLane == (uint8_t)SPA_DELAY_LANE_DIRECT_NH) {
                    feedBed = nhSrc;
                    spa103_render.nativeHeightTailRem = D;
                } else {
                    feedBed = silenceBed;
                    if (spa103_render.nativeHeightTailRem > (uint32_t)run) {
                        spa103_render.nativeHeightTailRem -= (uint32_t)run;
                    } else {
                        spa103_render.nativeHeightTailRem = 0u;
                        resetNhAfter = 1;
                    }
                }
                spa_native_height_process_f32(&spa103_render.nativeHeight,
                                              feedBed, out, run, alignedGain,
                                              curHeight51 != 0, nhOut);
            }

            /* 5. Assemble each emitted frame [n - D] from the lane that owns its timestamp. */
            for (f = 0; f < run; f++) {
                float *dst = renderedF32 + f * out;
                unsigned c;
                if (outPruned[f] || outLane[f] == (uint8_t)SPA_DELAY_LANE_NONE) {
                    for (c = 0; c < out; c++) dst[c] = 0.0f;
                } else if (outLane[f] == (uint8_t)SPA_DELAY_LANE_UPMIX && upmixOk) {
                    memcpy(dst, upmixOut + f * out, out * sizeof(float));
                } else if (outLane[f] == (uint8_t)SPA_DELAY_LANE_DIRECT_NH &&
                           out == SPA_PCM_5_1_2_CHANNELS) {
                    memcpy(dst, directOut + f * out, SPA_PCM_5_1_CHANNELS * sizeof(float));
                    dst[6] = nhOut[f * SPA_PCM_5_1_2_CHANNELS + 6];
                    dst[7] = nhOut[f * SPA_PCM_5_1_2_CHANNELS + 7];
                } else {
                    memcpy(dst, directOut + f * out, out * sizeof(float));
                }
            }

            if (resetUpmixAfter) {
                spa103_reset_upmix_locked();
                spa103_stereo_gain_reset_locked();
            }
            if (resetNhAfter) {
                spa_native_height_reset(&spa103_render.nativeHeight);
            }

            if (!ranHeightBassMgmt && spa103_render.heightBassMgmtLive) {
                spa_height_bass_mgmt_reset(&spa103_render.heightBassMgmt);
                spa103_render.heightBassMgmtLive = 0;
                if (spa103_render.decodedPcmKind != SPA_DECODED_PCM_APAC_5_1_2) {
                    spa103_render.heightBassMgmtInit = 0;
                    spa103_render.heightBassMgmtMix = 0.0f;
                }
            }

            /* 5b. Apply per-profile trims and optional discrete centre feed. */
            if (out >= SPA_PCM_5_1_CHANNELS) {
                const float gC20  = (curUpmixLevel == SPA_UPMIX_LEVEL_OFF)
                    ? 1.0f : spa_trim_db_to_gain(__atomic_load_n(&spa_trim_c_20, __ATOMIC_RELAXED));
                const float gR20  = (curUpmixLevel == SPA_UPMIX_LEVEL_OFF)
                    ? 1.0f : spa_trim_db_to_gain(__atomic_load_n(&spa_trim_r_20, __ATOMIC_RELAXED));
                const int clean512 = out == SPA_PCM_5_1_2_CHANNELS &&
                    spa103_render.stereoUpmix.config.profile == SPA_UPMIX_PROFILE_CLEAR_512;
                const int feed51 = clean512 && __atomic_load_n(&spa_centre_mgmt_51, __ATOMIC_RELAXED);
                const int feed512 = clean512 && __atomic_load_n(&spa_centre_mgmt_512, __ATOMIC_RELAXED);
                const float gC51  = spa_trim_db_to_gain(__atomic_load_n(&spa_trim_c_51, __ATOMIC_RELAXED));
                const float gR51  = spa_trim_db_to_gain(__atomic_load_n(&spa_trim_r_51, __ATOMIC_RELAXED));
                const float gC512 = spa_trim_db_to_gain(__atomic_load_n(&spa_trim_c_512, __ATOMIC_RELAXED));
                const float gR512 = spa_trim_db_to_gain(__atomic_load_n(&spa_trim_r_512, __ATOMIC_RELAXED));
                float curC = spa103_render.trimCGain;
                float curR = spa103_render.trimRGain;
                if (clean512 || curC != 1.0f || curR != 1.0f ||
                    gC20 != 1.0f || gR20 != 1.0f ||
                    gC51 != 1.0f || gR51 != 1.0f ||
                    gC512 != 1.0f || gR512 != 1.0f) {
                    for (f = 0; f < run; f++) {
                        float tC = 1.0f, tR = 1.0f;
                        const uint8_t lane = outPruned[f] ? (uint8_t)SPA_DELAY_LANE_NONE : outLane[f];
                        if (lane == (uint8_t)SPA_DELAY_LANE_UPMIX) {
                            tC = gC20; tR = gR20;
                        } else if (lane == (uint8_t)SPA_DELAY_LANE_DIRECT_51 ||
                                   lane == (uint8_t)SPA_DELAY_LANE_DIRECT_NH) {
                            tC = gC51; tR = gR51;
                        } else if (lane == (uint8_t)SPA_DELAY_LANE_DIRECT_512) {
                            tC = gC512; tR = gR512;
                        }
                        if (curC < tC) {
                            curC += SPA_TRIM_STEP_PER_FRAME;
                            if (curC > tC) curC = tC;
                        } else if (curC > tC) {
                            curC -= SPA_TRIM_STEP_PER_FRAME;
                            if (curC < tC) curC = tC;
                        }
                        if (curR < tR) {
                            curR += SPA_TRIM_STEP_PER_FRAME;
                            if (curR > tR) curR = tR;
                        } else if (curR > tR) {
                            curR -= SPA_TRIM_STEP_PER_FRAME;
                            if (curR < tR) curR = tR;
                        }
                        if (curC != 1.0f || curR != 1.0f) {
                            float *dst = renderedF32 + f * out;
                            dst[2] *= curC;
                            dst[4] *= curR;
                            dst[5] *= curR;
                        }
                        if (clean512)
                            spa103_centre_feed(&spa103_render, renderedF32 + f * out,
                                               lane, feed51, feed512, curC);
                    }
                    spa103_render.trimCGain = curC;
                    spa103_render.trimRGain = curR;
                }
            }

            spa_soundcheck_limit_f32(&spa103_render.soundCheck, renderedF32,
                                     run, out);
            spa103_quantize_f32_to_s32_locked(renderedF32, rendered, out, run);
            spa103_ring_push_tagged_locked(rendered, outSeq, outRtp, outOffset,
                                           outMediaValid, outPruned, run);
            at += run;
        }
    }
    /* Update apapSeed while spa103_render.lock is continuously held past the
     * flushEpoch re-check and decode/push so rejected/retried packets never
     * touch it and a concurrent prefixReset flush cannot interleave before push. */
    if (isApap) {
        int32_t apapScale = spa103_apap_media_scale(packet);
        if (apapScale > 0) {
            spa103_render.apapSeed.valid = 1;
            spa103_render.apapSeed.rtpTime = (int64_t)packetRTP;
            spa103_render.apapSeed.mediaTimeValue = spa103_apap_media_value(packet);
            spa103_render.apapSeed.mediaTimeScale = (int64_t)apapScale;
            spa103_render.apapSeedSeq = packetSequence & UINT32_C(0x00ffffff);
            spa103_render.apapSeedPruned = 0;
        }
    }
    pthread_mutex_unlock(&spa103_render.lock);
    spa103_trace_sequence_gap(gapExpected, packetSequence, gapCount);
    return SPA103_RENDER_FRAME_CONSUMED;
}

static int spa103_render_frame(const uint8_t *packet, size_t length)
{
    return spa103_render_frame_ex(packet, length, 0, 0, 0u);
}

/* Validate/authenticate while rate=0, then retain the complete encrypted
 * record.  It is authenticated again immediately before decode because the
 * raw packet is the durable queue object and carries no pointers into a
 * temporary plaintext buffer.  Paused/cold media pays that cost; steady
 * rate=1 playback keeps the direct single-auth path. */
static int spa103_queue_frame_since(const uint8_t *packet, size_t length,
                                    uint8_t *plaintext, size_t plaintextCapacity,
                                    int haveStartEpoch, uint32_t startEpoch,
                                    int *droppedByFlushOut)
{
    uint8_t key[SPA_APAP_KEY_SIZE];
    spa_apap_extension_t ext;
    const uint8_t *audio = 0;
    size_t audioLength = 0;
    uint32_t sequence, rtp;
    uint64_t anomalyCount = 0, discarded = 0;
    int openStage = 0, isApap = 1, result, crossed = 0;

    if (droppedByFlushOut) *droppedByFlushOut = 0;
    if (!packet || !length || !plaintext) return 0;
    pthread_mutex_lock(&spa103_render.lock);
    isApap = spa103_render.packetFormatAPAP;
    if (!haveStartEpoch) {
        startEpoch = spa103_render.lifecycle.flush_epoch;
        haveStartEpoch = 1;
    }
    pthread_mutex_unlock(&spa103_render.lock);
    pthread_mutex_lock(&spa103_lock);
    memcpy(key, spa103_receiver.shk, sizeof(key));
    pthread_mutex_unlock(&spa103_lock);
    if (!spa103_open_packet(key, packet, length, isApap, plaintext,
                            plaintextCapacity, &ext, &audio, &audioLength,
                            &openStage)) {
        memset(key, 0, sizeof(key));
        pthread_mutex_lock(&spa103_render.lock);
        anomalyCount = openStage == 0 ? ++spa103_render.authFailed
                                      : ++spa103_render.tlvFailed;
        pthread_mutex_unlock(&spa103_render.lock);
        spa103_trace_packet_anomaly(openStage == 0 ? "auth-queue" : "extension-queue",
                                    anomalyCount, SPA_APAC_ERR_DECODE);
        return 0;
    }
    memset(key, 0, sizeof(key));
    (void)audio;
    (void)audioLength;

    sequence = spa103_packet_sequence(packet, isApap);
    rtp = spa103_packet_rtp(packet, isApap);
    pthread_mutex_lock(&spa103_render.lock);
    if (haveStartEpoch &&
        spa103_render.lifecycle.flush_epoch != startEpoch &&
        spa_apap_lifecycle_matched_since(&spa103_render.lifecycle, startEpoch,
                                         sequence, rtp)) {
        int obsDrop = spa_apap_lifecycle_observe(&spa103_render.lifecycle,
                                                 sequence, rtp, &crossed);
        if (!obsDrop)
            spa_apap_lifecycle_note_drop(&spa103_render.lifecycle);
        spa103_invalidate_extension_meta_locked();
        result = SPA_APAP_ENQUEUE_DROPPED_FLUSH;
    } else {
        result = spa_apap_lifecycle_enqueue(&spa103_render.lifecycle,
                                            packet, length, sequence, rtp,
                                            &crossed);
        if (result == SPA_APAP_ENQUEUE_DROPPED_FLUSH)
            spa103_invalidate_extension_meta_locked();
    }
    discarded = spa103_render.lifecycle.current_flush_dropped;
    pthread_mutex_unlock(&spa103_render.lock);

    if (crossed) {
        LOG_INFO(LOG_MODULE,
                 "buffer103: flush boundary crossed at seq=%u rtp=%u discarded=%llu",
                 (unsigned)sequence, (unsigned)rtp,
                 (unsigned long long)discarded);
        STATE_TRACE("BUFFERED_FLUSH_BOUNDARY",
                    "sequence=%u rtp=%u discarded=%llu",
                    (unsigned)sequence, (unsigned)rtp,
                    (unsigned long long)discarded);
    }
    if (result == SPA_APAP_ENQUEUE_DROPPED_FLUSH) {
        if (droppedByFlushOut) *droppedByFlushOut = 1;
        return 1;
    }
    if (result == SPA_APAP_ENQUEUE_FULL || result == SPA_APAP_ENQUEUE_NO_MEMORY) {
        LOG_ERROR(LOG_MODULE,
                  "buffer103: compressed queue rejected authenticated seq=%u "
                  "status=%d; closing APAP receiver to avoid silent loss",
                  (unsigned)sequence, result);
        STATE_TRACE("BUFFERED_QUEUE_FAILURE",
                    "sequence=%u status=%d", (unsigned)sequence, result);
        return -1;
    }
    return 1;
}

static int spa103_render_queue_state(int *playing, size_t *queuedPackets,
                                     size_t *queuedBytes, int *saturated)
{
    int haveQueue;

    pthread_mutex_lock(&spa103_render.lock);
    if (playing)
        *playing = spa_apap_lifecycle_playing(&spa103_render.lifecycle);
    if (queuedPackets)
        *queuedPackets = spa103_render.lifecycle.queued_packets;
    if (queuedBytes)
        *queuedBytes = spa103_render.lifecycle.queued_bytes;
    if (saturated)
        *saturated = spa_apap_lifecycle_saturated(&spa103_render.lifecycle);
    haveQueue = spa103_render.lifecycle.queued_packets != 0;
    pthread_mutex_unlock(&spa103_render.lock);
    return haveQueue;
}

/* 1 consumed, -1 retained for a later rate/cookie edge, 0 no work. */
static int spa103_render_drain_one_queued(void)
{
    const uint8_t *packet;
    size_t length = 0;
    size_t primeTarget;
    int result;

    pthread_mutex_lock(&spa103_render.lock);
    primeTarget = spa103_render.primeTargetFrames;
    if (!primeTarget) primeTarget = spa103_prime_frames();
    if (!spa_pcm_queue_should_decode(spa103_render.fill,
                                     spa103_high_frames(), primeTarget,
                                     spa103_render.primed)) {
        pthread_mutex_unlock(&spa103_render.lock);
        return 0;
    }
    packet = spa_apap_lifecycle_take(&spa103_render.lifecycle,
                                     &length, 0, 0);
    pthread_mutex_unlock(&spa103_render.lock);
    if (!packet) return 0;

    result = spa103_render_frame_ex(packet, length, 1, 0, 0u);
    pthread_mutex_lock(&spa103_render.lock);
    spa_apap_lifecycle_finish(&spa103_render.lifecycle,
                              result == SPA103_RENDER_FRAME_RETRY);
    pthread_mutex_unlock(&spa103_render.lock);
    return result == SPA103_RENDER_FRAME_RETRY ? -1 : 1;
}

static int spa103_receive_frame(const uint8_t *packet, size_t length,
                                uint8_t *queuePlaintext,
                                size_t queuePlaintextCapacity,
                                int *droppedByFlushOut)
{
    int shouldQueue, result;
    uint32_t startEpoch;

    if (droppedByFlushOut) *droppedByFlushOut = 0;
    pthread_mutex_lock(&spa103_render.lock);
    startEpoch = spa103_render.lifecycle.flush_epoch;
    shouldQueue = !spa_apap_lifecycle_playing(&spa103_render.lifecycle) ||
                  spa103_render.lifecycle.queued_packets != 0 ||
                  spa103_render.lifecycle.inflight != 0;
    pthread_mutex_unlock(&spa103_render.lock);
    if (shouldQueue)
        return spa103_queue_frame_since(packet, length, queuePlaintext,
                                        queuePlaintextCapacity, 1, startEpoch,
                                        droppedByFlushOut);
    result = spa103_render_frame_ex(packet, length, 0, 1, startEpoch);
    if (result == SPA103_RENDER_FRAME_RETRY)
        return spa103_queue_frame_since(packet, length, queuePlaintext,
                                        queuePlaintextCapacity, 1, startEpoch,
                                        droppedByFlushOut);
    if (result == SPA103_RENDER_FRAME_DROPPED_FLUSH && droppedByFlushOut)
        *droppedByFlushOut = 1;
    return 1;
}

/* Caller holds spa103_render.lock.  The cold start and an explicit seek/item
 * flush deliberately use different cushions: 400 ms protects first attach;
 * post-flush only has to refill QSA's ten 16-ms START_FULL fragments. */
static void spa103_render_maybe_prime_locked(void)
{
    size_t target = spa103_render.primeTargetFrames;

    if (!target) target = spa103_prime_frames();
    if (!spa103_render.primed &&
        spa_pcm_prime_ready(spa103_render.fill, target))
        spa103_render.primed = 1;
}

/* 1 while the non-detached receiver may read another APAP packet from TCP.
 * When actively decoding into the PCM ring (state == RUNNING && playing), stop
 * reading at the same high-water / prime ceiling as detached playback so stock
 * QSA backpressures TCP instead of decoding ahead into a full ring (which
 * overwrote head whenever a bounded FLUSHBUFFERED kept flush_pending==1 or QSA
 * paused/preempted). */
static int spa103_render_stock_should_read(void)
{
    size_t primeTarget;
    int shouldRead;

    pthread_mutex_lock(&spa103_render.lock);
    spa103_render_maybe_prime_locked();
    primeTarget = spa103_render.primeTargetFrames;
    if (!primeTarget) primeTarget = spa103_prime_frames();
    shouldRead = spa_pcm_stock_should_read_source(
        spa103_render.state == SPA_103_RENDER_RUNNING,
        spa_apap_lifecycle_playing(&spa103_render.lifecycle),
        spa103_render.fill, spa103_high_frames(), primeTarget,
        spa103_render.primed);
    pthread_mutex_unlock(&spa103_render.lock);
    return shouldRead;
}

/* 1 while the non-detached receiver is NOT gated by the decoded ring high-water
 * mark (paused compressed-queue ingestion or non-running capture/probe/waiting)
 * and therefore needs fallback per-packet sleep pacing unless this specific
 * record was dropped by FLUSHBUFFERED. */
static int spa103_render_fallback_pace(void)
{
    int pace;

    pthread_mutex_lock(&spa103_render.lock);
    pace = spa103_render.state != SPA_103_RENDER_RUNNING ||
           !spa_apap_lifecycle_playing(&spa103_render.lifecycle);
    pthread_mutex_unlock(&spa103_render.lock);
    return pace;
}

/* The type-103 SETUP stream descriptor's `shk`: 32 raw bytes of CFData, the ChaCha20-Poly1305
 * key verbatim.  Copied into the receiver and never logged, printed or written anywhere. */
static int spa103_read_shk(const void *streamDesc, uint8_t out[SPA_APAP_KEY_SIZE])
{
    void *key, *data;
    const uint8_t *bytes;
    long length;
    int32_t err = 0;

    if (!streamDesc || !spa103_cf_dict_get_typed || !spa103_cf_data_type_id ||
        !spa103_cf_data_length || !spa103_cf_data_bytes)
        return 0;
    key = cfa_str(0, "shk", SPA_CFENC_UTF8);
    if (!key) return 0;
    data = spa103_cf_dict_get_typed(streamDesc, key, spa103_cf_data_type_id(), &err);
    cfa_rel(key);
    if (!data || err) return 0;
    length = spa103_cf_data_length(data);
    bytes = spa103_cf_data_bytes(data);
    if (length != (long)SPA_APAP_KEY_SIZE || !bytes) return 0;
    memcpy(out, bytes, SPA_APAP_KEY_SIZE);
    return 1;
}

int spa_buffered_pcm6_active(void)
{
    return spa_buffered_pcm_active() &&
           spa_buffered_pcm_channels() == SPA_PCM_5_1_CHANNELS;
}

int spa_buffered_pcm_active(void)
{
    int active;
    if (!spa103_lock_for_sink()) return 0;
    active = spa103_render.state == SPA_103_RENDER_RUNNING && spa103_render.ring != 0;
    pthread_mutex_unlock(&spa103_render.lock);
    return active;
}

unsigned spa_buffered_pcm_channels(void)
{
    unsigned channels = 0;

    if (!spa103_lock_for_sink()) return 0;
    if (spa103_render.state == SPA_103_RENDER_RUNNING && spa103_render.ring)
        channels = spa103_render.outputChannels;
    pthread_mutex_unlock(&spa103_render.lock);
    return channels;
}

static unsigned spa_buffered_pcm_playing_channels(void)
{
    unsigned channels = 0;

    if (!spa103_lock_for_sink()) return 0;
    if (spa103_render.state == SPA_103_RENDER_RUNNING &&
        spa_apap_lifecycle_playing(&spa103_render.lifecycle) &&
        spa103_render.ring)
        channels = spa103_render.outputChannels;
    pthread_mutex_unlock(&spa103_render.lock);
    return channels;
}

size_t spa_buffered_pcm_peek(int32_t *out, size_t frames, unsigned channels)
{
    size_t done = 0;
    size_t take = 0;

    if (!out || !frames) return 0;
    if (!spa103_lock_for_sink()) return 0;
    /* Returning 0 here is deliberate: the sink then expands the phone's own
     * realtime stereo for this fragment, which is real audio.  Padding silence
     * instead is what made the gap audible. */
    spa103_render_maybe_prime_locked();
    if (spa103_render.state == SPA_103_RENDER_RUNNING &&
        spa_apap_lifecycle_playing(&spa103_render.lifecycle) &&
        !(spa103_render.qsaCutPendingCount &&
          spa103_render.qsaCutPendingGen == spa103_render.generation) &&
        spa103_render.primed && spa103_render.ring &&
        channels == spa103_render.outputChannels) {
        /* QSA consumes one indivisible period.  Leaving a 1024/768 cadence
         * remainder (normally 256 or 512 frames) queued is preferable to the
         * old [decoded prefix + zero tail] fragment, which produced the
         * measured 5.3 ms transition glitch. */
        take = spa_pcm_whole_period_frames(spa103_render.fill, frames);
        if (!spa_pcm_ring_reserve(spa103_render.fill, take,
                                  &spa103_render.reservedReadFrames))
            take = 0;
        while (done < take) {
            size_t source = (spa103_render.head + done) % spa103_ring_frames();
            size_t run = spa103_ring_frames() - source;
            if (run > take - done) run = take - done;
            memcpy(out + done * channels,
                   spa103_render.ring + source * channels,
                   run * channels * sizeof(int32_t));
            done += run;
        }
        if (done > 0 && spa103_render.rampPos < spa103_render.rampFrames) {
            size_t rampFrames = spa103_render.rampFrames;
            size_t pos = spa103_render.rampPos;
            size_t f, c;

            for (f = 0; f < done && pos < rampFrames; f++, pos++) {
                double t = (double)(pos + 1u) / (double)rampFrames;
                double gain = t * t;

                for (c = 0; c < channels; c++) {
                    double scaled = (double)out[f * channels + c] * gain;

                    if (scaled >= (double)INT32_MAX) out[f * channels + c] = INT32_MAX;
                    else if (scaled <= (double)INT32_MIN) out[f * channels + c] = INT32_MIN;
                    else out[f * channels + c] = (int32_t)scaled;
                }
            }
        }
    }
    pthread_mutex_unlock(&spa103_render.lock);
    return done;
}

size_t spa_buffered_pcm_commit(size_t accepted_frames, unsigned channels)
{
    size_t committed = 0;

    pthread_mutex_lock(&spa103_render.lock);
    if (spa103_render.reservedReadFrames) {
        if (spa103_render.ring && channels == spa103_render.outputChannels) {
            size_t oldHead = spa103_render.head;
            size_t cap = spa103_ring_frames();
            committed = spa_pcm_ring_commit(
                cap, &spa103_render.head,
                &spa103_render.fill, &spa103_render.reservedReadFrames,
                accepted_frames);
            if (committed > 0 && spa103_render.rampPos < spa103_render.rampFrames) {
                size_t rem = spa103_render.rampFrames - spa103_render.rampPos;

                spa103_render.rampPos += (committed < rem) ? committed : rem;
                if (spa103_render.rampPos >= spa103_render.rampFrames) {
                    spa103_render.rampFrames = 0;
                    spa103_render.rampPos = 0;
                }
            }
            if (committed > 0 && spa103_render.ringRTP && cap > 0) {
                uint64_t nowNs = spa_monotonic_ns();
                size_t j;
                spa103_qsa_spans_age_locked(nowNs);
                for (j = 0; j < committed; j++) {
                    size_t idx = (oldHead + j) % cap;
                    uint32_t rtp;
                    uint32_t sampleRTP = 0;
                    if (spa103_render.ringMediaValid && !spa103_render.ringMediaValid[idx]) {
                        spa103_qsa_spans_push_locked(1u, 0u, 0u);
                        continue;
                    }
                    rtp = spa103_render.ringRTP[idx];
                    if (spa103_render.ringSampleOffset) {
                        uint32_t off = spa103_render.ringSampleOffset[idx];
                        sampleRTP = rtp + off;
                        spa103_render.currentPacketRTP = rtp;
                        spa103_render.inPacketOffset = off;
                        spa103_render.lastCommittedRTP = sampleRTP + 1u;
                        spa103_render.haveCommittedRTP = 1;
                    } else {
                        if (!spa103_render.haveCommittedRTP ||
                            rtp != spa103_render.currentPacketRTP) {
                            spa103_render.currentPacketRTP = rtp;
                            spa103_render.inPacketOffset = 0;
                            spa103_render.haveCommittedRTP = 1;
                        } else {
                            spa103_render.inPacketOffset++;
                        }
                        sampleRTP = spa103_render.currentPacketRTP + spa103_render.inPacketOffset;
                        spa103_render.lastCommittedRTP = sampleRTP + 1u;
                    }
                    spa103_qsa_spans_push_locked(1u, sampleRTP, 1u);
                }
                spa103_render.lastCommitNs = nowNs;
                spa103_render.qsaDrained = 0;
            }
            spa103_render.framesOut += committed;
        } else {
            (void)spa_pcm_ring_commit(
                spa103_ring_frames(), &spa103_render.head,
                &spa103_render.fill, &spa103_render.reservedReadFrames, 0);
        }
        pthread_cond_broadcast(&spa103_render.readDone);
    }
    pthread_mutex_unlock(&spa103_render.lock);
    return committed;
}

size_t spa_buffered_pcm_read(int32_t *out, size_t frames, unsigned channels)
{
    size_t offered = spa_buffered_pcm_peek(out, frames, channels);

    if (offered)
        (void)spa_buffered_pcm_commit(offered, channels);
    return offered;
}

size_t spa_buffered_pcm6_read(int32_t *out, size_t frames)
{
    return spa_buffered_pcm_read(out, frames, SPA_PCM_5_1_CHANNELS);
}

/* ---- stock DIO5/QSA sink bridge -------------------------------------------------------------
 *
 * Stock 210.81 reaches snd_pcm_plugin_write from both CQNXSoundIF write variants. The live
 * type-100 fallback is normally stereo even when type 103 carries Spatial media, so merely
 * replacing its bytes with PCM6 would make QSA interpret three PCM frames as one. Interpose the
 * matching params call as well: configure the existing mpl5_dio_ent handle for 6/8 voices while
 * leaving CQNXSoundIF's own stereo cadence untouched, expand each stock write to the same number
 * of output frames, and report the original byte count back to the stock caller.
 *
 * This reuses the already-owned CarPlay device/focus path; no second PCM handle races it. Before
 * type 103 is running, stereo is copied to L/R and the other outputs are silent. While it is
 * running, decoded ring samples replace that fallback. A short ring read is padded with silence.
 */
#define SPA_PCM_SINK_NAME "mpl5_dio_ent"
#define SPA_PCM_SINK_MAX_WRITE (1024u * 1024u)
/* SPA_PCM_SINK_MIN_FRAGS is defined above alongside SPA_PCM_SINK_PERIOD_FRAMES. */

/* The stock consumer cannot take a negative result.  CQNXSoundIF::write
 * (libairplay 210.81 0x471bc/0x484c8) returns our value unchanged and
 * CAudioOutputThread::thread (0x4bcb0) treats it as an unsigned byte count:
 * it memcpy's the "unwritten tail" and asks the jitter buffer for
 * (v6 - (v6 - result)) = result bytes next.  A -ECANCELED became a -47-byte
 * RTPJitterBufferRead -> memset(0xffffffd1) -> SIGSEGV (dio_manager core,
 * 2026-09-19, main audio type 100 right after a type-103 release).  Stock
 * already handles 0 (status + prepare + rewrite), so every failure is a short
 * write; a deliberately cancelled fragment is reported fully consumed.
 *
 * Neither result paces stock by itself: its thread loop has no sleep of its
 * own, only select(fd writable, 30 ms) inside CQNXSoundIF::write, and a device
 * we are not feeding stays writable.  A refusal that returned at once therefore
 * spun the SCHED_RR 18 audio thread for as long as the state lasted (a 103
 * teardown, a failed params, a faulted route).  Every refusal costs the caller
 * one period of wall clock, which is what the device would have charged.  No
 * lock is held at any call site. */
static ssize_t spa_stock_write_result(ssize_t rc, size_t size, int error)
{
    if (rc >= 0) return rc;
    (void)poll(0, 0, SPA_PCM_SINK_PERIOD_MS);
    errno = error;
    return error == ECANCELED ? (ssize_t)size : 0;
}

typedef int (*spa_snd_open_name_t)(snd_pcm_t **, char *, int);
typedef int (*spa_snd_params_t)(snd_pcm_t *, snd_pcm_channel_params_t *);
typedef int (*spa_snd_setup_t)(snd_pcm_t *, snd_pcm_channel_setup_t *);
typedef ssize_t (*spa_snd_write_t)(snd_pcm_t *, const void *, size_t);
typedef ssize_t (*spa_snd_read_t)(snd_pcm_t *, void *, size_t);
typedef int (*spa_snd_prepare_t)(snd_pcm_t *, int);
typedef int (*spa_snd_flush_t)(snd_pcm_t *, int);
typedef int (*spa_snd_playback_drain_t)(snd_pcm_t *);
typedef int (*spa_snd_close_t)(snd_pcm_t *);
typedef unsigned int (*spa_snd_disable_t)(snd_pcm_t *, unsigned int);
typedef void (*spa_dio_audio_type_callback_t)(int, void *);
typedef void (*spa_dio_audio_torn_down_callback_t)(void *);
typedef int (*spa_dio_audio_ack_callback_t)(int, void *);

/* Exact exported stock callbacks recovered from dio_manager MU1316.
 * AudioStreamPrepare invokes s_audioTypeCallback(kAudioTypeMedia, context)
 * before it opens mpl5_dio_ent, then waits for the HMI routing ACK.  A hook-
 * owned type-103 stream has no AudioStream object, so opening QSA directly
 * skips this higher-level DSI media-route declaration.  The callback's second
 * argument is not read; it only packages CAirPlayServiceEvent_UpdateMainAudioType.
 * s_audioTornDownCallback packages the matching release event. */
#define SPA_DIO_AUDIO_TYPE_CALLBACK_SYM \
    "_ZN3dio11CDIOManager19s_audioTypeCallbackEiPv"
#define SPA_DIO_AUDIO_TORN_DOWN_CALLBACK_SYM \
    "_ZN3dio11CDIOManager23s_audioTornDownCallbackEPv"
#define SPA_DIO_AUDIO_TYPE_MEDIA 1
#define SPA_DIO_AUDIO_TYPE_ALERT 2
#define SPA_DIO_AUDIO_TYPE_TELEPHONY 3
#define SPA_DIO_AUDIO_TYPE_SPEECH 4

enum {
    SPA_PCM_RECLAIM_NONE = 0,
    SPA_PCM_RECLAIM_OPEN,
    SPA_PCM_RECLAIM_PARAMS
};

typedef struct {
    pthread_mutex_t lock;
    pthread_mutex_t ioLock;         /* serializes real QSA I/O without blocking write_internal */
    pthread_mutex_t routeLock;      /* only ownership/callback ordering, never device I/O */
    pthread_t ioOwner;
    int ioOwned;                   /* under lock; no __thread/emutls on QNX */
    snd_pcm_t *handle;
    snd_pcm_t *ann3Handle;          /* ann3_dio_ann (48 kHz mono nav prompts) */
    snd_pcm_t *ann4Handle;          /* ann4_dio_voice (24 kHz mono Siri/spokenAudio) */
    snd_pcm_t *tel2Handle;          /* tel2_dio_phone playback (telephony) */
    snd_pcm_t *mic2Handle;          /* mic2_dio capture (speech/telephony) */
    int writeFd;
    enum { SPA_PCM_PARAMS_UNKNOWN, SPA_PCM_PARAMS_CONFIGURING,
           SPA_PCM_PARAMS_READY, SPA_PCM_PARAMS_FAILED } paramsState;
    spa_media_transport_t transport;
    int sourceFormat;
    unsigned sourceChannels;
    unsigned outputChannels;
    int expandedParams;
    int detached;                   /* type-100 released it; type-103 temporarily owns it */
    int closeFlushSuppressed;       /* stock flush was deferred until close decides ownership */
    int closeFlushChannel;
    int detachedNeedsPrepare;       /* a successful flush still needs a successful prepare */
    int bufferedNeedsDiscard;       /* a skipped/failed QSA discard still owes a drain before media */
    int reclaimStage;               /* same live handle is moving back to stock type-100 */
    int stockMediaStopDiscardDepth; /* active AudioStreamStop(media, drain=0) fast-discards QSA */
    int32_t *scratch;
    size_t scratchBytes;
    uint64_t writes;
    uint64_t setupCalls;            /* snd_pcm_plugin_setup is polled at the fragment rate */
#if ENABLE_STATE_TRACE
    int firstSuccessfulWriteTraced;
    int detachedRingWaitReported;
    uint64_t detachedRingWaits;
    uint64_t tracedDeviceUnderruns;
#endif
    uint64_t detachedWrites;
    uint64_t detachedZeroWrites;
    uint64_t detachedRecoveries;   /* prepare calls while detached after rendering began */
    uint64_t timelineFlushes;      /* prefix FLUSHes propagated into the live QSA queue */
    uint64_t timelineFlushFailures;
    uint64_t detachedClockDiscontinuities;
    spa_feedback_clock_t detachedClock;
    uint64_t bufferedWrites;
    uint64_t underrunFrames;        /* defensive: must remain zero with whole-period reads */
    uint64_t shortRingFallbacks;    /* whole periods sent from realtime instead of zero-padded */
    uint64_t avoidedSilenceFrames;  /* missing tails the old bridge would have zero-padded */
    size_t   lastShortRingFrames;
    uint64_t bufferedSilencePeriods;/* full silence: never cross type-103/type-100 timelines */
    uint64_t bufferedSilenceFrames;
    int      bufferedSilenced;      /* attached sink yielded/silenced while 103 was playing */
    /* What the device actually accepted.  `writes` counts our calls, not their
     * success, and QSA masks a failing snd_pcm_write_internal as zero bytes
     * written -- measured in the QNX harness, where every fragment after the
     * first returned -EIO and surfaced as 0.  A stock caller reading 0 rewrites
     * the same buffer, which is a repeated seam at the fragment rate, and none of
     * the existing counters can see it. */
    uint64_t shortWrites;
    uint64_t zeroWrites;
    int64_t  lastWriteResult;
    uint64_t oddSizeWrites;          /* caller wrote a fragment that was not our negotiated one */
    size_t   lastOddSize;
    int      deviceStatus;           /* SND_PCM_STATUS_* from the device, -1 = never asked */
    uint64_t deviceUnderruns;
    uint64_t suppressedFlushes;
    uint64_t reclaimedOpens;
    uint64_t skippedReclaimParams;
    uint64_t skippedReclaimPrepares;
    uint64_t coldOpenAttempts;
    uint64_t coldOpenFailures;
    uint64_t coldOpenRetryAfterNs;
    spa_media_route_t route;
    uint64_t coldMediaRouteRequests;
    uint64_t coldMediaRouteFailures;
    uint64_t voiceLastWriteNs;      /* last ann3/ann4 write: was a prompt playing at a dropout? */
    uint64_t nonMediaPrepareStartNs;/* non-ent (telephony/speech) AudioStreamPrepare start */
    int32_t  nonMediaPrepareType;
    uint64_t mic2OpenNs;
    uint64_t mic2Reads;
    uint64_t mic2ZeroReads;
    int      mic2FirstReadLogged;
    int      mic2FirstNonZeroLogged;
} spa_pcm_sink_t;

static spa_pcm_sink_t spa_pcm_sink = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .ioLock = PTHREAD_MUTEX_INITIALIZER,
    .routeLock = PTHREAD_MUTEX_INITIALIZER,
    .writeFd = -1
};

static int spa_sink_device_supports_voices(snd_pcm_t *handle, unsigned voices);

/* ---- realtime (type-100) media upmix ----------------------------------------
 * Stock's own stereo PCM, expanded 2 -> 6 by this file, used to get zero rears
 * (spa_pcm_expand_fallback).  With AUDIO_REALTIME_UPMIX=on the same scene
 * renderer as the type-103 path runs on it, on its OWN state and mask worker,
 * only for periods the realtime timeline really owns and only while every
 * tracked main stream is media (media_route.h).  It runs on stock's audio
 * thread, so a deadline guard (rt_upmix_guard.h: 12 ms budget, 4 consecutive
 * overruns) turns it off and revives it only after a pause in the stream.
 * Everything here is serialized by the
 * sink lock; the worker join happens outside it. */
static void spa_pcm_expand_fallback(const int16_t *input, size_t frames,
                                    unsigned sourceChannels, int32_t *output,
                                    unsigned outputChannels);
/* Deadline policy (budget, warmup grace, backoff) lives in rt_upmix_guard.h. */
/* Track change for the SCENE renderer on this path: raised by the iAP2
 * NowPlayingUpdate handler (Cinemo's receive thread, spa_audio_on_message),
 * consumed by the next realtime period on stock's audio thread, which is the
 * only thread allowed to touch spa_rt_upmix.upmix. */
static volatile uint32_t spa_rt_upmix_track_change;

/* Wireless MainHigh (102) becomes main 100, audioType Media, for both
 * music and voice notes. iAP2 PlaybackAttributes.Status (1/0) is separate
 * from that route and from the last known player bundle. */
enum { SPA_NP_UNKNOWN = -1, SPA_NP_PLAYING = 1, SPA_NP_SEEK_BACKWARD = 4 };
enum {
    SPA_NP_SPOKEN_APP_BIT   = 1u << 0,
    SPA_NP_SPOKEN_GENRE_BIT = 1u << 1
};
static int spa_rt_playback_status = SPA_NP_UNKNOWN;
static pthread_mutex_t spa_np_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t spa_np_spoken_mask = 0;
static struct {
    uint64_t lastItem;
    int haveLastItem;
    uint32_t lastDuration;
    int haveLastDuration;
    char lastTitle[96];
    char lastApp[MEDIA_NAV_BUNDLE_MAX];
} spa_np_state;

static void spa_rt_clear_playback(void)
{
    __atomic_store_n(&spa_rt_playback_status, SPA_NP_UNKNOWN, __ATOMIC_RELEASE);
}

static void spa_np_clear_content(void)
{
    pthread_mutex_lock(&spa_np_lock);
    memset(&spa_np_state, 0, sizeof(spa_np_state));
    __atomic_store_n(&spa_np_spoken_mask, 0u, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&spa_np_lock);
}

static int spa_audio_spoken_content(void)
{
    return __atomic_load_n(&spa_np_spoken_mask, __ATOMIC_ACQUIRE) != 0u;
}

static int spa_audio_effective_upmix_level(void)
{
    return spa_audio_spoken_content() ? SPA_UPMIX_LEVEL_OFF :
        __atomic_load_n(&spa_upmix_level, __ATOMIC_RELAXED);
}

static int spa_genre_is_spoken(const char *genre)
{
    if (!genre || !genre[0]) return 0;
    return !strcasecmp(genre, "Podcast") ||
           !strcasecmp(genre, "Podcasts") ||
           !strcasecmp(genre, "Audiobook") ||
           !strcasecmp(genre, "Audiobooks") ||
           !strcasecmp(genre, "Books & Spoken") ||
           !strcasecmp(genre, "Spoken Word") ||
           !strcasecmp(genre, "Spoken & Audio");
}

static int spa_iap2_copy_string(const iap2_tlv_t *attr, char *out, size_t out_cap)
{
    const uint8_t *val;
    size_t n;
    const uint8_t *nul;

    if (!attr || !out || out_cap < 2u) return 0;
    out[0] = '\0';
    val = attr->value;
    n = attr->value_len;
    if (!val || n == 0u) return 1;
    nul = (const uint8_t *)memchr(val, '\0', n);
    if (nul) n = (size_t)(nul - val);
    while (n > 0u && (val[0] == ' ' || val[0] == '\t' || val[0] == '\r' || val[0] == '\n')) {
        val++;
        n--;
    }
    while (n > 0u && (val[n - 1u] == ' ' || val[n - 1u] == '\t' ||
                      val[n - 1u] == '\r' || val[n - 1u] == '\n')) {
        n--;
    }
    if (n >= out_cap) n = out_cap - 1u;
    memcpy(out, val, n);
    out[n] = '\0';
    return 1;
}
/* One bucket per millisecond of upmix time; the last one is "8 ms or more". */
#define SPA_RT_UPMIX_HISTOGRAM_BUCKETS 9u
static struct {
    struct spa_stereo_upmix upmix;
    struct spa_scene_mask_worker sceneMaskWorker;   /* SCENE: the net's thread, same lifetime as worker */
    int sceneMaskWorkerStarted;
    int ready;               /* upmixer initialized for the current sink geometry */
    int lastPeriodUpmixed;   /* includes the aligned dry delay while gated */
    int lastStereoMode;      /* emit diagnostics only on non-silent transitions */
    spa_rt_upmix_guard_t guard;
    uint64_t lastPeriodNs;   /* arrival of the previous realtime period */
    uint64_t periods, upmixedPeriods, resets;
    /* The guard trips on the worst periods, but only the worst was ever
     * reported, so the typical cost was unknown and could only be guessed from
     * an offline instruction count.  Sum and a millisecond histogram of the
     * same measurement: eight counters and one add per 16 ms period. */
    uint64_t totalNs;
    uint32_t msHistogram[SPA_RT_UPMIX_HISTOGRAM_BUCKETS];
    spa_rt_dropout_t dropout;   /* late periods and silent periods, see rt_upmix_guard.h */
    float trimCGain;
    float trimRGain;
} spa_rt_upmix;

static void spa_rt_upmix_reset_locked(void)
{
    if (!spa_rt_upmix.ready) return;
    spa_stereo_upmix_set_level(&spa_rt_upmix.upmix,
                               spa_rt_upmix.guard.disabled ? SPA_UPMIX_LEVEL_OFF :
                               spa_audio_effective_upmix_level());
    spa_stereo_upmix_set_height_enabled(&spa_rt_upmix.upmix,
                                        __atomic_load_n(&spa_height_20, __ATOMIC_RELAXED));
    (void)spa_stereo_upmix_reset(&spa_rt_upmix.upmix);
    spa_rt_upmix.lastPeriodUpmixed = 0;
    spa_rt_upmix.trimCGain = 1.0f;
    spa_rt_upmix.trimRGain = 1.0f;
    spa_rt_upmix_guard_cold(&spa_rt_upmix.guard);
    spa_rt_upmix.resets++;
}

/* Called from snd_pcm_plugin_params under the I/O lock, sink lock NOT held.
 * Idempotent: a repeated params on a live handle only resets the DSP. */
static void spa_rt_upmix_start(snd_pcm_t *handle)
{
    const spa_audio_config_t *config = spa_audio_config();
    struct spa_stereo_upmix_config upmixConfig;
    int status = SPA_STEREO_UPMIX_ERROR_CONFIG;
    unsigned sourceChannels, outputChannels;
    int expanded;

    if (!config->realtimeUpmix ||
        config->stereoUpmixBackend == SPA_STEREO_UPMIX_OFF)
        return;
    pthread_mutex_lock(&spa_pcm_sink.lock);
    expanded = handle && handle == spa_pcm_sink.handle && spa_pcm_sink.expandedParams &&
               spa_pcm_sink.paramsState == SPA_PCM_PARAMS_READY;
    sourceChannels = spa_pcm_sink.sourceChannels;
    outputChannels = spa_pcm_sink.outputChannels;
    if (expanded && spa_rt_upmix.ready) {
        spa_rt_upmix_reset_locked();
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        return;
    }
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (!expanded || sourceChannels != 2u ||
        (outputChannels != SPA_PCM_5_1_CHANNELS &&
         outputChannels != SPA_PCM_5_1_2_CHANNELS)) return;

    spa_stereo_upmix_default_config(&upmixConfig);
    upmixConfig.backend = config->stereoUpmixBackend;
    upmixConfig.lfe_gain_q15 = config->stereoLfeGainQ15;
    spa_stereo_upmix_config_set_vehicle_scene(&upmixConfig);
    spa_env_upmix_profile(&upmixConfig, outputChannels);
    spa_env_rear_floor(&upmixConfig);
    spa_env_centre_gate(&upmixConfig);
    spa_env_bleed_cancel(&upmixConfig);
    (void)spa_settings_reload();
    upmixConfig.level = spa_audio_effective_upmix_level();
    spa_apply_scene_mask_blob(&upmixConfig);
    spa_scene_mask_worker_attach(&spa_rt_upmix.sceneMaskWorker, &spa_rt_upmix.sceneMaskWorkerStarted,
                                 &upmixConfig, "rt", &spa_scene_voc_rt);
    spa_stereo_upmix_config_set_lfe(&upmixConfig, config->stereoLfeAssist);
    status = spa_stereo_upmix_init(&spa_rt_upmix.upmix, &upmixConfig);
    if (status == SPA_STEREO_UPMIX_OK) {
        spa_stereo_upmix_set_height_enabled(&spa_rt_upmix.upmix,
                                            __atomic_load_n(&spa_height_20, __ATOMIC_RELAXED));
    }
    pthread_mutex_lock(&spa_pcm_sink.lock);
    spa_rt_upmix.ready = status == SPA_STEREO_UPMIX_OK &&
                         handle == spa_pcm_sink.handle && spa_pcm_sink.expandedParams;
    spa_rt_upmix.lastPeriodUpmixed = 0;
    spa_rt_upmix.lastStereoMode = 0;
    spa_rt_upmix.lastPeriodNs = 0;
    spa_rt_upmix.trimCGain = 1.0f;
    spa_rt_upmix.trimRGain = 1.0f;
    spa_rt_upmix_guard_arm(&spa_rt_upmix.guard);
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    LOG_WARN(LOG_MODULE,
             "audio realtime upmix: %s (backend=%s profile=%s/%uch init=%d period=%u frames, scene_mask=%s)",
             spa_rt_upmix.ready ? "armed" : "NOT armed",
             spa_stereo_upmix_backend_name(upmixConfig.backend),
             spa_upmix_profile_name(upmixConfig.profile),
             (unsigned)upmixConfig.output_channels, status,
             (unsigned)SPA_PCM_SINK_PERIOD_FRAMES,
             upmixConfig.scene_mask_provider ? "worker" : upmixConfig.scene_mask_blob ? "sync" : "none");
}

/* Sink handle really closed (not kept for type 103).  Sink lock NOT held. */
static void spa_rt_upmix_stop(void)
{
    int sceneStarted;

    pthread_mutex_lock(&spa_pcm_sink.lock);
    spa_rt_upmix.ready = 0;
    sceneStarted = spa_rt_upmix.sceneMaskWorkerStarted;
    spa_rt_upmix.sceneMaskWorkerStarted = 0;
    (void)spa_rt_dropout_period(&spa_rt_upmix.dropout, 0);   /* close an open silent run */
    if (spa_rt_upmix.periods)
        LOG_WARN(LOG_MODULE,
                 "audio realtime upmix: stop periods=%llu upmixed=%llu resets=%llu "
                 "mean_us=%llu worst_us=%llu cold_us=%llu disables=%u revivals=%u "
                 "ms_hist=%u/%u/%u/%u/%u/%u/%u/%u/%u disabled=%d "
                 "gap_hist=%u/%u/%u/%u zero_runs=%u longest_zero=%u",
                 (unsigned long long)spa_rt_upmix.periods,
                 (unsigned long long)spa_rt_upmix.upmixedPeriods,
                 (unsigned long long)spa_rt_upmix.resets,
                 (unsigned long long)(spa_rt_upmix.upmixedPeriods
                     ? spa_rt_upmix.totalNs / spa_rt_upmix.upmixedPeriods / 1000u : 0u),
                 (unsigned long long)(spa_rt_upmix.guard.worstNs / 1000u),
                 (unsigned long long)(spa_rt_upmix.guard.coldWorstNs / 1000u),
                 (unsigned)spa_rt_upmix.guard.disables,
                 (unsigned)spa_rt_upmix.guard.revivals,
                 spa_rt_upmix.msHistogram[0], spa_rt_upmix.msHistogram[1],
                 spa_rt_upmix.msHistogram[2], spa_rt_upmix.msHistogram[3],
                 spa_rt_upmix.msHistogram[4], spa_rt_upmix.msHistogram[5],
                 spa_rt_upmix.msHistogram[6], spa_rt_upmix.msHistogram[7],
                 spa_rt_upmix.msHistogram[8], spa_rt_upmix.guard.disabled,
                 spa_rt_upmix.dropout.gapHist[0], spa_rt_upmix.dropout.gapHist[1],
                 spa_rt_upmix.dropout.gapHist[2], spa_rt_upmix.dropout.gapHist[3],
                 spa_rt_upmix.dropout.zeroRuns, spa_rt_upmix.dropout.longestZeroRun);
    spa_rt_upmix.periods = spa_rt_upmix.upmixedPeriods = spa_rt_upmix.resets = 0;
    spa_rt_upmix.totalNs = 0;
    spa_rt_upmix.lastPeriodNs = 0;
    memset(&spa_rt_upmix.guard, 0, sizeof(spa_rt_upmix.guard));
    memset(spa_rt_upmix.msHistogram, 0, sizeof(spa_rt_upmix.msHistogram));
    memset(&spa_rt_upmix.dropout, 0, sizeof(spa_rt_upmix.dropout));
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (sceneStarted) {
        spa_scene_mask_worker_stop(&spa_rt_upmix.sceneMaskWorker);
        spa_scene_mask_worker_log_stop(&spa_rt_upmix.sceneMaskWorker, "rt");
    }
}

static int spa_pcm_all_zero(const int16_t *samples, size_t count)
{
    while (count--)
        if (*samples++) return 0;
    return 1;
}

/* Sink lock held.  Milliseconds since a nav prompt or Siri last wrote, -1 if never:
 * tells whether another source was active when the music had a hole. */
static long long spa_pcm_voice_ms_ago_locked(uint64_t now)
{
    return spa_pcm_sink.voiceLastWriteNs
        ? (long long)((now - spa_pcm_sink.voiceLastWriteNs) / UINT64_C(1000000)) : -1;
}

/* Sink lock held.  One realtime period: the scene renderer when the route allows it, else the
 * legacy zero-rear expansion.  Returns 1 when the period was upmixed. */
static int spa_rt_upmix_period_locked(const int16_t *buffer, size_t frames,
                                      unsigned sourceChannels, unsigned outputChannels)
{
    int upmixed = 0;
    int allZero = 1;
    const int status = __atomic_load_n(&spa_rt_playback_status, __ATOMIC_ACQUIRE);
    const int mediaPlaying = sourceChannels >= SPA_PCM_5_1_CHANNELS ||
                             status == SPA_NP_PLAYING;

    spa_rt_upmix.periods++;
    /* Realtime periods arrive every 16 ms while the phone is playing, so a long
     * gap is a break: paused, track or app changed, stream restarted.  A
     * disabled upmix waits for one instead of reappearing under the music. */
    {
        uint64_t now = spa_monotonic_ns();
        uint64_t gap = spa_rt_upmix.lastPeriodNs
            ? now - spa_rt_upmix.lastPeriodNs : 0;

        spa_rt_upmix.lastPeriodNs = now;
        /* Any break restarts the renderer, not only a revival: its FIFO still
         * holds the last 21 ms from before the break, and when something else
         * resumes (another track or app) that tail was played first, ahead of
         * stock's own lead-in silence. */
        if (gap >= SPA_RT_UPMIX_PAUSE_NS) spa_rt_upmix.lastPeriodUpmixed = 0;
        if (spa_rt_upmix_guard_gap(&spa_rt_upmix.guard, gap)) {
            LOG_WARN(LOG_MODULE,
                     "audio realtime upmix: back after a %llu ms break in the stream "
                     "(attempt %u)",
                     (unsigned long long)(gap / UINT64_C(1000000)),
                     (unsigned)spa_rt_upmix.guard.disables + 1u);
        }
        /* The owner's rare sub-second hole: a late period is the unit's stall
         * (lock, io-audio, MOST), a run of all-zero periods is the phone's or
         * the link's (stock zero-fills lost RTP).  A pause also lands here as
         * a long gap; the ms tell it apart. */
        if (spa_rt_dropout_gap(&spa_rt_upmix.dropout, gap))
            LOG_WARN(LOG_MODULE,
                     "audio realtime dropout: %llu ms gap between periods (voice %lld ms ago)",
                     (unsigned long long)(gap / UINT64_C(1000000)),
                     spa_pcm_voice_ms_ago_locked(now));
        allZero = spa_pcm_all_zero(buffer, frames * sourceChannels);
        {
            uint32_t run = spa_rt_dropout_period(&spa_rt_upmix.dropout, allZero);

            if (run)
                LOG_WARN(LOG_MODULE,
                         "audio realtime dropout: %u silent periods (~%u ms) from the phone "
                         "(voice %lld ms ago)",
                         (unsigned)run, (unsigned)(run * SPA_PCM_SINK_PERIOD_MS),
                         spa_pcm_voice_ms_ago_locked(now));
        }
    }
    /* A stereo QSA handle alone is not evidence of music. Keep the last
     * media profile during interruptions, including alerts using mpl5.
     * Real music still reports its format with the user's UpMix set Off. */
    if (!allZero && mediaPlaying && spa_media_route_has_media(&spa_pcm_sink.route) &&
        !spa_media_route_nonmedia(&spa_pcm_sink.route)) {
        spa_audio_format_notify(sourceChannels >= SPA_PCM_5_1_2_CHANNELS ? SPA_BUS_FMT_5_1_2 :
                                sourceChannels >= SPA_PCM_5_1_CHANNELS   ? SPA_BUS_FMT_5_1 :
                                                                           SPA_BUS_FMT_2_0);
    }
    if (spa_media_route_realtime_upmix_allowed(&spa_pcm_sink.route, 1, sourceChannels,
                                               outputChannels,
                                               spa_rt_upmix.ready)) {
        uint64_t start = spa_monotonic_ns(), elapsed, judgedNs;
        size_t done = 0;
        const int guardOff = spa_rt_upmix.guard.disabled;

        if (!spa_rt_upmix.lastPeriodUpmixed) spa_rt_upmix_reset_locked();
        if (mediaPlaying && __sync_lock_test_and_set(&spa_rt_upmix_track_change, 0u))
            (void)spa_stereo_upmix_scene_track_change(&spa_rt_upmix.upmix);
        /* A tripped guard is the renderer's own OFF level, not a jump to the
         * undelayed expansion: that jump skipped the 1024 frames still in the
         * FIFO (21 ms of music) and stepped every channel at once.  OFF fades
         * to the time-aligned dry signal over SPA_UPMIX_LEVEL_FADE_MS and then
         * costs no DSP at all, which is what the guard is for. */
        const int spoken = spa_audio_spoken_content();
        const int effLevel = (guardOff || !mediaPlaying || spoken) ? SPA_UPMIX_LEVEL_OFF :
            __atomic_load_n(&spa_upmix_level, __ATOMIC_RELAXED);
        const float tC = (effLevel == SPA_UPMIX_LEVEL_OFF)
            ? 1.0f : spa_trim_db_to_gain(__atomic_load_n(&spa_trim_c_20, __ATOMIC_RELAXED));
        const float tR = (effLevel == SPA_UPMIX_LEVEL_OFF)
            ? 1.0f : spa_trim_db_to_gain(__atomic_load_n(&spa_trim_r_20, __ATOMIC_RELAXED));
        if (mediaPlaying)
            spa_stereo_upmix_set_level(&spa_rt_upmix.upmix, effLevel);
        else
            spa_stereo_upmix_force_dry(&spa_rt_upmix.upmix);
        spa_stereo_upmix_set_height_enabled(&spa_rt_upmix.upmix,
                                            __atomic_load_n(&spa_height_20, __ATOMIC_RELAXED));
        upmixed = frames > 0;
        while (upmixed && done < frames) {
            static int32_t rt6[SPA_STEREO_UPMIX_MAX_FRAMES * SPA_PCM_5_1_CHANNELS];
            const unsigned upCh = spa_rt_upmix.upmix.config.output_channels;
            size_t chunk = frames - done;
            int32_t *dst = spa_pcm_sink.scratch + done * outputChannels;

            if (chunk > SPA_STEREO_UPMIX_MAX_FRAMES)
                chunk = SPA_STEREO_UPMIX_MAX_FRAMES;
            if (upCh == outputChannels) {
                upmixed = spa_stereo_upmix_process_s16_to_s32(&spa_rt_upmix.upmix,
                                                              buffer + done * sourceChannels,
                                                              chunk, dst, chunk) == SPA_STEREO_UPMIX_OK;
            } else if (upCh == SPA_PCM_5_1_CHANNELS) {
                upmixed = spa_stereo_upmix_process_s16_to_s32(&spa_rt_upmix.upmix,
                                                              buffer + done * sourceChannels,
                                                              chunk, rt6, chunk) == SPA_STEREO_UPMIX_OK;
                if (upmixed) {
                    size_t f;
                    for (f = 0; f < chunk; f++) {
                        const int32_t *s = rt6 + f * SPA_PCM_5_1_CHANNELS;
                        int32_t *d = dst + f * outputChannels;
                        d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
                        d[3] = s[3]; d[4] = s[4]; d[5] = s[5];
                        d[6] = 0;    d[7] = 0;
                    }
                }
            } else {
                upmixed = 0;
            }
            if (upmixed && outputChannels >= SPA_PCM_5_1_CHANNELS) {
                float curC = spa_rt_upmix.trimCGain;
                float curR = spa_rt_upmix.trimRGain;
                if (curC != 1.0f || curR != 1.0f || tC != 1.0f || tR != 1.0f) {
                    size_t f;
                    for (f = 0; f < chunk; f++) {
                        if (curC < tC) {
                            curC += SPA_TRIM_STEP_PER_FRAME;
                            if (curC > tC) curC = tC;
                        } else if (curC > tC) {
                            curC -= SPA_TRIM_STEP_PER_FRAME;
                            if (curC < tC) curC = tC;
                        }
                        if (curR < tR) {
                            curR += SPA_TRIM_STEP_PER_FRAME;
                            if (curR > tR) curR = tR;
                        } else if (curR > tR) {
                            curR -= SPA_TRIM_STEP_PER_FRAME;
                            if (curR < tR) curR = tR;
                        }
                        if (curC != 1.0f || curR != 1.0f) {
                            int32_t *d = dst + f * outputChannels;
                            d[2] = spa_scale_s32_sat(d[2], curC);
                            d[4] = spa_scale_s32_sat(d[4], curR);
                            d[5] = spa_scale_s32_sat(d[5], curR);
                        }
                    }
                    spa_rt_upmix.trimCGain = curC;
                    spa_rt_upmix.trimRGain = curR;
                }
            }
            done += chunk;
        }
        if (!allZero && upmixed) {
            int mode = !mediaPlaying ? 1 : spoken ? 2 : effLevel == SPA_UPMIX_LEVEL_OFF ? 3 : 4;
            if (mode != spa_rt_upmix.lastStereoMode) {
                spa_rt_upmix.lastStereoMode = mode;
                LOG_INFO(LOG_MODULE, "audio realtime: status=%d path=%s", status,
                         mode == 1 ? "dry" : mode == 2 ? "spoken-off" :
                         mode == 3 ? "media-off" : "scene");
            }
        }
        if (!mediaPlaying && upmixed) {
            /* Only the dry delay ran. Keep it live across Play, without
             * charging a synthesis period or changing the saved level. */
            spa_rt_upmix.lastPeriodUpmixed = 1;
            return 0;
        }
        elapsed = spa_monotonic_ns() - start;
        judgedNs = (frames > SPA_PCM_SINK_PERIOD_FRAMES)
            ? (elapsed * (uint64_t)SPA_PCM_SINK_PERIOD_FRAMES) / (uint64_t)frames
            : elapsed;
        {
            uint64_t bucket = judgedNs / UINT64_C(1000000);

            if (bucket >= SPA_RT_UPMIX_HISTOGRAM_BUCKETS)
                bucket = SPA_RT_UPMIX_HISTOGRAM_BUCKETS - 1u;
            ++spa_rt_upmix.msHistogram[bucket];
            spa_rt_upmix.totalNs += elapsed;
        }
        /* While it is off there is nothing to judge (and the fade-out periods
         * must not count as further trips). */
        if (!guardOff && spa_rt_upmix_guard_period(&spa_rt_upmix.guard, judgedNs))
            LOG_WARN(LOG_MODULE,
                     "audio realtime upmix: DISABLED, %u consecutive periods over %llu us "
                     "(worst %llu us); fading to stereo, waiting for a break in the stream",
                     (unsigned)spa_rt_upmix.guard.slowPeriods,
                     (unsigned long long)(SPA_RT_UPMIX_BUDGET_NS / 1000u),
                     (unsigned long long)(spa_rt_upmix.guard.worstNs / 1000u));
    }
    if (!upmixed)
        spa_pcm_expand_fallback(buffer, frames, sourceChannels, spa_pcm_sink.scratch,
                                outputChannels);
    else
        spa_rt_upmix.upmixedPeriods++;
    spa_rt_upmix.lastPeriodUpmixed = upmixed;
    return upmixed;
}

/* MU1316 libairplay: Prepare @0x4a9d0 reads type/audioType before invoking
 * s_audioTypeCallback and waiting for HMI. Stop @0x4a2f8 joins the workers and
 * invokes teardown synchronously. QSA open/close alone cannot bracket those
 * callbacks. Only read the private object on the fingerprinted firmware above.
 * Do not classify by audioType alone: alternate 101 has its own independent
 * route. All main 100 purposes (including default/alert) have stock priority. */
static int spa_read_main_stream_audio_type(const void *stream, int32_t *audioType)
{
    const spa103_private_profile_t *profile;
    int32_t streamType;
    if (!stream || !audioType) return 0;
    profile = spa103_private_profile();
    if (!profile) return 0;
    memcpy(&streamType, (const uint8_t *)stream + profile->audioStreamTypeOffset,
           sizeof(streamType));
    if (streamType != 100) return 0;
    memcpy(audioType, (const uint8_t *)stream + profile->audioStreamAudioTypeOffset,
           sizeof(*audioType));
    return 1;
}

static int spa_stock_main_audio_type(const void *stream, int32_t *audioType)
{
    if (!spa_enabled() && !spa_audio_config()->buffered) return 0;
    return spa_read_main_stream_audio_type(stream, audioType);
}

static int spa_stock_main_audio_begin(const void *stream, int32_t audioType,
                                       const char *phase)
{
    int added;
    pthread_mutex_lock(&spa_pcm_sink.routeLock);
    pthread_mutex_lock(&spa_pcm_sink.lock);
    added = spa_media_route_stock_begin_type(&spa_pcm_sink.route, stream, audioType);
    /* Only a new mpl5_dio_ent timeline (media or alert), not a pause/hangup,
     * permits realtime fallback after an unexpected 103 transport failure. */
    if (added == 1 &&
        (audioType == SPA_DIO_AUDIO_TYPE_MEDIA ||
         audioType == SPA_DIO_AUDIO_TYPE_ALERT) &&
        !strcmp(phase, "prepare"))
        spa_media_transport_media_prepare(&spa_pcm_sink.transport);
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (audioType != SPA_DIO_AUDIO_TYPE_MEDIA) spa_feedback_forget(0, 1);
    STATE_TRACE("AUDIO_ROUTE", "action=stock_begin phase=%s stream=%p audio_type=%d tracked=%d",
                phase, stream, (int)audioType, added);
    pthread_mutex_unlock(&spa_pcm_sink.routeLock);
    /* WARN on purpose: the unit log keeps WARN, and this one line is what
     * decides which route branch a later type-100 write ran into (media vs
     * telephony/Siri owning the route).  2026-09-19 core had to be inferred. */
    if (added == 1)
        LOG_WARN(LOG_MODULE, "audio route: stock main stream=%p phase=%s audio_type=%d",
                 stream, phase, (int)audioType);
    if (added < 0)
        LOG_ERROR(LOG_MODULE, "audio route: main stream tracking full; hook claims disabled");
    (void)audioType;
    (void)phase;
    return added;
}

static void spa_stock_main_audio_end(const void *stream, const char *phase)
{
    int removed, blocked;
    pthread_mutex_lock(&spa_pcm_sink.routeLock);
    pthread_mutex_lock(&spa_pcm_sink.lock);
    removed = spa_media_route_stock_end(&spa_pcm_sink.route, stream, spa_monotonic_ns());
    blocked = spa_media_route_blocked(&spa_pcm_sink.route);
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    STATE_TRACE("AUDIO_ROUTE", "action=stock_end phase=%s stream=%p removed=%d blocked=%d",
                phase, stream, removed, blocked);
    pthread_mutex_unlock(&spa_pcm_sink.routeLock);
    if (removed > 0)
        LOG_WARN(LOG_MODULE, "audio route: stock main end stream=%p phase=%s blocked=%d",
                 stream, phase, blocked);
    (void)removed;
    (void)blocked;
    (void)phase;
}

static void spa_pcm_io_lock(void);
static void spa_pcm_io_unlock(void);

static int spa_pcm_playback_drain_native(snd_pcm_t *handle)
{
    static spa_snd_playback_drain_t realDrain;
    static int drainLooked;

    if (!handle) return -1;
    if (!realDrain && !drainLooked) {
        realDrain = (spa_snd_playback_drain_t)dlsym(
            RTLD_NEXT, "snd_pcm_plugin_playback_drain");
        drainLooked = 1;
    }
    return realDrain ? realDrain(handle) : -1;
}

static int spa_pcm_capture_handle(snd_pcm_t *handle)
{
    int tracked;

    if (!handle) return 0;
    pthread_mutex_lock(&spa_pcm_sink.lock);
    tracked = (handle == spa_pcm_sink.mic2Handle);
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    return tracked;
}

/* Discard queued detached 103 media immediately when stock prepares telephony/speech,
 * preventing up to ~160 ms of stale music bleeding into QSA flush/close. */
static void spa_pcm_sink_discard_detached_on_non_ent(int32_t audioType)
{
    snd_pcm_t *handle = 0;
    uint64_t startNs, tookMs = 0;
    int drained = -1;

    spa_pcm_io_lock();
    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (spa_pcm_sink.detached && spa_pcm_sink.handle &&
        spa_pcm_sink.paramsState == SPA_PCM_PARAMS_READY) {
        handle = spa_pcm_sink.handle;
    }
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (handle) {
        startNs = spa_monotonic_ns();
        drained = spa_pcm_playback_drain_native(handle);
        tookMs = (spa_monotonic_ns() - startNs) / UINT64_C(1000000);
        if (drained == 0) {
            pthread_mutex_lock(&spa_pcm_sink.lock);
            if (spa_pcm_sink.handle == handle && spa_pcm_sink.detached) {
                spa_pcm_sink.detachedNeedsPrepare = 1;
                spa_pcm_sink.detachedClockDiscontinuities++;
            }
            pthread_mutex_unlock(&spa_pcm_sink.lock);
        }
    }
    spa_pcm_io_unlock();
    if (drained == 0) {
        LOG_WARN(LOG_MODULE,
                 "audio sink: fast-discarded detached %s queue handle=%p "
                 "before audio_type=%d took_ms=%llu",
                 SPA_PCM_SINK_NAME, handle, (int)audioType,
                 (unsigned long long)tookMs);
    }
    (void)audioType;
    (void)tookMs;
}

/* ---- HMI audio-routing ACK synchronization ----------------------------------
 * Stock dio_manager signals CDIOManager::m_audioAvailableAckEvent (osal::Event)
 * on every DSI responseUpdateMainAudioType(dsiAudioType > 0) without matching
 * the requested audioType, and osal::Event::wait's fast path (0x1764cc->0x17667c
 * on MU1316) returns 1 without clearing the `signaled` byte if the event was
 * already signaled while no thread was waiting.  Once cold_buffered or any fast
 * HMI reply signals with waiters == 0, every later waitAudioAvailableAckEvent()
 * returns in 0 ms before DEVA disconnects mpl5_dio_ent or routes mic2_dio /
 * ann4_dio_voice.
 *
 * Fix: interpose AudioStreamSetAudioAvailabilityACKCallback and wait on a
 * proper per-DSI-audioType monotonic sequence counter driven by Java's
 * CMD_AUDIO_TYPE_ACK (emitted directly from responseUpdateMainAudioType).  If
 * CarplayBus is not connected (or disconnects mid-wait), fall back cleanly to
 * the original dio_manager callback. */
#define SPA_HMI_ACK_MAX_TYPE 8
#define SPA_HMI_ACK_SLOTS    64

typedef struct {
    void *stream;
    spa_dio_audio_ack_callback_t origCb;
    void *origCtx;
    int pendingDsiType;
    uint64_t expectedSeq;
    uint64_t lastUsedSeq;
    int preparing;
    int stopped;
} spa_hmi_ack_slot_t;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int condInited;
    int condMono;
    int (*busReadyFn)(void);
    uint64_t typeSeq[SPA_HMI_ACK_MAX_TYPE];
    spa_hmi_ack_slot_t slots[SPA_HMI_ACK_SLOTS];
    uint64_t useSeq;
} spa_hmi_ack = {
    .lock = PTHREAD_MUTEX_INITIALIZER
};

/* Exact AirPlay kAudioType -> DSI AUDIOTYPE mapping recovered from dio_manager
 * MU1316 (0x158574..0x1585c4): ALERT(2)->1, MEDIA(1)->2, TELEPHONY(3)->3,
 * SPEECH(4)->4, default->2. */
static int spa_dio_airplay_to_dsi_audio_type(int32_t airplayType)
{
    switch (airplayType) {
    case SPA_DIO_AUDIO_TYPE_ALERT:     return 1;
    case SPA_DIO_AUDIO_TYPE_MEDIA:     return 2;
    case SPA_DIO_AUDIO_TYPE_TELEPHONY: return 3;
    case SPA_DIO_AUDIO_TYPE_SPEECH:    return 4;
    default:                           return 2;
    }
}

static void spa_hmi_ack_ensure_cond_locked(void)
{
    pthread_condattr_t attr;
    if (spa_hmi_ack.condInited) return;
    spa_hmi_ack.condMono = 0;
    if (pthread_condattr_init(&attr) == 0) {
        if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
            pthread_cond_init(&spa_hmi_ack.cond, &attr) == 0) {
            spa_hmi_ack.condMono = 1;
            spa_hmi_ack.condInited = 1;
        }
        pthread_condattr_destroy(&attr);
    }
    if (!spa_hmi_ack.condInited) {
        pthread_cond_init(&spa_hmi_ack.cond, NULL);
        spa_hmi_ack.condInited = 1;
    }
}

static void spa_hmi_ack_deadline(struct timespec *ts, uint64_t addMs, int useMono)
{
    uint64_t nsec;
    clock_gettime(useMono ? CLOCK_MONOTONIC : CLOCK_REALTIME, ts);
    nsec = (uint64_t)ts->tv_nsec + (addMs % UINT64_C(1000)) * UINT64_C(1000000);
    ts->tv_sec += (time_t)(addMs / UINT64_C(1000) + nsec / UINT64_C(1000000000));
    ts->tv_nsec = (long)(nsec % UINT64_C(1000000000));
}

static int spa_hmi_ack_is_bus_live_locked(void)
{
    return spa_hmi_ack.busReadyFn ? (spa_hmi_ack.busReadyFn() != 0) : 0;
}

static spa_hmi_ack_slot_t *spa_hmi_ack_find_slot_locked(void *stream)
{
    unsigned i;
    if (!stream) return NULL;
    for (i = 0; i < SPA_HMI_ACK_SLOTS; i++) {
        if (spa_hmi_ack.slots[i].stream == stream)
            return &spa_hmi_ack.slots[i];
    }
    return NULL;
}

void spa_audio_set_hmi_ack_ready_fn(int (*fn)(void))
{
    pthread_mutex_lock(&spa_hmi_ack.lock);
    spa_hmi_ack.busReadyFn = fn;
    if (spa_hmi_ack.condInited)
        pthread_cond_broadcast(&spa_hmi_ack.cond);
    pthread_mutex_unlock(&spa_hmi_ack.lock);
}

void spa_audio_on_hmi_ack(int dsiAudioType)
{
    if (dsiAudioType <= 0 || dsiAudioType >= SPA_HMI_ACK_MAX_TYPE) return;
    pthread_mutex_lock(&spa_hmi_ack.lock);
    spa_hmi_ack.typeSeq[dsiAudioType]++;
    if (spa_hmi_ack.condInited)
        pthread_cond_broadcast(&spa_hmi_ack.cond);
    pthread_mutex_unlock(&spa_hmi_ack.lock);
}

static void spa_hmi_ack_prepare_begin(void *stream, int32_t airplayAudioType)
{
    spa_hmi_ack_slot_t *slot;
    int dsiType;
    if (!stream || airplayAudioType < 0) return;
    dsiType = spa_dio_airplay_to_dsi_audio_type(airplayAudioType);
    if (dsiType <= 0 || dsiType >= SPA_HMI_ACK_MAX_TYPE) return;
    pthread_mutex_lock(&spa_hmi_ack.lock);
    slot = spa_hmi_ack_find_slot_locked(stream);
    if (slot) {
        slot->pendingDsiType = dsiType;
        slot->expectedSeq = spa_hmi_ack.typeSeq[dsiType];
        slot->preparing = 1;
        slot->stopped = 0;
        slot->lastUsedSeq = ++spa_hmi_ack.useSeq;
    }
    pthread_mutex_unlock(&spa_hmi_ack.lock);
}

static void spa_hmi_ack_prepare_end(void *stream)
{
    spa_hmi_ack_slot_t *slot;
    if (!stream) return;
    pthread_mutex_lock(&spa_hmi_ack.lock);
    slot = spa_hmi_ack_find_slot_locked(stream);
    if (slot) slot->preparing = 0;
    pthread_mutex_unlock(&spa_hmi_ack.lock);
}

static int spa_hmi_ack_callback_wrapper(int timeoutMs, void *ctx)
{
    spa_hmi_ack_slot_t *slot;
    spa_dio_audio_ack_callback_t origCb = NULL;
    void *origCtx = NULL;
    int dsiType = 0, preparing = 0, busLive = 0, matched = 0, fellBack = 0;
    uint64_t expectedSeq = 0, startNs = 0, waitMs = 0, waitBudgetMs = 0;

    pthread_mutex_lock(&spa_hmi_ack.lock);
    slot = spa_hmi_ack_find_slot_locked(ctx);
    if (slot) {
        origCb = slot->origCb;
        origCtx = slot->origCtx;
        dsiType = slot->pendingDsiType;
        expectedSeq = slot->expectedSeq;
        preparing = slot->preparing;
    }
    busLive = spa_hmi_ack_is_bus_live_locked();
    if (!slot || !preparing || timeoutMs < 0 ||
        dsiType <= 0 || dsiType >= SPA_HMI_ACK_MAX_TYPE || !busLive) {
        pthread_mutex_unlock(&spa_hmi_ack.lock);
        return origCb ? origCb(timeoutMs, origCtx) : 1;
    }

    spa_hmi_ack_ensure_cond_locked();
    waitBudgetMs = (uint64_t)timeoutMs;
    startNs = spa_monotonic_ns();
    while (spa_hmi_ack.typeSeq[dsiType] <= expectedSeq) {
        uint64_t elapsedMs, remMs, sliceMs;
        struct timespec dl;
        if (!spa_hmi_ack_is_bus_live_locked()) {
            fellBack = 1;
            break;
        }
        elapsedMs = (spa_monotonic_ns() - startNs) / UINT64_C(1000000);
        if (elapsedMs >= waitBudgetMs) break;
        remMs = waitBudgetMs - elapsedMs;
        sliceMs = remMs > UINT64_C(50) ? UINT64_C(50) : remMs;
        spa_hmi_ack_deadline(&dl, sliceMs, spa_hmi_ack.condMono);
        (void)pthread_cond_timedwait(&spa_hmi_ack.cond, &spa_hmi_ack.lock, &dl);
    }
    matched = (spa_hmi_ack.typeSeq[dsiType] > expectedSeq);
    pthread_mutex_unlock(&spa_hmi_ack.lock);

    waitMs = (spa_monotonic_ns() - startNs) / UINT64_C(1000000);
    if (!matched && fellBack && origCb) {
        int remTimeout = (waitMs < waitBudgetMs) ? (int)(waitBudgetMs - waitMs) : 1;
        LOG_WARN(LOG_MODULE,
                 "audio prepare: hmi_ack dsi_type=%d bus disconnected after %llu ms, falling back to stock",
                 dsiType, (unsigned long long)waitMs);
        return origCb(remTimeout, origCtx);
    }
    if (dsiType != 2 || !matched) {
        LOG_WARN(LOG_MODULE,
                 "audio prepare: hmi_ack dsi_type=%d via=bus wait_ms=%llu result=%d",
                 dsiType, (unsigned long long)waitMs, matched ? 1 : 0);
    }
    return matched ? 1 : 0;
}

/* Stock libairplay.so ABI (MU1316 @0x49670, CN K1004 @0x49470): returns void
 * (r0 still holds `stream` on return!) and refuses to overwrite [stream+0x80]
 * once non-NULL.  Reserve/populate the slot BEFORE calling real() so there is
 * no race and so full-table saturation passes (cb, ctx) straight through. */
HOOK_EXPORT void AudioStreamSetAudioAvailabilityACKCallback(void *stream,
                                                            spa_dio_audio_ack_callback_t cb,
                                                            int timeoutMs,
                                                            void *ctx)
{
    static void (*real)(void *, spa_dio_audio_ack_callback_t, int, void *);
    unsigned i;
    int wrapped = 0;
    spa_hmi_ack_slot_t *slot = NULL;

    if (!real)
        real = (void (*)(void *, spa_dio_audio_ack_callback_t, int, void *))
            dlsym(RTLD_NEXT, "AudioStreamSetAudioAvailabilityACKCallback");
    if (!real) return;

    if (!stream || !cb) {
        real(stream, cb, timeoutMs, ctx);
        return;
    }

    pthread_mutex_lock(&spa_hmi_ack.lock);
    slot = spa_hmi_ack_find_slot_locked(stream);
    if (slot && !slot->stopped) {
        /* Stock libairplay refuses to overwrite [stream+0x80] once non-NULL on
         * an active stream; preserve the accepted (origCb, origCtx). */
        slot->lastUsedSeq = ++spa_hmi_ack.useSeq;
        pthread_mutex_unlock(&spa_hmi_ack.lock);
        real(stream, spa_hmi_ack_callback_wrapper, timeoutMs, stream);
        return;
    }
    if (!slot) {
        for (i = 0; i < SPA_HMI_ACK_SLOTS; i++) {
            if (!spa_hmi_ack.slots[i].stream) {
                slot = &spa_hmi_ack.slots[i];
                break;
            }
        }
    }
    if (!slot) {
        /* Evict only the least-recently-used stopped slot; never evict an
         * active wrapped stream (pass through directly to stock instead). */
        for (i = 0; i < SPA_HMI_ACK_SLOTS; i++) {
            spa_hmi_ack_slot_t *cand = &spa_hmi_ack.slots[i];
            if (cand->stopped && !cand->preparing &&
                (!slot || cand->lastUsedSeq < slot->lastUsedSeq)) {
                slot = cand;
            }
        }
    }
    if (slot) {
        slot->stream = stream;
        slot->origCb = cb;
        slot->origCtx = ctx;
        slot->pendingDsiType = 0;
        slot->expectedSeq = 0;
        slot->preparing = 0;
        slot->stopped = 0;
        slot->lastUsedSeq = ++spa_hmi_ack.useSeq;
        wrapped = 1;
    }
    pthread_mutex_unlock(&spa_hmi_ack.lock);

    if (wrapped)
        real(stream, spa_hmi_ack_callback_wrapper, timeoutMs, stream);
    else
        real(stream, cb, timeoutMs, ctx);
}

HOOK_EXPORT int AudioStreamPrepare(void *stream)
{
    static int (*real)(void *);
    int32_t audioType = 0;
    int ackMainAudio, mainAudio, added = 0, isNonEnt = 0, result;
    uint64_t prepStartNs = 0, prepMs = 0;
    if (!real) real = (int (*)(void *))dlsym(RTLD_NEXT, "AudioStreamPrepare");
    if (!real) return kBadReferenceErr;
    ackMainAudio = spa_read_main_stream_audio_type(stream, &audioType);
    mainAudio = ackMainAudio && (spa_enabled() || spa_audio_config()->buffered);
    if (mainAudio) added = spa_stock_main_audio_begin(stream, audioType, "prepare");
    isNonEnt = mainAudio && audioType != SPA_DIO_AUDIO_TYPE_MEDIA &&
               audioType != SPA_DIO_AUDIO_TYPE_ALERT;
    if (isNonEnt) {
        prepStartNs = spa_monotonic_ns();
        pthread_mutex_lock(&spa_pcm_sink.lock);
        spa_pcm_sink.nonMediaPrepareStartNs = prepStartNs;
        spa_pcm_sink.nonMediaPrepareType = audioType;
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        spa_pcm_sink_discard_detached_on_non_ent(audioType);
    }
    if (ackMainAudio) spa_hmi_ack_prepare_begin(stream, audioType);
    result = real(stream); /* never hold ioLock through HMI ACK / QSA re-entry */
    if (ackMainAudio) spa_hmi_ack_prepare_end(stream);
    if (isNonEnt) {
        prepMs = (spa_monotonic_ns() - prepStartNs) / UINT64_C(1000000);
        LOG_WARN(LOG_MODULE,
                 "audio prepare: main audio_type=%d real_ms=%llu result=%d",
                 (int)audioType, (unsigned long long)prepMs, result);
        (void)prepMs;
    }
    if (mainAudio && added == 1 && result != 0)
        spa_stock_main_audio_end(stream, "prepare_failed");
    return result;
}

HOOK_EXPORT void AudioStreamStop(void *stream, unsigned char drain)
{
    static void (*real)(void *, unsigned char);
    int32_t audioType = 0;
    int mainAudio, fastStop = 0, isNonEnt = 0;
    uint64_t stopStartNs, stopMs;
    if (!real) real = (void (*)(void *, unsigned char))dlsym(RTLD_NEXT, "AudioStreamStop");
    if (!real) return;
    mainAudio = spa_stock_main_audio_type(stream, &audioType);
    if (mainAudio) (void)spa_stock_main_audio_begin(stream, audioType, "stop");
    isNonEnt = mainAudio && audioType != SPA_DIO_AUDIO_TYPE_MEDIA &&
               audioType != SPA_DIO_AUDIO_TYPE_ALERT;
    fastStop = mainAudio && audioType == SPA_DIO_AUDIO_TYPE_MEDIA && !drain;
    if (fastStop) {
        pthread_mutex_lock(&spa_pcm_sink.lock);
        spa_pcm_sink.stockMediaStopDiscardDepth++;
        pthread_mutex_unlock(&spa_pcm_sink.lock);
    }
    stopStartNs = spa_monotonic_ns();
    real(stream, drain); /* workers and stock tornDown complete before unblocking */
    stopMs = (spa_monotonic_ns() - stopStartNs) / UINT64_C(1000000);
    if (fastStop) {
        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (spa_pcm_sink.stockMediaStopDiscardDepth > 0)
            spa_pcm_sink.stockMediaStopDiscardDepth--;
        pthread_mutex_unlock(&spa_pcm_sink.lock);
    }
    if (mainAudio) spa_stock_main_audio_end(stream, "stop_done");
    if (stream) {
        pthread_mutex_lock(&spa_hmi_ack.lock);
        {
            spa_hmi_ack_slot_t *slot = spa_hmi_ack_find_slot_locked(stream);
            if (slot && !slot->preparing) {
                /* Keep (stream, origCb, origCtx) intact so stop -> re-prepare
                 * without re-registering still synchronizes; mark stopped so
                 * LRU eviction prefers reclaiming finished streams first. */
                slot->stopped = 1;
                slot->lastUsedSeq = ++spa_hmi_ack.useSeq;
            }
        }
        pthread_mutex_unlock(&spa_hmi_ack.lock);
    }
    /* Emit timing log only AFTER releasing stockMediaStopDiscardDepth and
     * route ownership so log I/O never extends discard/route windows. */
    if (isNonEnt || stopMs >= UINT64_C(500)) {
        LOG_WARN(LOG_MODULE,
                 "audio stop: main=%d audio_type=%d drain=%u real_ms=%llu",
                 mainAudio, (int)audioType, (unsigned)drain,
                 (unsigned long long)stopMs);
    }
    (void)stopMs;
}

static spa_dio_audio_type_callback_t spa_dio_resolve_audio_type_callback(void)
{
    static spa_dio_audio_type_callback_t callback;

    if (!callback)
        callback = (spa_dio_audio_type_callback_t)
            dlsym(RTLD_DEFAULT, SPA_DIO_AUDIO_TYPE_CALLBACK_SYM);
    return callback;
}

static void spa_pcm_sink_check_speech_preempt(size_t playingFrames, uint64_t nowNs)
{
    int mediaActive = playingFrames >= SPA_PCM_SINK_PERIOD_FRAMES;
    int check, superseded;

    pthread_mutex_lock(&spa_pcm_sink.lock);
    check = mediaActive ? spa_media_route_has_speech_stream(&spa_pcm_sink.route)
                        : (spa_pcm_sink.route.media_demand_since_ns != 0);
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (!check) return;

    pthread_mutex_lock(&spa_pcm_sink.routeLock);
    pthread_mutex_lock(&spa_pcm_sink.lock);
    superseded = spa_media_route_update_media_demand(&spa_pcm_sink.route,
                                                     mediaActive, nowNs);
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    pthread_mutex_unlock(&spa_pcm_sink.routeLock);

    if (superseded) {
        spa103_render_arm_ramp(SPA_103_RESUME_RAMP_FRAMES);
        STATE_TRACE("AUDIO_ROUTE",
                    "action=preempt_stale_speech audio_type=%d grace_ms=%u",
                    SPA_DIO_AUDIO_TYPE_SPEECH,
                    (unsigned)(SPA_MEDIA_ROUTE_SPEECH_GRACE_NS / UINT64_C(1000000)));
        LOG_WARN(LOG_MODULE,
                 "audio route: superseded stale stock speech stream(s) after %u ms "
                 "of active buffered media demand",
                 (unsigned)(SPA_MEDIA_ROUTE_SPEECH_GRACE_NS / UINT64_C(1000000)));
    }
}

static void spa_pcm_sink_on_speech_mode(int recognizing)
{
    spa_dio_audio_type_callback_t callback;
    int restore = 0;

    pthread_mutex_lock(&spa_pcm_sink.routeLock);
    pthread_mutex_lock(&spa_pcm_sink.lock);
    restore = spa_media_route_set_speech_recognizing(&spa_pcm_sink.route, recognizing);
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (restore) {
        callback = spa_dio_resolve_audio_type_callback();
        if (callback) {
            callback(SPA_DIO_AUDIO_TYPE_SPEECH, 0);
            STATE_TRACE("AUDIO_ROUTE",
                        "action=restore_speech owner=modesChanged audio_type=%d",
                        SPA_DIO_AUDIO_TYPE_SPEECH);
            LOG_WARN(LOG_MODULE,
                     "audio route: restored speech route on modesChanged recognizing=1");
        }
    }
    pthread_mutex_unlock(&spa_pcm_sink.routeLock);
}

/* Caller holds ioLock, not state/routeLock. The short routeLock serializes
 * callback publication with stock priority without making phone Prepare wait
 * for a device write. Lock order: ioLock -> routeLock -> state lock. */
static int spa_pcm_sink_request_hook_media_route(const char *owner,
                                                 const char *reason)
{
    spa_dio_audio_type_callback_t callback;
    int alreadyRequested;

    pthread_mutex_lock(&spa_pcm_sink.routeLock);
    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (!spa_media_route_can_request(&spa_pcm_sink.route, spa_monotonic_ns())) {
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        pthread_mutex_unlock(&spa_pcm_sink.routeLock);
        return 0;
    }
    alreadyRequested = spa_pcm_sink.route.hook_owned;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (alreadyRequested) {
        pthread_mutex_unlock(&spa_pcm_sink.routeLock);
        return 1;
    }

    callback = spa_dio_resolve_audio_type_callback();
    if (!callback) {
        uint64_t failures;
        pthread_mutex_lock(&spa_pcm_sink.lock);
        failures = ++spa_pcm_sink.coldMediaRouteFailures;
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        STATE_TRACE("AUDIO_ROUTE",
                    "action=request_failed owner=%s reason=%s audio_type=%d "
                    "failures=%llu symbol=%s",
                    owner ? owner : "hook_buffered",
                    reason ? reason : "unknown",
                    SPA_DIO_AUDIO_TYPE_MEDIA,
                    (unsigned long long)failures,
                    SPA_DIO_AUDIO_TYPE_CALLBACK_SYM);
        LOG_ERROR(LOG_MODULE,
                  "audio sink: cannot resolve stock media-route callback %s",
                  SPA_DIO_AUDIO_TYPE_CALLBACK_SYM);
        pthread_mutex_unlock(&spa_pcm_sink.routeLock);
        return 0;
    }

    callback(SPA_DIO_AUDIO_TYPE_MEDIA, 0);
    pthread_mutex_lock(&spa_pcm_sink.lock);
    spa_pcm_sink.route.hook_owned = 1;
    spa_pcm_sink.route.reacquire_after_ns = 0;
    spa_pcm_sink.coldMediaRouteRequests++;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    STATE_TRACE("AUDIO_ROUTE",
                "action=request owner=%s reason=%s audio_type=%d result=queued symbol=%s",
                owner ? owner : "hook_buffered",
                reason ? reason : "unknown",
                SPA_DIO_AUDIO_TYPE_MEDIA, SPA_DIO_AUDIO_TYPE_CALLBACK_SYM);
    LOG_WARN(LOG_MODULE,
             "audio sink: queued stock media-route declaration owner=%s reason=%s",
             owner ? owner : "hook_buffered",
             reason ? reason : "unknown");
    pthread_mutex_unlock(&spa_pcm_sink.routeLock);
    return 1;
}

/* Caller holds ioLock. routeLock covers ownership check AND global callback. */
static void spa_pcm_sink_release_cold_media_route(void)
{
    static spa_dio_audio_torn_down_callback_t callback;
    int release;

    pthread_mutex_lock(&spa_pcm_sink.routeLock);
    pthread_mutex_lock(&spa_pcm_sink.lock);
    release = spa_media_route_take_release(&spa_pcm_sink.route);
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (!release) {
        pthread_mutex_unlock(&spa_pcm_sink.routeLock);
        return;
    }

    if (!callback)
        callback = (spa_dio_audio_torn_down_callback_t)
            dlsym(RTLD_DEFAULT, SPA_DIO_AUDIO_TORN_DOWN_CALLBACK_SYM);
    if (!callback) {
        STATE_TRACE("AUDIO_ROUTE",
                    "action=release_failed owner=cold_buffered symbol=%s",
                    SPA_DIO_AUDIO_TORN_DOWN_CALLBACK_SYM);
        LOG_ERROR(LOG_MODULE,
                  "audio sink: cannot resolve stock media-route release callback %s",
                  SPA_DIO_AUDIO_TORN_DOWN_CALLBACK_SYM);
        pthread_mutex_unlock(&spa_pcm_sink.routeLock);
        return;
    }

    callback(0);
    STATE_TRACE("AUDIO_ROUTE",
                "action=release owner=cold_buffered result=queued symbol=%s",
                SPA_DIO_AUDIO_TORN_DOWN_CALLBACK_SYM);
    LOG_WARN(LOG_MODULE,
             "audio sink: queued stock media-route release for cold buffered playback");
    pthread_mutex_unlock(&spa_pcm_sink.routeLock);
}

static uint64_t spa_monotonic_ns(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) +
           (uint64_t)now.tv_nsec;
}

/* QNX supports nonblocking plugin writes. Poll provides the normal device
 * cadence without unbounded buffer waits; original media callers still see a
 * synchronous write/accepted-prefix API. Telephony devices are never changed.
 * https://www.qnx.com/developers/docs/6.5.0SP1/neutrino/audio/libs/snd_pcm_plugin_write.html */
static int spa_pcm_nonblock_fd(snd_pcm_t *handle)
{
    static int (*nonblock)(snd_pcm_t *, int);
    static int (*descriptor)(snd_pcm_t *, int);
    int fd;
    if (!nonblock) nonblock = (int (*)(snd_pcm_t *, int))
        dlsym(RTLD_NEXT, "snd_pcm_nonblock_mode");
    if (!descriptor) descriptor = (int (*)(snd_pcm_t *, int))
        dlsym(RTLD_NEXT, "snd_pcm_file_descriptor");
    if (!nonblock || !descriptor) return -1;
    fd = descriptor(handle, SND_PCM_CHANNEL_PLAYBACK);
    if (fd < 0 || nonblock(handle, 1) != 0) return -1;
    return fd;
}

/* Caller holds ioLock. Allocate before committing expanded params, not on write. */
static int spa_pcm_reserve_scratch(void)
{
    int ok = 1;
    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (spa_pcm_sink.scratchBytes < SPA_PCM_SINK_MAX_WRITE) {
        int32_t *replacement = (int32_t *)realloc(spa_pcm_sink.scratch,
                                                  SPA_PCM_SINK_MAX_WRITE);
        if (!replacement) ok = 0;
        else {
            spa_pcm_sink.scratch = replacement;
            spa_pcm_sink.scratchBytes = SPA_PCM_SINK_MAX_WRITE;
        }
    }
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    return ok;
}

static int spa_pcm_tracked_handle(snd_pcm_t *handle)
{
    int tracked;
    pthread_mutex_lock(&spa_pcm_sink.lock);
    tracked = handle && handle == spa_pcm_sink.handle;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    return tracked;
}

static void spa_pcm_io_lock(void)
{
    pthread_mutex_lock(&spa_pcm_sink.ioLock);
    pthread_mutex_lock(&spa_pcm_sink.lock);
    spa_pcm_sink.ioOwner = pthread_self();
    spa_pcm_sink.ioOwned = 1;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
}

static void spa_pcm_io_unlock(void)
{
    pthread_mutex_lock(&spa_pcm_sink.lock);
    spa_pcm_sink.ioOwned = 0;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    pthread_mutex_unlock(&spa_pcm_sink.ioLock);
}

static int spa_pcm_io_owned_by_caller(void)
{
    int owned;
    pthread_mutex_lock(&spa_pcm_sink.lock);
    owned = spa_pcm_sink.ioOwned && pthread_equal(spa_pcm_sink.ioOwner, pthread_self());
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    return owned;
}

typedef struct {
    snd_pcm_t *handle;
    spa_snd_write_t write;
    int fd;
    int detached;
    int buffered;
    int retryWait;
    int pendingError;
} spa_qsa_io_t;

static uint64_t spa_qsa_now_ms(void *opaque)
{
    (void)opaque;
    return spa_monotonic_ns() / UINT64_C(1000000);
}

static int spa_qsa_cancelled(void *opaque)
{
    spa_qsa_io_t *io = (spa_qsa_io_t *)opaque;
    int cancelled;
    pthread_mutex_lock(&spa_pcm_sink.lock);
    cancelled = io->handle != spa_pcm_sink.handle ||
        spa_pcm_sink.paramsState != SPA_PCM_PARAMS_READY ||
        spa_media_transport_blocked(&spa_pcm_sink.transport) ||
        (io->detached ? spa_media_route_blocked(&spa_pcm_sink.route) :
         io->buffered ? spa_media_route_nonmedia(&spa_pcm_sink.route) :
                        spa_media_route_non_ent(&spa_pcm_sink.route));
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    return cancelled;
}

static int spa_qsa_wait_ready(void *opaque, unsigned timeoutMs)
{
    spa_qsa_io_t *io = (spa_qsa_io_t *)opaque;
    struct pollfd pfd;
    int rc;
    if (io->pendingError) return -io->pendingError;
    /* This libasound can mask EAGAIN as zero while reporting POLLOUT. Avoid
     * spinning on that combination; delay one bounded slice before retry. */
    if (io->retryWait) {
        io->retryWait = 0;
        rc = poll(0, 0, (int)timeoutMs);
        return rc < 0 ? -errno : 0;
    }
    pfd.fd = io->fd;
    pfd.events = POLLOUT;
    pfd.revents = 0;
    rc = poll(&pfd, 1, (int)timeoutMs);
    if (rc < 0) return -errno;
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return -EIO;
    return rc > 0 && (pfd.revents & POLLOUT) ? 1 : 0;
}

static int64_t spa_qsa_write(void *opaque, const void *data, size_t bytes)
{
    spa_qsa_io_t *io = (spa_qsa_io_t *)opaque;
    ssize_t rc;
    int writeError;
    errno = 0;
    rc = io->write(io->handle, data, bytes);
    writeError = errno;
    if (rc == -1) rc = writeError ? -writeError : -EIO;
    if (rc >= 0 && (size_t)rc < bytes && writeError &&
        writeError != EAGAIN && writeError != EWOULDBLOCK && writeError != EINTR) {
        if (!rc) return -writeError;
        io->pendingError = writeError; /* deliver after crediting the accepted prefix */
    }
    io->retryWait = rc == 0 || rc == -EAGAIN || rc == -EWOULDBLOCK ||
                    (rc > 0 && (size_t)rc < bytes &&
                     (writeError == EAGAIN || writeError == EWOULDBLOCK));
    return (int64_t)rc;
}

/* Caller holds ioLock, no state/route lock. A cancellation/timeout leaves an
 * unaccepted ring reservation unconsumed; callers still commit only success. */
static ssize_t spa_pcm_write_bounded(spa_snd_write_t real, snd_pcm_t *handle,
                                      const void *data, size_t bytes,
                                      unsigned channels, int detached, int buffered)
{
    static const spa_pcm_io_ops_t ops = {
        spa_qsa_now_ms, spa_qsa_cancelled, spa_qsa_wait_ready, spa_qsa_write
    };
    spa_qsa_io_t io;
    int64_t rc;
    int stopError = 0;
    io.handle = handle;
    io.write = real;
    io.detached = detached;
    io.buffered = buffered;
    io.retryWait = 0;
    io.pendingError = 0;
    pthread_mutex_lock(&spa_pcm_sink.lock);
    io.fd = spa_pcm_sink.writeFd;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (!real || io.fd < 0) { errno = EIO; return -EIO; }
    rc = spa_pcm_io_write(&ops, &io, data, bytes, channels * sizeof(int32_t),
                          SPA_PCM_SINK_PERIOD_FRAMES * channels * sizeof(int32_t),
                          &stopError);
    if (stopError)
        STATE_TRACE("QSA_IO_ABORT", "result=%lld error=%d detached=%d buffered=%d timeout_ms=%u",
                    (long long)rc, stopError, detached, buffered, SPA_PCM_IO_TIMEOUT_MS);
    errno = stopError; /* short positive result must preserve its stop reason too */
    return (ssize_t)rc;
}

/* One period of digital silence written right after a prepare, before the first
 * real period: the device (re)starts its DMA on zeros, so whatever the restart
 * does to the first fragment happens on silence.  Not committed to the ring
 * and not counted as a write; at a resume the audio before it stopped seconds
 * ago, so the extra 16 ms of silence is inaudible.  Covers up to 8 channels. */
static void spa_pcm_sink_preroll_silence(spa_snd_write_t realWrite, snd_pcm_t *handle,
                                         size_t bytes, unsigned channels)
{
    static const int32_t zeros[SPA_PCM_SINK_PERIOD_FRAMES * 8];

    if (!realWrite || bytes > sizeof(zeros)) return;
    (void)spa_pcm_write_bounded(realWrite, handle, zeros, bytes, channels, 1, 1);
}

/* EAGAIN/zero is normal nonblocking backpressure, not a reason to reset QSA.
 * Recover only a state the device itself reports as needing a prepare, and
 * never after voice/stop cancellation.  Those states are the three stock's own
 * CQNXSoundIF::write re-prepares on (0x484c8): UNDERRUN, and READY / CHANGE,
 * which a retained handle reaches when the route changes under it (a call).
 * With UNDERRUN alone a detached owner in READY failed every write for good. */
static int spa_pcm_recover_underrun(snd_pcm_t *handle, int detached)
{
    static int (*statusFn)(snd_pcm_t *, snd_pcm_channel_status_t *);
    static spa_snd_prepare_t prepareFn;
    snd_pcm_channel_status_t status;
    spa_qsa_io_t io;
    memset(&io, 0, sizeof(io));
    io.handle = handle;
    io.detached = detached;
    if (spa_qsa_cancelled(&io)) return 0;
    if (!statusFn) statusFn = (int (*)(snd_pcm_t *, snd_pcm_channel_status_t *))
        dlsym(RTLD_NEXT, "snd_pcm_plugin_status");
    if (!prepareFn) prepareFn = (spa_snd_prepare_t)
        dlsym(RTLD_NEXT, "snd_pcm_plugin_prepare");
    memset(&status, 0, sizeof(status));
    status.channel = SND_PCM_CHANNEL_PLAYBACK;
    if (!statusFn || !prepareFn || statusFn(handle, &status) != 0 ||
        (status.status != SND_PCM_STATUS_UNDERRUN &&
         status.status != SND_PCM_STATUS_READY &&
         status.status != SND_PCM_STATUS_ERROR &&     /* "HW error, need to prepare" */
         status.status != SND_PCM_STATUS_CHANGE) ||
        spa_qsa_cancelled(&io)) return 0;
    return prepareFn(handle, SND_PCM_CHANNEL_PLAYBACK) == 0;
}

/* Stock dio_manager asks for Now Playing only once, during physical identification.
 * iOS's handler is explicitly restartable: another identical 0x5000 removes
 * and re-adds the AccessoryNowPlaying subscription, which is the only static
 * recovery path found for its invalidated/stale XPC publisher.  Queue one
 * refresh only after real buffered media has arrived, through the framework's
 * retained ICinemoIAP object so Cinemo owns the link sequence and ACK state.
 * A transiently unavailable injection context is retried at one-second
 * intervals, bounded to eight attempts for this type-103 generation. */
static void spa103_retry_now_playing_after_media(void)
{
    uint8_t payload[144];
    uint64_t nowNs;
    uint32_t generation, attempt;
    hook_result_t result;
    int hasMedia;

    if (!spa103_lock_for_sink()) return;
    hasMedia = spa103_render.state == SPA_103_RENDER_RUNNING &&
               spa_apap_lifecycle_playing(&spa103_render.lifecycle) &&
               spa103_render.framesIn != 0;
    pthread_mutex_unlock(&spa103_render.lock);
    if (!hasMedia) return;
    nowNs = spa_monotonic_ns();

    pthread_mutex_lock(&spa103_lock);
    if (!spa103_receiver.session || spa103_receiver.stop ||
        spa103_receiver.settingUp || spa103_receiver.nowPlayingRetryQueued ||
        spa103_receiver.nowPlayingRetryAttempts >= 8u ||
        (nowNs && spa103_receiver.nowPlayingRetryAfterNs &&
         nowNs < spa103_receiver.nowPlayingRetryAfterNs)) {
        pthread_mutex_unlock(&spa103_lock);
        return;
    }
    generation = spa103_receiver.generation;
    attempt = ++spa103_receiver.nowPlayingRetryAttempts;
    spa103_receiver.nowPlayingRetryAfterNs =
        nowNs ? nowNs + UINT64_C(1000000000) : 0;
    pthread_mutex_unlock(&spa103_lock);

    if (iap2_build_now_playing_start(payload, sizeof(payload)) !=
        sizeof(payload)) {
        STATE_TRACE("IAP_NOW_PLAYING_RETRY",
                    "action=build_failed generation=%u attempt=%u",
                    (unsigned)generation, (unsigned)attempt);
        return;
    }

    result = hook_inject_message(IAP2_MSG_NOW_PLAYING_START,
                                 payload, sizeof(payload));
    if (result == HOOK_OK) {
        pthread_mutex_lock(&spa103_lock);
        if (spa103_receiver.generation == generation &&
            spa103_receiver.session && !spa103_receiver.stop)
            spa103_receiver.nowPlayingRetryQueued = 1;
        pthread_mutex_unlock(&spa103_lock);
        LOG_WARN(LOG_MODULE,
                 "buffer103: queued one stock-equivalent Now Playing refresh "
                 "generation=%u attempt=%u",
                 (unsigned)generation, (unsigned)attempt);
        STATE_TRACE("IAP_NOW_PLAYING_RETRY",
                    "action=queued generation=%u attempt=%u payload_bytes=%u",
                    (unsigned)generation, (unsigned)attempt,
                    (unsigned)sizeof(payload));
    } else {
        LOG_WARN(LOG_MODULE,
                 "buffer103: Now Playing refresh context unavailable "
                 "generation=%u attempt=%u result=%d; will retry",
                 (unsigned)generation, (unsigned)attempt, (int)result);
        STATE_TRACE("IAP_NOW_PLAYING_RETRY",
                    "action=retry generation=%u attempt=%u result=%d",
                    (unsigned)generation, (unsigned)attempt, (int)result);
    }
}

static void spa_pcm_sink_reset_detached_clock_locked(void)
{
    spa_feedback_clock_reset(&spa_pcm_sink.detachedClock);
    spa_pcm_sink.detachedClockDiscontinuities = 0;
}

/* Drop periods from the previous buffered timeline which have already crossed
 * the software ring boundary.  The live trace proved that an until-only
 * FLUSHBUFFERED used to clear both APAP queues, wait for the 160-ms re-prime,
 * and only then recover QSA after its first zero write.  During that interval
 * QSA could still render the old song.  Serialize with every open/write/close,
 * bypass our close-adjacent flush interposer, and leave the same handle
 * prepared for the first complete period of the new timeline.
 *
 * A bounded from..until FLUSH deliberately does not use this operation: QSA
 * periods do not retain APAP sequence/RTP tags, so they cannot be pruned
 * selectively without also discarding valid samples outside the interval. */
static int spa_pcm_sink_drain_buffered_qsa(uint32_t generation, int skipIfNonMedia,
                                           int *drainedOut)
{
    static spa_snd_flush_t realFlush;
    static spa_snd_prepare_t realPrepare;
    snd_pcm_t *handle = 0;
    int detached = 0;
    int nonMediaSkipped = 0;
    int discarded = 0;
    int flushResult = -1;
    int prepareResult = -1;
    uint64_t flushes = 0;
    uint64_t failures = 0;
    uint64_t flushStartNs, flushNs = 0;

    if (drainedOut) *drainedOut = 0;
    spa_pcm_io_lock();
    /* The software prune may have waited for this I/O lock across reconnect.
     * Once checked here, new-generation writes cannot reach QSA until unlock. */
    pthread_mutex_lock(&spa103_render.lock);
    if (!generation || spa103_render.generation != generation) {
        pthread_mutex_unlock(&spa103_render.lock);
        spa_pcm_io_unlock();
        return 0;
    }
    pthread_mutex_unlock(&spa103_render.lock);
    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (spa_pcm_sink.handle && spa_pcm_sink.expandedParams &&
        spa_pcm_sink.paramsState == SPA_PCM_PARAMS_READY) {
        if (skipIfNonMedia && spa_media_route_nonmedia(&spa_pcm_sink.route)) {
            nonMediaSkipped = 1;
            spa_pcm_sink.bufferedNeedsDiscard = 1;
        } else {
            handle = spa_pcm_sink.handle;
            detached = spa_pcm_sink.detached;
        }
    } else {
        spa_pcm_sink.bufferedNeedsDiscard = 0;
    }
    pthread_mutex_unlock(&spa_pcm_sink.lock);

    if (!handle) {
        spa_pcm_io_unlock();
        /* No open expanded media handle, or non-media already preempted the route
         * (with bufferedNeedsDiscard armed so any surviving DMA is discarded before
         * buffered media writes resume). */
        if (drainedOut) *drainedOut = 1;
        STATE_TRACE("QSA_TIMELINE_FLUSH",
                    "action=skip reason=%s",
                    nonMediaSkipped ? "nonmedia_route" : "no_expanded_handle");
        return 1;
    }

    if (!realFlush)
        realFlush = (spa_snd_flush_t)dlsym(RTLD_NEXT,
                                           "snd_pcm_plugin_flush");
    if (!realPrepare)
        realPrepare = (spa_snd_prepare_t)dlsym(RTLD_NEXT,
                                               "snd_pcm_plugin_prepare");
    /* QSA names these the other way round from ALSA: snd_pcm_plugin_flush()
     * finishes PLAYING the queue and then stops the channel (stock calls it
     * before close for exactly that), snd_pcm_plugin_playback_drain() stops
     * at once and discards the queue (<sys/asoundlib.h>).  This function
     * exists to discard, and with flush() up to eight fragments (~128 ms) of
     * the old position still played after a seek, with ioLock held meanwhile.
     * flush() stays as the fallback when the drain is absent or refuses.
     * flush_took_ms in the log is the check: a discard returns in ~0 ms. */
    flushStartNs = spa_monotonic_ns();
    flushResult = spa_pcm_playback_drain_native(handle);
    discarded = (flushResult == 0);
    if (flushResult != 0 && realFlush)
        flushResult = realFlush(handle, SND_PCM_CHANNEL_PLAYBACK);
    flushNs = spa_monotonic_ns() - flushStartNs;
    if (flushResult == 0 && realPrepare)
        prepareResult = realPrepare(handle, SND_PCM_CHANNEL_PLAYBACK);

    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (spa_pcm_sink.handle == handle && spa_pcm_sink.expandedParams) {
        /* A timeline discontinuity invalidates the detached feedback window
         * even when stock type-100 currently owns the shared QSA handle. */
        spa_feedback_clock_reset(&spa_pcm_sink.detachedClock);
        spa_pcm_sink.detachedClockDiscontinuities++;
#if ENABLE_STATE_TRACE
        spa_pcm_sink.detachedRingWaitReported = 0;
#endif
        if (flushResult == 0 && prepareResult == 0) {
            flushes = ++spa_pcm_sink.timelineFlushes;
            spa_pcm_sink.detachedNeedsPrepare = 0;
            spa_pcm_sink.bufferedNeedsDiscard = 0;
        } else {
            if (flushResult == 0)
                spa_pcm_sink.bufferedNeedsDiscard = 0;
            else
                spa_pcm_sink.bufferedNeedsDiscard = 1;
            if (spa_pcm_prepare_pending_after_flush(flushResult,
                                                    prepareResult))
                spa_pcm_sink.detachedNeedsPrepare = 1;
            failures = ++spa_pcm_sink.timelineFlushFailures;
        }
    }
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    spa_pcm_io_unlock();

    if (drainedOut) *drainedOut = (flushResult == 0);
    if (flushResult == 0 && prepareResult == 0) {
        LOG_WARN(LOG_MODULE,
                 "audio sink: flushed previous buffered timeline handle=%p "
                 "owner=%s flushes=%llu via=%s flush_took_ms=%llu",
                 handle, detached ? "detached" : "stock",
                 (unsigned long long)flushes, discarded ? "drain" : "flush",
                 (unsigned long long)(flushNs / UINT64_C(1000000)));
        STATE_TRACE("QSA_TIMELINE_FLUSH",
                    "action=flush_prepare owner=%s flush_result=%d "
                    "prepare_result=%d flushes=%llu",
                    detached ? "detached" : "stock", flushResult,
                    prepareResult, (unsigned long long)flushes);
    } else {
        LOG_ERROR(LOG_MODULE,
                  "audio sink: buffered timeline flush failed handle=%p "
                  "owner=%s flush=%d prepare=%d failures=%llu",
                  handle, detached ? "detached" : "stock", flushResult,
                  prepareResult, (unsigned long long)failures);
        STATE_TRACE("QSA_TIMELINE_FLUSH",
                    "action=failed owner=%s flush_result=%d "
                    "prepare_result=%d failures=%llu",
                    detached ? "detached" : "stock", flushResult,
                    prepareResult, (unsigned long long)failures);
    }
    return 1;
}

static int spa_pcm_sink_flush_buffered_timeline(uint32_t generation, int *drainedOut)
{
    return spa_pcm_sink_drain_buffered_qsa(generation, 1, drainedOut);
}

static int spa_pcm_sink_pause_drain(uint32_t generation, int *drainedOut)
{
    return spa_pcm_sink_drain_buffered_qsa(generation, 1, drainedOut);
}

/* During the first ~20 seconds the nominal 48-kHz contract is a much safer
 * bootstrap than the last stock sample: the vehicle trace caught a transient
 * 48080.23-Hz response immediately before type-100 disappeared, and the old
 * cache replayed it for 276 seconds.  Once the detached writer has a clean
 * 1024-period window, publish the measured blocking-write cadence instead. */
static int spa_pcm_sink_detached_feedback_rate(double *rateHz, int *measured)
{
    int active = 0, valid = 0;
    double rate = 0.0;

    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (spa_pcm_sink.detached && spa_pcm_sink.handle &&
        spa_pcm_sink.expandedParams &&
        spa_pcm_sink.paramsState == SPA_PCM_PARAMS_READY) {
        active = 1;
        rate = spa_feedback_clock_get(&spa_pcm_sink.detachedClock, &valid);
        if (!valid) rate = (double)SPA_SR;
    }
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (rateHz) *rateHz = rate;
    if (measured) *measured = valid;
    return active;
}

static void spa_pcm_sink_close_detached(const char *reason)
{
    static spa_snd_close_t realClose;
    snd_pcm_t *handle = 0;
    uint64_t writes = 0, zeroWrites = 0;
    int nonEnt = 0, result = 0;

    spa_pcm_io_lock();
    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (spa_pcm_sink.detached) {
        handle = spa_pcm_sink.handle;
        writes = spa_pcm_sink.detachedWrites;
        zeroWrites = spa_pcm_sink.detachedZeroWrites;
        nonEnt = spa_media_route_non_ent(&spa_pcm_sink.route);
        spa_pcm_sink.handle = 0;
        spa_pcm_sink.paramsState = SPA_PCM_PARAMS_UNKNOWN;
        spa_pcm_sink.detached = 0;
        spa_pcm_sink.expandedParams = 0;
        spa_pcm_sink.closeFlushSuppressed = 0;
        spa_pcm_sink.detachedNeedsPrepare = 0;
        spa_pcm_sink.bufferedNeedsDiscard = 0;
        spa_pcm_sink.reclaimStage = SPA_PCM_RECLAIM_NONE;
        spa_pcm_sink.sourceChannels = 0;
        spa_pcm_sink.outputChannels = 0;
        spa_pcm_sink.bufferedSilenced = 0;
        spa_pcm_sink_reset_detached_clock_locked();
    }
    if (!spa_pcm_sink.handle) {
        spa_pcm_sink.coldOpenAttempts = 0;
        spa_pcm_sink.coldOpenFailures = 0;
        spa_pcm_sink.coldOpenRetryAfterNs = 0;
        spa_pcm_sink.route.reacquire_after_ns = 0;
    }
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (!handle) {
        spa_pcm_sink_release_cold_media_route();
        spa_pcm_io_unlock();
        return;
    }

    if (nonEnt) (void)spa_pcm_playback_drain_native(handle);
    if (!realClose) realClose = (spa_snd_close_t)dlsym(RTLD_NEXT, "snd_pcm_close");
    result = realClose ? realClose(handle) : -1;
    spa_rt_upmix_stop();
    spa_pcm_sink_release_cold_media_route();
    spa_pcm_io_unlock();
    LOG_WARN(LOG_MODULE,
             "audio sink: closed detached %s handle=%p reason=%s writes=%llu zero=%llu result=%d",
             SPA_PCM_SINK_NAME, handle, reason ? reason : "?",
             (unsigned long long)writes, (unsigned long long)zeroWrites, result);
    STATE_TRACE("QSA_CLOSE",
                "owner=detached sink=%s reason=\"%s\" writes=%llu zero=%llu result=%d",
                SPA_PCM_SINK_NAME, reason ? reason : "unknown",
                (unsigned long long)writes,
                (unsigned long long)zeroWrites, result);
}

static size_t spa_buffered_pcm_playing_fill(unsigned channels)
{
    size_t fill = 0;

    if (!spa103_lock_for_sink()) return 0;
    spa103_render_maybe_prime_locked();
    if (spa103_render.state == SPA_103_RENDER_RUNNING &&
        spa_apap_lifecycle_playing(&spa103_render.lifecycle) &&
        spa103_render.ring && channels == spa103_render.outputChannels)
        fill = spa103_render.fill;
    pthread_mutex_unlock(&spa103_render.lock);
    return fill;
}

static size_t spa_buffered_pcm_pending(unsigned channels)
{
    size_t pending = 0;

    if (!spa103_lock_for_sink()) return 0;
    /* The detached owner asks whether a full period exists before it calls
     * read().  Let that path cross the same initial-prime threshold itself;
     * otherwise a session whose type-100 owner disappeared early could reach
     * the cushion yet wait forever because only read() used to set primed. */
    spa103_render_maybe_prime_locked();
    if (spa103_render.state == SPA_103_RENDER_RUNNING &&
        spa_apap_lifecycle_playing(&spa103_render.lifecycle) &&
        spa103_render.primed &&
        spa103_render.ring && channels == spa103_render.outputChannels)
        pending = spa103_render.fill;
    pthread_mutex_unlock(&spa103_render.lock);
    return pending;
}

/* Snapshot only enough state for the APAP/QSA pump's scheduling decision.
 * Do not hold the sink mutex while taking the render mutex: stock writes use
 * both paths and ownership can change while the receiver is polling.  The
 * one-period writer revalidates everything under ioLock before touching QSA. */
static int spa_pcm_sink_detached_pending(size_t *pendingOut)
{
    unsigned channels = 0;
    int detached = 0, detachedHandleReady = 0;
    size_t pending = 0;
    uint64_t nowNs = spa_monotonic_ns();

    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (spa_pcm_sink.detached && spa_pcm_sink.handle &&
        spa_pcm_sink.expandedParams &&
        spa_pcm_sink.paramsState == SPA_PCM_PARAMS_READY) {
        detachedHandleReady = 1;
        channels = spa_pcm_sink.outputChannels;
        detached = spa_media_route_can_request(&spa_pcm_sink.route, nowNs);
    }
    pthread_mutex_unlock(&spa_pcm_sink.lock);

    if (detachedHandleReady && channels) {
        pending = spa_buffered_pcm_pending(channels);
        spa_pcm_sink_check_speech_preempt(pending, nowNs);
        if (!detached && pending >= SPA_PCM_SINK_PERIOD_FRAMES) {
            pthread_mutex_lock(&spa_pcm_sink.lock);
            if (spa_pcm_sink.detached && spa_pcm_sink.handle &&
                spa_pcm_sink.expandedParams &&
                spa_pcm_sink.paramsState == SPA_PCM_PARAMS_READY &&
                spa_media_route_can_request(&spa_pcm_sink.route, nowNs))
                detached = 1;
            pthread_mutex_unlock(&spa_pcm_sink.lock);
        }
    }
    if (pendingOut) *pendingOut = detached ? pending : 0;
    return detached;
}

/* When iOS backgrounds the phone/app it tears down the otherwise-silent
 * realtime type-100 stream several seconds before buffered type-103.  The
 * existing QSA handle is already configured and prepared for PCM6, so let the
 * APAP receiver thread temporarily drive it instead of adding another thread
 * or racing a second handle against the same device.  QSA's blocking write is
 * the render clock; 1024-frame APAP packets are re-fragmented through the
 * existing ring into the device's measured 768-frame periods.
 *
 * Returns 1 only when a whole period went to the device, i.e. when the call
 * itself was the pump's clock; on 0 the caller must not loop without a wait.
 *
 * One invocation writes AT MOST one period.  The former drain-to-empty loop
 * collapsed a 400-ms prime cushion to the normal 0/256/512-frame cadence
 * remainder in one burst, so the next network/scheduler hiccup became an
 * audible underrun.  The APAP loop now calls this once per pump iteration and
 * applies TCP backpressure around the configured high-water mark. */
static int spa_pcm_sink_write_one_detached_period(void)
{
    static spa_snd_write_t realWrite;
    static spa_snd_prepare_t realPrepare;
    static int (*realStatus)(snd_pcm_t *, snd_pcm_channel_status_t *);
    snd_pcm_t *handle;
    unsigned channels;
    size_t bytes, got, pending, acceptedFrames;
    ssize_t written;
    int firstWrite, needsPrepare, logWrite, probeStatus;
    int reacquireMediaRoute = 0;
    int autoRecovery = 0, clockEvent, clockValid;
    int statusResult = -1;
    uint64_t writeNs, previousWriteNs, writeGapNs = 0;
    double clockRate;
    snd_pcm_channel_status_t status;
#if ENABLE_STATE_TRACE
    int traceRingWait = 0;
    int traceCadenceGap = 0;
    int traceDeviceUnderrun = 0;
    int traceHealth = 0;
    uint64_t traceRingWaitGapNs = 0;
    uint64_t traceRingWaitCount = 0;
    uint64_t traceRingWaits = 0;
    uint64_t traceWrites = 0;
    uint64_t traceZeroWrites = 0;
    uint64_t traceRecoveries = 0;
    uint64_t traceClockResets = 0;
    uint64_t traceDeviceUnderruns = 0;
    int traceDeviceStatus = -1;
    int traceCanStarve = 0;
#endif

        spa_pcm_io_lock();
        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (!spa_pcm_sink.detached || !spa_pcm_sink.handle ||
            !spa_pcm_sink.expandedParams ||
            spa_pcm_sink.paramsState != SPA_PCM_PARAMS_READY ||
            !spa_media_route_can_request(&spa_pcm_sink.route, spa_monotonic_ns())) {
            pthread_mutex_unlock(&spa_pcm_sink.lock);
            spa_pcm_io_unlock();
            return 0;
        }
        handle = spa_pcm_sink.handle;
        channels = spa_pcm_sink.outputChannels;
        bytes = (size_t)SPA_PCM_SINK_PERIOD_FRAMES * channels * sizeof(int32_t);
        pthread_mutex_unlock(&spa_pcm_sink.lock);

        /* Respect the global lock order documented by
         * spa_pcm_sink_detached_pending(): never take render.lock while holding
         * spa_pcm_sink.lock. ioLock keeps the QSA handle/scratch ownership
         * stable while this scheduling snapshot is collected. */
        pending = spa_buffered_pcm_pending(channels);
#if ENABLE_STATE_TRACE
        pthread_mutex_lock(&spa103_render.lock);
        traceCanStarve =
            spa103_render.state == SPA_103_RENDER_RUNNING &&
            spa_apap_lifecycle_playing(&spa103_render.lifecycle) &&
            spa103_render.primed &&
            spa103_render.ring != 0;
        pthread_mutex_unlock(&spa103_render.lock);
#endif

        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (!spa_pcm_sink.detached || spa_pcm_sink.handle != handle ||
            !spa_pcm_sink.expandedParams || !channels ||
            spa_pcm_sink.outputChannels != channels ||
            spa_pcm_sink.scratchBytes < bytes ||
            !spa_media_route_buffered_ready(&spa_pcm_sink.route, pending,
                                             SPA_PCM_SINK_PERIOD_FRAMES,
                                             spa_monotonic_ns())) {
#if ENABLE_STATE_TRACE
            /* A sub-period 1024->768 cadence remainder is normal.  Diagnose
             * starvation only after the 100-ms QSA cadence budget expires;
             * the pump calls us again when either source data or a poll
             * timeout advances the loop. */
            if (traceCanStarve && spa_pcm_sink.detachedClock.lastWriteNs) {
                uint64_t nowNs = spa_monotonic_ns();
                uint64_t lastNs = spa_pcm_sink.detachedClock.lastWriteNs;
                if (nowNs > lastNs &&
                    nowNs - lastNs > SPA_FEEDBACK_CLOCK_MAX_GAP_NS &&
                    !spa_pcm_sink.detachedRingWaitReported) {
                    spa_pcm_sink.detachedRingWaitReported = 1;
                    traceRingWaitCount = ++spa_pcm_sink.detachedRingWaits;
                    traceRingWaitGapNs = nowNs - lastNs;
                    traceRingWait = 1;
                }
            }
#endif
            pthread_mutex_unlock(&spa_pcm_sink.lock);
            spa_pcm_io_unlock();
#if ENABLE_STATE_TRACE
            if (traceRingWait)
                spa103_trace_qsa_ring_wait(traceRingWaitGapNs, pending,
                                           traceRingWaitCount);
#endif
            return 0;
        }
        firstWrite = spa_pcm_sink.detachedWrites == 0;
        needsPrepare = spa_pcm_sink.detachedNeedsPrepare;
        probeStatus = ((spa_pcm_sink.detachedWrites + 1u) % 256u) == 0;
        previousWriteNs = spa_pcm_sink.detachedClock.lastWriteNs;
        reacquireMediaRoute = !spa_pcm_sink.route.hook_owned;
        {
            int needsDiscard = spa_pcm_sink.bufferedNeedsDiscard;
            pthread_mutex_unlock(&spa_pcm_sink.lock);

            /* A paused 103 receiver remains alive. Claim Media only after the
             * playing/primed/full-period test above, never merely on a timer.
             * routeLock orders this callback before a stock main Prepare. */
            if (reacquireMediaRoute &&
                !spa_pcm_sink_request_hook_media_route(
                    "detached_buffered", "stock_main_stopped")) {
                pthread_mutex_lock(&spa_pcm_sink.lock);
                spa_pcm_sink.route.reacquire_after_ns =
                    spa_monotonic_ns() + SPA_MEDIA_ROUTE_RETRY_DELAY_NS;
                pthread_mutex_unlock(&spa_pcm_sink.lock);
                spa_pcm_io_unlock();
                return 0; /* no unowned buffered writes after a failed declaration */
            }
            if (needsDiscard) {
                static spa_snd_flush_t realFlush;
                int drainRc = spa_pcm_playback_drain_native(handle);
                if (drainRc != 0) {
                    if (!realFlush)
                        realFlush = (spa_snd_flush_t)dlsym(RTLD_NEXT, "snd_pcm_plugin_flush");
                    if (realFlush) drainRc = realFlush(handle, SND_PCM_CHANNEL_PLAYBACK);
                }
                if (drainRc != 0) {
                    LOG_ERROR(LOG_MODULE,
                              "audio sink: detached pending discard failed handle=%p result=%d",
                              handle, drainRc);
                    spa_pcm_io_unlock();
                    return 0;
                }
                pthread_mutex_lock(&spa_pcm_sink.lock);
                if (spa_pcm_sink.handle == handle && spa_pcm_sink.detached &&
                    spa_pcm_sink.expandedParams) {
                    spa_pcm_sink.bufferedNeedsDiscard = 0;
                    spa_pcm_sink.detachedNeedsPrepare = 1;
                }
                pthread_mutex_unlock(&spa_pcm_sink.lock);
                pthread_mutex_lock(&spa103_render.lock);
                spa103_render.qsaDrained = 1;
                spa103_qsa_spans_reset_locked();
                pthread_mutex_unlock(&spa103_render.lock);
                needsPrepare = 1;
            }
        }
        /* Normally our flush interposer keeps this exact handle running across
         * CQNXSoundIF's close.  Retain the prepare fallback for the race where
         * type-103 became active between stock's flush and close: that flush was
         * real, so the first detached write still has to restart QSA. */
        if (needsPrepare) {
            int prepareResult;
            if (!realPrepare)
                realPrepare = (spa_snd_prepare_t)dlsym(RTLD_NEXT,
                                                       "snd_pcm_plugin_prepare");
            prepareResult = realPrepare ?
                realPrepare(handle, SND_PCM_CHANNEL_PLAYBACK) : -1;
            if (prepareResult != 0) {
                LOG_ERROR(LOG_MODULE,
                          "audio sink: detached prepare failed handle=%p result=%d",
                          handle, prepareResult);
                spa_pcm_io_unlock();
                return 0;
            }
            pthread_mutex_lock(&spa_pcm_sink.lock);
            if (spa_pcm_sink.handle == handle && spa_pcm_sink.detached &&
                spa_pcm_sink.expandedParams) {
                spa_pcm_sink.detachedNeedsPrepare = 0;
                if (spa_pcm_sink.detachedWrites != 0)
                    spa_pcm_sink.detachedRecoveries++;
            }
            pthread_mutex_unlock(&spa_pcm_sink.lock);
            if (!realWrite)
                realWrite = (spa_snd_write_t)dlsym(RTLD_NEXT, "snd_pcm_plugin_write");
            spa_pcm_sink_preroll_silence(realWrite, handle, bytes, channels);
            if (!firstWrite)
                spa103_render_arm_ramp(SPA_103_RESUME_RAMP_FRAMES);
        }
        got = spa_buffered_pcm_peek(spa_pcm_sink.scratch,
                                    SPA_PCM_SINK_PERIOD_FRAMES, channels);
        if (got != SPA_PCM_SINK_PERIOD_FRAMES) {
            spa_pcm_io_unlock();
            return 0;
        }
        if (!realWrite)
            realWrite = (spa_snd_write_t)dlsym(RTLD_NEXT, "snd_pcm_plugin_write");
        written = spa_pcm_write_bounded(realWrite, handle, spa_pcm_sink.scratch,
                                         bytes, channels, 1, 1);
        if ((written == -EIO || written == -ETIMEDOUT) &&
            spa_pcm_recover_underrun(handle, 1)) {
            autoRecovery = 1;
            pthread_mutex_lock(&spa103_render.lock);
            spa103_render.qsaDrained = 1;
            spa103_qsa_spans_reset_locked();
            pthread_mutex_unlock(&spa103_render.lock);
            spa_pcm_sink_preroll_silence(realWrite, handle, bytes, channels);
            written = spa_pcm_write_bounded(realWrite, handle,
                spa_pcm_sink.scratch, bytes, channels, 1, 1);
        }
#ifdef CARPLAY_CABIN_LAB
        cabin_accepted(spa_pcm_sink.scratch, written, got, channels,
                       autoRecovery ? CABIN_GAP : 0, CABIN_BUFFERED);
#endif
        acceptedFrames = spa_pcm_write_accepted_frames(
            (int64_t)written, channels * sizeof(int32_t), got);
        (void)spa_buffered_pcm_commit(acceptedFrames, channels);
        writeNs = spa_monotonic_ns();
        if (previousWriteNs && writeNs > previousWriteNs)
            writeGapNs = writeNs - previousWriteNs;
        (void)writeGapNs;
        memset(&status, 0, sizeof(status));
        status.channel = SND_PCM_CHANNEL_PLAYBACK;
        if (probeStatus) {
            if (!realStatus)
                realStatus = (int (*)(snd_pcm_t *, snd_pcm_channel_status_t *))
                             dlsym(RTLD_NEXT, "snd_pcm_plugin_status");
            if (realStatus) statusResult = realStatus(handle, &status);
        }
        pthread_mutex_lock(&spa_pcm_sink.lock);
        spa_pcm_sink.detachedWrites++;
        if (autoRecovery) spa_pcm_sink.detachedRecoveries++;
        if (written == 0) spa_pcm_sink.detachedZeroWrites++;
#if ENABLE_STATE_TRACE
        if (written == (ssize_t)bytes)
            spa_pcm_sink.detachedRingWaitReported = 0;
#endif
        if (written == (ssize_t)bytes) {
            clockEvent = spa_feedback_clock_note_write(
                &spa_pcm_sink.detachedClock, writeNs,
                SPA_PCM_SINK_PERIOD_FRAMES, autoRecovery);
        } else {
            /* A short/failed write did not consume a whole period.  Invalidate
             * the clock, but do not count that write as warmup #1. */
            spa_feedback_clock_reset(&spa_pcm_sink.detachedClock);
            clockEvent = -1;
        }
        if (clockEvent < 0) spa_pcm_sink.detachedClockDiscontinuities++;
        clockRate = spa_feedback_clock_get(&spa_pcm_sink.detachedClock,
                                           &clockValid);
        if (statusResult == 0) {
            spa_pcm_sink.deviceStatus = status.status;
            spa_pcm_sink.deviceUnderruns = (uint64_t)status.underrun;
#if ENABLE_STATE_TRACE
            if (spa_pcm_sink.deviceUnderruns >
                spa_pcm_sink.tracedDeviceUnderruns) {
                spa_pcm_sink.tracedDeviceUnderruns =
                    spa_pcm_sink.deviceUnderruns;
                traceDeviceUnderrun = 1;
            }
#endif
        }
#if ENABLE_STATE_TRACE
        traceCadenceGap = writeGapNs > SPA_FEEDBACK_CLOCK_MAX_GAP_NS;
        traceHealth = probeStatus;
        traceWrites = spa_pcm_sink.detachedWrites;
        traceZeroWrites = spa_pcm_sink.detachedZeroWrites;
        traceRecoveries = spa_pcm_sink.detachedRecoveries;
        traceClockResets = spa_pcm_sink.detachedClockDiscontinuities;
        traceRingWaits = spa_pcm_sink.detachedRingWaits;
        traceDeviceStatus = spa_pcm_sink.deviceStatus;
        traceDeviceUnderruns = spa_pcm_sink.deviceUnderruns;
#endif
        logWrite = spa_pcm_sink.detachedWrites == 1 ||
                   (spa_pcm_sink.detachedWrites % 1024u) == 0 ||
                   written != (ssize_t)bytes || autoRecovery || clockEvent < 0;
        if (autoRecovery)
            LOG_WARN(LOG_MODULE,
                     "audio sink: detached confirmed underrun; prepare+retry "
                     "recovery=%llu retry=%lld expected=%u",
                     (unsigned long long)spa_pcm_sink.detachedRecoveries,
                     (long long)written, (unsigned)bytes);
        if (clockEvent > 0)
            LOG_INFO(LOG_MODULE,
                     "audio sink: detached QSA clock measured %.6f Hz over %u writes",
                     clockRate, (unsigned)SPA_FEEDBACK_CLOCK_WINDOW_WRITES);
        else if (clockEvent < 0 && !autoRecovery)
            LOG_WARN(LOG_MODULE,
                     "audio sink: detached QSA clock window reset discontinuities=%llu",
                     (unsigned long long)spa_pcm_sink.detachedClockDiscontinuities);
        if (logWrite)
            LOG_WARN(LOG_MODULE,
                     "audio sink: detached writes=%llu zero=%llu recoveries=%llu "
                     "last=%lld expected=%u status=%d underruns=%llu "
                     "clock=%.6f/%s clockResets=%llu handoff=%s",
                     (unsigned long long)spa_pcm_sink.detachedWrites,
                     (unsigned long long)spa_pcm_sink.detachedZeroWrites,
                     (unsigned long long)spa_pcm_sink.detachedRecoveries,
                     (long long)written, (unsigned)bytes,
                     spa_pcm_sink.deviceStatus,
                     (unsigned long long)spa_pcm_sink.deviceUnderruns,
                     clockRate, clockValid ? "measured" : "warming",
                     (unsigned long long)spa_pcm_sink.detachedClockDiscontinuities,
                     needsPrepare ? "prepared" : "continuous");
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        spa_pcm_io_unlock();

        if (firstWrite)
            STATE_TRACE("QSA_DETACHED_FIRST_WRITE",
                        "result=%lld expected=%u prepared=%d auto_recovery=%d",
                        (long long)written, (unsigned)bytes,
                        needsPrepare ? 1 : 0, autoRecovery ? 1 : 0);
        if (autoRecovery || written != (ssize_t)bytes || clockEvent < 0)
            STATE_TRACE("QSA_WRITE_ANOMALY",
                        "owner=detached result=%lld expected=%u auto_recovery=%d "
                        "clock_reset=%d gap_ms=%llu",
                        (long long)written, (unsigned)bytes,
                        autoRecovery ? 1 : 0, clockEvent < 0 ? 1 : 0,
                        (unsigned long long)(writeGapNs / UINT64_C(1000000)));
#if ENABLE_STATE_TRACE
        if (traceCadenceGap)
            spa103_trace_qsa_gap(writeGapNs, traceWrites,
                                 traceClockResets, autoRecovery);
        if (traceDeviceUnderrun)
            STATE_TRACE("QSA_DEVICE_UNDERRUN",
                        "owner=detached writes=%llu status=%d device_underruns=%llu",
                        (unsigned long long)traceWrites, traceDeviceStatus,
                        (unsigned long long)traceDeviceUnderruns);
        if (traceHealth)
            spa103_trace_qsa_health(
                "detached", traceWrites, traceZeroWrites, 0,
                traceRecoveries, traceDeviceStatus, traceDeviceUnderruns,
                0, traceRingWaits, traceClockResets, 0, 0);
#endif

        return written == (ssize_t)bytes;
}

static unsigned spa_audio_requested_output_channels(void)
{
    const spa_audio_config_t *config = spa_audio_config();

    if (!config->realtimePCM) return 0;
    return config->atmos && config->atmosMode == SPA_ATMOS_PASSTHROUGH ?
           SPA_PCM_5_1_2_CHANNELS : SPA_PCM_5_1_CHANNELS;
}

/* ── QSA DCMD_PCM_SET_SAD_METADATA (0x8018fa01) ─────────────────────────────
 *
 * Verified byte-for-byte against deva-ctrl-qc.so pcm_devctl (0x3f8a8..0x3f908)
 * and dio::CQNXSoundIF::createMetadata in MU1316 (0x4881c) and CN K1004
 * (0x471e4).  deva stores these fields in [card + 0x2b31..0x2b44] and reads
 * them during session_csd_setup_playback (prepare) and start to build the MOST
 * TDM SAD header.  Without this devctl on cold buffered bootstrap (where stock
 * CQNXSoundIF::createMetadata never runs), deva falls back to asad=0xfc (6ch)
 * and bitrate=0, causing J525 5.1.2 (V850 0xC2806: ASAD&3==0 -> Bank 1) to
 * drop discrete Height channels 6/7 (#189). */
#define SPA_DCMD_PCM_SET_SAD_METADATA 0x8018fa01u

typedef struct {
    uint8_t  media_type;    /* +0x00 -> deva +0x2b31: 0 (Audio/PCM) */
    uint8_t  asad;          /* +0x01 -> deva +0x2b32: 2ch=0xc0, 6ch=0xfc, 8ch=0xff */
    uint8_t  cgms;          /* +0x02 -> deva +0x2b33: 0 */
    uint8_t  codec_type;    /* +0x03 -> deva +0x2b34: 1 (LPCM) */
    uint8_t  sample_width;  /* +0x04 -> deva +0x2b35: bits (24 = 0x18) */
    uint8_t  pad0[3];       /* +0x05..+0x07 */
    uint32_t sample_rate;   /* +0x08 -> deva +0x2b38: 48000 */
    uint8_t  bits;          /* +0x0c -> deva +0x2b3c: bits (24 = 0x18) */
    uint8_t  pad1[3];       /* +0x0d..+0x0f */
    uint32_t bitrate;       /* +0x10 -> deva +0x2b44: channels * bits * sample_rate */
    uint32_t pad2;          /* +0x14..+0x17 */
} spa_sad_metadata_t;

typedef char spa_sad_metadata_size_check[sizeof(spa_sad_metadata_t) == 24u ? 1 : -1];
typedef int (*spa_devctl_t)(int, int, void *, size_t, int *);

static uint8_t spa_sad_asad_for_channels(unsigned channels)
{
    /* Exact lookup table from stock libairplay.so (MU1316 0xa9ff0, K1004 0xa8f40). */
    static const uint8_t kAsad[8] = {
        0x20u, 0xc0u, 0xe0u, 0xccu, 0xecu, 0xfcu, 0xefu, 0xffu
    };
    if (channels >= 1u && channels <= 8u) return kAsad[channels - 1u];
    return 0xffu;
}

static int spa_pcm_set_sad_metadata(snd_pcm_t *handle, unsigned channels,
                                    unsigned bits, unsigned rate,
                                    const char *reason)
{
    static int (*descriptor)(snd_pcm_t *, int);
    static spa_devctl_t devctlFn;
    spa_sad_metadata_t sad;
    int fd, rc;

    if (!handle || !channels || !bits || !rate) return -EINVAL;
    if (!descriptor)
        descriptor = (int (*)(snd_pcm_t *, int))dlsym(RTLD_NEXT, "snd_pcm_file_descriptor");
    if (!devctlFn)
        devctlFn = (spa_devctl_t)dlsym(RTLD_NEXT, "devctl");
    if (!descriptor || !devctlFn) {
        LOG_WARN(LOG_MODULE,
                 "audio sink: SAD metadata skipped (%s): descriptor=%d devctl=%d",
                 reason ? reason : "?", descriptor != 0, devctlFn != 0);
        return -ENOSYS;
    }

    fd = descriptor(handle, SND_PCM_CHANNEL_PLAYBACK);
    if (fd < 0) {
        LOG_WARN(LOG_MODULE,
                 "audio sink: SAD metadata skipped (%s): invalid playback fd=%d",
                 reason ? reason : "?", fd);
        return fd;
    }

    memset(&sad, 0, sizeof(sad));
    sad.media_type = 0u;
    sad.asad = spa_sad_asad_for_channels(channels);
    sad.cgms = 0u;
    sad.codec_type = 1u;
    sad.sample_width = (uint8_t)bits;
    sad.sample_rate = (uint32_t)rate;
    sad.bits = (uint8_t)bits;
    sad.bitrate = (uint32_t)(channels * bits * rate);

    rc = devctlFn(fd, (int)SPA_DCMD_PCM_SET_SAD_METADATA, &sad, sizeof(sad), NULL);
    LOG_WARN(LOG_MODULE,
             "audio sink: SAD metadata (%s): %uch/%ubit/%uHz asad=0x%02x bitrate=0x%x fd=%d rc=%d",
             reason ? reason : "?", channels, bits, rate,
             (unsigned)sad.asad, (unsigned)sad.bitrate, fd, rc);
    return rc;
}

/* ── dio::CQNXSoundIF::createMetadata ───────────────────────────────────────
 *
 * The SAD (speaker-allocation) header that rides beside the PCM on MOST is built here and
 * pushed to the driver with DCMD_PCM_SET_SAD_METADATA.  deva logs it as
 * "convert_sad_header_to_csd: ... asad=0x%x ... sample_width=0x%x".
 *
 * We widen the ASBD to 6 or 8 channels, but stock's call still carries stereo, so
 * the header would announce asad=0xc0 -- two active channels -- while 6/8 slots are
 * actually formed.  Internal multichannel announces asad=0xfc (6ch) / 0xff (8ch) at 24-bit.
 *
 * The function documents its own arguments in its log string:
 *     "[%s]<AUDIO>nChannels: %u, nBitsPerChannel: %u, nSampleRate: %u"
 * so a2/a3/a4 are channels, bits, rate.  Both template instantiations are exported weak, and
 * libairplay reaches them through its PLT, which is the same seam SessionSetup uses. */
typedef int (*spa_create_meta_t)(void *, uint32_t, uint32_t, uint32_t, int, int);
typedef int (*spa_create_meta3_t)(void *, uint32_t, uint32_t, uint32_t);

static void spa_adjust_create_metadata(const char *which, uint32_t *channels,
                                       uint32_t *bits, uint32_t rate)
{
    unsigned want = spa_audio_requested_output_channels();
    uint32_t inCh = *channels, inBits = *bits;
    uint32_t forcedCh = inCh, forcedBits = inBits;

    /* Params widening is limited to the tracked 48-kHz media sink. A global
     * AUDIO_SPATIAL flag is not evidence that a 44.1-kHz AAC or mono voice/nav
     * device became multichannel. Its SAD must keep the actual stock geometry.
     * Note: a cold-bootstrapped buffered handle stores sourceChannels=6/8 until
     * stock type-100 reclaims params; allow stereo inCh==2 during detached or
     * SPA_PCM_RECLAIM_OPEN so stock never downgrades live 6ch/8ch SAD to 0xc0. */
    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (rate != SPA_SR || !spa_pcm_sink.handle ||
        spa_pcm_sink.paramsState != SPA_PCM_PARAMS_READY ||
        !spa_pcm_sink.expandedParams || spa_pcm_sink.outputChannels != want ||
        !(spa_pcm_sink.sourceChannels == inCh ||
          ((spa_pcm_sink.detached ||
            spa_pcm_sink.reclaimStage == SPA_PCM_RECLAIM_OPEN) &&
           inCh == 2u)))
        want = 0;
    pthread_mutex_unlock(&spa_pcm_sink.lock);

    if (want) {
        forcedCh   = want;
        forcedBits = 24u;
    }
    if (forcedCh != inCh || forcedBits != inBits)
        LOG_WARN(LOG_MODULE,
                 "createMetadata(%s): announcing %uch/%ubit instead of %uch/%ubit "
                 "at %u Hz -- the SAD header is what the MOST side reads",
                 which, (unsigned)forcedCh, (unsigned)forcedBits,
                 (unsigned)inCh, (unsigned)inBits, (unsigned)rate);
    else
        LOG_INFO(LOG_MODULE, "createMetadata(%s): %uch/%ubit/%uHz unchanged",
                 which, (unsigned)inCh, (unsigned)inBits, (unsigned)rate);
    *channels = forcedCh;
    *bits = forcedBits;
}

static int spa_create_metadata_common(spa_create_meta_t real, const char *which,
                                      void *self, uint32_t channels, uint32_t bits,
                                      uint32_t rate, int encryption, int codec)
{
    spa_adjust_create_metadata(which, &channels, &bits, rate);
    return real(self, channels, bits, rate, encryption, codec);
}

static int spa_create_metadata3_common(spa_create_meta3_t real, const char *which,
                                       void *self, uint32_t channels, uint32_t bits,
                                       uint32_t rate)
{
    spa_adjust_create_metadata(which, &channels, &bits, rate);
    return real(self, channels, bits, rate);
}

#define SPA_CREATE_META_SYM_ST \
    "_ZN3dio11CQNXSoundIFINS_18SingleThreadPolicyEE14createMetadataEjjjNS_15en_encryption_tENS_10en_codec_tE"
#define SPA_CREATE_META_SYM_OL \
    "_ZN3dio11CQNXSoundIFINS_16ObjectLockPolicyILNS_6CMutex10en_mutex_tE2ELNS_14en_lock_type_tE0EEEE14createMetadataEjjjNS_15en_encryption_tENS_10en_codec_tE"
#define SPA_CREATE_META3_SYM_ST \
    "_ZN3dio11CQNXSoundIFINS_18SingleThreadPolicyEE14createMetadataEjjj"
#define SPA_CREATE_META3_SYM_OL \
    "_ZN3dio11CQNXSoundIFINS_16ObjectLockPolicyILNS_6CMutex10en_mutex_tE2ELNS_14en_lock_type_tE0EEEE14createMetadataEjjj"

HOOK_EXPORT int _ZN3dio11CQNXSoundIFINS_18SingleThreadPolicyEE14createMetadataEjjjNS_15en_encryption_tENS_10en_codec_tE(
        void *self, uint32_t ch, uint32_t bits, uint32_t rate, int enc, int codec)
{
    static spa_create_meta_t real;
    if (!real) real = (spa_create_meta_t)dlsym(RTLD_NEXT, SPA_CREATE_META_SYM_ST);
    if (!real) return 0;
    return spa_create_metadata_common(real, "single", self, ch, bits, rate, enc, codec);
}

HOOK_EXPORT int _ZN3dio11CQNXSoundIFINS_16ObjectLockPolicyILNS_6CMutex10en_mutex_tE2ELNS_14en_lock_type_tE0EEEE14createMetadataEjjjNS_15en_encryption_tENS_10en_codec_tE(
        void *self, uint32_t ch, uint32_t bits, uint32_t rate, int enc, int codec)
{
    static spa_create_meta_t real;
    if (!real) real = (spa_create_meta_t)dlsym(RTLD_NEXT, SPA_CREATE_META_SYM_OL);
    if (!real) return 0;
    return spa_create_metadata_common(real, "locked", self, ch, bits, rate, enc, codec);
}

/* CN K1004 / P1404 libairplay.so exports the 3-argument createMetadata ABI. */
HOOK_EXPORT int _ZN3dio11CQNXSoundIFINS_18SingleThreadPolicyEE14createMetadataEjjj(
        void *self, uint32_t ch, uint32_t bits, uint32_t rate)
{
    static spa_create_meta3_t real;
    if (!real) real = (spa_create_meta3_t)dlsym(RTLD_NEXT, SPA_CREATE_META3_SYM_ST);
    if (!real) return 0;
    return spa_create_metadata3_common(real, "single3", self, ch, bits, rate);
}

HOOK_EXPORT int _ZN3dio11CQNXSoundIFINS_16ObjectLockPolicyILNS_6CMutex10en_mutex_tE2ELNS_14en_lock_type_tE0EEEE14createMetadataEjjj(
        void *self, uint32_t ch, uint32_t bits, uint32_t rate)
{
    static spa_create_meta3_t real;
    if (!real) real = (spa_create_meta3_t)dlsym(RTLD_NEXT, SPA_CREATE_META3_SYM_OL);
    if (!real) return 0;
    return spa_create_metadata3_common(real, "locked3", self, ch, bits, rate);
}

static void spa_pcm_sink_reset_stock_counters_locked(void)
{
    spa_pcm_sink.writes = 0;
    spa_pcm_sink.setupCalls = 0;
#if ENABLE_STATE_TRACE
    spa_pcm_sink.firstSuccessfulWriteTraced = 0;
    spa_pcm_sink.detachedRingWaitReported = 0;
    spa_pcm_sink.detachedRingWaits = 0;
    spa_pcm_sink.tracedDeviceUnderruns = 0;
#endif
    spa_pcm_sink.bufferedWrites = 0;
    spa_pcm_sink.underrunFrames = 0;
    spa_pcm_sink.shortRingFallbacks = 0;
    spa_pcm_sink.avoidedSilenceFrames = 0;
    spa_pcm_sink.lastShortRingFrames = 0;
    spa_pcm_sink.bufferedSilencePeriods = 0;
    spa_pcm_sink.bufferedSilenceFrames = 0;
    spa_pcm_sink.shortWrites = 0;
    spa_pcm_sink.zeroWrites = 0;
    spa_pcm_sink.lastWriteResult = 0;
    spa_pcm_sink.oddSizeWrites = 0;
    spa_pcm_sink.lastOddSize = 0;
    spa_pcm_sink.deviceStatus = -1;
    spa_pcm_sink.deviceUnderruns = 0;
}

/* A buffered stream can be the first and only media stream after connection.
 * Stock 210 then never constructs CQNXSoundIF, so the old bridge had decoded
 * PCM but no QSA handle.  Open the same named sink from the already-existing
 * APAP receiver thread after the 400-ms prime cushion is ready.  ioLock makes
 * this atomic with a concurrent stock open; if type 100 arrives later its
 * normal open interposer reclaims this exact handle without a second device
 * open or a second ring consumer. */
static int spa_pcm_sink_bootstrap_buffered(void)
{
    static spa_snd_open_name_t realOpen;
    static spa_snd_disable_t realDisable;
    static spa_snd_params_t realParams;
    static spa_snd_prepare_t realPrepare;
    static spa_snd_setup_t realSetup;
    static spa_snd_close_t realClose;
    snd_pcm_channel_params_t params;
    snd_pcm_channel_setup_t setup;
    snd_pcm_t *handle = 0;
    int32_t *scratch = 0;
    const char *stage = "resolve";
    uint64_t nowNs, attempt, failures = 0;
    unsigned channels;
    size_t bytes, pending;
    int result = -1;
    int writeFd = -1;

    channels = spa_buffered_pcm_channels();
    if (!channels || channels > SPA_103_RENDER_MAX_CHANNELS) return 0;
    /* Pre-request the media route and pre-open QSA as soon as the first playing
     * period is decoded during the 400-ms prime window, rather than waiting
     * until after the prime completes.  With SND_PCM_START_FULL, QSA does not
     * start DMA until the first periods are written after prime, while MMI/J525
     * switches and unmutes the media route in parallel with priming so the
     * first ~1 second of the track is not swallowed. */
    pending = spa_buffered_pcm_playing_fill(channels);
    nowNs = spa_monotonic_ns();
    spa_pcm_sink_check_speech_preempt(pending, nowNs);
    if (pending < SPA_PCM_SINK_PERIOD_FRAMES) return 0;
    bytes = (size_t)SPA_PCM_SINK_PERIOD_FRAMES * channels * sizeof(int32_t);

    spa_pcm_io_lock();
    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (!spa_media_route_buffered_ready(&spa_pcm_sink.route, pending,
                                         SPA_PCM_SINK_PERIOD_FRAMES, nowNs)) {
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        spa_pcm_io_unlock();
        return 0;
    }
    if (spa_pcm_sink.handle) {
        int reacquireRoute = spa_pcm_sink.detached && !spa_pcm_sink.route.hook_owned;
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        if (reacquireRoute)
            (void)spa_pcm_sink_request_hook_media_route("detached_buffered",
                                                        "priming_reacquire");
        spa_pcm_io_unlock();
        return 1;
    }
    if (nowNs && spa_pcm_sink.coldOpenRetryAfterNs &&
        nowNs < spa_pcm_sink.coldOpenRetryAfterNs) {
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        spa_pcm_io_unlock();
        return 0;
    }
    attempt = ++spa_pcm_sink.coldOpenAttempts;
    spa_pcm_sink.coldOpenRetryAfterNs =
        nowNs ? nowNs + UINT64_C(1000000000) : 0;
    pthread_mutex_unlock(&spa_pcm_sink.lock);

    /* QSA only transports PCM.  Stock AudioStreamPrepare first declares
     * kAudioTypeMedia through dio_manager so HMI/DSI route DIO media to the
     * active output.  A hook-owned type-103 stream otherwise skips that layer
     * completely, which the vehicle A/B exposed as successful silent writes. */
    stage = "media-route";
    if (!spa_pcm_sink_request_hook_media_route("cold_buffered",
                                               "cold_bootstrap")) {
        result = -1;
        goto fail;
    }

    if (!realOpen)
        realOpen = (spa_snd_open_name_t)dlsym(RTLD_NEXT, "snd_pcm_open_name");
    if (!realDisable)
        realDisable = (spa_snd_disable_t)dlsym(RTLD_NEXT,
                                               "snd_pcm_plugin_set_disable");
    if (!realParams)
        realParams = (spa_snd_params_t)dlsym(RTLD_NEXT,
                                             "snd_pcm_plugin_params");
    if (!realPrepare)
        realPrepare = (spa_snd_prepare_t)dlsym(RTLD_NEXT,
                                               "snd_pcm_plugin_prepare");
    if (!realSetup)
        realSetup = (spa_snd_setup_t)dlsym(RTLD_NEXT,
                                           "snd_pcm_plugin_setup");
    if (!realClose)
        realClose = (spa_snd_close_t)dlsym(RTLD_NEXT, "snd_pcm_close");
    if (!realOpen || !realDisable || !realParams || !realPrepare ||
        !realSetup || !realClose)
        goto fail;

    stage = "open";
    result = realOpen(&handle, (char *)SPA_PCM_SINK_NAME,
                      SND_PCM_OPEN_PLAYBACK);
    if (result != 0 || !handle) goto fail;

    /* MMAP must be disabled before params on this exact QSA stack; the same
     * ordering is vehicle-proven by qsa_play and RetroArch. */
    (void)realDisable(handle, PLUGIN_DISABLE_MMAP);
    stage = "device-width";
    if (!spa_sink_device_supports_voices(handle, channels)) {
        result = -1;
        goto fail;
    }

    memset(&params, 0, sizeof(params));
    params.channel = SND_PCM_CHANNEL_PLAYBACK;
    params.mode = SND_PCM_MODE_BLOCK;
    /* START_FULL lets all eight requested periods prefill before the device
     * timer consumes slot 1.  The decoded ring is already much deeper than
     * those eight periods when this cold bootstrap is attempted. */
    params.start_mode = SND_PCM_START_FULL;
    params.stop_mode = SND_PCM_STOP_STOP;
    params.format.interleave = 1;
    params.format.format = SND_PCM_SFMT_S32_LE;
    params.format.rate = SPA_SR;
    params.format.voices = (int32_t)channels;
    params.buf.block.frag_size = (int32_t)bytes;
    params.buf.block.frags_min = 1;
    params.buf.block.frags_max = SPA_PCM_SINK_MIN_FRAGS;

    stage = "params";
    result = realParams(handle, &params);
    if (result != 0) goto fail;
    /* Set MOST SAD metadata before prepare so deva's session_csd_setup_playback
     * emits the true channel count (asad=0xff for 8ch / 0xfc for 6ch, bitrate)
     * instead of falling back to its 6ch default asad=0xfc / bitrate=0 (#189). */
    (void)spa_pcm_set_sad_metadata(handle, channels, 24u, SPA_SR, "cold_buffered");
    stage = "prepare";
    result = realPrepare(handle, SND_PCM_CHANNEL_PLAYBACK);
    if (result != 0) goto fail;

    memset(&setup, 0, sizeof(setup));
    setup.channel = SND_PCM_CHANNEL_PLAYBACK;
    stage = "setup";
    result = realSetup(handle, &setup);
    if (result != 0 || setup.mode != SND_PCM_MODE_BLOCK ||
        setup.format.format != SND_PCM_SFMT_S32_LE ||
        setup.format.rate != SPA_SR ||
        setup.format.voices != (int32_t)channels ||
        setup.buf.block.frag_size != (int32_t)bytes) {
        if (result == 0) result = -1;
        goto fail;
    }

    stage = "scratch";
    scratch = (int32_t *)malloc(SPA_PCM_SINK_MAX_WRITE);
    if (!scratch) {
        result = -1;
        goto fail;
    }

    stage = "nonblock";
    writeFd = spa_pcm_nonblock_fd(handle);
    if (writeFd < 0) { result = -EIO; goto fail; }

    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (spa_pcm_sink.handle) {
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        stage = "lost-race";
        result = -1;
        goto fail;
    }
    free(spa_pcm_sink.scratch);
    spa_pcm_sink.scratch = scratch;
    scratch = 0;
    spa_pcm_sink.scratchBytes = SPA_PCM_SINK_MAX_WRITE;
    spa_pcm_sink.handle = handle;
    spa_pcm_sink.writeFd = writeFd;
    spa_pcm_sink.paramsState = SPA_PCM_PARAMS_READY;
    spa_pcm_sink.sourceFormat = SND_PCM_SFMT_S16_LE;
    spa_pcm_sink.sourceChannels = channels;
    spa_pcm_sink.outputChannels = channels;
    spa_pcm_sink.expandedParams = 1;
    spa_pcm_sink.detached = 1;
    spa_pcm_sink.closeFlushSuppressed = 0;
    spa_pcm_sink.closeFlushChannel = 0;
    spa_pcm_sink.detachedNeedsPrepare = 0;
    spa_pcm_sink.bufferedNeedsDiscard = 0;
    spa_pcm_sink.reclaimStage = SPA_PCM_RECLAIM_NONE;
    spa_pcm_sink_reset_stock_counters_locked();
    spa_pcm_sink.detachedWrites = 0;
    spa_pcm_sink.detachedZeroWrites = 0;
    spa_pcm_sink.detachedRecoveries = 0;
    spa_pcm_sink_reset_detached_clock_locked();
    spa_pcm_sink.suppressedFlushes = 0;
    spa_pcm_sink.reclaimedOpens = 0;
    spa_pcm_sink.skippedReclaimParams = 0;
    spa_pcm_sink.skippedReclaimPrepares = 0;
    spa_pcm_sink.coldOpenRetryAfterNs = 0;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    spa_pcm_io_unlock();

    LOG_WARN(LOG_MODULE,
             "audio sink: cold buffered bootstrap opened %s handle=%p "
             "%uHz/%uch/%u-byte period pending=%u attempt=%llu",
             SPA_PCM_SINK_NAME, handle, (unsigned)SPA_SR, channels,
             (unsigned)bytes, (unsigned)pending,
             (unsigned long long)attempt);
    STATE_TRACE("QSA_OPEN",
                "sink=%s action=cold_buffered result=0 handle=%p mode=0x%x "
                "channels=%u rate=%u fragment=%u frags=%u pending=%u attempt=%llu",
                SPA_PCM_SINK_NAME, handle, (unsigned)SND_PCM_OPEN_PLAYBACK,
                channels, (unsigned)SPA_SR, (unsigned)bytes,
                (unsigned)SPA_PCM_SINK_MIN_FRAGS, (unsigned)pending,
                (unsigned long long)attempt);
    STATE_TRACE("QSA_SETUP",
                "owner=cold_buffered result=0 target_channels=%u rate=%d "
                "target_fragment=%d frags=%d",
                channels, (int)setup.format.rate,
                (int)setup.buf.block.frag_size, (int)setup.buf.block.frags);
    return 1;

fail:
    free(scratch);
    if (handle && realClose) (void)realClose(handle);
    spa_pcm_sink_release_cold_media_route();
    pthread_mutex_lock(&spa_pcm_sink.lock);
    failures = ++spa_pcm_sink.coldOpenFailures;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    spa_pcm_io_unlock();
    if (spa103_trace_milestone(failures))
        STATE_TRACE("QSA_COLD_BOOTSTRAP",
                    "stage=%s result=%d attempt=%llu failures=%llu channels=%u "
                    "pending=%u",
                    stage, result, (unsigned long long)attempt,
                    (unsigned long long)failures, channels, (unsigned)pending);
    LOG_WARN(LOG_MODULE,
             "audio sink: cold buffered bootstrap failed stage=%s result=%d "
             "attempt=%llu; retrying in one second",
             stage, result, (unsigned long long)attempt);
    return 0;
}

HOOK_EXPORT int snd_pcm_open_name(snd_pcm_t **handle, char *name, int mode)
{
    static spa_snd_open_name_t real;
    snd_pcm_t *reclaimedHandle = 0;
    uint64_t detachedWrites = 0, detachedZeroWrites = 0;
    int routeHandoff = 0;
    int sinkPlayback;
    int result;

    if (!real) real = (spa_snd_open_name_t)dlsym(RTLD_NEXT, "snd_pcm_open_name");
    if (!real) return -1;

    sinkPlayback = handle && name && !strcmp(name, SPA_PCM_SINK_NAME) &&
                   (mode & SND_PCM_OPEN_PLAYBACK);
    if (sinkPlayback) {
        int candidate;

        /* Stock creates a new CQNXSoundIF object on foregrounding, but the
         * previous object's QSA handle is still valid and is being clocked by
         * the buffered receiver.  Hand that same pointer to the new object.
         * ioLock makes the ownership change land between complete 768-frame
         * writes, so the ring has exactly one consumer throughout. */
        spa_pcm_io_lock();
        pthread_mutex_lock(&spa_pcm_sink.lock);
        spa_pcm_sink.route.reacquire_after_ns = 0;
        if (spa_pcm_sink.route.hook_owned) {
            /* AudioStreamPrepare queued its own kAudioTypeMedia declaration
             * before reaching snd_pcm_open_name.  Stock now owns the matching
             * torn-down callback, whether the hook acquired the prior route
             * during cold bootstrap or after an earlier type-100 close. */
            spa_pcm_sink.route.hook_owned = 0;
            routeHandoff = 1;
        }
        candidate = spa_pcm_sink.detached && spa_pcm_sink.handle &&
                    spa_pcm_sink.expandedParams &&
                    spa_pcm_sink.paramsState == SPA_PCM_PARAMS_READY;
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        if (candidate && spa_buffered_pcm_active()) {
            pthread_mutex_lock(&spa_pcm_sink.lock);
            if (spa_pcm_sink.detached && spa_pcm_sink.handle &&
                spa_pcm_sink.expandedParams &&
                spa_pcm_sink.paramsState == SPA_PCM_PARAMS_READY) {
                reclaimedHandle = spa_pcm_sink.handle;
                detachedWrites = spa_pcm_sink.detachedWrites;
                detachedZeroWrites = spa_pcm_sink.detachedZeroWrites;
                spa_pcm_sink.detached = 0;
                spa_pcm_sink.reclaimStage = SPA_PCM_RECLAIM_OPEN;
                spa_pcm_sink.reclaimedOpens++;
                spa_pcm_sink_reset_stock_counters_locked();
                *handle = reclaimedHandle;
            }
            pthread_mutex_unlock(&spa_pcm_sink.lock);
        }
        spa_pcm_io_unlock();
        if (routeHandoff)
            STATE_TRACE("AUDIO_ROUTE",
                        "action=handoff from=hook_buffered to=stock result=owned");
        if (reclaimedHandle) {
            LOG_WARN(LOG_MODULE,
                     "audio sink: reclaimed live %s handle=%p for stock type-100 "
                     "without close/open; detachedWrites=%llu zero=%llu",
                     SPA_PCM_SINK_NAME, reclaimedHandle,
                     (unsigned long long)detachedWrites,
                     (unsigned long long)detachedZeroWrites);
            STATE_TRACE("QSA_OPEN",
                        "sink=%s action=reclaim result=0 handle=%p "
                        "detached_writes=%llu detached_zero=%llu",
                        SPA_PCM_SINK_NAME, reclaimedHandle,
                        (unsigned long long)detachedWrites,
                        (unsigned long long)detachedZeroWrites);
            return 0;
        }
        spa_pcm_sink_close_detached("stock type-100 reopened");
    }
    result = real(handle, name, mode);
    if (result == 0 && handle && *handle && sinkPlayback) {
        pthread_mutex_lock(&spa_pcm_sink.lock);
        spa_pcm_sink.handle = *handle;
        spa_pcm_sink.paramsState = SPA_PCM_PARAMS_UNKNOWN;
        spa_pcm_sink.sourceChannels = 0;
        spa_pcm_sink.outputChannels = 0;
        spa_pcm_sink.expandedParams = 0;
        spa_pcm_sink.detached = 0;
        spa_pcm_sink.closeFlushSuppressed = 0;
        spa_pcm_sink.closeFlushChannel = 0;
        spa_pcm_sink.detachedNeedsPrepare = 0;
        spa_pcm_sink.bufferedNeedsDiscard = 0;
        spa_pcm_sink.reclaimStage = SPA_PCM_RECLAIM_NONE;
        spa_pcm_sink_reset_stock_counters_locked();
        spa_pcm_sink.detachedWrites = 0;
        spa_pcm_sink.detachedZeroWrites = 0;
        spa_pcm_sink.detachedRecoveries = 0;
        spa_pcm_sink_reset_detached_clock_locked();
        spa_pcm_sink.suppressedFlushes = 0;
        spa_pcm_sink.reclaimedOpens = 0;
        spa_pcm_sink.skippedReclaimParams = 0;
        spa_pcm_sink.skippedReclaimPrepares = 0;
        spa_pcm_sink.coldOpenAttempts = 0;
        spa_pcm_sink.coldOpenFailures = 0;
        spa_pcm_sink.coldOpenRetryAfterNs = 0;
        spa_pcm_sink.route.reacquire_after_ns = 0;
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        LOG_INFO(LOG_MODULE, "audio sink: captured %s playback handle=%p",
                 SPA_PCM_SINK_NAME, *handle);
    } else if (result == 0 && handle && *handle && name &&
               (mode & SND_PCM_OPEN_PLAYBACK)) {
        if (!strcmp(name, "ann3_dio_ann")) {
            pthread_mutex_lock(&spa_pcm_sink.lock);
            spa_pcm_sink.ann3Handle = *handle;
            pthread_mutex_unlock(&spa_pcm_sink.lock);
            LOG_INFO(LOG_MODULE,
                     "audio sink: captured ann3_dio_ann playback handle=%p (voiceGainQ13=%u)",
                     *handle, (unsigned)spa_audio_config()->voiceGainQ13);
        } else if (!strcmp(name, "ann4_dio_voice")) {
            pthread_mutex_lock(&spa_pcm_sink.lock);
            spa_pcm_sink.ann4Handle = *handle;
            pthread_mutex_unlock(&spa_pcm_sink.lock);
            LOG_INFO(LOG_MODULE,
                     "audio sink: captured ann4_dio_voice playback handle=%p (voiceGainQ13=%u)",
                     *handle, (unsigned)spa_audio_config()->voiceGainQ13);
        } else if (!strcmp(name, "tel2_dio_phone")) {
            pthread_mutex_lock(&spa_pcm_sink.lock);
            spa_pcm_sink.tel2Handle = *handle;
            pthread_mutex_unlock(&spa_pcm_sink.lock);
            LOG_WARN(LOG_MODULE,
                     "audio phone: opened tel2_dio_phone handle=%p mode=0x%x",
                     *handle, (unsigned)mode);
        }
    } else if (result == 0 && handle && *handle && name &&
               (mode & SND_PCM_OPEN_CAPTURE) && !strcmp(name, "mic2_dio")) {
        uint64_t now = spa_monotonic_ns();
        uint64_t sincePrepareMs = 0;
        int32_t prepType = 0;
        pthread_mutex_lock(&spa_pcm_sink.lock);
        spa_pcm_sink.mic2Handle = *handle;
        spa_pcm_sink.mic2OpenNs = now;
        spa_pcm_sink.mic2Reads = 0;
        spa_pcm_sink.mic2ZeroReads = 0;
        spa_pcm_sink.mic2FirstReadLogged = 0;
        spa_pcm_sink.mic2FirstNonZeroLogged = 0;
        if (spa_pcm_sink.nonMediaPrepareStartNs &&
            now >= spa_pcm_sink.nonMediaPrepareStartNs) {
            sincePrepareMs =
                (now - spa_pcm_sink.nonMediaPrepareStartNs) / UINT64_C(1000000);
            prepType = spa_pcm_sink.nonMediaPrepareType;
        }
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        LOG_WARN(LOG_MODULE,
                 "audio capture: opened mic2_dio handle=%p mode=0x%x "
                 "audio_type=%d micGainQ13=%u since_prepare_ms=%llu",
                 *handle, (unsigned)mode, (int)prepType,
                 (unsigned)spa_audio_config()->micGainQ13,
                 (unsigned long long)sincePrepareMs);
        (void)sincePrepareMs;
        (void)prepType;
    }
    if (sinkPlayback)
        STATE_TRACE("QSA_OPEN",
                    "sink=%s action=real result=%d handle_valid=%d handle=%p mode=0x%x",
                    SPA_PCM_SINK_NAME, result,
                    result == 0 && handle && *handle ? 1 : 0,
                    handle ? *handle : (snd_pcm_t *)0, (unsigned)mode);
    return result;
}

/* Ask the DEVICE what it can do, not the plugin layer.
 *
 * snd_pcm_plugin_setup reflects the CLIENT's geometry back: measured in the QNX
 * harness (tools/qsa-emu), a stereo-only mpl5_dio_ent accepted a six-voice
 * plugin_params AND reported "6 voices, frag 9216" from plugin_setup, because
 * QSA had quietly inserted a channel conversion.  Both guards below used to rest
 * on that readback, so a unit whose deva patch had not taken effect would report
 * perfect health -- zero underruns, right rate, right fragment -- while a hidden
 * downmix ran underneath.
 *
 * snd_pcm_channel_info reports the hardware's own limits.  In the same harness it
 * said voices 2..2 against the stock driver and 2..6 against the patched one,
 * which is exactly the distinction that was missing. */
static int spa_sink_device_supports_voices(snd_pcm_t *handle, unsigned voices)
{
    static int (*real_info)(snd_pcm_t *, snd_pcm_channel_info_t *);
    snd_pcm_channel_info_t info;

    if (!real_info)
        real_info = (int (*)(snd_pcm_t *, snd_pcm_channel_info_t *))
                    dlsym(RTLD_NEXT, "snd_pcm_channel_info");
    /* Unavailable: say yes rather than silently disabling Spatial on a build
     * where the symbol cannot be resolved. */
    if (!real_info) return 1;

    memset(&info, 0, sizeof(info));
    info.channel = SND_PCM_CHANNEL_PLAYBACK;
    if (real_info(handle, &info) != 0) return 1;

    LOG_INFO(LOG_MODULE,
             "audio sink: device reports voices %d..%d, rate %d..%d, frag %d..%d, formats %#x",
             (int)info.min_voices, (int)info.max_voices,
             (int)info.min_rate, (int)info.max_rate,
             (int)info.min_fragment_size, (int)info.max_fragment_size,
             (unsigned)info.formats);

    if (info.max_voices > 0 && info.max_voices < (int)voices) {
        LOG_ERROR(LOG_MODULE,
                  "audio sink: device tops out at %d voices, %u requested -- the deva "
                  "patch is not in effect; refusing to expand (plugin_setup would "
                  "have claimed success)",
                  (int)info.max_voices, voices);
        return 0;
    }
    return 1;
}

/* ioLock is held for the whole params/readback transaction. A failed rollback
 * does not publish stock geometry; the outer wrapper leaves writes disabled. */
static int spa_pcm_stock_params(spa_snd_params_t real, snd_pcm_t *handle,
                                 snd_pcm_channel_params_t *params)
{
    int result = real(handle, params);
    if (!result) {
        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (handle == spa_pcm_sink.handle) spa_pcm_sink.expandedParams = 0;
        pthread_mutex_unlock(&spa_pcm_sink.lock);
    }
    return result;
}

static int spa_pcm_configure_locked(spa_snd_params_t real, snd_pcm_t *handle,
                                     snd_pcm_channel_params_t *params)
{
    snd_pcm_channel_params_t adjusted;
    unsigned outputChannels, existingOutputChannels = 0;
    size_t sourceFrameBytes, outputFrameBytes;
    int isSink, reclaimOpen = 0, result, renegotiated;

    outputChannels = spa_audio_requested_output_channels();
    pthread_mutex_lock(&spa_pcm_sink.lock);
    isSink = handle && handle == spa_pcm_sink.handle;
    if (isSink) {
        reclaimOpen = spa_pcm_sink.reclaimStage == SPA_PCM_RECLAIM_OPEN &&
                      spa_pcm_sink.expandedParams;
        existingOutputChannels = spa_pcm_sink.outputChannels;
    }
    pthread_mutex_unlock(&spa_pcm_sink.lock);

    /* A reclaimed handle is already configured to this physical PCM6 geometry.
     * Reapplying plugin_params tears down the QSA queue even when every value is
     * identical.  Validate every stock-facing field whose type is known here,
     * update only the logical source geometry used by our write translation,
     * and let the following real plugin_setup report the live device state. */
    if (reclaimOpen) {
        int compatible = params && outputChannels &&
                         outputChannels == existingOutputChannels &&
                         params->channel == SND_PCM_CHANNEL_PLAYBACK &&
                         params->mode == SND_PCM_MODE_BLOCK &&
                         params->format.format == SND_PCM_SFMT_S16_LE &&
                         params->format.rate == SPA_SR &&
                         params->format.voices >= 1 &&
                         params->format.voices <= SPA_PCM_5_1_2_CHANNELS;

        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (compatible && handle == spa_pcm_sink.handle &&
            spa_pcm_sink.reclaimStage == SPA_PCM_RECLAIM_OPEN &&
            spa_pcm_sink.expandedParams &&
            spa_pcm_sink.outputChannels == outputChannels) {
            spa_pcm_sink.sourceFormat = params->format.format;
            spa_pcm_sink.sourceChannels = (unsigned)params->format.voices;
            spa_pcm_sink.reclaimStage = SPA_PCM_RECLAIM_PARAMS;
            spa_pcm_sink.skippedReclaimParams++;
            params->why_failed = 0;
        } else {
            compatible = 0;
            if (handle == spa_pcm_sink.handle) {
                spa_pcm_sink.reclaimStage = SPA_PCM_RECLAIM_NONE;
            }
        }
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        if (compatible) {
            LOG_WARN(LOG_MODULE,
                     "audio sink: reclaimed params kept live handle=%p "
                     "source=%dch target=%uch rate=%d format=%d frag=%d",
                     handle, (int)params->format.voices, outputChannels,
                     (int)params->format.rate, params->format.format,
                     (int)params->buf.block.frag_size);
            STATE_TRACE("QSA_PARAMS",
                        "action=reclaim result=0 source_channels=%d target_channels=%u "
                        "rate=%d format=%d fragment=%d",
                        (int)params->format.voices, outputChannels,
                        (int)params->format.rate, params->format.format,
                        (int)params->buf.block.frag_size);
            return 0;
        }
        LOG_WARN(LOG_MODULE,
                 "audio sink: reclaimed handle geometry changed; applying real params");
    }
    if (!isSink || !params || !outputChannels ||
        params->channel != SND_PCM_CHANNEL_PLAYBACK ||
        params->mode != SND_PCM_MODE_BLOCK ||
        params->format.format != SND_PCM_SFMT_S16_LE ||
        params->format.rate != SPA_SR ||
        params->format.voices < 1 || params->format.voices > SPA_PCM_5_1_2_CHANNELS)
        return spa_pcm_stock_params(real, handle, params);

    /* Before touching anything, confirm the hardware really has the voices.  A
     * plugin-level "yes" is not evidence. */
    if (!spa_sink_device_supports_voices(handle, outputChannels)) {
        STATE_TRACE("QSA_PARAMS",
                    "action=device_width_reject requested_target_channels=%u",
                    outputChannels);
        return spa_pcm_stock_params(real, handle, params);
    }

    if (!spa_pcm_reserve_scratch()) return -ENOMEM;
    adjusted = *params;
    adjusted.format.format = SND_PCM_SFMT_S32_LE;
    adjusted.format.voices = (int32_t)outputChannels;
    sourceFrameBytes = (size_t)params->format.voices * sizeof(int16_t);
    outputFrameBytes = (size_t)outputChannels * sizeof(int32_t);
    if (adjusted.mode == SND_PCM_MODE_BLOCK && adjusted.buf.block.frag_size > 0) {
        size_t fragmentBytes = (size_t)adjusted.buf.block.frag_size;
        if (fragmentBytes % sourceFrameBytes != 0 ||
            fragmentBytes / sourceFrameBytes > SPA_PCM_SINK_MAX_WRITE / outputFrameBytes) {
            LOG_ERROR(LOG_MODULE,
                      "audio sink: fragment size %u is not safe for %u->%u channels; "
                      "leaving stock params",
                      (unsigned)fragmentBytes, (unsigned)params->format.voices,
                      outputChannels);
            return spa_pcm_stock_params(real, handle, params);
        }
        adjusted.buf.block.frag_size =
            (int32_t)((fragmentBytes / sourceFrameBytes) * outputFrameBytes);
        /* Widening the fragment without touching the fragment COUNT leaves the
         * ring as deep as stock sized it for a fragment a third this size.  The
         * RetroArch QNX driver, tuned on this exact head unit, records that the
         * device needs at least eight fragments or the CSD session start/stops
         * around render jitter -- audible as a periodic tick rather than a
         * dropout.  deva's caps allow ten of the widened fragment
         * (max_buffer 0x2D000 = 10 * 0x4800), so ask for eight when stock asked
         * for fewer; never reduce a deeper request. */
        if (adjusted.buf.block.frags_max < SPA_PCM_SINK_MIN_FRAGS)
            adjusted.buf.block.frags_max = SPA_PCM_SINK_MIN_FRAGS;
        if (adjusted.buf.block.frags_min > adjusted.buf.block.frags_max)
            adjusted.buf.block.frags_min = adjusted.buf.block.frags_max;
    }
    result = real(handle, &adjusted);
    /* Never let our widening be the reason CarPlay ends up with no audio at all.
     * If the device refuses the expanded geometry -- the eight-fragment floor is
     * a new way that can happen -- hand it back exactly what stock asked for and
     * carry on in stereo. */
    if (result != 0) {
        LOG_ERROR(LOG_MODULE,
                  "audio sink: expanded params rejected (why=%#x); reopening stock %dch",
                  (unsigned)adjusted.why_failed, (int)params->format.voices);
        result = spa_pcm_stock_params(real, handle, params);
        STATE_TRACE("QSA_PARAMS",
                    "action=expanded_reject_fallback result=%d source_channels=%d "
                    "target_channels=%u rate=%d why=0x%x",
                    result, (int)params->format.voices, outputChannels,
                    (int)params->format.rate, (unsigned)adjusted.why_failed);
        return result;
    }

    /* This exact QSA plugin build writes its negotiated values back into params,
     * although the public QNX contract calls these fields write-only.  Use that
     * observed behavior as an early, pre-sample guard and confirm it again from
     * the authoritative setup readback below. */
    renegotiated = adjusted.format.format != SND_PCM_SFMT_S32_LE ||
                   adjusted.format.rate != params->format.rate ||
                   adjusted.format.voices != (int32_t)outputChannels;
    /* mpl5's hardware timer consumes one fragment every fixed 16 ms.  The bad
     * caps-only deva returned 3072 client bytes = 256 S16/6ch frames per tick,
     * hence 16 kframes/s and exactly 3x-slow playback.  The dynamic deva patch
     * raises the internal S32 fragment to 0x4800 (18432 bytes = 768 S32/6ch
     * frames, exactly 16 ms at 48 kHz), which we configure directly as S32_LE
     * so QSA bypasses its S16->S32 software conversion loop and preserves full
     * 24-bit precision.  The caller's original 480-frame request is not the
     * clock contract: setup translates the negotiated 768-frame period back to
     * a 3072-byte stereo-facing S16 fragment. */
    if (!renegotiated && adjusted.mode == SND_PCM_MODE_BLOCK &&
        adjusted.buf.block.frag_size > 0 && params->buf.block.frag_size > 0) {
        size_t gotFrames = (size_t)adjusted.buf.block.frag_size / outputFrameBytes;
        if ((size_t)adjusted.buf.block.frag_size % outputFrameBytes != 0 ||
            gotFrames != SPA_PCM_SINK_PERIOD_FRAMES) {
            LOG_ERROR(LOG_MODULE,
                      "audio sink: device fragment carries %u frames, expected %u per %u ms "
                      "(%d bytes at %uch); expansion abandoned",
                      (unsigned)gotFrames, (unsigned)SPA_PCM_SINK_PERIOD_FRAMES,
                      (unsigned)SPA_PCM_SINK_PERIOD_MS,
                      (int)adjusted.buf.block.frag_size, outputChannels);
            renegotiated = 1;
        }
    }
    if (result == 0 && renegotiated) {
        LOG_ERROR(LOG_MODULE,
                  "audio sink: QSA renegotiated rate %d->%d voices %d->%d frag %d->%d; "
                  "expansion abandoned, reopening stock %dch",
                  (int)params->format.rate, (int)adjusted.format.rate,
                  (int)outputChannels, (int)adjusted.format.voices,
                  (int)params->buf.block.frag_size, (int)adjusted.buf.block.frag_size,
                  (int)params->format.voices);
        result = spa_pcm_stock_params(real, handle, params);
        STATE_TRACE("QSA_PARAMS",
                    "action=renegotiated_fallback result=%d source_channels=%d "
                    "target_channels=%u actual_channels=%d actual_rate=%d",
                    result, (int)params->format.voices, outputChannels,
                    (int)adjusted.format.voices, (int)adjusted.format.rate);
        return result;
    }

    {
        int writeFd = spa_pcm_nonblock_fd(handle);
        if (writeFd < 0) result = -EIO;
        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (handle == spa_pcm_sink.handle) spa_pcm_sink.writeFd = writeFd;
        pthread_mutex_unlock(&spa_pcm_sink.lock);
    }
    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (handle == spa_pcm_sink.handle) {
        spa_pcm_sink.sourceFormat = params->format.format;
        spa_pcm_sink.sourceChannels = (unsigned)params->format.voices;
        spa_pcm_sink.outputChannels = outputChannels;
        /* Geometry is expanded even if the nonblocking setup failed. Never
         * pass raw stereo through on an erroneous subsequent write. */
        spa_pcm_sink.expandedParams = 1;
    }
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (result != 0) params->why_failed = adjusted.why_failed;
    LOG_INFO(LOG_MODULE,
             "audio sink: params source=%uch target=%uch rate=%d->%d format=%d->%d "
             "frag=%d->%d frags=%d..%d result=%d why=%#x",
             (unsigned)params->format.voices, outputChannels,
             (int)params->format.rate, (int)adjusted.format.rate,
             params->format.format, adjusted.format.format,
             (int)params->buf.block.frag_size, (int)adjusted.buf.block.frag_size,
             (int)adjusted.buf.block.frags_min, (int)adjusted.buf.block.frags_max,
             result, (unsigned)adjusted.why_failed);
    STATE_TRACE("QSA_PARAMS",
                "action=expanded result=%d source_channels=%d target_channels=%u "
                "source_rate=%d target_rate=%d format=%d target_format=%d "
                "source_fragment=%d target_fragment=%d frags_min=%d frags_max=%d why=0x%x",
                result, (int)params->format.voices, outputChannels,
                (int)params->format.rate, (int)adjusted.format.rate,
                params->format.format, adjusted.format.format,
                (int)params->buf.block.frag_size,
                (int)adjusted.buf.block.frag_size,
                (int)adjusted.buf.block.frags_min,
                (int)adjusted.buf.block.frags_max,
                (unsigned)adjusted.why_failed);
    return result;
}

HOOK_EXPORT int snd_pcm_plugin_params(snd_pcm_t *handle, snd_pcm_channel_params_t *params)
{
    static spa_snd_params_t real;
    static spa_snd_setup_t readback;
    snd_pcm_channel_params_t requested;
    snd_pcm_channel_setup_t actual;
    int result, expanded;
    unsigned channels;
    if (!real) real = (spa_snd_params_t)dlsym(RTLD_NEXT, "snd_pcm_plugin_params");
    if (!real) return -EIO;
    if (!spa_pcm_tracked_handle(handle)) {
        if (spa_pcm_capture_handle(handle)) {
            snd_pcm_channel_params_t req;
            snd_pcm_channel_setup_t capSetup;
            int capResult, setupOk = 0;
            memset(&req, 0, sizeof(req));
            if (params) req = *params;
            capResult = real(handle, params);
            if (capResult == 0) {
                if (!readback)
                    readback = (spa_snd_setup_t)dlsym(RTLD_NEXT, "snd_pcm_plugin_setup");
                memset(&capSetup, 0, sizeof(capSetup));
                capSetup.channel = req.channel;
                if (readback && readback(handle, &capSetup) == 0) setupOk = 1;
            }
            LOG_WARN(LOG_MODULE,
                     "audio capture: mic2_dio params handle=%p rate=%d ch=%d fmt=%d "
                     "req_frag=%d frags=%d..%d actual_frag=%d result=%d",
                     handle, (int)req.format.rate, (int)req.format.voices,
                     (int)req.format.format, (int)req.buf.block.frag_size,
                     (int)req.buf.block.frags_min, (int)req.buf.block.frags_max,
                     setupOk ? (int)capSetup.buf.block.frag_size : -1, capResult);
            (void)setupOk;
            return capResult;
        }
        return real(handle, params);
    }

    spa_pcm_io_lock();
    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (handle != spa_pcm_sink.handle) {
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        spa_pcm_io_unlock();
        return -ECANCELED;
    }
    if (spa_pcm_sink.paramsState != SPA_PCM_PARAMS_READY)
        spa_pcm_sink.reclaimStage = SPA_PCM_RECLAIM_NONE;
    spa_pcm_sink.paramsState = SPA_PCM_PARAMS_CONFIGURING;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    memset(&requested, 0, sizeof(requested));
    if (params) requested = *params;
    result = spa_pcm_configure_locked(real, handle, params);
    pthread_mutex_lock(&spa_pcm_sink.lock);
    expanded = spa_pcm_sink.expandedParams;
    channels = expanded ? spa_pcm_sink.outputChannels : (unsigned)requested.format.voices;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    /* QNX explicitly permits readback after successful params. Don't trust a
     * failed rollback or a plugin silently negotiating a different width. */
    if (!result) {
        if (!readback) readback = (spa_snd_setup_t)dlsym(RTLD_NEXT, "snd_pcm_plugin_setup");
        memset(&actual, 0, sizeof(actual));
        actual.channel = requested.channel;
        result = readback && params ? readback(handle, &actual) : -EIO;
        if (!result && (actual.mode != requested.mode ||
            actual.format.format != (expanded ? SND_PCM_SFMT_S32_LE : requested.format.format) ||
            actual.format.rate != requested.format.rate ||
            actual.format.voices != (int32_t)channels ||
            (expanded && actual.buf.block.frag_size !=
                (int32_t)(SPA_PCM_SINK_PERIOD_FRAMES * channels * sizeof(int32_t)))))
            result = -EIO;
    }
    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (handle == spa_pcm_sink.handle)
        spa_pcm_sink.paramsState = result ? SPA_PCM_PARAMS_FAILED : SPA_PCM_PARAMS_READY;
    else result = -ECANCELED;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (result == 0 && expanded) {
        (void)spa_pcm_set_sad_metadata(handle, channels, 24u, SPA_SR,
                                       "expanded_params");
        spa_rt_upmix_start(handle);
    }
    spa_pcm_io_unlock();
    STATE_TRACE("QSA_PARAMS_COMMIT", "result=%d expanded=%d channels=%u writable=%d",
                result, expanded, channels, result == 0);
    return result;
}

HOOK_EXPORT int snd_pcm_plugin_prepare(snd_pcm_t *handle, int channel)
{
    static spa_snd_prepare_t real;
    static int (*realStatus)(snd_pcm_t *, snd_pcm_channel_status_t *);
    snd_pcm_channel_status_t status;
    int reclaimPrepare = 0, detachedRecovery = 0, statusResult = -1, skip = 0;
    int result;

    if (!real)
        real = (spa_snd_prepare_t)dlsym(RTLD_NEXT, "snd_pcm_plugin_prepare");
    if (!real) return -1;
    if (!spa_pcm_tracked_handle(handle)) return real(handle, channel);

    spa_pcm_io_lock();

    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (handle != spa_pcm_sink.handle || spa_pcm_sink.paramsState != SPA_PCM_PARAMS_READY) {
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        spa_pcm_io_unlock();
        return -EIO;
    }
    reclaimPrepare = handle && handle == spa_pcm_sink.handle &&
                     channel == SND_PCM_CHANNEL_PLAYBACK &&
                     spa_pcm_sink.reclaimStage == SPA_PCM_RECLAIM_PARAMS &&
                     spa_pcm_sink.expandedParams;
    detachedRecovery = handle && handle == spa_pcm_sink.handle &&
                       channel == SND_PCM_CHANNEL_PLAYBACK &&
                       spa_pcm_sink.detached && spa_pcm_sink.expandedParams &&
                       spa_pcm_sink.detachedWrites != 0;
    if (detachedRecovery) spa_pcm_sink.detachedRecoveries++;
    pthread_mutex_unlock(&spa_pcm_sink.lock);

    if (detachedRecovery)
        LOG_WARN(LOG_MODULE,
                 "audio sink: QSA requested prepare during detached playback -- "
                 "device underrun recovery=%llu",
                 (unsigned long long)spa_pcm_sink.detachedRecoveries);

    /* An iOS FLUSHBUFFERED can intentionally leave the detached QSA stream in
     * UNDERRUN before type-100 returns.  Reusing the handle is still correct,
     * but skipping prepare in that state only makes the first write return 0
     * and pushes the same prepare into CQNXSoundIF's recovery path.  Skip only
     * when the device itself says it is still running. */
    memset(&status, 0, sizeof(status));
    status.channel = channel;
    if (reclaimPrepare) {
        if (!realStatus)
            realStatus = (int (*)(snd_pcm_t *, snd_pcm_channel_status_t *))
                         dlsym(RTLD_NEXT, "snd_pcm_plugin_status");
        if (realStatus) statusResult = realStatus(handle, &status);

        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (handle == spa_pcm_sink.handle &&
            spa_pcm_sink.reclaimStage == SPA_PCM_RECLAIM_PARAMS &&
            spa_pcm_sink.expandedParams) {
            spa_pcm_sink.reclaimStage = SPA_PCM_RECLAIM_NONE;
            if (statusResult == 0 && status.status == SND_PCM_STATUS_RUNNING &&
                !spa_pcm_sink.detachedNeedsPrepare) {
                spa_pcm_sink.skippedReclaimPrepares++;
                skip = 1;
            }
        }
        pthread_mutex_unlock(&spa_pcm_sink.lock);
    }

    if (skip) {
        LOG_WARN(LOG_MODULE,
                 "audio sink: reclaimed prepare kept live handle=%p channel=%d",
                 handle, channel);
        spa_pcm_io_unlock();
        return 0;
    }
    if (reclaimPrepare)
        LOG_WARN(LOG_MODULE,
                 "audio sink: reclaimed handle requires real prepare statusResult=%d "
                 "status=%d underruns=%u",
                 statusResult, statusResult == 0 ? status.status : -1,
                 statusResult == 0 ? (unsigned)status.underrun : 0u);
    result = real(handle, channel);
    if (result == 0) {
        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (handle && handle == spa_pcm_sink.handle &&
            channel == SND_PCM_CHANNEL_PLAYBACK) {
            spa_pcm_sink.detachedNeedsPrepare = 0;
            spa_rt_upmix_reset_locked();   /* stock restarted its timeline */
        }
        pthread_mutex_unlock(&spa_pcm_sink.lock);
    }
    spa_pcm_io_unlock();
    return result;
}

static int spa_pcm_setup_locked(snd_pcm_t *handle, snd_pcm_channel_setup_t *setup);

HOOK_EXPORT int snd_pcm_plugin_setup(snd_pcm_t *handle, snd_pcm_channel_setup_t *setup)
{
    static spa_snd_setup_t real;
    int result;
    if (!real) real = (spa_snd_setup_t)dlsym(RTLD_NEXT, "snd_pcm_plugin_setup");
    if (!real) return -EIO;
    /* MU1316 plugin_write's helper at 0xfe70 calls plugin_setup through PLT
     * 0x4190. Native QSA needs actual geometry and must not relock our mutex.
     * This also covers close/flush paths that call that write helper. */
    if (spa_pcm_io_owned_by_caller()) return real(handle, setup);
    if (!spa_pcm_tracked_handle(handle)) return real(handle, setup);
    spa_pcm_io_lock();
    pthread_mutex_lock(&spa_pcm_sink.lock);
    result = handle == spa_pcm_sink.handle &&
             spa_pcm_sink.paramsState == SPA_PCM_PARAMS_READY ? 0 : -EIO;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (!result) result = spa_pcm_setup_locked(handle, setup);
    if (result) {
        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (handle == spa_pcm_sink.handle) spa_pcm_sink.paramsState = SPA_PCM_PARAMS_FAILED;
        pthread_mutex_unlock(&spa_pcm_sink.lock);
    }
    spa_pcm_io_unlock();
    return result;
}

static int spa_pcm_setup_locked(snd_pcm_t *handle, snd_pcm_channel_setup_t *setup)
{
    static spa_snd_setup_t real;
    snd_pcm_channel_setup_t actual;
    unsigned sourceChannels, outputChannels;
    int sourceFormat, translate, result, logSetup;

    if (!real) real = (spa_snd_setup_t)dlsym(RTLD_NEXT, "snd_pcm_plugin_setup");
    if (!real) return -1;
    if (!setup) return real(handle, setup);

    pthread_mutex_lock(&spa_pcm_sink.lock);
    translate = handle && handle == spa_pcm_sink.handle &&
                spa_pcm_sink.expandedParams;
    sourceFormat = spa_pcm_sink.sourceFormat;
    sourceChannels = spa_pcm_sink.sourceChannels;
    outputChannels = spa_pcm_sink.outputChannels;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (!translate || !sourceChannels || !outputChannels)
        return real(handle, setup);

    actual = *setup;
    result = real(handle, &actual);
    if (result != 0) {
        STATE_TRACE("QSA_SETUP", "result=%d source_channels=%u target_channels=%u",
                    result, sourceChannels, outputChannels);
        return result;
    }

    if (actual.mode != SND_PCM_MODE_BLOCK || actual.buf.block.frag_size <= 0) {
        LOG_ERROR(LOG_MODULE,
                  "audio sink: setup rejected mode=%d fragment=%d; expected block mode",
                  (int)actual.mode, (int)actual.buf.block.frag_size);
        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (handle == spa_pcm_sink.handle) spa_pcm_sink.paramsState = SPA_PCM_PARAMS_FAILED;
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        return -1;
    }

    *setup = actual;
    setup->format.format = sourceFormat ? sourceFormat : SND_PCM_SFMT_S16_LE;
    setup->format.voices = (int32_t)sourceChannels;
    {
        size_t actualFrameBytes = outputChannels * sizeof(int32_t);
        size_t stockFrameBytes = sourceChannels * sizeof(int16_t);
        size_t actualFragmentBytes = (size_t)setup->buf.block.frag_size;
        size_t actualFrames;

        if (actualFragmentBytes % actualFrameBytes != 0) {
            LOG_ERROR(LOG_MODULE,
                      "audio sink: QSA setup fragment %u not aligned to %uch; refusing translation",
                      (unsigned)actualFragmentBytes, outputChannels);
            pthread_mutex_lock(&spa_pcm_sink.lock);
            if (handle == spa_pcm_sink.handle) spa_pcm_sink.paramsState = SPA_PCM_PARAMS_FAILED;
            pthread_mutex_unlock(&spa_pcm_sink.lock);
            return -1;
        }
        actualFrames = actualFragmentBytes / actualFrameBytes;
        if (actual.format.format != SND_PCM_SFMT_S32_LE ||
            actual.format.rate != SPA_SR ||
            actual.format.voices != (int32_t)outputChannels ||
            actualFrames != SPA_PCM_SINK_PERIOD_FRAMES) {
            LOG_ERROR(LOG_MODULE,
                      "audio sink: setup rejected actual=%dHz/%dch/%u frames; "
                      "expected %dHz/%uch/%u frames per %u ms",
                      (int)actual.format.rate, (int)actual.format.voices,
                      (unsigned)actualFrames, SPA_SR, outputChannels,
                      (unsigned)SPA_PCM_SINK_PERIOD_FRAMES,
                      (unsigned)SPA_PCM_SINK_PERIOD_MS);
            pthread_mutex_lock(&spa_pcm_sink.lock);
            if (handle == spa_pcm_sink.handle) spa_pcm_sink.paramsState = SPA_PCM_PARAMS_FAILED;
            pthread_mutex_unlock(&spa_pcm_sink.lock);
            return -1;
        }
        setup->buf.block.frag_size =
            (int32_t)((actualFragmentBytes / actualFrameBytes) * stockFrameBytes);
        setup->buf.block.max_frag_size =
            (uint32_t)(((size_t)actual.buf.block.max_frag_size / actualFrameBytes) *
                       stockFrameBytes);
    }
    /* CQNXSoundIF asks for setup before essentially every fragment.  This used
     * to emit the same INFO line about 62 times a second, exhausting all three
     * diagnostic log generations in minutes and hiding the later lock/resume
     * control sequence.  The validated geometry is invariant for this handle;
     * log its first successful readback and keep the write-side health counter
     * as the periodic signal. */
    pthread_mutex_lock(&spa_pcm_sink.lock);
    logSetup = handle == spa_pcm_sink.handle && ++spa_pcm_sink.setupCalls == 1;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (logSetup)
        LOG_INFO(LOG_MODULE,
                 "audio sink: setup actual=%uch/%dHz/%d-byte fragment -> "
                 "stock=%uch/%d-byte fragment",
                 outputChannels, (int)actual.format.rate, actual.buf.block.frag_size,
                 sourceChannels, setup->buf.block.frag_size);
    if (logSetup)
        STATE_TRACE("QSA_SETUP",
                    "result=0 source_channels=%u target_channels=%u rate=%d "
                    "target_fragment=%d source_fragment=%d",
                    sourceChannels, outputChannels, (int)actual.format.rate,
                    actual.buf.block.frag_size, setup->buf.block.frag_size);
    return 0;
}

static void spa_pcm_expand_fallback(const int16_t *input, size_t frames,
                                    unsigned sourceChannels, int32_t *output,
                                    unsigned outputChannels)
{
    size_t frame;

    for (frame = 0; frame < frames; frame++) {
        const int16_t *src = input + frame * sourceChannels;
        int32_t *dst = output + frame * outputChannels;
        unsigned copyChannels = sourceChannels < outputChannels ?
                                sourceChannels : outputChannels;
        unsigned channel;

        memset(dst, 0, outputChannels * sizeof(*dst));
        for (channel = 0; channel < copyChannels; channel++)
            dst[channel] = (int32_t)((uint32_t)(uint16_t)src[channel] << 16);
        if (sourceChannels == 1 && outputChannels >= 2)
            dst[1] = (int32_t)((uint32_t)(uint16_t)src[0] << 16);
    }
}

/* ---- what QSA's plugin chain actually produces ----------------------------
 * snd_pcm_plugin_write runs the conversion chain and hands the result to the
 * device through snd_pcm_write_internal, which libasound exports and reaches
 * through its own PLT -- the same property that lets us interpose inside
 * libairplay.  Capturing here therefore shows the bytes AFTER conversion, which
 * is the one thing neither an on-unit counter nor the decoded PCM can show:
 * whether QSA's S16->S32 widening at six voices is what corrupts the audio.
 *
 * A bounded one-shot dump.  AUDIO_SPATIAL_TAP=<bytes> arms it; the file pairs
 * with the pre-conversion dump below, so the two can be diffed offline against
 * a trivial s32 = s16 << 16 reference. */
#define SPA_TAP_ENV        "AUDIO_SPATIAL_TAP"
#define SPA_TAP_OUT_PATH   "/tmp/spatial_tap_out.bin"
#define SPA_TAP_IN_PATH    "/tmp/spatial_tap_in.bin"

static size_t spa_tap_limit(void)
{
#if !ENABLE_AUDIO_DIAGNOSTICS
    return 0;
#else
    static long cached = -1;
    if (cached < 0) {
        const char *v = getenv(SPA_TAP_ENV);
        cached = (v && v[0]) ? strtol(v, 0, 0) : 0;
        if (cached < 0) cached = 0;
    }
    return (size_t)cached;
#endif
}

static void spa_tap_write(const char *path, size_t *taken, const void *buf, size_t len,
                          unsigned channels)
{
    size_t limit = spa_tap_limit();
    int fd;
    ssize_t written;
    if (!limit || *taken >= limit || !buf || !len) return;
    if (len > limit - *taken) len = limit - *taken;
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) return;
    written = write(fd, buf, len);
    close(fd);
    if (written > 0) *taken += (size_t)written;
    if (*taken >= limit)
        LOG_WARN(LOG_MODULE, "audio tap: %s complete (%u bytes, s32le %uch 48000Hz)",
                 path, (unsigned)*taken, channels);
}

typedef ssize_t (*spa_snd_write_internal_t)(snd_pcm_t *, const void *, size_t);

HOOK_EXPORT ssize_t snd_pcm_write_internal(snd_pcm_t *handle, const void *buffer, size_t size)
{
    static spa_snd_write_internal_t real;
    static size_t taken;
    int isSink;
    unsigned tapChannels;

    if (!real) real = (spa_snd_write_internal_t)dlsym(RTLD_NEXT, "snd_pcm_write_internal");
    if (!real) return -1;

    pthread_mutex_lock(&spa_pcm_sink.lock);
    isSink = handle && handle == spa_pcm_sink.handle && spa_pcm_sink.expandedParams;
    tapChannels = spa_pcm_sink.outputChannels;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (isSink) spa_tap_write(SPA_TAP_OUT_PATH, &taken, buffer, size, tapChannels);

    return real(handle, buffer, size);
}

/* Soft-knee voice/announcement booster for ann3_dio_ann and ann4_dio_voice.
 * Linear below 24576 (-2.5 dBFS); C1-continuous rational soft knee above
 * 24576 into the remaining 8191 headroom so boosted peaks never hard-clip. */
static ssize_t spa_voice_write_boosted(spa_snd_write_t real, snd_pcm_t *handle,
                                       const void *buffer, size_t size,
                                       uint32_t gainQ13)
{
    int16_t staged[2048];
    const int16_t *src = (const int16_t *)buffer;
    size_t samples = size / sizeof(int16_t);
    size_t i;

    if (!buffer || size < sizeof(int16_t) || (size & 1u) != 0 ||
        samples > sizeof(staged) / sizeof(staged[0]) ||
        gainQ13 <= SPA_VOICE_GAIN_Q13_UNITY) {
        return real(handle, buffer, size);
    }
    for (i = 0; i < samples; i++) {
        int32_t x = ((int32_t)src[i] * (int32_t)gainQ13 + 4096) >> 13;
        int32_t ax = x < 0 ? -x : x;
        if (ax > 24576) {
            int32_t excess = ax - 24576;
            ax = 24576 + (excess * 8191) / (excess + 8191);
            x = x < 0 ? -ax : ax;
        }
        staged[i] = (int16_t)x;
    }
    return real(handle, staged, size);
}

HOOK_EXPORT ssize_t snd_pcm_plugin_write(snd_pcm_t *handle, const void *buffer, size_t size)
{
    static spa_snd_write_t real;
    static spa_snd_prepare_t realPrepare;
    unsigned sourceChannels, outputChannels;
    size_t sourceFrameBytes, outputFrameBytes, frames, outputBytes;
    size_t bufferedFrames = 0;
#ifdef CARPLAY_CABIN_LAB
    int cabinMedia;
#endif
    enum spa_pcm_period_source periodSource;
    ssize_t written;
    int useBridge, bufferedOwnsMedia, needsPrepare, writeError = 0;
#if ENABLE_STATE_TRACE
    int traceFirstSuccessfulWrite = 0;
    int traceQsaHealth = 0;
    int traceDeviceUnderrun = 0;
    int traceBufferedSilence = 0;
    uint64_t traceWriteNumber = 0;
    uint64_t traceZeroWrites = 0;
    uint64_t traceShortWrites = 0;
    uint64_t traceDeviceUnderruns = 0;
    uint64_t traceOddSizeWrites = 0;
    uint64_t traceRingFallbacks = 0;
    uint64_t traceSoftwareUnderrunFrames = 0;
    uint64_t traceBufferedSilencePeriods = 0;
    uint64_t traceBufferedSilenceFrames = 0;
    size_t traceBufferedReadyFrames = 0;
    int traceDeviceStatus = -1;
#endif

    if (!real) real = (spa_snd_write_t)dlsym(RTLD_NEXT, "snd_pcm_plugin_write");
    if (!real) return -1;

    /* Unrelated stock devices (phone/Siri) never wait for media QSA I/O. */
    {
        int isVoice = 0;
        pthread_mutex_lock(&spa_pcm_sink.lock);
        useBridge = handle && handle == spa_pcm_sink.handle;
        if (!useBridge && handle) {
            isVoice = (handle == spa_pcm_sink.ann3Handle ||
                       handle == spa_pcm_sink.ann4Handle);
            if (isVoice) spa_pcm_sink.voiceLastWriteNs = spa_monotonic_ns();
        }
        if (useBridge && spa_pcm_sink.paramsState != SPA_PCM_PARAMS_READY)
            writeError = spa_pcm_sink.paramsState == SPA_PCM_PARAMS_CONFIGURING ? EBUSY : EIO;
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        if (writeError) return spa_stock_write_result(-writeError, size, writeError);
        if (!useBridge) {
            if (isVoice)
                return spa_voice_write_boosted(real, handle, buffer, size,
                                               spa_audio_config()->voiceGainQ13);
            return real(handle, buffer, size);
        }
    }

    spa_pcm_io_lock();
    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (handle != spa_pcm_sink.handle || spa_pcm_sink.paramsState != SPA_PCM_PARAMS_READY) {
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        spa_pcm_io_unlock();
        return spa_stock_write_result(-EIO, size, EIO);
    }
    useBridge = handle && handle == spa_pcm_sink.handle && spa_pcm_sink.expandedParams;
    sourceChannels = spa_pcm_sink.sourceChannels;
    outputChannels = spa_pcm_sink.outputChannels;
    if (!useBridge) {
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        written = real(handle, buffer, size);
        writeError = errno;
        spa_pcm_io_unlock();
        errno = writeError;
        return written;
    }

    if (!size) {
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        spa_pcm_io_unlock();
        return 0;
    }
    if (!buffer || !spa_pcm_expanded_size(size, sourceChannels, outputChannels,
                                          SPA_PCM_SINK_MAX_WRITE, &outputBytes)) {
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        spa_pcm_io_unlock();
        return spa_stock_write_result(-EINVAL, size, EINVAL);
    }
    sourceFrameBytes = sourceChannels * sizeof(int16_t);
    outputFrameBytes = outputChannels * sizeof(int32_t);
    frames = size / sourceFrameBytes;
    /* We told the caller its period is SPA_PCM_SINK_PERIOD_FRAMES, but it asked for a
     * shorter one during params.  If it ever writes its own size anyway we hand the device
     * a partial fragment, which is audible as a click -- so count it rather than assume. */
    if (frames != SPA_PCM_SINK_PERIOD_FRAMES) {
        spa_pcm_sink.oddSizeWrites++;
        spa_pcm_sink.lastOddSize = size;
    }
    if (!spa_pcm_sink.scratch || spa_pcm_sink.scratchBytes < outputBytes) {
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        spa_pcm_io_unlock();
        return spa_stock_write_result(-ENOMEM, size, ENOMEM);
    }

    /* FLUSHBUFFERED may have stopped this shared handle while stock still owns
     * it.  Prepare before peeking buffered PCM so a missing/failing prepare
     * cannot consume a period which never reached QSA. */
    needsPrepare = spa_pcm_sink.detachedNeedsPrepare;
    if (needsPrepare) {
        int prepareResult;

        pthread_mutex_unlock(&spa_pcm_sink.lock);
        if (!realPrepare)
            realPrepare = (spa_snd_prepare_t)dlsym(RTLD_NEXT,
                                                   "snd_pcm_plugin_prepare");
        prepareResult = realPrepare ?
            realPrepare(handle, SND_PCM_CHANNEL_PLAYBACK) : -1;
        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (prepareResult != 0 || handle != spa_pcm_sink.handle ||
            !spa_pcm_sink.expandedParams) {
            pthread_mutex_unlock(&spa_pcm_sink.lock);
            spa_pcm_io_unlock();
            LOG_ERROR(LOG_MODULE,
                      "audio sink: stock timeline prepare failed handle=%p result=%d",
                      handle, prepareResult);
            return spa_stock_write_result(-EIO, size, EIO);
        }
        spa_pcm_sink.detachedNeedsPrepare = 0;
        STATE_TRACE("QSA_TIMELINE_PREPARE",
                    "owner=stock action=recover result=0");
    }

    /* One locked channel snapshot is also the ownership snapshot.  Avoid two
     * independently timed active/channels reads across a concurrent teardown.
     * Only claim buffered media ownership when type 103 is actively playing
     * (SETRATE{rate=1}); a paused or idle type-103 session must not mute
     * type-100 realtime audio with silence.
     * When a non-media stream (e.g. audio_type=2 alert/alarm on mpl5_dio_ent)
     * owns the route, buffered type-103 must yield so the alert's own type-100
     * stereo PCM plays instead of buffered music or pause silence. */
    bufferedOwnsMedia = !spa_media_route_nonmedia(&spa_pcm_sink.route) &&
                        spa_buffered_pcm_playing_channels() == outputChannels;
    if (!bufferedOwnsMedia && spa_media_route_nonmedia(&spa_pcm_sink.route) &&
        spa_pcm_sink.route.epoch &&
        spa_buffered_pcm_playing_channels() == outputChannels) {
        spa_pcm_sink.bufferedSilenced = 1;
    }
    if (bufferedOwnsMedia) {
        if (spa_pcm_sink.bufferedNeedsDiscard) {
            static spa_snd_flush_t realFlush;
            int drainRc, prepRc;
            pthread_mutex_unlock(&spa_pcm_sink.lock);
            drainRc = spa_pcm_playback_drain_native(handle);
            if (drainRc != 0) {
                if (!realFlush)
                    realFlush = (spa_snd_flush_t)dlsym(RTLD_NEXT, "snd_pcm_plugin_flush");
                if (realFlush) drainRc = realFlush(handle, SND_PCM_CHANNEL_PLAYBACK);
            }
            if (!realPrepare)
                realPrepare = (spa_snd_prepare_t)dlsym(RTLD_NEXT, "snd_pcm_plugin_prepare");
            prepRc = (drainRc == 0 && realPrepare)
                ? realPrepare(handle, SND_PCM_CHANNEL_PLAYBACK) : -1;
            pthread_mutex_lock(&spa_pcm_sink.lock);
            if (drainRc == 0 && handle == spa_pcm_sink.handle && spa_pcm_sink.expandedParams) {
                spa_pcm_sink.bufferedNeedsDiscard = 0;
                if (spa103_lock_for_sink()) {
                    spa103_render.qsaDrained = 1;
                    spa103_qsa_spans_reset_locked();
                    pthread_mutex_unlock(&spa103_render.lock);
                }
            }
            if (drainRc != 0 || prepRc != 0 || handle != spa_pcm_sink.handle ||
                !spa_pcm_sink.expandedParams) {
                if (drainRc == 0 && handle == spa_pcm_sink.handle && spa_pcm_sink.expandedParams)
                    spa_pcm_sink.detachedNeedsPrepare = 1;
                pthread_mutex_unlock(&spa_pcm_sink.lock);
                spa_pcm_io_unlock();
                LOG_ERROR(LOG_MODULE,
                          "audio sink: stock pending discard failed handle=%p drain=%d prepare=%d",
                          handle, drainRc, prepRc);
                return spa_stock_write_result(-EIO, size, EIO);
            }
            spa_pcm_sink.detachedNeedsPrepare = 0;
        }
        if (spa_pcm_sink.bufferedSilenced) {
            spa_pcm_sink.bufferedSilenced = 0;
            spa103_render_arm_ramp(SPA_103_RESUME_RAMP_FRAMES);
        }
        bufferedFrames = spa_buffered_pcm_peek(spa_pcm_sink.scratch, frames,
                                               outputChannels);
    }
    periodSource = spa_pcm_period_source(bufferedOwnsMedia, bufferedFrames);
#ifdef CARPLAY_CABIN_LAB
    cabinMedia = !spa_media_route_nonmedia(&spa_pcm_sink.route);
#endif
    if (periodSource == SPA_PCM_PERIOD_FROM_SILENCE) {
        size_t readyFrames = spa_buffered_pcm_pending(outputChannels);
        spa_pcm_sink.bufferedSilenced = 1;

        /* The buffered and realtime streams are independent sender
         * timelines.  Once type 103 owns media, never splice type-100 PCM
         * into its pause, flush/re-prime, or shortage: that can play item C
         * while iAP2 still advertises item B.  A whole silent QSA period is
         * a clean gap and, unlike the historical decoded-prefix/zero-tail
         * fragment, cannot make a periodic seam. */
        memset(spa_pcm_sink.scratch, 0, outputBytes);
        spa_pcm_sink.bufferedSilencePeriods++;
        spa_pcm_sink.bufferedSilenceFrames += frames;
        spa_pcm_sink.lastShortRingFrames = readyFrames;
#if ENABLE_STATE_TRACE
        if (spa103_trace_milestone(spa_pcm_sink.bufferedSilencePeriods)) {
            traceBufferedSilence = 1;
            traceBufferedSilencePeriods = spa_pcm_sink.bufferedSilencePeriods;
            traceBufferedSilenceFrames = spa_pcm_sink.bufferedSilenceFrames;
            traceBufferedReadyFrames = readyFrames;
        }
#endif
    } else if (periodSource == SPA_PCM_PERIOD_FROM_BUFFERED) {
        if (bufferedFrames < frames) {
            memset(spa_pcm_sink.scratch + bufferedFrames * outputChannels, 0,
                   (frames - bufferedFrames) * outputFrameBytes);
            spa_pcm_sink.underrunFrames += frames - bufferedFrames;
        }
        spa_pcm_sink.bufferedWrites++;
    } else {
        (void)spa_rt_upmix_period_locked((const int16_t *)buffer, frames,
                                         sourceChannels, outputChannels);
    }
    if (periodSource != SPA_PCM_PERIOD_FROM_REALTIME) spa_rt_upmix.lastPeriodUpmixed = 0;
    spa_pcm_sink.writes++;
    {
        static size_t takenIn;
        spa_tap_write(SPA_TAP_IN_PATH, &takenIn, spa_pcm_sink.scratch,
                      frames * outputChannels * sizeof(int32_t), outputChannels);
    }
    /* libasound reaches snd_pcm_write_internal through its PLT.  That
     * interposer needs the state mutex to identify this handle, so never carry
     * the state lock into the real plugin write.  ioLock keeps scratch and the
     * handle stable until the call returns. */
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    /* Physical QSA is configured natively for S32_LE (Q1.31 / 24-in-32), so
     * libasound passes these samples straight through to deva-ctrl-qc without
     * running a software S16->S32 conversion loop. */
    written = spa_pcm_write_bounded(real, handle, spa_pcm_sink.scratch,
                                     outputBytes, outputChannels, 0, bufferedOwnsMedia);
    writeError = errno;
#ifdef CARPLAY_CABIN_LAB
    if (cabinMedia) {
        int rt = periodSource == SPA_PCM_PERIOD_FROM_REALTIME;
        if (rt && written > 0)
            cabin_push(CABIN_REALTIME, buffer,
                       spa_pcm_write_accepted_frames(written, outputFrameBytes, frames),
                       sourceChannels, SPA_SR, 0, SPA_DECODED_PCM_STEREO);
        cabin_accepted(spa_pcm_sink.scratch, written, frames, outputChannels,
                       periodSource == SPA_PCM_PERIOD_FROM_SILENCE ? CABIN_GAP : 0,
                       rt ? CABIN_REALTIME : CABIN_BUFFERED);
    } else {
        /* Mark the discontinuity without recording the non-media source. */
        cabin_push(CABIN_OUTPUT, buffer, 0, outputChannels, SPA_SR, CABIN_AUX, 0);
    }
#endif
    if (periodSource == SPA_PCM_PERIOD_FROM_BUFFERED) {
        size_t acceptedFrames = spa_pcm_write_accepted_frames(
            (int64_t)written, outputFrameBytes, bufferedFrames);

        (void)spa_buffered_pcm_commit(acceptedFrames, outputChannels);
    }
    pthread_mutex_lock(&spa_pcm_sink.lock);
    spa_pcm_sink.lastWriteResult = (int64_t)written;
#if ENABLE_STATE_TRACE
    if (written > 0 && !spa_pcm_sink.firstSuccessfulWriteTraced) {
        spa_pcm_sink.firstSuccessfulWriteTraced = 1;
        traceFirstSuccessfulWrite = 1;
        traceWriteNumber = spa_pcm_sink.writes;
    }
#endif
    {
        int firstBadWrite = 0;

        if (written == 0) {
            spa_pcm_sink.zeroWrites++;
            firstBadWrite = spa_pcm_sink.zeroWrites == 1;
        } else if (written > 0 && (size_t)written < outputBytes) {
            spa_pcm_sink.shortWrites++;
            firstBadWrite = spa_pcm_sink.shortWrites == 1;
        }
        if (firstBadWrite)
            LOG_WARN(LOG_MODULE,
                     "audio sink: device did not take the whole fragment (%d of %u bytes) "
                     "at write %llu -- any buffered transaction committed only its accepted prefix",
                     (int)written, (unsigned)outputBytes,
                     (unsigned long long)spa_pcm_sink.writes);
    }
    if (spa_pcm_sink.writes == 1 ||
#if ENABLE_STATE_TRACE
        (spa_pcm_sink.writes % 256u) == 0
#else
        (spa_pcm_sink.writes % 1024u) == 0
#endif
       ) {
        static int (*real_status)(snd_pcm_t *, snd_pcm_channel_status_t *);
        snd_pcm_channel_status_t st;
        if (!real_status)
            real_status = (int (*)(snd_pcm_t *, snd_pcm_channel_status_t *))
                          dlsym(RTLD_NEXT, "snd_pcm_plugin_status");
        if (real_status) {
            int statusResult;
            memset(&st, 0, sizeof(st));
            st.channel = SND_PCM_CHANNEL_PLAYBACK;
            pthread_mutex_unlock(&spa_pcm_sink.lock);
            statusResult = real_status(handle, &st);
            pthread_mutex_lock(&spa_pcm_sink.lock);
            if (statusResult == 0) {
                spa_pcm_sink.deviceStatus = st.status;
                spa_pcm_sink.deviceUnderruns = (uint64_t)st.underrun;
#if ENABLE_STATE_TRACE
                if (spa_pcm_sink.deviceUnderruns >
                    spa_pcm_sink.tracedDeviceUnderruns) {
                    spa_pcm_sink.tracedDeviceUnderruns =
                        spa_pcm_sink.deviceUnderruns;
                    traceDeviceUnderrun = 1;
                }
#endif
            }
        }
        LOG_WARN(LOG_MODULE,
                 "audio sink: writes=%llu buffered=%llu underrunFrames=%llu "
                 "shortRingFallbacks=%llu avoidedSilenceFrames=%llu lastReady=%u "
                 "bufferedSilence=%llu/%llu "
                 "zeroWrites=%llu shortWrites=%llu last=%lld "
                 "source=%uch target=%uch ringRead=%u/%u "
                     "odd=%llu lastOdd=%u devStatus=%d devUnderruns=%llu "
                     "handoffFlush=%llu reclaim=%llu/%llu/%llu",
                 (unsigned long long)spa_pcm_sink.writes,
                 (unsigned long long)spa_pcm_sink.bufferedWrites,
                 (unsigned long long)spa_pcm_sink.underrunFrames,
                 (unsigned long long)spa_pcm_sink.shortRingFallbacks,
                 (unsigned long long)spa_pcm_sink.avoidedSilenceFrames,
                 (unsigned)spa_pcm_sink.lastShortRingFrames,
                 (unsigned long long)spa_pcm_sink.bufferedSilencePeriods,
                 (unsigned long long)spa_pcm_sink.bufferedSilenceFrames,
                 (unsigned long long)spa_pcm_sink.zeroWrites,
                 (unsigned long long)spa_pcm_sink.shortWrites,
                 (long long)spa_pcm_sink.lastWriteResult,
                 sourceChannels, outputChannels,
                 (unsigned)bufferedFrames, (unsigned)frames,
                 (unsigned long long)spa_pcm_sink.oddSizeWrites,
                     (unsigned)spa_pcm_sink.lastOddSize,
                     spa_pcm_sink.deviceStatus,
                     (unsigned long long)spa_pcm_sink.deviceUnderruns,
                     (unsigned long long)spa_pcm_sink.suppressedFlushes,
                     (unsigned long long)spa_pcm_sink.reclaimedOpens,
                     (unsigned long long)spa_pcm_sink.skippedReclaimParams,
                     (unsigned long long)spa_pcm_sink.skippedReclaimPrepares);
#if ENABLE_STATE_TRACE
        traceQsaHealth = 1;
        traceWriteNumber = spa_pcm_sink.writes;
        traceZeroWrites = spa_pcm_sink.zeroWrites;
        traceShortWrites = spa_pcm_sink.shortWrites;
        traceDeviceStatus = spa_pcm_sink.deviceStatus;
        traceDeviceUnderruns = spa_pcm_sink.deviceUnderruns;
        traceOddSizeWrites = spa_pcm_sink.oddSizeWrites;
        traceRingFallbacks = spa_pcm_sink.shortRingFallbacks;
        traceSoftwareUnderrunFrames = spa_pcm_sink.underrunFrames;
#endif
    }
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    spa_pcm_io_unlock();

#if ENABLE_STATE_TRACE
    if (traceBufferedSilence)
        STATE_TRACE("QSA_BUFFERED_SILENCE",
                    "periods=%llu frames=%llu ready_frames=%u requested_frames=%u "
                    "result=%lld",
                    (unsigned long long)traceBufferedSilencePeriods,
                    (unsigned long long)traceBufferedSilenceFrames,
                    (unsigned)traceBufferedReadyFrames, (unsigned)frames,
                    (long long)written);
    if (traceFirstSuccessfulWrite)
        STATE_TRACE("QSA_FIRST_WRITE",
                    "owner=stock write=%llu result=%lld target_bytes=%u "
                    "source_bytes=%u source_channels=%u target_channels=%u "
                    "buffered_frames=%u total_frames=%u",
                    (unsigned long long)traceWriteNumber,
                    (long long)written, (unsigned)outputBytes, (unsigned)size,
                    sourceChannels, outputChannels,
                    (unsigned)bufferedFrames, (unsigned)frames);
    if (traceDeviceUnderrun)
        STATE_TRACE("QSA_DEVICE_UNDERRUN",
                    "owner=stock writes=%llu status=%d device_underruns=%llu",
                    (unsigned long long)traceWriteNumber, traceDeviceStatus,
                    (unsigned long long)traceDeviceUnderruns);
    if (traceQsaHealth)
        spa103_trace_qsa_health(
            "stock", traceWriteNumber, traceZeroWrites, traceShortWrites,
            0, traceDeviceStatus, traceDeviceUnderruns,
            traceOddSizeWrites, 0, 0, traceRingFallbacks,
            traceSoftwareUnderrunFrames);
    if (written != (ssize_t)outputBytes ||
        frames != SPA_PCM_SINK_PERIOD_FRAMES)
        STATE_TRACE("QSA_WRITE_ANOMALY",
                    "owner=stock result=%lld expected=%u submitted_frames=%u "
                    "period_frames=%u",
                    (long long)written, (unsigned)outputBytes,
                    (unsigned)frames, (unsigned)SPA_PCM_SINK_PERIOD_FRAMES);
#endif

    errno = writeError;
    if (written < 0)
        return spa_stock_write_result(written, size,
                                      writeError ? writeError : (int)-written);
    if ((size_t)written >= outputBytes) return (ssize_t)size;
    return (ssize_t)(((size_t)written / outputFrameBytes) * sourceFrameBytes);
}

/* Optional linear gain + C1-continuous soft-knee limiter for mic2_dio capture
 * (AUDIO_MIC_GAIN_DB, default 0 dB = bit-exact bypass).  Stays strictly linear
 * below 24576 (-2.5 dBFS) so iOS AEC sees undistorted echo during normal speech,
 * and smoothly compresses peaks above -2.5 dBFS into the remaining 8191 headroom. */
static void spa_pcm_apply_mic_gain_s16(int16_t *pcm, size_t samples,
                                       uint32_t gainQ13)
{
    size_t i;

    if (!pcm || !samples || gainQ13 == SPA_VOICE_GAIN_Q13_UNITY) return;
    for (i = 0; i < samples; i++) {
        int32_t prod = (int32_t)pcm[i] * (int32_t)gainQ13;
        int32_t x = (prod >= 0 ? prod + 4096 : prod - 4096) / 8192;
        int32_t ax = x < 0 ? -x : x;
        if (ax > 24576) {
            int32_t excess = ax - 24576;
            ax = 24576 + (int32_t)(((int64_t)excess * 8191) / (excess + 8191));
            x = x < 0 ? -ax : ax;
        }
        pcm[i] = (int16_t)x;
    }
}

HOOK_EXPORT ssize_t snd_pcm_plugin_read(snd_pcm_t *handle, void *buffer, size_t size)
{
    static spa_snd_read_t real;
    ssize_t got;
    int savedErrno;
    unsigned peak = 0;
    int logFirstRead = 0, logFirstNonZero = 0;
    uint64_t openMs = 0, prepMs = 0, reads = 0, zeroReads = 0;

    if (!real) real = (spa_snd_read_t)dlsym(RTLD_NEXT, "snd_pcm_plugin_read");
    if (!real) { errno = EIO; return -1; }
    if (!spa_pcm_capture_handle(handle)) return real(handle, buffer, size);

    got = real(handle, buffer, size);
    savedErrno = errno;

    if (got >= (ssize_t)sizeof(int16_t) && buffer) {
        int16_t *pcm = (int16_t *)buffer;
        size_t samples = (size_t)got / sizeof(int16_t);
        uint32_t micGainQ13 = spa_audio_config()->micGainQ13;
        size_t i;
        if (micGainQ13 != SPA_VOICE_GAIN_Q13_UNITY)
            spa_pcm_apply_mic_gain_s16(pcm, samples, micGainQ13);
        for (i = 0; i < samples; i++) {
            int32_t v = pcm[i];
            unsigned av = (unsigned)(v < 0 ? -v : v);
            if (av > peak) peak = av;
        }
    }

    pthread_mutex_lock(&spa_pcm_sink.lock);
    if (handle == spa_pcm_sink.mic2Handle) {
        uint64_t now = spa_monotonic_ns();
        reads = ++spa_pcm_sink.mic2Reads;
        if (got <= 0 || peak == 0) zeroReads = ++spa_pcm_sink.mic2ZeroReads;
        else zeroReads = spa_pcm_sink.mic2ZeroReads;
        if (!spa_pcm_sink.mic2FirstReadLogged) {
            spa_pcm_sink.mic2FirstReadLogged = 1;
            logFirstRead = 1;
        }
        if (!spa_pcm_sink.mic2FirstNonZeroLogged && peak > 0) {
            spa_pcm_sink.mic2FirstNonZeroLogged = 1;
            logFirstNonZero = 1;
        }
        if (spa_pcm_sink.mic2OpenNs && now >= spa_pcm_sink.mic2OpenNs)
            openMs = (now - spa_pcm_sink.mic2OpenNs) / UINT64_C(1000000);
        if (spa_pcm_sink.nonMediaPrepareStartNs &&
            now >= spa_pcm_sink.nonMediaPrepareStartNs)
            prepMs = (now - spa_pcm_sink.nonMediaPrepareStartNs) / UINT64_C(1000000);
    }
    pthread_mutex_unlock(&spa_pcm_sink.lock);

    if (logFirstRead) {
        LOG_WARN(LOG_MODULE,
                 "audio capture: mic2_dio first_read handle=%p req=%u got=%zd "
                 "errno=%d since_open_ms=%llu since_prepare_ms=%llu",
                 handle, (unsigned)size, got, got < 0 ? savedErrno : 0,
                 (unsigned long long)openMs, (unsigned long long)prepMs);
    }
    if (logFirstNonZero) {
        LOG_WARN(LOG_MODULE,
                 "audio capture: mic2_dio first_nonzero handle=%p peak=%u "
                 "reads=%llu zero_reads=%llu since_open_ms=%llu since_prepare_ms=%llu",
                 handle, peak, (unsigned long long)reads,
                 (unsigned long long)zeroReads,
                 (unsigned long long)openMs, (unsigned long long)prepMs);
    }
    (void)openMs;
    (void)prepMs;
    (void)reads;
    (void)zeroReads;
    errno = savedErrno;
    return got;
}

HOOK_EXPORT int snd_pcm_plugin_flush(snd_pcm_t *handle, int channel)
{
    static spa_snd_flush_t real;
    int candidate, nonEnt = 0, mediaStopDiscard = 0, suppress = 0;
#if ENABLE_STATE_TRACE
    int isTracked;
#endif

    if (!real) real = (spa_snd_flush_t)dlsym(RTLD_NEXT, "snd_pcm_plugin_flush");
    if (!real) return -1;
    if (!spa_pcm_tracked_handle(handle)) {
        if (handle) {
            int isTel2 = 0, isMic2 = 0;
            pthread_mutex_lock(&spa_pcm_sink.lock);
            isTel2 = (handle == spa_pcm_sink.tel2Handle);
            isMic2 = (handle == spa_pcm_sink.mic2Handle);
            pthread_mutex_unlock(&spa_pcm_sink.lock);
            if (isTel2 || isMic2) {
                uint64_t flushStartNs = spa_monotonic_ns();
                int res = real(handle, channel);
                int savedErrno = errno;
                uint64_t flushMs = (spa_monotonic_ns() - flushStartNs) / UINT64_C(1000000);
                LOG_WARN(LOG_MODULE,
                         "audio %s: flush handle=%p ch=%d real_ms=%llu result=%d",
                         isTel2 ? "phone" : "capture", handle, channel,
                         (unsigned long long)flushMs, res);
                (void)flushMs;
                errno = savedErrno;
                return res;
            }
        }
        return real(handle, channel);
    }

    /* Static audit of the accepted stock libairplay.so (sha256
     * 01c116b1674215daa0602d556a6d9b2eb48c2113ca294ea1f5d58787e3f656f2):
     * its only flush xrefs are 0x47744 and 0x48a94, each immediately followed
     * by snd_pcm_close at 0x4774c/0x48a9c.  Suppress only that playback flush
     * for our live expanded sink while type-103 can inherit it. */
    spa_pcm_io_lock();
    pthread_mutex_lock(&spa_pcm_sink.lock);
#if ENABLE_STATE_TRACE
    isTracked = handle && handle == spa_pcm_sink.handle;
#endif
    candidate = handle && handle == spa_pcm_sink.handle &&
                channel == SND_PCM_CHANNEL_PLAYBACK &&
                spa_pcm_sink.expandedParams && !spa_pcm_sink.detached &&
                spa_pcm_sink.paramsState == SPA_PCM_PARAMS_READY;
    nonEnt = handle && handle == spa_pcm_sink.handle &&
             channel == SND_PCM_CHANNEL_PLAYBACK &&
             spa_media_route_non_ent(&spa_pcm_sink.route);
    mediaStopDiscard = handle && handle == spa_pcm_sink.handle &&
                       channel == SND_PCM_CHANNEL_PLAYBACK &&
                       !spa_pcm_sink.detached &&
                       spa_pcm_sink.paramsState == SPA_PCM_PARAMS_READY &&
                       spa_pcm_sink.stockMediaStopDiscardDepth > 0;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    if (candidate && !nonEnt && spa_buffered_pcm_active()) {
        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (handle == spa_pcm_sink.handle && spa_pcm_sink.expandedParams &&
            !spa_pcm_sink.detached) {
            spa_pcm_sink.closeFlushSuppressed = 1;
            spa_pcm_sink.closeFlushChannel = channel;
            spa_pcm_sink.suppressedFlushes++;
            suppress = 1;
        }
        pthread_mutex_unlock(&spa_pcm_sink.lock);
    }
    if (!suppress) {
        int fastDiscard = nonEnt || mediaStopDiscard;
        int discarded = 0;
        int result = -1;
        uint64_t flushStartNs = spa_monotonic_ns();
        if (fastDiscard && spa_pcm_playback_drain_native(handle) == 0) {
            result = 0;
            discarded = 1;
        } else {
            result = real(handle, channel);
        }
        spa_pcm_io_unlock();
        if (discarded) {
            uint64_t tookMs = (spa_monotonic_ns() - flushStartNs) / UINT64_C(1000000);
            LOG_WARN(LOG_MODULE,
                     "audio sink: fast-discarded %s flush handle=%p before %s "
                     "took_ms=%llu",
                     SPA_PCM_SINK_NAME, handle,
                     nonEnt ? "non-ent stream" : "media stop",
                     (unsigned long long)tookMs);
            (void)tookMs;
        }
#if ENABLE_STATE_TRACE
        if (isTracked)
            STATE_TRACE("QSA_FLUSH", "action=%s channel=%d result=%d",
                        discarded ? "fast_discard" : "real", channel, result);
#endif
        return result;
    }
    spa_pcm_io_unlock();
    LOG_WARN(LOG_MODULE,
             "audio sink: deferred close-adjacent flush handle=%p channel=%d "
             "for continuous type-103 handoff",
             handle, channel);
    STATE_TRACE("QSA_FLUSH", "action=deferred channel=%d result=0", channel);
    return 0;
}

HOOK_EXPORT int snd_pcm_close(snd_pcm_t *handle)
{
    static spa_snd_close_t real;
    static spa_snd_flush_t realFlush;
    int isSink, keepForBuffered, result;
    int restoreFlush = 0, restoreFlushChannel = 0, continuous = 0, released = 0;

    if (!real) real = (spa_snd_close_t)dlsym(RTLD_NEXT, "snd_pcm_close");
    if (!real) return -1;
    int wasMic2 = 0, wasTel2 = 0, mic2NonZero = 0;
    uint64_t mic2Reads = 0, mic2ZeroReads = 0;
    if (handle) {
        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (handle == spa_pcm_sink.ann3Handle) spa_pcm_sink.ann3Handle = 0;
        if (handle == spa_pcm_sink.ann4Handle) spa_pcm_sink.ann4Handle = 0;
        if (handle == spa_pcm_sink.tel2Handle) {
            wasTel2 = 1;
            spa_pcm_sink.tel2Handle = 0;
        }
        if (handle == spa_pcm_sink.mic2Handle) {
            wasMic2 = 1;
            mic2Reads = spa_pcm_sink.mic2Reads;
            mic2ZeroReads = spa_pcm_sink.mic2ZeroReads;
            mic2NonZero = spa_pcm_sink.mic2FirstNonZeroLogged;
            spa_pcm_sink.mic2Handle = 0;
            spa_pcm_sink.mic2OpenNs = 0;
            spa_pcm_sink.mic2Reads = 0;
            spa_pcm_sink.mic2ZeroReads = 0;
            spa_pcm_sink.mic2FirstReadLogged = 0;
            spa_pcm_sink.mic2FirstNonZeroLogged = 0;
        }
        pthread_mutex_unlock(&spa_pcm_sink.lock);
    }
    if (!spa_pcm_tracked_handle(handle)) {
        if (wasMic2 || wasTel2) {
            uint64_t closeStartNs = spa_monotonic_ns();
            int res = real(handle);
            int savedErrno = errno;
            uint64_t closeMs = (spa_monotonic_ns() - closeStartNs) / UINT64_C(1000000);
            if (wasMic2) {
                LOG_WARN(LOG_MODULE,
                         "audio capture: closed mic2_dio handle=%p reads=%llu "
                         "zero_reads=%llu had_nonzero=%d close_ms=%llu result=%d",
                         handle, (unsigned long long)mic2Reads,
                         (unsigned long long)mic2ZeroReads, mic2NonZero,
                         (unsigned long long)closeMs, res);
            }
            if (wasTel2) {
                LOG_WARN(LOG_MODULE,
                         "audio phone: closed tel2_dio_phone handle=%p close_ms=%llu result=%d",
                         handle, (unsigned long long)closeMs, res);
            }
            (void)mic2Reads;
            (void)mic2ZeroReads;
            (void)mic2NonZero;
            (void)closeMs;
            errno = savedErrno;
            return res;
        }
        return real(handle);
    }
    spa_pcm_io_lock();
    pthread_mutex_lock(&spa_pcm_sink.lock);
    isSink = handle && handle == spa_pcm_sink.handle;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    keepForBuffered = isSink && spa_buffered_pcm_active();
    if (keepForBuffered) {
        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (handle == spa_pcm_sink.handle && spa_pcm_sink.expandedParams &&
            spa_pcm_sink.paramsState == SPA_PCM_PARAMS_READY) {
            continuous = spa_pcm_sink.closeFlushSuppressed;
            spa_pcm_sink.detached = 1;
            spa_pcm_sink.detachedNeedsPrepare = !continuous;
            spa_pcm_sink.closeFlushSuppressed = 0;
            spa_pcm_sink.reclaimStage = SPA_PCM_RECLAIM_NONE;
            spa_pcm_sink.detachedWrites = 0;
            spa_pcm_sink.detachedZeroWrites = 0;
            spa_pcm_sink.detachedRecoveries = 0;
            spa_pcm_sink.route.reacquire_after_ns =
                spa_monotonic_ns() + SPA_MEDIA_ROUTE_REACQUIRE_DELAY_NS;
            spa_pcm_sink_reset_detached_clock_locked();
            pthread_mutex_unlock(&spa_pcm_sink.lock);
            LOG_WARN(LOG_MODULE,
                     "audio sink: retained %s handle=%p for active buffered type-103 "
                     "handoff=%s",
                     SPA_PCM_SINK_NAME, handle,
                     continuous ? "continuous" : "prepare-required");
            STATE_TRACE("QSA_CLOSE",
                        "owner=stock action=retain_for_buffered result=0 "
                        "handoff=%s",
                        continuous ? "continuous" : "prepare_required");
            spa_pcm_io_unlock();
            return 0;
        }
        pthread_mutex_unlock(&spa_pcm_sink.lock);
    }

    /* If type-103 vanished in the few instructions between the intercepted
     * flush and close, restore the deferred operation before honoring the real
     * close.  This keeps the non-handoff path byte-for-byte stock in effect. */
    if (isSink) {
        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (handle == spa_pcm_sink.handle && spa_pcm_sink.closeFlushSuppressed) {
            restoreFlush = 1;
            restoreFlushChannel = spa_pcm_sink.closeFlushChannel;
            spa_pcm_sink.closeFlushSuppressed = 0;
        }
        pthread_mutex_unlock(&spa_pcm_sink.lock);
    }
    if (restoreFlush) {
        if (!realFlush)
            realFlush = (spa_snd_flush_t)dlsym(RTLD_NEXT,
                                               "snd_pcm_plugin_flush");
        if (realFlush) (void)realFlush(handle, restoreFlushChannel);
    }
    result = real(handle);
    if (isSink) {
        pthread_mutex_lock(&spa_pcm_sink.lock);
        if (handle == spa_pcm_sink.handle) {
            spa_pcm_sink.handle = 0;
            spa_pcm_sink.paramsState = SPA_PCM_PARAMS_UNKNOWN;
            spa_pcm_sink.detached = 0;
            spa_pcm_sink.expandedParams = 0;
            spa_pcm_sink.detachedNeedsPrepare = 0;
            spa_pcm_sink.bufferedNeedsDiscard = 0;
            spa_pcm_sink.reclaimStage = SPA_PCM_RECLAIM_NONE;
            spa_pcm_sink.sourceChannels = 0;
            spa_pcm_sink.outputChannels = 0;
            spa_pcm_sink_reset_detached_clock_locked();
            spa_pcm_sink.coldOpenAttempts = 0;
            spa_pcm_sink.coldOpenFailures = 0;
            spa_pcm_sink.coldOpenRetryAfterNs = 0;
            spa_pcm_sink.route.reacquire_after_ns = 0;
            released = 1;
        }
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        if (released) {
            spa_rt_upmix_stop();
            spa_audio_format_notify(SPA_BUS_FMT_NONE);
        }
        LOG_INFO(LOG_MODULE, "audio sink: released %s handle=%p result=%d",
                 SPA_PCM_SINK_NAME, handle, result);
        STATE_TRACE("QSA_CLOSE",
                    "owner=stock action=real result=%d restored_flush=%d",
                    result, restoreFlush ? 1 : 0);
    }
    spa_pcm_io_unlock();
    return result;
}

/* Stock 210 has no object for the hook-owned buffered stream, so its feedback enumerator keeps
 * reporting the still-present realtime type-100 stream while 103 is carrying media.  Keep the
 * ownership test under the same lock as setup/teardown so a reconnect cannot rewrite feedback for
 * a stale session. */
static int spa103_is_active_for_session(void *session)
{
    int active;

    pthread_mutex_lock(&spa103_lock);
    active = session && spa103_receiver.session == session &&
             !spa103_receiver.settingUp && !spa103_receiver.stop &&
             !spa103_receiver.failed && !spa103_receiver.threadExited;
    pthread_mutex_unlock(&spa103_lock);
    return active;
}

static void spa103_clear_magic_cookies_locked(void)
{
    size_t i;

    for (i = 0; i < spa103_receiver.magicCookieCount; i++) {
        free(spa103_receiver.magicCookies[i].bytes);
        spa103_receiver.magicCookies[i].bytes = 0;
        spa103_receiver.magicCookies[i].size = 0;
        spa103_receiver.magicCookies[i].id = 0;
    }
    spa103_receiver.magicCookieCount = 0;
    spa103_receiver.latestCookieId = 0;
    spa103_receiver.haveLatestCookieId = 0;
}

/* Takes ownership of bytes. Pioneer keeps the first value for an ID and ignores duplicates; match
 * that behavior so a late duplicate cannot silently change the decoder configuration. A valid
 * command outside an active type-103 generation is acknowledged and discarded, also matching
 * AirPlayReceiverSessionSetMagicCookie when Pioneer has no stream-103 context. */
static int spa103_store_magic_cookie(int64_t id, uint8_t *bytes, size_t size)
{
#if ENABLE_AUDIO_DIAGNOSTICS
    char path[160];
#endif
    size_t i;
    uint32_t sequence = 0;
    int stored = 0;
#if ENABLE_AUDIO_DIAGNOSTICS
    int captureFd = -1;
#endif

    pthread_mutex_lock(&spa103_lock);
    if (!spa103_receiver.session || spa103_receiver.stop || spa103_receiver.settingUp) {
        pthread_mutex_unlock(&spa103_lock);
        free(bytes);
        LOG_WARN(LOG_MODULE,
                 "buffer103: SETMAGICCOOKIE id=%lld accepted without active stream; discarded",
                 (long long)id);
        STATE_TRACE("BUFFERED_COOKIE", "action=discard_inactive cookie_id=%lld bytes=%u",
                    (long long)id, (unsigned)size);
        return 0;
    }
    sequence = spa103_receiver.sequence;
    for (i = 0; i < spa103_receiver.magicCookieCount; i++) {
        spa103_magic_cookie_t *slot = &spa103_receiver.magicCookies[i];
        if (slot->id != id) continue;
        /* Same id, same bytes: a genuine duplicate, still ignored -- the phone re-sends these
         * routinely.  Same id, different bytes: a new track's decoder configuration.  Dropping
         * that leaves the decoder built for the previous track, which is silence on everything
         * but whatever played first. */
        if (slot->size == size && bytes && slot->bytes &&
            memcmp(slot->bytes, bytes, size) == 0) {
            int switchedLatest = !spa103_receiver.packetFormatAPAP &&
                (!spa103_receiver.haveLatestCookieId ||
                 spa103_receiver.latestCookieId != id);
            spa103_receiver.latestCookieId = id;
            spa103_receiver.haveLatestCookieId = 1;
            if (switchedLatest) spa103_receiver.cookieGeneration++;
            pthread_mutex_unlock(&spa103_lock);
            free(bytes);
            if (switchedLatest) {
                LOG_INFO(LOG_MODULE,
                         "buffer103: SETMAGICCOOKIE selected stored id=%lld for bufa sequence=%u",
                         (long long)id, (unsigned)sequence);
                return 1;
            }
            LOG_INFO(LOG_MODULE,
                     "buffer103: duplicate SETMAGICCOOKIE id=%lld ignored sequence=%u",
                     (long long)id, (unsigned)sequence);
            STATE_TRACE("BUFFERED_COOKIE",
                        "action=duplicate setup_seq=%u cookie_id=%lld bytes=%u",
                        (unsigned)sequence, (long long)id, (unsigned)size);
            return 0;
        }
        free(slot->bytes);
        slot->bytes = bytes;
        slot->size = size;
        spa103_receiver.latestCookieId = id;
        spa103_receiver.haveLatestCookieId = 1;
        spa103_receiver.cookieGeneration++;
        sequence = spa103_receiver.sequence;
        pthread_mutex_unlock(&spa103_lock);
        LOG_WARN(LOG_MODULE,
                 "buffer103: SETMAGICCOOKIE id=%lld replaced, %u bytes, generation %u "
                 "-- the decoder will be rebuilt",
                 (long long)id, (unsigned)size, (unsigned)spa103_receiver.cookieGeneration);
        STATE_TRACE("BUFFERED_COOKIE",
                    "action=replace setup_seq=%u cookie_id=%lld bytes=%u cookie_gen=%u",
                    (unsigned)sequence, (long long)id, (unsigned)size,
                    (unsigned)spa103_receiver.cookieGeneration);
        return 1;
    }
    /* One SETUP spans every track and codec switch, and nothing but the stop
     * cleanup empties the table: a full table answered the next cookie with
     * HTTP 500 and left its packets waiting for a cookie that was thrown away.
     * Retire the oldest instead; a decoder already built keeps its own copy. */
    if (spa103_receiver.magicCookieCount >= SPA_103_MAX_MAGIC_COOKIES) {
        free(spa103_receiver.magicCookies[0].bytes);
        memmove(&spa103_receiver.magicCookies[0], &spa103_receiver.magicCookies[1],
                (SPA_103_MAX_MAGIC_COOKIES - 1u) * sizeof(spa103_receiver.magicCookies[0]));
        spa103_receiver.magicCookieCount = SPA_103_MAX_MAGIC_COOKIES - 1u;
    }
    if (spa103_receiver.magicCookieCount < SPA_103_MAX_MAGIC_COOKIES) {
        spa103_magic_cookie_t *slot =
            &spa103_receiver.magicCookies[spa103_receiver.magicCookieCount++];
        slot->id = id;
        slot->bytes = bytes;
        slot->size = size;
        spa103_receiver.latestCookieId = id;
        spa103_receiver.haveLatestCookieId = 1;
        if (!spa103_receiver.packetFormatAPAP && spa103_receiver.magicCookieCount > 1)
            spa103_receiver.cookieGeneration++;
        stored = 1;
#if ENABLE_AUDIO_DIAGNOSTICS
        if (log_verbose()) {
        snprintf(path, sizeof(path), "/tmp/spatial_magiccookie_%u_%016llx.bin",
                 (unsigned)sequence, (unsigned long long)(uint64_t)id);
        captureFd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (captureFd >= 0) {
            size_t written = spa103_write_capture(captureFd, bytes, size);
            close(captureFd);
            if (written != size)
                LOG_ERROR(LOG_MODULE,
                          "buffer103: short magic-cookie capture path=%s written=%u size=%u",
                          path, (unsigned)written, (unsigned)size);
        } else {
            LOG_ERROR(LOG_MODULE, "buffer103: cannot capture magic cookie path=%s errno=%d",
                      path, errno);
        }
        }
#endif
    }
    pthread_mutex_unlock(&spa103_lock);

    if (!stored) {
        free(bytes);
        LOG_ERROR(LOG_MODULE,
                  "buffer103: SETMAGICCOOKIE map full id=%lld limit=%u sequence=%u",
                  (long long)id, (unsigned)SPA_103_MAX_MAGIC_COOKIES, (unsigned)sequence);
        STATE_TRACE("BUFFERED_COOKIE",
                    "action=map_full setup_seq=%u cookie_id=%lld bytes=%u",
                    (unsigned)sequence, (long long)id, (unsigned)size);
        return -1;
    }
    LOG_INFO(LOG_MODULE,
             "buffer103: stored SETMAGICCOOKIE id=%lld bytes=%u sequence=%u",
             (long long)id, (unsigned)size, (unsigned)sequence);
    STATE_TRACE("BUFFERED_COOKIE",
                "action=store setup_seq=%u cookie_id=%lld bytes=%u",
                (unsigned)sequence, (long long)id, (unsigned)size);
    return 0;
}

static int spa103_send_http_status(void *connection, int status)
{
    int err;

    err = spa103_http_init_response(connection, status);
    if (!err) err = spa103_http_send_response(connection);
    return err;
}

static int spa103_method_equal(const uint8_t *method, uint32_t methodLength,
                               const char *wanted)
{
    size_t wantedLength = strlen(wanted);
    return method && methodLength == wantedLength &&
           memcmp(method, wanted, wantedLength) == 0;
}

/* The stock request callback already waited for the complete HTTP body. All buffered-control
 * methods use the same binary-plist envelope as SETUP and SETMAGICCOOKIE. */
static void *spa103_parse_control_plist(void *request, const char *methodName,
                                       uint32_t *sessionSequence, uint32_t *requestNumber,
                                       uint32_t *receiverGeneration, int *inactive)
{
    const spa103_private_profile_t *profile = spa103_private_profile();
    const uint8_t *body;
    uint32_t bodyLength;
    void *plist;
    int32_t err = 0;
    uint32_t sequence = 0, number = 0, generation = 0;
    int active;
    char captureKind[64];

    if (inactive) *inactive = 0;
    if (!profile) return 0;
    pthread_mutex_lock(&spa103_lock);
    active = spa103_receiver.session && !spa103_receiver.stop &&
             !spa103_receiver.settingUp && !spa103_receiver.joining &&
             !spa103_receiver.failed;
    if (active) {
        sequence = spa103_receiver.sequence;
        generation = spa103_receiver.generation;
        number = ++spa103_receiver.controlRequestCount;
    }
    pthread_mutex_unlock(&spa103_lock);
    if (!active) {
        LOG_WARN(LOG_MODULE, "buffer103: %s received without active type-103 stream",
                 methodName);
        if (inactive) *inactive = 1;
        return 0;
    }

    body = *(const uint8_t * const *)((const uint8_t *)request +
                                      profile->httpBodyPointerOffset);
    bodyLength = *(const uint32_t *)((const uint8_t *)request +
                                     profile->httpBodyLengthOffset);
    if (!body || bodyLength == 0 || bodyLength > SPA_103_MAX_MAGIC_COOKIE_BODY_SIZE) {
        LOG_ERROR(LOG_MODULE, "buffer103: invalid %s body length=%u",
                  methodName, (unsigned)bodyLength);
        return 0;
    }

    plist = spa103_cf_create_plist_bytes(body, bodyLength, 0,
                                          spa103_cf_dictionary_type_id(), &err);
    if (!plist || err) {
        if (plist) cfa_rel(plist);
        LOG_ERROR(LOG_MODULE, "buffer103: cannot parse %s binary plist err=%d",
                  methodName, (int)err);
        return 0;
    }

    snprintf(captureKind, sizeof(captureKind), "%u_%s", (unsigned)number, methodName);
    spa_write_control_plist(plist, captureKind, sequence);
    if (sessionSequence) *sessionSequence = sequence;
    if (requestNumber) *requestNumber = number;
    if (receiverGeneration) *receiverGeneration = generation;
    return plist;
}

/* Match AirPlaySupport _APSAudioTransportTimeUtilsDecodeFromRequestResponseDictionary:
 * iOS emits only the active variant — media time (valueKey, scaleKey with scale > 0) for
 * type 2, or rtpKey in [0, UINT32_MAX] for type 1 — never both simultaneously.  If either
 * media-time key is present, it takes precedence and an invalid scale <= 0 is rejected
 * without falling back to rtpKey (so FLUSH with scale=0 still returns invalid). */
static int spa103_read_transport_time(const void *dict, const char *rtpKey,
                                      const char *valueKey, const char *scaleKey,
                                      spa103_transport_time_t *out)
{
    spa103_transport_time_t value;
    int valState, scaleState;

    memset(&value, 0, sizeof(value));
    valState = spa_cf_try_get_i64(dict, valueKey, &value.mediaTimeValue);
    scaleState = spa_cf_try_get_i64(dict, scaleKey, &value.mediaTimeScale);
    if (valState != 0 || scaleState != 0) {
        if (valState != 1 || scaleState != 1 ||
            value.mediaTimeScale <= 0 || value.mediaTimeScale > INT32_MAX)
            return 0;
        if (!spa_cf_get_i64(dict, rtpKey, &value.rtpTime) ||
            (uint64_t)value.rtpTime > UINT32_MAX)
            value.rtpTime = spa103_media_time_to_rtp(value.mediaTimeValue,
                                                      value.mediaTimeScale);
        value.valid = 1;
        *out = value;
        return 1;
    }
    if (spa_cf_get_i64(dict, rtpKey, &value.rtpTime) &&
        (uint64_t)value.rtpTime <= UINT32_MAX) {
        value.mediaTimeValue = 0;
        value.mediaTimeScale = 0;
        value.valid = 1;
        *out = value;
        return 1;
    }
    return 0;
}

/* Pioneer ConvertMediaTimeToSampleTime computes floor(mediaValue/mediaScale*sampleRate) modulo
 * 2^32. Live hardware closes this exactly: 46670057988423/1e9 at 48 kHz becomes 0x85862bdf, the
 * media-time value in the first APAP fixed header. Avoid floating point while preserving that
 * quotient/remainder result across both positive and negative media timelines. */
static int64_t spa103_media_time_to_rtp(int64_t mediaValue, int64_t mediaScale)
{
    uint64_t whole, remainder, samples;

    if (mediaScale <= 0 || mediaScale > INT32_MAX) return 0;
    if (mediaValue < 0) {
        uint64_t mag = UINT64_C(0) - (uint64_t)mediaValue;
        uint64_t s = (uint64_t)mediaScale;
        uint64_t num;
        whole = mag / s;
        remainder = mag % s;
        num = remainder * SPA_SR;
        samples = whole * SPA_SR + num / s + (num % s != 0u ? 1u : 0u);
        return (int64_t)(uint32_t)(0u - (uint32_t)samples);
    }
    whole = (uint64_t)mediaValue / (uint64_t)mediaScale;
    remainder = (uint64_t)mediaValue % (uint64_t)mediaScale;
    samples = whole * SPA_SR + (remainder * SPA_SR) / (uint64_t)mediaScale;
    return (int64_t)(uint32_t)samples;
}

/* Validate and decode one side (from or until) of a FLUSHBUFFERED plist.
 * Returns 0 on valid/absent/explicit-zero-scale, -1 on any malformed component
 * (non-integer field, out-of-range 24-bit seq or 32-bit RTP, half-present media
 * time, or scale outside [1, INT32_MAX] other than explicit scale==0 with integer
 * value). Never lets a malformed lower bound silently degrade into a prefix cut. */
static int spa103_parse_flush_side(const void *dict,
                                   const char *seqKey, const char *rtpKey,
                                   const char *valueKey, const char *scaleKey,
                                   int *haveSeqOut, int64_t *seqOut,
                                   int *haveTimeOut, spa103_transport_time_t *timeOut,
                                   int *zeroScaleOut)
{
    int seqS, valS, scaleS, rtpS;
    int64_t seq = 0, val = 0, scale = 0, rtp = 0;

    *haveSeqOut = 0;
    *seqOut = 0;
    *haveTimeOut = 0;
    memset(timeOut, 0, sizeof(*timeOut));
    *zeroScaleOut = 0;

    seqS = spa_cf_try_get_strict_i64(dict, seqKey, &seq);
    if (seqS == -1) return -1;
    if (seqS == 1) {
        if (seq < 0 || seq > INT64_C(0x00ffffff)) return -1;
        *haveSeqOut = 1;
        *seqOut = seq;
    }

    rtpS = spa_cf_try_get_strict_i64(dict, rtpKey, &rtp);
    if (rtpS == -1) return -1;
    if (rtpS == 1 && (rtp < 0 || (uint64_t)rtp > UINT32_MAX))
        return -1;

    valS = spa_cf_try_get_strict_i64(dict, valueKey, &val);
    scaleS = spa_cf_try_get_strict_i64(dict, scaleKey, &scale);
    if (valS != 0 || scaleS != 0) {
        if (valS != 1 || scaleS != 1) return -1;
        if (scale == 0) {
            *zeroScaleOut = 1;
            return 0;
        }
        if (scale < 0 || scale > INT32_MAX) return -1;
        timeOut->mediaTimeValue = val;
        timeOut->mediaTimeScale = scale;
        if (rtpS == 1)
            timeOut->rtpTime = rtp;
        else
            timeOut->rtpTime = spa103_media_time_to_rtp(val, scale);
        timeOut->valid = 1;
        *haveTimeOut = 1;
        return 0;
    }

    if (rtpS == 1) {
        timeOut->rtpTime = rtp;
        timeOut->mediaTimeValue = 0;
        timeOut->mediaTimeScale = 0;
        timeOut->valid = 1;
        *haveTimeOut = 1;
    }
    return 0;
}

static int spa103_read_network_time(const void *dict, const char *prefix,
                                    spa103_network_time_t *out)
{
    spa103_network_time_t value;
    char secsKey[64], fracKey[64], timelineKey[80], flagsKey[64];

    memset(&value, 0, sizeof(value));
    snprintf(secsKey, sizeof(secsKey), "%sSecs", prefix);
    snprintf(fracKey, sizeof(fracKey), "%sFrac", prefix);
    snprintf(timelineKey, sizeof(timelineKey), "%sTimelineID", prefix);
    snprintf(flagsKey, sizeof(flagsKey), "%sFlags", prefix);
    if (!spa_cf_get_i64(dict, secsKey, &value.secs) ||
        !spa_cf_get_i64(dict, fracKey, &value.frac) ||
        !spa_cf_get_i64(dict, timelineKey, &value.timelineID) ||
        !spa_cf_get_i64(dict, flagsKey, &value.flags))
        return 0;
    value.valid = 1;
    *out = value;
    return 1;
}

/* Emit only the active APSAudioTransportTime variant: iOS ignores rtpKey when media keys
 * are present and rejects scale == 0 without falling back to rtpKey. */
static int spa103_set_transport_time(void *dict, const char *rtpKey,
                                     const char *valueKey, const char *scaleKey,
                                     const spa103_transport_time_t *value)
{
    if (value->mediaTimeScale > 0)
        return spa103_response_set_i64(dict, valueKey, value->mediaTimeValue) ||
               spa103_response_set_i64(dict, scaleKey, value->mediaTimeScale) ? -1 : 0;
    return spa103_response_set_i64(dict, rtpKey, (int64_t)(uint32_t)value->rtpTime) ? -1 : 0;
}

static int spa103_set_network_time(void *dict, const char *prefix,
                                   const spa103_network_time_t *value)
{
    char secsKey[64], fracKey[64], timelineKey[80], flagsKey[64];

    snprintf(secsKey, sizeof(secsKey), "%sSecs", prefix);
    snprintf(fracKey, sizeof(fracKey), "%sFrac", prefix);
    snprintf(timelineKey, sizeof(timelineKey), "%sTimelineID", prefix);
    snprintf(flagsKey, sizeof(flagsKey), "%sFlags", prefix);
    return spa103_response_set_i64(dict, secsKey, value->secs) ||
           spa103_response_set_i64(dict, fracKey, value->frac) ||
           spa103_response_set_i64(dict, timelineKey, value->timelineID) ||
           spa103_response_set_i64(dict, flagsKey, value->flags) ? -1 : 0;
}

static void spa103_make_fallback_network_time_at(spa103_network_time_t *value,
                                                 uint32_t leadMs)
{
    struct timespec now;
    uint64_t totalNs, unixSeconds, fraction;

    if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
        now.tv_sec = 0;
        now.tv_nsec = 0;
    }
    totalNs = (uint64_t)now.tv_nsec + (uint64_t)leadMs * UINT64_C(1000000);
    /* AirTunesTime.secs is Unix seconds since 1970 (int32_t) and frac is 1/2^64
     * (AirTunesClock.h:82-83, AirTunesClock.c:222), matching the live AirTunesClock path. */
    unixSeconds = (uint64_t)now.tv_sec + totalNs / UINT64_C(1000000000);
    fraction = (totalNs % UINT64_C(1000000000)) *
               (UINT64_C(0xFFFFFFFFFFFFFFFF) / UINT64_C(1000000000));
    memset(value, 0, sizeof(*value));
    value->valid = 1;
    value->secs = (int64_t)(int32_t)(uint32_t)unixSeconds;
    value->frac = (int64_t)fraction;
}

/* Pioneer ReturnAnchorForRTP anchors playback 150 ms in the future on the receiver's synchronized
 * AirTunes clock. The profiled target already owns the same NTP clock for the stock session; reuse it so
 * the sender sees the actual negotiated timeline instead of the previous timelineID=0 wall-clock
 * placeholder. AirTunesClock_Create receives session+0x13d0 as an output slot and stock callers
 * load the resulting clock pointer from that slot. The private session offset is protected by the
 * same exact-image fingerprint as the buffered HTTP dispatcher. */
static int spa103_get_session_network_time_at(void *session,
                                              spa103_network_time_t *value,
                                              uint32_t leadMs)
{
    const spa103_private_profile_t *profile = spa103_private_profile();
    spa103_air_tunes_time_t synchronized;
    void *clock;
    uint64_t anchorTicks;

    if (!profile || !session || !value || !spa103_up_ticks || !spa103_milliseconds_to_up_ticks ||
        !spa103_clock_get_near_ticks)
        return 0;
    clock = *(void **)((uint8_t *)session + profile->sessionClockOffset);
    if (!clock) return 0;

    memset(&synchronized, 0, sizeof(synchronized));
    anchorTicks = spa103_up_ticks() +
                  (leadMs ? spa103_milliseconds_to_up_ticks((uint64_t)leadMs) : 0u);
    spa103_clock_get_near_ticks(clock, &synchronized, anchorTicks);

    memset(value, 0, sizeof(*value));
    value->valid = 1;
    value->secs = (int64_t)(int32_t)synchronized.secs;
    value->frac = (int64_t)synchronized.frac;
    value->timelineID = 0;
    value->flags = 0;
    return 1;
}

static uint32_t spa103_set_rate_anchor_lead_ms(uint32_t generation)
{
    uint32_t hwMs = (uint32_t)(SPA_103_QSA_HARDWARE_LATENCY_MS + SPA_103_CSD_DSP_LATENCY_MS);
    size_t fill = 0, target = 0, need = 0;
    int primed = 0;

    if (!spa103_report_real_latency_enabled()) return SPA_103_ANCHOR_LEAD_MS;
    pthread_mutex_lock(&spa103_render.lock);
    if (generation && spa103_render.generation == generation) {
        primed = spa103_render.primed;
        if (!primed) {
            fill = spa103_render.fill;
            target = spa103_render.primeTargetFrames ? spa103_render.primeTargetFrames
                                                     : spa103_prime_frames();
        }
    }
    pthread_mutex_unlock(&spa103_render.lock);
    if (!primed && target > fill) need = target - fill;
    return (uint32_t)(((uint64_t)need * UINT64_C(1000) + SPA_SR / 2u) / SPA_SR) + hwMs;
}

/* Compute either the currently sounding speaker timeline position (futureFirstAvailable == 0)
 * or the next unplayed sample boundary for pause/resume (futureFirstAvailable != 0) from live
 * QSA commits and hardware queue depth. Caller must NOT hold spa103_lock or spa103_render.lock. */
static int spa103_live_anchor_snapshot(uint32_t generation,
                                       const spa103_transport_time_t *baseAnchor,
                                       int futureFirstAvailable,
                                       spa103_transport_time_t *out,
                                       int *isLiveOut)
{
    int haveCommitted = 0, qsaDrained = 1, playing = 0, isApap = 0, apapSeedPruned = 0;
    uint32_t lastCommitted = 0, currentPacketRTP = 0, availHeadRTP = 0;
    uint64_t lastCommitNs = 0, framesOut = 0;
    uint64_t qsaSpanTotal = 0;
    uint32_t qsaSpanCount = 0;
    struct {
        uint32_t frames;
        uint32_t startRTP;
        uint8_t mediaValid;
    } qsaSpans[32];
    size_t fill = 0, cap = 0, offset = 0;
    int haveAvailHead = 0, haveLive = 0;
    uint32_t liveRTP = 0;
    spa103_transport_time_t apapSeed = { 0 };
    const spa103_transport_time_t *effBase;

    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (isLiveOut) *isLiveOut = 0;

    pthread_mutex_lock(&spa103_render.lock);
    if (!generation || spa103_render.generation != generation) {
        pthread_mutex_unlock(&spa103_render.lock);
        return 0;
    }
    haveCommitted = spa103_render.haveCommittedRTP;
    lastCommitted = spa103_render.lastCommittedRTP;
    currentPacketRTP = spa103_render.currentPacketRTP;
    lastCommitNs = spa103_render.lastCommitNs;
    qsaDrained = spa103_render.qsaDrained;
    framesOut = spa103_render.framesOut;
    fill = spa103_render.fill;
    isApap = spa103_render.packetFormatAPAP;
    apapSeed = spa103_render.apapSeed;
    apapSeedPruned = spa103_render.apapSeedPruned;
    playing = spa_apap_lifecycle_playing(&spa103_render.lifecycle);
    qsaSpanCount = spa103_render.qsaSpanCount;
    qsaSpanTotal = spa103_render.qsaSpanTotalFrames;
    if (qsaSpanCount > 0u) {
        const uint32_t kCap = (uint32_t)(sizeof(qsaSpans) / sizeof(qsaSpans[0]));
        uint32_t si;
        if (qsaSpanCount > kCap) qsaSpanCount = kCap;
        for (si = 0; si < qsaSpanCount; si++) {
            uint32_t src = (spa103_render.qsaSpanHead + si) % kCap;
            qsaSpans[si].frames = spa103_render.qsaSpans[src].frames;
            qsaSpans[si].startRTP = spa103_render.qsaSpans[src].startRTP;
            qsaSpans[si].mediaValid = spa103_render.qsaSpans[src].mediaValid;
        }
    }
    cap = spa103_ring_frames();
    if (fill > 0 && spa103_render.ringRTP && cap > 0) {
        for (offset = 0; offset < fill; offset++) {
            size_t slot = (spa103_render.head + offset) % cap;
            uint32_t pktRTP;
            if (spa103_render.ringMediaValid && !spa103_render.ringMediaValid[slot])
                continue;
            pktRTP = spa103_render.ringRTP[slot];
            if (spa103_render.ringSampleOffset) {
                availHeadRTP = pktRTP + spa103_render.ringSampleOffset[slot];
            } else if (haveCommitted && pktRTP == currentPacketRTP) {
                availHeadRTP = lastCommitted;
            } else {
                availHeadRTP = pktRTP;
            }
            haveAvailHead = 1;
            break;
        }
    }
    if (!haveAvailHead && spa103_render.sessionDelayFrames > 0u &&
        spa103_render.nativeClockFill > 0u) {
        uint32_t D = spa103_render.sessionDelayFrames;
        uint32_t dfill = spa103_render.nativeClockFill;
        uint32_t k, start;
        if (D > SPA_HEIGHT51_MAX_DELAY_FRAMES) D = SPA_HEIGHT51_MAX_DELAY_FRAMES;
        if (dfill > D) dfill = D;
        start = (spa103_render.nativeClockPos + D - dfill) % D;
        for (k = 0; k < dfill; k++) {
            uint32_t slot = (start + k) % D;
            if (!spa103_render.delayTagPruned[slot] &&
                spa103_render.delayLane[slot] != (uint8_t)SPA_DELAY_LANE_NONE) {
                availHeadRTP = spa103_render.delayTagRtp[slot] +
                               spa103_render.delayTagOffset[slot];
                haveAvailHead = 1;
                break;
            }
        }
    }
    if (!haveAvailHead && spa_apap_lifecycle_head_rtp(&spa103_render.lifecycle, &availHeadRTP)) {
        haveAvailHead = 1;
    }
    pthread_mutex_unlock(&spa103_render.lock);

    if (futureFirstAvailable) {
        if (haveAvailHead) {
            liveRTP = availHeadRTP;
            haveLive = 1;
        } else if (haveCommitted && framesOut > 0) {
            liveRTP = lastCommitted;
            haveLive = 1;
        }
    } else if (haveCommitted && framesOut > 0) {
        uint64_t qsaMax = (uint64_t)SPA_PCM_SINK_MIN_FRAGS * SPA_PCM_SINK_PERIOD_FRAMES;
        if (qsaDrained) {
            liveRTP = lastCommitted;
            haveLive = 1;
        } else if (qsaSpanCount > 0u && qsaSpanTotal > 0u) {
            uint64_t elapsedFrames = 0u;
            uint64_t rem, skip, acc = 0u;
            uint32_t si;
            if (playing && lastCommitNs > 0) {
                uint64_t nowNs = spa_monotonic_ns();
                uint64_t dtNs = nowNs > lastCommitNs ? (nowNs - lastCommitNs) : 0u;
                elapsedFrames = (dtNs * SPA_SR) / UINT64_C(1000000000);
            }
            rem = qsaSpanTotal > elapsedFrames ? (qsaSpanTotal - elapsedFrames) : 0u;
            if (rem == 0u) {
                liveRTP = lastCommitted;
                haveLive = 1;
            } else {
                skip = qsaSpanTotal - rem;
                for (si = 0; si < qsaSpanCount; si++) {
                    if (skip < acc + qsaSpans[si].frames) {
                        uint32_t inSpan = (uint32_t)(skip - acc);
                        if (qsaSpans[si].mediaValid) {
                            liveRTP = qsaSpans[si].startRTP + inSpan;
                            haveLive = 1;
                        } else {
                            uint32_t sj;
                            for (sj = si + 1u; sj < qsaSpanCount; sj++) {
                                if (qsaSpans[sj].mediaValid) {
                                    liveRTP = qsaSpans[sj].startRTP;
                                    haveLive = 1;
                                    break;
                                }
                            }
                            if (!haveLive) {
                                liveRTP = lastCommitted;
                                haveLive = 1;
                            }
                        }
                        break;
                    }
                    acc += qsaSpans[si].frames;
                }
                if (!haveLive) {
                    liveRTP = lastCommitted;
                    haveLive = 1;
                }
            }
        } else {
            uint64_t qsaFrames = framesOut < qsaMax ? framesOut : qsaMax;
            if (playing && qsaFrames > 0 && lastCommitNs > 0) {
                uint64_t nowNs = spa_monotonic_ns();
                uint64_t dtNs = nowNs > lastCommitNs ? (nowNs - lastCommitNs) : 0u;
                uint64_t elapsedFrames = (dtNs * SPA_SR) / UINT64_C(1000000000);
                qsaFrames = qsaFrames > elapsedFrames ? (qsaFrames - elapsedFrames) : 0u;
            }
            liveRTP = lastCommitted - (uint32_t)qsaFrames;
            haveLive = 1;
        }
    } else if (haveAvailHead) {
        liveRTP = availHeadRTP;
        haveLive = 1;
    }

    if (!haveLive) {
        if (baseAnchor && baseAnchor->valid) {
            if (isApap && baseAnchor->mediaTimeScale <= 0) {
                /* APAP hoses reject type-1 RTP replies: normalize an RTP-only
                 * prefix anchor into type 2 using apapSeed or 48 kHz scale. */
                liveRTP = (uint32_t)baseAnchor->rtpTime;
                out->valid = 1;
                out->rtpTime = (int64_t)liveRTP;
                if (apapSeed.valid && apapSeed.mediaTimeScale > 0) {
                    int64_t delta = (int64_t)(int32_t)(liveRTP - (uint32_t)apapSeed.rtpTime);
                    int64_t sec = delta / (int64_t)SPA_SR;
                    int64_t rem = delta % (int64_t)SPA_SR;
                    int64_t offset64 = sec * apapSeed.mediaTimeScale +
                                       (rem * apapSeed.mediaTimeScale) / (int64_t)SPA_SR;
                    if (offset64 > 0 && apapSeed.mediaTimeValue > INT64_MAX - offset64)
                        out->mediaTimeValue = INT64_MAX;
                    else if (offset64 < 0 && apapSeed.mediaTimeValue < INT64_MIN - offset64)
                        out->mediaTimeValue = INT64_MIN;
                    else
                        out->mediaTimeValue = apapSeed.mediaTimeValue + offset64;
                    out->mediaTimeScale = apapSeed.mediaTimeScale;
                } else {
                    out->mediaTimeValue = (int64_t)liveRTP;
                    out->mediaTimeScale = SPA_SR;
                }
                return 1;
            }
            *out = *baseAnchor;
            return 1;
        }
        if (isApap && apapSeed.valid && !apapSeedPruned) {
            *out = apapSeed;
            return 1;
        }
        return 0;
    }

    out->valid = 1;
    out->rtpTime = (int64_t)(uint32_t)liveRTP;
    effBase = baseAnchor;
    if (isApap && effBase && effBase->valid && effBase->mediaTimeScale <= 0)
        effBase = 0;
    if ((!effBase || !effBase->valid) && isApap && apapSeed.valid)
        effBase = &apapSeed;
    if (effBase && effBase->valid && effBase->mediaTimeScale > 0) {
        int64_t delta = (int64_t)(int32_t)(liveRTP - (uint32_t)effBase->rtpTime);
        int64_t sec = delta / (int64_t)SPA_SR;
        int64_t rem = delta % (int64_t)SPA_SR;
        int64_t offset64 = sec * effBase->mediaTimeScale +
                           (rem * effBase->mediaTimeScale) / (int64_t)SPA_SR;
        if (offset64 > 0 && effBase->mediaTimeValue > INT64_MAX - offset64)
            out->mediaTimeValue = INT64_MAX;
        else if (offset64 < 0 && effBase->mediaTimeValue < INT64_MIN - offset64)
            out->mediaTimeValue = INT64_MIN;
        else
            out->mediaTimeValue = effBase->mediaTimeValue + offset64;
        out->mediaTimeScale = effBase->mediaTimeScale;
    } else if (isApap) {
        /* APAP hoses reject type-1 RTP replies in iOS hoseSBAR_getMediaTimeForRTPTime;
         * stay type 2 even if no anchor or APAP packet seed has been recorded yet. */
        out->mediaTimeValue = (int64_t)(uint32_t)liveRTP;
        out->mediaTimeScale = SPA_SR;
    } else {
        /* Raw 32-bit RTP timestamp without a media-time anchor: stay type 1 (RTP)
         * so iOS keeps RTP rollover/epoch translation instead of treating it as CMTime. */
        out->mediaTimeValue = 0;
        out->mediaTimeScale = 0;
    }
    if (isLiveOut) *isLiveOut = 1;
    return 1;
}

/* The selected profile's private SETUP/info helper is the stock, already-reviewed path that
 * serializes a CFLite dictionary as application/x-apple-binary-plist and initializes the response
 * with the request's RTSP/HTTP version. The surrounding callback fingerprint must match before the
 * pointer is published. */
static int spa103_send_http_plist(void *connection, void *request, void *plist)
{
    int bodyErr = 0;
    int status;

    if (!spa103_http_set_plist_response || !plist)
        return spa103_send_http_status(connection, 500);
    status = spa103_http_set_plist_response(connection, request, plist, &bodyErr);
    if (status != 200 || bodyErr) {
        LOG_ERROR(LOG_MODULE,
                  "buffer103: binary-plist response build failed status=%d err=%d",
                  status, bodyErr);
        return spa103_send_http_status(connection, status == 200 ? 500 : status);
    }
    return spa103_http_send_response(connection);
}

enum spa103_control_method {
    SPA103_CONTROL_NONE = 0,
    SPA103_CONTROL_GET_ANCHOR,
    SPA103_CONTROL_SET_RATE,
    SPA103_CONTROL_SET_RATE_ANCHOR,
    SPA103_CONTROL_FLUSH
};

/* Under spa103_lock, after checking the active generation. Invalidate
 * buffered Playing once, on pause or on teardown without a prior pause.
 * A late selective teardown must preserve a new realtime Playing event. */
static void spa103_set_receiver_rate_locked(int64_t rate)
{
    if (spa103_receiver.rate == 1 && rate == 0)
        spa_rt_clear_playback();
    spa103_receiver.rate = rate;
}

static int spa103_process_buffered_control(void *connection, void *request,
                                           enum spa103_control_method method,
                                           const char *methodName)
{
    void *params = 0, *response = 0;
    spa103_transport_time_t anchor, firstAudible, fromTime, untilTime;
    spa103_network_time_t networkTime;
    spa_apap_flush_range_t flushRange;
    int64_t rate = 0, fromSeq = 0, untilSeq = 0;
    uint32_t sequence = 0, requestNumber = 0, generation = 0;
    int haveFromSeq = 0, haveUntilSeq = 0;
    int haveFromTime = 0, haveUntilTime = 0;
    int status = 200;
    int result, current = 0, stale = 0, inactive = 0;
    char responseKind[96];

    memset(&anchor, 0, sizeof(anchor));
    memset(&firstAudible, 0, sizeof(firstAudible));
    memset(&fromTime, 0, sizeof(fromTime));
    memset(&untilTime, 0, sizeof(untilTime));
    memset(&networkTime, 0, sizeof(networkTime));
    memset(&flushRange, 0, sizeof(flushRange));

    params = spa103_parse_control_plist(request, methodName, &sequence, &requestNumber,
                                       &generation, &inactive);
    if (!params) {
        /* A verb that arrives while the receiver is stopping, failed, joining
         * or already gone is late, not malformed: the stream it addressed is
         * over.  It gets the same acknowledge-and-discard as a superseded
         * command below and as SETMAGICCOOKIE in this state; a 400 on the
         * control connection is how the isMedia bug restarted CarPlay. */
        if (inactive) {
            STATE_TRACE("BUFFERED_CONTROL", "method=%s action=discard_inactive http_status=200",
                        methodName);
            return spa103_send_http_status(connection, 200);
        }
        STATE_TRACE("BUFFERED_CONTROL",
                    "method=%s action=parse_reject http_status=400",
                    methodName);
        return spa103_send_http_status(connection, 400);
    }

    if (method == SPA103_CONTROL_GET_ANCHOR || method == SPA103_CONTROL_SET_RATE ||
        method == SPA103_CONTROL_SET_RATE_ANCHOR) {
        if (!spa_cf_get_i64(params, "rate", &rate)) {
            status = 400;
            goto done;
        }
    }

    switch (method) {
        case SPA103_CONTROL_SET_RATE_ANCHOR:
            {
            int haveAnchor = 0, haveFirstAudible = 0, haveNetworkTime = 0;
            if (rate == 1) {
                /* A resume that we cannot fully parse must still resume.  Rejecting it with 400
                 * leaves `playing` at zero and the session silent until the user presses pause
                 * and play, which is exactly the "sometimes no sound after changing track"
                 * symptom: the anchor only positions the timeline, while audibility depends on
                 * nothing but the rate.  Take what parsed, note what did not, and play. */
                haveAnchor = spa103_read_transport_time(params, "rtpTime",
                                                        "mediaTimeValue",
                                                        "mediaTimeScale", &anchor);
                haveFirstAudible = spa103_read_transport_time(
                    params, "firstAudibleRTPTime", "firstAudibleMediaTimeValue",
                    "firstAudibleMediaTimeScale", &firstAudible);
                haveNetworkTime = spa103_read_network_time(params, "networkTime",
                                                           &networkTime);
                if (!haveAnchor || !haveFirstAudible || !haveNetworkTime)
                    LOG_WARN(LOG_MODULE,
                             "buffer103: %s[%u] rate=1 with an incomplete anchor "
                             "(anchor=%d firstAudible=%d networkTime=%d); resuming anyway",
                             methodName, (unsigned)requestNumber, anchor.valid,
                             firstAudible.valid, networkTime.valid);
            }
            pthread_mutex_lock(&spa103_lock);
            if (spa103_receiver.session && !spa103_receiver.stop &&
                spa103_receiver.sequence == sequence &&
                spa103_receiver.generation == generation) {
                current = 1;
                spa103_set_receiver_rate_locked(rate);
                if (rate == 1) {
                    if (haveAnchor) spa103_receiver.anchor = anchor;
                    if (haveFirstAudible) spa103_receiver.firstAudible = firstAudible;
                    if (haveNetworkTime) spa103_receiver.networkTime = networkTime;
                }
            }
            pthread_mutex_unlock(&spa103_lock);
            if (!current || !spa103_render_set_rate(generation, rate)) {
                stale = 1;
                goto done;
            }
            if (rate == 0) {
                spa103_transport_time_t firstAvail;
                spa103_transport_time_t baseCopy = { 0 };
                int liveOk = 0;

                pthread_mutex_lock(&spa103_lock);
                baseCopy = spa103_receiver.anchor;
                pthread_mutex_unlock(&spa103_lock);
                if (spa103_live_anchor_snapshot(generation, &baseCopy, 1,
                                                &firstAvail, &liveOk) &&
                    firstAvail.valid) {
                    response = cfa_dictm(0, 0, cfa_dk_cb, cfa_dv_cb);
                    if (!response ||
                        spa103_set_transport_time(response, "firstAvailableSampleTS",
                                                  "firstAvailableMediaTimeValue",
                                                  "firstAvailableMediaTimeScale",
                                                  &firstAvail) != 0) {
                        status = 500;
                        goto done;
                    }
                    anchor = firstAvail;
                }
            }
            LOG_WARN(LOG_MODULE,
                     "buffer103: %s[%u] ACK rate=%lld rtp=%lld media=%lld/%lld "
                     "firstAudible=%lld timeline=%lld",
                     methodName, (unsigned)requestNumber, (long long)rate,
                     (long long)anchor.rtpTime, (long long)anchor.mediaTimeValue,
                     (long long)anchor.mediaTimeScale, (long long)firstAudible.rtpTime,
                     (long long)networkTime.timelineID);
            /* Apple's receiver sends an empty 200 on rate=1 and firstAvailable on rate=0. */
            }
            break;

        case SPA103_CONTROL_SET_RATE:
            {
                int haveInputAnchor = 0, isLive = 0, isApap = 0;
                uint32_t leadMs = 0;
                spa103_transport_time_t baseAnchor = { 0 };
                void *sessionPtr = 0;

                if (rate == 1) {
                    /* The live iOS 27 hose emitted only mediaTimeValue/mediaTimeScale here. Apple's
                     * CFDictionaryGetAudioTransportTime accepts that valid media-time form with an
                     * absent RTP component; its sender-side serializer omits invalid rtpTime.
                     * As above: an unparseable anchor is not a reason to refuse to play. */
                    if (spa103_read_transport_time(params, "rtpTime", "mediaTimeValue",
                                                   "mediaTimeScale", &anchor)) {
                        haveInputAnchor = 1;
                    } else {
                        LOG_WARN(LOG_MODULE,
                                 "buffer103: %s[%u] rate=1 without a usable transport time; "
                                 "resuming anyway", methodName, (unsigned)requestNumber);
                    }
                }
                pthread_mutex_lock(&spa103_lock);
                if (spa103_receiver.session && !spa103_receiver.stop &&
                    spa103_receiver.sequence == sequence &&
                    spa103_receiver.generation == generation) {
                    current = 1;
                    sessionPtr = spa103_receiver.session;
                    isApap = spa103_receiver.packetFormatAPAP;
                    spa103_set_receiver_rate_locked(rate);
                    if (rate == 1 && haveInputAnchor) spa103_receiver.anchor = anchor;
                    baseAnchor = spa103_receiver.anchor;
                }
                pthread_mutex_unlock(&spa103_lock);
                if (!current || !spa103_render_set_rate(generation, rate)) {
                    stale = 1;
                    goto done;
                }
                if (haveInputAnchor) {
                    leadMs = spa103_set_rate_anchor_lead_ms(generation);
                } else {
                    (void)spa103_live_anchor_snapshot(generation, &baseAnchor, 0,
                                                      &anchor, &isLive);
                    leadMs = isLive ? 0u : SPA_103_ANCHOR_LEAD_MS;
                }
                if (!anchor.valid) {
                    anchor.valid = 1;
                    if (isApap) anchor.mediaTimeScale = SPA_SR;
                }
                if (!spa103_get_session_network_time_at(sessionPtr, &networkTime, leadMs)) {
                    pthread_mutex_lock(&spa103_lock);
                    networkTime = spa103_receiver.networkTime;
                    pthread_mutex_unlock(&spa103_lock);
                    if (!networkTime.valid)
                        spa103_make_fallback_network_time_at(&networkTime, leadMs);
                } else {
                    pthread_mutex_lock(&spa103_lock);
                    if (spa103_receiver.generation == generation)
                        spa103_receiver.networkTime = networkTime;
                    pthread_mutex_unlock(&spa103_lock);
                }
                response = cfa_dictm(0, 0, cfa_dk_cb, cfa_dv_cb);
                if (!response ||
                    spa103_set_transport_time(response, "rtpTime", "mediaTimeValue",
                                              "mediaTimeScale", &anchor) != 0 ||
                    spa103_set_network_time(response, "networkTime", &networkTime) != 0 ||
                    spa103_response_set_i64(response, "status", 0) != 0) {
                    status = 500;
                    goto done;
                }
                LOG_WARN(LOG_MODULE,
                         "buffer103: %s[%u] ACK rate=%lld rtp=%lld anchor=%lld/%lld "
                         "network=%lld/%lld timeline=%lld flags=%lld",
                         methodName, (unsigned)requestNumber, (long long)rate,
                         (long long)anchor.rtpTime,
                         (long long)anchor.mediaTimeValue, (long long)anchor.mediaTimeScale,
                         (long long)networkTime.secs, (long long)networkTime.frac,
                         (long long)networkTime.timelineID, (long long)networkTime.flags);
            }
            break;

        case SPA103_CONTROL_GET_ANCHOR:
            {
                spa103_transport_time_t baseAnchor = { 0 };
                void *sessionPtr = 0;
                int isLive = 0, isApap = 0;

                pthread_mutex_lock(&spa103_lock);
                if (spa103_receiver.session && !spa103_receiver.stop &&
                    spa103_receiver.sequence == sequence &&
                    spa103_receiver.generation == generation) {
                    current = 1;
                    sessionPtr = spa103_receiver.session;
                    isApap = spa103_receiver.packetFormatAPAP;
                    baseAnchor = spa103_receiver.anchor;
                }
                pthread_mutex_unlock(&spa103_lock);
                if (!current) { stale = 1; goto done; }

                (void)spa103_live_anchor_snapshot(generation, &baseAnchor, 0,
                                                  &anchor, &isLive);
                if (!anchor.valid) {
                    anchor.valid = 1;
                    if (isApap) anchor.mediaTimeScale = SPA_SR;
                }
                if (!spa103_get_session_network_time_at(
                        sessionPtr, &networkTime,
                        isLive ? 0u : SPA_103_ANCHOR_LEAD_MS)) {
                    pthread_mutex_lock(&spa103_lock);
                    networkTime = spa103_receiver.networkTime;
                    pthread_mutex_unlock(&spa103_lock);
                    if (!networkTime.valid)
                        spa103_make_fallback_network_time_at(
                            &networkTime, isLive ? 0u : SPA_103_ANCHOR_LEAD_MS);
                } else {
                    pthread_mutex_lock(&spa103_lock);
                    if (spa103_receiver.generation == generation)
                        spa103_receiver.networkTime = networkTime;
                    pthread_mutex_unlock(&spa103_lock);
                }
                response = cfa_dictm(0, 0, cfa_dk_cb, cfa_dv_cb);
                if (!response ||
                    spa103_set_transport_time(response, "rtpTime", "mediaTimeValue",
                                              "mediaTimeScale", &anchor) != 0 ||
                    spa103_set_network_time(response, "networkTime", &networkTime) != 0 ||
                    spa103_response_set_i64(response, "status", 0) != 0) {
                    status = 500;
                    goto done;
                }
                LOG_WARN(LOG_MODULE,
                         "buffer103: %s[%u] ACK live=%d rate=%lld rtp=%lld anchor=%lld/%lld "
                         "network=%lld/%lld timeline=%lld flags=%lld",
                         methodName, (unsigned)requestNumber, isLive, (long long)rate,
                         (long long)anchor.rtpTime,
                         (long long)anchor.mediaTimeValue, (long long)anchor.mediaTimeScale,
                         (long long)networkTime.secs, (long long)networkTime.frac,
                         (long long)networkTime.timelineID, (long long)networkTime.flags);
            }
            break;

        case SPA103_CONTROL_FLUSH:
            {
                int fromZeroScale = 0, untilZeroScale = 0;
                if (spa103_parse_flush_side(
                        params, "flushFromSeq", "flushFromTS",
                        "flushFromMediaTimeValue", "flushFromMediaTimeScale",
                        &haveFromSeq, &fromSeq, &haveFromTime, &fromTime,
                        &fromZeroScale) != 0 ||
                    spa103_parse_flush_side(
                        params, "flushUntilSeq", "flushUntilTS",
                        "flushUntilMediaTimeValue", "flushUntilMediaTimeScale",
                        &haveUntilSeq, &untilSeq, &haveUntilTime, &untilTime,
                        &untilZeroScale) != 0) {
                    status = 400;
                    goto done;
                }
                /* At least one boundary must be present. Each side and each sequence/RTP
                 * component is optional; the live pause path carries only untilSeq +
                 * until media time.  Boundaries that are present with explicit media
                 * timescale 0 (and no malformed fields on either side) are a well-formed
                 * flush of nothing: acknowledge it. */
                if ((!haveFromSeq && !haveFromTime) && (!haveUntilSeq && !haveUntilTime)) {
                    if (fromZeroScale || untilZeroScale) {
                        LOG_WARN(LOG_MODULE,
                                 "buffer103: %s[%u] carries only invalid boundaries; "
                                 "acknowledged, nothing flushed",
                                 methodName, (unsigned)requestNumber);
                        goto done;
                    }
                    status = 400;
                    goto done;
                }
            }
            pthread_mutex_lock(&spa103_lock);
            if (spa103_receiver.session && !spa103_receiver.stop &&
                spa103_receiver.sequence == sequence &&
                spa103_receiver.generation == generation) {
                current = 1;
            }
            pthread_mutex_unlock(&spa103_lock);
            if (!current) { stale = 1; goto done; }
            flushRange.have_from_sequence = haveFromSeq;
            flushRange.from_sequence = (uint32_t)fromSeq;
            flushRange.have_until_sequence = haveUntilSeq;
            flushRange.until_sequence = (uint32_t)untilSeq;
            flushRange.have_from_rtp = haveFromTime;
            flushRange.from_rtp = (uint32_t)fromTime.rtpTime;
            flushRange.have_until_rtp = haveUntilTime;
            flushRange.until_rtp = (uint32_t)untilTime.rtpTime;
            {
                int flushRc = spa103_render_flush(generation, &flushRange);
                if (flushRc < 0) {
                    status = 500;
                    goto done;
                }
                if (flushRc == 0) {
                    stale = 1;
                    goto done;
                }
            }
            pthread_mutex_lock(&spa103_lock);
            if (spa103_receiver.session && !spa103_receiver.stop &&
                spa103_receiver.sequence == sequence &&
                spa103_receiver.generation == generation) {
                if (!haveFromSeq && !haveFromTime) {
                    if (haveUntilTime)
                        spa103_receiver.anchor = untilTime;
                    else
                        memset(&spa103_receiver.anchor, 0, sizeof(spa103_receiver.anchor));
                }
            }
            pthread_mutex_unlock(&spa103_lock);
            response = cfa_dictm(0, 0, cfa_dk_cb, cfa_dv_cb);
            if (!response) {
                status = 500;
                goto done;
            }
            LOG_WARN(LOG_MODULE,
                     "buffer103: %s[%u] ACK fromSeq=%s%lld untilSeq=%s%lld "
                     "from=%s%lld/%lld until=%s%lld/%lld",
                     methodName, (unsigned)requestNumber, haveFromSeq ? "" : "absent/",
                     (long long)fromSeq, haveUntilSeq ? "" : "absent/",
                     (long long)untilSeq, haveFromTime ? "" : "absent/",
                     (long long)fromTime.mediaTimeValue, (long long)fromTime.mediaTimeScale,
                     haveUntilTime ? "" : "absent/",
                     (long long)untilTime.mediaTimeValue, (long long)untilTime.mediaTimeScale);
            break;

        default:
            status = 501;
            break;
    }

done:
    /* A parsed but superseded command is acknowledged and discarded. It must
     * not pause/flush the new renderer or turn reconnect into an HTTP failure. */
    if (stale)
        STATE_TRACE("BUFFERED_CONTROL_STALE", "method=%s setup_seq=%u generation=%u",
                    methodName, (unsigned)sequence, (unsigned)generation);
    if (status != 200) {
        LOG_ERROR(LOG_MODULE, "buffer103: %s[%u] rejected HTTP status=%d",
                  methodName, (unsigned)requestNumber, status);
        result = spa103_send_http_status(connection, status);
    } else if (response) {
        snprintf(responseKind, sizeof(responseKind), "%u_%s_response",
                 (unsigned)requestNumber, methodName);
        spa_write_control_plist(response, responseKind, sequence);
        result = spa103_send_http_plist(connection, request, response);
    } else {
        result = spa103_send_http_status(connection, 200);
    }
    if (response) cfa_rel(response);
    cfa_rel(params);
    if (method == SPA103_CONTROL_FLUSH) {
        STATE_TRACE("BUFFERED_CONTROL",
                    "method=%s setup_seq=%u request=%u http_status=%d send_result=%d "
                    "from_seq_present=%d from_seq=%lld until_seq_present=%d "
                    "until_seq=%lld from_time_present=%d until_time_present=%d "
                    "reprime_frames=%u",
                    methodName, (unsigned)sequence, (unsigned)requestNumber,
                    status, result, haveFromSeq, (long long)fromSeq,
                    haveUntilSeq, (long long)untilSeq,
                    haveFromTime, haveUntilTime,
                    spa103_reprime_frames());
    } else if (method == SPA103_CONTROL_SET_RATE ||
               method == SPA103_CONTROL_SET_RATE_ANCHOR) {
        STATE_TRACE("BUFFERED_CONTROL",
                    "method=%s setup_seq=%u request=%u http_status=%d "
                    "send_result=%d rate=%lld anchor_valid=%d rtp=%lld "
                    "media_value=%lld media_scale=%lld timeline=%lld",
                    methodName, (unsigned)sequence, (unsigned)requestNumber,
                    status, result, (long long)rate, anchor.valid,
                    (long long)anchor.rtpTime,
                    (long long)anchor.mediaTimeValue,
                    (long long)anchor.mediaTimeScale,
                    (long long)networkTime.timelineID);
    }
    return result;
}

/* Request callback installed only in a fingerprinted HTTPServer object. The request is already
 * fully read when this callback runs, so the binary-plist body lives at the same HTTPMessage fields
 * used by the stock POST/SET_PARAMETER handlers. */
static int spa103_http_process(void *connection, void *request)
{
    static const char cookieMethod[] = "SETMAGICCOOKIE";
    const spa103_private_profile_t *profile = spa103_private_profile();
    const uint8_t *method;
    const uint8_t *body;
    const uint8_t *cookieBytes;
    const char *controlMethodName = 0;
    enum spa103_control_method controlMethod = SPA103_CONTROL_NONE;
    uint32_t methodLength, bodyLength;
    void *plist = 0, *idKey = 0, *cookieKey = 0, *cookieData = 0;
    uint8_t *cookieCopy = 0;
    int64_t cookieID = 0;
    long cookieLength;
    int32_t err = 0;
    int status = 200;

    if (!profile || !request || !connection || !spa103_original_http_process)
        return kNotHandledErr;

    method = *(const uint8_t * const *)((const uint8_t *)request +
                                         profile->httpMethodPointerOffset);
    methodLength = *(const uint32_t *)((const uint8_t *)request +
                                       profile->httpMethodLengthOffset);
    if (!spa103_method_equal(method, methodLength, cookieMethod)) {
        if (spa103_method_equal(method, methodLength, "GETANCHOR")) {
            controlMethod = SPA103_CONTROL_GET_ANCHOR;
            controlMethodName = "GETANCHOR";
        } else if (spa103_method_equal(method, methodLength, "SETRATE")) {
            controlMethod = SPA103_CONTROL_SET_RATE;
            controlMethodName = "SETRATE";
        } else if (spa103_method_equal(method, methodLength, "SETRATEANCHORTIME")) {
            controlMethod = SPA103_CONTROL_SET_RATE_ANCHOR;
            controlMethodName = "SETRATEANCHORTIME";
        } else if (spa103_method_equal(method, methodLength, "FLUSHBUFFERED")) {
            controlMethod = SPA103_CONTROL_FLUSH;
            controlMethodName = "FLUSHBUFFERED";
        } else {
#if ENABLE_AUDIO_DIAGNOSTICS
            if (log_verbose() && method && methodLength > 0u && methodLength < 64u &&
                !spa103_method_equal(method, methodLength, "GET") &&
                !spa103_method_equal(method, methodLength, "POST") &&
                !spa103_method_equal(method, methodLength, "SETUP") &&
                !spa103_method_equal(method, methodLength, "TEARDOWN") &&
                !spa103_method_equal(method, methodLength, "RECORD") &&
                !spa103_method_equal(method, methodLength, "OPTIONS") &&
                !spa103_method_equal(method, methodLength, "FLUSH") &&
                !spa103_method_equal(method, methodLength, "GET_PARAMETER") &&
                !spa103_method_equal(method, methodLength, "SET_PARAMETER") &&
                !spa103_method_equal(method, methodLength, "ANNOUNCE") &&
                !spa103_method_equal(method, methodLength, "PAUSE")) {
                char mname[64];
                memcpy(mname, method, methodLength);
                mname[methodLength] = '\0';
                LOG_INFO(LOG_MODULE, "buffer103: passthrough method=%s",
                         spa_log_token(mname));
            }
#endif
            return spa103_original_http_process(connection, request);
        }
        if (!spa_probe103_mode())
            return spa103_original_http_process(connection, request);
        return spa103_process_buffered_control(connection, request, controlMethod,
                                               controlMethodName);
    }
    if (!spa_probe103_mode())
        return spa103_original_http_process(connection, request);

    body = *(const uint8_t * const *)((const uint8_t *)request +
                                      profile->httpBodyPointerOffset);
    bodyLength = *(const uint32_t *)((const uint8_t *)request +
                                     profile->httpBodyLengthOffset);
    if (!body || bodyLength == 0 || bodyLength > SPA_103_MAX_MAGIC_COOKIE_BODY_SIZE) {
        LOG_ERROR(LOG_MODULE, "buffer103: invalid SETMAGICCOOKIE body length=%u",
                  (unsigned)bodyLength);
        return spa103_send_http_status(connection, 400);
    }

    plist = spa103_cf_create_plist_bytes(body, bodyLength, 0,
                                          spa103_cf_dictionary_type_id(), &err);
    if (!plist || err) {
        status = 400;
        goto done;
    }
    idKey = cfa_str(0, "magicCookieID", SPA_CFENC_UTF8);
    cookieKey = cfa_str(0, "magicCookie", SPA_CFENC_UTF8);
    if (!idKey || !cookieKey) {
        status = 500;
        goto done;
    }

    err = 0;
    cookieID = cfa_dictgeti(plist, idKey, &err);
    if (err) {
        status = 400;
        goto done;
    }
    err = 0;
    cookieData = spa103_cf_dict_get_typed(plist, cookieKey,
                                           spa103_cf_data_type_id(), &err);
    if (!cookieData || err) {
        status = 400;
        goto done;
    }
    cookieLength = spa103_cf_data_length(cookieData);
    cookieBytes = spa103_cf_data_bytes(cookieData);
    if (cookieLength <= 0 || (unsigned long)cookieLength > SPA_103_MAX_MAGIC_COOKIE_SIZE ||
        !cookieBytes) {
        status = 400;
        goto done;
    }
    cookieCopy = (uint8_t *)malloc((size_t)cookieLength);
    if (!cookieCopy) {
        status = 500;
        goto done;
    }
    memcpy(cookieCopy, cookieBytes, (size_t)cookieLength);
    /* 1 = an existing id got new bytes (stored, decoder will rebuild): success.
     * Treating every non-zero as failure answered that replacement with 500. */
    if (spa103_store_magic_cookie(cookieID, cookieCopy, (size_t)cookieLength) < 0) {
        cookieCopy = 0; /* store helper consumed/freed ownership on every path */
        status = 500;
        goto done;
    }
    cookieCopy = 0;

done:
    free(cookieCopy);
    if (cookieKey) cfa_rel(cookieKey);
    if (idKey) cfa_rel(idKey);
    if (plist) cfa_rel(plist);
    if (status != 200)
        LOG_ERROR(LOG_MODULE, "buffer103: SETMAGICCOOKIE rejected HTTP status=%d err=%d",
                  status, err);
    return spa103_send_http_status(connection, status);
}

static int spa103_install_buffered_dispatcher(void)
{
    const spa103_private_profile_t *profile;
    uintptr_t ensureAddress, imageBase;
    void *outer, *server;
    void **callbackSlot;
    int installed = 0;

    pthread_mutex_lock(&spa103_http_lock);
    profile = spa103_private_profile();
    if (!profile || !spa_cf_resolve() || !spa103_resolve()) {
        LOG_ERROR(LOG_MODULE,
                  "buffer103: cannot resolve CFLite/HTTP runtime before dispatcher install");
        goto done;
    }
    ensureAddress = (uintptr_t)dlsym(RTLD_NEXT, "AirTunesServer_EnsureCreated");
    if (ensureAddress < profile->ensureCreatedVA) {
        LOG_ERROR(LOG_MODULE, "buffer103: AirTunesServer_EnsureCreated unavailable");
        goto done;
    }
    imageBase = ensureAddress - profile->ensureCreatedVA;
    if ((imageBase & 0xfffu) != 0 ||
        memcmp((const void *)(imageBase + profile->ensureCreatedVA),
               profile->ensureCreatedPrologue,
               sizeof(profile->ensureCreatedPrologue)) != 0 ||
        memcmp((const void *)(imageBase + profile->setPlistResponseVA),
               profile->setPlistResponsePrologue,
               sizeof(profile->setPlistResponsePrologue)) != 0) {
        LOG_ERROR(LOG_MODULE,
                  "buffer103: libairplay private dispatcher fingerprint mismatch; refusing patch");
        goto done;
    }
    spa103_http_set_plist_response = (spa_http_set_plist_response_t)
        (imageBase + profile->setPlistResponseVA);

    outer = *(void **)(imageBase + profile->serverGlobalVA);
    if (!outer || ((uintptr_t)outer & 3u) != 0) {
        LOG_ERROR(LOG_MODULE, "buffer103: AirTunes server object unavailable");
        goto done;
    }
    server = *(void **)outer;
    if (!server || ((uintptr_t)server & 3u) != 0) {
        LOG_ERROR(LOG_MODULE, "buffer103: HTTPServer object unavailable");
        goto done;
    }
    callbackSlot = (void **)((uint8_t *)server + profile->httpProcessSlotOffset);
    if (*callbackSlot == (void *)spa103_http_process && spa103_original_http_process) {
        spa103_http_process_slot = callbackSlot;
        installed = 1;
        goto done;
    }
    if (*callbackSlot != (void *)(imageBase + profile->httpProcessVA)) {
        /* Keep pairing/authentication and SETUP normalization outermost.
         * This framework API accepts only its own router with this exact
         * fingerprinted stock fallback. Never wrap an unknown callback. */
        spa103_original_http_process=(spa_http_process_t)(imageBase + profile->httpProcessVA);
        if (hook_http210_set_request_fallback(*callbackSlot,
                (void *)(imageBase + profile->httpProcessVA),spa103_http_process)) {
            spa103_http_process_slot=callbackSlot;
            LOG_WARN(LOG_MODULE,"buffer103: composed buffered RTSP dispatcher behind verified wireless router");
            installed=1;
            goto done;
        }
        LOG_ERROR(LOG_MODULE,
                  "buffer103: HTTPServer request slot mismatch actual=%p expected=%p; refusing patch",
                  *callbackSlot, (void *)(imageBase + profile->httpProcessVA));
        goto done;
    }

    spa103_original_http_process = (spa_http_process_t)*callbackSlot;
    __sync_synchronize();
    *callbackSlot = (void *)spa103_http_process;
    spa103_http_process_slot = callbackSlot;
    __sync_synchronize();
    LOG_WARN(LOG_MODULE,
             "buffer103: installed fingerprint-locked buffered RTSP dispatcher server=%p slot=%p",
             server, callbackSlot);
    installed = 1;

done:
    pthread_mutex_unlock(&spa103_http_lock);
    return installed;
}

/* AirTunesServer_EnsureCreated is called through libairplay's preemptible PLT. Install immediately
 * after the stock function creates its HTTPServer, before the first control connection copies the
 * server callback table. Installing later from type-103 SETUP is too late for that existing TCP
 * connection: hardware then receives APAP but none of SETMAGICCOOKIE/SETRATE* reaches our slot.
 *
 * Keep the wrapper for the dio_manager process lifetime. It delegates every stock verb byte-for-
 * byte and custom verbs additionally require SPATIAL_103, so type-100 PCM remains stock.
 */
typedef int (*spa_air_tunes_ensure_created_t)(void);

HOOK_EXPORT int AirTunesServer_EnsureCreated(void)
{
    static spa_air_tunes_ensure_created_t real_ensure_created;
    int err;

    if (!real_ensure_created)
        real_ensure_created = (spa_air_tunes_ensure_created_t)
            dlsym(RTLD_NEXT, "AirTunesServer_EnsureCreated");
    if (!real_ensure_created) {
        LOG_ERROR(LOG_MODULE, "buffer103: stock AirTunesServer_EnsureCreated unavailable");
        return kUnsupportedErr;
    }

    err = real_ensure_created();
    if (!err && spa_probe103_can_install_dispatcher() &&
        !spa103_install_buffered_dispatcher())
        LOG_ERROR(LOG_MODULE,
                  "buffer103: early RTSP dispatcher install failed; buffered audio unavailable");
    return err;
}

static int spa103_resolve(void)
{
    if (!spa103_srv_sockopen)
        spa103_srv_sockopen = (spa_srv_sockopen_t)dlsym(RTLD_DEFAULT, "ServerSocketOpen");
    if (!spa103_sock_accept)
        spa103_sock_accept = (spa_sock_accept_t)dlsym(RTLD_DEFAULT, "SocketAccept");
    if (!spa103_cf_create_plist_bytes)
        spa103_cf_create_plist_bytes =
            (spa_cf_create_plist_bytes_t)dlsym(RTLD_DEFAULT, "CFCreateWithPlistBytes");
    if (!spa103_cf_dictionary_type_id)
        spa103_cf_dictionary_type_id =
            (spa_cf_type_id_t)dlsym(RTLD_DEFAULT, "CFDictionaryGetTypeID");
    if (!spa103_cf_data_type_id)
        spa103_cf_data_type_id =
            (spa_cf_type_id_t)dlsym(RTLD_DEFAULT, "CFDataGetTypeID");
    if (!spa103_cf_dict_get_typed)
        spa103_cf_dict_get_typed =
            (spa_cf_dict_get_typed_t)dlsym(RTLD_DEFAULT, "CFDictionaryGetTypedValue");
    if (!spa103_cf_data_length)
        spa103_cf_data_length =
            (spa_cf_data_length_t)dlsym(RTLD_DEFAULT, "CFDataGetLength");
    if (!spa103_cf_data_bytes)
        spa103_cf_data_bytes =
            (spa_cf_data_bytes_t)dlsym(RTLD_DEFAULT, "CFDataGetBytePtr");
    if (!spa103_http_init_response)
        spa103_http_init_response =
            (spa_http_init_response_t)dlsym(RTLD_DEFAULT, "HTTPConnectionInitResponse");
    if (!spa103_http_send_response)
        spa103_http_send_response =
            (spa_http_send_response_t)dlsym(RTLD_DEFAULT, "HTTPConnectionSendResponse");
    if (!spa103_up_ticks)
        spa103_up_ticks = (spa_up_ticks_t)dlsym(RTLD_DEFAULT, "UpTicks");
    if (!spa103_milliseconds_to_up_ticks)
        spa103_milliseconds_to_up_ticks = (spa_milliseconds_to_up_ticks_t)
            dlsym(RTLD_DEFAULT, "MillisecondsToUpTicks");
    if (!spa103_clock_get_near_ticks)
        spa103_clock_get_near_ticks = (spa_air_tunes_clock_get_near_ticks_t)
            dlsym(RTLD_DEFAULT, "AirTunesClock_GetSynchronizedTimeNearUpTicks");
    if (!spa103_srv_sockopen || !spa103_sock_accept || !spa103_cf_create_plist_bytes ||
        !spa103_cf_dictionary_type_id || !spa103_cf_data_type_id ||
        !spa103_cf_dict_get_typed || !spa103_cf_data_length || !spa103_cf_data_bytes ||
        !spa103_http_init_response || !spa103_http_send_response || !spa103_up_ticks ||
        !spa103_milliseconds_to_up_ticks || !spa103_clock_get_near_ticks) {
        LOG_ERROR(LOG_MODULE,
                  "buffer103: socket/CFLite/HTTP symbols unavailable; receiver disabled");
        return 0;
    }
    return 1;
}

static int spa103_add_response_stream(void *response, void *streamDesc)
{
    void *key, *streams;

    key = cfa_str(0, "streams", SPA_CFENC_UTF8);
    if (!key) return -1;
    streams = cfa_dictget(response, key);
    if (streams) {
        cfa_arrapp(streams, streamDesc);
    } else {
        streams = cfa_arrm(0, 0, cfa_arr_cb);
        if (!streams) {
            cfa_rel(key);
            return -1;
        }
        cfa_arrapp(streams, streamDesc);
        cfa_dictset(response, key, streams);
        cfa_rel(streams);
    }
    cfa_rel(key);
    return 0;
}

static int spa103_response_set_i64(void *responseDesc, const char *name, int64_t value)
{
    int err;
    void *key = cfa_str(0, name, SPA_CFENC_UTF8);
    if (!key) return -1;
    err = cfa_dictseti(responseDesc, key, value);
    cfa_rel(key);
    return err ? -1 : 0;
}

static int spa103_audio_buffer_size(const void *requestStream)
{
    int64_t formatIndex = 0;
    int primaryIndex = spa_probe103_index();
    int extraIndex = spa_probe103_extra_index(primaryIndex);

    if (!spa_cf_get_i64(requestStream, "audioFormatIndex", &formatIndex))
        return SPA_103_AUDIO_BUFFER_SIZE_OTHER;
    return spa_type103_audio_buffer_size_for_offer(formatIndex,
                                                    primaryIndex,
                                                    extraIndex);
}

static size_t spa103_write_capture(int fd, const uint8_t *data, size_t size)
{
    size_t done = 0;
    while (done < size) {
        ssize_t n = write(fd, data + done, size - done);
        if (n > 0) {
            done += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    return done;
}

static void spa103_log_prefix(const char *transport, const uint8_t *data, size_t size)
{
    char text[3 * 32 + 1];
    size_t i, count = size < 32 ? size : 32;
    char *p = text;

    for (i = 0; i < count; i++) {
        int n = snprintf(p, (size_t)(text + sizeof(text) - p),
                         i ? " %02x" : "%02x", data[i]);
        if (n <= 0) break;
        p += n;
    }
    *p = '\0';
    LOG_INFO(LOG_MODULE, "buffer103: %s first %u bytes: %s", transport,
             (unsigned)count, text);
}

/* The APAP pump's fallback clock when no device period paced the pass. */
static void spa103_pump_idle_wait(void)
{
    struct timespec wait = { 0, 1000000L };
    while (nanosleep(&wait, &wait) != 0 && errno == EINTR) {}
}

static int spa103_receiver_should_stop(uint32_t generation)
{
    int stop;

    pthread_mutex_lock(&spa103_lock);
    stop = spa103_receiver.stop || spa103_receiver.generation != generation;
    pthread_mutex_unlock(&spa103_lock);
    return stop;
}

static void *spa103_thread_main(void *opaque)
{
    spa103_thread_arg_t *arg = (spa103_thread_arg_t *)opaque;
    const uint32_t generation = arg->generation;
    const uint32_t sequence = arg->sequence;
    const int listenSock = arg->listenSock;
    const int isControl = arg->isControl;
    const int isBufa = !isControl && !arg->packetFormatAPAP;
    const char *transport = isControl ? "RTCP" : (isBufa ? "BUFA" : "APAP");
    const int diagnostics = ENABLE_AUDIO_DIAGNOSTICS && log_verbose();
    const int dumpBinary = diagnostics && getenv("AUDIO_DUMP_APAP") != NULL;
    const size_t captureLimit = dumpBinary ?
        (isControl ? SPA_103_CONTROL_CAPTURE_LIMIT : SPA_103_CAPTURE_LIMIT) : 0;
    uint8_t buffer[16384];
    uint8_t prefix[32];
    char path[128] = { 0 };
    uint64_t total = 0;
    uint64_t apapFrames = 0;
#if ENABLE_STATE_TRACE
    uint64_t lastApapFrameNs = 0;
    uint64_t intervalMaxApapGapNs = 0;
    uint64_t apapFrameGaps = 0;
#endif
    size_t saved = 0;
    size_t prefixSize = 0;
    /* The frame body is retained now, so a whole APAP packet can be handed to the decoder.
     * spa_apap_framer_* owns the assembly; the loop keeps the one-framing-phase-per-read clamp
     * that stops the drain from defeating TCP flow control. */
    spa_apap_framer_t framer;
    uint8_t *frameBuf = 0;
    uint8_t *queuePlaintext = 0;
    int fd = -1, captureFd = -1, accepted = 0, closeListen = 0;
    int prefixLogged = 0;
    int queueSaturationReported = 0;
    int failedTransport = 0;
    uint64_t apapLastRxNs = 0;
    int apapStallWarned = 0;
    free(arg);

    /* This thread becomes the physical QSA writer after stock type-100 is
     * backgrounded.  Leaving it at QNX's default priority 10 allowed a >128 ms
     * scheduling stall under a 98% CPU spike to drain all eight 16-ms QSA
     * fragments; libasound then hid the underrun behind STOP/prepare/GO while
     * still returning a full write.  It is an existing receiver thread, not a
     * new render thread, and priority 18 matches the stock AirPlay audio
     * receiver on this image. */
    if (!isControl) {
        struct sched_param sched;
        unsigned priority = 18u;
        int result;

        memset(&sched, 0, sizeof(sched));
        sched.sched_priority = (int)priority;
        result = pthread_setschedparam(pthread_self(), SCHED_RR, &sched);
        if (result == 0)
            LOG_INFO(LOG_MODULE,
                     "buffer103: APAP receiver/QSA writer priority=%u policy=SCHED_RR",
                     priority);
        else
            LOG_ERROR(LOG_MODULE,
                      "buffer103: cannot raise APAP receiver/QSA writer priority to %u "
                      "result=%d; underrun protection is reduced",
                      priority, result);
    }

    while (!spa103_receiver_should_stop(generation)) {
        fd = -1;
        if (spa103_sock_accept(listenSock, 1, &fd, 0) == 0 && fd >= 0) break;
    }

    pthread_mutex_lock(&spa103_lock);
    if (spa103_receiver.generation == generation &&
        (isControl ? spa103_receiver.controlListenSock : spa103_receiver.listenSock) ==
            listenSock) {
        if (isControl)
            spa103_receiver.controlListenSock = -1;
        else
            spa103_receiver.listenSock = -1;
        closeListen = 1;
        if (!spa103_receiver.stop && fd >= 0) {
            if (isControl)
                spa103_receiver.controlClientSock = fd;
            else
                spa103_receiver.clientSock = fd;
            accepted = 1;
        }
    }
    pthread_mutex_unlock(&spa103_lock);
    if (closeListen) close(listenSock);
    if (!accepted) goto done;

    {
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0)
            LOG_WARN(LOG_MODULE, "buffer103: failed to set client socket non-blocking errno=%d",
                     errno);
        if (!isControl) {
            int one = 1;
            int rcvbuf = 262144;
            (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        }
    }
    if (dumpBinary) {
        snprintf(path, sizeof(path),
                 isControl ? "/tmp/spatial_rtcp_%u.bin"
                           : (isBufa ? "/tmp/spatial_bufa_%u.bin"
                                     : "/tmp/spatial_apap_%u.bin"),
                 (unsigned)sequence);
        captureFd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (captureFd < 0)
            LOG_ERROR(LOG_MODULE,
                      "buffer103: cannot open %s errno=%d; draining without capture",
                      path, errno);
    }
    if (!isControl) {
        frameBuf = (uint8_t *)malloc(SPA_103_APAP_MAX_FRAME);
        queuePlaintext = (uint8_t *)malloc(SPA_103_APAP_MAX_FRAME);
        if (!frameBuf || !queuePlaintext)
            LOG_ERROR(LOG_MODULE,
                      "buffer103: cannot allocate APAP framing/lifecycle scratch (%u bytes each)",
                      (unsigned)SPA_103_APAP_MAX_FRAME);
        if (!frameBuf || !queuePlaintext) goto done;
        spa_apap_framer_init_mode(&framer, frameBuf, SPA_103_APAP_MAX_FRAME, isBufa);
    }
    LOG_INFO(LOG_MODULE,
             "buffer103: iPhone connected; draining %s generation=%u capture=%s limit=%u",
             transport, (unsigned)generation, path, (unsigned)captureLimit);

    while (!spa103_receiver_should_stop(generation)) {
        struct pollfd pfd;
        int pollResult;
        int pollTimeoutMs = 100;
        ssize_t n;
        size_t want = sizeof(buffer);
        size_t pumpPending = 0;
        int apapPlaying = 0;

        if (!isControl) {
            int playing = 0, saturated = 0;
            int detached;
            size_t queuedPackets = 0;
            int haveQueue = spa103_render_queue_state(
                &playing, &queuedPackets, 0, &saturated);
            apapPlaying = playing;

            if (playing && haveQueue) {
                int drainResult = spa103_render_drain_one_queued();

                if (drainResult != 0) {
                    if (drainResult > 0) {
                        spa103_retry_now_playing_after_media();
                        (void)spa_pcm_sink_bootstrap_buffered();
                    }
                    /* drainResult < 0: the head packet names a cookie we do
                     * not hold yet, so nothing was decoded.  Only a period
                     * really written to the device paced this pass; a detached
                     * sink with an empty ring returns at once and used to spin
                     * this SCHED_RR 18 thread (re-opening the same packet each
                     * time) until SETMAGICCOOKIE arrived. */
                    if (!spa_pcm_sink_write_one_detached_period() && drainResult < 0)
                        spa103_pump_idle_wait();
                    continue;
                }
                /* Preserve packet order while decoded PCM is at high water.
                 * Retry cold bootstrap here too: a transient first open
                 * failure must not require another decoded packet to make
                 * progress once the ring is already at its decode limit.  A
                 * detached owner consumes one blocking QSA period; a stock
                 * owner drains asynchronously, so yield briefly. */
                (void)spa_pcm_sink_bootstrap_buffered();
                detached = spa_pcm_sink_detached_pending(&pumpPending);
                /* A detached write that did not reach the device (prepare or
                 * write error, route not ready) is not a clock either. */
                if (!detached || !spa_pcm_sink_write_one_detached_period())
                    spa103_pump_idle_wait();
                continue;
            }
            if (!playing && saturated) {
                struct timespec wait = { 0, 10000000L };

                if (!queueSaturationReported) {
                    queueSaturationReported = 1;
                    LOG_WARN(LOG_MODULE,
                             "buffer103: paused compressed queue reached advertised limit; "
                             "applying TCP backpressure");
                    STATE_TRACE("BUFFERED_QUEUE_BACKPRESSURE",
                                "queued_packets=%u state=paused",
                                (unsigned)queuedPackets);
                }
                spa_pcm_sink_write_one_detached_period();
                while (nanosleep(&wait, &wait) != 0 && errno == EINTR) {}
                continue;
            }
            queueSaturationReported = 0;

            detached = spa_pcm_sink_detached_pending(&pumpPending);

            if (!spa_pcm_pump_should_read_source(
                    detached, pumpPending, SPA_PCM_SINK_PERIOD_FRAMES,
                    spa103_high_frames())) {
                /* At/above high water, do not consume another phone packet.
                 * One blocking device period is this entire pump iteration;
                 * if the device refused it, wait instead of spinning. */
                if (!spa_pcm_sink_write_one_detached_period())
                    spa103_pump_idle_wait();
                continue;
            }
            if (!detached && !spa103_render_stock_should_read()) {
                /* Stock QSA (or a temporarily preempted/cold route) owns
                 * playback and the decoded ring is already at high water.
                 * Apply TCP backpressure instead of decoding ahead into a full
                 * ring, retry cold bootstrap, and yield briefly so a prefix
                 * FLUSH, detached handoff, or stock drain resumes reads within
                 * ~1 ms. */
                (void)spa_pcm_sink_bootstrap_buffered();
                spa103_pump_idle_wait();
                continue;
            }
            pollTimeoutMs = spa_pcm_pump_poll_timeout_ms(
                detached, pumpPending, SPA_PCM_SINK_PERIOD_FRAMES, 100);
        }
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        pollResult = poll(&pfd, 1, pollTimeoutMs);
        if (pollResult < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pollResult == 0 ||
            !(pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
            if (!isControl) {
                if (apapPlaying && apapLastRxNs && !apapStallWarned) {
                    uint64_t gapMs = (spa_monotonic_ns() - apapLastRxNs) / UINT64_C(1000000);
                    if (gapMs >= 1500u) {
                        apapStallWarned = 1;
                        LOG_WARN(LOG_MODULE,
                                 "buffer103: APAP recv stalled %llu ms while playing (pending=%u total=%llu)",
                                 (unsigned long long)gapMs, (unsigned)pumpPending,
                                 (unsigned long long)total);
                    }
                } else if (!apapPlaying) {
                    apapLastRxNs = 0;
                    apapStallWarned = 0;
                }
                (void)spa_pcm_sink_bootstrap_buffered();
                spa_pcm_sink_write_one_detached_period();
            }
            continue;
        }
        if (!isControl) {
            /* Buffered APAP is BE32-inclusive-length framed.  Read exactly one framing phase at a
             * time so the capture drain itself cannot defeat TCP flow control by swallowing the
             * phone's entire multi-minute burst in a few seconds. */
            want = spa_apap_framer_want(&framer, want);
        }
        n = read(fd, buffer, want);
        if (n > 0) {
            size_t keep;
            if (!isControl) {
                uint64_t nowRxNs = spa_monotonic_ns();
                if (apapStallWarned && apapLastRxNs) {
                    LOG_WARN(LOG_MODULE,
                             "buffer103: APAP recv resumed after %llu ms (bytes=%zd)",
                             (unsigned long long)((nowRxNs - apapLastRxNs) / UINT64_C(1000000)),
                             n);
                }
                apapLastRxNs = nowRxNs;
                apapStallWarned = 0;
            }
            total += (uint64_t)n;
            if (diagnostics &&
                !prefixLogged && prefixSize < sizeof(prefix)) {
                size_t copy = sizeof(prefix) - prefixSize;
                if (copy > (size_t)n) copy = (size_t)n;
                memcpy(prefix + prefixSize, buffer, copy);
                prefixSize += copy;
                if (prefixSize == sizeof(prefix)) {
                    spa103_log_prefix(transport, prefix, prefixSize);
                    prefixLogged = 1;
                }
            }
            keep = saved < captureLimit ? captureLimit - saved : 0;
            if (keep > (size_t)n) keep = (size_t)n;
            if (captureFd >= 0 && keep)
                saved += spa103_write_capture(captureFd, buffer, keep);

            if (!isControl) {
                size_t at = 0;
                int completedFrame = 0;
                int framingFailed = 0;

                while (at < (size_t)n) {
                    const uint8_t *frame = 0;
                    size_t frameLength = 0, consumed = 0;
                    const int rc = spa_apap_framer_push(&framer, buffer + at, (size_t)n - at,
                                                        &consumed, &frame, &frameLength);
                    at += consumed;
                    if (rc < 0) {
                        LOG_ERROR(LOG_MODULE,
                                  "buffer103: invalid APAP inclusive frame length after %llu "
                                  "frames; closing capture receiver",
                                  (unsigned long long)apapFrames);
                        framingFailed = 1;
                        break;
                    }
                    if (rc == 0) break;
                    completedFrame = 1;

                    {
                        struct timespec pace = { 0, SPA_103_APAP_FRAME_NS };
                        int droppedByFlush = 0;
                        apapFrames++;

#if ENABLE_STATE_TRACE
                        {
                            uint64_t nowNs = spa_monotonic_ns();
                            uint64_t gapNs = 0;

                            if (nowNs && lastApapFrameNs && nowNs > lastApapFrameNs)
                                gapNs = nowNs - lastApapFrameNs;
                            if (gapNs > intervalMaxApapGapNs)
                                intervalMaxApapGapNs = gapNs;
                            if (gapNs > SPA_FEEDBACK_CLOCK_MAX_GAP_NS) {
                                apapFrameGaps++;
                                /* Snapshot before decoding this record.  A
                                 * low ring here means the existing PCM cushion
                                 * really was exposed during the gap. */
                                spa103_trace_apap_gap(apapFrames, gapNs,
                                                     apapFrameGaps);
                            }
                            if (nowNs) lastApapFrameNs = nowNs;
                        }
#endif

                        if (frame && frameLength) {
                            if (spa103_receive_frame(
                                    frame, frameLength, queuePlaintext,
                                    SPA_103_APAP_MAX_FRAME,
                                    &droppedByFlush) < 0) {
                                framingFailed = 1;
                                break;
                            }
                            spa103_retry_now_playing_after_media();
                            (void)spa_pcm_sink_bootstrap_buffered();
                        }

#if ENABLE_STATE_TRACE
                        if ((apapFrames % 256u) == 0) {
                            spa103_trace_buffered_health(
                                apapFrames, intervalMaxApapGapNs,
                                apapFrameGaps);
                            intervalMaxApapGapNs = 0;
                        }
#endif

                        /* Active running playback is already backpressured at
                         * the top of the loop by the decoded ring high-water
                         * gate (both detached and stock-owned).  Keep the
                         * per-packet sleep only for fallback states (paused
                         * compressed-queue ingestion or capture/probe without a
                         * running decoder), and bypass it only when THIS exact
                         * packet was discarded by FLUSHBUFFERED -- never merely
                         * because a future bounded flush window is pending. */
                        if (apapFrames >= SPA_103_APAP_PREFILL_FRAMES &&
                            spa_pcm_source_should_pace(
                                spa103_render_fallback_pace(),
                                spa_pcm_sink_detached_pending(0),
                                droppedByFlush)) {
                            while (nanosleep(&pace, &pace) != 0 && errno == EINTR) {}
                        }
                    }
                }
                if (framingFailed) break;
                if (!completedFrame && spa_pcm_sink_detached_pending(0)) {
                    struct pollfd more;

                    /* A header and body are separate framing phases by
                     * contract.  If the next phase is already queued, finish
                     * the same APAP record before consuming a QSA period; this
                     * prevents two sink writes per one 1024-frame packet. */
                    more.fd = fd;
                    more.events = POLLIN;
                    more.revents = 0;
                    if (poll(&more, 1, 0) > 0 &&
                        (more.revents & POLLIN))
                        continue;
                }
            }
        } else if (n == 0) {
            break;
        } else if (errno != EINTR && errno != EAGAIN) {
            break;
        }
        if (!isControl) spa_pcm_sink_write_one_detached_period();
    }

done:
#if ENABLE_STATE_TRACE
    if (!isControl && apapFrames && (apapFrames % 256u) != 0)
        spa103_trace_buffered_health(apapFrames, intervalMaxApapGapNs,
                                     apapFrameGaps);
#endif
    free(frameBuf);
    free(queuePlaintext);
    if (captureFd >= 0) close(captureFd);
    pthread_mutex_lock(&spa103_lock);
    if (spa103_receiver.generation == generation) {
        if (!spa103_receiver.stop) {
            spa103_receiver.stop = 1;
            spa103_receiver.failed = 1;
            failedTransport = 1;
        }
        int *clientSlot = isControl ? &spa103_receiver.controlClientSock
                                    : &spa103_receiver.clientSock;
        if (*clientSlot == fd) {
            *clientSlot = -1;
        } else if (accepted) {
            fd = -1; /* teardown already took and closed ownership */
        }
    }
    pthread_mutex_unlock(&spa103_lock);
    if (fd >= 0) close(fd);
    if (failedTransport) {
        pthread_mutex_lock(&spa_pcm_sink.lock);
        spa_media_transport_fail_begin(&spa_pcm_sink.transport);
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        pthread_mutex_lock(&spa103_render.lock);
        spa103_render_wait_for_read_locked();
        spa103_render.state = SPA_103_RENDER_TRANSPORT_FAILED;
        spa103_render.fill = 0;
        spa103_render.primed = 0;
        pthread_mutex_unlock(&spa103_render.lock);
        pthread_mutex_lock(&spa_pcm_sink.lock);
        spa_media_transport_fail_end(&spa_pcm_sink.transport);
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        spa_feedback_forget(0, 1);
        STATE_TRACE("BUFFERED_TRANSPORT_FAILED",
                    "generation=%u control=%d recovery=new_setup_or_media_prepare",
                    (unsigned)generation, isControl);
    }
    /* Cleanup before publishing threadExited: a stuck device close is then
     * covered by teardown's bounded wait, not executed after its final join.
     * Replacement SETUP cannot reuse this generation until we are joined. */
    if (!isControl) spa_pcm_sink_close_detached(
        failedTransport ? "transport failed" : "receiver stopped");
    {
        int stopped = spa103_receiver_should_stop(generation);
        LOG_INFO(LOG_MODULE,
             "buffer103: %s receiver exit generation=%u total=%llu saved=%u frames=%llu stop=%d",
             transport, (unsigned)generation, (unsigned long long)total,
             (unsigned)saved, (unsigned long long)apapFrames, stopped);
    }
    pthread_mutex_lock(&spa103_lock);
    if (spa103_receiver.generation == generation) {
        if (isControl) spa103_receiver.controlThreadExited = 1;
        else spa103_receiver.threadExited = 1;
        pthread_cond_broadcast(&spa103_cond);
    }
    pthread_mutex_unlock(&spa103_lock);
    return 0;
}

/* One newest buffered SETUP may own the media rail. The request ticket is
 * established BEFORE stock Setup and revoked BEFORE stock TearDown. Guarded
 * by spa103_lock, including the only setup-side private session-field read. */
static void *spa103_setup_session;
static uint32_t spa103_setup_sequence;
static int spa103_setup_valid;

static int spa103_setup_current_locked(void *session, uint32_t sequence)
{
    return spa103_setup_valid && spa103_setup_session == session &&
           spa103_setup_sequence == sequence;
}

/* Stop and join the one CarPlay buffered-media receiver. There is only one main media stream, so
 * replacing a stale session globally is safer than letting a reconnect retain an orphaned port. */
static int spa103_stop_receiver_checked(void *session, int anySession,
    uint32_t expectedGeneration, void *setupSession, uint32_t setupSequence)
{
    pthread_t thread, controlThread;
    uint32_t generation;
    int created, controlCreated;
    int clientSock = -1, controlClientSock = -1;
    int waitResult = 0;
    struct timespec deadline;

    pthread_mutex_lock(&spa103_lock);
    /* Validate the replacing request atomically with claiming joining. A
     * check before this function can race a newly committed receiver. */
    if (setupSession && !spa103_setup_current_locked(setupSession, setupSequence)) {
        pthread_mutex_unlock(&spa103_lock);
        return -ECANCELED;
    }
    if (expectedGeneration && spa103_receiver.generation != expectedGeneration) {
        pthread_mutex_unlock(&spa103_lock);
        return 0; /* late cleanup from a superseded SETUP cannot stop its successor */
    }
    if (spa103_receiver.joining || spa103_receiver.settingUp) {
        pthread_mutex_unlock(&spa103_lock);
        return -EBUSY;
    }
    if (!spa103_receiver.session ||
        (!anySession && spa103_receiver.session != session)) {
        /* Even absent-receiver cleanup closes global detached QSA state. Keep
         * a newer SETUP from publishing its device while that cleanup runs. */
        if (anySession) spa103_receiver.joining = 1;
        pthread_mutex_unlock(&spa103_lock);
        if (anySession) {
            spa_pcm_sink_close_detached("buffered receiver absent");
            spa_feedback_forget(0, 1);
            pthread_mutex_lock(&spa103_lock);
            spa103_receiver.joining = 0;
            pthread_cond_broadcast(&spa103_cond);
            pthread_mutex_unlock(&spa103_lock);
        }
        return 0;
    }
    spa103_receiver.joining = 1;
    generation = spa103_receiver.generation;
    __atomic_store_n(&spa103_render_stopping, 1, __ATOMIC_RELEASE);
    spa103_receiver.stop = 1;
    clientSock = spa103_receiver.clientSock;
    controlClientSock = spa103_receiver.controlClientSock;
    thread = spa103_receiver.thread;
    created = spa103_receiver.threadCreated;
    controlThread = spa103_receiver.controlThread;
    controlCreated = spa103_receiver.controlThreadCreated;
    /* Wake socket operations without closing a descriptor another thread can
     * still use. The owning worker closes it; leftover listeners close below. */
    if (clientSock >= 0) (void)shutdown(clientSock, SHUT_RDWR);
    if (controlClientSock >= 0) (void)shutdown(controlClientSock, SHUT_RDWR);
    pthread_mutex_unlock(&spa103_lock);
    pthread_mutex_lock(&spa_pcm_sink.lock);
    spa_pcm_sink.transport.stopping = 1;
    pthread_mutex_unlock(&spa_pcm_sink.lock);

    pthread_mutex_lock(&spa103_lock);
    spa103_deadline_after_ms(&deadline, SPA_103_TEARDOWN_WAIT_MS);
    waitResult = spa_receiver_wait_workers(&spa103_cond, &spa103_lock,
        created, &spa103_receiver.threadExited,
        controlCreated, &spa103_receiver.controlThreadExited, &deadline);
    if (spa_receiver_workers_alive(created, spa103_receiver.threadExited,
                                    controlCreated, spa103_receiver.controlThreadExited)) {
        pthread_mutex_unlock(&spa103_lock);
        STATE_TRACE("BUFFERED_STOP_TIMEOUT", "generation=%u result=%d quarantined=1",
                    (unsigned)generation, waitResult);
        /* Never wait for render.lock here. Stock realtime and alerts can use
         * the rail without reading the quarantined ring. Keep joining set
         * until the rail has been released so a retry cannot race this stop. */
        pthread_mutex_lock(&spa_pcm_sink.lock);
        spa_pcm_sink.transport.stopping = 0;
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        pthread_mutex_lock(&spa103_lock);
        spa103_receiver.joining = 0;
        pthread_cond_broadcast(&spa103_cond);
        pthread_mutex_unlock(&spa103_lock);
        LOG_WARN(LOG_MODULE,
                 "buffer103: receiver stop timed out (generation %u); workers quarantined, "
                 "media rail released", (unsigned)generation);
        /* Do NOT cancel, detach, free decoder/ring, or reuse the session slot.
         * A later teardown/SETUP can retry after the old workers have exited. */
        return -ETIMEDOUT;
    }
    pthread_mutex_unlock(&spa103_lock);
    if (created && !pthread_equal(thread, pthread_self())) pthread_join(thread, 0);
    if (controlCreated && !pthread_equal(controlThread, pthread_self()))
        pthread_join(controlThread, 0);

    pthread_mutex_lock(&spa103_lock);
    if (spa103_receiver.generation == generation) {
        if (spa103_receiver.listenSock >= 0) close(spa103_receiver.listenSock);
        if (spa103_receiver.controlListenSock >= 0) close(spa103_receiver.controlListenSock);
        spa103_receiver.session = 0;
        spa103_receiver.listenSock = -1;
        spa103_receiver.clientSock = -1;
        spa103_receiver.controlListenSock = -1;
        spa103_receiver.controlClientSock = -1;
        spa103_receiver.threadCreated = 0;
        spa103_receiver.threadExited = 0;
        spa103_receiver.controlThreadCreated = 0;
        spa103_receiver.controlThreadExited = 0;
        spa103_receiver.settingUp = 0;
        spa103_receiver.failed = 0;
        spa103_receiver.stop = 0;
        spa103_receiver.sequence = 0;
        spa103_receiver.rate = 0;
        memset(&spa103_receiver.anchor, 0, sizeof(spa103_receiver.anchor));
        memset(&spa103_receiver.firstAudible, 0, sizeof(spa103_receiver.firstAudible));
        memset(&spa103_receiver.networkTime, 0, sizeof(spa103_receiver.networkTime));
        spa103_receiver.controlRequestCount = 0;
        spa103_receiver.nowPlayingRetryAttempts = 0;
        spa103_receiver.nowPlayingRetryAfterNs = 0;
        spa103_receiver.nowPlayingRetryQueued = 0;
        memset(spa103_receiver.shk, 0, sizeof(spa103_receiver.shk));
        spa103_receiver.haveKey = 0;
        spa103_receiver.formatIndex = 0;
        spa103_receiver.haveSoundCheckTarget = 0;
        spa103_receiver.soundCheckMediaKind = 0;
        spa103_receiver.soundCheckTargetDb = 0;
        spa103_clear_magic_cookies_locked();
        pthread_cond_broadcast(&spa103_cond);
    }
    pthread_mutex_unlock(&spa103_lock);
    spa_feedback_forget(session, anySession);
    /* No stale decoder, ring or key survives into the next CarPlay generation. */
    spa103_render_stop();
    __atomic_store_n(&spa103_render_stopping, 0, __ATOMIC_RELEASE);
    pthread_mutex_lock(&spa_pcm_sink.lock);
    spa_pcm_sink.transport.stopping = 0;
    /* The failure latch protects a 103 timeline the phone still believes in.
     * A completed stop ended that timeline, so nothing is left to protect:
     * when the receiver saw the data-socket EOF a moment before the control
     * thread handled the TEARDOWN (two connections, two priorities), the
     * latch survived the teardown and muted an already running type-100
     * stream until some later Prepare. */
    spa_pcm_sink.transport.await_media_restart = 0;
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    pthread_mutex_lock(&spa103_lock);
    spa103_receiver.joining = 0;
    pthread_cond_broadcast(&spa103_cond);
    pthread_mutex_unlock(&spa103_lock);
    return 0;
}

static int spa103_stop_receiver(void *session, int anySession, uint32_t expectedGeneration)
{
    return spa103_stop_receiver_checked(session, anySession, expectedGeneration, 0, 0);
}

/* What the sender's arrivalToRenderLatencyMs must include for the stereo upmix. The SCENE backend emits
 * every sample its configured latency late, at least 512 more than the retired Universal renderer's
 * matched latency. Those 512 frames were never reported (the response has carried 0 since the first
 * build and the car is tuned to it), so OFF keeps reporting 0 and SCENE reports only the extra 512
 * frames plus look-ahead: 10.7 ms at 48 kHz without look-ahead, rounded to 11 (the 44.1 k AAC formats would be 11.6 ms; the
 * difference is below the resolution of the field). Read under the render lock: render_start() has
 * already chosen the backend when the SETUP response is built. */
#define SPA_UPMIX_REPORTED_LATENCY_BASE_FRAMES 512

static int spa103_report_real_latency_enabled(void)
{
    const char *v = getenv("AUDIO_REPORT_EXTRA_LATENCY_ONLY");
    return !(v && atoi(v) != 0);
}

int64_t spa_audio_reported_output_latency_us(void)
{
    if (!spa103_report_real_latency_enabled()) return 0;
    return spa_audio_requested_output_channels() != 0
        ? SPA_103_OUTPUT_LATENCY_US
        : SPA_STOCK_OUTPUT_LATENCY_US;
}

/* Configured downstream latency for realtime media (QSA + CSD, plus SCENE
 * 1024-frame STFT FIFO for widened 48 kHz stereo). Evaluated from startup
 * policy before snd_pcm_plugin_params/spa_rt_upmix_start; returns 0 when
 * AUDIO_REPORT_EXTRA_LATENCY_ONLY=1 so it doubles as a rollback switch. */
unsigned spa_audio_realtime_output_latency_ms(unsigned rate, unsigned channels)
{
    const spa_audio_config_t *config;
    unsigned ms;

    if (!spa103_report_real_latency_enabled()) return 0u;
    config = spa_audio_config();
    if (rate == SPA_SR && config->realtimePCM) {
        ms = (unsigned)((SPA_103_OUTPUT_LATENCY_US + 500) / 1000);
        if (channels == 2u && config->realtimeUpmix &&
            config->stereoUpmixBackend == SPA_STEREO_UPMIX_SCENE) {
            ms += (unsigned)((SPA_SCENE_LATENCY_FRAMES * 1000u + SCENE_SR / 2u) / SCENE_SR);
        }
        return ms;
    }
    return (unsigned)((SPA_STOCK_OUTPUT_LATENCY_US + 500) / 1000);
}

static int64_t spa103_upmix_extra_latency_ms(const char **backendName)
{
    enum spa_stereo_upmix_backend backend;
    uint32_t frames;

    pthread_mutex_lock(&spa103_render.lock);
    backend = spa103_render.stereoUpmix.config.backend;
    frames = spa_stereo_upmix_scene_latency_frames(&spa103_render.stereoUpmix.config);
    pthread_mutex_unlock(&spa103_render.lock);
    *backendName = spa_stereo_upmix_backend_name(backend);
    if (backend != SPA_STEREO_UPMIX_SCENE) return 0;
    return ((int64_t)(frames - SPA_UPMIX_REPORTED_LATENCY_BASE_FRAMES) * 1000 + SCENE_SR / 2) / SCENE_SR;
}

/* Full arrival-to-speaker pipeline latency so iOS shifts buffered delivery ahead of networkTime. */
static int64_t spa103_total_arrival_to_render_latency_ms(const char **backendName)
{
    int64_t extraMs = spa103_upmix_extra_latency_ms(backendName);
    int64_t ringMs;
    int64_t hwMs;

    if (!spa103_report_real_latency_enabled()) return extraMs;
    ringMs = (int64_t)(((uint64_t)spa103_high_frames() * UINT64_C(1000) + SPA_SR / 2u) / SPA_SR);
    hwMs = (int64_t)(SPA_103_QSA_HARDWARE_LATENCY_MS + SPA_103_CSD_DSP_LATENCY_MS);
    return extraMs + ringMs + hwMs;
}

int spa_buffered_wireless_offer(void *session)
{
    int negotiated;
    if(!session || !spa_probe103() || !spa_cf_resolve())return 0;
    pthread_mutex_lock(&spa103_http_lock);
    int dispatcher_ready=spa103_http_process_slot!=NULL;
    pthread_mutex_unlock(&spa103_http_lock);
    if(!dispatcher_ready)return 0;
    pthread_mutex_lock(&spa_contract_lock);
    negotiated=spa_mainbuffered_session==session && spa_mainbuffered_info_key && spa_mainbuffered_info_value;
    pthread_mutex_unlock(&spa_contract_lock);
    return negotiated;
}

int spa_buffered_wireless_validate(void *session,const void *descriptor)
{
    uint8_t shk[SPA_APAP_KEY_SIZE]={0};int64_t index=0;int valid;
    if(!descriptor || !spa_buffered_wireless_offer(session))return kNotHandledErr;
    int have_key=spa103_read_shk(descriptor,shk);
    if(!spa_cf_get_i64(descriptor,"audioFormatIndex",&index))index=0;
    valid=spa103_validate_setup_stream(descriptor,index,have_key);
    memset(shk,0,sizeof(shk));
    return valid?0:kParamErr;
}

static int spa_setup_buffered_receiver(void *session, void *request, void *response,
                                uint32_t sequence)
{
    const spa103_private_profile_t *profile = spa103_private_profile();
    spa103_thread_arg_t *threadArg = 0;
    void *streamDesc = 0, *responseDesc = 0;
    uint8_t shk[SPA_APAP_KEY_SIZE] = { 0 };
    int64_t formatIndex = 0;
    int packetFormatAPAP = 1;
    int haveKey = 0;
    uint64_t streamID = 0;
    int64_t supportsDynamicStreamID = 0;
    int64_t latencyMs = 0;              /* arrivalToRenderLatencyMs: SCENE's extra latency, including look-ahead */
    const char *upmixName = "off";
    int haveSoundCheckTarget = 0;
    uint8_t soundCheckMediaKind = 0;
    int soundCheckTargetDb = 0;
    uint32_t generation = 0;
    int audioBufferSize, family, port = 0;
    int sock = -1, err = kNoMemoryErr;
    int started = 0;

    if (!profile || !session || !request || !response || !spa_probe103() ||
        !spa_cf_resolve() || !spa103_resolve()) return kNotHandledErr;
    streamDesc = spa_find_setup_stream(request, SPA_103_STREAM_TYPE);
    if (!streamDesc) return 0;
    audioBufferSize = spa103_audio_buffer_size(streamDesc);
    haveKey = spa103_read_shk(streamDesc, shk);
    if (!spa_cf_get_i64(streamDesc, "audioFormatIndex", &formatIndex)) formatIndex = 0;
    (void)spa103_read_packet_format_apap(streamDesc, &packetFormatAPAP);
    haveSoundCheckTarget = spa103_read_soundcheck_target(
        streamDesc, &soundCheckMediaKind, &soundCheckTargetDb);
    if (!spa103_validate_setup_stream(streamDesc, formatIndex, haveKey)) {
        memset(shk, 0, sizeof(shk));
        return kNotHandledErr;
    }

    /* Snapshot before any stop/join, model load, decoder creation or socket
     * operation can block. After this unlock, session is an opaque identity
     * only: teardown may clear its private fields while setup is in flight. */
    pthread_mutex_lock(&spa103_lock);
    if (!spa103_setup_current_locked(session, sequence)) {
        pthread_mutex_unlock(&spa103_lock);
        memset(shk, 0, sizeof(shk));
        return -ECANCELED;
    }
    family = *(const uint8_t *)((const char *)session + profile->sessionFamilyOffset);
    pthread_mutex_unlock(&spa103_lock);
    (void)spa_cf_get_i64(streamDesc, "supportsDynamicStreamID", &supportsDynamicStreamID);

    err = spa103_stop_receiver_checked(0, 1, 0, session, sequence);
    if (err != 0) {
        memset(shk, 0, sizeof(shk));
        return err;
    }
    pthread_mutex_lock(&spa103_lock);
    if (!spa103_setup_current_locked(session, sequence) ||
        spa103_receiver.joining || spa103_receiver.settingUp || spa103_receiver.session) {
        pthread_mutex_unlock(&spa103_lock);
        memset(shk, 0, sizeof(shk));
        return -EBUSY;
    }
    spa103_receiver.generation++;
    if (!spa103_receiver.generation) spa103_receiver.generation++;
    generation = spa103_receiver.generation;
    spa103_receiver.session = session;
    spa103_receiver.sequence = sequence;
    spa103_receiver.stop = 0;
    spa103_receiver.failed = 0;
    spa103_receiver.settingUp = 1;
    spa103_receiver.listenSock = -1;
    spa103_receiver.clientSock = -1;
    spa103_receiver.controlListenSock = -1;
    spa103_receiver.controlClientSock = -1;
    spa103_receiver.threadCreated = 0;
    spa103_receiver.controlThreadCreated = 0;
    spa103_receiver.rate = 0;
    memset(&spa103_receiver.anchor, 0, sizeof(spa103_receiver.anchor));
    memset(&spa103_receiver.firstAudible, 0, sizeof(spa103_receiver.firstAudible));
    memset(&spa103_receiver.networkTime, 0, sizeof(spa103_receiver.networkTime));
    spa103_receiver.controlRequestCount = 0;
    spa103_receiver.nowPlayingRetryAttempts = 0;
    spa103_receiver.nowPlayingRetryAfterNs = 0;
    spa103_receiver.nowPlayingRetryQueued = 0;
    memcpy(spa103_receiver.shk, shk, sizeof(spa103_receiver.shk));
    spa103_receiver.haveKey = haveKey;
    spa103_receiver.packetFormatAPAP = packetFormatAPAP ? 1 : 0;
    spa103_receiver.formatIndex = formatIndex;
    spa103_receiver.haveSoundCheckTarget = haveSoundCheckTarget;
    spa103_receiver.soundCheckMediaKind = soundCheckMediaKind;
    spa103_receiver.soundCheckTargetDb = (int8_t)soundCheckTargetDb;
    pthread_mutex_unlock(&spa103_lock);
    memset(shk, 0, sizeof(shk));
    pthread_mutex_lock(&spa_pcm_sink.lock);
    spa_media_transport_setup(&spa_pcm_sink.transport);
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    err = spa103_render_start(generation, formatIndex, haveKey, packetFormatAPAP,
                              (size_t)audioBufferSize,
                              haveSoundCheckTarget, soundCheckMediaKind,
                              soundCheckTargetDb);
    if (err != 0) goto fail;
    latencyMs = spa103_total_arrival_to_render_latency_ms(&upmixName);

    pthread_mutex_lock(&spa103_lock);
    started = spa103_setup_current_locked(session, sequence) &&
              spa103_receiver.generation == generation && !spa103_receiver.stop;
    pthread_mutex_unlock(&spa103_lock);
    if (!started) { err = -ECANCELED; goto fail; }
    started = 0;
    err = spa103_srv_sockopen(family, 1 /* SOCK_STREAM */, 6 /* IPPROTO_TCP */,
                              SPA_103_PREFERRED_PORT, &port, -180224, &sock);
    LOG_INFO(LOG_MODULE,
             "buffer103: ServerSocketOpen err=%d family=%d port=%d sock=%d sequence=%u",
             err, family, port, sock, (unsigned)sequence);
    if (err || sock < 0 || port <= 0) goto fail;

    /* SETMAGICCOOKIE and the four buffered-control verbs use the existing RTSP connection, not a
     * 6033/RTCP payload. AirTunesServer_EnsureCreated installed the dispatcher before that
     * connection was accepted; re-check its fingerprinted slot before publishing this SETUP. */
    if (!spa103_install_buffered_dispatcher()) {
        err = kUnsupportedErr;
        goto fail;
    }

    responseDesc = cfa_dictm(0, 0, cfa_dk_cb, cfa_dv_cb);
    if (!responseDesc) { err = kNoMemoryErr; goto fail; }
    if (spa103_response_set_i64(responseDesc, "type", SPA_103_STREAM_TYPE) != 0 ||
        spa103_response_set_i64(responseDesc, "dataPort", port) != 0 ||
        spa103_response_set_i64(responseDesc, "audioBufferSize", audioBufferSize) != 0 ||
        spa103_response_set_i64(responseDesc, "arrivalToRenderLatencyMs", latencyMs) != 0) {
        err = kNoMemoryErr;
        goto fail;
    }
    if (supportsDynamicStreamID) {
        /* One 103 stream exists at a time. Pair the monotonically increasing hook sequence with the
         * nonzero receiver generation so reconnects cannot reuse a live ID. */
        streamID = ((uint64_t)sequence << 32) | (uint64_t)generation;
        if (!streamID) streamID = 1;
        if (spa103_response_set_i64(responseDesc, "streamID", (int64_t)streamID) != 0) {
            err = kNoMemoryErr;
            goto fail;
        }
    }

    threadArg = (spa103_thread_arg_t *)calloc(1, sizeof(*threadArg));
    if (!threadArg) { err = kNoMemoryErr; goto fail; }
    threadArg->generation = generation;
    threadArg->sequence = sequence;
    threadArg->listenSock = sock;
    threadArg->isControl = 0;
    threadArg->packetFormatAPAP = packetFormatAPAP ? 1 : 0;

    pthread_mutex_lock(&spa103_lock);
    if (!spa103_setup_current_locked(session, sequence) ||
        spa103_receiver.generation != generation || spa103_receiver.stop ||
        !spa103_receiver.settingUp || spa103_receiver.session != session) {
        pthread_mutex_unlock(&spa103_lock);
        err = kAlreadyInitializedErr;
        goto fail;
    }
    spa103_receiver.listenSock = sock;
    sock = -1;        /* receiver state owns the APAP listening socket from here */
    if (pthread_create(&spa103_receiver.thread, 0, spa103_thread_main, threadArg) == 0) {
        spa103_receiver.threadCreated = 1;
        spa103_receiver.threadExited = 0;
        started = 1;
        threadArg = 0;
    } else {
        LOG_ERROR(LOG_MODULE, "buffer103: failed to create APAP receiver thread errno=%d", errno);
    }
    pthread_mutex_unlock(&spa103_lock);
    if (!started) { err = kNoMemoryErr; goto fail; }

    if (spa103_add_response_stream(response, responseDesc) != 0) {
        err = kNoMemoryErr;
        goto fail;
    }
    cfa_rel(responseDesc);
    responseDesc = 0;
    pthread_mutex_lock(&spa103_lock);
    if (!spa103_setup_current_locked(session, sequence) ||
        spa103_receiver.generation != generation || spa103_receiver.stop) {
        pthread_mutex_unlock(&spa103_lock);
        err = kAlreadyInitializedErr;
        goto fail;
    }
    spa103_receiver.settingUp = 0;
    pthread_cond_broadcast(&spa103_cond);
    pthread_mutex_unlock(&spa103_lock);
    spa_write_setup103_plist(response, "hook_response", sequence);
    LOG_WARN(LOG_MODULE,
             "buffer103: response committed {type:103,dataPort:%d,audioBufferSize:%d,"
             "arrivalToRenderLatencyMs:%lld,streamID:%llu}; %s receiver/render rail live "
             "(upmix=%s: extra latency includes configured look-ahead over the 512 frames the car is tuned to)",
             port, audioBufferSize, (long long)latencyMs, (unsigned long long)streamID,
             packetFormatAPAP ? "APAP" : "RTPBuffered/bufa",
             upmixName);
    return 0;

fail:
    if (responseDesc) cfa_rel(responseDesc);
    if (threadArg) free(threadArg);
    if (sock >= 0) close(sock);
    pthread_mutex_lock(&spa103_lock);
    if (spa103_receiver.generation == generation) {
        spa103_receiver.stop = 1;
        spa103_receiver.settingUp = 0;
        pthread_cond_broadcast(&spa103_cond);
    }
    pthread_mutex_unlock(&spa103_lock);
    spa103_stop_receiver(session, 0, generation);
    LOG_ERROR(LOG_MODULE, "buffer103: setup failed err=%d sequence=%u", err,
              (unsigned)sequence);
    return err;
}

static void spa_teardown_buffered_receiver(void *session, void *request)
{
    int requestHas103 = 0;
    int tearDown103 = request == 0;

    if (request && spa_cf_resolve()) {
        requestHas103 = spa_find_setup_stream(request, SPA_103_STREAM_TYPE) != 0;
        if (requestHas103) tearDown103 = 1;
    }
    if (tearDown103) {
        struct timespec deadline;
        int waitResult = 0;
        pthread_mutex_lock(&spa103_lock);
        if (spa103_setup_session == session) spa103_setup_valid = 0;
        if (spa103_receiver.session == session) {
            spa103_set_receiver_rate_locked(0);
            spa103_receiver.stop = 1;
            spa103_deadline_after_ms(&deadline, SPA_103_TEARDOWN_WAIT_MS);
            while (spa103_receiver.settingUp && !waitResult)
                waitResult = pthread_cond_timedwait(&spa103_cond, &spa103_lock, &deadline);
        }
        pthread_mutex_unlock(&spa103_lock);
        {
            int stopResult = spa103_stop_receiver(session, 0, 0);
            if (stopResult)
                STATE_TRACE("BUFFERED_TEARDOWN_PENDING",
                            "result=%d setup_wait=%d session=%p", stopResult, waitResult, session);
        }
        LOG_INFO(LOG_MODULE,
                 "buffer103: teardown session=%p requestType103=%d setupWait=%s",
                 session, requestHas103, waitResult == ETIMEDOUT ? "timeout" : "done");
    }

    if (!request) {
        const void *oldKey = 0, *oldValue = 0;
        pthread_mutex_lock(&spa_contract_lock);
        if (spa_mainbuffered_session == session) {
            spa_mainbuffered_session = 0;
            oldKey = spa_mainbuffered_info_key;
            oldValue = spa_mainbuffered_info_value;
            spa_mainbuffered_info_key = spa_mainbuffered_info_value = 0;
            spa_mainbuffered_dcx = 0;
        }
        pthread_mutex_unlock(&spa_contract_lock);
        if (oldKey) cfa_rel(oldKey);
        if (oldValue) cfa_rel(oldValue);
    }
}

/* Append one entry to /info audioLatencies (last matching entry wins on iOS sender). */
static void spa_append_audio_latency(void *arr, int64_t streamType, const char *audioType,
                                     int64_t inUs, int64_t outUs)
{
    void *dict = cfa_dictm(0, 0, cfa_dk_cb, cfa_dv_cb);
    void *kType = streamType >= 0 ? cfa_str(0, "type", SPA_CFENC_UTF8) : 0;
    void *kAudioType = audioType ? cfa_str(0, "audioType", SPA_CFENC_UTF8) : 0;
    void *kInLat = cfa_str(0, "inputLatencyMicros", SPA_CFENC_UTF8);
    void *kOutLat = cfa_str(0, "outputLatencyMicros", SPA_CFENC_UTF8);

    if (dict && (streamType < 0 || kType) &&
        (!audioType || kAudioType) && kInLat && kOutLat) {
        if (kType) cfa_dictseti(dict, kType, streamType);
        if (kAudioType) cfa_dictsetc(dict, kAudioType, audioType, SIZE_MAX);
        cfa_dictseti(dict, kInLat, inUs);
        cfa_dictseti(dict, kOutLat, outUs);
        cfa_arrapp(arr, dict);
    }
    if (kOutLat) cfa_rel(kOutLat);
    if (kInLat) cfa_rel(kInLat);
    if (kAudioType) cfa_rel(kAudioType);
    if (kType) cfa_rel(kType);
    if (dict) cfa_rel(dict);
}

static void spa_augment_audio_latencies(void *result)
{
    int64_t outUs;
    int widened, offer103;

    if (!spa103_report_real_latency_enabled()) return;
    widened = spa_audio_requested_output_channels() != 0;
    offer103 = (spa_probe103_mode() & SPA_103_MODE_INFO) != 0;
    outUs = spa_audio_reported_output_latency_us();
    /* Leave stock ALL/TEL/SPEECH entries at 95/80 ms for non-widened paths,
     * telephony, speechRecognition, and AltAudio (ann3_dio_ann). Append overrides
     * only for mpl5_dio_ent streams that expand to 8 QSA periods (128+52=180 ms). */
    if (widened && outUs > SPA_STOCK_OUTPUT_LATENCY_US) {
        spa_append_audio_latency(result, 100, "media", SPA_STOCK_INPUT_LATENCY_US, outUs);
        spa_append_audio_latency(result, 100, "default", SPA_STOCK_INPUT_LATENCY_US, outUs);
    }
    if (offer103) {
        spa_append_audio_latency(result, SPA_103_STREAM_TYPE, "media",
                                 SPA_STOCK_INPUT_LATENCY_US, SPA_103_OUTPUT_LATENCY_US);
    }
    if (widened || offer103) {
        LOG_INFO(LOG_MODULE,
                 "/info audioLatencies: media100=%lldus type103=%lldus (now %d entries)",
                 (long long)(widened ? outUs : SPA_STOCK_OUTPUT_LATENCY_US),
                 (long long)(offer103 ? SPA_103_OUTPUT_LATENCY_US : 0),
                 cfa_arrcount(result));
    }
}

/* ---- /info: append the type-103 buffered-media entry ---------------------------------------
 * Stock AirPlayReceiverServerPlatformCopyProperty @0x1fe08 builds `audioFormats` as a MUTABLE array
 * of two mutable dicts ('d'=100 main, 'e'=101 alt), each {type, audioInputFormats?, audioOutputFormats}.
 * Because the array it returns is mutable and unowned by anyone else yet, appending a third entry is
 * enough — no copy, no reallocation of the caller's object. */
typedef void *(*fn_copyprop_t)(void *, int, const void *, const void *, int32_t *);

HOOK_EXPORT void *AirPlayReceiverServerPlatformCopyProperty(void *server, int sessionID, const void *property,
                                                const void *qualifier, int32_t *outErr)
{
    static fn_copyprop_t real;
    void *result;
    void *kAudioFormats, *kAudioLatencies, *dict, *ext, *kType, *kAudioType, *kOut, *kExt;
    uint32_t legacyMask;
    int isFormats = 0, isLatencies = 0;

    if (!real) real = (fn_copyprop_t)dlsym(RTLD_NEXT, "AirPlayReceiverServerPlatformCopyProperty");
    if (!real) { LOG_ERROR(LOG_MODULE, "CopyProperty real==NULL"); if (outErr) *outErr = kNotHandledErr; return 0; }

    result = real(server, sessionID, property, qualifier, outErr);
    if (!result || !property || !spa_cf_resolve()) return result;

    kAudioLatencies = cfa_str(0, "audioLatencies", SPA_CFENC_UTF8);
    if (kAudioLatencies) {
        isLatencies = cfa_equal(property, kAudioLatencies);
        cfa_rel(kAudioLatencies);
    }
    if (isLatencies) {
        spa_augment_audio_latencies(result);
        return result;
    }

    kAudioFormats = cfa_str(0, "audioFormats", SPA_CFENC_UTF8);
    if (!kAudioFormats) return result;
    isFormats = cfa_equal(property, kAudioFormats);
    cfa_rel(kAudioFormats);
    if (!isFormats) return result;

    if (!(spa_probe103_mode() & SPA_103_MODE_INFO)) return result;

    dict = cfa_dictm(0, 0, cfa_dk_cb, cfa_dv_cb);
    ext  = cfa_arrm(0, 3, cfa_arr_cb);
    legacyMask = spa_probe103_legacy_mask();
    kType      = cfa_str(0, "type",                       SPA_CFENC_UTF8);
    kAudioType = cfa_str(0, "audioType",                  SPA_CFENC_UTF8);
    kOut       = cfa_str(0, "audioOutputFormats",         SPA_CFENC_UTF8);
    kExt       = cfa_str(0, "audioOutputFormatsExtended", SPA_CFENC_UTF8);

    if (dict && ext && kType && kAudioType && kOut && kExt) {
        /* CFNumberCreateInt64 takes ONE argument on this stack (verified: libairplay calls it as
         * `CFNumberCreateInt64(4, 0)` = one int64 across two ARM regs), not (alloc, type, ptr). */
        void *num = 0, *midNum = 0, *extraNum = 0;
        void *(*cfnum)(int64_t) = (void *(*)(int64_t))dlsym(RTLD_DEFAULT, "CFNumberCreateInt64");
        int formatIndex = spa_probe103_index();
        int midIndex = (formatIndex == SPA_APAC_48K_5_1_2) ? SPA_APAC_48K_5_1 : -1;
        int extraIndex = spa_probe103_extra_index(formatIndex);

        cfa_dictseti(dict, kType,      103);
        cfa_dictsetc(dict, kAudioType, "media", SIZE_MAX);
        cfa_dictseti(dict, kOut,       legacyMask);

        if (cfnum) {
            num = cfnum(formatIndex);
            if (midIndex >= 0) midNum = cfnum(midIndex);
            if (extraIndex >= 0) extraNum = cfnum(extraIndex);
        }
        if (num && (midIndex < 0 || midNum) && (extraIndex < 0 || extraNum)) {
            cfa_arrapp(ext, num);
            if (midNum) cfa_arrapp(ext, midNum);
            if (extraNum) cfa_arrapp(ext, extraNum);
            cfa_dictset(dict, kExt, ext);
            cfa_arrapp(result, dict);
            if (midNum && extraNum) {
                LOG_INFO(LOG_MODULE,
                         "probe103: /info audioFormats += {type:103, audioType:media, "
                         "audioOutputFormats:%#x, audioOutputFormatsExtended:[%d,%d,%d]} "
                         "(Atmos 5.1.2 + 5.1 + AAC bridge; now %d entries)",
                         legacyMask, formatIndex, midIndex, extraIndex, cfa_arrcount(result));
            } else if (extraNum) {
                LOG_INFO(LOG_MODULE,
                         "probe103: /info audioFormats += {type:103, audioType:media, "
                         "audioOutputFormats:%#x, audioOutputFormatsExtended:[%d,%d]} "
                         "(experimental AAC bridge; now %d entries)",
                         legacyMask, formatIndex, extraIndex, cfa_arrcount(result));
            } else {
                LOG_INFO(LOG_MODULE,
                         "probe103: /info audioFormats += {type:103, audioType:media, "
                         "audioOutputFormats:%#x, audioOutputFormatsExtended:[%d]} "
                         "(now %d entries)",
                         legacyMask, formatIndex, cfa_arrcount(result));
            }
        } else {
            LOG_ERROR(LOG_MODULE,
                      "probe103: CFNumberCreateInt64 unavailable — entry NOT added");
        }
        if (extraNum) cfa_rel(extraNum);
        if (midNum) cfa_rel(midNum);
        if (num) cfa_rel(num);
    }

    if (kExt) cfa_rel(kExt);
    if (kOut) cfa_rel(kOut);
    if (kAudioType) cfa_rel(kAudioType);
    if (kType) cfa_rel(kType);
    if (ext) cfa_rel(ext);
    if (dict) cfa_rel(dict);
    return result;
}

/* ---- control-SETUP response: add the "mainBuffered" feature token ---------------------------
 * The response key is `enabledFeatures` (the phone proposes under `features` in the REQUEST and reads
 * the negotiated set from `enabledFeatures` in the RESPONSE — established by the altscreen work).
 * Seed from whatever the receiver already accepted and add exactly one token; never echo the phone's
 * proposal, since each string flips a sibling endpoint flag. */
static int spa_augment_setup_response(void *session, void *request, void *response, uint32_t sequence)
{
    void *kReq, *proposed, *kEnab, *cur, *neg;
    long curN, i;
    int added = 0;
    unsigned mode;

    (void)session;
    if (!request || !response || !spa_cf_resolve()) return 0;

    /* control SETUP only — the media SETUPs carry no `features` proposal */
    kReq = cfa_str(0, "features", SPA_CFENC_UTF8);
    if (!kReq) return 0;
    proposed = cfa_dictget(request, kReq);
    if (!proposed) { cfa_rel(kReq); return 0; }
    cfa_rel(kReq);

    /* Retire the previous contract; the final response pass commits the new
     * owner only after all response mutations and paired /info preparation. */
    spa_set_mainbuffered_contract(session, 0, sequence, 0, 0, 0);
    mode = spa_probe103_mode();
    if (!mode) return 0;

    spa_write_control_plist(request, "request", sequence);
    spa_log_feature_array("control request features", proposed);
    if (!(mode & SPA_103_MODE_FEATURE)) {
        LOG_INFO(LOG_MODULE, "probe103: mode=info; mainBuffered response mutation disabled");
        return 0;
    }
    if (!spa_array_contains_string(proposed, "mainBuffered")) {
        LOG_WARN(LOG_MODULE,
                 "probe103: phone did not propose mainBuffered; not adding an unoffered feature");
        return 0;
    }

    kEnab = cfa_str(0, "enabledFeatures", SPA_CFENC_UTF8);
    if (!kEnab) return 0;
    cur  = cfa_dictget(response, kEnab);
    curN = cur ? cfa_arrcount(cur) : 0;
    neg  = cfa_arrm(0, 0, cfa_arr_cb);
    if (neg) {
        for (i = 0; i < curN; i++) {
            void *e = cfa_arridx(cur, i);
            if (e) cfa_arrapp(neg, e);
        }
        if (spa_array_contains_string(cur, "mainBuffered")) {
            added = 1; /* already accepted by stock: preserve it without duplicating the token */
        } else if (cfa_arrappc && cfa_arrappc(neg, "mainBuffered", SIZE_MAX) == 0) {
            added = 1;
        } else {
            void *s = cfa_str(0, "mainBuffered", SPA_CFENC_UTF8);
            if (s) { cfa_arrapp(neg, s); cfa_rel(s); added = 1; }
        }
        if (added) {
            cfa_dictset(response, kEnab, neg);
            LOG_INFO(LOG_MODULE,
                     "probe103: control SETUP response enabledFeatures includes proposed "
                     "mainBuffered (preserved %ld existing)", curN);
        }
        cfa_rel(neg);
    }
    cfa_rel(kEnab);
    return added;
}

/* Commit only after every response-mutating subscriber has finished. Preparing
 * the paired /info objects here avoids a second allocation-dependent contract
 * decision after mainBuffered has already been sent to the phone. */
static void spa_finalize_mainbuffered_contract(hook_setup_ctx_t *setup)
{
    void *requestKey = 0, *enabledKey = 0, *featureToken = 0;
    void *infoKey = 0, *infoValue = 0;
    void *proposed, *enabled;
    int accepted = 0, dcx = 0;

    if (!setup->session || !setup->request || !spa_cf_resolve()) return;
    requestKey = cfa_str(0, "features", SPA_CFENC_UTF8);
    if (!requestKey) { setup->result = setup->result ? setup->result : kNoMemoryErr; return; }
    proposed = cfa_dictget(setup->request, requestKey);
    cfa_rel(requestKey);
    if (!proposed) return; /* media SETUP must not retire the control contract */
    if (setup->result) goto commit;
    if (!setup->response) { setup->result = kNoMemoryErr; goto commit; }
    enabledKey = cfa_str(0, "enabledFeatures", SPA_CFENC_UTF8);
    featureToken = cfa_str(0, "mainBuffered", SPA_CFENC_UTF8);
    if (!enabledKey || !featureToken) { setup->result = kNoMemoryErr; goto commit; }
    enabled = cfa_dictget(setup->response, enabledKey);
    accepted = spa_array_contains_value(enabled, featureToken);
    if (!accepted) goto commit;
    if (!spa_array_contains_value(proposed, featureToken) || !spa_probe103()) {
        setup->result = kNotHandledErr;
        accepted = 0;
        goto commit;
    }
    infoKey = cfa_str(0, "mainBufferedInfo", SPA_CFENC_UTF8);
    infoValue = cfa_dictm(0, 0, cfa_dk_cb, cfa_dv_cb);
    if (!infoKey || !infoValue) {
        setup->result = kNoMemoryErr;
        accepted = 0;
    } else if (cfa_bool_true && spa_probe103_index() != SPA_AAC_LC_48K_STEREO) {
        /* AirPlaySender (_bufferedAudioEngine_updateInternalBadgeInfoAndPostNotificationIfNecessary)
         * downgrades "Dolby Atmos"/"Dolby Audio" badges to "Spatial Audio" whenever
         * IsDolbyCertified (mainBufferedInfo["DCXEnabled"]) is false, even while streaming
         * discrete 5.1.2 / 5.1 APAC. Set DCXEnabled=true whenever multichannel APAC is active. */
        void *dcxKey = cfa_str(0, "DCXEnabled", SPA_CFENC_UTF8);
        if (dcxKey) {
            cfa_dictset(infoValue, dcxKey, cfa_bool_true);
            cfa_rel(dcxKey);
            dcx = 1;
        }
    }
commit:
    if (!spa_set_mainbuffered_contract(setup->session, accepted, setup->sequence,
                                       infoKey, infoValue, dcx) && !setup->result)
        setup->result = -ECANCELED;
    STATE_TRACE("BUFFERED_CONTRACT", "setup_seq=%u accepted=%d dcx=%d result=%d",
                (unsigned)setup->sequence, accepted, dcx, setup->result);
    if (infoValue) cfa_rel(infoValue);
    if (infoKey) cfa_rel(infoKey);
    if (featureToken) cfa_rel(featureToken);
    if (enabledKey) cfa_rel(enabledKey);
}

static void spa_augment_server_info(void *session, void *info)
{
    const void *key = 0, *dict = 0;
    int dcx = 0;

    if (!session || !info || !spa_cf_resolve()) return;
    pthread_mutex_lock(&spa_contract_lock);
    if (spa_mainbuffered_session == session) {
        key = cfa_retain(spa_mainbuffered_info_key);
        dict = cfa_retain(spa_mainbuffered_info_value);
        dcx = spa_mainbuffered_dcx;
    }
    pthread_mutex_unlock(&spa_contract_lock);
    if (key && dict) {
        cfa_dictset(info, key, dict);
        if (cfa_dictget(info, key))
            LOG_INFO(LOG_MODULE,
                     "probe103: /info mainBufferedInfo={%s} added for negotiated mainBuffered",
                     dcx ? "DCXEnabled=true" : "");
        else
            LOG_ERROR(LOG_MODULE, "buffer103: paired /info insertion failed after final SETUP");
    }
    if (dict) cfa_rel(dict);
    if (key) cfa_rel(key);
}

static void spa_capture_setup_response(void *request, void *response, uint32_t sequence)
{
    void *kReq, *proposed, *kEnab, *enabled;

    if (!request || !response || !spa_probe103_mode() || !spa_cf_resolve()) return;
    kReq = cfa_str(0, "features", SPA_CFENC_UTF8);
    if (!kReq) return;
    proposed = cfa_dictget(request, kReq);
    cfa_rel(kReq);
    if (!proposed) return; /* not the control SETUP */

    spa_write_control_plist(response, "response", sequence);
    kEnab = cfa_str(0, "enabledFeatures", SPA_CFENC_UTF8);
    if (!kEnab) return;
    enabled = cfa_dictget(response, kEnab);
    cfa_rel(kEnab);
    spa_log_feature_array("final control response enabledFeatures", enabled);
}

static void spa_capture_server_info(void *info)
{
#if ENABLE_AUDIO_DIAGNOSTICS
    static volatile uint32_t info_sequence;
    char path[128];
    uint32_t sequence;

    if (!info || !spa_probe103_mode() || !spa_cf_resolve()) return;
    sequence = __sync_add_and_fetch(&info_sequence, 1);
    snprintf(path, sizeof(path), "/tmp/spatial_info_%u.bplist", (unsigned)sequence);
    spa_write_plist_path(info, path);
#else
    (void)info;
#endif
}

/* ---- control-plane trace for buffered media ------------------------------------------------
 *
 * A type-103 hose is not represented in stock 210's receiver-session object.  The data socket can
 * therefore be perfectly healthy while a later RTSP control request (feedback, rate/anchor, etc.)
 * observes only the stock 100/101 streams and causes the sender to pause.  Trace the public control
 * boundary before changing any semantics: old libairplay's request processors call this exported
 * entry through the PLT, so one interposer captures the exact command and its generated response.
 *
 * Vehicle measurement proved the stock {type:100,sr:<measured>} response is the
 * sender's only clock reference even while buffered media is active. Preserve it.
 * The old empty-list rewrite remains only behind explicit AUDIO_FEEDBACK_BLANK=1
 * for reproducing that failure; SPATIAL_103 gates logs and plist files. */
/* Extract CarPlay modesChanged speechMode (1=speaking, 2=recognizing) from
 * appStates[{appStateID:1, speechMode:N}]. Returns 1 if found. */
static int spa_cf_read_speech_recognizing(const void *params, int *recognizingOut)
{
    void *key, *appStates;
    long count, i;

    if (!params || !recognizingOut || !cfa_arrcount || !cfa_arridx) return 0;
    key = cfa_str(0, "appStates", SPA_CFENC_UTF8);
    if (!key) return 0;
    appStates = cfa_dictget(params, key);
    cfa_rel(key);
    if (!appStates) return 0;
    count = cfa_arrcount(appStates);
    for (i = 0; i < count; i++) {
        const void *item = cfa_arridx(appStates, i);
        int64_t stateId = 0, speechMode = 0;

        if (!item) continue;
        if (spa_cf_get_i64(item, "appStateID", &stateId) && stateId == 1 &&
            spa_cf_get_i64(item, "speechMode", &speechMode)) {
            *recognizingOut = (speechMode == 2);
            return 1;
        }
    }
    return 0;
}

static void spa_on_control(hook_control_ctx_t *control)
{
#if ENABLE_AUDIO_DIAGNOSTICS
    static volatile uint32_t controlSequence;
    char path[144];
#endif
    int recognizing = 0;

    control->command_text[0] = '\0';
    if (spa_probe103() && spa_cf_resolve()) {
        if (!control->command || !cfa_strgetc ||
            !cfa_strgetc(control->command, control->command_text,
                         (int)sizeof(control->command_text), SPA_CFENC_UTF8))
            snprintf(control->command_text, sizeof(control->command_text),
                     "<non-string:%p>", control->command);

        if (strcmp(control->command_text, "modesChanged") == 0 && control->params &&
            spa_cf_read_speech_recognizing(control->params, &recognizing)) {
            spa_pcm_sink_on_speech_mode(recognizing);
        } else if (strcmp(control->command_text, "duckAudio") == 0 ||
                   strcmp(control->command_text, "unduckAudio") == 0) {
            LOG_WARN(LOG_MODULE, "audio control: %s session=%p",
                     control->command_text, control->session);
        }

#if ENABLE_AUDIO_DIAGNOSTICS
        if (log_verbose()) {
        control->trace_sequence = __sync_add_and_fetch(&controlSequence, 1);
        control->tracing = 1;
        LOG_WARN(LOG_MODULE,
                 "probe103 control[%u]: -> command=%s flags=%#x session=%p qualifier=%p params=%p",
                 (unsigned)control->trace_sequence, control->command_text,
                 (unsigned)control->flags, control->session, control->qualifier, control->params);
        if (getenv("AUDIO_DUMP_CONTROL") != NULL) {
        if (control->qualifier) {
            snprintf(path, sizeof(path), "/tmp/spatial_controlcmd_%u_qualifier.bplist",
                     (unsigned)control->trace_sequence);
            spa_write_plist_path(control->qualifier, path);
        }
        if (control->params) {
            snprintf(path, sizeof(path), "/tmp/spatial_controlcmd_%u_params.bplist",
                     (unsigned)control->trace_sequence);
            spa_write_plist_path(control->params, path);
        }
        }
        }
#endif
    }

    control->feedback_query = strcmp(control->command_text, "updateFeedback") == 0;
    if (control->feedback_query) {
        pthread_mutex_lock(&spa_pcm_sink.lock);
        control->feedback_epoch = spa_pcm_sink.route.epoch;
        control->feedback_nonmedia = spa_media_route_nonmedia(&spa_pcm_sink.route);
        pthread_mutex_unlock(&spa_pcm_sink.lock);
    }
}

static void spa_on_control_response(hook_control_ctx_t *control)
{
#if ENABLE_AUDIO_DIAGNOSTICS
    char path[144];
#endif
    void *session = control->session;
    void **responseOut = control->response_out;
    const char *commandText = control->command_text;
    int result = control->result;
    int feedbackQuery = control->feedback_query;
    int feedbackAllowed = 0, feedbackMedia = 0;

    if (feedbackQuery) {
        /* Do not hold routeLock across stock Control (it may re-enter us).
         * Serialize cache publication with voice Prepare's invalidation. */
        pthread_mutex_lock(&spa_pcm_sink.routeLock);
        pthread_mutex_lock(&spa_pcm_sink.lock);
        feedbackAllowed = spa_media_route_feedback_allowed(&spa_pcm_sink.route,
                                            control->feedback_epoch,
                                            control->feedback_nonmedia);
        feedbackMedia = spa_media_route_has_media(&spa_pcm_sink.route);
        pthread_mutex_unlock(&spa_pcm_sink.lock);
    }

    /* A live trace of phone-lock/backgrounding establishes the exact gap:
     * type-100 TearDown closes its QSA stream while type-103 and its retained
     * QSA handle continue playing.  Stock then returns NULL here.  Do not
     * replay its final sample-rate forever: a track-switch trace captured
     * 48082.29 -> 48080.23 Hz during the handoff and the old cache advertised
     * that transient for 276 seconds.  Publish the retained sink's nominal
     * contract during measurement warmup, then its measured blocking-write
     * cadence.  The cached stock response remains a fail-safe only when the
     * detached QSA ownership state is unavailable. */
    if (feedbackAllowed && result == 0 && responseOut &&
        strcmp(commandText, "updateFeedback") == 0 &&
        spa103_is_active_for_session(session)) {
        if (*responseOut) {
            if (feedbackMedia) spa_feedback_cache(session, *responseOut);
        } else {
            double rateHz = 0.0;
            int measured = 0;

            if (spa_pcm_sink_detached_feedback_rate(&rateHz, &measured))
                *responseOut = spa_feedback_create_realtime_clock(rateHz);
            if (*responseOut) {
                LOG_WARN(LOG_MODULE,
                         "buffer103: updateFeedback published detached QSA clock "
                         "sr=%.6f source=%s session=%p",
                         rateHz, measured ? "measured" : "nominal-warmup", session);
            } else {
                *responseOut = spa_feedback_copy_cached(session);
                if (*responseOut)
                    LOG_WARN(LOG_MODULE,
                             "buffer103: updateFeedback fell back to the last stock clock "
                             "while detached QSA rate is unavailable session=%p",
                             session);
            }
            /* A buffered stream may be the first media stream in a cold
             * CarPlay session.  In that shape there is no stock type-100
             * response to cache and no detached QSA handle from which to
             * measure cadence yet.  Returning NULL repeats the exact broken
             * contract measured on the car: type 103 is active and decoded,
             * but the sender has no render-clock reference until foregrounding
             * Music happens to create type 100.  Bootstrap with the endpoint's
             * already-negotiated 48-kHz contract; once a stock or detached
             * clock exists, the branches above supersede this nominal value. */
            if (!*responseOut) {
                *responseOut = spa_feedback_create_realtime_clock((double)SPA_SR);
                if (*responseOut)
                    LOG_WARN(LOG_MODULE,
                             "buffer103: updateFeedback published nominal cold-start "
                             "clock sr=%u session=%p",
                             (unsigned)SPA_SR, session);
            }
            if (!*responseOut)
                LOG_ERROR(LOG_MODULE,
                          "buffer103: updateFeedback has no stock response and no cached "
                          "clock for active type-103 session=%p",
                          session);
        }
    }

    if (feedbackQuery) pthread_mutex_unlock(&spa_pcm_sink.routeLock);

#if ENABLE_AUDIO_DIAGNOSTICS
    if (control->tracing) {
        LOG_WARN(LOG_MODULE,
                 "probe103 control[%u]: <- command=%s result=%d%s response=%p",
                 (unsigned)control->trace_sequence, commandText, result, ap_status(result),
                 responseOut ? *responseOut : (void *)0);
        if (responseOut && *responseOut && getenv("AUDIO_DUMP_CONTROL") != NULL) {
            snprintf(path, sizeof(path), "/tmp/spatial_controlcmd_%u_response.bplist",
                     (unsigned)control->trace_sequence);
            spa_write_plist_path(*responseOut, path);
        }
    }
#endif
#if ENABLE_STATE_TRACE
    if (commandText[0]) {
        int hasResponse = responseOut && *responseOut;
        int hasClock = hasResponse &&
                       strcmp(commandText, "updateFeedback") == 0 &&
                       spa_feedback_has_realtime_clock(*responseOut);
        STATE_TRACE("AIRPLAY_CONTROL",
                    "command=%s flags=0x%x session=%p result=%d response=%d "
                    "realtime_clock=%d buffered_active=%d",
                    commandText, (unsigned)control->flags, session, result,
                    hasResponse ? 1 : 0, hasClock ? 1 : 0,
                    spa103_is_active_for_session(session));
    }
#endif
}

/* ---- module init ---------------------------------------------------------------------------- */

/* Same test spa_inspect_setup_request() makes, re-run on the response side.
 * The two callbacks used to share a local `setupHas103` inside altscreen's
 * wrapper; re-deriving it from the request is one CF lookup and keeps the seam
 * callbacks free of state that would have to be keyed by sequence. */
static int spa_request_has_103(void *request)
{
    if (!request || !spa_probe103_mode() || !spa_cf_resolve()) return 0;
    return spa_find_setup_stream(request, SPA_103_STREAM_TYPE) != 0;
}

/* ---- AirPlay seam callbacks (declared in audio_module_def) ------------------
 * Deliberately NOT gated on altScreen: type-103 buffered media has nothing to
 * do with the cluster stream and must work with the altScreen advert off.  Each
 * of these gates itself on its own policy variables and is a no-op without
 * them. */

/* Stock AirPlay 210 rejects type 103 before producing a response.  Inspect and
 * capture the phone's request first, so the receiver is built from what it
 * really sends rather than a guessed schema. */
static void spa_on_setup_request(hook_setup_ctx_t *setup)
{
#if ENABLE_LOGGING
    spa_log_audio_setup(setup->request, setup->sequence);
#endif
    if (spa_request_has_103(setup->request)) {
        pthread_mutex_lock(&spa103_lock);
        spa103_setup_session = setup->session;
        spa103_setup_sequence = setup->sequence;
        spa103_setup_valid = 1;
        pthread_mutex_unlock(&spa103_lock);
    }
    spa_state_trace_setup(setup->request, setup->sequence, "request", -1);
    spa_inspect_setup_request(setup->request, setup->sequence);
}

static void spa_on_setup_response(hook_setup_ctx_t *setup)
{
    int has103 = spa_request_has_103(setup->request);

    spa_note_setup_result(has103, setup->result, setup->response, setup->sequence);
    if (!setup->session || !setup->request || !setup->response) return;
    if (setup->result != 0) return;

    /* Stock 210 logs type 103 as unsupported but returns success with an empty
     * dictionary.  Supply the receiver-owned dataPort before the response
     * leaves the seam; otherwise iOS closes the complete screen session as soon
     * as playback starts. */
    if (has103) {
        /* These are CF dictionaries, not opaque stock-session internals.
         * Keep our own references across a concurrent full teardown. */
        const void *request = cfa_retain(setup->request);
        const void *response = cfa_retain(setup->response);
        int rc = request && response ?
            spa_setup_buffered_receiver(setup->session, (void *)request,
                                         (void *)response, setup->sequence) : -ENOMEM;
        if (response) cfa_rel(response);
        if (request) cfa_rel(request);
        if (rc != 0) { setup->result = rc; return; }
    }
    spa_augment_setup_response(setup->session, setup->request, setup->response,
                               setup->sequence);
}

/* After every module has merged its own keys into the response. */
static void spa_on_setup_response_final(hook_setup_ctx_t *setup)
{
    spa_finalize_mainbuffered_contract(setup);
    spa_state_trace_setup(setup->response, setup->sequence, "response",
                          setup->result);
    if (setup->request && setup->response)
        spa_capture_setup_response(setup->request, setup->response, setup->sequence);
}

/* spa_capture_server_info() predates the seam and takes only the dictionary. */
static void spa_capture_server_info_seam(void *session, void *info)
{
    /* Pair with the accepted control contract after all /info mutators. */
    spa_augment_server_info(session, info);
    spa_capture_server_info(info);
}

static void spa_on_teardown(void *session, void *request, int reason)
{
    LOG_WARN(LOG_MODULE, "audio TEARDOWN scope=%s reason=%d",
             request ? "stream" : "full", reason);
    STATE_TRACE("AUDIO_TEARDOWN",
                "session=%p scope=%s reason=%d",
                session, request ? "stream" : "full", reason);
    /* A live type-103 socket belongs to this session and must be stopped before
     * stock frees it, independent of altScreen and of the runtime marker. */
    if (!request) {
        spa_rt_clear_playback();
        spa_np_clear_content();
    }
    spa_teardown_buffered_receiver(session, request);
}

static void spa_audio_on_state(hook_context_t *ctx, int event, void *data)
{
    (void)ctx;
    (void)data;
    if (event == HOOK_EVENT_IDENTIFY_START || event == HOOK_EVENT_DISCONNECT) {
        spa_rt_clear_playback();
        spa_np_clear_content();
    }
}

/* Stop the type-103 receiver at process teardown.  Without this the receiver
 * thread outlived every stock object it reads, because its only stop path was
 * a per-session AirPlay TearDown that a crashing or killed session never
 * delivers. */
static void audio_shutdown(void)
{
    pthread_mutex_lock(&spa103_lock);
    spa103_setup_valid = 0;
    pthread_mutex_unlock(&spa103_lock);
    spa103_stop_receiver(0, 1, 0);
    spa_rt_upmix_stop();
}

static void audio_init(void)
{
    const spa_audio_config_t *config = spa_audio_config();
    unsigned bit, channels;
    LOG_WARN(LOG_MODULE, "audio hardware policy: externalAmp=%d voiceGainQ13=%u processing=%s",
             config->externalAmp, (unsigned)config->voiceGainQ13,
             config->externalAmp ? "external" : "bypass (rate upgrades only)");
    spa_tune(&bit, &channels);
    if (spa_enabled()) {
        LOG_INFO(LOG_MODULE,
                 "audio policy: spatial=%d atmos=%d mode=%s buffered=%d; "
                 "PCM fallback armed bit%u/%uch; codec=%s",
                 config->buffered && !config->atmos, config->atmos,
                 config->atmosMode == SPA_ATMOS_DOWNMIX ? "downmix" :
                 config->atmosMode == SPA_ATMOS_DROP ? "drop" : "passthrough",
                 config->buffered, bit, channels,
                 getenv(SPA_APAC_CODEC_PATH_ENV) ?
                 getenv(SPA_APAC_CODEC_PATH_ENV) : SPA_APAC_CODEC_DEFAULT_PATH);
        if (config->realtimeUpmix &&
            config->stereoUpmixBackend != SPA_STEREO_UPMIX_OFF) {
            /* Load the mask blob now: the sink params path must not read files. */
            LOG_WARN(LOG_MODULE, "audio realtime upmix: enabled, scene renderer, mask net %s",
                     !spa_scene_runtime_mask_blob() ? "none (spatial only)" : "loaded, on the worker");
        }
    }
    else
        LOG_INFO(LOG_MODULE, "audio policy OFF (%s) -> stock stereo",
                 config->externalAmp ? "AUDIO_SPATIAL=0, AUDIO_SPATIAL_ATMOS=0"
                                     : "no external amplifier");
}

/* iAP2 NowPlayingUpdate (0x5001) from the phone, on Cinemo's receive thread:
 * a changed MediaItemPersistentIdentifier (group 0 attribute 0, which the
 * stock StartNowPlayingUpdates subscribes, iap2_protocol.c) is a track change
 * for the SCENE renderer's song memory.  The realtime upmix state belongs to
 * stock's audio thread, so only the flag crosses (spa_rt_upmix_track_change);
 * the type-103 path has its own sample-exact signal (the APAP transition id).
 * Also tracks dedicated spoken apps (group 1 attr 0x10) and exact spoken
 * genres (group 0 attr 0x10) so podcasts/audiobooks smoothly fade stereo
 * UpMix to dry stereo without altering the saved MMI UpMix level. */
static bool spa_audio_on_message(hook_context_t *ctx, const iap2_frame_t *frame)
{
    iap2_tlv_t group, attribute;
    size_t offset = 0;

    int status = SPA_NP_UNKNOWN;
    int hasItem = 0, hasTitle = 0, hasDuration = 0, hasApp = 0, hasGenre = 0;
    uint64_t item = 0;
    uint32_t duration = 0;
    char title[sizeof(spa_np_state.lastTitle)] = { 0 };
    char app[MEDIA_NAV_BUNDLE_MAX] = { 0 };
    char genre[64] = { 0 };
#if ENABLE_AUDIO_DIAGNOSTICS
    int hasChapterCount = 0;
    int chapterCount = -1;
    uint32_t g1Mask = 0;
#endif

    if (!ctx || !frame || ctx->direction != MSG_DIR_INCOMING ||
        frame->msgid != IAP2_MSG_NOW_PLAYING_UPDATE || !frame->payload)
        return false;

    while (offset < frame->payload_len &&
           iap2_parse_tlv(frame->payload + offset, frame->payload_len - offset, &group)) {
        size_t at = 0;

        offset += group.len;
        if (group.id != 0u && group.id != 1u) continue;
        while (at < group.value_len &&
               iap2_parse_tlv(group.value + at, group.value_len - at, &attribute)) {
            at += attribute.len;
            if (group.id == 1u) {
#if ENABLE_AUDIO_DIAGNOSTICS
                if (attribute.id < 32u) g1Mask |= (1u << attribute.id);
#endif
                /* Partial updates (elapsed time, artwork) omit status. */
                if (attribute.id == 0u) {
                    if (attribute.value_len != 1u || attribute.value[0] > SPA_NP_SEEK_BACKWARD ||
                        status != SPA_NP_UNKNOWN) return false;
                    status = attribute.value[0];
                } else if (attribute.id == 0x10u) {
                    char tmp[MEDIA_NAV_BUNDLE_MAX];
                    if (spa_iap2_copy_string(&attribute, tmp, sizeof(tmp)) && tmp[0] != '\0') {
                        memcpy(app, tmp, sizeof(app));
                        hasApp = 1;
                    }
                }
                continue;
            }
            if (attribute.id == 0u && attribute.value_len == 8u) {
                unsigned i;

                item = 0;
                for (i = 0; i < 8u; i++) item = item << 8 | attribute.value[i];
                hasItem = 1;
            } else if (attribute.id == 0x01u) {
                char tmp[sizeof(title)];
                if (spa_iap2_copy_string(&attribute, tmp, sizeof(tmp)) && tmp[0] != '\0') {
                    memcpy(title, tmp, sizeof(title));
                    hasTitle = 1;
                }
            } else if (attribute.id == 0x04u && attribute.value_len == 4u) {
                duration = ((uint32_t)attribute.value[0] << 24) |
                           ((uint32_t)attribute.value[1] << 16) |
                           ((uint32_t)attribute.value[2] << 8) |
                           (uint32_t)attribute.value[3];
                hasDuration = 1;
            } else if (attribute.id == 0x10u) {
                if (spa_iap2_copy_string(&attribute, genre, sizeof(genre)))
                    hasGenre = 1;
#if ENABLE_AUDIO_DIAGNOSTICS
            } else if (attribute.id == 0x1bu &&
                       (attribute.value_len == 2u || attribute.value_len == 4u)) {
                unsigned i;
                uint32_t v = 0;

                for (i = 0; i < attribute.value_len; i++) v = (v << 8) | attribute.value[i];
                chapterCount = v > 65535u ? 65535 : (int)v;
                hasChapterCount = 1;
#endif
            }
        }
        if (at != group.value_len) return false;
    }
    if (offset != frame->payload_len) return false;

    {
        char logApp[MEDIA_NAV_BUNDLE_MAX] = { 0 };
        uint32_t prevMask, newMask;
        int spokenApp, spokenGenre;

        pthread_mutex_lock(&spa_np_lock);
        prevMask = __atomic_load_n(&spa_np_spoken_mask, __ATOMIC_RELAXED);
        spokenApp = (prevMask & SPA_NP_SPOKEN_APP_BIT) != 0u;
        spokenGenre = (prevMask & SPA_NP_SPOKEN_GENRE_BIT) != 0u;

        {
            const int appChanged = hasApp && strcasecmp(app, spa_np_state.lastApp) != 0;
            const int validPid = hasItem && item != 0u;
            const int pidChanged = validPid &&
                (!spa_np_state.haveLastItem || item != spa_np_state.lastItem);
            const int fallbackChanged = !validPid && (
                (hasTitle && spa_np_state.lastTitle[0] &&
                 strcmp(title, spa_np_state.lastTitle) != 0) ||
                (hasDuration && spa_np_state.haveLastDuration &&
                 duration != spa_np_state.lastDuration));

            if (hasItem) {
                if (spa_np_state.haveLastItem && item != spa_np_state.lastItem)
                    (void)__sync_lock_test_and_set(&spa_rt_upmix_track_change, 1u);
                if (validPid) {
                    spa_np_state.lastItem = item;
                    spa_np_state.haveLastItem = 1;
                }
            }
            if (appChanged || pidChanged) {
                spa_np_state.lastTitle[0] = '\0';
                spa_np_state.haveLastDuration = 0;
            }
            if (hasTitle) snprintf(spa_np_state.lastTitle, sizeof(spa_np_state.lastTitle), "%s", title);
            if (hasDuration) {
                spa_np_state.lastDuration = duration;
                spa_np_state.haveLastDuration = 1;
            }
            if (hasApp) {
                snprintf(spa_np_state.lastApp, sizeof(spa_np_state.lastApp), "%s", app);
                spokenApp = media_nav_is_spoken_app(app);
            }
            if (hasGenre) {
                spokenGenre = spa_genre_is_spoken(genre);
            } else if (appChanged || pidChanged || fallbackChanged) {
                spokenGenre = 0;
            }
            newMask = (spokenApp ? SPA_NP_SPOKEN_APP_BIT : 0u) |
                      (spokenGenre ? SPA_NP_SPOKEN_GENRE_BIT : 0u);
            __atomic_store_n(&spa_np_spoken_mask, newMask, __ATOMIC_RELEASE);
            snprintf(logApp, sizeof(logApp), "%s", spa_np_state.lastApp);
        }
        pthread_mutex_unlock(&spa_np_lock);

        if ((newMask != 0u) != (prevMask != 0u)) {
            char playerBuf[MEDIA_NAV_BUNDLE_MAX];
            snprintf(playerBuf, sizeof(playerBuf), "%s", logApp);
            LOG_WARN(LOG_MODULE, "audio content: spoken=%d (app=%d genre=%d) player=%s",
                     newMask != 0u ? 1 : 0, spokenApp, spokenGenre,
                     playerBuf[0] ? spa_log_token(playerBuf) : "<unknown>");
        }
#if ENABLE_AUDIO_DIAGNOSTICS
        if (log_verbose() && (hasApp || hasGenre || hasChapterCount)) {
            char playerBuf[MEDIA_NAV_BUNDLE_MAX];
            char genreBuf[sizeof(genre)];
            snprintf(playerBuf, sizeof(playerBuf), "%s", logApp);
            snprintf(genreBuf, sizeof(genreBuf), "%s", genre);
            LOG_INFO(LOG_MODULE,
                     "audio content meta: app=%s genre=%s ch=%d g1_mask=0x%x spoken=%d",
                     playerBuf[0] ? spa_log_token(playerBuf) : "<unknown>",
                     hasGenre ? (genreBuf[0] ? spa_log_token(genreBuf) : "<empty>") : "<omitted>",
                     chapterCount, (unsigned)g1Mask, newMask != 0u ? 1 : 0);
        }
#endif

        if (status != SPA_NP_UNKNOWN &&
            __atomic_exchange_n(&spa_rt_playback_status, status, __ATOMIC_ACQ_REL) != status) {
            static const char *const kStatusNames[] = {
                "stopped", "playing", "paused", "seek_fwd", "seek_bwd"
            };
            char player[MEDIA_NAV_BUNDLE_MAX] = { 0 };
            const char *name = (status >= 0 && status <= SPA_NP_SEEK_BACKWARD) ?
                kStatusNames[status] : "unknown";
            if (logApp[0]) snprintf(player, sizeof(player), "%s", logApp);
            else media_nav_get_bundle_id(player, sizeof(player));
            LOG_WARN(LOG_MODULE, "audio realtime: Now Playing status=%d (%s) app=%s",
                     status, name, *player ? spa_log_token(player) : "<unknown>");
        }
    }
    return false;                       /* stock keeps every message */
}

static const uint16_t spa_audio_msg_filter[] = { IAP2_MSG_NOW_PLAYING_UPDATE };

/* Audio is an AirPlay-side module: it needs the SETUP request before stock sees
 * it, the response after stock and again after every other module has merged
 * into it, the finished /info dictionary, and the session teardown.  The one
 * iAP2 message it reads is NowPlayingUpdate, for playback and track changes.
 * AirPlayReceiverServerPlatformCopyProperty and the QSA writers stay
 * interposed in this file — each has exactly one consumer, so they need no
 * framework seam. */
const hook_module_def_t audio_module_def = {
    .name = "audio",
    .priority = HOOK_PRIORITY_HIGH,
    .msg_filter = spa_audio_msg_filter,
    .msg_filter_count = sizeof(spa_audio_msg_filter) / sizeof(spa_audio_msg_filter[0]),
    .on_message = spa_audio_on_message,
    .on_state = spa_audio_on_state,
    .on_init = audio_init,
    .on_shutdown = audio_shutdown,
    .airplay = {
        .on_setup_request = spa_on_setup_request,
        .on_setup_response = spa_on_setup_response,
        .on_setup_response_final = spa_on_setup_response_final,
        .on_server_info_final = spa_capture_server_info_seam,
        .on_teardown = spa_on_teardown,
        .on_control = spa_on_control,
        .on_control_response = spa_on_control_response
    }
};
