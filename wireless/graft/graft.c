/* Offline MHI2Q btstack graft prototype. Never compile this for deployment
 * without the binary/ABI checks in build_offline.py and a separate review.
 * Fixed addresses belong to target SHA-256 154c17826f0773a57b2004f5b17d818e3437c46fcbb6a857d40c696898c29bc5.
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

#define MAX_DATA 5035u
#define QUEUE_SLOTS 8u
#define STATE_ADDR 0x510000u
#define STATE_BYTES 0x20000u
#define BRIDGE_PORT 57342u
#define FRAME_DATA 2u
#define FRAME_CONNECTED 1u
#define FRAME_DISCONNECTED 3u
#define FRAME_CONNECT_REQUEST 4u
#define FRAME_CONNECT_CANCEL 5u
#define FRAME_CONNECT_READY 6u
#define FRAME_TX_STALLED 7u /* graft -> daemon: generation closed after missing event 6 */
#define TX_TIMEOUT_SECONDS 5u
#define DISCONNECT_TIMEOUT_SECONDS 5u
/* Which application an RFCOMM link belongs to: byte 1 of every bridge frame.
 * CarPlay is 0, the value that byte always had. */
#define BRIDGE_SERVICE_CARPLAY 0u
#define BRIDGE_SERVICE_AA 1u
/* Wireless Android Auto is opt-in. Without this file its service is neither
 * registered nor advertised. Read once, when btstack starts. */
#define AA_WIRELESS_ON_FILE "/mnt/persist/carplay/aa_wireless.on"
#define POLL_FAILURES 0x1060u /* QNX 6.5 POLLNVAL | POLLHUP | POLLERR */
/* Lifecycle diagnostics: a callback-side ring drained by the worker, and a
 * line budget per time window. Data and transmit-complete events never log. */
#define DIAG_SLOTS 16u
#define DIAG_WINDOW_SECONDS 10u
#define DIAG_WINDOW_LINES 24u
#define DIAG_OPEN 1u
#define DIAG_CONNECTED 2u
#define DIAG_DISCONNECTED 3u
#define DIAG_DIAL 4u
#define DIAL_EV_CMGR_FAIL 1u
#define DIAL_EV_SDP_BUSY 2u
#define DIAL_EV_SDP_ERR 3u
#define DIAL_EV_SDP_EMPTY 4u
#define DIAL_EV_RF_OPEN 5u
#define DIAL_EV_TIMEOUT 6u
#define SLOG_CODE 10000 /* _SLOG_SETCODE(_SLOGC_TEST, 0), QNX 6.5 sys/slogcodes.h */
#define SLOG_WARNING 3
#define SLOG_INFO 5
#define QNX_CLOCK_MONOTONIC 2

struct RfEvent {
    u8 code, reserved1;
    u16 status, detail;
    u8 reason, reserved7;
    u16 length, reserved10;
    void *data;
};
struct RfChannel { u8 bytes[0xB0]; } __attribute__((aligned(4)));
struct RfPacket { u8 bytes[0x64]; } __attribute__((aligned(4)));
struct CmgrHandler { u8 bytes[124]; } __attribute__((aligned(4)));
/* Stock OBEX places a second query at +0xc0 from the first. */
struct SdpQuery { u8 bytes[0xc0]; } __attribute__((aligned(4)));
enum DialPhase { DIAL_IDLE, DIAL_ACL, DIAL_SDP, DIAL_OPEN, DIAL_OPEN_RETRY };
#define RETIRED_INBOUND 1u
#define RETIRED_OUTBOUND 2u
#define RETIRED_AA 4u
struct SdpAttribute { u16 id, length; const u8 *value; u16 cache, reserved; };
struct SdpRecord { u8 bytes[0x24]; } __attribute__((aligned(4)));
struct BridgeFrame { u8 type, service; u16 length; u32 generation; u8 data[MAX_DATA]; };
struct PollFd { int fd; short events, revents; };
/* a: accepted/queued flag, b: bridge|overflow<<1 or SDK status, c: generation
 * or RF_ACCEPT result, d: SDK detail<<8|reason. */
struct DiagEvent { u8 kind, a; u16 b; u32 c, d; u8 peer[6], peer_valid, reserved; };
struct SockAddrIn { u8 length, family, port_hi, port_lo, ip[4], zero[8]; };

struct GraftState {
    volatile u32 once, status, lock, generation, connected;
    volatile u32 queue_read, queue_write, queue_count;
    volatile u32 credit_generation, tx_busy, overflow;
    u32 worker_tid;
    u8 granted_channel, reserved[3];
    struct RfChannel channel;
    struct SdpRecord record;
    struct SdpAttribute attributes[2];
    u8 service_class[19], protocol[14];
    struct SdpRecord carplay_record;
    struct SdpAttribute carplay_attribute;
    u8 carplay_service_class[19];
    struct RfPacket tx_packet;
    u8 tx_data[MAX_DATA];
    struct BridgeFrame queue[QUEUE_SLOTS];
    u8 from_daemon[8 + MAX_DATA];
    volatile u32 discovery_ready;
    volatile u32 bridge_ready;
    u8 peer_address[6], peer_valid;
    /* Appended only: offsets above are read by the QEMU state probe. */
    volatile u32 diag_lock, diag_read, diag_write, diag_count, diag_dropped;
    volatile u32 open_accepts, open_rejects, connects, disconnects, late_disconnects;
    struct DiagEvent diag[DIAG_SLOTS];
    /* Blue SDK CMGR handler holding an official ACL refcount on remDev->linkHandlers
     * while iAP2 RFCOMM ch 3 is active, so disconnecting HFP/A2DP/PBAP never tears
     * down the Bluetooth ACL mid-handshake (OEM CarPlay-only BT stub). */
    struct CmgrHandler cmgr;
    volatile u32 cmgr_registered, cmgr_held;
    /* Outbound state and channel selection are serialized by the SDK lock. */
    struct RfChannel client;
    struct CmgrHandler dial_cmgr;
    struct SdpQuery query;
    struct RfChannel *active;
    enum DialPhase dial_phase;
    u32 dial_registered, dial_held, dial_cancelled, dial_deadline;
    u8 dial_peer[6];
    u8 local_address[6];
    u32 local_published;
    /* One-slot pending outbound dial queued while an async DIAL_SDP/DIAL_OPEN
     * teardown unwinds, so a replacement request right behind FRAME_CONNECT_CANCEL
     * is never silently dropped. Appended-only for QEMU state probe compatibility. */
    u32 dial_pending;
    u8 dial_pending_peer[6];
    u32 dial_pending_deadline;
    /* Appended-only backoff/retry state for busy SDP_QUERY / RF_OPEN contention
     * during fresh MMI Bluetooth pairing (stock btstack PBAP/HFP/A2DP SDP). */
    u32 dial_retry_at;
    u32 dial_channel;
    /* Appended-only Android Auto RFCOMM service, and the BRIDGE_SERVICE_* of the
     * active link, the current dial and the queued dial. */
    u8 aa_granted_channel, active_service, dial_service, dial_pending_service;
    u32 aa_registered;
    struct RfChannel aa_channel;
    struct SdpRecord aa_record;
    struct SdpAttribute aa_attributes[2];
    u8 aa_service_class[19], aa_protocol[14];
    /* Close state is serialized by the SDK lock. Retired channels may still
     * receive callbacks and keep ownership of their own transmit buffer. */
    volatile u32 disconnect_kind, disconnect_started;
    volatile u32 retired_channels;
    struct RfPacket client_tx_packet;
    u8 client_tx_data[MAX_DATA];
    struct RfPacket aa_tx_packet;
    u8 aa_tx_data[MAX_DATA];
};

typedef char check_event_size[(sizeof(struct RfEvent) == 16) ? 1 : -1];
typedef char check_attr_size[(sizeof(struct SdpAttribute) == 12) ? 1 : -1];
typedef char check_record_size[(sizeof(struct SdpRecord) == 0x24) ? 1 : -1];
typedef char check_cmgr_size[(sizeof(struct CmgrHandler) == 124) ? 1 : -1];
typedef char check_state_size[(sizeof(struct GraftState) <= STATE_BYTES - 4u) ? 1 : -1];
typedef char check_packet_align[(__builtin_offsetof(struct GraftState, tx_packet) % 4 == 0) ? 1 : -1];
typedef char check_granted_offset[(__builtin_offsetof(struct GraftState, granted_channel) == 0x30) ? 1 : -1];

#ifdef MHI2Q_GRAFT_DYNAMIC
/* Firmware-agnostic PIC graft table populated on-device by btstack_patcher.py.
 * Placed at offset 0 of the .graft blob; every address is resolved from the
 * target unit's own btstack ELF (.rel.plt, .rel.dyn 'bt', masked ARM sigs). */
struct GraftTable {
    u32 magic;             /* 0x58475442 'BTGX' */
    u32 abi_version;       /* 2 */
    u32 code_va;           /* relocated base VA of this blob */
    u32 state_va;          /* RW state segment VA */
    u32 hook_entry_off;    /* byte offset of graft_hook from code_va */
    u32 eir_entry_off;     /* byte offset of graft_eir_hook from code_va */
    u32 hook_resume_off;   /* byte offset of graft_hook_resume_lit from code_va */
    u32 eir_resume_off;    /* byte offset of graft_eir_resume_lit from code_va */
    u32 local_sdk_ctx_va;
    u32 sdk_lock;
    u32 sdk_unlock;
    u32 sdp_query;
    u32 rf_open;
    u32 rf_owned;
    u32 cmgr_remote;
    u32 rf_register;
    u32 rf_deregister;
    u32 sdp_add;
    u32 sdp_remove;
    u32 eir_request;
    u32 rf_accept;
    u32 rf_disconnect;
    u32 rf_send;
    u32 rf_max_payload;
    u32 rf_credit;
    u32 cmgr_register;
    u32 cmgr_create_link;
    u32 cmgr_remove_link;
    u32 fn_pthread_create;
    u32 fn_socket;
    u32 fn_connect;
    u32 fn_poll;
    u32 fn_send;
    u32 fn_recv;
    u32 fn_open64;
    u32 fn_write;
    u32 fn_unlink;
    u32 fn_close;
    u32 fn_usleep;
    u32 fn_slogf;
    u32 fn_clock_gettime;
    u32 reserved[3];
};

