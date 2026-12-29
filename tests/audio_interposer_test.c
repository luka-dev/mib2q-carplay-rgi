/* Compile the REAL interposers/seams against fake native boundaries. This
 * tests hook control flow, not QNX ABI/driver behavior or codec fidelity. */
#define ENABLE_LOGGING 1
#define ENABLE_AUDIO_DIAGNOSTICS 0
#define ENABLE_STATE_TRACE 0
#define SPA_103_TEARDOWN_WAIT_MS 20
#include <dlfcn.h>
#include <assert.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <pthread.h>
#include <stdarg.h>
static void *test_dlsym(void *, const char *);
static void *test_realloc(void *, size_t);
static int test_mutex_lock(pthread_mutex_t *);
static int test_cond_wait(pthread_cond_t *, pthread_mutex_t *);
#define dlsym test_dlsym
#define realloc test_realloc
#define pthread_mutex_lock test_mutex_lock
#define pthread_cond_wait test_cond_wait
#include "../hook/audio/audio_hook.c"
/* These normally compile in separate translation units with private log tags. */
#define LOG_MODULE seam_log_module
#include "../hook/framework/airplay_seams.c"
#undef LOG_MODULE
#define LOG_MODULE upmix_log_module
#include "../hook/audio/upmix_level.c"
#undef LOG_MODULE
#undef dlsym
#undef realloc
#undef pthread_mutex_lock
#undef pthread_cond_wait

static int setup_verbose, setup_lines;
static char setup_log[1024];
static const char *test_player = "";
const char *ap_status(int status) { (void)status; return ""; }
bool log_verbose(void) { return setup_verbose != 0; }
void media_nav_get_bundle_id(char *out, size_t size)
{
    snprintf(out, size, "%s", test_player);
}
void log_write(log_level_t level, const char *module, const char *fmt, ...)
{
    va_list ap;
    if (level != LOG_LEVEL_INFO || !strstr(fmt, "audio SETUP seq=")) return;
    va_start(ap, fmt);
    vsnprintf(setup_log, sizeof(setup_log), fmt, ap);
    va_end(ap);
    ++setup_lines;
}

int cp_wireless_audio_asbd(uint64_t fmt, uint32_t *asbd, uint32_t *bits_out)
{
    (void)fmt; (void)asbd; (void)bits_out;
    return 0;
}

int hook_http210_set_request_fallback(void *router, void *expected_stock,
                                      int (*fallback)(void *, void *))
{
    (void)router; (void)expected_stock; (void)fallback;
    return 0;
}

static int allocation_fail, params_failures, readback_bad, nonblock_fail;
static int native_writes, params_calls, cancelled_write, short_error, probe_during_params;
static snd_pcm_t media_device = { 1 }, phone_device = { 2 }, mic_device = { 3 };
static const void *last_write_buffer;
static size_t last_write_bytes;
static int16_t captured_voice[2048];
/* #233 large stock writes: every media write is appended here while capture_media is set;
 * media_fail_at (1-based write number) returns media_fail_rc with errno EIO. */
static int capture_media, media_fail_at, media_fail_rc, media_write_count;
static uint8_t captured_media[48000];
static size_t captured_media_bytes, media_write_sizes[8];
static int16_t mic_next_sample;
static int native_opens, native_closes, native_reads;
static snd_pcm_channel_setup_t device_setup;
static int16_t source_pcm[1536];
static int poll_pipe[2];
static unsigned char *image_base;
static uintptr_t ensure_created_va;
static int request_object, response_object, streams_object, desc_object, key_object;
static int request_refs, response_refs, socket_opens, stock_teardowns;
static int teardown_empty_array, teardown_stream_type = 103;
static void *native_teardown_request, *module_teardown_request;
static pthread_mutex_t fault_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fault_cond = PTHREAD_COND_INITIALIZER;
static int delay_at, reached_delay, release_delay;
static int setup_result;
static pthread_mutex_t *generation_pause_mutex;
static int generation_watch_read_wait;
static int native_flushes, native_prepares, native_drains;
static int native_flush_rc, native_drain_rc;

static void fault_pause(int stage)
{
    pthread_mutex_lock(&fault_lock);
    if (delay_at == stage) {
        reached_delay = 1;
        pthread_cond_broadcast(&fault_cond);
        while (!release_delay) pthread_cond_wait(&fault_cond, &fault_lock);
    }
    pthread_mutex_unlock(&fault_lock);
}
/* Observe exact production wait boundaries; no sleeps or scheduler guesses. */
static int test_mutex_lock(pthread_mutex_t *mutex)
{
    if (mutex == generation_pause_mutex) fault_pause(4);
    return pthread_mutex_lock(mutex);
}
static int test_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex)
{
    if (generation_watch_read_wait && cond == &spa103_render.readDone) {
        pthread_mutex_lock(&fault_lock);
        reached_delay = 1;
        pthread_cond_broadcast(&fault_cond);
        pthread_mutex_unlock(&fault_lock);
    }
    return pthread_cond_wait(cond, mutex);
}
/* Real setup runs through render_start and pauses at its external codec loader. */
const spa_apac_codec_api_t *spa_apac_runtime_load(const char **path)
{
    if (path) *path = "test: no decoder";
    fault_pause(2);
    return NULL;
}

static void *test_realloc(void *p, size_t n)
{
    return allocation_fail ? NULL : realloc(p, n);
}
static int native_params(snd_pcm_t *handle, snd_pcm_channel_params_t *params)
{
    assert(handle == &media_device || handle == &mic_device);
    ++params_calls;
    if (probe_during_params && handle == &media_device) {
        int writes = native_writes;
        assert(snd_pcm_plugin_write(handle, source_pcm, sizeof(source_pcm)) == 0); /* EBUSY as stock short write */
        assert(native_writes == writes);
    }
    if (params_failures) { --params_failures; return -EIO; }
    if (!params) return -EINVAL;
    device_setup.channel = params->channel;
    device_setup.mode = params->mode;
    device_setup.format = params->format;
    device_setup.buf.block = params->buf.block;
    device_setup.buf.block.frag_size =
        768 * params->format.voices * (params->format.format == SND_PCM_SFMT_S32_LE ? 4 : 2);
    params->buf.block.frag_size = device_setup.buf.block.frag_size;
    return 0;
}
static int native_setup(snd_pcm_t *handle, snd_pcm_channel_setup_t *setup)
{
    (void)handle;
    if (!setup) return -EINVAL;
    *setup = device_setup;
    if (readback_bad) setup->format.voices = 7;
    return 0;
}
static int device_max_voices = 6;
static int native_info(snd_pcm_t *h, snd_pcm_channel_info_t *info)
{
    (void)h; info->max_voices = device_max_voices; return 0;
}
static unsigned int native_disable(snd_pcm_t *h, unsigned int mask)
{
    (void)h; (void)mask; return 0;
}
static int sad_devctl_calls;
static int sad_devctl_prepares_at_call;
static int sad_devctl_fd;
static uint32_t sad_devctl_cmd;
static size_t sad_devctl_len;
static spa_sad_metadata_t sad_devctl_last;
static int native_devctl(int fd, int cmd, void *data, size_t len, int *info)
{
    ++sad_devctl_calls;
    sad_devctl_prepares_at_call = native_prepares;
    sad_devctl_fd = fd;
    sad_devctl_cmd = (uint32_t)cmd;
    sad_devctl_len = len;
    if (data && len == sizeof(sad_devctl_last))
        memcpy(&sad_devctl_last, data, sizeof(sad_devctl_last));
    if (info) *info = 0;
    return 0;
}
static int native_nonblock(snd_pcm_t *h, int on)
{
    (void)h; assert(on == 1); return nonblock_fail ? -EIO : 0;
}
static int native_fd(snd_pcm_t *h, int ch)
{
    (void)h; (void)ch; return poll_pipe[1];
}
static int native_status(snd_pcm_t *h, snd_pcm_channel_status_t *status)
{
    (void)h; status->status = SND_PCM_STATUS_RUNNING;
    errno = ERANGE; /* exercise errno survival through post-write diagnostics */
    return 0;
}
static int native_flush(snd_pcm_t *h, int channel)
{ assert(h == &media_device && channel == SND_PCM_CHANNEL_PLAYBACK); ++native_flushes; return native_flush_rc; }
static int native_drain(snd_pcm_t *h)
{ assert(h == &media_device); ++native_drains; return native_drain_rc; }
static void native_audio_stream_stop(void *stream, unsigned char drain)
{
    (void)stream;
    (void)drain;
    (void)snd_pcm_plugin_flush(&media_device, SND_PCM_CHANNEL_PLAYBACK);
}
static int native_prepare(snd_pcm_t *h, int channel)
{ assert(h == &media_device && channel == SND_PCM_CHANNEL_PLAYBACK); ++native_prepares; return 0; }
static int native_open_name(snd_pcm_t **handle, char *name, int mode)
{
    ++native_opens;
    if (!handle || !name) return -EINVAL;
    if (!strcmp(name, "mic2_dio") && (mode & SND_PCM_OPEN_CAPTURE)) {
        *handle = &mic_device;
        return 0;
    }
    if (!strcmp(name, SPA_PCM_SINK_NAME) && (mode & SND_PCM_OPEN_PLAYBACK)) {
        *handle = &media_device;
        return 0;
    }
    *handle = &phone_device;
    return 0;
}
static int native_close(snd_pcm_t *h)
{
    (void)h;
    ++native_closes;
    return 0;
}
static ssize_t native_read(snd_pcm_t *h, void *data, size_t bytes)
{
    size_t i, samples;
    int16_t *pcm = (int16_t *)data;
    ++native_reads;
    if (h == &mic_device && pcm && bytes >= sizeof(int16_t)) {
        samples = bytes / sizeof(int16_t);
        for (i = 0; i < samples; ++i) pcm[i] = mic_next_sample;
        errno = ENOENT; /* verify caller errno/read return preservation */
        return (ssize_t)bytes;
    }
    (void)h;
    return (ssize_t)bytes;
}
static ssize_t native_write(snd_pcm_t *h, const void *data, size_t bytes)
{
    snd_pcm_channel_setup_t actual;
    ++native_writes;
    last_write_buffer = data;
    last_write_bytes = bytes;
    if (h == &phone_device) {
        if (bytes <= sizeof(captured_voice)) memcpy(captured_voice, data, bytes);
        return (ssize_t)bytes;
    }
    assert(h == &media_device);
    if (capture_media) {
        ++media_write_count;
        if (media_write_count <= 8) media_write_sizes[media_write_count - 1] = bytes;
        if (media_write_count == media_fail_at) {
            if (media_fail_rc > 0) {
                assert(captured_media_bytes + (size_t)media_fail_rc <= sizeof(captured_media));
                memcpy(captured_media + captured_media_bytes, data, (size_t)media_fail_rc);
                captured_media_bytes += (size_t)media_fail_rc;
            }
            errno = EIO;
            return media_fail_rc;
        }
        assert(captured_media_bytes + bytes <= sizeof(captured_media));
        memcpy(captured_media + captured_media_bytes, data, bytes);
        captured_media_bytes += bytes;
    }
    /* Mirror real libasound's PLT re-entry; no deadlock, no stereo translation. */
    memset(&actual, 0, sizeof(actual));
    assert(snd_pcm_plugin_setup(h, &actual) == 0);
    assert(actual.format.voices == device_setup.format.voices);
    assert(actual.format.format == device_setup.format.format);
    if (spa_pcm_sink.expandedParams) assert(data != source_pcm);
    if (cancelled_write) {
        pthread_mutex_lock(&spa_pcm_sink.lock);
        spa_pcm_sink.transport.stopping = 1;
        pthread_mutex_unlock(&spa_pcm_sink.lock);
        return 48;
    }
    if (short_error) { errno = EIO; return 48; }
    return (ssize_t)bytes;
}
static snd_pcm_channel_params_t stereo_params(void)
{
    snd_pcm_channel_params_t p;
    memset(&p, 0, sizeof(p));
    p.channel = SND_PCM_CHANNEL_PLAYBACK;
    p.mode = SND_PCM_MODE_BLOCK;
    p.format.format = SND_PCM_SFMT_S16_LE;
    p.format.rate = 48000; p.format.voices = 2;
    p.buf.block.frag_size = sizeof(source_pcm);
    return p;
}
static void configure_ok(void)
{
    snd_pcm_channel_params_t p = stereo_params();
    assert(snd_pcm_plugin_params(&media_device, &p) == 0);
    assert(spa_pcm_sink.paramsState == SPA_PCM_PARAMS_READY);
}
static unsigned metadata_channels,metadata_bits,metadata_rate;
static int native_metadata(void *self,uint32_t channels,uint32_t bits,uint32_t rate,int encryption,int codec)
{
    (void)self;(void)encryption;(void)codec;
    metadata_channels=channels;metadata_bits=bits;metadata_rate=rate;return 0;
}
static void check_metadata(unsigned rate,unsigned expected_channels,unsigned expected_bits)
{
    assert(!spa_create_metadata_common(native_metadata,"test",NULL,2,16,rate,0,0));
    assert(metadata_channels==expected_channels && metadata_bits==expected_bits && metadata_rate==rate);
}
/* #233: CMD_NAV_DUCK reaches the unexpanded stock write (S16, staged copy) and is
 * bit-exact (the caller's own buffer) at unity. */
static void nav_duck_stock_path_test(void)
{
    int16_t saved[sizeof(source_pcm) / sizeof(source_pcm[0])];
    const size_t n = sizeof(source_pcm) / sizeof(source_pcm[0]);
    const int16_t *out;
    size_t i;
    int k;

    assert(!spa_pcm_sink.expandedParams && spa_pcm_sink.stockFormat == SND_PCM_SFMT_S16_LE &&
           spa_pcm_sink.stockChannels == 2u);
    memcpy(saved, source_pcm, sizeof(saved));
    for (i = 0; i < n; ++i) source_pcm[i] = (int16_t)((i % 2u) ? -(int16_t)(i * 13u % 30000u) : (int16_t)(i * 7u % 30000u));
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == sizeof(source_pcm));
    assert(last_write_buffer == source_pcm);              /* unity: stock's own buffer */
    spa_audio_nav_duck_set(16384u, 50u);                  /* -6 dB over 50 ms (2400 frames) */
    assert(spa_audio_nav_duck_lowered());
    for (k = 0; k < 4; ++k)                               /* 4 x 768 frames > the ramp */
        assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == sizeof(source_pcm));
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == sizeof(source_pcm));
    assert(last_write_buffer != source_pcm && last_write_bytes == sizeof(source_pcm));
    out = (const int16_t *)last_write_buffer;
    for (i = 0; i < n; ++i)
        assert(out[i] == (int16_t)(((int32_t)source_pcm[i] * 16384 + 16384) >> 15));
    spa_audio_nav_duck_set(SPA_NAV_DUCK_UNITY_Q15, 50u);
    assert(!spa_audio_nav_duck_lowered());
    for (k = 0; k < 4; ++k)
        assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == sizeof(source_pcm));
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == sizeof(source_pcm));
    assert(last_write_buffer == source_pcm);              /* back to bit-exact passthrough */
    memcpy(source_pcm, saved, sizeof(saved));
}

/* #233: a stock write larger than the 16 KB staging buffer is lowered in whole-frame
 * pieces.  The pieces carry one continuous ramp (identical to lowering the whole write
 * in one go), the caller sees the total byte count, a short or failed piece ends the
 * write with the bytes so far, and at unity the write is still stock's own buffer. */
#define NAV_BIG_FRAMES 10000u                             /* 40000 bytes: 4096 + 4096 + 1808 frames */
static void nav_duck_capture_reset(void)
{
    capture_media = 1; media_fail_at = 0; media_fail_rc = 0; media_write_count = 0;
    captured_media_bytes = 0; memset(media_write_sizes, 0, sizeof(media_write_sizes));
}
static void nav_duck_large_write_test(void)
{
    static int16_t big[NAV_BIG_FRAMES * 2u], ref[NAV_BIG_FRAMES * 2u];
    const size_t size = sizeof(big), piece = 8192u * sizeof(int16_t);
    spa_nav_duck_t model;
    const int16_t *out = (const int16_t *)captured_media;
    int32_t g, prev = SPA_NAV_DUCK_UNITY_Q30;
    size_t i, f;
    int calls, k;

    assert(!spa_pcm_sink.expandedParams && spa_pcm_sink.stockChannels == 2u);
    assert(!spa_audio_nav_duck_lowered() && spa_nav_duck.gainQ30 == SPA_NAV_DUCK_UNITY_Q30 &&
           spa_nav_duck.rampLeft == 0u);
    for (i = 0; i < NAV_BIG_FRAMES * 2u; ++i)
        big[i] = (int16_t)((i % 2u) ? -(int16_t)(9000u + i * 11u % 20000u) : (int16_t)(9000u + i * 5u % 20000u));

    /* Unity: one write of the caller's own buffer, as before. */
    nav_duck_capture_reset(); calls = native_writes;
    assert(snd_pcm_plugin_write(&media_device, big, size) == (ssize_t)size);
    assert(native_writes == calls + 1 && last_write_buffer == big && last_write_bytes == size);

    /* -6 dB over 100 ms (4800 frames): the ramp crosses the first piece boundary. */
    spa_audio_nav_duck_set(16384u, 100u);
    spa_nav_duck_init(&model);
    spa_nav_duck_command(&model, 16384u, 100u);
    assert(spa_nav_duck_apply_s16(&model, big, ref, NAV_BIG_FRAMES, 2u));
    nav_duck_capture_reset(); calls = native_writes;
    assert(snd_pcm_plugin_write(&media_device, big, size) == (ssize_t)size);
    assert(native_writes == calls + 3 && media_write_count == 3);
    assert(media_write_sizes[0] == piece && media_write_sizes[1] == piece &&
           media_write_sizes[2] == size - 2u * piece);
    assert(captured_media_bytes == size && !memcmp(captured_media, ref, size));
    for (f = 0; f < NAV_BIG_FRAMES; ++f) {                /* no upward step anywhere, boundaries included */
        g = (int32_t)((((int64_t)out[f * 2u]) << 30) / big[f * 2u]);
        assert(g <= prev + (INT32_C(1) << 17));           /* rounding of a >= 9000 sample, twice */
        if (f == 4095u || f == 4096u)                     /* still mid-ramp at the first boundary */
            assert(g < SPA_NAV_DUCK_UNITY_Q30 - (INT32_C(1) << 28) &&
                   g > (int32_t)(16384u << 15) + (INT32_C(1) << 24));
        prev = g > prev ? prev : g;
    }
    assert(spa_nav_duck.rampLeft == 0u && spa_nav_duck.gainQ30 == (int32_t)(16384u << 15));
    assert(spa_nav_duck.loweredFrames == NAV_BIG_FRAMES); /* the watchdog counts every piece */

    /* Short second piece: stop there and report the bytes so far, errno from QSA. */
    nav_duck_capture_reset(); media_fail_at = 2; media_fail_rc = 48; errno = 0;
    assert(snd_pcm_plugin_write(&media_device, big, size) == (ssize_t)(piece + 48u));
    assert(errno == EIO && media_write_count == 2);
    /* Failed second piece: the first piece's bytes. */
    nav_duck_capture_reset(); media_fail_at = 2; media_fail_rc = -1; errno = 0;
    assert(snd_pcm_plugin_write(&media_device, big, size) == (ssize_t)piece);
    assert(errno == EIO && media_write_count == 2);
    /* Failed first piece: QSA's own result. */
    nav_duck_capture_reset(); media_fail_at = 1; media_fail_rc = 0; errno = 0;
    assert(snd_pcm_plugin_write(&media_device, big, size) == 0);
    assert(errno == EIO && media_write_count == 1);

    /* Back to unity: the release ramp ends inside the first piece; the rest is copied
     * through untouched, and the next large write is stock's own buffer again. */
    spa_audio_nav_duck_set(SPA_NAV_DUCK_UNITY_Q15, 50u);
    nav_duck_capture_reset();
    assert(snd_pcm_plugin_write(&media_device, big, size) == (ssize_t)size);
    assert(media_write_count == 3 && captured_media_bytes == size);
    assert(!memcmp(captured_media + piece, big + piece / sizeof(int16_t), size - piece));
    for (k = 0; k < 2; ++k) {
        nav_duck_capture_reset(); calls = native_writes;
        assert(snd_pcm_plugin_write(&media_device, big, size) == (ssize_t)size);
        assert(native_writes == calls + 1 && last_write_buffer == big);
    }
    capture_media = 0;
}

/* #233: the expanded stock-timeline bridge applies the duck after upmix. */
static void nav_duck_bridge_path_test(void)
{
    int k;
    assert(spa_pcm_sink.expandedParams);
    spa_audio_nav_duck_set(13045u, 100u);
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == sizeof(source_pcm));
    assert(spa_nav_duck.applied == __atomic_load_n(&spa_nav_duck.command, __ATOMIC_ACQUIRE));
    assert(spa_nav_duck.gainQ30 < SPA_NAV_DUCK_UNITY_Q30 && spa_nav_duck.rampLeft > 0u);
    for (k = 0; k < 8; ++k)
        assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == sizeof(source_pcm));
    assert(spa_nav_duck.rampLeft == 0u && spa_nav_duck.gainQ30 == (int32_t)(13045u << 15));
    spa_nav_duck_init(&spa_nav_duck);                     /* later fixtures expect unity */
}

/* #233, the bus side: CMD_NAV_DUCK validation, and the end of the connection that
 * sent a duck returns the media to unity (also when the bus is back before the
 * 1 Hz poll; that callback runs from bus.c release_connection). */
static void nav_duck_control_test(void)
{
    const uint8_t duck[5] = {1, 0xF5, 0x32, 0x2C, 0x01};    /* 13045 (-8 dB), 300 ms */
    const uint8_t badver[5] = {2, 0xF5, 0x32, 0x2C, 0x01};
    const uint8_t over[5] = {1, 0x01, 0x80, 0x2C, 0x01};    /* 32769 > unity */
    spa_nav_duck_init(&spa_nav_duck);
    nav_duck_on_cmd(CMD_NAV_DUCK, 0, badver, 5, NULL);
    nav_duck_on_cmd(CMD_NAV_DUCK, 0, over, 5, NULL);
    nav_duck_on_cmd(CMD_NAV_DUCK, 0, duck, 4, NULL);
    assert(!spa_audio_nav_duck_lowered());
    nav_duck_on_cmd(CMD_NAV_DUCK, 0, duck, 5, NULL);
    assert(spa_audio_nav_duck_lowered());
    assert(spa_nav_duck_command_target(spa_nav_duck.command) == 13045u);
    nav_duck_on_disconnect();
    assert(!spa_audio_nav_duck_lowered());
    nav_duck_on_disconnect();                             /* idempotent at unity */
    assert(!spa_audio_nav_duck_lowered());
    nav_duck_on_cmd(CMD_NAV_DUCK, 0, duck, 5, NULL);
    nav_duck_tick();                                      /* host stub: bus_is_connected() == false */
    assert(!spa_audio_nav_duck_lowered());
    spa_nav_duck_init(&spa_nav_duck);
}

static void qsa_transactions(void)
{
    snd_pcm_channel_params_t p = stereo_params();
    snd_pcm_channel_setup_t setup;
    int calls;
    spa_pcm_sink.handle = &media_device;
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == 0); /* EIO as stock short write */
    allocation_fail = 1;
    assert(snd_pcm_plugin_params(&media_device, &p) == -ENOMEM);
    assert(params_calls == 0 && spa_pcm_sink.paramsState == SPA_PCM_PARAMS_FAILED);
    allocation_fail = 0;
    probe_during_params = 1;
    configure_ok();
    assert(spa_pcm_sink.expandedParams && device_setup.format.voices == 6);
    assert(device_setup.format.format == SND_PCM_SFMT_S32_LE);
    assert(device_setup.buf.block.frag_size == 18432);
    assert(sad_devctl_calls == 1);
    assert(sad_devctl_cmd == SPA_DCMD_PCM_SET_SAD_METADATA);
    assert(sad_devctl_len == 24u && sad_devctl_fd == poll_pipe[1]);
    assert(sad_devctl_last.media_type == 0u && sad_devctl_last.asad == 0xfcu);
    assert(sad_devctl_last.cgms == 0u && sad_devctl_last.codec_type == 1u);
    assert(sad_devctl_last.sample_width == 24u && sad_devctl_last.sample_rate == 48000u);
    assert(sad_devctl_last.bits == 24u && sad_devctl_last.bitrate == 0x697800u);
    check_metadata(48000,6,24);
    check_metadata(44100,2,16);
    check_metadata(16000,2,16);
    calls = params_calls;
    spa_pcm_sink.reclaimStage = SPA_PCM_RECLAIM_OPEN;
    configure_ok();
    assert(params_calls == calls); /* live reclaim still skips destructive params */
    spa_pcm_sink.reclaimStage = SPA_PCM_RECLAIM_NONE;
    params_failures = 2; p = stereo_params(); calls = native_writes;
    assert(snd_pcm_plugin_params(&media_device, &p) == -EIO);
    assert(device_setup.format.voices == 6); /* both failures leave old device geometry */
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == 0); /* EIO as stock short write */
    assert(native_writes == calls);
    spa_pcm_sink.detached = 1;
    {
        size_t pending = 123;
        double rate = 1;
        int measured = 1;
        assert(!spa_pcm_sink_detached_pending(&pending) && pending == 0);
        assert(!spa_pcm_sink_detached_feedback_rate(&rate, &measured));
        assert(rate == 0 && measured == 0);
        spa_pcm_sink_write_one_detached_period();
        assert(native_writes == calls);
    }
    spa_pcm_sink.detached = 0;
    assert(snd_pcm_plugin_write(&phone_device, source_pcm, sizeof(source_pcm)) == sizeof(source_pcm));
    params_failures = 1; p = stereo_params();
    assert(snd_pcm_plugin_params(&media_device, &p) == 0); /* verified stock rollback */
    assert(!spa_pcm_sink.expandedParams && device_setup.format.voices == 2);
    assert(device_setup.format.format == SND_PCM_SFMT_S16_LE);
    check_metadata(48000,2,16); /* rejected widening / stock fallback */
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == sizeof(source_pcm));
    nav_duck_stock_path_test();
    nav_duck_large_write_test();
    readback_bad = 1; p = stereo_params();
    assert(snd_pcm_plugin_params(&media_device, &p) == -EIO);
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == 0); /* EIO as stock short write */
    readback_bad = 0; nonblock_fail = 1; p = stereo_params();
    assert(snd_pcm_plugin_params(&media_device, &p) == -EIO);
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == 0); /* EIO as stock short write */
    nonblock_fail = 0;
    calls = params_calls;
    spa_pcm_sink.reclaimStage = SPA_PCM_RECLAIM_OPEN;
    configure_ok();
    assert(params_calls > calls); /* failed state cannot skip fresh params via reclaim */
    readback_bad = 1; memset(&setup, 0, sizeof(setup));
    assert(snd_pcm_plugin_setup(&media_device, &setup) != 0);
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == 0); /* EIO as stock short write */
    readback_bad = 0; configure_ok();
    memset(&setup, 0, sizeof(setup));
    assert(snd_pcm_plugin_setup(&media_device, &setup) == 0);
    assert(setup.format.voices == 2); /* external stock caller still sees stereo */
    nav_duck_bridge_path_test();
    nav_duck_control_test();
    assert(setup.format.format == SND_PCM_SFMT_S16_LE && setup.buf.block.frag_size == 3072);
    cancelled_write = 1; errno = 0;
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == 8);
    assert(errno == ECANCELED); /* two accepted PCM6 frames -> two stereo frames */
    cancelled_write = 0; spa_pcm_sink.transport.stopping = 0;
    /* dio_manager core 2026-09-19: stock CAudioOutputThread fed our -ECANCELED back as a
     * byte count and memset(-47) faulted.  A fully cancelled fragment reports itself consumed;
     * no native write may happen and the caller must never see a negative. */
    spa_pcm_sink.transport.stopping = 1; errno = 0; calls = native_writes;
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == (ssize_t)sizeof(source_pcm));
    assert(errno == ECANCELED && native_writes == calls);
    spa_pcm_sink.transport.stopping = 0;
    short_error = 1;
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == 8);
    assert(errno == EIO);
    short_error = 0;
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == sizeof(source_pcm));
    assert(errno == 0);
    /* Real buffered peek/write/commit must drop ONLY the accepted two frames. */
    spa103_render.ring = calloc(spa103_ring_frames() * 6, sizeof(int32_t));
    assert(spa103_render.ring);
    spa103_render.state = SPA_103_RENDER_RUNNING;
    spa103_render.outputChannels = 6;
    spa103_render.fill = 768; spa103_render.head = 0; spa103_render.primed = 1;
    spa_apap_lifecycle_init(&spa103_render.lifecycle, 0);
    spa_apap_lifecycle_set_rate(&spa103_render.lifecycle, 1);
    cancelled_write = 1;
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == 8);
    assert(errno == ECANCELED && spa103_render.fill == 766 && spa103_render.head == 2);
    assert(spa103_render.reservedReadFrames == 0);
    cancelled_write = 0; spa_pcm_sink.transport.stopping = 0;
    /* Paused buffered 103 (rate=0) must NOT claim bufferedOwnsMedia or mute
     * type-100 realtime writes with silence. */
    spa_apap_lifecycle_set_rate(&spa103_render.lifecycle, 0);
    calls = native_writes;
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == (ssize_t)sizeof(source_pcm));
    assert(errno == 0 && native_writes == calls + 1 && spa103_render.fill == 766);
    spa_apap_lifecycle_set_rate(&spa103_render.lifecycle, 1);
    /* Alert (audio_type=2, e.g. iPhone alarm clock) opens mpl5_dio_ent too:
     * it must preempt buffered 103 without consuming the 103 ring and without
     * being cancelled as non-ent, whereas telephony (audio_type=3) cancels. */
    calls = native_writes; errno = 0;
    assert(spa_media_route_stock_begin_type(&spa_pcm_sink.route, &request_object, 2) == 1);
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == (ssize_t)sizeof(source_pcm));
    assert(errno == 0 && native_writes == calls + 1 && spa103_render.fill == 766);
    assert(spa_media_route_stock_begin_type(&spa_pcm_sink.route, &request_object, 3) == 0);
    assert(snd_pcm_plugin_write(&media_device, source_pcm, sizeof(source_pcm)) == (ssize_t)sizeof(source_pcm));
    assert(errno == ECANCELED && native_writes == calls + 1 && spa103_render.fill == 766);
    assert(spa_media_route_stock_end(&spa_pcm_sink.route, &request_object, 0));
    spa_pcm_sink.route.reacquire_after_ns = 0;
    free(spa103_render.ring); spa103_render.ring = NULL;
    spa103_render.state = SPA_103_RENDER_IDLE;
    spa103_render.fill = 0;
    spa_apap_lifecycle_dispose(&spa103_render.lifecycle);
    spa_pcm_sink.handle = NULL;
    puts("audio_interposer_test: QSA transactions/rollback/partial-error PASS");
}

