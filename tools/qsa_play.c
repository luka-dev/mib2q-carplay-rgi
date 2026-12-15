/* Play a raw interleaved S16/S32 file or built-in discrete channel sweep into
 * an mpl5_dio_ent-style QSA device.
 *
 * Purpose: split "the head unit's 6/8-voice path is broken" from "the hook feeds
 * it badly", and verify physical speaker routing per discrete channel (0..7).
 * Note: play CarPlay for 1s and pause it first so DIO_MEDIA holds amp focus;
 * qsa_play sets DCMD_PCM_SET_SAD_METADATA (0x8018fa01) itself before prepare.
 */
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/asoundlib.h>
#ifdef __QNXNTO__
#include <devctl.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

typedef struct {
    const char *name;
    double freq_hz;
    int pulses;
} sweep_chan_t;

static const sweep_chan_t kSweepChans[8] = {
    { "FL (Front Left)",         440.0, 1 },
    { "FR (Front Right)",        554.4, 1 },
    { "C  (Center Dash)",        659.3, 1 },
    { "LFE (Subwoofer)",          70.0, 1 },
    { "Ls (Rear Left)",          440.0, 3 },
    { "Rs (Rear Right)",         554.4, 3 },
    { "TopL (A-pillar Height L)", 880.0, 3 },
    { "TopR (A-pillar Height R)",1046.5, 3 },
};

static int write_chunk(snd_pcm_t *pcm, const unsigned char *buf, size_t bytes)
{
    ssize_t w = snd_pcm_plugin_write(pcm, (void *)buf, bytes);
    if (w < (ssize_t)bytes) {
        fprintf(stderr, "short write %d of %u (%s)\n",
                (int)w, (unsigned)bytes, w < 0 ? snd_strerror((int)w) : "partial");
        return w <= 0 ? -1 : 0;
    }
    return 0;
}

static int play_tone_channel(snd_pcm_t *pcm, int voices, int rate, int useS32,
                             int targetCh, int toneMs, int gapMs, double gain)
{
    const size_t sampleBytes = useS32 ? 4u : 2u;
    const size_t frameBytes = (size_t)voices * sampleBytes;
    const size_t chunkFrames = (size_t)(rate / 1000) * 16u; /* 16 ms = 768 @ 48 kHz */
    const size_t chunkBytes = chunkFrames * frameBytes;
    unsigned char *buf = (unsigned char *)calloc(1, chunkBytes);
    const size_t toneFrames = (size_t)((uint64_t)rate * (uint64_t)toneMs / 1000ull);
    const size_t gapFrames  = (size_t)((uint64_t)rate * (uint64_t)gapMs / 1000ull);
    const size_t totalFrames = toneFrames + gapFrames;
    const size_t rampFrames = (size_t)(rate / 1000) * 15u; /* 15 ms cosine fade */
    const sweep_chan_t info = (targetCh >= 0 && targetCh < 8)
        ? kSweepChans[targetCh] : (sweep_chan_t){ "CH", 440.0, 1 };
    const double twoPiF = 2.0 * M_PI * info.freq_hz / (double)rate;
    size_t pos = 0;
    int rc = 0;

    if (!buf) return -1;
    printf(">>> ch%d: %-26s %.1f Hz (%s) <<<\n",
           targetCh, info.name, info.freq_hz,
           info.pulses > 1 ? "3-beep" : "steady");
    fflush(stdout);

    while (pos < totalFrames) {
        size_t i;
        memset(buf, 0, chunkBytes);
        for (i = 0; i < chunkFrames; i++) {
            size_t f = pos + i;
            double v = 0.0;
            if (f < toneFrames) {
                double env = 1.0;
                if (info.pulses > 1) {
                    size_t segLen = toneFrames / (size_t)info.pulses;
                    size_t segPos = segLen ? (f % segLen) : 0;
                    size_t onLen  = (segLen * 7u) / 10u;
                    if (segPos >= onLen) {
                        env = 0.0;
                    } else if (segPos < rampFrames) {
                        env = 0.5 * (1.0 - cos(M_PI * (double)segPos / (double)rampFrames));
                    } else if (segPos + rampFrames > onLen) {
                        env = 0.5 * (1.0 - cos(M_PI * (double)(onLen - segPos) / (double)rampFrames));
                    }
                } else {
                    if (f < rampFrames) {
                        env = 0.5 * (1.0 - cos(M_PI * (double)f / (double)rampFrames));
                    } else if (f + rampFrames > toneFrames) {
                        env = 0.5 * (1.0 - cos(M_PI * (double)(toneFrames - f) / (double)rampFrames));
                    }
                }
                v = sin(twoPiF * (double)f) * gain * env;
            }
            if (useS32) {
                int32_t s32 = (int32_t)(v * 2147483647.0);
                ((int32_t *)buf)[i * (size_t)voices + (size_t)targetCh] = s32;
            } else {
                int16_t s16 = (int16_t)(v * 32767.0);
                ((int16_t *)buf)[i * (size_t)voices + (size_t)targetCh] = s16;
            }
        }
        if (write_chunk(pcm, buf, chunkBytes) < 0) {
            rc = -1;
            break;
        }
        pos += chunkFrames;
    }
    free(buf);
    return rc;
}

