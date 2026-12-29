/*
 * CarPlay Cover Art Hook
 *
 * Taps the Cinemo transport at NmeTransport::Recv (declared as the module
 * def's on_transport_recv), reassembles the FF 5A framed iAP2 link
 * stream, extracts the NowPlaying artwork JPEG, decodes + resizes to
 * 256x256, and writes it as a PNG file (+ bus notify).  There is NO libc
 * read()/recv()/open()/close() interposition — cover art no longer touches
 * the process-wide I/O path.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#include "../framework/common.h"
#include "../framework/logging.h"
#include "../framework/bus.h"
#include "coverart_hook.h"
#include "jpeg_safety.h"
#include "coverart_stream.h"

#ifndef COVERART_MAX_DIMENSION
#define COVERART_MAX_DIMENSION 4096
#endif

/* stb's own axis cap prevents oversized allocations inside header parsing;
 * the stricter total-pixel budget below protects wide-but-valid images. */
#define STBI_MAX_DIMENSIONS COVERART_MAX_DIMENSION

/* stb_image for JPEG/PNG decoding.
 * STBI_NO_THREAD_LOCALS: stb defaults its globals (g_failure_reason, load flags)
 * to `__thread` on GCC — which on QNX 6.5 ARMv7 pulls in emutls (__emutls_*) and
 * crashes in an LD_PRELOAD .so. Decoding runs on the single coverart worker, so
 * plain globals are fine. MUST stay defined (verified: build was carrying emutls). */
#define STBI_NO_THREAD_LOCALS
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_GIF
#define STBI_NO_PSD
#define STBI_NO_PIC
#define STBI_NO_PNM
#define STBI_NO_TGA
#define STBI_NO_BMP
#include "stb_image.h"

#include <dlfcn.h>
#include <zlib.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <stdarg.h>
#include <time.h>

DEFINE_LOG_MODULE(COVERART);

/* Output paths */
#ifndef COVERART_DIR
#define COVERART_DIR "/var/app/icab/tmp/37"
#endif

#ifndef COVERART_FILE
#define COVERART_FILE COVERART_DIR "/coverart.png"
#endif

/* Size filter */
#ifndef COVERART_MIN_BYTES
#define COVERART_MIN_BYTES 500
#endif

#ifndef COVERART_MAX_BYTES
#define COVERART_MAX_BYTES 800000
#endif

#ifndef COVERART_MAX_PIXELS
#define COVERART_MAX_PIXELS (8u * 1024u * 1024u)
#endif

/* Debug: dump raw JPEG for analysis (set to path to enable, NULL to disable) */
#ifndef COVERART_DUMP_DIR
#define COVERART_DUMP_DIR NULL
#endif

/* Output size */
#define OUTPUT_WIDTH  256
#define COVERART_CALLBACK_DRAIN_MS 500
#define COVERART_WORKER_DRAIN_MS 1000
#define COVERART_EARLY_FILE_MS 2000u
#define OUTPUT_HEIGHT 256

/* Function pointer types — only write() is still resolved (for the PNG output
 * file).  read()/recv()/open()/close() are NO LONGER interposed: cover art
 * taps the Cinemo transport at NmeTransport::Recv instead of globally
 * interposing libc, which removes our symbols from the path of every I/O call
 * in dio_manager (the fragility that could perturb the CarPlay handshake). */
typedef ssize_t (*WriteFunc)(int fd, const void* buf, size_t count);

static WriteFunc real_write = NULL;

/* The raw Recv tap is serialized independently of the image worker. */
static uint64_t begin_artwork_transfer(uint8_t file);
static void discard_artwork_transfer(uint8_t file, uint64_t serial);
static coverart_stream_t g_recv_stream = {
    .begin_transfer = begin_artwork_transfer,
    .discard_transfer = discard_artwork_transfer
};
static pthread_mutex_t recv_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint32_t recv_generation = 1;

void coverart_set_typed_file_cb(coverart_typed_file_cb_t cb, void *ctx) {
    pthread_mutex_lock(&recv_mutex);
    g_recv_stream.on_typed_file = cb;
    g_recv_stream.on_typed_ctx = ctx;
    pthread_mutex_unlock(&recv_mutex);
}

/* Module state */
static struct {
    uint32_t last_crc;
    bool provisional;   /* last_crc is a single-channel image, see save_artwork */
    int images_found;
    char image_path[256];
} g_coverart = {
    .last_crc = 0,
    .images_found = 0,
    .image_path = ""
};

static pthread_t worker_thread;
static pthread_mutex_t worker_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t worker_cond = PTHREAD_COND_INITIALIZER;
static uint8_t* pending_data = NULL;     /* owned by queue */
static size_t pending_len = 0;
static int worker_started = 0;           /* guarded by worker_mutex */
static int worker_shutdown = 0;          /* guarded by worker_mutex */
static int worker_exited = 0;            /* guarded by worker_mutex */

static uint32_t worker_generation = 1;
static uint32_t pending_generation;

static uint64_t item_epoch = 1, next_transfer, pending_owner;
static struct {
    uint64_t serial, epoch;
    bool bound;
} arrivals[256];
/* At most one complete, unannounced image in addition to the worker queue. */
static uint8_t *early_data;
static size_t early_len;
static uint64_t early_transfer;
static int early_file;
static void queue_image_locked(uint8_t *data, size_t len, uint64_t owner);
static uint64_t coverart_monotonic_ms(void) {
    struct timespec ts = {0, 0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 1u;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u + 1u;
}
static uint64_t (*coverart_clock_ms_fn)(void) = coverart_monotonic_ms;

/* Both the metadata tap and image worker access this under worker_mutex.
 * File-transfer identifiers are reusable, including on consecutive songs. */
static struct {
    char title[512], artist[512], album[512];
    char orig_title[512], orig_artist[512], orig_album[512];
    uint64_t item, transfer, decoded_transfer;
    uint64_t text_ts_ms, file_only_ts_ms;
    uint32_t duration;
    int expected_file;
    bool has_duration;
    bool title_truncated;
    bool artist_truncated;
    bool album_truncated;
    bool orig_title_truncated;
    bool orig_artist_truncated;
    bool orig_album_truncated;
    bool lyric_shifted;
    bool claimed;
    bool carried_cover;
} track = { .expected_file = -1 };

/* CRC32 for deduplication */
static uint32_t crc32_bytes(const uint8_t* data, size_t size) {
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < size; i++) {
        crc ^= data[i];
        for (int j = 0; j < 8; j++) {
            crc = (crc >> 1) ^ (0xEDB88320 & -(crc & 1));
        }
    }
    return ~crc;
}

/* Check for PNG signature */
static int is_png(const uint8_t* data, size_t size) {
    static const uint8_t sig[] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    if (size < sizeof(sig)) return 0;
    return memcmp(data, sig, sizeof(sig)) == 0;
}

/* Check for JPEG signature */
static int is_jpeg(const uint8_t* data, size_t size) {
    if (size < 3) return 0;
    return data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF;
}

static const uint8_t* sample_oriented_rgb(const uint8_t* src, int sw, int sh,
                                          int ox, int oy, int orientation) {
    int sx = ox, sy = oy;
    switch (orientation) {
        case 3:  sx = sw - 1 - ox; sy = sh - 1 - oy; break; /* 180 deg */
        case 4:  sx = ox;          sy = sh - 1 - oy; break; /* flip vertical */
        case 6:  sx = oy;          sy = sh - 1 - ox; break; /* 90 deg CW */
        case 8:  sx = sw - 1 - oy; sy = ox;          break; /* 90 deg CCW */
        default: sx = ox;          sy = oy;          break;
    }
    return src + (sy * sw + sx) * 3;
}

