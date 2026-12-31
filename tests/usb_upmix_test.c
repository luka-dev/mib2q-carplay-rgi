/* hook/usb_upmix/usb_upmix.c against a fake libasound + deva: a 6-channel S32
 * device with 768-frame fragments that refuses anything else, seen through a
 * plugin layer that converts 2 channels to 6 the way libasound does.  The calls
 * follow libNmeAudioDevice.so: params, setup, params, setup, voice map, label,
 * then whole fragments, retried on EAGAIN. */
#include <assert.h>
#include <dlfcn.h>
#define RTLD_GROUP 0x0400                  /* QNX */
#define RTLD_WORLD 0x0800
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void *fake_dlsym(void *, const char *);
static int fake_dladdr(void *, Dl_info *);
static char dir[] = "/tmp/usb_upmix_test.XXXXXX";
static char level_path[64], state_path[64], log_path[64];
#define dlsym fake_dlsym
#define dladdr fake_dladdr
#define dlopen hook_dlopen
#define USB_UPMIX_LEVEL_FILE level_path
#define USB_UPMIX_STATE_FILE state_path
#define USB_UPMIX_LOG_FILE   log_path
#include "../hook/usb_upmix/usb_upmix.c"
int usb_upmix_stock;
#undef dlsym
#undef dladdr
#undef dlopen

enum { FRAG = 768 };

static struct {
    snd_pcm_channel_params_t p;      /* what the device was asked for last */
    int voices, native_voices, frame;
    int refuse_six, eagain, take_frames, write_calls, params_calls, set_voices, closed;
    int32_t taken[400000][6];
    unsigned char raw[1 << 20];
    size_t raw_len;
    int frames;
    unsigned char sad[24];
    int inner_ok;
} dev;
static snd_pcm_t pcm, other;
static const char *caller = "/mnt/app/armle/usr/lib/cinemo/libNmeAudioDevice.so";
static char ent1p[] = "ent1p", speech[] = "ann1p";

