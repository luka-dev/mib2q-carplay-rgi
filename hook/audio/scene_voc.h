/* ConvNetSplit (SCNSPLT1) and CroppedSplitNet M16/M24 (SCNSPLT2):
 * one fine FFT, frozen net-c trunk, 16/8 vocal room and 96-bin frequency /
 * frame tail, every control. No allocation on the hot path (scene_voc_init
 * uses one temporary heap buffer during setup to keep ARMv7 stack small).
 *
 * SCNSPLT1: seven LE u32 (16,8,32,48,32,1,K), SMSKNET1 trunk, full-spectrum
 *   room/tail tensors in splitnet_blob.py order. K=0..8.
 * SCNSPLT2: seven LE u32 (16,8,FH,32,16,1,0) with FH in {16,24}, SMSKNET1 trunk,
 *   cropped-room (100/98/96 halo) + upper trunk 36-ch pool + K=0 tail tensors.
 *
 * Both versions publish s->trunk_voc[257] (original net c row 0 at the same
 * timestamp/sequence) alongside s->post[0][257] (the learned vocal row).
 */
#ifndef SCENE_VOC_H
#define SCENE_VOC_H
#include "scene_mask.h"
#define SS_UCH 16
#define SS_UH 8
#define SS_U 24
#define SS_FH 32
#define SS_GH 48
#define SS_VH 32
#define SS_FB 96
#define SS_MB 65
#define SS_SRC 64
#define SS_POOL (6*SS_SRC + 10*SS_U)
#define SS_MLP (SS_U + SS_SRC + SS_GH + SS_U)
#define SS_MAX_LATE 8
#define SS_MAGIC "SCNSPLT1"
#define SS_ROOM_N (16*4*8+16+2*(16*16*5+16)+3*8*(16+8+2)+24*(36+1))
#define SS_TAIL_N (24+1+2*3*32*(24+32+2)+3*48*(SS_POOL+48+2)+32*(SS_MLP+1)+32+1)
#define SS_BLOB_BYTES (36+20+4*SMASK_NPARAM+4*(SS_ROOM_N+SS_TAIL_N))

/* SCNSPLT2 (CroppedSplitNet M16 / M24, K=0) */
#define SS2_MAGIC "SCNSPLT2"
#define SS2_GH 32
#define SS2_VH 16
#define SS2_UP_POOL (10 * (SMASK_CH + SMASK_HID))
#define SS2_FH_MAX 24
#define SS2_SRC_MAX (2 * SS2_FH_MAX)
#define SS2_POOL_MAX (6 * SS2_SRC_MAX + SS2_UP_POOL)
#define SS2_MLP_MAX (SS_U + SS2_SRC_MAX + SS2_GH)
#define SS2_TAIL_N(fh) (24+1 + 2*3*(fh)*(24+(fh)+2) + 3*SS2_GH*(6*2*(fh)+SS2_UP_POOL+SS2_GH+2) + SS2_VH*(SS_U+2*(fh)+SS2_GH+1) + SS2_VH+1)
#define SS2_BLOB_BYTES(fh) ((size_t)(36+20+4*SMASK_NPARAM+4*(SS_ROOM_N+SS2_TAIL_N(fh))))

struct scene_voc_v1 {
    float c1[32][SS_UCH] SMASK_ALIGN16, b1[SS_UCH] SMASK_ALIGN16;
    float c2[80][SS_UCH] SMASK_ALIGN16, b2[SS_UCH] SMASK_ALIGN16;
    float c3[80][SS_UCH] SMASK_ALIGN16, b3[SS_UCH] SMASK_ALIGN16;
    float ti[SS_UCH][3*SS_UH] SMASK_ALIGN16, th[SS_UH][3*SS_UH] SMASK_ALIGN16;
    float tb[3*SS_UH] SMASK_ALIGN16, tbn[SS_UH] SMASK_ALIGN16;
    float skip[36][SS_U] SMASK_ALIGN16, sb[SS_U] SMASK_ALIGN16;
    float vh[SS_U] SMASK_ALIGN16, vb;
    float fi[2][SS_U][3*SS_FH] SMASK_ALIGN16, fh[2][SS_FH][3*SS_FH] SMASK_ALIGN16;
    float fb[2][3*SS_FH] SMASK_ALIGN16, fbn[2][SS_FH] SMASK_ALIGN16;
    float gi[SS_POOL][3*SS_GH] SMASK_ALIGN16, gh[SS_GH][3*SS_GH] SMASK_ALIGN16;
    float gb[3*SS_GH] SMASK_ALIGN16, gbn[SS_GH] SMASK_ALIGN16;
    float w1[SS_MLP][SS_VH] SMASK_ALIGN16, mb[SS_VH] SMASK_ALIGN16, w2[SS_VH] SMASK_ALIGN16, m2;
    float tm[SMASK_BINS][SS_UH] SMASK_ALIGN16, g[SS_GH] SMASK_ALIGN16;
    float a1[SMASK_BINS+4][SS_UCH] SMASK_ALIGN16, a2[SMASK_BINS+4][SS_UCH] SMASK_ALIGN16;
    float x[SMASK_BINS][SS_U] SMASK_ALIGN16, src[SS_FB][SS_SRC] SMASK_ALIGN16;
    float hd[SS_MAX_LATE+1][SS_MB][SS_U] SMASK_ALIGN16;
    float sd[SS_MAX_LATE+1][SS_MB][SS_SRC] SMASK_ALIGN16;
    float pd[SS_MAX_LATE+1][SMASK_OUT][SMASK_BINS];
    float ed[SS_MAX_LATE+1][SMASK_BINS], rd[SS_MAX_LATE+1][SMASK_BINS];
    float ld[SS_MAX_LATE+1][2];
};

