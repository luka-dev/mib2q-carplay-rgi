/*
 * CarPlay Hook Framework - Implementation
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

/* This file deliberately includes no module header.  Modules reach the
 * framework through hook_module_def_t; the framework reaches them only through
 * hook_module_table (hook/main.c). */
#include "hook_framework.h"
#include "state_trace.h"

#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <net/if.h>

DEFINE_LOG_MODULE(HOOK);

#include "../wireless/iap2_semantic.h"
#define SEMANTIC_QUEUE_CAP 64u
static pthread_mutex_t semantic_rx=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t semantic_tx=PTHREAD_MUTEX_INITIALIZER;
static struct { uint8_t bytes[512];size_t length; } semantic_queue[SEMANTIC_QUEUE_CAP];
static unsigned semantic_head,semantic_count;
static int semantic_active;
static unsigned semantic_location;
static uint16_t semantic_msgid(const uint8_t *frame, size_t size) {
    return (frame && size >= 6) ? (uint16_t)(((uint16_t)frame[4] << 8) | frame[5]) : 0;
}
static hook_result_t semantic_send(const uint8_t *frame,size_t size) {
    pthread_mutex_lock(&semantic_tx);
    if(!semantic_active||!frame||!size||size>512){pthread_mutex_unlock(&semantic_tx);return HOOK_ERR_IO;}
    if(semantic_count==SEMANTIC_QUEUE_CAP) {
        /* Never let periodic GPS/NMEA (0xFFFB) starve telephony or RGI commands:
         * drop incoming GPS when full, or evict the oldest queued 0xFFFB for control frames. */
        if(semantic_msgid(frame,size)==0xfffbu) {
            pthread_mutex_unlock(&semantic_tx);return HOOK_ERR_IO;
        }
        unsigned evicted=SEMANTIC_QUEUE_CAP;
        for(unsigned k=0;k<semantic_count;++k) {
            unsigned idx=(semantic_head+k)%SEMANTIC_QUEUE_CAP;
            if(semantic_msgid(semantic_queue[idx].bytes,semantic_queue[idx].length)==0xfffbu) {
                evicted=k;
                break;
            }
        }
        if(evicted==SEMANTIC_QUEUE_CAP){pthread_mutex_unlock(&semantic_tx);return HOOK_ERR_IO;}
        for(unsigned k=evicted;k+1<semantic_count;++k) {
            unsigned dst=(semantic_head+k)%SEMANTIC_QUEUE_CAP;
            unsigned src=(semantic_head+k+1)%SEMANTIC_QUEUE_CAP;
            semantic_queue[dst]=semantic_queue[src];
        }
        --semantic_count;
    }
    unsigned i=(semantic_head+semantic_count)%SEMANTIC_QUEUE_CAP;
    memcpy(semantic_queue[i].bytes,frame,size);semantic_queue[i].length=size;++semantic_count;
    pthread_mutex_unlock(&semantic_tx);return HOOK_OK;
}

#define MAX_MODULES 24
#define INJECT_QUEUE_CAPACITY 16
#define INJECT_FRAME_CAPACITY 512
#define INJECT_SHUTDOWN_WAIT_MS 500
/* True only for the main dio_manager process.  dio_manager exec()s helper processes that
 * inherit the LD_PRELOAD; each loads the hook and, on its first hooked call, would open its
 * OWN connection to Java's single-accept bus (127.0.0.1:19810).  Those competing connects
 * churn the server (Java keeps only the last) and steal it from dio_manager — where iAP2 +
 * libairplay + the cover-art tap actually run — so RGI/cover-art frames from dio_manager's
 * connection are silently dropped.  Gate the bus to dio_manager only.  Fail-open if /proc is
 * unreadable (unchanged behaviour).  Cached per PID so 60 Hz callers (cursor_magnet) never
 * re-open /proc/self/cmdline on every frame. */
int hook_process_is_dio_manager(void) {
    static pid_t cached_pid = -1;
    static int cached_val = 1;
    pid_t pid = getpid();
    if (cached_pid == pid) return cached_val;
    char buf[256];
    int fd = open("/proc/self/cmdline", O_RDONLY);
    int n, res = 1;
    if (fd >= 0) {
        n = (int)read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n > 0) {
            buf[n] = 0;
            res = strstr(buf, "dio_manager") != NULL;
        }
    }
    cached_val = res;
    cached_pid = pid;
    return res;
}

struct hook_module {
    hook_module_def_t def;
    bool active;
};

/* Framework state */
static struct {
    hook_module_t modules[MAX_MODULES];
    int module_count;
    hook_context_t ctx;
    pthread_mutex_t lock;
    bool initialized;
    bool shutting_down;
    volatile bool bus_started;
    volatile bool bus_disabled;
    bool bus_starting;
    uint64_t bus_retry_after_ms;

    /* Live dio-owned ICinemoIAP, retained once by the hook.  Captured at the
     * real dio -> libNmeSDK CinemoCreateIAP PLT boundary. */
    void* cinemo_iap;
    int cinemo_iap_owner_pid;

    /* Per-session carplay0 carrier readiness tracking (IFF_UP vs IFF_RUNNING).
     * devnp-usbdnet.so sets IFF_RUNNING (0x40) only after usbdif_iface_detected
     * (SET_INTERFACE on the NCM data interface); until then io-pkt returns
     * ENETDOWN (250) to mdnsd multicast announcements on carplay0. */
    uint64_t ncm_identify_start_ms;
    uint64_t ncm_last_poll_ms;
    bool ncm_carrier_running_seen;
    bool ncm_carrier_warned_not_running;
    bool ncm_airplay_info_seen;

    /* Function pointers (only the Cinemo NME seams we actually act on).
     * write/writev/MsgSend/MsgSendv were interposed but did nothing except
     * pass through — pure liability (a dlsym miss made them return -1 and fail
     * a real write mid-handshake). Removed. */
    int (*real_decode)(void*, const uint8_t*, int);
    int (*real_encode)(const void*, void*);
    int (*real_transport_send)(void*, const uint8_t*, unsigned int, unsigned int*);
    /* NmeTransport::Recv(NmeArray<uchar>&) — narrow cover-art receive seam
     * (symmetric to real_transport_send). */
    int (*real_transport_recv)(void*, void*);
    int (*real_cinemo_create_iap)(void*);
    int (*real_iap_addref)(void*);
    int (*real_iap_release)(void*);
    int (*real_iap_send_iap2)(void*, int, const void*, int);
} g_fw = {
    .initialized = false,
    .shutting_down = false,
    .bus_started = false,
    .bus_disabled = false
};

/* ICinemoIAP::SendIAP2 is a synchronous stock call with no timeout.  It must
 * never run on NmeTransport's thread, the 1 Hz bus timer, or an ELF destructor:
 * a stuck Cinemo call on any of those paths used to make bus_shutdown() join a
 * non-returning thread and SI eventually reported TIMEOUT_WATCHDOG.  A single
 * process-lifetime worker contains that risk.  The queue stores only immutable
 * frame bytes plus the captured session generation; the worker acquires its own
 * transient COM ref immediately before the stock call. */
typedef struct inject_item_s {
    uint8_t frame[INJECT_FRAME_CAPACITY];
    uint16_t len;
    uint8_t link_session;
    uint32_t generation;
} inject_item_t;

static pthread_mutex_t g_inject_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_inject_cond = PTHREAD_COND_INITIALIZER;
static pthread_t g_inject_tid;
static inject_item_t g_inject_queue[INJECT_QUEUE_CAPACITY];
static unsigned int g_inject_head;
static unsigned int g_inject_tail;
static unsigned int g_inject_count;
static bool g_inject_created;
static bool g_inject_shutdown;
static bool g_inject_exited;

static pthread_once_t g_fw_lock_once = PTHREAD_ONCE_INIT;
static pthread_once_t g_modules_once = PTHREAD_ONCE_INIT;

static void init_fw_lock_once(void) {
    pthread_mutex_init(&g_fw.lock, NULL);
}

static void ensure_fw_lock_init(void) {
    pthread_once(&g_fw_lock_once, init_fw_lock_once);
}

/* Nothing here may run from an ELF constructor.  On QNX 6.5 the old module
 * constructors reached LOG_INFO, whose lazy logger created a pthread while
 * ldqnx still owned the loader lock.  Register modules only after a real
 * Cinemo call proves that dio_manager and all dependencies are live. */