static void resize_rgb(const uint8_t* src, int sw, int sh,
                       uint8_t* dst, int dw, int dh, int orientation) {
    int ow = (orientation == 6 || orientation == 8) ? sh : sw;
    int oh = (orientation == 6 || orientation == 8) ? sw : sh;

    if (ow >= dw && oh >= dh) {
        /* Box-average downscaling */
        for (int y = 0; y < dh; y++) {
            int y0 = (y * oh) / dh;
            int y1 = ((y + 1) * oh) / dh;
            if (y1 <= y0) y1 = y0 + 1;
            if (y1 > oh) y1 = oh;
            uint8_t* dst_row = dst + y * dw * 3;
            for (int x = 0; x < dw; x++) {
                int x0 = (x * ow) / dw;
                int x1 = ((x + 1) * ow) / dw;
                if (x1 <= x0) x1 = x0 + 1;
                if (x1 > ow) x1 = ow;
                uint32_t r = 0, g = 0, b = 0, count = 0;
                for (int oy = y0; oy < y1; oy++) {
                    for (int ox = x0; ox < x1; ox++) {
                        const uint8_t* p = sample_oriented_rgb(src, sw, sh, ox, oy, orientation);
                        r += p[0]; g += p[1]; b += p[2];
                        count++;
                    }
                }
                dst_row[x * 3 + 0] = (uint8_t)((r + count / 2) / count);
                dst_row[x * 3 + 1] = (uint8_t)((g + count / 2) / count);
                dst_row[x * 3 + 2] = (uint8_t)((b + count / 2) / count);
            }
        }
    } else {
        /* Bilinear upscaling */
        for (int y = 0; y < dh; y++) {
            double fy = ((y + 0.5) * oh / (double)dh) - 0.5;
            if (fy < 0.0) fy = 0.0;
            if (fy > (double)(oh - 1)) fy = (double)(oh - 1);
            int y0 = (int)fy;
            int y1 = (y0 + 1 < oh) ? y0 + 1 : y0;
            double wy = fy - y0;
            uint8_t* dst_row = dst + y * dw * 3;
            for (int x = 0; x < dw; x++) {
                double fx = ((x + 0.5) * ow / (double)dw) - 0.5;
                if (fx < 0.0) fx = 0.0;
                if (fx > (double)(ow - 1)) fx = (double)(ow - 1);
                int x0 = (int)fx;
                int x1 = (x0 + 1 < ow) ? x0 + 1 : x0;
                double wx = fx - x0;
                const uint8_t* p00 = sample_oriented_rgb(src, sw, sh, x0, y0, orientation);
                const uint8_t* p10 = sample_oriented_rgb(src, sw, sh, x1, y0, orientation);
                const uint8_t* p01 = sample_oriented_rgb(src, sw, sh, x0, y1, orientation);
                const uint8_t* p11 = sample_oriented_rgb(src, sw, sh, x1, y1, orientation);
                for (int c = 0; c < 3; c++) {
                    double v = (1.0 - wy) * ((1.0 - wx) * p00[c] + wx * p10[c])
                             + wy         * ((1.0 - wx) * p01[c] + wx * p11[c]);
                    dst_row[x * 3 + c] = (uint8_t)(v + 0.5);
                }
            }
        }
    }
}

/* Contain resize into dst canvas with black background */
static void resize_rgb_contain(const uint8_t* src, int sw, int sh,
                               uint8_t* dst, int dw, int dh, int orientation) {
    if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;

    memset(dst, 0, (size_t)dw * dh * 3);

    int ow = (orientation == 6 || orientation == 8) ? sh : sw;
    int oh = (orientation == 6 || orientation == 8) ? sw : sh;

    double sx = (double)dw / (double)ow;
    double sy = (double)dh / (double)oh;
    double scale = (sx < sy) ? sx : sy;

    int nw = (int)(ow * scale + 0.5);
    int nh = (int)(oh * scale + 0.5);
    if (nw < 1) nw = 1;
    if (nh < 1) nh = 1;
    if (nw > dw) nw = dw;
    if (nh > dh) nh = dh;

    uint8_t* tmp = (uint8_t*)malloc((size_t)nw * nh * 3);
    if (!tmp) return;

    resize_rgb(src, sw, sh, tmp, nw, nh, orientation);

    int x0 = (dw - nw) / 2;
    int y0 = (dh - nh) / 2;

    for (int y = 0; y < nh; y++) {
        uint8_t* dst_row = dst + ((y0 + y) * dw + x0) * 3;
        const uint8_t* src_row = tmp + y * nw * 3;
        memcpy(dst_row, src_row, (size_t)nw * 3);
    }

    free(tmp);
}

/* Build PNG from RGB data */
static int build_png(const uint8_t* rgb, int w, int h, uint8_t** out_data, size_t* out_len) {
    if (!rgb || w <= 0 || h <= 0 || !out_data || !out_len) return -1;

    size_t raw_len = (size_t)h * (w * 3 + 1);
    size_t max_png = 8 + 25 + raw_len + 1024;

    uint8_t* buf = (uint8_t*)malloc(max_png);
    if (!buf) return -1;

    size_t pos = 0;

    /* PNG signature */
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    memcpy(buf + pos, sig, 8);
    pos += 8;

    /* IHDR chunk */
    uint8_t ihdr[13] = {
        (uint8_t)((w >> 24) & 0xFF), (uint8_t)((w >> 16) & 0xFF),
        (uint8_t)((w >> 8) & 0xFF), (uint8_t)(w & 0xFF),
        (uint8_t)((h >> 24) & 0xFF), (uint8_t)((h >> 16) & 0xFF),
        (uint8_t)((h >> 8) & 0xFF), (uint8_t)(h & 0xFF),
        8, 2, 0, 0, 0
    };

    buf[pos++] = 0; buf[pos++] = 0; buf[pos++] = 0; buf[pos++] = 13;
    memcpy(buf + pos, "IHDR", 4); pos += 4;
    memcpy(buf + pos, ihdr, 13); pos += 13;
    uLong png_crc = crc32(0L, Z_NULL, 0);
    png_crc = crc32(png_crc, (const Bytef*)"IHDR", 4);
    png_crc = crc32(png_crc, ihdr, 13);
    buf[pos++] = (uint8_t)((png_crc >> 24) & 0xFF);
    buf[pos++] = (uint8_t)((png_crc >> 16) & 0xFF);
    buf[pos++] = (uint8_t)((png_crc >> 8) & 0xFF);
    buf[pos++] = (uint8_t)(png_crc & 0xFF);

    uint8_t* raw = (uint8_t*)malloc(raw_len);
    if (!raw) { free(buf); return -1; }

    for (int y = 0; y < h; y++) {
        raw[y * (w * 3 + 1)] = 0;
        memcpy(raw + y * (w * 3 + 1) + 1, rgb + y * w * 3, (size_t)(w * 3));
    }

    uLongf comp_len = compressBound((uLong)raw_len);
    uint8_t* comp = (uint8_t*)malloc(comp_len);
    if (!comp) { free(raw); free(buf); return -1; }

    if (compress2(comp, &comp_len, raw, (uLong)raw_len, Z_BEST_SPEED) != Z_OK) {
        free(comp); free(raw); free(buf);
        return -1;
    }
    free(raw);

    buf[pos++] = (uint8_t)((comp_len >> 24) & 0xFF);
    buf[pos++] = (uint8_t)((comp_len >> 16) & 0xFF);
    buf[pos++] = (uint8_t)((comp_len >> 8) & 0xFF);
    buf[pos++] = (uint8_t)(comp_len & 0xFF);
    memcpy(buf + pos, "IDAT", 4); pos += 4;
    memcpy(buf + pos, comp, comp_len); pos += comp_len;
    png_crc = crc32(0L, Z_NULL, 0);
    png_crc = crc32(png_crc, (const Bytef*)"IDAT", 4);
    png_crc = crc32(png_crc, comp, comp_len);
    buf[pos++] = (uint8_t)((png_crc >> 24) & 0xFF);
    buf[pos++] = (uint8_t)((png_crc >> 16) & 0xFF);
    buf[pos++] = (uint8_t)((png_crc >> 8) & 0xFF);
    buf[pos++] = (uint8_t)(png_crc & 0xFF);
    free(comp);

    buf[pos++] = 0; buf[pos++] = 0; buf[pos++] = 0; buf[pos++] = 0;
    memcpy(buf + pos, "IEND", 4); pos += 4;
    png_crc = crc32(0L, Z_NULL, 0);
    png_crc = crc32(png_crc, (const Bytef*)"IEND", 4);
    buf[pos++] = (uint8_t)((png_crc >> 24) & 0xFF);
    buf[pos++] = (uint8_t)((png_crc >> 16) & 0xFF);
    buf[pos++] = (uint8_t)((png_crc >> 8) & 0xFF);
    buf[pos++] = (uint8_t)(png_crc & 0xFF);

    *out_data = buf;
    *out_len = pos;
    return 0;
}

