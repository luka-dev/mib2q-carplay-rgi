/*
 * APQ8064 native video presentation:
 *
 *   OMX.qcom.video.decoder.avc
 *       -> Qualcomm 32m tiled Screen WINDOW buffer (format 0x1000c)
 *       -> attached Screen pixmap alias
 *       -> EGL_NATIVE_PIXMAP_KHR
 *       -> GL_OES_EGL_image_external texture
 *       -> GLES2 fullscreen draw (driver de-tiles and converts YUV to RGB)
 *       -> managed RGBA8888 cluster EGL window, displayable 99
 *
 * The MU1316 Qualcomm EGL subdriver is older than the public
 * EGL_QNX_image_native_buffer ABI: it rejects target 0x3551 with
 * EGL_BAD_PARAMETER.  Its native-image entry point accepts Screen pixmaps as
 * EGL_NATIVE_PIXMAP_KHR (0x30b0).  screen_attach_pixmap_buffer() makes a
 * non-owning pixmap alias of each decoder-compatible WINDOW buffer, so OMX still
 * receives exactly the native allocation it accepts while EGL gets the handle
 * type this driver understands.
 *
 * screen_read_window is deliberately not used: on this BSP it copied native
 * tiled bytes without YUV->RGBA conversion, producing green/black output.
 */
#include "screen_egl_present.h"
#include "../common/alt_timing_stats.h"
#include "pipeline_timing.h"
#include "log_stamp.h"
#include "loader/prism_baked.h"
#include "loader/prism_waiting.h"
#include "loader/prism_transition.h"
#include "cluster_surface.h"
#include "loader/loader_layout.h"
#include "vehicle_card.h"

#include <screen/screen.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#define GLPC_DIR "/mnt/persist/var/app/carplay_altscreen"
#include "gl_program_cache.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#define EP_DISPLAYABLE_ID          99
#define EP_QCOM_TILED_NV12          0x1000c
/* Exact native decoder allocation class. Do not add READ/WRITE/GLES bits to
 * the WINDOW itself: on this Screen BSP that can leave OMX and Screen referring
 * to different chroma storage (detailed luma but a solid-green picture). EGL
 * imports the same allocation through a non-owning pixmap alias below. */
#define EP_QCOM_VIDEO_USAGE         0x484
#define EP_RGBA_BUFFER_COUNT        2

/* Retain the interval-2 setting shared with maneuver_render for nominal 30 Hz
 * presentation on a 60 Hz surface. This does not lock the independent VC
 * capture clock: MU1316 videoencoderservice requests an integer 1000/fps ms
 * timer (33 ms for 30), and actual capture/post cadence needs measurement.
 * See docs/altscreen-and-video/ALTSCREEN_FRAME_RATE.md. */
#define EP_SWAP_INTERVAL            2

/* Present in KHR_image headers, but keep the value explicit for the QNX 6.5
 * build shim.  The live eglsub-screen.so compares this exact value. */
#ifndef EGL_NATIVE_PIXMAP_KHR
#define EGL_NATIVE_PIXMAP_KHR       0x30b0
#endif
#ifndef GL_TEXTURE_EXTERNAL_OES
#define GL_TEXTURE_EXTERNAL_OES     0x8d65
#endif

struct screen_egl_present {
    int width;
    int height;
    int src_width;
    int src_height;
    unsigned int source_count;

    cluster_surface_t *rgba_surface;
    screen_context_t screen_ctx;
    screen_window_t source_window;
    screen_buffer_t *source_buffers;
    screen_pixmap_t *source_pixmaps;
    void **source_pointers;
    unsigned int *source_capacities;

    EGLDisplay egl_display;
    EGLSurface egl_surface;
    EGLContext egl_context;
    EGLConfig egl_config;
    PFNEGLCREATEIMAGEKHRPROC create_image;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_texture;
    EGLImageKHR *images;
    GLuint *textures;

    GLuint program;
    GLint attr_pos;
    GLint attr_uv;
    GLint uniform_tex;

    /* Single-pass 8-tap RGSS + FidelityFX CAS downsampler (used automatically
     * whenever src_width != width || src_height != height). */
    GLuint ds_program;
    GLint ds_attr_pos;
    GLint ds_attr_uv;
    GLint ds_uniform_tex;
    GLint ds_uniform_dst_texel;

    vehicle_card_t vehicle_card, vehicle_card_texture_data;
    uint64_t vehicle_card_poll_ns;
    GLuint vehicle_card_program, vehicle_card_texture;
    int vehicle_card_texture_width, vehicle_card_texture_height;
    GLint vehicle_card_pos, vehicle_card_uv, vehicle_card_sampler;
    uint64_t vehicle_card_retry_ns;

    GLuint transition_program, transition_art, transition_fbo;
    GLint transition_pos, transition_uv, transition_camera, transition_mix, transition_art_rect;
    GLfloat art_rect[4];
    GLint transition_video, transition_art_sampler, transition_material;
    uint64_t transition_started_ns, loader_elapsed_ms;
    uint64_t transition_work_ns, transition_max_ns;
    unsigned transition_frames;
    int transition_pending, transition_active;
    prism_layout_t transition_layout;

    GLuint loader_program;
    GLint loader_attr_pos;
    GLint loader_u_ires, loader_u_itime;
    int loader_show_signature;
    GLint loader_u_content, loader_u_logorect, loader_u_sigrect, loader_u_raster;
    GLint loader_u_logo, loader_u_sig;
    GLuint logo_texture, sig_texture;
    pthread_t loader_thread;
    volatile int loader_thread_started;
    volatile int loader_stop;
    volatile int loader_exited;
    volatile uint64_t loader_hold_until_ns;
    int loader_stream_pending;
    unsigned long loader_frames;
    unsigned long loader_failures;
    int loader_first_logged;
    /* A posted waiting picture must exist before the thread can race an IDR. */
    /* Stable process-lifetime word owned by sink_omx_qnx.  The control thread
     * updates it atomically; EGL remains exclusively on the loader thread. */
    volatile int *loader_view_area_mode;
    volatile int *loader_layout_style;

    pthread_mutex_t gl_lock;
    int gl_lock_initialized;

    unsigned long frames;
    unsigned long failures;
    int first_success_logged;

    /* Cadence probe: arrival = decoded callback entry spacing, not phone FPS.
     * Synchronous presentation can delay the next callback. swap measures only
     * eglSwapBuffers; it excludes loader/lock/context waits, image refresh,
     * draw and glFinish, so a cheap swap does not exclude a GPU bottleneck. */
    int timing_enabled;
    int timing_startup_pending;
    alt_timing_stat_t stages[10];
    uint64_t pace_last_entry_ns;
    uint64_t pace_arrival_sum_ns;
    uint64_t pace_arrival_max_ns;
    uint64_t pace_swap_sum_ns;
    uint64_t pace_swap_max_ns;
    unsigned long pace_samples, pace_swap_samples;
    uint64_t pace_work_sum_ns, pace_work_max_ns;
    unsigned long pace_work_samples;
};

static int ep_has_extension(const char *extensions, const char *wanted) {
    size_t n;
    const char *p;
    if (!extensions || !wanted || !wanted[0] || strchr(wanted, ' ')) return 0;
    n = strlen(wanted);
    p = extensions;
    while ((p = strstr(p, wanted)) != NULL) {
        if ((p == extensions || p[-1] == ' ') &&
            (p[n] == '\0' || p[n] == ' ')) return 1;
        p += n;
    }
    return 0;
}

/* eglsub-screen.so keeps its own swap state while the native window carries a
 * Screen property of the same name, and this firmware accepts eglSwapInterval()
 * without reliably updating the latter (proven in Tools/retroarch-qnx,
 * src/gfx/drivers_context/qnx_ctx.c:425-432).  Set both sides explicitly, and
 * the Screen side before eglCreateWindowSurface() so the subdriver cannot
 * snapshot libdisplayinit's default of 1. */
static void ep_set_native_swap_interval(screen_egl_present_t *p) {
    int interval = EP_SWAP_INTERVAL;
    int readback = -1;
    screen_window_t win;
    if (!p || !p->rgba_surface) return;
    win = cluster_surface_window(p->rgba_surface);
    if (!win) return;
    if (screen_set_window_property_iv(win, SCREEN_PROPERTY_SWAP_INTERVAL,
                                      &interval) != 0) {
        fprintf(stderr,
                "altscreen_render[egl]: Screen swap interval=%d failed errno=%d "
                "(EGL side still applied)\n", interval, errno);
        return;
    }
    screen_get_window_property_iv(win, SCREEN_PROPERTY_SWAP_INTERVAL, &readback);
    fprintf(stderr, "altscreen_render[egl]: Screen swap interval requested=%d readback=%d\n",
            interval, readback);
}

