#include "../hook/wireless/audio_queue.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PACKETS 12u
/* Exercise every storage slot, then reuse it without resetting decoder history.
 * Comparing with an independent sequential decoder detects payload aliasing,
 * ordering mistakes and stale slots across wrap/rebuffer/reset. */
static void exercise_full_queue(unsigned bit,uint32_t base)
{
    enum { FULL=64 };
    uint64_t format=UINT64_C(1)<<bit;
    cp_audio_geometry g;
    assert(!cp_audio_geometry_for(format,&g));
    cp_audio_codec *encoder=cp_audio_codec_create(format,1);
    cp_audio_codec *decoder=cp_audio_codec_create(format,0);
    cp_audio_queue *q=cp_audio_queue_create(format,0);
    assert(encoder && decoder && q);
    static uint8_t packets[FULL][CP_AUDIO_AU_MAX];
    unsigned lengths[FULL],order[FULL],frames;
    static int16_t reference[FULL*960],output[FULL*960];
    int16_t input[960];
    uint32_t random=UINT32_C(0xa492ef37);
    for(unsigned round=0;round<5;++round) {
        if(round==3) {
            /* Reset a nonempty queue after its permutation has changed. */
            assert(!cp_audio_queue_put(q,base,packets[0],lengths[0],1000));
            cp_audio_queue_reset(q);
            cp_audio_codec_reset(decoder);
        }
        for(unsigned i=0;i<FULL;++i) {
            for(unsigned j=0;j<g.frames;++j)
                input[j]=(int16_t)(9000*sin((round*FULL*g.frames+i*g.frames+j)*0.043));
            int n=cp_audio_codec_encode(encoder,input,g.frames,packets[i],CP_AUDIO_AU_MAX);
            assert(n>0);lengths[i]=(unsigned)n;order[i]=i;
            assert(!cp_audio_codec_decode(decoder,packets[i],n,reference+i*g.frames,g.frames,&frames));
            assert(frames==g.frames);
        }
        for(unsigned i=FULL-1;i;--i) {
            random^=random<<13;random^=random>>17;random^=random<<5;
            unsigned j=random%(i+1),swap=order[i];order[i]=order[j];order[j]=swap;
        }
        for(unsigned i=0;i<FULL;++i) {
            unsigned p=order[i];
            assert(!cp_audio_queue_put(q,base+p*g.frames,packets[p],lengths[p],1000));
            /* Duplicates must not consume a free slot, including when full. */
            assert(!cp_audio_queue_put(q,base+p*g.frames,packets[p],lengths[p],1000));
        }
        unsigned done=0,total=FULL*g.frames;
        while(done<total) {
            unsigned n=137;if(n>total-done)n=total-done;
            assert(!cp_audio_queue_read(q,output+done,n,2000));done+=n;
        }
        assert(!memcmp(output,reference,total*sizeof(*output)));
        assert(!cp_audio_queue_read(q,output,1,2000));assert(output[0]==0);
        base+=FULL*g.frames;
    }
    cp_audio_queue_destroy(q);cp_audio_codec_destroy(encoder);cp_audio_codec_destroy(decoder);
}
static void exercise(unsigned bit,uint32_t base)
{
    cp_audio_geometry g;
    uint64_t format=UINT64_C(1)<<bit;
    int16_t input[960],reference[PACKETS*960],output[PACKETS*960];
    uint8_t packets[PACKETS][CP_AUDIO_AU_MAX];
    unsigned lengths[PACKETS],frames;
    cp_audio_codec *encoder=cp_audio_codec_create(format,1);
    cp_audio_codec *decoder=cp_audio_codec_create(format,0);
    assert(!cp_audio_geometry_for(format,&g));
    assert(encoder && decoder);
    for(unsigned i=0;i<PACKETS;++i) {
        for(unsigned j=0;j<g.frames;++j)
            input[j]=(int16_t)(12000*sin(2*3.141592653589793*440*(i*g.frames+j)/g.rate));
        int n=cp_audio_codec_encode(encoder,input,g.frames,packets[i],CP_AUDIO_AU_MAX);
        assert(n>0); lengths[i]=(unsigned)n;
        assert(!cp_audio_codec_decode(decoder,packets[i],n,reference+i*g.frames,g.frames,&frames));
        assert(frames==g.frames);
    }
    /* Compressed data must not require PCM frame-byte alignment. */
    unsigned odd=0;for(unsigned i=0;i<PACKETS;++i)odd|=lengths[i]&1;
    assert(odd);
    cp_audio_queue *q=cp_audio_queue_create(format,60);
    assert(q);
    const unsigned order[PACKETS]={2,0,1,5,4,3,6,8,7,11,10,9};
    for(unsigned i=0;i<PACKETS;++i) {
        unsigned p=order[i];
        assert(!cp_audio_queue_put(q,base+p*g.frames,packets[p],lengths[p],1000000));
        assert(!cp_audio_queue_put(q,base+p*g.frames,packets[p],lengths[p],1000000));
    }
    memset(output,0x55,sizeof(output));
    assert(!cp_audio_queue_read(q,output,g.frames,2000000));
    for(unsigned i=0;i<g.frames;++i)assert(!output[i]);
    /* Deliberately split output through AU boundaries, like QSA callbacks. */
    unsigned done=0,total=PACKETS*g.frames;
    while(done<total) {
        unsigned n=137;if(n>total-done)n=total-done;
        assert(!cp_audio_queue_read(q,output+done,n,100000000));done+=n;
    }
    assert(!memcmp(output,reference,total*sizeof(*output)));
    /* Retransmitted/late AUs cannot alter predictive decoder history. */
    assert(!cp_audio_queue_put(q,base,packets[0],lengths[0],110000000));
    cp_audio_queue_reset(q);
    assert(!cp_audio_queue_put(q,base,packets[0],lengths[0],200000000));
    assert(!cp_audio_queue_read(q,output,g.frames,300000000));
    cp_audio_codec_reset(decoder);
    assert(!cp_audio_codec_decode(decoder,packets[0],lengths[0],input,g.frames,&frames));
    assert(!memcmp(input,output,g.frames*sizeof(*input)));
    assert(cp_audio_queue_put(q,base,packets[0],CP_AUDIO_AU_MAX+1,300000000));
    /* Force bounded overflow and a forward timestamp discontinuity. */
    for(unsigned i=1;i<200;++i)
        assert(!cp_audio_queue_put(q,base+i*g.frames,packets[i%PACKETS],lengths[i%PACKETS],300000000));
    assert(!cp_audio_queue_read(q,output,g.frames,400000000));
    cp_audio_queue_destroy(q);cp_audio_codec_destroy(encoder);cp_audio_codec_destroy(decoder);
}
int main(void)
{
    cp_audio_geometry g;
    assert(cp_audio_geometry_for(0,&g));assert(cp_audio_geometry_for(3,&g));
    assert(!cp_audio_geometry_for(UINT64_C(1)<<23,&g) && g.channels==2 && g.frames==1024);
    assert(!cp_audio_codec_create(UINT64_C(1)<<23,1));
    for(unsigned bit=28;bit<=30;++bit) {
        exercise(bit,1000);exercise(bit,UINT32_MAX-111);
        exercise_full_queue(bit,UINT32_MAX-12345);
    }
    cp_audio_queue *q=cp_audio_queue_create(UINT64_C(1)<<30,20);assert(q);
    uint32_t random=UINT32_C(0x1268abcd);uint8_t packet[1416];int16_t out[2048];
    for(unsigned i=0;i<5000;++i) {
        random^=random<<13;random^=random>>17;random^=random<<5;
        size_t length=random%sizeof(packet)+1;
        for(size_t j=0;j<length;++j)packet[j]=(uint8_t)(random+j*73);
        assert(!cp_audio_queue_put(q,(uint32_t)(i*960+(random%5)*960),packet,length,(uint64_t)i*20000000));
        assert(!cp_audio_queue_read(q,out,random%2049,(uint64_t)i*20000000+100000000));
        if(i%97==0)cp_audio_queue_reset(q);
    }
    assert(cp_audio_queue_read(q,out,SIZE_MAX,0));
    cp_audio_queue_destroy(q);
    /* Verify transient jitter ride-out with 64-frame micro-ramp fade-out/fade-in
     * on a production latency_ms > 0 queue, and rebuffer drop after >= 200ms empty. */
    {
        uint64_t fmt = UINT64_C(1) << 30; /* 48 kHz mono Opus, 960 frames */
        cp_audio_geometry mg;
        assert(!cp_audio_geometry_for(fmt, &mg));
        cp_audio_codec *enc = cp_audio_codec_create(fmt, 1);
        cp_audio_queue *mq = cp_audio_queue_create(fmt, 60);
        assert(enc && mq);
        int16_t tone[960], buf[960];
        uint8_t pkt[CP_AUDIO_AU_MAX];
        for (unsigned j = 0; j < mg.frames; ++j)
            tone[j] = (int16_t)(16000 * cos(2 * 3.141592653589793 * 200.0 * j / mg.rate));
        /* Feed 3 packets to warm up encoder so last_sample is non-zero. */
        for (unsigned k = 0; k < 3; ++k) {
            int n = cp_audio_codec_encode(enc, tone, mg.frames, pkt, sizeof(pkt));
            assert(n > 0);
            assert(!cp_audio_queue_put(mq, 1000 + k * mg.frames, pkt, (unsigned)n, 1000000));
        }
        for (unsigned k = 0; k < 3; ++k) {
            assert(!cp_audio_queue_read(mq, buf, mg.frames, 100000000));
        }
        int16_t end_sample = buf[mg.frames - 1];
        assert(abs(end_sample) > 1000);
        /* Underrun read: first 64 frames ramp smoothly down from end_sample to 0. */
        assert(!cp_audio_queue_read(mq, buf, mg.frames, 120000000));
        assert(abs(buf[0]) > 0 && abs(buf[0]) < abs(end_sample));
        assert(buf[63] == 0 && buf[64] == 0 && buf[mg.frames - 1] == 0);
        /* Next AU arrives right after the 1-period gap -> fades in over 64 frames without stalling. */
        int n = cp_audio_codec_encode(enc, tone, mg.frames, pkt, sizeof(pkt));
        assert(n > 0);
        assert(!cp_audio_queue_put(mq, 1000 + 4 * mg.frames, pkt, (unsigned)n, 130000000));
        assert(!cp_audio_queue_read(mq, buf, mg.frames, 140000000));
        int32_t peak_after_ramp = 0;
        for (unsigned j = 64; j < mg.frames; ++j)
            if (abs(buf[j]) > peak_after_ramp) peak_after_ramp = abs(buf[j]);
        assert(abs(buf[0]) < 1000 && peak_after_ramp > 4000);
        cp_audio_queue_destroy(mq);
        cp_audio_codec_destroy(enc);
    }
    /* MainHigh buffered burst test (latency_ms=1000): 1.2 s bursts ahead of cursor
     * (total lead 2.2 s > old 2.0 s wipe cliff!) must produce ZERO resets and
     * bit-exact PCM, and a 300 ms Wi-Fi hole must NOT trigger a 1000 ms re-anchor. */
    {
        uint64_t fmt = UINT64_C(1) << 30; /* 48 kHz mono Opus, 960 frames = 20 ms/AU */
        cp_audio_geometry mg;
        assert(!cp_audio_geometry_for(fmt, &mg));
        cp_audio_codec *enc = cp_audio_codec_create(fmt, 1);
        cp_audio_codec *refdec = cp_audio_codec_create(fmt, 0);
        cp_audio_queue *bq = cp_audio_queue_create(fmt, 1000);
        assert(enc && refdec && bq);
        enum { TOTAL_AUS = 200 }; /* 4.0 s of audio in 60-AU (1.2 s) bursts */
        int16_t src[960];
        static int16_t ref_pcm[TOTAL_AUS * 960], got_pcm[TOTAL_AUS * 960];
        static uint8_t pkts[TOTAL_AUS][CP_AUDIO_AU_MAX];
        unsigned lens[TOTAL_AUS], dec_frames = 0;
        for (unsigned k = 0; k < TOTAL_AUS; ++k) {
            for (unsigned j = 0; j < mg.frames; ++j)
                src[j] = (int16_t)(12000 * sin(2 * 3.141592653589793 * 330.0 * (k * mg.frames + j) / mg.rate));
            int n = cp_audio_codec_encode(enc, src, mg.frames, pkts[k], CP_AUDIO_AU_MAX);
            assert(n > 0);
            lens[k] = (unsigned)n;
            assert(!cp_audio_codec_decode(refdec, pkts[k], (size_t)n, ref_pcm + k * mg.frames, mg.frames, &dec_frames));
            assert(dec_frames == mg.frames);
        }
        uint64_t now = 1000000000ULL;
        /* Burst 1 (AUs 0..109 = 2.2 s delivered upfront at t=0, lead > old 2.0 s wipe!). */
        for (unsigned k = 0; k < 110; ++k)
            assert(!cp_audio_queue_put(bq, 10000u + k * mg.frames, pkts[k], lens[k], now));
        now += 1000000000ULL + 1000000ULL; /* Start playout after 1000 ms latency_ms */
        for (unsigned k = 0; k < 50; ++k) {
            assert(!cp_audio_queue_read(bq, got_pcm + k * mg.frames, mg.frames, now));
            now += 20000000ULL;
        }
        /* Burst 2 (AUs 110..199 = 1.8 s more, pushing lead to 2.8 s!). */
        for (unsigned k = 110; k < TOTAL_AUS; ++k)
            assert(!cp_audio_queue_put(bq, 10000u + k * mg.frames, pkts[k], lens[k], now));
        for (unsigned k = 50; k < TOTAL_AUS; ++k) {
            assert(!cp_audio_queue_read(bq, got_pcm + k * mg.frames, mg.frames, now));
            now += 20000000ULL;
        }
        struct cp_audio_queue_stats st;
        cp_audio_queue_get_stats(bq, &st);
        assert(st.resets == 0);
        assert(st.late_drops == 0);
        assert(st.reanchors == 0);
        assert(st.max_lead_ms >= 2100u);
        assert(!memcmp(got_pcm, ref_pcm, sizeof(ref_pcm)));
        /* 300 ms hole (15 periods of 20 ms) must NOT re-anchor when latency_ms >= 250! */
        int16_t hole_buf[960];
        for (unsigned k = 0; k < 15; ++k) {
            assert(!cp_audio_queue_read(bq, hole_buf, mg.frames, now));
            now += 20000000ULL;
        }
        cp_audio_queue_get_stats(bq, &st);
        assert(st.reanchors == 0);
        /* Duplicate stale retransmits (100 copies of one old timestamp) must NOT reset! */
        for (unsigned k = 0; k < 100; ++k)
            assert(!cp_audio_queue_put(bq, 10000u, pkts[0], lens[0], now));
        cp_audio_queue_get_stats(bq, &st);
        assert(st.resets == 0);
        /* 96 distinct advancing late timestamps DO trigger escape-hatch reset and re-anchor. */
        for (unsigned k = 0; k < 96; ++k)
            assert(!cp_audio_queue_put(bq, 10000u + k * mg.frames, pkts[k % TOTAL_AUS], lens[k % TOTAL_AUS], now));
        cp_audio_queue_get_stats(bq, &st);
        assert(st.resets == 1);
        /* Re-anchor after >= 2.0 s silence (105 periods) clears have_input so resumed
         * stream with restarted/lower timestamps plays cleanly instead of blackholing. */
        now += 1000000000ULL + 1000000ULL;
        for (unsigned k = 0; k < 110; ++k) {
            assert(!cp_audio_queue_read(bq, hole_buf, mg.frames, now));
            now += 20000000ULL;
        }
        cp_audio_queue_get_stats(bq, &st);
        assert(st.reanchors >= 1);
        assert(!cp_audio_queue_put(bq, 500u, pkts[0], lens[0], now));
        now += 1000000000ULL + 1000000ULL;
        assert(!cp_audio_queue_read(bq, hole_buf, mg.frames, now));
        cp_audio_queue_get_stats(bq, &st);
        assert(st.resets == 1);
        cp_audio_queue_destroy(bq);
        cp_audio_codec_destroy(refdec);
        cp_audio_codec_destroy(enc);
    }
    /* Repeated micro-underruns stuck at ~0 ms cushion (e.g. bursts smaller than
     * the 2.0 s total-silence threshold) must re-anchor on the 3rd episode to
     * rebuild latency_ms headroom rather than stuttering indefinitely. */
    {
        uint64_t fmt = UINT64_C(1) << 30;
        cp_audio_geometry mg;
        assert(!cp_audio_geometry_for(fmt, &mg));
        cp_audio_codec *enc = cp_audio_codec_create(fmt, 1);
        cp_audio_queue *sq = cp_audio_queue_create(fmt, 600);
        assert(enc && sq);
        int16_t src[960], out[960];
        uint8_t pkt[CP_AUDIO_AU_MAX];
        for (unsigned j = 0; j < mg.frames; ++j)
            src[j] = (int16_t)(9000 * sin(2 * 3.141592653589793 * 440.0 * j / mg.rate));
        int plen = cp_audio_codec_encode(enc, src, mg.frames, pkt, sizeof(pkt));
        assert(plen > 0);
        uint64_t now = 1000000000ULL;
        uint32_t ts = 50000u;
        assert(!cp_audio_queue_put(sq, ts, pkt, (unsigned)plen, now));
        ts += mg.frames;
        now += 601000000ULL;
        assert(!cp_audio_queue_read(sq, out, mg.frames, now)); /* play 1 AU */
        now += 20000000ULL;
        /* Episode 1: brief empty hole -> no reanchor yet */
        assert(!cp_audio_queue_read(sq, out, mg.frames, now));
        ts += mg.frames;
        now += 20000000ULL;
        struct cp_audio_queue_stats st;
        cp_audio_queue_get_stats(sq, &st);
        assert(st.empty_events == 1 && st.reanchors == 0);
        /* Arrive 1 AU, play it (< 4 s healthy), then Episode 2 -> still no reanchor */
        assert(!cp_audio_queue_put(sq, ts, pkt, (unsigned)plen, now));
        assert(!cp_audio_queue_read(sq, out, mg.frames, now));
        ts += mg.frames;
        now += 20000000ULL;
        assert(!cp_audio_queue_read(sq, out, mg.frames, now));
        ts += mg.frames;
        now += 20000000ULL;
        cp_audio_queue_get_stats(sq, &st);
        assert(st.empty_events == 2 && st.reanchors == 0);
        /* Episode 3 triggers clean re-anchor so new burst rebuilds full cushion. */
        assert(!cp_audio_queue_put(sq, ts, pkt, (unsigned)plen, now));
        assert(!cp_audio_queue_read(sq, out, mg.frames, now));
        ts += mg.frames;
        now += 20000000ULL;
        assert(!cp_audio_queue_read(sq, out, mg.frames, now));
        cp_audio_queue_get_stats(sq, &st);
        assert(st.empty_events == 3 && st.reanchors == 1);
        /* Next incoming burst holds deadline for 600 ms before playing cleanly. */
        assert(!cp_audio_queue_put(sq, ts + mg.frames, pkt, (unsigned)plen, now));
        assert(!cp_audio_queue_read(sq, out, mg.frames, now + 100000000ULL));
        assert(out[0] == 0);
        assert(!cp_audio_queue_read(sq, out, mg.frames, now + 601000000ULL));
        cp_audio_queue_destroy(sq);
        cp_audio_codec_destroy(enc);
    }
    /* Missing-packet gap tests:
     * 1. Opus PLC on 1..3 lost frames (packets 2 and 3 missing, packet 4 queued):
     *    reading missing packet 2 conceals with Opus PLC (non-zero audio) and
     *    MUST NOT advance input_end past packet 2, so a late arrival of packet 3
     *    before packet 3's playout time is still accepted (late_drops == 0)
     *    and played cleanly!
     * 2. Long gap (> 3 consecutive missing Opus frames): frames 0..2 use Opus PLC,
     *    frame 3 falls back smoothly to micro-ramp silence and resumes with fade-in.
     * 3. Partial-period empty transition still fades out/in cleanly. */
    {
        uint64_t fmt = CP_AUDIO_OPUS_24K; /* 24 kHz mono Opus, 480 frames = 20 ms/AU */
        cp_audio_geometry mg;
        assert(!cp_audio_geometry_for(fmt, &mg) && mg.rate == 24000u && mg.frames == 480u);
        cp_audio_codec *enc = cp_audio_codec_create(fmt, 1);
        cp_audio_queue *gq = cp_audio_queue_create(fmt, 60);
        assert(enc && gq);
        int16_t tone[480], buf[480];
        uint8_t pkts[8][CP_AUDIO_AU_MAX];
        unsigned lens[8];
        for (unsigned k = 0; k < 8; ++k) {
            for (unsigned j = 0; j < mg.frames; ++j)
                tone[j] = (int16_t)(16000 * cos(2 * 3.141592653589793 * 250.0 * (k * mg.frames + j) / mg.rate));
            int n = cp_audio_codec_encode(enc, tone, mg.frames, pkts[k], CP_AUDIO_AU_MAX);
            assert(n > 0);
            lens[k] = (unsigned)n;
        }
        /* Queue packets 0, 1, and 4 (packets 2 and 3 initially missing). */
        uint64_t now = 1000000000ULL;
        assert(!cp_audio_queue_put(gq, 2000u + 0u * mg.frames, pkts[0], lens[0], now));
        assert(!cp_audio_queue_put(gq, 2000u + 1u * mg.frames, pkts[1], lens[1], now));
        assert(!cp_audio_queue_put(gq, 2000u + 4u * mg.frames, pkts[4], lens[4], now));
        now += 100000000ULL;
        /* Play packets 0 and 1 so decoder state and last_sample are hot. */
        assert(!cp_audio_queue_read(gq, buf, mg.frames, now));
        assert(!cp_audio_queue_read(gq, buf, mg.frames, now));
        int16_t pre_gap_sample = buf[mg.frames - 1];
        assert(abs(pre_gap_sample) > 1000);
        /* Read across missing packet 2: Opus PLC produces non-zero speech
         * continuation (not silence) and MUST NOT pop packet 4 yet! */
        assert(!cp_audio_queue_read(gq, buf, mg.frames, now));
        int32_t plc_peak = 0;
        for (unsigned j = 0; j < mg.frames; ++j)
            if (abs(buf[j]) > plc_peak) plc_peak = abs(buf[j]);
        assert(plc_peak > 2000);
        /* Late packet 3 arrives right before packet 3's playout! */
        assert(!cp_audio_queue_put(gq, 2000u + 3u * mg.frames, pkts[3], lens[3], now));
        struct cp_audio_queue_stats st;
        cp_audio_queue_get_stats(gq, &st);
        assert(st.late_drops == 0);
        assert(st.gap_events == 1);
        assert(st.gap_frames == mg.frames);
        /* Reading packet 3 plays real audio cleanly (no silence fade dip). */
        assert(!cp_audio_queue_read(gq, buf, mg.frames, now));
        int32_t peak_after_plc = 0;
        for (unsigned j = 0; j < mg.frames; ++j)
            if (abs(buf[j]) > peak_after_plc) peak_after_plc = abs(buf[j]);
        assert(peak_after_plc > 4000);
        /* Packet 4 still plays cleanly right after packet 3. */
        assert(!cp_audio_queue_read(gq, buf, mg.frames, now));
        cp_audio_queue_get_stats(gq, &st);
        assert(st.late_drops == 0 && st.gap_events == 1 && st.gap_frames == mg.frames);
        /* 4-frame gap (packets 2..5 missing, packet 6 queued): first 3 frames
         * use Opus PLC (1 single gap_event), 4th frame fades smoothly to silence,
         * and packet 6 resumes with 64-frame fade-in! */
        cp_audio_queue_reset(gq);
        assert(!cp_audio_queue_put(gq, 4000u + 0u * mg.frames, pkts[0], lens[0], now));
        assert(!cp_audio_queue_put(gq, 4000u + 1u * mg.frames, pkts[1], lens[1], now));
        assert(!cp_audio_queue_put(gq, 4000u + 6u * mg.frames, pkts[6], lens[6], now));
        now += 100000000ULL;
        assert(!cp_audio_queue_read(gq, buf, mg.frames, now));
        assert(!cp_audio_queue_read(gq, buf, mg.frames, now));
        for (unsigned k = 0; k < 3; ++k) {
            assert(!cp_audio_queue_read(gq, buf, mg.frames, now));
        }
        /* 4th consecutive missing frame exceeds OPUS_PLC_MAX_FRAMES -> silence ramp. */
        assert(!cp_audio_queue_read(gq, buf, mg.frames, now));
        assert(buf[63] == 0 && buf[mg.frames - 1] == 0);
        cp_audio_queue_get_stats(gq, &st);
        assert(st.gap_events == 2); /* 1 earlier + 1 contiguous 4-frame episode */
        assert(st.gap_frames == 5u * mg.frames);
        /* Packet 6 resumes with 64-frame fade-in from near zero. */
        assert(!cp_audio_queue_read(gq, buf, mg.frames, now));
        assert(abs(buf[0]) < 1500);
        /* Partial-period empty transition (remaining < RAMP_FRAMES): read frames-20
         * of packet 1, then read 40 frames crossing into empty with
         * remaining = 20 < 64 -> must still fade out and arm fade_in cleanly. */
        cp_audio_queue_reset(gq);
        assert(!cp_audio_queue_put(gq, 9000u, pkts[0], lens[0], now));
        assert(!cp_audio_queue_put(gq, 9000u + mg.frames, pkts[1], lens[1], now));
        now += 100000000ULL;
        assert(!cp_audio_queue_read(gq, buf, mg.frames, now));
        assert(!cp_audio_queue_read(gq, buf, mg.frames - 20u, now));
        int16_t tail_buf[64];
        memset(tail_buf, 0x55, sizeof(tail_buf));
        /* Consumes final 20 frames of packet 1 + 20 empty frames (remaining=20 < 64). */
        assert(!cp_audio_queue_read(gq, tail_buf, 40u, now));
        assert(abs(tail_buf[19]) > 500);
        assert(abs(tail_buf[20]) > 0 && abs(tail_buf[20]) < abs(tail_buf[19]));
        assert(tail_buf[39] == 0);
        /* Next packet arriving after empty must fade in from near zero. */
        assert(!cp_audio_queue_put(gq, 9000u + 2u * mg.frames + 20u, pkts[2], lens[2], now));
        assert(!cp_audio_queue_read(gq, buf, mg.frames, now));
        assert(abs(buf[0]) < 1500);
        cp_audio_queue_destroy(gq);
        cp_audio_codec_destroy(enc);
    }
    /* queued_ms and tail_silence_ms teardown telemetry (MainHigh/WAUDIO). */
    {
        uint64_t fmt = UINT64_C(1) << 30; /* 48 kHz mono Opus, 960 frames = 20 ms/AU */
        cp_audio_geometry mg;
        assert(!cp_audio_geometry_for(fmt, &mg));
        cp_audio_codec *enc = cp_audio_codec_create(fmt, 1);
        cp_audio_queue *tq = cp_audio_queue_create(fmt, 200);
        assert(enc && tq);
        int16_t src[960], buf[960];
        uint8_t pkts[10][CP_AUDIO_AU_MAX];
        unsigned lens[10];
        for (unsigned k = 0; k < 10; ++k) {
            for (unsigned j = 0; j < mg.frames; ++j)
                src[j] = (int16_t)(10000 * sin(2 * 3.141592653589793 * 440.0 * (k * mg.frames + j) / mg.rate));
            int n = cp_audio_codec_encode(enc, src, mg.frames, pkts[k], CP_AUDIO_AU_MAX);
            assert(n > 0);
            lens[k] = (unsigned)n;
        }
        uint64_t now = 1000000000ULL;
        struct cp_audio_queue_stats st;
        memset(&st, 0xFF, sizeof(st));
        cp_audio_queue_get_stats(NULL, &st);
        assert(st.queued_ms == 0 && st.tail_silence_ms == 0 && st.had_audio == 0 && st.resets == 0);
        cp_audio_queue_get_stats(tq, NULL);
        for (unsigned k = 0; k < 10; ++k)
            assert(!cp_audio_queue_put(tq, 5000u + k * mg.frames, pkts[k], lens[k], now));
        /* Pre-deadline silent read + zero-length + invalid read: never audible. */
        assert(cp_audio_queue_read(tq, buf, 70000u, now) == -1);
        assert(!cp_audio_queue_read(tq, buf, 0u, now));
        assert(!cp_audio_queue_read(tq, buf, mg.frames, now));
        cp_audio_queue_get_stats(tq, &st);
        assert(st.had_audio == 0 && st.tail_silence_ms == 0 && st.queued_ms == 200u);
        /* Half-AU read after deadline -> 9 AUs + 480 PCM frames = 190 ms left. */
        now += 201000000ULL;
        assert(!cp_audio_queue_read(tq, buf, mg.frames / 2u, now));
        cp_audio_queue_get_stats(tq, &st);
        assert(st.queued_ms == 190u && st.had_audio == 1);
        /* Drain remaining half + 9 AUs -> audible, queued_ms=0, tail_silence_ms < 20. */
        assert(!cp_audio_queue_read(tq, buf, mg.frames / 2u, now));
        for (unsigned k = 1; k < 10; ++k)
            assert(!cp_audio_queue_read(tq, buf, mg.frames, now));
        cp_audio_queue_get_stats(tq, &st);
        assert(st.had_audio == 1 && st.queued_ms == 0 && st.tail_silence_ms < 20u);
        unsigned base_tail = st.tail_silence_ms;
        /* 300 ms of empty reads (15 * 20 ms) includes re-anchor at 200 ms and keeps
         * accumulating trailing silence while !started (minus <= 64-frame ramp). */
        for (unsigned k = 0; k < 15; ++k)
            assert(!cp_audio_queue_read(tq, buf, mg.frames, now));
        cp_audio_queue_get_stats(tq, &st);
        assert(st.had_audio == 1 && st.reanchors >= 1 && st.queued_ms == 0);
        assert(st.tail_silence_ms >= 295u && st.tail_silence_ms <= base_tail + 301u);
        /* Post-reanchor pre-deadline read (count > 0 && now < deadline) keeps counting. */
        unsigned pre_dl_tail = st.tail_silence_ms;
        assert(!cp_audio_queue_put(tq, 1000u, pkts[5], lens[5], now));
        assert(!cp_audio_queue_read(tq, buf, mg.frames, now));
        cp_audio_queue_get_stats(tq, &st);
        assert(st.tail_silence_ms >= pre_dl_tail + 19u && st.queued_ms == 20u);
        /* Partial-audio + trailing-empty read in one call (base vs mutated out). */
        now += 201000000ULL;
        int16_t wide[960 * 3];
        assert(!cp_audio_queue_read(tq, wide, mg.frames * 3u, now));
        cp_audio_queue_get_stats(tq, &st);
        assert(st.had_audio == 1 && st.queued_ms == 0);
        assert(st.tail_silence_ms >= 35u && st.tail_silence_ms <= 60u);
        /* Explicit cp_audio_queue_reset clears segment telemetry (had_audio, tail_silence_ms, queued_ms). */
        assert(!cp_audio_queue_put(tq, 5000u, pkts[5], lens[5], now));
        cp_audio_queue_get_stats(tq, &st);
        assert(st.queued_ms == 20u);
        cp_audio_queue_reset(tq);
        cp_audio_queue_get_stats(tq, &st);
        assert(st.had_audio == 0 && st.tail_silence_ms == 0 && st.queued_ms == 0);
        /* Zero-latency queue empty path also tracks trailing silence cleanly. */
        cp_audio_queue *zq = cp_audio_queue_create(fmt, 0);
        assert(zq);
        assert(!cp_audio_queue_put(zq, 3000u, pkts[5], lens[5], now));
        now += 1000000ULL;
        assert(!cp_audio_queue_read(zq, buf, mg.frames, now));
        for (unsigned k = 0; k < 5; ++k)
            assert(!cp_audio_queue_read(zq, buf, mg.frames, now));
        cp_audio_queue_get_stats(zq, &st);
        assert(st.had_audio == 1 && st.queued_ms == 0 && st.tail_silence_ms >= 98u && st.tail_silence_ms <= 120u);
        cp_audio_queue_destroy(zq);
        cp_audio_queue_destroy(tq);
        cp_audio_codec_destroy(enc);
    }
    puts("wireless audio: real Opus 24k/48k encode/decode, PLC, reorder, duplicate, wrap, split reads, reset, micro-ramp, MainHigh bursts, gap retx, bounds PASS");
    return 0;
}
