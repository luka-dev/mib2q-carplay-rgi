/*
 * usb_upmix.c -- the CarPlay stereo upmix (hook/audio/stereo_upmix.c) for the
 * unit's own media player: USB stick, SD card, CD, Bluetooth audio.
 *
 * Preloaded into eso/bin/apps/media only (LD_PRELOAD in medialauncher.json), as a
 * library of its own: libcarplay_hook.so belongs to dio_manager and must not come along.
 *
 * media plays everything through one Cinemo plugin, libNmeAudioDevice.so, on
 * ent1p / mpl1_int_ent: a device that takes 6 channels, 48 kHz, S32 and nothing
 * else.  A stereo song is opened as 2 channels S16 or S24, libasound's plugin
 * layer converts it to 6 (rears silent), and the plugin labels it stereo for the
 * amplifier with DCMD_PCM_SET_SAD_METADATA (asad 0xc0).  A 5.1 file takes the
 * same path with 6 channels and asad 0xfc.  So for a stereo song this file
 *   - configures the device with 6 channels S32, what a 5.1 file ends up as;
 *   - renders each fragment with the upmix before it is written;
 *   - changes the label from 0xc0 to 0xfc;
 *   - keeps showing the plugin the 2-channel geometry it asked for: fragment
 *     size, byte counters, voice map.
 *
 * The UpMix level changes live, like for CarPlay.  Off is a level too: the stream
 * still goes out as 5.1, with plain stereo in it, because the player may keep one
 * stream open over many songs and seeks, and a stream configured as stock could
 * not be switched on later.  mod/no_usb_upmix.txt at install time is the way to
 * the untouched stock sound.
 *
 * Everything else (mono, 5.1, other rates, capture, other callers, no external
 * amplifier, any error while setting up) goes to libasound untouched.
 * After setup nothing in here can stop the music: a period that takes too long
 * switches to the plain stereo signal (rt_upmix_guard.h), like for CarPlay.
 *
 * usb_upmix_start.c decides before main() whether any of this may run.  The
 * setup needs dlsym() and waits for the first snd_pcm_open_name().  libasound calls its own public functions
 * through the PLT, so they come back in here from inside a real call; `inside`
 * (per thread) sends those straight on.
 */
#include <sys/asoundlib.h>

#include "audio/stereo_upmix.h"
#include "audio/scene_mask_worker.h"
#include "audio/rt_upmix_guard.h"
#include "usb_upmix_state.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef USB_UPMIX_HOOKS
#define USB_UPMIX_HOOKS "/mnt/app/root/hooks/"
#endif
#ifndef USB_UPMIX_LEVEL_FILE
#define USB_UPMIX_LEVEL_FILE "/mnt/persist/carplay/usb_upmix_level"   /* CarPlaySettingsUi: "0".."2" */
#endif
#ifndef USB_UPMIX_CALLER
#define USB_UPMIX_CALLER "libNmeAudioDevice"
#endif
#define ENV_FILE  USB_UPMIX_HOOKS "carplay.env"
#define BLOB_FILE USB_UPMIX_HOOKS "scene_masknet_v2.bin"
#define EXPORT __attribute__((visibility("default")))

enum {
    RATE = 48000,
    OUT_CHANNELS = 6,
    OUT_FRAME = OUT_CHANNELS * 4,
    MAX_FRAMES = SPA_STEREO_UPMIX_MAX_FRAMES,
    LOG_LIMIT = 65536,
    LEVEL_POLL_WRITES = 32            /* about twice a second */
};
#define SAD_SET  0x8018fa01u          /* DCMD_PCM_SET_SAD_METADATA, see audio_hook.c */
#define SAD_GET  0x4018fa00u
#define SAD_SIZE 24u                  /* spa_sad_metadata_t; asad is byte 1 */
#define ASAD_STEREO 0xc0u
#define ASAD_51     0xfcu

