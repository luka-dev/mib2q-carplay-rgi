#define PLATFORM_QNX 1
#include <assert.h>
#include <stdint.h>
#include "../maneuver_render/platform_qnx.c"
static unsigned creates, destroys, intervals, recreates, gl_finishes;
static int fail_interval, fail_bind, fail_detach, native_interval, lost, suppressed;
static EGLint egl_error = 0x300d;
static EGLSurface bound;
cluster_surface_t *cluster_surface_create(const cluster_surface_cfg *cfg)
{ (void)cfg; return (cluster_surface_t *)1; }
void cluster_surface_destroy(cluster_surface_t *s) { (void)s; }
screen_window_t cluster_surface_window(cluster_surface_t *s)
{ assert(s == (cluster_surface_t *)1); return (screen_window_t)2; }
int cluster_surface_recreate(cluster_surface_t *s)
{ assert(s == (cluster_surface_t *)1); ++recreates; if (suppressed) return -1; native_interval = 1; return 0; }
int cluster_surface_lost(cluster_surface_t *s)
{ assert(s == (cluster_surface_t *)1); return lost; }
EGLBoolean eglSwapBuffers(EGLDisplay d, EGLSurface s) { (void)d; (void)s; return 0; }
void glFinish(void) { ++gl_finishes; }
EGLBoolean eglDestroyContext(EGLDisplay d, EGLContext c) { (void)d; (void)c; return 1; }
int screen_set_window_property_iv(screen_window_t w, int property, const int *v)
{ (void)w; if (property == SCREEN_PROPERTY_SWAP_INTERVAL) { assert(*v == 2); native_interval = *v; } return 0; }
int screen_get_window_property_iv(screen_window_t w, int property, int *v)
{ (void)w; assert(property == SCREEN_PROPERTY_SWAP_INTERVAL); *v = native_interval; return 0; }
EGLSurface eglCreateWindowSurface(EGLDisplay d, EGLConfig c, EGLNativeWindowType w, const EGLint *a)
{ (void)d;(void)c;(void)w;(void)a; assert(native_interval == 2); ++creates; return (EGLSurface)(uintptr_t)(100 + creates); }
EGLBoolean eglMakeCurrent(EGLDisplay d, EGLSurface draw, EGLSurface read, EGLContext c)
{ (void)d; (void)read; (void)c; if (draw && fail_bind) return 0; if (!draw && fail_detach) return 0; bound = draw; return 1; }
EGLBoolean eglSwapInterval(EGLDisplay d, EGLint interval)
{ (void)d; assert(bound && interval == 2); ++intervals; return !fail_interval; }
EGLBoolean eglDestroySurface(EGLDisplay d, EGLSurface s)
{ (void)d; assert(s); ++destroys; return 1; }
EGLint eglGetError(void) { return egl_error; }
int main(void) {
    g_egl_display = (EGLDisplay)1; g_egl_config = (EGLConfig)2; g_egl_context = (EGLContext)3;
    assert(create_window_and_egl_surface() == 0 && intervals == 1);
    platform_recreate_window("test-loss");
    assert(recreates == 1 && creates == 2 && destroys == 1 && intervals == 2);
    fail_interval = 1; platform_recreate_window("test-interval-rejected");
    assert(g_egl_surface == EGL_NO_SURFACE && intervals == 3 && destroys == 3);
    fail_interval = 0; fail_bind = 1; platform_recreate_window("test-bind-failed");
    assert(g_egl_surface == EGL_NO_SURFACE && intervals == 3 && destroys == 4);
    fail_bind = 0; platform_recreate_window("test-retry");
    assert(g_egl_surface != EGL_NO_SURFACE && intervals == 4);

    /* The health check tells the caller when it needs a new frame. */
    g_window_expected = 1;
    assert(platform_surface_ready() && platform_check_and_recover_window() == 0);
    lost = 1;
    assert(platform_check_and_recover_window() == 1 && platform_surface_ready());
    suppressed = 1;
    assert(platform_check_and_recover_window() == 1 && !platform_surface_ready());
    lost = suppressed = 0;
    assert(platform_check_and_recover_window() == 1 && platform_surface_ready());

    /* A new window cannot repair a lost context: stop, do not loop on recreate. */
    unsigned before = recreates;
    egl_error = EGL_CONTEXT_LOST;
    assert(!platform_should_close() && platform_swap() == 0);
    assert(platform_should_close() && !platform_surface_ready());
    assert(recreates == before && platform_check_and_recover_window() == 0);
    /* Shutdown after context loss must skip glFinish(). */
    platform_shutdown();
    assert(gl_finishes == 0);

    /* Context loss reported on detach eglMakeCurrent must also stop recreate. */
    g_context_lost = 0; g_should_close = 0; g_window_expected = 1;
    g_egl_display = (EGLDisplay)1; g_egl_config = (EGLConfig)2; g_egl_context = (EGLContext)3;
    g_cs = (cluster_surface_t *)1;
    egl_error = 0x300d;
    assert(create_window_and_egl_surface() == 0);
    before = recreates;
    fail_detach = 1; egl_error = EGL_CONTEXT_LOST;
    platform_recreate_window("test-detach-loss");
    assert(platform_should_close() && !platform_surface_ready() && recreates == before);
    fail_detach = 0;
    platform_shutdown();
    assert(gl_finishes == 0);
    puts("maneuver_surface_test: interval reapplied on recreate, failed bind/interval cleanup and retry, repaint request, context loss PASS");
}