static GLuint ep_compile_shader(GLenum type, const char *source,
                                const char *label) {
    GLuint shader = glCreateShader(type);
    GLint ok = 0;
    if (!shader) return 0;
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[768];
        GLsizei used = 0;
        log[0] = '\0';
        glGetShaderInfoLog(shader, (GLsizei)sizeof(log) - 1, &used, log);
        log[(used >= 0 && used < (GLsizei)sizeof(log)) ? used : (GLsizei)sizeof(log) - 1] = '\0';
        fprintf(stderr, "altscreen_render[egl]: %s shader compile FAILED: %s\n",
                label, log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

static GLuint ep_make_quad_program(const char *key, const char *fragment_source, int use_cache,
                                  GLint *pos, GLint *uv, GLint *sampler) {
    static const char *vertex_source =
        "attribute vec2 a_pos;\n"
        "attribute highp vec2 a_uv;\n"
        "varying highp vec2 v_uv;\n"
        "void main() { gl_Position=vec4(a_pos,0.0,1.0); v_uv=a_uv; }\n";
    GLuint vs = 0, fs = 0;
    GLuint program = glCreateProgram();
    GLint ok = 0;

    if (!program) return 0;
    if (use_cache && glpc_load(program, key, vertex_source, fragment_source)) {
        ok = 1;
    } else {
        vs = ep_compile_shader(GL_VERTEX_SHADER, vertex_source, "vertex");
        fs = ep_compile_shader(GL_FRAGMENT_SHADER, fragment_source, key);
        if (vs && fs) {
            glAttachShader(program, vs);
            glAttachShader(program, fs);
            glLinkProgram(program);
            glGetProgramiv(program, GL_LINK_STATUS, &ok);
            if (ok && use_cache) glpc_store(program, key, vertex_source, fragment_source);
        }
    }
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    if (!ok) {
        char log[768];
        GLsizei used = 0;
        log[0] = '\0';
        glGetProgramInfoLog(program, (GLsizei)sizeof(log) - 1, &used, log);
        log[(used >= 0 && used < (GLsizei)sizeof(log)) ? used : (GLsizei)sizeof(log) - 1] = '\0';
        fprintf(stderr, "altscreen_render[egl]: %s program link FAILED: %s\n", key, log);
    } else {
        *pos = glGetAttribLocation(program, "a_pos");
        *uv = glGetAttribLocation(program, "a_uv");
        *sampler = glGetUniformLocation(program, "u_tex");
        if (*pos >= 0 && *uv >= 0 && *sampler >= 0) return program;
    }
    glDeleteProgram(program);
    return 0;
}

static int ep_make_program(screen_egl_present_t *p) {
    static const char *fragment_source =
        "#extension GL_OES_EGL_image_external : require\n"
        "precision mediump float;\n"
        "uniform samplerExternalOES u_tex;\n"
        "varying highp vec2 v_uv;\n"
        "void main() { gl_FragColor=texture2D(u_tex,v_uv); }\n";
    p->program = ep_make_quad_program("altscreen:yuv:hp2", fragment_source, 1,
                                      &p->attr_pos, &p->attr_uv, &p->uniform_tex);
    return p->program ? 0 : -1;
}

/* Single-pass 8-tap RGSS + AMD FidelityFX CAS downsampler for hi-res cluster
 * streams (1792x672 / 1920x720 -> 1440x542).  All 8 tap coordinates are
 * precomputed in the 4-vertex shader and passed via 4 highp vec4 varyings so
 * every texture2D() on Adreno 320 is a non-dependent hardware fetch using
 * GL_CLAMP_TO_EDGE with zero per-pixel UV math. */
static int ep_make_ds_program(screen_egl_present_t *p) {
    static const char *vertex_source =
        "attribute vec2 a_pos;\n"
        "attribute highp vec2 a_uv;\n"
        "uniform highp vec2 u_dst_texel;\n"
        "varying highp vec4 v_uv01;\n"
        "varying highp vec4 v_uv23;\n"
        "varying highp vec4 v_uvNS;\n"
        "varying highp vec4 v_uvEW;\n"
        "void main() {\n"
        "    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
        "    highp vec2 d = u_dst_texel;\n"
        "    v_uv01 = vec4(a_uv + vec2( 0.125,  0.375) * d, a_uv + vec2(-0.125, -0.375) * d);\n"
        "    v_uv23 = vec4(a_uv + vec2( 0.375, -0.125) * d, a_uv + vec2(-0.375,  0.125) * d);\n"
        "    v_uvNS = vec4(a_uv + vec2( 0.0,   -d.y),       a_uv + vec2( 0.0,    d.y));\n"
        "    v_uvEW = vec4(a_uv + vec2( d.x,    0.0),       a_uv + vec2(-d.x,    0.0));\n"
        "}\n";
    static const char *fragment_source =
        "#extension GL_OES_EGL_image_external : require\n"
        "precision mediump float;\n"
        "uniform samplerExternalOES u_tex;\n"
        "varying highp vec4 v_uv01;\n"
        "varying highp vec4 v_uv23;\n"
        "varying highp vec4 v_uvNS;\n"
        "varying highp vec4 v_uvEW;\n"
        "void main() {\n"
        "    vec3 c = 0.25 * (\n"
        "        texture2D(u_tex, v_uv01.xy).rgb +\n"
        "        texture2D(u_tex, v_uv01.zw).rgb +\n"
        "        texture2D(u_tex, v_uv23.xy).rgb +\n"
        "        texture2D(u_tex, v_uv23.zw).rgb);\n"
        "    vec3 n = texture2D(u_tex, v_uvNS.xy).rgb;\n"
        "    vec3 s = texture2D(u_tex, v_uvNS.zw).rgb;\n"
        "    vec3 e = texture2D(u_tex, v_uvEW.xy).rgb;\n"
        "    vec3 w = texture2D(u_tex, v_uvEW.zw).rgb;\n"
        "    vec3 mn = min(min(min(n, s), min(e, w)), c);\n"
        "    vec3 mx = max(max(max(n, s), max(e, w)), c);\n"
        "    float amp = sqrt(clamp(min(mn.g, 1.0 - mx.g) / max(mx.g, 0.0001), 0.0, 1.0));\n"
        "    float wt = amp * -0.15625;\n"
        "    vec3 rgb = clamp((c + wt * (n + s + e + w)) / (1.0 + 4.0 * wt), 0.0, 1.0);\n"
        "    gl_FragColor = vec4(rgb, 1.0);\n"
        "}\n";
    GLuint vs = 0, fs = 0;
    GLint ok = 0;

    p->ds_program = glCreateProgram();
    if (!p->ds_program) goto fail;
    if (glpc_load(p->ds_program, "altscreen:yuv:rgss_cas2", vertex_source, fragment_source)) {
        ok = 1;
    } else {
        vs = ep_compile_shader(GL_VERTEX_SHADER, vertex_source, "ds-vertex");
        fs = ep_compile_shader(GL_FRAGMENT_SHADER, fragment_source, "ds-rgss-cas");
        if (!vs || !fs) goto fail;
        glAttachShader(p->ds_program, vs);
        glAttachShader(p->ds_program, fs);
        glLinkProgram(p->ds_program);
        glGetProgramiv(p->ds_program, GL_LINK_STATUS, &ok);
        if (ok) glpc_store(p->ds_program, "altscreen:yuv:rgss_cas2", vertex_source, fragment_source);
    }
    if (!ok) {
        char log[768];
        GLsizei used = 0;
        log[0] = '\0';
        glGetProgramInfoLog(p->ds_program, (GLsizei)sizeof(log) - 1, &used, log);
        log[(used >= 0 && used < (GLsizei)sizeof(log)) ? used : (GLsizei)sizeof(log) - 1] = '\0';
        fprintf(stderr, "altscreen_render[egl]: downsampler program link FAILED: %s\n", log);
        goto fail;
    }
    p->ds_attr_pos = glGetAttribLocation(p->ds_program, "a_pos");
    p->ds_attr_uv = glGetAttribLocation(p->ds_program, "a_uv");
    p->ds_uniform_tex = glGetUniformLocation(p->ds_program, "u_tex");
    p->ds_uniform_dst_texel = glGetUniformLocation(p->ds_program, "u_dst_texel");
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    if (p->ds_attr_pos < 0 || p->ds_attr_uv < 0 || p->ds_uniform_tex < 0 ||
        p->ds_uniform_dst_texel < 0)
        goto fail_cleanup;
    return 0;

fail:
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
fail_cleanup:
    if (p->ds_program) {
        glDeleteProgram(p->ds_program);
        p->ds_program = 0;
    }
    for (int e = 0; e < 32 && glGetError() != GL_NO_ERROR; ++e) {}
    return -1;
}

/* PRISM waiting artwork only. Video never enters this shader or its thread. */
static int ep_make_loader_program(screen_egl_present_t *p) {
    static const char *vertex_source =
        "attribute vec2 a_pos;\n"
        "void main() { gl_Position=vec4(a_pos,0.0,1.0); }\n";
    GLuint vs = 0, fs = 0;
    GLint ok = 0;

    p->loader_program = glCreateProgram();
    if (!p->loader_program) goto fail;
    if (glpc_load(p->loader_program, "altscreen:prism", vertex_source, PRISM_WAITING_GLES)) {
        ok = 1;
    } else {
        vs = ep_compile_shader(GL_VERTEX_SHADER, vertex_source, "loader vertex");
        fs = ep_compile_shader(GL_FRAGMENT_SHADER, PRISM_WAITING_GLES, "PRISM waiting");
        if (!vs || !fs) goto fail;
        glAttachShader(p->loader_program, vs);
        glAttachShader(p->loader_program, fs);
        glLinkProgram(p->loader_program);
        glGetProgramiv(p->loader_program, GL_LINK_STATUS, &ok);
        if (ok) glpc_store(p->loader_program, "altscreen:prism", vertex_source, PRISM_WAITING_GLES);
    }
    if (!ok) {
        char log[768];
        GLsizei used = 0;
        log[0] = '\0';
        glGetProgramInfoLog(p->loader_program, (GLsizei)sizeof(log) - 1,
                            &used, log);
        log[(used >= 0 && used < (GLsizei)sizeof(log))
                ? used : (GLsizei)sizeof(log) - 1] = '\0';
        fprintf(stderr,
                "altscreen_render[egl]: loader program link FAILED: %s\n",
                log);
        goto fail;
    }
    p->loader_attr_pos = glGetAttribLocation(p->loader_program, "a_pos");
    p->loader_u_raster = glGetUniformLocation(p->loader_program, "uRaster");
    p->loader_u_ires   = glGetUniformLocation(p->loader_program, "iRes");
    p->loader_u_itime  = glGetUniformLocation(p->loader_program, "iTime");
    p->loader_u_content = glGetUniformLocation(p->loader_program, "uContent");
    p->loader_u_logorect = glGetUniformLocation(p->loader_program, "uLogoRect");
    p->loader_u_sigrect = glGetUniformLocation(p->loader_program, "uSigRect");
    p->loader_u_logo = glGetUniformLocation(p->loader_program, "uMaterial");
    p->loader_u_sig = glGetUniformLocation(p->loader_program, "uSig");
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    return (p->loader_attr_pos >= 0 && p->loader_u_ires >= 0 &&
            p->loader_u_itime >= 0 && p->loader_u_raster >= 0 && p->loader_u_content >= 0 &&
            p->loader_u_logorect >= 0 && p->loader_u_sigrect >= 0 && p->loader_u_logo >= 0 &&
            p->loader_u_sig >= 0) ? 0 : -1;

fail:
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    return -1;
}

/* Compiled once; optional failure falls back to direct video. */
static int ep_make_transition(screen_egl_present_t *p) {
    static const char *vs_source =
        "attribute vec2 a_pos; attribute vec2 a_uv; varying vec2 v_uv;\n"
        "void main(){ gl_Position=vec4(a_pos,0.0,1.0); v_uv=a_uv; }\n";
    GLuint vs=0, fs=0;
    GLint linked=0;
    p->transition_program=glCreateProgram();
    if (!p->transition_program) return -1;
    if (glpc_load(p->transition_program,"altscreen:prism-flight",vs_source,PRISM_TRANSITION_GLES)) linked=1;
    else {
        vs=ep_compile_shader(GL_VERTEX_SHADER,vs_source,"PRISM flight vertex");
        fs=ep_compile_shader(GL_FRAGMENT_SHADER,PRISM_TRANSITION_GLES,"PRISM flight");
        if (vs && fs) {
            glAttachShader(p->transition_program,vs); glAttachShader(p->transition_program,fs);
            glLinkProgram(p->transition_program);
            glGetProgramiv(p->transition_program,GL_LINK_STATUS,&linked);
            if (linked) glpc_store(p->transition_program,"altscreen:prism-flight",vs_source,PRISM_TRANSITION_GLES);
        }
    }
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    if (!linked) goto fail;
    p->transition_pos=glGetAttribLocation(p->transition_program,"a_pos");
    p->transition_uv=glGetAttribLocation(p->transition_program,"a_uv");
    p->transition_camera=glGetUniformLocation(p->transition_program,"uCamera");
    p->transition_art_rect=glGetUniformLocation(p->transition_program,"uArtRect");
    p->transition_mix=glGetUniformLocation(p->transition_program,"uMix");
    p->transition_video=glGetUniformLocation(p->transition_program,"uVideo");
    p->transition_art_sampler=glGetUniformLocation(p->transition_program,"uArt");
    p->transition_material=glGetUniformLocation(p->transition_program,"uMaterial");
    glGenTextures(1,&p->transition_art);
    glBindTexture(GL_TEXTURE_2D,p->transition_art);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,PRISM_CACHE_WIDTH,PRISM_CACHE_HEIGHT,0,GL_RGBA,GL_UNSIGNED_BYTE,NULL);
    glGenFramebuffers(1,&p->transition_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER,p->transition_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,p->transition_art,0);
    linked=glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE && glGetError()==GL_NO_ERROR;
    glBindFramebuffer(GL_FRAMEBUFFER,0);
    if (linked && p->transition_pos>=0 && p->transition_uv>=0 &&
        p->transition_art_rect>=0 && p->transition_camera>=0 && p->transition_mix>=0 && p->transition_video>=0 &&
        p->transition_art_sampler>=0 && p->transition_material>=0) return 0;
fail:
    if (p->transition_fbo) glDeleteFramebuffers(1,&p->transition_fbo);
    if (p->transition_art) glDeleteTextures(1,&p->transition_art);
    glDeleteProgram(p->transition_program);
    p->transition_fbo=p->transition_art=p->transition_program=0;
    return -1;
}

static GLuint ep_upload_rgba(const unsigned char *data, int w, int h) {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    if (!tex) return 0;
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, data);
    glBindTexture(GL_TEXTURE_2D, 0);
    return tex;
}