static void *fake_string(void *allocator, const char *text, uint32_t encoding)
{ (void)allocator; (void)encoding; return (void *)text; }
static const void *fake_retain(const void *p)
{
    if (p == &request_object) ++request_refs;
    if (p == &response_object) ++response_refs;
    return p;
}
static void fake_release(const void *p)
{
    if (p == &request_object) --request_refs;
    if (p == &response_object) --response_refs;
}
static int fake_media_flag=1,fake_media_type=1;
static int fake_packet_format_apap = 1;
static int64_t fake_format_index = 65;
static const char *fake_audio_mode;
static const char *fake_client_id;
static void *fake_dict_get(const void *dict, const void *key)
{
    const char *name = key;
    if (dict == &request_object && !strcmp(name, "streams")) return &streams_object;
    if (dict == &desc_object) {
        if (!strcmp(name, "audioMode")) return (void *)fake_audio_mode;
        if (!strcmp(name, "clientID")) return (void *)fake_client_id;
        if (!strcmp(name, "audioType")) return fake_media_type?"media":"telephony";
        if (!strcmp(name, "isMedia") && !fake_media_flag)return NULL;
        if (!strcmp(name, "shk")) return &key_object;
        if (!strcmp(name, "packetFormatAPAP"))
            return fake_packet_format_apap < 0 ? NULL : &desc_object;
        if (!strcmp(name, "type") || !strcmp(name, "audioFormatIndex") ||
            !strcmp(name, "spf") || !strcmp(name, "isMedia") ||
            !strcmp(name, "audioFormat"))
            return &desc_object; /* presence check; numeric value comes from GetInt64 */
    }
    return NULL;
}
static int64_t fake_dict_int(const void *dict, const void *key, int32_t *error)
{
    const char *name = key;
    *error = 0;
    if (dict == &desc_object) {
        if (!strcmp(name, "type")) return teardown_stream_type;
        if (!strcmp(name, "audioFormatIndex")) return fake_format_index;
        if (!strcmp(name, "spf")) return 1024;
        if (!strcmp(name, "isMedia")) {
            if(fake_media_flag==3)*error=-1;
            return fake_media_flag==1?1:0;
        }
        if (!strcmp(name, "packetFormatAPAP")) {
            if (fake_packet_format_apap < 0) {
                *error = -1;
                return 0;
            }
            return fake_packet_format_apap;
        }
        if (!strcmp(name, "audioFormat"))
            return fake_format_index == SPA_AAC_LC_48K_STEREO ? INT64_C(0x800000) : 0;
    }
    *error = -1;
    return 0;
}
static int fake_array_count(const void *p)
{ return p == &streams_object && !teardown_empty_array ? 1 : 0; }
static void *fake_array_index(const void *p, int i)
{ return p == &streams_object && i == 0 ? &desc_object : NULL; }
static uint8_t fake_string_copy(const void *p, char *out, int size, uint32_t enc)
{ assert(enc == SPA_CFENC_UTF8); assert(size > 0); snprintf(out, (size_t)size, "%s", (const char *)p); return 1; }

static void audio_setup_log_tests(void)
{
    cfa_ready = 1;
    cfa_arrcount = fake_array_count; cfa_arridx = fake_array_index;
    test_player = "com.apple.podcasts";
    fake_client_id = "com.apple.Music";
    fake_audio_mode = "spokenAudio";
    fake_format_index = SPA_APAC_48K_5_1_2;
    spa_log_audio_setup(&request_object, 17);
    assert(!setup_lines);
    setup_verbose = 1;
    spa_log_audio_setup(&request_object, 17);
    assert(setup_lines == 1);
    assert(!strcmp(setup_log, "audio SETUP seq=17 type=103 audioFormatIndex=66 "
                   "audioFormat=0 audioType=media audioMode=spokenAudio "
                   "clientID=com.apple.Music nowPlayingBundleID=com.apple.podcasts"));
    fake_format_index = SPA_AAC_LC_48K_STEREO;
    fake_client_id = fake_audio_mode = NULL;
    spa_log_audio_setup(&request_object, 18);
    assert(strstr(setup_log, "audioFormatIndex=23 audioFormat=0x800000"));
    assert(strstr(setup_log, "audioMode=<absent> clientID=<absent> nowPlayingBundleID=com.apple.podcasts"));
    test_player = "";
    fake_audio_mode = "default";
    fake_client_id = "app\nname";
    for (teardown_stream_type = 100; teardown_stream_type <= 102; ++teardown_stream_type) {
        spa_log_audio_setup(&request_object, 19);
        assert(strstr(setup_log, "audioMode=default clientID=app?name nowPlayingBundleID=<unknown>"));
    }
    teardown_stream_type = 110;
    spa_log_audio_setup(&request_object, 20);
    assert(setup_lines == 5);
    teardown_stream_type = 103;
    fake_format_index = 65;
    fake_client_id = fake_audio_mode = NULL;
    setup_verbose = 0;
    puts("audio_interposer_test: SETUP mode and separate client/Now Playing apps PASS");
}

static void buffered_audio_mode_tests(void)
{
    const char *modes[] = {
        NULL, "default", "spokenAudio", "moviePlayback", "futureMediaMode", ""
    };
    size_t i;
    cfa_str = fake_string; cfa_rel = fake_release;
    cfa_dictget = fake_dict_get; cfa_dictgeti = fake_dict_int;
    cfa_strgetc = fake_string_copy;
    for (i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        fake_audio_mode = modes[i];
        assert(spa103_validate_setup_stream(&desc_object, 65, 1));
    }
    fake_audio_mode = NULL;

    /* RTPBuffered ('bufa', packetFormatAPAP=0) is accepted only for AAC-LC 48k/2 (23). */
    fake_packet_format_apap = 0;
    fake_format_index = SPA_AAC_LC_48K_STEREO;
    assert(spa103_validate_setup_stream(&desc_object, SPA_AAC_LC_48K_STEREO, 1));
    assert(!spa103_validate_setup_stream(&desc_object, SPA_APAC_48K_5_1, 1));
    fake_packet_format_apap = -1;
    assert(!spa103_validate_setup_stream(&desc_object, SPA_AAC_LC_48K_STEREO, 1));
    fake_packet_format_apap = 1;
    fake_format_index = 65;

    /* MMI Spatial Audio toggle gates type-103 availability without disabling dispatcher. */
    spa_settings_mark_received(2);
    spa_spatial_enable = 1;
    assert(spa_probe103() == 1 && spa_probe103_mode() == SPA_103_MODE_BOTH);
    spa_spatial_enable = 0;
    assert(spa_probe103_can_install_dispatcher() == 1);
    assert(spa_probe103() == 0 && spa_probe103_mode() == 0);
    spa_spatial_enable = 1;

    puts("audio_interposer_test: buffered spokenAudio/moviePlayback/bufa/spatial-gate modes PASS");
}
static void *fake_typed_get(const void *dict, const void *key, uint32_t type, int32_t *error)
{ (void)type; if (error) *error = 0; return fake_dict_get(dict, key); }
static uint32_t fake_type_id(void) { return 1; }
static int fake_data_length(const void *p) { assert(p == &key_object); return 32; }
static const uint8_t *fake_data_bytes(const void *p)
{ static const uint8_t key[32] = { 0 }; assert(p == &key_object); return key; }
static void unused_native(void) { assert(!"unexpected native boundary"); }
static int native_socket_open(int family, int type, int protocol, int preferred,
                               int *port, int flags, int *sock)
{
    (void)type; (void)protocol; (void)preferred; (void)port; (void)flags; (void)sock;
    assert(family == AF_INET);
    ++socket_opens;
    return -EIO; /* stop before the private ARM dispatcher (not executed on host) */
}
static int native_airplay_setup(void *session, void *request, void **response)
{
    (void)session;
    assert(request == &request_object);
    fault_pause(1);
    *response = &response_object;
    return 0;
}
static void native_airplay_teardown(void *session, void *request, int32_t reason, uint8_t *outDone)
{
    (void)reason;
    ++stock_teardowns;
    native_teardown_request = request;
    if (outDone) *outDone = 1;
    free(session); /* deliberately poison the former private fields for ASan */
}
static void *setup_thread(void *session)
{
    void *response = NULL;
    setup_result = AirPlayReceiverSessionSetup(session, &request_object, &response);
    return NULL;
}
struct td_race_arg {
    void *session;
    uint8_t done;
};
static void *teardown_thread(void *arg)
{
    struct td_race_arg *a = (struct td_race_arg *)arg;
    AirPlayReceiverSessionTearDown(a->session, NULL, 0, &a->done);
    return NULL;
}
static void setup_lifetime(void)
{
    int stage, iteration;
    cfa_ready = 1;
    cfa_str = fake_string; cfa_retain = fake_retain; cfa_rel = fake_release;
    cfa_dictget = fake_dict_get; cfa_dictgeti = fake_dict_int;
    cfa_arrcount = fake_array_count; cfa_arridx = fake_array_index;
    cfa_strgetc = fake_string_copy;
    for (stage = 1; stage <= 2; ++stage) {
        for (iteration = 0; iteration < 32; ++iteration) {
            unsigned char *session = calloc(1, 128);
            pthread_t worker, td_worker;
            struct td_race_arg td_arg = { session, 0 };
            int opens = socket_opens;
            assert(session);
            seam_session_mark_alive(session);
            session[85] = AF_INET;
            delay_at = stage; reached_delay = release_delay = 0;
            assert(!pthread_create(&worker, NULL, setup_thread, session));
            pthread_mutex_lock(&fault_lock);
            while (!reached_delay) pthread_cond_wait(&fault_cond, &fault_lock);
            pthread_mutex_unlock(&fault_lock);
            /* #215 per-session fence serializes concurrent TearDown behind
             * active SETUP so stock never frees session/clock under SETUP. */
            assert(!pthread_create(&td_worker, NULL, teardown_thread, &td_arg));
            usleep(1000);
            pthread_mutex_lock(&fault_lock);
            release_delay = 1;
            pthread_cond_broadcast(&fault_cond);
            pthread_mutex_unlock(&fault_lock);
            assert(!pthread_join(worker, NULL));
            assert(!pthread_join(td_worker, NULL));
            assert(td_arg.done == 1);
            if (!setup_result || socket_opens != opens + 1)
                fprintf(stderr, "race stage=%d iteration=%d result=%d sockets=%d/%d\n",
                        stage, iteration, setup_result, socket_opens, opens + 1);
            assert(setup_result == -EIO && socket_opens == opens + 1);
            assert(!spa103_receiver.session && !spa103_receiver.settingUp && !spa103_receiver.joining);
            assert(request_refs == 0 && response_refs == 0);
        }
    }
    /* Direct module-level check: if spa103 teardown runs between on_setup_request
     * and on_setup_response, spa103 aborts without opening any socket. */
    {
        unsigned char *session = calloc(1, 128);
        hook_setup_ctx_t ctx;
        int opens = socket_opens;
        assert(session);
        session[85] = AF_INET; delay_at = 0;
        memset(&ctx, 0, sizeof(ctx));
        ctx.session = session;
        ctx.request = &request_object;
        ctx.response = &response_object;
        ctx.sequence = 9001u;
        audio_module_def.airplay.on_setup_request(&ctx);
        audio_module_def.airplay.on_teardown(session, NULL, 0);
        audio_module_def.airplay.on_setup_response(&ctx);
        assert(ctx.result != 0 && socket_opens == opens);
        assert(!spa103_receiver.session && !spa103_receiver.settingUp && !spa103_receiver.joining);
        free(session);
    }
    /* New SETUP is accepted for processing after the timed-out one retires. */
    {
        unsigned char *session = calloc(1, 128);
        void *response = NULL;
        int opens = socket_opens;
        assert(session);
        seam_session_mark_alive(session);
        session[85] = AF_INET; delay_at = 0;
        assert(AirPlayReceiverSessionSetup(session, &request_object, &response) == -EIO);
        assert(socket_opens == opens + 1);
        assert(!spa103_receiver.session && !spa103_receiver.settingUp);
        AirPlayReceiverSessionTearDown(session, NULL, 0, NULL);
    }
    /* A late old fail path cannot stop a newer same-session generation. */
    spa103_receiver.session = &request_object;
    spa103_receiver.generation = 100;
    spa103_receiver.settingUp = 1;
    assert(!spa103_stop_receiver(&request_object, 0, 99));
    assert(spa103_receiver.session == &request_object && !spa103_receiver.stop);
    spa103_receiver.session = NULL; spa103_receiver.settingUp = 0;
    assert(stock_teardowns == 65);
    puts("audio_interposer_test: real AirPlay SETUP/teardown seams, 64 races + restart PASS");
}

static int successor_session, control_params, dynamic_queries;
static int control_switch_generation, requested_rate, control_result;
static uint32_t control_generation;
static enum spa103_control_method control_method;
static unsigned char *control_request;
static spa_apap_flush_range_t test_flush_range;

static void wait_fault(void)
{
    pthread_mutex_lock(&fault_lock);
    while (!reached_delay) pthread_cond_wait(&fault_cond, &fault_lock);
    pthread_mutex_unlock(&fault_lock);
}
static void release_fault(void)
{
    pthread_mutex_lock(&fault_lock);
    release_delay = 1;
    pthread_cond_broadcast(&fault_cond);
    pthread_mutex_unlock(&fault_lock);
}
static void *pause_after_ticket(void *allocator, const char *name, uint32_t encoding)
{
    /* Request diagnostics query first; the second follows the private snapshot. */
    if (!strcmp(name, "supportsDynamicStreamID") && ++dynamic_queries == 2)
        fault_pause(3);
    return fake_string(allocator, name, encoding);
}
/* GETANCHOR may read the session clock even when a test needs only the
 * fallback time. Provide a real, empty clock slot for that profile. */
static void *empty_clock_session(void)
{
    const spa103_private_profile_t *profile = spa103_private_profile();
    assert(profile);
    void *session = calloc(1, profile->sessionClockOffset + sizeof(void *));
    assert(session);
    return session;
}

static void set_generation_fixture(uint32_t generation, uint32_t sequence,
                                    void *session, int playing)
{
    pthread_mutex_lock(&spa103_lock);
    spa103_receiver.session = session;
    spa103_receiver.generation = generation;
    spa103_receiver.sequence = sequence;
    spa103_receiver.stop = spa103_receiver.failed = spa103_receiver.settingUp = 0;
    spa103_receiver.joining = 0;
    spa103_receiver.rate = playing;
    pthread_mutex_unlock(&spa103_lock);
    pthread_mutex_lock(&spa103_render.lock);
    spa103_render.generation = generation;
    spa_apap_lifecycle_set_rate(&spa103_render.lifecycle, playing);
    pthread_mutex_unlock(&spa103_render.lock);
}
static void stale_setup_generations(void)
{
    int same_pointer, iteration;
    for (same_pointer = 0; same_pointer <= 1; ++same_pointer) {
        for (iteration = 0; iteration < 16; ++iteration) {
            unsigned char *old = calloc(1, 128);
            void *next = same_pointer ? old : (void *)&successor_session;
            pthread_t worker;
            uint32_t generation, sequence;
            assert(old); old[85] = AF_INET;
            cfa_str = pause_after_ticket; dynamic_queries = 0;
            delay_at = 3; reached_delay = release_delay = 0;
            assert(!pthread_create(&worker, NULL, setup_thread, old));
            wait_fault();
            pthread_mutex_lock(&spa103_lock);
            spa103_setup_session = next;
            sequence = ++spa103_setup_sequence;
            generation = spa103_receiver.generation + 1;
            pthread_mutex_unlock(&spa103_lock);
            /* Successor-commit fixture: no native ARM dispatcher is executed. */
            set_generation_fixture(generation, sequence, next, 1);
            release_fault();
            assert(!pthread_join(worker, NULL));
            assert(setup_result == -ECANCELED);
            assert(spa103_receiver.session == next && !spa103_receiver.stop);
            assert(spa103_receiver.generation == generation);
            assert(spa103_render.generation == generation);
            assert(spa_apap_lifecycle_playing(&spa103_render.lifecycle));
            assert(request_refs == 0 && response_refs == 0);
            spa103_receiver.session = NULL; spa103_setup_valid = 0;
            free(old);
        }
    }
    cfa_str = fake_string; delay_at = 0;
}
static void *absent_cleanup_thread(void *unused)
{
    (void)unused;
    control_result = spa103_stop_receiver_checked(0, 1, 0, &request_object, 100);
    return NULL;
}
static void absent_cleanup_generation(void)
{
    pthread_t worker;
    spa103_receiver.session = NULL;
    spa103_setup_session = &request_object; spa103_setup_sequence = 100;
    spa103_setup_valid = 1;
    generation_pause_mutex = &spa_pcm_sink.ioLock;
    delay_at = 4; reached_delay = release_delay = 0;
    assert(!pthread_create(&worker, NULL, absent_cleanup_thread, NULL));
    wait_fault();
    pthread_mutex_lock(&spa103_lock);
    assert(spa103_receiver.joining);
    spa103_setup_session = &successor_session; spa103_setup_sequence = 101;
    pthread_mutex_unlock(&spa103_lock);
    /* No receiver exists, but its global QSA cleanup still owns the join gate. */
    assert(spa103_stop_receiver_checked(0, 1, 0, &successor_session, 101) == -EBUSY);
    release_fault(); assert(!pthread_join(worker, NULL));
    assert(!control_result && !spa103_receiver.joining);
    generation_pause_mutex = NULL; delay_at = 0;
    assert(!spa103_stop_receiver_checked(0, 1, 0, &successor_session, 101));
    spa103_setup_valid = 0;
}
static void *generation_plist(const void *bytes, size_t size, uint32_t flags,
                              uint32_t type, int32_t *error)
{
    (void)bytes; (void)size; (void)flags; (void)type;
    if (control_switch_generation)
        /* Keep the same sequence deliberately: generation is independently checked. */
        set_generation_fixture(control_generation + 1, 500, &successor_session, !requested_rate);
    *error = 0;
    return &control_params;
}
static int64_t generation_dict_int(const void *dict, const void *key, int32_t *error)
{
    if (dict == &control_params) {
        if (!strcmp((const char *)key, "rate")) { *error = 0; return requested_rate; }
        if (!strcmp((const char *)key, "flushUntilSeq")) { *error = 0; return 100; }
    }
    return fake_dict_int(dict, key, error);
}
static void *generation_dict_get(const void *dict, const void *key)
{
    if (dict == &control_params && (!strcmp((const char *)key, "rate") ||
                                    !strcmp((const char *)key, "flushUntilSeq")))
        return &control_params;
    return fake_dict_get(dict, key);
}
static int generation_status(void *connection, int status)
{ (void)connection; assert(status == 200); return 0; }
static int generation_send(void *connection) { (void)connection; return 0; }
static void *generation_control_thread(void *unused)
{
    (void)unused;
    control_result = spa103_process_buffered_control(NULL, control_request,
                                                    control_method, "test-control");
    return NULL;
}
static void *generation_flush_thread(void *unused)
{
    (void)unused;
    control_result = spa103_render_flush(control_generation, &test_flush_range);
    return NULL;
}
static void control_generation_tests(void)
{
    const spa103_private_profile_t *profile = spa103_private_profile();
    unsigned char *allocation = calloc(1, 0x2210);
    const unsigned char body = 0;
    const void *body_pointer = &body;
    uint32_t body_size = 1;
    pthread_t worker;
    int method, pause, flushes, prepares;
    assert(allocation && profile);
    /* Align the pointer at its ARM field offset for the host's wider ABI. */
    control_request = allocation +
        ((sizeof(void *) - profile->httpBodyPointerOffset % sizeof(void *)) % sizeof(void *));
    memcpy(control_request + profile->httpBodyPointerOffset, &body_pointer, sizeof(body_pointer));
    memcpy(control_request + profile->httpBodyLengthOffset, &body_size, sizeof(body_size));
    spa103_cf_create_plist_bytes = generation_plist;
    cfa_dictgeti = generation_dict_int; cfa_dictget = generation_dict_get;
    spa103_http_init_response = generation_status; spa103_http_send_response = generation_send;

    /* All four full handlers must reject a generation replaced during parsing. */
    control_switch_generation = 1;
    for (method = SPA103_CONTROL_GET_ANCHOR; method <= SPA103_CONTROL_FLUSH; ++method) {
        for (pause = 0; pause <= 1; ++pause) {
            requested_rate = pause; control_generation = 600 + method * 2 + pause;
            set_generation_fixture(control_generation, 500, &request_object, !pause);
            spa103_render.primed = 1;
            control_method = (enum spa103_control_method)method;
            generation_control_thread(NULL);
            assert(control_result == 0 && spa103_receiver.rate == !pause);
            assert(spa_apap_lifecycle_playing(&spa103_render.lifecycle) == !pause);
            assert(spa103_render.primed == 1); /* stale FLUSH cannot de-prime successor */
        }
    }
    control_switch_generation = 0;
    /* Current commands still work, including pause and resume. */
    control_generation = 700; control_method = SPA103_CONTROL_SET_RATE_ANCHOR;
    set_generation_fixture(700, 500, &request_object, 1);
    for (requested_rate = 0; requested_rate <= 1; ++requested_rate) {
        generation_control_thread(NULL);
        assert(!control_result && spa103_receiver.rate == requested_rate);
        assert(spa_apap_lifecycle_playing(&spa103_render.lifecycle) == requested_rate);
    }

    /* Replacement AFTER receiver check, while rate waits for renderer lock. */
    requested_rate = 0; generation_pause_mutex = &spa103_render.lock;
    delay_at = 4; reached_delay = release_delay = 0;
    assert(!pthread_create(&worker, NULL, generation_control_thread, NULL));
    wait_fault();
    set_generation_fixture(701, 501, &successor_session, 1);
    release_fault(); assert(!pthread_join(worker, NULL));
    assert(!control_result && spa103_receiver.rate == 1);
    assert(spa_apap_lifecycle_playing(&spa103_render.lifecycle));
    generation_pause_mutex = NULL; delay_at = 0;

    memset(&test_flush_range, 0, sizeof(test_flush_range));
    test_flush_range.have_until_sequence = 1; test_flush_range.until_sequence = 100;
    /* FLUSH must revalidate after cond_wait released render.lock. */
    control_generation = 800;
    set_generation_fixture(800, 800, &request_object, 1);
    spa103_render.reservedReadFrames = 1;
    generation_watch_read_wait = 1; reached_delay = 0;
    assert(!pthread_create(&worker, NULL, generation_flush_thread, NULL));
    wait_fault();
    set_generation_fixture(801, 801, &successor_session, 1);
    pthread_mutex_lock(&spa103_render.lock);
    spa103_render.primed = 1;
    /* Leave a successor reservation active: stale FLUSH must not wait for it. */
    pthread_cond_broadcast(&spa103_render.readDone);
    pthread_mutex_unlock(&spa103_render.lock);
    assert(!pthread_join(worker, NULL));
    assert(control_result == 0 && spa103_render.primed == 1);
    generation_watch_read_wait = 0; spa103_render.reservedReadFrames = 0;

    /* Replacement after software pruning but before native QSA flush. */
    spa_pcm_sink.handle = &media_device; configure_ok();
    flushes = native_flushes; prepares = native_prepares;
    control_generation = 900;
    set_generation_fixture(900, 900, &request_object, 1);
    generation_pause_mutex = &spa_pcm_sink.ioLock;
    delay_at = 4; reached_delay = release_delay = 0;
    assert(!pthread_create(&worker, NULL, generation_flush_thread, NULL));
    wait_fault();
    set_generation_fixture(901, 901, &successor_session, 1);
    spa103_render.primed = 1;
    release_fault(); assert(!pthread_join(worker, NULL));
    generation_pause_mutex = NULL; delay_at = 0;
    assert(control_result == 0 && spa103_render.primed == 1);
    assert(native_flushes == flushes && native_prepares == prepares);
    {
        int drains = native_drains;
        assert(spa103_render_flush(901, &test_flush_range) == 1);
        /* The old timeline is discarded (QSA drain), not played out (flush). */
        assert(native_drains == drains + 1 && native_flushes == flushes &&
               native_prepares == prepares + 1);
    }
    assert(spa103_render.primed == 0);
    spa_pcm_sink.handle = NULL; spa103_receiver.session = NULL;
    spa103_render_stop();
    assert(spa103_render.generation == 0 && !spa103_render_set_rate(901, 1));
    free(allocation);
    puts("audio_interposer_test: stale SETUP (32), controls, PCM-wait and QSA-wait generations PASS");
}

static void send_playback_update(msg_direction_t direction, uint16_t attr, uint8_t value);

static void teardown_scope_tests(void)
{
    int kind;
    for (kind = 0; kind < 6; ++kind) {
        void *session = calloc(1, 128);
        void *request = kind == 0 ? NULL :
                        kind == 1 ? &response_object : &request_object;
        int full = kind <= 2;
        int stop = full || kind == 3 || kind == 5;
        /* Case 3 already paused 103 and received Playing for the new
         * realtime stream. Case 5 closes a still-playing buffered stream. */
        int bufferedPlaying = kind == 5;
        assert(session);
        seam_session_mark_alive(session);
        teardown_empty_array = kind == 2;
        teardown_stream_type = kind == 4 ? 100 : 103;
        spa103_receiver.session = session;
        spa103_setup_session = session; spa103_setup_valid = 1;
        spa_mainbuffered_session = session;
        spa103_receiver.rate = bufferedPlaying;
        send_playback_update(MSG_DIR_INCOMING, 0, 1);
        AirPlayReceiverSessionTearDown(session, request, 0, NULL);
        assert(spa_rt_playback_status == ((full || bufferedPlaying) ?
                                           SPA_NP_UNKNOWN : SPA_NP_PLAYING));
        assert(native_teardown_request == request);
        assert(module_teardown_request == (full ? NULL : request));
        assert((spa103_receiver.session == NULL) == stop);
        assert((spa103_setup_valid == 0) == stop);
        assert((spa_mainbuffered_session == NULL) == full);
        spa103_receiver.session = NULL; spa103_setup_valid = 0;
        spa_mainbuffered_session = NULL;
    }
    teardown_empty_array = 0; teardown_stream_type = 103;
    puts("audio_interposer_test: NULL/missing/empty/selective TEARDOWN scope PASS");
}

static void observe_teardown(void *session, void *request, int reason)
{ (void)session; (void)reason; module_teardown_request = request; }
static const hook_module_def_t teardown_observer = {
    .name = "teardown-test-observer", .airplay = { .on_teardown = observe_teardown }
};

/* Framework dependencies are fake native boundaries, not alternative seams. */
hook_result_t hook_framework_init(void) { return HOOK_OK; }
size_t hook_framework_module_count(void) { return 2; }
const hook_module_def_t *hook_framework_module_at(size_t n)
{ return n == 0 ? &audio_module_def : n == 1 ? &teardown_observer : NULL; }
hook_result_t hook_inject_message(uint16_t id, const uint8_t *p, size_t n)
{ (void)id; (void)p; (void)n; return HOOK_ERR_NOT_FOUND; }
void hook_note_ncm_carrier(const char *stage) { (void)stage; }

static void *sync_native_copy_property(void *server, int sessionID,
                                       const void *property,
                                       const void *qualifier, int32_t *outErr);
static void *sync_cf_num_i64(int64_t val);
static void native_audio_stream_set_ack_cb(void *stream, spa_dio_audio_ack_callback_t cb,
                                           int timeoutMs, void *ctx);
static int native_audio_stream_prepare(void *stream);

static void *test_dlsym(void *scope, const char *name)
{
    (void)scope;
#define SYMBOL(n, f) if (!strcmp(name, n)) return (void *)(uintptr_t)(f)
    SYMBOL("AirPlayReceiverServerPlatformCopyProperty", sync_native_copy_property);
    SYMBOL("CFNumberCreateInt64", sync_cf_num_i64);
    SYMBOL("snd_pcm_open_name", native_open_name);
    SYMBOL("snd_pcm_close", native_close);
    SYMBOL("snd_pcm_plugin_params", native_params);
    SYMBOL("snd_pcm_plugin_setup", native_setup);
    SYMBOL("snd_pcm_plugin_write", native_write);
    SYMBOL("snd_pcm_plugin_read", native_read);
    SYMBOL("snd_pcm_plugin_status", native_status);
    SYMBOL("snd_pcm_plugin_flush", native_flush);
    SYMBOL("snd_pcm_plugin_playback_drain", native_drain);
    SYMBOL("AudioStreamPrepare", native_audio_stream_prepare);
    SYMBOL("AudioStreamSetAudioAvailabilityACKCallback", native_audio_stream_set_ack_cb);
    SYMBOL("AudioStreamStop", native_audio_stream_stop);
    SYMBOL("snd_pcm_plugin_prepare", native_prepare);
    SYMBOL("snd_pcm_plugin_set_disable", native_disable);
    SYMBOL("snd_pcm_channel_info", native_info);
    SYMBOL("snd_pcm_nonblock_mode", native_nonblock);
    SYMBOL("snd_pcm_file_descriptor", native_fd);
    SYMBOL("devctl", native_devctl);
    SYMBOL("AirPlayReceiverSessionSetup", native_airplay_setup);
    SYMBOL("AirPlayReceiverSessionTearDown", native_airplay_teardown);
    SYMBOL("ServerSocketOpen", native_socket_open);
    SYMBOL("CFDictionaryGetTypeID", fake_type_id);
    SYMBOL("CFStringCreateWithCString", fake_string);
    SYMBOL("CFArrayGetTypeID", fake_type_id);
    SYMBOL("CFArrayGetCount", fake_array_count);
    SYMBOL("CFRelease", fake_release);
    SYMBOL("CFDataGetTypeID", fake_type_id);
    SYMBOL("CFDictionaryGetTypedValue", fake_typed_get);
    SYMBOL("CFDataGetLength", fake_data_length);
    SYMBOL("CFDataGetBytePtr", fake_data_bytes);
    SYMBOL("SocketAccept", unused_native);
    SYMBOL("CFCreateWithPlistBytes", unused_native);
    SYMBOL("HTTPConnectionInitResponse", unused_native);
    SYMBOL("HTTPConnectionSendResponse", unused_native);
    SYMBOL("UpTicks", unused_native);
    SYMBOL("MillisecondsToUpTicks", unused_native);
    SYMBOL("AirTunesClock_GetSynchronizedTimeNearUpTicks", unused_native);
    if (!strcmp(name, "AirTunesServer_EnsureCreated"))
        return ensure_created_va ? image_base + ensure_created_va : NULL;
#undef SYMBOL
    return NULL;
}

