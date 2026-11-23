/* Lab replacement for libOmxCore.so on the MU1316 guest.
 *
 * The guest has no Qualcomm VIDC hardware, so the real OMX.qcom.video.decoder.avc
 * returns 0x80001000. This shim exports the four core calls the stock
 * dio::COMXVideoDecoder uses (OMX_Init/Deinit/GetHandle/FreeHandle) plus
 * OMX_GetComponentsOfRole, and offers one component with the same name. It
 * answers the exact OMX-IL sequence the client drives (scratchpad/re-omx-client.md):
 * GetExtensionIndex(DisplayPictureBuffer), PortDefinition get/set on both ports,
 * StateSet Loaded->Idle->Executing with one CmdComplete each, Allocate/UseBuffer,
 * EmptyThisBuffer (Annex-B access units), FillThisBuffer. Each access unit is
 * decoded by the in-QEMU H.264 device (hw/misc/mu1316/vdec.c) whose registers sit
 * on the virt-gpu media-control page; the decoder writes RGBA straight into the
 * media scanout plane, which the lab console presents. Output OMX buffers are
 * returned to the client only to keep its render loop running.
 */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <OMX_Component.h>
#include <OMX_Core.h>
#include <OMX_Video.h>

#define COMPONENT_NAME "OMX.qcom.video.decoder.avc"
#define GPU_MEDIA_PIXELS 0x0b900000u   /* scanout plane: decoder output, RGBA8888 */
#define GPU_MEDIA_CTRL   0x0bb00000u   /* +0x04 doorbell, +0x10.. lab vdec registers */
#define OUT_W 1024
#define OUT_H 480
#define MAX_BUF 48

enum { V_IN_PA = 4, V_IN_LEN, V_OUT_PA, V_OUT_W, V_OUT_H, V_CMD, V_STATUS };

typedef struct {
    OMX_COMPONENTTYPE base;         /* the client dispatches through this vtable */
    OMX_CALLBACKTYPE cb;
    OMX_PTR app;
    OMX_STATETYPE state, pending;
    OMX_PARAM_PORTDEFINITIONTYPE port[2];
    unsigned supplied[2];
    OMX_BUFFERHEADERTYPE *in_q[MAX_BUF];
    OMX_BUFFERHEADERTYPE *out_q[MAX_BUF];
    unsigned in_n, out_n;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    pthread_t worker;
    int running;
} Comp;

static volatile uint32_t *vctrl;    /* media-control page (doorbell + vdec regs) */
static uint8_t *in_buf;             /* contiguous access-unit staging */
static uint64_t in_pa;
static pthread_mutex_t vlock = PTHREAD_MUTEX_INITIALIZER;

static int map_device(void)
{
    if (vctrl) {
        return 0;
    }
    vctrl = mmap_device_memory(NULL, 4096, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, GPU_MEDIA_CTRL);
    in_buf = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PHYS | MAP_ANON, NOFD, 0);
    if (vctrl == MAP_FAILED || in_buf == MAP_FAILED ||
            mem_offset(in_buf, NOFD, 1 << 20, (off_t *)&in_pa, NULL)) {
        return -1;
    }
    return 0;
}

/* Decode one Annex-B access unit through the QEMU device. 1 = a frame reached
 * the scanout plane, 0 = more data needed, -1 = error. */
static int vdec_frame(const uint8_t *au, unsigned len)
{
    int status;

    if (!len || len > (1 << 20)) {
        return 0;
    }
    pthread_mutex_lock(&vlock);
    memcpy(in_buf, au, len);
    vctrl[V_IN_PA] = (uint32_t)in_pa;
    vctrl[V_IN_LEN] = len;
    vctrl[V_OUT_PA] = GPU_MEDIA_PIXELS;
    vctrl[V_OUT_W] = OUT_W;
    vctrl[V_OUT_H] = OUT_H;
    vctrl[V_CMD] = 1;               /* MMIO write is synchronous: decode completes here */
    status = (int)vctrl[V_STATUS];
    if (status == 1) {
        vctrl[1] = 1;               /* doorbell: present the scanout plane */
    }
    pthread_mutex_unlock(&vlock);
    return status;
}

/* A new or ended session must not inherit the previous one's reference pictures. */
static void vdec_reset(void)
{
    pthread_mutex_lock(&vlock);
    if (vctrl) {
        vctrl[V_CMD] = 2;
    }
    pthread_mutex_unlock(&vlock);
}

