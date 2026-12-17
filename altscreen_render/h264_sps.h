/*
 * h264_sps.h — minimal H.264 Annex-B SPS frame-dimension parser.
 *
 * Extracts the cropped visible frame width/height from an Annex-B parameter-set
 * buffer (NAL type 7) so altscreen_render configures OMX 32m source buffers and
 * downsampling automatically for any cluster stream geometry (1440x542,
 * 1792x672, 1920x720, etc.) without restarting the renderer.
 *
 * QNX 6.5 ARMv7 gcc 4.4 / host C99 compatible; zero dynamic allocation.
 */
#ifndef ALTSCREEN_H264_SPS_H
#define ALTSCREEN_H264_SPS_H

#include <stdint.h>
#include <stddef.h>

typedef struct {
    const uint8_t *buf;
    size_t         len;
    size_t         bitpos;
    int            err;
} h264_bs_t;

static uint32_t h264_bs_read_bits(h264_bs_t *bs, unsigned n) {
    uint32_t val = 0;
    unsigned i;
    if (bs->err || n > 32u) { bs->err = 1; return 0; }
    if (bs->len > SIZE_MAX / 8u || n > bs->len * 8u - bs->bitpos) { bs->err = 1; return 0; }
    for (i = 0; i < n; ++i) {
        size_t pos = bs->bitpos++;
        val = (val << 1) | ((uint32_t)(bs->buf[pos >> 3] >> (7u - (pos & 7u))) & 1u);
    }
    return val;
}

static uint32_t h264_bs_read_ue(h264_bs_t *bs) {
    unsigned zeros = 0;
    uint32_t suffix;
    while (!bs->err && zeros < 32u) {
        if (h264_bs_read_bits(bs, 1u) != 0u) break;
        ++zeros;
    }
    if (bs->err || zeros >= 31u) { bs->err = 1; return 0; }
    if (zeros == 0u) return 0u;
    suffix = h264_bs_read_bits(bs, zeros);
    if (bs->err) return 0;
    return ((1u << zeros) - 1u) + suffix;
}

static int32_t h264_bs_read_se(h264_bs_t *bs) {
    uint32_t u = h264_bs_read_ue(bs);
    if (bs->err) return 0;
    return (u & 1u) ? (int32_t)((u + 1u) >> 1) : -(int32_t)(u >> 1);
}

static void h264_skip_scaling_list(h264_bs_t *bs, unsigned size) {
    int last_scale = 8;
    int next_scale = 8;
    unsigned j;
    for (j = 0; j < size && !bs->err; ++j) {
        if (next_scale != 0) {
            int32_t delta = h264_bs_read_se(bs);
            if (bs->err || delta < -128 || delta > 127) {
                bs->err = 1;
                return;
            }
            next_scale = (last_scale + (int)delta + 256) & 255;
        }
        last_scale = (next_scale == 0) ? last_scale : next_scale;
    }
}

static int h264_is_high_profile(uint32_t profile_idc) {
    switch (profile_idc) {
    case 44u: case 83u: case 86u: case 100u: case 110u:
    case 118u: case 122u: case 128u: case 134u: case 135u:
    case 138u: case 139u: case 244u:
        return 1;
    default:
        return 0;
    }
}

