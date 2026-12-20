/*
 * CarPlay Hook Framework - Common Types and Utilities
 *
 * Copyright (c) 2024-2026 LuKa (@LuKa_dev)
 */

#ifndef CARPLAY_COMMON_H
#define CARPLAY_COMMON_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dlfcn.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <pthread.h>
#include <time.h>

/* The hook is built with -fvisibility=hidden.  Only genuine LD_PRELOAD
 * boundaries carry this marker, and the linker version script applies a
 * second exact-name allowlist.  Internal helpers therefore cannot accidentally
 * preempt a same-named symbol in dio_manager or one of its libraries. */
#if defined(__GNUC__)
#define HOOK_EXPORT __attribute__((visibility("default")))
#else
#define HOOK_EXPORT
#endif

#ifdef __QNX__
#include <sys/neutrino.h>
#endif

/* Boolean type */
#ifndef __cplusplus
#include <stdbool.h>
#endif

/* The owner helper sets this before exec. Flags alone must not turn a wired
 * DIO into a paired receiver, or enable legacy AES streams in a wireless DIO. */
static inline int cp_dio_owner_is_wireless(void) {
    const char *mode = getenv("CARPLAY_DIO_OWNER_MODE");
    return mode && !strcmp(mode, "wireless");
}

/* In wireless owner mode, core wireless features (pairing, video/media,
 * audio/MainHigh-102, AltScreen) are enabled by default unless explicitly
 * disabled with "=0" for isolated tests or diagnostics. Wired mode is always 0. */
static inline int cp_wireless_feature_enabled(const char *env_name) {
    const char *flag;
    if (!cp_dio_owner_is_wireless()) return 0;
    flag = env_name ? getenv(env_name) : NULL;
    return !(flag && !strcmp(flag, "0"));
}

/* Result codes */
typedef enum {
    HOOK_OK = 0,
    HOOK_ERR_INIT = -1,
    HOOK_ERR_PARAM = -2,
    HOOK_ERR_MEMORY = -3,
    HOOK_ERR_IO = -4,
    HOOK_ERR_NOT_FOUND = -5,
    HOOK_ERR_BUSY = -6
} hook_result_t;

/* Hook priority (lower = earlier) */
typedef enum {
    HOOK_PRIORITY_FIRST = 0,
    HOOK_PRIORITY_HIGH = 25,
    HOOK_PRIORITY_NORMAL = 50,
    HOOK_PRIORITY_LOW = 75,
    HOOK_PRIORITY_LAST = 100
} hook_priority_t;

/* Message direction */
typedef enum {
    MSG_DIR_INCOMING = 0,   /* From iPhone to HU (decode path) */
    MSG_DIR_OUTGOING = 1    /* From HU to iPhone (encode/send path) */
} msg_direction_t;

/* Portable strcasestr for QNX 6.5 */
static inline char* cp_strcasestr(const char* haystack, const char* needle) {
    if (!haystack || !needle) return NULL;
    if (!*needle) return (char*)haystack;
    size_t needle_len = strlen(needle);
    for (; *haystack; haystack++) {
        if (strncasecmp(haystack, needle, needle_len) == 0) {
            return (char*)haystack;
        }
    }
    return NULL;
}

/* Binary read helpers (big-endian) */
static inline uint16_t read_be16(const uint8_t* p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}

static inline uint32_t read_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint64_t read_be64(const uint8_t* p) {
    return ((uint64_t)read_be32(p) << 32) | (uint64_t)read_be32(p + 4);
}

/* Binary write helpers (big-endian) */
static inline void write_be16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xFF);
    p[1] = (uint8_t)(v & 0xFF);
}

static inline void write_be32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFF);
    p[1] = (uint8_t)((v >> 16) & 0xFF);
    p[2] = (uint8_t)((v >> 8) & 0xFF);
    p[3] = (uint8_t)(v & 0xFF);
}

static inline void write_be64(uint8_t* p, uint64_t v) {
    write_be32(p, (uint32_t)(v >> 32));
    write_be32(p + 4, (uint32_t)(v & 0xFFFFFFFF));
}

/* Safe string copy */
static inline void safe_strcpy(char* dst, const char* src, size_t dst_size) {
    if (!dst || dst_size == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t src_len = strlen(src);
    size_t copy_len = (src_len < dst_size - 1) ? src_len : dst_size - 1;
    memcpy(dst, src, copy_len);
    dst[copy_len] = '\0';
}

/* Current timestamp in milliseconds */
static inline uint64_t get_timestamp_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* Raw transport-receive seam (cover art).
 * The framework interposes NmeTransport::Recv(NmeArray<uchar>&) — the symmetric
 * pair to NmeTransport::Send — and hands each freshly received link buffer to
 * every module that declares on_transport_recv.  Lets cover art tap the Cinemo
 * transport directly instead of globally interposing libc read()/recv().
 * on_transport_recv_reset fires on a new Identify (IAP2_MSG_IDENTIFY_START) so
 * a sink can drop state half-reassembled by a prior session. */
typedef void (*hook_transport_recv_sink_t)(const uint8_t* data, unsigned int len);
typedef void (*hook_transport_recv_reset_t)(void);

/* True if the current process is dio_manager (reads /proc/self/cmdline).  Used to gate
 * per-process resources (bus connector, cover-art worker) so the LD_PRELOAD-inheriting
 * helper processes dio fork/execs load the hook inert instead of each spawning threads. */
int hook_process_is_dio_manager(void);

/* Strict-aliasing-safe dlsym assignment for object and function pointers (C99). */
#define HOOK_LOAD_SYM(dst, handle, name) do { \
    void *hook_sym_tmp_ = dlsym((handle), (name)); \
    (void)sizeof(char[sizeof(dst) == sizeof(hook_sym_tmp_) ? 1 : -1]); \
    memcpy(&(dst), &hook_sym_tmp_, sizeof(dst)); \
} while (0)

#endif /* CARPLAY_COMMON_H */