/* ---- the real functions -------------------------------------------------- */
static struct {
    int (*open_name)(snd_pcm_t **, char *, int);
    int (*params)(snd_pcm_t *, snd_pcm_channel_params_t *);
    int (*setup)(snd_pcm_t *, snd_pcm_channel_setup_t *);
    int (*get_voices)(snd_pcm_t *, int, snd_pcm_voice_conversion_t *);
    int (*set_voices)(snd_pcm_t *, int, snd_pcm_voice_conversion_t *);
    ssize_t (*write)(snd_pcm_t *, const void *, size_t);
    int (*status)(snd_pcm_t *, snd_pcm_channel_status_t *);
    int (*flush)(snd_pcm_t *, int);
    int (*drain)(snd_pcm_t *);
    int (*close)(snd_pcm_t *);
    int (*info)(snd_pcm_t *, snd_pcm_channel_info_t *);
    int (*descriptor)(snd_pcm_t *, int);
    int (*devctl)(int, int, void *, size_t, int *);
    void *(*dlopen)(const char *, int);
} real;
static pthread_once_t real_once = PTHREAD_ONCE_INIT;

static void resolve(void)
{
#define REAL(field, name) *(void **)&real.field = dlsym(RTLD_NEXT, name)
    REAL(open_name, "snd_pcm_open_name");
    REAL(params, "snd_pcm_plugin_params");
    REAL(setup, "snd_pcm_plugin_setup");
    REAL(get_voices, "snd_pcm_plugin_get_voice_conversion");
    REAL(set_voices, "snd_pcm_plugin_set_voice_conversion");
    REAL(write, "snd_pcm_plugin_write");
    REAL(status, "snd_pcm_plugin_status");
    REAL(flush, "snd_pcm_plugin_flush");
    REAL(drain, "snd_pcm_plugin_playback_drain");
    REAL(close, "snd_pcm_close");
    REAL(info, "snd_pcm_channel_info");
    REAL(descriptor, "snd_pcm_file_descriptor");
    REAL(devctl, "devctl");
    REAL(dlopen, "dlopen");
#undef REAL
}

#define RESOLVE(field, missing) \
    do { pthread_once(&real_once, resolve); if (!real.field) return (missing); } while (0)

/* ---- state --------------------------------------------------------------- */
static struct {
    pthread_mutex_t lock;             /* open, params, close: never the audio thread */
    pthread_key_t inside_key;
    int ready;                        /* 0 = not set up, 1 = usable, -1 = stays off */
    enum spa_upmix_profile profile;
    snd_pcm_t *tracked;               /* the player's device, opened and suitable */
    snd_pcm_t *volatile active;       /* == tracked while its stream is being upmixed */
    int fd;                           /* of active, for the label */
    int in_format;
    unsigned in_frame;                /* bytes per frame the player writes */
    volatile unsigned relabelled;
    volatile unsigned reset_wanted;   /* the player dropped or ended the stream */
    int level, level_stored;          /* level_stored: read from the file, not the default */
    struct stat level_stat;

    /* the audio thread's */
    spa_rt_upmix_guard_t guard;
    uint64_t last_ns, total_ns;
    unsigned writes, broken;
    size_t pending, pending_off;      /* rendered frames the device did not take yet */
} st = { .lock = PTHREAD_MUTEX_INITIALIZER, .fd = -1 };

static struct spa_stereo_upmix upmix;
static struct spa_scene_mask_worker worker;
static int worker_started;
static struct scene_voc voc;
static unsigned char voc_blob[SVOC_BLOB_BYTES] SMASK_ALIGN16;
static struct scene_mask_weights mask_blob;
static float in_f32[MAX_FRAMES * 2];
static float out_f32[MAX_FRAMES * OUT_CHANNELS];
static int32_t out_s32[MAX_FRAMES * OUT_CHANNELS];