static void init_modules_once(void) {
    size_t i;
    for (i = 0; i < hook_module_table_count; i++) {
        const hook_module_def_t* def = hook_module_table[i];
        if (!def) continue;
        hook_framework_register_module(def);
        if (def->on_init) def->on_init();
    }
}

/* Reverse table order, so a module always tears down before the ones it was
 * initialised after.  Runs before the injection worker and the bus stop, which
 * is what lets a module still publish a final bus message here. */
static void shutdown_modules(void) {
    size_t i;
    for (i = hook_module_table_count; i-- > 0;) {
        const hook_module_def_t* def = hook_module_table[i];
        if (def && def->on_shutdown) def->on_shutdown();
    }
}

static void inject_deadline_after_ms(struct timespec* deadline, long ms) {
    clock_gettime(CLOCK_REALTIME, deadline);
    deadline->tv_sec += ms / 1000L;
    deadline->tv_nsec += (ms % 1000L) * 1000000L;
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_sec++;
        deadline->tv_nsec -= 1000000000L;
    }
}

static bool inject_worker_sleep_ms(long ms) {
    struct timespec deadline;
    int wait_rc = 0;
    bool shutdown;

    inject_deadline_after_ms(&deadline, ms);
    pthread_mutex_lock(&g_inject_lock);
    while (!g_inject_shutdown && wait_rc != ETIMEDOUT) {
        wait_rc = pthread_cond_timedwait(&g_inject_cond, &g_inject_lock, &deadline);
        if (wait_rc != 0 && wait_rc != ETIMEDOUT && wait_rc != EINTR) break;
    }
    shutdown = g_inject_shutdown;
    pthread_mutex_unlock(&g_inject_lock);
    return !shutdown;
}

static void* inject_worker_main(void* arg) {
    uint32_t last_send_ok_gen = 0;
    uint32_t last_link_err_gen = 0;
    (void)arg;
    LOG_INFO(LOG_MODULE, "iAP2 injection worker started");
    for (;;) {
        inject_item_t item;
        unsigned int attempt = 0;
        int ret = -1;
        bool dropped = false;
        bool aborted = false;

        pthread_mutex_lock(&g_inject_lock);
        while (!g_inject_shutdown && g_inject_count == 0)
            pthread_cond_wait(&g_inject_cond, &g_inject_lock);
        if (g_inject_shutdown) {
            pthread_mutex_unlock(&g_inject_lock);
            break;
        }
        item = g_inject_queue[g_inject_head];
        g_inject_head = (g_inject_head + 1u) % INJECT_QUEUE_CAPACITY;
        --g_inject_count;
        pthread_mutex_unlock(&g_inject_lock);

        for (;;) {
            void* iap = NULL;
            int (*send_iap2)(void*, int, const void*, int) = NULL;
            int (*release_iap)(void*) = NULL;
            long delay_ms;

            /* Revalidate immediately before every attempt.  A queued frame from
             * an old phone generation is simply discarded after Identify/reconnect. */
            ensure_fw_lock_init();
            pthread_mutex_lock(&g_fw.lock);
            if (!g_fw.shutting_down && g_fw.initialized &&
                g_fw.ctx.inject.valid &&
                g_fw.ctx.inject.generation == item.generation &&
                g_fw.ctx.inject.link_session == item.link_session &&
                g_fw.cinemo_iap && g_fw.cinemo_iap_owner_pid == (int)getpid() &&
                g_fw.real_iap_send_iap2 && g_fw.real_iap_addref &&
                g_fw.real_iap_release) {
                iap = g_fw.cinemo_iap;
                g_fw.real_iap_addref(iap);
                send_iap2 = g_fw.real_iap_send_iap2;
                release_iap = g_fw.real_iap_release;
            }
            pthread_mutex_unlock(&g_fw.lock);

            if (!iap) {
                dropped = true;
                break;
            }

            /* No hook/framework lock is held across the stock synchronous call. */
            ret = send_iap2(iap, (int)item.link_session, item.frame, (int)item.len);
            release_iap(iap);

            if (ret == 0) {
                last_send_ok_gen = item.generation;
                break;
            }

            delay_ms = inject_not_ready_retry_delay_ms(
                ret, attempt, item.generation, last_send_ok_gen, last_link_err_gen);
            if (delay_ms <= 0L) {
                if (ret != INJECT_CINEMO_RC_NOT_READY) {
                    last_link_err_gen = item.generation;
                }
                break;
            }

            ++attempt;
            if (!inject_worker_sleep_ms(delay_ms)) {
                aborted = true;
                break;
            }
        }

        if (aborted) break;

        if (dropped) {
            /* WARN: never expected in a live session (a lost StartListUpdates
             * or call command), so it must reach the log without carplay_verbose. */
            LOG_WARN(LOG_MODULE,
                     "Dropped stale semantic frame gen=%u session=%u len=%u",
                     (unsigned)item.generation, (unsigned)item.link_session,
                     (unsigned)item.len);
        } else if (ret != 0) {
            LOG_WARN(LOG_MODULE,
                     "Stock ICinemoIAP::SendIAP2 failed session=%u len=%u rc=%d attempts=%u",
                     (unsigned)item.link_session, (unsigned)item.len, ret,
                     attempt + 1u);
        } else if (attempt > 0) {
            LOG_INFO(LOG_MODULE,
                     "Injected semantic frame via stock SendIAP2 session=%u len=%u (after %u retries)",
                     (unsigned)item.link_session, (unsigned)item.len, attempt);
        } else {
            LOG_INFO(LOG_MODULE,
                     "Injected semantic frame via stock SendIAP2 session=%u len=%u",
                     (unsigned)item.link_session, (unsigned)item.len);
        }
    }

    pthread_mutex_lock(&g_inject_lock);
    g_inject_exited = true;
    pthread_cond_broadcast(&g_inject_cond);
    pthread_mutex_unlock(&g_inject_lock);
    LOG_INFO(LOG_MODULE, "iAP2 injection worker exiting");
    return NULL;
}

static hook_result_t inject_worker_enqueue(const uint8_t* frame, size_t frame_len,
                                           uint8_t link_session,
                                           uint32_t generation) {
    hook_result_t result = HOOK_OK;

    pthread_mutex_lock(&g_inject_lock);
    if (g_inject_shutdown) {
        result = HOOK_ERR_INIT;
    } else {
        if (!g_inject_created) {
            g_inject_exited = false;
            if (pthread_create(&g_inject_tid, NULL, inject_worker_main, NULL) != 0) {
                result = HOOK_ERR_INIT;
            } else {
                g_inject_created = true;
            }
        }
        if (result == HOOK_OK) {
            if (g_inject_count >= INJECT_QUEUE_CAPACITY) {
                result = HOOK_ERR_BUSY;
            } else {
                inject_item_t* item = &g_inject_queue[g_inject_tail];
                memcpy(item->frame, frame, frame_len);
                item->len = (uint16_t)frame_len;
                item->link_session = link_session;
                item->generation = generation;
                g_inject_tail = (g_inject_tail + 1u) % INJECT_QUEUE_CAPACITY;
                ++g_inject_count;
                pthread_cond_signal(&g_inject_cond);
            }
        }
    }
    pthread_mutex_unlock(&g_inject_lock);
    return result;
}

/* Called only from the process-exit framework destructor.  Never wait forever
 * for a stock SendIAP2 which is already wedged: after the bounded wait the OS
 * will reclaim the process and its threads. */
static void inject_worker_shutdown(void) {
    pthread_t tid;
    bool join_worker = false;
    bool exited = false;
    struct timespec deadline;
    int wait_rc = 0;

    pthread_mutex_lock(&g_inject_lock);
    g_inject_shutdown = true;
    g_inject_head = g_inject_tail = g_inject_count = 0;
    pthread_cond_broadcast(&g_inject_cond);
    if (g_inject_created) {
        tid = g_inject_tid;
        inject_deadline_after_ms(&deadline, INJECT_SHUTDOWN_WAIT_MS);
        while (!g_inject_exited && wait_rc != ETIMEDOUT)
            wait_rc = pthread_cond_timedwait(&g_inject_cond, &g_inject_lock,
                                             &deadline);
        exited = g_inject_exited;
        join_worker = exited;
        if (exited) g_inject_created = false;
    }
    pthread_mutex_unlock(&g_inject_lock);

    if (join_worker) {
        pthread_join(tid, NULL);
    } else if (g_inject_created) {
        LOG_WARN(LOG_MODULE,
                 "iAP2 injection worker did not exit within %d ms; process-exit cleanup will reclaim it",
                 INJECT_SHUTDOWN_WAIT_MS);
    }
}

