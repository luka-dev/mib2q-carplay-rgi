/* Exercise the real waiting-loader -> direct-video ownership handoff.
 * GL/Screen hardware calls are replaced; no renderer state machine is mocked. */
#include <assert.h>
#include <stdint.h>
#include <time.h>
static int test_clock_gettime(clockid_t clock_id, struct timespec *now);
#define clock_gettime test_clock_gettime
#include "../altscreen_render/screen_egl_present.c"
#undef clock_gettime

static screen_egl_present_t presenter;
static _Atomic unsigned loader_posts, video_posts;
static unsigned active_program, draws, finishes, refreshes, framebuffer, cache_draws;
static int fail_loader_post, fail_post, fail_interval, native_interval;
static unsigned fail_video_swaps;
static float reveal;
static void (*on_post)(unsigned program, float mix);
static unsigned recovery_intervals, recovery_destroyed;
static _Atomic uint64_t fake_now_ns;
static uint64_t finish_delay_ns, swap_delay_ns;
static float first_loader_time = -1.0f;
static float video_uv[8], dst_texel[2];

static int test_clock_gettime(clockid_t clock_id, struct timespec *now) {
    uint64_t ns = fake_now_ns;
    if (!ns || clock_id != CLOCK_MONOTONIC) return clock_gettime(clock_id, now);
    now->tv_sec = (time_t)(ns / 1000000000ULL);
    now->tv_nsec = (long)(ns % 1000000000ULL);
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
EGLBoolean eglSwapBuffers(EGLDisplay d,EGLSurface s) {
    (void)d;(void)s;
    if (active_program == 11) {
        if (fail_loader_post) return 0;
        ++loader_posts;
    } else {
        assert((active_program == 22 || active_program == 33 || active_program == 44) && !presenter.loader_thread_started);
        assert(presenter.loader_exited && finishes >= video_posts + 1);
        if (fail_video_swaps) {
            --fail_video_swaps;
            return 0;
        }
        if (fail_post) return 0;
        if (fake_now_ns) fake_now_ns += swap_delay_ns;
        ++video_posts;
        if (on_post) on_post(active_program, reveal);
    }
    return 1; /* hidden-window case: swap doesn't pace the loader */
}
GLenum glGetError(void) { return GL_NO_ERROR; }
void glBindFramebuffer(GLenum target, GLuint id) { assert(target == GL_FRAMEBUFFER); framebuffer=id; }
void glUseProgram(GLuint p) { active_program = p; }
void glFinish(void) {
    ++finishes;
    if (fake_now_ns) fake_now_ns += finish_delay_ns;
}
void glViewport(GLint x,GLint y,GLsizei w,GLsizei h)
{ assert(x == 0 && y == 0 && ((w == presenter.width && h == presenter.height) || (w == PRISM_CACHE_WIDTH && h == PRISM_CACHE_HEIGHT))); }
void glDisable(GLenum c) { (void)c; }
void glUniform1i(GLint l,GLint v) { (void)l;(void)v; }
void glUniform1f(GLint l,GLfloat v) {
    if(active_program==11 && l==7 && first_loader_time<0.0f)first_loader_time=v;
}
void glUniform2f(GLint l,GLfloat x,GLfloat y) { (void)l; if (active_program == 44) { dst_texel[0]=x; dst_texel[1]=y; } }
void glUniform4fv(GLint l,GLsizei count,const GLfloat *v)
{
    assert(count==1 && v);
    if (active_program==33 && l==presenter.transition_mix) reveal=v[2];
}
void glClearColor(GLfloat r,GLfloat g,GLfloat b,GLfloat a)
{ assert(r==0 && g==0 && b==0 && a==1); }
void glClear(GLbitfield mask)
{ assert(mask==GL_COLOR_BUFFER_BIT && active_program==11); }
void glActiveTexture(GLenum t) { (void)t; }
void glBindTexture(GLenum t,GLuint id) { (void)t;(void)id; }
void glEnableVertexAttribArray(GLuint i) { (void)i; }
void glDisableVertexAttribArray(GLuint i) { (void)i; }
void glVertexAttribPointer(GLuint i,GLint n,GLenum t,GLboolean b,GLsizei s,const void *p)
{ (void)n;(void)t;(void)b;(void)s;assert(p); if (i == 5) memcpy(video_uv, p, sizeof(video_uv)); }
void glDrawArrays(GLenum mode,GLint first,GLsizei count)
{
    assert(first==0);
    if(active_program==11) assert(mode==GL_TRIANGLES && count==12);
    else assert(mode==GL_TRIANGLE_STRIP && count==4);
    if (framebuffer) ++cache_draws;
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