static void say(const char *fmt, ...)
{
    char line[256];
    struct stat s;
    va_list ap;
    int fd, n, keep = errno;

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    fd = open(USB_UPMIX_LOG_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        if (fstat(fd, &s) == 0 && s.st_size < LOG_LIMIT) (void)!write(fd, line, (size_t)n);
        close(fd);
    }
    errno = keep;
}

static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

/* Keeps the launch count the launcher wrote. */
static void set_phase(char phase)
{
    int fd = open(USB_UPMIX_STATE_FILE, O_WRONLY);

    if (fd < 0) return;
    (void)!write(fd, &phase, 1);
    close(fd);
}

static int inside(void) { return st.ready != 1 || pthread_getspecific(st.inside_key) != NULL; }
static void enter(void) { (void)pthread_setspecific(st.inside_key, &st); }
static void leave(void) { (void)pthread_setspecific(st.inside_key, NULL); }

/* The stream is ours and this call comes from the player, not from libasound. */
static int ours(snd_pcm_t *handle)
{
    return handle && handle == __atomic_load_n(&st.active, __ATOMIC_ACQUIRE) && !inside();
}

/* ---- one-time setup ------------------------------------------------------ */
static int read_profile(void)
{
    static const char key[] = "export AUDIO_AMP_MODE=";
    char line[256];
    int found = 0;
    FILE *f = fopen(ENV_FILE, "r");

    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        char *value = line + sizeof(key) - 1;

        if (strncmp(line, key, sizeof(key) - 1)) continue;
        value[strcspn(value, "\r\n")] = 0;
        found = 1;
        if (!strcmp(value, "external")) st.profile = SPA_UPMIX_PROFILE_STOCK_51;
        else if (!strcmp(value, "external_512")) st.profile = SPA_UPMIX_PROFILE_CLEAR_512;
        else found = 0;
    }
    fclose(f);
    return found;
}

static int read_blob(size_t *len)
{
    FILE *f = fopen(BLOB_FILE, "rb");
    int whole;

    if (!f) return 0;
    *len = fread(voc_blob, 1, sizeof(voc_blob), f);
    whole = !ferror(f) && fgetc(f) == EOF && !ferror(f);
    fclose(f);
    if (!whole || *len < 36u + sizeof(mask_blob)) return 0;
    if (memcmp(voc_blob, SVOC_MAGIC, 8) && memcmp(voc_blob, SVOC2_MAGIC, 8)) return 0;
    memcpy(&mask_blob, voc_blob + 36, sizeof(mask_blob));
    return scene_mask_weights_valid(&mask_blob);
}

static size_t voc_len;

static void set_up_locked(void)
{
    st.ready = -1;
    if (usb_upmix_stock) return;
    set_phase('s');
    if (!real.params || !real.setup || !real.get_voices || !real.set_voices || !real.write ||
        !real.status || !real.flush || !real.drain || !real.close || !real.info ||
        !real.descriptor || !real.devctl)
        say("off: libasound is not the expected one");
    else if (!read_profile())
        say("off: no external amplifier in " ENV_FILE);
    else if (!read_blob(&voc_len))
        say("off: " BLOB_FILE " missing or damaged");
    else if (pthread_key_create(&st.inside_key, NULL) != 0)
        say("off: no thread key");
    else {
        st.ready = 1;
        say("ready: profile %s", spa_upmix_profile_name(st.profile));
    }
    set_phase('i');
}

