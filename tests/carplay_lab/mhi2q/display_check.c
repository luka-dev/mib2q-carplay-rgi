/* Optional guest-side integration check for the factory Screen media plane. */
#include <screen/screen.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <stdio.h>
#include <unistd.h>

#define CHECK(call) do { if ((call) == -1) { perror(#call); return 1; } } while (0)

/* The offline runner reserves the last payload page for acknowledgements.
 * Keeping a frame posted until its screenshot arrives also works on slow hosts. */
static void wait_for_host(volatile unsigned char *step, unsigned char target)
{
    while (*step < target) usleep(20000);
}

int main(void)
{
    screen_context_t ctx;
    screen_display_t displays[2];
    screen_window_t win;
    screen_buffer_t buffers[2];
    int count, id, size[2] = {1024, 480}, rect[4] = {0, 0, 1024, 480};
    int format = SCREEN_FORMAT_RGBA8888, usage = SCREEN_USAGE_WRITE | SCREEN_USAGE_OVERLAY;
    int pipe = 6, visible = 1, z = 55, alpha = 255, transparency = SCREEN_TRANSPARENCY_NONE;
    int display;
    /* Packed RGBA bytes in the little-endian MU1316 buffer. */
    const uint32_t colors[4] = {0xff3162c1, 0xffd59443, 0xff452d98, 0xff26a95c};

    int fd = shm_open("/patch.tar", O_RDONLY, 0);
    if (fd < 0) { perror("shm_open /patch.tar"); return 1; }
    size_t slot = 16 * 1024 * 1024;
    void *page = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, slot - 4096);
    if (page == MAP_FAILED) { perror("mapping display check mailbox"); return 1; }
    close(fd);
    volatile unsigned char *step = page;
    wait_for_host(step, 1);
    CHECK(screen_create_context(&ctx, SCREEN_APPLICATION_CONTEXT));
    CHECK(screen_get_context_property_iv(ctx, SCREEN_PROPERTY_DISPLAY_COUNT, &count));
    if (count != 2) return 1;
    CHECK(screen_get_context_property_pv(ctx, SCREEN_PROPERTY_DISPLAYS, (void **)displays));
    for (display = 0; display < count; ++display) {
        CHECK(screen_get_display_property_iv(displays[display], SCREEN_PROPERTY_ID, &id));
        if (id == 4) break;
    }
    if (display == count) return 1;
    CHECK(screen_create_window(&win, ctx));
    CHECK(screen_set_window_property_cv(win, SCREEN_PROPERTY_CLASS, 5, "media"));
    CHECK(screen_set_window_property_pv(win, SCREEN_PROPERTY_DISPLAY, (void **)&displays[display]));
    CHECK(screen_set_window_property_iv(win, SCREEN_PROPERTY_FORMAT, &format));
    CHECK(screen_set_window_property_iv(win, SCREEN_PROPERTY_USAGE, &usage));
    CHECK(screen_set_window_property_iv(win, SCREEN_PROPERTY_PIPELINE, &pipe));
    CHECK(screen_set_window_property_iv(win, SCREEN_PROPERTY_BUFFER_SIZE, size));
    CHECK(screen_set_window_property_iv(win, SCREEN_PROPERTY_SIZE, size));
    CHECK(screen_set_window_property_iv(win, SCREEN_PROPERTY_ZORDER, &z));
    CHECK(screen_set_window_property_iv(win, SCREEN_PROPERTY_GLOBAL_ALPHA, &alpha));
    CHECK(screen_set_window_property_iv(win, SCREEN_PROPERTY_TRANSPARENCY, &transparency));
    CHECK(screen_set_window_property_iv(win, SCREEN_PROPERTY_VISIBLE, &visible));
    CHECK(screen_create_window_buffers(win, 2));
    for (int frame = 0; frame < 2; ++frame) {
        uint8_t *pixels;
        int stride;
        CHECK(screen_get_window_property_pv(win, SCREEN_PROPERTY_RENDER_BUFFERS, (void **)buffers));
        CHECK(screen_get_buffer_property_pv(buffers[0], SCREEN_PROPERTY_POINTER, (void **)&pixels));
        CHECK(screen_get_buffer_property_iv(buffers[0], SCREEN_PROPERTY_STRIDE, &stride));
        if (!pixels || stride < 4*size[0]) return 1;
        for (int y = 0; y < size[1]; ++y) {
            uint32_t *row = (uint32_t *)(pixels + y*stride);
            for (int x = 0; x < size[0]; ++x) {
                int quadrant = 2*(y >= size[1]/2) + (x >= size[0]/2);
                row[x] = colors[(quadrant + frame) % 4];
            }
        }
        CHECK(screen_post_window(win, buffers[0], 1, rect, 0));
        CHECK(screen_flush_context(ctx, 0));
        printf("MHI2Q_MEDIA_FRAME %d\n", frame);
        fflush(stdout);
        wait_for_host(step, frame + 2);
    }
    munmap(page, 4096);
    CHECK(screen_destroy_window(win));
    CHECK(screen_destroy_context(ctx));
    return 0;
}