static void event(Comp *c, OMX_EVENTTYPE e, OMX_U32 d1, OMX_U32 d2)
{
    if (c->cb.EventHandler) {
        c->cb.EventHandler(&c->base, c->app, e, d1, d2, NULL);
    }
}

static void *worker(void *arg)
{
    Comp *c = arg;

    pthread_mutex_lock(&c->lock);
    while (c->running) {
        if (c->in_n && c->out_n && c->state == OMX_StateExecuting) {
            OMX_BUFFERHEADERTYPE *in = c->in_q[0];
            memmove(c->in_q, c->in_q + 1, --c->in_n * sizeof *c->in_q);
            pthread_mutex_unlock(&c->lock);
            int frame = vdec_frame(in->pBuffer + in->nOffset, in->nFilledLen);
            pthread_mutex_lock(&c->lock);
            if (frame > 0 && c->out_n) {
                OMX_BUFFERHEADERTYPE *out = c->out_q[0];   /* oldest first: still on screen */
                memmove(c->out_q, c->out_q + 1, --c->out_n * sizeof *c->out_q);
                out->nFilledLen = out->nAllocLen;
                out->nOffset = 0;
                pthread_mutex_unlock(&c->lock);
                if (c->cb.FillBufferDone) {
                    c->cb.FillBufferDone(&c->base, c->app, out);
                }
                pthread_mutex_lock(&c->lock);
            }
            in->nFilledLen = 0;
            pthread_mutex_unlock(&c->lock);
            if (c->cb.EmptyBufferDone) {
                c->cb.EmptyBufferDone(&c->base, c->app, in);
            }
            pthread_mutex_lock(&c->lock);
            continue;
        }
        pthread_cond_wait(&c->wake, &c->lock);
    }
    pthread_mutex_unlock(&c->lock);
    return NULL;
}

static OMX_ERRORTYPE m_SendCommand(OMX_HANDLETYPE h, OMX_COMMANDTYPE cmd, OMX_U32 p, OMX_PTR d)
{
    Comp *c = h;

    (void)d;
    if (cmd != OMX_CommandStateSet) {
        return OMX_ErrorNone;       /* client never flushes or toggles ports */
    }
    pthread_mutex_lock(&c->lock);
    /* Idle from Loaded is reported only once every buffer has been supplied; the
     * client sends the command first and supplies buffers after. */
    if (p == OMX_StateIdle && c->state == OMX_StateLoaded &&
            (c->supplied[0] < c->port[0].nBufferCountActual ||
             c->supplied[1] < c->port[1].nBufferCountActual)) {
        c->pending = OMX_StateIdle;
    } else {
        c->state = p;
        c->pending = OMX_StateInvalid;
        pthread_cond_broadcast(&c->wake);
        pthread_mutex_unlock(&c->lock);
        event(c, OMX_EventCmdComplete, OMX_CommandStateSet, p);
        return OMX_ErrorNone;
    }
    pthread_mutex_unlock(&c->lock);
    return OMX_ErrorNone;
}

static void maybe_idle(Comp *c)
{
    if (c->pending == OMX_StateIdle &&
            c->supplied[0] >= c->port[0].nBufferCountActual &&
            c->supplied[1] >= c->port[1].nBufferCountActual) {
        c->state = OMX_StateIdle;
        c->pending = OMX_StateInvalid;
        pthread_mutex_unlock(&c->lock);
        event(c, OMX_EventCmdComplete, OMX_CommandStateSet, OMX_StateIdle);
        pthread_mutex_lock(&c->lock);
    }
}

static OMX_ERRORTYPE m_GetParameter(OMX_HANDLETYPE h, OMX_INDEXTYPE i, OMX_PTR p)
{
    Comp *c = h;

    if (i == OMX_IndexParamPortDefinition) {
        OMX_PARAM_PORTDEFINITIONTYPE *d = p;
        unsigned port = d->nPortIndex & 1;
        OMX_U32 want = d->nPortIndex;
        *d = c->port[port];
        d->nPortIndex = want;
        return OMX_ErrorNone;
    }
    return OMX_ErrorNone;            /* the client reads only PortDefinition */
}