/* ---- the MMI's UpMix level ----------------------------------------------- */
/* 1 = the file changed.  Missing or unreadable is the MMI's own default. */
static int read_level(void)
{
    struct stat s;
    char c = '2';
    int fd;

    if (stat(USB_UPMIX_LEVEL_FILE, &s) != 0) memset(&s, 0, sizeof(s));
    if (s.st_mtime == st.level_stat.st_mtime && s.st_ino == st.level_stat.st_ino &&
        s.st_size == st.level_stat.st_size && st.level_stat.st_nlink)
        return 0;
    fd = open(USB_UPMIX_LEVEL_FILE, O_RDONLY);
    if (fd >= 0) {
        st.level_stored = read(fd, &c, 1) == 1 && c >= '0' && c <= '2';
        if (!st.level_stored) c = '2';
        close(fd);
    } else {
        st.level_stored = 0;
    }
    st.level_stat = s;
    st.level_stat.st_nlink = 1;       /* "read once" */
    st.level = c - '0';
    return 1;
}

/* ---- the renderer -------------------------------------------------------- */
static void stop_worker(void)
{
    if (!worker_started) return;
    spa_scene_mask_worker_stop(&worker);
    worker_started = 0;
}

static int start_renderer(void)
{
    struct spa_stereo_upmix_config config;
    int split;

    stop_worker();
    spa_stereo_upmix_default_config(&config);
    config.backend = SPA_STEREO_UPMIX_SCENE;
    spa_stereo_upmix_config_set_vehicle_scene(&config);
    spa_stereo_upmix_config_set_profile(&config, st.profile);
    spa_stereo_upmix_config_set_output_channels(&config, OUT_CHANNELS);
    config.level = st.level;
    /* as spa_scene_voc_for_worker("rt"): the live path has no look-ahead */
    split = scene_voc_init(&voc, voc_blob, voc_len) == 0 && !voc.late &&
            (voc.version != 2 || st.profile == SPA_UPMIX_PROFILE_CLEAR_512);
    if (spa_scene_mask_worker_start_voc(&worker, &mask_blob, split ? &voc : NULL, 1u, 17) != 0)
        return 0;
    worker_started = 1;
    spa_stereo_upmix_config_set_scene_mask_provider(&config, spa_scene_mask_worker_provider(&worker));
    spa_stereo_upmix_config_set_lfe(&config, 1);
    if (spa_stereo_upmix_init(&upmix, &config) != SPA_STEREO_UPMIX_OK) {
        stop_worker();
        return 0;
    }
    spa_rt_upmix_guard_arm(&st.guard);
    st.last_ns = st.total_ns = 0;
    st.writes = st.broken = 0;
    st.pending = st.pending_off = 0;
    st.reset_wanted = 0;
    st.relabelled = 0;
    return 1;
}

static int32_t sat32(float x)
{
    if (!(x > -1.0f)) return x == x ? INT32_MIN : 0;
    if (x >= 1.0f) return INT32_MAX;
    return (int32_t)(x * 2147483648.0f);
}

/* `frames` of the player's stereo into out_s32.  Cannot fail. */
static void render(const unsigned char *in, size_t frames)
{
    int ok = 0;
    size_t i;

    if (!st.broken) {
        if (st.in_format == SND_PCM_SFMT_S16_LE) {
            ok = spa_stereo_upmix_process_s16_to_s32(&upmix, (const int16_t *)(const void *)in, frames,
                                                     out_s32, MAX_FRAMES) == SPA_STEREO_UPMIX_OK;
        } else {
            for (i = 0; i < frames * 2; i++) {
                const unsigned char *s = in + i * 3;

                in_f32[i] = (float)(int32_t)((uint32_t)s[0] << 8 | (uint32_t)s[1] << 16 |
                                             (uint32_t)s[2] << 24) / 2147483648.0f;
            }
            ok = spa_stereo_upmix_process_gain_f32(&upmix, in_f32, frames, out_f32, MAX_FRAMES,
                                                   NULL) == SPA_STEREO_UPMIX_OK;
            for (i = 0; ok && i < frames * OUT_CHANNELS; i++) out_s32[i] = sat32(out_f32[i]);
        }
    }
    if (ok) return;
    if (!st.broken) say("renderer failed: plain stereo from here on");
    st.broken = 1;
    memset(out_s32, 0, frames * OUT_FRAME);
    for (i = 0; i < frames; i++) {
        const unsigned char *s = in + i * st.in_frame;
        int c;

        for (c = 0; c < 2; c++, s += st.in_frame / 2)
            out_s32[i * OUT_CHANNELS + c] = st.in_format == SND_PCM_SFMT_S16_LE
                ? (int32_t)((uint32_t)s[0] << 16 | (uint32_t)s[1] << 24)
                : (int32_t)((uint32_t)s[0] << 8 | (uint32_t)s[1] << 16 | (uint32_t)s[2] << 24);
    }
}