static void ep_poll_vehicle_card(screen_egl_present_t *p, uint64_t now_ns) {
    if (now_ns < p->vehicle_card_poll_ns) return;
    p->vehicle_card_poll_ns = now_ns + 250000000ULL;
    FILE *file = fopen(VEHICLE_CARD_PATH, "r");
    if (!file) {
        p->vehicle_card.position = 0;
        return;
    }
    struct timespec now;
    long long now_ms = clock_gettime(CLOCK_REALTIME, &now) == 0
        ? (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000 : -1;
    int was_visible = p->vehicle_card.position != 0;
    // A poll can land between truncate and write on QNX /dev/shmem.
    // Keep the previous complete record through that gap until it expires.
    if (!vehicle_card_read(file, now_ms, &p->vehicle_card) && !vehicle_card_fresh(&p->vehicle_card, now_ms))
        p->vehicle_card.position = 0;
    fclose(file);
    if (!was_visible && p->vehicle_card.position) {
        fprintf(stderr, "altscreen_render[egl]: vehicle data snapshot accepted (position=%d)\n",
                p->vehicle_card.position);
    }
}

static void ep_draw_vehicle_card(screen_egl_present_t *p, const GLfloat *texcoords, uint64_t now_ns) {
    static const char *fragment =
        "precision mediump float;\n"
        "uniform sampler2D u_tex;\n"
        "varying vec2 v_uv;\n"
        "void main() { gl_FragColor=texture2D(u_tex,v_uv); }\n";
    const vehicle_card_t *card = &p->vehicle_card;
    const vehicle_card_t *cached = &p->vehicle_card_texture_data;
    int view = p->loader_view_area_mode ? *p->loader_view_area_mode : LOADER_VIEW_FULLSCREEN;
    if (view == LOADER_VIEW_SMALLSCREEN && !card->small_screen) return;
    if (!p->vehicle_card_program) {
        /* This small program is kept in memory. Avoid cache file I/O under gl_lock. */
        p->vehicle_card_program = ep_make_quad_program("altscreen:vehicle-card", fragment, 0,
            &p->vehicle_card_pos, &p->vehicle_card_uv, &p->vehicle_card_sampler);
        if (!p->vehicle_card_program) goto fail;
    }
    glActiveTexture(GL_TEXTURE0);
    if (!p->vehicle_card_texture || memcmp(card->fields, cached->fields, sizeof(card->fields)) != 0 ||
        memcmp(card->units, cached->units, sizeof(card->units)) != 0 ||
        memcmp(card->values, cached->values, sizeof(card->values)) != 0 ||
        card->decimal_comma != cached->decimal_comma) {
        vehicle_card_layout_t layout = vehicle_card_layout(card);
        int width = layout.width, height = layout.height;
        unsigned char *pixels = calloc((size_t)width * height, 4);
        if (!pixels) goto fail;
        vehicle_card_raster(pixels, &layout);
        if (!p->vehicle_card_texture) {
            p->vehicle_card_texture = ep_upload_rgba(pixels, width, height);
        } else {
            glBindTexture(GL_TEXTURE_2D, p->vehicle_card_texture);
            if (width == p->vehicle_card_texture_width && height == p->vehicle_card_texture_height) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            } else {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            }
        }
        free(pixels);
        if (!p->vehicle_card_texture || glGetError() != GL_NO_ERROR) goto fail;
        p->vehicle_card_texture_data = *card;
        p->vehicle_card_texture_width = width;
        p->vehicle_card_texture_height = height;
    }

    float x, y;
    int width = p->vehicle_card_texture_width, height = p->vehicle_card_texture_height;
    int style = p->loader_layout_style ? *p->loader_layout_style : LOADER_STYLE_SPORT;
    vehicle_card_origin(card->position, view, style, width, height, &x, &y);
    /* Use the same 1440x542 layout coordinates as the cluster map. */
    float left = x * (2.0f / 1440.0f) - 1.0f;
    float right = (x + width) * (2.0f / 1440.0f) - 1.0f;
    float top = 1.0f - y * (2.0f / 542.0f);
    float bottom = 1.0f - (y + height) * (2.0f / 542.0f);
    const GLfloat positions[] = {left, bottom, right, bottom, left, top, right, top};
    glUseProgram(p->vehicle_card_program);
    glUniform1i(p->vehicle_card_sampler, 0);
    glBindTexture(GL_TEXTURE_2D, p->vehicle_card_texture);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glEnableVertexAttribArray(p->vehicle_card_pos);
    glEnableVertexAttribArray(p->vehicle_card_uv);
    glVertexAttribPointer(p->vehicle_card_pos, 2, GL_FLOAT, GL_FALSE, 0, positions);
    glVertexAttribPointer(p->vehicle_card_uv, 2, GL_FLOAT, GL_FALSE, 0, texcoords);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(p->vehicle_card_pos);
    glDisableVertexAttribArray(p->vehicle_card_uv);
    glDisable(GL_BLEND);
    if (glGetError() == GL_NO_ERROR) {
        p->vehicle_card_retry_ns = 0;
        return;
    }

fail:
    (void)glGetError();
    if (!p->vehicle_card_retry_ns)
        fprintf(stderr, "altscreen_render[egl]: vehicle data card unavailable; retrying in 3 s\n");
    p->vehicle_card_retry_ns = now_ns + 3000000000ULL;
}

static GLuint ep_upload_png(const unsigned char *bytes, size_t size) {
    int w, h;
    unsigned char *rgba = prism_decode_png(bytes, size, &w, &h);
    GLuint tex;
    if (!rgba) return 0;
    tex = ep_upload_rgba(rgba, w, h);
    prism_free_image(rgba);
    return tex;
}

static int ep_make_loader_textures(screen_egl_present_t *p) {
    p->logo_texture = ep_upload_png(PRISM_MATERIAL_PNG, sizeof(PRISM_MATERIAL_PNG));
    p->sig_texture = ep_upload_png(PRISM_SIGNATURE_PNG, sizeof(PRISM_SIGNATURE_PNG));
    if (!p->logo_texture || !p->sig_texture || glGetError() != GL_NO_ERROR) {
        fprintf(stderr, "altscreen_render[egl]: PRISM art upload FAILED\n");
        return -1;
    }
    return 0;
}