static int f_open(snd_pcm_t **h, char *n, int m) { (void)n; (void)m; *h = dev.closed ? &pcm : &pcm; return 0; }
static int f_info(snd_pcm_t *h, snd_pcm_channel_info_t *i)
{
    (void)h;
    i->min_voices = i->max_voices = dev.native_voices;
    i->min_rate = i->max_rate = 48000;
    i->formats = 1u << SND_PCM_SFMT_S32_LE;
    return 0;
}
static int bytes_of(int f) { return f == SND_PCM_SFMT_S16_LE ? 2 : f == SND_PCM_SFMT_S24_LE ? 3 : 4; }
static int f_params(snd_pcm_t *h, snd_pcm_channel_params_t *p)
{
    (void)h;
    dev.params_calls++;
    if (dev.refuse_six && p->format.voices == 6 && p->format.format == SND_PCM_SFMT_S32_LE) return -EINVAL;
    dev.p = *p;
    dev.frame = p->format.voices * bytes_of(p->format.format);
    return 0;
}
static int f_setup(snd_pcm_t *h, snd_pcm_channel_setup_t *s)
{
    (void)h;
    memset(s, 0, sizeof(*s));
    s->mode = dev.p.mode;
    s->format = dev.p.format;
    s->buf.block.frag_size = FRAG * dev.frame;
    s->buf.block.max_frag_size = (uint32_t)(FRAG * dev.frame);
    return 0;
}
static int f_getv(snd_pcm_t *h, int c, snd_pcm_voice_conversion_t *m)
{
    (void)h; (void)c;
    if (dev.p.format.voices == 6) return -ENOENT;
    m->app_voices = 2; m->hw_voices = 6;
    return 0;
}
static int f_setv(snd_pcm_t *h, int c, snd_pcm_voice_conversion_t *m) { (void)h; (void)c; (void)m; dev.set_voices++; return 0; }
static ssize_t f_write(snd_pcm_t *h, const void *b, size_t n)
{
    snd_pcm_channel_setup_t s;
    int frames;

    /* libasound asks for its own geometry through the PLT */
    s.channel = 0;
    assert(snd_pcm_plugin_setup(h, &s) == 0 && s.format.voices == dev.p.format.voices);
    dev.inner_ok++;
    dev.write_calls++;
    if (dev.eagain) { dev.eagain--; errno = EAGAIN; return -1; }
    frames = (int)n / dev.frame;
    if (dev.take_frames && frames > dev.take_frames) frames = dev.take_frames;
    if (dev.p.format.voices == 6) {
        assert(dev.frames + frames < 400000);
        memcpy(dev.taken[dev.frames], b, (size_t)frames * 24);
    } else if (dev.raw_len + n <= sizeof(dev.raw)) {
        memcpy(dev.raw + dev.raw_len, b, n);
        dev.raw_len += n;
    }
    dev.frames += frames;
    return frames * dev.frame;
}
static int f_status(snd_pcm_t *h, snd_pcm_channel_status_t *s)
{
    (void)h;
    s->status = SND_PCM_STATUS_RUNNING;
    s->scount = 0xfffffff0u; s->count = FRAG * dev.frame * 2; s->free = FRAG * dev.frame;
    return 0;
}
static int f_flush(snd_pcm_t *h, int c) { (void)h; (void)c; return 0; }
static int f_drain(snd_pcm_t *h) { (void)h; return 0; }
static int f_close(snd_pcm_t *h) { (void)h; dev.closed++; return 0; }
static int f_fd(snd_pcm_t *h, int c) { (void)h; (void)c; return 77; }
static int f_devctl(int fd, int cmd, void *d, size_t n, int *i)
{
    (void)i;
    if (fd != 77 || n != 24) return 0;
    if ((unsigned)cmd == SAD_SET) memcpy(dev.sad, d, 24);
    if ((unsigned)cmd == SAD_GET) memcpy(d, dev.sad, 24);
    return 0;
}
static int opened_flags;
static void *f_dlopen(const char *p, int f) { (void)p; opened_flags = f; return &dev; }
static const char *missing;
static void *fake_dlsym(void *h, const char *n)
{
    static const struct { const char *n; void *f; } t[] = {
        {"snd_pcm_open_name", (void *)f_open}, {"snd_pcm_plugin_params", (void *)f_params},
        {"snd_pcm_plugin_setup", (void *)f_setup}, {"snd_pcm_plugin_get_voice_conversion", (void *)f_getv},
        {"snd_pcm_plugin_set_voice_conversion", (void *)f_setv}, {"snd_pcm_plugin_write", (void *)f_write},
        {"snd_pcm_plugin_status", (void *)f_status}, {"snd_pcm_plugin_flush", (void *)f_flush},
        {"snd_pcm_plugin_playback_drain", (void *)f_drain}, {"snd_pcm_close", (void *)f_close},
        {"snd_pcm_channel_info", (void *)f_info}, {"snd_pcm_file_descriptor", (void *)f_fd},
        {"devctl", (void *)f_devctl}, {"dlopen", (void *)f_dlopen}};
    size_t i;
    (void)h;
    if (missing && !strcmp(missing, n)) return NULL;
    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) if (!strcmp(t[i].n, n)) return t[i].f;
    return NULL;
}
static int fake_dladdr(void *a, Dl_info *i) { (void)a; i->dli_fname = caller; return 1; }

static void put(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}
static char phase(void)
{
    char c = 0; FILE *f = fopen(state_path, "r");
    assert(f && fread(&c, 1, 1, f) == 1); fclose(f);
    return c;
}
static void level(const char *v)          /* a new inode, as the MMI writes it */
{
    static char tmp[80];
    snprintf(tmp, sizeof(tmp), "%s.n", level_path);
    put(tmp, v);
    assert(rename(tmp, level_path) == 0);
}