static void deactivate_locked(const char *why)
{
    if (!st.active) return;
    __atomic_store_n(&st.active, NULL, __ATOMIC_RELEASE);
    st.fd = -1;
    stop_worker();
    set_phase('i');
    say("stop (%s): writes=%u mean_us=%u worst_us=%u cold_us=%u disables=%u label=%u", why, st.writes,
        st.writes ? (unsigned)(st.total_ns / st.writes / 1000u) : 0u,
        (unsigned)(st.guard.worstNs / 1000u), (unsigned)(st.guard.coldWorstNs / 1000u),
        (unsigned)st.guard.disables, st.relabelled);
}

/* ---- interposed functions ------------------------------------------------ */
/* Cinemo loads its plugins with dlopen().  A QNX library opened with RTLD_GROUP
 * alone resolves its symbols in its own group and would never see this one.  The
 * audio plugin (and nothing else) gets both flags, which is the QNX default:
 * RTLD_GROUP still loads what it depends on, RTLD_WORLD lets it find us first. */
EXPORT void *dlopen(const char *path, int flags)
{
    RESOLVE(dlopen, NULL);
#ifdef RTLD_GROUP
    if (!usb_upmix_stock && path && strstr(path, USB_UPMIX_CALLER)) {
        if (!st.ready) set_phase('i');        /* media runs with us in it */
        say("audio plugin opened, flags 0x%x", (unsigned)flags);
        flags = flags | RTLD_GROUP | RTLD_WORLD;
    }
#endif
    return real.dlopen(path, flags);
}

static int from_player(void *caller)
{
    Dl_info info;

    memset(&info, 0, sizeof(info));
    return dladdr(caller, &info) != 0 && info.dli_fname && strstr(info.dli_fname, USB_UPMIX_CALLER) != NULL;
}

/* The 6-channel entertainment device and nothing like it. */
static int suitable(snd_pcm_t *handle, const char *name, int mode)
{
    snd_pcm_channel_info_t info;
    int rc;

    if (!(mode & SND_PCM_OPEN_PLAYBACK) || (mode & SND_PCM_OPEN_CAPTURE)) return 0;
    if (!strstr(name, "ent1") && !strstr(name, "mpl1")) return 0;
    memset(&info, 0, sizeof(info));
    info.channel = SND_PCM_CHANNEL_PLAYBACK;
    enter();
    rc = real.info(handle, &info);
    leave();
    if (rc == 0 && info.min_voices <= OUT_CHANNELS && info.max_voices >= OUT_CHANNELS &&
        info.min_rate <= RATE && info.max_rate >= RATE && (info.formats & (1u << SND_PCM_SFMT_S32_LE)))
        return 1;
    say("%s: not a 6-channel device (rc=%d voices=%d..%d formats=0x%x)", name, rc,
        (int)info.min_voices, (int)info.max_voices, (unsigned)info.formats);
    return 0;
}

EXPORT int snd_pcm_open_name(snd_pcm_t **handle, char *name, int mode)
{
    int result;

    RESOLVE(open_name, -EIO);
    if (!handle || !name || !from_player(__builtin_return_address(0)))
        return real.open_name(handle, name, mode);
    pthread_mutex_lock(&st.lock);
    if (!st.ready) set_up_locked();
    pthread_mutex_unlock(&st.lock);
    result = real.open_name(handle, name, mode);
    if (result < 0 || !*handle || inside()) return result;
    pthread_mutex_lock(&st.lock);
    if (!st.tracked && suitable(*handle, name, mode)) st.tracked = *handle;
    pthread_mutex_unlock(&st.lock);
    return result;
}