static void resolve_functions(void) {
    if (!g_fw.real_decode)
        g_fw.real_decode = (int(*)(void*, const uint8_t*, int))dlsym(RTLD_NEXT, "_ZN14NmeIAP2Message6DecodeEPKhi");
    if (!g_fw.real_encode)
        g_fw.real_encode = (int(*)(const void*, void*))dlsym(RTLD_NEXT, "_ZNK14NmeIAP2Message6EncodeER8NmeArrayIhE");
    if (!g_fw.real_transport_send)
        g_fw.real_transport_send = (int(*)(void*, const uint8_t*, unsigned int, unsigned int*))dlsym(RTLD_NEXT, "_ZN12NmeTransport4SendEPKhjPj");
    if (!g_fw.real_transport_recv)
        g_fw.real_transport_recv = (int(*)(void*, void*))dlsym(RTLD_NEXT, "_ZN12NmeTransport4RecvER8NmeArrayIhE");
    if (!g_fw.real_cinemo_create_iap)
        g_fw.real_cinemo_create_iap = (int(*)(void*))dlsym(RTLD_NEXT, "CinemoCreateIAP");
    if (!g_fw.real_iap_addref)
        g_fw.real_iap_addref = (int(*)(void*))dlsym(RTLD_NEXT, "ICinemoIAP_AddRef");
    if (!g_fw.real_iap_release)
        g_fw.real_iap_release = (int(*)(void*))dlsym(RTLD_NEXT, "ICinemoIAP_Release");
    if (!g_fw.real_iap_send_iap2)
        g_fw.real_iap_send_iap2 = (int(*)(void*, int, const void*, int))dlsym(RTLD_NEXT, "ICinemoIAP_SendIAP2");
}

/* Raw link bytes from NmeTransport::Recv, to every module that asked for them.
 * A sink stays declared for the life of the process: quiescing it during
 * shutdown is the module's own business (cover art drains its in-flight
 * callbacks under its runtime mutex), which is why there is no unregister. */
static void notify_transport_recv(const uint8_t* data, unsigned int len) {
    for (int i = 0; i < g_fw.module_count; i++) {
        hook_module_t* mod = &g_fw.modules[i];
        if (mod->active && mod->def.on_transport_recv)
            mod->def.on_transport_recv(data, len);
    }
}

static void notify_transport_recv_reset(void) {
    for (int i = 0; i < g_fw.module_count; i++) {
        hook_module_t* mod = &g_fw.modules[i];
        if (mod->active && mod->def.on_transport_recv_reset)
            mod->def.on_transport_recv_reset();
    }
}

static bool is_known_52xx_msg(uint16_t msgid) {
    switch (msgid) {
        case IAP2_MSG_ROUTE_GUIDANCE_START:
        case IAP2_MSG_ROUTE_GUIDANCE_UPDATE:
        case IAP2_MSG_ROUTE_GUIDANCE_MANEUVER:
        case IAP2_MSG_ROUTE_GUIDANCE_STOP:
        case IAP2_MSG_ROUTE_GUIDANCE_LANE:
            return true;
        default:
            return false;
    }
}

static void log_unknown_52xx_msg(const uint8_t* buf, size_t len, uint16_t msgid, msg_direction_t dir) {
    if (!buf || len < 6) return;
    if ((msgid & 0xFF00) != 0x5200) return;
    if (is_known_52xx_msg(msgid)) return;

    const char* dir_str = (dir == MSG_DIR_INCOMING) ? "IN" : "OUT";
    (void)dir_str;
    LOG_WARN(LOG_MODULE, "Unknown 0x52xx msgid=0x%04X dir=%s len=%zu", msgid, dir_str, len);
    LOG_HEXDUMP(LOG_MODULE, "IAP2 0x52xx raw", buf, len);
}

/* Capture only the active iAP2 link-session id.  We intentionally do NOT copy
 * the FF5A prefix: its seq/ack belong to the stock link state machine and may
 * already be stale by the time the bus heartbeat emits 0x5200. */
static void store_injection_context(const uint8_t* buf, size_t len,
                                    size_t frame_offset) {
    injection_ctx_t* inj = &g_fw.ctx.inject;
    iap2_link_header_t hdr;
    bool have_link = false;

    if (buf && frame_offset >= 9 && frame_offset <= len)
        have_link = iap2_parse_link_header(buf, frame_offset, &hdr);

    ensure_fw_lock_init();
    pthread_mutex_lock(&g_fw.lock);
    if (have_link) {
        inject_note_link(inj, hdr.session);
        inj->valid = (g_fw.cinemo_iap != NULL &&
                      g_fw.cinemo_iap_owner_pid == (int)getpid());
    }
    pthread_mutex_unlock(&g_fw.lock);
}

static void clear_injection_context(void) {
    injection_ctx_t* inj = &g_fw.ctx.inject;
    ensure_fw_lock_init();
    pthread_mutex_lock(&g_fw.lock);
    inject_unlink(inj);
    pthread_mutex_unlock(&g_fw.lock);
}

/* Notify modules of state change */
static void notify_state(int event, void* event_data) {
    for (int i = 0; i < g_fw.module_count; i++) {
        hook_module_t* mod = &g_fw.modules[i];
        if (mod->active && mod->def.on_state) {
            g_fw.ctx.current_module = mod;
            mod->def.on_state(&g_fw.ctx, event, event_data);
        }
    }
    g_fw.ctx.current_module = NULL;
}

/* Notify modules of transport send */
static void notify_transport_send(uint16_t msgid) {
    for (int i = 0; i < g_fw.module_count; i++) {
        hook_module_t* mod = &g_fw.modules[i];
        if (mod->active && mod->def.on_transport_send) {
            g_fw.ctx.current_module = mod;
            mod->def.on_transport_send(&g_fw.ctx, msgid);
        }
    }
    g_fw.ctx.current_module = NULL;
}

static bool module_wants_message(hook_module_t* mod, uint16_t msgid) {
    if (!mod->def.msg_filter || mod->def.msg_filter_count == 0) return true;
    for (size_t i = 0; i < mod->def.msg_filter_count; i++) {
        if (mod->def.msg_filter[i] == msgid) return true;
    }
    return false;
}

static bool dispatch_message(const iap2_frame_t* frame, msg_direction_t direction,
                             const uint8_t* raw_buf, size_t raw_len) {
    bool consumed = false;
    hook_context_t ctx = g_fw.ctx;
    ctx.direction = direction;
    ctx.msgid = frame->msgid;
    ctx.raw_buf = raw_buf;
    ctx.raw_len = raw_len;
    ctx._priv = NULL;
    for (int i = 0; i < g_fw.module_count && !consumed; i++) {
        hook_module_t* mod = &g_fw.modules[i];
        if (!mod->active || !mod->def.on_message) continue;
        if (!module_wants_message(mod, frame->msgid)) continue;
        ctx.current_module = mod;
        consumed = mod->def.on_message(&ctx, frame);
    }
    return consumed;
}

static uint64_t framework_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int query_carplay0_flags(unsigned int* out_ifindex, unsigned int* out_flags) {
    struct ifreq ifr;
    unsigned int ifindex = if_nametoindex("carplay0");
    int fd;
    int rc;

    if (out_ifindex) *out_ifindex = ifindex;
    if (out_flags) *out_flags = 0;
    if (ifindex == 0) return -1;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "carplay0", sizeof(ifr.ifr_name) - 1);
    rc = ioctl(fd, SIOCGIFFLAGS, &ifr);
    close(fd);
    if (rc != 0) return -1;

    if (out_flags) *out_flags = (unsigned int)(uint16_t)ifr.ifr_flags;
    return 0;
}

