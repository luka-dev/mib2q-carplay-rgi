#include "altscreen_present_fixture.h"

/* Texture rows and columns actually sampled, in stream pixels. */
static void show(int w, int h, float left, float top, float right, float bottom) {
    presenter.src_width = w; presenter.src_height = h;
    memset(video_uv, 0, sizeof(video_uv));
    assert(screen_egl_present_frame(&presenter, 0, 1024) == 0);
    assert(fabsf(video_uv[0] * w - left) < 0.01f && fabsf(video_uv[4] * w - left) < 0.01f);
    assert(fabsf(video_uv[2] * w - right) < 0.01f && fabsf(video_uv[6] * w - right) < 0.01f);
    assert(fabsf(video_uv[5] * h - top) < 0.01f && fabsf(video_uv[7] * h - top) < 0.01f);
    assert(fabsf(video_uv[1] * h - bottom) < 0.01f && fabsf(video_uv[3] * h - bottom) < 0.01f);
}
static void test_android_auto_viewport(void) {
    unsigned cached;
    presenter.attr_uv = presenter.ds_attr_uv = 5;
    /* CarPlay streams are all picture. */
    show(1440, 542, 0, 0, 1440, 542); assert(active_program == 22);
    show(1920, 720, 0, 0, 1920, 720); assert(active_program == 44);
    assert(fabsf(dst_texel[0] * 1440 - 1.0f) < 1e-5f && fabsf(dst_texel[1] * 542 - 1.0f) < 1e-5f);
    show(1792, 672, 0, 0, 1792, 672);
    /* Wired Android Auto: one stream pixel per screen pixel, no filter. */
    show(1920, 1080, 240, 269, 1680, 811); assert(active_program == 22);
    /* Wireless: enlarged. */
    show(1280, 720, 0, 120, 1280, 600); assert(active_program == 22);
    /* On a smaller plane the filter steps by output pixels inside the picture. */
    presenter.width = 960; presenter.height = 360;
    show(1920, 1080, 240, 270, 1680, 810); assert(active_program == 44);
    assert(fabsf(dst_texel[0] * 1920 - 1.5f) < 1e-4f && fabsf(dst_texel[1] * 1080 - 1.5f) < 1e-4f);
    presenter.width = 1440; presenter.height = 542;
    /* The Apple flight is not drawn over a cropped stream. */
    presenter.transition_program = 33; presenter.transition_fbo = 44;
    presenter.transition_pending = 1; cached = cache_draws;
    show(1920, 1080, 240, 269, 1680, 811);
    assert(!presenter.transition_active && !presenter.transition_pending && cache_draws == cached);
    presenter.transition_program = 0;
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
    assert(unsetenv("ALTSCREEN_LOADER_MODE")==0);
    assert(unsetenv("ALTSCREEN_LOADER_MIN_MS")==0);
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
    presenter.ds_program = 44;
    presenter.src_width = 1440; presenter.src_height = 542;
    assert(screen_egl_present_frame(&presenter, 0, 1024) == 0);
    assert(active_program == 22);
    presenter.src_width = 1024; presenter.src_height = 480;
    assert(screen_egl_present_frame(&presenter, 0, 1024) == 0);
    assert(active_program == 22);
    presenter.src_width = 1920; presenter.src_height = 720;
    assert(screen_egl_present_frame(&presenter, 0, 1024) == 0);
    assert(active_program == 44);
    presenter.src_width = 1792; presenter.src_height = 672;
    assert(screen_egl_present_frame(&presenter, 0, 1024) == 0);
    assert(active_program == 44);

    test_android_auto_viewport();

    pthread_mutex_destroy(&presenter.gl_lock);
    puts("altscreen_present_test: loader stops/joins, one-pass video, RGSS+CAS auto-select, no loader redraw, UV/lifetime barrier, reconnect PASS");
    return 0;
}