static unsigned frame_bytes(int format)
{
    return format == SND_PCM_SFMT_S16_LE ? 4u : format == SND_PCM_SFMT_S24_LE ? 6u : 0u;
}

EXPORT int snd_pcm_plugin_params(snd_pcm_t *handle, snd_pcm_channel_params_t *params)
{
    snd_pcm_channel_params_t wide;
    snd_pcm_channel_setup_t got;
    unsigned in_frame;
    int result, fd = -1;

    RESOLVE(params, -EIO);
    if (inside() || !params || !handle || handle != st.tracked)
        return real.params(handle, params);

    pthread_mutex_lock(&st.lock);
    deactivate_locked("new parameters");
    (void)read_level();
    in_frame = frame_bytes(params->format.format);
    if (params->channel != SND_PCM_CHANNEL_PLAYBACK || params->mode != SND_PCM_MODE_BLOCK ||
        params->format.voices != 2 || params->format.rate != RATE || !params->format.interleave ||
        !in_frame || params->buf.block.frag_size <= 0 ||
        params->buf.block.frag_size % (int)in_frame || params->buf.block.frag_size > 1 << 24)
        goto stock;

    st.in_format = params->format.format;
    st.in_frame = in_frame;
    if (!start_renderer()) {
        say("renderer did not start");
        goto stock;
    }
    wide = *params;
    wide.format.format = SND_PCM_SFMT_S32_LE;
    wide.format.voices = OUT_CHANNELS;
    wide.buf.block.frag_size = params->buf.block.frag_size / (int)in_frame * OUT_FRAME;
    memset(&got, 0, sizeof(got));
    got.channel = SND_PCM_CHANNEL_PLAYBACK;
    enter();
    result = real.params(handle, &wide);
    if (result == 0) result = real.setup(handle, &got);
    if (result == 0) fd = real.descriptor(handle, SND_PCM_CHANNEL_PLAYBACK);
    leave();
    if (result != 0 || fd < 0 || got.mode != SND_PCM_MODE_BLOCK ||
        got.format.format != SND_PCM_SFMT_S32_LE || got.format.voices != OUT_CHANNELS ||
        got.format.rate != RATE || got.buf.block.frag_size <= 0 ||
        got.buf.block.frag_size % OUT_FRAME || got.buf.block.frag_size / OUT_FRAME > MAX_FRAMES) {
        say("device refused 6 channels (rc=%d fragment=%d)", result, (int)got.buf.block.frag_size);
        stop_worker();
        goto stock;
    }
    set_phase('a');
    st.fd = fd;
    __atomic_store_n(&st.active, handle, __ATOMIC_RELEASE);
    say("start: %s stereo in, 6 channels out, %d frames per period, level %d%s",
        st.in_format == SND_PCM_SFMT_S16_LE ? "16-bit" : "24-bit",
        (int)got.buf.block.frag_size / OUT_FRAME, st.level, st.level_stored ? "" : " (default)");
    pthread_mutex_unlock(&st.lock);
    return 0;

stock:
    say("stock: %d channels, %d Hz, format %d, level %d", (int)params->format.voices,
        (int)params->format.rate, (int)params->format.format, st.level);
    pthread_mutex_unlock(&st.lock);
    return real.params(handle, params);
}