/* The player's own bookkeeping, and what it would do with wrong answers. */
static snd_pcm_t *h;
static int app_frame, app_frag;
static void configure(int voices, int fmt, int rate)
{
    snd_pcm_channel_params_t p;
    snd_pcm_channel_setup_t s;
    int pass;

    app_frame = voices * bytes_of(fmt);
    memset(&p, 0, sizeof(p));
    p.mode = SND_PCM_MODE_BLOCK;
    p.format.interleave = 1; p.format.format = fmt; p.format.rate = rate; p.format.voices = voices;
    p.buf.block.frag_size = 1536 * app_frame; p.buf.block.frags_min = 1; p.buf.block.frags_max = 3;
    for (pass = 0; pass < 2; pass++) {
        assert(snd_pcm_plugin_params(h, &p) == 0);
        memset(&s, 0, sizeof(s));
        assert(snd_pcm_plugin_setup(h, &s) == 0);
        assert(s.format.format == fmt && s.format.voices == voices && s.format.rate == rate);
        assert(s.buf.block.frag_size == FRAG * app_frame);
        p.buf.block.frag_size = s.buf.block.frag_size;
    }
    app_frag = s.buf.block.frag_size;
}
static void start(int voices, int fmt, int rate)
{
    assert(snd_pcm_open_name(&h, ent1p, SND_PCM_OPEN_PLAYBACK | 0x1000) == 0 && h == &pcm);
    configure(voices, fmt, rate);
}
static void label(unsigned char asad)
{
    unsigned char sad[24] = {0}, back[24];
    sad[1] = asad; sad[3] = 3;
    assert(devctl(77, (int)SAD_SET, sad, 24, NULL) == 0);
    assert(devctl(77, (int)SAD_GET, back, 24, NULL) == 0);
    assert(!memcmp(sad, back, 24));
}
static double tone(int n, double f) { return 0.4 * sin(2 * M_PI * f * n / 48000.0); }
/* L and R partly different; `at` counts frames */
static void fill(unsigned char *b, int fmt, int at)
{
    int i, c;
    for (i = 0; i < FRAG; i++)
        for (c = 0; c < 2; c++) {
            double v = c ? tone(at + i, 440) + 0.5 * tone(at + i, 1700) : tone(at + i, 440) + 0.5 * tone(at + i, 990);
            int32_t s = (int32_t)lrint(v * 2147483647.0);
            int k, w = bytes_of(fmt);
            for (k = 0; k < w; k++) b[(i * 2 + c) * w + k] = (unsigned char)((uint32_t)s >> (32 - 8 * w + 8 * k));
        }
}
static int pace_us;                       /* lets the mask worker keep up, as in real time */
static int play_at;
static void play(int fmt, int fragments)
{
    static unsigned char b[FRAG * 8];
    int n;
    for (n = 0; n < fragments; n++, play_at += FRAG) {
        int off = 0;
        if (pace_us) usleep((useconds_t)pace_us);
        fill(b, fmt, play_at);
        while (off < app_frag) {
            ssize_t r = snd_pcm_plugin_write(h, b + off, (size_t)(app_frag - off));
            if (r < 0) { assert(errno == EAGAIN); continue; }
            assert(r > 0 && r % app_frame == 0 && r <= app_frag - off);
            off += (int)r;
        }
    }
}
static double rms(int ch, int from)
{
    double s = 0; int i;
    for (i = from; i < dev.frames; i++) s += pow(dev.taken[i][ch] / 2147483648.0, 2);
    return sqrt(s / (dev.frames - from));
}
static void stop(void) { assert(snd_pcm_close(h) == 0 && !st.active && !st.tracked && !worker_started); }