/* CF boundaries for the real final SETUP and /info callbacks. */
struct contract_array { const char *items[3]; long count; };
struct contract_dict { void *features, *enabled, *info, *dcx; };
static int contract_alloc_fail, contract_info_string_fail, contract_allocations;
static struct contract_dict contract_empty_info;
static char contract_info_key[] = "mainBufferedInfo";
static char contract_dcx_key[] = "DCXEnabled";
static int contract_bool_true = 1;
static int contract_key_refs, contract_info_refs, contract_dcx_key_refs;
static void *contract_string(void *allocator, const char *text, uint32_t encoding)
{
    if ((contract_info_string_fail == 1 && !strcmp(text, "mainBufferedInfo")) ||
        (contract_info_string_fail == 2 && !strcmp(text, "mainBuffered"))) return NULL;
    if (!strcmp(text, "mainBufferedInfo")) {
        ++contract_key_refs;
        return contract_info_key;
    }
    if (!strcmp(text, "DCXEnabled")) {
        ++contract_dcx_key_refs;
        return contract_dcx_key;
    }
    return fake_string(allocator, text, encoding);
}
static const void *contract_retain(const void *p)
{
    if (p == contract_info_key) ++contract_key_refs;
    if (p == contract_dcx_key) ++contract_dcx_key_refs;
    if (p == &contract_empty_info) ++contract_info_refs;
    return p;
}
static void contract_release(const void *p)
{
    if (p == contract_info_key) assert(--contract_key_refs >= 0);
    if (p == contract_dcx_key) assert(--contract_dcx_key_refs >= 0);
    if (p == &contract_empty_info) assert(--contract_info_refs >= 0);
}
static uint8_t contract_equal(const void *a, const void *b)
{ return (uint8_t)(!strcmp(a, b)); }
static void *contract_dict_get(const void *p, const void *key)
{
    const struct contract_dict *d = p;
    if (!strcmp(key, "features")) return d->features;
    if (!strcmp(key, "enabledFeatures")) return d->enabled;
    if (!strcmp(key, "mainBufferedInfo")) return d->info;
    if (!strcmp(key, "DCXEnabled")) return d->dcx;
    return NULL;
}
static void contract_dict_set(void *p, const void *key, const void *value)
{
    struct contract_dict *d = p;
    if (!strcmp(key, "mainBufferedInfo")) {
        d->info = (void *)value;
    } else if (!strcmp(key, "DCXEnabled")) {
        d->dcx = (void *)value;
    } else {
        assert(0 && "unexpected contract dict key");
    }
}
static void *contract_dict_create(void *allocator, int capacity,
                                   const void *keys, const void *values)
{
    (void)allocator; (void)capacity; (void)keys; (void)values;
    ++contract_allocations;
    if (contract_alloc_fail) return NULL;
    contract_empty_info.dcx = NULL;
    ++contract_info_refs;
    return &contract_empty_info;
}
static int contract_array_count(const void *p)
{ return p ? (int)((const struct contract_array *)p)->count : 0; }
static void *contract_array_index(const void *p, int index)
{ return (void *)((const struct contract_array *)p)->items[index]; }

static void buffered_contract_tests(void)
{
    struct contract_array offered = {{"mainBuffered", "altScreen"}, 2};
    struct contract_array accepted = {{"altScreen", "mainBuffered"}, 2};
    struct contract_array removed = {{"altScreen"}, 1};
    struct contract_dict request = {&offered, NULL, NULL, NULL};
    struct contract_dict response = {NULL, &accepted, NULL, NULL};
    struct contract_dict info = {0};
    int session_a, session_b, allocations;
    hook_setup_ctx_t setup = {0};
    cfa_ready = 1; cfa_str = contract_string; cfa_equal = contract_equal;
    cfa_dictget = contract_dict_get; cfa_dictset = contract_dict_set;
    cfa_dictm = contract_dict_create;
    cfa_arrcount = contract_array_count; cfa_arridx = contract_array_index;
    cfa_retain = contract_retain; cfa_rel = contract_release;
    cfa_bool_true = &contract_bool_true;
    setup.session = &session_a; setup.request = &request; setup.response = &response;
    setup.sequence = spa_contract_sequence + 1;

    spa_on_setup_response_final(&setup);
    assert(!setup.result && spa_mainbuffered_session == &session_a);
    assert(contract_empty_info.dcx == &contract_bool_true && spa_mainbuffered_dcx == 1);
    assert(contract_dcx_key_refs == 0);
    assert(!spa_buffered_wireless_offer(&session_a)); /* no HTTP receiver */
    void *dispatcher=NULL;
    spa103_http_process_slot=&dispatcher;
    assert(spa_buffered_wireless_offer(&session_a));
    assert(!spa_buffered_wireless_offer(&session_b));
    assert(!spa_buffered_wireless_offer(NULL));
    cfa_dictget=fake_dict_get;cfa_dictgeti=fake_dict_int;cfa_strgetc=fake_string_copy;
    assert(!spa_buffered_wireless_validate(&session_a,&desc_object));
    fake_media_flag=0;
    assert(!spa_buffered_wireless_validate(&session_a,&desc_object));
    fake_media_type=0;
    assert(spa_buffered_wireless_validate(&session_a,&desc_object)==kParamErr);
    fake_media_type=1;fake_media_flag=2;
    assert(spa_buffered_wireless_validate(&session_a,&desc_object)==kParamErr);
    fake_media_flag=3;
    assert(spa_buffered_wireless_validate(&session_a,&desc_object)==kParamErr);
    fake_media_flag=1;
    assert(spa_buffered_wireless_validate(&session_b,&desc_object)==kNotHandledErr);
    assert(spa_buffered_wireless_validate(&session_a,NULL)==kNotHandledErr);
    cfa_dictget=contract_dict_get;
    assert(contract_key_refs == 1 && contract_info_refs == 1);
    allocations = contract_allocations;
    contract_alloc_fail = contract_info_string_fail = 1;
    spa_capture_server_info_seam(&session_b, &info);
    assert(!info.info); /* another session must not inherit the contract */
    spa_capture_server_info_seam(&session_a, &info);
    assert(info.info == &contract_empty_info && contract_allocations == allocations);
    assert(contract_key_refs == 1 && contract_info_refs == 1);
    contract_alloc_fail = contract_info_string_fail = 0;

    /* A later response mutator removed the token. No unnegotiated /info key. */
    response.enabled = &removed; ++setup.sequence;
    spa_on_setup_response_final(&setup);
    assert(!setup.result && !spa_mainbuffered_session);
    assert(!spa_buffered_wireless_offer(&session_a));
    spa103_http_process_slot=NULL;
    assert(!contract_key_refs && !contract_info_refs);
    memset(&info, 0, sizeof(info)); spa_augment_server_info(&session_a, &info);
    assert(!info.info);

    response.enabled = &accepted; ++setup.sequence;
    setup.result = -EIO;
    spa_on_setup_response_final(&setup);
    assert(setup.result == -EIO && !spa_mainbuffered_session);
    setup.result = 0; contract_alloc_fail = 1; ++setup.sequence;
    spa_on_setup_response_final(&setup);
    assert(setup.result == -6728 && !spa_mainbuffered_session);
    contract_alloc_fail = 0; contract_info_string_fail = 1;
    setup.result = 0; ++setup.sequence; spa_on_setup_response_final(&setup);
    assert(setup.result == -6728 && !spa_mainbuffered_session);
    contract_info_string_fail = 2;
    setup.result = 0; ++setup.sequence; spa_on_setup_response_final(&setup);
    assert(setup.result == -6728 && !spa_mainbuffered_session);
    contract_info_string_fail = 0;
    setup.result = 0; setup.response = NULL; ++setup.sequence;
    spa_on_setup_response_final(&setup);
    assert(setup.result == -6728 && !spa_mainbuffered_session);
    setup.response = &response;

    offered.count = 0; setup.result = 0; ++setup.sequence;
    spa_on_setup_response_final(&setup);
    assert(setup.result == -6714 && !spa_mainbuffered_session); /* unoffered token */
    offered.count = 2; setup.session = &session_b; setup.result = 0; ++setup.sequence;
    spa_on_setup_response_final(&setup);
    assert(!setup.result && spa_mainbuffered_session == &session_b);
    setup.session = &session_a; --setup.sequence;
    spa_on_setup_response_final(&setup);
    assert(setup.result == -ECANCELED && spa_mainbuffered_session == &session_b);

    /* Media SETUP has no feature proposal and must leave the control owner intact. */
    request.features = NULL; setup.result = 0; setup.sequence += 2;
    spa_on_setup_response_final(&setup);
    assert(!setup.result && spa_mainbuffered_session == &session_b);
    spa_teardown_buffered_receiver(&session_a, NULL);
    assert(spa_mainbuffered_session == &session_b);
    spa_teardown_buffered_receiver(&session_b, NULL);
    assert(!spa_mainbuffered_info_key && !spa_mainbuffered_info_value && !spa_mainbuffered_dcx);
    assert(!contract_key_refs && !contract_info_refs && !contract_dcx_key_refs);

    /* Without kCFLBooleanTrue resolved, mainBufferedInfo still pairs cleanly without DCXEnabled. */
    request.features = &offered;
    cfa_bool_true = NULL; setup.session = &session_a; setup.result = 0; setup.sequence += 2;
    spa_on_setup_response_final(&setup);
    assert(!setup.result && spa_mainbuffered_session == &session_a);
    assert(!contract_empty_info.dcx && !spa_mainbuffered_dcx);
    spa_teardown_buffered_receiver(&session_a, NULL);
    assert(!contract_key_refs && !contract_info_refs && !contract_dcx_key_refs);
    puts("audio_interposer_test: final mainBuffered/info pairing, DCXEnabled, allocation and stale-session PASS");
}
/* Fixture bytes/addresses come from the stock images, not the profile table.
 * Each invocation is a fresh process, including the cached rejection cases. */
static int private_profile_fixture(const char *firmware, const char *fault)
{
    static const unsigned char ensure_bytes[] = {
        0xf0, 0x45, 0x2d, 0xe9, 0xdc, 0x41, 0x9f, 0xe5, 0xdc, 0x61, 0x9f, 0xe5
    };
    static const unsigned char plist_bytes[] = {
        0xf0, 0x41, 0x2d, 0xe9, 0xc8, 0x50, 0x90, 0xe5, 0x03, 0x70, 0xa0, 0xe1
    };
    static const struct {
        const char *firmware, *name;
        uintptr_t ensure, plist, http, server;
    } fixtures[] = {
        { "us", "MHI2Q AirPlay 210.81", 0x2e9ac, 0x2f040, 0x302e0, 0xbabcc },
        { "cn", "MHI2Q CN K1004", 0x2e94c, 0x2efe0, 0x30280, 0xb948c },
        { "cn1404", "MHI2Q CN P1404", 0x2e934, 0x2efc8, 0x30268, 0xb948c }
    };
    size_t index;
    uintptr_t ensure, plist;
    const spa103_private_profile_t *profile;
    for (index = 0; index < sizeof(fixtures) / sizeof(fixtures[0]); ++index)
        if (!strcmp(firmware, fixtures[index].firmware)) break;
    assert(index < sizeof(fixtures) / sizeof(fixtures[0]));
    ensure = fixtures[index].ensure;
    plist = fixtures[index].plist;
    assert(!posix_memalign((void **)&image_base, 4096, 0xc0000));
    memset(image_base, 0, 0xc0000);
    memcpy(image_base + ensure, ensure_bytes, sizeof(ensure_bytes));
    memcpy(image_base + plist, plist_bytes, sizeof(plist_bytes));
    ensure_created_va = ensure;
    if (!strcmp(fault, "ensure")) image_base[ensure] ^= 1;
    else if (!strcmp(fault, "plist")) image_base[plist] ^= 1;
    else if (!strcmp(fault, "unknown")) ensure_created_va += 4;
    else if (!strcmp(fault, "missing")) ensure_created_va = 0;
    else assert(!strcmp(fault, "valid"));

    profile = spa103_private_profile();
    if (strcmp(fault, "valid")) {
        assert(!profile && !spa_probe103() && !spa_probe103_mode());
        assert(!spa103_install_buffered_dispatcher());
        assert(!spa103_http_process_slot && !spa103_original_http_process);
        free(image_base);
        printf("audio_interposer_test: %s profile rejects %s PASS\n", firmware, fault);
        return 0;
    }
    assert(profile && spa_probe103() && spa_probe103_mode() == SPA_103_MODE_BOTH);
    assert(!strcmp(profile->name, fixtures[index].name));
    assert(profile->ensureCreatedVA == ensure && profile->setPlistResponseVA == plist);
    assert(profile->httpProcessVA == fixtures[index].http);
    assert(profile->serverGlobalVA == fixtures[index].server);
    assert(profile->httpProcessSlotOffset == 0x64);
    assert(profile->sessionClockOffset == 0x13d0 && profile->sessionFamilyOffset == 0x55);
    assert(profile->audioStreamTypeOffset == 0x6c && profile->audioStreamAudioTypeOffset == 0x70);
    assert(profile->httpMethodPointerOffset == 0x201c && profile->httpMethodLengthOffset == 0x2020);
    assert(profile->httpBodyPointerOffset == 0x209c && profile->httpBodyLengthOffset == 0x20a8);
    printf("audio_interposer_test: %s private profile PASS\n", firmware);
    return 1;
}

static void amplifier_policy_fixture(const char *value)
{
    const spa_audio_config_t *config;
    int16_t pcm[2048];
    unsigned offset, i, stream;
    int external = !strcmp(value, "1");
    if (!strcmp(value, "missing")) assert(!unsetenv(SPA_AUDIO_EXTERNAL_AMP_ENV));
    else assert(!setenv(SPA_AUDIO_EXTERNAL_AMP_ENV, value, 1));
    /* Hardware policy must override stale/forced feature settings. */
    assert(!setenv(SPA_AUDIO_ENV, "1", 1));
    assert(!setenv(SPA_AUDIO_ATMOS_ENV, "1", 1));
    spa_spatial_enable = 1;
    config = spa_audio_config();
    assert(config->externalAmp == external);
    assert(config->voiceGainQ13 == (external ? SPA_VOICE_GAIN_Q13_DEFAULT : SPA_VOICE_GAIN_Q13_UNITY));
    assert(config->realtimePCM == external && config->buffered == external && config->atmos == external);
    assert(config->realtimeUpmix == external && config->stereoLfeAssist == external);
    assert(config->soundCheck.enabled == external);
    assert(config->stereoUpmixBackend == (external ? SPA_STEREO_UPMIX_SCENE : SPA_STEREO_UPMIX_OFF));
    /* Preserve exactly the rate improvements for every hardware policy. */
    assert(AudioSessionGetSupportedInputFormats(100) == 0x40);
    assert(AudioSessionGetSupportedOutputFormats(101) == 0x4000);
    if (!external) {
        assert(!spa_probe103());
        assert(AudioSessionGetSupportedOutputFormats(100) == 0); /* mock stock mask */
        /* Every signed 16-bit sample passes untouched through both real voice
         * interposer branches, including peaks that used to enter the limiter. */
        for (stream = 0; stream < 2; ++stream) {
            spa_pcm_sink.ann3Handle = stream == 0 ? &phone_device : NULL;
            spa_pcm_sink.ann4Handle = stream == 1 ? &phone_device : NULL;
            for (offset = 0; offset < 65536; offset += 2048) {
                for (i = 0; i < 2048; ++i) pcm[i] = (int16_t)((int)(offset + i) - 32768);
                assert(snd_pcm_plugin_write(&phone_device, pcm, sizeof(pcm)) == sizeof(pcm));
                assert(last_write_buffer == pcm && last_write_bytes == sizeof(pcm));
                assert(!memcmp(captured_voice, pcm, sizeof(pcm)));
            }
        }
        /* Main stereo PCM must also avoid channel expansion and sample DSP. */
        {
            snd_pcm_channel_params_t params = stereo_params();
            spa_pcm_sink.handle = &media_device;
            assert(!snd_pcm_plugin_params(&media_device, &params));
            assert(!spa_pcm_sink.expandedParams && device_setup.format.voices == 2);
            assert(snd_pcm_plugin_write(&media_device, pcm, sizeof(pcm)) == sizeof(pcm));
            assert(last_write_buffer == pcm && last_write_bytes == sizeof(pcm));
        }
    } else {
        /* The veto must not leak into an external-amp car: 5.1 PCM (bit 44)
         * is still offered on main audio. */
        assert(AudioSessionGetSupportedOutputFormats(100) ==
               (int64_t)((uint64_t)1 << SPA_DEFAULT_BIT));
        spa_pcm_sink.ann3Handle = &phone_device;
        pcm[0] = 1000; pcm[1] = -1000;
        assert(snd_pcm_plugin_write(&phone_device, pcm, 4) == 4);
        assert(captured_voice[0] > pcm[0] && captured_voice[1] < pcm[1]);
    }
    printf("audio amplifier policy: %s -> %s; rate upgrades retained PASS\n",
           value, external ? "external processing" : "bit-exact bypass");
}

/* A unit whose deva-ctrl-qc.so stayed stock must not be offered the formats
 * that only the patched driver has; absent means patched (older installs). */
static void deva_policy_fixture(const char *value)
{
    int patched = strcmp(value, "0") != 0;
    if (!strcmp(value, "missing")) assert(!unsetenv(SPA_AUDIO_DEVA_PATCHED_ENV));
    else assert(!setenv(SPA_AUDIO_DEVA_PATCHED_ENV, value, 1));
    assert(!setenv(SPA_AUDIO_EXTERNAL_AMP_ENV, "1", 1));
    assert(spa_audio_config()->rateUpgrades == patched);
    assert(AudioSessionGetSupportedInputFormats(100) == (patched ? 0x40 : 0x10));
    assert(AudioSessionGetSupportedOutputFormats(101) == (patched ? 0x4000 : 0));
    printf("audio deva policy: %s -> %s PASS\n", value,
           patched ? "24 kHz voice + 48 kHz nav offered" : "stock formats");
}

/* The largest look-ahead exceeds one DSP block. Check actual delayed samples,
 * tail length, APAP ownership and advertised latency, including level OFF. */
static void scene_lookahead_fixture(void)
{
    static float in[SPA_STEREO_UPMIX_MAX_FRAMES * 2];
    static float scratch[SPA_STEREO_UPMIX_MAX_FRAMES * 6];
    static int32_t pcm[SPA_STEREO_UPMIX_MAX_FRAMES * 6];
    const char *name;
    struct spa_stereo_upmix_config cfg;
    unsigned k;
    const char *invalid[] = {"-1", "9", "3junk", "", "+3", "99999999999999999999999999999"};
    spa_stereo_upmix_default_config(&cfg);
    assert(!unsetenv("AUDIO_SCENE_LOOKAHEAD"));
    spa_env_scene_lookahead(&cfg);
    assert(cfg.scene_lookahead == 0);
    for (k = 0; k < sizeof(invalid) / sizeof(*invalid); k++) {
        assert(!setenv("AUDIO_SCENE_LOOKAHEAD", invalid[k], 1));
        spa_env_scene_lookahead(&cfg);
        assert(cfg.scene_lookahead == 0);
    }
    spa103_render.outputChannels = 6;
    assert(!setenv("AUDIO_SCENE_LOOKAHEAD", "8", 1));
    assert(spa103_ring_frames() == 24000u + SPA_SCENE_LATENCY_FRAMES + 8u * SCENE_MASK_HOP);
    spa103_render.ring = calloc(spa103_ring_frames() * 6, sizeof(int32_t));
    spa103_render.ringSequence = calloc(spa103_ring_frames(), sizeof(uint32_t));
    spa103_render.ringRTP = calloc(spa103_ring_frames(), sizeof(uint32_t));
    assert(spa103_render.ring && spa103_render.ringSequence && spa103_render.ringRTP);
    for (k = 0; k <= SPA_SCENE_LOOKAHEAD_MAX; k++) {
        char value[8];
        size_t f, latency = SPA_SCENE_LATENCY_FRAMES + k * SCENE_MASK_HOP;
        snprintf(value, sizeof value, "%u", k);
        spa_stereo_upmix_default_config(&cfg);
        cfg.backend = SPA_STEREO_UPMIX_SCENE;
        cfg.level = SPA_UPMIX_LEVEL_OFF;
        spa_stereo_upmix_config_set_lfe(&cfg, 0);
        assert(!setenv("AUDIO_SCENE_LOOKAHEAD", value, 1));
        spa_env_scene_lookahead(&cfg);
        assert(cfg.scene_lookahead == k);
        assert(spa_stereo_upmix_init(&spa103_render.stereoUpmix, &cfg) == SPA_STEREO_UPMIX_OK);
        assert(spa103_upmix_extra_latency_ms(&name) ==
               (int64_t)(((latency - 512) * 1000 + SCENE_SR / 2) / SCENE_SR));
        assert(!strcmp(name, "scene"));
        spa103_render.head = spa103_render.fill = 0;
        spa103_render.framesIn = 0;
        spa103_render.upmixLastGain = 0.5f;
        memset(&spa103_render.soundCheck, 0, sizeof spa103_render.soundCheck);
        for (f = 0; f < SPA_STEREO_UPMIX_MAX_FRAMES; f++) {
            in[2 * f] = (float)(f + 1) / 16384.0f;
            in[2 * f + 1] = -in[2 * f];
        }
        assert(spa_stereo_upmix_process_gain_f32(&spa103_render.stereoUpmix, in,
               SPA_STEREO_UPMIX_MAX_FRAMES, scratch, SPA_STEREO_UPMIX_MAX_FRAMES, NULL) == SPA_STEREO_UPMIX_OK);
        for (f = 0; f < SPA_STEREO_UPMIX_MAX_FRAMES * 6; f++) assert(scratch[f] == 0);
        assert(spa103_upmix_drain_locked(scratch, pcm, 123, 456) == 0);
        assert(spa103_render.fill == latency && spa103_render.framesIn == latency);
        for (f = 0; f < latency; f++) {
            int32_t expected = f < latency - SPA_STEREO_UPMIX_MAX_FRAMES ? 0 :
                (int32_t)((f - (latency - SPA_STEREO_UPMIX_MAX_FRAMES) + 1) * 65536);
            unsigned ch;
            assert(spa103_render.ring[f * 6] == expected);
            assert(spa103_render.ring[f * 6 + 1] == -expected);
            for (ch = 2; ch < 6; ch++) assert(spa103_render.ring[f * 6 + ch] == 0);
            assert(spa103_render.ringSequence[f] == 123 && spa103_render.ringRTP[f] == 456);
        }
    }
    /* A transition near the cold-start target must retain the older queue,
     * the largest look-ahead tail and a full following decoder packet. */
    spa103_render.fill = spa103_prime_frames() - 1;
    spa103_render.dropped = 0;
    assert(spa103_upmix_drain_locked(scratch, pcm, 123, 456) == 0);
    spa103_ring_push_locked(spa103_render.ring, SPA_103_RENDER_FRAMES, 123, 456);
    assert(spa103_render.dropped == 0);
    spa103_render.stereoUpmix.config.backend = SPA_STEREO_UPMIX_OFF;
    assert(spa103_upmix_extra_latency_ms(&name) == 0 && !strcmp(name, "off"));
    free(spa103_render.ring); free(spa103_render.ringSequence); free(spa103_render.ringRTP);
    assert(!unsetenv("AUDIO_SCENE_LOOKAHEAD"));
    puts("audio buffered scene look-ahead: samples, full tail and reported latency PASS");
}

static void speech_capture_latency_tests(void)
{
    snd_pcm_t *opened = NULL;
    snd_pcm_channel_params_t capParams;
    int16_t micBuf[384];
    int flushesBefore, drainsBefore, closesBefore;

    probe_during_params = 0;
    /* 1. Playback flush during non-ent (speech audio_type=4) fast-discards via
     * snd_pcm_plugin_playback_drain instead of blocking in snd_pcm_plugin_flush. */
    spa_pcm_sink.handle = &media_device;
    spa_pcm_sink.paramsState = SPA_PCM_PARAMS_READY;
    spa_pcm_sink.expandedParams = 1;
    spa_pcm_sink.detached = 0;
    spa_pcm_sink.closeFlushSuppressed = 0;
    assert(spa_media_route_stock_begin_type(&spa_pcm_sink.route, &request_object,
                                            SPA_DIO_AUDIO_TYPE_SPEECH) == 1);
    flushesBefore = native_flushes;
    drainsBefore = native_drains;
    assert(snd_pcm_plugin_flush(&media_device, SND_PCM_CHANNEL_PLAYBACK) == 0);
    assert(native_drains == drainsBefore + 1);
    assert(native_flushes == flushesBefore);
    assert(!spa_pcm_sink.closeFlushSuppressed);

    /* Detached sink queued media also fast-discards before AudioStreamPrepare / close. */
    spa_pcm_sink.detached = 1;
    spa_pcm_sink.detachedNeedsPrepare = 0;
    drainsBefore = native_drains;
    spa_pcm_sink_discard_detached_on_non_ent(SPA_DIO_AUDIO_TYPE_SPEECH);
    assert(native_drains == drainsBefore + 1);
    assert(spa_pcm_sink.detachedNeedsPrepare == 1);

    drainsBefore = native_drains;
    closesBefore = native_closes;
    spa_pcm_sink_close_detached("speech preempt");
    assert(native_drains == drainsBefore + 1);
    assert(native_closes == closesBefore + 1);
    assert(spa_pcm_sink.handle == NULL);

    /* Normal media stream (!non_ent, !buffered) retains blocking flush semantics. */
    assert(spa_media_route_stock_end(&spa_pcm_sink.route, &request_object, 0));
    spa_pcm_sink.route.reacquire_after_ns = 0;
    assert(spa_media_route_stock_begin_type(&spa_pcm_sink.route, &request_object,
                                            SPA_DIO_AUDIO_TYPE_MEDIA) == 1);
    spa_pcm_sink.handle = &media_device;
    spa_pcm_sink.paramsState = SPA_PCM_PARAMS_READY;
    spa_pcm_sink.expandedParams = 1;
    spa_pcm_sink.detached = 0;
    flushesBefore = native_flushes;
    drainsBefore = native_drains;
    assert(snd_pcm_plugin_flush(&media_device, SND_PCM_CHANNEL_PLAYBACK) == 0);
    assert(native_flushes == flushesBefore + 1);
    assert(native_drains == drainsBefore);

    /* AudioStreamStop(media, drain=0) fast-discards QSA when 103 is not taking over;
     * explicit drain=1 retains blocking flush semantics. */
    {
        uint8_t mockMediaStream[128];
        int32_t sType = 100, aType = SPA_DIO_AUDIO_TYPE_MEDIA;
        memset(mockMediaStream, 0, sizeof(mockMediaStream));
        memcpy(mockMediaStream + 0x6c, &sType, sizeof(sType));
        memcpy(mockMediaStream + 0x70, &aType, sizeof(aType));

        flushesBefore = native_flushes;
        drainsBefore = native_drains;
        AudioStreamStop(mockMediaStream, 0);
        assert(native_drains == drainsBefore + 1);
        assert(native_flushes == flushesBefore);
        assert(spa_pcm_sink.stockMediaStopDiscardDepth == 0);

        flushesBefore = native_flushes;
        drainsBefore = native_drains;
        AudioStreamStop(mockMediaStream, 1);
        assert(native_flushes == flushesBefore + 1);
        assert(native_drains == drainsBefore);
        assert(spa_pcm_sink.stockMediaStopDiscardDepth == 0);
    }

    assert(spa_media_route_stock_end(&spa_pcm_sink.route, &request_object, 0));
    spa_pcm_sink.route.reacquire_after_ns = 0;
    spa_pcm_sink.handle = NULL;
    spa_pcm_sink.expandedParams = 0;
    spa_pcm_sink.paramsState = SPA_PCM_PARAMS_UNKNOWN;

    /* 2. mic2_dio capture lifecycle: open -> params -> zero/non-zero read -> close. */
    assert(snd_pcm_open_name(&opened, "mic2_dio", SND_PCM_OPEN_CAPTURE) == 0);
    assert(opened == &mic_device && spa_pcm_sink.mic2Handle == &mic_device);
    memset(&capParams, 0, sizeof(capParams));
    capParams.channel = SND_PCM_CHANNEL_CAPTURE;
    capParams.mode = SND_PCM_MODE_BLOCK;
    capParams.format.format = SND_PCM_SFMT_S16_LE;
    capParams.format.rate = 24000;
    capParams.format.voices = 1;
    capParams.buf.block.frags_min = 1;
    capParams.buf.block.frags_max = 4;
    assert(snd_pcm_plugin_params(&mic_device, &capParams) == 0);
    assert(spa_pcm_sink.mic2Handle == &mic_device);

    mic_next_sample = 0;
    errno = 0;
    assert(snd_pcm_plugin_read(&mic_device, micBuf, sizeof(micBuf)) == (ssize_t)sizeof(micBuf));
    assert(errno == ENOENT);
    assert(spa_pcm_sink.mic2Reads == 1 && spa_pcm_sink.mic2ZeroReads == 1);
    assert(spa_pcm_sink.mic2FirstReadLogged == 1 && spa_pcm_sink.mic2FirstNonZeroLogged == 0);

    mic_next_sample = 420;
    assert(snd_pcm_plugin_read(&mic_device, micBuf, sizeof(micBuf)) == (ssize_t)sizeof(micBuf));
    assert(spa_pcm_sink.mic2Reads == 2 && spa_pcm_sink.mic2ZeroReads == 1);
    assert(spa_pcm_sink.mic2FirstNonZeroLogged == 1);

    /* Untracked capture handle passes straight through without affecting mic2 stats. */
    assert(snd_pcm_plugin_read(&phone_device, micBuf, sizeof(micBuf)) == (ssize_t)sizeof(micBuf));
    assert(spa_pcm_sink.mic2Reads == 2);

    assert(snd_pcm_close(&mic_device) == 0);
    assert(spa_pcm_sink.mic2Handle == NULL);
    puts("audio_interposer_test: non-ent fast drain and mic2_dio capture lifecycle PASS");
}

struct sync_fmt_dict {
    int magic;
    int has_type;
    int64_t type;
    int has_in_lat;
    int64_t in_lat;
    int has_out_lat;
    int64_t out_lat;
    char audio_type[32];
    int64_t out_formats;
    void *ext;
};

struct sync_fmt_array {
    int magic;
    void *items[8];
    long count;
};

static struct sync_fmt_dict sync_entry_100, sync_entry_101,
    sync_lat_wild, sync_lat_tel, sync_lat_speech, sync_extra_dicts[8];
static struct sync_fmt_array sync_root_arr, sync_lat_arr, sync_extra_arrs[2];
static int sync_next_dict, sync_next_arr;
static int64_t sync_cf_num_vals[8];
static int sync_cf_num_idx;

static void *sync_native_copy_property(void *server, int sessionID,
                                       const void *property,
                                       const void *qualifier, int32_t *outErr)
{
    (void)server;
    (void)sessionID;
    (void)qualifier;
    if (outErr) *outErr = 0;
    if (property && !strcmp((const char *)property, "audioFormats"))
        return &sync_root_arr;
    if (property && !strcmp((const char *)property, "audioLatencies"))
        return &sync_lat_arr;
    return NULL;
}

static void *sync_cf_num_i64(int64_t val)
{
    int idx = sync_cf_num_idx++ % 8;
    sync_cf_num_vals[idx] = val;
    return &sync_cf_num_vals[idx];
}

static void *sync_dict_m(void *alloc, int cap, const void *kcb, const void *vcb)
{
    (void)alloc;
    (void)cap;
    (void)kcb;
    (void)vcb;
    struct sync_fmt_dict *d = &sync_extra_dicts[sync_next_dict++ % 8];
    memset(d, 0, sizeof(*d));
    d->magic = 0x5159D1C7;
    return d;
}

