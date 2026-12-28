/*
 * Verify maneuver_render cold-start lazy compilation, background warmup order,
 * fast clear-only path (KDK strip without 3D/FBOs), on-demand fallback, and
 * select()-backed idle wakeup latency.
 *
 * Includes production maneuver_render/render.c and server.c with lightweight
 * recording GL/EGL stubs (no GPU/QNX headers needed).
 */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* Stub GLES2 + EGL types/constants before including render.c in QNX mode
 * (with PLATFORM_MACOS-style disabled disk cache so every compile is counted). */
#define CR_GL_COMPAT_H 1
#define GL_PROGRAM_CACHE_H 1

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLboolean;
typedef float GLfloat;
typedef void GLvoid;

#define GL_NO_ERROR 0
#define GL_FALSE 0
#define GL_TRUE 1
#define GL_VERTEX_SHADER 0x8B31
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE0 0x84C0
#define GL_RGBA 0x1908
#define GL_UNSIGNED_BYTE 0x1401
#define GL_NEAREST 0x2600
#define GL_LINEAR 0x2601
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_FRAMEBUFFER 0x8D40
#define GL_RENDERBUFFER 0x8D41
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#define GL_DEPTH_TEST 0x0B71
#define GL_LEQUAL 0x0203
#define GL_DITHER 0x0BD0
#define GL_BLEND 0x0BE2
#define GL_SCISSOR_TEST 0x0C11
#define GL_SRC_ALPHA 0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_ONE 1
#define GL_ZERO 0
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_DEPTH_BUFFER_BIT 0x0100
#define GL_TRIANGLES 0x0004
#define GL_FLOAT 0x1406
#define GL_DEPTH_FBO 0x81A5
#define SHADER_HEADER ""
#define SHADER_PRECISION ""

static inline int glpc_load(GLuint p, const char *t, const char *v, const char *f)
{ (void)p; (void)t; (void)v; (void)f; return 0; }
static inline void glpc_store(GLuint p, const char *t, const char *v, const char *f)
{ (void)p; (void)t; (void)v; (void)f; }

/* Recording counters for GL operations */
static int g_rec_links;
static int g_rec_fbos;
static int g_rec_tex_uploads;
static int g_rec_draws;
static GLuint g_rec_next_id = 1;
static GLuint g_rec_bound_fbo;
static int g_rec_vp_w, g_rec_vp_h;
static int g_rec_kdk_stamps;