static int ep_create_source_buffers(screen_egl_present_t *p) {
    int format = EP_QCOM_TILED_NV12;
    int usage = EP_QCOM_VIDEO_USAGE;
    int visible = 0;
    int size[2] = { p->src_width, p->src_height };
    unsigned int i;

    if (screen_create_window(&p->source_window, p->screen_ctx) != 0) goto fail;
#define EP_SCREEN(call, label) do {                                             \
        errno = 0;                                                              \
        if ((call) != 0) {                                                      \
            fprintf(stderr, "altscreen_render[egl]: %s failed errno=%d\n",    \
                    label, errno);                                              \
            goto fail;                                                         \
        }                                                                       \
    } while (0)
    EP_SCREEN(screen_set_window_property_iv(p->source_window,
                                             SCREEN_PROPERTY_VISIBLE,
                                             &visible), "source VISIBLE=0");
    EP_SCREEN(screen_set_window_property_iv(p->source_window,
                                             SCREEN_PROPERTY_FORMAT,
                                             &format), "source FORMAT=32m");
    EP_SCREEN(screen_set_window_property_iv(p->source_window,
                                             SCREEN_PROPERTY_USAGE,
                                             &usage), "source USAGE=native decoder 0x484");
    EP_SCREEN(screen_set_window_property_iv(p->source_window,
                                             SCREEN_PROPERTY_SIZE,
                                             size), "source SIZE");
    EP_SCREEN(screen_set_window_property_iv(p->source_window,
                                             SCREEN_PROPERTY_BUFFER_SIZE,
                                             size), "source BUFFER_SIZE");
    EP_SCREEN(screen_create_window_buffers(p->source_window,
                                            (int)p->source_count),
              "create source buffers");
#undef EP_SCREEN

    p->source_buffers = (screen_buffer_t *)calloc(p->source_count,
                                                   sizeof(*p->source_buffers));
    p->source_pointers = (void **)calloc(p->source_count,
                                         sizeof(*p->source_pointers));
    p->source_capacities = (unsigned int *)calloc(p->source_count,
                                                   sizeof(*p->source_capacities));
    if (!p->source_buffers || !p->source_pointers || !p->source_capacities) goto fail;
    if (screen_get_window_property_pv(p->source_window,
                                      SCREEN_PROPERTY_RENDER_BUFFERS,
                                      (void **)p->source_buffers) != 0) goto fail;
    for (i = 0; i < p->source_count; ++i) {
        int actual_format = 0, actual_usage = 0;
        int actual_size[2] = { 0, 0 };
        int offsets[3] = { 0, 0, 0 };
        int stride = 0;
        if (screen_get_buffer_property_pv(p->source_buffers[i],
                                          SCREEN_PROPERTY_POINTER,
                                          &p->source_pointers[i]) != 0 ||
            !p->source_pointers[i]) {
            fprintf(stderr,
                    "altscreen_render[egl]: source buffer %u pointer failed errno=%d\n",
                    i, errno);
            goto fail;
        }
        if (screen_get_buffer_property_iv(p->source_buffers[i],
                                          SCREEN_PROPERTY_STRIDE,
                                          &stride) != 0)
            stride = 0;
        screen_get_buffer_property_iv(p->source_buffers[i],
                                      SCREEN_PROPERTY_PLANAR_OFFSETS, offsets);
        /* Qualcomm 32m allocates luma/chroma scanlines in 32-row groups.
         * Screen exposes no byte-size property on this BSP, but it does expose
         * the exact stride and UV-plane offset.  Derive a conservative byte
         * capacity and let the OMX binder reject any allocation smaller than
         * the component's nBufferSize instead of risking an overrun. */
        if (stride > 0) {
            unsigned int chroma_rows = (unsigned int)((p->src_height + 1) / 2);
            chroma_rows = (chroma_rows + 31u) & ~31u;
            if (offsets[1] > 0)
                p->source_capacities[i] = (unsigned int)offsets[1]
                    + (unsigned int)stride * chroma_rows;
            else {
                unsigned int luma_rows = ((unsigned int)p->src_height + 31u) & ~31u;
                p->source_capacities[i] = (unsigned int)stride
                    * (luma_rows + chroma_rows);
            }
        }
        if (i == 0) {
            screen_get_buffer_property_iv(p->source_buffers[i],
                                          SCREEN_PROPERTY_FORMAT,
                                          &actual_format);
            screen_get_buffer_property_iv(p->source_buffers[i],
                                          SCREEN_PROPERTY_USAGE,
                                          &actual_usage);
            screen_get_buffer_property_iv(p->source_buffers[i],
                                          SCREEN_PROPERTY_BUFFER_SIZE,
                                          actual_size);
            fprintf(stderr,
                    "altscreen_render[egl]: source ABI fmt=0x%x usage=0x%x size=%dx%d stride=%d planar=%d,%d,%d capacity=%u ptr=%p\n",
                    actual_format, actual_usage, actual_size[0], actual_size[1],
                    stride, offsets[0], offsets[1], offsets[2],
                    p->source_capacities[i],
                    p->source_pointers[i]);
        }
    }
    return 0;

fail:
    return -1;
}

static int ep_alias_source_pixmaps(screen_egl_present_t *p) {
    int format = EP_QCOM_TILED_NV12;
    int usage = EP_QCOM_VIDEO_USAGE;
    int size[2] = { p->src_width, p->src_height };
    unsigned int i;

    p->source_pixmaps = (screen_pixmap_t *)calloc(p->source_count,
                                                   sizeof(*p->source_pixmaps));
    if (!p->source_pixmaps) return -1;
    for (i = 0; i < p->source_count; ++i) {
        errno = 0;
        if (screen_create_pixmap(&p->source_pixmaps[i], p->screen_ctx) != 0) {
            fprintf(stderr,
                    "altscreen_render[egl]: source pixmap %u create FAILED errno=%d\n",
                    i, errno);
            return -1;
        }
        if (screen_set_pixmap_property_iv(p->source_pixmaps[i],
                                           SCREEN_PROPERTY_FORMAT,
                                           &format) != 0 ||
            screen_set_pixmap_property_iv(p->source_pixmaps[i],
                                           SCREEN_PROPERTY_USAGE,
                                           &usage) != 0 ||
            screen_set_pixmap_property_iv(p->source_pixmaps[i],
                                           SCREEN_PROPERTY_BUFFER_SIZE,
                                           size) != 0) {
            fprintf(stderr,
                    "altscreen_render[egl]: source pixmap %u properties FAILED errno=%d\n",
                    i, errno);
            return -1;
        }
        errno = 0;
        if (screen_attach_pixmap_buffer(p->source_pixmaps[i],
                                        p->source_buffers[i]) != 0) {
            fprintf(stderr,
                    "altscreen_render[egl]: source pixmap %u attach FAILED errno=%d\n",
                    i, errno);
            return -1;
        }
        fprintf(stderr,
                "altscreen_render[egl]: source %u WINDOW buffer aliased as Screen pixmap\n",
                i);
    }
    return 0;
}

static uint64_t ep_monotonic_ns(void);

static int ep_init_egl(screen_egl_present_t *p) {
    const char *egl_ext;
    const char *gl_ext;
    EGLint major = 0, minor = 0, count = 0;
    EGLint config_attributes[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLint context_attributes[] = {
        EGL_CONTEXT_CLIENT_VERSION, 2,
        EGL_NONE
    };
    EGLNativeWindowType native_window;
    uint64_t t_begin = ep_monotonic_ns(), t_egl, t_yuv, t_prism, t_art;

    p->egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (p->egl_display == EGL_NO_DISPLAY) goto egl_fail;
    if (!eglInitialize(p->egl_display, &major, &minor)) goto egl_fail;
    egl_ext = eglQueryString(p->egl_display, EGL_EXTENSIONS);
    if (!ep_has_extension(egl_ext, "EGL_KHR_image")) {
        fprintf(stderr,
                "altscreen_render[egl]: required EGL image extension missing: %s\n",
                egl_ext ? egl_ext : "(null)");
        return -1;
    }
    if (!eglChooseConfig(p->egl_display, config_attributes, &p->egl_config, 1,
                         &count) || count < 1) goto egl_fail;
    if (!eglBindAPI(EGL_OPENGL_ES_API)) goto egl_fail;
    p->egl_context = eglCreateContext(p->egl_display, p->egl_config,
                                      EGL_NO_CONTEXT, context_attributes);
    if (p->egl_context == EGL_NO_CONTEXT) goto egl_fail;
    native_window = (EGLNativeWindowType)cluster_surface_window(p->rgba_surface);
    p->egl_surface = eglCreateWindowSurface(p->egl_display, p->egl_config,
                                             native_window, NULL);
    if (p->egl_surface == EGL_NO_SURFACE) goto egl_fail;
    if (!eglMakeCurrent(p->egl_display, p->egl_surface, p->egl_surface,
                        p->egl_context)) goto egl_fail;

    gl_ext = (const char *)glGetString(GL_EXTENSIONS);
    if (!ep_has_extension(gl_ext, "GL_OES_EGL_image") ||
        !ep_has_extension(gl_ext, "GL_OES_EGL_image_external")) {
        fprintf(stderr,
                "altscreen_render[egl]: required GL external-image extensions missing: %s\n",
                gl_ext ? gl_ext : "(null)");
        return -1;
    }
    p->create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    p->destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    p->image_target_texture =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
        eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!p->create_image || !p->destroy_image || !p->image_target_texture) {
        fprintf(stderr,
                "altscreen_render[egl]: image entry points unresolved create=%p destroy=%p target=%p\n",
                (void *)p->create_image, (void *)p->destroy_image,
                (void *)p->image_target_texture);
        return -1;
    }
    t_egl = ep_monotonic_ns();
    if (ep_make_program(p) != 0) return -1;
    if (ep_make_ds_program(p) != 0)
        fprintf(stderr, "altscreen_render[egl]: RGSS+CAS downsampler unavailable; falling back to 1-tap highp\n");
    t_yuv = ep_monotonic_ns();
    if (ep_make_loader_program(p) != 0) return -1;
    t_prism = ep_monotonic_ns();
    for (int e = 0; e < 32 && glGetError() != GL_NO_ERROR; ++e) {}
    if (ep_make_loader_textures(p) != 0) return -1;
    if (ep_make_transition(p) != 0)
        fprintf(stderr,"altscreen_render[loader]: flight unavailable; direct-video fallback\n");
    t_art = ep_monotonic_ns();
    /* Startup cost split: shows whether EGL, a shader build (cache miss/hit)
     * or the PRISM art dominates "Screen/EGL open took". */
    fprintf(stderr,
            "altscreen_render[egl]: startup egl=%llu yuv=%llu prism=%llu art=%llu ms\n",
            (unsigned long long)((t_egl - t_begin) / 1000000ULL),
            (unsigned long long)((t_yuv - t_egl) / 1000000ULL),
            (unsigned long long)((t_prism - t_yuv) / 1000000ULL),
            (unsigned long long)((t_art - t_prism) / 1000000ULL));
    if (!eglSwapInterval(p->egl_display, EP_SWAP_INTERVAL)) goto egl_fail;
    fprintf(stderr,
            "altscreen_render[egl]: live GPU=%s GL=%s EGL=%d.%d pixmap-image+external-image OK\n",
            (const char *)glGetString(GL_RENDERER),
            (const char *)glGetString(GL_VERSION), major, minor);
    return 0;

egl_fail:
    fprintf(stderr, "altscreen_render[egl]: EGL setup FAILED err=0x%x\n",
            (unsigned)eglGetError());
    return -1;
}