static int h264_parse_sps_rbsp(const uint8_t *rbsp, size_t len,
                               int *width_out, int *height_out) {
    h264_bs_t bs;
    uint32_t profile_idc, chroma_format_idc = 1u, separate_colour_plane = 0u;
    uint32_t poc_type, pic_w_mbs, pic_h_map, frame_mbs_only;
    uint32_t crop_flag, crop_l = 0, crop_r = 0, crop_t = 0, crop_b = 0;
    uint32_t coded_w, coded_h, crop_unit_x, crop_unit_y, sub_w = 2u, sub_h = 2u;
    int vis_w, vis_h;

    if (!rbsp || len < 4u || !width_out || !height_out) return -1;
    bs.buf = rbsp;
    bs.len = len;
    bs.bitpos = 0;
    bs.err = 0;

    profile_idc = h264_bs_read_bits(&bs, 8u);
    (void)h264_bs_read_bits(&bs, 8u); /* constraint_set_flags + reserved */
    (void)h264_bs_read_bits(&bs, 8u); /* level_idc */
    (void)h264_bs_read_ue(&bs);       /* seq_parameter_set_id */

    if (h264_is_high_profile(profile_idc)) {
        uint32_t scaling_present;
        chroma_format_idc = h264_bs_read_ue(&bs);
        if (chroma_format_idc > 3u) return -1;
        if (chroma_format_idc == 3u)
            separate_colour_plane = h264_bs_read_bits(&bs, 1u);
        (void)h264_bs_read_ue(&bs);   /* bit_depth_luma_minus8 */
        (void)h264_bs_read_ue(&bs);   /* bit_depth_chroma_minus8 */
        (void)h264_bs_read_bits(&bs, 1u); /* qpprime_y_zero_transform_bypass_flag */
        scaling_present = h264_bs_read_bits(&bs, 1u);
        if (scaling_present) {
            unsigned nlists = (chroma_format_idc != 3u) ? 8u : 12u;
            unsigned i;
            for (i = 0; i < nlists && !bs.err; ++i) {
                if (h264_bs_read_bits(&bs, 1u))
                    h264_skip_scaling_list(&bs, i < 6u ? 16u : 64u);
            }
        }
    }

    (void)h264_bs_read_ue(&bs);       /* log2_max_frame_num_minus4 */
    poc_type = h264_bs_read_ue(&bs);
    if (poc_type == 0u) {
        (void)h264_bs_read_ue(&bs);   /* log2_max_pic_order_cnt_lsb_minus4 */
    } else if (poc_type == 1u) {
        uint32_t cycle_len, i;
        (void)h264_bs_read_bits(&bs, 1u);
        (void)h264_bs_read_se(&bs);
        (void)h264_bs_read_se(&bs);
        cycle_len = h264_bs_read_ue(&bs);
        if (cycle_len > 255u) return -1;
        for (i = 0; i < cycle_len && !bs.err; ++i)
            (void)h264_bs_read_se(&bs);
    } else if (poc_type != 2u) {
        return -1;
    }

    (void)h264_bs_read_ue(&bs);       /* max_num_ref_frames */
    (void)h264_bs_read_bits(&bs, 1u); /* gaps_in_frame_num_value_allowed_flag */

    pic_w_mbs = h264_bs_read_ue(&bs);
    pic_h_map = h264_bs_read_ue(&bs);
    frame_mbs_only = h264_bs_read_bits(&bs, 1u);
    if (!frame_mbs_only)
        (void)h264_bs_read_bits(&bs, 1u); /* mb_adaptive_frame_field_flag */
    (void)h264_bs_read_bits(&bs, 1u);     /* direct_8x8_inference_flag */

    crop_flag = h264_bs_read_bits(&bs, 1u);
    if (crop_flag) {
        crop_l = h264_bs_read_ue(&bs);
        crop_r = h264_bs_read_ue(&bs);
        crop_t = h264_bs_read_ue(&bs);
        crop_b = h264_bs_read_ue(&bs);
    }
    if (bs.err) return -1;
    if (pic_w_mbs > 255u || pic_h_map > 255u) return -1;

    coded_w = (pic_w_mbs + 1u) * 16u;
    coded_h = (2u - frame_mbs_only) * (pic_h_map + 1u) * 16u;
    /* APQ8064 AVC decoder ceiling applies to coded MB dimensions, not just cropped visible. */
    if (coded_w > 1920u || coded_h > 1088u) return -1;

    /* ITU-T H.264 Table 6-1 & Section 7.4.2.1.1 crop units */
    if (separate_colour_plane || chroma_format_idc == 0u) {
        crop_unit_x = 1u;
        crop_unit_y = 2u - frame_mbs_only;
    } else {
        if (chroma_format_idc == 1u)      { sub_w = 2u; sub_h = 2u; }
        else if (chroma_format_idc == 2u) { sub_w = 2u; sub_h = 1u; }
        else                              { sub_w = 1u; sub_h = 1u; }
        crop_unit_x = sub_w;
        crop_unit_y = sub_h * (2u - frame_mbs_only);
    }

    /* Guard against uint32_t wrap in (crop_l + crop_r) * crop_unit_x. */
    if (crop_l > coded_w || crop_r > coded_w ||
        crop_t > coded_h || crop_b > coded_h) return -1;
    if ((crop_l + crop_r) * crop_unit_x >= coded_w) return -1;
    if ((crop_t + crop_b) * crop_unit_y >= coded_h) return -1;
    vis_w = (int)(coded_w - (crop_l + crop_r) * crop_unit_x);
    vis_h = (int)(coded_h - (crop_t + crop_b) * crop_unit_y);

    /* Guard against absurd sizes; APQ8064 AVC decoder ceiling is 1920x1088. */
    if (vis_w < 320 || vis_w > 1920 || vis_h < 240 || vis_h > 1088) return -1;
    if ((vis_w & 1) || (vis_h & 1)) return -1;

    *width_out = vis_w;
    *height_out = vis_h;
    return 0;
}

/* Locate the first SPS NAL (type 7) in an Annex-B buffer, strip emulation
 * prevention bytes (00 00 03), and return its cropped visible frame size. */
static int h264_sps_parse_annexb(const uint8_t *data, size_t len,
                                 int *width_out, int *height_out) {
    size_t i = 0;
    if (!data || len < 5u || !width_out || !height_out) return -1;

    while (i + 3u < len) {
        size_t nal_start = 0;
        size_t nal_end = len;
        if (data[i] == 0u && data[i + 1u] == 0u && data[i + 2u] == 1u) {
            nal_start = i + 3u;
        } else if (i + 4u < len && data[i] == 0u && data[i + 1u] == 0u &&
                   data[i + 2u] == 0u && data[i + 3u] == 1u) {
            nal_start = i + 4u;
        } else {
            ++i;
            continue;
        }
        /* Find next start code */
        i = nal_start;
        while (i + 2u < len) {
            if (data[i] == 0u && data[i + 1u] == 0u &&
                (data[i + 2u] == 1u ||
                 (i + 3u < len && data[i + 2u] == 0u && data[i + 3u] == 1u))) {
                nal_end = i;
                break;
            }
            ++i;
        }
        if (nal_start < nal_end && (data[nal_start] & 0x9fu) == 7u &&
            (data[nal_start] & 0x60u) != 0u) {
            uint8_t rbsp[512];
            size_t rbsp_len = 0;
            size_t p;
            unsigned zeros = 0;
            for (p = nal_start + 1u; p < nal_end && rbsp_len < sizeof(rbsp); ++p) {
                uint8_t b = data[p];
                if (zeros >= 2u && b == 3u && p + 1u < nal_end && data[p + 1u] <= 3u) {
                    zeros = 0;
                    continue; /* emulation_prevention_three_byte */
                }
                rbsp[rbsp_len++] = b;
                zeros = (b == 0u) ? (zeros + 1u) : 0u;
            }
            if (h264_parse_sps_rbsp(rbsp, rbsp_len, width_out, height_out) == 0)
                return 0;
        }
    }
    return -1;
}

#endif /* ALTSCREEN_H264_SPS_H */
