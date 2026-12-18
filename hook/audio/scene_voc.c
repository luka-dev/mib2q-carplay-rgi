#include "scene_voc.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define SVOC_NEON 1
#else
#define SVOC_NEON 0
#endif

/* y[0..nout) += sum over j of wt[j][0..nout) * x[j]: sixteen outputs stay in registers while the inputs go by
 * (a load and a multiply-add per four products, no store inside).  nout is a multiple of four; full tiles keep sixteen outputs in registers. */
static void matvec_t(float *y, const float *wt, const float *x, int nin, int nout)
{
    int o, j;
#if SVOC_NEON
    for (o = 0; o + 16 <= nout; o += 16) {
        float32x4_t a0 = vld1q_f32(y + o), a1 = vld1q_f32(y + o + 4), a2 = vld1q_f32(y + o + 8), a3 = vld1q_f32(y + o + 12);
        for (j = 0; j < nin; j++) {
            const float *w = wt + (size_t)j * (size_t)nout + (size_t)o;
            const float32x4_t s = vdupq_n_f32(x[j]);
            a0 = vmlaq_f32(a0, vld1q_f32(w), s);      a1 = vmlaq_f32(a1, vld1q_f32(w + 4), s);
            a2 = vmlaq_f32(a2, vld1q_f32(w + 8), s);  a3 = vmlaq_f32(a3, vld1q_f32(w + 12), s);
        }
        vst1q_f32(y + o, a0); vst1q_f32(y + o + 4, a1); vst1q_f32(y + o + 8, a2); vst1q_f32(y + o + 12, a3);
    }
    for (; o < nout; o += 4) {
        float32x4_t a = vld1q_f32(y + o);
        for (j = 0; j < nin; j++) {
            const float *w = wt + (size_t)j * (size_t)nout + (size_t)o;
            a = vmlaq_n_f32(a, vld1q_f32(w), x[j]);
        }
        vst1q_f32(y + o, a);
    }
#else
    for (o = 0; o < nout; o++) {
        float acc = y[o];
        for (j = 0; j < nin; j++) acc += wt[(size_t)j * nout + o] * x[j];
        y[o] = acc;
    }
#endif
}

/* Continued-fraction Pade [11/10], clamped to [-1,1], float error < 1e-6
 * over [-9,9]. The former [7/6] +/-4.97 clamp accumulated ~0.01 posterior
 * error through trained frequency GRUs and failed after cold calibration.
 * Only this learned branch uses the tighter approximation; net c is intact. */
static inline float tanh_r(float x)
{
    float x2,p,q,y;
    if(x>9.0f)x=9.0f;else if(x<-9.0f)x=-9.0f;
    x2=x*x;
    p=x*(13749310575.0f+x2*(1964187225.0f+x2*(64324260.0f+x2*(675675.0f+x2*(2145.0f+x2)))));
    q=13749310575.0f+x2*(6547290750.0f+x2*(413513100.0f+x2*(7567560.0f+x2*(45045.0f+x2*66.0f))));
    y=p/q;return y>1.0f?1.0f:(y<-1.0f?-1.0f:y);
}
static inline float sigm_r(float x) { return 0.5f + 0.5f * tanh_r(0.5f * x); }