#ifdef MHI2Q_GRAFT_HOST_TEST
struct GraftTable graft_table = {
    .magic = 0x58475442u,
    .abi_version = 2u,
};
#else
__attribute__((section(".graft.header"), used, visibility("default")))
const volatile struct GraftTable graft_table = {
    .magic = 0x58475442u,
    .abi_version = 2u,
};
#endif

#define GT (&graft_table)
#define ST ((struct GraftState *)(u32)(GT->state_va))
#ifdef MHI2Q_GRAFT_QEMU_IAP2_MARKER
#define QEMU_REPLY_FLAGS ((volatile u32 *)(GT->state_va + STATE_BYTES - 4u))
#endif
#define SDK_LOCK ((void (*)(void))(u32)(GT->sdk_lock))
#define SDK_UNLOCK ((void (*)(void))(u32)(GT->sdk_unlock))
#define LOCAL_SDK_CONTEXT (*(const u8 *volatile *)(u32)(GT->local_sdk_ctx_va))
#define LOCAL_BD_ADDR_OFFSET 0x1B4Cu
#define SDP_QUERY ((u8 (*)(void *,u8))(u32)(GT->sdp_query))
#define RF_OPEN ((u8 (*)(void *,u8,void *,u8))(u32)(GT->rf_open))
#define RF_OWNED ((int (*)(void *))(u32)(GT->rf_owned))
#define CMGR_REMOTE ((void *(*)(void *))(u32)(GT->cmgr_remote))
#define RF_REGISTER ((int (*)(void *,u8 *,u16))(u32)(GT->rf_register))
#define RF_DEREGISTER ((int (*)(void *,u8 *))(u32)(GT->rf_deregister))
#define SDP_ADD ((int (*)(void *))(u32)(GT->sdp_add))
#define SDP_REMOVE ((int (*)(void *))(u32)(GT->sdp_remove))
#define EIR_REQUEST ((int (*)(void))(u32)(GT->eir_request))
#define RF_ACCEPT ((int (*)(void *,int))(u32)(GT->rf_accept))
#define RF_DISCONNECT ((int (*)(void *))(u32)(GT->rf_disconnect))
#define RF_SEND ((int (*)(void *,void *))(u32)(GT->rf_send))
#define RF_MAX_PAYLOAD ((int (*)(void *))(u32)(GT->rf_max_payload))
#define RF_CREDIT ((int (*)(void *,int))(u32)(GT->rf_credit))
#define CMGR_REGISTER ((int (*)(void *,void *))(u32)(GT->cmgr_register))
#define CMGR_CREATE_LINK ((int (*)(void *,const u8 *))(u32)(GT->cmgr_create_link))
#define CMGR_REMOVE_LINK ((int (*)(void *))(u32)(GT->cmgr_remove_link))
#define PTHREAD_CREATE ((int (*)(u32 *,const void *,void *(*)(void *),void *))(u32)(GT->fn_pthread_create))
#define SOCKET ((int (*)(int,int,int))(u32)(GT->fn_socket))
#define CONNECT ((int (*)(int,const void *,unsigned))(u32)(GT->fn_connect))
#define POLL ((int (*)(struct PollFd *,unsigned,int))(u32)(GT->fn_poll))
#define SEND ((int (*)(int,const void *,unsigned,int))(u32)(GT->fn_send))
#define RECV ((int (*)(int,void *,unsigned,int))(u32)(GT->fn_recv))
#define OPEN64 ((int (*)(const char *,int,...))(u32)(GT->fn_open64))
#define WRITE ((int (*)(int,const void *,unsigned))(u32)(GT->fn_write))
#define UNLINK ((int (*)(const char *))(u32)(GT->fn_unlink))
#define LOCAL_ADDRESS_FILE "/tmp/carplay_bdaddr"
#define CLOSE ((int (*)(int))(u32)(GT->fn_close))
#define USLEEP ((int (*)(unsigned))(u32)(GT->fn_usleep))
#define SLOGF ((int (*)(int,int,const char *,...))(u32)(GT->fn_slogf))
#define CLOCK_GETTIME ((int (*)(int,void *))(u32)(GT->fn_clock_gettime))
#else
#define ST ((struct GraftState *)STATE_ADDR)
#ifdef MHI2Q_GRAFT_QEMU_IAP2_MARKER
/* Dedicated tail word of the disposable QEMU RW segment, outside GraftState. */
#define QEMU_REPLY_FLAGS ((volatile u32 *)(STATE_ADDR + STATE_BYTES - 4u))
#endif
#define SDK_LOCK ((void (*)(void))0x27A2ACu)
#define SDK_UNLOCK ((void (*)(void))0x27A220u)
#define LOCAL_SDK_CONTEXT (*(const u8 *volatile *)0x2C1194u)
#define LOCAL_BD_ADDR_OFFSET 0x1B4Cu
#define SDP_QUERY ((u8 (*)(void *,u8))0x1D0D88u)
#define RF_OPEN ((u8 (*)(void *,u8,void *,u8))0x277644u)
#define RF_OWNED ((int (*)(void *))0x2027C0u)
#define CMGR_REMOTE ((void *(*)(void *))0x2427F0u)
#define RF_REGISTER ((int (*)(void *,u8 *,u16))0x277B98u)
#define RF_DEREGISTER ((int (*)(void *,u8 *))0x277B34u)
#define SDP_ADD ((int (*)(void *))0x2073C4u)
#define SDP_REMOVE ((int (*)(void *))0x207344u)
/* Same Blue SDK request used after each successful SDP_ADD. */
#define EIR_REQUEST ((int (*)(void))0x1DB648u)
#define RF_ACCEPT ((int (*)(void *,int))0x2774BCu)
#define RF_DISCONNECT ((int (*)(void *))0x277578u)
#define RF_SEND ((int (*)(void *,void *))0x277378u)
#define RF_MAX_PAYLOAD ((int (*)(void *))0x2771F4u)
#define RF_CREDIT ((int (*)(void *,int))0x2772DCu)
/* Verified Blue SDK CMGR API in pinned btstack (154c1782...):
 * CMGR_RegisterHandler(CmgrHandler*, cb) @ 0x2436F4 (sizeof=124),
 * CMGR_CreateDataLink(CmgrHandler*, addr6) @ 0x2436AC,
 * CMGR_RemoveDataLink(CmgrHandler*) @ 0x2432E0. */
#define CMGR_REGISTER ((int (*)(void *,void *))0x2436F4u)
#define CMGR_CREATE_LINK ((int (*)(void *,const u8 *))0x2436ACu)
#define CMGR_REMOVE_LINK ((int (*)(void *))0x2432E0u)
#define PTHREAD_CREATE ((int (*)(u32 *,const void *,void *(*)(void *),void *))0x1173FCu)
#define SOCKET ((int (*)(int,int,int))0x117618u)
#define CONNECT ((int (*)(int,const void *,unsigned))0x117660u)
#define POLL ((int (*)(struct PollFd *,unsigned,int))0x116D00u)
#define SEND ((int (*)(int,const void *,unsigned,int))0x117318u)
#define RECV ((int (*)(int,void *,unsigned,int))0x117BE8u)
#define OPEN64 ((int (*)(const char *,int,...))0x1179B4u)
#define WRITE ((int (*)(int,const void *,unsigned))0x117408u)
#define UNLINK ((int (*)(const char *))0x1176A8u)
#define LOCAL_ADDRESS_FILE "/tmp/carplay_bdaddr"
#define CLOSE ((int (*)(int))0x1174B0u)
#define USLEEP ((int (*)(unsigned))0x116E74u)
/* btstack's own PLT stubs for libc slogf/clock_gettime (.rel.plt of the
 * pinned image); resolved like the socket imports above. */
#define SLOGF ((int (*)(int,int,const char *,...))0x11790Cu)
#define CLOCK_GETTIME ((int (*)(int,void *))0x116E14u)
#endif

#include "phone_sdp.h"

static const u8 phone_query[] = {
    0x35,0x11,0x1c,0,0,0,0,0xde,0xca,0xfa,0xde,0xde,0xca,0xde,0xaf,0xde,0xca,0xca,0xfe,
    0x02,0xa0,0x35,0x03,0x09,0,4
};

/* Same request for the phone's wireless Android Auto service,
 * 4de17a00-52cb-11e6-bdf4-0800200c9a66. */
static const u8 aa_phone_query[] = {
    0x35,0x11,0x1c,0x4d,0xe1,0x7a,0x00,0x52,0xcb,0x11,0xe6,0xbd,0xf4,0x08,0x00,0x20,0x0c,0x9a,0x66,
    0x02,0xa0,0x35,0x03,0x09,0,4
};
static const u8 aa_service_class_bytes[19] = {
    0x35,0x11,0x1c,0x4d,0xe1,0x7a,0x00,0x52,0xcb,0x11,
    0xe6,0xbd,0xf4,0x08,0x00,0x20,0x0c,0x9a,0x66
};

static const u8 service_class_bytes[19] = {
    0x35,0x11,0x1c,0x00,0x00,0x00,0x00,0xde,0xca,0xfa,
    0xde,0xde,0xca,0xde,0xaf,0xde,0xca,0xca,0xff
};
static const u8 protocol_bytes[14] = {
    0x35,0x0c,0x35,0x03,0x19,0x01,0x00,
    0x35,0x05,0x19,0x00,0x03,0x08,0x00
};
__attribute__((used)) static const u8 carplay_service_class_bytes[19] = {
    0x35,0x11,0x1c,0xec,0x88,0x43,0x48,0xcd,0x41,0x40,
    0xa2,0x97,0x27,0x57,0x5d,0x50,0xbf,0x1f,0xd3
};