/* Create directory and parents */
static int ensure_dir(const char* dir) {
    struct stat st;
    if (stat(dir, &st) == 0) return 0;  /* Already exists */

    char tmp[256];
    size_t len = strlen(dir);
    if (len >= sizeof(tmp)) return -1;

    strcpy(tmp, dir);

    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                LOG_ERROR(LOG_MODULE, "mkdir(%s) failed: %d", tmp, errno);
            }
            *p = '/';
        }
    }

    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        LOG_ERROR(LOG_MODULE, "mkdir(%s) failed: %d", tmp, errno);
        return -1;
    }

    /* Verify it was created */
    if (stat(dir, &st) != 0) {
        LOG_ERROR(LOG_MODULE, "Directory %s still doesn't exist after mkdir", dir);
        return -1;
    }

    LOG_INFO(LOG_MODULE, "Created directory: %s", dir);
    return 0;
}

/* Only the decoder worker writes the staging file. Keep the bulk write
 * outside worker_mutex so transport callbacks can retire the old track. */
static const char staging_path[] = COVERART_DIR "/coverart.part";

static int stage_png_file(const uint8_t* data, size_t len) {
    if (!real_write) real_write = (WriteFunc)dlsym(RTLD_NEXT, "write");
    if (ensure_dir(COVERART_DIR) != 0) return -1;
    int fd = open(staging_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        LOG_ERROR(LOG_MODULE, "Failed to open %s: %d", staging_path, errno);
        return -1;
    }

    size_t written = 0;
    int close_result;
    while (written < len) {
        ssize_t n = real_write ? real_write(fd, data + written, len - written) :
                                write(fd, data + written, len - written);
        if (n > 0) { written += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    close_result = close(fd);

    if (written != len || close_result != 0) {
        LOG_ERROR(LOG_MODULE, "Write failed: %zu/%zu close=%d", written, len, close_result);
        unlink(staging_path);
        return -1;
    }

    return 0;
}

/* Caller holds worker_mutex and has rechecked track and session ownership. */
static int publish_png_file(uint32_t crc) {
    /* dio_manager can restart while /var/app stays mounted. Recover only
     * a basename previously produced by this writer for bounded cleanup. */
    if (!g_coverart.image_path[0]) {
        char target[32];
        ssize_t n = readlink(COVERART_FILE, target, sizeof(target) - 1);
        if (n == 21) {
            target[n] = 0;
            if (!strncmp(target, "coverart_", 9) && strspn(target+9, "0123456789abcdef") == 8 &&
                !strcmp(target+17, ".png"))
                snprintf(g_coverart.image_path, sizeof(g_coverart.image_path), COVERART_DIR "/%s", target);
        }
    }
    char new_path[256], tmp_link[256], new_name[32];
    snprintf(new_name, sizeof(new_name), "coverart_%08x.png", (unsigned)crc);
    snprintf(new_path, sizeof(new_path), COVERART_DIR "/%s", new_name);
    snprintf(tmp_link, sizeof(tmp_link), COVERART_FILE ".tmp");

    if (rename(staging_path, new_path) != 0) {
        unlink(staging_path);
        return -1;
    }

    /* 2. Create temp symlink (relative target within same dir) */
    unlink(tmp_link);
    if (symlink(new_name, tmp_link) != 0) {
        LOG_ERROR(LOG_MODULE, "symlink(%s, %s) failed: %d", new_name, tmp_link, errno);
        unlink(new_path);
        return -1;
    }

    /* 3. Atomic swap: rename temp symlink over canonical path */
    if (rename(tmp_link, COVERART_FILE) != 0) {
        LOG_ERROR(LOG_MODULE, "rename(%s, %s) failed: %d", tmp_link, COVERART_FILE, errno);
        unlink(tmp_link);
        return -1;
    }

    if (g_coverart.image_path[0] && strcmp(g_coverart.image_path, new_path))
        unlink(g_coverart.image_path);
    strcpy(g_coverart.image_path, new_path);
    return 0;
}

/* The sticky snapshot binds an immutable image URL to the announced track. */
static void write_coverart_notify(uint32_t crc) {
    bus_text_builder_t b;
    uint8_t scratch[1400];
    bus_text_begin_with(&b, "coverart", scratch, sizeof(scratch));
    bus_text_uint(&b, "crc", crc);
    if (crc) {
        bus_text_str(&b, "path", g_coverart.image_path);
        bus_text_str(&b, "title", track.title);
        bus_text_str(&b, "artist", track.artist);
        if (g_coverart.provisional) bus_text_uint(&b, "provisional", 1);
    } else {
        bus_text_uint(&b, "clear", 1);
        bus_text_str(&b, "path", "");
    }
    bus_send_text(EVT_COVERART, BUS_FLAG_STICKY, &b);
}

static bool cover_matches(void) {
    return track.title[0] && track.transfer && track.transfer == track.decoded_transfer &&
           g_coverart.last_crc;
}

/* Publish only a change of the sticky state: a new claim, a claim whose image
 * or labels changed (refresh), or the loss of a claim. */
static void set_claim(bool claimed, bool refresh) {
    bool was_claimed = track.claimed;
    track.claimed = claimed;
    if (!claimed) track.carried_cover = false;
    if (claimed ? !was_claimed || refresh : was_claimed)
        write_coverart_notify(claimed ? g_coverart.last_crc : 0);
}

static void publish_decoded(uint64_t owner) {
    track.decoded_transfer = owner;
    track.carried_cover = false;
    set_claim(cover_matches(), true);
}

/* A file ID can be reused. Bind each individual transfer to at most one item,
 * whether its metadata arrives before Setup, between chunks, or after the file. */
static void bind_announced_file(void) {
    int file = track.expected_file;
    if (file < 0 || track.transfer || !arrivals[file].serial || arrivals[file].bound) return;
    if (item_epoch - arrivals[file].epoch > 1) {
        LOG_WARN(LOG_MODULE,
                 "cover bind skipped: file=%d stale epoch diff=%llu (item=%llu arrival=%llu)",
                 file, (unsigned long long)(item_epoch - arrivals[file].epoch),
                 (unsigned long long)item_epoch, (unsigned long long)arrivals[file].epoch);
        return;
    }
    track.transfer = arrivals[file].serial;
    arrivals[file].bound = true;
    if (early_data && early_transfer == track.transfer) {
        queue_image_locked(early_data, early_len, track.transfer);
        early_data = NULL;
    }
}

static void drop_early_image(void) {
    if (!early_data) return;
    if (arrivals[early_file].serial == early_transfer) arrivals[early_file].serial = 0;
    free(early_data);
    early_data = NULL;
}

/* A cancelled or rejected file must allow a retry of the same announcement. */
static void discard_artwork_transfer(uint8_t file, uint64_t serial) {
    pthread_mutex_lock(&worker_mutex);
    if (arrivals[file].serial == serial) arrivals[file].serial = 0;
    if (track.transfer == serial) track.transfer = 0;
    pthread_mutex_unlock(&worker_mutex);
}

static uint64_t begin_artwork_transfer(uint8_t file) {
    pthread_mutex_lock(&worker_mutex);
    uint64_t serial = ++next_transfer;
    if (early_data && early_file == file) drop_early_image();
    arrivals[file].serial = serial;
    arrivals[file].epoch = item_epoch;
    arrivals[file].bound = false;
    if (file == track.expected_file) {
        /* Allow a newer transfer reusing the same file_id (e.g., real artwork
         * replacing a generic placeholder or radio stream cover update) to bind. */
        if (track.transfer && track.transfer != serial) track.transfer = 0;
        bind_announced_file();
    }
    pthread_mutex_unlock(&worker_mutex);
    return serial;
}

/* Match now_playing.h (np_text_lenient): cap at 255 UTF-8 bytes on a codepoint
 * boundary and replace control bytes with space so CoverArt.matches() agrees
 * with the DSI track strings even on long CJK titles. Sets *lossy when bytes
 * were truncated or skipped so capped prefixes cannot prove cross-field identity. */
static void read_label(const iap2_tlv_t *field, char *dest, size_t cap, bool *lossy) {
    size_t n = field->value_len, max_out = (cap > 256 ? 256 : cap) - 1, w = 0;
    const uint8_t *p = field->value;
    bool dropped = false;
    while (n && p[n - 1] == 0) --n;
    if (!cap) { if (lossy) *lossy = (n > 0); return; }
    for (size_t i = 0; i < n;) {
        uint8_t b = p[i];
        if (b < 0x80) {
            if (w + 1 > max_out) { dropped = true; break; }
            dest[w++] = (b < 32 || b == 127) ? ' ' : (char)b;
            ++i;
            continue;
        }
        unsigned k = 0; uint32_t c = b, min = 0;
        if (b >= 0xc2 && b <= 0xdf) { k = 1; min = 0x80; c &= 31; }
        else if (b >= 0xe0 && b <= 0xef) { k = 2; min = 0x800; c &= 15; }
        else if (b >= 0xf0 && b <= 0xf4) { k = 3; min = 0x10000; c &= 7; }
        else { dropped = true; ++i; continue; }
        if (1 + k > n - i) { dropped = true; break; }
        int ok = 1;
        for (unsigned j = 1; j <= k; ++j) {
            if ((p[i + j] & 0xc0) != 0x80) { ok = 0; break; }
            c = (c << 6) | (p[i + j] & 63);
        }
        if (!ok || c < min || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) {
            dropped = true; ++i; continue;
        }
        if (w + 1 + k > max_out) { dropped = true; break; }
        memcpy(dest + w, p + i, 1 + k);
        w += 1 + k;
        i += 1 + k;
    }
    dest[w] = 0;
    if (lossy) *lossy = dropped;
}

static bool ascii_ieq(const char *a, const char *b) {
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return false;
    }
    return *a == 0 && *b == 0;
}

/* Soda Music / QQ Music / iOS use placeholder album names for untagged tracks
 * (#145); never carry album artwork across consecutive tracks on those. */
static bool is_real_album(const char *album) {
    if (!album || !album[0]) return false;
    return !ascii_ieq(album, "UnknownAlbum") && !ascii_ieq(album, "Unknown Album");
}

/* Corroborate that NetEase/QQ Music moved the original artist into Album on a
 * live-lyric Title->Artist shift: require either exact Artist equality or the
 * complete "<Artist> - <Album>" / "<Artist> - ..." format, never an arbitrary
 * substring like "Air" inside "Open Air Festival". */
static bool shift_album_matches_artist(const char *incoming_album, const char *orig_artist,
                                       const char *orig_album, bool orig_album_lossy) {
    if (!incoming_album || !incoming_album[0] || !orig_artist || !orig_artist[0]) return false;
    if (strcmp(incoming_album, orig_artist) == 0) return true;
    size_t alen = strlen(orig_artist);
    if (strncmp(incoming_album, orig_artist, alen) != 0) return false;
    const char *rest = incoming_album + alen;
    if (strncmp(rest, " - ", 3) != 0) return false;
    rest += 3;
    if (!rest[0]) return false;
    if (orig_album_lossy) return false;
    if (orig_album && orig_album[0]) {
        return strcmp(rest, orig_album) == 0;
    }
    return true;
}

static void clear_lyric_shift_locked(void) {
    track.lyric_shifted = false;
    track.orig_title[0] = 0;
    track.orig_artist[0] = 0;
    track.orig_album[0] = 0;
    track.orig_title_truncated = false;
    track.orig_artist_truncated = false;
    track.orig_album_truncated = false;
}

static bool coverart_now_playing(hook_context_t *ctx, const iap2_frame_t *frame) {
    iap2_tlv_t group, field;
    char title[sizeof(track.title)], artist[sizeof(track.artist)], album[sizeof(track.album)];
    if (ctx->direction != MSG_DIR_INCOMING || frame->msgid != IAP2_MSG_NOW_PLAYING_UPDATE ||
        !iap2_find_tlv(frame->payload, frame->payload_len, 0, &group)) return false;
    bool title_lossy = false, artist_lossy = false, album_lossy = false;
    bool has_title = iap2_find_tlv(group.value, group.value_len, 1, &field);
    if (has_title) read_label(&field, title, sizeof(title), &title_lossy);
    bool has_duration = iap2_find_tlv(group.value, group.value_len, 4, &field) && field.value_len == 4;
    uint32_t duration = has_duration ? read_be32(field.value) : 0;
    bool has_album = iap2_find_tlv(group.value, group.value_len, 6, &field);
    if (has_album) read_label(&field, album, sizeof(album), &album_lossy);
    bool has_artist = iap2_find_tlv(group.value, group.value_len, 12, &field);
    if (has_artist) read_label(&field, artist, sizeof(artist), &artist_lossy);
    bool has_item = iap2_find_tlv(group.value, group.value_len, 0, &field) && field.value_len == 8;
    uint64_t item = has_item ? read_be64(field.value) : 0;
    bool has_file = iap2_find_tlv(group.value, group.value_len, 26, &field);
    int file = has_file && field.value_len == 1 ? field.value[0] : -1;
    bool explicit_no_art = has_file && file < 0;
    uint64_t now_ms = coverart_clock_ms_fn();
    pthread_mutex_lock(&worker_mutex);
    bool same_id = has_item && item && item == track.item;
    bool item_changed = !same_id && has_item && track.item && item != track.item;
    bool title_changed = has_title && track.title[0] && strcmp(title, track.title) != 0;
    bool artist_differs = has_artist && strcmp(artist, track.artist) != 0;
    bool album_differs = has_album && strcmp(album, track.album) != 0;
    bool has_known_duration = track.has_duration && track.duration != 0;
    bool duration_differs = has_duration && has_known_duration && duration != track.duration;
    bool has_track_anchor = track.artist[0] != 0 || track.album[0] != 0 || has_known_duration;
    /* Synchronized lyrics apps (e.g. Soda Music, QQ Music, NetEase) push live
     * lyric lines by mutating MediaItemTitle mid-song without TLV 26 and with
     * unchanged artist/album/duration. Treat those as a same-track relabel so
     * valid artwork and artist survive every lyric tick.
     *
     * NetEase Cloud Music and QQ Music also switch from the initial track
     * header into live-lyric mode mid-song by moving the song title into Artist
     * and shifting Artist (exact or "<Artist> - <Album>") into Album while
     * placing the lyric line in Title, omitting item ID, duration, and TLV 26
     * (#222). Require untruncated cross-field identity, save the original header
     * tied to item_epoch, support split artist/title restore, and retire the
     * shift phase on any conflicting metadata or explicit clear. */
    bool shift_album_ok = has_album && !album_lossy && !track.artist_truncated &&
                          shift_album_matches_artist(album, track.artist, track.album,
                                                     track.album_truncated);
    bool lyric_title_shift = !track.lyric_shifted && !has_item && !has_duration && !has_file &&
                             has_title && title[0] != 0 && (title_changed || artist_differs) &&
                             has_artist && !artist_lossy && !track.title_truncated &&
                             track.title[0] != 0 && track.artist[0] != 0 &&
                             strcmp(artist, track.title) == 0 && shift_album_ok;
    bool lyric_header_restore = track.lyric_shifted && !has_item && !has_duration && !has_file &&
                                has_title && !title_lossy && !track.orig_title_truncated &&
                                title[0] != 0 && strcmp(title, track.orig_title) == 0 &&
                                (!has_artist || (!artist_lossy && !track.orig_artist_truncated &&
                                                 strcmp(artist, track.orig_artist) == 0)) &&
                                (!has_album || (!album_lossy && !track.orig_album_truncated &&
                                                strcmp(album, track.orig_album) == 0));
    bool lyric_partial_restore = track.lyric_shifted && !has_item && !has_duration && !has_file &&
                                 !has_title && (has_artist || has_album) &&
                                 (!has_artist || (!artist_lossy && !track.orig_artist_truncated &&
                                                  strcmp(artist, track.orig_artist) == 0)) &&
                                 (!has_album || (!album_lossy && !track.orig_album_truncated &&
                                                 strcmp(album, track.orig_album) == 0));
    bool shift_conflict = track.lyric_shifted && !lyric_header_restore && !lyric_partial_restore &&
                          ((has_artist && artist_differs) || (has_album && album_differs));
    bool is_lyric_update = (!same_id && !item_changed && title_changed && title[0] != 0 &&
                            !has_file && has_track_anchor &&
                            !artist_differs && !album_differs && !duration_differs) ||
                           lyric_title_shift || lyric_header_restore || lyric_partial_restore;
    bool empty_title = has_title && title[0] == 0;
    /* Title and artist are what the consumer matches artwork against.
     * Ignore artist-only partial deltas without item ID or title (iOS sends
     * these ~2.5s after connect without announcing a new track/artwork). */
    bool text_new = empty_title || (!same_id && !is_lyric_update && (title_changed ||
        (has_artist && (has_title || has_item) && track.artist[0] && strcmp(artist, track.artist))));
    bool new_item = text_new || item_changed;
    bool relabel = (has_title && strcmp(title, track.title)) ||
                   (has_artist && strcmp(artist, track.artist));
    bool was_claimed = track.claimed;
    bool adopt_recent_file = new_item && !has_file && (!has_title || title[0] != 0) &&
                             track.expected_file >= 0 && track.file_only_ts_ms != 0 &&
                             now_ms >= track.file_only_ts_ms &&
                             (now_ms - track.file_only_ts_ms) <= COVERART_EARLY_FILE_MS;
    bool same_album = text_new && !empty_title && !has_file && !explicit_no_art &&
                      !adopt_recent_file && !artist_differs && !album_differs &&
                      track.artist[0] != 0 && is_real_album(track.album) &&
                      !(has_known_duration && has_duration && duration == 0);
    bool keep_same_album = same_album && was_claimed && !g_coverart.provisional &&
                           g_coverart.last_crc != 0;
    bool keep_in_flight = same_album && track.expected_file >= 0 &&
                          !(was_claimed && track.transfer && track.transfer == track.decoded_transfer);
    if (new_item) {
        ++item_epoch;
        if (early_data && item_epoch - arrivals[early_file].epoch > 1) drop_early_image();
        track.item = 0;
        clear_lyric_shift_locked();
        if (!adopt_recent_file && !keep_in_flight) {
            track.expected_file = -1;
            track.transfer = 0;
        }
        track.file_only_ts_ms = 0;
    } else if (shift_conflict || explicit_no_art) {
        clear_lyric_shift_locked();
    }
    if (lyric_title_shift) {
        strcpy(track.orig_title, track.title);
        strcpy(track.orig_artist, track.artist);
        strcpy(track.orig_album, track.album);
        track.orig_title_truncated = track.title_truncated;
        track.orig_artist_truncated = track.artist_truncated;
        track.orig_album_truncated = track.album_truncated;
        track.lyric_shifted = true;
    }
    if (empty_title) {
        /* Explicit empty title clears retained track metadata when omitted. */
        if (!has_artist) { track.artist[0] = 0; track.artist_truncated = false; }
        if (!has_album) { track.album[0] = 0; track.album_truncated = false; }
        if (!has_duration) { track.duration = 0; track.has_duration = false; }
    } else if (text_new) {
        /* iAP2 NowPlayingUpdate is a delta and stock dio_manager
         * (onEvent_updateNowPlayingTrackInfo) retains omitted fields (validity
         * byte 0). Keep track.artist intact when omitted so CoverArt.matches()
         * agrees with DSI on same-artist track changes (e.g. Apple Music).
         * Clear album only when the artist changed (album is not matched by
         * CoverArt.java) to avoid carrying a stale album across artists. */
        if (artist_differs && !has_album) { track.album[0] = 0; track.album_truncated = false; }
        if ((artist_differs || album_differs) && !has_duration) {
            track.duration = 0;
            track.has_duration = false;
        }
    }
    if (has_item) track.item = item;
    if (has_title) {
        if (title[0] == 0) track.text_ts_ms = 0;
        else if (!track.title[0] || new_item) track.text_ts_ms = now_ms;
        strcpy(track.title, title);
        track.title_truncated = title_lossy;
    }
    if (has_artist) {
        strcpy(track.artist, artist);
        track.artist_truncated = artist_lossy;
    }
    if (has_album) {
        strcpy(track.album, album);
        track.album_truncated = album_lossy;
    }
    if (track.lyric_shifted &&
        strcmp(track.title, track.orig_title) == 0 &&
        strcmp(track.artist, track.orig_artist) == 0 &&
        (!track.orig_album[0] || strcmp(track.album, track.orig_album) == 0)) {
        clear_lyric_shift_locked();
    }
    if (has_duration) { track.duration = duration; track.has_duration = true; }
    bool refile = has_file && (track.expected_file != file ||
        (file >= 0 && arrivals[file].serial && !arrivals[file].bound &&
         arrivals[file].serial != track.transfer));
    bool standalone_file = has_file && !has_title && !has_artist && !has_item &&
                           !has_album && !has_duration && file >= 0;
    bool had_real_cover = was_claimed && !g_coverart.provisional && !track.carried_cover;
    bool after_initial_window = track.text_ts_ms != 0 && now_ms >= track.text_ts_ms &&
                                (now_ms - track.text_ts_ms) >= COVERART_EARLY_FILE_MS;
    if (refile) {
        if (standalone_file && (had_real_cover || after_initial_window))
            track.file_only_ts_ms = now_ms;
        else
            track.file_only_ts_ms = 0;
        track.expected_file = file;
        track.transfer = 0;
    } else if (standalone_file && file == track.expected_file &&
               (had_real_cover || after_initial_window)) {
        /* Standalone announcement reusing the already-decoded file ID before
         * the next track's metadata: arm the adoption window and clear
         * track.transfer (like refile) so the previous track's image is not
         * adopted if metadata arrives before a replacement transfer. */
        track.file_only_ts_ms = now_ms;
        track.transfer = 0;
    } else if (explicit_no_art) {
        track.file_only_ts_ms = 0;
    }
    bool carried_meta_changed = track.carried_cover && (album_differs || artist_differs) &&
                                !new_item && !lyric_title_shift && !lyric_header_restore &&
                                !lyric_partial_restore;
    bind_announced_file();
    if (new_item || relabel || refile || explicit_no_art || carried_meta_changed) {
        /* The published image stays valid while the track identity is unchanged,
         * or across a same-artist/same-album delta when iOS omits TLV 26 (no
         * new transfer because album artwork is unchanged; a delayed TLV 26
         * still replaces it via refile). Explicit empty TLV 26, empty title,
         * or a different artist/album/live-stream retires it. */
        bool keep = was_claimed && !explicit_no_art && !carried_meta_changed &&
                    track.title[0] && g_coverart.last_crc &&
                    (!text_new || keep_same_album);
        bool matched = !carried_meta_changed && cover_matches();
        if (keep_same_album && !matched) track.carried_cover = true;
        set_claim(keep || matched, relabel);
    }
    bool claimed = track.claimed;
    unsigned long long transfer = track.transfer;
    pthread_mutex_unlock(&worker_mutex);
    (void)transfer;
    /* Flags only, never the text. Explains every claim transition on the unit. */
    if (new_item || refile || explicit_no_art || claimed != was_claimed ||
        lyric_title_shift || lyric_header_restore)
        LOG_INFO(LOG_MODULE,
                 "NowPlaying id=%d/%d title=%d artist=%d alb=%d dur=%d file=%d lyric=%d shift=%d adopt=%d same_alb=%d text_new=%d new_item=%d transfer=%llu claimed=%d->%d",
                 has_item, same_id, has_title, has_artist, has_album, has_duration,
                 has_file ? file : -2, is_lyric_update,
                 lyric_title_shift ? 1 : (lyric_header_restore ? 2 : 0),
                 adopt_recent_file, same_album,
                 text_new, new_item, transfer, was_claimed, claimed);
    else if (is_lyric_update)
        LOG_DEBUG(LOG_MODULE,
                  "NowPlaying lyric relabel title=1 artist=%d claimed=%d",
                  has_artist, claimed);
    return false;
}

/* Dump raw JPEG for debugging */
static void dump_raw_jpeg(const uint8_t* data, size_t len, int index) {
    static const char* dump_dir = COVERART_DUMP_DIR;
    if (!dump_dir) return;

    if (!real_write) {
        real_write = (WriteFunc)dlsym(RTLD_NEXT, "write");
    }

    ensure_dir(dump_dir);

    char path[256];
    snprintf(path, sizeof(path), "%s/raw_%03d.jpg", dump_dir, index);

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        LOG_ERROR(LOG_MODULE, "Dump failed to open %s: %d", path, errno);
        return;
    }

    ssize_t written;
    if (real_write) {
        written = real_write(fd, data, len);
    } else {
        written = write(fd, data, len);
    }
    close(fd);

    if (written == (ssize_t)len) {
        LOG_INFO(LOG_MODULE, "Dumped JPEG #%d: %s (%zu bytes)", index, path, len);
    } else {
        LOG_ERROR(LOG_MODULE, "Dump write failed: %zd/%zu", written, len);
    }
}