#if SVOC_NEON
static inline float32x4_t tanh4(float32x4_t x)
{
    float32x4_t x2, p, q;
    x = vminq_f32(vmaxq_f32(x, vdupq_n_f32(-9.0f)), vdupq_n_f32(9.0f));
    x2 = vmulq_f32(x, x);
    p = vaddq_f32(vdupq_n_f32(2145.0f), x2);
    p = vmlaq_f32(vdupq_n_f32(675675.0f), x2, p);
    p = vmlaq_f32(vdupq_n_f32(64324260.0f), x2, p);
    p = vmlaq_f32(vdupq_n_f32(1964187225.0f), x2, p);
    p = vmulq_f32(x, vmlaq_f32(vdupq_n_f32(13749310575.0f), x2, p));
    q = vmlaq_n_f32(vdupq_n_f32(45045.0f), x2, 66.0f);
    q = vmlaq_f32(vdupq_n_f32(7567560.0f), x2, q);
    q = vmlaq_f32(vdupq_n_f32(413513100.0f), x2, q);
    q = vmlaq_f32(vdupq_n_f32(6547290750.0f), x2, q);
    q = vmlaq_f32(vdupq_n_f32(13749310575.0f), x2, q);
#if defined(__aarch64__)
    return vminq_f32(vmaxq_f32(vdivq_f32(p, q), vdupq_n_f32(-1.0f)), vdupq_n_f32(1.0f));
#else
    {   /* ARMv7 has no vector divide: the estimate and two Newton steps, as scene_mask.c */
        float32x4_t r = vrecpeq_f32(q);
        r = vmulq_f32(r, vrecpsq_f32(q, r));
        r = vmulq_f32(r, vrecpsq_f32(q, r));
        return vminq_f32(vmaxq_f32(vmulq_f32(p, r), vdupq_n_f32(-1.0f)), vdupq_n_f32(1.0f));
    }
#endif
}
static inline float32x4_t sigm4(float32x4_t x) { return vmlaq_n_f32(vdupq_n_f32(0.5f), tanh4(vmulq_n_f32(x, 0.5f)), 0.5f); }
#endif

#ifdef SPA_STEREO_UPMIX_TESTING
float spa_scene_voc_test_tanh(float x)
{
#if SVOC_NEON
    return vgetq_lane_f32(tanh4(vdupq_n_f32(x)), 0);
#else
    return tanh_r(x);
#endif
}
#endif

/* one GRU step, PyTorch's: a = W_ih x + b (given), u = W_hh h, h -> h'.  Rows r, z, n;
 * n = tanh(a_n + r (u_n + b_hn)), h' = n + z (h - n).  nh is a multiple of 4. */
static void gru_gates(float *h, const float *a, const float *u, const float *bn, int nh)
{
    int j;
#if SVOC_NEON
    for (j = 0; j < nh; j += 4) {
        const float32x4_t r = sigm4(vaddq_f32(vld1q_f32(a + j), vld1q_f32(u + j)));
        const float32x4_t z = sigm4(vaddq_f32(vld1q_f32(a + nh + j), vld1q_f32(u + nh + j)));
        const float32x4_t n = tanh4(vmlaq_f32(vld1q_f32(a + 2 * nh + j), r, vaddq_f32(vld1q_f32(u + 2 * nh + j), vld1q_f32(bn + j))));
        vst1q_f32(h + j, vmlaq_f32(n, z, vsubq_f32(vld1q_f32(h + j), n)));
    }
#else
    for (j = 0; j < nh; j++) {
        const float r = sigm_r(a[j] + u[j]), z = sigm_r(a[nh + j] + u[nh + j]);
        const float n = tanh_r(a[2 * nh + j] + r * (u[2 * nh + j] + bn[j]));
        h[j] = n + z * (h[j] - n);
    }
#endif
}

static void act(float *x, int n) {
    int j;
#if SVOC_NEON
    for (j=0;j<n;j+=4) vst1q_f32(x+j,tanh4(vld1q_f32(x+j)));
#else
    for (j=0;j<n;j++) x[j]=tanh_r(x[j]);
#endif
}

