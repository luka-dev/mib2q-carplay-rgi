/*
 * CarPlay Hook Framework - Main API
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#ifndef CARPLAY_HOOK_FRAMEWORK_H
#define CARPLAY_HOOK_FRAMEWORK_H

#include "common.h"
#include "logging.h"
#include "bus.h"
#include "iap2_protocol.h"

typedef struct hook_module hook_module_t;
typedef struct hook_context hook_context_t;

/* Callback Types */
typedef bool (*hook_msg_handler_t)(hook_context_t* ctx, const iap2_frame_t* frame);
typedef size_t (*hook_identify_patcher_t)(hook_context_t* ctx, uint8_t* buf, size_t len, size_t max_len);
typedef void (*hook_state_callback_t)(hook_context_t* ctx, int event, void* event_data);

/* Called when transport sends a frame - for injection triggers */
typedef void (*hook_transport_callback_t)(hook_context_t* ctx, uint16_t msgid);

/* ---- AirPlay seams -------------------------------------------------------
 * Four stock libairplay entry points are needed by more than one module, and
 * an ELF symbol can only have one definition in this shared object.  The
 * framework owns them (framework/airplay_seams.c) and modules subscribe here
 * instead of one module interposing on another's behalf.
 *
 * Callbacks run in module priority order. Request callbacks start with result=0
 * and may reject before stock runs. Response callbacks receive stock's result; a module that cannot fulfil its part of the negotiation writes a
 * non-zero error into it, and later callbacks see it — the same threading the
 * single hand-written wrapper used to do with a local `ret`. */
typedef struct {
    void* session;
    void* request;
    void* response;         /* NULL in the request phase */
    uint32_t sequence;      /* per-SETUP, assigned before stock runs */
    int result;
} hook_setup_ctx_t;

typedef struct {
    void* session;
    uint32_t flags;
    const void* command;
    const void* qualifier;
    const void* params;
    void** response_out;
    int result;
    int handled;
    char command_text[96];
    uint64_t feedback_epoch;
    uint32_t trace_sequence;
    int feedback_query;
    int feedback_nonmedia;
    int tracing;
} hook_control_ctx_t;

typedef void (*hook_setup_callback_t)(hook_setup_ctx_t* setup);
typedef void (*hook_server_info_callback_t)(void* session, void* info);
typedef void (*hook_teardown_callback_t)(void* session, void* request, int reason);
typedef void (*hook_control_callback_t)(hook_control_ctx_t* control);

typedef struct {
    /* AirPlayReceiverSessionSetup: before stock, after stock, and after every
     * module has finished merging the response (for capture/diagnostics). */
    hook_setup_callback_t on_setup_request;
    hook_setup_callback_t on_setup_response;
    hook_setup_callback_t on_setup_response_final;
    /* AirPlayCopyServerInfo: the /info dictionary stock just built. */
    hook_server_info_callback_t on_server_info;
    hook_server_info_callback_t on_server_info_final;
    /* AirPlayReceiverSessionTearDown, before stock frees the session.
     * Full teardown (NULL or absent/empty streams) is normalized to request=NULL;
     * a non-NULL request always has a nonempty, selective stream list. */
    hook_teardown_callback_t on_teardown;
    /* After stock has stopped/joined its stream workers. */
    hook_teardown_callback_t on_teardown_final;
    /* AirPlayReceiverSessionControl: before stock (allowing a module to claim
     * commands stock 210 does not implement, such as suggestUI) and after stock
     * (for response mutation/caching and diagnostics). */
    hook_control_callback_t on_control;
    hook_control_callback_t on_control_response;
} hook_airplay_seams_t;

/* The 210 HTTP adapter owns the binary ABI. Modules own protocol state.
 * read/write callbacks return 1 when handled and put an OSStatus in result. */
typedef struct {
    int (*on_open)(void *connection);
    void (*on_close)(void *connection);
    void (*on_close_final)(void *connection);
    int (*on_request)(void *connection, void *message, int *result);
    int (*on_read)(int fd, void *message, int *result);
    int (*on_write)(int fd, struct iovec **vectors, int *count, int *result);
    int (*on_write_done)(int fd, int result);
} hook_http_seams_t;

/* State Events */
#define HOOK_EVENT_INIT             1
#define HOOK_EVENT_SHUTDOWN         2
#define HOOK_EVENT_DISCONNECT       3
#define HOOK_EVENT_IDENTIFY_START   5
#define HOOK_EVENT_IDENTIFY_OK      6
#define HOOK_EVENT_IDENTIFY_END     7
#define HOOK_EVENT_AUTH_DONE        8
#define HOOK_EVENT_RESYNC           9

/* Hook Module Definition.
 *
 * Everything a module needs from the framework is declared here; the framework
 * knows no module by name.  Lifecycle, the iAP2 message/Identify/state seams,
 * the raw transport taps and the AirPlay seams all come from this one table. */
typedef struct {
    const char* name;
    hook_priority_t priority;
    const uint16_t* msg_filter;
    size_t msg_filter_count;
    hook_msg_handler_t on_message;
    hook_identify_patcher_t on_identify;
    hook_state_callback_t on_state;
    hook_transport_callback_t on_transport_send;  /* Called on outgoing transport frames */

    /* Lifecycle.  on_init runs once from the framework's first real Cinemo
     * boundary (never an ELF constructor); on_shutdown runs from the framework
     * destructor in reverse table order, before the injection worker and bus
     * are stopped. */
    void (*on_init)(void);
    void (*on_shutdown)(void);

    /* Raw NmeTransport::Recv link bytes, and a session-boundary reset fired on
     * a new Identify so partial reassembly cannot cross sessions. */
    hook_transport_recv_sink_t on_transport_recv;
    hook_transport_recv_reset_t on_transport_recv_reset;
    /* Negotiated, ordered file payload; link validation belongs to daemon. */
    void (*on_file_transfer)(const uint8_t *,size_t);

    hook_airplay_seams_t airplay;

    hook_http_seams_t http;

    void* user_data;
} hook_module_def_t;