static OMX_ERRORTYPE m_SetParameter(OMX_HANDLETYPE h, OMX_INDEXTYPE i, OMX_PTR p)
{
    Comp *c = h;

    if (i == OMX_IndexParamPortDefinition) {
        OMX_PARAM_PORTDEFINITIONTYPE *d = p;
        unsigned port = d->nPortIndex & 1;
        OMX_VIDEO_PORTDEFINITIONTYPE *v = &d->format.video;
        c->port[port].format.video.nFrameWidth = v->nFrameWidth;
        c->port[port].format.video.nFrameHeight = v->nFrameHeight;
        c->port[port].format.video.xFramerate = v->xFramerate;
        c->port[port].nBufferSize = port == 0 ? v->nFrameWidth * v->nFrameHeight
                                              : OUT_W * OUT_H * 4;
    }
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE m_GetExtensionIndex(OMX_HANDLETYPE h, OMX_STRING name, OMX_INDEXTYPE *i)
{
    (void)h; (void)name;
    *i = (OMX_INDEXTYPE)(OMX_IndexVendorStartUnused + 1);   /* DisplayPictureBuffer */
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE add_buffer(Comp *c, OMX_BUFFERHEADERTYPE **hdr, OMX_U32 port,
                                OMX_PTR app, OMX_U32 size, OMX_U8 *mem)
{
    OMX_BUFFERHEADERTYPE *b = calloc(1, sizeof *b);

    if (!b) {
        return OMX_ErrorInsufficientResources;
    }
    b->nSize = sizeof *b;
    b->nAllocLen = size;
    b->pBuffer = mem ? mem : calloc(1, size);
    b->pAppPrivate = app;
    if (port == 0) {
        b->nInputPortIndex = 0;
    } else {
        b->nOutputPortIndex = 1;
    }
    *hdr = b;
    pthread_mutex_lock(&c->lock);
    c->supplied[port & 1]++;
    maybe_idle(c);
    pthread_mutex_unlock(&c->lock);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE m_UseBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE **hdr, OMX_U32 port,
                                 OMX_PTR app, OMX_U32 size, OMX_U8 *buf)
{
    return add_buffer(h, hdr, port, app, size, buf);
}

static OMX_ERRORTYPE m_AllocateBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE **hdr, OMX_U32 port,
                                      OMX_PTR app, OMX_U32 size)
{
    return add_buffer(h, hdr, port, app, size, NULL);
}

static OMX_ERRORTYPE m_FreeBuffer(OMX_HANDLETYPE h, OMX_U32 port, OMX_BUFFERHEADERTYPE *b)
{
    Comp *c = h;

    pthread_mutex_lock(&c->lock);
    if (c->supplied[port & 1]) {
        c->supplied[port & 1]--;
    }
    pthread_mutex_unlock(&c->lock);
    if (port == 0 && b->pBuffer) {
        /* input buffers are component-allocated; output pBuffer is the client's */
    }
    free(b);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE m_EmptyThisBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *b)
{
    Comp *c = h;

    pthread_mutex_lock(&c->lock);
    if (c->in_n < MAX_BUF) {
        c->in_q[c->in_n++] = b;
    }
    pthread_cond_broadcast(&c->wake);
    pthread_mutex_unlock(&c->lock);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE m_FillThisBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *b)
{
    Comp *c = h;

    pthread_mutex_lock(&c->lock);
    if (c->out_n < MAX_BUF) {
        c->out_q[c->out_n++] = b;
    }
    pthread_cond_broadcast(&c->wake);
    pthread_mutex_unlock(&c->lock);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE m_GetState(OMX_HANDLETYPE h, OMX_STATETYPE *s)
{
    *s = ((Comp *)h)->state;
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE m_SetCallbacks(OMX_HANDLETYPE h, OMX_CALLBACKTYPE *cb, OMX_PTR app)
{
    Comp *c = h;

    c->cb = *cb;
    c->app = app;
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE m_GetComponentVersion(OMX_HANDLETYPE h, OMX_STRING name,
                                           OMX_VERSIONTYPE *v, OMX_VERSIONTYPE *spec, OMX_UUIDTYPE *u)
{
    (void)h; (void)u;
    if (name) {
        strcpy(name, COMPONENT_NAME);
    }
    if (v) {
        v->nVersion = 0;
    }
    if (spec) {
        spec->s.nVersionMajor = 1; spec->s.nVersionMinor = 1;
        spec->s.nRevision = 2; spec->s.nStep = 0;
    }
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE m_none1(OMX_HANDLETYPE h) { (void)h; return OMX_ErrorNone; }
static OMX_ERRORTYPE m_cfg(OMX_HANDLETYPE h, OMX_INDEXTYPE i, OMX_PTR p)
{ (void)h; (void)i; (void)p; return OMX_ErrorNone; }
static OMX_ERRORTYPE m_tunnel(OMX_HANDLETYPE h, OMX_U32 a, OMX_HANDLETYPE b, OMX_U32 c, OMX_TUNNELSETUPTYPE *d)
{ (void)h; (void)a; (void)b; (void)c; (void)d; return OMX_ErrorNotImplemented; }

static void init_port(OMX_PARAM_PORTDEFINITIONTYPE *p, OMX_U32 idx, OMX_DIRTYPE dir)
{
    memset(p, 0, sizeof *p);
    p->nSize = sizeof *p;
    p->nVersion.s.nVersionMajor = 1;
    p->nVersion.s.nVersionMinor = 1;
    p->nPortIndex = idx;
    p->eDir = dir;
    p->eDomain = OMX_PortDomainVideo;
    p->nBufferCountMin = 4;
    p->nBufferCountActual = 4;
    p->nBufferSize = OUT_W * OUT_H * 4;
    p->bEnabled = OMX_TRUE;
    p->format.video.eCompressionFormat = idx == 0 ? OMX_VIDEO_CodingAVC : OMX_VIDEO_CodingUnused;
}

OMX_ERRORTYPE OMX_Init(void) { return OMX_ErrorNone; }
OMX_ERRORTYPE OMX_Deinit(void) { return OMX_ErrorNone; }

OMX_ERRORTYPE OMX_GetComponentsOfRole(OMX_STRING role, OMX_U32 *num, OMX_U8 **names)
{
    if (role && strcmp(role, "video_decoder.avc") == 0) {
        if (names && *num) {
            strcpy((char *)names[0], COMPONENT_NAME);
        }
        *num = 1;
    } else {
        *num = 0;
    }
    return OMX_ErrorNone;
}

OMX_ERRORTYPE OMX_GetHandle(OMX_HANDLETYPE *out, OMX_STRING name, OMX_PTR app, OMX_CALLBACKTYPE *cb)
{
    Comp *c;

    if (!out || !name || strcmp(name, COMPONENT_NAME)) {
        return OMX_ErrorInvalidComponentName;
    }
    if (map_device()) {
        return OMX_ErrorHardware;
    }
    vdec_reset();
    if (!(c = calloc(1, sizeof *c))) {
        return OMX_ErrorInsufficientResources;
    }
    c->base.nSize = sizeof(OMX_COMPONENTTYPE);
    c->base.nVersion.s.nVersionMajor = 1;
    c->base.nVersion.s.nVersionMinor = 1;
    c->base.pComponentPrivate = c;
    c->base.pApplicationPrivate = app;
    c->base.GetComponentVersion = m_GetComponentVersion;
    c->base.SendCommand = m_SendCommand;
    c->base.GetParameter = m_GetParameter;
    c->base.SetParameter = m_SetParameter;
    c->base.GetConfig = m_cfg;
    c->base.SetConfig = m_cfg;
    c->base.GetExtensionIndex = m_GetExtensionIndex;
    c->base.GetState = m_GetState;
    c->base.ComponentTunnelRequest = m_tunnel;
    c->base.UseBuffer = m_UseBuffer;
    c->base.AllocateBuffer = m_AllocateBuffer;
    c->base.FreeBuffer = m_FreeBuffer;
    c->base.EmptyThisBuffer = m_EmptyThisBuffer;
    c->base.FillThisBuffer = m_FillThisBuffer;
    c->base.SetCallbacks = m_SetCallbacks;
    c->base.ComponentDeInit = m_none1;
    if (cb) {
        c->cb = *cb;
    }
    c->app = app;
    c->state = OMX_StateLoaded;
    c->pending = OMX_StateInvalid;
    init_port(&c->port[0], 0, OMX_DirInput);
    init_port(&c->port[1], 1, OMX_DirOutput);
    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->wake, NULL);
    c->running = 1;
    pthread_create(&c->worker, NULL, worker, c);
    *out = &c->base;
    return OMX_ErrorNone;
}

OMX_ERRORTYPE OMX_FreeHandle(OMX_HANDLETYPE h)
{
    Comp *c = h;

    if (!c) {
        return OMX_ErrorNone;
    }
    pthread_mutex_lock(&c->lock);
    c->running = 0;
    pthread_cond_broadcast(&c->wake);
    pthread_mutex_unlock(&c->lock);
    pthread_join(c->worker, NULL);
    vdec_reset();
    if (vctrl) {
        vctrl[1] = 0;               /* hide the media plane; restore the HMI */
    }
    free(c);
    return OMX_ErrorNone;
}