static GLuint glCreateShader(GLenum t) { (void)t; return g_rec_next_id++; }
static void glShaderSource(GLuint s, GLsizei c, const char *const *src, const GLint *l)
{ (void)s; (void)c; (void)src; (void)l; }
static void glCompileShader(GLuint s) { (void)s; }
static void glGetShaderiv(GLuint s, GLenum p, GLint *v) { (void)s; (void)p; *v = 1; }
static void glGetShaderInfoLog(GLuint s, GLsizei m, GLsizei *l, char *b)
{ (void)s; (void)m; if (l) *l = 0; if (b) b[0] = 0; }
static void glDeleteShader(GLuint s) { (void)s; }
static GLuint glCreateProgram(void) { return g_rec_next_id++; }
static void glBindAttribLocation(GLuint p, GLuint i, const char *n) { (void)p; (void)i; (void)n; }
static void glAttachShader(GLuint p, GLuint s) { (void)p; (void)s; }
static void glLinkProgram(GLuint p) { (void)p; g_rec_links++; }
static void glGetProgramiv(GLuint p, GLenum n, GLint *v) { (void)p; (void)n; *v = 1; }
static void glGetProgramInfoLog(GLuint p, GLsizei m, GLsizei *l, char *b)
{ (void)p; (void)m; if (l) *l = 0; if (b) b[0] = 0; }
static void glDeleteProgram(GLuint p) { (void)p; }
static void glUseProgram(GLuint p) { (void)p; }
static GLint glGetAttribLocation(GLuint p, const char *n) { (void)p; (void)n; return 0; }
static GLint glGetUniformLocation(GLuint p, const char *n) { (void)p; (void)n; return 0; }
static void glUniform1i(GLint l, GLint v) { (void)l; (void)v; }
static void glUniform1f(GLint l, GLfloat v) { (void)l; (void)v; }
static void glUniform2f(GLint l, GLfloat a, GLfloat b) { (void)l; (void)a; (void)b; }
static void glUniform3f(GLint l, GLfloat a, GLfloat b, GLfloat c) { (void)l; (void)a; (void)b; (void)c; }
static void glUniform3fv(GLint l, GLsizei c, const GLfloat *v) { (void)l; (void)c; (void)v; }
static void glUniform4f(GLint l, GLfloat a, GLfloat b, GLfloat c, GLfloat d)
{ (void)l; (void)a; (void)b; (void)c; (void)d; }
static void glUniform4fv(GLint l, GLsizei c, const GLfloat *v) { (void)l; (void)c; (void)v; }
static void glUniformMatrix4fv(GLint l, GLsizei c, GLboolean t, const GLfloat *v)
{ (void)l; (void)c; (void)t; (void)v; }
static void glVertexAttribPointer(GLuint i, GLint s, GLenum t, GLboolean n, GLsizei st, const void *p)
{ (void)i; (void)s; (void)t; (void)n; (void)st; (void)p; }
static void glEnableVertexAttribArray(GLuint i) { (void)i; }
static void glDisableVertexAttribArray(GLuint i) { (void)i; }
static void glVertexAttrib1f(GLuint i, GLfloat v) { (void)i; (void)v; }
static void glDrawArrays(GLenum m, GLint f, GLsizei c) {
    (void)m; (void)f; (void)c;
    g_rec_draws++;
    if (g_rec_bound_fbo == 0 && g_rec_vp_w == 100 && g_rec_vp_h == 1)
        g_rec_kdk_stamps++;
}
static void glViewport(GLint x, GLint y, GLsizei w, GLsizei h)
{ (void)x; (void)y; g_rec_vp_w = w; g_rec_vp_h = h; }
static void glScissor(GLint x, GLint y, GLsizei w, GLsizei h)
{ (void)x; (void)y; (void)w; (void)h; }
static void glEnable(GLenum c) { (void)c; }
static void glDisable(GLenum c) { (void)c; }
static void glDepthFunc(GLenum f) { (void)f; }
static void glDepthMask(GLboolean f) { (void)f; }
static void glBlendFuncSeparate(GLenum a, GLenum b, GLenum c, GLenum d)
{ (void)a; (void)b; (void)c; (void)d; }
static void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{ (void)r; (void)g; (void)b; (void)a; }
static void glClear(GLenum m) { (void)m; }
static void glGetIntegerv(GLenum p, GLint *v) { (void)p; *v = 0; }
static GLenum glGetError(void) { return GL_NO_ERROR; }
static void glActiveTexture(GLenum t) { (void)t; }
static void glGenTextures(GLsizei n, GLuint *ids)
{ for (GLsizei i = 0; i < n; i++) ids[i] = g_rec_next_id++; }
static void glDeleteTextures(GLsizei n, const GLuint *ids) { (void)n; (void)ids; }
static void glBindTexture(GLenum t, GLuint id) { (void)t; (void)id; }
static void glTexImage2D(GLenum t, GLint l, GLint ifmt, GLsizei w, GLsizei h,
                         GLint b, GLenum fmt, GLenum type, const void *d)
{ (void)t; (void)l; (void)ifmt; (void)w; (void)h; (void)b; (void)fmt; (void)type; (void)d; g_rec_tex_uploads++; }
static void glTexParameteri(GLenum t, GLenum p, GLint v) { (void)t; (void)p; (void)v; }
static void glGenFramebuffers(GLsizei n, GLuint *ids)
{ g_rec_fbos += n; for (GLsizei i = 0; i < n; i++) ids[i] = g_rec_next_id++; }
static void glDeleteFramebuffers(GLsizei n, const GLuint *ids) { (void)n; (void)ids; }
static void glBindFramebuffer(GLenum t, GLuint id) { (void)t; g_rec_bound_fbo = id; }
static void glFramebufferTexture2D(GLenum t, GLenum a, GLenum tt, GLuint tx, GLint l)
{ (void)t; (void)a; (void)tt; (void)tx; (void)l; }
static GLenum glCheckFramebufferStatus(GLenum t) { (void)t; return GL_FRAMEBUFFER_COMPLETE; }
static void glGenRenderbuffers(GLsizei n, GLuint *ids)
{ for (GLsizei i = 0; i < n; i++) ids[i] = g_rec_next_id++; }
static void glDeleteRenderbuffers(GLsizei n, const GLuint *ids) { (void)n; (void)ids; }
static void glBindRenderbuffer(GLenum t, GLuint id) { (void)t; (void)id; }
static void glRenderbufferStorage(GLenum t, GLenum f, GLsizei w, GLsizei h)
{ (void)t; (void)f; (void)w; (void)h; }
static void glFramebufferRenderbuffer(GLenum t, GLenum a, GLenum rt, GLuint rb)
{ (void)t; (void)a; (void)rt; (void)rb; }