static void bytes_copy(u8 *dst, const u8 *src, u32 n) {
    for (u32 i = 0; i < n; ++i) dst[i] = src[i];
}
static void bytes_zero(u8 *dst, u32 n) {
    for (u32 i = 0; i < n; ++i) dst[i] = 0;
}
/* Called immediately after the target's 240-byte EIR builder. AD type 0x07
 * is a list of complete 128-bit UUIDs; Bluetooth stores UUID bytes least
 * significant first, unlike the SDP value. */
extern u32 eir_append_carplay_uuid(u8 *eir, u32 length);
u32 graft_augment_eir(u8 *eir, u32 length) {
    struct GraftState *s = ST;
    if (!__atomic_load_n(&s->discovery_ready, __ATOMIC_ACQUIRE) ||
        !eir || length > 240) return length;
    return eir_append_carplay_uuid(eir, length);
}
static void guard_lock(struct GraftState *s) {
    while (__atomic_exchange_n(&s->lock, 1u, __ATOMIC_ACQUIRE)) { }
}
static void guard_unlock(struct GraftState *s) {
    __atomic_store_n(&s->lock, 0u, __ATOMIC_RELEASE);
}
static u16 event_u16(const struct RfEvent *e) { return e->length; }

/* Bluetooth-callback side: record and return, no I/O. A full ring counts the
 * loss instead of blocking the SDK thread. */
static void diag_push(struct GraftState *s, u8 kind, u8 a, u16 b, u32 c, u32 d,
                      const u8 *peer) {
    while (__atomic_exchange_n(&s->diag_lock, 1u, __ATOMIC_ACQUIRE)) { }
    if (s->diag_count == DIAG_SLOTS) {
        ++s->diag_dropped;
    } else {
        struct DiagEvent *e = &s->diag[s->diag_write];
        e->kind = kind; e->a = a; e->b = b; e->c = c; e->d = d;
        e->peer_valid = peer != 0;
        if (peer) bytes_copy(e->peer, peer, 6);
        s->diag_write = (s->diag_write + 1u) & (DIAG_SLOTS - 1u);
        ++s->diag_count;
    }
    __atomic_store_n(&s->diag_lock, 0u, __ATOMIC_RELEASE);
}
/* Repeated refusals (daemon down, phone retrying) are thinned to the first
 * four and then every power of two; the counter keeps the exact total. */
static int diag_sparse(u32 n) { return n <= 4u || (n & (n - 1u)) == 0; }

/* Worker side. At most DIAG_WINDOW_LINES lines per window reach slogger; the
 * number withheld is reported when the next window opens. */
struct DiagBudget { u32 window, lines, withheld; };
static int diag_allow(struct DiagBudget *budget) {
    u32 now[4] = {0, 0, 0, 0};
    u32 window = CLOCK_GETTIME(QNX_CLOCK_MONOTONIC, now) == 0 ?
                 now[0] / DIAG_WINDOW_SECONDS + 1u : 0u;
    if (window != budget->window) {
        u32 withheld = budget->withheld;
        budget->window = window; budget->lines = 0; budget->withheld = 0;
        if (withheld) {
            ++budget->lines;
            (void)SLOGF(SLOG_CODE, SLOG_WARNING,
                        "[cp-graft] %u diagnostic lines withheld", withheld);
        }
    }
    if (budget->lines >= DIAG_WINDOW_LINES) { ++budget->withheld; return 0; }
    ++budget->lines;
    return 1;
}
static void diag_flush(struct GraftState *s, struct DiagBudget *budget) {
    for (u32 n = 0; n < DIAG_SLOTS &&
                    __atomic_load_n(&s->diag_count, __ATOMIC_ACQUIRE); ++n) {
        while (__atomic_exchange_n(&s->diag_lock, 1u, __ATOMIC_ACQUIRE)) { }
        struct DiagEvent e = s->diag[s->diag_read];
        s->diag_read = (s->diag_read + 1u) & (DIAG_SLOTS - 1u);
        --s->diag_count;
        u32 dropped = s->diag_dropped;
        s->diag_dropped = 0;
        __atomic_store_n(&s->diag_lock, 0u, __ATOMIC_RELEASE);
        if (dropped && diag_allow(budget))
            (void)SLOGF(SLOG_CODE, SLOG_WARNING,
                        "[cp-graft] %u rfcomm events not recorded (ring full)", dropped);
        if (!diag_allow(budget)) continue;
        if (e.kind == DIAG_OPEN) {
            (void)SLOGF(SLOG_CODE, e.a ? SLOG_INFO : SLOG_WARNING,
                        "[cp-graft] rfcomm open %s bridge=%u overflow=%u rc=%d accepts=%u rejects=%u",
                        e.a ? "accept" : "REJECT", e.b & 1u, (e.b >> 1) & 1u, (int)e.c,
                        s->open_accepts, s->open_rejects);
        } else if (e.kind == DIAG_CONNECTED) {
            (void)SLOGF(SLOG_CODE, e.a ? SLOG_INFO : SLOG_WARNING,
                        "[cp-graft] rfcomm connected gen=%u peer=%02x:%02x:%02x:%02x:%02x:%02x id=%u %s",
                        e.c, e.peer[0], e.peer[1], e.peer[2], e.peer[3], e.peer[4], e.peer[5],
                        e.peer_valid, e.a ? "queued" : "QUEUE-OVERFLOW");
        } else if (e.kind == DIAG_DISCONNECTED) {
            (void)SLOGF(SLOG_CODE, SLOG_INFO,
                        "[cp-graft] rfcomm disconnected gen=%u status=%u detail=%u reason=%u%s",
                        e.c, e.b, e.d >> 8, e.d & 0xffu, e.a ? "" : " QUEUE-OVERFLOW");
        } else if (e.kind == DIAG_DIAL) {
            const char *tag =
                e.a == DIAL_EV_CMGR_FAIL ? "cmgr_fail" :
                e.a == DIAL_EV_SDP_BUSY  ? "sdp_busy"  :
                e.a == DIAL_EV_SDP_ERR   ? "sdp_err"   :
                e.a == DIAL_EV_SDP_EMPTY ? "sdp_empty" :
                e.a == DIAL_EV_RF_OPEN   ? "rf_open"   :
                e.a == DIAL_EV_TIMEOUT   ? "timeout"   : "event";
            (void)SLOGF(SLOG_CODE, (e.a == DIAL_EV_RF_OPEN && e.c == 2u) ? SLOG_INFO : SLOG_WARNING,
                        "[cp-graft] dial %s peer=%02x:%02x:%02x:%02x:%02x:%02x b=%u c=%d d=%u",
                        tag, e.peer[0], e.peer[1], e.peer[2], e.peer[3], e.peer[4], e.peer[5],
                        e.b, (int)e.c, e.d);
        }
    }
}

/* Caller holds lock. On overflow the caller closes this iAP connection rather
 * than silently delivering a corrupt byte stream to the daemon. */
static int queue_push(struct GraftState *s, u8 type, u8 service, u32 generation,
                      const u8 *data, u16 length) {
    if (s->queue_count == QUEUE_SLOTS) return 0;
    struct BridgeFrame *f = &s->queue[s->queue_write];
    f->type = type;
    f->service = service;
    f->length = length;
    f->generation = generation;
    if (length) bytes_copy(f->data, data, length);
    s->queue_write = (s->queue_write + 1u) & (QUEUE_SLOTS - 1u);
    ++s->queue_count;
    return 1;
}

static void graft_cmgr_callback(void *handler, u8 event, int status) {
    (void)handler;
    /* Verified in MU1316 btstack (154c1782):
     *   event 3 (0x2446FC): CMEVENT_DATA_LINK_DIS (ACL lost) -> clear hold.
     *   event 1 with status != 0 (0x2446C0): link create failed -> clear hold.
     *   event 2 (0x2447E0): ACL-up notice to inactive handlers -> do NOT clear! */
    if (event == 3u || (event == 1u && status != 0)) {
        __atomic_store_n(&ST->cmgr_held, 0u, __ATOMIC_RELEASE);
    }
}

static void graft_hold_acl(struct GraftState *s, const u8 peer[6]) {
    if (!__atomic_load_n(&s->cmgr_registered, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&s->cmgr_held, 1u, __ATOMIC_ACQ_REL)) return;
    int rc = CMGR_CREATE_LINK(&s->cmgr, peer);
    if (rc != 0 && rc != 2) {
        __atomic_store_n(&s->cmgr_held, 0u, __ATOMIC_RELEASE);
    }
}

static void graft_release_acl(struct GraftState *s) {
    if (!__atomic_load_n(&s->cmgr_registered, __ATOMIC_ACQUIRE)) return;
    if (!__atomic_exchange_n(&s->cmgr_held, 0u, __ATOMIC_ACQ_REL)) return;
    (void)CMGR_REMOVE_LINK(&s->cmgr);
}

static int valid_address(const u8 *p) {
    unsigned nonzero = 0, nonff = 0;
    for (unsigned i = 0; i < 6; ++i) {
        nonzero |= p[i];
        nonff |= p[i] ^ 0xffu;
    }
    return nonzero && nonff;
}

static int same_address(const u8 *a, const u8 *b) {
    for (unsigned i = 0; i < 6; ++i)
        if (a[i] != b[i]) return 0;
    return 1;
}

static u32 monotonic_seconds(void) {
    u32 ts[2];
    return CLOCK_GETTIME(QNX_CLOCK_MONOTONIC, ts) == 0 ? ts[0] : 0;
}