void hook_note_ncm_carrier(const char* stage) {
    unsigned int ifindex = 0;
    unsigned int flags = 0;
    uint64_t now_ms;
    unsigned long long elapsed_ms;
    int up, running;
    bool is_transport;

    if (!stage) return;
    if (cp_dio_owner_is_wireless()) return;
    is_transport = (strcmp(stage, "transport") == 0);
    if (is_transport) {
        if ((!g_fw.ctx.identify_accepted && !g_fw.ctx.auth_done) ||
            g_fw.ncm_carrier_running_seen || g_fw.ncm_airplay_info_seen)
            return;
        now_ms = framework_now_ms();
        if (now_ms != 0 && g_fw.ncm_last_poll_ms != 0 &&
            now_ms - g_fw.ncm_last_poll_ms < 100ULL)
            return;
        g_fw.ncm_last_poll_ms = now_ms;
    } else {
        if (strcmp(stage, "airplay_info") == 0) {
            if (g_fw.ncm_airplay_info_seen) return;
            g_fw.ncm_airplay_info_seen = true;
        }
        now_ms = framework_now_ms();
    }

    (void)query_carplay0_flags(&ifindex, &flags);
    up = (flags & IFF_UP) ? 1 : 0;
    running = (flags & IFF_RUNNING) ? 1 : 0;
    elapsed_ms = (now_ms != 0 && g_fw.ncm_identify_start_ms != 0 &&
                  now_ms >= g_fw.ncm_identify_start_ms) ?
                 (unsigned long long)(now_ms - g_fw.ncm_identify_start_ms) : 0ULL;
    (void)up;
    (void)elapsed_ms;

    if (is_transport) {
        if (!running) return;
        g_fw.ncm_carrier_running_seen = true;
        STATE_TRACE("NCM_CARRIER_STATE",
                    "stage=carrier_ready ifindex=%u flags=0x%04x up=%d running=%d elapsed_ms=%llu",
                    ifindex, flags, up, running, elapsed_ms);
        LOG_WARN(LOG_MODULE,
                 "carplay0 carrier became RUNNING after %llu ms (ifindex=%u flags=0x%04x)",
                 elapsed_ms, ifindex, flags);
        return;
    }

    if (running) g_fw.ncm_carrier_running_seen = true;
    STATE_TRACE("NCM_CARRIER_STATE",
                "stage=%s ifindex=%u flags=0x%04x up=%d running=%d elapsed_ms=%llu",
                stage, ifindex, flags, up, running, elapsed_ms);

    if (!running || g_fw.ncm_carrier_warned_not_running ||
        strcmp(stage, "shutdown_before_info") == 0) {
        if (!running) g_fw.ncm_carrier_warned_not_running = true;
        LOG_WARN(LOG_MODULE,
                 "carplay0 carrier stage=%s ifindex=%u flags=0x%04x up=%d running=%d "
                 "running_ever=%d elapsed=%llums",
                 stage, ifindex, flags, up, running,
                 g_fw.ncm_carrier_running_seen ? 1 : 0, elapsed_ms);
    } else {
        LOG_INFO(LOG_MODULE,
                 "carplay0 carrier stage=%s ifindex=%u flags=0x%04x up=%d running=%d elapsed=%llums",
                 stage, ifindex, flags, up, running, elapsed_ms);
    }
}

static void handle_state_messages(uint16_t msgid) {
    switch (msgid) {
        case IAP2_MSG_IDENTIFY_START:
            /* A new phone/session may reuse the same dio_manager process.
             * Re-arm Identify patching and discard any request queued for the
             * previous iAP2 link before modules observe the boundary. */
            g_fw.ctx.identify_patched = false;
            g_fw.ctx.identify_accepted = false;
            g_fw.ctx.auth_done = false;
            g_fw.ctx.session_active = false;
            g_fw.ctx.rgd_component_valid = false;
            g_fw.ncm_identify_start_ms = framework_now_ms();
            g_fw.ncm_last_poll_ms = 0;
            g_fw.ncm_carrier_running_seen = false;
            g_fw.ncm_carrier_warned_not_running = false;
            g_fw.ncm_airplay_info_seen = false;
#if ENABLE_STATE_TRACE
            g_fw.ctx.lifecycle_generation = state_trace_begin_generation();
#endif
            clear_injection_context();
            /* New session boundary — let the transport-recv sink (cover art)
             * drop any half-reassembled stream from a prior session. */
            notify_transport_recv_reset();
            notify_state(HOOK_EVENT_IDENTIFY_START, NULL);
            break;
        case IAP2_MSG_IDENTIFY_ACCEPTED:
            g_fw.ctx.identify_accepted = true;
            LOG_INFO(LOG_MODULE, "Identify accepted (0x1D02)");
            STATE_TRACE("IAP_IDENTIFY_ACCEPTED", "msg=0x1d02");
            hook_note_ncm_carrier("identify_accepted");
            notify_state(HOOK_EVENT_IDENTIFY_OK, NULL);
            break;
        case IAP2_MSG_IDENTIFY_END:
            STATE_TRACE("IAP_IDENTIFY_END", "msg=0x1d03 session_active=%d",
                        g_fw.ctx.session_active ? 1 : 0);
            if (!g_fw.ctx.session_active) {
                notify_state(HOOK_EVENT_IDENTIFY_END, NULL);
            }
            break;
        case IAP2_MSG_AUTH_COMPLETE:
            g_fw.ctx.auth_done = true;
            LOG_INFO(LOG_MODULE, "Auth complete (0xAA05)");
            STATE_TRACE("IAP_AUTH_COMPLETE", "msg=0xaa05");
            hook_note_ncm_carrier("auth_complete");
            notify_state(HOOK_EVENT_AUTH_DONE, NULL);
            break;
        case IAP2_MSG_STOP_LOCATION:
            /*
             * IAP2_MSG_STOP_LOCATION (0xFFFC) tells the accessory to stop
             * dispatching location updates — it is NOT a session-end signal.
             * iOS sends it for many transient reasons:
             *   - Maps app suspends (CarPlay user opens Music etc).
             *   - iOS detects external nav already active on the cluster
             *     and decides to pause its own RG stream.
             *   - Internal restart of the iOS location subsystem.
             * Real session end / RG end is signalled via 0x5201
             * route_state=0 + source_supports_rg=0 (already debounced
             * downstream in rgd_hook).  Treating STOP_LOCATION as
             * HOOK_EVENT_DISCONNECT caused tight cycle ping-pong
             * (Java teardown → iOS sends new 0x5201 → Java reactivates →
             * STOP_LOCATION fires again → ...), which made native nav
             * BAP cancel commands get blocked during our active windows.
             */
            LOG_INFO(LOG_MODULE,
                     "iAP2 STOP_LOCATION received (location stream paused — "
                     "not a disconnect, ignoring)");
            break;
    }
}

static bool parse_array_bytes(void* arr, uint8_t** out_data, unsigned int* out_len) {
    if (!arr || !out_data || !out_len) return false;
    *out_data = *(uint8_t**)((char*)arr + 0);
    *out_len = *(unsigned int*)((char*)arr + 4);
    return (*out_data != NULL && *out_len > 0);
}

/* bus_init() used to be fire-and-forget.  A single pthread/socket failure then
 * permanently disabled Java/RGI for the lifetime of dio_manager because the
 * framework was already marked initialized.  Elect one retry owner under the
 * framework lock and retry at most once per second from later real hook calls. */
static void framework_try_start_bus(void) {
    uint64_t now;
    hook_result_t rc;

    ensure_fw_lock_init();
    pthread_mutex_lock(&g_fw.lock);
    if (g_fw.shutting_down || g_fw.bus_started || g_fw.bus_disabled) {
        pthread_mutex_unlock(&g_fw.lock);
        return;
    }
    pthread_mutex_unlock(&g_fw.lock);
    if (!hook_process_is_dio_manager()) {
        pthread_mutex_lock(&g_fw.lock);
        g_fw.bus_disabled = true;
        pthread_mutex_unlock(&g_fw.lock);
        return;
    }

    now = framework_now_ms();
    ensure_fw_lock_init();
    pthread_mutex_lock(&g_fw.lock);
    if (g_fw.shutting_down || g_fw.bus_started || g_fw.bus_disabled || g_fw.bus_starting ||
        (now != 0 && g_fw.bus_retry_after_ms != 0 &&
         now < g_fw.bus_retry_after_ms)) {
        pthread_mutex_unlock(&g_fw.lock);
        return;
    }
    g_fw.bus_starting = true;
    pthread_mutex_unlock(&g_fw.lock);

    rc = bus_init();

    pthread_mutex_lock(&g_fw.lock);
    g_fw.bus_starting = false;
    if (rc == HOOK_OK || rc == HOOK_ERR_BUSY) {
        g_fw.bus_started = true;
        g_fw.bus_retry_after_ms = 0;
    } else {
        /* If CLOCK_MONOTONIC itself failed, do not create a permanent retry
         * lockout: leave the deadline at zero and retry on the next hook call. */
        g_fw.bus_retry_after_ms = (now != 0) ? (now + 1000ULL) : 0;
    }
    pthread_mutex_unlock(&g_fw.lock);

    if (rc != HOOK_OK && rc != HOOK_ERR_BUSY)
        LOG_WARN(LOG_MODULE, "bus_init failed rc=%d; retrying after 1000 ms", rc);
}