static void usage(void)
{
    fprintf(stderr,
        "usage:\n"
        "  qsa_play [--s32|--s16] file.raw [voices=6] [rate=48000] [pcm=ent1p] [subchn]\n"
        "  qsa_play --sweep [--ch N] [--ms 1500] [voices=8] [rate=48000] [pcm=mpl5_dio_ent] [subchn]\n"
        "note: play CarPlay for 1s and pause it first so DIO_MEDIA holds focus & SAD (asad=0xff)\n");
}

int main(int argc, char **argv)
{
    int sweepMode = 0;
    int singleCh = -1;
    int forceS32 = -1; /* -1=auto from device formats, 0=S16, 1=S32 */
    int fileIsS32 = 0;
    int toneMs = 1500;
    const char *posArgs[6];
    int npos = 0;
    int ai;
    const char *path = 0;
    int voices, rate;
    const char *pcmName, *devName;
    snd_pcm_t *pcm = 0;
    snd_pcm_channel_params_t params;
    snd_pcm_channel_setup_t setup;
    unsigned int devFormats = 0;
    int useS32 = 0;
    int rc;

    for (ai = 1; ai < argc; ai++) {
        if (strcmp(argv[ai], "--sweep") == 0) {
            sweepMode = 1;
        } else if (strcmp(argv[ai], "--s32") == 0) {
            forceS32 = 1;
            fileIsS32 = 1;
        } else if (strcmp(argv[ai], "--s16") == 0) {
            forceS32 = 0;
            fileIsS32 = 0;
        } else if (strcmp(argv[ai], "--ch") == 0 && ai + 1 < argc) {
            sweepMode = 1;
            singleCh = atoi(argv[++ai]);
        } else if (strcmp(argv[ai], "--ms") == 0 && ai + 1 < argc) {
            toneMs = atoi(argv[++ai]);
            if (toneMs < 200) toneMs = 200;
        } else if (strcmp(argv[ai], "-h") == 0 || strcmp(argv[ai], "--help") == 0) {
            usage();
            return 0;
        } else if (npos < 6) {
            posArgs[npos++] = argv[ai];
        }
    }

    if (sweepMode) {
        voices  = npos > 0 ? atoi(posArgs[0]) : 8;
        rate    = npos > 1 ? atoi(posArgs[1]) : 48000;
        pcmName = npos > 2 ? posArgs[2]       : "mpl5_dio_ent";
        devName = npos > 3 ? posArgs[3]       : "";
    } else {
        if (npos < 1) { usage(); return 2; }
        path    = posArgs[0];
        voices  = npos > 1 ? atoi(posArgs[1]) : 6;
        rate    = npos > 2 ? atoi(posArgs[2]) : 48000;
        pcmName = npos > 3 ? posArgs[3]       : "ent1p";
        devName = npos > 4 ? posArgs[4]       : "";
    }

    if (voices < 1 || voices > 8) {
        fprintf(stderr, "invalid voices=%d (expected 1..8)\n", voices);
        return 2;
    }
    if (singleCh >= voices) {
        fprintf(stderr, "invalid --ch %d for voices=%d\n", singleCh, voices);
        return 2;
    }

    rc = snd_pcm_open_name(&pcm, (char *)pcmName, SND_PCM_OPEN_PLAYBACK);
    if (rc < 0) {
        fprintf(stderr, "open '%s' failed: %s\n", pcmName, snd_strerror(rc));
        return 1;
    }
    printf("opened '%s'%s%s\n", pcmName,
           devName[0] ? ", subchannel " : "", devName[0] ? devName : "");

    /* RetroArch's proven qnx_qsa driver does this before params and it matters:
     * without it the plugin layer builds an mmap chain and plugin_params fails
     * with ENOENT on this firmware. */
    snd_pcm_plugin_set_disable(pcm, PLUGIN_DISABLE_MMAP);

    {
        snd_pcm_channel_info_t info;
        memset(&info, 0, sizeof(info));
        info.channel = SND_PCM_CHANNEL_PLAYBACK;
        if (snd_pcm_channel_info(pcm, &info) == 0) {
            devFormats = (unsigned int)info.formats;
            printf("device limits: voices %d..%d rate %d..%d frag %d..%d formats %#x\n",
                   info.min_voices, info.max_voices, info.min_rate, info.max_rate,
                   info.min_fragment_size, info.max_fragment_size, devFormats);
        } else {
            printf("device limits: channel_info failed\n");
        }
    }

    if (forceS32 >= 0) {
        useS32 = forceS32;
    } else if ((devFormats & SND_PCM_FMT_S32_LE) && !(devFormats & SND_PCM_FMT_S16_LE)) {
        useS32 = 1;
    } else if (sweepMode && (devFormats & SND_PCM_FMT_S32_LE)) {
        useS32 = 1;
    } else {
        useS32 = 0;
    }

    memset(&params, 0, sizeof(params));
    params.channel = SND_PCM_CHANNEL_PLAYBACK;
    params.mode = SND_PCM_MODE_BLOCK;
    params.start_mode = SND_PCM_START_FULL;
    params.stop_mode = SND_PCM_STOP_STOP;
    params.format.interleave = 1;
    params.format.format = useS32 ? SND_PCM_SFMT_S32_LE : SND_PCM_SFMT_S16_LE;
    params.format.rate = rate;
    params.format.voices = voices;
    params.buf.block.frag_size = voices * (useS32 ? 4 : 2) * (rate / 1000) * 16; /* 16 ms */
    params.buf.block.frags_min = 1;
    params.buf.block.frags_max = 8;
    if (devName[0])
        strncpy(params.sw_mixer_subchn_name, devName,
                sizeof(params.sw_mixer_subchn_name) - 1);

    rc = snd_pcm_plugin_params(pcm, &params);
    if (rc < 0) {
        fprintf(stderr, "params failed (%s, %d voices, %d Hz, frag=%d): %s (why_failed=%u)\n",
                useS32 ? "S32_LE" : "S16_LE", voices, rate,
                params.buf.block.frag_size, snd_strerror(rc), (unsigned)params.why_failed);
        snd_pcm_close(pcm);
        return 1;
    }
    printf("params ok: %d voices, %d Hz, %s, frag request %d\n",
           voices, rate, useS32 ? "S32_LE" : "S16_LE", params.buf.block.frag_size);

#ifdef __QNXNTO__
    {
        static const uint8_t kAsad[8] = {
            0x20u, 0xc0u, 0xe0u, 0xccu, 0xecu, 0xfcu, 0xefu, 0xffu
        };
        struct {
            uint8_t  media_type;
            uint8_t  asad;
            uint8_t  cgms;
            uint8_t  codec_type;
            uint8_t  sample_width;
            uint8_t  pad0[3];
            uint32_t sample_rate;
            uint8_t  bits;
            uint8_t  pad1[3];
            uint32_t bitrate;
            uint32_t pad2;
        } sad;
        unsigned bits = useS32 ? 24u : 16u;
        int fd = snd_pcm_file_descriptor(pcm, SND_PCM_CHANNEL_PLAYBACK);
        memset(&sad, 0, sizeof(sad));
        sad.asad = (voices >= 1 && voices <= 8) ? kAsad[voices - 1] : 0xffu;
        sad.codec_type = 1u;
        sad.sample_width = (uint8_t)bits;
        sad.sample_rate = (uint32_t)rate;
        sad.bits = (uint8_t)bits;
        sad.bitrate = (uint32_t)((unsigned)voices * bits * (unsigned)rate);
        if (fd >= 0) {
            int drc = devctl(fd, (int)0x8018fa01u, &sad, sizeof(sad), NULL);
            printf("SAD devctl(0x8018fa01): asad=0x%02x %ubit bitrate=0x%x rc=%d\n",
                   (unsigned)sad.asad, bits, (unsigned)sad.bitrate, drc);
        }
    }
#endif

    if ((rc = snd_pcm_plugin_prepare(pcm, SND_PCM_CHANNEL_PLAYBACK)) < 0) {
        fprintf(stderr, "prepare failed: %s\n", snd_strerror(rc));
        snd_pcm_close(pcm);
        return 1;
    }
    memset(&setup, 0, sizeof(setup));
    setup.channel = SND_PCM_CHANNEL_PLAYBACK;
    if (snd_pcm_plugin_setup(pcm, &setup) == 0) {
        printf("device: %d voices, %d Hz, format=%d, frag %d, frags %d\n",
               setup.format.voices, setup.format.rate, (int)setup.format.format,
               setup.buf.block.frag_size, setup.buf.block.frags);
    }

    if (sweepMode) {
        const double gain = 0.125; /* -18 dBFS: clearly audible, tweeter & sub safe */
        int ch;
        if (singleCh >= 0) {
            play_tone_channel(pcm, voices, rate, useS32, singleCh, toneMs, 400, gain);
        } else {
            for (ch = 0; ch < voices; ch++) {
                if (play_tone_channel(pcm, voices, rate, useS32, ch, toneMs, 400, gain) < 0)
                    break;
            }
        }
        snd_pcm_plugin_flush(pcm, SND_PCM_CHANNEL_PLAYBACK);
        snd_pcm_close(pcm);
        printf("sweep complete.\n");
        return 0;
    }

    {
        FILE *f = fopen(path, "rb");
        const size_t chunkFrames = (size_t)(rate / 1000) * 16u; /* 16 ms */
        const size_t inSampleBytes = fileIsS32 ? 4u : 2u;
        const size_t outSampleBytes = useS32 ? 4u : 2u;
        const size_t inChunkBytes = chunkFrames * (size_t)voices * inSampleBytes;
        const size_t outChunkBytes = chunkFrames * (size_t)voices * outSampleBytes;
        unsigned char *inBuf = (unsigned char *)malloc(inChunkBytes);
        unsigned char *outBuf = (inSampleBytes == outSampleBytes)
            ? inBuf : (unsigned char *)malloc(outChunkBytes);
        size_t totalFrames = 0;
        uint64_t t0, t1;

        if (!inBuf || !outBuf || !f) {
            fprintf(stderr, "cannot read %s\n", path);
            if (f) fclose(f);
            if (outBuf && outBuf != inBuf) free(outBuf);
            free(inBuf);
            snd_pcm_close(pcm);
            return 1;
        }

        t0 = now_ms();
        for (;;) {
            size_t got = fread(inBuf, 1, inChunkBytes, f);
            if (got < inChunkBytes) {
                if (got == 0) break;
                memset(inBuf + got, 0, inChunkBytes - got);
            }
            if (inBuf != outBuf) {
                size_t n = chunkFrames * (size_t)voices;
                size_t i;
                if (!fileIsS32 && useS32) {
                    const int16_t *src = (const int16_t *)inBuf;
                    int32_t *dst = (int32_t *)outBuf;
                    for (i = 0; i < n; i++) dst[i] = ((int32_t)src[i]) << 16;
                } else {
                    const int32_t *src = (const int32_t *)inBuf;
                    int16_t *dst = (int16_t *)outBuf;
                    for (i = 0; i < n; i++) dst[i] = (int16_t)(src[i] >> 16);
                }
            }
            if (write_chunk(pcm, outBuf, outChunkBytes) < 0) break;
            totalFrames += chunkFrames;
            if ((totalFrames % (chunkFrames * 62u)) == 0) {
                uint64_t ms = now_ms() - t0;
                printf("  %6u frames in %6llu ms -> %7.0f frames/s\n",
                       (unsigned)totalFrames, (unsigned long long)ms,
                       ms ? (double)totalFrames * 1000.0 / (double)ms : 0.0);
                fflush(stdout);
            }
        }
        t1 = now_ms();
        printf("TOTAL %u frames in %llu ms -> %.0f frames/s (expected %d)\n",
               (unsigned)totalFrames, (unsigned long long)(t1 - t0),
               (t1 > t0) ? (double)totalFrames * 1000.0 / (double)(t1 - t0) : 0.0, rate);
        snd_pcm_plugin_flush(pcm, SND_PCM_CHANNEL_PLAYBACK);
        snd_pcm_close(pcm);
        fclose(f);
        if (outBuf != inBuf) free(outBuf);
        free(inBuf);
    }
    return 0;
}