/* Read little-endian float32 via byte cursor + memcpy (no strict-aliasing UB). */
static float rd_f32(const unsigned char **cur)
{
    float x;
    memcpy(&x, *cur, sizeof x);
    *cur += sizeof x;
    return x;
}
/* Copy native [out][in] to the register-tiled [in][out] layout. */
static void matrix(float *dst, const unsigned char **p, int ni, int no) {
    int i,o; for(o=0;o<no;o++) for(i=0;i<ni;i++) dst[i*no+o]=rd_f32(p);
}
static void vector(float *dst, const unsigned char **p, int n) {
    int i; for(i=0;i<n;i++) dst[i]=rd_f32(p);
}
static void gru_load(float *wi, float *wh, float *b, float *bn, const unsigned char **p, int ni, int nh) {
    float bi[3*SS_GH],bh[3*SS_GH]; int i;
    matrix(wi,p,ni,3*nh); matrix(wh,p,nh,3*nh);
    vector(bi,p,3*nh); vector(bh,p,3*nh);
    for(i=0;i<3*nh;i++) b[i]=bi[i]+(i<2*nh?bh[i]:0);
    for(i=0;i<nh;i++) bn[i]=bh[2*nh+i];
}

static void lfe_from_trunk(const struct scene_mask *m, float *bass_out, float *drum_out)
{
    float den = 0.0f, bass = 0.0f, drum = 0.0f;
    int b, k;
    for (b = 0; b < 2; b++) {
        float w = 1e-12f;
        for (k = b ? 4 * b - 2 : 0; k < 4 * b + 2; k++)
            w += m->L[k].re * m->L[k].re + m->L[k].im * m->L[k].im +
                 m->R[k].re * m->R[k].re + m->R[k].im * m->R[k].im;
        bass += w * m->post[2][b];
        drum += w * m->post[1][b];
        den += w;
    }
    *bass_out = bass / den;
    *drum_out = drum / den;
}

void scene_voc_reset(struct scene_voc *s) {
    scene_mask_reset(&s->trunk);
    if (s->version == 2) {
        memset(s->u.v2.tm, 0, sizeof s->u.v2.tm);
        memset(s->u.v2.g,  0, sizeof s->u.v2.g);
        memset(s->u.v2.a1, 0, sizeof s->u.v2.a1);
        memset(s->u.v2.a2, 0, sizeof s->u.v2.a2);
    } else {
        memset(s->u.v1.tm, 0, sizeof s->u.v1.tm);
        memset(s->u.v1.g,  0, sizeof s->u.v1.g);
        memset(s->u.v1.a1, 0, sizeof s->u.v1.a1);
        memset(s->u.v1.a2, 0, sizeof s->u.v1.a2);
        memset(s->u.v1.hd, 0, sizeof s->u.v1.hd);
        memset(s->u.v1.sd, 0, sizeof s->u.v1.sd);
        memset(s->u.v1.pd, 0, sizeof s->u.v1.pd);
        memset(s->u.v1.ed, 0, sizeof s->u.v1.ed);
        memset(s->u.v1.rd, 0, sizeof s->u.v1.rd);
        memset(s->u.v1.ld, 0, sizeof s->u.v1.ld);
    }
    memset(s->trunk_voc, 0, sizeof s->trunk_voc);
    memset(s->post, 0, sizeof s->post);
    memset(s->elig, 0, sizeof s->elig);
    memset(s->prot, 0, sizeof s->prot);
    s->lfe_bass = s->lfe_drum = 0.0f;
    s->run = 0; s->pos = 0;
}

void scene_voc_set_level_ref(struct scene_voc *s, float ref) { scene_mask_set_level_ref(&s->trunk, ref); }