#ifndef MHI2Q_GRAFT_QEMU_SYNTHETIC
static void publish_local_address(struct GraftState *s) {
    if (s->local_published) return;
    SDK_LOCK();
    const u8 *context = LOCAL_SDK_CONTEXT;
    if (context) bytes_copy(s->local_address, context + LOCAL_BD_ADDR_OFFSET, 6);
    SDK_UNLOCK();
    if (!valid_address(s->local_address)) return;

    static const char hex[] = "0123456789ABCDEF";
    char text[18];
    for (unsigned i = 0; i < 6; ++i) {
        u8 b = s->local_address[5 - i];
        text[i * 3] = hex[b >> 4];
        text[i * 3 + 1] = hex[b & 15u];
        text[i * 3 + 2] = i == 5 ? '\n' : ':';
    }
    int fd = OPEN64(LOCAL_ADDRESS_FILE, 000001 | 000400 | 002000, 0644);
    if (fd < 0) return;
    int written = WRITE(fd, text, sizeof(text));
    int closed = CLOSE(fd);
    if (written == sizeof(text) && closed == 0)
        s->local_published = 1;
    else
        (void)UNLINK(LOCAL_ADDRESS_FILE);
}
#endif

void graft_rf_callback(void *channel, const struct RfEvent *event);

static void dial_sdp_callback(const u8 *event) {
    struct GraftState *s = ST;
    u8 *query = s->query.bytes;
    if (s->dial_phase != DIAL_SDP || !event ||
        *(void *const *)(event + 8) != query) return;

    /* SDK clears remDev->activeQuery before dispatch. Retain the query
     * until this terminal callback, including when cancelled by the daemon. */
    s->dial_phase = DIAL_IDLE;
    u32 now = monotonic_seconds();
    if (s->dial_cancelled || now >= s->dial_deadline ||
        !s->bridge_ready || s->connected || s->active) return;
    if (event[0] != 0x46 || event[1] != 0) {
        /* Transient SDP/L2CAP error (e.g. stock btstack pairing contention):
         * retry SDP inside the dial deadline rather than aborting immediately. */
        u16 retrying = (now + 1u < s->dial_deadline) ? 1u : 0u;
        if (retrying) {
            s->dial_retry_at = now + 1u;
            s->dial_phase = DIAL_ACL;
        }
        diag_push(s, DIAG_DIAL, DIAL_EV_SDP_ERR, retrying,
                  (u32)event[0], (u32)event[1], s->dial_peer);
        return;
    }
    u8 *remote = CMGR_REMOTE(&s->dial_cmgr);
    if (!remote || remote != *(u8 **)(query + 8) ||
        remote[0x26] != 3 || !same_address(remote + 13, s->dial_peer)) return;
    u16 attr_len = *(u16 *)(query + 0x34);
    unsigned channel = phone_rfcomm_channel(*(const u8 **)(query + 0x30), attr_len);
    if (!channel) {
        diag_push(s, DIAG_DIAL, DIAL_EV_SDP_EMPTY, 0, (u32)attr_len, 0, s->dial_peer);
        return;
    }

    s->dial_channel = channel;
    bytes_zero(s->client.bytes, sizeof(s->client));
    *(void (**)(void *,const struct RfEvent *))(s->client.bytes + 8) = graft_rf_callback;
    *(u16 *)(s->client.bytes + 12) = 512;
    s->dial_phase = DIAL_OPEN;
    int rc = RF_OPEN(remote, (u8)channel, &s->client, 4);
    if (rc != 2) {
        u32 retrying = (now + 1u < s->dial_deadline) ? 1u : 0u;
        if (retrying) {
            s->dial_retry_at = now + 1u;
            s->dial_phase = DIAL_OPEN_RETRY;
        } else {
            s->dial_phase = DIAL_IDLE;
        }
        diag_push(s, DIAG_DIAL, DIAL_EV_RF_OPEN, (u16)channel, (u32)rc, retrying, s->dial_peer);
    } else {
        diag_push(s, DIAG_DIAL, DIAL_EV_RF_OPEN, (u16)channel, (u32)rc, 0, s->dial_peer);
    }
}

static void dial_cmgr_callback(void *handler, u8 event, int status) {
    (void)handler;
    /* The worker reads CMGR_REMOTE under the SDK lock. On ACL loss the
     * SDK removes the handler before any new attempt may reuse it. */
    if (event == 3u || (event == 1u && ST->dial_cmgr.bytes[0x10] != 0)) {
        if (ST->dial_phase != DIAL_IDLE && !ST->dial_cancelled) {
            diag_push(ST, DIAG_DIAL, DIAL_EV_CMGR_FAIL, (u16)event, (u32)status,
                      (u32)ST->dial_cmgr.bytes[0x10], ST->dial_peer);
        }
        ST->dial_cancelled = 1;
    }
}

/* SDK lock held by the caller. Juxtaposed requests from a retry burst must
 * never reuse a CM handler, query or DLC still owned by the stack. If a prior
 * dial is still unwinding (or targets a different peer), queue one replacement
 * peer with its arrival-anchored deadline so total queued+active lifetime never
 * exceeds the daemon's REQUEST_LIFETIME_MS contract. */
static void dial_start_with_deadline(struct GraftState *s, const u8 *address, u8 service,
                                     u32 deadline) {
    if (!s->dial_registered || !s->bridge_ready || s->active ||
        !valid_address(address) ||
        same_address(address, s->local_address) ||
        monotonic_seconds() >= deadline) return;
    if (s->dial_held && s->dial_phase == DIAL_IDLE) {
        /* Prior attempt already terminated (e.g. dial_sdp_callback / RFCOMM event 4)
         * and was only awaiting dial_tick cleanup; release it before starting anew. */
        s->dial_held = 0;
        (void)CMGR_REMOVE_LINK(&s->dial_cmgr);
    }
    if (s->dial_held || s->dial_phase != DIAL_IDLE || (s->retired_channels & RETIRED_OUTBOUND)) {
        if ((s->retired_channels & RETIRED_OUTBOUND) || s->dial_cancelled ||
            s->dial_service != service || !same_address(address, s->dial_peer)) {
            bytes_copy(s->dial_pending_peer, address, 6);
            s->dial_pending_service = service;
            s->dial_pending_deadline = deadline;
            s->dial_pending = 1;
        } else {
            s->dial_pending = 0;
        }
        return;
    }
    s->dial_pending = 0;
    bytes_copy(s->dial_peer, address, 6);
    s->dial_service = service;
    s->dial_cancelled = 0;
    s->dial_deadline = deadline;
    s->dial_retry_at = 0;
    s->dial_channel = 0;
    s->dial_phase = DIAL_ACL;
    int rc = CMGR_CREATE_LINK(&s->dial_cmgr, address);
    s->dial_held = rc == 0 || rc == 2;
    if (!s->dial_held) {
        s->dial_phase = DIAL_IDLE;
        diag_push(s, DIAG_DIAL, DIAL_EV_CMGR_FAIL, 0, (u32)rc, 0, address);
    }
}

static void dial_begin(struct GraftState *s, const u8 *address, u8 service) {
    dial_start_with_deadline(s, address, service, monotonic_seconds() + 12u);
}