static void *sync_arr_m(void *alloc, int cap, const void *cb)
{
    (void)alloc;
    (void)cap;
    (void)cb;
    struct sync_fmt_array *a = &sync_extra_arrs[sync_next_arr++ % 2];
    memset(a, 0, sizeof(*a));
    a->magic = 0x5159A88A;
    return a;
}

static void sync_arr_app(void *arr, const void *val)
{
    struct sync_fmt_array *a = (struct sync_fmt_array *)arr;
    assert(a && a->magic == 0x5159A88A && a->count < 8);
    a->items[a->count++] = (void *)val;
}

static int sync_arr_count(const void *arr)
{
    const struct sync_fmt_array *a = (const struct sync_fmt_array *)arr;
    return (a && a->magic == 0x5159A88A) ? (int)a->count : 0;
}

static void *sync_arr_idx(const void *arr, int idx)
{
    const struct sync_fmt_array *a = (const struct sync_fmt_array *)arr;
    return (a && a->magic == 0x5159A88A && idx >= 0 && idx < a->count)
        ? a->items[idx]
        : NULL;
}

static void *sync_dict_get(const void *dict, const void *key)
{
    const struct sync_fmt_dict *d = (const struct sync_fmt_dict *)dict;
    const char *k = (const char *)key;
    if (!d || d->magic != 0x5159D1C7 || !k) return NULL;
    if (!strcmp(k, "type") && d->has_type) return (void *)&d->type;
    if (!strcmp(k, "inputLatencyMicros") && d->has_in_lat) return (void *)&d->in_lat;
    if (!strcmp(k, "outputLatencyMicros") && d->has_out_lat) return (void *)&d->out_lat;
    if (!strcmp(k, "audioOutputFormatsExtended")) return d->ext;
    return NULL;
}

static int64_t sync_dict_geti(const void *dict, const void *key, int32_t *outErr)
{
    const struct sync_fmt_dict *d = (const struct sync_fmt_dict *)dict;
    const char *k = (const char *)key;
    if (outErr) *outErr = 0;
    if (!d || d->magic != 0x5159D1C7 || !k) {
        if (outErr) *outErr = kParamErr;
        return 0;
    }
    if (!strcmp(k, "type") && d->has_type) return d->type;
    if (!strcmp(k, "inputLatencyMicros") && d->has_in_lat) return d->in_lat;
    if (!strcmp(k, "outputLatencyMicros") && d->has_out_lat) return d->out_lat;
    if (outErr) *outErr = kNotFoundErr;
    return 0;
}

static void sync_dict_set(void *dict, const void *key, const void *val)
{
    struct sync_fmt_dict *d = (struct sync_fmt_dict *)dict;
    const char *k = (const char *)key;
    assert(d && d->magic == 0x5159D1C7 && k);
    if (!strcmp(k, "audioOutputFormatsExtended")) d->ext = (void *)val;
}

static int sync_dict_seti(void *dict, const void *key, int64_t val)
{
    struct sync_fmt_dict *d = (struct sync_fmt_dict *)dict;
    const char *k = (const char *)key;
    assert(d && d->magic == 0x5159D1C7 && k);
    if (!strcmp(k, "type")) { d->has_type = 1; d->type = val; }
    else if (!strcmp(k, "inputLatencyMicros")) { d->has_in_lat = 1; d->in_lat = val; }
    else if (!strcmp(k, "outputLatencyMicros")) { d->has_out_lat = 1; d->out_lat = val; }
    else if (!strcmp(k, "audioOutputFormats")) { d->out_formats = val; }
    return 0;
}

static int sync_dict_setc(void *dict, const void *key, const char *str, size_t len)
{
    struct sync_fmt_dict *d = (struct sync_fmt_dict *)dict;
    const char *k = (const char *)key;
    assert(len == SIZE_MAX);
    if (!d || d->magic != 0x5159D1C7 || !k || !str) return kParamErr;
    if (!strcmp(k, "audioType")) snprintf(d->audio_type, sizeof(d->audio_type), "%s", str);
    return 0;
}

static void real_sync_and_latency_tests(void)
{
    const char *name = NULL;
    int64_t extraMs, ringMs, totalMs;
    static int32_t pcmOut[7680 * 6];
    uint32_t cap = spa103_ring_frames();
    uint32_t rtp0 = 0xFFFFFF00u;
    spa103_transport_time_t baseAnchor = {0}, snap = {0};
    int isLive = 0;
    int drainsBefore, preparesBefore;
    size_t i;

    cf_dictm_t prev_dictm = cfa_dictm;
    cf_arrm_t prev_arrm = cfa_arrm;
    cf_arrapp_t prev_arrapp = cfa_arrapp;
    cf_arrcount_t prev_arrcount = cfa_arrcount;
    cf_arridx_t prev_arridx = cfa_arridx;
    cf_dictget_t prev_dictget = cfa_dictget;
    cf_dictgeti_t prev_dictgeti = cfa_dictgeti;
    cf_dictset_t prev_dictset = cfa_dictset;
    cf_dictseti_t prev_dictseti = cfa_dictseti;
    cf_dictsetc_t prev_dictsetc = cfa_dictsetc;

    /* 1. Honest wired SETUP arrivalToRenderLatencyMs + fallback env switch. */
    assert(!unsetenv("AUDIO_REPORT_EXTRA_LATENCY_ONLY"));
    spa103_render.stereoUpmix.config.backend = SPA_STEREO_UPMIX_SCENE;
    spa103_render.stereoUpmix.config.scene_lookahead = 0;
    extraMs = spa103_upmix_extra_latency_ms(&name);
    ringMs = (int64_t)(((uint64_t)spa103_high_frames() * UINT64_C(1000) + SPA_SR / 2u) / SPA_SR);
    assert(ringMs == 250);
    totalMs = spa103_total_arrival_to_render_latency_ms(&name);
    assert(totalMs == extraMs + ringMs + 180);

    spa103_render.stereoUpmix.config.backend = SPA_STEREO_UPMIX_OFF;
    assert(spa103_upmix_extra_latency_ms(&name) == 0);
    assert(spa103_total_arrival_to_render_latency_ms(&name) == ringMs + 180);

    assert(!setenv("AUDIO_REPORT_EXTRA_LATENCY_ONLY", "1", 1));
    assert(spa103_total_arrival_to_render_latency_ms(&name) == 0);
    spa103_render.stereoUpmix.config.backend = SPA_STEREO_UPMIX_SCENE;
    assert(spa103_total_arrival_to_render_latency_ms(&name) == extraMs);
    assert(!unsetenv("AUDIO_REPORT_EXTRA_LATENCY_ONLY"));

    /* 2. Live QSA commit -> live GETANCHOR / futureFirstAvailable (32-bit RTP wrap + 44.1k scale). */
    spa103_render.ring = calloc(cap * 6u, sizeof(int32_t));
    spa103_render.ringSequence = calloc(cap, sizeof(uint32_t));
    spa103_render.ringRTP = calloc(cap, sizeof(uint32_t));
    assert(spa103_render.ring && spa103_render.ringSequence && spa103_render.ringRTP);
    spa103_render.generation = 7u;
    spa103_render.state = SPA_103_RENDER_RUNNING;
    spa103_render.outputChannels = 6u;
    spa103_render.head = 0;
    spa103_render.reservedReadFrames = 0;
    spa103_render.fill = 8680u;
    spa103_render.framesIn = 8680u;
    spa103_render.framesOut = 0;
    spa103_render.haveCommittedRTP = 0;
    spa103_render.currentPacketRTP = 0;
    spa103_render.inPacketOffset = 0;
    spa103_render.lastCommittedRTP = 0;
    spa103_render.lastCommitNs = 0;
    spa103_render.qsaDrained = 1;
    spa103_render.primed = 1;
    spa103_render.primeTargetFrames = 0;
    spa_apap_lifecycle_init(&spa103_render.lifecycle, 256u * 1024u);
    spa_apap_lifecycle_set_rate(&spa103_render.lifecycle, 1);

    for (i = 0; i < 8680u; i++) {
        spa103_render.ringRTP[i] = (uint32_t)(rtp0 + (uint32_t)i);
        spa103_render.ringSequence[i] = 100u;
    }
    assert(spa_buffered_pcm_peek(pcmOut, 7680u, 6u) == 7680u);
    assert(spa_buffered_pcm_commit(7680u, 6u) == 7680u);
    assert(spa103_render.haveCommittedRTP == 1);
    assert(spa103_render.lastCommittedRTP == (uint32_t)(rtp0 + 7680u));
    assert(spa103_render.qsaDrained == 0);
    assert(spa103_render.framesOut == 7680u);
    assert(spa103_render.fill == 1000u);
    assert(spa103_render.ringRTP[spa103_render.head] == (uint32_t)(rtp0 + 7680u));

    /* Pin lastCommitNs in the future so dtNs == 0 (deterministic QSA queue = 6144 frames). */
    spa103_render.lastCommitNs = UINT64_MAX;
    baseAnchor.valid = 1;
    baseAnchor.rtpTime = (int64_t)(uint32_t)rtp0;
    baseAnchor.mediaTimeValue = 1000;
    baseAnchor.mediaTimeScale = 44100;

    assert(spa103_live_anchor_snapshot(7u, &baseAnchor, 0, &snap, &isLive) == 1);
    assert(isLive == 1 && snap.valid == 1);
    assert(snap.rtpTime == (int64_t)(uint32_t)(rtp0 + 1536u));
    assert(snap.mediaTimeValue == 2411 && snap.mediaTimeScale == 44100);

    assert(spa103_live_anchor_snapshot(7u, &baseAnchor, 1, &snap, &isLive) == 1);
    assert(isLive == 1 && snap.valid == 1);
    assert(snap.rtpTime == (int64_t)(uint32_t)(rtp0 + 7680u));
    assert(snap.mediaTimeValue == 8056 && snap.mediaTimeScale == 44100);

    /* 3. Instant Pause: drains QSA, keeps ring intact, re-arms reprime, skips drain on nonmedia. */
    spa_pcm_sink.handle = &media_device;
    spa_pcm_sink.paramsState = SPA_PCM_PARAMS_READY;
    spa_pcm_sink.expandedParams = 1;
    spa_pcm_sink.detached = 0;
    assert(spa_media_route_stock_begin_type(&spa_pcm_sink.route, &request_object,
                                            SPA_DIO_AUDIO_TYPE_MEDIA) == 1);
    assert(spa103_set_rate_anchor_lead_ms(7u) == 180u); /* already primed */
    drainsBefore = native_drains;
    preparesBefore = native_prepares;
    assert(spa103_render_set_rate(7u, 0) == 1);
    assert(native_drains == drainsBefore + 1);
    assert(native_prepares == preparesBefore + 1);
    assert(spa103_render.qsaDrained == 1);
    assert(spa103_render.fill == 1000u);
    assert(spa103_render.primed == 0);
    assert(spa103_render.primeTargetFrames == spa103_reprime_frames());
    assert(spa103_set_rate_anchor_lead_ms(7u) == 319u); /* reprime need + QSA/CSD */
    spa103_render.fill = 0;
    spa103_render.primeTargetFrames = 0;
    assert(spa103_set_rate_anchor_lead_ms(7u) == 580u); /* cold prime + QSA/CSD */
    spa103_render.fill = 1000u;
    assert(!setenv("AUDIO_REPORT_EXTRA_LATENCY_ONLY", "1", 1));
    assert(spa103_set_rate_anchor_lead_ms(7u) == SPA_103_ANCHOR_LEAD_MS);
    assert(spa_audio_reported_output_latency_us() == 0);
    assert(spa_audio_realtime_output_latency_ms(48000u, 2u) == 0u);
    assert(spa_audio_realtime_output_latency_ms(44100u, 2u) == 0u);
    assert(!unsetenv("AUDIO_REPORT_EXTRA_LATENCY_ONLY"));
    assert(spa_audio_reported_output_latency_us() == 180000);

    /* After QSA drain, live GETANCHOR reports exact drained stop point (lastCommitted). */
    assert(spa103_live_anchor_snapshot(7u, &baseAnchor, 0, &snap, &isLive) == 1);
    assert(snap.rtpTime == (int64_t)(uint32_t)(rtp0 + 7680u));
    assert(snap.mediaTimeValue == 8056);

    assert(spa103_render_set_rate(7u, 1) == 1);
    /* Resuming before a new QSA commit keeps qsaDrained=1 so live GETANCHOR
     * does not subtract phantom DMA occupancy from lastCommittedRTP. */
    assert(spa103_render.qsaDrained == 1);
    assert(spa103_live_anchor_snapshot(7u, &baseAnchor, 0, &snap, &isLive) == 1);
    assert(snap.rtpTime == (int64_t)(uint32_t)(rtp0 + 7680u));
    assert(spa_media_route_stock_end(&spa_pcm_sink.route, &request_object, 0));
    spa_pcm_sink.route.reacquire_after_ns = 0;
    assert(spa_media_route_stock_begin_type(&spa_pcm_sink.route, &request_object,
                                            SPA_DIO_AUDIO_TYPE_SPEECH) == 1);
    drainsBefore = native_drains;
    preparesBefore = native_prepares;
    assert(spa103_render_set_rate(7u, 0) == 1);
    assert(native_drains == drainsBefore);
    assert(native_prepares == preparesBefore);
    assert(spa103_render.qsaDrained == 1);
    assert(spa_media_route_stock_end(&spa_pcm_sink.route, &request_object, 0));
    spa_pcm_sink.route.reacquire_after_ns = 0;
    spa_pcm_sink.handle = NULL;
    spa_pcm_sink.expandedParams = 0;
    spa_pcm_sink.paramsState = SPA_PCM_PARAMS_UNKNOWN;

    spa_apap_lifecycle_dispose(&spa103_render.lifecycle);
    free(spa103_render.ring); spa103_render.ring = NULL;
    free(spa103_render.ringSequence); spa103_render.ringSequence = NULL;
    free(spa103_render.ringRTP); spa103_render.ringRTP = NULL;
    spa103_render.generation = 0;
    spa103_render.state = 0;

    /* 4. /info audioFormats stays clean; /info audioLatencies aligns media100/default/103. */
    {
        int savedRealtimePCM = spa_audio_config_value.realtimePCM;
        int savedRtUpmix = spa_audio_config_value.realtimeUpmix;
        int savedAtmos = spa_audio_config_value.atmos;
        int savedAtmosMode = spa_audio_config_value.atmosMode;
        enum spa_stereo_upmix_backend savedBackend = spa_audio_config_value.stereoUpmixBackend;
        spa_audio_config_value.realtimePCM = 0;
        assert(spa_audio_reported_output_latency_us() == 80000);
        assert(spa_audio_realtime_output_latency_ms(48000u, 2u) == 80u);
        assert(spa_audio_realtime_output_latency_ms(44100u, 2u) == 80u);
        spa_audio_config_value.realtimePCM = 1;
        assert(spa_audio_reported_output_latency_us() == 180000);
        spa_audio_config_value.realtimeUpmix = 1;
        spa_audio_config_value.stereoUpmixBackend = SPA_STEREO_UPMIX_SCENE;
        assert(spa_audio_realtime_output_latency_ms(48000u, 2u) == 201u);
        assert(spa_audio_realtime_output_latency_ms(48000u, 1u) == 180u);
        assert(spa_audio_realtime_output_latency_ms(44100u, 2u) == 80u);
        spa_audio_config_value.atmos = 1;
        spa_audio_config_value.atmosMode = SPA_ATMOS_PASSTHROUGH;
        assert(!setenv("AUDIO_SCENE_LOOKAHEAD", "2", 1));
        assert(spa_audio_realtime_output_latency_ms(48000u, 2u) == 201u);
        assert(!unsetenv("AUDIO_SCENE_LOOKAHEAD"));
        spa_audio_config_value.realtimeUpmix = 0;
        assert(spa_audio_realtime_output_latency_ms(48000u, 2u) == 180u);
        spa_audio_config_value.realtimeUpmix = 1;
        spa_audio_config_value.stereoUpmixBackend = SPA_STEREO_UPMIX_OFF;
        assert(spa_audio_realtime_output_latency_ms(48000u, 2u) == 180u);
        spa_audio_config_value.atmos = savedAtmos;
        spa_audio_config_value.atmosMode = savedAtmosMode;
        spa_audio_config_value.realtimeUpmix = savedRtUpmix;
        spa_audio_config_value.stereoUpmixBackend = savedBackend;
        spa_audio_config_value.realtimePCM = savedRealtimePCM;
    }

    cfa_ready = 1;
    cfa_dictm = sync_dict_m; cfa_arrm = sync_arr_m; cfa_arrapp = sync_arr_app;
    cfa_arrcount = sync_arr_count; cfa_arridx = sync_arr_idx;
    cfa_dictget = sync_dict_get; cfa_dictgeti = sync_dict_geti;
    cfa_dictset = sync_dict_set; cfa_dictseti = sync_dict_seti; cfa_dictsetc = sync_dict_setc;

    memset(&sync_entry_100, 0, sizeof(sync_entry_100));
    sync_entry_100.magic = 0x5159D1C7; sync_entry_100.has_type = 1; sync_entry_100.type = 100;
    memset(&sync_entry_101, 0, sizeof(sync_entry_101));
    sync_entry_101.magic = 0x5159D1C7; sync_entry_101.has_type = 1; sync_entry_101.type = 101;
    memset(&sync_root_arr, 0, sizeof(sync_root_arr));
    sync_root_arr.magic = 0x5159A88A;
    sync_root_arr.items[0] = &sync_entry_100;
    sync_root_arr.items[1] = &sync_entry_101;
    sync_root_arr.count = 2;

    memset(&sync_lat_wild, 0, sizeof(sync_lat_wild));
    sync_lat_wild.magic = 0x5159D1C7; sync_lat_wild.has_in_lat = 1; sync_lat_wild.in_lat = 95000;
    sync_lat_wild.has_out_lat = 1; sync_lat_wild.out_lat = 80000;
    memset(&sync_lat_tel, 0, sizeof(sync_lat_tel));
    sync_lat_tel.magic = 0x5159D1C7; sync_lat_tel.has_type = 1; sync_lat_tel.type = 100;
    snprintf(sync_lat_tel.audio_type, sizeof(sync_lat_tel.audio_type), "telephony");
    sync_lat_tel.has_in_lat = 1; sync_lat_tel.in_lat = 85000;
    sync_lat_tel.has_out_lat = 1; sync_lat_tel.out_lat = 80000;
    memset(&sync_lat_speech, 0, sizeof(sync_lat_speech));
    sync_lat_speech.magic = 0x5159D1C7; sync_lat_speech.has_type = 1; sync_lat_speech.type = 100;
    snprintf(sync_lat_speech.audio_type, sizeof(sync_lat_speech.audio_type), "speechRecognition");
    sync_lat_speech.has_in_lat = 1; sync_lat_speech.in_lat = 85000;
    sync_lat_speech.has_out_lat = 1; sync_lat_speech.out_lat = 80000;
    memset(&sync_lat_arr, 0, sizeof(sync_lat_arr));
    sync_lat_arr.magic = 0x5159A88A;
    sync_lat_arr.items[0] = &sync_lat_wild;
    sync_lat_arr.items[1] = &sync_lat_tel;
    sync_lat_arr.items[2] = &sync_lat_speech;
    sync_lat_arr.count = 3;
    sync_next_dict = sync_next_arr = 0;

    assert(AirPlayReceiverServerPlatformCopyProperty(NULL, 0, "audioFormats", NULL, NULL) == &sync_root_arr);
    assert(sync_entry_100.has_out_lat == 0);
    assert(sync_entry_101.has_out_lat == 0);
    assert(sync_root_arr.count == 3);
    {
        struct sync_fmt_dict *entry103 = (struct sync_fmt_dict *)sync_root_arr.items[2];
        assert(entry103 && entry103->has_type && entry103->type == 103);
        assert(!strcmp(entry103->audio_type, "media"));
        assert(entry103->has_in_lat == 0 && entry103->has_out_lat == 0);
    }

    assert(AirPlayReceiverServerPlatformCopyProperty(NULL, 0, "audioLatencies", NULL, NULL) == &sync_lat_arr);
    assert(sync_lat_arr.count == 6);
    assert(sync_lat_wild.out_lat == 80000 && sync_lat_tel.out_lat == 80000 && sync_lat_speech.out_lat == 80000);
    {
        struct sync_fmt_dict *m100 = (struct sync_fmt_dict *)sync_lat_arr.items[3];
        struct sync_fmt_dict *d100 = (struct sync_fmt_dict *)sync_lat_arr.items[4];
        struct sync_fmt_dict *m103 = (struct sync_fmt_dict *)sync_lat_arr.items[5];
        assert(m100 && m100->type == 100 && !strcmp(m100->audio_type, "media") &&
               m100->in_lat == 95000 && m100->out_lat == 180000);
        assert(d100 && d100->type == 100 && !strcmp(d100->audio_type, "default") &&
               d100->in_lat == 95000 && d100->out_lat == 180000);
        assert(m103 && m103->type == 103 && !strcmp(m103->audio_type, "media") &&
               m103->in_lat == 95000 && m103->out_lat == 180000);
    }

    assert(!setenv("AUDIO_REPORT_EXTRA_LATENCY_ONLY", "1", 1));
    sync_root_arr.count = 2;
    sync_lat_arr.count = 3;
    sync_next_dict = sync_next_arr = 0;
    assert(AirPlayReceiverServerPlatformCopyProperty(NULL, 0, "audioFormats", NULL, NULL) == &sync_root_arr);
    assert(sync_entry_100.has_out_lat == 0);
    assert(sync_root_arr.count == 3);
    assert(AirPlayReceiverServerPlatformCopyProperty(NULL, 0, "audioLatencies", NULL, NULL) == &sync_lat_arr);
    assert(sync_lat_arr.count == 3);
    assert(!unsetenv("AUDIO_REPORT_EXTRA_LATENCY_ONLY"));

    cfa_dictm = prev_dictm; cfa_arrm = prev_arrm; cfa_arrapp = prev_arrapp;
    cfa_arrcount = prev_arrcount; cfa_arridx = prev_arridx;
    cfa_dictget = prev_dictget; cfa_dictgeti = prev_dictgeti;
    cfa_dictset = prev_dictset; cfa_dictseti = prev_dictseti; cfa_dictsetc = prev_dictsetc;
    puts("audio_interposer_test: live QSA anchor, instant pause, type 100/103 latencies PASS");
}

static void buffered_ramp_and_speech_recovery_tests(void)
{
    static int32_t period[SPA_PCM_SINK_PERIOD_FRAMES * 6u];
    const int32_t fullSample = 100000000;
    uint32_t cap = spa103_ring_frames();
    int speechStream = 0;
    size_t p, i;
    int32_t prevLast = 0;
    uint64_t t = UINT64_C(50000000000);

    spa103_render.ring = calloc(cap * 6u, sizeof(int32_t));
    spa103_render.ringSequence = calloc(cap, sizeof(uint32_t));
    spa103_render.ringRTP = calloc(cap, sizeof(uint32_t));
    assert(spa103_render.ring && spa103_render.ringSequence && spa103_render.ringRTP);
    for (i = 0; i < cap * 6u; i++)
        spa103_render.ring[i] = fullSample;
    spa103_render.generation = 11u;
    spa103_render.state = SPA_103_RENDER_RUNNING;
    spa103_render.outputChannels = 6u;
    spa103_render.head = 0;
    spa103_render.fill = 12u * SPA_PCM_SINK_PERIOD_FRAMES;
    spa103_render.reservedReadFrames = 0;
    spa103_render.primed = 1;
    spa103_render.primeTargetFrames = 0;
    spa103_render.rampFrames = 0;
    spa103_render.rampPos = 0;
    spa_apap_lifecycle_init(&spa103_render.lifecycle, 256u * 1024u);
    spa_apap_lifecycle_set_rate(&spa103_render.lifecycle, 0);

    /* Pausing->playing re-arms synchronized 160 ms fade-in without dropping PCM. */
    assert(spa103_render_set_rate(11u, 1) == 1);
    assert(spa103_render.rampFrames == SPA_103_RESUME_RAMP_FRAMES);
    assert(spa103_render.rampPos == 0);
    assert(spa103_render.fill == 12u * SPA_PCM_SINK_PERIOD_FRAMES);

    /* Uncommitted retry (accepted=0) does not advance rampPos. */
    assert(spa_buffered_pcm_peek(period, SPA_PCM_SINK_PERIOD_FRAMES, 6u) ==
           SPA_PCM_SINK_PERIOD_FRAMES);
    assert(period[0] >= 0 && period[0] < 100);
    assert(spa_buffered_pcm_commit(0u, 6u) == 0u);
    assert(spa103_render.rampPos == 0u);

    /* Full 10-period swell ramps monotonically, then period 11 passes bit-exact. */
    for (p = 0; p < 10u; p++) {
        int32_t first, last;
        assert(spa_buffered_pcm_peek(period, SPA_PCM_SINK_PERIOD_FRAMES, 6u) ==
               SPA_PCM_SINK_PERIOD_FRAMES);
        first = period[0];
        last = period[(SPA_PCM_SINK_PERIOD_FRAMES - 1u) * 6u];
        assert(first >= prevLast && last > first);
        prevLast = last;
        assert(spa_buffered_pcm_commit(SPA_PCM_SINK_PERIOD_FRAMES, 6u) ==
               SPA_PCM_SINK_PERIOD_FRAMES);
    }
    assert(prevLast == fullSample);
    assert(spa103_render.rampFrames == 0u && spa103_render.rampPos == 0u);

    assert(spa_buffered_pcm_peek(period, SPA_PCM_SINK_PERIOD_FRAMES, 6u) ==
           SPA_PCM_SINK_PERIOD_FRAMES);
    for (i = 0; i < SPA_PCM_SINK_PERIOD_FRAMES * 6u; i++)
        assert(period[i] == fullSample);
    assert(spa_buffered_pcm_commit(SPA_PCM_SINK_PERIOD_FRAMES, 6u) ==
           SPA_PCM_SINK_PERIOD_FRAMES);

    /* Stuck stock speech stream (type=4) preempted cleanly past grace and re-arms ramp. */
    memset(&spa_pcm_sink.route, 0, sizeof(spa_pcm_sink.route));
    assert(spa_media_route_stock_begin_type(&spa_pcm_sink.route, &speechStream, 4) == 1);
    spa_pcm_sink_check_speech_preempt(SPA_PCM_SINK_PERIOD_FRAMES, t);
    assert(spa_media_route_blocked(&spa_pcm_sink.route));
    spa_pcm_sink_check_speech_preempt(SPA_PCM_SINK_PERIOD_FRAMES,
                                      t + SPA_MEDIA_ROUTE_SPEECH_GRACE_NS);
    assert(!spa_media_route_blocked(&spa_pcm_sink.route));
    assert(spa103_render.rampFrames == SPA_103_RESUME_RAMP_FRAMES);
    assert(spa_media_route_stock_end(&spa_pcm_sink.route, &speechStream, t));

    spa_apap_lifecycle_dispose(&spa103_render.lifecycle);
    free(spa103_render.ring); spa103_render.ring = NULL;
    free(spa103_render.ringSequence); spa103_render.ringSequence = NULL;
    free(spa103_render.ringRTP); spa103_render.ringRTP = NULL;
    spa103_render.generation = 0;
    spa103_render.state = 0;
    spa103_render.rampFrames = 0;
    spa103_render.rampPos = 0;
    puts("audio_interposer_test: buffered resume ramp-in and speech recovery PASS");
}

/* ---- HMI audio-routing ACK sync tests (AudioStreamSetAudioAvailabilityACKCallback) ---- */
static spa_dio_audio_ack_callback_t mock_ack_cb;
static void *mock_ack_ctx;
static int mock_ack_timeout_ms;
static int mock_ack_fast_dsi_type;
static int mock_stock_ack_calls;
static int mock_stock_ack_last_timeout;
static void *mock_stock_ack_last_ctx;
static int mock_bus_live_flag;

static int mock_bus_is_live(void)
{
    return __atomic_load_n(&mock_bus_live_flag, __ATOMIC_ACQUIRE);
}

static int mock_stock_orig_ack(int timeoutMs, void *ctx)
{
    mock_stock_ack_calls++;
    mock_stock_ack_last_timeout = timeoutMs;
    mock_stock_ack_last_ctx = ctx;
    return 1;
}

static void native_audio_stream_set_ack_cb(void *stream, spa_dio_audio_ack_callback_t cb,
                                           int timeoutMs, void *ctx)
{
    (void)stream;
    mock_ack_cb = cb;
    mock_ack_timeout_ms = timeoutMs;
    mock_ack_ctx = ctx;
}

static int native_audio_stream_prepare(void *stream)
{
    (void)stream;
    if (mock_ack_fast_dsi_type > 0) {
        int fast = mock_ack_fast_dsi_type;
        mock_ack_fast_dsi_type = 0;
        spa_audio_on_hmi_ack(fast);
    }
    if (mock_ack_cb) {
        int ok = mock_ack_cb(mock_ack_timeout_ms, mock_ack_ctx);
        return ok == 1 ? 0 : -6722;
    }
    return 0;
}

struct delayed_ack_arg {
    int wrongDsiType;
    int wrongDelayMs;
    int matchDsiType;
    int matchDelayMs;
    int dropBusDelayMs;
};

static void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void *delayed_ack_thread(void *p)
{
    struct delayed_ack_arg *a = (struct delayed_ack_arg *)p;
    if (a->wrongDelayMs > 0) {
        sleep_ms(a->wrongDelayMs);
        spa_audio_on_hmi_ack(a->wrongDsiType);
    }
    if (a->dropBusDelayMs > 0) {
        sleep_ms(a->dropBusDelayMs);
        __atomic_store_n(&mock_bus_live_flag, 0, __ATOMIC_RELEASE);
        spa_audio_set_hmi_ack_ready_fn(mock_bus_is_live);
        return NULL;
    }
    if (a->matchDelayMs > 0) {
        sleep_ms(a->matchDelayMs);
        spa_audio_on_hmi_ack(a->matchDsiType);
    }
    return NULL;
}

static void init_mock_stream(uint8_t buf[128], int32_t audioType)
{
    int32_t sType = 100;
    memset(buf, 0, 128);
    memcpy(buf + 0x6c, &sType, sizeof(sType));
    memcpy(buf + 0x70, &audioType, sizeof(audioType));
}