/* Process and save artwork */
static int save_artwork(const uint8_t* data, size_t len, uint32_t generation, uint64_t owner) {
    if (!data || len < COVERART_MIN_BYTES || len > COVERART_MAX_BYTES) {
        return 0;
    }

    /* CRC check for deduplication */
    uint32_t crc = crc32_bytes(data, len);
    pthread_mutex_lock(&worker_mutex);
    bool current = generation == worker_generation && owner && owner == track.transfer;
    if (!current || crc == g_coverart.last_crc) {
        if (current) publish_decoded(owner);
        pthread_mutex_unlock(&worker_mutex);
        return current;
    }
    pthread_mutex_unlock(&worker_mutex);

    /* Dump raw JPEG if enabled */
    dump_raw_jpeg(data, len, g_coverart.images_found + 1);

    /* Decode image to RGB using stb_image */
    /* Reset global flip state in case other code modified it */
    stbi_set_flip_vertically_on_load(0);
#ifdef STBI_THREAD_LOCAL
    /* If thread-locals are enabled, a previous call in this thread to
     * stbi_set_flip_vertically_on_load_thread(1) would override the global.
     * Force thread-local flip off so our own flip logic is deterministic. */
    stbi_set_flip_vertically_on_load_thread(0);
#endif

    int src_w = 0, src_h = 0, channels = 0;
    if (!stbi_info_from_memory(data, (int)len, &src_w, &src_h, &channels) ||
        !coverart_image_dimensions_safe(src_w, src_h,
                                        COVERART_MAX_DIMENSION,
                                        COVERART_MAX_PIXELS)) {
        LOG_WARN(LOG_MODULE,
                 "Image dimensions rejected before decode (%dx%d, %d ch, %zu bytes)",
                 src_w, src_h, channels, len);
        return 0;
    }
    uint8_t* rgb = stbi_load_from_memory(data, (int)len, &src_w, &src_h, &channels, 3);

    if (!rgb || src_w <= 0 || src_h <= 0) {
        LOG_WARN(LOG_MODULE, "Image decode failed (len=%zu)", len);
        if (rgb) stbi_image_free(rgb);
        return 0;
    }

    /* Check EXIF orientation */
    int orientation = is_jpeg(data, len) ?
                      coverart_jpeg_orientation(data, len) : 0;

    /*
     * IMPORTANT: Do not apply a default vertical flip.
     *
     * stb_image returns scanlines in the conventional top-to-bottom order,
     * which is what our downstream consumer expects. A previous implementation
     * flipped by default, which produced upside-down cover art once stb_image's
     * own flip state was made deterministic.
     *
     * Support EXIF orientations 3 (180 deg), 4 (flip vertical), 6 (90 deg CW),
     * and 8 (90 deg CCW); default (1/0) is unrotated top-to-bottom.
     */
    LOG_INFO(LOG_MODULE, "Decoded: %dx%d, %d ch, %zu bytes, orient=%d",
             src_w, src_h, channels, len, orientation);

    /* Resize to output size */
    uint8_t* resized = (uint8_t*)malloc(OUTPUT_WIDTH * OUTPUT_HEIGHT * 3);
    if (!resized) {
        stbi_image_free(rgb);
        return 0;
    }

    resize_rgb_contain(rgb, src_w, src_h, resized, OUTPUT_WIDTH, OUTPUT_HEIGHT, orientation);
    stbi_image_free(rgb);

    /* Encode as PNG */
    uint8_t* png = NULL;
    size_t png_len = 0;

    if (build_png(resized, OUTPUT_WIDTH, OUTPUT_HEIGHT, &png, &png_len) != 0) {
        free(resized);
        LOG_ERROR(LOG_MODULE, "PNG encode failed");
        return 0;
    }
    free(resized);

    /* A slow decode from a retired Identify generation must never overwrite
     * or notify the new session. Reset and publication share this lock. */
    pthread_mutex_lock(&worker_mutex);
    current = generation == worker_generation && owner && owner == track.transfer;
    pthread_mutex_unlock(&worker_mutex);
    if (!current) {
        free(png);
        return 0;
    }

    int staged = stage_png_file(png, png_len);
    free(png);
    pthread_mutex_lock(&worker_mutex);
    if (generation != worker_generation || !owner || owner != track.transfer) {
        if (staged == 0) unlink(staging_path);
        pthread_mutex_unlock(&worker_mutex);
        return 0;
    }
    if (staged == 0 && publish_png_file(crc) == 0) {
        g_coverart.last_crc = crc;
        /* iOS sends a generic single-channel placeholder ahead of the real
         * artwork of a new track. Mark it so the consumer can wait for the
         * real image before replacing what it shows. */
        g_coverart.provisional = channels == 1;
        g_coverart.images_found++;
        LOG_INFO(LOG_MODULE, "Saved PNG #%d: %s (%zu bytes)",
                 g_coverart.images_found, COVERART_FILE, png_len);

        /* Write bus notification for Java watcher */
        publish_decoded(owner);
    } else {
        LOG_ERROR(LOG_MODULE, "Failed to write artwork");
    }

    pthread_mutex_unlock(&worker_mutex);
    return 1;
}

