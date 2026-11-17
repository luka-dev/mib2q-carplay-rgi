#include "scene_voc.h"
#include <math.h>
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
        const float *w = wt + o;
        for (j = 0; j < nin; j++, w += nout) {
            const float32x4_t s = vdupq_n_f32(x[j]);
            a0 = vmlaq_f32(a0, vld1q_f32(w), s);      a1 = vmlaq_f32(a1, vld1q_f32(w + 4), s);
            a2 = vmlaq_f32(a2, vld1q_f32(w + 8), s);  a3 = vmlaq_f32(a3, vld1q_f32(w + 12), s);
        }
        vst1q_f32(y + o, a0); vst1q_f32(y + o + 4, a1); vst1q_f32(y + o + 8, a2); vst1q_f32(y + o + 12, a3);
    }
    for (; o < nout; o += 4) {
        float32x4_t a = vld1q_f32(y + o);
        for (j = 0; j < nin; j++) a = vmlaq_n_f32(a, vld1q_f32(wt + (size_t)j * nout + o), x[j]);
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
/* Copy native [out][in] to the register-tiled [in][out] layout. */
static void matrix(float *dst, const float **p, int ni, int no) {
    int i,o; for(o=0;o<no;o++) for(i=0;i<ni;i++) dst[i*no+o]=*(*p)++;
}
static void vector(float *dst,const float **p,int n) { memcpy(dst,*p,n*sizeof(float)); *p+=n; }
static void gru_load(float *wi,float *wh,float *b,float *bn,const float **p,int ni,int nh) {
    float bi[3*SS_GH],bh[3*SS_GH]; int i;
    matrix(wi,p,ni,3*nh); matrix(wh,p,nh,3*nh);
    vector(bi,p,3*nh); vector(bh,p,3*nh);
    for(i=0;i<3*nh;i++) b[i]=bi[i]+(i<2*nh?bh[i]:0);
    for(i=0;i<nh;i++) bn[i]=bh[2*nh+i];
}
void scene_voc_reset(struct scene_voc *s) {
    scene_mask_reset(&s->trunk);
    memset(s->tm,0,sizeof s->tm); memset(s->g,0,sizeof s->g);
    memset(s->a1,0,sizeof s->a1); memset(s->a2,0,sizeof s->a2);
    memset(s->hd,0,sizeof s->hd); memset(s->sd,0,sizeof s->sd);
    memset(s->pd,0,sizeof s->pd); memset(s->ed,0,sizeof s->ed); memset(s->rd,0,sizeof s->rd);
    memset(s->post,0,sizeof s->post); memset(s->elig,0,sizeof s->elig); memset(s->prot,0,sizeof s->prot);
    memset(s->ld,0,sizeof s->ld); s->lfe_bass=s->lfe_drum=0;
    s->run=0; s->pos=0;
}
void scene_voc_set_level_ref(struct scene_voc *s,float ref) {scene_mask_set_level_ref(&s->trunk,ref);}
int scene_voc_init(struct scene_voc *s,const void *blob,size_t bytes) {
    const unsigned char *raw=blob; uint32_t hdr[7]; struct scene_mask_weights w;
    const float *p; size_t i;
    if(!s || !blob || ((uintptr_t)blob & 3u) || bytes!=SS_BLOB_BYTES || memcmp(raw,SS_MAGIC,8)) return -1;
    memcpy(hdr,raw+8,sizeof hdr);
    if(hdr[0]!=SS_UCH || hdr[1]!=SS_UH || hdr[2]!=SS_FH || hdr[3]!=SS_GH || hdr[4]!=SS_VH || hdr[5]!=1 || hdr[6]>SS_MAX_LATE) return -1;
    memcpy(&w,raw+36,sizeof w);
    if(!scene_mask_weights_valid(&w)) return -1;
    for(i=36+sizeof w;i<bytes;i+=4) {float x; memcpy(&x,raw+i,4); if(!isfinite(x)) return -1;}
    /* Aligned float blob supplied by hook/renderer; memcpy above validates header safely. */
    p=(const float *)(raw+36+sizeof w);
    if(scene_mask_init(&s->trunk,&w)) return -1;
    s->late=(int)hdr[6]; s->stride=1;
    matrix(&s->c1[0][0],&p,32,SS_UCH); vector(s->b1,&p,SS_UCH);
    matrix(&s->c2[0][0],&p,80,SS_UCH); vector(s->b2,&p,SS_UCH);
    matrix(&s->c3[0][0],&p,80,SS_UCH); vector(s->b3,&p,SS_UCH);
    gru_load(&s->ti[0][0],&s->th[0][0],s->tb,s->tbn,&p,SS_UCH,SS_UH);
    matrix(&s->skip[0][0],&p,36,SS_U); vector(s->sb,&p,SS_U);
    vector(s->vh,&p,SS_U); vector(&s->vb,&p,1);
    for(i=0;i<2;i++) gru_load(&s->fi[i][0][0],&s->fh[i][0][0],s->fb[i],s->fbn[i],&p,SS_U,SS_FH);
    gru_load(&s->gi[0][0],&s->gh[0][0],s->gb,s->gbn,&p,SS_POOL,SS_GH);
    matrix(&s->w1[0][0],&p,SS_MLP,SS_VH); vector(s->mb,&p,SS_VH); vector(s->w2,&p,SS_VH); vector(&s->m2,&p,1);
    scene_voc_reset(s); return 0;
}
static void room(struct scene_voc *s) {
    int b,i,k,c; float x[80] SMASK_ALIGN16, t[SS_UCH] SMASK_ALIGN16;
    float a[3*SS_UH] SMASK_ALIGN16,u[3*SS_UH] SMASK_ALIGN16,h[36] SMASK_ALIGN16;
    for(b=0;b<SMASK_BINS;b++) {
        for(i=0;i<4;i++) for(k=0;k<8;k++) {int f=4*b+k-4; x[i*8+k]=(f<0||f>=SMASK_FBINS)?0:s->trunk.feat[i][SMASK_PAD+f];}
        memcpy(t,s->b1,sizeof t); matvec_t(t,&s->c1[0][0],x,32,SS_UCH); act(t,SS_UCH);
        memcpy(s->a1[b+2],t,sizeof t);
    }
    for(c=0;c<2;c++) {
        float (*src)[SS_UCH]=c?s->a2:s->a1, (*dst)[SS_UCH]=c?s->a1:s->a2;
        const float *w=c?&s->c3[0][0]:&s->c2[0][0], *bias=c?s->b3:s->b2;
        for(b=0;b<SMASK_BINS;b++) {
            for(i=0;i<SS_UCH;i++) for(k=0;k<5;k++) x[i*5+k]=src[b+k][i];
            memcpy(t,bias,sizeof t); matvec_t(t,w,x,80,SS_UCH);
            for(i=0;i<SS_UCH;i++) t[i]+=src[b+2][i];
            act(t,SS_UCH); memcpy(dst[b+2],t,sizeof t);
        }
    }
    for(b=0;b<SMASK_BINS;b++) {
        memcpy(a,s->tb,sizeof a); memset(u,0,sizeof u);
        matvec_t(a,&s->ti[0][0],s->a1[b+2],SS_UCH,3*SS_UH);
        matvec_t(u,&s->th[0][0],s->tm[b],SS_UH,3*SS_UH);
        gru_gates(s->tm[b],a,u,s->tbn,SS_UH);
        for(i=0;i<SMASK_CH;i++) h[i]=s->trunk.h3[i][SMASK_PAD+b];
        for(i=0;i<SMASK_HID;i++) h[SMASK_CH+i]=s->trunk.h[i][SMASK_PAD+b];
        memcpy(s->x[b],s->sb,sizeof s->sb); matvec_t(s->x[b],&s->skip[0][0],h,36,SS_U);
        for(i=0;i<SS_UCH;i++) s->x[b][i]+=s->a1[b+2][i];
        for(i=0;i<SS_UH;i++) s->x[b][SS_UCH+i]+=s->tm[b][i];
    }
}
int scene_voc_control(struct scene_voc *s,const float *in512,float *voc257) {
    int b,d,i,old; float h[SS_FH] SMASK_ALIGN16, a[3*SS_GH] SMASK_ALIGN16, u[3*SS_GH] SMASK_ALIGN16;
    float pool[SS_POOL] SMASK_ALIGN16, bias[SS_VH] SMASK_ALIGN16;
    if(!scene_mask_control(&s->trunk,in512,NULL,NULL)) return 0;
    room(s);
    for(d=0;d<2;d++) {
        memset(h,0,sizeof h);
        for(b=d?SS_FB-1:0;b>=0&&b<SS_FB;b+=d?-1:1) {
            memcpy(a,s->fb[d],sizeof s->fb[d]); memset(u,0,3*SS_FH*sizeof(float));
            matvec_t(a,&s->fi[d][0][0],s->x[b],SS_U,3*SS_FH);
            matvec_t(u,&s->fh[d][0][0],h,SS_FH,3*SS_FH);
            gru_gates(h,a,u,s->fbn[d],SS_FH); memcpy(s->src[b]+d*SS_FH,h,sizeof h);
        }
    }
    memset(pool,0,sizeof pool);
    for(b=0;b<SS_FB;b++) for(i=0;i<SS_SRC;i++) pool[b/16*SS_SRC+i]+=s->src[b][i]*(1.0f/16.0f);
    for(b=SS_FB;b<256;b++) for(i=0;i<SS_U;i++) pool[6*SS_SRC+(b-SS_FB)/16*SS_U+i]+=s->x[b][i]*(1.0f/16.0f);
    memcpy(a,s->gb,sizeof s->gb); memset(u,0,sizeof u);
    matvec_t(a,&s->gi[0][0],pool,SS_POOL,3*SS_GH); matvec_t(u,&s->gh[0][0],s->g,SS_GH,3*SS_GH);
    gru_gates(s->g,a,u,s->gbn,SS_GH);
    memcpy(s->hd[s->pos],s->x,sizeof s->hd[0]); memcpy(s->sd[s->pos],s->src,sizeof s->sd[0]);
    for(i=0;i<SMASK_OUT;i++) memcpy(s->pd[s->pos][i],s->trunk.post[i],SMASK_BINS*sizeof(float));
    memcpy(s->ed[s->pos],s->trunk.elig,sizeof s->ed[0]); memcpy(s->rd[s->pos],s->trunk.prot,sizeof s->rd[0]);
    {
        float den=0,bass=0,drum=0;
        for(b=0;b<2;b++) {
            float w=1e-12f; int k;
            for(k=b?4*b-2:0;k<4*b+2;k++)
                w+=s->trunk.L[k].re*s->trunk.L[k].re+s->trunk.L[k].im*s->trunk.L[k].im+
                   s->trunk.R[k].re*s->trunk.R[k].re+s->trunk.R[k].im*s->trunk.R[k].im;
            bass+=w*s->trunk.post[2][b]; drum+=w*s->trunk.post[1][b]; den+=w;
        }
        s->ld[s->pos][0]=bass/den; s->ld[s->pos][1]=drum/den;
    }
    old=(s->pos+SS_MAX_LATE+1-s->late)%(SS_MAX_LATE+1);
    s->lfe_bass=s->ld[old][0]; s->lfe_drum=s->ld[old][1];
    memcpy(s->post,s->pd[old],sizeof s->post); memcpy(s->elig,s->ed[old],sizeof s->elig); memcpy(s->prot,s->rd[old],sizeof s->prot);
    memcpy(bias,s->mb,sizeof bias); matvec_t(bias,&s->w1[SS_U+SS_SRC][0],s->g,SS_GH,SS_VH);
    for(b=0;b<SS_MB;b++) {
        float v[SS_VH] SMASK_ALIGN16, z=s->vb+s->m2;
        memcpy(v,bias,sizeof v);
        matvec_t(v,&s->w1[0][0],s->hd[old][b],SS_U,SS_VH);
        matvec_t(v,&s->w1[SS_U][0],s->sd[old][b],SS_SRC,SS_VH);
        if(s->late) matvec_t(v,&s->w1[SS_U+SS_SRC+SS_GH][0],s->x[b],SS_U,SS_VH);
        act(v,SS_VH);
        for(i=0;i<SS_U;i++) z+=s->vh[i]*s->hd[old][b][i];
        for(i=0;i<SS_VH;i++) z+=s->w2[i]*v[i];
        s->post[0][b]=sigm_r(z);
    }
    s->pos=(s->pos+1)%(SS_MAX_LATE+1);
    if(s->run<s->late) {s->run++; return 0;}
    if(voc257) memcpy(voc257,s->post[0],SMASK_BINS*sizeof(float));
    return 1;
}

void scene_voc_set_one_shot(struct scene_voc *s,int on) {(void)s; (void)on;}