/* The shipping module set, in initialisation order (hook/main.c).  This is the
 * only place a module is named; adding one is a line there plus its own def. */
extern const hook_module_def_t* const hook_module_table[];
extern const size_t hook_module_table_count;

/* Stock iAP2 passthrough context.  The link-session id is captured from the
 * most recent stock NmeTransport::Send.  The live ICinemoIAP handle is owned
 * separately by the framework (with a COM AddRef) and SendIAP2 allocates fresh
 * FF5A sequence/ack/checksums inside the stock Cinemo stack. */
typedef struct {
    uint8_t link_session;
    uint32_t generation;   /* one iAP2 link session, never one send; monotonic */
    bool linked;           /* a stock link frame was seen since the last Identify */
    bool valid;
} injection_ctx_t;

/* A stock link frame on `session`.  A new generation only when the link session
 * changes: bumping it on every stock send made the worker drop a frame queued
 * from Encode whenever the stock message's own Send won the race, and one-shot
 * StartListUpdates (0x4170) was then lost for the whole session. */
static inline void inject_note_link(injection_ctx_t* inj, uint8_t session) {
    if (!inj->linked || inj->link_session != session) {
        if (++inj->generation == 0) inj->generation = 1;
    }
    inj->link_session = session;
    inj->linked = true;
}

/* Identify boundary.  generation is kept, so a frame queued for the old link
 * can never match the next one. */
static inline void inject_unlink(injection_ctx_t* inj) {
    inj->linked = false;
    inj->valid = false;
}

/* Cinemo ICinemoIAP::SendIAP2 returns rc=13 during the 15-80 ms window after
 * 0xAA05 (AuthComplete) before Cinemo finishes its post-auth state transition
 * (causing wired 0xAD00 StartAppLinks and initial 0xA101 VehicleStatusUpdate
 * to fail on the first attempt). Retry only rc=13 before any send has succeeded
 * or hit a terminal link error on this generation. */
#define INJECT_CINEMO_RC_NOT_READY    13
#define INJECT_NOT_READY_MAX_RETRIES  4u

static inline long inject_not_ready_retry_delay_ms(int rc, unsigned int attempt,
                                                   uint32_t item_gen,
                                                   uint32_t last_send_ok_gen,
                                                   uint32_t last_link_err_gen) {
    static const long delays_ms[INJECT_NOT_READY_MAX_RETRIES] = { 50L, 100L, 150L, 250L };
    if (rc != INJECT_CINEMO_RC_NOT_READY) return 0L;
    if (attempt >= INJECT_NOT_READY_MAX_RETRIES) return 0L;
    if (last_send_ok_gen != 0u && last_send_ok_gen == item_gen) return 0L;
    if (last_link_err_gen != 0u && last_link_err_gen == item_gen) return 0L;
    return delays_ms[attempt];
}

/* Hook Context */
struct hook_context {
    msg_direction_t direction;
    uint16_t msgid;
    const uint8_t* raw_buf;
    size_t raw_len;

    /* Session state */
    bool identify_patched;
    bool identify_accepted;
    bool auth_done;
    bool session_active;
#if ENABLE_STATE_TRACE
    /* Stable across every iAP2/AirPlay/QSA marker for one physical Identify
     * cycle.  inject.generation advances per iAP2 link session; this per Identify cycle. */
    uint32_t lifecycle_generation;
#endif

    /* Component info */
    uint16_t rgd_component_id;
    bool rgd_component_valid;

    /* Extra-message injection state. */
    injection_ctx_t inject;

    /* Module being called */
    hook_module_t* current_module;

    void* _priv;
};

/* Framework API */
hook_result_t hook_framework_init(void);
void hook_framework_shutdown(void);
hook_result_t hook_framework_register_module(const hook_module_def_t* def);
hook_result_t hook_framework_unregister_module(const char* name);
hook_context_t* hook_framework_get_context(void);

/* Registered modules in priority order, for the framework-owned seam files.
 * The list is built once under pthread_once before any seam can fire, so these
 * are read without the framework lock — same rule the message dispatcher and
 * state notifier already follow.  Returns NULL past the end or for a module
 * that has been deactivated. */
size_t hook_framework_module_count(void);
const hook_module_def_t* hook_framework_module_at(size_t index);

/* Injection API - queues an additional semantic frame for the dedicated
 * ICinemoIAP::SendIAP2 worker; it never replaces a stock semantic message,
 * copies FF5A state, or blocks the caller in stock transport code. */
hook_result_t hook_inject_frame(const uint8_t* frame, size_t len);
hook_result_t hook_inject_message(uint16_t msgid, const uint8_t* payload, size_t payload_len);

/* Identify patchers only (ctx->_priv is the outgoing NmeArray): make room for new_len bytes.
 * Returns the (possibly moved) buffer with *out_cap set, or NULL when the array fails its
 * sanity checks, in which case the caller must skip its append.  Never call it elsewhere. */
uint8_t* hook_identify_grow(hook_context_t* ctx, size_t len, size_t new_len, size_t* out_cap);

/* State Query */
bool hook_is_ready(void);
bool hook_is_active(void);
uint16_t hook_get_component_id(void);
void hook_note_ncm_carrier(const char* stage);

#endif /* CARPLAY_HOOK_FRAMEWORK_H */