/* Public API */

hook_result_t hook_framework_init(void) {
    bool already_initialized;

    pthread_once(&g_modules_once, init_modules_once);
    ensure_fw_lock_init();
    pthread_mutex_lock(&g_fw.lock);
    if (g_fw.shutting_down) {
        pthread_mutex_unlock(&g_fw.lock);
        return HOOK_ERR_INIT;
    }
    already_initialized = g_fw.initialized;

    if (!already_initialized) {
        /* Don't call log_init here - logging is lazy (auto-init on first write) */

        resolve_functions();

        memset(&g_fw.ctx, 0, sizeof(g_fw.ctx));
        g_fw.ctx.rgd_component_id = 0x0010;

        g_fw.initialized = true;
    }
    pthread_mutex_unlock(&g_fw.lock);

    /* One production-visible breadcrumb.  Absence means no interposed Cinemo
     * boundary was ever reached; presence proves ldqnx completed the preload
     * and the hook entered only after normal dio runtime began. */
#ifdef CARPLAY_BUILD_STAMP
#define CP_BUILD_STR_1(x) #x
#define CP_BUILD_STR(x)   CP_BUILD_STR_1(x)
#define CP_BUILD_TAG      CP_BUILD_STR(CARPLAY_BUILD_STAMP)
#else
#define CP_BUILD_TAG      __DATE__ " " __TIME__
#endif
    if (!already_initialized)
        LOG_WARN(LOG_MODULE,
                 "lazy runtime init complete (constructor-free; first Cinemo boundary; build=%s)",
                 CP_BUILD_TAG);
    if (!already_initialized)
        STATE_TRACE("HOOK_RUNTIME_INIT", "pid=%d", (int)getpid());

    /* Start/retry the TCP bus only in dio_manager.  Safe here: init is lazy on
     * a real Cinemo call, not in the LD_PRELOAD constructor. */
    framework_try_start_bus();

    /* Don't log in constructor - open() may fail during LD_PRELOAD init */
    /* LOG_INFO will happen on first hooked function call */

    return HOOK_OK;
}

void hook_framework_shutdown(void) {
    void* iap_to_release = NULL;
    int iap_owner_pid = 0;
    bool was_initialized;

    ensure_fw_lock_init();
    pthread_mutex_lock(&g_fw.lock);
    was_initialized = g_fw.initialized;
    if (!was_initialized) {
        iap_to_release = g_fw.cinemo_iap;
        iap_owner_pid = g_fw.cinemo_iap_owner_pid;
        g_fw.cinemo_iap = NULL;
        g_fw.cinemo_iap_owner_pid = 0;
        pthread_mutex_unlock(&g_fw.lock);
        if (iap_to_release && iap_owner_pid == (int)getpid() && g_fw.real_iap_release)
            g_fw.real_iap_release(iap_to_release);
        return;
    }

    /* Publish the terminal state while holding the framework lock, then drop
     * it BEFORE callbacks, worker shutdown, bus shutdown, or pthread_join.
     * An in-flight timer injection which has not acquired this lock will now
     * observe shutting_down and return instead of deadlocking with our join. */
    g_fw.shutting_down = true;
    g_fw.initialized = false;
    memset(&g_fw.ctx.inject, 0, sizeof(g_fw.ctx.inject));
    pthread_mutex_unlock(&g_fw.lock);

    /* Fence in-flight wireless semantic / NMEA callbacks before tearing down modules. */
    pthread_mutex_lock(&semantic_rx);
    pthread_mutex_lock(&semantic_tx);
    semantic_active = 0;
    semantic_head = semantic_count = 0;
    semantic_location = 0;
    pthread_mutex_unlock(&semantic_tx);
    pthread_mutex_unlock(&semantic_rx);

    notify_state(HOOK_EVENT_SHUTDOWN, NULL);
    if ((g_fw.ctx.identify_accepted || g_fw.ctx.auth_done) &&
        !g_fw.ncm_airplay_info_seen) {
        hook_note_ncm_carrier("shutdown_before_info");
    }
    STATE_TRACE("HOOK_SHUTDOWN", "pid=%d", (int)getpid());

    /* Module destructors used to run in unspecified ELF order, including when
     * framework initialisation had never happened.  Keep teardown ordered and
     * reachable only from the framework destructor.  Each module's own path is
     * independently bounded; the bus is still alive here so a module may
     * publish a final message. */
    shutdown_modules();

    /* No module may enqueue another stock transport call after the terminal
     * state above.  Bound the only already-running synchronous SendIAP2. */
    inject_worker_shutdown();

    /* Stop TCP bus */
    bus_shutdown();

    pthread_mutex_lock(&g_fw.lock);
    for (int i = 0; i < g_fw.module_count; i++) {
        g_fw.modules[i].active = false;
    }
    g_fw.module_count = 0;
    g_fw.bus_started = false;
    g_fw.bus_starting = false;
    g_fw.bus_retry_after_ms = 0;
    iap_to_release = g_fw.cinemo_iap;
    iap_owner_pid = g_fw.cinemo_iap_owner_pid;
    g_fw.cinemo_iap = NULL;
    g_fw.cinemo_iap_owner_pid = 0;

    pthread_mutex_unlock(&g_fw.lock);
    if (iap_to_release && iap_owner_pid == (int)getpid() && g_fw.real_iap_release)
        g_fw.real_iap_release(iap_to_release);
    LOG_INFO(LOG_MODULE, "=== CarPlay Hook Stopped ===");
    log_shutdown();
}

hook_result_t hook_framework_register_module(const hook_module_def_t* def) {
    if (!def || !def->name) return HOOK_ERR_PARAM;

    ensure_fw_lock_init();
    pthread_mutex_lock(&g_fw.lock);

    if (g_fw.module_count >= MAX_MODULES) {
        pthread_mutex_unlock(&g_fw.lock);
        return HOOK_ERR_BUSY;
    }

    /* Check duplicate */
    for (int i = 0; i < g_fw.module_count; i++) {
        if (strcmp(g_fw.modules[i].def.name, def->name) == 0) {
            pthread_mutex_unlock(&g_fw.lock);
            return HOOK_OK;
        }
    }

    /* Insert sorted by priority */
    int insert_idx = g_fw.module_count;
    for (int i = 0; i < g_fw.module_count; i++) {
        if (def->priority < g_fw.modules[i].def.priority) {
            insert_idx = i;
            break;
        }
    }

    for (int i = g_fw.module_count; i > insert_idx; i--) {
        g_fw.modules[i] = g_fw.modules[i - 1];
    }

    g_fw.modules[insert_idx].def = *def;
    g_fw.modules[insert_idx].active = true;
    g_fw.module_count++;

    pthread_mutex_unlock(&g_fw.lock);
    LOG_INFO(LOG_MODULE, "Registered module '%s'", def->name);
    return HOOK_OK;
}

hook_result_t hook_framework_unregister_module(const char* name) {
    if (!name) return HOOK_ERR_PARAM;

    ensure_fw_lock_init();
    pthread_mutex_lock(&g_fw.lock);
    for (int i = 0; i < g_fw.module_count; i++) {
        if (strcmp(g_fw.modules[i].def.name, name) == 0) {
            g_fw.modules[i].active = false;
            pthread_mutex_unlock(&g_fw.lock);
            return HOOK_OK;
        }
    }
    pthread_mutex_unlock(&g_fw.lock);
    return HOOK_ERR_NOT_FOUND;
}

hook_context_t* hook_framework_get_context(void) {
    return &g_fw.ctx;
}

size_t hook_framework_module_count(void) {
    return (size_t)g_fw.module_count;
}

const hook_module_def_t* hook_framework_module_at(size_t index) {
    if (index >= (size_t)g_fw.module_count) return NULL;
    if (!g_fw.modules[index].active) return NULL;
    return &g_fw.modules[index].def;
}