static void dial_tick(struct GraftState *s) {
    u32 now = monotonic_seconds();
    if (s->dial_pending &&
        (!s->bridge_ready || s->active || now >= s->dial_pending_deadline))
        s->dial_pending = 0;

    if (!s->dial_held) {
        if (s->dial_pending && s->dial_phase == DIAL_IDLE &&
            !(s->retired_channels & RETIRED_OUTBOUND)) {
            u8 next[6];
            u32 next_deadline = s->dial_pending_deadline;
            bytes_copy(next, s->dial_pending_peer, 6);
            s->dial_pending = 0;
            dial_start_with_deadline(s, next, s->dial_pending_service, next_deadline);
        }
        return;
    }
    if (s->active != &s->client &&
        (!s->bridge_ready || s->active || now >= s->dial_deadline)) {
        if (!s->dial_cancelled && s->bridge_ready && !s->active &&
            now >= s->dial_deadline && s->dial_phase != DIAL_IDLE) {
            diag_push(s, DIAG_DIAL, DIAL_EV_TIMEOUT, (u16)s->dial_phase, 0, 0, s->dial_peer);
        }
        s->dial_cancelled = 1;
    }

    if (s->dial_phase == DIAL_ACL) {
        if (s->dial_cancelled) {
            s->dial_phase = DIAL_IDLE;
        } else if (now >= s->dial_retry_at) {
            u8 *remote = CMGR_REMOTE(&s->dial_cmgr);
            if (remote && remote[0x0c] == 1 && remote[0x26] == 3 &&
                same_address(remote + 13, s->dial_peer)) {
                u8 *query = s->query.bytes;
                bytes_zero(query, sizeof(s->query));
                *(void **)(query + 8) = remote;
                query[0x0c] = 6; /* ServiceSearchAttributeRequest */
                int aa = s->dial_service == BRIDGE_SERVICE_AA;
                *(const u8 **)(query + 0x10) = aa ? aa_phone_query : phone_query;
                *(u16 *)(query + 0x14) = aa ? sizeof(aa_phone_query) : sizeof(phone_query);
                *(void (**)(const u8 *))(query + 0x18) = dial_sdp_callback;
                s->dial_phase = DIAL_SDP;
                int sdp_rc = SDP_QUERY(query, 0);
                if (sdp_rc != 2) {
                    /* Blue SDK rejects concurrent SDP queries per remDev with
                     * BT_STATUS_BUSY while stock btstack probes HFP/PBAP/A2DP.
                     * Back off 1s and retry inside the dial deadline. */
                    u16 retrying = (now + 1u < s->dial_deadline) ? 1u : 0u;
                    if (retrying) {
                        s->dial_retry_at = now + 1u;
                        s->dial_phase = DIAL_ACL;
                    } else {
                        s->dial_phase = DIAL_IDLE;
                    }
                    diag_push(s, DIAG_DIAL, DIAL_EV_SDP_BUSY, retrying, (u32)sdp_rc, 0, s->dial_peer);
                }
            }
        }
    } else if (s->dial_phase == DIAL_OPEN_RETRY) {
        if (s->dial_cancelled) {
            s->dial_phase = DIAL_IDLE;
        } else if (now >= s->dial_retry_at) {
            u8 *remote = CMGR_REMOTE(&s->dial_cmgr);
            if (!remote || remote[0x0c] != 1 || remote[0x26] != 3 ||
                !same_address(remote + 13, s->dial_peer) || !s->dial_channel) {
                s->dial_phase = DIAL_ACL;
            } else {
                bytes_zero(s->client.bytes, sizeof(s->client));
                *(void (**)(void *,const struct RfEvent *))(s->client.bytes + 8) = graft_rf_callback;
                *(u16 *)(s->client.bytes + 12) = 512;
                s->dial_phase = DIAL_OPEN;
                int open_rc = RF_OPEN(remote, (u8)s->dial_channel, &s->client, 4);
                if (open_rc != 2) {
                    u32 retrying = (now + 1u < s->dial_deadline) ? 1u : 0u;
                    if (retrying) {
                        s->dial_retry_at = now + 1u;
                        s->dial_phase = DIAL_OPEN_RETRY;
                    } else {
                        s->dial_phase = DIAL_IDLE;
                    }
                    diag_push(s, DIAG_DIAL, DIAL_EV_RF_OPEN, (u16)s->dial_channel,
                              (u32)open_rc, retrying, s->dial_peer);
                } else {
                    diag_push(s, DIAG_DIAL, DIAL_EV_RF_OPEN, (u16)s->dial_channel,
                              (u32)open_rc, 0, s->dial_peer);
                }
            }
        }
    }

    if (s->dial_phase == DIAL_OPEN && s->dial_cancelled) {
        if (RF_OWNED(&s->client)) {
            if (s->client.bytes[0x5c] != 4) (void)RF_DISCONNECT(&s->client);
        }
        /* Some connect states have no assigned DLC slot yet. Wait for the
         * terminal RFCOMM event before reusing the client object. */
    }
    if (s->dial_phase == DIAL_IDLE && s->active != &s->client) {
        s->dial_held = 0;
        (void)CMGR_REMOVE_LINK(&s->dial_cmgr);
        if (s->dial_pending && s->bridge_ready && !s->active) {
            u8 next[6];
            u32 next_deadline = s->dial_pending_deadline;
            bytes_copy(next, s->dial_pending_peer, 6);
            s->dial_pending = 0;
            dial_start_with_deadline(s, next, s->dial_pending_service, next_deadline);
        }
    }
}

/* Each RFCOMM channel is retired on its own and keeps its own transmit buffer,
 * so a stalled link never blocks or overwrites the other application's. */
static u32 retired_bit(const struct GraftState *s, const void *channel) {
    return channel == &s->client ? RETIRED_OUTBOUND :
           channel == &s->aa_channel ? RETIRED_AA : RETIRED_INBOUND;
}
static struct RfPacket *channel_tx_packet(struct GraftState *s, const void *channel) {
    return channel == &s->client ? &s->client_tx_packet :
           channel == &s->aa_channel ? &s->aa_tx_packet : &s->tx_packet;
}
static u8 *channel_tx_data(struct GraftState *s, const void *channel) {
    return channel == &s->client ? s->client_tx_data :
           channel == &s->aa_channel ? s->aa_tx_data : s->tx_data;
}

/* Caller holds the queue guard and the SDK serializes channel changes. */
static int finish_generation(struct GraftState *s, u32 generation, u8 kind) {
    s->active = 0;
    s->connected = 0;
    s->peer_valid = 0;
    s->disconnect_kind = 0;
    __atomic_store_n(&s->tx_busy, 0u, __ATOMIC_RELEASE);
    ++s->generation;
    int queued = queue_push(s, kind, s->active_service, generation, 0, 0);
    if (!queued)
        __atomic_store_n(&s->overflow, 1u, __ATOMIC_RELEASE);
    return queued;
}

void graft_rf_callback(void *channel, const struct RfEvent *event) {
    struct GraftState *s = ST;
    if (!event || (channel != &s->channel && channel != &s->aa_channel &&
                   channel != &s->client)) return;
    int outbound = channel == &s->client;
    u8 service = channel == &s->aa_channel ? BRIDGE_SERVICE_AA :
                 outbound ? s->dial_service : BRIDGE_SERVICE_CARPLAY;
    /* The extra ACL hold lets CarPlay drop the hands-free link. Android Auto
     * keeps hands-free up, so it never needs one. */
    int holds_acl = !outbound && service == BRIDGE_SERVICE_CARPLAY;
    u32 retired = retired_bit(s, channel);
    if (event->code == 1u) {
        u32 bridge = __atomic_load_n(&s->bridge_ready, __ATOMIC_ACQUIRE);
        u32 overflow = __atomic_load_n(&s->overflow, __ATOMIC_ACQUIRE);
        if (outbound) return;
        int ready = bridge && !overflow && !s->active && !(s->retired_channels & retired);
        int result = RF_ACCEPT(channel, ready);
        if (ready && holds_acl && (result == 0 || result == 2) && event->data != 0) {
            u8 peer[6];
            bytes_copy(peer, (const u8 *)event->data + 13, 6);
            graft_hold_acl(s, peer);
        }
        u32 count = __atomic_add_fetch(ready ? &s->open_accepts : &s->open_rejects,
                                       1u, __ATOMIC_RELAXED);
        if (ready || diag_sparse(count))
            diag_push(s, DIAG_OPEN, (u8)ready, (u16)((bridge ? 1u : 0u) | (overflow ? 2u : 0u)),
                      (u32)result, 0, 0);
        return;
    }
    if (event->code == 2u) {
        if (event->status || s->active || (s->retired_channels & retired) ||
            (outbound && (s->dial_phase != DIAL_OPEN || s->dial_cancelled ||
                          monotonic_seconds() >= s->dial_deadline || !s->bridge_ready))) {
            if (s->active != channel) (void)RF_DISCONNECT(channel);
            return;
        }
        s->dial_pending = 0;
        if (outbound) {
            s->dial_phase = DIAL_IDLE;
        } else if (s->dial_held) {
            s->dial_cancelled = 1;
        }
        u8 peer[6];
        int peer_valid = event->data != 0;
        if (peer_valid) {
            bytes_copy(peer, (const u8 *)event->data + 13, 6);
            /* Acquire CMGR ACL refcount BEFORE publishing FRAME_CONNECTED to the daemon,
             * so Java can never observe /tmp/carplay_rfcomm_active and drop HFP before
             * Blue SDK actually holds our handler on remDev->linkHandlers! */
            if (holds_acl) graft_hold_acl(s, peer);
        }
        guard_lock(s);
        s->active = channel;
        s->active_service = service;
        ++s->generation;
        s->connected = 1;
        /* Clear any stranded tx_busy from a prior link whose event 6 never arrived. */
        __atomic_store_n(&s->tx_busy, 0u, __ATOMIC_RELEASE);
        /* Event 2 carries BtRemoteDevice*, as used by HfRfCallback 0x248370.
         * Its six address bytes are at +13 (copy in 0x248370 event-1 path).
         * Keep SDK byte order as an opaque stable peer key, not a USB serial. */
        s->peer_valid = (u8)peer_valid;
        if (peer_valid) bytes_copy(s->peer_address, peer, 6);
        int queued = queue_push(s, FRAME_CONNECTED, service, s->generation,
                                s->peer_address, peer_valid ? 6 : 0);
        if (!queued)
            __atomic_store_n(&s->overflow, 1u, __ATOMIC_RELEASE);
        u32 generation = s->generation;
        guard_unlock(s);
        (void)__atomic_add_fetch(&s->connects, 1u, __ATOMIC_RELAXED);
        diag_push(s, DIAG_CONNECTED, (u8)queued, 0, generation, 0, peer_valid ? peer : 0);
        return;
    }
    if (event->code == 4u) {
        guard_lock(s);
        s->retired_channels &= ~retired;
        if (outbound) s->dial_phase = DIAL_IDLE;
        if (s->active != channel) {
            guard_unlock(s);
            if (holds_acl) graft_release_acl(s);
            /* Counted for the state probe; a duplicate is not worth a line. */
            (void)__atomic_add_fetch(&s->late_disconnects, 1u, __ATOMIC_RELAXED);
            return;
        }
        u32 previous = s->generation;
        u8 kind = s->disconnect_kind == FRAME_TX_STALLED ? FRAME_TX_STALLED : FRAME_DISCONNECTED;
        int queued = finish_generation(s, previous, kind);
        guard_unlock(s);
        if (holds_acl) graft_release_acl(s);
        (void)__atomic_add_fetch(&s->disconnects, 1u, __ATOMIC_RELAXED);
        diag_push(s, DIAG_DISCONNECTED, (u8)queued, event->status, previous,
                  ((u32)event->detail << 8) | event->reason, 0);
        return;
    }
    if (event->code == 5u) {
        u16 length = event_u16(event);
        if (event->status == 17u || !event->data || !length || length > MAX_DATA) return;
        guard_lock(s);
        if (s->active != channel || s->disconnect_kind) {
            guard_unlock(s);
            return;
        }
        int queued = queue_push(s, FRAME_DATA, service, s->generation,
                                (const u8 *)event->data, length);
        if (!queued)
            __atomic_store_n(&s->overflow, 1u, __ATOMIC_RELEASE);
        guard_unlock(s);
        return;
    }
    if (event->code == 6u && channel == s->active &&
        event->data == channel_tx_packet(s, channel)) {
        __atomic_store_n(&s->tx_busy, 0u, __ATOMIC_RELEASE);
    }
}