/* Check buffer for complete image */
static int maybe_handle_image(const uint8_t* data, size_t size, uint32_t generation, uint64_t owner) {
    if (!data || size < COVERART_MIN_BYTES || size > COVERART_MAX_BYTES) {
        return 0;
    }

    if (is_jpeg(data, size) || is_png(data, size)) {
        LOG_DEBUG(LOG_MODULE, "Found image: %zu bytes", size);
        return save_artwork(data, size, generation, owner);
    }
    return 0;
}

/* ============================================================
 * Async cover-art worker
 *
 * Decoding a 150 KB JPEG + resize + PNG encode + file write takes
 * ~50-100 ms.  When this runs synchronously on the recv()/read() hook
 * thread, every concurrent iAP2 packet on the same connection waits.
 * During CarPlay handshake that's enough latency to cause iOS to retry
 * frames (and sometimes give up on the first connect attempt).
 *
 * Strategy: complete the artwork file transfer on the recv thread, move
 * its bytes into a 1-slot pending queue, signal a worker. Recv thread
 * returns immediately.  Worker runs save_artwork off-line.
 *
 * Coalescing: if a new image arrives while the previous is still being
 * processed, we drop the older pending one — only the most recent
 * artwork matters anyway (rapid track skips).
 * ============================================================ */