int scene_voc_init(struct scene_voc *s, const void *blob, size_t bytes) {
    const unsigned char *raw = (const unsigned char *)blob;
    uint32_t hdr[7];
    struct scene_mask_weights *w;
    const unsigned char *p;
    size_t i;
    int ver;

    if (!s || !blob || ((uintptr_t)blob & 3u) || bytes < 36u + sizeof(*w)) return -1;
    if (memcmp(raw, SS_MAGIC, 8) == 0) ver = 1;
    else if (memcmp(raw, SS2_MAGIC, 8) == 0) ver = 2;
    else return -1;

    memcpy(hdr, raw + 8, sizeof hdr);
    if (ver == 1) {
        if (bytes != SS_BLOB_BYTES) return -1;
        if (hdr[0] != SS_UCH || hdr[1] != SS_UH || hdr[2] != SS_FH || hdr[3] != SS_GH ||
            hdr[4] != SS_VH || hdr[5] != 1 || hdr[6] > SS_MAX_LATE) return -1;
    } else {
        if (hdr[0] != SS_UCH || hdr[1] != SS_UH || (hdr[2] != 16u && hdr[2] != 24u) ||
            hdr[3] != SS2_GH || hdr[4] != SS2_VH || hdr[5] != 1 || hdr[6] != 0) return -1;
        if (bytes != SS2_BLOB_BYTES(hdr[2])) return -1;
    }

    /* Copy the embedded trunk into heap-allocated typed storage to preserve
     * C99 effective-type rules without putting 32.5 KB on the ARMv7 stack. */
    w = (struct scene_mask_weights *)malloc(sizeof(*w));
    if (!w) return -1;
    memcpy(w, raw + 36, sizeof(*w));
    if (!scene_mask_weights_valid(w)) { free(w); return -1; }
    for (i = 36 + sizeof(*w); i < bytes; i += 4) {
        float x;
        memcpy(&x, raw + i, 4);
        if (!isfinite(x)) { free(w); return -1; }
    }
    p = raw + 36 + sizeof(*w);
    if (scene_mask_init(&s->trunk, w)) { free(w); return -1; }
    free(w);

    s->version = ver;
    s->m_fh = (int)hdr[2];
    s->late = (int)hdr[6];
    s->stride = 1;

    if (ver == 1) {
        struct scene_voc_v1 *v = &s->u.v1;
        matrix(&v->c1[0][0], &p, 32, SS_UCH); vector(v->b1, &p, SS_UCH);
        matrix(&v->c2[0][0], &p, 80, SS_UCH); vector(v->b2, &p, SS_UCH);
        matrix(&v->c3[0][0], &p, 80, SS_UCH); vector(v->b3, &p, SS_UCH);
        gru_load(&v->ti[0][0], &v->th[0][0], v->tb, v->tbn, &p, SS_UCH, SS_UH);
        matrix(&v->skip[0][0], &p, 36, SS_U); vector(v->sb, &p, SS_U);
        vector(v->vh, &p, SS_U); vector(&v->vb, &p, 1);
        for (i = 0; i < 2; i++) gru_load(&v->fi[i][0][0], &v->fh[i][0][0], v->fb[i], v->fbn[i], &p, SS_U, SS_FH);
        gru_load(&v->gi[0][0], &v->gh[0][0], v->gb, v->gbn, &p, SS_POOL, SS_GH);
        matrix(&v->w1[0][0], &p, SS_MLP, SS_VH); vector(v->mb, &p, SS_VH); vector(v->w2, &p, SS_VH); vector(&v->m2, &p, 1);
    } else {
        struct scene_voc_v2 *v = &s->u.v2;
        const int fh = s->m_fh;
        const int pool = 6 * (2 * fh) + SS2_UP_POOL;
        const int mlp_in = SS_U + 2 * fh + SS2_GH;
        memset(v, 0, sizeof *v);
        matrix(&v->c1[0][0], &p, 32, SS_UCH); vector(v->b1, &p, SS_UCH);
        matrix(&v->c2[0][0], &p, 80, SS_UCH); vector(v->b2, &p, SS_UCH);
        matrix(&v->c3[0][0], &p, 80, SS_UCH); vector(v->b3, &p, SS_UCH);
        gru_load(&v->ti[0][0], &v->th[0][0], v->tb, v->tbn, &p, SS_UCH, SS_UH);
        matrix(&v->skip[0][0], &p, 36, SS_U); vector(v->sb, &p, SS_U);
        vector(v->vh, &p, SS_U); vector(&v->vb, &p, 1);
        for (i = 0; i < 2; i++) gru_load(v->fi[i], v->fh[i], v->fb[i], v->fbn[i], &p, SS_U, fh);
        gru_load(&v->gi[0][0], &v->gh[0][0], v->gb, v->gbn, &p, pool, SS2_GH);
        matrix(&v->w1[0][0], &p, mlp_in, SS2_VH); vector(v->mb, &p, SS2_VH); vector(v->w2, &p, SS2_VH); vector(&v->m2, &p, 1);
    }
    scene_voc_reset(s);
    return 0;
}

