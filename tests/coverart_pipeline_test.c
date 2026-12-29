/* Exercise the real decoder/publication path with synthetic JPEG and a
 * deterministic track and session changes during encoding and writing. */
#ifndef COVERART_DIR
#error Build this test with a temporary COVERART_DIR
#endif
#define ENABLE_LOGGING 0
#include <zlib.h>
#include <pthread.h>
#include <assert.h>
static int test_compress(Bytef *, uLongf *, const Bytef *, uLong, int);
#define compress2 test_compress
#include "../hook/coverart/coverart_hook.c"
#undef compress2
#include "../hook/framework/iap2_protocol.h"

static pthread_mutex_t pause_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_cond = PTHREAD_COND_INITIALIZER;
enum pause_point { PAUSE_NONE, PAUSE_ENCODE, PAUSE_WRITE };
static enum pause_point pause_at;
static int reached_pause, resume_decode;
static int notifications, interrupt_write, write_calls;
static uint8_t jpeg[4096];
static size_t jpeg_len;
static uint32_t decode_generation;
static uint64_t decode_transfer;
static char notified_artist[512], notified_title[512];
static uint64_t notified_crc;
static int notified_provisional;
static uint64_t fake_now_ms = 10000;
static uint64_t test_clock_ms(void) { return fake_now_ms; }
/* 48x48 single-channel JPEG (1211 bytes), the shape of the iOS artwork placeholder. */
static const uint8_t gray_jpeg[] = {
    0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01,
    0x00, 0x01, 0x00, 0x00, 0xff, 0xdb, 0x00, 0x43, 0x00, 0x14, 0x0e, 0x0f, 0x12, 0x0f, 0x0d, 0x14,
    0x12, 0x10, 0x12, 0x17, 0x15, 0x14, 0x18, 0x1e, 0x32, 0x21, 0x1e, 0x1c, 0x1c, 0x1e, 0x3d, 0x2c,
    0x2e, 0x24, 0x32, 0x49, 0x40, 0x4c, 0x4b, 0x47, 0x40, 0x46, 0x45, 0x50, 0x5a, 0x73, 0x62, 0x50,
    0x55, 0x6d, 0x56, 0x45, 0x46, 0x64, 0x88, 0x65, 0x6d, 0x77, 0x7b, 0x81, 0x82, 0x81, 0x4e, 0x60,
    0x8d, 0x97, 0x8c, 0x7d, 0x96, 0x73, 0x7e, 0x81, 0x7c, 0xff, 0xc0, 0x00, 0x0b, 0x08, 0x00, 0x30,
    0x00, 0x30, 0x01, 0x01, 0x11, 0x00, 0xff, 0xc4, 0x00, 0x1f, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04,
    0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0xff, 0xc4, 0x00, 0xb5, 0x10, 0x00, 0x02, 0x01, 0x03,
    0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7d, 0x01, 0x02, 0x03, 0x00,
    0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32,
    0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72,
    0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35,
    0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55,
    0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75,
    0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94,
    0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2,
    0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9,
    0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6,
    0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xff, 0xda,
    0x00, 0x08, 0x01, 0x01, 0x00, 0x00, 0x3f, 0x00, 0x48, 0xca, 0x48, 0x62, 0x49, 0x04, 0x2c, 0x1e,
    0x32, 0x8c, 0xd8, 0x04, 0x87, 0x24, 0x92, 0x37, 0x16, 0xcf, 0xae, 0x7a, 0x77, 0xf5, 0x14, 0xed,
    0x91, 0x9c, 0x06, 0x46, 0x4b, 0x56, 0x0e, 0x5c, 0x28, 0xc8, 0xc0, 0x0a, 0x0b, 0xf2, 0x32, 0xbc,
    0x11, 0xc8, 0xc9, 0x39, 0xe3, 0xae, 0x6a, 0x1b, 0x97, 0x88, 0x45, 0x20, 0x4f, 0x96, 0x1d, 0xc0,
    0x33, 0x1d, 0xbb, 0xdc, 0x64, 0x12, 0x43, 0x71, 0x92, 0x18, 0xa8, 0x23, 0x00, 0x91, 0x8e, 0xf9,
    0xc4, 0xe8, 0x63, 0x17, 0x4d, 0xb7, 0xca, 0x54, 0x55, 0x2c, 0x63, 0x20, 0x14, 0x8d, 0x40, 0xe4,
    0x0f, 0x9b, 0x1b, 0x8e, 0x08, 0xc8, 0xc0, 0xc6, 0x49, 0xe7, 0x20, 0x41, 0x33, 0x79, 0x72, 0xc4,
    0x8f, 0x12, 0xc2, 0xe9, 0xb8, 0xab, 0xa3, 0x00, 0xe8, 0x0f, 0x1c, 0x0e, 0x7b, 0xb0, 0x23, 0x9e,
    0x0f, 0xf1, 0x01, 0xc8, 0x9a, 0xe2, 0x49, 0x9e, 0xde, 0x54, 0x49, 0xf3, 0xfb, 0xb0, 0xaf, 0x96,
    0xdd, 0xb5, 0xc8, 0xe4, 0x0f, 0x95, 0xb3, 0xd7, 0xb6, 0x39, 0x1d, 0x46, 0x0d, 0x2c, 0xf6, 0x91,
    0xb5, 0xa1, 0x79, 0x98, 0xcc, 0x24, 0x2c, 0xc0, 0xb7, 0xde, 0x65, 0x6d, 0xbc, 0x1c, 0x0f, 0x94,
    0x83, 0xc7, 0x6c, 0xb0, 0x1f, 0x43, 0x5d, 0x66, 0x92, 0x13, 0x14, 0x37, 0x0c, 0xf0, 0x7c, 0xa4,
    0xc6, 0x11, 0x08, 0x20, 0xf2, 0x01, 0xe3, 0x18, 0xc7, 0x4e, 0xdf, 0x7b, 0xdf, 0x26, 0x79, 0x88,
    0xfb, 0x3c, 0xf8, 0x47, 0x12, 0xa2, 0x0c, 0x39, 0x2f, 0x9d, 0xfc, 0x8d, 0xd8, 0xc1, 0x39, 0x1c,
    0x0e, 0xdc, 0x9e, 0xc7, 0x18, 0x46, 0x8d, 0x2d, 0xd5, 0xe5, 0x8f, 0x2f, 0x3b, 0x13, 0xba, 0x50,
    0x83, 0x0c, 0x99, 0x6d, 0xdc, 0x60, 0x81, 0x82, 0x31, 0x96, 0xe3, 0x9c, 0x93, 0xda, 0x9c, 0x52,
    0xd5, 0x24, 0x01, 0x65, 0x11, 0x45, 0x11, 0xdd, 0xb0, 0xb1, 0x27, 0x03, 0x2c, 0x08, 0xda, 0x4f,
    0x4e, 0x0f, 0x1e, 0xd9, 0xce, 0x73, 0x51, 0x02, 0x22, 0x47, 0x92, 0x0c, 0x44, 0x21, 0x47, 0x31,
    0x97, 0x24, 0xab, 0x93, 0x9e, 0x11, 0x89, 0x60, 0xdd, 0x07, 0x03, 0x1f, 0x4f, 0x47, 0xc9, 0x72,
    0x16, 0x4b, 0x79, 0xd2, 0x32, 0xac, 0x73, 0xe6, 0x26, 0xc6, 0x03, 0x1d, 0x09, 0xeb, 0xf2, 0x9d,
    0xd8, 0x07, 0x9e, 0xc3, 0xae, 0x06, 0x62, 0x84, 0x46, 0x98, 0x92, 0x42, 0x9e, 0x63, 0xee, 0x54,
    0x7b, 0x81, 0xe6, 0x09, 0x14, 0x81, 0xb4, 0x67, 0x27, 0x69, 0xc7, 0x6e, 0x7a, 0x76, 0xcd, 0x5a,
    0x8d, 0x67, 0x92, 0x08, 0xda, 0x69, 0x63, 0x49, 0x64, 0x20, 0x23, 0x46, 0x59, 0x43, 0x95, 0xc1,
    0x1c, 0xe3, 0x24, 0xf2, 0x47, 0xbe, 0x00, 0xc1, 0xc5, 0x41, 0x69, 0x2a, 0x3c, 0x7f, 0x65, 0x33,
    0x47, 0x12, 0xef, 0x20, 0xe0, 0xf2, 0x8a, 0xbc, 0xe7, 0x03, 0x38, 0x1b, 0xdb, 0xbb, 0x0f, 0xa7,
    0x53, 0x52, 0x26, 0xf5, 0xbb, 0x57, 0x9b, 0x7c, 0x82, 0x4c, 0x32, 0x28, 0x04, 0x80, 0x78, 0x0d,
    0xb8, 0x01, 0x92, 0xc3, 0x68, 0xc7, 0x18, 0xf4, 0xdb, 0x81, 0x8a, 0xcd, 0x1c, 0x4c, 0x65, 0x60,
    0x70, 0xc8, 0x14, 0x6e, 0x49, 0x57, 0x62, 0x63, 0x0a, 0xb9, 0x3c, 0x12, 0x00, 0x39, 0xe3, 0xfd,
    0x90, 0x79, 0xcd, 0x4f, 0x24, 0x71, 0x34, 0x91, 0xc2, 0x92, 0xba, 0x95, 0x40, 0x20, 0x9b, 0x70,
    0x5c, 0x1c, 0x0e, 0x37, 0x80, 0x70, 0x4f, 0xcc, 0x7b, 0x67, 0x23, 0xa7, 0x78, 0x84, 0x71, 0xcb,
    0x2a, 0x91, 0x34, 0x66, 0xed, 0x19, 0x49, 0x95, 0xf0, 0x5b, 0xae, 0x72, 0x7d, 0x7a, 0x02, 0x08,
    0xec, 0x4f, 0xe0, 0xf9, 0x04, 0x52, 0xbe, 0x04, 0x50, 0x9f, 0x26, 0x42, 0x44, 0x88, 0x32, 0xa7,
    0xd0, 0x96, 0xc0, 0xc8, 0x19, 0x3f, 0x2f, 0xf1, 0x60, 0xfb, 0x02, 0xe9, 0xe3, 0x13, 0x65, 0x1d,
    0x43, 0xa2, 0xb3, 0x66, 0x46, 0x93, 0x69, 0x51, 0xc9, 0xf9, 0x86, 0x78, 0x1c, 0x81, 0xce, 0x0f,
    0x27, 0xa1, 0x6a, 0x53, 0x06, 0xf8, 0xde, 0x11, 0x34, 0xab, 0x16, 0x72, 0x0e, 0xf2, 0x5f, 0xcc,
    0x20, 0xe4, 0x11, 0xd8, 0x9c, 0xb7, 0x03, 0x25, 0x88, 0x3d, 0x32, 0x01, 0x3f, 0xb3, 0x0b, 0x4a,
    0xdf, 0x67, 0x59, 0x15, 0xc3, 0xb2, 0x23, 0x79, 0x80, 0xe1, 0x33, 0x82, 0x40, 0x6e, 0xad, 0x92,
    0x01, 0x1f, 0xd7, 0xab, 0xc8, 0x11, 0x1f, 0x2e, 0xdc, 0x94, 0x02, 0x41, 0xe7, 0x44, 0xb2, 0xed,
    0x0a, 0x38, 0xf9, 0xb2, 0x08, 0x3d, 0x09, 0x27, 0x39, 0xe5, 0x4f, 0xe3, 0x1d, 0xe4, 0x42, 0xe2,
    0x20, 0x6e, 0x23, 0x9d, 0x90, 0xa0, 0xf3, 0x25, 0x0e, 0xbc, 0x64, 0xe0, 0x6e, 0x1d, 0x57, 0x82,
    0xac, 0x14, 0x7e, 0x47, 0x92, 0x60, 0x68, 0xf2, 0xf1, 0xdb, 0xf9, 0x8f, 0x35, 0xbc, 0x9c, 0xc6,
    0x54, 0x6c, 0x1c, 0xa8, 0x55, 0x7e, 0x9d, 0x47, 0x03, 0x1d, 0x88, 0x39, 0xab, 0x52, 0x22, 0xcd,
    0x70, 0xd1, 0xc4, 0xd3, 0x44, 0xf3, 0x29, 0x0f, 0x82, 0x73, 0xd4, 0xb1, 0xe3, 0xa0, 0x3c, 0x81,
    0xd4, 0x7d, 0xe3, 0xc1, 0x39, 0x15, 0x5e, 0xf6, 0x59, 0x2e, 0x04, 0x66, 0x12, 0x57, 0x62, 0x65,
    0x82, 0x32, 0xb1, 0xea, 0x43, 0x30, 0xc9, 0x38, 0x00, 0x64, 0x76, 0xe7, 0x1d, 0x38, 0xa9, 0xd2,
    0x59, 0x9b, 0x23, 0x12, 0xb1, 0x42, 0x82, 0x39, 0x3c, 0xcc, 0x9d, 0xfb, 0x98, 0x7c, 0xc0, 0xe3,
    0x18, 0x27, 0xa6, 0x31, 0x95, 0x03, 0x9e, 0x2a, 0x24, 0x11, 0x14, 0x41, 0x3b, 0x24, 0x8f, 0xb3,
    0x72, 0xed, 0xf9, 0x58, 0x30, 0xda, 0x59, 0x5b, 0x07, 0x3d, 0x3d, 0x47, 0x73, 0xc0, 0x03, 0x05,
    0xae, 0xb1, 0x89, 0x05, 0xae, 0xc6, 0x0f, 0x18, 0xd8, 0xe0, 0x67, 0x64, 0x59, 0x24, 0x8c, 0x0c,
    0xee, 0xc9, 0xe0, 0xf1, 0xd4, 0x91, 0x8e, 0x4f, 0x2f, 0x89, 0xed, 0x6d, 0xf6, 0x5c, 0xc4, 0xc5,
    0xc9, 0xc1, 0xf2, 0xfe, 0x62, 0xce, 0x48, 0xcf, 0x19, 0x5c, 0x9c, 0x67, 0x00, 0xfa, 0x70, 0x48,
    0xe7, 0x32, 0x6c, 0x08, 0xef, 0x22, 0x19, 0x0c, 0x73, 0x47, 0x19, 0x12, 0xc8, 0x77, 0x0e, 0x3b,
    0xf1, 0xf7, 0xb1, 0xf2, 0x85, 0x05, 0x79, 0xe3, 0xb1, 0xe5, 0x05, 0xbc, 0x2f, 0x3b, 0xbb, 0x4f,
    0x32, 0x2e, 0xed, 0xbb, 0x9e, 0x12, 0xb9, 0xe4, 0x6d, 0xe7, 0x1b, 0x57, 0xe7, 0x07, 0x1d, 0x29,
    0xac, 0xca, 0x15, 0x1a, 0x39, 0x30, 0x44, 0x9b, 0x59, 0x59, 0x43, 0x23, 0x6e, 0xdd, 0x9d, 0xcc,
    0x08, 0x0c, 0x58, 0x63, 0xd4, 0x03, 0x81, 0xc5, 0x7f, 0xff, 0xd9
};
static int decode_result;