static void frame_header(u8 *dst, const struct BridgeFrame *f) {
    dst[0] = f->type; dst[1] = f->service;
    dst[2] = (u8)f->length; dst[3] = (u8)(f->length >> 8);
    dst[4] = (u8)f->generation; dst[5] = (u8)(f->generation >> 8);
    dst[6] = (u8)(f->generation >> 16); dst[7] = (u8)(f->generation >> 24);
}
static u32 header_generation(const u8 *p) {
    return (u32)p[4] | ((u32)p[5] << 8) | ((u32)p[6] << 16) | ((u32)p[7] << 24);
}

static void disconnect_generation(struct GraftState *s, u32 generation, u8 kind,
                                  struct DiagBudget *budget) {
    int rf_rc = -1;
    int cmgr_rc = -1;
    int outbound = 0;
    int started = 0;
#ifndef MHI2Q_GRAFT_QEMU_SYNTHETIC
    SDK_LOCK();
#endif
    if (s->active && s->connected && s->generation == generation && !s->disconnect_kind &&
        (kind != FRAME_TX_STALLED || __atomic_load_n(&s->tx_busy, __ATOMIC_ACQUIRE))) {
        s->disconnect_started = monotonic_seconds();
        s->disconnect_kind = kind;
        started = 1;
        outbound = s->active == &s->client;
        if (s->active->bytes[0x5c] != 4) {
            rf_rc = RF_DISCONNECT(s->active);
        }
#ifndef MHI2Q_GRAFT_QEMU_SYNTHETIC
        /* Release our CMGR ACL refcount right away too: after iOS receives
         * AirPlay disableBluetooth, RFCOMM DISC alone can stall waiting for a
         * UA reply while dial_cmgr/cmgr holds remDev->linkHandlers open.
         * Dropping the last CMGR handler triggers Blue SDK's normal ACL
         * teardown (0x13), which closes L2CAP/RFCOMM and fires event 4. */
        if (outbound) {
            if (s->dial_held) {
                s->dial_held = 0;
                cmgr_rc = CMGR_REMOVE_LINK(&s->dial_cmgr);
            }
        } else if (s->active == &s->channel &&
                   __atomic_load_n(&s->cmgr_registered, __ATOMIC_ACQUIRE) &&
                   __atomic_exchange_n(&s->cmgr_held, 0u, __ATOMIC_ACQ_REL)) {
            cmgr_rc = CMGR_REMOVE_LINK(&s->cmgr);
        }
#endif
    }
#ifndef MHI2Q_GRAFT_QEMU_SYNTHETIC
    SDK_UNLOCK();
#endif
    if (started && diag_allow(budget)) {
        (void)SLOGF(SLOG_CODE, SLOG_INFO,
                    "[cp-graft] disconnect gen=%u tx_timeout=%d outbound=%d rf_rc=%d cmgr_rc=%d",
                    generation, kind == FRAME_TX_STALLED, outbound, rf_rc, cmgr_rc);
    }
}

static void expire_disconnect(struct GraftState *s, struct DiagBudget *budget) {
    if (!s->disconnect_kind || monotonic_seconds() - s->disconnect_started < DISCONNECT_TIMEOUT_SECONDS)
        return;
    u32 generation = 0;
#ifndef MHI2Q_GRAFT_QEMU_SYNTHETIC
    SDK_LOCK();
#endif
    guard_lock(s);
    if (s->active && s->disconnect_kind) {
        generation = s->generation;
        /* Detach the bridge generation while the SDK finishes its close.
         * A late callback can only release the retired channel's storage. */
        s->retired_channels |= retired_bit(s, s->active);
        finish_generation(s, generation, (u8)s->disconnect_kind);
    }
    guard_unlock(s);
#ifndef MHI2Q_GRAFT_QEMU_SYNTHETIC
    SDK_UNLOCK();
#endif
    if (generation && diag_allow(budget))
        (void)SLOGF(SLOG_CODE, SLOG_WARNING,
                    "[cp-graft] event 4 timeout gen=%u; detached rfcomm generation", generation);
}

static void expire_transmit(struct GraftState *s, u32 generation, u32 submitted,
                            struct DiagBudget *budget) {
    if (!s->disconnect_kind && __atomic_load_n(&s->tx_busy, __ATOMIC_ACQUIRE) &&
        monotonic_seconds() - submitted >= TX_TIMEOUT_SECONDS)
        disconnect_generation(s, generation, FRAME_TX_STALLED, budget);
}

#ifndef MHI2Q_GRAFT_QEMU_SYNTHETIC
/* SDK lock held. An already-open DLC can disappear from the SDK's list
 * without an event 4. The channel and TX storage can be used again then. */
static void reap_retired_channels(struct GraftState *s) {
    if ((s->retired_channels & RETIRED_INBOUND) && !RF_OWNED(&s->channel))
        s->retired_channels &= ~RETIRED_INBOUND;
    if ((s->retired_channels & RETIRED_OUTBOUND) && !RF_OWNED(&s->client))
        s->retired_channels &= ~RETIRED_OUTBOUND;
    if ((s->retired_channels & RETIRED_AA) && !RF_OWNED(&s->aa_channel))
        s->retired_channels &= ~RETIRED_AA;
}
#endif

static void replenish_credit(struct GraftState *s, u8 kind, u32 generation) {
#ifndef MHI2Q_GRAFT_QEMU_SYNTHETIC
    SDK_LOCK();
#endif
    if (s->active && s->generation == generation && !s->disconnect_kind) {
        if (kind == FRAME_DATA) {
            (void)RF_CREDIT(s->active, 1);
        } else if (s->credit_generation != generation) {
            s->credit_generation = generation;
            (void)RF_CREDIT(s->active, 4);
        }
    }
#ifndef MHI2Q_GRAFT_QEMU_SYNTHETIC
    SDK_UNLOCK();
#endif
}

/* All socket operations run here, never in the Bluetooth callback. The
 * daemon listens on 127.0.0.1:57342 and resets its iAP stream on EOF. */