static void room_v1(struct scene_voc *s) {
    struct scene_voc_v1 *v = &s->u.v1;
    int b,i,k,c; float x[80] SMASK_ALIGN16, t[SS_UCH] SMASK_ALIGN16;
    float a[3*SS_UH] SMASK_ALIGN16,u[3*SS_UH] SMASK_ALIGN16,h[36] SMASK_ALIGN16;
    for(b=0;b<SMASK_BINS;b++) {
        for(i=0;i<4;i++) for(k=0;k<8;k++) {int f=4*b+k-4; x[i*8+k]=(f<0||f>=SMASK_FBINS)?0:s->trunk.feat[i][SMASK_PAD+f];}
        memcpy(t,v->b1,sizeof t); matvec_t(t,&v->c1[0][0],x,32,SS_UCH); act(t,SS_UCH);
        memcpy(v->a1[b+2],t,sizeof t);
    }
    for(c=0;c<2;c++) {
        float (*src)[SS_UCH]=c?v->a2:v->a1, (*dst)[SS_UCH]=c?v->a1:v->a2;
        const float *w=c?&v->c3[0][0]:&v->c2[0][0], *bias=c?v->b3:v->b2;
        for(b=0;b<SMASK_BINS;b++) {
            for(i=0;i<SS_UCH;i++) for(k=0;k<5;k++) x[i*5+k]=src[b+k][i];
            memcpy(t,bias,sizeof t); matvec_t(t,w,x,80,SS_UCH);
            for(i=0;i<SS_UCH;i++) t[i]+=src[b+2][i];
            act(t,SS_UCH); memcpy(dst[b+2],t,sizeof t);
        }
    }
    for(b=0;b<SMASK_BINS;b++) {
        memcpy(a,v->tb,sizeof a); memset(u,0,sizeof u);
        matvec_t(a,&v->ti[0][0],v->a1[b+2],SS_UCH,3*SS_UH);
        matvec_t(u,&v->th[0][0],v->tm[b],SS_UH,3*SS_UH);
        gru_gates(v->tm[b],a,u,v->tbn,SS_UH);
        for(i=0;i<SMASK_CH;i++) h[i]=s->trunk.h3[i][SMASK_PAD+b];
        for(i=0;i<SMASK_HID;i++) h[SMASK_CH+i]=s->trunk.h[i][SMASK_PAD+b];
        memcpy(v->x[b],v->sb,sizeof v->sb); matvec_t(v->x[b],&v->skip[0][0],h,36,SS_U);
        for(i=0;i<SS_UCH;i++) v->x[b][i]+=v->a1[b+2][i];
        for(i=0;i<SS_UH;i++) v->x[b][SS_UCH+i]+=v->tm[b][i];
    }
}