EXPORT int snd_pcm_plugin_setup(snd_pcm_t *handle, snd_pcm_channel_setup_t *setup)
{
    int result;

    RESOLVE(setup, -EIO);
    if (!setup || !ours(handle) || setup->channel != SND_PCM_CHANNEL_PLAYBACK)
        return real.setup(handle, setup);
    enter();
    result = real.setup(handle, setup);
    leave();
    if (result != 0) return result;
    setup->format.format = st.in_format;
    setup->format.voices = 2;
    setup->buf.block.frag_size = setup->buf.block.frag_size / OUT_FRAME * (int)st.in_frame;
    setup->buf.block.max_frag_size = setup->buf.block.max_frag_size / OUT_FRAME * st.in_frame;
    return 0;
}

/* The player reads the 2 -> 6 map libasound would have made and writes it back
 * with L and R; there is none now, and L and R are where it wants them. */
EXPORT int snd_pcm_plugin_get_voice_conversion(snd_pcm_t *handle, int channel,
                                               snd_pcm_voice_conversion_t *map)
{
    RESOLVE(get_voices, -EIO);
    if (!map || !ours(handle) || channel != SND_PCM_CHANNEL_PLAYBACK)
        return real.get_voices(handle, channel, map);
    memset(map, 0, sizeof(*map));
    map->app_voices = 2;
    map->hw_voices = OUT_CHANNELS;
    map->matrix[0] = 1u;
    map->matrix[1] = 2u;
    return 0;
}

EXPORT int snd_pcm_plugin_set_voice_conversion(snd_pcm_t *handle, int channel,
                                               snd_pcm_voice_conversion_t *map)
{
    RESOLVE(set_voices, -EIO);
    if (!map || !ours(handle) || channel != SND_PCM_CHANNEL_PLAYBACK)
        return real.set_voices(handle, channel, map);
    return 0;
}

EXPORT int snd_pcm_plugin_status(snd_pcm_t *handle, snd_pcm_channel_status_t *status)
{
    int result;

    RESOLVE(status, -EIO);
    if (!status || !ours(handle) || status->channel != SND_PCM_CHANNEL_PLAYBACK)
        return real.status(handle, status);
    enter();
    result = real.status(handle, status);
    leave();
    if (result < 0) return result;
    /* the three libasound scales for a converted stream */
    status->scount = (uint32_t)((uint64_t)status->scount * st.in_frame / OUT_FRAME);
    status->count = (int32_t)((int64_t)status->count * (int)st.in_frame / OUT_FRAME);
    status->free = (int32_t)((int64_t)status->free * (int)st.in_frame / OUT_FRAME);
    return result;
}

static void render_period(const unsigned char *in, size_t frames)
{
    uint64_t start = now_ns(), elapsed;
    int back, before = st.level;

    if (++st.writes % LEVEL_POLL_WRITES == 0 && read_level()) {
        say("level %d -> %d%s", before, st.level, st.level_stored ? "" : " (default)");
        if (before == SPA_UPMIX_LEVEL_OFF && st.level != SPA_UPMIX_LEVEL_OFF) {
            spa_rt_upmix_guard_cold(&st.guard);   /* the DSP slept; and the user asked for it */
            st.guard.disabled = 0;
        }
    }
    back = spa_rt_upmix_guard_gap(&st.guard, st.last_ns ? start - st.last_ns : 0);
    if (back) say("upmix back after a pause");
    st.last_ns = start;
    if (__sync_lock_test_and_set(&st.reset_wanted, 0u)) {
        spa_stereo_upmix_set_level(&upmix, st.guard.disabled ? SPA_UPMIX_LEVEL_OFF : st.level);
        if (spa_stereo_upmix_reset(&upmix) != SPA_STEREO_UPMIX_OK) st.broken = 1;
        spa_rt_upmix_guard_cold(&st.guard);
    }
    spa_stereo_upmix_set_level(&upmix, st.guard.disabled ? SPA_UPMIX_LEVEL_OFF : st.level);
    start = now_ns();
    render(in, frames);
    elapsed = now_ns() - start;
    st.total_ns += elapsed;
    if (!st.guard.disabled && spa_rt_upmix_guard_period(&st.guard, elapsed))
        say("too slow (%u us): plain stereo until the next pause", (unsigned)(elapsed / 1000u));
}