static int ep_import_sources(screen_egl_present_t *p) {
    unsigned int i;
    GLenum gl_error;
    p->images = (EGLImageKHR *)calloc(p->source_count, sizeof(*p->images));
    p->textures = (GLuint *)calloc(p->source_count, sizeof(*p->textures));
    if (!p->images || !p->textures) return -1;

    glGenTextures((GLsizei)p->source_count, p->textures);
    for (i = 0; i < p->source_count; ++i) {
        p->images[i] = p->create_image(p->egl_display, EGL_NO_CONTEXT,
                                       EGL_NATIVE_PIXMAP_KHR,
                                       (EGLClientBuffer)p->source_pixmaps[i],
                                       NULL);
        if (p->images[i] == EGL_NO_IMAGE_KHR) {
            fprintf(stderr,
                    "altscreen_render[egl]: eglCreateImageKHR source=%u FAILED err=0x%x\n",
                    i, (unsigned)eglGetError());
            return -1;
        }
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, p->textures[i]);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        p->image_target_texture(GL_TEXTURE_EXTERNAL_OES,
                                (GLeglImageOES)p->images[i]);
        gl_error = glGetError();
        if (gl_error != GL_NO_ERROR) {
            fprintf(stderr,
                    "altscreen_render[egl]: external texture bind source=%u FAILED gl=0x%x\n",
                    i, (unsigned)gl_error);
            return -1;
        }
    }
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    return 0;
}

/* Caller holds gl_lock with this presenter's EGL context current. */
static void ep_release_sources(screen_egl_present_t *p) {
    unsigned int i;
    if (!p) return;

    if (p->textures) glDeleteTextures((GLsizei)p->source_count, p->textures);
    if (p->destroy_image && p->images) {
        for (i = 0; i < p->source_count; ++i) {
            if (p->images[i] != EGL_NO_IMAGE_KHR)
                p->destroy_image(p->egl_display, p->images[i]);
        }
    }
    if (p->source_pixmaps) {
        for (i = 0; i < p->source_count; ++i) {
            if (p->source_pixmaps[i])
                screen_destroy_pixmap(p->source_pixmaps[i]);
        }
    }
    if (p->source_window) screen_destroy_window(p->source_window);

    free(p->source_buffers);
    free(p->source_pixmaps);
    free(p->source_pointers);
    free(p->source_capacities);
    free(p->images);
    free(p->textures);
    p->source_window = NULL;
    p->source_buffers = NULL;
    p->source_pixmaps = NULL;
    p->source_pointers = NULL;
    p->source_capacities = NULL;
    p->images = NULL;
    p->textures = NULL;
    p->source_count = 0;
    p->src_width = 0;
    p->src_height = 0;
}

screen_egl_present_t *screen_egl_present_create_output(int width, int height,
                                                       volatile int *view_area_mode,
                                                       volatile int *layout_style) {
    screen_egl_present_t *p;
    cluster_surface_cfg cfg;
    if (width <= 0 || height <= 0) return NULL;
    p = (screen_egl_present_t *)calloc(1, sizeof(*p));
    if (p)
        p->timing_startup_pending = 1;
    if (!p) return NULL;
    p->width = width;
    p->height = height;
    p->loader_view_area_mode = view_area_mode;
    p->loader_layout_style = layout_style;
    p->egl_display = EGL_NO_DISPLAY;
    p->egl_surface = EGL_NO_SURFACE;
    p->egl_context = EGL_NO_CONTEXT;
    if (pthread_mutex_init(&p->gl_lock, NULL) != 0) goto fail;
    p->gl_lock_initialized = 1;

    memset(&cfg, 0, sizeof(cfg));
    cfg.id = EP_DISPLAYABLE_ID;
    cfg.width = width;
    cfg.height = height;
    cfg.format = SCREEN_FORMAT_RGBA8888;
    cfg.usage = SCREEN_USAGE_OPENGL_ES2;
    cfg.nbuffers = EP_RGBA_BUFFER_COUNT;
    cfg.transparent = 0;
    p->rgba_surface = cluster_surface_create(&cfg);
    if (!p->rgba_surface) goto fail;
    p->screen_ctx = cluster_surface_context(p->rgba_surface);
    ep_set_native_swap_interval(p);   /* must precede eglCreateWindowSurface */
    if (ep_init_egl(p) != 0) goto fail;

    /* Loader/OMX threads bind the context only while drawing. */
    eglMakeCurrent(p->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    fprintf(stderr,
            "altscreen_render[egl]: early RGBA output ready %dx%d plane=99 (sources deferred)\n",
            width, height);
    return p;

fail:
    screen_egl_present_destroy(p);
    return NULL;
}

int screen_egl_present_attach_sources(screen_egl_present_t *p,
                                      unsigned int source_count,
                                      int src_width, int src_height) {
    int result = -1;
    if (!p || source_count == 0 || src_width <= 0 || src_height <= 0 ||
        !p->gl_lock_initialized) return -1;

    pthread_mutex_lock(&p->gl_lock);
    if (p->source_count == source_count && p->src_width == src_width &&
        p->src_height == src_height && p->source_pointers && p->images) {
        result = 0;
        goto out;
    }
    if (p->source_count != 0) {
        fprintf(stderr,
                "altscreen_render[egl]: refusing live source change old=%ux(%dx%d) new=%ux(%dx%d)\n",
                p->source_count, p->src_width, p->src_height,
                source_count, src_width, src_height);
        goto out;
    }
    if (!eglMakeCurrent(p->egl_display, p->egl_surface, p->egl_surface,
                        p->egl_context)) {
        fprintf(stderr,
                "altscreen_render[egl]: attach sources eglMakeCurrent FAILED err=0x%x\n",
                (unsigned)eglGetError());
        goto out;
    }

    p->source_count = source_count;
    p->src_width = src_width;
    p->src_height = src_height;
    if (ep_create_source_buffers(p) != 0 || ep_alias_source_pixmaps(p) != 0 ||
        ep_import_sources(p) != 0) {
        fprintf(stderr,
                "altscreen_render[egl]: attach %u native sources (%dx%d) FAILED\n",
                source_count, src_width, src_height);
        ep_release_sources(p);
        goto release_context;
    }
    fprintf(stderr,
            "altscreen_render[egl]: attached %u native-32m sources (%dx%d -> %dx%d %s) to RGBA plane 99\n",
            source_count, src_width, src_height, p->width, p->height,
            ((src_width > p->width || src_height > p->height) && p->ds_program)
                ? "8-tap RGSS+CAS" : "1-tap highp");
    result = 0;

release_context:
    eglMakeCurrent(p->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);
out:
    pthread_mutex_unlock(&p->gl_lock);
    return result;
}

static uint64_t ep_monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int ep_loader_should_stop(screen_egl_present_t *p) {
    int stop;
    pthread_mutex_lock(&p->gl_lock);
    stop = p->loader_stop;
    pthread_mutex_unlock(&p->gl_lock);
    return stop;
}

/* GL context current, gl_lock held. No allocation and no video copy. */
static void ep_draw_waiting(screen_egl_present_t *p, const prism_layout_t *layout,
                            uint64_t elapsed_ms, int width, int height, const float raster[4]) {
    GLfloat positions[24];
    prism_waiting_vertices_in_rect(layout,raster,positions);
    glViewport(0, 0, width, height);
    glDisable(GL_BLEND);
    glUseProgram(p->loader_program);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUniform2f(p->loader_u_ires, (float)width, (float)height);
    glUniform4fv(p->loader_u_raster,1,raster);
    glUniform1f(p->loader_u_itime, (float)elapsed_ms / 1000.0f);
    glUniform4fv(p->loader_u_content, 1, layout->content);
    glUniform4fv(p->loader_u_logorect, 1, layout->logo);
    glUniform4fv(p->loader_u_sigrect, 1, layout->signature);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, p->logo_texture);
    glUniform1i(p->loader_u_logo, 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, p->sig_texture);
    glUniform1i(p->loader_u_sig, 1);
    glEnableVertexAttribArray((GLuint)p->loader_attr_pos);
    glVertexAttribPointer((GLuint)p->loader_attr_pos, 2, GL_FLOAT, GL_FALSE, 0,
                          positions);
    glDrawArrays(GL_TRIANGLES, 0, 12);
    glDisableVertexAttribArray((GLuint)p->loader_attr_pos);
}