static int control_v1(struct scene_voc *s, float *voc257) {
    struct scene_voc_v1 *v = &s->u.v1;
    int b,d,i,old; float h[SS_FH] SMASK_ALIGN16, a[3*SS_GH] SMASK_ALIGN16, u[3*SS_GH] SMASK_ALIGN16;
    float pool[SS_POOL] SMASK_ALIGN16, bias[SS_VH] SMASK_ALIGN16;
    room_v1(s);
    for(d=0;d<2;d++) {
        memset(h,0,sizeof h);
        for(b=d?SS_FB-1:0;b>=0&&b<SS_FB;b+=d?-1:1) {
            memcpy(a,v->fb[d],sizeof v->fb[d]); memset(u,0,3*SS_FH*sizeof(float));
            matvec_t(a,&v->fi[d][0][0],v->x[b],SS_U,3*SS_FH);
            matvec_t(u,&v->fh[d][0][0],h,SS_FH,3*SS_FH);
            gru_gates(h,a,u,v->fbn[d],SS_FH); memcpy(v->src[b]+d*SS_FH,h,sizeof h);
        }
    }
    memset(pool,0,sizeof pool);
    for(b=0;b<SS_FB;b++) for(i=0;i<SS_SRC;i++) pool[b/16*SS_SRC+i]+=v->src[b][i]*(1.0f/16.0f);
    for(b=SS_FB;b<256;b++) for(i=0;i<SS_U;i++) pool[6*SS_SRC+(b-SS_FB)/16*SS_U+i]+=v->x[b][i]*(1.0f/16.0f);
    memcpy(a,v->gb,sizeof v->gb); memset(u,0,sizeof u);
    matvec_t(a,&v->gi[0][0],pool,SS_POOL,3*SS_GH); matvec_t(u,&v->gh[0][0],v->g,SS_GH,3*SS_GH);
    gru_gates(v->g,a,u,v->gbn,SS_GH);
    memcpy(v->hd[s->pos],v->x,sizeof v->hd[0]); memcpy(v->sd[s->pos],v->src,sizeof v->sd[0]);
    for(i=0;i<SMASK_OUT;i++) memcpy(v->pd[s->pos][i],s->trunk.post[i],SMASK_BINS*sizeof(float));
    memcpy(v->ed[s->pos],s->trunk.elig,sizeof v->ed[0]); memcpy(v->rd[s->pos],s->trunk.prot,sizeof v->rd[0]);
    lfe_from_trunk(&s->trunk, &v->ld[s->pos][0], &v->ld[s->pos][1]);
    old=(s->pos+SS_MAX_LATE+1-s->late)%(SS_MAX_LATE+1);
    s->lfe_bass=v->ld[old][0]; s->lfe_drum=v->ld[old][1];
    memcpy(s->post,v->pd[old],sizeof s->post);
    memcpy(s->trunk_voc,v->pd[old][0],sizeof s->trunk_voc);
    memcpy(s->elig,v->ed[old],sizeof s->elig); memcpy(s->prot,v->rd[old],sizeof s->prot);
    memcpy(bias,v->mb,sizeof bias); matvec_t(bias,&v->w1[SS_U+SS_SRC][0],v->g,SS_GH,SS_VH);
    for(b=0;b<SS_MB;b++) {
        float mv[SS_VH] SMASK_ALIGN16, z=v->vb+v->m2;
        memcpy(mv,bias,sizeof mv);
        matvec_t(mv,&v->w1[0][0],v->hd[old][b],SS_U,SS_VH);
        matvec_t(mv,&v->w1[SS_U][0],v->sd[old][b],SS_SRC,SS_VH);
        if(s->late) matvec_t(mv,&v->w1[SS_U+SS_SRC+SS_GH][0],v->x[b],SS_U,SS_VH);
        act(mv,SS_VH);
        for(i=0;i<SS_U;i++) z+=v->vh[i]*v->hd[old][b][i];
        for(i=0;i<SS_VH;i++) z+=v->w2[i]*mv[i];
        s->post[0][b]=sigm_r(z);
    }
    s->pos=(s->pos+1)%(SS_MAX_LATE+1);
    if(s->run<s->late) {s->run++; return 0;}
    if(voc257) memcpy(voc257,s->post[0],SMASK_BINS*sizeof(float));
    return 1;
}