/* Send an additional iAP2 frame without consuming the stock carrier. */
hook_result_t hook_inject_frame(const uint8_t* frame, size_t frame_len) {
    uint8_t link_session;
    uint32_t generation;
    hook_result_t queued;

    if (!frame || frame_len < 6 || frame_len > 512 ||
        !iap2_validate_frame(frame, frame_len) ||
        read_be16(frame + 2) != frame_len)
        return HOOK_ERR_PARAM;
    if (!g_fw.initialized || g_fw.shutting_down) return HOOK_ERR_INIT;
    if(cp_dio_owner_is_wireless())return semantic_send(frame,frame_len);

    resolve_functions();
    if (!g_fw.real_iap_send_iap2 || !g_fw.real_iap_addref || !g_fw.real_iap_release)
        return HOOK_ERR_INIT;

    /* Snapshot only immutable routing state.  The injection worker revalidates
     * it and acquires the transient COM reference immediately before sending. */
    ensure_fw_lock_init();
    pthread_mutex_lock(&g_fw.lock);
    if (g_fw.shutting_down || !g_fw.initialized ||
        !g_fw.ctx.inject.valid || !g_fw.cinemo_iap ||
        g_fw.cinemo_iap_owner_pid != (int)getpid()) {
        pthread_mutex_unlock(&g_fw.lock);
        LOG_WARN(LOG_MODULE, "No valid stock ICinemoIAP/link-session context");
        return HOOK_ERR_IO;
    }
    link_session = g_fw.ctx.inject.link_session;
    generation = g_fw.ctx.inject.generation;
    pthread_mutex_unlock(&g_fw.lock);

    queued = inject_worker_enqueue(frame, frame_len, link_session, generation);
    if (queued != HOOK_OK) {
        LOG_WARN(LOG_MODULE,
                 "Semantic injection queue rejected session=%u gen=%u len=%zu rc=%d",
                 (unsigned)link_session, (unsigned)generation, frame_len,
                 queued);
    }
    return queued;
}

/* Grow the Cinemo NmeArray identify buffer so a module's component TLVs fit (route guidance, vehicle).  The NmeArray struct at
 * ctx->_priv is { uint8_t* base@+0; uint32 len@+4; uint32 cap@+8 }.
 *
 * SAFETY: this reallocs a buffer Cinemo owns, which is sound BY CONSTRUCTION on this platform —
 * NmeIAP2Message::Encode (libNmeBaseClasses 0x11ffe8) grows this same base@+0 with libc realloc, so
 * the storage is the process libc heap and we call the same allocator from the same process.  We also
 * run inside the Encode interpose before returning to Cinemo, so Cinemo holds no stale base pointer.
 * The one residual risk is a firmware variant where the array is NOT libc-backed or the fields are
 * unexpected; guard against it below and SKIP the append (identify goes out unpatched → no component this
 * cycle, retried next identify) rather than corrupt the heap.  An identify is small, so any plausible
 * size stays well under HOOK_IDENTIFY_MAX. */
#define HOOK_IDENTIFY_MAX 8192u
uint8_t* hook_identify_grow(hook_context_t* ctx, size_t len, size_t new_len, size_t* out_cap) {
    if (!ctx || !ctx->_priv) return NULL;
    void* out_array = ctx->_priv;
    uint8_t* base = *(uint8_t**)((char*)out_array + 0);
    unsigned int arr_len = *(unsigned int*)((char*)out_array + 4);
    unsigned int cap = *(unsigned int*)((char*)out_array + 8);
    /* Invariant check before touching a Cinemo-owned buffer: a sane NmeArray has a non-NULL base,
     * len<=cap, and identify-plausible sizes.  Anything else → skip (fail-safe, never realloc). */
    if (!base || cap == 0 || cap > HOOK_IDENTIFY_MAX || arr_len > cap || new_len > HOOK_IDENTIFY_MAX) {
        LOG_WARN(LOG_MODULE,
                 "identify NmeArray failed invariant (base=%p len=%u cap=%u need=%zu) — skip append, no heap touch",
                 (void*)base, arr_len, cap, new_len);
        return NULL;
    }
    if (cap >= new_len) { if (out_cap) *out_cap = cap; return base; }
    size_t alloc = new_len + 64;
    uint8_t* new_buf = (uint8_t*)realloc(base, alloc);
    if (!new_buf) {
        new_buf = (uint8_t*)malloc(alloc);
        if (!new_buf) return NULL;
        if (base && len > 0) memcpy(new_buf, base, len);
        if (base) free(base);
    }
    *(uint8_t**)((char*)out_array + 0) = new_buf;
    *(unsigned int*)((char*)out_array + 8) = (unsigned int)alloc;
    if (out_cap) *out_cap = alloc;
    return new_buf;
}

hook_result_t hook_inject_message(uint16_t msgid, const uint8_t* payload, size_t payload_len) {
    uint8_t frame[512];
    size_t frame_len = iap2_build_frame(frame, sizeof(frame), msgid, payload, payload_len);
    if (frame_len == 0) return HOOK_ERR_PARAM;
    return hook_inject_frame(frame, frame_len);
}

bool hook_is_ready(void) {
    return g_fw.ctx.identify_patched &&
           g_fw.ctx.identify_accepted &&
           g_fw.ctx.auth_done &&
           g_fw.ctx.rgd_component_valid;
}

bool hook_is_active(void) {
    return g_fw.ctx.session_active;
}

uint16_t hook_get_component_id(void) {
    return g_fw.ctx.rgd_component_id;
}

/* Hooked Functions */

/* dio_manager calls this factory through its PLT (dio 0x17d330).  Capture the
 * returned ICinemoIAP at that genuine executable -> libNmeSDK boundary and
 * retain exactly one hook-owned reference.  This is the stable object whose
 * SendIAP2 method enters Cinemo's normal link state machine; no libairplay or
 * libNmeSDK-internal interposition is assumed here. */
HOOK_EXPORT int CinemoCreateIAP(void* args) {
    void* new_iap = NULL;
    void* old_iap = NULL;
    int old_owner_pid = 0;
    int ret;

    ensure_fw_lock_init();
    resolve_functions();
    if (!g_fw.real_cinemo_create_iap) {
        LOG_ERROR(LOG_MODULE, "CinemoCreateIAP real symbol UNRESOLVED");
        return -1;
    }

    ret = g_fw.real_cinemo_create_iap(args);
    STATE_TRACE("CINEMO_CREATE_IAP", "result=%d object_present=%d",
                ret, (ret == 0 && args && *(void**)args) ? 1 : 0);
    if (ret != 0 || !args || !g_fw.real_iap_addref || !g_fw.real_iap_release)
        return ret;

    new_iap = *(void**)args; /* CinemoIAPArgs::iapOut @ +0x00 */
    if (!new_iap) return ret;

    /* AddRef before publication: once visible under g_fw.lock, every injector
     * can safely acquire its own transient ref. */
    g_fw.real_iap_addref(new_iap);
    pthread_mutex_lock(&g_fw.lock);
    old_iap = g_fw.cinemo_iap;
    old_owner_pid = g_fw.cinemo_iap_owner_pid;
    g_fw.cinemo_iap = new_iap;
    g_fw.cinemo_iap_owner_pid = (int)getpid();
    if (g_fw.ctx.inject.linked)
        g_fw.ctx.inject.valid = true;
    pthread_mutex_unlock(&g_fw.lock);

    /* Drop the previous persistent capture ref after the atomic swap.  In a
     * forked child, never mutate the parent's duplicated COM refcount state. */
    if (old_iap && old_owner_pid == (int)getpid())
        g_fw.real_iap_release(old_iap);

    LOG_INFO(LOG_MODULE, "Captured stock ICinemoIAP=%p via CinemoCreateIAP", new_iap);
    return ret;
}