/* Receive-callback quiescence.  Unregistering a function pointer alone is not
 * enough: a concurrent NmeTransport::Recv may already have copied the old
 * pointer.  The enter/leave count lets shutdown wait before freeing stream
 * buffers. */
static pthread_once_t coverart_init_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t runtime_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t runtime_cond = PTHREAD_COND_INITIALIZER;
static int runtime_initialized = 0;      /* guarded by runtime_mutex */
static int runtime_shutting_down = 0;    /* guarded by runtime_mutex */
static int runtime_callbacks = 0;        /* guarded by runtime_mutex */

static void coverart_deadline_after_ms(struct timespec* deadline, long ms) {
    clock_gettime(CLOCK_REALTIME, deadline);
    deadline->tv_sec += ms / 1000L;
    deadline->tv_nsec += (ms % 1000L) * 1000000L;
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_sec++;
        deadline->tv_nsec -= 1000000000L;
    }
}

static void* coverart_worker_main(void* arg) {
    (void)arg;
    while (1) {
        uint8_t* data;
        size_t len;
        uint32_t generation;

        pthread_mutex_lock(&worker_mutex);
        while (!pending_data && !worker_shutdown) {
            pthread_cond_wait(&worker_cond, &worker_mutex);
        }
        if (worker_shutdown && !pending_data) {
            pthread_mutex_unlock(&worker_mutex);
            break;
        }
        data = pending_data;
        len = pending_len;
        generation = pending_generation;
        uint64_t owner = pending_owner;
        pending_data = NULL;
        pending_len = 0;
        pthread_mutex_unlock(&worker_mutex);

        if (data) {
            if (len) {
                if (!maybe_handle_image(data, len, generation, owner)) {
                    pthread_mutex_lock(&worker_mutex);
                    if (generation == worker_generation && owner == track.transfer) {
                        track.transfer = 0;
                        bind_announced_file();
                    }
                    pthread_mutex_unlock(&worker_mutex);
                }
            } else {
                pthread_mutex_lock(&worker_mutex);
                if(generation==worker_generation) {
                    g_coverart.last_crc=0;
                    g_coverart.provisional = false;
                    unlink(COVERART_FILE);
                    if (g_coverart.image_path[0]) unlink(g_coverart.image_path);
                    g_coverart.image_path[0] = 0;
                    track.decoded_transfer = 0;
                    track.claimed = false;
                }
                pthread_mutex_unlock(&worker_mutex);
            }
            free(data);
        }
    }
    pthread_mutex_lock(&worker_mutex);
    worker_exited = 1;
    pthread_cond_broadcast(&worker_cond);
    pthread_mutex_unlock(&worker_mutex);
    return NULL;
}