static int control_v2(struct scene_voc *s, float *voc257) {
    struct scene_voc_v2 *v = &s->u.v2;
    const int fh = s->m_fh;
    const int src_w = 2 * fh;
    const int pool_w = 6 * src_w + SS2_UP_POOL;
    int b, i, k, d;
    float x80[80] SMASK_ALIGN16, t16[SS_UCH] SMASK_ALIGN16;
    float a_t[3 * SS_UH] SMASK_ALIGN16, u_t[3 * SS_UH] SMASK_ALIGN16, h36[36] SMASK_ALIGN16;
    float hf[SS2_FH_MAX] SMASK_ALIGN16, af[3 * SS2_FH_MAX] SMASK_ALIGN16, uf[3 * SS2_FH_MAX] SMASK_ALIGN16;
    float ag[3 * SS2_GH] SMASK_ALIGN16, ug[3 * SS2_GH] SMASK_ALIGN16;
    float pool[SS2_POOL_MAX] SMASK_ALIGN16, bias[SS2_VH] SMASK_ALIGN16;

    /* Cropped room with exact right halo: 100 -> 98 -> 96 bins */
    for (b = 0; b < 100; b++) {
        for (i = 0; i < 4; i++) for (k = 0; k < 8; k++) {
            int f = 4 * b + k - 4;
            x80[i * 8 + k] = (f < 0 || f >= SMASK_FBINS) ? 0.0f : s->trunk.feat[i][SMASK_PAD + f];
        }
        memcpy(t16, v->b1, sizeof t16);
        matvec_t(t16, &v->c1[0][0], x80, 32, SS_UCH);
        act(t16, SS_UCH);
        memcpy(v->a1[b + 2], t16, sizeof t16);
    }
    for (b = 0; b < 98; b++) {
        for (i = 0; i < SS_UCH; i++) for (k = 0; k < 5; k++) x80[i * 5 + k] = v->a1[b + k][i];
        memcpy(t16, v->b2, sizeof t16);
        matvec_t(t16, &v->c2[0][0], x80, 80, SS_UCH);
        for (i = 0; i < SS_UCH; i++) t16[i] += v->a1[b + 2][i];
        act(t16, SS_UCH);
        memcpy(v->a2[b + 2], t16, sizeof t16);
    }
    for (b = 0; b < SS_FB; b++) {
        for (i = 0; i < SS_UCH; i++) for (k = 0; k < 5; k++) x80[i * 5 + k] = v->a2[b + k][i];
        memcpy(t16, v->b3, sizeof t16);
        matvec_t(t16, &v->c3[0][0], x80, 80, SS_UCH);
        for (i = 0; i < SS_UCH; i++) t16[i] += v->a2[b + 2][i];
        act(t16, SS_UCH);
        memcpy(v->a1[b + 2], t16, sizeof t16);
    }
    for (b = 0; b < SS_FB; b++) {
        memcpy(a_t, v->tb, sizeof a_t); memset(u_t, 0, sizeof u_t);
        matvec_t(a_t, &v->ti[0][0], v->a1[b + 2], SS_UCH, 3 * SS_UH);
        matvec_t(u_t, &v->th[0][0], v->tm[b], SS_UH, 3 * SS_UH);
        gru_gates(v->tm[b], a_t, u_t, v->tbn, SS_UH);
        for (i = 0; i < SMASK_CH; i++) h36[i] = s->trunk.h3[i][SMASK_PAD + b];
        for (i = 0; i < SMASK_HID; i++) h36[SMASK_CH + i] = s->trunk.h[i][SMASK_PAD + b];
        memcpy(v->x[b], v->sb, sizeof v->sb);
        matvec_t(v->x[b], &v->skip[0][0], h36, 36, SS_U);
        for (i = 0; i < SS_UCH; i++) v->x[b][i] += v->a1[b + 2][i];
        for (i = 0; i < SS_UH; i++) v->x[b][SS_UCH + i] += v->tm[b][i];
    }
    for (d = 0; d < 2; d++) {
        memset(hf, 0, (size_t)fh * sizeof(float));
        for (b = d ? SS_FB - 1 : 0; b >= 0 && b < SS_FB; b += d ? -1 : 1) {
            memcpy(af, v->fb[d], (size_t)(3 * fh) * sizeof(float));
            memset(uf, 0, (size_t)(3 * fh) * sizeof(float));
            matvec_t(af, v->fi[d], v->x[b], SS_U, 3 * fh);
            matvec_t(uf, v->fh[d], hf, fh, 3 * fh);
            gru_gates(hf, af, uf, v->fbn[d], fh);
            memcpy(v->src[b] + d * fh, hf, (size_t)fh * sizeof(float));
        }
    }
    memset(pool, 0, (size_t)pool_w * sizeof(float));
    for (b = 0; b < SS_FB; b++)
        for (i = 0; i < src_w; i++)
            pool[(b / 16) * src_w + i] += v->src[b][i] * (1.0f / 16.0f);
    for (b = SS_FB; b < 256; b++) {
        float *dst = pool + 6 * src_w + ((b - SS_FB) / 16) * 36;
        for (i = 0; i < SMASK_CH; i++) dst[i] += s->trunk.h3[i][SMASK_PAD + b] * (1.0f / 16.0f);
        for (i = 0; i < SMASK_HID; i++) dst[SMASK_CH + i] += s->trunk.h[i][SMASK_PAD + b] * (1.0f / 16.0f);
    }
    memcpy(ag, v->gb, sizeof ag); memset(ug, 0, sizeof ug);
    matvec_t(ag, &v->gi[0][0], pool, pool_w, 3 * SS2_GH);
    matvec_t(ug, &v->gh[0][0], v->g, SS2_GH, 3 * SS2_GH);
    gru_gates(v->g, ag, ug, v->gbn, SS2_GH);

    /* Publish frozen trunk rows + LFE untouched, keep trunk_voc intact, override post[0][0..64] */
    for (i = 0; i < SMASK_OUT; i++) memcpy(s->post[i], s->trunk.post[i], SMASK_BINS * sizeof(float));
    memcpy(s->trunk_voc, s->trunk.post[0], SMASK_BINS * sizeof(float));
    memcpy(s->elig, s->trunk.elig, SMASK_BINS * sizeof(float));
    memcpy(s->prot, s->trunk.prot, SMASK_BINS * sizeof(float));
    lfe_from_trunk(&s->trunk, &s->lfe_bass, &s->lfe_drum);

    memcpy(bias, v->mb, sizeof bias);
    matvec_t(bias, &v->w1[SS_U + src_w][0], v->g, SS2_GH, SS2_VH);
    for (b = 0; b < SS_MB; b++) {
        float mv[SS2_VH] SMASK_ALIGN16, z = v->vb + v->m2;
        memcpy(mv, bias, sizeof mv);
        matvec_t(mv, &v->w1[0][0], v->x[b], SS_U, SS2_VH);
        matvec_t(mv, &v->w1[SS_U][0], v->src[b], src_w, SS2_VH);
        act(mv, SS2_VH);
        for (i = 0; i < SS_U; i++) z += v->vh[i] * v->x[b][i];
        for (i = 0; i < SS2_VH; i++) z += v->w2[i] * mv[i];
        s->post[0][b] = sigm_r(z);
    }
    if (voc257) memcpy(voc257, s->post[0], SMASK_BINS * sizeof(float));
    return 1;
}

int scene_voc_control(struct scene_voc *s, const float *in512, float *voc257) {
    if (!scene_mask_control(&s->trunk, in512, NULL, NULL)) return 0;
    return s->version == 2 ? control_v2(s, voc257) : control_v1(s, voc257);
}

void scene_voc_set_one_shot(struct scene_voc *s, int on) { (void)s; (void)on; }