static int ep_loader_frame(screen_egl_present_t *p, uint64_t elapsed_ms) {
    GLenum gl_error = GL_NO_ERROR;
    int ok = -1;
    int viewMode, layoutStyle;
    prism_layout_t layout;
    if (!p || !p->logo_texture || !p->sig_texture) return -1;
    viewMode = (p->loader_view_area_mode && *p->loader_view_area_mode == 1) ? 1 : 0;
    layoutStyle = (p->loader_layout_style &&
                   *p->loader_layout_style == LOADER_STYLE_CLASSIC)
        ? LOADER_STYLE_CLASSIC : LOADER_STYLE_SPORT;
    layout = prism_layout(viewMode, layoutStyle, PRISM_SIGNATURE_W, PRISM_SIGNATURE_H,
                          p->loader_show_signature);

    pthread_mutex_lock(&p->gl_lock);
    if (p->loader_stop) {
        pthread_mutex_unlock(&p->gl_lock);
        return 1;
    }
    if (!eglMakeCurrent(p->egl_display, p->egl_surface, p->egl_surface,
                        p->egl_context)) goto out;

    {
        const float raster[4]={0,0,PRISM_WIDTH,PRISM_HEIGHT};
        ep_draw_waiting(p,&layout,elapsed_ms,p->width,p->height,raster);
    }
    p->loader_elapsed_ms=elapsed_ms;
    p->transition_layout=layout;
    gl_error = glGetError();
    if (gl_error != GL_NO_ERROR ||
        !eglSwapBuffers(p->egl_display, p->egl_surface)) goto out;

    p->loader_frames++;
    if (!p->loader_first_logged) {
        p->loader_first_logged = 1;
        fprintf(stderr,
                "altscreen_render[loader]: PRISM waiting window 99 visible %dx%d @30fps\n",
                p->width, p->height);
    }
    ok = 0;

out:
    if (ok != 0) {
        p->loader_failures++;
        if (p->loader_failures <= 3)
            fprintf(stderr,
                    "altscreen_render[loader]: frame FAILED #%lu egl=0x%x gl=0x%x\n",
                    p->loader_failures, (unsigned)eglGetError(),
                    (unsigned)gl_error);
    }
    eglMakeCurrent(p->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);
    pthread_mutex_unlock(&p->gl_lock);
    return ok;
}

#define EP_LOADER_DEFAULT_MIN_MS 1000ULL

static uint64_t ep_loader_min_hold_ns(void) {
    const char *env = getenv("ALTSCREEN_LOADER_MIN_MS");
    if (env && *env) {
        long v = atol(env);
        if (v >= 0) return (uint64_t)v * 1000000ULL;
    }
    return EP_LOADER_DEFAULT_MIN_MS * 1000000ULL;
}

static void ep_arm_loader_hold(screen_egl_present_t *p) {
    uint64_t now = ep_monotonic_ns();
    uint64_t hold = ep_loader_min_hold_ns();
    if (p && now != 0 && hold != 0)
        p->loader_hold_until_ns = now + hold;
}

/* The waiting loader stops completely before the first video draw. Preserve
 * swap-interval pacing; only wait for unused frame time if an invisible QNX
 * window returns early. This wait is outside gl_lock and never applies to video. */
static void *ep_loader_thread_main(void *context) {
    screen_egl_present_t *p = (screen_egl_present_t *)context;
    uint64_t now = ep_monotonic_ns();
    uint64_t offset = PRISM_START_MS * 1000000ULL;
    uint64_t started = now > offset ? now - offset : 0;

    while (!ep_loader_should_stop(p)) {
        uint64_t now = ep_monotonic_ns();
        uint64_t elapsed_ms = (started != 0 && now >= started)
            ? (now - started) / 1000000ULL : 0;

        if (ep_loader_frame(p, elapsed_ms) == 1) break;
        uint64_t end = ep_monotonic_ns();
        uint64_t remaining = __sync_fetch_and_add(&p->loader_stream_pending, 0)
            ? alt_loader_decode_remaining_ns(now, end)
            : alt_frame_remaining_ns(now, end);
        if (remaining) {
            uint64_t sleep_end = end + remaining;
            while (!__sync_fetch_and_add(&p->loader_stop, 0)) {
                uint64_t cur = ep_monotonic_ns();
                if (!cur || cur >= sleep_end) break;
                uint64_t step = sleep_end - cur;
                if (step > 2000000ULL) step = 2000000ULL;
                struct timespec pause = {0, (long)step};
                nanosleep(&pause, NULL);
            }
        }
    }
    __sync_synchronize();
    p->loader_exited = 1;
    __sync_synchronize();
    return NULL;
}

int screen_egl_present_start_loader(screen_egl_present_t *p) {
    int result;
    if (!p || !p->gl_lock_initialized) return -1;
    pthread_mutex_lock(&p->gl_lock);
    if (p->loader_thread_started) {
        pthread_mutex_unlock(&p->gl_lock);
        return 0;
    }
    const char *disable_signature = getenv("DISABLE_SIGNATURE");
    p->loader_show_signature = !disable_signature || strcmp(disable_signature, "1") != 0;
    p->transition_pending=1;
    p->transition_active=0;
    p->transition_started_ns=0;
    p->transition_work_ns=p->transition_max_ns=0;
    p->transition_frames=0;
    p->loader_stop = 0;
    p->loader_exited = 0;
    p->loader_frames = 0;
    p->loader_failures = 0;
    p->loader_first_logged = 0;
    ep_arm_loader_hold(p);
    pthread_mutex_unlock(&p->gl_lock);
    /* Post one fully visible waiting frame synchronously. The next phone IDR
     * can now take over at any time without beating an unstarted loader thread
     * or exposing an old video buffer from the previous session. */
    if (ep_loader_frame(p, PRISM_START_MS) != 0) return -1;
    pthread_mutex_lock(&p->gl_lock);
    result = pthread_create(&p->loader_thread, NULL, ep_loader_thread_main, p);
    if (result == 0) p->loader_thread_started = 1;
    else p->loader_exited = 1;
    pthread_mutex_unlock(&p->gl_lock);
    if (result != 0)
        fprintf(stderr,
                "altscreen_render[loader]: thread create FAILED rc=%d\n",
                result);
    return result == 0 ? 0 : -1;
}

void screen_egl_present_set_stream_pending(screen_egl_present_t *p, int pending) {
    int was_pending;
    if (!p) return;
    was_pending=__sync_lock_test_and_set(&p->loader_stream_pending, pending ? 1 : 0);
    /* One deadline per incoming stream, including a persistent idle loader.
     * Source attachment calls this again: it must not prolong the UX hold. */
    if (pending && !was_pending && p->loader_thread_started)
        ep_arm_loader_hold(p);
}

long screen_egl_present_loader_hold_remaining_ms(screen_egl_present_t *p) {
    uint64_t now, until;
    if (!p || !p->loader_thread_started) return 0;
    until = p->loader_hold_until_ns;
    if (until == 0) return 0;
    now = ep_monotonic_ns();
    if (now == 0 || now >= until) return 0;
    return (long)((until - now + 999999ULL) / 1000000ULL);
}

void screen_egl_present_stop_loader(screen_egl_present_t *p) {
    pthread_t thread;
    int started;
    uint64_t deadline;
    if (!p || !p->gl_lock_initialized) return;
    if (!p->loader_thread_started && p->loader_stop) return;

    /* Do not take gl_lock to request stop: the loader deliberately holds that
     * lock across eglSwapBuffers(), and an Adreno/WFD wedge there would block
     * this caller forever before a timeout could even start. */
    started = p->loader_thread_started;
    __sync_lock_test_and_set(&p->loader_stop, 1);
    thread = p->loader_thread;
    if (!started) return;

    deadline = ep_monotonic_ns() + ALT_LOADER_STOP_WAIT_MS * 1000000ULL;
    while (!p->loader_exited) {
        uint64_t now = ep_monotonic_ns();
        struct timespec pause = { 0, 1L * 1000000L };
        if (now == 0 || now >= deadline) {
            fprintf(stderr,
                    "altscreen_render[loader]: stop TIMEOUT in EGL/Adreno handoff; exiting isolated renderer safely\n");
            /* The loader may still own EGL/native images. Never free storage
             * under it and never let OMX's FillDone callback remain wedged.
             * The external supervisor will restart this isolated service. */
            _exit(87);
        }
        nanosleep(&pause, NULL);
    }
    __sync_synchronize();
    /* The terminal flag makes this a collection-only join. */
    pthread_join(thread, NULL);
    pthread_mutex_lock(&p->gl_lock);
    p->loader_thread_started = 0;
    pthread_mutex_unlock(&p->gl_lock);
    fprintf(stderr,
            "altscreen_render[loader]: stopped for decoded-video takeover\n");
}

void *screen_egl_present_source_pointer(screen_egl_present_t *p,
                                        unsigned int index) {
    if (!p || index >= p->source_count) return NULL;
    return p->source_pointers[index];
}

unsigned int screen_egl_present_source_capacity(screen_egl_present_t *p,
                                                 unsigned int index) {
    if (!p || index >= p->source_count || !p->source_capacities) return 0;
    return p->source_capacities[index];
}