/* Hand off image bytes to the worker.  Takes ownership of `data` —
 * worker frees it.  The worker is created lazily for the first complete
 * image.  Never fall back to inline decode: this function is called from the
 * stock NmeIAP2Link receive thread and blocking it can wedge the session. */
static void queue_image_locked(uint8_t *data, size_t len, uint64_t owner) {
    if (!worker_started) {
        worker_exited = 0;
        int create_rc = pthread_create(&worker_thread, NULL, coverart_worker_main, NULL);
        if (create_rc != 0) {
            LOG_ERROR(LOG_MODULE,
                      "Failed to start lazy cover-art worker rc=%d; dropping image to protect iAP2 receive thread",
                      create_rc);
            if (owner == track.transfer) track.transfer = 0;
            free(data);
            return;
        }
        worker_started = 1;
    }

    if (pending_data) {
        /* Coalesce — drop the older pending image, latest wins. */
        free(pending_data);
    }
    pending_data = data;
    pending_len = len;
    pending_generation = worker_generation;
    pending_owner = owner;
    pthread_cond_signal(&worker_cond);
}

/* Called with recv_mutex held. The token came from the beginning of the file,
 * so neither a delayed final chunk nor a slow decode can relabel the image. */
static void enqueue_complete_image(uint8_t *data, size_t len) {
    int file = g_recv_stream.last_image_file;
    uint64_t transfer = g_recv_stream.last_image_transfer;
    pthread_mutex_lock(&worker_mutex);
    if (!worker_shutdown && transfer && transfer == track.transfer) {
        queue_image_locked(data, len, transfer);
    } else if (!worker_shutdown && transfer && arrivals[file].serial == transfer &&
               !arrivals[file].bound && item_epoch - arrivals[file].epoch <= 1) {
        drop_early_image();
        early_data = data;
        early_file = file;
        early_len = len;
        early_transfer = transfer;
    } else {
        free(data);
    }
    pthread_mutex_unlock(&worker_mutex);
}

/* NmeTransport::Recv seam — the sole cover-art input.  Fed by the framework's
 * Recv interposition (coverart_on_transport_recv).  Logs the first confirmed
 * FF 5A stream once so an on-unit run can verify the seam carries link frames. */
static void handle_recv_stream(const uint8_t* buf, size_t len) {
    if (!buf || len == 0) return;

    pthread_mutex_lock(&recv_mutex);
    uint8_t* process_buf = NULL;
    size_t process_len = 0;
    coverart_stream_stats_t previous = g_recv_stream.stats;
    coverart_stream_feed(&g_recv_stream, buf, len, &process_buf, &process_len);
    int confirmed = g_recv_stream.confirmed;
    uint32_t generation = recv_generation;

    /* Bounded metadata-only diagnostics, emitted through the asynchronous
     * logger. No image/control payload capture or receive-thread file I/O. */
    static uint32_t stats_generation;
    static unsigned stats_reports;
    static unsigned anom_reports;
    const coverart_stream_stats_t *stats = &g_recv_stream.stats;
    if (stats_generation != generation) {
        stats_generation = generation; stats_reports = 0; anom_reports = 0;
    }
    if (anom_reports < 16 &&
        (stats->rejected_setups != previous.rejected_setups ||
         stats->gaps != previous.gaps ||
         stats->bad_checksum != previous.bad_checksum)) {
        ++anom_reports;
        LOG_WARN(LOG_MODULE,
                 "RX anomaly file=%u op=%02x setup_type=%u rejected=%u gaps=%u checksum=%u pending=%u",
                 stats->file, stats->op, stats->setup_type,
                 (unsigned)stats->rejected_setups, (unsigned)stats->gaps,
                 (unsigned)stats->bad_checksum, (unsigned)g_recv_stream.pending_bytes);
    }
    if (stats_reports < 64 &&
        (stats->setups != previous.setups || stats->starts != previous.starts ||
         stats->completed != previous.completed ||
         (stats->packets != previous.packets &&
          (stats->packets <= 12 || (stats->packets >> 7) != (previous.packets >> 7))))) {
        ++stats_reports;
        LOG_INFO(LOG_MODULE,
                 "RX packets=%u ctrl=%02x seq=%u next=%u session=%u kind=%u file=%u op=%02x "
                 "setup=%u len=%u prefix=%016llx type=%u rejected=%u start=%u complete=%u gaps=%u old=%u checksum=%u pending=%u",
                 (unsigned)stats->packets, stats->control, stats->seq, g_recv_stream.next_seq,
                 stats->session, stats->session_kind, stats->file, stats->op,
                 (unsigned)stats->setups, stats->setup_len,
                 (unsigned long long)stats->setup_prefix, stats->setup_type,
                 (unsigned)stats->rejected_setups,
                 (unsigned)stats->starts, (unsigned)stats->completed,
                 (unsigned)stats->gaps, (unsigned)stats->old_packets,
                 (unsigned)stats->bad_checksum, (unsigned)g_recv_stream.pending_bytes);
    }

    static int seam_confirmed = 0; /* guarded by recv_mutex */
    if (confirmed && !seam_confirmed) {
        seam_confirmed = 1;
        LOG_INFO(LOG_MODULE, "NmeTransport::Recv seam confirmed (FF 5A) — cover art live");
    }

    if (process_buf) {
        enqueue_complete_image(process_buf, process_len);
    }
    /* Preserve completion order through enqueue: a delayed older callback
     * cannot replace the newer pending image from a concurrent Recv. */
    pthread_mutex_unlock(&recv_mutex);
}

static int coverart_callback_enter(void) {
    int allowed;

    pthread_mutex_lock(&runtime_mutex);
    allowed = runtime_initialized && !runtime_shutting_down;
    if (allowed) runtime_callbacks++;
    pthread_mutex_unlock(&runtime_mutex);
    return allowed;
}

static void coverart_callback_leave(void) {
    pthread_mutex_lock(&runtime_mutex);
    if (runtime_callbacks > 0) runtime_callbacks--;
    if (runtime_shutting_down && runtime_callbacks == 0)
        pthread_cond_broadcast(&runtime_cond);
    pthread_mutex_unlock(&runtime_mutex);
}

void coverart_wireless_file(const uint8_t *data,size_t length) {
    if(!data||!length||length>65535||!coverart_callback_enter())return;
    pthread_mutex_lock(&recv_mutex);
    if(length>=12&&data[1]==4&&!read_be64(data+2)&&read_be16(data+10)==2) {
        uint8_t file = data[0];
        /* Clear only this file_id so a concurrent transfer for the next track
         * survives an explicit 0-byte artwork Setup for an older/other file_id. */
        coverart_stream_clear_file(&g_recv_stream, file);
        pthread_mutex_lock(&worker_mutex);
        memset(&arrivals[file], 0, sizeof(arrivals[file]));
        if (early_data && early_file == file) drop_early_image();
        if (track.expected_file == (int)file ||
            (track.expected_file < 0 && !track.carried_cover)) {
            uint8_t *clear = malloc(1);
            if (clear) {
                ++recv_generation;
                worker_generation = recv_generation;
                track.transfer = 0;
                track.decoded_transfer = 0;
                track.file_only_ts_ms = 0;
                /* A following file can coalesce the queued disk cleanup. Clear the
                 * sticky state now so the previous image cannot survive that race. */
                track.claimed = false;
                track.carried_cover = false;
                write_coverart_notify(0);
                queue_image_locked(clear, 0, 0);
            }
        }
        pthread_mutex_unlock(&worker_mutex);
        pthread_mutex_unlock(&recv_mutex);coverart_callback_leave();return;
    }
    uint8_t *image=NULL;size_t size=0;
    uint32_t prev_rejected = g_recv_stream.stats.rejected_setups;
    coverart_stream_file(&g_recv_stream,data,length,&image,&size);
    if (g_recv_stream.stats.rejected_setups != prev_rejected) {
        static unsigned wl_reject_logs = 0;
        if (wl_reject_logs < 16) {
            ++wl_reject_logs;
            LOG_WARN(LOG_MODULE,
                     "wireless FileTransfer rejected file=%u op=%02x setup_len=%u setup_type=%u total_rejected=%u",
                     g_recv_stream.stats.file, g_recv_stream.stats.op,
                     g_recv_stream.stats.setup_len, g_recv_stream.stats.setup_type,
                     (unsigned)g_recv_stream.stats.rejected_setups);
        }
    }
    if (image) enqueue_complete_image(image, size);
    pthread_mutex_unlock(&recv_mutex);coverart_callback_leave();
}