static void *graft_worker(void *ignored) {
    (void)ignored;
    struct GraftState *s = ST;
    const struct SockAddrIn endpoint = {
        16, 2, (u8)(BRIDGE_PORT >> 8), (u8)BRIDGE_PORT,
        {127,0,0,1}, {0,0,0,0,0,0,0,0}
    };
    int fd = -1;
    u8 header[8];
    u32 out_offset = 0, out_length = 0;
    u32 in_used = 0, in_need = 8;
    u32 tx_length = 0, tx_offset = 0, tx_generation = 0;
    u32 tx_busy_since = 0;
    u32 snapshot_generation = 0;
    u8 snapshot_peer[6];
    u8 snapshot_peer_valid = 0;
    u8 snapshot_service = BRIDGE_SERVICE_CARPLAY;
    int snapshot_pending = 0;
    int ready_pending = 0;
    struct DiagBudget budget = {0, 0, 0};
    /* Why the bridge socket was dropped: 1 queue overflow, 2 poll/socket
     * error, 3 daemon closed (send), 4 daemon closed (recv), 5 malformed
     * daemon frame, 6 no RFCOMM payload limit, 7 RF_SEND refused. */
    u32 cause = 0;
    int waiting_logged = 0;
#ifdef MHI2Q_GRAFT_QEMU_IAP2_MARKER
    u8 qemu_previous_reply_byte = 0;
#endif
    for (;;) {
        diag_flush(s, &budget);
        expire_disconnect(s, &budget);
#ifndef MHI2Q_GRAFT_QEMU_SYNTHETIC
        if (s->dial_held || s->dial_pending || s->retired_channels) {
            SDK_LOCK();
            reap_retired_channels(s);
            dial_tick(s);
            SDK_UNLOCK();
        }
        publish_local_address(s);
        if (!s->local_published) {
            (void)USLEEP(200000);
            continue;
        }
#endif
        if (__atomic_load_n(&s->overflow, __ATOMIC_ACQUIRE)) {
            cause = 1;
            goto bridge_broken;
        }
        if (fd < 0) {
            /* After a daemon loss, never attach its old phone generation to
             * a fresh daemon socket. Event 4 must end the RFCOMM session. */
            guard_lock(s);
            u32 old_generation = s->connected ? s->generation : 0;
            guard_unlock(s);
            if (old_generation) {
                disconnect_generation(s, old_generation, FRAME_DISCONNECTED, &budget);
                (void)USLEEP(200000);
                continue;
            }
            fd = SOCKET(2, 1, 0);
            if (fd < 0 || CONNECT(fd, &endpoint, 16) != 0) {
                if (fd >= 0) (void)CLOSE(fd);
                fd = -1;
                /* Once per outage: while this lasts every phone open is refused. */
                if (!waiting_logged && diag_allow(&budget)) {
                    waiting_logged = 1;
                    (void)SLOGF(SLOG_CODE, SLOG_WARNING,
                                "[cp-graft] bridge waiting for daemon on 127.0.0.1:%u; rfcomm opens refused",
                                BRIDGE_PORT);
                }
                (void)USLEEP(200000);
                continue;
            }
            guard_lock(s);
            snapshot_pending = s->connected != 0;
            snapshot_generation = s->generation;
            snapshot_service = s->active_service;
            snapshot_peer_valid = s->peer_valid;
            if (snapshot_peer_valid) bytes_copy(snapshot_peer, s->peer_address, 6);
            guard_unlock(s);
            out_offset = out_length = in_used = 0;
            in_need = 8;
            tx_length = tx_offset = 0;
            __atomic_store_n(&s->bridge_ready, 1u, __ATOMIC_RELEASE);
            ready_pending = s->dial_registered;
            waiting_logged = 0;
            if (diag_allow(&budget))
                (void)SLOGF(SLOG_CODE, SLOG_INFO,
                            "[cp-graft] bridge up channel=%u gen=%u linked=%d rejects=%u",
                            s->granted_channel, snapshot_generation, snapshot_pending,
                            s->open_rejects);
#ifdef MHI2Q_GRAFT_QEMU_IAP2_MARKER
            qemu_previous_reply_byte = 0;
#endif
        }

        expire_transmit(s, tx_generation, tx_busy_since, &budget);

        /* A daemon frame is a byte stream, not one RFCOMM packet. The peer's
         * payload limit can be smaller than our requested 5035-byte MTU.
         * Keep the frame intact and reuse the SDK packet only after event 6. */
        if (tx_length && !__atomic_load_n(&s->tx_busy, __ATOMIC_ACQUIRE)) {
            if (!s->connected || s->generation != tx_generation || s->disconnect_kind) {
                tx_length = tx_offset = 0;
                in_used = 0; in_need = 8;
            } else {
#ifdef MHI2Q_GRAFT_QEMU_IAP2_MARKER
                /* The disposable QEMU image has no RFCOMM peer. Exercise
                 * the same chunk scheduler at a three-byte peer limit. */
                int limit = 3;
#else
                SDK_LOCK();
                if (!s->active || s->generation != tx_generation ||
                    s->active->bytes[0x5c] == 4) {
                    SDK_UNLOCK();
                    tx_length = tx_offset = 0;
                    in_used = 0; in_need = 8;
                    continue;
                }
                int limit = RF_MAX_PAYLOAD(s->active);
#endif
                if (limit <= 0) {
#ifndef MHI2Q_GRAFT_QEMU_IAP2_MARKER
                    SDK_UNLOCK();
#endif
                    cause = 6;
                    goto bridge_broken;
                }
                u32 part = tx_length - tx_offset;
                if (part > (u32)limit) part = (u32)limit;
                struct RfPacket *packet = channel_tx_packet(s, s->active);
                u8 *tx_data = channel_tx_data(s, s->active);
                bytes_copy(tx_data, s->from_daemon + 8u + tx_offset, part);
                bytes_zero(packet->bytes, sizeof(packet->bytes));
                *(u8 **)(packet->bytes + 8) = tx_data;
                *(u16 *)(packet->bytes + 12) = (u16)part;
                __atomic_store_n(&s->tx_busy, 1u, __ATOMIC_RELEASE);
                tx_busy_since = monotonic_seconds();
#ifdef MHI2Q_GRAFT_QEMU_IAP2_MARKER
                if (part < tx_length) {
                    __atomic_fetch_or(QEMU_REPLY_FLAGS, 4u, __ATOMIC_RELEASE);
                }
                if (tx_offset == 0 && tx_length >= 6 &&
                    s->from_daemon[8] == 0xff && s->from_daemon[9] == 0x55 &&
                    s->from_daemon[10] == 0x02 && s->from_daemon[11] == 0 &&
                    s->from_daemon[12] == 0xee && s->from_daemon[13] == 0x10)
                    __atomic_fetch_or(QEMU_REPLY_FLAGS, 1u, __ATOMIC_RELEASE);
                for (u32 i = 0; i < part; ++i) {
                    if (qemu_previous_reply_byte == 0xff && tx_data[i] == 0x5a)
                        __atomic_fetch_or(QEMU_REPLY_FLAGS, 2u, __ATOMIC_RELEASE);
                    qemu_previous_reply_byte = tx_data[i];
                }
                struct RfEvent completed = {0};
                completed.code = 6;
                completed.data = packet;
                graft_rf_callback(&s->channel, &completed);
#else
                int sent = RF_SEND(s->active, packet);
                SDK_UNLOCK();
                if (sent != 2) {
                    __atomic_store_n(&s->tx_busy, 0u, __ATOMIC_RELEASE);
                    cause = 7;
                    goto bridge_broken;
                }
#endif
                tx_offset += part;
                if (tx_offset == tx_length) {
                    tx_length = tx_offset = 0;
                    in_used = 0; in_need = 8;
                }
            }
        }

        struct BridgeFrame *out = 0;
        if (!out_length) {
            if (ready_pending) {
                struct BridgeFrame ready;
                ready.type = FRAME_CONNECT_READY;
                ready.service = BRIDGE_SERVICE_CARPLAY;
                ready.length = 0;
                ready.generation = 0;
                frame_header(header, &ready);
                out_length = 8;
            } else if (snapshot_pending) {
                struct BridgeFrame snap;
                snap.type = FRAME_CONNECTED;
                snap.service = snapshot_service;
                snap.length = snapshot_peer_valid ? 6u : 0u;
                snap.generation = snapshot_generation;
                frame_header(header, &snap);
                out_length = 8u + snap.length;
            } else {
                guard_lock(s);
                if (s->queue_count) out = &s->queue[s->queue_read];
                if (out) {
                    frame_header(header, out);
                    out_length = 8u + out->length;
                }
                guard_unlock(s);
            }
        }

        struct PollFd pfd = { fd, 0, 0 };
        if (out_length) pfd.events |= 0x0002; /* POLLOUT */
        if (!tx_length && !__atomic_load_n(&s->tx_busy, __ATOMIC_ACQUIRE))
            pfd.events |= 0x0001; /* POLLRDNORM */
        int polled = POLL(&pfd, 1, 20);
        if (polled < 0 || (pfd.revents & POLL_FAILURES)) { cause = 2; goto bridge_broken; }

        if ((pfd.revents & 0x0002) && out_length) {
            const u8 *data;
            u32 count;
            if (out_offset < 8) {
                data = header + out_offset;
                count = 8u - out_offset;
            } else if (snapshot_pending) {
                data = snapshot_peer + (out_offset - 8u);
                count = out_length - out_offset;
            } else {
                if (!out) out = &s->queue[s->queue_read];
                data = out->data + out_offset - 8u;
                count = out_length - out_offset;
            }
            int written = SEND(fd, data, count, 0x80); /* MSG_DONTWAIT */
            if (written == 0) { cause = 3; goto bridge_broken; }
            if (written > 0) out_offset += (u32)written;
            if (out_offset == out_length) {
                u8 sent_type = header[0];
                u32 sent_generation = header_generation(header);
                if (ready_pending) {
                    ready_pending = 0;
                } else if (snapshot_pending) {
                    snapshot_pending = 0;
                } else {
                    guard_lock(s);
                    s->queue_read = (s->queue_read + 1u) & (QUEUE_SLOTS - 1u);
                    --s->queue_count;
                    guard_unlock(s);
                }
                out_offset = out_length = 0;
                if (sent_type == FRAME_CONNECTED || sent_type == FRAME_DATA)
                    replenish_credit(s, sent_type, sent_generation);
            }
        }

        if (pfd.revents & 0x0001) {
            int got = RECV(fd, s->from_daemon + in_used, in_need - in_used, 0x80);
            if (got == 0) { cause = 4; goto bridge_broken; }
            if (got > 0) {
                in_used += (u32)got;
                if (in_used == 8 && in_need == 8) {
                    u16 length = (u16)s->from_daemon[2] |
                                 (u16)((u16)s->from_daemon[3] << 8);
                    u8 kind = s->from_daemon[0];
                    u32 generation = header_generation(s->from_daemon);
                    if (s->from_daemon[1] > BRIDGE_SERVICE_AA ||
                        !((kind == FRAME_DATA && length && length <= MAX_DATA) ||
                          (kind == FRAME_DISCONNECTED && !length && generation) ||
                          (kind == FRAME_CONNECT_REQUEST && length == 6 && !generation) ||
                          (kind == FRAME_CONNECT_CANCEL && !length && !generation))) {
                        cause = 5;
                        goto bridge_broken;
                    }
                    if (kind == FRAME_DISCONNECTED) {
                        disconnect_generation(s, generation, FRAME_DISCONNECTED, &budget);
                        in_used = 0;
                        continue;
                    }
                    if (kind == FRAME_CONNECT_CANCEL) {
                        if (s->dial_registered) {
                            SDK_LOCK();
                            s->dial_pending = 0;
                            if (s->active != &s->client) s->dial_cancelled = 1;
                            dial_tick(s);
                            SDK_UNLOCK();
                        }
                        in_used = 0;
                        continue;
                    }
                    in_need = 8u + length;
                }
                if (in_used == in_need && in_need > 8) {
                    u32 generation = header_generation(s->from_daemon);
                    u16 length = (u16)(in_need - 8u);
                    if (s->from_daemon[0] == FRAME_CONNECT_REQUEST && s->dial_registered) {
                        SDK_LOCK();
                        dial_begin(s, s->from_daemon + 8, s->from_daemon[1]);
                        SDK_UNLOCK();
                        in_used = 0; in_need = 8;
                    } else if (s->from_daemon[0] == FRAME_DATA &&
                               s->connected && s->generation == generation) {
                        tx_length = length;
                        tx_offset = 0;
                        tx_generation = generation;
                    } else {
                        in_used = 0; in_need = 8;
                    }
                }
            }
        }
        continue;

bridge_broken:
        __atomic_store_n(&s->bridge_ready, 0u, __ATOMIC_RELEASE);
#ifndef MHI2Q_GRAFT_QEMU_SYNTHETIC
        if (s->dial_registered) {
            SDK_LOCK();
            s->dial_pending = 0;
            if (s->active != &s->client) s->dial_cancelled = 1;
            dial_tick(s);
            SDK_UNLOCK();
        }
#endif
        if (fd >= 0) (void)CLOSE(fd);
        fd = -1;
        out_offset = out_length = in_used = 0;
        in_need = 8;
        tx_length = tx_offset = 0;
        snapshot_pending = 0;
#ifdef MHI2Q_GRAFT_QEMU_IAP2_MARKER
        qemu_previous_reply_byte = 0;
#endif
        guard_lock(s);
        s->queue_read = s->queue_write = s->queue_count = 0;
        __atomic_store_n(&s->overflow, 0u, __ATOMIC_RELEASE);
        u32 broken_generation = s->connected ? s->generation : 0;
        guard_unlock(s);
        if (diag_allow(&budget))
            (void)SLOGF(SLOG_CODE, SLOG_WARNING,
                        "[cp-graft] bridge down cause=%u linked=%d; rfcomm %s",
                            cause, broken_generation != 0,
                            broken_generation ? "disconnect requested" : "idle");
        cause = 0;
        if (broken_generation)
            disconnect_generation(s, broken_generation, FRAME_DISCONNECTED, &budget);
        (void)USLEEP(200000);
    }
}