int main(void)
{
    snd_pcm_channel_status_t s;
    snd_pcm_voice_conversion_t m;
    double rear16 = 0;
    int fmt;

    setvbuf(stdout, NULL, _IONBF, 0);
    dev.native_voices = 6;
    snprintf(level_path, sizeof(level_path), "%s/level", mkdtemp(dir));
    snprintf(state_path, sizeof(state_path), "%s/state", dir);
    snprintf(log_path, sizeof(log_path), "%s/log", dir);
    put(state_path, "s 1\n");

    /* the plugin must be able to see us; other libraries keep their flags */
    assert(hook_dlopen("/x/libNmeAudioDevice.so", 0x602) == &dev && opened_flags == 0xe02);
    assert(hook_dlopen("/x/libsqlite3_icu.so", 0x602) == &dev && opened_flags == 0x602);

    /* another caller's stream is not ours, and does not even set us up */
    caller = "/mnt/app/eso/bin/apps/media";
    assert(snd_pcm_open_name(&h, ent1p, SND_PCM_OPEN_PLAYBACK) == 0 && !st.tracked && st.ready == 0);
    caller = "/mnt/app/armle/usr/lib/cinemo/libNmeAudioDevice.so";

    /* both formats a stereo song can arrive in */
    for (fmt = SND_PCM_SFMT_S16_LE; fmt; fmt = fmt == SND_PCM_SFMT_S16_LE ? SND_PCM_SFMT_S24_LE : 0) {
        dev.frames = 0;
        dev.set_voices = 0;
        start(2, fmt, 48000);
        assert(st.ready == 1 && st.active == h && phase() == 'a');
        assert(dev.p.format.voices == 6 && dev.p.format.format == SND_PCM_SFMT_S32_LE);
        assert(dev.p.buf.block.frag_size == FRAG * 24);
        assert(snd_pcm_plugin_get_voice_conversion(h, 0, &m) == 0 && m.app_voices == 2 && m.hw_voices == 6);
        assert(snd_pcm_plugin_set_voice_conversion(h, 0, &m) == 0 && dev.set_voices == 0);
        label(0xc0);
        assert(dev.sad[1] == 0xfc && dev.sad[3] == 3);
        memset(&s, 0, sizeof(s));
        assert(snd_pcm_plugin_status(h, &s) == 0);
        assert(s.scount == (uint32_t)((uint64_t)0xfffffff0u * (unsigned)app_frame / 24) &&
               s.count == 2 * app_frag && s.free == app_frag);
        pace_us = 8000; play_at = 0;
        play(fmt, 120);
        pace_us = 0;
        assert(dev.frames == 120 * FRAG);
        printf("fmt %d: L %.3f R %.3f C %.3f LFE %.4f Ls %.3f Rs %.3f\n", fmt, rms(0, 48000), rms(1, 48000),
               rms(2, 48000), rms(3, 48000), rms(4, 48000), rms(5, 48000));
        assert(rms(0, 48000) > 0.1 && rms(1, 48000) > 0.1 && rms(4, 48000) > 0.005 && rms(5, 48000) > 0.005);
        if (fmt == SND_PCM_SFMT_S16_LE) rear16 = rms(4, 48000);
        else assert(fabs(rms(4, 48000) / rear16 - 1.0) < 0.05);     /* one renderer, two inputs */
        stop();
        assert(phase() == 'i');
    }

    /* a full device: the same samples come back, nothing is rendered twice */
    {
        static int32_t want[40 * FRAG][6];
        int run, i, c, worst = 0;
        level("0");                                  /* live Off below: plain, deterministic */
        for (run = 0; run < 2; run++) {
            static unsigned char b[FRAG * 4];
            int n;
            dev.frames = 0;
            level("1"); start(2, SND_PCM_SFMT_S16_LE, 48000);
            spa_stereo_upmix_force_dry(&upmix); level("0"); (void)read_level();
            for (n = 0; n < 40; n++) {
                int off = 0;
                if (run) { dev.eagain = n % 3; dev.take_frames = n % 2 ? 100 : 0; }
                fill(b, SND_PCM_SFMT_S16_LE, n * FRAG);
                while (off < app_frag) {
                    ssize_t r = snd_pcm_plugin_write(h, b + off, (size_t)(app_frag - off));
                    if (r > 0) off += (int)r;
                }
            }
            assert(dev.frames == 40 * FRAG);
            dev.take_frames = dev.eagain = 0;
            if (!run) memcpy(want, dev.taken, sizeof(want));
            stop();
        }
        for (i = 0; i < 40 * FRAG; i++) for (c = 0; c < 6; c++)
            if (abs(want[i][c] / 65536 - dev.taken[i][c] / 65536) > worst) worst = abs(want[i][c] / 65536 - dev.taken[i][c] / 65536);
        assert(worst == 0);
        assert(rms(0, 4096) > 0.1 && rms(4, 4096) == 0.0 && rms(2, 4096) == 0.0);
    }

    /* the level changes live, whatever the stream was opened with */
    {
        int from, params;
        level("0"); dev.frames = 0;
        start(2, SND_PCM_SFMT_S16_LE, 48000);
        assert(st.active == h && dev.p.format.voices == 6);
        label(0xc0);
        assert(dev.sad[1] == 0xfc);
        params = dev.params_calls;
        pace_us = 4000; play_at = 0;
        play(SND_PCM_SFMT_S16_LE, 40);
        assert(rms(0, 4096) > 0.1 && rms(2, 0) == 0.0 && rms(4, 0) == 0.0 && rms(5, 0) == 0.0);
        st.guard.disabled = 1;                       /* tripped earlier: asking again tries again */
        level("2"); play(SND_PCM_SFMT_S16_LE, 90);
        from = dev.frames; play(SND_PCM_SFMT_S16_LE, 40);
        assert(!st.guard.disabled && rms(4, from) > 0.005 && rms(5, from) > 0.005);
        level("0"); play(SND_PCM_SFMT_S16_LE, 90);
        from = dev.frames; play(SND_PCM_SFMT_S16_LE, 20);
        assert(rms(0, from) > 0.1 && rms(2, from) == 0.0 && rms(4, from) == 0.0);
        level("1"); assert(snd_pcm_plugin_playback_drain(h) == 0);     /* restarting the song */
        play(SND_PCM_SFMT_S16_LE, 90);
        from = dev.frames; play(SND_PCM_SFMT_S16_LE, 40);
        assert(rms(4, from) > 0.005 && dev.params_calls == params);    /* one stream throughout */
        pace_us = 0;
        stop();
    }

    /* seek: nothing of the old position plays afterwards */
    level("1");
    start(2, SND_PCM_SFMT_S16_LE, 48000);
    play(SND_PCM_SFMT_S16_LE, 20);
    dev.eagain = 1;
    { static unsigned char b[FRAG * 4]; fill(b, SND_PCM_SFMT_S16_LE, 0);
      assert(snd_pcm_plugin_write(h, b, sizeof(b)) == -1 && errno == EAGAIN && st.pending == FRAG); }
    assert(snd_pcm_plugin_playback_drain(h) == 0);
    dev.frames = 0;
    { static unsigned char zero[FRAG * 4]; int i, c;
      for (i = 0; i < 6; i++) assert(snd_pcm_plugin_write(h, zero, sizeof(zero)) == sizeof(zero));
      for (i = 0; i < dev.frames; i++) for (c = 0; c < 6; c++) assert(abs(dev.taken[i][c]) < 65536); }

    /* too slow: plain stereo, still playing; back after a pause */
    st.guard.warmupLeft = 0; st.guard.slowPeriods = 3;
    assert(spa_rt_upmix_guard_period(&st.guard, UINT64_C(13000000)) == 1);
    play(SND_PCM_SFMT_S16_LE, 40);
    { int from = dev.frames; play(SND_PCM_SFMT_S16_LE, 40);
      assert(rms(0, from) > 0.1 && rms(4, from) == 0.0); }
    st.last_ns -= UINT64_C(900000000);
    play(SND_PCM_SFMT_S16_LE, 1);
    assert(!st.guard.disabled);

    /* the renderer breaking mid-song */
    upmix.config.output_channels = 0; memset(&upmix, 0, sizeof(upmix));
    { int from = dev.frames; play(SND_PCM_SFMT_S16_LE, 10);
      assert(st.broken && rms(0, from) > 0.1 && rms(4, from) == 0.0); }
    stop();

    /* what must stay stock: the device sees exactly the player's request */
    {
        static const struct { int v, f, r; const char *lvl; } t[] = {
            {6, SND_PCM_SFMT_S16_LE, 48000, "2"}, {1, SND_PCM_SFMT_S16_LE, 48000, "2"},
            {2, SND_PCM_SFMT_S32_LE, 48000, "2"}, {2, SND_PCM_SFMT_S16_LE, 44100, "2"},
            {6, SND_PCM_SFMT_S16_LE, 48000, "0"}};
        size_t i;
        for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
            level(t[i].lvl);
            start(t[i].v, t[i].f, t[i].r);
            assert(!st.active && dev.p.format.voices == t[i].v && dev.p.format.format == t[i].f);
            label(0xc0);
            assert(dev.sad[1] == 0xc0);
            stop();
        }
        level("2");
        start(2, SND_PCM_SFMT_S16_LE, 48000);        /* 5.1 song after a stereo one, same handle */
        assert(st.active);
        configure(6, SND_PCM_SFMT_S16_LE, 48000);
        assert(!st.active && dev.p.format.voices == 6 && dev.p.format.format == SND_PCM_SFMT_S16_LE);
        label(0xfc);
        assert(dev.sad[1] == 0xfc);
        stop();
    }

    /* the device refusing: stock parameters go through, music plays */
    dev.refuse_six = 1; dev.raw_len = 0;
    start(2, SND_PCM_SFMT_S16_LE, 48000);
    assert(!st.active && dev.p.format.voices == 2 && dev.p.format.format == SND_PCM_SFMT_S16_LE);
    { static unsigned char b[FRAG * 4]; fill(b, SND_PCM_SFMT_S16_LE, 0);
      assert(snd_pcm_plugin_write(h, b, sizeof(b)) == sizeof(b) && !memcmp(b, dev.raw, sizeof(b))); }
    stop();
    dev.refuse_six = 0;

    /* other devices */
    assert(snd_pcm_open_name(&h, speech, SND_PCM_OPEN_PLAYBACK) == 0 && !st.tracked);
    assert(snd_pcm_open_name(&h, ent1p, SND_PCM_OPEN_CAPTURE) == 0 && !st.tracked);
    dev.native_voices = 2;
    assert(snd_pcm_open_name(&h, ent1p, SND_PCM_OPEN_PLAYBACK) == 0 && !st.tracked);
    dev.native_voices = 6;
    assert(!ours(&other) && !ours(NULL));

    /* half an installation: off, and the player never notices */
    st.ready = 0; real.info = NULL;
    start(2, SND_PCM_SFMT_S16_LE, 48000);
    assert(st.ready == -1 && !st.active && dev.p.format.voices == 2);
    play(SND_PCM_SFMT_S16_LE, 2);
    assert(snd_pcm_close(h) == 0);

    assert(dev.inner_ok > 0);
    if (system("rm -rf /tmp/usb_upmix_test.*") != 0) return 1;
    puts("usb_upmix_test: all checks passed");
    return 0;
}