static void hmi_ack_sync_tests(void)
{
    uint8_t speechStream[128], mediaStream[128], alertStream[128], telStream[128], defaultStream[128];
    uint8_t overflowStream[128];
    int fakeDioMgr = 42;
    pthread_t th;
    struct delayed_ack_arg arg;
    uint64_t t0, elapsedMs;
    int savedRealtime, savedBuffered;
    unsigned i;

    init_mock_stream(speechStream, SPA_DIO_AUDIO_TYPE_SPEECH);
    init_mock_stream(mediaStream, SPA_DIO_AUDIO_TYPE_MEDIA);
    init_mock_stream(alertStream, SPA_DIO_AUDIO_TYPE_ALERT);
    init_mock_stream(telStream, SPA_DIO_AUDIO_TYPE_TELEPHONY);
    init_mock_stream(defaultStream, 0); /* kAudioTypeDefault -> DSI MEDIA(2) */
    init_mock_stream(overflowStream, SPA_DIO_AUDIO_TYPE_SPEECH);

    __atomic_store_n(&mock_bus_live_flag, 1, __ATOMIC_RELEASE);
    spa_audio_set_hmi_ack_ready_fn(mock_bus_is_live);
    mock_stock_ack_calls = 0;
    mock_ack_fast_dsi_type = 0;

    /* 1. Stale cold_buffered MEDIA(DSI=2) and prior SPEECH(DSI=4) ACKs must NOT
     *    satisfy a new AudioStreamPrepare(SPEECH); wrong-type MEDIA(2) during wait
     *    must also be ignored until real SPEECH(4) arrives. */
    AudioStreamSetAudioAvailabilityACKCallback(
        speechStream, mock_stock_orig_ack, 500, &fakeDioMgr);
    spa_audio_on_hmi_ack(2); /* cold_buffered stale media ACK */
    spa_audio_on_hmi_ack(4); /* prior speech session ACK */

    memset(&arg, 0, sizeof(arg));
    arg.wrongDsiType = 2; arg.wrongDelayMs = 15;
    arg.matchDsiType = 4; arg.matchDelayMs = 40;
    assert(pthread_create(&th, NULL, delayed_ack_thread, &arg) == 0);
    t0 = spa_monotonic_ns();
    assert(AudioStreamPrepare(speechStream) == 0);
    elapsedMs = (spa_monotonic_ns() - t0) / UINT64_C(1000000);
    assert(pthread_join(th, NULL) == 0);
    assert(elapsedMs >= 45u);
    assert(mock_stock_ack_calls == 0);
    AudioStreamStop(speechStream, 0);

    /* 2. Exact AirPlay->DSI mapping: MEDIA(1)->DSI 2, ALERT(2)->DSI 1, TELEPHONY(3)->DSI 3,
     *    and kAudioTypeDefault(0)->DSI 2. */
    AudioStreamSetAudioAvailabilityACKCallback(
        mediaStream, mock_stock_orig_ack, 500, &fakeDioMgr);
    memset(&arg, 0, sizeof(arg));
    arg.wrongDsiType = 1; arg.wrongDelayMs = 10; /* DSI ALERT(1) must NOT satisfy MEDIA(2) */
    arg.matchDsiType = 2; arg.matchDelayMs = 25;
    assert(pthread_create(&th, NULL, delayed_ack_thread, &arg) == 0);
    t0 = spa_monotonic_ns();
    assert(AudioStreamPrepare(mediaStream) == 0);
    elapsedMs = (spa_monotonic_ns() - t0) / UINT64_C(1000000);
    assert(pthread_join(th, NULL) == 0);
    assert(elapsedMs >= 25u);
    AudioStreamStop(mediaStream, 0);

    AudioStreamSetAudioAvailabilityACKCallback(
        defaultStream, mock_stock_orig_ack, 500, &fakeDioMgr);
    memset(&arg, 0, sizeof(arg));
    arg.wrongDsiType = 4; arg.wrongDelayMs = 10;
    arg.matchDsiType = 2; arg.matchDelayMs = 25;
    assert(pthread_create(&th, NULL, delayed_ack_thread, &arg) == 0);
    t0 = spa_monotonic_ns();
    assert(AudioStreamPrepare(defaultStream) == 0);
    elapsedMs = (spa_monotonic_ns() - t0) / UINT64_C(1000000);
    assert(pthread_join(th, NULL) == 0);
    assert(elapsedMs >= 25u);
    assert(mock_stock_ack_calls == 0);
    AudioStreamStop(defaultStream, 0);

    AudioStreamSetAudioAvailabilityACKCallback(
        alertStream, mock_stock_orig_ack, 500, &fakeDioMgr);
    memset(&arg, 0, sizeof(arg));
    arg.wrongDsiType = 2; arg.wrongDelayMs = 10; /* DSI MEDIA(2) must NOT satisfy ALERT(1) */
    arg.matchDsiType = 1; arg.matchDelayMs = 25;
    assert(pthread_create(&th, NULL, delayed_ack_thread, &arg) == 0);
    t0 = spa_monotonic_ns();
    assert(AudioStreamPrepare(alertStream) == 0);
    elapsedMs = (spa_monotonic_ns() - t0) / UINT64_C(1000000);
    assert(pthread_join(th, NULL) == 0);
    assert(elapsedMs >= 25u);
    AudioStreamStop(alertStream, 0);

    AudioStreamSetAudioAvailabilityACKCallback(
        telStream, mock_stock_orig_ack, 500, &fakeDioMgr);
    memset(&arg, 0, sizeof(arg));
    arg.matchDsiType = 3; arg.matchDelayMs = 20;
    assert(pthread_create(&th, NULL, delayed_ack_thread, &arg) == 0);
    assert(AudioStreamPrepare(telStream) == 0);
    assert(pthread_join(th, NULL) == 0);
    AudioStreamStop(telStream, 0);

    /* 3. Fast ACK arriving between AudioStreamPrepare entry and ackCallback entry
     *    succeeds immediately AND does not poison the following prepare. */
    mock_ack_fast_dsi_type = 4;
    AudioStreamSetAudioAvailabilityACKCallback(
        speechStream, mock_stock_orig_ack, 50, &fakeDioMgr);
    assert(AudioStreamPrepare(speechStream) == 0);
    AudioStreamStop(speechStream, 0);

    /* 4. Missing ACK times out cleanly (-6722), proving prior fast ACK did NOT stick. */
    t0 = spa_monotonic_ns();
    assert(AudioStreamPrepare(speechStream) == -6722);
    elapsedMs = (spa_monotonic_ns() - t0) / UINT64_C(1000000);
    assert(elapsedMs >= 35u);
    assert(mock_stock_ack_calls == 0);

    /* 5. Non-B&O / spatial-off units (realtimePCM=0, buffered=0) must STILL get
     *    bus ACK synchronization instead of silently bypassing Fix #3. */
    savedRealtime = spa_audio_config_value.realtimePCM;
    savedBuffered = spa_audio_config_value.buffered;
    spa_audio_config_value.realtimePCM = 0;
    spa_audio_config_value.buffered = 0;
    AudioStreamSetAudioAvailabilityACKCallback(
        speechStream, mock_stock_orig_ack, 500, &fakeDioMgr);
    memset(&arg, 0, sizeof(arg));
    arg.matchDsiType = 4; arg.matchDelayMs = 25;
    assert(pthread_create(&th, NULL, delayed_ack_thread, &arg) == 0);
    t0 = spa_monotonic_ns();
    assert(AudioStreamPrepare(speechStream) == 0);
    elapsedMs = (spa_monotonic_ns() - t0) / UINT64_C(1000000);
    assert(pthread_join(th, NULL) == 0);
    assert(elapsedMs >= 20u);
    assert(mock_stock_ack_calls == 0);
    spa_audio_config_value.realtimePCM = savedRealtime;
    spa_audio_config_value.buffered = savedBuffered;

    /* 6. Bus offline falls back directly to stock origCb with original (timeoutMs, ctx). */
    __atomic_store_n(&mock_bus_live_flag, 0, __ATOMIC_RELEASE);
    AudioStreamSetAudioAvailabilityACKCallback(
        speechStream, mock_stock_orig_ack, 777, &fakeDioMgr);
    assert(AudioStreamPrepare(speechStream) == 0);
    assert(mock_stock_ack_calls == 1);
    assert(mock_stock_ack_last_timeout == 777);
    assert(mock_stock_ack_last_ctx == &fakeDioMgr);
    AudioStreamStop(speechStream, 0);

    /* 7. Bus disconnect mid-wait falls back cleanly to stock origCb instead of timing out. */
    __atomic_store_n(&mock_bus_live_flag, 1, __ATOMIC_RELEASE);
    AudioStreamSetAudioAvailabilityACKCallback(
        speechStream, mock_stock_orig_ack, 500, &fakeDioMgr);
    memset(&arg, 0, sizeof(arg));
    arg.dropBusDelayMs = 20;
    assert(pthread_create(&th, NULL, delayed_ack_thread, &arg) == 0);
    assert(AudioStreamPrepare(speechStream) == 0);
    assert(pthread_join(th, NULL) == 0);
    assert(mock_stock_ack_calls == 2);
    assert(mock_stock_ack_last_ctx == &fakeDioMgr);
    AudioStreamStop(speechStream, 0);

    /* 8. Full-table saturation (all 16 slots preparing) passes (cb, ctx) straight through
     *    to stock instead of installing wrapper with slot==NULL. */
    __atomic_store_n(&mock_bus_live_flag, 1, __ATOMIC_RELEASE);
    pthread_mutex_lock(&spa_hmi_ack.lock);
    for (i = 0; i < SPA_HMI_ACK_SLOTS; i++) {
        spa_hmi_ack.slots[i].stream = (void *)(uintptr_t)(0x10000u + i * 0x100u);
        spa_hmi_ack.slots[i].origCb = mock_stock_orig_ack;
        spa_hmi_ack.slots[i].origCtx = &fakeDioMgr;
        spa_hmi_ack.slots[i].preparing = 1;
    }
    pthread_mutex_unlock(&spa_hmi_ack.lock);
    AudioStreamSetAudioAvailabilityACKCallback(
        overflowStream, mock_stock_orig_ack, 333, &fakeDioMgr);
    assert(mock_ack_cb == mock_stock_orig_ack);
    assert(mock_ack_ctx == &fakeDioMgr);
    assert(AudioStreamPrepare(overflowStream) == 0);
    assert(mock_stock_ack_calls == 3);
    assert(mock_stock_ack_last_timeout == 333);
    pthread_mutex_lock(&spa_hmi_ack.lock);
    memset(spa_hmi_ack.slots, 0, sizeof(spa_hmi_ack.slots));
    pthread_mutex_unlock(&spa_hmi_ack.lock);

    /* 9. Re-registering on an active stream preserves the first (cb, ctx) to match
     *    libairplay's write-once [stream+0x80]; AudioStreamStop marks the slot
     *    stopped (preserving stop -> re-prepare) while allowing reuse on a new
     *    registration at the same pointer and preferring it for LRU eviction. */
    {
        int otherCtx = 42;
        __atomic_store_n(&mock_bus_live_flag, 0, __ATOMIC_RELEASE);
        AudioStreamSetAudioAvailabilityACKCallback(
            speechStream, mock_stock_orig_ack, 222, &fakeDioMgr);
        AudioStreamSetAudioAvailabilityACKCallback(
            speechStream, mock_stock_orig_ack, 444, &otherCtx);
        mock_stock_ack_last_ctx = NULL;
        assert(AudioStreamPrepare(speechStream) == 0);
        assert(mock_stock_ack_last_ctx == &fakeDioMgr);
        AudioStreamStop(speechStream, 0);
        pthread_mutex_lock(&spa_hmi_ack.lock);
        assert(spa_hmi_ack_find_slot_locked(speechStream) != NULL);
        assert(spa_hmi_ack_find_slot_locked(speechStream)->stopped == 1);
        pthread_mutex_unlock(&spa_hmi_ack.lock);
        /* Stop -> re-prepare without re-registering keeps original ctx. */
        mock_stock_ack_last_ctx = NULL;
        assert(AudioStreamPrepare(speechStream) == 0);
        assert(mock_stock_ack_last_ctx == &fakeDioMgr);
        AudioStreamStop(speechStream, 0);
        /* After stop, a new stream at the same address can register freshly. */
        AudioStreamSetAudioAvailabilityACKCallback(
            speechStream, mock_stock_orig_ack, 555, &otherCtx);
        assert(AudioStreamPrepare(speechStream) == 0);
        assert(mock_stock_ack_last_ctx == &otherCtx);
        AudioStreamStop(speechStream, 0);
    }

    /* Restore default test state. */
    spa_audio_set_hmi_ack_ready_fn(NULL);
    mock_ack_cb = NULL;
    mock_ack_ctx = NULL;
    puts("audio_interposer_test: HMI audio-routing ACK sync PASS");
}

static int native_metadata3(void *self, uint32_t channels, uint32_t bits, uint32_t rate)
{
    (void)self;
    metadata_channels = channels;
    metadata_bits = bits;
    metadata_rate = rate;
    return 0;
}

/* Issue #189 regression fixture: cold buffered 8ch (5.1.2) bootstrap must send
 * DCMD_PCM_SET_SAD_METADATA (0x8018fa01) with asad=0xff and bitrate=0x8ca000
 * BEFORE snd_pcm_plugin_prepare, and subsequent type-100 reclaim / createMetadata
 * must never downgrade SAD to stereo 0xc0 while leaving mono 48k nav untouched. */
static void sad_512_cold_bootstrap_fixture(void)
{
    snd_pcm_t *reclaimed = NULL;
    snd_pcm_channel_params_t p;
    int calls_before;

    assert(!setenv(SPA_AUDIO_EXTERNAL_AMP_ENV, "1", 1));
    assert(!setenv("AUDIO_SPATIAL", "0", 1));
    assert(!setenv(SPA_AUDIO_ATMOS_ENV, "1", 1));
    assert(!setenv(SPA_AUDIO_ATMOS_MODE_ENV, "passthrough", 1));
    assert(spa_audio_config()->atmos == 1);
    assert(spa_audio_requested_output_channels() == 8u);
    assert(!pipe(poll_pipe));

    device_max_voices = 8;
    sad_devctl_calls = 0;
    sad_devctl_prepares_at_call = -1;
    native_prepares = 0;
    memset(&sad_devctl_last, 0, sizeof(sad_devctl_last));

    /* Arm cold buffered 8ch ring with >=1 period ready and no prior handle. */
    spa103_render.ring = calloc(spa103_ring_frames() * 8u, sizeof(int32_t));
    assert(spa103_render.ring);
    spa103_render.state = SPA_103_RENDER_RUNNING;
    spa103_render.outputChannels = 8u;
    spa103_render.fill = 1024u;
    spa103_render.head = 0u;
    spa103_render.primed = 1;
    spa_apap_lifecycle_init(&spa103_render.lifecycle, 0);
    spa_apap_lifecycle_set_rate(&spa103_render.lifecycle, 1);

    spa_pcm_sink.handle = NULL;
    spa_pcm_sink.route.hook_owned = 1;

    assert(spa_pcm_sink_bootstrap_buffered() == 1);
    assert(spa_pcm_sink.handle == &media_device);
    assert(spa_pcm_sink.outputChannels == 8u);
    assert(spa_pcm_sink.sourceChannels == 8u);
    assert(spa_pcm_sink.detached == 1);
    assert(device_setup.format.voices == 8);
    assert(device_setup.buf.block.frag_size == 24576);
    assert(native_prepares == 1);
    /* SAD devctl MUST have fired BEFORE prepare so deva's CSD setup gets asad=0xff. */
    assert(sad_devctl_calls == 1);
    assert(sad_devctl_prepares_at_call == 0);
    assert(sad_devctl_cmd == SPA_DCMD_PCM_SET_SAD_METADATA);
    assert(sad_devctl_len == 24u && sad_devctl_fd == poll_pipe[1]);
    assert(sad_devctl_last.media_type == 0u);
    assert(sad_devctl_last.asad == 0xffu);
    assert(sad_devctl_last.cgms == 0u);
    assert(sad_devctl_last.codec_type == 1u);
    assert(sad_devctl_last.sample_width == 24u);
    assert(sad_devctl_last.sample_rate == 48000u);
    assert(sad_devctl_last.bits == 24u);
    assert(sad_devctl_last.bitrate == 0x8ca000u);

    /* While cold-bootstrapped handle is detached (sourceChannels=8), stock stereo
     * createMetadata(2,16,48000) (both 5-arg US and 3-arg CN K1004 ABIs) MUST still
     * rewrite to 8ch/24bit instead of downgrading SAD to 0xc0. */
    assert(!spa_create_metadata_common(native_metadata, "test5", NULL, 2, 16, 48000, 0, 0));
    assert(metadata_channels == 8u && metadata_bits == 24u && metadata_rate == 48000u);
    assert(!spa_create_metadata3_common(native_metadata3, "test3", NULL, 2, 16, 48000));
    assert(metadata_channels == 8u && metadata_bits == 24u && metadata_rate == 48000u);

    /* Mono 48 kHz nav (ann3_dio_ann) and 44.1 kHz must remain untouched. */
    assert(!spa_create_metadata3_common(native_metadata3, "nav", NULL, 1, 16, 48000));
    assert(metadata_channels == 1u && metadata_bits == 16u && metadata_rate == 48000u);
    assert(!spa_create_metadata3_common(native_metadata3, "aac44", NULL, 2, 16, 44100));
    assert(metadata_channels == 2u && metadata_bits == 16u && metadata_rate == 44100u);

    /* Stock type-100 reclaims live handle: during SPA_PCM_RECLAIM_OPEN (before
     * params updates sourceChannels 8->2), createMetadata(2,16,48000) must still
     * announce 8ch/24bit. */
    assert(snd_pcm_open_name(&reclaimed, (char *)SPA_PCM_SINK_NAME, SND_PCM_OPEN_PLAYBACK) == 0);
    assert(reclaimed == &media_device);
    assert(spa_pcm_sink.reclaimStage == SPA_PCM_RECLAIM_OPEN);
    assert(!spa_create_metadata3_common(native_metadata3, "reclaim", NULL, 2, 16, 48000));
    assert(metadata_channels == 8u && metadata_bits == 24u && metadata_rate == 48000u);

    /* Reclaim params skips destructive QSA params and re-affirms 8ch SAD devctl. */
    calls_before = params_calls;
    p = stereo_params();
    assert(snd_pcm_plugin_params(&media_device, &p) == 0);
    assert(params_calls == calls_before);
    assert(spa_pcm_sink.sourceChannels == 2u);
    assert(spa_pcm_sink.reclaimStage == SPA_PCM_RECLAIM_PARAMS);
    assert(sad_devctl_calls == 2);
    assert(sad_devctl_last.asad == 0xffu && sad_devctl_last.bitrate == 0x8ca000u);
    assert(!spa_create_metadata3_common(native_metadata3, "reclaim_params", NULL, 2, 16, 48000));
    assert(metadata_channels == 8u && metadata_bits == 24u && metadata_rate == 48000u);

    /* Cleanup. */
    free(spa103_render.ring);
    spa103_render.ring = NULL;
    spa103_render.state = SPA_103_RENDER_IDLE;
    spa103_render.fill = 0u;
    spa_apap_lifecycle_dispose(&spa103_render.lifecycle);
    free(spa_pcm_sink.scratch);
    spa_pcm_sink.scratch = NULL;
    spa_pcm_sink.scratchBytes = 0;
    spa_pcm_sink.handle = NULL;
    close(poll_pipe[0]);
    close(poll_pipe[1]);
    puts("audio_interposer_test: 5.1.2 cold bootstrap SAD (0x8018fa01 asad=0xff) PASS");
}

struct fake_trim_mask_ctx { uint32_t seq; int ready; };
static int fake_trim_mask_submit(void *ctx, uint32_t gen, uint32_t seq, const float *in512)
{
    struct fake_trim_mask_ctx *c = (struct fake_trim_mask_ctx *)ctx;
    (void)gen; (void)in512;
    c->seq = seq; c->ready = 1;
    return 1;
}
static int fake_trim_mask_receive(void *ctx, uint32_t gen, struct spa_scene_mask_row *row)
{
    struct fake_trim_mask_ctx *c = (struct fake_trim_mask_ctx *)ctx;
    size_t k;
    (void)gen;
    if (!c->ready) return 0;
    c->ready = 0;
    memset(row, 0, sizeof(*row));
    row->sequence = c->seq;
    for (k = 0; k < SMASK_BINS; k++) {
        row->elig[k] = 1.0f;
        row->voc[k] = 1.0f;
        row->trunk_voc[k] = 1.0f;
        row->own[k] = 0.0f;
    }
    return 1;
}
static void fake_trim_mask_reset(void *ctx, uint32_t gen)
{
    struct fake_trim_mask_ctx *c = (struct fake_trim_mask_ctx *)ctx;
    (void)gen;
    c->ready = 0;
}

/* Exercise the real sticky payload reader and the renderer with no live bus. */
bool bus_is_connected(void) { return false; }
void bus_set_sticky(uint16_t type, bool sticky) {}
void bus_set_policy(uint16_t type, bus_policy_t policy) {}
hook_result_t bus_on(uint16_t type, bus_handler_t handler, void *ctx) { return HOOK_OK; }
void bus_off(uint16_t type) {}
void bus_add_periodic_tick(bus_tick_cb_t cb) { (void)cb; }
void bus_remove_periodic_tick(bus_tick_cb_t cb) { (void)cb; }
static bus_tick_cb_t stub_disconnect_cb;
void bus_add_disconnect_cb(bus_tick_cb_t cb) { stub_disconnect_cb = cb; }
void bus_remove_disconnect_cb(bus_tick_cb_t cb) { if (stub_disconnect_cb == cb) stub_disconnect_cb = NULL; }
hook_result_t bus_send(uint16_t type, uint8_t flags, const uint8_t *data, uint32_t len)
{ return HOOK_OK; }

static void centre_management_fixture(void)
{
    uint8_t cfg[] = {1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1};
    const float feed = powf(10.0f, -5.0f / 20.0f);
    const float original[8] = {0.3f, 0.2f, 0.1f, 0.4f, -0.5f, 0.6f, -0.7f, 0.8f};
    float x[8];
    unsigned i;
    assert(spa_centre_mgmt_51 == 1 && spa_centre_mgmt_512 == 1);
    audio_cfg_on_cmd(CMD_AUDIO_CFG, 0, cfg, sizeof(cfg), NULL);
    assert(spa_centre_mgmt_51 == 0 && spa_centre_mgmt_512 == 1);
    cfg[0] = 0;
    cfg[9] = 1;
    cfg[10] = 2;
    audio_cfg_on_cmd(CMD_AUDIO_CFG, 0, cfg, sizeof(cfg), NULL);
    audio_cfg_on_cmd(CMD_AUDIO_CFG, 0, cfg, 10, NULL);
    assert(spa_height_20 == 1 && spa_centre_mgmt_51 == 0 && spa_centre_mgmt_512 == 1);
    audio_cfg_on_cmd(CMD_AUDIO_CFG, 0, cfg, 9, NULL);
    assert(spa_height_20 == 0 && spa_centre_mgmt_51 == 1 && spa_centre_mgmt_512 == 1);
    audio_cfg_on_cmd(CMD_AUDIO_CFG, 0, cfg, 2, NULL);
    assert(spa_centre_mgmt_51 == 1 && spa_centre_mgmt_512 == 1);

    spa103_height51_reset_locked(0);
    memcpy(x, original, sizeof(x));
    spa103_centre_feed(&spa103_render, x, SPA_DELAY_LANE_DIRECT_512, 0, 1, 1.0f);
    assert(fabsf(x[2] - (original[2] + feed * 0.5f)) < 1e-6f);
    for (i = 0; i < 8; ++i) if (i != 2) assert(x[i] == original[i]);

    /* Profile change, stereo, synthesized stereo and pruned frames never inherit a feed. */
    memcpy(x, original, sizeof(x));
    spa103_centre_feed(&spa103_render, x, SPA_DELAY_LANE_DIRECT_51, 0, 1, 1.0f);
    spa103_centre_feed(&spa103_render, x, SPA_DELAY_LANE_DIRECT, 1, 1, 1.0f);
    spa103_centre_feed(&spa103_render, x, SPA_DELAY_LANE_UPMIX, 1, 1, 1.0f);
    spa103_centre_feed(&spa103_render, x, SPA_DELAY_LANE_NONE, 1, 1, 1.0f);
    assert(memcmp(x, original, sizeof(x)) == 0);
    spa103_centre_feed(&spa103_render, x, SPA_DELAY_LANE_DIRECT_NH, 1, 0, 1.0f);
    assert(fabsf(x[2] - (original[2] + feed * 0.5f)) < 1e-6f);
    x[0] = -x[1]; x[2] = original[2];
    spa103_centre_feed(&spa103_render, x, SPA_DELAY_LANE_DIRECT_51, 1, 0, 1.0f);
    assert(x[2] == original[2]);

    /* Switch off with a bounded ramp, and check complete bypass after settling. */
    x[0] = x[1] = 0.25f;
    for (i = 0; i <= (unsigned)SPA_TRIM_RAMP_FRAMES; i++) {
        x[2] = 0.0f;
        spa103_centre_feed(&spa103_render, x, SPA_DELAY_LANE_DIRECT_51, 0, 1, 1.0f);
        assert(fabsf(x[2] - 0.5f * feed * fmaxf(0, 1.0f - (i + 1) / SPA_TRIM_RAMP_FRAMES)) < 1e-5f);
    }
    assert(x[2] == 0.0f);
    for (i = 0; i <= (unsigned)SPA_TRIM_RAMP_FRAMES; i++) {
        x[2] = 0.0f;
        spa103_centre_feed(&spa103_render, x, SPA_DELAY_LANE_DIRECT_51, 1, 0, spa_trim_db_to_gain(3));
    }
    assert(fabsf(x[2] - 0.5f * feed * spa_trim_db_to_gain(3)) < 1e-6f);

    /* Coherent full scale + hot native C: only the extra component may be reduced. */
    for (i = 0; i < 2; i++) {
        float sign = i ? -1.0f : 1.0f;
        spa103_height51_reset_locked(0);
        x[0] = x[1] = sign;
        x[2] = 0.9f * sign;
        spa103_centre_feed(&spa103_render, x, SPA_DELAY_LANE_DIRECT_512, 0, 1, spa_trim_db_to_gain(3));
        assert(fabsf(x[2] - sign * 0.985f) < 1e-6f);
        x[2] = sign;
        spa103_centre_feed(&spa103_render, x, SPA_DELAY_LANE_DIRECT_512, 0, 1, 1.0f);
        assert(x[2] == sign);
    }
    puts("audio_interposer_test: centre management, legacy config, isolation, ramp and peaks PASS");
}

static void send_playback_update(msg_direction_t direction, uint16_t attr, uint8_t value)
{
    hook_context_t ctx = {0};
    iap2_frame_t frame = {0};
    uint8_t data[32], field[16];
    size_t len = iap2_build_tlv_u8(field, sizeof(field), attr, value);
    ctx.direction = direction;
    frame.msgid = IAP2_MSG_NOW_PLAYING_UPDATE;
    frame.payload = data;
    frame.payload_len = iap2_build_tlv(data, sizeof(data), 1, field, len);
    assert(len && frame.payload_len && !audio_module_def.on_message(&ctx, &frame));
}

/* Wireless 102 is registered as main 100 / media even for a voice note.
 * Exercise actual iAP2 dispatch, renderer, format notifier and PCM samples. */
static void voice_note_fixture(int16_t *mono, int32_t *output)
{
    const size_t frames = SPA_PCM_SINK_PERIOD_FRAMES;
    unsigned p;
    size_t f, ch;
    uint64_t count = spa_rt_upmix.upmixedPeriods;
    spa_audio_format_notify(SPA_BUS_FMT_5_1_2);
    audio_module_def.on_state(NULL, HOOK_EVENT_IDENTIFY_START, NULL);
    send_playback_update(MSG_DIR_OUTGOING, 0, 1);
    send_playback_update(MSG_DIR_INCOMING, 0, 99);
    assert(spa_rt_playback_status == SPA_NP_UNKNOWN);
    assert(!spa_rt_upmix_period_locked(mono, frames, 2, 8));
    assert(g_spa_fmt_last == SPA_BUS_FMT_5_1_2);
    send_playback_update(MSG_DIR_INCOMING, 0, 1);
    send_playback_update(MSG_DIR_INCOMING, 1, 0);
    assert(spa_rt_playback_status == SPA_NP_PLAYING);
    assert(spa_rt_upmix_period_locked(mono, frames, 2, 8));
    assert(g_spa_fmt_last == SPA_BUS_FMT_2_0);
    send_playback_update(MSG_DIR_INCOMING, 0, 2);
    spa_audio_format_notify(SPA_BUS_FMT_NONE);
    for (p = 0; p < 5; ++p) {
        assert(!spa_rt_upmix_period_locked(mono, frames, 2, 8));
        for (f = 0; f < frames; ++f) {
            for (ch = 2; ch < 8; ++ch) assert(output[f * 8 + ch] == 0);
            if (p * frames + f >= SPA_SCENE_LATENCY_FRAMES) {
                size_t dry = (p * frames + f - SPA_SCENE_LATENCY_FRAMES) % frames;
                assert(output[f * 8] == (int32_t)mono[dry * 2] * 65536);
                assert(output[f * 8 + 1] == output[f * 8]);
            }
        }
    }
    assert(g_spa_fmt_last == SPA_BUS_FMT_NONE && spa_rt_upmix.upmixedPeriods == count + 1);
    assert(spa_upmix_level == SPA_UPMIX_LEVEL_INTENSE);
    send_playback_update(MSG_DIR_INCOMING, 0, 0);
    assert(!spa_rt_upmix_period_locked(mono, frames, 2, 8));
    send_playback_update(MSG_DIR_INCOMING, 0, 1);
    assert(spa_media_route_stock_begin_type(&spa_pcm_sink.route, (const void *)2, 2) == 1);
    assert(!spa_rt_upmix_period_locked(mono, frames, 2, 8));
    assert(g_spa_fmt_last == SPA_BUS_FMT_NONE);
    assert(spa_media_route_stock_end(&spa_pcm_sink.route, (const void *)2, 0));
    assert(spa_rt_upmix_period_locked(mono, frames, 2, 8));
    assert(g_spa_fmt_last == SPA_BUS_FMT_2_0);
    audio_module_def.on_state(NULL, HOOK_EVENT_DISCONNECT, NULL);
    assert(spa_rt_playback_status == SPA_NP_UNKNOWN);
    puts("audio_interposer_test: voice notes dry, format retained, music resumes PASS");
}

/* #233: the module registers its nav-duck disconnect callback with the bus and
 * removes it again (own process: upmix_init/upmix_shutdown touch shared hooks). */
static void nav_duck_wiring_fixture(void)
{
    upmix_init();
    assert(stub_disconnect_cb == nav_duck_on_disconnect);
    spa_audio_nav_duck_set(13045u, 300u);
    stub_disconnect_cb();
    assert(!spa_audio_nav_duck_lowered());
    upmix_shutdown();
    assert(stub_disconnect_cb == NULL);
    puts("audio_interposer_test: nav duck disconnect callback wiring PASS");
}