static size_t file_packet(uint8_t *out, uint8_t seq, uint8_t op,
                          const uint8_t *bytes, size_t len)
{
    size_t n = len + 12;
    memset(out, 0, n);
    out[0] = 0xff; out[1] = 0x5a; write_be16(out + 2, (uint16_t)n);
    out[4] = 0x40; out[5] = seq; out[7] = 2;
    out[8] = iap2_cksum_neg(out, 8);
    out[9] = 128; out[10] = op;
    memcpy(out + 11, bytes, len);
    out[n - 1] = iap2_cksum_neg(out + 9, n - 10);
    return n;
}

static int decode_size_only_transfer(void)
{
    uint8_t wire[8192], size[8], *image = NULL;
    size_t n, image_len;
    int result;
    write_be64(size, jpeg_len);
    n = file_packet(wire, 197, 4, size, sizeof(size));
    n += file_packet(wire + n, 198, 0x80, jpeg, jpeg_len / 2);
    n += file_packet(wire + n, 199, 0x40, jpeg + jpeg_len / 2, jpeg_len - jpeg_len / 2);
    /* Live iPhone format: 8-byte Setup, first/last data, no metadata type. */
    coverart_stream_feed(&g_recv_stream, wire, 13, &image, &image_len);
    assert(!image);
    coverart_stream_feed(&g_recv_stream, wire + 13, n - 13, &image, &image_len);
    assert(image && image_len == jpeg_len && !memcmp(image, jpeg, image_len));
    result = maybe_handle_image(image, image_len, recv_generation, g_recv_stream.last_image_transfer);
    free(image);
    return result;
}

static void pause_decoder(enum pause_point point)
{
    pthread_mutex_lock(&pause_mutex);
    if (pause_at == point) {
        reached_pause = 1;
        pthread_cond_signal(&pause_cond);
        while (!resume_decode) pthread_cond_wait(&pause_cond, &pause_mutex);
    }
    pthread_mutex_unlock(&pause_mutex);
}

static int test_compress(Bytef *out, uLongf *out_len, const Bytef *in, uLong len, int level)
{
    int result = compress2(out, out_len, in, len, level);
    pause_decoder(PAUSE_ENCODE);
    return result;
}