#define PLATFORM_QNX 1
#include "../maneuver_render/render.c"
#include "../maneuver_render/server.c"
#include "../maneuver_render/arrow_progress.h"

void maneuver_get_transition_mask_bounds(float *rx, float *ry) { *rx = 1.6f; *ry = 1.0f; }

static void reset_rec(void) {
    g_rec_links = 0;
    g_rec_fbos = 0;
    g_rec_tex_uploads = 0;
    g_rec_draws = 0;
    g_rec_kdk_stamps = 0;
}

static void test_staged_background_warmup(void) {
    reset_rec();
    assert(render_init(328, 181) == 0);
    /* Startup compiles ONLY the flat blit program and uploads ONLY the 100x1 KDK strip. */
    assert(g_rec_links == 1);
    assert(g_rec_fbos == 0);
    assert(g_rec_tex_uploads == 1);
    assert(g_flat_program != 0);
    assert(g_program == 0 && g_shadow_program == 0 && g_fxaa_prog == 0 && g_cutout_program == 0);
    assert(render_warmup_pending() == 1);

    /* Fast clear-only frame stamps KDK-V1|1-0 on default FBO without compiling 3D/FBOs. */
    render_set_flag_atlas_paths("maneuver_render/resources/flag_atlas.rgba", NULL, 128, 128, 14);
    render_clear_frame();
    assert(g_rec_links == 1);
    assert(g_rec_fbos == 0);
    assert(g_rec_kdk_stamps == 1);

    /* Step 1: lit */
    assert(render_warmup_step() == 1);
    assert(g_program != 0 && g_shadow_program == 0 && g_rec_links == 2 && g_rec_fbos == 0);
    /* Step 2: shadow */
    assert(render_warmup_step() == 1);
    assert(g_shadow_program != 0 && g_rec_links == 3 && g_rec_fbos == 0);
    /* Step 3: offscreen FBOs (SSAA + 2 mask FBOs) */
    assert(render_warmup_step() == 1);
    assert(g_ss_fbo != 0 && g_fbos[0] != 0 && g_rec_links == 3 && g_rec_fbos == 3);
    /* Step 4: fxaa (program + FBO) */
    assert(render_warmup_step() == 1);
    assert(g_fxaa_prog != 0 && g_fxaa_fbo != 0 && g_rec_links == 4 && g_rec_fbos == 4);
    /* Step 5: cutout */
    assert(render_warmup_step() == 1);
    assert(g_cutout_program != 0 && g_rec_links == 5);
    /* Step 6: flag atlas */
    assert(render_warmup_step() == 0);
    assert(render_warmup_pending() == 0);
    assert(g_flag_tex != 0 && g_flag_frame_count == 14);

    render_shutdown();
}

static void test_on_demand_before_warmup(void) {
    reset_rec();
    assert(render_init(328, 181) == 0);
    render_set_flag_atlas_paths("maneuver_render/resources/flag_atlas.rgba", NULL, 128, 128, 14);
    assert(g_rec_links == 1 && g_rec_fbos == 0);

    /* First real 3D frame before any warmup: compiles lit + shadow + FBOs,
     * but does NOT block on FXAA, cutout, or flag_atlas! */
    render_begin_frame();
    render_begin_route_mask();
    render_end_outline_mask();
    render_composite();
    render_end_frame();
    assert(g_program != 0 && g_shadow_program != 0 && g_ss_fbo != 0 && g_fbos[0] != 0);
    assert(g_fxaa_prog == 0 && g_fxaa_fbo == 0);
    assert(g_cutout_program == 0);
    assert(g_flag_tex == 0);
    assert(g_rec_kdk_stamps == 1);

    /* Lane guidance cutout compiles lazily on first use. */
    cr_rect_t r = {0, 120, 328, 60};
    render_overlay_cutout(r, 8, 8, 0.8f);
    assert(g_cutout_program != 0);

    /* Flag atlas loads lazily on first ICON_ARRIVED query. */
    assert(render_get_flag_frame_count() == 14);
    assert(g_flag_tex != 0);

    /* Background warmup skips already-built lit/shadow/fbos and builds only FXAA. */
    int links_before = g_rec_links;
    assert(render_warmup_step() == 1);
    assert(g_fxaa_prog != 0 && g_fxaa_fbo != 0 && g_rec_links == links_before + 1);
    /* Remaining steps (cutout, flag_atlas) were already satisfied on-demand -> done. */
    assert(render_warmup_step() == 0);
    assert(render_warmup_pending() == 0);

    render_shutdown();
}