static void audio_cfg_trims_fixture(void)
{
    int db;
    struct spa_stereo_upmix_config ucfg;
    struct fake_trim_mask_ctx maskCtx = { 0, 0 };
    struct spa_scene_mask_provider maskProv = {
        &maskCtx, fake_trim_mask_submit, fake_trim_mask_receive, fake_trim_mask_reset
    };
    static int16_t monoIn[SPA_PCM_SINK_PERIOD_FRAMES * 2];
    static int16_t sideIn[SPA_PCM_SINK_PERIOD_FRAMES * 2];
    static int32_t outScratch[SPA_PCM_SINK_PERIOD_FRAMES * SPA_PCM_5_1_2_CHANNELS];
    size_t f;
    double cRms0 = 0.0, cRmsP3 = 0.0, rRms0 = 0.0, rRmsM3 = 0.0;
    int p;

    /* 1. dB LUT, clamp, s32 saturation, and native_height guard alignment. */
    for (db = -6; db <= 6; db++) {
        float got = spa_trim_db_to_gain(db);
        float want = powf(10.0f, (float)db / 20.0f);
        assert(fabsf(got - want) < 1.0e-5f);
    }
    assert(spa_trim_db_to_gain(-12) == spa_trim_db_to_gain(-6));
    assert(spa_trim_db_to_gain(12) == spa_trim_db_to_gain(6));
    assert(spa_trim_db_to_gain(0) == 1.0f);
    assert(spa_scale_s32_sat(INT32_MAX, spa_trim_db_to_gain(3)) == INT32_MAX);
    assert(spa_scale_s32_sat(INT32_MIN, spa_trim_db_to_gain(3)) == INT32_MIN);
    assert(fabsf(SPA_NH_GUARD_LIMIT - (9500.0f / 32768.0f)) < 1.0e-7f);

    /* 2. Realtime upmix smooth Centre (+3 dB) and Rear (-3 dB) trims + UpMix=Off unity reset. */
    for (f = 0; f < SPA_PCM_SINK_PERIOD_FRAMES; f++) {
        double s = sin(2.0 * 3.14159265358979323846 * 1000.0 * (double)f / 48000.0);
        int16_t v = (int16_t)(s * 8000.0);
        monoIn[f * 2 + 0] = v;
        monoIn[f * 2 + 1] = v;
        sideIn[f * 2 + 0] = v;
        sideIn[f * 2 + 1] = (int16_t)(-v);
    }
    spa_stereo_upmix_default_config(&ucfg);
    ucfg.backend = SPA_STEREO_UPMIX_SCENE;
    ucfg.level = SPA_UPMIX_LEVEL_INTENSE;
    spa_stereo_upmix_config_set_vehicle_scene(&ucfg);
    spa_stereo_upmix_config_set_scene_mask_provider(&ucfg, &maskProv);
    ucfg.output_channels = SPA_PCM_5_1_2_CHANNELS;
    ucfg.profile = SPA_UPMIX_PROFILE_CLEAR_512;
    assert(spa_stereo_upmix_init(&spa_rt_upmix.upmix, &ucfg) == SPA_STEREO_UPMIX_OK);

    memset(&spa_pcm_sink.route, 0, sizeof(spa_pcm_sink.route));
    assert(spa_media_route_stock_begin_type(&spa_pcm_sink.route, (const void *)1, 1) == 1);
    spa_pcm_sink.scratch = outScratch;
    spa_pcm_sink.scratchBytes = sizeof(outScratch);
    spa_rt_upmix.ready = 1;
    spa_rt_upmix.lastPeriodUpmixed = 1;
    spa_rt_upmix.trimCGain = 1.0f;
    spa_rt_upmix.trimRGain = 1.0f;
    __atomic_store_n(&spa_upmix_level, SPA_UPMIX_LEVEL_INTENSE, __ATOMIC_RELEASE);
    __atomic_store_n(&spa_height_20, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&spa_trim_c_20, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&spa_trim_r_20, 0, __ATOMIC_RELEASE);

    voice_note_fixture(monoIn, outScratch);
    send_playback_update(MSG_DIR_INCOMING, 0, 1);
    spa_rt_upmix_reset_locked();

    /* Centre baseline (0 dB) vs +3 dB after scene vocal attack + 20 ms trim ramp settle.
     * Clear the wall-clock CPU overrun guard per period so slow ASan/UBSan builds do not
     * trip the 12 ms QNX realtime deadline during this numerical trim fixture. */
    for (p = 0; p < 30; p++) {
        memset(&spa_rt_upmix.guard, 0, sizeof(spa_rt_upmix.guard));
        assert(spa_rt_upmix_period_locked(monoIn, SPA_PCM_SINK_PERIOD_FRAMES, 2u, 8u) == 1);
    }
    for (f = 0; f < SPA_PCM_SINK_PERIOD_FRAMES; f++) {
        double c = (double)outScratch[f * 8u + 2u];
        cRms0 += c * c;
    }
    cRms0 = sqrt(cRms0 / (double)SPA_PCM_SINK_PERIOD_FRAMES);
    assert(cRms0 > 1.0e5);
    assert(spa_rt_upmix.trimCGain == 1.0f);

    __atomic_store_n(&spa_trim_c_20, 3, __ATOMIC_RELEASE);
    for (p = 0; p < 8; p++) {
        memset(&spa_rt_upmix.guard, 0, sizeof(spa_rt_upmix.guard));
        assert(spa_rt_upmix_period_locked(monoIn, SPA_PCM_SINK_PERIOD_FRAMES, 2u, 8u) == 1);
    }
    for (f = 0; f < SPA_PCM_SINK_PERIOD_FRAMES; f++) {
        double c = (double)outScratch[f * 8u + 2u];
        cRmsP3 += c * c;
    }
    cRmsP3 = sqrt(cRmsP3 / (double)SPA_PCM_SINK_PERIOD_FRAMES);
    assert(fabsf(spa_rt_upmix.trimCGain - spa_trim_db_to_gain(3)) < 1.0e-5f);
    {
        double cDb = 20.0 * log10(cRmsP3 / cRms0);
        assert(cDb > 2.85 && cDb < 3.15);
    }

    /* Rear baseline (0 dB) vs -3 dB on antiphase side signal (exact reset parity -> -3.00 dB). */
    __atomic_store_n(&spa_trim_c_20, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&spa_trim_r_20, 0, __ATOMIC_RELEASE);
    assert(spa_stereo_upmix_reset(&spa_rt_upmix.upmix) == SPA_STEREO_UPMIX_OK);
    spa_rt_upmix.trimCGain = 1.0f;
    spa_rt_upmix.trimRGain = 1.0f;
    for (p = 0; p < 12; p++) {
        memset(&spa_rt_upmix.guard, 0, sizeof(spa_rt_upmix.guard));
        assert(spa_rt_upmix_period_locked(sideIn, SPA_PCM_SINK_PERIOD_FRAMES, 2u, 8u) == 1);
    }
    for (f = 0; f < SPA_PCM_SINK_PERIOD_FRAMES; f++) {
        double ls = (double)outScratch[f * 8u + 4u];
        double rs = (double)outScratch[f * 8u + 5u];
        rRms0 += ls * ls + rs * rs;
    }
    rRms0 = sqrt(rRms0 / (double)(SPA_PCM_SINK_PERIOD_FRAMES * 2u));
    assert(rRms0 > 1.0e5);

    __atomic_store_n(&spa_trim_r_20, -3, __ATOMIC_RELEASE);
    assert(spa_stereo_upmix_reset(&spa_rt_upmix.upmix) == SPA_STEREO_UPMIX_OK);
    spa_rt_upmix.trimCGain = 1.0f;
    spa_rt_upmix.trimRGain = 1.0f;
    for (p = 0; p < 12; p++) {
        memset(&spa_rt_upmix.guard, 0, sizeof(spa_rt_upmix.guard));
        assert(spa_rt_upmix_period_locked(sideIn, SPA_PCM_SINK_PERIOD_FRAMES, 2u, 8u) == 1);
    }
    for (f = 0; f < SPA_PCM_SINK_PERIOD_FRAMES; f++) {
        double ls = (double)outScratch[f * 8u + 4u];
        double rs = (double)outScratch[f * 8u + 5u];
        rRmsM3 += ls * ls + rs * rs;
    }
    rRmsM3 = sqrt(rRmsM3 / (double)(SPA_PCM_SINK_PERIOD_FRAMES * 2u));
    assert(fabsf(spa_rt_upmix.trimRGain - spa_trim_db_to_gain(-3)) < 1.0e-5f);
    {
        double rDb = 20.0 * log10(rRmsM3 / rRms0);
        assert(rDb < -2.99 && rDb > -3.01);
    }

    /* UpMix -> Off ramps trims smoothly back to exact 1.0f unity. */
    __atomic_store_n(&spa_upmix_level, SPA_UPMIX_LEVEL_OFF, __ATOMIC_RELEASE);
    for (p = 0; p < 4; p++) {
        memset(&spa_rt_upmix.guard, 0, sizeof(spa_rt_upmix.guard));
        assert(spa_rt_upmix_period_locked(sideIn, SPA_PCM_SINK_PERIOD_FRAMES, 2u, 8u) == 1);
    }
    assert(spa_rt_upmix.trimCGain == 1.0f && spa_rt_upmix.trimRGain == 1.0f);

    /* 3. Height Bass Management (<450 Hz) routes low-frequency Tl/Tr into L/R. */
    {
        spa_height_bass_mgmt_state_t hbm;
        static float buf512[1024 * 8];
        double lrEnergy = 0.0;
        spa_height_bass_mgmt_reset(&hbm);
        memset(buf512, 0, sizeof(buf512));
        for (f = 0; f < 1024; f++) {
            float lo = 0.5f * sinf(2.0f * 3.14159265f * 120.0f * (float)f / 48000.0f);
            buf512[f * 8 + 6] = lo;
            buf512[f * 8 + 7] = lo;
        }
        spa_height_bass_mgmt_5_1_2_f32(&hbm, buf512, 1024);
        for (f = 256; f < 1024; f++) {
            lrEnergy += (double)buf512[f * 8 + 0] * (double)buf512[f * 8 + 0]
                      + (double)buf512[f * 8 + 1] * (double)buf512[f * 8 + 1];
        }
        assert(sqrt(lrEnergy / (768.0 * 2.0)) > 0.25);
    }

    spa_pcm_sink.scratch = NULL;
    spa_pcm_sink.scratchBytes = 0;
    spa_rt_upmix.ready = 0;
    puts("audio_interposer_test: CMD_AUDIO_CFG trims (-3/0/+3 dB), UpMix=Off unity, HBM <450Hz & guard PASS");
}

static void mic_gain_fixture(void)
{
    int16_t buf[8];
    const int16_t ref[8] = { 0, 100, -100, 5000, -5000, 16000, -24000, 32767 };
    uint32_t q13;

    /* Unset / 0 / invalid -> exact unity bypass. */
    unsetenv(SPA_AUDIO_MIC_GAIN_DB_ENV);
    assert(spa_parse_mic_gain_q13() == SPA_VOICE_GAIN_Q13_UNITY);
    assert(!setenv(SPA_AUDIO_MIC_GAIN_DB_ENV, "0", 1));
    assert(spa_parse_mic_gain_q13() == SPA_VOICE_GAIN_Q13_UNITY);
    assert(!setenv(SPA_AUDIO_MIC_GAIN_DB_ENV, "bogus", 1));
    assert(spa_parse_mic_gain_q13() == SPA_VOICE_GAIN_Q13_UNITY);
    memcpy(buf, ref, sizeof(ref));
    spa_pcm_apply_mic_gain_s16(buf, 8u, SPA_VOICE_GAIN_Q13_UNITY);
    assert(!memcmp(buf, ref, sizeof(ref)));

    /* +6 dB: strictly linear below 24576 (-2.5 dBFS), smooth soft-knee above. */
    assert(!setenv(SPA_AUDIO_MIC_GAIN_DB_ENV, "6", 1));
    q13 = spa_parse_mic_gain_q13();
    assert(q13 == 16345u);
    memcpy(buf, ref, sizeof(ref));
    spa_pcm_apply_mic_gain_s16(buf, 8u, q13);
    assert(buf[0] == 0);
    assert(buf[1] == 200 && buf[2] == -200);
    assert(buf[3] == 9976 && buf[4] == -9976);
    /* 16000 * 1.995 = 31924 > 24576 -> soft-knee limited, never hard-clips! */
    assert(buf[5] > 24576 && buf[5] < 30000);
    assert(buf[6] < -24576 && buf[6] > -31500);
    assert(buf[7] > 30000 && buf[7] < 32767);

    /* -6 dB attenuation and +12 dB clamp. */
    assert(!setenv(SPA_AUDIO_MIC_GAIN_DB_ENV, "-20", 1));
    assert(spa_parse_mic_gain_q13() == 4106u);
    assert(!setenv(SPA_AUDIO_MIC_GAIN_DB_ENV, "30", 1));
    q13 = spa_parse_mic_gain_q13();
    assert(q13 == 32613u);
    buf[0] = 32767;
    buf[1] = -32768;
    spa_pcm_apply_mic_gain_s16(buf, 2u, q13);
    assert(buf[0] > 31500 && buf[0] < 32767);
    assert(buf[1] < -31500 && buf[1] > -32767);

    unsetenv(SPA_AUDIO_MIC_GAIN_DB_ENV);
    puts("audio_interposer_test: mic2_dio AUDIO_MIC_GAIN_DB (-6..+12 dB + soft-knee limiter) PASS");
}

struct wire_kv_dict {
    char keys[16][64];
    int64_t vals[16];
    int non_int[16];
    int count;
};
static struct wire_kv_dict wire_req_dict;
static struct wire_kv_dict wire_resp_dict;
static int wire_resp_sent;
static int wire_last_status;
static int wire_seti_rc;
static void *wire_create_plist(const void *bytes, size_t len, uint32_t fmt, uint32_t flags,
                               int32_t *err)
{
    (void)bytes; (void)len; (void)fmt; (void)flags;
    if (err) *err = 0;
    return &wire_req_dict;
}
static void *wire_dict_get(const void *d, const void *k)
{
    const struct wire_kv_dict *wd = (const struct wire_kv_dict *)d;
    const char *ks = (const char *)k;
    int i;
    for (i = 0; wd && i < wd->count; ++i) {
        if (!strcmp(wd->keys[i], ks))
            return (void *)(uintptr_t)&wd->vals[i];
    }
    return NULL;
}
static int64_t wire_dict_geti(const void *d, const void *k, int32_t *err)
{
    const struct wire_kv_dict *wd = (const struct wire_kv_dict *)d;
    const char *ks = (const char *)k;
    int i;
    for (i = 0; wd && i < wd->count; ++i) {
        if (!strcmp(wd->keys[i], ks)) {
            if (wd->non_int[i]) break;
            if (err) *err = 0;
            return wd->vals[i];
        }
    }
    if (err) *err = -1;
    return 0;
}
static int wire_dict_seti(void *d, const void *k, int64_t v)
{
    struct wire_kv_dict *wd = (struct wire_kv_dict *)d;
    int n;
    if (wire_seti_rc) return wire_seti_rc;
    assert(wd && wd->count < 16);
    n = snprintf(wd->keys[wd->count], sizeof(wd->keys[0]), "%s", (const char *)k);
    assert(n > 0 && (size_t)n < sizeof(wd->keys[0]));
    wd->vals[wd->count] = v;
    wd->non_int[wd->count] = 0;
    wd->count++;
    return 0;
}
static void wire_dict_set_nonint(struct wire_kv_dict *wd, const char *k)
{
    int n;
    assert(wd && wd->count < 16);
    n = snprintf(wd->keys[wd->count], sizeof(wd->keys[0]), "%s", k);
    assert(n > 0 && (size_t)n < sizeof(wd->keys[0]));
    wd->vals[wd->count] = 0;
    wd->non_int[wd->count] = 1;
    wd->count++;
}
static int wire_has_key(const struct wire_kv_dict *wd, const char *k, int64_t *out)
{
    int i;
    for (i = 0; i < wd->count; ++i) {
        if (!strcmp(wd->keys[i], k)) {
            if (out) *out = wd->vals[i];
            return 1;
        }
    }
    return 0;
}
static void *wire_dict_m(void *a, int cap, const void *kcb, const void *vcb)
{
    (void)a; (void)cap; (void)kcb; (void)vcb;
    memset(&wire_resp_dict, 0, sizeof(wire_resp_dict));
    return &wire_resp_dict;
}
static int wire_set_plist_resp(void *conn, void *req, void *plist, int *err)
{
    (void)conn; (void)req;
    assert(plist == &wire_resp_dict);
    if (err) *err = 0;
    wire_resp_sent = 1;
    wire_last_status = 200;
    return 200;
}
static int wire_send_resp(void *conn) { (void)conn; return 0; }
static int wire_init_resp(void *conn, int status)
{
    (void)conn;
    wire_last_status = status;
    return 0;
}

static void type103_wire_protocol_tests(void)
{
    cf_str_t prev_str = cfa_str;
    cf_rel_t prev_rel = cfa_rel;
    cf_dictm_t prev_dictm = cfa_dictm;
    cf_dictget_t prev_get = cfa_dictget;
    cf_dictgeti_t prev_geti = cfa_dictgeti;
    cf_dictseti_t prev_seti = cfa_dictseti;
    spa_http_set_plist_response_t prev_set_pl = spa103_http_set_plist_response;
    spa_http_send_response_t prev_send = spa103_http_send_response;
    spa_http_init_response_t prev_init = spa103_http_init_response;
    struct wire_kv_dict in, out;
    spa103_transport_time_t tt;
    spa103_network_time_t nt0, nt1;
    struct timespec now;
    int64_t v = 0;

    wire_seti_rc = 0;
    wire_last_status = 0;
    cfa_str = fake_string; cfa_rel = fake_release;
    cfa_dictm = wire_dict_m; cfa_dictget = wire_dict_get;
    cfa_dictgeti = wire_dict_geti; cfa_dictseti = wire_dict_seti;
    spa103_http_set_plist_response = wire_set_plist_resp;
    spa103_http_send_response = wire_send_resp;
    spa103_http_init_response = wire_init_resp;

    /* 1. Media-time-only (type 2) accepted; rtpTime derived. */
    memset(&in, 0, sizeof(in));
    wire_dict_seti(&in, "mediaTimeValue", 48000);
    wire_dict_seti(&in, "mediaTimeScale", 48000);
    assert(spa103_read_transport_time(&in, "rtpTime", "mediaTimeValue", "mediaTimeScale", &tt) == 1);
    assert(tt.valid && tt.mediaTimeValue == 48000 && tt.mediaTimeScale == 48000 && tt.rtpTime == 48000);

    /* 2. RTP-only (type 1) accepted; mediaTimeScale stays 0. */
    memset(&in, 0, sizeof(in));
    wire_dict_seti(&in, "rtpTime", INT64_C(0x80000001));
    assert(spa103_read_transport_time(&in, "rtpTime", "mediaTimeValue", "mediaTimeScale", &tt) == 1);
    assert(tt.valid && tt.rtpTime == INT64_C(0x80000001) && tt.mediaTimeScale == 0);

    /* 3. Out-of-range RTP rejected. */
    memset(&in, 0, sizeof(in));
    wire_dict_seti(&in, "rtpTime", -1);
    assert(spa103_read_transport_time(&in, "rtpTime", "mediaTimeValue", "mediaTimeScale", &tt) == 0);
    memset(&in, 0, sizeof(in));
    wire_dict_seti(&in, "rtpTime", INT64_C(0x100000000));
    assert(spa103_read_transport_time(&in, "rtpTime", "mediaTimeValue", "mediaTimeScale", &tt) == 0);

    /* 4. Invalid/partial/non-numeric media keys rejected without falling back to rtpTime,
     *    and *out remains untouched on failure. */
    {
        spa103_transport_time_t sentinel;
        memset(&sentinel, 0, sizeof(sentinel));
        sentinel.valid = 1; sentinel.rtpTime = 777; sentinel.mediaTimeValue = 888; sentinel.mediaTimeScale = 999;
        memset(&in, 0, sizeof(in));
        wire_dict_seti(&in, "rtpTime", 123);
        wire_dict_seti(&in, "mediaTimeValue", 123);
        wire_dict_seti(&in, "mediaTimeScale", 0);
        tt = sentinel;
        assert(spa103_read_transport_time(&in, "rtpTime", "mediaTimeValue", "mediaTimeScale", &tt) == 0);
        assert(memcmp(&tt, &sentinel, sizeof(tt)) == 0);
        in.vals[2] = -48000;
        assert(spa103_read_transport_time(&in, "rtpTime", "mediaTimeValue", "mediaTimeScale", &tt) == 0);
        in.vals[2] = (int64_t)INT32_MAX + 1;
        assert(spa103_read_transport_time(&in, "rtpTime", "mediaTimeValue", "mediaTimeScale", &tt) == 0);
        /* Half-present media keys (value alone / scale alone) with rtpTime rejected. */
        memset(&in, 0, sizeof(in));
        wire_dict_seti(&in, "rtpTime", 123);
        wire_dict_seti(&in, "mediaTimeValue", 123);
        assert(spa103_read_transport_time(&in, "rtpTime", "mediaTimeValue", "mediaTimeScale", &tt) == 0);
        memset(&in, 0, sizeof(in));
        wire_dict_seti(&in, "rtpTime", 123);
        wire_dict_seti(&in, "mediaTimeScale", 48000);
        assert(spa103_read_transport_time(&in, "rtpTime", "mediaTimeValue", "mediaTimeScale", &tt) == 0);
        /* Non-numeric media key does not fall back to rtpTime. */
        memset(&in, 0, sizeof(in));
        wire_dict_seti(&in, "rtpTime", 123);
        wire_dict_set_nonint(&in, "mediaTimeValue");
        wire_dict_seti(&in, "mediaTimeScale", 48000);
        assert(spa103_read_transport_time(&in, "rtpTime", "mediaTimeValue", "mediaTimeScale", &tt) == 0);
        assert(memcmp(&tt, &sentinel, sizeof(tt)) == 0);
        /* INT32_MAX scale accepted. */
        memset(&in, 0, sizeof(in));
        wire_dict_seti(&in, "mediaTimeValue", INT32_MAX);
        wire_dict_seti(&in, "mediaTimeScale", INT32_MAX);
        assert(spa103_read_transport_time(&in, "rtpTime", "mediaTimeValue", "mediaTimeScale", &tt) == 1);
        assert(tt.valid && tt.mediaTimeScale == INT32_MAX && tt.rtpTime == 48000);
        /* Mixed media keys + out-of-range rtpTime derives rtpTime instead of wrapping. */
        memset(&in, 0, sizeof(in));
        wire_dict_seti(&in, "mediaTimeValue", 96000);
        wire_dict_seti(&in, "mediaTimeScale", 48000);
        wire_dict_seti(&in, "rtpTime", -1);
        assert(spa103_read_transport_time(&in, "rtpTime", "mediaTimeValue", "mediaTimeScale", &tt) == 1);
        assert(tt.rtpTime == 96000);
        in.vals[2] = INT64_C(0x100000000);
        assert(spa103_read_transport_time(&in, "rtpTime", "mediaTimeValue", "mediaTimeScale", &tt) == 1);
        assert(tt.rtpTime == 96000);
    }

    /* 5. spa103_set_transport_time emits strictly one active variant. */
    memset(&out, 0, sizeof(out));
    memset(&tt, 0, sizeof(tt));
    tt.valid = 1; tt.rtpTime = 99; tt.mediaTimeValue = 192000; tt.mediaTimeScale = 48000;
    assert(spa103_set_transport_time(&out, "firstAvailableSampleTS",
                                     "firstAvailableMediaTimeValue",
                                     "firstAvailableMediaTimeScale", &tt) == 0);
    assert(out.count == 2);
    assert(!wire_has_key(&out, "firstAvailableSampleTS", NULL));
    assert(wire_has_key(&out, "firstAvailableMediaTimeValue", &v) && v == 192000);
    assert(wire_has_key(&out, "firstAvailableMediaTimeScale", &v) && v == 48000);

    memset(&out, 0, sizeof(out));
    tt.mediaTimeScale = 0; tt.rtpTime = INT64_C(0xdeadbeef);
    assert(spa103_set_transport_time(&out, "firstAvailableSampleTS",
                                     "firstAvailableMediaTimeValue",
                                     "firstAvailableMediaTimeScale", &tt) == 0);
    assert(out.count == 1);
    assert(wire_has_key(&out, "firstAvailableSampleTS", &v) && v == INT64_C(0xdeadbeef));
    /* spa103_response_set_i64 propagates CFDictionarySetInt64 OSStatus errors. */
    wire_seti_rc = -6728;
    assert(spa103_response_set_i64(&out, "status", 0) == -1);
    wire_seti_rc = 0;

    /* 6. Fallback network time uses Unix 1970 epoch and 2^-64 fraction scale. */
    assert(clock_gettime(CLOCK_REALTIME, &now) == 0);
    spa103_make_fallback_network_time_at(&nt0, 0);
    spa103_make_fallback_network_time_at(&nt1, 500);
    assert(nt0.valid && nt1.valid);
    assert(nt0.secs >= (int64_t)(int32_t)(uint32_t)now.tv_sec - 2 &&
           nt0.secs <= (int64_t)(int32_t)(uint32_t)now.tv_sec + 2);
    /* Adding 500 ms changes the fractional second by ~0.5 * 2^64 (not 0.5 * 2^32). */
    {
        uint64_t f0 = (uint64_t)nt0.frac, f1 = (uint64_t)nt1.frac;
        uint64_t df = f1 - f0;
        uint64_t half = UINT64_C(1) << 63;
        uint64_t tol = UINT64_C(1) << 61; /* +/- 125 ms scheduling slack */
        assert(df >= half - tol && df <= half + tol);
    }

    /* 7. Live SETRATEANCHORTIME rate=1 (media-only) and rate=0 (firstAvailable* reply). */
    {
        const spa103_private_profile_t *profile = spa103_private_profile();
        unsigned char *alloc = calloc(1, 0x2210);
        const unsigned char body = 0;
        const void *body_ptr = &body;
        uint32_t body_len = 1;
        unsigned char *req;
        spa_cf_create_plist_bytes_t prev_plist = spa103_cf_create_plist_bytes;
        assert(alloc && profile);
        req = alloc + ((sizeof(void *) - profile->httpBodyPointerOffset % sizeof(void *)) % sizeof(void *));
        memcpy(req + profile->httpBodyPointerOffset, &body_ptr, sizeof(body_ptr));
        memcpy(req + profile->httpBodyLengthOffset, &body_len, sizeof(body_len));
        spa103_cf_create_plist_bytes = wire_create_plist;
        void *session = empty_clock_session();
        set_generation_fixture(900, 900, session, 0);
        pthread_mutex_lock(&spa103_render.lock);
        spa103_render.haveCommittedRTP = 0;
        spa103_render.framesOut = 0;
        spa103_render.fill = 0;
        pthread_mutex_unlock(&spa103_render.lock);
        pthread_mutex_lock(&spa103_lock);
        memset(&spa103_receiver.anchor, 0, sizeof(spa103_receiver.anchor));
        memset(&spa103_receiver.firstAudible, 0, sizeof(spa103_receiver.firstAudible));
        pthread_mutex_unlock(&spa103_lock);
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "rate", 1);
        wire_dict_seti(&wire_req_dict, "mediaTimeValue", 96000);
        wire_dict_seti(&wire_req_dict, "mediaTimeScale", 48000);
        wire_dict_seti(&wire_req_dict, "firstAudibleMediaTimeValue", 144000);
        wire_dict_seti(&wire_req_dict, "firstAudibleMediaTimeScale", 48000);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_SET_RATE_ANCHOR,
                                               "SETRATEANCHORTIME") == 0);
        assert(spa103_receiver.anchor.valid && spa103_receiver.anchor.mediaTimeValue == 96000);
        assert(spa103_receiver.firstAudible.valid &&
               spa103_receiver.firstAudible.mediaTimeValue == 144000);
        send_playback_update(MSG_DIR_INCOMING, 0, 1);

        wire_resp_sent = 0;
        memset(&wire_resp_dict, 0, sizeof(wire_resp_dict));
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "rate", 0);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_SET_RATE_ANCHOR,
                                               "SETRATEANCHORTIME") == 0);
        assert(spa_rt_playback_status == SPA_NP_UNKNOWN);
        assert(wire_resp_sent == 1);
        assert(!wire_has_key(&wire_resp_dict, "rtpTime", NULL));
        assert(!wire_has_key(&wire_resp_dict, "mediaTimeValue", NULL));
        assert(!wire_has_key(&wire_resp_dict, "mediaTimeScale", NULL));
        assert(wire_has_key(&wire_resp_dict, "firstAvailableMediaTimeValue", &v) && v == 96000);
        assert(wire_has_key(&wire_resp_dict, "firstAvailableMediaTimeScale", &v) && v == 48000);
        assert(!wire_has_key(&wire_resp_dict, "firstAvailableSampleTS", NULL));

        /* 7b. SETRATEANCHORTIME rate=1 with invalid anchor still parses firstAudible & networkTime. */
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "rate", 1);
        wire_dict_seti(&wire_req_dict, "mediaTimeValue", 10);
        wire_dict_seti(&wire_req_dict, "mediaTimeScale", 0);
        wire_dict_seti(&wire_req_dict, "firstAudibleMediaTimeValue", 240000);
        wire_dict_seti(&wire_req_dict, "firstAudibleMediaTimeScale", 48000);
        wire_dict_seti(&wire_req_dict, "networkTimeSecs", 1700000000);
        wire_dict_seti(&wire_req_dict, "networkTimeFrac", 12345);
        wire_dict_seti(&wire_req_dict, "networkTimeTimelineID", 7);
        wire_dict_seti(&wire_req_dict, "networkTimeFlags", 3);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_SET_RATE_ANCHOR,
                                               "SETRATEANCHORTIME") == 0);
        /* Invalid anchor in rate=1 must NOT overwrite the existing valid type-2 anchor. */
        assert(spa103_receiver.anchor.valid && spa103_receiver.anchor.mediaTimeValue == 96000 &&
               spa103_receiver.anchor.mediaTimeScale == 48000);
        assert(spa103_receiver.firstAudible.valid &&
               spa103_receiver.firstAudible.mediaTimeValue == 240000);
        assert(spa103_receiver.networkTime.valid &&
               spa103_receiver.networkTime.secs == 1700000000 &&
               spa103_receiver.networkTime.timelineID == 7);

        /* 7c. RTP-only SETRATEANCHORTIME rate=0 stays type 1 (firstAvailableSampleTS) both idle & live. */
        pthread_mutex_lock(&spa103_lock);
        spa103_receiver.packetFormatAPAP = 0;
        pthread_mutex_unlock(&spa103_lock);
        pthread_mutex_lock(&spa103_render.lock);
        spa103_render.packetFormatAPAP = 0;
        pthread_mutex_unlock(&spa103_render.lock);
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "rate", 1);
        wire_dict_seti(&wire_req_dict, "rtpTime", INT64_C(0x12345678));
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_SET_RATE_ANCHOR,
                                               "SETRATEANCHORTIME") == 0);
        wire_resp_sent = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "rate", 0);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_SET_RATE_ANCHOR,
                                               "SETRATEANCHORTIME") == 0);
        assert(wire_resp_sent == 1 && wire_resp_dict.count == 1);
        assert(wire_has_key(&wire_resp_dict, "firstAvailableSampleTS", &v) &&
               v == INT64_C(0x12345678));
        pthread_mutex_lock(&spa103_render.lock);
        spa103_render.haveCommittedRTP = 1;
        spa103_render.lastCommittedRTP = 0x12346000u;
        spa103_render.lastCommitNs = UINT64_MAX;
        spa103_render.framesOut = 1024u;
        spa103_render.qsaDrained = 1;
        spa103_render.packetFormatAPAP = 0;
        memset(&spa103_render.apapSeed, 0, sizeof(spa103_render.apapSeed));
        pthread_mutex_unlock(&spa103_render.lock);
        wire_resp_sent = 0;
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_SET_RATE_ANCHOR,
                                               "SETRATEANCHORTIME") == 0);
        assert(wire_resp_sent == 1 && wire_resp_dict.count == 1);
        assert(wire_has_key(&wire_resp_dict, "firstAvailableSampleTS", &v) &&
               v == INT64_C(0x12346000));
        assert(!wire_has_key(&wire_resp_dict, "firstAvailableMediaTimeValue", NULL));

        /* 7d. SETRATE / GETANCHOR respect packetFormatAPAP (type 1 vs type 2), live RTP, apapSeed,
         *     and saturating int64 mediaTimeValue addition. */
        {
            spa_up_ticks_t prev_up = spa103_up_ticks;
            spa103_up_ticks = NULL;
            pthread_mutex_lock(&spa103_lock);
            memset(&spa103_receiver.anchor, 0, sizeof(spa103_receiver.anchor));
            memset(&spa103_receiver.networkTime, 0, sizeof(spa103_receiver.networkTime));
            spa103_receiver.packetFormatAPAP = 0;
            pthread_mutex_unlock(&spa103_lock);
            /* Live RTP without baseAnchor on bufa -> type 1 rtpTime (0x12346000 - 1024 = 0x12345c00
             * because qsaDrained=0 and lastCommitNs is pinned to UINT64_MAX -> qsaFrames == 1024). */
            pthread_mutex_lock(&spa103_render.lock);
            spa103_render.qsaDrained = 0;
            pthread_mutex_unlock(&spa103_render.lock);
            wire_resp_sent = 0;
            memset(&wire_req_dict, 0, sizeof(wire_req_dict));
            wire_dict_seti(&wire_req_dict, "rate", 1);
            assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_SET_RATE,
                                                   "SETRATE") == 0);
            assert(wire_resp_sent == 1);
            assert(wire_has_key(&wire_resp_dict, "rtpTime", &v) && v == INT64_C(0x12345c00));
            assert(!wire_has_key(&wire_resp_dict, "mediaTimeValue", NULL));
            assert(wire_has_key(&wire_resp_dict, "networkTimeSecs", NULL));
            assert(wire_has_key(&wire_resp_dict, "status", &v) && v == 0);
            /* Live anchorless APAP with unwrapped apapSeed stays type 2 and preserves high 64-bit value. */
            pthread_mutex_lock(&spa103_lock);
            spa103_receiver.packetFormatAPAP = 1;
            pthread_mutex_unlock(&spa103_lock);
            pthread_mutex_lock(&spa103_render.lock);
            spa103_render.packetFormatAPAP = 1;
            spa103_render.apapSeed.valid = 1;
            spa103_render.apapSeed.rtpTime = INT64_C(0x12345c00);
            spa103_render.apapSeed.mediaTimeValue = INT64_C(5000000000000);
            spa103_render.apapSeed.mediaTimeScale = 48000;
            pthread_mutex_unlock(&spa103_render.lock);
            wire_resp_sent = 0;
            assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_GET_ANCHOR,
                                                   "GETANCHOR") == 0);
            assert(wire_resp_sent == 1);
            assert(!wire_has_key(&wire_resp_dict, "rtpTime", NULL));
            assert(wire_has_key(&wire_resp_dict, "mediaTimeValue", &v) &&
                   v == INT64_C(5000000000000));
            assert(wire_has_key(&wire_resp_dict, "mediaTimeScale", &v) && v == 48000);
            /* Live anchorless APAP without apapSeed still stays type 2 (liveRTP / 48000). */
            pthread_mutex_lock(&spa103_render.lock);
            memset(&spa103_render.apapSeed, 0, sizeof(spa103_render.apapSeed));
            pthread_mutex_unlock(&spa103_render.lock);
            wire_resp_sent = 0;
            assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_GET_ANCHOR,
                                                   "GETANCHOR") == 0);
            assert(wire_resp_sent == 1);
            assert(!wire_has_key(&wire_resp_dict, "rtpTime", NULL));
            assert(wire_has_key(&wire_resp_dict, "mediaTimeValue", &v) &&
                   v == INT64_C(0x12345c00));
            assert(wire_has_key(&wire_resp_dict, "mediaTimeScale", &v) && v == 48000);
            /* Extreme mediaTimeValue saturates instead of signed int64 overflow. */
            {
                spa103_transport_time_t hi, lo, snap;
                memset(&hi, 0, sizeof(hi));
                hi.valid = 1; hi.rtpTime = INT64_C(0x12345bff);
                hi.mediaTimeValue = INT64_MAX; hi.mediaTimeScale = 48000;
                assert(spa103_live_anchor_snapshot(900, &hi, 0, &snap, NULL) == 1);
                assert(snap.mediaTimeValue == INT64_MAX);
                lo = hi; lo.rtpTime = INT64_C(0x12345c01); lo.mediaTimeValue = INT64_MIN;
                assert(spa103_live_anchor_snapshot(900, &lo, 0, &snap, NULL) == 1);
                assert(snap.mediaTimeValue == INT64_MIN);
            }
            /* Idle anchorless: packetFormatAPAP=0 -> rtpTime=0; packetFormatAPAP=1 -> mediaTime 0/48000. */
            pthread_mutex_lock(&spa103_render.lock);
            spa103_render.haveCommittedRTP = 0;
            spa103_render.framesOut = 0;
            spa103_render.packetFormatAPAP = 0;
            pthread_mutex_unlock(&spa103_render.lock);
            pthread_mutex_lock(&spa103_lock);
            spa103_receiver.packetFormatAPAP = 0;
            pthread_mutex_unlock(&spa103_lock);
            wire_resp_sent = 0;
            assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_GET_ANCHOR,
                                                   "GETANCHOR") == 0);
            assert(wire_resp_sent == 1);
            assert(wire_has_key(&wire_resp_dict, "rtpTime", &v) && v == 0);
            assert(!wire_has_key(&wire_resp_dict, "mediaTimeScale", NULL));
            pthread_mutex_lock(&spa103_lock);
            spa103_receiver.packetFormatAPAP = 1;
            pthread_mutex_unlock(&spa103_lock);
            wire_resp_sent = 0;
            assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_GET_ANCHOR,
                                                   "GETANCHOR") == 0);
            assert(wire_resp_sent == 1);
            assert(!wire_has_key(&wire_resp_dict, "rtpTime", NULL));
            assert(wire_has_key(&wire_resp_dict, "mediaTimeValue", &v) && v == 0);
            assert(wire_has_key(&wire_resp_dict, "mediaTimeScale", &v) && v == 48000);
            spa103_up_ticks = prev_up;
        }

        /* 7e. FLUSHBUFFERED dispatch: RTP-only, media-only, invalid scale=0 + TS (200 no-op), empty (400). */
        wire_last_status = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushUntilTS", INT64_C(0x2000));
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 200);
        assert(spa103_receiver.anchor.valid && spa103_receiver.anchor.rtpTime == 0x2000 &&
               spa103_receiver.anchor.mediaTimeScale == 0);
        wire_last_status = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeValue", 48000);
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeScale", 48000);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 200 && spa103_receiver.anchor.mediaTimeValue == 48000);
        wire_last_status = 0; wire_resp_sent = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushUntilTS", INT64_C(0x9999));
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeValue", 1);
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeScale", 0);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 200 && wire_resp_sent == 0);
        assert(spa103_receiver.anchor.mediaTimeValue == 48000);
        /* Malformed non-zero scales / missing value / non-numeric value reject with 400. */
        wire_last_status = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeValue", 1);
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeScale", -1);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 400);
        wire_last_status = 0;
        wire_req_dict.vals[1] = (int64_t)INT32_MAX + 1;
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 400);
        wire_last_status = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeScale", 48000);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 400);
        wire_last_status = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_set_nonint(&wire_req_dict, "flushUntilMediaTimeValue");
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeScale", 0);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 400);
        /* Half-present scale=0 (missing value) and malformed opposite side reject with 400. */
        wire_last_status = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeScale", 0);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 400);
        wire_last_status = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushFromMediaTimeValue", 0);
        wire_dict_seti(&wire_req_dict, "flushFromMediaTimeScale", 0);
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeValue", 1);
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeScale", -1);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 400);
        wire_last_status = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushFromMediaTimeValue", 0);
        wire_dict_seti(&wire_req_dict, "flushFromMediaTimeScale", 0);
        wire_dict_seti(&wire_req_dict, "flushUntilTS", -1);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 400);
        /* Both sides explicit scale=0 -> 200 no-op. */
        wire_last_status = 0; wire_resp_sent = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushFromMediaTimeValue", 0);
        wire_dict_seti(&wire_req_dict, "flushFromMediaTimeScale", 0);
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeValue", 0);
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeScale", 0);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 200 && wire_resp_sent == 0);
        /* Sequence-only prefix flush clears stale receiver anchor (L2). */
        assert(spa103_receiver.anchor.valid);
        wire_last_status = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushUntilSeq", 1234);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 200 && !spa103_receiver.anchor.valid);
        /* Empty FLUSH -> 400. */
        wire_last_status = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 400);

        /* 7f. Negative mediaTimeValue exact floor mod 2^32 (M2), idle apapSeed (L1),
         *     and SETRATEANCHORTIME rate=0 OOM -> 500 (L3). */
        assert(spa103_media_time_to_rtp(-48000, 48000) == INT64_C(0xffff4480));
        assert(spa103_media_time_to_rtp(-1, 48000) == INT64_C(0xffffffff));
        assert(spa103_media_time_to_rtp(-1, INT32_MAX) == INT64_C(0xffffffff));
        assert(spa103_media_time_to_rtp(INT64_MIN, 48000) == 0);
        assert(spa103_media_time_to_rtp(INT64_MIN, INT32_MAX) == INT64_C(0xfffe88ff));
        pthread_mutex_lock(&spa103_lock);
        memset(&spa103_receiver.anchor, 0, sizeof(spa103_receiver.anchor));
        spa103_receiver.packetFormatAPAP = 1;
        pthread_mutex_unlock(&spa103_lock);
        pthread_mutex_lock(&spa103_render.lock);
        spa103_render.haveCommittedRTP = 0;
        spa103_render.framesOut = 0;
        spa103_render.fill = 0;
        spa103_render.packetFormatAPAP = 1;
        spa103_render.apapSeed.valid = 1;
        spa103_render.apapSeed.rtpTime = 48000;
        spa103_render.apapSeed.mediaTimeValue = INT64_C(9000000000);
        spa103_render.apapSeed.mediaTimeScale = 48000;
        pthread_mutex_unlock(&spa103_render.lock);
        {
            spa103_transport_time_t snap;
            int isLive = -1;
            assert(spa103_live_anchor_snapshot(900, &spa103_receiver.anchor, 0, &snap, &isLive) == 1);
            assert(isLive == 0 && snap.valid && snap.mediaTimeValue == INT64_C(9000000000));
        }
        wire_last_status = 0; wire_resp_sent = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "rate", 0);
        wire_seti_rc = -6728;
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_SET_RATE_ANCHOR,
                                               "SETRATEANCHORTIME") == 0);
        wire_seti_rc = 0;
        assert(wire_last_status == 500 && wire_resp_sent == 0);

        spa103_cf_create_plist_bytes = prev_plist;
        pthread_mutex_lock(&spa103_lock);
        spa103_receiver.session = NULL;
        spa103_receiver.generation = 0;
        spa103_receiver.sequence = 0;
        spa103_receiver.packetFormatAPAP = 0;
        spa103_receiver.rate = 0;
        memset(&spa103_receiver.anchor, 0, sizeof(spa103_receiver.anchor));
        memset(&spa103_receiver.firstAudible, 0, sizeof(spa103_receiver.firstAudible));
        memset(&spa103_receiver.networkTime, 0, sizeof(spa103_receiver.networkTime));
        pthread_mutex_unlock(&spa103_lock);
        pthread_mutex_lock(&spa103_render.lock);
        spa103_render.generation = 0;
        spa103_render.haveCommittedRTP = 0;
        spa103_render.lastCommittedRTP = 0;
        spa103_render.lastCommitNs = 0;
        spa103_render.qsaDrained = 1;
        spa103_render.framesOut = 0;
        spa103_render.fill = 0;
        spa103_render.packetFormatAPAP = 0;
        memset(&spa103_render.apapSeed, 0, sizeof(spa103_render.apapSeed));
        pthread_mutex_unlock(&spa103_render.lock);
        wire_last_status = 0;
        free(session);
        free(alloc);
    }

    cfa_str = prev_str; cfa_rel = prev_rel;
    cfa_dictm = prev_dictm; cfa_dictget = prev_get; cfa_dictgeti = prev_geti; cfa_dictseti = prev_seti;
    spa103_http_set_plist_response = prev_set_pl;
    spa103_http_send_response = prev_send;
    spa103_http_init_response = prev_init;
    puts("audio_interposer_test: type-103 transport-time & fallback networkTime PASS");
}