static ssize_t short_write(int fd, const void *data, size_t len)
{
    ++write_calls;
    if (interrupt_write) { interrupt_write = 0; errno = EINTR; return -1; }
    pause_decoder(PAUSE_WRITE);
    return write(fd, data, len > 17 ? 17 : len);
}
static void *decode_thread(void *unused)
{
    (void)unused;
    decode_result = maybe_handle_image(jpeg, jpeg_len, decode_generation, decode_transfer);
    return NULL;
}

int hook_process_is_dio_manager(void) { return 1; }
void bus_text_begin_with(bus_text_builder_t *b, const char *name, uint8_t *buf, uint32_t cap)
{ (void)b; (void)name; (void)buf; (void)cap; notified_provisional = 0; }
void bus_text_str(bus_text_builder_t *b, const char *key, const char *value)
{
    (void)b;
    if (!strcmp(key, "artist")) strcpy(notified_artist, value);
    if (!strcmp(key, "title")) strcpy(notified_title, value);
}
void bus_text_uint(bus_text_builder_t *b, const char *key, uint64_t value)
{
    (void)b;
    if (!strcmp(key, "crc")) notified_crc = value;
    if (!strcmp(key, "provisional")) notified_provisional = (int)value;
}
hook_result_t bus_send_text(uint16_t type, uint8_t flags, bus_text_builder_t *b)
{ (void)flags; (void)b; assert(type == EVT_COVERART); ++notifications; return HOOK_OK; }

static void announce_full(uint64_t item, const char *title, const char *artist,
                          const char *album, uint32_t duration, int has_duration,
                          int file, int explicit_empty_file) {
    uint8_t attrs[768], payload[800], id = (uint8_t)file;
    size_t n = 0;
    if (item) {
        uint8_t item_id[8];
        write_be64(item_id, item);
        n += iap2_build_tlv(attrs, sizeof(attrs), 0, item_id, sizeof(item_id));
    }
    if (title) n += iap2_build_tlv(attrs+n, sizeof(attrs)-n, 1, (const uint8_t *)title, strlen(title)+1);
    if (has_duration) {
        uint8_t dur[4];
        write_be32(dur, duration);
        n += iap2_build_tlv(attrs+n, sizeof(attrs)-n, 4, dur, sizeof(dur));
    }
    if (album) n += iap2_build_tlv(attrs+n, sizeof(attrs)-n, 6, (const uint8_t *)album, strlen(album)+1);
    if (artist) n += iap2_build_tlv(attrs+n, sizeof(attrs)-n, 12, (const uint8_t *)artist, strlen(artist)+1);
    if (file >= 0) n += iap2_build_tlv(attrs+n, sizeof(attrs)-n, 26, &id, 1);
    else if (explicit_empty_file) n += iap2_build_tlv(attrs+n, sizeof(attrs)-n, 26, NULL, 0);
    iap2_frame_t frame = { .msgid = IAP2_MSG_NOW_PLAYING_UPDATE, .payload = payload,
        .payload_len = iap2_build_tlv(payload, sizeof(payload), 0, attrs, n) };
    hook_context_t ctx = { .direction = MSG_DIR_INCOMING };
    assert(!coverart_now_playing(&ctx, &frame));
}

static void announce_item(uint64_t item, const char *title, const char *artist, int file) {
    announce_full(item, title, artist, NULL, 0, 0, file, 0);
}

static void announce(const char *title, const char *artist, int file) {
    announce_item(0, title, artist, file);
}

static void start_paused_decode(pthread_t *decoder, uint64_t transfer, enum pause_point point) {
    pause_at = point;
    reached_pause = resume_decode = 0;
    decode_generation = recv_generation;
    decode_transfer = transfer;
    assert(!pthread_create(decoder, NULL, decode_thread, NULL));
    pthread_mutex_lock(&pause_mutex);
    while (!reached_pause) pthread_cond_wait(&pause_cond, &pause_mutex);
    pthread_mutex_unlock(&pause_mutex);
}

static void finish_paused_decode(pthread_t decoder) {
    pthread_mutex_lock(&pause_mutex);
    resume_decode = 1;
    pthread_cond_signal(&pause_cond);
    pthread_mutex_unlock(&pause_mutex);
    assert(!pthread_join(decoder, NULL));
    pause_at = PAUSE_NONE;
}

static void send_image(uint8_t file, uint8_t op, const uint8_t *data, size_t len) {
    uint8_t packet[sizeof(jpeg) + 2];
    packet[0] = file;
    packet[1] = op;
    memcpy(packet + 2, data, len);
    coverart_wireless_file(packet, len + 2);
}

static void wait_for_artwork(int present) {
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        pthread_mutex_lock(&worker_mutex);
        int ready = present ? track.claimed : g_coverart.last_crc == 0;
        pthread_mutex_unlock(&worker_mutex);
        if (ready) return;
        usleep(5000);
    }
    assert(0 && "timed out waiting for artwork worker");
}

/* A retained claim is already set while its replacement is still decoding. */
static void wait_for_decode(void) {
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        pthread_mutex_lock(&worker_mutex);
        int ready = track.transfer && track.decoded_transfer == track.transfer;
        pthread_mutex_unlock(&worker_mutex);
        if (ready) return;
        usleep(5000);
    }
    assert(0 && "timed out waiting for artwork decode");
}