HOOK_EXPORT int _ZN14NmeIAP2Message6DecodeEPKhi(void* self, const uint8_t* buf, int len) {
    if (!g_fw.initialized || (!g_fw.bus_started && !g_fw.bus_disabled))
        hook_framework_init();
    resolve_functions();

    int ret = 0;
    if (g_fw.real_decode) ret = g_fw.real_decode(self, buf, len);

    if (ret != 0 || !buf || len < 6) return ret;
    if (buf[0] != 0x40 || buf[1] != 0x40) return ret;

    uint16_t frame_len = read_be16(buf + 2);
    if (frame_len < 6 || frame_len > (uint16_t)len) return ret;

    uint16_t msgid = read_be16(buf + 4);

    {
        size_t dump_len = (frame_len <= (uint16_t)len) ? (size_t)frame_len : (size_t)len;
        log_unknown_52xx_msg(buf, dump_len, msgid, MSG_DIR_INCOMING);
    }

    handle_state_messages(msgid);

    iap2_frame_t frame = {
        .offset = 0,
        .frame_len = frame_len,
        .msgid = msgid,
        .payload = (frame_len > 6) ? (buf + 6) : NULL,
        .payload_len = (frame_len > 6) ? (frame_len - 6) : 0
    };
    if (msgid == IAP2_MSG_IDENTIFY_END) {
        char hex[193];
        size_t i, n = frame.payload_len > 64 ? 64 : frame.payload_len;
        hex[0] = '\0';
        for (i = 0; i < n; i++) {
            snprintf(hex + i * 3, 4, "%02X ", frame.payload[i]);
        }
        LOG_WARN(LOG_MODULE, "Identify rejected (0x1D03) len=%zu payload=[%s]%s",
                 frame.payload_len, hex, frame.payload_len > 64 ? "..." : "");
    }
    state_trace_note_iap_semantic(MSG_DIR_INCOMING, msgid,
                                  frame.payload, frame.payload_len);
    dispatch_message(&frame, MSG_DIR_INCOMING, buf, (size_t)len);

    return ret;
}

HOOK_EXPORT int _ZNK14NmeIAP2Message6EncodeER8NmeArrayIhE(const void* self, void* out_array) {
    if (!g_fw.initialized || (!g_fw.bus_started && !g_fw.bus_disabled))
        hook_framework_init();
    resolve_functions();

    int ret = -1;
    if (g_fw.real_encode) ret = g_fw.real_encode(self, out_array);
    if (ret != 0) return ret;

    uint8_t* data = NULL;
    unsigned int len = 0;
    if (!parse_array_bytes(out_array, &data, &len) || len < 6) return ret;

    int msgid = iap2_parse_msgid(data, len);
    if (msgid < 0) return ret;

    /* Identify patching */
    if (msgid == IAP2_MSG_IDENTIFY && !g_fw.ctx.identify_patched) {
        bool patched = g_fw.ctx.identify_patched;
        g_fw.ctx._priv = out_array;

        for (int i = 0; i < g_fw.module_count; i++) {
            hook_module_t* mod = &g_fw.modules[i];
            if (!mod->active || !mod->def.on_identify) continue;

            g_fw.ctx.current_module = mod;
            unsigned int cap = *(unsigned int*)((char*)out_array + 8);
            size_t new_len = mod->def.on_identify(&g_fw.ctx, data, len, cap);

            if (new_len != len) {
                *(unsigned int*)((char*)out_array + 4) = (unsigned int)new_len;
                len = (unsigned int)new_len;
                parse_array_bytes(out_array, &data, &len);
                patched = true;
            } else if (g_fw.ctx.identify_patched) {
                patched = true;
            }
        }

        g_fw.ctx.current_module = NULL;
        g_fw.ctx._priv = NULL;
        if (patched) {
            g_fw.ctx.identify_patched = true;
        }
    }

    iap2_frame_t frame = {
        .offset = 0,
        .frame_len = read_be16(data + 2),
        .msgid = (uint16_t)msgid,
        .payload = (len > 6) ? (data + 6) : NULL,
        .payload_len = (len > 6) ? (len - 6) : 0
    };

    {
        size_t dump_len = (frame.frame_len <= len) ? frame.frame_len : len;
        log_unknown_52xx_msg(data, dump_len, frame.msgid, MSG_DIR_OUTGOING);
    }

    if (frame.msgid == IAP2_MSG_IDENTIFY)
        STATE_TRACE("IAP_IDENTIFY_PAYLOAD",
                    "msg=0x1d01 bytes=%u patched=%d",
                    (unsigned)frame.frame_len,
                    g_fw.ctx.identify_patched ? 1 : 0);
    state_trace_note_iap_semantic(MSG_DIR_OUTGOING, frame.msgid,
                                  frame.payload, frame.payload_len);

    dispatch_message(&frame, MSG_DIR_OUTGOING, data, (size_t)len);

    return ret;
}

HOOK_EXPORT int _ZN12NmeTransport4SendEPKhjPj(void* self, const uint8_t* buf, unsigned int len, unsigned int* sent) {
    iap2_frame_t frame;
    iap2_link_header_t header;
    bool have_frame = false;
    bool have_header = false;
    int ret;

    if (!g_fw.initialized || (!g_fw.bus_started && !g_fw.bus_disabled))
        hook_framework_init();
    resolve_functions();

    if (!g_fw.real_transport_send) return -1;

    if (buf && len >= 6)
        have_frame = iap2_find_frame(buf, (size_t)len, &frame);
    if (have_frame && frame.offset >= 9u)
        have_header = iap2_parse_link_header(buf, frame.offset, &header);

    /* The stock message must be committed first.  In particular LocationInfo
     * is never consumed or delayed as an injection carrier. */
    ret = g_fw.real_transport_send(self, buf, len, sent);
    if (have_frame)
        state_trace_note_iap_transport_tx(
            frame.msgid, ret, sent ? (int)*sent : -1, have_header ? 1 : 0,
            have_header ? header.ctrl : 0,
            have_header ? header.seq : 0,
            have_header ? header.ack : 0,
            have_header ? header.session : 0,
            have_header ? header.length : (uint16_t)len);
    if (ret != 0 || !have_frame) return ret;

    store_injection_context(buf, (size_t)len, frame.offset);
    hook_note_ncm_carrier("transport");
    notify_transport_send(frame.msgid);

    return ret;
}

/* NmeTransport::Recv(NmeArray<uchar>&) — receive counterpart to Send.
 * Cover art taps the raw FF5A link bytes here instead of globally interposing
 * libc read()/recv().  We call the real Recv, then hand the freshly-filled
 * NmeArray<uchar> (data@+0, len@+4 — same layout Encode uses) to the sink.
 * Fail-safe mirrors the Send hook: if the real symbol didn't resolve we return
 * -1 (same behaviour already deployed for Send). */
HOOK_EXPORT int _ZN12NmeTransport4RecvER8NmeArrayIhE(void* self, void* out_array) {
    if (!g_fw.initialized || (!g_fw.bus_started && !g_fw.bus_disabled))
        hook_framework_init();
    resolve_functions();

    if (!g_fw.real_transport_recv) {
        /* Deployment prerequisite: if OUR symbol interposes Recv but the real
         * one didn't resolve via RTLD_NEXT, we cannot forward the receive and
         * -1 will likely wedge the Cinemo transport.  Log once so this is
         * diagnosable rather than a silent dead CarPlay. */
        static volatile int warned = 0;
        if (!warned) { warned = 1; LOG_ERROR(LOG_MODULE, "NmeTransport::Recv real symbol UNRESOLVED — transport receive will fail"); }
        return -1;
    }
    int ret = g_fw.real_transport_recv(self, out_array);

    uint8_t* data = NULL;
    unsigned int len = 0;
    bool have = (out_array && parse_array_bytes(out_array, &data, &len));

    /* One-shot on-unit validation of the Recv return convention: log ret +
     * first bytes.  Confirms 0==success (we tap only on ret==0) and that the
     * array carries FF 5A link frames.  If ret is a positive byte-count here,
     * this line reveals it and the tap gate must change. */
    static volatile int logged = 0;
    if (!logged && have && len >= 4) {
        logged = 1;
        LOG_INFO(LOG_MODULE, "NmeTransport::Recv ret=%d len=%u [%02X %02X %02X %02X]",
                 ret, len, data[0], data[1], data[2], data[3]);
    }

    /* Tap only on success.  On an error return the array may hold stale bytes;
     * re-feeding them would corrupt the reassembler with duplicates. */
    if (ret == 0 && have) {
        hook_note_ncm_carrier("transport");
        state_trace_feed_iap_transport_rx(data, len);
        notify_transport_recv(data, len);
    }
    return ret;
}

/* write/writev/MsgSend/MsgSendv are intentionally NOT interposed anymore:
 * they carried no hook logic, only added a dlsym-miss -> return -1 failure
 * mode onto every process write. Left to libc directly. */

