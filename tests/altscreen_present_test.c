/* Exercise the real waiting-loader -> direct-video ownership handoff.
 * GL/Screen hardware calls are replaced; no renderer state machine is mocked. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
static int test_clock_gettime(clockid_t clock_id, struct timespec *now);
static FILE *test_fopen(const char *path, const char *mode);
#define clock_gettime test_clock_gettime
#define fopen test_fopen
#include "../altscreen_render/screen_egl_present.c"
#undef clock_gettime
#undef fopen

static screen_egl_present_t presenter;
static volatile unsigned loader_posts, video_posts;
static unsigned active_program, draws, finishes, refreshes, framebuffer, cache_draws;
static int fail_post, fail_interval, native_interval;
static unsigned recovery_intervals, recovery_destroyed;
static uint64_t fake_now_ns, finish_delay_ns, swap_delay_ns;
static float first_loader_time = -1.0f;
static const char *card_snapshot;
static unsigned card_uploads, downsample_draws;
static int fail_card_upload;
static GLenum pending_gl_error;
static long long card_wall_ms = 10000;

static FILE *test_fopen(const char *path, const char *mode) {
    assert(strcmp(path, VEHICLE_CARD_PATH) == 0 && strcmp(mode, "r") == 0);
    assert(pthread_mutex_trylock(&presenter.gl_lock) == 0);
    pthread_mutex_unlock(&presenter.gl_lock);
    if (!card_snapshot) return NULL;
    FILE *file = tmpfile();
    assert(file && fputs(card_snapshot, file) >= 0);
    rewind(file);
    return file;
}

static int test_clock_gettime(clockid_t clock_id, struct timespec *now) {
    if (clock_id == CLOCK_REALTIME && card_snapshot) {
        *now = (struct timespec){card_wall_ms / 1000, (card_wall_ms % 1000) * 1000000};
        return 0;
    }
    if (!fake_now_ns || clock_id != CLOCK_MONOTONIC) return clock_gettime(clock_id, now);
    assert(clock_id == CLOCK_MONOTONIC);
    now->tv_sec = (time_t)(fake_now_ns / 1000000000ULL);
    now->tv_nsec = (long)(fake_now_ns % 1000000000ULL);
    return 0;
}

int cluster_surface_lost(cluster_surface_t *p) { (void)p; return 1; }
int cluster_surface_recreate(cluster_surface_t *p) { (void)p; native_interval = 1; return 0; }
screen_window_t cluster_surface_window(cluster_surface_t *p) { (void)p; return (screen_window_t)2; }
int screen_set_window_property_iv(screen_window_t w, int property, const int *v)
{ (void)w; assert(property == SCREEN_PROPERTY_SWAP_INTERVAL && *v == 2); native_interval = *v; return 0; }
int screen_get_window_property_iv(screen_window_t w, int property, int *v)
{ (void)w; assert(property == SCREEN_PROPERTY_SWAP_INTERVAL); *v = native_interval; return 0; }
EGLSurface eglCreateWindowSurface(EGLDisplay d, EGLConfig c, EGLNativeWindowType w, const EGLint *a)
{ (void)d;(void)c;(void)w;(void)a; assert(native_interval == 2); return (EGLSurface)3; }
EGLBoolean eglDestroySurface(EGLDisplay d, EGLSurface s)
{ (void)d;assert(s); ++recovery_destroyed; return 1; }
EGLBoolean eglSwapInterval(EGLDisplay d, EGLint interval)
{ (void)d; assert(interval == 2); ++recovery_intervals; return !fail_interval; }
EGLBoolean eglMakeCurrent(EGLDisplay d,EGLSurface a,EGLSurface b,EGLContext c)
{ (void)d;(void)a;(void)b;(void)c; return 1; }
EGLBoolean eglWaitNative(EGLint engine) { (void)engine; return 1; }
EGLint eglGetError(void) { return 0; }
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name) { (void)name; return NULL; }
EGLBoolean eglSwapBuffers(EGLDisplay d,EGLSurface s) {
    (void)d;(void)s;
    if (active_program == 11) __sync_add_and_fetch(&loader_posts, 1);
    else {
        assert((active_program == 22 || active_program == 33 || active_program == 44 || active_program == 66) && !presenter.loader_thread_started);
        assert(presenter.loader_exited && finishes >= video_posts + 1);
        if (fail_post) return 0;
        if (fake_now_ns) fake_now_ns += swap_delay_ns;
        __sync_add_and_fetch(&video_posts, 1);
    }
    return 1; /* hidden-window case: swap doesn't pace the loader */
}
GLenum glGetError(void) {
    GLenum error = pending_gl_error;
    pending_gl_error = GL_NO_ERROR;
    return error;
}
const unsigned char *glGetString(GLenum name) { (void)name; return (const unsigned char *)""; }
GLuint glCreateShader(GLenum type) { return type; }
void glShaderSource(GLuint shader, GLsizei count, const GLchar **strings, const GLint *lengths)
{ (void)shader; (void)count; (void)strings; (void)lengths; }
void glCompileShader(GLuint shader) { (void)shader; }
void glGetShaderiv(GLuint shader, GLenum pname, GLint *value) { (void)shader; (void)pname; *value = 1; }
void glGetShaderInfoLog(GLuint shader, GLsizei cap, GLsizei *used, GLchar *log)
{ (void)shader; (void)cap; (void)log; *used = 0; }
void glDeleteShader(GLuint shader) { (void)shader; }
GLuint glCreateProgram(void) { return 44; }
void glAttachShader(GLuint program, GLuint shader) { (void)program; (void)shader; }
void glLinkProgram(GLuint program) { (void)program; }
void glGetProgramiv(GLuint program, GLenum pname, GLint *value) { (void)program; (void)pname; *value = 1; }
void glGetProgramInfoLog(GLuint program, GLsizei cap, GLsizei *used, GLchar *log)
{ (void)program; (void)cap; (void)log; *used = 0; }
void glDeleteProgram(GLuint program) { (void)program; }
GLint glGetAttribLocation(GLuint program, const GLchar *name) { (void)program; return strcmp(name,"a_pos") != 0; }
GLint glGetUniformLocation(GLuint program, const GLchar *name) { (void)program; (void)name; return 2; }
void glGenTextures(GLsizei count, GLuint *textures) { assert(count == 1); *textures = 55; }
void glTexParameteri(GLenum target, GLenum pname, GLint value) { (void)target; (void)pname; (void)value; }
void glPixelStorei(GLenum pname, GLint value) { (void)pname; (void)value; }
void glTexImage2D(GLenum target, GLint level, GLint internal_format, GLsizei w, GLsizei h,
                  GLint border, GLenum format, GLenum type, const void *pixels) {
    (void)target; (void)level; (void)internal_format; (void)border; (void)format; (void)type;
    vehicle_card_layout_t layout = vehicle_card_layout(&presenter.vehicle_card);
    assert(w == layout.width && h == layout.height && pixels);
    const unsigned char *rgba = pixels;
    assert(rgba[3] == 0 && rgba[4 * (w / 2) + 3] == VEHICLE_CARD_ALPHA);
    ++card_uploads;
    if (fail_card_upload) pending_gl_error = 0x0505; /* GL_OUT_OF_MEMORY */
}
void glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h,
                     GLenum format, GLenum type, const void *pixels) {
    assert(x == 0 && y == 0);
    glTexImage2D(target, level, GL_RGBA, w, h, 0, format, type, pixels);
}
void glBindFramebuffer(GLenum target, GLuint id) { assert(target == GL_FRAMEBUFFER); framebuffer=id; }
void glUseProgram(GLuint p) { active_program = p; }
void glFinish(void) {
    ++finishes;
    if (fake_now_ns) fake_now_ns += finish_delay_ns;
}
void glViewport(GLint x,GLint y,GLsizei w,GLsizei h)
{ assert(x == 0 && y == 0 && ((w == 1440 && h == 542) || (w == PRISM_CACHE_WIDTH && h == PRISM_CACHE_HEIGHT))); }
void glDisable(GLenum c) { (void)c; }
void glEnable(GLenum c) { assert(c == GL_BLEND); }
void glBlendFunc(GLenum src, GLenum dst) { assert(src == GL_ONE && dst == GL_ONE_MINUS_SRC_ALPHA); }
void glUniform1i(GLint l,GLint v) { (void)l;(void)v; }
void glUniform1f(GLint l,GLfloat v) {
    if(active_program==11 && l==7 && first_loader_time<0.0f)first_loader_time=v;
}
void glUniform2f(GLint l,GLfloat x,GLfloat y) { (void)l;(void)x;(void)y; }
void glUniform4fv(GLint l,GLsizei count,const GLfloat *v)
{ (void)l;assert(count==1 && v); }
void glClearColor(GLfloat r,GLfloat g,GLfloat b,GLfloat a)
{ assert(r==0 && g==0 && b==0 && a==1); }
void glClear(GLbitfield mask)
{ assert(mask==GL_COLOR_BUFFER_BIT && active_program==11); }
void glActiveTexture(GLenum t) { (void)t; }
void glBindTexture(GLenum t,GLuint id) { (void)t;(void)id; }
void glEnableVertexAttribArray(GLuint i) { (void)i; }
void glDisableVertexAttribArray(GLuint i) { (void)i; }
void glVertexAttribPointer(GLuint i,GLint n,GLenum t,GLboolean b,GLsizei s,const void *p)
{ (void)i;(void)n;(void)t;(void)b;(void)s;assert(p); }
void glDrawArrays(GLenum mode,GLint first,GLsizei count)
{
    assert(first==0);
    if(active_program==11) assert(mode==GL_TRIANGLES && count==12);
    else assert(mode==GL_TRIANGLE_STRIP && count==4);
    if (framebuffer) ++cache_draws;
    if (active_program == 66) ++downsample_draws;
    ++draws;
}
static void refresh(GLenum target,GLeglImageOES image) {
    assert(target == GL_TEXTURE_EXTERNAL_OES && image == (void *)3); ++refreshes;
}
static void wait_for_loader(unsigned count) {
    for (int i = 0; i < 100 && loader_posts < count; ++i) {
        struct timespec pause = {0,10000000L}; nanosleep(&pause,NULL);
    }
    assert(loader_posts >= count);
}
int main(void) {
    GLuint texture = 77;
    EGLImageKHR image = (void *)3;
    unsigned stopped_posts, first_draws;
    alarm(5);
    memset(&presenter,0,sizeof(presenter));
    presenter.width=1440; presenter.height=542;
    presenter.program=22; presenter.loader_program=11;
    presenter.loader_u_itime=7;
    presenter.logo_texture=7; presenter.sig_texture=8;
    presenter.source_count=1; presenter.textures=&texture; presenter.images=&image;
    presenter.image_target_texture=refresh;
    pthread_mutex_init(&presenter.gl_lock,NULL); presenter.gl_lock_initialized=1;
    assert(unsetenv("DISABLE_SIGNATURE")==0);
    assert(screen_egl_present_start_loader(&presenter)==0);
    assert(presenter.loader_show_signature);
    assert(loader_posts>=1 && fabsf(first_loader_time-PRISM_START_MS/1000.0f)<0.001f);
    assert(screen_egl_present_start_loader(&presenter)==0); /* idempotent */
    wait_for_loader(2);
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    stopped_posts=loader_posts; first_draws=draws;
    for(int i=0;i<10;i++) assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(loader_posts==stopped_posts && video_posts==11);
    assert(draws==first_draws+10 && refreshes==11 && finishes==11);
    fail_post=1;
    assert(screen_egl_present_frame(&presenter,0,1024)<0);
    assert(loader_posts==stopped_posts && video_posts==11);
    fail_post=0;
    assert(setenv("DISABLE_SIGNATURE","0",1)==0);
    assert(screen_egl_present_start_loader(&presenter)==0);
    assert(presenter.loader_show_signature);
    wait_for_loader(stopped_posts+1);
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(!presenter.loader_thread_started && presenter.loader_exited);

    /* Flight uses one cached-art draw, then one external-video draw per tick.
     * Real time controls completion: it does not need another phone frame. */
    presenter.transition_program=33;
    presenter.transition_fbo=44;
    assert(setenv("DISABLE_SIGNATURE","1",1)==0);
    assert(screen_egl_present_start_loader(&presenter)==0);
    assert(!presenter.loader_show_signature);
    screen_egl_present_stop_loader(&presenter);
    fake_now_ns=1000000000ULL;
    unsigned cache_before=cache_draws, video_before=video_posts;
    for (int i=0;i<8;i++) {
        fake_now_ns=1000000000ULL+(uint64_t)i*100000000ULL;
        assert(screen_egl_present_frame(&presenter,0,1024)==0);
        assert(screen_egl_present_transition_active(&presenter)==(i<7));
        assert(cache_draws==cache_before+1);
        assert(active_program==(i<7?33u:22u));
    }
    assert(video_posts==video_before+8);
    for(int i=0;i<10;i++) assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(cache_draws==cache_before+1 && active_program==22);
    fake_now_ns=0;
    assert(setenv("DISABLE_SIGNATURE","",1)==0);
    assert(screen_egl_present_start_loader(&presenter)==0);
    assert(presenter.loader_show_signature);
    assert(!presenter.transition_active && presenter.transition_pending);
    screen_egl_present_stop_loader(&presenter);
    presenter.transition_program=0;

    /* The one-second minimum is armed once per stream. Repeated pending
     * notifications/source attachment cannot turn it into a sliding timer. */
    fake_now_ns=1000000000ULL;
    presenter.loader_thread_started=1; /* clock-only fixture, no live thread */
    presenter.loader_stream_pending=0;
    screen_egl_present_set_stream_pending(&presenter,1);
    assert(screen_egl_present_loader_hold_remaining_ms(&presenter)==1000);
    fake_now_ns=1750000000ULL;
    screen_egl_present_set_stream_pending(&presenter,1);
    assert(screen_egl_present_loader_hold_remaining_ms(&presenter)==250);
    fake_now_ns=2100000000ULL;
    screen_egl_present_set_stream_pending(&presenter,1);
    assert(screen_egl_present_loader_hold_remaining_ms(&presenter)==0);
    screen_egl_present_set_stream_pending(&presenter,0);
    screen_egl_present_set_stream_pending(&presenter,1);
    assert(screen_egl_present_loader_hold_remaining_ms(&presenter)==1000);
    presenter.loader_thread_started=0;
    presenter.loader_stream_pending=0;
    fake_now_ns=0;

    /* A cheap swap does not establish a cheap callback: OMX cannot reuse the
     * sampled source until glFinish has completed. Use a fake clock after the
     * real loader join to reproduce the timing blind spot deterministically,
     * without pretending to benchmark the QNX GPU on a host. */
    presenter.timing_enabled = 1;
    fake_now_ns = 1000000000ULL;
    finish_delay_ns = 50000000ULL;
    swap_delay_ns = 300000ULL;
    presenter.pace_last_entry_ns = presenter.pace_arrival_sum_ns = 0;
    presenter.pace_arrival_max_ns = presenter.pace_swap_sum_ns = 0;
    presenter.pace_swap_max_ns = presenter.pace_samples = presenter.pace_swap_samples = 0;
    presenter.pace_work_samples = presenter.pace_work_sum_ns = presenter.pace_work_max_ns = 0;
    for (int i = 0; i < 4; ++i) {
        uint64_t start = fake_now_ns;
        assert(screen_egl_present_frame(&presenter,0,1024)==0);
        assert(fake_now_ns - start == finish_delay_ns + swap_delay_ns);
    }
    assert(presenter.pace_work_samples == 4 && presenter.pace_work_sum_ns == 4 * 50300000ULL);
    assert(presenter.pace_work_max_ns == 50300000ULL && presenter.pace_swap_samples == 4);
    assert(presenter.pace_samples == 3);
    assert(presenter.pace_arrival_sum_ns == 3 * 50300000ULL);
    assert(presenter.pace_swap_sum_ns == 4 * 300000ULL);
    assert(presenter.pace_swap_max_ns == 300000ULL);
    assert(presenter.stages[6].samples == 4 && presenter.stages[6].max_us == 50000);
    assert(presenter.stages[7].samples == 4 && presenter.stages[7].max_us == 300);
    assert(presenter.stages[9].samples == 4 && presenter.stages[9].max_us == 50300);
    assert(presenter.stages[9].over_33ms == 4 && !presenter.stages[9].over_66ms);
    screen_egl_present_reset_timing(&presenter);
    assert(!presenter.stages[9].samples && presenter.timing_startup_pending);
    assert(!presenter.pace_work_samples && !presenter.pace_last_entry_ns);
    puts("altscreen_present_test: injected glFinish=50 ms, swap=0.3 ms -> full present=50.3 ms (~19.88 fps), not a hardware measurement");
    fake_now_ns = finish_delay_ns = swap_delay_ns = 0;
    presenter.rgba_surface = (cluster_surface_t *)1;
    presenter.egl_display = (EGLDisplay)2; presenter.egl_context = (EGLContext)3;
    presenter.egl_surface = (EGLSurface)4;
    assert(screen_egl_present_recover_output(&presenter) == 0 && recovery_intervals == 1);
    fail_interval = 1;
    assert(screen_egl_present_recover_output(&presenter) < 0);
    assert(presenter.egl_surface == EGL_NO_SURFACE && recovery_destroyed == 3);
    fail_interval = 0;
    assert(screen_egl_present_recover_output(&presenter) == 0 && recovery_intervals == 3);
    assert(presenter.images == &image && presenter.textures == &texture); /* no OMX source replacement */

    /* Auto-selection of 8-tap RGSS+CAS downsampler strictly when src > output (1440x542). */
    presenter.ds_program = 66;
    presenter.src_width = 1440; presenter.src_height = 542;
    assert(screen_egl_present_frame(&presenter, 0, 1024) == 0);
    assert(active_program == 22);
    presenter.src_width = 1024; presenter.src_height = 480;
    assert(screen_egl_present_frame(&presenter, 0, 1024) == 0);
    assert(active_program == 22);
    presenter.src_width = 1920; presenter.src_height = 720;
    assert(screen_egl_present_frame(&presenter, 0, 1024) == 0);
    assert(active_program == 66);
    presenter.src_width = 1792; presenter.src_height = 672;
    assert(screen_egl_present_frame(&presenter, 0, 1024) == 0);
    assert(active_program == 66);

    int view_mode = LOADER_VIEW_FULLSCREEN;
    presenter.loader_view_area_mode = &view_mode;
    card_snapshot = "4 10000 1 0 10 0 149 7 0 210\n";
    fake_now_ns = 2000000000ULL;
    presenter.vehicle_card_poll_ns = 0;
    first_draws = draws;
    unsigned downsample_before = downsample_draws;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(draws==first_draws+2 && downsample_draws==downsample_before+1 &&
           active_program==44 && card_uploads==1);
    presenter.src_width = presenter.width; presenter.src_height = presenter.height;
    assert(presenter.vehicle_card.fields[0]==CARD_LONG_CONSUMPTION && presenter.vehicle_card.fields[1]==CARD_RANGE);
    int initial_width = presenter.vehicle_card_texture_width;
    assert(initial_width < 160 && presenter.vehicle_card_texture_height==2*VEHICLE_CARD_PADDING+2*VEHICLE_CARD_ROW_H);
    /* Smallscreen view hides the card when small_screen=0, shows it when small_screen=1. */
    view_mode = LOADER_VIEW_SMALLSCREEN;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==22 && card_uploads==1);
    card_snapshot = "4 10000 1 1 10 0 149 7 0 210\n";
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==44 && card_uploads==1 && presenter.vehicle_card.small_screen==1);
    view_mode = LOADER_VIEW_FULLSCREEN;
    card_snapshot = "4 10000 3 0 10 0 149 7 0 210\n";
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(presenter.vehicle_card.position==3 && active_program==44 && card_uploads==1);
    /* Unit and decimal-separator changes trigger texture re-upload even with same values. */
    card_snapshot = "4 10000 3 2 10 1 149 7 1 210\n";
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==44 && card_uploads==2 && presenter.vehicle_card.decimal_comma==1 && presenter.vehicle_card.units[0]==1);
    card_snapshot = "4 10000 3 0 8 0 0 9 0 31\n";
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==44 && card_uploads==3);
    int fuel_width = presenter.vehicle_card_texture_width;
    assert(fuel_width < initial_width);
    assert(presenter.vehicle_card.fields[0]==CARD_SPEED && presenter.vehicle_card.fields[1]==CARD_FUEL);
    vehicle_card_layout_t stopped = vehicle_card_layout(&presenter.vehicle_card);
    assert(strcmp(stopped.rows[0].value, "0")==0);
    card_snapshot = "4 10000 3 0 8 0 -9999999 9 0 31\n";
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==44 && card_uploads==4);
    assert(presenter.vehicle_card_texture_height==2*VEHICLE_CARD_PADDING+2*VEHICLE_CARD_ROW_H);
    vehicle_card_layout_t one_missing = vehicle_card_layout(&presenter.vehicle_card);
    assert(one_missing.count==2 && strcmp(one_missing.rows[0].value, "--")==0);
    assert(strcmp(one_missing.rows[0].unit, "km/h")==0 && strcmp(one_missing.rows[1].value, "31")==0);
    assert(one_missing.rows[0].value_width > 0);
    card_snapshot = "4 10000 3 0 6 0 9999999 11 2 1254\n";
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==44 && card_uploads==5);
    assert(presenter.vehicle_card.fields[1]==CARD_SHORT_CONSUMPTION);
    vehicle_card_layout_t wide_consumption = vehicle_card_layout(&presenter.vehicle_card);
    assert(strcmp(wide_consumption.rows[1].value, "125.4")==0 && strcmp(wide_consumption.rows[1].unit, "mpg")==0);
    assert(presenter.vehicle_card_texture_height==2*VEHICLE_CARD_PADDING+2*VEHICLE_CARD_ROW_H);
    int long_width = presenter.vehicle_card_texture_width;
    assert(long_width > initial_width && long_width < 218);
    /* A /dev/shmem rewrite can be observed empty or with its final number
     * partially written. Neither read should hide or update a live card. */
    card_snapshot = "";
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==44 && card_uploads==5);
    card_snapshot = "4 10000 1 0 5 0 70 9 0 3";
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==44 && card_uploads==5 && presenter.vehicle_card.position==3);
    card_wall_ms = 13001;
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==22 && card_uploads==5);
    card_snapshot = "4 13001 1 0 11 0 8 9 1 -84\n";
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==44 && card_uploads==6 && presenter.vehicle_card.position==1 && presenter.vehicle_card.fields[0]==CARD_SHORT_CONSUMPTION);
    /* Former temperature and current-consumption fields are ignored even with data. */
    card_snapshot = "4 13001 1 0 2 0 25 12 3 8\n";
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==22 && card_uploads==6);
    card_snapshot = NULL;
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==22 && card_uploads==6);
    card_snapshot = "4 13001 1 0 11 2 1000 0 0 0\n";
    fake_now_ns += 250000000ULL;
    fail_card_upload = 1;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==22 && card_uploads==7);
    fail_card_upload = 0;
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==22 && card_uploads==7);
    fake_now_ns += 3000000000ULL;
    card_wall_ms = 16251;
    card_snapshot = "4 16251 1 0 11 2 1000 0 0 0\n";
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==44 && card_uploads==8);

    card_snapshot = "4 16251 1 0 1 0 -9999999 9 1 -9999999\n";
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==44 && presenter.vehicle_card.position==1);
    vehicle_card_layout_t both_missing = vehicle_card_layout(&presenter.vehicle_card);
    assert(both_missing.count==2 && strcmp(both_missing.rows[0].value, "--")==0);
    assert(strcmp(both_missing.rows[1].value, "--")==0 && both_missing.rows[1].fuel_icon);

    card_snapshot = "4 16251 1 0 0 0 -9999999 11 0 -9999999\n";
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==44 && presenter.vehicle_card_texture_height==2*VEHICLE_CARD_PADDING+VEHICLE_CARD_ROW_H);
    card_snapshot = NULL;
    fake_now_ns += 250000000ULL;
    assert(screen_egl_present_frame(&presenter,0,1024)==0);
    assert(active_program==22 && presenter.vehicle_card.position==0);
    for (int view = 0; view < 2; view++) {
        for (int style = 0; style < 2; style++) {
            const loader_layout_t *layout = carplay_loader_layout(view, style);
            float previous = layout->view_x;
            for (int position = 1; position <= 3; position++) {
                float x, y;
                for (int rows = 1; rows <= 2; rows++) {
                    int width = rows == 1 ? fuel_width : long_width;
                    int height = 2*VEHICLE_CARD_PADDING + rows*VEHICLE_CARD_ROW_H;
                    vehicle_card_origin(position, view, style, width, height, &x, &y);
                    assert(x > previous && x + width < layout->view_x + layout->view_w);
                    assert(y > layout->view_y && y + height == VEHICLE_CARD_BOTTOM);
                }
                previous = x;
            }
        }
    }
    pthread_mutex_destroy(&presenter.gl_lock);
    puts("altscreen_present_test: loader stops/joins, one-pass video, RGSS+CAS auto-select, no loader redraw, UV/lifetime barrier, reconnect PASS");
    return 0;
}