/* Best effort: whatever happens here, CarPlay keeps working. */
static void aa_register(struct GraftState *s) {
    int fd = OPEN64(AA_WIRELESS_ON_FILE, 0);
    if (fd < 0) return;
    (void)CLOSE(fd);
    bytes_copy(s->aa_service_class, aa_service_class_bytes, 19);
    bytes_copy(s->aa_protocol, protocol_bytes, 14);
    *(u16 *)(s->aa_channel.bytes + 12) = 5035;
    *(void (**)(void *,const struct RfEvent *))(s->aa_channel.bytes + 8) = graft_rf_callback;
    *(void **)(s->aa_channel.bytes + 20) = s;
    int status = RF_REGISTER(&s->aa_channel, &s->aa_granted_channel, 0);
    if (!status) {
        s->aa_protocol[13] = s->aa_granted_channel;
        s->aa_attributes[0].id = 1;
        s->aa_attributes[0].length = 19;
        s->aa_attributes[0].value = s->aa_service_class;
        s->aa_attributes[1].id = 4;
        s->aa_attributes[1].length = 14;
        s->aa_attributes[1].value = s->aa_protocol;
        s->aa_record.bytes[8] = 2;
        *(struct SdpAttribute **)(s->aa_record.bytes + 12) = s->aa_attributes;
        status = SDP_ADD(&s->aa_record);
        if (!status)
            s->aa_registered = 1;
        else
            (void)RF_DEREGISTER(&s->aa_channel, &s->aa_granted_channel);
    }
    (void)SLOGF(SLOG_CODE, status ? SLOG_WARNING : SLOG_INFO,
                "[cp-graft] Android Auto service status=%d channel=%u",
                status, s->aa_granted_channel);
}

static void aa_unregister(struct GraftState *s) {
    if (!s->aa_registered) return;
    s->aa_registered = 0;
    (void)SDP_REMOVE(&s->aa_record);
    (void)RF_DEREGISTER(&s->aa_channel, &s->aa_granted_channel);
}

void graft_init(void) {
    struct GraftState *s = ST;
    if (__atomic_exchange_n(&s->once, 1u, __ATOMIC_ACQ_REL)) return;
    s->status = 0xFFFF0002u;
    bytes_zero(s->channel.bytes, 0xB0);
    bytes_zero(s->record.bytes, 0x24);
    bytes_zero(s->carplay_record.bytes, 0x24);
    bytes_zero((u8 *)s->attributes, 24);
    bytes_copy(s->service_class, service_class_bytes, 19);
    bytes_copy(s->protocol, protocol_bytes, 14);
    bytes_copy(s->carplay_service_class, carplay_service_class_bytes, 19);
    *(u16 *)(s->channel.bytes + 12) = 5035;
    *(void (**)(void *,const struct RfEvent *))(s->channel.bytes + 8) = graft_rf_callback;
    *(void **)(s->channel.bytes + 20) = s;
    s->granted_channel = 0;
    int status = RF_REGISTER(&s->channel, &s->granted_channel, 0);
    if (status) {
        s->status = (u32)status;
        (void)SLOGF(SLOG_CODE, SLOG_WARNING,
                    "[cp-graft] init FAILED: rfcomm register status=%d", status);
        return;
    }
    s->protocol[13] = s->granted_channel;
    s->attributes[0].id = 1;
    s->attributes[0].length = 19;
    s->attributes[0].value = s->service_class;
    s->attributes[1].id = 4;
    s->attributes[1].length = 14;
    s->attributes[1].value = s->protocol;
    s->record.bytes[8] = 2;
    *(struct SdpAttribute **)(s->record.bytes + 12) = s->attributes;
    status = SDP_ADD(&s->record);
    if (status) {
        (void)RF_DEREGISTER(&s->channel, &s->granted_channel);
        s->status = (u32)status;
        (void)SLOGF(SLOG_CODE, SLOG_WARNING,
                    "[cp-graft] init FAILED: iAP SDP record status=%d channel=%u",
                    status, s->granted_channel);
        return;
    }
    s->carplay_attribute.id = 1;
    s->carplay_attribute.length = 19;
    s->carplay_attribute.value = s->carplay_service_class;
    s->carplay_record.bytes[8] = 1;
    *(struct SdpAttribute **)(s->carplay_record.bytes + 12) = &s->carplay_attribute;
    status = SDP_ADD(&s->carplay_record);
    if (status) {
        (void)SDP_REMOVE(&s->record);
        (void)RF_DEREGISTER(&s->channel, &s->granted_channel);
        s->status = (u32)status;
        (void)SLOGF(SLOG_CODE, SLOG_WARNING,
                    "[cp-graft] init FAILED: CarPlay SDP record status=%d channel=%u",
                    status, s->granted_channel);
        return;
    }
    aa_register(s);
    /* Register CMGR handler BEFORE starting worker thread so bridge_ready can never
     * become 1 (and accept RFCOMM opens) without CMGR ACL refcounting already armed. */
    u32 cmgr_ok = 0;
#ifndef MHI2Q_GRAFT_QEMU_SYNTHETIC
    (void)UNLINK(LOCAL_ADDRESS_FILE);
    if (CMGR_REGISTER(&s->dial_cmgr, (void *)dial_cmgr_callback) == 0) s->dial_registered = 1;
    if (CMGR_REGISTER(&s->cmgr, (void *)graft_cmgr_callback) == 0) {
        __atomic_store_n(&s->cmgr_registered, 1u, __ATOMIC_RELEASE);
        cmgr_ok = 1;
    }
#endif
    if (PTHREAD_CREATE(&s->worker_tid, 0, graft_worker, 0) != 0) {
        aa_unregister(s);
        (void)SDP_REMOVE(&s->carplay_record);
        (void)SDP_REMOVE(&s->record);
        (void)RF_DEREGISTER(&s->channel, &s->granted_channel);
        s->status = 0xFFFF0001u;
        (void)SLOGF(SLOG_CODE, SLOG_WARNING,
                    "[cp-graft] init FAILED: worker thread; registration removed");
    } else {
        s->status = 0;
        __atomic_store_n(&s->discovery_ready, 1u, __ATOMIC_RELEASE);
        /* SDP_ADD queued its EIR refreshes before discovery_ready became
         * visible. Request one more refresh after complete registration. */
        int eir = EIR_REQUEST();
        (void)SLOGF(SLOG_CODE, SLOG_INFO,
                    "[cp-graft] init ok: rfcomm channel=%u, iAP+CarPlay SDP records added, cmgr=%u, EIR refresh rc=%d",
                    s->granted_channel, cmgr_ok, eir);
#ifdef MHI2Q_GRAFT_QEMU_SYNTHETIC
        /* Disposable QEMU build only: drive the real callback and socket
         * worker without claiming a Blue SDK or phone connection. */
#ifdef MHI2Q_GRAFT_QEMU_IAP2_MARKER
        static const u8 probe_bytes[] = {0xff, 0x55, 0x02, 0x00, 0xee, 0x10};
#else
        static const u8 probe_bytes[] = "IAP2-QEMU-RX";
#endif
        struct RfEvent connected = {0};
        connected.code = 2;
        graft_rf_callback(&s->channel, &connected);
        struct RfEvent received = {0};
        received.code = 5;
#ifdef MHI2Q_GRAFT_QEMU_IAP2_MARKER
        received.length = (u16)sizeof(probe_bytes);
#else
        received.length = (u16)(sizeof(probe_bytes) - 1u);
#endif
        received.data = (void *)probe_bytes;
        graft_rf_callback(&s->channel, &received);
#endif
    }
}

#ifndef MHI2Q_GRAFT_HOST_TEST
/* At EIR_HOOK: r7 is the EIR buffer, r0/r2 its current length, r6 is the
 * BluetoothServices instance. Replay its displaced store before resuming. */
__attribute__((naked, visibility("default"))) void graft_eir_hook(void) {
    __asm__ volatile(
        "stmdb sp!, {r1,r3,r12,lr}\n"
        "mov r1, r2\n"
        "mov r0, r7\n"
        "bl graft_augment_eir\n"
        "mov r2, r0\n"
        "ldmia sp!, {r1,r3,r12,lr}\n"
        "strb r0, [r6,#0x40c]\n"
#ifdef MHI2Q_GRAFT_DYNAMIC
        "ldr pc, graft_eir_resume_lit\n"
        ".global graft_eir_resume_lit\n"
        "graft_eir_resume_lit: .word 0\n"
#else
        "ldr pc, =0x12a714\n"
        ".ltorg\n"
#endif
    );
}

__attribute__((naked, visibility("default"))) void graft_hook(void) {
    __asm__ volatile(
        "stmdb sp!, {r0-r3,r12,lr}\n"
        "bl graft_init\n"
        "ldmia sp!, {r0-r3,r12,lr}\n"
        "ldrb r3, [r5,#0x764]\n"
#ifdef MHI2Q_GRAFT_DYNAMIC
        "ldr pc, graft_hook_resume_lit\n"
        ".global graft_hook_resume_lit\n"
        "graft_hook_resume_lit: .word 0\n"
#else
        "ldr pc, =0x11ecd4\n"
        ".ltorg\n"
#endif
    );
}
#endif