EXPORT ssize_t snd_pcm_plugin_write(snd_pcm_t *handle, const void *buffer, size_t size)
{
    size_t frames;
    ssize_t written;

    RESOLVE(write, -1);
    if (!buffer || !ours(handle)) return real.write(handle, buffer, size);

    frames = size / st.in_frame;
    if (!frames) {
        errno = EINVAL;
        return -1;
    }
    if (frames > MAX_FRAMES) frames = MAX_FRAMES;
    /* The device is opened non-blocking: when it is full the player comes back
     * with the same samples, which the renderer has already heard. */
    if (st.reset_wanted || st.pending != frames) st.pending = st.pending_off = 0;
    if (!st.pending) {
        render_period((const unsigned char *)buffer, frames);
        st.pending = frames;
        st.pending_off = 0;
    }
    enter();
    written = real.write(handle, out_s32 + st.pending_off * OUT_CHANNELS, st.pending * OUT_FRAME);
    leave();
    if (written <= 0) return written;
    frames = (size_t)written / OUT_FRAME;
    if (frames > st.pending) frames = st.pending;
    st.pending -= frames;
    st.pending_off += frames;
    return (ssize_t)(frames * st.in_frame);
}

/* QSA: flush plays the rest and stops, playback_drain drops it and stops.
 * Either way what the renderer still holds belongs to the past. */
EXPORT int snd_pcm_plugin_flush(snd_pcm_t *handle, int channel)
{
    int result;

    RESOLVE(flush, -EIO);
    if (!ours(handle) || channel != SND_PCM_CHANNEL_PLAYBACK) return real.flush(handle, channel);
    enter();
    result = real.flush(handle, channel);
    leave();
    __atomic_store_n(&st.reset_wanted, 1u, __ATOMIC_RELEASE);
    return result;
}

EXPORT int snd_pcm_plugin_playback_drain(snd_pcm_t *handle)
{
    int result;

    RESOLVE(drain, -EIO);
    if (!ours(handle)) return real.drain(handle);
    enter();
    result = real.drain(handle);
    leave();
    __atomic_store_n(&st.reset_wanted, 1u, __ATOMIC_RELEASE);
    return result;
}

EXPORT int snd_pcm_close(snd_pcm_t *handle)
{
    RESOLVE(close, -EIO);
    if (handle && !inside() && handle == st.tracked) {
        pthread_mutex_lock(&st.lock);
        deactivate_locked("closed");
        st.tracked = NULL;
        pthread_mutex_unlock(&st.lock);
    }
    return real.close(handle);
}

EXPORT int devctl(int fd, int dcmd, void *data, size_t size, int *info)
{
    unsigned char sad[SAD_SIZE];
    int result;

    RESOLVE(devctl, ENOSYS);
    if (((unsigned)dcmd != SAD_SET && (unsigned)dcmd != SAD_GET) || !data || size != SAD_SIZE ||
        !st.active || fd != st.fd || inside())
        return real.devctl(fd, dcmd, data, size, info);
    if ((unsigned)dcmd == SAD_GET) {
        result = real.devctl(fd, dcmd, data, size, info);
        /* the player compares the answer with what it set */
        if (result == 0 && st.relabelled && ((unsigned char *)data)[1] == ASAD_51)
            ((unsigned char *)data)[1] = ASAD_STEREO;
        return result;
    }
    memcpy(sad, data, sizeof(sad));
    if (sad[1] == ASAD_STEREO) sad[1] = ASAD_51;
    result = real.devctl(fd, dcmd, sad, size, info);
    if (result == 0 && sad[1] != ((unsigned char *)data)[1]) st.relabelled = 1;
    say("label: asad 0x%02x -> 0x%02x rc=%d", ((unsigned char *)data)[1], sad[1], result);
    return result;
}