int main(void)
{
    FILE *f = fopen("tests/fixtures/coverart/exif-thumbnail.jpg", "rb");
    pthread_t decoder;
    uint8_t png[10000], *rgb;
    size_t png_len;
    int width, height, channels;
    assert(f); jpeg_len = fread(jpeg, 1, sizeof(jpeg), f); fclose(f);
    assert(jpeg_len > 500 && jpeg_len < sizeof(jpeg));
    runtime_initialized = 1;
    real_write = short_write;
    coverart_clock_ms_fn = test_clock_ms;
    announce("Initial", "Singer", 128);
    start_paused_decode(&decoder, begin_artwork_transfer(128), PAUSE_ENCODE);
    pending_data = malloc(8); pending_len = 8; pending_generation = decode_generation;
    coverart_reset_recv_stream();
    assert(!pending_data && !pending_len && worker_generation != decode_generation);
    finish_paused_decode(decoder);
    assert(!decode_result && !notifications && !write_calls);
    assert(access(COVERART_FILE, F_OK) != 0);

    /* File B starts early. B binds it; while encoding, C reuses the file ID. */
    announce("A", "Singer", 10);
    uint64_t transfer_b = begin_artwork_transfer(128);
    announce("B", NULL, 128);
    start_paused_decode(&decoder, transfer_b, PAUSE_ENCODE);
    announce("C", NULL, 128);
    finish_paused_decode(decoder);
    assert(!decode_result && !track.claimed && !notifications && !write_calls);

    /* NowPlaying must be able to retire the transfer during the PNG write. */
    announce("Pending artwork", "Singer", 128);
    start_paused_decode(&decoder, begin_artwork_transfer(128), PAUSE_WRITE);
    assert(pthread_mutex_trylock(&worker_mutex) == 0);
    pthread_mutex_unlock(&worker_mutex);
    announce("C", "Singer", 128);
    finish_paused_decode(decoder);
    assert(!decode_result && !track.claimed && !notifications && g_coverart.images_found == 0);
    assert(access(COVERART_FILE, F_OK) != 0);
    assert(access(COVERART_DIR "/coverart.part", F_OK) != 0);

    /* Session reset during the PNG write must also discard and remove the staging file. */
    start_paused_decode(&decoder, begin_artwork_transfer(128), PAUSE_WRITE);
    assert(pthread_mutex_trylock(&worker_mutex) == 0);
    pthread_mutex_unlock(&worker_mutex);
    coverart_reset_recv_stream();
    finish_paused_decode(decoder);
    assert(!decode_result && !track.claimed && !notifications && g_coverart.images_found == 0);
    assert(access(COVERART_FILE, F_OK) != 0);
    assert(access(COVERART_DIR "/coverart.part", F_OK) != 0);
    announce("C", "Singer", 128);
    write_calls = 0;

    interrupt_write = 1;
    assert(decode_size_only_transfer());
    assert(notifications == 1 && write_calls > 2 && g_coverart.images_found == 1);
    assert(!strcmp(notified_title, "C") && !strcmp(notified_artist, "Singer"));
    f = fopen(COVERART_FILE, "rb"); assert(f);
    png_len = fread(png, 1, sizeof(png), f); fclose(f);
    rgb = stbi_load_from_memory(png, (int)png_len, &width, &height, &channels, 3);
    assert(rgb && width == 256 && height == 256);
    assert(abs((int)rgb[0] - 120) <= 3 && abs((int)rgb[1] - 70) <= 3 && abs((int)rgb[2] - 20) <= 3);
    stbi_image_free(rgb);
    /* Another transfer on the announced ID refreshes C without new metadata.
     * Identical pixels reuse the existing image on disk. */
    uint64_t previous_transfer = track.transfer;
    uint64_t previous_crc = notified_crc;
    int held = notifications;
    send_image(128, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    assert(!early_data && track.claimed && track.transfer != previous_transfer);
    assert(notifications == held + 1 && notified_crc == previous_crc && g_coverart.images_found == 1);
    assert(!strcmp(notified_title, "C") && !strcmp(notified_artist, "Singer"));

    /* A file on a different ID can still arrive before its track metadata. */
    previous_transfer = track.transfer;
    held = notifications;
    send_image(127, 0xc0, jpeg, jpeg_len);
    assert(early_data && track.claimed && track.transfer == previous_transfer && notifications == held);
    announce("D", "Singer", 127);
    wait_for_artwork(1);
    assert(!strcmp(notified_title, "D") && !strcmp(notified_artist, "Singer"));
    assert(track.transfer != previous_transfer && g_coverart.images_found == 1);
    /* Live MU1316 regression: a new persistent ID or a re-announced artwork
     * file with unchanged track text must not blank the published cover. The
     * replacement swaps in when it has decoded. */
    held = notifications;
    announce_item(41, NULL, NULL, -1);
    announce_item(42, NULL, NULL, 129);
    assert(track.claimed && notifications == held && notified_crc);
    assert(!strcmp(track.title, "D") && !strcmp(track.artist, "Singer"));
    send_image(129, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    assert(track.claimed && notifications == held + 1 && notified_crc && !notified_provisional);
    announce_item(42, NULL, "", -1);
    assert(track.claimed && !notified_artist[0] && !strcmp(notified_title, "D"));
    assert(notifications == held + 2);

    /* Setup precedes two skips using its ID. Late data must not satisfy the
     * second announcement, even if the next JPEG has identical pixels. */
    uint8_t setup[8];
    write_be64(setup, jpeg_len);
    send_image(19, 4, setup, sizeof(setup));
    held = notifications;
    announce("First skip", "Singer", 19);
    /* A different title retires the image at once, with one explicit clear. */
    assert(!track.claimed && notifications == held + 1 && !notified_crc);
    announce("Second skip", NULL, 19);
    send_image(19, 0xc0, jpeg, jpeg_len);
    assert(!track.claimed && !early_data && !track.transfer);
    send_image(19, 0xc0, jpeg, jpeg_len);
    wait_for_artwork(1);
    assert(!strcmp(notified_title, "Second skip") && !strcmp(notified_artist, "Singer"));

    /* Cancel between Setup and data; a fresh transfer can satisfy the same
     * announcement without a second NowPlayingUpdate. */
    announce("Retry", NULL, 51);
    send_image(51, 4, setup, sizeof(setup));
    send_image(51, 2, setup, 0);
    assert(!track.transfer);
    send_image(51, 0xc0, jpeg, jpeg_len);
    wait_for_artwork(1);
    assert(!strcmp(notified_title, "Retry"));

    /* Keep the placeholder through a file-ID change. The real picture can
     * then replace it on the same ID without another metadata update. */
    announce("Gray", NULL, 60);
    assert(!track.claimed && !notified_crc);
    send_image(60, 0xc0, gray_jpeg, sizeof(gray_jpeg));
    wait_for_artwork(1);
    uint64_t placeholder_crc = notified_crc;
    assert(placeholder_crc && notified_provisional == 1 && !strcmp(notified_title, "Gray"));
    held = notifications;
    announce(NULL, NULL, 61);
    assert(track.claimed && notifications == held && notified_crc == placeholder_crc);
    send_image(61, 0xc0, gray_jpeg, sizeof(gray_jpeg));
    wait_for_decode();
    assert(track.claimed && notifications == held + 1 && notified_provisional);
    assert(notified_crc == placeholder_crc);
    held = notifications;
    send_image(61, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    assert(track.claimed && notifications == held + 1 && !notified_provisional);
    assert(notified_crc && notified_crc != placeholder_crc && !strcmp(notified_title, "Gray"));

    /* A clear for an unrelated file leaves the published picture in place. */
    int before_clear = notifications;
    previous_crc = notified_crc;
    uint8_t clear[12] = {9,4,0,0,0,0,0,0,0,0,0,2};
    coverart_wireless_file(clear, sizeof(clear));
    assert(track.claimed && notified_crc == previous_crc && notifications == before_clear);
    assert(access(COVERART_FILE, F_OK) == 0);

    /* A completed candidate expires if its announcement misses a whole item. */
    send_image(99, 0xc0, jpeg, jpeg_len);
    announce("Another", NULL, 100);
    announce("Too late", NULL, 99);
    assert(!track.claimed && !track.transfer && !early_data);
    before_clear = notifications;
    clear[0] = 99;
    coverart_wireless_file(clear, sizeof(clear));
    wait_for_artwork(0);
    assert(notifications == before_clear + 1 && !early_data);
    assert(access(COVERART_FILE,F_OK)!=0);

    /* Omitted artist on a new title retains the previous artist (matching stock
     * dio_manager onEvent_updateNowPlayingTrackInfo delta semantics); explicit
     * empty artist clears it. */
    announce("PrevTitle", "PrevArtist", 101);
    announce("OnlyTitle", NULL, 102);
    assert(!strcmp(track.title, "OnlyTitle") && !strcmp(track.artist, "PrevArtist"));
    announce("ClearedArtist", "", 102);
    assert(!strcmp(track.title, "ClearedArtist") && track.artist[0] == 0);

    /* Long CJK titles (>255 bytes) truncate cleanly on a UTF-8 codepoint boundary. */
    char cjk[300];
    for (int i = 0; i < 90; i++) { memcpy(cjk + i * 3, "\xe3\x81\x82", 3); }
    cjk[270] = 0;
    announce(cjk, NULL, 103);
    assert(strlen(track.title) == 255 && (unsigned char)track.title[252] == 0xe3);

    /* Provisional flag clears on 0-byte clear and on coverart_reset_recv_stream(). */
    announce("GrayClear", NULL, 104);
    send_image(104, 0xc0, gray_jpeg, sizeof(gray_jpeg));
    wait_for_artwork(1);
    assert(g_coverart.provisional == true);
    uint8_t clear_gray[12] = {104,4,0,0,0,0,0,0,0,0,0,2};
    coverart_wireless_file(clear_gray, sizeof(clear_gray));
    wait_for_artwork(0);
    assert(g_coverart.provisional == false);

    announce("GrayReset", NULL, 105);
    send_image(105, 0xc0, gray_jpeg, sizeof(gray_jpeg));
    wait_for_artwork(1);
    assert(g_coverart.provisional == true);
    coverart_reset_recv_stream();
    assert(g_coverart.provisional == false);

    /* Issue #145 regression 1: synchronized live lyrics mutate MediaItemTitle
     * mid-song without TLV 26 while artist/album/duration remain unchanged.
     * Both title-only and title+same-artist updates must preserve artist and
     * artwork and re-emit EVT_COVERART under the new lyric title. */
    fake_now_ms = 100000;
    announce_full(0, "LyricLine1", "Song · Artist", "UnknownAlbum", 250000, 1, -1, 0);
    fake_now_ms += 11;
    announce_full(0, NULL, NULL, NULL, 0, 0, 131, 0);
    send_image(131, 0xc0, jpeg, jpeg_len);
    wait_for_artwork(1);
    uint64_t lyric_crc = notified_crc;
    assert(lyric_crc && !strcmp(notified_title, "LyricLine1") && !strcmp(notified_artist, "Song · Artist"));

    /* Form 1: title-only lyric update (id=0/0 title=1 artist=0 file=-2) */
    fake_now_ms += 4400;
    held = notifications;
    announce_full(0, "LyricLine2", NULL, NULL, 0, 0, -1, 0);
    assert(track.claimed && notifications == held + 1 && notified_crc == lyric_crc);
    assert(!strcmp(notified_title, "LyricLine2") && !strcmp(notified_artist, "Song · Artist"));
    assert(!strcmp(track.artist, "Song · Artist") && !strcmp(track.album, "UnknownAlbum") && track.duration == 250000);

    /* Form 2: title + identical artist (Song #5 00:09:50.088) */
    fake_now_ms += 500;
    held = notifications;
    announce_full(0, "LyricLine3", "Song · Artist", NULL, 0, 0, -1, 0);
    assert(track.claimed && notifications == held + 1 && notified_crc == lyric_crc);
    assert(!strcmp(notified_title, "LyricLine3") && !strcmp(notified_artist, "Song · Artist"));

    /* Late duration fill-in (0 -> 220000 while buffering) on a lyric line keeps artwork. */
    announce_full(0, "BufferingStart", "BufArtist", NULL, 0, 1, 142, 0);
    send_image(142, 0xc0, jpeg, jpeg_len);
    wait_for_artwork(1);
    held = notifications;
    announce_full(0, "BufferingLyric", "BufArtist", NULL, 220000, 1, -1, 0);
    assert(track.claimed && notifications == held + 1 && notified_crc != 0);
    assert(!strcmp(notified_title, "BufferingLyric") && track.duration == 220000);

    /* Switching from a known-duration track to a live stream (duration 220000 -> 0) clears artwork. */
    held = notifications;
    announce_full(0, "LiveStream", "BufArtist", NULL, 0, 1, -1, 0);
    assert(!track.claimed && notifications == held + 1 && notified_crc == 0);

    /* Genuine new track without artwork: different duration -> clears artwork. */
    announce_full(0, "LyricLine3", "Song · Artist", "UnknownAlbum", 250000, 1, 143, 0);
    send_image(143, 0xc0, jpeg, jpeg_len);
    wait_for_artwork(1);
    fake_now_ms += 5000;
    held = notifications;
    announce_full(0, "NextSongNoArt", "Song · Artist", "UnknownAlbum", 180000, 1, -1, 0);
    assert(!track.claimed && notifications == held + 1 && notified_crc == 0);

    /* Re-establish artwork, then test different album -> clears artwork. */
    announce_full(0, "AlbumSong1", "SameArtist", "Album1", 200000, 1, 132, 0);
    send_image(132, 0xc0, jpeg, jpeg_len);
    wait_for_artwork(1);
    held = notifications;
    announce_full(0, "AlbumSong2", "SameArtist", "Album2", 200000, 1, -1, 0);
    assert(!track.claimed && notifications == held + 1 && notified_crc == 0);

    /* Explicit empty TLV 26 retires artwork even when title/artist are unchanged. */
    announce_full(0, "ExplicitClearSong", "ArtistE", NULL, 200000, 1, 133, 0);
    send_image(133, 0xc0, jpeg, jpeg_len);
    wait_for_artwork(1);
    held = notifications;
    announce_full(0, NULL, NULL, NULL, 0, 0, -1, 1);
    assert(!track.claimed && notifications == held + 1 && notified_crc == 0);

    /* Same PersistentID title update preserves artist and artwork; empty title
     * with the same PersistentID still clears stale track fields and artwork. */
    announce_full(77, "Track77", "Artist77", NULL, 200000, 1, 134, 0);
    send_image(134, 0xc0, jpeg, jpeg_len);
    wait_for_artwork(1);
    held = notifications;
    announce_full(77, "Track77 (Live)", NULL, NULL, 0, 0, -1, 0);
    assert(track.claimed && notifications == held + 1 && notified_crc != 0);
    assert(!strcmp(notified_title, "Track77 (Live)") && !strcmp(notified_artist, "Artist77"));
    held = notifications;
    announce_full(77, "", NULL, NULL, 0, 0, -1, 0);
    assert(!track.claimed && notifications == held + 1 && notified_crc == 0 && !track.artist[0]);

    /* Issue #145 regression 2: lyric update arriving MID-DECODE must not drop
     * the in-flight transfer; once decoded it publishes under the new lyric title. */
    coverart_reset_recv_stream();
    fake_now_ms += 5000;
    announce_full(0, "MidDecodeStart", "ArtistMid", NULL, 210000, 1, 135, 0);
    uint64_t mid_xfer = begin_artwork_transfer(135);
    start_paused_decode(&decoder, mid_xfer, PAUSE_ENCODE);
    announce_full(0, "MidDecodeLyric", NULL, NULL, 0, 0, -1, 0);
    assert(track.transfer == mid_xfer && !strcmp(track.artist, "ArtistMid"));
    held = notifications;
    finish_paused_decode(decoder);
    assert(decode_result && track.claimed && notifications == held + 1 && notified_crc != 0);
    assert(!strcmp(notified_title, "MidDecodeLyric") && !strcmp(notified_artist, "ArtistMid"));

    /* Issue #145 regression 3a: early standalone file=136 arrives & decodes
     * 546 ms BEFORE Song #7's metadata (00:10:27 log sequence). Song #7 must
     * adopt file=136 and publish immediately under Song #7's title/artist. */
    fake_now_ms += 10000;
    announce_full(0, NULL, NULL, NULL, 0, 0, 136, 0);
    send_image(136, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    fake_now_ms += 546;
    held = notifications;
    announce_full(0, "Song7Title", "Song7Artist", "UnknownAlbum", 245000, 1, -1, 0);
    assert(track.claimed && notifications == held + 1 && notified_crc != 0);
    assert(!strcmp(notified_title, "Song7Title") && !strcmp(notified_artist, "Song7Artist"));

    /* One-shot adoption: a second skip 300 ms later without file must NOT re-adopt. */
    fake_now_ms += 300;
    held = notifications;
    announce_full(0, "Song8NoArt", "Song8Artist", "UnknownAlbum", 190000, 1, -1, 0);
    assert(!track.claimed && notifications == held + 1 && notified_crc == 0);

    /* Issue #145 regression 3b: early standalone file=137 arrives while STILL
     * DECODING when Song #9's metadata arrives 50 ms later (after artwork-less
     * Song #8 played >= 2000 ms). Song #9 adopts the in-flight transfer. */
    g_coverart.last_crc = 0; /* force full PNG encode so start_paused_decode pauses */
    fake_now_ms += 5000;
    announce_full(0, NULL, NULL, NULL, 0, 0, 137, 0);
    uint64_t early_xfer = begin_artwork_transfer(137);
    start_paused_decode(&decoder, early_xfer, PAUSE_ENCODE);
    fake_now_ms += 50;
    announce_full(0, "Song9Title", "Song9Artist", NULL, 230000, 1, -1, 0);
    assert(track.transfer == early_xfer);
    held = notifications;
    finish_paused_decode(decoder);
    assert(decode_result && track.claimed && notifications == held + 1 && notified_crc != 0);
    assert(!strcmp(notified_title, "Song9Title") && !strcmp(notified_artist, "Song9Artist"));

    /* Issue #145 regression 3c: standalone file that arrived >2000 ms ago is
     * expired and must NOT be adopted by a later artwork-less track. */
    fake_now_ms += 10000;
    announce_full(0, NULL, NULL, NULL, 0, 0, 138, 0);
    send_image(138, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    fake_now_ms += 2500;
    held = notifications;
    announce_full(0, "ExpiredNoArt", "ExpiredArtist", NULL, 175000, 1, -1, 0);
    assert(!track.claimed && notifications == held + 1 && notified_crc == 0);

    /* Issue #145 regression 3d: initial artwork for Song A arriving 11 ms after
     * Song A's metadata must NOT be stolen by a fast skip 500 ms later to
     * artwork-less Song B. */
    fake_now_ms += 5000;
    announce_full(0, "FastA", "ArtistFastA", NULL, 200000, 1, -1, 0);
    fake_now_ms += 11;
    announce_full(0, NULL, NULL, NULL, 0, 0, 139, 0);
    send_image(139, 0xc0, jpeg, jpeg_len);
    wait_for_artwork(1);
    fake_now_ms += 500;
    held = notifications;
    announce_full(0, "FastBNoArt", "ArtistFastB", NULL, 180000, 1, -1, 0);
    assert(!track.claimed && notifications == held + 1 && notified_crc == 0);

    /* Explicit empty title right after standalone file must clear, not adopt. */
    announce_full(0, "BeforeStop", "ArtistStop", NULL, 200000, 1, 140, 0);
    send_image(140, 0xc0, jpeg, jpeg_len);
    wait_for_artwork(1);
    fake_now_ms += 5000;
    announce_full(0, NULL, NULL, NULL, 0, 0, 141, 0);
    send_image(141, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    fake_now_ms += 200;
    held = notifications;
    announce_full(0, "", NULL, NULL, 0, 0, -1, 0);
    assert(!track.claimed && notifications == held + 1 && notified_crc == 0);

    /* Same-artist/same-album track changes (Apple Music live log 2026-12-16):
     * iOS sends delta NowPlayingUpdate (id=1/0, title=1, artist=0, alb=0, dur=1,
     * file omitted). Keep artist/album and carry valid non-provisional artwork
     * across consecutive tracks, then cleanly swap if a delayed file arrives. */
    coverart_reset_recv_stream();
    fake_now_ms = 200000;
    announce_full(1001, "Track 1", "SameBand", "Real Album", 244000, 1, -1, 0);
    fake_now_ms += 20;
    announce_full(0, NULL, NULL, NULL, 0, 0, 160, 0);
    send_image(160, 0xc0, jpeg, jpeg_len);
    wait_for_artwork(1);
    uint64_t alb_crc1 = notified_crc;
    assert(alb_crc1 && !track.carried_cover);
    assert(!strcmp(notified_title, "Track 1") && !strcmp(notified_artist, "SameBand"));

    /* Track 2 & Track 3: omitted artist/album/TLV 26, no transfer sent -> keep cover. */
    fake_now_ms += 5000;
    held = notifications;
    announce_full(1002, "Track 2", NULL, NULL, 278000, 1, -1, 0);
    assert(track.claimed && track.carried_cover && notifications == held + 1 && notified_crc == alb_crc1);
    assert(!strcmp(notified_title, "Track 2") && !strcmp(notified_artist, "SameBand"));
    assert(!strcmp(track.album, "Real Album") && track.duration == 278000);

    fake_now_ms += 5000;
    held = notifications;
    announce_full(1003, "Track 3", NULL, NULL, 321000, 1, -1, 0);
    assert(track.claimed && track.carried_cover && notifications == held + 1 && notified_crc == alb_crc1);
    assert(!strcmp(notified_title, "Track 3") && !strcmp(notified_artist, "SameBand"));
    assert(!strcmp(track.album, "Real Album"));

    /* Unrelated 0-byte Setup while carrying same-album artwork (expected_file=-1)
     * must NOT wipe the carried cover. */
    {
        uint8_t unrelated_clear[12] = {77,4,0,0,0,0,0,0,0,0,0,2};
        coverart_wireless_file(unrelated_clear, sizeof(unrelated_clear));
        assert(track.claimed && track.carried_cover && notified_crc == alb_crc1);
    }

    /* Track 4: same-album delta followed 21 ms later by a new standalone file
     * (00:10:45 log sequence). Must publish under preserved artist, clear
     * carried_cover, and NOT arm file_only_ts_ms so a fast skip to another
     * artwork-less artist cannot steal Track 4's artwork. */
    uint8_t jpeg_alt[sizeof(jpeg)];
    memcpy(jpeg_alt, jpeg, jpeg_len);
    /* Insert an empty 4-byte COM marker (FF FE 00 02) before EOI so stb_image
     * decodes identical pixels with a distinct input CRC. */
    assert(jpeg_len >= 4 && jpeg_len + 4 <= sizeof(jpeg_alt));
    memcpy(jpeg_alt, jpeg, jpeg_len - 2);
    jpeg_alt[jpeg_len - 2] = 0xff; jpeg_alt[jpeg_len - 1] = 0xfe;
    jpeg_alt[jpeg_len + 0] = 0x00; jpeg_alt[jpeg_len + 1] = 0x02;
    jpeg_alt[jpeg_len + 2] = jpeg[jpeg_len - 2]; jpeg_alt[jpeg_len + 3] = jpeg[jpeg_len - 1];
    size_t jpeg_alt_len = jpeg_len + 4;

    fake_now_ms += 5000;
    held = notifications;
    announce_full(1004, "Track 4", NULL, NULL, 278000, 1, -1, 0);
    assert(track.claimed && track.carried_cover && notifications == held + 1);
    fake_now_ms += 21;
    announce_full(0, NULL, NULL, NULL, 0, 0, 163, 0);
    assert(track.file_only_ts_ms == 0);
    send_image(163, 0xc0, jpeg_alt, jpeg_alt_len);
    wait_for_decode();
    assert(track.claimed && !track.carried_cover && notified_crc != alb_crc1 && notified_crc != 0);
    assert(!strcmp(notified_title, "Track 4") && !strcmp(notified_artist, "SameBand"));

    fake_now_ms += 500;
    held = notifications;
    announce_full(1005, "OtherSong", "OtherBand", NULL, 190000, 1, -1, 0);
    assert(!track.claimed && notifications == held + 1 && notified_crc == 0);
    /* Changing artist without album TLV clears stale album from previous artist. */
    assert(track.album[0] == 0);

    /* Same-album delta with explicit artist/album equal also keeps cover;
     * "Unknown Album" placeholder, empty album, explicit empty TLV 26, and
     * live stream (duration -> 0) all clear it. */
    announce_full(2001, "T1", "BandB", "Second Album", 200000, 1, 164, 0);
    send_image(164, 0xc0, jpeg, jpeg_len);
    wait_for_artwork(1);
    held = notifications;
    announce_full(2002, "T2", "BandB", "Second Album", 180000, 1, -1, 0);
    assert(track.claimed && track.carried_cover && notifications == held + 1 && notified_crc != 0);
    assert(!strcmp(notified_title, "T2") && !strcmp(notified_artist, "BandB"));

    /* After playing >= 2000 ms on carried cover, an early standalone file IS adoptable. */
    fake_now_ms += 3000;
    announce_full(0, NULL, NULL, NULL, 0, 0, 165, 0);
    send_image(165, 0xc0, jpeg_alt, jpeg_alt_len);
    wait_for_decode();
    fake_now_ms += 200;
    held = notifications;
    announce_full(2003, "AdoptedOther", "BandC", "AlbumC", 210000, 1, -1, 0);
    assert(track.claimed && !track.carried_cover && notifications == held + 1);
    assert(!strcmp(notified_title, "AdoptedOther") && !strcmp(notified_artist, "BandC"));

    /* Live stream transition on same artist/album clears cover. */
    held = notifications;
    announce_full(2004, "LiveC", NULL, NULL, 0, 1, -1, 0);
    assert(!track.claimed && notifications == held + 1 && notified_crc == 0);

    /* Explicit "Unknown Album" placeholder clears cover. */
    announce_full(2005, "U1", "BandU", "Unknown Album", 200000, 1, 166, 0);
    send_image(166, 0xc0, jpeg, jpeg_len);
    wait_for_artwork(1);
    held = notifications;
    announce_full(2006, "U2", NULL, NULL, 180000, 1, -1, 0);
    assert(!track.claimed && notifications == held + 1 && notified_crc == 0);

    /* Same-album skip while initial cover is provisional does NOT carry placeholder. */
    announce_full(2007, "P1", "BandP", "RealP", 200000, 1, 167, 0);
    send_image(167, 0xc0, gray_jpeg, sizeof(gray_jpeg));
    wait_for_artwork(1);
    assert(g_coverart.provisional);
    held = notifications;
    announce_full(2008, "P2", NULL, NULL, 190000, 1, -1, 0);
    assert(!track.claimed && notifications == held + 1 && notified_crc == 0);

    /* Same-album skip while initial cover is still decoding preserves in-flight transfer. */
    coverart_reset_recv_stream();
    fake_now_ms += 5000;
    announce_full(2009, "D1", "BandD", "RealD", 200000, 1, 168, 0);
    uint64_t inflight_xfer = begin_artwork_transfer(168);
    start_paused_decode(&decoder, inflight_xfer, PAUSE_ENCODE);
    announce_full(2010, "D2", NULL, NULL, 215000, 1, -1, 0);
    assert(track.transfer == inflight_xfer && !strcmp(track.artist, "BandD") && !strcmp(track.album, "RealD"));
    held = notifications;
    finish_paused_decode(decoder);
    assert(decode_result && track.claimed && !track.carried_cover && notifications == held + 1 && notified_crc != 0);
    assert(!strcmp(notified_title, "D2") && !strcmp(notified_artist, "BandD"));

    /* Changing artist via ID+artist delta (without title/album TLV) also clears stale album. */
    announce_full(2011, NULL, "BandE", NULL, 0, 0, -1, 0);
    assert(!strcmp(track.artist, "BandE") && track.album[0] == 0);

    coverart_reset_recv_stream();

    /* Box-average downscaling: 4x4 alternating black/white rows -> 2x2 averages to ~128, not 0 or 255. */
    {
        uint8_t src4x4[4 * 4 * 3];
        for (int y = 0; y < 4; y++) {
            for (int x = 0; x < 4; x++) {
                uint8_t v = ((x + y) & 1) ? 255 : 0;
                uint8_t* p = src4x4 + (y * 4 + x) * 3;
                p[0] = v; p[1] = v; p[2] = v;
            }
        }
        uint8_t dst2x2[2 * 2 * 3];
        resize_rgb(src4x4, 4, 4, dst2x2, 2, 2, 1);
        for (int i = 0; i < 4 * 3; i++) {
            assert(dst2x2[i] >= 127 && dst2x2[i] <= 128);
        }
    }

    /* EXIF orientations 3 (180), 4 (flip-v), 6 (90 CW), 8 (90 CCW) on asymmetric 2x2 and 4x2 buffers. */
    {
        /* 2x2: TL=R(10,0,0), TR=G(0,20,0), BL=B(0,0,30), BR=W(40,40,40) */
        const uint8_t s2[2 * 2 * 3] = {
            10,0,0,   0,20,0,
            0,0,30,  40,40,40
        };
        uint8_t d2[2 * 2 * 3];
        /* Orient 3 (180): TL=BR, TR=BL, BL=TR, BR=TL */
        resize_rgb(s2, 2, 2, d2, 2, 2, 3);
        assert(d2[0]==40 && d2[3]==0 && d2[5]==30 && d2[7]==20 && d2[9]==10);
        /* Orient 4 (flip-v): TL=BL, TR=BR, BL=TL, BR=TR */
        resize_rgb(s2, 2, 2, d2, 2, 2, 4);
        assert(d2[2]==30 && d2[3]==40 && d2[6]==10 && d2[10]==20);
        /* Orient 6 (90 CW): TL=BL, TR=TL, BL=BR, BR=TR */
        resize_rgb(s2, 2, 2, d2, 2, 2, 6);
        assert(d2[2]==30 && d2[3]==10 && d2[6]==40 && d2[10]==20);
        /* Orient 8 (90 CCW): TL=TR, TR=BR, BL=TL, BR=BL */
        resize_rgb(s2, 2, 2, d2, 2, 2, 8);
        assert(d2[1]==20 && d2[3]==40 && d2[6]==10 && d2[11]==30);

        /* Non-square 4x2 rotated 90 CW (orient 6) in 4x4 contain -> 2x4 centered at x0=1..2 */
        uint8_t s4x2[4 * 2 * 3];
        memset(s4x2, 200, sizeof(s4x2));
        uint8_t c4x4[4 * 4 * 3];
        resize_rgb_contain(s4x2, 4, 2, c4x4, 4, 4, 6);
        assert(c4x4[(0 * 4 + 0) * 3] == 0);   /* left letterbox bar */
        assert(c4x4[(0 * 4 + 1) * 3] == 200); /* rotated content */
        assert(c4x4[(3 * 4 + 2) * 3] == 200);
        assert(c4x4[(3 * 4 + 3) * 3] == 0);   /* right letterbox bar */
    }

    /* Late album correction on a carried same-album cover must retire it. */
    fake_now_ms += 5000;
    announce_full(2001, "CarryA", "ArtistC", "AlbumA", 200000, 1, 140, 0);
    send_image(140, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    assert(track.claimed && !track.carried_cover);
    fake_now_ms += 5000;
    announce_full(2002, "CarryB", NULL, NULL, 210000, 1, -1, 0);
    assert(track.claimed && track.carried_cover);
    announce_full(2002, NULL, NULL, "AlbumB", 0, 0, -1, 0);
    assert(!track.claimed && !track.carried_cover && notified_crc == 0);

    /* Reused already-decoded file ID in a standalone announcement before the
     * next track's metadata must still arm the adoption window. */
    fake_now_ms += 10000;
    announce_full(2003, "Reuse1", "ArtistR", "AlbumR", 200000, 1, 141, 0);
    send_image(141, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    assert(track.claimed && track.expected_file == 141);
    fake_now_ms += 10000;
    announce_full(0, NULL, NULL, NULL, 0, 0, 141, 0);
    assert(track.file_only_ts_ms == fake_now_ms);
    send_image(141, 0xc0, jpeg_alt, jpeg_len + 4);
    wait_for_decode();
    fake_now_ms += 400;
    held = notifications;
    announce_full(0, "Reuse2", "ArtistR2", "AlbumR2", 220000, 1, -1, 0);
    assert(track.claimed && notifications == held + 1 && notified_crc != 0);
    assert(!strcmp(notified_title, "Reuse2") && !strcmp(notified_artist, "ArtistR2"));

    /* Re-announcing a reused file ID WITHOUT a replacement transfer must NOT
     * republish the previous track's image under a new artist/title/album. */
    fake_now_ms += 10000;
    announce_full(0, NULL, NULL, NULL, 0, 0, 141, 0);
    fake_now_ms += 400;
    announce_full(0, "Reuse3NoArt", "ArtistR3", "AlbumR3", 180000, 1, -1, 0);
    assert(!track.claimed);

    /* Late artist correction on a carried same-album cover must also retire it. */
    fake_now_ms += 10000;
    announce_full(2004, "ArtA", "ArtistX", "SharedAlbum", 200000, 1, 142, 0);
    send_image(142, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    assert(track.claimed && !track.carried_cover);
    fake_now_ms += 5000;
    announce_full(2005, "ArtB", NULL, NULL, 210000, 1, -1, 0);
    assert(track.claimed && track.carried_cover);
    announce_full(2005, NULL, "ArtistY", NULL, 0, 0, -1, 0);
    assert(!track.claimed && !track.carried_cover && notified_crc == 0);

    /* #222: NetEase / QQ Music live-lyric mode moves Title -> Artist and Artist -> Album
     * mid-song without item ID, duration, or TLV 26. Cover must stay claimed across the
     * shift, subsequent lyric ticks, symmetric header restore, and in-flight transfers,
     * while a real track change (unrelated artist) still clears it. */
    coverart_reset_recv_stream();
    fake_now_ms += 10000;
    announce_full(0, "MySongTitle", "MySinger", "MyAlbum", 209000, 1, -1, 0);
    announce_full(0, NULL, NULL, NULL, 0, 0, 184, 0);
    send_image(184, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    assert(track.claimed && notified_crc != 0);
    uint64_t song_crc = notified_crc;

    /* 1) Title -> Artist shift on first lyric line preserves artwork and relabels owner. */
    fake_now_ms += 500;
    held = notifications;
    announce_full(0, "First lyric line here", "MySongTitle", "MySinger", 0, 0, -1, 0);
    assert(track.claimed && notified_crc == song_crc && notifications == held + 1);
    assert(!strcmp(notified_title, "First lyric line here") && !strcmp(notified_artist, "MySongTitle"));

    /* 2) Subsequent lyric lines with stable shifted artist/album keep artwork. */
    fake_now_ms += 3000;
    held = notifications;
    announce_full(0, "Second lyric line here", "MySongTitle", "MySinger", 0, 0, -1, 0);
    assert(track.claimed && notified_crc == song_crc && notifications == held + 1);
    assert(!strcmp(notified_title, "Second lyric line here") && !strcmp(notified_artist, "MySongTitle"));

    /* 3) Symmetric return from live-lyric mode back to original header keeps artwork. */
    fake_now_ms += 3000;
    held = notifications;
    announce_full(0, "MySongTitle", "MySinger", "MyAlbum", 0, 0, -1, 0);
    assert(track.claimed && !track.lyric_shifted && notified_crc == song_crc && notifications == held + 1);
    assert(!strcmp(notified_title, "MySongTitle") && !strcmp(notified_artist, "MySinger"));
    assert(!strcmp(track.album, "MyAlbum"));

    /* 3b) Shift with exact "Artist - Album" format, split artist-first restore on carried cover,
     * and full restore recovers all three original fields and clears lyric_shifted. */
    fake_now_ms += 1000;
    held = notifications;
    announce_full(0, "Lyric with dash album", "MySongTitle", "MySinger - MyAlbum", 0, 0, -1, 0);
    assert(track.claimed && track.lyric_shifted && notified_crc == song_crc && notifications == held + 1);
    fake_now_ms += 1000;
    held = notifications;
    announce_full(0, NULL, "MySinger", NULL, 0, 0, -1, 0);
    assert(track.claimed && track.lyric_shifted && notified_crc == song_crc);
    fake_now_ms += 1000;
    held = notifications;
    announce_full(0, "MySongTitle", NULL, "MyAlbum", 0, 0, -1, 0);
    assert(track.claimed && !track.lyric_shifted && notified_crc == song_crc && notifications == held + 1);
    assert(!strcmp(track.artist, "MySinger") && !strcmp(track.album, "MyAlbum"));

    /* 3b2) Split artist-first restore on a CARRIED cover preserves carried artwork. */
    coverart_reset_recv_stream();
    fake_now_ms += 10000;
    announce_full(2150, "CarrySong1", "CarrySinger", "CarryAlbum", 200000, 1, 190, 0);
    send_image(190, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    assert(track.claimed && !track.carried_cover);
    fake_now_ms += 5000;
    announce_full(2151, "CarrySong2", NULL, NULL, 210000, 1, -1, 0);
    assert(track.claimed && track.carried_cover);
    uint64_t carried_crc = notified_crc;
    announce_full(0, "line", "CarrySong2", "CarrySinger", 0, 0, -1, 0);
    assert(track.claimed && track.carried_cover && track.lyric_shifted && notified_crc == carried_crc);
    announce_full(0, NULL, "CarrySinger", NULL, 0, 0, -1, 0);
    assert(track.claimed && track.carried_cover && track.lyric_shifted && notified_crc == carried_crc);
    announce_full(0, "CarrySong2", NULL, "CarryAlbum", 0, 0, -1, 0);
    assert(track.claimed && track.carried_cover && !track.lyric_shifted && notified_crc == carried_crc);

    /* 3b3) Album-only conflict during shift retires shift so later title cannot resurrect old album;
     * explicit empty TLV 26 also retires saved shift state. */
    coverart_reset_recv_stream();
    fake_now_ms += 10000;
    announce_full(0, "ConfSong", "ConfSinger", "ConfAlbum", 200000, 1, 191, 0);
    send_image(191, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    assert(track.claimed);
    announce_full(0, "line", "ConfSong", "ConfSinger", 0, 0, -1, 0);
    assert(track.claimed && track.lyric_shifted);
    announce_full(0, NULL, NULL, "AnotherAlbum", 0, 0, -1, 0);
    assert(!track.lyric_shifted);
    announce_full(0, "ConfSong", NULL, NULL, 0, 0, -1, 0);
    assert(!strcmp(track.album, "AnotherAlbum"));

    coverart_reset_recv_stream();
    fake_now_ms += 10000;
    announce_full(0, "ClrSong", "ClrSinger", "ClrAlbum", 200000, 1, 192, 0);
    send_image(192, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    announce_full(0, "line", "ClrSong", "ClrSinger", 0, 0, -1, 0);
    assert(track.lyric_shifted);
    announce_full(0, NULL, NULL, NULL, 0, 0, -1, 1); /* explicit empty TLV 26 */
    assert(!track.claimed && !track.lyric_shifted);

    /* 3c) First lyric matching old title (Title == old Title, Artist == old Title, Album == old Artist). */
    coverart_reset_recv_stream();
    fake_now_ms += 10000;
    announce_full(0, "MySongTitle", "MySinger", "MyAlbum", 209000, 1, 193, 0);
    send_image(193, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    song_crc = notified_crc;
    fake_now_ms += 1000;
    held = notifications;
    announce_full(0, "MySongTitle", "MySongTitle", "MySinger", 0, 0, -1, 0);
    assert(track.claimed && track.lyric_shifted && notified_crc == song_crc && notifications == held + 1);
    announce_full(0, "MySongTitle", "MySinger", "MyAlbum", 0, 0, -1, 0);
    assert(track.claimed && !track.lyric_shifted && notified_crc == song_crc);

    /* 4) Real next track (unrelated artist, even without duration) still clears artwork. */
    fake_now_ms += 5000;
    held = notifications;
    announce_full(0, "DifferentSong", "DifferentSinger", "DifferentAlbum", 0, 0, -1, 0);
    assert(!track.claimed && notified_crc == 0 && notifications == held + 1);

    /* 4b) Cross-field collision: artist == old title with UNRELATED album or substring-only
     * artist match ("Air" inside "Open Air Festival") must clear artwork & invalidate paused decode. */
    coverart_reset_recv_stream();
    fake_now_ms += 10000;
    announce_full(0, "Song", "Air", "Album", 200000, 1, -1, 0);
    announce_full(0, NULL, NULL, NULL, 0, 0, 186, 0);
    uint64_t coll_xfer = begin_artwork_transfer(186);
    uint64_t epoch_before = item_epoch;
    start_paused_decode(&decoder, coll_xfer, PAUSE_ENCODE);
    fake_now_ms += 500;
    announce_full(0, "NewTrack", "Song", "Open Air Festival", 0, 0, -1, 0);
    assert(item_epoch == epoch_before + 1 && track.expected_file == -1 && track.transfer == 0 && !track.lyric_shifted);
    finish_paused_decode(decoder);
    assert(!track.claimed && notified_crc == 0);

    /* 4b2) Truncated 255-byte old artist must NOT corroborate shift against 255-byte album. */
    coverart_reset_recv_stream();
    fake_now_ms += 10000;
    char long_art[270], exact_255[256];
    memset(long_art, 'B', 255); strcpy(long_art + 255, "_suffix1");
    memset(exact_255, 'B', 255); exact_255[255] = 0;
    announce_full(0, "ShortSong", long_art, "ShortAlbum", 200000, 1, -1, 0);
    announce_full(0, NULL, NULL, NULL, 0, 0, 194, 0);
    uint64_t trunc_art_xfer = begin_artwork_transfer(194);
    epoch_before = item_epoch;
    start_paused_decode(&decoder, trunc_art_xfer, PAUSE_ENCODE);
    fake_now_ms += 500;
    announce_full(0, "NextShort", "ShortSong", exact_255, 0, 0, -1, 0);
    assert(item_epoch == epoch_before + 1 && track.expected_file == -1 && !track.lyric_shifted);
    finish_paused_decode(decoder);
    assert(!track.claimed && notified_crc == 0);

    /* 4c) Self-titled album (Song / Singer / Singer, carried, NO prior shift):
     * incoming Singer / Singer / Unrelated must NOT trigger lyric_header_restore. */
    coverart_reset_recv_stream();
    fake_now_ms += 10000;
    announce_full(2100, "Track1", "Singer", "Singer", 200000, 1, 187, 0);
    send_image(187, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    assert(track.claimed && !track.carried_cover);
    fake_now_ms += 5000;
    announce_full(2101, "Song", NULL, NULL, 210000, 1, -1, 0);
    assert(track.claimed && track.carried_cover && !track.lyric_shifted);
    announce_full(0, "Singer", "Singer", "UnrelatedAlbum", 0, 0, -1, 0);
    assert(!track.claimed && !track.carried_cover && notified_crc == 0);

    /* 4d) Truncated 255-byte prefix collision must NOT prove artist == old title. */
    coverart_reset_recv_stream();
    fake_now_ms += 10000;
    char long_a[270], long_b[270];
    memset(long_a, 'A', 255); strcpy(long_a + 255, "_suffix1");
    memset(long_b, 'A', 255); strcpy(long_b + 255, "_suffix2");
    announce_full(0, long_a, "LongSinger", "LongAlbum", 200000, 1, 188, 0);
    send_image(188, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    assert(track.claimed && track.title_truncated);
    announce_full(0, "NextLong", long_b, "LongSinger", 0, 0, -1, 0);
    assert(!track.claimed && notified_crc == 0);

    /* 4d2) Truncated 255-byte original album must NOT accept a contradictory "Artist - Unrelated" suffix. */
    coverart_reset_recv_stream();
    fake_now_ms += 10000;
    announce_full(0, "AlbumSong", "AlbumSinger", long_a, 200000, 1, 189, 0);
    send_image(189, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    assert(track.claimed && track.album_truncated);
    announce_full(0, "NewTrack", "AlbumSong", "AlbumSinger - Unrelated", 0, 0, -1, 0);
    assert(!track.claimed && !track.lyric_shifted && notified_crc == 0);

    /* 4e) Omitted album or explicit empty album on shift does NOT falsely shift. */
    coverart_reset_recv_stream();
    fake_now_ms += 10000;
    announce_full(0, "StrictSong", "StrictSinger", "StrictAlbum", 200000, 1, 189, 0);
    send_image(189, 0xc0, jpeg, jpeg_len);
    wait_for_decode();
    assert(track.claimed);
    announce_full(0, "MaybeLyric", "StrictSong", "", 0, 0, -1, 0);
    assert(!track.claimed && notified_crc == 0);

    /* 5) Title -> Artist shift while initial artwork transfer is still in-flight must NOT
     * increment item_epoch or drop expected_file/transfer. */
    coverart_reset_recv_stream();
    fake_now_ms += 10000;
    announce_full(0, "InflightSong", "InflightSinger", "InflightAlbum", 232000, 1, -1, 0);
    announce_full(0, NULL, NULL, NULL, 0, 0, 185, 0);
    uint64_t inflight_lyric_xfer = begin_artwork_transfer(185);
    epoch_before = item_epoch;
    start_paused_decode(&decoder, inflight_lyric_xfer, PAUSE_ENCODE);
    fake_now_ms += 500;
    announce_full(0, "Early lyric line", "InflightSong", "InflightSinger", 0, 0, -1, 0);
    assert(item_epoch == epoch_before && track.expected_file == 185 && track.transfer == inflight_lyric_xfer);
    held = notifications;
    finish_paused_decode(decoder);
    assert(decode_result && track.claimed && notifications == held + 1 && notified_crc != 0);
    assert(!strcmp(notified_title, "Early lyric line") && !strcmp(notified_artist, "InflightSong"));

    coverart_runtime_shutdown();
    puts("coverart_pipeline_test: real EXIF JPEG decode, session reset, early/late artwork, reused ID during decode and transfer, metadata deltas, retained cover across ID/file churn, placeholder flag and PNG publication PASS");
    return 0;
}
