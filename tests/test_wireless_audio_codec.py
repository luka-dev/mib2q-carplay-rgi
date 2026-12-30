"""Real codec roundtrip and RTP reordering under ASan/UBSan (no audio mock)."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[1]

class WirelessAudioCodec(unittest.TestCase):
    def test_direction_lifetimes(self):
        prefix=Path('/opt/homebrew')
        with tempfile.TemporaryDirectory(prefix='wireless-audio-directions-') as tmp:
            binary=Path(tmp)/'directions'
            command=[os.environ.get('CC','cc'),'-O1','-g','-pthread',
                     '-fsanitize=address,undefined','-ffunction-sections','-fdata-sections',
                     '-I'+str(prefix/'include/opus'),'-L'+str(prefix/'lib'),
                     'tests/wireless_audio_concurrency_test.c','hook/wireless/audio_codec.c',
                     'hook/wireless/audio_queue.c','hook/wireless/mainhigh_control.c',
                     'hook/audio/aac_bridge.c',
                     '-lopus','-lm','-o',str(binary)]
            if os.uname().sysname=='Darwin':command.append('-Wl,-dead_strip')
            else:command+=['-Wl,--gc-sections','-ldl']
            if not prefix.exists():
                command=[arg for arg in command if not arg.startswith(('-I/opt/homebrew','-L/opt/homebrew'))]
                command.insert(1,'-I/usr/include/opus')
            subprocess.run(command,cwd=ROOT,check=True)
            subprocess.run([str(binary)],check=True,timeout=25)

    def test_opus_queue(self):
        prefix=Path('/opt/homebrew')
        with tempfile.TemporaryDirectory(prefix='wireless-audio-') as tmp:
            binary=Path(tmp)/'audio'
            command=[os.environ.get('CC','cc'),'-O1','-g','-fsanitize=address,undefined',
                     '-I'+str(prefix/'include/opus'),'-L'+str(prefix/'lib'),
                     'tests/wireless_audio_codec_test.c','hook/wireless/audio_codec.c',
                     'hook/wireless/audio_queue.c','hook/audio/aac_bridge.c',
                     '-lopus','-lpthread','-lm','-o',str(binary)]
            if not prefix.exists():
                command=[arg for arg in command if not arg.startswith(('-I/opt/homebrew','-L/opt/homebrew'))]
                command.insert(1,'-I/usr/include/opus')
                command.append('-ldl')
            subprocess.run(command,cwd=ROOT,check=True)
            subprocess.run([str(binary)],check=True,timeout=30)

    def test_queue_whitebox_and_logging_weak(self):
        prefix=Path('/opt/homebrew')
        with tempfile.TemporaryDirectory(prefix='wireless-audio-wb-') as tmp:
            wb=Path(tmp)/'wb.c'
            wb.write_text(r'''
#define ENABLE_LOGGING 1
#include "hook/wireless/media.h"
#include <assert.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static char last_log[512], payload_log[512];
static int verbose_marker, speech_stream;
bool log_verbose(void) { return verbose_marker != 0; }
void log_write(log_level_t level, const char *mod, const char *fmt, ...) {
    (void)level; (void)mod;
    va_list ap; va_start(ap, fmt);
    if (!strncmp(fmt, "siri trace", 10)) { va_end(ap); return; }
    if (!strncmp(fmt, "stream payload", 14)) vsnprintf(payload_log, sizeof(payload_log), fmt, ap);
    else vsnprintf(last_log, sizeof(last_log), fmt, ap);
    va_end(ap);
}
static int fake_init(void *j,int r,int b,int l){(void)j;(void)r;(void)b;(void)l;return 0;}
static void fake_free(void *j){(void)j;}
static unsigned fake_put_free_calls;
static void fake_put_free(void *j,void *n){(void)j;(void)n;++fake_put_free_calls;}
static int fake_put_busy(void *j,void *n){(void)j;(void)n;return 0;}
static int fake_read(void *j,void *b,size_t n){(void)j;(void)b;(void)n;return 0;}
static unsigned fake_reset_calls;
static void fake_reset(void *j){(void)j;++fake_reset_calls;}
static void *wb_dlsym(void *h, const char *s) {
    (void)h;
    if(!strcmp(s,"RTPJitterBufferInit")) return (void *)(uintptr_t)fake_init;
    if(!strcmp(s,"RTPJitterBufferFree")) return (void *)(uintptr_t)fake_free;
    if(!strcmp(s,"RTPJitterBufferPutFreeNode")) return (void *)(uintptr_t)fake_put_free;
    if(!strcmp(s,"RTPJitterBufferPutBusyNode")) return (void *)(uintptr_t)fake_put_busy;
    if(!strcmp(s,"RTPJitterBufferRead")) return (void *)(uintptr_t)fake_read;
    if(!strcmp(s,"RTPJitterBufferReset")) return (void *)(uintptr_t)fake_reset;
    return NULL;
}
int cp_media_enabled(void){return 1;}
int cp_media_audio_lookup(void *j, struct cp_media_audio_info *out){
    (void)j; memset(out,0,sizeof(*out));
    out->format = UINT64_C(1)<<30; out->latency_ms = 1000; out->is_main_high = !speech_stream;
    if (speech_stream) { out->format = UINT64_C(1)<<29; out->latency_ms = 80; out->is_speech = speech_stream == 2; }
    return 1;
}
#include "hook/wireless/audio_queue.c"
#define dlsym wb_dlsym
#define SIRI_TRACE_PATH "TRACE_DIR/siri_%u.bin"
#include "hook/wireless/audio_stream.c"
#undef dlsym
int main(void) {
    /* 1) Whitebox stereo deadband (+/-4), L/R-only, INT16_MIN, saturation, PLC, rate=0. */
    struct cp_audio_queue q;
    struct cp_audio_queue_stats st;
    memset(&q, 0, sizeof(q));
    q.geometry.rate = 48000; q.geometry.channels = 2; q.geometry.frames = 1024;
    int16_t stereo[8] = {4,-4, 1,-1, 0,0, -4,4}; /* all within +/-4 deadband */
    track_tail_silence(&q, stereo, 4, 2);
    assert(q.had_nonzero == 0 && q.tail_silence_frames == 0);
    int16_t l_only[8] = {0,0, 5,0, 0,0, 0,0}; /* frame 1 L=5 -> 2 trailing silent frames */
    track_tail_silence(&q, l_only, 4, 2);
    assert(q.had_nonzero == 1 && q.tail_silence_frames == 2);
    track_tail_silence(&q, stereo, 4, 2);
    assert(q.tail_silence_frames == 6);
    int16_t r_min[8] = {0,0, 0,0, 0,INT16_MIN, 0,0}; /* frame 2 R=INT16_MIN -> 1 trailing */
    track_tail_silence(&q, r_min, 4, 2);
    assert(q.tail_silence_frames == 1);
    q.tail_silence_frames = UINT32_MAX - 5u;
    add_tail_silence(&q, 100u);
    assert(q.tail_silence_frames == UINT32_MAX);
    cp_audio_queue_get_stats(&q, &st);
    assert(st.had_audio == 1 && st.tail_silence_ms == (uint32_t)(((uint64_t)UINT32_MAX * 1000u) / 48000u));
    /* PLC PCM excluded from queued_ms. */
    q.count = 1; q.pcm_frames = 960; q.pcm_offset = 0; q.plc_frames = 1;
    cp_audio_queue_get_stats(&q, &st);
    assert(st.queued_ms == (uint32_t)((1024u * 1000u) / 48000u));
    q.plc_frames = 0;
    cp_audio_queue_get_stats(&q, &st);
    assert(st.queued_ms == (uint32_t)(((1024u + 960u) * 1000u) / 48000u));
    /* rate == 0 yields all-zero snapshot incl. had_audio=0. */
    q.geometry.rate = 0;
    cp_audio_queue_get_stats(&q, &st);
    assert(st.queued_ms == 0 && st.tail_silence_ms == 0 && st.had_audio == 0);
    /* 2) Weak spa_audio_realtime_output_latency_ms == NULL + ENABLE_LOGGING=1 formats. */
    assert(!unsetenv("AUDIO_RT_BUFFER_MS"));
    assert(spa_audio_realtime_output_latency_ms == NULL);
    int dummy = 0, node = 0;
    assert(!RTPJitterBufferInit(&dummy, 48000, 2, 1000));
    assert(strstr(last_log, "eff=1000 plat=0") != NULL);
    /* Owned PutBusyNode routes through void PutFreeNode and must return 0. */
    assert(RTPJitterBufferPutBusyNode(&dummy, &node) == 0 && fake_put_free_calls == 1);
    RTPJitterBufferReset(&dummy);
    assert(fake_reset_calls == 1);
    RTPJitterBufferFree(&dummy);
    assert(strstr(last_log, "queued_ms=0 tail_silence_ms=-1") != NULL);
    assert(!RTPJitterBufferInit(&dummy, 48000, 2, 1000));
    struct stream *ws = find(&dummy);
    assert(ws && ws->queue);
    ws->queue->had_nonzero = 1; ws->queue->tail_silence_frames = 4800; ws->queue->count = 1;
    RTPJitterBufferFree(&dummy);
    assert(strstr(last_log, "queued_ms=20 tail_silence_ms=100") != NULL);
    /* 3) Siri packets are saved only for speech and only with the verbose marker. */
    for (int k = 0; k < 3; ++k) {
        const uint8_t au[4] = {0x68, 1, 2, 3};
        struct { uint32_t head[3]; uint8_t data[4]; } rec;
        verbose_marker = k != 0; speech_stream = k == 1 ? 1 : 2;   /* off / call / Siri */
        assert(!RTPJitterBufferInit(&dummy, 24000, 2, 80));
        assert(!cp_wireless_audio_receive(&dummy, 480, au, sizeof(au)));
        assert(!cp_wireless_audio_receive(&dummy, 960, au, sizeof(au)));
        RTPJitterBufferFree(&dummy);
        assert(strstr(payload_log, "format=0x20000000 packets=2 bitrate=1600 toc=0x68"));
        FILE *f = fopen("TRACE_DIR/siri_0.bin", "rb");
        assert((f != NULL) == (k == 2));
        if (!f) continue;
        assert(fread(&rec, 1, sizeof(rec), f) == 16 && rec.head[0] == 480 && rec.head[2] == 4 && !memcmp(rec.data, au, 4));
        assert(fread(&rec, 1, sizeof(rec), f) == 16 && rec.head[0] == 960 && fgetc(f) == EOF);
        fclose(f);
    }
    puts("wireless audio whitebox + logging + weak-NULL PASS");
    return 0;
}
'''.replace('TRACE_DIR',tmp))
            binary=Path(tmp)/'wb'
            command=[os.environ.get('CC','cc'),'-std=gnu99','-O1','-g','-Wall','-Wextra','-Wformat=2','-Werror',
                     '-fsanitize=address,undefined','-I.',
                     '-I'+str(prefix/'include/opus'),'-L'+str(prefix/'lib'),
                     str(wb),'hook/wireless/audio_codec.c','hook/audio/aac_bridge.c',
                     '-lopus','-lpthread','-lm','-o',str(binary)]
            if os.uname().sysname=='Darwin':command+=['-Wl,-undefined,dynamic_lookup']
            if not prefix.exists():
                command=[arg for arg in command if not arg.startswith(('-I/opt/homebrew','-L/opt/homebrew'))]
                command.insert(1,'-I/usr/include/opus')
                command.append('-ldl')
            subprocess.run(command,cwd=ROOT,check=True)
            subprocess.run([str(binary)],check=True,timeout=25)

if __name__=='__main__':unittest.main()