int screen_egl_present_frame(screen_egl_present_t *p,
                             unsigned int source_index,
                             unsigned int filled_len) {
    static const GLfloat positions[] = {
        -1.0f, -1.0f,  1.0f, -1.0f,
        -1.0f,  1.0f,  1.0f,  1.0f
    };
    /* Screen native buffers are top-left-origin; flip V for GLES coordinates.
     * Do not flip S: the first on-unit colour run proved that doing so mirrors
     * road labels horizontally on the physical cluster. */
    static const GLfloat texcoords[] = {
         0.0f, 1.0f,  1.0f, 1.0f,
         0.0f, 0.0f,  1.0f, 0.0f
    };
    GLenum gl_error = GL_NO_ERROR;
    const char *stage;
    int ok = -1;
    uint64_t entry_ns, swap_begin_ns, phase_us = 0;
    int trace;
    GLint draw_pos=0, draw_uv=1;

    if (!p || source_index >= p->source_count || filled_len == 0) return -1;

    if (p->frames % 300u == 0)
        p->timing_enabled = log_verbose_marker();
    trace = p->timing_enabled;
    /* Worker entry spacing includes queue starvation and previous presentation
     * time. It is not the phone receive rate or the OMX callback interval. */
    entry_ns = ep_monotonic_ns();
    if (entry_ns && p->pace_last_entry_ns && entry_ns > p->pace_last_entry_ns) {
        uint64_t d = entry_ns - p->pace_last_entry_ns;
        p->pace_arrival_sum_ns += d;
        if (d > p->pace_arrival_max_ns) p->pace_arrival_max_ns = d;
        p->pace_samples++;
    }
    if (entry_ns) p->pace_last_entry_ns = entry_ns;
    /* The join is the ownership barrier: after it returns no loader draw can
     * race this first decoded frame or any subsequent video swap. */
    if (trace)
        phase_us = alt_timing_now_us();
    screen_egl_present_stop_loader(p);
    /* Only the presenter worker polls the snapshot. Read it before taking gl_lock. */
    ep_poll_vehicle_card(p, entry_ns);
    if (trace) {
        uint64_t n = alt_timing_now_us();
        alt_timing_elapsed(&p->stages[0], phase_us, n);
        phase_us = n;
    }
    pthread_mutex_lock(&p->gl_lock);
    if (trace) {
        uint64_t n = alt_timing_now_us();
        alt_timing_elapsed(&p->stages[1], phase_us, n);
        phase_us = n;
    }
    stage = "eglMakeCurrent";
    if (!eglMakeCurrent(p->egl_display, p->egl_surface, p->egl_surface,
                        p->egl_context)) goto fail;
    if (trace) {
        uint64_t n = alt_timing_now_us();
        alt_timing_elapsed(&p->stages[2], phase_us, n);
        phase_us = n;
    }

    if (p->transition_pending) {
        p->transition_pending=0;
        if (p->transition_program) {
            prism_cache_rect(&p->transition_layout,p->art_rect);
            glBindFramebuffer(GL_FRAMEBUFFER,p->transition_fbo);
            ep_draw_waiting(p,&p->transition_layout,p->loader_elapsed_ms,
                            PRISM_CACHE_WIDTH,PRISM_CACHE_HEIGHT,p->art_rect);
            glBindFramebuffer(GL_FRAMEBUFFER,0);
            if (glGetError()==GL_NO_ERROR) {
                p->transition_active=1;
                p->transition_started_ns=ep_monotonic_ns();
                fprintf(stderr,"%s altscreen_render[loader]: Apple flight begin (700 ms, cached glass, native video)\n",log_stamp());
            }
        }
    }
    if (p->transition_active && ep_monotonic_ns()-p->transition_started_ns >= PRISM_TRANSITION_MS*1000000ULL) {
        p->transition_active=0;
        fprintf(stderr,"%s altscreen_render[loader]: Apple flight complete; direct video; frames=%u present_mean_us=%llu max_us=%llu\n",
                log_stamp(),p->transition_frames,
                (unsigned long long)(p->transition_frames?p->transition_work_ns/p->transition_frames/1000:0),
                (unsigned long long)(p->transition_max_ns/1000));
    }

    /* The EGLImage objects are created before OMX ever writes these buffers.
     * Adreno 320 updates luma through the persistent binding, but on this old
     * driver the UV plane/cache state can remain from image creation (solid
     * green output). Re-target the same image after FillBufferDone so both
     * planes are acquired for this frame. No allocation is created here. */
    stage = "refresh external image";
    (void)eglWaitNative(EGL_CORE_NATIVE_ENGINE);
    if (trace) {
        uint64_t n = alt_timing_now_us();
        alt_timing_elapsed(&p->stages[3], phase_us, n);
        phase_us = n;
    }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, p->textures[source_index]);
    p->image_target_texture(GL_TEXTURE_EXTERNAL_OES,
                            (GLeglImageOES)p->images[source_index]);
    gl_error = glGetError();
    if (gl_error != GL_NO_ERROR) goto fail;

    if (trace) {
        uint64_t n = alt_timing_now_us();
        alt_timing_elapsed(&p->stages[4], phase_us, n);
        phase_us = n;
    }
    stage = "draw external image";
    glViewport(0, 0, p->width, p->height);
    glDisable(GL_BLEND);
    draw_pos=p->attr_pos; draw_uv=p->attr_uv;
    if (p->transition_active) {
        float camera[4], mix[4];
        float progress=(float)(ep_monotonic_ns()-p->transition_started_ns)/(PRISM_TRANSITION_MS*1000000.0f);
        prism_transition_uniforms(&p->transition_layout,progress,camera,mix);
        glUseProgram(p->transition_program);
        glUniform4fv(p->transition_art_rect,1,p->art_rect);
        glUniform4fv(p->transition_camera,1,camera);
        glUniform4fv(p->transition_mix,1,mix);
        glUniform1i(p->transition_video,0);
        glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D,p->transition_art);
        glUniform1i(p->transition_art_sampler,1);
        glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D,p->logo_texture);
        glUniform1i(p->transition_material,2);
        glActiveTexture(GL_TEXTURE0);
        draw_pos=p->transition_pos; draw_uv=p->transition_uv;
    } else if (p->ds_program &&
               (p->src_width > p->width || p->src_height > p->height)) {
        glUseProgram(p->ds_program);
        glUniform1i(p->ds_uniform_tex, 0);
        glUniform2f(p->ds_uniform_dst_texel,
                    1.0f / (GLfloat)p->width, 1.0f / (GLfloat)p->height);
        draw_pos = p->ds_attr_pos;
        draw_uv = p->ds_attr_uv;
    } else {
        glUseProgram(p->program);
        glUniform1i(p->uniform_tex, 0);
    }
    glEnableVertexAttribArray((GLuint)draw_pos);
    glEnableVertexAttribArray((GLuint)draw_uv);
    glVertexAttribPointer((GLuint)draw_pos, 2, GL_FLOAT, GL_FALSE, 0,
                          positions);
    glVertexAttribPointer((GLuint)draw_uv, 2, GL_FLOAT, GL_FALSE, 0,
                          texcoords);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray((GLuint)draw_uv);
    glDisableVertexAttribArray((GLuint)draw_pos);
    if (!p->transition_active && entry_ns >= p->vehicle_card_retry_ns && p->vehicle_card.position) {
        gl_error = glGetError();
        if (gl_error != GL_NO_ERROR) goto fail;
        ep_draw_vehicle_card(p, texcoords, entry_ns);
    }
    if (trace) {
        uint64_t n = alt_timing_now_us();
        alt_timing_elapsed(&p->stages[5], phase_us, n);
        phase_us = n;
    }
    glFinish();
    if (trace) {
        uint64_t n = alt_timing_now_us();
        alt_timing_elapsed(&p->stages[6], phase_us, n);
        phase_us = n;
    }
    gl_error = glGetError();
    if (gl_error != GL_NO_ERROR) goto fail;

    stage = "eglSwapBuffers";
    swap_begin_ns = ep_monotonic_ns();
    if (!eglSwapBuffers(p->egl_display, p->egl_surface)) goto fail;
    if (trace) {
        uint64_t n = alt_timing_now_us();
        alt_timing_elapsed(&p->stages[7], phase_us, n);
        phase_us = n;
    }
    {
        uint64_t swap_end_ns = ep_monotonic_ns();
        if (swap_begin_ns && swap_end_ns > swap_begin_ns) {
            uint64_t d = swap_end_ns - swap_begin_ns;
            p->pace_swap_samples++;
            p->pace_swap_sum_ns += d;
            if (d > p->pace_swap_max_ns) p->pace_swap_max_ns = d;
        }
    }
    p->frames++;
    if (!p->first_success_logged) {
        p->first_success_logged = 1;
        fprintf(stderr,
                "altscreen_render[egl]: VISIBLE PATH OK: Qcom 32m -> EGLImage external sampler -> RGBA8888 swap (%dx%d -> %dx%d src=%u)\n",
                p->src_width, p->src_height, p->width, p->height, source_index);
    } else if ((p->frames % 600) == 0 && log_verbose_marker()) {
        unsigned long n = p->pace_samples, swaps = p->pace_swap_samples;
        fprintf(stderr,
                "altscreen_render[egl]: %lu GPU RGBA frames swapped; "
                "worker-entry avg=%lu.%02lu max=%lu.%02lu ms, swap avg=%lu.%02lu max=%lu.%02lu ms (interval=%d)\n",
                p->frames,
                n ? (unsigned long)(p->pace_arrival_sum_ns / n / 1000000ULL) : 0UL,
                n ? (unsigned long)(p->pace_arrival_sum_ns / n / 10000ULL % 100ULL) : 0UL,
                (unsigned long)(p->pace_arrival_max_ns / 1000000ULL),
                (unsigned long)(p->pace_arrival_max_ns / 10000ULL % 100ULL),
                swaps ? (unsigned long)(p->pace_swap_sum_ns / swaps / 1000000ULL) : 0UL,
                swaps ? (unsigned long)(p->pace_swap_sum_ns / swaps / 10000ULL % 100ULL) : 0UL,
                (unsigned long)(p->pace_swap_max_ns / 1000000ULL),
                (unsigned long)(p->pace_swap_max_ns / 10000ULL % 100ULL),
                EP_SWAP_INTERVAL);
        p->pace_arrival_sum_ns = 0;
        p->pace_arrival_max_ns = 0;
        p->pace_swap_sum_ns = 0;
        p->pace_swap_max_ns = 0;
        p->pace_samples = p->pace_swap_samples = 0;
    }
    ok = 0;
    goto out;