/* Sink declared by the module def (on_transport_recv).  Called for every
 * NmeTransport::Recv delivery.  (The framework logs the first
 * delivery's ret + leading bytes for on-unit seam validation.) */
static void coverart_on_transport_recv(const uint8_t* data, unsigned int len) {
    if (!coverart_callback_enter()) return;
    handle_recv_stream(data, (size_t)len);
    coverart_callback_leave();
}

/* Session-boundary reset (module def's on_transport_recv_reset).  Framework
 * calls this on a new Identify so a JPEG left half-reassembled by a prior
 * session's disconnect can't concatenate into the next.  dio_manager is spawned per
 * phone connect so the stream is normally fresh per process anyway; this is
 * belt-and-suspenders for any future single-process multi-session transport.
 * Pending and in-progress decodes are generation-checked before publication. */
static void coverart_reset_recv_stream(void) {
    if (!coverart_callback_enter()) return;
    pthread_mutex_lock(&recv_mutex);
    coverart_stream_reset(&g_recv_stream);
    ++recv_generation;
    pthread_mutex_lock(&worker_mutex);
    worker_generation = recv_generation;
    if (track.claimed) write_coverart_notify(0);
    ++item_epoch;
    memset(&track, 0, sizeof(track));
    track.expected_file = -1;
    memset(arrivals, 0, sizeof(arrivals));
    free(early_data);
    early_data = NULL;
    g_coverart.last_crc = 0;
    g_coverart.provisional = false;
    free(pending_data); pending_data = NULL; pending_len = 0;
    pthread_mutex_unlock(&worker_mutex);
    pthread_mutex_unlock(&recv_mutex);
    coverart_callback_leave();
}

/* Resolve write() once from the lazy runtime init (used for PNG output). */
static void coverart_resolve_syms(void) {
    if (!real_write) real_write = (WriteFunc)dlsym(RTLD_NEXT, "write");
}

static void coverart_runtime_init_once(void) {
    /* Only dio_manager owns the Cinemo CarPlay transport.  Inherited helper
     * processes remain completely inert: no sink, no symbol resolution and,
     * most importantly, no pthread. */
    if (!hook_process_is_dio_manager()) return;

    coverart_resolve_syms();

    pthread_mutex_lock(&runtime_mutex);
    runtime_shutting_down = 0;
    runtime_initialized = 1;
    pthread_mutex_unlock(&runtime_mutex);

    LOG_INFO(LOG_MODULE,
             "Cover art runtime initialized lazily (NmeTransport::Recv seam; worker deferred)");
}

static void coverart_runtime_shutdown(void);

static void coverart_runtime_init(void) {
    pthread_once(&coverart_init_once, coverart_runtime_init_once);
}

/* The Now Playing control message identifies the artwork file on the separate transfer session. */
static const uint16_t coverart_messages[] = { IAP2_MSG_NOW_PLAYING_UPDATE };
const hook_module_def_t coverart_module_def = {
    .name = "coverart",
    .priority = HOOK_PRIORITY_LOW,
    .msg_filter = coverart_messages,
    .msg_filter_count = 1,
    .on_message = coverart_now_playing,
    .on_init = coverart_runtime_init,
    .on_shutdown = coverart_runtime_shutdown,
    .on_transport_recv = coverart_on_transport_recv,
    .on_transport_recv_reset = coverart_reset_recv_stream,
    .on_file_transfer = coverart_wireless_file
};

static void coverart_runtime_shutdown(void) {
    pthread_t thread_to_join;
    int join_worker = 0;
    int callbacks_quiesced = 0;
    int worker_quiesced = 1;
    int wait_rc = 0;
    struct timespec deadline;

    /* The taps stay declared in the module def for the life of the process;
     * runtime_shutting_down below is what actually stops them.  It always was:
     * the old unregister could not stop a caller which had already copied the
     * function pointer, so the callback drain was the real barrier. */
    pthread_mutex_lock(&runtime_mutex);
    if (!runtime_initialized) {
        pthread_mutex_unlock(&runtime_mutex);
        return;
    }
    if (runtime_shutting_down) {
        pthread_mutex_unlock(&runtime_mutex);
        return;
    }
    runtime_shutting_down = 1;
    coverart_deadline_after_ms(&deadline, COVERART_CALLBACK_DRAIN_MS);
    while (runtime_callbacks != 0 && wait_rc != ETIMEDOUT)
        wait_rc = pthread_cond_timedwait(&runtime_cond, &runtime_mutex,
                                         &deadline);
    callbacks_quiesced = (runtime_callbacks == 0);
    pthread_mutex_unlock(&runtime_mutex);

    if (!callbacks_quiesced)
        LOG_WARN(LOG_MODULE,
                 "cover-art callback drain exceeded %d ms; preserving buffers for process-exit reclaim",
                 COVERART_CALLBACK_DRAIN_MS);

    /* Tell the worker to exit and drop an unprocessed coalesced image.  A
     * decode already in progress is allowed to finish and publish while the
     * framework bus is still alive; pthread_join then gives a hard lifetime
     * boundary before this shared object's text can be unloaded. */
    pthread_mutex_lock(&worker_mutex);
    worker_shutdown = 1;
    free(early_data);
    early_data = NULL;
    if (pending_data) {
        free(pending_data);
        pending_data = NULL;
        pending_len = 0;
    }
    pthread_cond_signal(&worker_cond);
    if (worker_started) {
        thread_to_join = worker_thread;
        worker_quiesced = worker_exited;
        wait_rc = 0;
        coverart_deadline_after_ms(&deadline, COVERART_WORKER_DRAIN_MS);
        while (!worker_exited && wait_rc != ETIMEDOUT)
            wait_rc = pthread_cond_timedwait(&worker_cond, &worker_mutex,
                                             &deadline);
        worker_quiesced = worker_exited;
        join_worker = worker_quiesced;
    }
    pthread_mutex_unlock(&worker_mutex);

    if (join_worker) {
        int join_rc = pthread_join(thread_to_join, NULL);
        if (join_rc != 0)
            LOG_ERROR(LOG_MODULE, "cover-art worker pthread_join failed rc=%d", join_rc);
    } else if (!worker_quiesced) {
        LOG_WARN(LOG_MODULE,
                 "cover-art worker drain exceeded %d ms; process-exit cleanup will reclaim it",
                 COVERART_WORKER_DRAIN_MS);
    }

    pthread_mutex_lock(&worker_mutex);
    if (worker_quiesced) worker_started = 0;
    pthread_mutex_unlock(&worker_mutex);

    /* No callback or worker can touch the reassembler now.  Detach its
     * buffers under the stream lock, then free outside the critical section. */
    if (!callbacks_quiesced) goto finish;
    pthread_mutex_lock(&recv_mutex);
    coverart_stream_dispose(&g_recv_stream);
    pthread_mutex_unlock(&recv_mutex);

    LOG_INFO(LOG_MODULE, "Cleanup: recv_bytes seam, images=%d",
             g_coverart.images_found);

finish:
    pthread_mutex_lock(&runtime_mutex);
    runtime_initialized = 0;
    pthread_cond_broadcast(&runtime_cond);
    pthread_mutex_unlock(&runtime_mutex);
}