static void step1_bounded_flush_cursor_and_qsa_cut_tests(void)
{
    const size_t P = SPA_PCM_SINK_PERIOD_FRAMES;
    const size_t cap = spa103_ring_frames();
    const uint32_t B = 96000u;
    int32_t *in100 = calloc(P * 6u, sizeof(int32_t));
    int32_t *in101 = calloc(P * 6u, sizeof(int32_t));
    int32_t *in102 = calloc(P * 6u, sizeof(int32_t));
    int32_t *out = calloc(1024u * 6u, sizeof(int32_t));
    spa_apap_flush_range_t range;
    spa103_transport_time_t baseAnchor, snap;
    int drainsBefore, preparesBefore, isLive = 0;
    size_t i;

    assert(in100 && in101 && in102 && out && cap >= 4u * P);
    for (i = 0; i < P * 6u; i++) {
        in100[i] = 1000000;
        in101[i] = 2000000;
        in102[i] = -4000000;
    }

    void *session = empty_clock_session();
    set_generation_fixture(950, 950, session, 1);
    pthread_mutex_lock(&spa103_render.lock);
    spa103_render.state = SPA_103_RENDER_RUNNING;
    spa103_render.outputChannels = 6u;
    spa103_render.ring = calloc(cap * 6u, sizeof(int32_t));
    spa103_render.ringSequence = calloc(cap, sizeof(uint32_t));
    spa103_render.ringRTP = calloc(cap, sizeof(uint32_t));
    spa103_render.ringSampleOffset = calloc(cap, sizeof(uint32_t));
    spa103_render.ringMediaValid = calloc(cap, sizeof(uint8_t));
    assert(spa103_render.ring && spa103_render.ringSequence && spa103_render.ringRTP &&
           spa103_render.ringSampleOffset && spa103_render.ringMediaValid);
    spa103_render.head = cap - P / 2u; /* force ring wrap */
    spa103_render.fill = 0;
    spa103_render.reservedReadFrames = 0;
    spa103_render.qsaCutPendingGen = 0;
    spa103_render.qsaCutPendingCount = 0;
    spa103_render.primed = 1;
    spa103_render.primeTargetFrames = spa103_prime_frames();
    spa103_render.rampFrames = 0;
    spa103_render.rampPos = 0;
    spa103_render.framesOut = 0;
    spa103_render.haveCommittedRTP = 0;
    spa103_render.currentPacketRTP = 0;
    spa103_render.inPacketOffset = 0;
    spa103_render.lastCommittedRTP = 0;
    spa103_render.qsaDrained = 1;
    spa103_render.haveExtensionMediaKind = 1;
    spa103_render.haveExtensionLoudness = 1;
    spa_apap_lifecycle_init(&spa103_render.lifecycle, 256u * 1024u);
    spa_apap_lifecycle_set_rate(&spa103_render.lifecycle, 1);

    /* 1. Bounded flush removing [101,101] preserves primed=1 and delivers 100 then 102 with no pause. */
    spa103_ring_push_locked(in100, P, 100u, B);
    spa103_ring_push_locked(in101, P, 101u, B + (uint32_t)P);
    spa103_ring_push_locked(in102, P, 102u, B + 2u * (uint32_t)P);
    pthread_mutex_unlock(&spa103_render.lock);

    memset(&spa_pcm_sink.route, 0, sizeof(spa_pcm_sink.route));
    spa_pcm_sink.handle = &media_device;
    configure_ok();
    drainsBefore = native_drains;
    preparesBefore = native_prepares;
    memset(&range, 0, sizeof(range));
    range.have_from_sequence = range.have_until_sequence = 1;
    range.from_sequence = range.until_sequence = 101u;
    assert(spa103_render_flush(950u, &range) == 1);
    assert(spa103_render.primed == 1);
    assert(spa103_render.fill == 2u * P);
    assert(native_drains == drainsBefore && native_prepares == preparesBefore);

    /* No-hit bounded flush preserves extension metadata and prime target. */
    spa103_render.haveExtensionMediaKind = 1;
    spa103_render.haveExtensionLoudness = 1;
    range.from_sequence = range.until_sequence = 250u;
    assert(spa103_render_flush(950u, &range) == 1);
    assert(spa103_render.primed == 1 && spa103_render.fill == 2u * P);
    assert(spa103_render.haveExtensionMediaKind == 1 && spa103_render.haveExtensionLoudness == 1);

    /* Immediately playable without re-prime pause: period 100, then firstAvailable jumps over pruned 101 to 102. */
    assert(spa_buffered_pcm_peek(out, P, 6u) == P);
    assert(out[0] == 1000000 && out[P * 6u - 1u] == 1000000);
    assert(spa_buffered_pcm_commit(P, 6u) == P);
    assert(spa103_render.lastCommittedRTP == B + (uint32_t)P);
    assert(spa103_render.qsaDrained == 0);

    memset(&baseAnchor, 0, sizeof(baseAnchor));
    baseAnchor.valid = 1;
    baseAnchor.rtpTime = (int64_t)B;
    baseAnchor.mediaTimeValue = (int64_t)B;
    baseAnchor.mediaTimeScale = SPA_SR;
    /* Future availability H must report 102 (B + 2*P), NOT lastCommitted (B + P) inside the pruned hole. */
    assert(spa103_live_anchor_snapshot(950u, &baseAnchor, 1, &snap, &isLive) == 1);
    assert(isLive == 1 && snap.rtpTime == (int64_t)(B + 2u * (uint32_t)P));

    assert(spa_buffered_pcm_peek(out, P, 6u) == P);
    assert(out[0] == -4000000 && out[P * 6u - 1u] == -4000000);
    assert(spa_buffered_pcm_commit(P, 6u) == P);
    assert(spa103_render.fill == 0);

    /* 2. Bounded flush that empties a non-empty ring clears primed and arms reprime (no QSA drain). */
    pthread_mutex_lock(&spa103_render.lock);
    spa103_ring_push_locked(in100, P, 100u, B);
    spa103_render.primed = 1;
    pthread_mutex_unlock(&spa103_render.lock);
    range.from_sequence = 100u; range.until_sequence = 102u;
    assert(spa103_render_flush(950u, &range) == 1);
    assert(spa103_render.fill == 0 && spa103_render.primed == 0);
    assert(spa103_render.primeTargetFrames == spa103_reprime_frames());
    assert(native_drains == drainsBefore);

    /* Cold empty queue no-hit bounded flush preserves cold 400 ms primeTargetFrames. */
    spa103_render.primeTargetFrames = spa103_prime_frames();
    range.from_sequence = 300u; range.until_sequence = 305u;
    assert(spa103_render_flush(950u, &range) == 1);
    assert(spa103_render.primed == 0 && spa103_render.primeTargetFrames == spa103_prime_frames());

    /* 3. D=1024 NONE delay padding must NOT advance lastCommittedRTP; partial commit advances H accurately. */
    {
        float directIn[1024 * 6], directOut[1024 * 6], gain[1024];
        uint8_t outLane[1024], outValid[1024], outPruned[1024];
        uint32_t outSeq[1024], outRtp[1024], outOff[1024];
        int32_t pcm1024[1024 * 6];
        for (i = 0; i < 1024u; i++) gain[i] = 1.0f;
        memset(directIn, 0, sizeof(directIn));
        memset(pcm1024, 0, sizeof(pcm1024));
        pthread_mutex_lock(&spa103_render.lock);
        spa103_render.sessionDelayFrames = 1024u;
        spa103_height51_reset_locked(0);
        spa103_render.head = 0;
        spa103_render.fill = 0;
        spa103_render.primed = 1;
        spa103_render.haveCommittedRTP = 0;
        spa103_render.lastCommittedRTP = 0;
        spa103_render.framesOut = 0;
        spa103_render.qsaDrained = 1;
        spa103_qsa_spans_reset_locked();
        /* Block 1: emits 1024 frames of SPA_DELAY_LANE_NONE startup silence. */
        spa103_clock_advance_locked(directIn, 6u, 1024u, gain, (uint8_t)SPA_DELAY_LANE_DIRECT,
                                    100u, B, 0u, directOut, NULL, outLane, outSeq, outRtp,
                                    outOff, outValid, outPruned);
        assert(outLane[0] == (uint8_t)SPA_DELAY_LANE_NONE && outValid[0] == 0u);
        spa103_ring_push_tagged_locked(pcm1024, outSeq, outRtp, outOff, outValid, outPruned, 1024u);
        /* Block 2: emits real packet 100 (rtp=B, offset 0..1023, valid=1). */
        spa103_clock_advance_locked(directIn, 6u, 1024u, gain, (uint8_t)SPA_DELAY_LANE_DIRECT,
                                    101u, B + 1024u, 0u, directOut, NULL, outLane, outSeq, outRtp,
                                    outOff, outValid, outPruned);
        assert(outLane[0] == (uint8_t)SPA_DELAY_LANE_DIRECT && outValid[0] == 1u &&
               outSeq[0] == 100u && outRtp[0] == B && outOff[0] == 0u && outOff[1023] == 1023u);
        spa103_ring_push_tagged_locked(pcm1024, outSeq, outRtp, outOff, outValid, outPruned, 1024u);
        pthread_mutex_unlock(&spa103_render.lock);

        /* Before committing NONE, futureFirstAvailable skips NONE padding and sees real packet 100 @ B. */
        assert(spa103_live_anchor_snapshot(950u, &baseAnchor, 1, &snap, &isLive) == 1);
        assert(snap.rtpTime == (int64_t)B);

        /* Commit the 1024 NONE frames: must NOT mark haveCommittedRTP or advance media cursor. */
        assert(spa_buffered_pcm_peek(out, 1024u, 6u) == 1024u);
        assert(spa_buffered_pcm_commit(1024u, 6u) == 1024u);
        assert(spa103_render.haveCommittedRTP == 0);

        /* Partial commit of 768 frames of packet 100: cursor and H both move to B + 768,
         * and live GETANCHOR (futureFirstAvailable=0) with dtNs==0 skips NONE and reports B (NOT B-1024). */
        assert(spa_buffered_pcm_peek(out, P, 6u) == P);
        assert(spa_buffered_pcm_commit(P, 6u) == P);
        spa103_render.lastCommitNs = UINT64_MAX;
        assert(spa103_render.haveCommittedRTP == 1);
        assert(spa103_render.lastCommittedRTP == B + (uint32_t)P);
        assert(spa103_live_anchor_snapshot(950u, &baseAnchor, 1, &snap, &isLive) == 1);
        assert(snap.rtpTime == (int64_t)(B + (uint32_t)P));
        assert(spa103_live_anchor_snapshot(950u, &baseAnchor, 0, &snap, &isLive) == 1);
        assert(snap.rtpTime == (int64_t)B);

        /* Remaining 256 frames of packet 100 move lastCommittedRTP to exact B + 1024 (not B + 2048). */
        assert(spa_buffered_pcm_peek(out, 256u, 6u) == 256u);
        assert(spa_buffered_pcm_commit(256u, 6u) == 256u);
        assert(spa103_render.lastCommittedRTP == B + 1024u);

        /* I4: With ring empty and packet 101 still inside the D=1024 delay line, H sees B+1024! */
        assert(spa103_render.fill == 0);
        assert(spa103_live_anchor_snapshot(950u, &baseAnchor, 1, &snap, &isLive) == 1);
        assert(snap.rtpTime == (int64_t)(B + 1024u));
        spa103_render.sessionDelayFrames = 0u;
    }

    /* 3b. I2: Live GETANCHOR across a pruned hole and after pause drain never goes backwards or enters deleted audio. */
    {
        pthread_mutex_lock(&spa103_render.lock);
        spa103_render.head = 0;
        spa103_render.fill = 0;
        spa103_render.primed = 1;
        spa103_render.haveCommittedRTP = 0;
        spa103_render.lastCommittedRTP = 0;
        spa103_render.framesOut = 7680u; /* historical lifetime frames */
        spa103_render.qsaDrained = 1;
        spa103_qsa_spans_reset_locked();
        spa103_ring_push_locked(in100, P, 100u, B);
        spa103_ring_push_locked(in102, P, 102u, B + 2u * (uint32_t)P); /* 101 pruned */
        pthread_mutex_unlock(&spa103_render.lock);

        /* First P after drain: live GETANCHOR reports B (NOT B + P - 6144). */
        assert(spa_buffered_pcm_peek(out, P, 6u) == P);
        assert(spa_buffered_pcm_commit(P, 6u) == P);
        spa103_render.lastCommitNs = UINT64_MAX;
        assert(spa103_live_anchor_snapshot(950u, &baseAnchor, 0, &snap, &isLive) == 1);
        assert(snap.rtpTime == (int64_t)B);

        /* Commit 102 across the pruned 101 hole: live GETANCHOR still reports B (NOT B+P inside deleted 101). */
        assert(spa_buffered_pcm_peek(out, P, 6u) == P);
        assert(spa_buffered_pcm_commit(P, 6u) == P);
        spa103_render.lastCommitNs = UINT64_MAX;
        assert(spa103_live_anchor_snapshot(950u, &baseAnchor, 0, &snap, &isLive) == 1);
        assert(snap.rtpTime == (int64_t)B);

        /* Round 2 I2: after elapsed playback drains old spans, committing 102 again must NOT rewind to B. */
        pthread_mutex_lock(&spa103_render.lock);
        spa103_ring_push_locked(in102, P, 103u, B + 3u * (uint32_t)P);
        spa103_render.lastCommitNs = 1u; /* far in the past -> ages out all prior spans */
        pthread_mutex_unlock(&spa103_render.lock);
        assert(spa_buffered_pcm_peek(out, P, 6u) == P);
        assert(spa_buffered_pcm_commit(P, 6u) == P);
        spa103_render.lastCommitNs = UINT64_MAX;
        assert(spa103_live_anchor_snapshot(950u, &baseAnchor, 0, &snap, &isLive) == 1);
        assert(snap.rtpTime == (int64_t)(B + 3u * (uint32_t)P));
    }

    /* 3c. I4: Pruning apapSeed's owner with no surviving media must NOT advertise the pruned packet as available. */
    {
        pthread_mutex_lock(&spa103_render.lock);
        spa103_render.fill = 0;
        spa103_render.haveCommittedRTP = 0;
        spa103_render.framesOut = 0;
        spa103_render.packetFormatAPAP = 1;
        spa103_render.apapSeed.valid = 1;
        spa103_render.apapSeed.rtpTime = (int64_t)B;
        spa103_render.apapSeed.mediaTimeValue = (int64_t)B;
        spa103_render.apapSeed.mediaTimeScale = SPA_SR;
        spa103_render.apapSeedSeq = 100u;
        spa103_render.apapSeedPruned = 0;
        pthread_mutex_unlock(&spa103_render.lock);
        memset(&range, 0, sizeof(range));
        range.have_from_sequence = range.have_until_sequence = 1;
        range.from_sequence = range.until_sequence = 100u;
        assert(spa103_render_flush(950u, &range) == 1);
        assert(spa103_render.apapSeedPruned == 1);
        assert(spa103_live_anchor_snapshot(950u, NULL, 1, &snap, &isLive) == 0);
        spa103_render.packetFormatAPAP = 0;
        memset(&spa103_render.apapSeed, 0, sizeof(spa103_render.apapSeed));
        spa103_render.apapSeedPruned = 0;
    }

    /* 3d. I6: Pre-arrival bounded flush invalidates extension metadata on the actual late drop. */
    {
        uint32_t ep;
        pthread_mutex_lock(&spa103_render.lock);
        spa103_render.haveExtensionMediaKind = 1;
        spa103_render.haveExtensionLoudness = 1;
        pthread_mutex_unlock(&spa103_render.lock);
        memset(&range, 0, sizeof(range));
        range.have_from_sequence = range.have_until_sequence = 1;
        range.from_sequence = range.until_sequence = 210u;
        assert(spa103_render_flush(950u, &range) == 1);
        /* No packet dropped yet -> extension metadata preserved. */
        assert(spa103_render.haveExtensionMediaKind == 1 && spa103_render.haveExtensionLoudness == 1);
        ep = spa103_render.lifecycle.flush_epoch;
        /* Late arrival 210 hits the pending window -> dropped AND metadata invalidated. */
        assert(spa103_render_drop_for_flush(0, &ep, 210u, B + 8192u) == 1);
        assert(spa103_render.haveExtensionMediaKind == 0 && spa103_render.haveExtensionLoudness == 0);
    }

    /* 4. I5: Prefix FLUSH must NOT drain QSA while non-media (speech) owns the route (arms bufferedNeedsDiscard),
     *    failed native drain must NOT claim qsaDrained=1, and prefix cut blocks same-gen peek while in flight. */
    assert(spa_media_route_stock_begin_type(&spa_pcm_sink.route, &request_object,
                                            SPA_DIO_AUDIO_TYPE_SPEECH) == 1);
    drainsBefore = native_drains;
    preparesBefore = native_prepares;
    spa_pcm_sink.bufferedNeedsDiscard = 0;
    memset(&range, 0, sizeof(range));
    range.have_until_sequence = 1;
    range.until_sequence = 105u;
    assert(spa103_render_flush(950u, &range) == 1);
    assert(native_drains == drainsBefore && native_prepares == preparesBefore);
    assert(spa_pcm_sink.bufferedNeedsDiscard == 1);
    assert(spa103_render.qsaCutPendingCount == 0u && spa103_render.qsaCutPendingGen == 0u);
    assert(spa_media_route_stock_end(&spa_pcm_sink.route, &request_object, 0));
    spa_pcm_sink.route.reacquire_after_ns = 0;

    /* Failed native drain + failed fallback flush: must NOT mark qsaDrained=1 and must keep bufferedNeedsDiscard=1. */
    {
        int prevDrainRc = native_drain_rc;
        int prevFlushRc = native_flush_rc;
        int flushesBefore = native_flushes;
        drainsBefore = native_drains;
        spa103_render.qsaDrained = 0;
        spa_pcm_sink.bufferedNeedsDiscard = 0;
        native_drain_rc = -EIO;
        native_flush_rc = -EIO;
        assert(spa103_render_flush(950u, &range) == 1);
        assert(native_drains == drainsBefore + 1 && native_flushes == flushesBefore + 1);
        assert(spa103_render.qsaDrained == 0);
        assert(spa_pcm_sink.bufferedNeedsDiscard == 1);
        native_drain_rc = prevDrainRc;
        native_flush_rc = prevFlushRc;
        spa_pcm_sink.bufferedNeedsDiscard = 0;
    }

    {
        pthread_t worker;
        control_generation = 950u;
        test_flush_range = range;
        generation_pause_mutex = &spa_pcm_sink.ioLock;
        delay_at = 4; reached_delay = release_delay = 0;
        assert(!pthread_create(&worker, NULL, generation_flush_thread, NULL));
        wait_fault();
        /* Prefix flush has unlocked render.lock and is waiting on ioLock:
         * push a full primed survivor period into gen 950 -> peek MUST refuse. */
        pthread_mutex_lock(&spa103_render.lock);
        spa103_ring_push_locked(in102, P, 106u, B + 4096u);
        spa103_render.primed = 1;
        pthread_mutex_unlock(&spa103_render.lock);
        assert(spa_buffered_pcm_peek(out, P, 6u) == 0);
        release_fault();
        assert(!pthread_join(worker, NULL));
        generation_pause_mutex = NULL; delay_at = 0;
        assert(control_result == 1);
        assert(spa103_render.qsaCutPendingCount == 0u && spa103_render.qsaCutPendingGen == 0u);
        /* Once QSA cut completed, peek serves the survivor normally. */
        assert(spa_buffered_pcm_peek(out, P, 6u) == P);
        assert(spa_buffered_pcm_commit(P, 6u) == P);
    }

    /* 5. Wire tests: bounded FLUSH preserves anchor, I7 malformed lower side -> 400 (no prefix cut!),
     *    and I8 APAP RTP-only prefix normalizes next GETANCHOR reply to type 2. */
    {
        const spa103_private_profile_t *profile = spa103_private_profile();
        unsigned char *alloc = calloc(1, 0x2210);
        const unsigned char body = 0;
        const void *body_ptr = &body;
        uint32_t body_len = 1;
        unsigned char *req;
        uint32_t epBefore;
        int64_t v = 0;
        spa_cf_create_plist_bytes_t prev_plist = spa103_cf_create_plist_bytes;
        cf_dictgeti_t prev_geti = cfa_dictgeti;
        cf_dictget_t prev_get = cfa_dictget;
        cf_dictm_t prev_dictm = cfa_dictm;
        cf_dictseti_t prev_seti = cfa_dictseti;
        spa_http_init_response_t prev_init = spa103_http_init_response;
        spa_http_send_response_t prev_send = spa103_http_send_response;
        spa_http_set_plist_response_t prev_setpl = spa103_http_set_plist_response;

        assert(alloc && profile);
        req = alloc + ((sizeof(void *) - profile->httpBodyPointerOffset % sizeof(void *)) % sizeof(void *));
        memcpy(req + profile->httpBodyPointerOffset, &body_ptr, sizeof(body_ptr));
        memcpy(req + profile->httpBodyLengthOffset, &body_len, sizeof(body_len));
        spa103_cf_create_plist_bytes = wire_create_plist;
        cfa_dictgeti = wire_dict_geti;
        cfa_dictget = wire_dict_get;
        cfa_dictm = wire_dict_m;
        cfa_dictseti = wire_dict_seti;
        spa103_http_init_response = wire_init_resp;
        spa103_http_send_response = wire_send_resp;
        spa103_http_set_plist_response = wire_set_plist_resp;

        pthread_mutex_lock(&spa103_lock);
        spa103_receiver.packetFormatAPAP = 1;
        spa103_receiver.anchor.valid = 1;
        spa103_receiver.anchor.rtpTime = 96000;
        spa103_receiver.anchor.mediaTimeValue = 96000;
        spa103_receiver.anchor.mediaTimeScale = 48000;
        pthread_mutex_unlock(&spa103_lock);
        spa103_render.packetFormatAPAP = 1;

        epBefore = spa103_render.lifecycle.flush_epoch;
        wire_last_status = 0; wire_resp_sent = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushFromSeq", 101);
        wire_dict_seti(&wire_req_dict, "flushUntilSeq", 102);
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeValue", 192000);
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeScale", 48000);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 200 && wire_resp_sent == 1);
        assert(spa103_render.lifecycle.flush_epoch == epBefore + 1u);
        assert(spa103_receiver.anchor.valid &&
               spa103_receiver.anchor.mediaTimeValue == 96000 &&
               spa103_receiver.anchor.mediaTimeScale == 48000);

        /* I7: Malformed lower side (flushFromMediaTimeValue without Scale) + valid flushUntilSeq -> 400! */
        epBefore = spa103_render.lifecycle.flush_epoch;
        drainsBefore = native_drains;
        wire_last_status = 0; wire_resp_sent = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushFromMediaTimeValue", 100);
        wire_dict_seti(&wire_req_dict, "flushUntilSeq", 105);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 400 && wire_resp_sent == 0);
        assert(spa103_render.lifecycle.flush_epoch == epBefore);
        assert(native_drains == drainsBefore);
        assert(spa103_receiver.anchor.mediaTimeValue == 96000);

        /* I7: Out-of-range 25-bit seq and invalid mixed RTP (-1 or 2^32) -> 400! */
        wire_last_status = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushUntilSeq", INT64_C(0x01000000));
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 400);
        wire_last_status = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushUntilTS", -1);
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeValue", 96000);
        wire_dict_seti(&wire_req_dict, "flushUntilMediaTimeScale", 48000);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 400);
        wire_last_status = 0;
        wire_req_dict.vals[0] = INT64_C(4294967296);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 400);

        /* I8: APAP hose receiving an RTP-only prefix FLUSH still emits type 2 mediaTime on next GETANCHOR. */
        wire_last_status = 0; wire_resp_sent = 0;
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "flushUntilTS", INT64_C(0x4000));
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_FLUSH,
                                               "FLUSHBUFFERED") == 0);
        assert(wire_last_status == 200);
        wire_resp_sent = 0;
        memset(&wire_resp_dict, 0, sizeof(wire_resp_dict));
        memset(&wire_req_dict, 0, sizeof(wire_req_dict));
        wire_dict_seti(&wire_req_dict, "rate", 1);
        assert(spa103_process_buffered_control(NULL, req, SPA103_CONTROL_GET_ANCHOR,
                                               "GETANCHOR") == 0);
        assert(wire_resp_sent == 1);
        assert(!wire_has_key(&wire_resp_dict, "rtpTime", NULL));
        assert(wire_has_key(&wire_resp_dict, "mediaTimeValue", &v) && v == INT64_C(0x4000));
        assert(wire_has_key(&wire_resp_dict, "mediaTimeScale", &v) && v == SPA_SR);

        spa103_cf_create_plist_bytes = prev_plist;
        cfa_dictgeti = prev_geti;
        cfa_dictget = prev_get;
        cfa_dictm = prev_dictm;
        cfa_dictseti = prev_seti;
        spa103_http_init_response = prev_init;
        spa103_http_send_response = prev_send;
        spa103_http_set_plist_response = prev_setpl;
        free(alloc);
    }

    spa_pcm_sink.handle = NULL;
    spa_pcm_sink.expandedParams = 0;
    spa_pcm_sink.paramsState = SPA_PCM_PARAMS_UNKNOWN;
    spa_pcm_sink.bufferedNeedsDiscard = 0;
    pthread_mutex_lock(&spa103_lock);
    spa103_receiver.session = NULL;
    spa103_receiver.generation = 0;
    spa103_receiver.sequence = 0;
    spa103_receiver.rate = 0;
    spa103_receiver.packetFormatAPAP = 0;
    memset(&spa103_receiver.anchor, 0, sizeof(spa103_receiver.anchor));
    memset(&spa103_receiver.firstAudible, 0, sizeof(spa103_receiver.firstAudible));
    memset(&spa103_receiver.networkTime, 0, sizeof(spa103_receiver.networkTime));
    pthread_mutex_unlock(&spa103_lock);
    free(session);
    spa_apap_lifecycle_dispose(&spa103_render.lifecycle);
    free(spa103_render.ring); spa103_render.ring = NULL;
    free(spa103_render.ringSequence); spa103_render.ringSequence = NULL;
    free(spa103_render.ringRTP); spa103_render.ringRTP = NULL;
    free(spa103_render.ringSampleOffset); spa103_render.ringSampleOffset = NULL;
    free(spa103_render.ringMediaValid); spa103_render.ringMediaValid = NULL;
    spa103_render.generation = 0;
    spa103_render.state = 0;
    spa103_render.packetFormatAPAP = 0;
    spa103_qsa_spans_reset_locked();
    free(in100); free(in101); free(in102); free(out);
    puts("audio_interposer_test: step1 bounded flush, delay/NONE cursor, H availability and QSA cut PASS");
}

