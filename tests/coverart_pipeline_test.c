/* Exercise the real decoder/publication path with synthetic JPEG and a
 * deterministic Identify reset while encoding is in progress. */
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
static int pause_encode, reached_encode, resume_encode;
static int notifications, interrupt_write, write_calls;
static uint8_t jpeg[4096];
static size_t jpeg_len;
static uint32_t decode_generation;
static uint64_t decode_transfer;
static char notified_artist[512], notified_title[512];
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

static int test_compress(Bytef *out, uLongf *out_len, const Bytef *in, uLong len, int level)
{
    int result = compress2(out, out_len, in, len, level);
    pthread_mutex_lock(&pause_mutex);
    if (pause_encode) {
        reached_encode = 1; pthread_cond_signal(&pause_cond);
        while (!resume_encode) pthread_cond_wait(&pause_cond, &pause_mutex);
    }
    pthread_mutex_unlock(&pause_mutex);
    return result;
}
static ssize_t short_write(int fd, const void *data, size_t len)
{
    ++write_calls;
    if (interrupt_write) { interrupt_write = 0; errno = EINTR; return -1; }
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
{ (void)b; (void)name; (void)buf; (void)cap; }
void bus_text_str(bus_text_builder_t *b, const char *key, const char *value)
{
    (void)b;
    if (!strcmp(key, "artist")) strcpy(notified_artist, value);
    if (!strcmp(key, "title")) strcpy(notified_title, value);
}
void bus_text_uint(bus_text_builder_t *b, const char *key, uint64_t value)
{ (void)b; (void)key; (void)value; }
hook_result_t bus_send_text(uint16_t type, uint8_t flags, bus_text_builder_t *b)
{ (void)flags; (void)b; assert(type == EVT_COVERART); ++notifications; return HOOK_OK; }

static void announce_item(uint64_t item, const char *title, const char *artist, int file) {
    uint8_t attrs[128], payload[140], id = (uint8_t)file;
    size_t n = 0;
    if (item) {
        uint8_t item_id[8];
        write_be64(item_id, item);
        n += iap2_build_tlv(attrs, sizeof(attrs), 0, item_id, sizeof(item_id));
    }
    if (title) n += iap2_build_tlv(attrs+n, sizeof(attrs)-n, 1, (const uint8_t *)title, strlen(title)+1);
    if (artist) n += iap2_build_tlv(attrs+n, sizeof(attrs)-n, 12, (const uint8_t *)artist, strlen(artist)+1);
    if (file >= 0) n += iap2_build_tlv(attrs+n, sizeof(attrs)-n, 26, &id, 1);
    iap2_frame_t frame = { .msgid = IAP2_MSG_NOW_PLAYING_UPDATE, .payload = payload,
        .payload_len = iap2_build_tlv(payload, sizeof(payload), 0, attrs, n) };
    hook_context_t ctx = { .direction = MSG_DIR_INCOMING };
    assert(!coverart_now_playing(&ctx, &frame));
}

static void announce(const char *title, const char *artist, int file) {
    announce_item(0, title, artist, file);
}

static void start_paused_decode(pthread_t *decoder, uint64_t transfer) {
    pause_encode = 1;
    reached_encode = resume_encode = 0;
    decode_generation = recv_generation;
    decode_transfer = transfer;
    assert(!pthread_create(decoder, NULL, decode_thread, NULL));
    pthread_mutex_lock(&pause_mutex);
    while (!reached_encode) pthread_cond_wait(&pause_cond, &pause_mutex);
    pthread_mutex_unlock(&pause_mutex);
}

static void finish_paused_decode(pthread_t decoder) {
    pthread_mutex_lock(&pause_mutex);
    resume_encode = 1;
    pthread_cond_signal(&pause_cond);
    pthread_mutex_unlock(&pause_mutex);
    assert(!pthread_join(decoder, NULL));
    pause_encode = 0;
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
    announce("Initial", "Singer", 128);
    start_paused_decode(&decoder, begin_artwork_transfer(128));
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
    start_paused_decode(&decoder, transfer_b);
    announce("C", NULL, 128);
    finish_paused_decode(decoder);
    assert(!decode_result && !track.claimed && !notifications && !write_calls);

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
    /* An early, complete picture must leave the current picture usable until
     * a matching announcement. A reused ID and identical pixels are valid. */
    uint64_t previous_transfer = track.transfer;
    send_image(128, 0xc0, jpeg, jpeg_len);
    assert(early_data && track.claimed && track.transfer == previous_transfer && notifications == 1);
    announce("D", NULL, 128);
    wait_for_artwork(1);
    assert(!strcmp(notified_title, "D") && !strcmp(notified_artist, "Singer"));
    assert(track.transfer != previous_transfer && g_coverart.images_found == 1);
    announce_item(41, NULL, NULL, -1);
    announce_item(42, NULL, NULL, 129);
    assert(!track.claimed && !strcmp(track.title, "D") && !strcmp(track.artist, "Singer"));
    send_image(129, 0xc0, jpeg, jpeg_len);
    wait_for_artwork(1);
    announce_item(42, NULL, "", -1);
    assert(track.claimed && !notified_artist[0] && !strcmp(notified_title, "D"));

    /* Setup precedes two skips using its ID. Late data must not satisfy the
     * second announcement, even if the next JPEG has identical pixels. */
    uint8_t setup[8];
    write_be64(setup, jpeg_len);
    send_image(19, 4, setup, sizeof(setup));
    announce("First skip", "Singer", 19);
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

    /* A completed candidate expires if its announcement misses a whole item. */
    send_image(99, 0xc0, jpeg, jpeg_len);
    announce("Another", NULL, 100);
    announce("Too late", NULL, 99);
    assert(!track.claimed && !track.transfer && !early_data);
    int before_clear = notifications;
    uint8_t clear[12] = {9,4,0,0,0,0,0,0,0,0,0,2};
    coverart_wireless_file(clear, sizeof(clear));
    wait_for_artwork(0);
    assert(notifications == before_clear + 1 && !early_data);
    assert(access(COVERART_FILE,F_OK)!=0);
    coverart_runtime_shutdown();
    puts("coverart_pipeline_test: real EXIF JPEG decode, session reset, early/late artwork, reused ID during decode and transfer, metadata deltas and PNG publication PASS");
    return 0;
}