static bool wireless_validate_identify(const uint8_t *data, size_t size, bool *has_location_comp) {
    if (has_location_comp) *has_location_comp = false;
    if (!iap2_validate_frame(data, size) || read_be16(data + 2) != size || read_be16(data + 4) != 0x1d01)
        return false;
    size_t off = 6;
    while (off < size) {
        iap2_tlv_t t;
        if (!iap2_parse_tlv(data + off, size - off, &t)) return false;
        if (t.id == 22 && has_location_comp) *has_location_comp = true;
        if (t.id == 30) {
            bool saw_id = false;
            size_t sub_off = 0;
            while (sub_off < t.value_len) {
                iap2_tlv_t sub;
                if (!iap2_parse_tlv(t.value + sub_off, t.value_len - sub_off, &sub)) return false;
                if (sub.id == 0) {
                    if (saw_id || sub.value_len != 2 || read_be16(sub.value) != 16) return false;
                    saw_id = true;
                } else if (sub.id >= 2 && sub.id <= 8) {
                    if (sub.value_len != 2) return false;
                }
                sub_off += sub.len;
            }
            if (!saw_id) return false;
        }
        off += t.len;
    }
    return true;
}

static bool wireless_run_identify_modules(const uint8_t *data, size_t size) {
    /* Run the same module preparation as wired Encode on bounded owned
     * storage. Identification on the daemon already advertised these
     * capabilities; this initializes/updates module parsers and readiness. */
    uint8_t identify[8192];
    memcpy(identify, data, size);
    size_t used = size;
    for (int i = 0; i < g_fw.module_count; ++i) {
        hook_module_t *mod = &g_fw.modules[i];
        if (mod->active && mod->def.on_identify)
            used = mod->def.on_identify(&g_fw.ctx, identify, used, sizeof(identify));
        if (used > sizeof(identify)) return false;
    }
    return true;
}

/* No LD_PRELOAD constructor.  hook_framework_init() — and therefore module registration,
 * logging, bus_init() and its process-wide fault handlers — must NOT run during
 * dio_manager's dlopen/link, before dio has initialised itself.  Every hooked Cinemo/NME
 * boundary lazily calls hook_framework_init() on its first invocation, so all hook-owned
 * work starts on the first real iAP2 call. */
HOOK_EXPORT int wireless_iap2_receive(unsigned kind,const uint8_t *data,size_t size) {
    if(!cp_dio_owner_is_wireless()||!getenv("CP_SI_EPOCH")||!data||!size||size>8191||
       (kind==CP_IAP2_BEGIN&&size>4096)||kind>CP_IAP2_FILE)return -1;
    if(hook_framework_init()!=HOOK_OK||g_fw.shutting_down)return 0;
    pthread_mutex_lock(&semantic_rx);
    if(g_fw.shutting_down){pthread_mutex_unlock(&semantic_rx);return 0;}
    int result=-1;
    if(kind==CP_IAP2_BEGIN) {
        bool has_location_comp=false;
        if(!wireless_validate_identify(data,size,&has_location_comp))goto done;
        pthread_mutex_lock(&semantic_tx);
        int already=semantic_active;
        pthread_mutex_unlock(&semantic_tx);
        if(already){
            /* Re-run on_identify against the new link's Identification (e.g.
             * RFCOMM -> Wi-Fi tunnel handoff adds RGD/Destination, or tunnel ->
             * RFCOMM drops them) before RESYNC triggers subscriptions. */
            if(!wireless_run_identify_modules(data,size))goto done;
            if(!has_location_comp)semantic_location=0;
            notify_transport_recv_reset();
            pthread_mutex_lock(&semantic_tx);semantic_head=semantic_count=0;pthread_mutex_unlock(&semantic_tx);
            notify_state(HOOK_EVENT_RESYNC,NULL);
            uint8_t request[144];size_t length=iap2_build_now_playing_start(request,sizeof(request));
            if(length)(void)hook_inject_message(0x5000,request,length);
            result=1;goto done;
        }
        handle_state_messages(IAP2_MSG_IDENTIFY_START);
        semantic_location=0;
        if(!wireless_run_identify_modules(data,size))goto done;
        pthread_mutex_lock(&semantic_tx);semantic_active=1;semantic_head=semantic_count=0;pthread_mutex_unlock(&semantic_tx);
        handle_state_messages(IAP2_MSG_IDENTIFY_ACCEPTED);
        handle_state_messages(IAP2_MSG_AUTH_SUCCESS);
        /* Route subscription must not depend on an incidental GPS packet. */
        notify_transport_send(IAP2_MSG_LOCATION_INFO);result=1;
    } else if(semantic_active&&kind==CP_IAP2_CONTROL) {
        iap2_frame_t frame;
        if(!iap2_validate_frame(data,size)||read_be16(data+2)!=size||!iap2_find_frame(data,size,&frame))goto done;
        switch(frame.msgid) {
        case 0x10db:case 0x4c01:case 0x5001:case 0x5201:case 0x5202:case 0x5204:case 0xa100:case 0xa102:case 0xfffa:case 0xfffc:
        case 0x4155:case 0x4158:case 0x4171:case 0xae01:case 0xad01:case 0xad04:break;
        default:goto done;
        }
        if(frame.msgid==0xfffc)semantic_location=0;
        if(frame.msgid==0xfffa) {
            unsigned requested=0;size_t off=6;
            while(off<size) {
                iap2_tlv_t t;if(!iap2_parse_tlv(data+off,size-off,&t))goto done;
                if(t.id==1)requested|=1;
                if(t.id==2)requested|=2;
                off+=t.len;
            }
            semantic_location=requested;
        }
        (void)dispatch_message(&frame, MSG_DIR_INCOMING, data, size);result=1;
    } else if(semantic_active&&kind==CP_IAP2_FILE) {
        for(int i=0;i<g_fw.module_count;++i) {
            hook_module_t *mod=&g_fw.modules[i];
            if(mod->active&&mod->def.on_file_transfer)mod->def.on_file_transfer(data,size);
        }
        result=1;
    }
done:
    pthread_mutex_unlock(&semantic_rx);return result;
}
HOOK_EXPORT int wireless_iap2_outgoing(uint8_t *data,size_t capacity) {
    if(!data||capacity<512||!cp_dio_owner_is_wireless())return -1;
    pthread_mutex_lock(&semantic_tx);int result=0;
    if(semantic_active&&semantic_count) {
        size_t size=semantic_queue[semantic_head].length;memcpy(data,semantic_queue[semantic_head].bytes,size);
        semantic_head=(semantic_head+1)%SEMANTIC_QUEUE_CAP;--semantic_count;result=(int)size;
    }
    pthread_mutex_unlock(&semantic_tx);return result;
}
HOOK_EXPORT int wireless_iap2_nmea(const char *sentence,size_t length) {
    if(!sentence||length<10||length>160||sentence[0]!='$'||!cp_dio_owner_is_wireless())return -1;
    while(length&&(sentence[length-1]=='\r'||sentence[length-1]=='\n'))--length;
    if(length<10||sentence[length-3]!='*')return -1;
    unsigned checksum=0,expected=0;
    for(size_t i=1;i<length-3;++i){if((unsigned char)sentence[i]<32||(unsigned char)sentence[i]>126)return -1;checksum^=(unsigned char)sentence[i];}
    for(size_t i=length-2;i<length;++i) {
        unsigned c=(unsigned char)sentence[i],v=c>='0'&&c<='9'?c-'0':c>='A'&&c<='F'?c-'A'+10:16;
        if (v > 15) return -1;
        expected = expected * 16 + v;
    }
    if(checksum!=expected)return -1;
    unsigned type=!memcmp(sentence+3,"GGA,",4)?1:!memcmp(sentence+3,"RMC,",4)?2:0;
    pthread_mutex_lock(&semantic_rx);
    if(g_fw.shutting_down){pthread_mutex_unlock(&semantic_rx);return 0;}
    int result=0;
    if(semantic_active&&(semantic_location&type)) {
        uint8_t payload[168];char text[161];memcpy(text,sentence,length);text[length]=0;
        size_t size=iap2_build_tlv_str(payload,sizeof(payload),0,text);
        result=size&&hook_inject_message(0xfffb,payload,size)==HOOK_OK?1:0;
    }
    pthread_mutex_unlock(&semantic_rx);return result;
}
__attribute__((destructor))
static void hook_lib_fini(void) {
    hook_framework_shutdown();
}
