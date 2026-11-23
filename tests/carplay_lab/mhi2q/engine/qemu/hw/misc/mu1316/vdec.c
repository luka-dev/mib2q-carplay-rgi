/* Host H.264 decode for the lab's OMX stand-in. The MU1316 guest has no Qualcomm
 * VIDC hardware; the guest hands each Annex-B access unit to this decoder
 * through the virt-gpu media-control page and gets packed R,G,B,A rows back.
 * Two independent streams: 0 = main screen (dio_manager's OMX shim),
 * 1 = AltScreen (the lab altscreen_render sink). */
#include <stdio.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>

#define MU1316_VDEC_STREAMS 2

static struct {
    AVCodecContext *ctx;
    AVFrame *frame, *latest;
    AVPacket *pkt;
    struct SwsContext *sws;
    unsigned frames;
} dec[MU1316_VDEC_STREAMS];

void mu1316_vdec_reset(int stream);
int mu1316_vdec_decode(int stream, const uint8_t *in, int len, uint8_t *out, int out_w, int out_h,
                       int *src_w, int *src_h);

void mu1316_vdec_reset(int stream)
{
    if (stream < 0 || stream >= MU1316_VDEC_STREAMS) {
        return;
    }
    avcodec_free_context(&dec[stream].ctx);
    sws_freeContext(dec[stream].sws);
    dec[stream].sws = NULL;
    dec[stream].frames = 0;
}

/* 1: a frame was written to out (out_w x out_h, scaled if the stream differs),
 * 0: the decoder wants more data, -1: error. */
int mu1316_vdec_decode(int stream, const uint8_t *in, int len, uint8_t *out, int out_w, int out_h,
                       int *src_w, int *src_h)
{
    int r, got = 0;

    if (stream < 0 || stream >= MU1316_VDEC_STREAMS) {
        return -1;
    }
    typeof(dec[0]) *d = &dec[stream];
    if (!d->ctx) {
        const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);

        if (!codec || !(d->ctx = avcodec_alloc_context3(codec))) {
            return -1;
        }
        /* CarPlay sends no B-frames: one picture out per access unit in. */
        d->ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
        d->ctx->thread_count = 1;
        if (avcodec_open2(d->ctx, codec, NULL) < 0) {
            avcodec_free_context(&d->ctx);
            return -1;
        }
        if (!d->frame) {
            d->frame = av_frame_alloc();
            d->latest = av_frame_alloc();
            d->pkt = av_packet_alloc();
        }
    }
    if (!d->frame || !d->latest || !d->pkt || av_new_packet(d->pkt, len) < 0) {
        return -1;
    }
    memcpy(d->pkt->data, in, len);
    r = avcodec_send_packet(d->ctx, d->pkt);
    av_packet_unref(d->pkt);
    if (r < 0) {
        return -1;
    }
    /* Drain: never leave a decoded picture queued behind the next input. */
    for (;;) {
        r = avcodec_receive_frame(d->ctx, d->frame);
        if (r == AVERROR(EAGAIN)) {
            break;
        }
        if (r < 0) {
            av_frame_unref(d->latest);
            return -1;
        }
        av_frame_unref(d->latest);
        av_frame_move_ref(d->latest, d->frame);
        got = 1;
    }
    if (!got) {
        return 0;
    }
    d->sws = sws_getCachedContext(d->sws, d->latest->width, d->latest->height, d->latest->format,
                                  out_w, out_h, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
    if (!d->sws) {
        av_frame_unref(d->latest);
        return -1;
    }
    sws_scale(d->sws, (const uint8_t *const *)d->latest->data, d->latest->linesize, 0,
              d->latest->height, (uint8_t *[4]){ out }, (int[4]){ out_w * 4 });
    *src_w = d->latest->width;
    *src_h = d->latest->height;
    av_frame_unref(d->latest);
    if (++d->frames == 1 || d->frames % 300 == 0) {
        fprintf(stderr, "MHI2Q_VDEC stream=%d frames=%u coded=%dx%d\n",
                stream, d->frames, *src_w, *src_h);
    }
    return 1;
}