static int fake_stock_codec_create(const uint8_t *cookie, size_t cookieLength,
                                   spa_apac_decoder_t **out, uint32_t *ch,
                                   uint32_t *frameLen, uint32_t *sr)
{
    static int dummy;
    (void)cookie; (void)cookieLength;
    *out = (spa_apac_decoder_t *)&dummy;
    if (ch) *ch = 2u;
    if (frameLen) *frameLen = SPA_103_RENDER_FRAMES;
    if (sr) *sr = SPA_SR;
    return SPA_APAC_OK;
}

static int fake_stock_codec_decode_f32(spa_apac_decoder_t *dec,
                                       const uint8_t *packet, size_t length,
                                       float *out, size_t outCap,
                                       uint32_t *framesOut)
{
    size_t i, samples = SPA_103_RENDER_FRAMES * 2u;
    (void)dec; (void)packet; (void)length;
    assert(samples <= outCap);
    for (i = 0; i < samples; i++) out[i] = 0.25f;
    *framesOut = SPA_103_RENDER_FRAMES;
    return SPA_APAC_OK;
}

static int fake_stock_codec_get_info(const spa_apac_decoder_t *dec,
                                     spa_apac_stream_info_t *info)
{
    (void)dec;
    memset(info, 0, sizeof(*info));
    info->channels = 2u;
    info->frameLength = SPA_103_RENDER_FRAMES;
    info->sampleRate = SPA_SR;
    return SPA_APAC_OK;
}

static void fake_stock_codec_noop(spa_apac_decoder_t *dec) { (void)dec; }

static size_t seal_test_apap_packet(const uint8_t key[SPA_APAP_KEY_SIZE],
                                    uint8_t *out, uint32_t seq, uint32_t rtp,
                                    const uint8_t *audio, size_t audioLen)
{
    uint8_t hdr[SPA_APAP_HEADER_SIZE];
    uint8_t nonce[SPA_APAP_NONCE_SIZE];
    uint8_t polyKey[64], zeros[64], mac[256];
    uint8_t *body = out + SPA_APAP_HEADER_SIZE;
    size_t macAt = 0, pad, i;

    memset(hdr, 0, sizeof(hdr));
    for (i = 0; i < 8u; i++)
        hdr[i] = (uint8_t)((uint64_t)rtp >> (56u - 8u * i));
    hdr[8] = (uint8_t)(SPA_SR >> 24);
    hdr[9] = (uint8_t)(SPA_SR >> 16);
    hdr[10] = (uint8_t)(SPA_SR >> 8);
    hdr[11] = (uint8_t)SPA_SR;
    hdr[12] = (uint8_t)(seq >> 16);
    hdr[13] = (uint8_t)(seq >> 8);
    hdr[14] = (uint8_t)seq;
    for (i = 0; i < sizeof(nonce); i++)
        nonce[i] = (uint8_t)(0x40u + i + (seq & 0xffu));

    memset(zeros, 0, sizeof(zeros));
    spa_chacha20_xor(key, nonce, 0, zeros, sizeof(zeros), polyKey);
    spa_chacha20_xor(key, nonce, 1, audio, audioLen, body);

    memcpy(mac + macAt, hdr + 4, 8u); macAt += 8u;
    memset(mac + macAt, 0, 8u); macAt += 8u;
    memcpy(mac + macAt, body, audioLen); macAt += audioLen;
    pad = audioLen & 15u;
    if (pad) { memset(mac + macAt, 0, 16u - pad); macAt += 16u - pad; }
    for (i = 0; i < 8u; i++) mac[macAt + i] = (uint8_t)((uint64_t)8u >> (8u * i));
    for (i = 0; i < 8u; i++) mac[macAt + 8u + i] = (uint8_t)((uint64_t)audioLen >> (8u * i));
    macAt += 16u;
    spa_poly1305_mac(polyKey, mac, macAt, body + audioLen);
    memcpy(body + audioLen + SPA_APAP_TAG_SIZE, nonce, sizeof(nonce));
    memcpy(out, hdr, sizeof(hdr));
    return SPA_APAP_HEADER_SIZE + audioLen + SPA_APAP_OVERHEAD;
}

static void stock_bounded_flush_backpressure_tests(void)
{
    static const spa_apac_codec_api_t fakeCodec = {
        sizeof(spa_apac_codec_api_t), SPA_APAC_CODEC_ABI_VERSION,
        fake_stock_codec_create, NULL, fake_stock_codec_decode_f32,
        fake_stock_codec_noop, fake_stock_codec_noop, fake_stock_codec_get_info
    };
    static const uint8_t kKey[SPA_APAP_KEY_SIZE] = {
        1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,
        17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32
    };
    static const uint8_t kAudio[16] = { 0x21, 0x00, 0x49, 0x90, 0x02, 0x19, 0x00, 0x23,
                                        0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    static int dummyDec;
    const size_t cap = spa103_ring_frames();
    const size_t high = spa103_high_frames();
    const size_t P = SPA_PCM_SINK_PERIOD_FRAMES;
    uint8_t pkt[SPA_APAP_HEADER_SIZE + sizeof(kAudio) + SPA_APAP_OVERHEAD];
    uint8_t qPlain[256];
    int32_t *fillBuf = calloc(high * 6u, sizeof(int32_t));
    int32_t *out = calloc(P * 6u, sizeof(int32_t));
    spa_apap_flush_range_t range;
    size_t pktLen;
    int droppedByFlush = -1;

    assert(fillBuf && out && cap > high + SPA_103_RENDER_FRAMES);
    set_generation_fixture(960, 960, &request_object, 1);
    pthread_mutex_lock(&spa103_lock);
    memcpy(spa103_receiver.shk, kKey, sizeof(kKey));
    spa103_receiver.packetFormatAPAP = 1;
    pthread_mutex_unlock(&spa103_lock);

    pthread_mutex_lock(&spa103_render.lock);
    spa103_render.state = SPA_103_RENDER_RUNNING;
    spa103_render.packetFormatAPAP = 1;
    spa103_render.outputChannels = 6u;
    spa103_render.decoderChannels = 2u;
    spa103_render.sourceChannels = 2u;
    spa103_render.sampleRate = SPA_SR;
    spa103_render.decodedPcmKind = SPA_DECODED_PCM_STEREO;
    spa103_render.codec = &fakeCodec;
    spa103_render.decoder = (spa_apac_decoder_t *)&dummyDec;
    spa103_render.cookieGeneration = spa103_receiver.cookieGeneration;
    spa103_render.haveCookieId = 0;
    spa103_render.sessionDelayFrames = 0u;
    spa103_render.ring = calloc(cap * 6u, sizeof(int32_t));
    spa103_render.ringSequence = calloc(cap, sizeof(uint32_t));
    spa103_render.ringRTP = calloc(cap, sizeof(uint32_t));
    spa103_render.ringSampleOffset = calloc(cap, sizeof(uint32_t));
    spa103_render.ringMediaValid = calloc(cap, sizeof(uint8_t));
    assert(spa103_render.ring && spa103_render.ringSequence && spa103_render.ringRTP &&
           spa103_render.ringSampleOffset && spa103_render.ringMediaValid);
    spa103_render.head = 0;
    spa103_render.fill = 0;
    spa103_render.reservedReadFrames = 0;
    spa103_render.primed = 1;
    spa103_render.primeTargetFrames = spa103_prime_frames();
    spa103_render.dropped = 0;
    spa103_render.haveLastSequence = 0;
    spa103_render.upmixResetPending = 0;
    spa_apap_lifecycle_init(&spa103_render.lifecycle, 256u * 1024u);
    spa_apap_lifecycle_set_rate(&spa103_render.lifecycle, 1);
    spa103_ring_push_locked(fillBuf, high, 5069999u, 3556277432u);
    pthread_mutex_unlock(&spa103_render.lock);

    /* Install a future bounded FLUSHBUFFERED (+37.4s .. +67.4s ahead, exact SQ5 log pattern). */
    memset(&range, 0, sizeof(range));
    range.have_from_sequence = 1; range.from_sequence = 5070782u;
    range.have_until_sequence = 1; range.until_sequence = 5072190u;
    range.have_from_rtp = 1; range.from_rtp = 3558072068u;
    range.have_until_rtp = 1; range.until_rtp = 3559514296u;
    assert(spa103_render_flush(960u, &range) == 1);
    assert(spa103_render.lifecycle.flush_pending == 1);
    assert(spa103_render.fill == high);

    /* Even with flush_pending==1, stock-owned receiver MUST stop reading at high water
     * instead of unpaced decoding into a full ring (which fast-forwarded the current song). */
    assert(spa103_render_stock_should_read() == 0);
    assert(spa103_render_fallback_pace() == 0);

    /* Stock QSA drains one 768-frame period -> fill drops below high water -> read opens. */
    assert(spa_buffered_pcm_peek(out, P, 6u) == P);
    assert(spa_buffered_pcm_commit(P, 6u) == P);
    assert(spa103_render_stock_should_read() == 1);

    /* Playable packet of current song BEFORE fromSeq: decoded cleanly, droppedByFlush==0,
     * zero ring drops, and high-water gate closes immediately again. */
    pktLen = seal_test_apap_packet(kKey, pkt, 5070000u, 3556278456u, kAudio, sizeof(kAudio));
    assert(spa103_receive_frame(pkt, pktLen, qPlain, sizeof(qPlain), &droppedByFlush) == 1);
    assert(droppedByFlush == 0);
    assert(spa103_render.dropped == 0);
    assert(spa103_render.fill == high - P + SPA_103_RENDER_FRAMES);
    assert(spa103_render_stock_should_read() == 0);

    /* Drain two periods so fill < high, then hit fromSeq..untilSeq: packet IS dropped by flush
     * (droppedByFlush==1), fill does not grow, and read stays open for wire-speed flush drain. */
    assert(spa_buffered_pcm_peek(out, P, 6u) == P);
    assert(spa_buffered_pcm_commit(P, 6u) == P);
    assert(spa_buffered_pcm_peek(out, P, 6u) == P);
    assert(spa_buffered_pcm_commit(P, 6u) == P);
    {
        size_t fillBefore = spa103_render.fill;
        assert(fillBefore < high);
        pktLen = seal_test_apap_packet(kKey, pkt, 5070782u, 3558072068u, kAudio, sizeof(kAudio));
        assert(spa103_receive_frame(pkt, pktLen, qPlain, sizeof(qPlain), &droppedByFlush) == 1);
        assert(droppedByFlush == 1);
        assert(spa103_render.fill == fillBefore);
        assert(spa103_render_stock_should_read() == 1);
    }

    /* Next song packet AFTER untilSeq clears pending flush and decodes cleanly (droppedByFlush==0). */
    pktLen = seal_test_apap_packet(kKey, pkt, 5072191u, 3385882191u, kAudio, sizeof(kAudio));
    assert(spa103_receive_frame(pkt, pktLen, qPlain, sizeof(qPlain), &droppedByFlush) == 1);
    assert(droppedByFlush == 0);
    assert(spa103_render.lifecycle.flush_pending == 0);
    assert(spa103_render.dropped == 0);

    /* Paused (rate=0) with a bounded flush: pre-range packet is queued with droppedByFlush==0
     * (keeps fallback pacing), in-range packet is dropped with droppedByFlush==1 (wire-speed). */
    assert(spa103_render_set_rate(960u, 0) == 1);
    assert(spa103_render_stock_should_read() == 1);
    assert(spa103_render_fallback_pace() == 1);
    memset(&range, 0, sizeof(range));
    range.have_from_sequence = 1; range.from_sequence = 5072200u;
    range.have_until_sequence = 1; range.until_sequence = 5072210u;
    assert(spa103_render_flush(960u, &range) == 1);
    pktLen = seal_test_apap_packet(kKey, pkt, 5072195u, 3385886287u, kAudio, sizeof(kAudio));
    assert(spa103_receive_frame(pkt, pktLen, qPlain, sizeof(qPlain), &droppedByFlush) == 1);
    assert(droppedByFlush == 0);
    assert(spa_pcm_source_should_pace(spa103_render_fallback_pace(), 0, droppedByFlush) == 1);
    pktLen = seal_test_apap_packet(kKey, pkt, 5072200u, 3385891407u, kAudio, sizeof(kAudio));
    assert(spa103_receive_frame(pkt, pktLen, qPlain, sizeof(qPlain), &droppedByFlush) == 1);
    assert(droppedByFlush == 1);
    assert(spa_pcm_source_should_pace(spa103_render_fallback_pace(), 0, droppedByFlush) == 0);

    /* Prefix-reset while playing clears ring -> stock read gate immediately opens for flush drain. */
    assert(spa103_render_set_rate(960u, 1) == 1);
    memset(&range, 0, sizeof(range));
    range.have_until_sequence = 1; range.until_sequence = 5072250u;
    assert(spa103_render_flush(960u, &range) == 1);
    assert(spa103_render.fill == 0 && spa103_render.primed == 0);
    assert(spa103_render_stock_should_read() == 1);
    pktLen = seal_test_apap_packet(kKey, pkt, 5072240u, 3385932367u, kAudio, sizeof(kAudio));
    assert(spa103_receive_frame(pkt, pktLen, qPlain, sizeof(qPlain), &droppedByFlush) == 1);
    assert(droppedByFlush == 1);

    /* Cleanup */
    pthread_mutex_lock(&spa103_lock);
    spa103_receiver.session = NULL;
    spa103_receiver.generation = 0;
    spa103_receiver.sequence = 0;
    spa103_receiver.packetFormatAPAP = 0;
    memset(spa103_receiver.shk, 0, sizeof(spa103_receiver.shk));
    pthread_mutex_unlock(&spa103_lock);
    spa_apap_lifecycle_dispose(&spa103_render.lifecycle);
    free(spa103_render.ring); spa103_render.ring = NULL;
    free(spa103_render.ringSequence); spa103_render.ringSequence = NULL;
    free(spa103_render.ringRTP); spa103_render.ringRTP = NULL;
    free(spa103_render.ringSampleOffset); spa103_render.ringSampleOffset = NULL;
    free(spa103_render.ringMediaValid); spa103_render.ringMediaValid = NULL;
    spa103_render.decoder = NULL;
    spa103_render.codec = NULL;
    spa103_render.generation = 0;
    spa103_render.state = 0;
    spa103_render.packetFormatAPAP = 0;
    spa103_qsa_spans_reset_locked();
    free(fillBuf); free(out);
    puts("audio_interposer_test: stock bounded-flush backpressure & per-packet flush drop PASS");
}

static void *blocked_decoder(void *unused)
{
    pthread_mutex_lock(&spa103_render.lock);
    fault_pause(1);
    pthread_mutex_unlock(&spa103_render.lock);
    pthread_mutex_lock(&spa103_lock);
    spa103_receiver.threadExited = 1;
    pthread_cond_broadcast(&spa103_cond);
    pthread_mutex_unlock(&spa103_lock);
    return NULL;
}

static int writer_started;

static void *waiting_stock_writer(void *unused)
{
    pthread_mutex_lock(&spa_pcm_sink.lock);
    pthread_mutex_lock(&fault_lock);
    writer_started = 1;
    pthread_cond_broadcast(&fault_cond);
    pthread_mutex_unlock(&fault_lock);
    assert(!spa_buffered_pcm_playing_channels());
    pthread_mutex_unlock(&spa_pcm_sink.lock);
    return NULL;
}

static void stop_quarantine(void)
{
    pthread_t writer;
    int32_t sample[2];
    alarm(5);
    set_generation_fixture(1, 1, &request_object, 1);
    spa103_receiver.threadCreated = 1;
    spa103_receiver.clientSock = spa103_receiver.controlClientSock = -1;
    delay_at = 1;
    assert(!pthread_create(&spa103_receiver.thread, NULL, blocked_decoder, NULL));
    wait_fault();
    assert(!pthread_create(&writer, NULL, waiting_stock_writer, NULL));
    pthread_mutex_lock(&fault_lock);
    while (!writer_started) pthread_cond_wait(&fault_cond, &fault_lock);
    pthread_mutex_unlock(&fault_lock);
    assert(spa103_stop_receiver(NULL, 1, 0) == -ETIMEDOUT);
    assert(!pthread_join(writer, NULL));
    assert(!spa_pcm_sink.transport.stopping && !spa103_receiver.joining);
    assert(spa103_receiver.stop && spa103_receiver.session == &request_object);
    assert(!spa_buffered_pcm_active() && !spa_buffered_pcm_channels());
    assert(!spa_buffered_pcm_playing_channels() && !spa_buffered_pcm_playing_fill(2));
    assert(!spa_buffered_pcm_pending(2) && !spa_buffered_pcm_peek(sample, 1, 2));
    spa103_render_arm_ramp(1);
    release_fault();
    pthread_mutex_lock(&spa103_lock);
    while (!spa103_receiver.threadExited) pthread_cond_wait(&spa103_cond, &spa103_lock);
    pthread_mutex_unlock(&spa103_lock);
    assert(!spa103_stop_receiver(NULL, 1, 0));
    assert(!spa103_receiver.session && !spa103_receiver.threadCreated);
    assert(spa103_lock_for_sink());
    pthread_mutex_unlock(&spa103_render.lock);
    alarm(0);
    puts("audio_interposer_test: stuck decoder timeout, stock audio and retry PASS");
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "stop-quarantine")) {
        stop_quarantine();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "mic-gain")) {
        mic_gain_fixture();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "sad-512")) {
        sad_512_cold_bootstrap_fixture();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "audio-cfg-trims")) {
        centre_management_fixture();
        audio_cfg_trims_fixture();
        nav_duck_wiring_fixture();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "scene-lookahead")) {
        scene_lookahead_fixture();
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "deva-policy")) {
        deva_policy_fixture(argv[2]);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "amp-policy")) {
        amplifier_policy_fixture(argv[2]);
        return 0;
    }
    assert(!setenv(SPA_AUDIO_EXTERNAL_AMP_ENV, "1", 1));
    assert(!setenv("AUDIO_SPATIAL", "1", 1));
    assert(argc <= 3);
    if (!private_profile_fixture(argc > 1 ? argv[1] : "us", argc > 2 ? argv[2] : "valid"))
        return 0;
    assert(spa_audio_config()->stereoUpmixBackend == SPA_STEREO_UPMIX_SCENE);
    assert(spa_audio_config()->stereoLfeAssist == 1);
    assert(spa_audio_config()->realtimeUpmix == 1);
    assert(spa_audio_config()->stereoLfeGainQ15 == SPA_STEREO_UPMIX_LFE_Q15_DEFAULT);
    assert(spa_audio_config()->voiceGainQ13 == SPA_VOICE_GAIN_Q13_DEFAULT);
    assert(spa_probe103_extra_index(SPA_APAC_48K_5_1) == SPA_AAC_LC_48K_STEREO);
    {
        struct spa_stereo_upmix_config ucfg;
        unsetenv(SPA_AUDIO_UPMIX_PROFILE_ENV);
        spa_stereo_upmix_default_config(&ucfg);
        spa_stereo_upmix_config_set_vehicle_scene(&ucfg);
        spa_env_upmix_profile(&ucfg, SPA_PCM_5_1_2_CHANNELS);
        assert(ucfg.profile == SPA_UPMIX_PROFILE_STOCK_51);
        assert(ucfg.output_channels == SPA_PCM_5_1_CHANNELS);
        assert(ucfg.scene.bleed_cancel > 0.14f && ucfg.scene.bleed_cancel < 0.16f);

        assert(!setenv(SPA_AUDIO_UPMIX_PROFILE_ENV, "clear_512", 1));
        spa_stereo_upmix_default_config(&ucfg);
        spa_stereo_upmix_config_set_vehicle_scene(&ucfg);
        spa_env_upmix_profile(&ucfg, SPA_PCM_5_1_CHANNELS);
        assert(ucfg.profile == SPA_UPMIX_PROFILE_CLEAR_512);
        assert(ucfg.output_channels == SPA_PCM_5_1_CHANNELS);
        assert(ucfg.scene.bleed_cancel == 0.0f);

        spa_stereo_upmix_default_config(&ucfg);
        spa_stereo_upmix_config_set_vehicle_scene(&ucfg);
        spa_env_upmix_profile(&ucfg, SPA_PCM_5_1_2_CHANNELS);
        assert(ucfg.profile == SPA_UPMIX_PROFILE_CLEAR_512);
        assert(ucfg.output_channels == SPA_PCM_5_1_2_CHANNELS);
        assert(ucfg.scene.bleed_cancel == 0.0f);

        assert(!setenv(SPA_AUDIO_UPMIX_PROFILE_ENV, "unknown_profile", 1));
        spa_stereo_upmix_default_config(&ucfg);
        spa_stereo_upmix_config_set_vehicle_scene(&ucfg);
        spa_env_upmix_profile(&ucfg, SPA_PCM_5_1_2_CHANNELS);
        assert(ucfg.profile == SPA_UPMIX_PROFILE_STOCK_51);
        assert(ucfg.output_channels == SPA_PCM_5_1_CHANNELS);
        unsetenv(SPA_AUDIO_UPMIX_PROFILE_ENV);
    }
    assert(!pipe(poll_pipe));
    qsa_transactions();
    buffered_audio_mode_tests();
    audio_setup_log_tests();
    setup_lifetime();
    stale_setup_generations();
    absent_cleanup_generation();
    control_generation_tests();
    teardown_scope_tests();
    buffered_contract_tests();
    speech_capture_latency_tests();
    real_sync_and_latency_tests();
    buffered_ramp_and_speech_recovery_tests();
    hmi_ack_sync_tests();
    type103_wire_protocol_tests();
    step1_bounded_flush_cursor_and_qsa_cut_tests();
    stock_bounded_flush_backpressure_tests();
    free(spa_pcm_sink.scratch);
    spa_pcm_sink.scratch = NULL; spa_pcm_sink.scratchBytes = 0;
    free(image_base);
    close(poll_pipe[0]); close(poll_pipe[1]);
    return 0;
}
