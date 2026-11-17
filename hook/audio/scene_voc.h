/* ConvNetSplit (conv2048s): one fine FFT, frozen net-c trunk, 16/8 vocal
 * room and 96-bin frequency / 48-state frame tail, every control. Experimental.
 * Blob: SCNSPLT1, seven LE u32 (16,8,32,48,32,1,K), SMSKNET1 trunk,
 * then tensors in splitnet_blob.py order. MLP always padded to 160 inputs.
 * K=0..8; all delivered rows describe the same control t-K. No allocation.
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
struct scene_voc {
    struct scene_mask trunk;
    int late, run, pos, stride;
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
    /* The trunk's outputs are delayed by K as well: one timestamp per bundle. */
    float pd[SS_MAX_LATE+1][SMASK_OUT][SMASK_BINS];
    float ed[SS_MAX_LATE+1][SMASK_BINS], rd[SS_MAX_LATE+1][SMASK_BINS];
    float post[SMASK_OUT][SMASK_BINS], elig[SMASK_BINS], prot[SMASK_BINS];
    float ld[SS_MAX_LATE+1][2], lfe_bass, lfe_drum;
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
#endif