struct scene_voc_v2 {
    float c1[32][SS_UCH] SMASK_ALIGN16, b1[SS_UCH] SMASK_ALIGN16;
    float c2[80][SS_UCH] SMASK_ALIGN16, b2[SS_UCH] SMASK_ALIGN16;
    float c3[80][SS_UCH] SMASK_ALIGN16, b3[SS_UCH] SMASK_ALIGN16;
    float ti[SS_UCH][3*SS_UH] SMASK_ALIGN16, th[SS_UH][3*SS_UH] SMASK_ALIGN16;
    float tb[3*SS_UH] SMASK_ALIGN16, tbn[SS_UH] SMASK_ALIGN16;
    float skip[36][SS_U] SMASK_ALIGN16, sb[SS_U] SMASK_ALIGN16;
    float vh[SS_U] SMASK_ALIGN16, vb;
    /* Stored tightly with stride 3*fh / fh / pool / mlp_in per m_fh in {16,24} */
    float fi[2][SS_U * 3 * SS2_FH_MAX] SMASK_ALIGN16;
    float fh[2][SS2_FH_MAX * 3 * SS2_FH_MAX] SMASK_ALIGN16;
    float fb[2][3 * SS2_FH_MAX] SMASK_ALIGN16;
    float fbn[2][SS2_FH_MAX] SMASK_ALIGN16;
    float gi[SS2_POOL_MAX][3 * SS2_GH] SMASK_ALIGN16;
    float gh[SS2_GH][3 * SS2_GH] SMASK_ALIGN16;
    float gb[3 * SS2_GH] SMASK_ALIGN16;
    float gbn[SS2_GH] SMASK_ALIGN16;
    float w1[SS2_MLP_MAX][SS2_VH] SMASK_ALIGN16;
    float mb[SS2_VH] SMASK_ALIGN16, w2[SS2_VH] SMASK_ALIGN16, m2;
    float tm[SS_FB][SS_UH] SMASK_ALIGN16, g[SS2_GH] SMASK_ALIGN16;
    float a1[104][SS_UCH] SMASK_ALIGN16, a2[104][SS_UCH] SMASK_ALIGN16;
    float x[SS_FB][SS_U] SMASK_ALIGN16, src[SS_FB][SS2_SRC_MAX] SMASK_ALIGN16;
};

struct scene_voc {
    struct scene_mask trunk;
    int version, m_fh, late, run, pos, stride;
    union {
        struct scene_voc_v1 v1;
        struct scene_voc_v2 v2;
    } u;
    float trunk_voc[SMASK_BINS];
    float post[SMASK_OUT][SMASK_BINS], elig[SMASK_BINS], prot[SMASK_BINS];
    float lfe_bass, lfe_drum;
};

int scene_voc_init(struct scene_voc *s, const void *blob, size_t bytes);
void scene_voc_reset(struct scene_voc *s);
void scene_voc_set_level_ref(struct scene_voc *s, float ref);
/* 1 when the bundle t-K exists (first 2+K calls prime); all rows in s. */
int scene_voc_control(struct scene_voc *s, const float *in512, float *voc257);
/* Compatibility: every control is already computed at once. */
void scene_voc_set_one_shot(struct scene_voc *s, int on);
#define SVOC_BLOB_BYTES SS_BLOB_BYTES
#define SVOC_MAGIC SS_MAGIC
#define SVOC2_MAGIC SS2_MAGIC
#endif