struct delayed_send_arg { int fd; };
static void *delayed_send_thread(void *p) {
    struct delayed_send_arg *a = (struct delayed_send_arg *)p;
    struct timespec ts = { 0, 25L * 1000000L }; /* 25 ms */
    nanosleep(&ts, NULL);
    uint8_t pkt[CR_PKT_SIZE];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = CMD_CLEAR;
    (void)send(a->fd, pkt, sizeof(pkt), 0);
    return NULL;
}

static void test_select_idle_wakeup(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    int one = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(listener, 1) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(listener, (struct sockaddr *)&addr, &alen) == 0);

    assert(cr_server_init(ntohs(addr.sin_port)) == 0);
    int peer = accept(listener, NULL, NULL);
    assert(peer >= 0);

    struct delayed_send_arg arg = { peer };
    pthread_t th;
    assert(pthread_create(&th, NULL, delayed_send_thread, &arg) == 0);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    /* Ask to sleep 500 ms; must wake ~25 ms when packet arrives. */
    cr_server_wait_idle(500L * 1000000L);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000L
                    + (t1.tv_nsec - t0.tv_nsec) / 1000000L;
    assert(cr_server_has_pending_data() == 1);
    assert(elapsed_ms < 200);

    pthread_join(th, NULL);
    cr_server_poll();
    cr_cmd_t cmd;
    assert(cr_server_read_cmd(&cmd) == 1 && cmd.cmd == CMD_CLEAR);

    cr_server_shutdown();
    close(peer);
    close(listener);
}

static void test_progress_direction(void) {
    cr_arrow_progress_t p;
    cr_progress_reset(&p);
    for (int level = 16; level >= 0; level--) {
        double now = (16 - level) * 2.0;
        cr_progress_set(&p, level, CR_PROGRESS_COUNTDOWN, now);
        cr_progress_tick(&p, now + 1.1);
        assert(p.countdown && p.fill == level / 16.0f && p.path_weight == 1 && !p.active);
        render_set_route_progress(p.fill, p.path_weight, p.glow, p.countdown);
        vb_reset();
        vb_route_v(0, 0, 0, 0, 1, 0, .125f); /* shaft */
        vb_route_v(0, 0, 0, 0, 1, 0, .875f); /* tip */
        assert(g_vprogress[0] == .875f && g_vprogress[1] == .125f);
        if (level == 8) {
            /* The shader tints coordinates below the front blue. */
            assert(g_vprogress[0] > g_progress_fill && g_vprogress[1] < g_progress_fill);
        }
    }
    cr_progress_set(&p, 0, CR_PROGRESS_BLINK_LOW, 35);
    cr_progress_tick(&p, 35.05);
    assert(p.countdown && p.path_weight > 0 && p.path_weight < 1);
    cr_progress_reset(&p);
    cr_progress_set(&p, 4, CR_PROGRESS_FILL, 36);
    assert(!p.countdown && p.fill == .75f);
    render_set_route_progress(p.fill, p.path_weight, p.glow, p.countdown);
    vb_reset();
    vb_route_v(0, 0, 0, 0, 1, 0, .125f);
    assert(g_vprogress[0] == .125f);
    vb_reset();
}

int main(void) {
    test_progress_direction();
    test_staged_background_warmup();
    test_on_demand_before_warmup();
    test_select_idle_wakeup();
    puts("render_lazy_warmup: minimal init, fast clear, staged warmup, on-demand fallback, select wakeup PASS");
    return 0;
}