fail:
    p->failures++;
    if (p->failures <= 3 || (p->failures % 120) == 0) {
        fprintf(stderr,
                "altscreen_render[egl]: presentation FAILED #%lu stage='%s' egl=0x%x gl=0x%x src=%u\n",
                p->failures, stage, (unsigned)eglGetError(),
                (unsigned)gl_error, source_index);
    }
out:
    /* Release ownership for output recovery or the reconnect loader. Only the
     * presenter worker draws video; the OMX callback never binds EGL. */
    if (trace)
        phase_us = alt_timing_now_us();
    eglMakeCurrent(p->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);
    if (trace) {
        uint64_t n = alt_timing_now_us();
        alt_timing_elapsed(&p->stages[8], phase_us, n);
        alt_timing_elapsed(&p->stages[9], entry_ns / 1000u, n);
        if ((p->timing_startup_pending && ok == 0) || p->stages[9].samples >= 300u) {
            static const char *names[] = {
                "loader_handoff", "gl_lock",    "make_current", "native_wait", "image_refresh",
                "draw",           "gpu_finish", "swap",         "unbind",      "full_present"};
            unsigned i;
            for (i = 0; i < 10; ++i)
                alt_timing_report(stderr,
                                  p->timing_startup_pending ? "altscreen_render[egl startup]"
                                                            : "altscreen_render[egl steady]",
                                  names[i], &p->stages[i]);
        }
    }
    {
        uint64_t end_ns = ep_monotonic_ns();
        if (entry_ns && end_ns >= entry_ns) {
            if (p->transition_active) {
                uint64_t duration=end_ns-entry_ns;
                p->transition_work_ns+=duration;
                if (duration>p->transition_max_ns) p->transition_max_ns=duration;
                ++p->transition_frames;
            }
            uint64_t work = end_ns - entry_ns;
            p->pace_work_samples++;
            p->pace_work_sum_ns += work;
            if (work > p->pace_work_max_ns) p->pace_work_max_ns = work;
        }
        if (p->pace_work_samples == 600) {
            if (log_verbose_marker())
                fprintf(stderr, "altscreen_render[egl]: full present incl loader/lock/UV/GPU/swap/unbind avg=%llu us max=%llu us\n",
                        (unsigned long long)(p->pace_work_sum_ns / p->pace_work_samples / 1000ULL),
                        (unsigned long long)(p->pace_work_max_ns / 1000ULL));
            p->pace_work_sum_ns = p->pace_work_max_ns = p->pace_work_samples = 0;
        }
    }
    if (ok == 0)
        p->timing_startup_pending = 0;
    pthread_mutex_unlock(&p->gl_lock);
    return ok;
}

/* Presentation-worker only; teardown joins it before resetting this state. */
int screen_egl_present_transition_active(screen_egl_present_t *p) {
    return p && p->transition_active;
}

void screen_egl_present_reset_timing(screen_egl_present_t *p) {
    if (!p)
        return;
    pthread_mutex_lock(&p->gl_lock);
    memset(p->stages, 0, sizeof(p->stages));
    p->frames = 0;
    p->timing_startup_pending = 1;
    p->pace_last_entry_ns = 0;
    p->pace_arrival_sum_ns = p->pace_arrival_max_ns = 0;
    p->pace_samples = 0;
    p->pace_swap_samples = 0;
    p->pace_swap_sum_ns = p->pace_swap_max_ns = 0;
    p->pace_work_samples = 0;
    p->pace_work_sum_ns = p->pace_work_max_ns = 0;
    pthread_mutex_unlock(&p->gl_lock);
}

int screen_egl_present_recover_output(screen_egl_present_t *p) {
    EGLNativeWindowType native_window;
    EGLSurface new_surface = EGL_NO_SURFACE;
    int was_lost;
    int ok = -1;

    if (!p || !p->rgba_surface || p->egl_display == EGL_NO_DISPLAY ||
        p->egl_context == EGL_NO_CONTEXT) return -1;

    /* A worker that was already presenting finishes before this point.  The
     * source buffers are deliberately outside this recovery operation. */
    pthread_mutex_lock(&p->gl_lock);
    was_lost = cluster_surface_lost(p->rgba_surface);
    fprintf(stderr,
            "altscreen_render[egl]: output recovery begin (plane99 lost=%d, source buffers preserved)\n",
            was_lost);

    eglMakeCurrent(p->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);
    if (p->egl_surface != EGL_NO_SURFACE) {
        eglDestroySurface(p->egl_display, p->egl_surface);
        p->egl_surface = EGL_NO_SURFACE;
    }

    if (cluster_surface_recreate(p->rgba_surface) != 0) {
        fprintf(stderr,
                "altscreen_render[egl]: output recovery FAILED recreating managed plane99\n");
        goto out;
    }
    ep_set_native_swap_interval(p); /* before EGL snapshots the recreated window */
    native_window =
        (EGLNativeWindowType)cluster_surface_window(p->rgba_surface);
    new_surface = eglCreateWindowSurface(p->egl_display, p->egl_config,
                                          native_window, NULL);
    if (new_surface == EGL_NO_SURFACE) {
        fprintf(stderr,
                "altscreen_render[egl]: output recovery FAILED creating EGLSurface err=0x%x\n",
                (unsigned)eglGetError());
        goto out;
    }
    p->egl_surface = new_surface;
    if (!eglMakeCurrent(p->egl_display, p->egl_surface, p->egl_surface,
                        p->egl_context)) {
        fprintf(stderr,
                "altscreen_render[egl]: output recovery FAILED binding EGLSurface err=0x%x\n",
                (unsigned)eglGetError());
        eglDestroySurface(p->egl_display, p->egl_surface);
        p->egl_surface = EGL_NO_SURFACE;
        goto out;
    }
    if (!eglSwapInterval(p->egl_display, EP_SWAP_INTERVAL)) {
        fprintf(stderr, "altscreen_render[egl]: recovery swap interval rejected err=0x%x\n", (unsigned)eglGetError());
        eglMakeCurrent(p->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(p->egl_display, p->egl_surface);
        p->egl_surface = EGL_NO_SURFACE;
        goto out;
    }
    ep_set_native_swap_interval(p);
    p->first_success_logged = 0;
    fprintf(stderr,
            "altscreen_render[egl]: output surface recreated; OMX/EGLImage source ABI unchanged\n");
    ok = 0;

out:
    eglMakeCurrent(p->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);
    pthread_mutex_unlock(&p->gl_lock);
    return ok;
}

void screen_egl_present_destroy(screen_egl_present_t *p) {
    int hidden = 0;
    struct timespec release_wait;
    if (!p) return;
    screen_egl_present_stop_loader(p);
    if (p->gl_lock_initialized) pthread_mutex_lock(&p->gl_lock);
    if (p->egl_display != EGL_NO_DISPLAY &&
        p->egl_surface != EGL_NO_SURFACE &&
        p->egl_context != EGL_NO_CONTEXT) {
        eglMakeCurrent(p->egl_display, p->egl_surface, p->egl_surface,
                       p->egl_context);
    }
    /* Stop scanout and flush every external-image read before destroying the
     * 32m EGLImages.  Without this grace the MU1316 WFD driver reports twelve
     * DEFER DESTROY nativeImage entries with uUsageCnt=1 and the next EGL client
     * may crash during eglInitialize. */
    if (p->rgba_surface && cluster_surface_window(p->rgba_surface))
        screen_set_window_property_iv(cluster_surface_window(p->rgba_surface),
                                      SCREEN_PROPERTY_VISIBLE, &hidden);
    if (p->egl_context != EGL_NO_CONTEXT) glFinish();
    release_wait.tv_sec = 0;
    release_wait.tv_nsec = 50L * 1000L * 1000L; /* >=3 frames at 60 Hz */
    while (nanosleep(&release_wait, &release_wait) != 0 && errno == EINTR) {}
    ep_release_sources(p);
    if (p->transition_fbo) glDeleteFramebuffers(1,&p->transition_fbo);
    if (p->transition_art) glDeleteTextures(1,&p->transition_art);
    if (p->transition_program) glDeleteProgram(p->transition_program);
    if (p->logo_texture) glDeleteTextures(1, &p->logo_texture);
    if (p->sig_texture) glDeleteTextures(1, &p->sig_texture);
    if (p->vehicle_card_texture) glDeleteTextures(1, &p->vehicle_card_texture);
    if (p->vehicle_card_program) glDeleteProgram(p->vehicle_card_program);
    if (p->loader_program) glDeleteProgram(p->loader_program);
    if (p->ds_program) glDeleteProgram(p->ds_program);
    if (p->program) glDeleteProgram(p->program);
    if (p->egl_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(p->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT);
        if (p->egl_surface != EGL_NO_SURFACE)
            eglDestroySurface(p->egl_display, p->egl_surface);
        if (p->egl_context != EGL_NO_CONTEXT)
            eglDestroyContext(p->egl_display, p->egl_context);
        /* Do NOT eglTerminate on this old Qualcomm stack. EGLDisplay-wide
         * teardown collides with the HMI/maneuver clients even though they are
         * separate processes; process exit reclaims our remaining display ref. */
    }
    if (p->gl_lock_initialized) pthread_mutex_unlock(&p->gl_lock);

    if (p->rgba_surface) cluster_surface_destroy(p->rgba_surface);
    if (p->gl_lock_initialized) pthread_mutex_destroy(&p->gl_lock);
    free(p);
}
