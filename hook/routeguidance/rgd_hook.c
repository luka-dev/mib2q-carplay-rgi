/*
 * Route Guidance Hook Module Implementation
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#include "rgd_hook.h"
#include <time.h>

DEFINE_LOG_MODULE(RGD);

/*
 * CarPlay route-guidance state=0 handling.
 *
 * iOS Maps uses route_state=0 both for real route end and as a reset
 * frame during reroute:
 *
 *   REROUTING(5) -> NO_ROUTE_SET(0) -> new route/maneuver data -> active
 *
 * Native iAP2 can absorb that reset cheaply.  Our Java side owns BAP and
 * renderer lifecycle, so forwarding the intermediate zero tears down the
 * HUD/VC renderer and causes visible flicker.  Treat state=0 as pending
 * until either:
 *   - hard-clear evidence arrives (disconnect/source_supports_rg=0), or
 *   - active-route evidence arrives (state>0, 0x5202, 0x5204, non-empty
 *     maneuver data), or
 *   - non-reroute iOS silence reaches the fallback deadline.
 *
 * Reroute resets intentionally have no timeout.  With poor connectivity,
 * Maps can sit in REROUTING for a long time; timing that out as "route
 * ended" would be worse than keeping the last stable cluster state.
 */
#define ROUTE_ZERO_NORMAL_GRACE_MS    800

/* A 0x5200 sent while the phone is still restoring a pre-existing Maps route
 * can be accepted without producing the initial 0x5201/2/4 snapshot.  The old
 * one-shot trigger then stayed latched forever.  Retry quickly through the HU /
 * phone start race, then very slowly until the first real RGI message proves
 * that the subscription is alive. */
#define RGD_START_FAST_RETRY_MS       2000
#define RGD_START_SLOW_RETRY_MS      30000
#define RGD_START_FAST_ATTEMPTS          5

static uint64_t now_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000);
}

/* Protects the debounce fields in g_rgd against the heartbeat tick
 * (rgd_periodic_tick, runs on bus heartbeat thread) racing with the
 * iAP2 callback thread inside rgd_message_handler. The timer also holds it
 * through bus enqueue, so a resumed route cannot overtake its deferred stop.
 * Enqueue does not perform socket I/O or call back into this module. */
static pthread_mutex_t g_rgd_debounce_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_rgd_start_lock = PTHREAD_MUTEX_INITIALIZER;

/* Forward decl — implemented after rgd_update_t is in scope. */
void rgd_periodic_tick(void);

/* Module state */
static struct {
    bool active;
    bool sent_5200;
    bool sent_5203;
    bool got_520x;
    uint16_t component_id;
    bool component_valid;
    uint64_t last_5200_ms;
    unsigned int start_5200_attempts;
    uint32_t start_gen;
    bool handoff_hold;

    /* MHI3-like maneuver storage mapping:
     * iOS uses monotonically increasing maneuver indexes (can exceed small caches).
     * The MHI3 stack stores a bounded vector and drops oldest when capacity is exceeded.
     *
     * We can't expose arbitrary-key maps through the text bus easily, so we remap iOS maneuver indexes
     * to fixed slots [0..MANEUVER_CACHE_SIZE-1] and publish maneuver_list as slot order.
     */
	    bool have_update;
	    uint8_t last_route_state;
	    /* Monotonic timestamp/deadline for a pending route_state=0.
	     * 0 = no pending zero. */
	    uint64_t state_zero_started_ms;
	    uint64_t state_zero_deadline_ms;
	    bool state_zero_from_reroute;
	    /* Last route_state actually emitted on the bus (after debounce).
	     * Distinct from last_route_state which tracks raw iOS state. */
	    uint8_t emitted_route_state;
	    uint16_t current_list[MAX_MANEUVER_LIST];
	    bool current_list_present; /* true if 0x5201 included ManeuverList TLV (can be empty) */
	    uint16_t current_list_count;
	    uint16_t slot_to_iap_idx[MANEUVER_CACHE_SIZE]; /* 0xFFFF = empty */
	    uint32_t slot_seq[MANEUVER_CACHE_SIZE];        /* LRU order for eviction */
	    uint32_t slot_ver[MANEUVER_CACHE_SIZE];        /* assignment version (bumps only on reassignment) */
	    uint32_t seq_counter;
	    uint32_t ver_counter;
    uint64_t route_generation; /* survives slot-version reuse at native route reset */
	    uint16_t highest_list_index;  /* max iOS index ever seen in maneuver_list */
	    /*
	     * Lane guidance is keyed by iOS composedGuidanceEventIndex, not by
	     * maneuver index.  Keep it in a separate bounded cache so a future
	     * maneuver occupying slot 0 cannot mask lane-guidance index 0.
	     */
	    uint16_t lane_slot_to_iap_idx[MANEUVER_CACHE_SIZE]; /* 0xFFFF = empty */
	    uint32_t lane_slot_born[MANEUVER_CACHE_SIZE];       /* insertion order; lookups never touch it */
	    uint32_t lane_born_counter;
	    rgd_lane_guidance_t lane_cache[MANEUVER_CACHE_SIZE];
	    bool lane_slot_published[MANEUVER_CACHE_SIZE];
	    /*
	     * Per-slot maneuver data cache.
	     * Cache the last 0x5202 data per slot and re-publish it inside the
	     * 0x5201 bus snapshot when maneuver_list is present.  This ensures Java
	     * gets slot data atomically with the maneuver_list.
	     */
	    rgd_maneuver_t slot_cache[MANEUVER_CACHE_SIZE];
	    /* Per-slot provenance across provider transitions (0=bound to cached
	     * source, 1=arrived since last 0x5201 while active, 2=arrived while idle
	     * before the incoming route's 0x5201 named its provider). */
	    uint8_t slot_origin[MANEUVER_CACHE_SIZE];
	    uint8_t lane_slot_origin[MANEUVER_CACHE_SIZE];
	    /* Last merged 0x5201 snapshot (used to make bus writes full-state). */
	    rgd_update_t update_cache;
		} g_rgd = {
    .active = false,
    .sent_5200 = false,
    .sent_5203 = false,
    .got_520x = false,
    .component_id = 0x0010,
    .component_valid = false,
    .last_5200_ms = 0,
    .start_5200_attempts = 0,
	    .have_update = false,
	    .last_route_state = 0,
	    .state_zero_started_ms = 0,
	    .state_zero_deadline_ms = 0,
	    .state_zero_from_reroute = false,
	    .emitted_route_state = 0,
	    .current_list_present = false,
	    .current_list_count = 0,
	    .seq_counter = 0,
	    .ver_counter = 0,
	    .highest_list_index = 0
	};

/* Forward declarations */
static bool rgd_message_handler(hook_context_t* ctx, const iap2_frame_t* frame);
static size_t rgd_identify_patcher(hook_context_t* ctx, uint8_t* buf, size_t len, size_t max_len);
static void rgd_state_handler(hook_context_t* ctx, int event, void* event_data);
static void rgd_transport_handler(hook_context_t* ctx, uint16_t msgid);
static void write_bus_update_partial(const rgd_update_t* upd);
static void write_bus_maneuver_partial(const rgd_maneuver_t* man);
static void write_bus_lane_guidance_partial(const rgd_lane_guidance_t* lane);
static void write_bus_snapshot_from_cache(int extra_slot, const rgd_maneuver_t* extra_man,
                                          const rgd_update_t* current_upd);
static void write_slot_data_keys(bus_text_builder_t* b, unsigned slot, const rgd_maneuver_t* man);
static void write_lane_data_keys(bus_text_builder_t* b, unsigned slot, const rgd_lane_guidance_t* lane);
static void write_lane_clear_keys(bus_text_builder_t* b, unsigned slot);
static void rgd_lazy_init(void);

static void rgd_update_cache_reset(void) {
    memset(&g_rgd.update_cache, 0, sizeof(g_rgd.update_cache));
}

/* The source belongs to the navigation provider, not a single route. Soft
 * reroute/reset frames need not repeat its name. Hard clear/disconnect still
 * use rgd_update_cache_reset() and remove it. */
static void rgd_route_cache_reset(void) {
    char source[sizeof(g_rgd.update_cache.source_name)];
    bool present = (g_rgd.update_cache.present & RGD_UPD_SOURCE_NAME) != 0;
    memcpy(source, g_rgd.update_cache.source_name, sizeof(source));
    rgd_update_cache_reset();
    if (present) {
        memcpy(g_rgd.update_cache.source_name, source, sizeof(source));
        g_rgd.update_cache.present |= RGD_UPD_SOURCE_NAME;
    }
}

static void rgd_cancel_pending_zero_locked(const char* why, uint8_t active_state) {
    if (g_rgd.state_zero_started_ms == 0) return;
    LOG_INFO(LOG_MODULE, "Route reset canceled by %s (state=%u, reroute=%d)",
             why ? why : "active evidence", active_state,
             g_rgd.state_zero_from_reroute ? 1 : 0);
    g_rgd.state_zero_started_ms = 0;
    g_rgd.state_zero_deadline_ms = 0;
    g_rgd.state_zero_from_reroute = false;
}

static void rgd_cancel_pending_zero(const char* why) {
    pthread_mutex_lock(&g_rgd_debounce_lock);
    rgd_cancel_pending_zero_locked(why, g_rgd.last_route_state);
    pthread_mutex_unlock(&g_rgd_debounce_lock);
}

static bool rgd_update_has_active_evidence(const rgd_update_t* upd) {
    if (!upd) return false;
    if ((upd->present & RGD_UPD_ROUTE_STATE) && upd->route_state > 0) return true;
    if ((upd->present & RGD_UPD_MANEUVER_COUNT) && upd->maneuver_count > 0) return true;
    if ((upd->present & RGD_UPD_MANEUVER_LIST) && upd->maneuver_list_count > 0) return true;
    if ((upd->present & RGD_UPD_DIST_TO_MANEUVER) && upd->dist_to_maneuver > 0) return true;
    if ((upd->present & RGD_UPD_DISTANCE_REMAINING) && upd->distance_remaining > 0) return true;
    if ((upd->present & RGD_UPD_DESTINATION) && upd->destination[0] != '\0') return true;
    if ((upd->present & RGD_UPD_CURRENT_ROAD) && upd->current_road[0] != '\0') return true;
    return false;
}

static void rgd_update_cache_merge(const rgd_update_t* upd) {
    rgd_update_t* c = &g_rgd.update_cache;
    if (!upd) return;

    /* These scalars belong to the current list head, not the whole route.
     * Invalidate before merging so fresh distance in this same update wins.
     * With no previous head, retain distance that arrived ahead of the list. */
    if ((upd->present & RGD_UPD_MANEUVER_LIST)
            && (c->present & RGD_UPD_MANEUVER_LIST) && c->maneuver_list_count > 0
            && (upd->maneuver_list_count == 0 || upd->maneuver_list[0] != c->maneuver_list[0])) {
        c->present &= ~(RGD_UPD_DIST_TO_MANEUVER | RGD_UPD_DIST_TO_MANEUVER_STR | RGD_UPD_DIST_TO_MANEUVER_UNI);
        c->dist_to_maneuver = 0;
        c->dist_to_maneuver_string[0] = '\0';
        c->dist_to_maneuver_units = 0;
    }

    if (upd->present & RGD_UPD_COMPONENT_IDS) {
        c->component_count = upd->component_count;
        if (c->component_count > MAX_COMPONENT_LIST) c->component_count = MAX_COMPONENT_LIST;
        memcpy(c->component_ids, upd->component_ids, sizeof(c->component_ids));
    }
    if (upd->present & RGD_UPD_ROUTE_STATE) c->route_state = upd->route_state;
    if (upd->present & RGD_UPD_MANEUVER_STATE) c->maneuver_state = upd->maneuver_state;
    if (upd->present & RGD_UPD_CURRENT_ROAD) memcpy(c->current_road, upd->current_road, sizeof(c->current_road));
    if (upd->present & RGD_UPD_DESTINATION) memcpy(c->destination, upd->destination, sizeof(c->destination));
    if (upd->present & RGD_UPD_ETA) c->eta = upd->eta;
    if (upd->present & RGD_UPD_TIME_REMAINING) c->time_remaining = upd->time_remaining;
    if (upd->present & RGD_UPD_DISTANCE_REMAINING) c->distance_remaining = upd->distance_remaining;
    if (upd->present & RGD_UPD_DISTANCE_STRING) memcpy(c->distance_string, upd->distance_string, sizeof(c->distance_string));
    if (upd->present & RGD_UPD_DISTANCE_UNITS) c->distance_units = upd->distance_units;
    if (upd->present & RGD_UPD_DIST_TO_MANEUVER) c->dist_to_maneuver = upd->dist_to_maneuver;
    if (upd->present & RGD_UPD_DIST_TO_MANEUVER_STR) memcpy(c->dist_to_maneuver_string, upd->dist_to_maneuver_string, sizeof(c->dist_to_maneuver_string));
    if (upd->present & RGD_UPD_DIST_TO_MANEUVER_UNI) c->dist_to_maneuver_units = upd->dist_to_maneuver_units;
    if (upd->present & RGD_UPD_MANEUVER_COUNT) c->maneuver_count = upd->maneuver_count;
    if (upd->present & RGD_UPD_MANEUVER_LIST) {
        c->maneuver_list_count = upd->maneuver_list_count;
        if (c->maneuver_list_count > MAX_MANEUVER_LIST) c->maneuver_list_count = MAX_MANEUVER_LIST;
        memcpy(c->maneuver_list, upd->maneuver_list, sizeof(c->maneuver_list));
    }
    if (upd->present & RGD_UPD_VISIBLE_IN_APP) c->visible_in_app = upd->visible_in_app;
    if (upd->present & RGD_UPD_LANE_INDEX) c->lane_guidance_index = upd->lane_guidance_index;
    if (upd->present & RGD_UPD_LANE_TOTAL) c->lane_guidance_total = upd->lane_guidance_total;
    if (upd->present & RGD_UPD_LANE_SHOWING) c->lane_guidance_showing = upd->lane_guidance_showing;
    if (upd->present & RGD_UPD_SOURCE_NAME) memcpy(c->source_name, upd->source_name, sizeof(c->source_name));
    if (upd->present & RGD_UPD_SOURCE_SUPPORTS_RG) c->source_supports_route_guidance = upd->source_supports_route_guidance;

    c->present |= upd->present;
    if ((upd->present & RGD_UPD_SOURCE_SUPPORTS_RG) && !upd->source_supports_route_guidance) {
        c->source_name[0] = '\0';
        c->present &= ~RGD_UPD_SOURCE_NAME;
    }
}

		static void rgd_maneuver_map_reset(void) {
            /* Java may never see a debounced route_state=0. A monotonic-clock
             * generation distinguishes reused slot versions, including a new
             * hook process while the Java session is still alive. */
            uint64_t generation = now_monotonic_ms();
            if (generation <= g_rgd.route_generation)
                generation = g_rgd.route_generation + 1;
            g_rgd.route_generation = generation;
		    g_rgd.current_list_present = false;
		    g_rgd.current_list_count = 0;
		    g_rgd.seq_counter = 0;
		    g_rgd.ver_counter = 0;
		    g_rgd.highest_list_index = 0;
		    g_rgd.lane_born_counter = 0;
	    for (int i = 0; i < MANEUVER_CACHE_SIZE; i++) {
	        g_rgd.slot_to_iap_idx[i] = 0xFFFF;
	        g_rgd.slot_seq[i] = 0;
	        g_rgd.slot_ver[i] = 0;
	        g_rgd.slot_cache[i].present = 0;
	        g_rgd.slot_origin[i] = 0;
	        g_rgd.lane_slot_to_iap_idx[i] = 0xFFFF;
	        g_rgd.lane_slot_born[i] = 0;
	        g_rgd.lane_cache[i].present = 0;
	        g_rgd.lane_slot_origin[i] = 0;
		    }
		}

static const uint64_t RGD_UPD_WRITE_MASK = RGD_UPD_ROUTE_STATE |
                                            RGD_UPD_MANEUVER_STATE |
                                            RGD_UPD_DISTANCE_REMAINING |
                                            RGD_UPD_DIST_TO_MANEUVER |
                                            RGD_UPD_ETA |
                                            RGD_UPD_TIME_REMAINING |
                                            RGD_UPD_CURRENT_ROAD |
                                            RGD_UPD_DESTINATION |
                                            RGD_UPD_DISTANCE_UNITS |
                                            RGD_UPD_DIST_TO_MANEUVER_UNI |
                                            RGD_UPD_DISTANCE_STRING |
                                            RGD_UPD_DIST_TO_MANEUVER_STR |
                                            RGD_UPD_LANE_INDEX |
                                            RGD_UPD_LANE_TOTAL |
                                            RGD_UPD_LANE_SHOWING |
                                            RGD_UPD_SOURCE_NAME |
                                            RGD_UPD_SOURCE_SUPPORTS_RG |
                                            RGD_UPD_VISIBLE_IN_APP |
                                            RGD_UPD_COMPONENT_IDS |
                                            RGD_UPD_MANEUVER_COUNT |
                                            RGD_UPD_MANEUVER_LIST;

/*
 * Reset previous-provider state on a 0x5201 source_name boundary without
 * discarding 0x5202/0x5204 packets that already arrived ahead of this 0x5201
 * for the incoming route (iOS CRAccNavController and Apple Maps send 0x5202
 * and 0x5204 before 0x5201, and CRAccNavProvider's resetActiveComponents frame
 * omits source_name).
 */
static void rgd_reset_for_source_change(bool keep_staged) {
    if (!keep_staged) {
        rgd_maneuver_map_reset();
        return;
    }
    uint64_t generation = now_monotonic_ms();
    if (generation <= g_rgd.route_generation)
        generation = g_rgd.route_generation + 1;
    g_rgd.route_generation = generation;
    g_rgd.current_list_present = false;
    g_rgd.current_list_count = 0;
    g_rgd.highest_list_index = 0;
    for (int i = 0; i < MANEUVER_CACHE_SIZE; i++) {
        if (g_rgd.slot_origin[i] == 0) {
            g_rgd.slot_to_iap_idx[i] = 0xFFFF;
            g_rgd.slot_seq[i] = 0;
            g_rgd.slot_ver[i] = 0;
            g_rgd.slot_cache[i].present = 0;
        } else {
            g_rgd.slot_origin[i] = 0;
        }
        if (g_rgd.lane_slot_origin[i] == 0) {
            g_rgd.lane_slot_to_iap_idx[i] = 0xFFFF;
            g_rgd.lane_slot_born[i] = 0;
            g_rgd.lane_cache[i].present = 0;
        } else {
            g_rgd.lane_slot_origin[i] = 0;
        }
    }
}

/* True once an active 0x5201 route snapshot exists in update_cache, so late
 * 0x5202/0x5204 packets can immediately refresh Java.  When 0x5202/0x5204
 * precede the route's first active 0x5201, they stay staged in cache and ship
 * atomically with that 0x5201. */
static bool rgd_has_publishable_route_cache(void) {
    uint64_t route_keys = g_rgd.update_cache.present
        & (RGD_UPD_WRITE_MASK & ~(RGD_UPD_SOURCE_NAME | RGD_UPD_SOURCE_SUPPORTS_RG | RGD_UPD_COMPONENT_IDS));
    if (route_keys == 0) return false;
    if ((g_rgd.update_cache.present & RGD_UPD_ROUTE_STATE)
            && g_rgd.update_cache.route_state == RGD_STATE_NOT_ACTIVE) {
        return false;
    }
    return true;
}

/*
 * Helper: check if an iAP2 index is in the active ManeuverList.
 * Slots for active maneuvers must never be evicted.
 */
static bool rgd_is_active_index(uint16_t iap_idx) {
    if (!g_rgd.current_list_present) return false;
    for (uint16_t i = 0; i < g_rgd.current_list_count; i++) {
        if (g_rgd.current_list[i] == iap_idx) return true;
    }
    return false;
}

static int rgd_find_slot_for_iap_index_no_touch(uint16_t idx) {
    for (int s = 0; s < MANEUVER_CACHE_SIZE; s++) {
        if (g_rgd.slot_to_iap_idx[s] == idx) return s;
    }
    return -1;
}

static int rgd_slot_for_iap_index(uint16_t idx, bool create) {
    /* Find existing mapping - touch seq (LRU refresh) so actively
     * used slots don't become eviction victims. */
    for (int s = 0; s < MANEUVER_CACHE_SIZE; s++) {
        if (g_rgd.slot_to_iap_idx[s] == idx) {
            g_rgd.slot_seq[s] = ++g_rgd.seq_counter;
            return s;
        }
    }
    if (!create) return -1;

    /* Find free slot — new assignment bumps both LRU seq and version */
    for (int s = 0; s < MANEUVER_CACHE_SIZE; s++) {
        if (g_rgd.slot_to_iap_idx[s] == 0xFFFF) {
            g_rgd.slot_to_iap_idx[s] = idx;
            g_rgd.slot_seq[s] = ++g_rgd.seq_counter;
            g_rgd.slot_ver[s] = ++g_rgd.ver_counter;
            g_rgd.slot_origin[s] = 0;
            return s;
        }
    }

    /* Evict oldest slot, but NEVER evict slots in the active ManeuverList.
     * Without this protection, incoming 0x5202 data for future maneuvers
     * can evict slots still being displayed on the cluster, causing the
     * icon to get stuck on a stale maneuver direction. */
    int victim = -1;
    uint32_t best = UINT32_MAX;
    for (int s = 0; s < MANEUVER_CACHE_SIZE; s++) {
        if (rgd_is_active_index(g_rgd.slot_to_iap_idx[s])) continue;
        if (g_rgd.slot_seq[s] < best) {
            best = g_rgd.slot_seq[s];
            victim = s;
        }
    }
    if (victim < 0) {
        /* All slots are in the active list (shouldn't happen with MANEUVER_CACHE_SIZE=32 slots
         * and max 2-3 active maneuvers).  Fall back to true LRU. */
        best = UINT32_MAX;
        for (int s = 0; s < MANEUVER_CACHE_SIZE; s++) {
            if (g_rgd.slot_seq[s] < best) {
                best = g_rgd.slot_seq[s];
                victim = s;
            }
        }
    }
    g_rgd.slot_to_iap_idx[victim] = idx;
    g_rgd.slot_seq[victim] = ++g_rgd.seq_counter;
    g_rgd.slot_ver[victim] = ++g_rgd.ver_counter;
    g_rgd.slot_origin[victim] = 0;
    memset(&g_rgd.slot_cache[victim], 0, sizeof(g_rgd.slot_cache[victim]));
    return victim;
}

/*
 * Lane events are keyed by their own index (0x5204 / 0x5201 LaneGuidanceIndex),
 * never by maneuver index.  iOS (CarKitNavigation CRAccNavController) sends a
 * window of MaxLaneGuidanceStorageCapacity events starting at the current lane
 * index, only events missing from its own sent-cache, and that cache drops the
 * lowest index on overflow.  On the wire a window's 0x5204s come BEFORE the
 * 0x5201 that makes one of them current.  Only a route reset empties the cache;
 * a full cache drops the oldest entry except the active one (in-order windows
 * make that the lowest index; a lane source renumbered by a reroute without a
 * reset still keeps its new events).  A lookup never reorders anything.
 */
static int rgd_lane_slot_for_iap_index(uint16_t idx, bool create) {
    int victim = -1;
    bool have_active = (g_rgd.update_cache.present & RGD_UPD_LANE_INDEX) != 0;
    uint16_t active = g_rgd.update_cache.lane_guidance_index;

    for (int s = 0; s < MANEUVER_CACHE_SIZE; s++) {
        if (g_rgd.lane_slot_to_iap_idx[s] == idx) return s;
    }
    if (!create) return -1;

    for (int s = 0; s < MANEUVER_CACHE_SIZE; s++) {
        uint16_t cur = g_rgd.lane_slot_to_iap_idx[s];
        if (cur == 0xFFFF) { victim = s; break; }
        if (have_active && cur == active) continue;
        if (victim < 0 || g_rgd.lane_slot_born[s] < g_rgd.lane_slot_born[victim]) victim = s;
    }

    g_rgd.lane_slot_to_iap_idx[victim] = idx;
    g_rgd.lane_slot_born[victim] = ++g_rgd.lane_born_counter;
    g_rgd.lane_slot_origin[victim] = 0;
    memset(&g_rgd.lane_cache[victim], 0, sizeof(g_rgd.lane_cache[victim]));
    return victim;
}

/*
 * Called only for a 0x5201 that carries the current lane index, never when a
 * 0x5204 arrives (its window precedes the 0x5201 that activates it).  iOS's
 * sent-cache never holds an index below the current one and re-sends whatever
 * it does not hold, so these events are never needed again; dropping them keeps
 * each snapshot to about one window instead of every event of the route.
 */
static void rgd_drop_passed_lane_events(uint16_t active) {
    for (int s = 0; s < MANEUVER_CACHE_SIZE; s++) {
        uint16_t cur = g_rgd.lane_slot_to_iap_idx[s];
        if (cur == 0xFFFF || cur >= active) continue;
        g_rgd.lane_slot_to_iap_idx[s] = 0xFFFF;
        g_rgd.lane_slot_born[s] = 0;
        g_rgd.lane_cache[s].present = 0;
        g_rgd.lane_slot_origin[s] = 0;
    }
}

/* Caller must hold g_rgd_start_lock. */
static void rgd_update_session_active_locked(void) {
    hook_context_t* ctx = hook_framework_get_context();
    if (ctx) {
        ctx->session_active = (g_rgd.active || g_rgd.got_520x);
    }
}

/* Message filter */
static uint16_t rgd_msg_filter[] = {
    IAP2_MSG_ROUTE_GUIDANCE_UPDATE,
    IAP2_MSG_ROUTE_GUIDANCE_MANEUVER,
    IAP2_MSG_ROUTE_GUIDANCE_LANE
};

/* Module definition.  Route guidance is pure iAP2: it wants Identify, three
 * 0x52xx messages, the session state edges and outgoing transport frames, and
 * nothing from the AirPlay side at all. */
const hook_module_def_t rgd_module_def = {
    .name = "routeguidance",
    .priority = HOOK_PRIORITY_NORMAL,
    .msg_filter = rgd_msg_filter,
    .msg_filter_count = sizeof(rgd_msg_filter) / sizeof(rgd_msg_filter[0]),
    .on_message = rgd_message_handler,
    .on_identify = rgd_identify_patcher,
    .on_state = rgd_state_handler,
    .on_transport_send = rgd_transport_handler,
    .on_shutdown = rgd_shutdown,
    .user_data = NULL
};

/* Bus snapshot writer.  Accumulates all state into a single EVT_RGD_UPDATE
 * text frame so Java sees it atomically. */
static void write_bus_update_partial(const rgd_update_t* upd) {
    if (!upd) return;
    if (upd->present == 0) return;
    if ((upd->present & RGD_UPD_WRITE_MASK) == 0) return;
    rgd_update_cache_merge(upd);
    if (upd->present & RGD_UPD_LANE_INDEX)
        rgd_drop_passed_lane_events(upd->lane_guidance_index);
    write_bus_snapshot_from_cache(-1, NULL, upd);
}

/*
 * Append per-slot maneuver keys to the supplied text builder.
 * Called from inside write_bus_snapshot_from_cache so maneuver_list
 * and slot data ship in a single EVT_RGD_UPDATE frame, atomic to Java.
 */
static void write_slot_data_keys(bus_text_builder_t* b, unsigned idx, const rgd_maneuver_t* man) {
    char key[64];

    /* This is the complete cached record, including an empty reserved slot.
     * Omitted fields are absent, not deltas retaining an earlier payload.
     * Keep identity/version separate so content updates do not become turns. */
    snprintf(key, sizeof(key), "m%u_full", idx);
    bus_text_int(b, key, 1);

    if (man->present & RGD_MAN_TYPE) {
        snprintf(key, sizeof(key), "m%u_type", idx);
        bus_text_int(b, key, man->maneuver_type);
    }
    if (man->present & RGD_MAN_EXIT_ANGLE) {
        snprintf(key, sizeof(key), "m%u_turn_angle", idx);
        bus_text_int(b, key, (int)man->exit_angle);
        snprintf(key, sizeof(key), "m%u_exit_angle", idx);
        bus_text_int(b, key, (int)man->exit_angle);
    }
    if (man->present & RGD_MAN_JUNCTION_TYPE) {
        snprintf(key, sizeof(key), "m%u_junction_type", idx);
        bus_text_int(b, key, man->junction_type);
    }
    if (man->present & RGD_MAN_DRIVING_SIDE) {
        snprintf(key, sizeof(key), "m%u_driving_side", idx);
        bus_text_int(b, key, man->driving_side);
    }
    if (man->present & RGD_MAN_DISTANCE_BETWEEN) {
        snprintf(key, sizeof(key), "m%u_distance", idx);
        bus_text_uint(b, key, man->distance_between);
    }
    if (man->present & RGD_MAN_DISTANCE_STRING) {
        snprintf(key, sizeof(key), "m%u_distance_str", idx);
        bus_text_str(b, key, man->distance_string);
    }
    if (man->present & RGD_MAN_DISTANCE_UNITS) {
        snprintf(key, sizeof(key), "m%u_distance_units", idx);
        bus_text_int(b, key, man->distance_units);
    }
    if (man->present & RGD_MAN_DESCRIPTION) {
        snprintf(key, sizeof(key), "m%u_name", idx);
        bus_text_str(b, key, man->description);
    }
    if (man->present & RGD_MAN_AFTER_ROAD) {
        snprintf(key, sizeof(key), "m%u_after_road", idx);
        bus_text_str(b, key, man->after_road_name);
    }
    if (man->present & RGD_MAN_JUNCTION_ANGLES) {
        char buf[128] = {0};
        int off = 0;
        for (int j = 0; j < man->junction_angle_count; j++)
            off += snprintf(buf + off, sizeof(buf) - off, "%s%d",
                            j > 0 ? "," : "", (int)man->junction_angles[j]);
        snprintf(key, sizeof(key), "m%u_junction_angles", idx);
        bus_text_str(b, key, buf);
    }
    /* Slot version: bumps only when a different iOS maneuver is assigned to this slot.
     * Java uses this to detect maneuver transitions even when type/angles are identical.
     * Separate from slot_seq (LRU) which bumps on every data update. */
    snprintf(key, sizeof(key), "m%u_ver", idx);
    bus_text_uint(b, key, (g_rgd.slot_ver[idx] % 65535) + 1);
    if (man->present & RGD_MAN_EXIT_INFO_RAW) {
        snprintf(key, sizeof(key), "m%u_exit_info_len", idx);
        bus_text_int(b, key, man->exit_info_raw_len);
#if RGD_TRACE_RAW_FULL
        snprintf(key, sizeof(key), "m%u_exit_info_hex", idx);
        bus_text_str(b, key, man->exit_info_hex);
#endif
    }
    if (man->present & RGD_MAN_EXIT_INFO_STR) {
        snprintf(key, sizeof(key), "m%u_exit_info", idx);
        bus_text_str(b, key, man->exit_info_str);
    }
    if (man->present & RGD_MAN_LINKED_LANE_INDEX) {
        snprintf(key, sizeof(key), "m%u_linked_lane_guidance", idx);
        bus_text_int(b, key, man->linked_lane_guidance_index);
    }
}

static void write_lane_data_keys(bus_text_builder_t* b, unsigned idx, const rgd_lane_guidance_t* lane) {
    char key[64];

    if (!lane) return;
    if (!(lane->present & RGD_LANE_GUIDANCE_INDEX)) return;
    if (!(lane->present & RGD_LANE_INFORMATIONS)) return;

    snprintf(key, sizeof(key), "lg%u_index", idx);
    bus_text_int(b, key, lane->lane_guidance_index);

    snprintf(key, sizeof(key), "lg%u_lane_count", idx);
    bus_text_int(b, key, lane->lane_count);
    snprintf(key, sizeof(key), "lg%u_lane_complete", idx);
    bus_text_int(b, key, lane->lane_complete);

    {
        char buf[128];
        int boff = 0;
        for (int j = 0; j < lane->lane_count && j < MAX_LANE_GUIDANCE; j++)
            boff += snprintf(buf + boff, sizeof(buf) - (size_t)boff, "%s%u",
                             j > 0 ? "," : "", (unsigned)lane->lanes[j].position);
        if (lane->lane_count == 0) buf[0] = '\0';
        snprintf(key, sizeof(key), "lg%u_lane_positions", idx);
        bus_text_str(b, key, buf);
    }

    {
        char buf[128];
        int boff = 0;
        for (int j = 0; j < lane->lane_count && j < MAX_LANE_GUIDANCE; j++)
            boff += snprintf(buf + boff, sizeof(buf) - (size_t)boff, "%s%d",
                             j > 0 ? "," : "", (int)lane->lanes[j].direction);
        if (lane->lane_count == 0) buf[0] = '\0';
        snprintf(key, sizeof(key), "lg%u_lane_directions", idx);
        bus_text_str(b, key, buf);
    }

    {
        char buf[128];
        int boff = 0;
        for (int j = 0; j < lane->lane_count && j < MAX_LANE_GUIDANCE; j++)
            boff += snprintf(buf + boff, sizeof(buf) - (size_t)boff, "%s%u",
                             j > 0 ? "," : "", (unsigned)lane->lanes[j].status);
        if (lane->lane_count == 0) buf[0] = '\0';
        snprintf(key, sizeof(key), "lg%u_lane_status", idx);
        bus_text_str(b, key, buf);
    }

    {
        char buf[600];
        buf[0] = '\0';
        int boff = 0;
        for (int j = 0; j < lane->lane_count && j < MAX_LANE_GUIDANCE; j++)
            boff += snprintf(buf + boff, sizeof(buf) - (size_t)boff, "%s%s",
                             j > 0 ? "|" : "", lane->lanes[j].description);
        snprintf(key, sizeof(key), "lg%u_lane_desc", idx);
        bus_text_str(b, key, buf);
    }

    {
        char buf[1200];
        buf[0] = '\0';
        int boff = 0;
        for (int j = 0; j < lane->lane_count && j < MAX_LANE_GUIDANCE; j++) {
            if (j > 0)
                boff += snprintf(buf + boff, sizeof(buf) - (size_t)boff, "|");
            for (int k = 0; k < lane->lanes[j].angle_count && k < MAX_LANE_ANGLES; k++) {
                boff += snprintf(buf + boff, sizeof(buf) - (size_t)boff, "%s%d",
                                 k > 0 ? "," : "", (int)lane->lanes[j].angles[k]);
            }
        }
        snprintf(key, sizeof(key), "lg%u_lane_angles", idx);
        bus_text_str(b, key, buf);
    }
}

static void write_lane_clear_keys(bus_text_builder_t* b, unsigned idx) {
    char key[64];

    snprintf(key, sizeof(key), "lg%u_index", idx);
    bus_text_int(b, key, -1);
    snprintf(key, sizeof(key), "lg%u_lane_count", idx);
    bus_text_int(b, key, -1);
    snprintf(key, sizeof(key), "lg%u_lane_complete", idx);
    bus_text_int(b, key, 0);
    snprintf(key, sizeof(key), "lg%u_lane_positions", idx);
    bus_text_str(b, key, "");
    snprintf(key, sizeof(key), "lg%u_lane_directions", idx);
    bus_text_str(b, key, "");
    snprintf(key, sizeof(key), "lg%u_lane_status", idx);
    bus_text_str(b, key, "");
    snprintf(key, sizeof(key), "lg%u_lane_desc", idx);
    bus_text_str(b, key, "");
    snprintf(key, sizeof(key), "lg%u_lane_angles", idx);
    bus_text_str(b, key, "");
}

static bool rgd_lane_slot_has_data(int slot) {
    if (slot < 0 || slot >= MANEUVER_CACHE_SIZE) return false;
    return (g_rgd.lane_cache[slot].present & (RGD_LANE_GUIDANCE_INDEX | RGD_LANE_INFORMATIONS)) ==
           (RGD_LANE_GUIDANCE_INDEX | RGD_LANE_INFORMATIONS);
}

static bool rgd_has_cached_maneuver_or_lane(void) {
    for (int i = 0; i < MANEUVER_CACHE_SIZE; i++) {
        if (g_rgd.slot_to_iap_idx[i] != 0xFFFF || g_rgd.lane_slot_to_iap_idx[i] != 0xFFFF)
            return true;
    }
    return false;
}

static void write_bus_maneuver_partial(const rgd_maneuver_t* man) {
    if (!man) return;
    if (man->present == 0) return;
    if (!(man->present & RGD_MAN_INDEX)) return;

    uint64_t write_mask = RGD_MAN_TYPE |
                          RGD_MAN_EXIT_ANGLE |
                          RGD_MAN_JUNCTION_TYPE |
                          RGD_MAN_DRIVING_SIDE |
                          RGD_MAN_DISTANCE_BETWEEN |
                          RGD_MAN_DISTANCE_STRING |
                          RGD_MAN_DISTANCE_UNITS |
                          RGD_MAN_DESCRIPTION |
                          RGD_MAN_AFTER_ROAD |
                          RGD_MAN_JUNCTION_ANGLES |
                          RGD_MAN_EXIT_INFO_RAW |
                          RGD_MAN_EXIT_INFO_STR |
                          RGD_MAN_LINKED_LANE_INDEX;
    if ((man->present & write_mask) == 0) return;

    /* Accept 0x5202 in any packet order: iOS CRAccNavController and Apple Maps
     * send 0x5202/0x5204 before 0x5201 on cold start, app switch and reroute,
     * and never re-send cached maneuver indices. */
    unsigned iap_idx = man->index;
    pthread_mutex_lock(&g_rgd_debounce_lock);
    int slot = rgd_slot_for_iap_index((uint16_t)iap_idx, true);
    if (slot < 0) {
        pthread_mutex_unlock(&g_rgd_debounce_lock);
        return;
    }

    /* Cache for re-publish on 0x5201 */
    g_rgd.slot_cache[slot] = *man;
    g_rgd.slot_origin[slot] = (!g_rgd.have_update || g_rgd.last_route_state == RGD_STATE_NOT_ACTIVE) ? 2 : 1;

    if (rgd_has_publishable_route_cache() && rgd_is_active_index((uint16_t)iap_idx)) {
        write_bus_snapshot_from_cache(slot, &g_rgd.slot_cache[slot], NULL);
    }
    pthread_mutex_unlock(&g_rgd_debounce_lock);
}

/*
 * 0x5204's TLV1 is iOS's lane-event index (CRAccNavController::sendLaneGuidances
 * batch-sends the window ahead of time); the ACTIVE event comes separately in
 * 0x5201 InfoType 16.  So a 0x5204 only fills the cache; Java finds the active
 * event's slot by its lgN_index.
 */
static void write_bus_lane_guidance_partial(const rgd_lane_guidance_t* lane) {
    if (!lane || !(lane->present & RGD_LANE_INFORMATIONS)) return;
    if (!(lane->present & RGD_LANE_GUIDANCE_INDEX)) {
        LOG_INFO(LOG_MODULE, "0x5204 lane data without a lane index - dropped");
        return;
    }

    pthread_mutex_lock(&g_rgd_debounce_lock);
    int slot = rgd_lane_slot_for_iap_index(lane->lane_guidance_index, true);
    rgd_lane_guidance_t* dst = &g_rgd.lane_cache[slot];
    *dst = *lane;
    g_rgd.lane_slot_origin[slot] = (!g_rgd.have_update || g_rgd.last_route_state == RGD_STATE_NOT_ACTIVE) ? 2 : 1;
    if ((dst->present & RGD_LANE_GUIDANCE_DESC) && dst->lane_guidance_description[0] != '\0') {
        for (int i = 0; i < dst->lane_count && i < MAX_LANE_GUIDANCE; i++) {
            if (dst->lanes[i].description[0] == '\0') {
                snprintf(dst->lanes[i].description, sizeof(dst->lanes[i].description), "%s",
                         dst->lane_guidance_description);
            }
        }
    }
    if (rgd_has_publishable_route_cache()) {
        write_bus_snapshot_from_cache(-1, NULL, NULL);
    }
    pthread_mutex_unlock(&g_rgd_debounce_lock);
}

/* Session/route Apple Maps localization state (protected by g_rgd_debounce_lock).
 * g_rgd_loading_source_explicit is true only when a non-empty source_name was
 * explicitly received during the current LOADING phase (never inherited from a
 * prior route's cached name on an unnamed LOADING frame). Cleared on disconnect,
 * route resets (state=0/timeout), hard clear, and provider boundaries. */
static char g_rgd_apple_alias[sizeof(g_rgd.update_cache.source_name)];
static bool g_rgd_loading_source_explicit = false;

static void write_bus_snapshot_from_cache(int extra_slot, const rgd_maneuver_t* extra_man,
                                          const rgd_update_t* current_upd) {
    const rgd_update_t* upd = &g_rgd.update_cache;
    uint64_t present = upd->present & RGD_UPD_WRITE_MASK;
    bool have_extra_slot = (extra_man && extra_man->present != 0 &&
                            extra_slot >= 0 && extra_slot < MANEUVER_CACHE_SIZE);
    bool have_lane_cache = false;

    for (int i = 0; i < MANEUVER_CACHE_SIZE; i++) {
        if (rgd_lane_slot_has_data(i) || g_rgd.lane_slot_published[i]) {
            have_lane_cache = true;
        }
    }
    if (present == 0 && !have_extra_slot && !have_lane_cache) return;

    /* NOTE on storage choice: a previous version used `static __thread`
     * 64K scratch to avoid per-snapshot malloc/free.  This crashed
     * dio_manager — gcc 4.4 on QNX 6.5 emits __thread as emulated TLS
     * (__emutls_v.* + __emutls_get_address) which is buggy in
     * LD_PRELOAD'd .so on this target.  Reverted to heap allocation. */
    bus_text_builder_t _b_storage;
    bus_text_builder_t* b = &_b_storage;
    if (bus_text_begin_heap(b, "routeguidance", BUS_TEXT_BUILDER_LARGE_CAP) != HOOK_OK) {
        LOG_WARN(LOG_MODULE, "snapshot: text builder alloc failed");
        return;
    }

    bus_text_uint(b, "route_generation", g_rgd.route_generation);
    if (present & RGD_UPD_ROUTE_STATE)
        bus_text_int(b, "route_state", upd->route_state);
    if (present & RGD_UPD_MANEUVER_STATE)
        bus_text_int(b, "maneuver_state", upd->maneuver_state);
    if (present & RGD_UPD_DISTANCE_REMAINING)
        bus_text_uint(b, "dist_dest_m", upd->distance_remaining);
    if (present & RGD_UPD_DIST_TO_MANEUVER)
        bus_text_uint(b, "dist_maneuver_m", upd->dist_to_maneuver);
    else if (present & RGD_UPD_MANEUVER_LIST)
        /* Explicit unknown: omission would leave Java's previous distance. */
        bus_text_int(b, "dist_maneuver_m", -1);
    if (present & RGD_UPD_ETA)
        bus_text_uint(b, "eta_seconds", upd->eta);
    if (present & RGD_UPD_TIME_REMAINING)
        bus_text_uint(b, "time_remaining_seconds", upd->time_remaining);
    if (present & RGD_UPD_CURRENT_ROAD)
        bus_text_str(b, "current_road", upd->current_road);
    if (present & RGD_UPD_DESTINATION)
        bus_text_str(b, "destination", upd->destination);
    if (present & RGD_UPD_DISTANCE_UNITS)
        bus_text_int(b, "dist_dest_units", upd->distance_units);
    if (present & RGD_UPD_DIST_TO_MANEUVER_UNI)
        bus_text_int(b, "dist_maneuver_units", upd->dist_to_maneuver_units);
    if (present & RGD_UPD_DISTANCE_STRING)
        bus_text_str(b, "dist_dest_str", upd->distance_string);
    if (present & RGD_UPD_DIST_TO_MANEUVER_STR)
        bus_text_str(b, "dist_maneuver_str", upd->dist_to_maneuver_string);
    if (present & RGD_UPD_LANE_INDEX)
        bus_text_int(b, "lane_guidance_index", upd->lane_guidance_index);
    if (present & RGD_UPD_LANE_TOTAL)
        bus_text_int(b, "lane_guidance_total", upd->lane_guidance_total);
    if (present & RGD_UPD_LANE_SHOWING)
        bus_text_int(b, "lane_guidance_showing", upd->lane_guidance_showing);
    /* This is a full cached snapshot: unknown source must also replace Java's
     * prior name after hook restart/reset. Wire absence is logged at receipt. */
    bus_text_str(b, "source_name", (present & RGD_UPD_SOURCE_NAME) ? upd->source_name : "");
    bus_text_int(b, "source_loading_explicit", g_rgd_loading_source_explicit ? 1 : 0);
    if (present & RGD_UPD_SOURCE_SUPPORTS_RG)
        bus_text_int(b, "source_supports_rg", upd->source_supports_route_guidance);
    if (present & RGD_UPD_VISIBLE_IN_APP)
        bus_text_int(b, "visible_in_app", upd->visible_in_app);
    if (present & RGD_UPD_COMPONENT_IDS) {
        bus_text_int(b, "component_count", upd->component_count);
        if (upd->component_count > 0) {
            char list_buf[128];
            int loff = 0;
            for (uint16_t i = 0; i < upd->component_count; i++) {
                loff += snprintf(list_buf + loff, sizeof(list_buf) - (size_t)loff,
                                 "%s%u", i > 0 ? "," : "", (unsigned)upd->component_ids[i]);
                if (loff >= (int)sizeof(list_buf) - 4) break;
            }
            bus_text_str(b, "component_ids", list_buf);
        } else {
            bus_text_str(b, "component_ids", "");
        }
    }
    if (present & RGD_UPD_MANEUVER_COUNT)
        bus_text_int(b, "maneuver_count", upd->maneuver_count);

    int listed_slots[MAX_MANEUVER_LIST];
    int listed_count = 0;
    /*
     * Maneuver list persistence:
     * - 0x5201 with ManeuverList TLV present updates current_list (including explicit empty list)
     * - 0x5201 without ManeuverList TLV keeps previous current_list
     * - 0x5202 writes (current_upd == NULL) also keep previous current_list
     *
     * This avoids publishing a transient empty maneuver_list during partial 0x5201 updates.
     */
    if (current_upd && (current_upd->present & RGD_UPD_MANEUVER_LIST)) {
        g_rgd.current_list_present = true;
        g_rgd.current_list_count = 0;
        for (uint16_t i = 0; i < current_upd->maneuver_list_count && g_rgd.current_list_count < MAX_MANEUVER_LIST; i++) {
            g_rgd.current_list[g_rgd.current_list_count++] = current_upd->maneuver_list[i];
        }

        /* Reserve identities when the authoritative list changes, even if the
         * maneuver payload has not arrived. Never compact away its first entry
         * and accidentally promote a prefetched turn to the current maneuver.
         * Snapshot replay below remains lookup-only. */
        for (uint16_t i = 0; i < g_rgd.current_list_count; i++)
            rgd_slot_for_iap_index(g_rgd.current_list[i], true);

        /*
         * Track high-water mark for diagnostics only — do NOT flush slot_cache
         * on backward index changes within an active route.
         *
         * iOS Maps internally caches what it has already published per maneuver
         * index (CRAccNavController::sentManeuvers, see iOS 26.1 CarKitNavigation
         * source).  That cache is wiped only by CRAccNavController::reset, which
         * fires on disconnect or a real route teardown — both paths transit
         * route_state through 0 and are already handled in rgd_message_handler's
         * route_state branch (rgd_maneuver_map_reset on prev_state>0 -> 0).
         *
         * Inside an active route iOS legitimately shrinks the active ManeuverList
         * (e.g. a future maneuver drops out as the current one is approached),
         * which makes new_max < highest_list_index without any reroute taking
         * place.  Flushing slot_cache here would orphan the slot data — iOS sees
         * the indices as "already sent" and never re-publishes 0x5202, leaving
         * Java to render FOLLOW_STREET until a true reset happens.  We saw this
         * as a multi-second hang in the logs (false-positive "Reroute detected:
         * indices backwards (max 5 < prev 6)").
         */
        if (g_rgd.current_list_count > 0) {
            uint16_t new_max = g_rgd.current_list[0];
            for (uint16_t i = 1; i < g_rgd.current_list_count; i++) {
                if (g_rgd.current_list[i] > new_max) new_max = g_rgd.current_list[i];
            }
            if (new_max > g_rgd.highest_list_index)
                g_rgd.highest_list_index = new_max;
        }
    }

    if (g_rgd.current_list_present) {
        if (g_rgd.current_list_count > 0) {
            char list_buf[128];
            int loff = 0;
            int outc = 0;
            for (uint16_t i = 0; i < g_rgd.current_list_count; i++) {
                /* Snapshot writer: pure lookup, no LRU touch, no allocation.
                 * Empty reserved slots retain their position and publish their
                 * version so Java clears any previous occupant's data. */
                int slot = rgd_find_slot_for_iap_index_no_touch(g_rgd.current_list[i]);
                if (slot < 0) continue;
                if (listed_count < MAX_MANEUVER_LIST)
                    listed_slots[listed_count++] = slot;
                loff += snprintf(list_buf + loff, sizeof(list_buf) - (size_t)loff,
                                 "%s%u", outc > 0 ? "," : "", (unsigned)slot);
                outc++;
                if (loff >= (int)sizeof(list_buf) - 4) break;
            }
            if (outc > 0) {
                bus_text_str(b, "maneuver_list", list_buf);
            } else {
                /* No list entry has a mapped slot. Publish an explicit empty
                 * list rather than retaining a previous instruction. */
                bus_text_str(b, "maneuver_list", "");
            }
        } else {
            /* Explicit empty list from source; propagate as a real clear. */
            bus_text_str(b, "maneuver_list", "");
        }
    }

    for (int i = 0; i < listed_count; i++) {
        int s = listed_slots[i];
        if (s >= 0 && s < MANEUVER_CACHE_SIZE) {
            write_slot_data_keys(b, (unsigned)s, &g_rgd.slot_cache[s]);
        }
    }

    for (int i = 0; i < MANEUVER_CACHE_SIZE; i++) {
        if (rgd_lane_slot_has_data(i)) {
            write_lane_data_keys(b, (unsigned)i, &g_rgd.lane_cache[i]);
            g_rgd.lane_slot_published[i] = true;
        } else if (g_rgd.lane_slot_published[i]) {
            write_lane_clear_keys(b, (unsigned)i);
            g_rgd.lane_slot_published[i] = false;
        }
    }

    /*
     * Extra slot (from 0x5202) that is already in the listed maneuver_list
     * was written above.  Do NOT write non-listed extra slots: Java only
     * consumes slots present in maneuver_list, and the extra data bloats
     * the bus payload.
     * The cached slot data will be included automatically when the next
     * 0x5201 adds the slot to maneuver_list.
     */

    bus_send_text(EVT_RGD_UPDATE, BUS_FLAG_STICKY, b);
}

void rgd_clear_state(const char* reason) {
    pthread_mutex_lock(&g_rgd_start_lock);
    g_rgd.active = false;
    g_rgd.sent_5203 = false;
    g_rgd.sent_5200 = false;
    g_rgd.got_520x = false;
    g_rgd.component_valid = false;
    g_rgd.handoff_hold = false;
    g_rgd.last_5200_ms = 0;
    g_rgd.start_5200_attempts = 0;
    ++g_rgd.start_gen;
    rgd_update_session_active_locked();
    pthread_mutex_unlock(&g_rgd_start_lock);
    /* Disconnect bypasses time-based debounce — emit state=0 immediately
     * regardless of debounce window, and reset bookkeeping for next session.
     * Hold g_rgd_debounce_lock across state reset and sticky bus emission so
     * concurrent rgd_periodic_tick() or an incoming packet cannot reorder
     * or overwrite the cleared sticky snapshot. */
    pthread_mutex_lock(&g_rgd_debounce_lock);
    g_rgd.have_update = false;
    g_rgd.last_route_state = 0;
    g_rgd.state_zero_started_ms = 0;
    g_rgd.state_zero_deadline_ms = 0;
    g_rgd.state_zero_from_reroute = false;
    g_rgd.emitted_route_state = 0;
    rgd_maneuver_map_reset();
    memset(g_rgd.lane_slot_published, 0, sizeof(g_rgd.lane_slot_published));
    rgd_update_cache_reset();
    g_rgd_apple_alias[0] = '\0';
    g_rgd_loading_source_explicit = false;
    uint64_t gen = g_rgd.route_generation;

    {
        bus_text_builder_t _b_storage;
        bus_text_builder_t* b = &_b_storage;
        uint8_t scratch[256];
        bus_text_begin_with(b, "routeguidance", scratch, sizeof(scratch));
        bus_text_uint(b, "route_generation", gen);
        bus_text_int(b, "route_state", RGD_STATE_NOT_ACTIVE);
        bus_text_int(b, "maneuver_count", 0);
        if (reason) bus_text_str(b, "disconnect_reason", reason);
        bus_send_text(EVT_RGD_UPDATE, BUS_FLAG_STICKY, b);
    }
    pthread_mutex_unlock(&g_rgd_debounce_lock);

    LOG_INFO(LOG_MODULE, "State cleared: %s", reason ? reason : "unknown");
}

hook_result_t rgd_request_updates(void) {
    uint64_t retry_ms;
    unsigned int attempt;
    uint16_t comp_id;
    uint32_t my_gen;
    bool wireless = cp_dio_owner_is_wireless() != 0;

    /* Serialize the transport callback, 1 Hz heartbeat, and link transitions.
     * Compute monotonic timestamp inside the lock so two contending threads
     * cannot observe a backwards now - last_5200_ms wrap. */
    pthread_mutex_lock(&g_rgd_start_lock);
    if (!g_rgd.component_valid || g_rgd.handoff_hold || !hook_is_ready()) {
        pthread_mutex_unlock(&g_rgd_start_lock);
        return HOOK_ERR_INIT;
    }
    if (g_rgd.got_520x) {
        pthread_mutex_unlock(&g_rgd_start_lock);
        return HOOK_OK;
    }
    uint64_t now = now_monotonic_ms();
    retry_ms = (g_rgd.start_5200_attempts < RGD_START_FAST_ATTEMPTS)
             ? RGD_START_FAST_RETRY_MS : RGD_START_SLOW_RETRY_MS;
    if (g_rgd.last_5200_ms != 0 && now >= g_rgd.last_5200_ms && now - g_rgd.last_5200_ms < retry_ms) {
        pthread_mutex_unlock(&g_rgd_start_lock);
        return HOOK_OK;
    }
    g_rgd.last_5200_ms = now;
    attempt = ++g_rgd.start_5200_attempts;
    comp_id = g_rgd.component_id;
    my_gen = g_rgd.start_gen;

    /*
     * Mirror native libesoiap2 0x5200 shape:
     * - 0x0000 component ID (u16)
     * - 0x0001 sourceName request (presence TLV, empty payload)
     * - 0x0002 sourceSupportsRouteGuidance request (presence TLV)
     * - 0x0003 supportsExitInfo request (presence TLV)
     */
    uint8_t tlv[24];
    size_t off = 0;
    size_t n = 0;

    n = iap2_build_tlv_u16(tlv + off, sizeof(tlv) - off, RGD_START_TLV_COMPONENT_ID, comp_id);
    if (n == 0) {
        pthread_mutex_unlock(&g_rgd_start_lock);
        return HOOK_ERR_PARAM;
    }
    off += n;

    n = iap2_build_tlv(tlv + off, sizeof(tlv) - off, RGD_START_TLV_SOURCE_NAME, NULL, 0);
    if (n == 0) {
        pthread_mutex_unlock(&g_rgd_start_lock);
        return HOOK_ERR_PARAM;
    }
    off += n;

    n = iap2_build_tlv(tlv + off, sizeof(tlv) - off, RGD_START_TLV_SOURCE_SUPPORTS_RG, NULL, 0);
    if (n == 0) {
        pthread_mutex_unlock(&g_rgd_start_lock);
        return HOOK_ERR_PARAM;
    }
    off += n;

    n = iap2_build_tlv(tlv + off, sizeof(tlv) - off, RGD_START_TLV_SUPPORTS_EXIT_INFO, NULL, 0);
    if (n == 0) {
        pthread_mutex_unlock(&g_rgd_start_lock);
        return HOOK_ERR_PARAM;
    }
    off += n;

    /* On wireless, hook_inject_message() only performs a non-blocking enqueue
     * under semantic_tx (strictly ordered below g_rgd_start_lock), so keeping
     * g_rgd_start_lock prevents a stale 1 Hz tick from racing a new BEGIN or
     * first 0x5201.  On wired, release before enqueueing via the framework
     * inject lock and guard commit/rollback with my_gen. */
    hook_result_t res;
    bool committed = false;
    if (wireless) {
        res = hook_inject_message(IAP2_MSG_ROUTE_GUIDANCE_START, tlv, off);
        if (res == HOOK_OK) {
            g_rgd.sent_5200 = true;
            g_rgd.active = true;
            rgd_update_session_active_locked();
            committed = true;
        } else {
            if (g_rgd.start_5200_attempts > 0) --g_rgd.start_5200_attempts;
            g_rgd.last_5200_ms = 0;
        }
        pthread_mutex_unlock(&g_rgd_start_lock);
    } else {
        pthread_mutex_unlock(&g_rgd_start_lock);
        res = hook_inject_message(IAP2_MSG_ROUTE_GUIDANCE_START, tlv, off);
        pthread_mutex_lock(&g_rgd_start_lock);
        if (g_rgd.start_gen == my_gen) {
            if (res == HOOK_OK) {
                g_rgd.sent_5200 = true;
                g_rgd.active = true;
                rgd_update_session_active_locked();
                committed = true;
            } else {
                if (g_rgd.start_5200_attempts > 0) --g_rgd.start_5200_attempts;
                g_rgd.last_5200_ms = 0;
            }
        }
        pthread_mutex_unlock(&g_rgd_start_lock);
    }

    if (committed) {
        LOG_INFO(LOG_MODULE, "Sent 0x5200 attempt=%u (component=0x%04X, opts=source_name+source_supports_rg+exit_info)",
                 attempt, comp_id);
    }
    return res;
}

hook_result_t rgd_stop_updates(void) {
    uint16_t comp_id;
    uint32_t my_gen;
    pthread_mutex_lock(&g_rgd_start_lock);
    if (g_rgd.sent_5203 || !g_rgd.active) {
        pthread_mutex_unlock(&g_rgd_start_lock);
        return HOOK_OK;
    }
    comp_id = g_rgd.component_id;
    my_gen = g_rgd.start_gen;
    pthread_mutex_unlock(&g_rgd_start_lock);

    uint8_t tlv[6];
    iap2_build_tlv_u16(tlv, sizeof(tlv), RGD_START_TLV_COMPONENT_ID, comp_id);

    hook_result_t res = hook_inject_message(IAP2_MSG_ROUTE_GUIDANCE_STOP, tlv, 6);
    if (res == HOOK_OK) {
        pthread_mutex_lock(&g_rgd_start_lock);
        if (g_rgd.start_gen == my_gen) {
            g_rgd.sent_5203 = true;
            g_rgd.active = false;
            rgd_update_session_active_locked();
        }
        pthread_mutex_unlock(&g_rgd_start_lock);
        LOG_INFO(LOG_MODULE, "Sent 0x5203");
    }
    return res;
}

#ifndef RGD_TRACE_RAW_FULL
#define RGD_TRACE_RAW_FULL 0
#endif

#if RGD_TRACE_RAW_FULL
/* Raw packet full log before parsing (debug) */
static void rgd_log_raw_packet(const char* label, const uint8_t* data, size_t len) {
    if (!data || len == 0 || !label) return;
    LOG_DEBUG(LOG_MODULE, "%s len=%zu", label, len);

    for (size_t off = 0; off < len; off += 16) {
        char line[128];
        int pos = snprintf(line, sizeof(line), "%s %04zx:", label, off);
        for (size_t i = 0; i < 16 && (off + i) < len && pos < (int)sizeof(line) - 4; i++) {
            pos += snprintf(line + pos, sizeof(line) - (size_t)pos, " %02X", data[off + i]);
        }
        log_write(LOG_LEVEL_DEBUG, LOG_MODULE, "%s", line);
    }
}
#endif

static void rgd_mark_first_response(uint16_t msgid) {
    bool first = false;
    pthread_mutex_lock(&g_rgd_start_lock);
    if (!g_rgd.got_520x) {
        g_rgd.got_520x = true;
        rgd_update_session_active_locked();
        first = true;
    }
    pthread_mutex_unlock(&g_rgd_start_lock);
    if (first) {
        LOG_INFO(LOG_MODULE,
                 "*** FIRST RouteGuidance message received! msgid=0x%04X; 0x5200 retry stopped ***",
                 msgid);
    }
}

typedef enum {
    RGD_PROV_OTHER = 0,
    RGD_PROV_BAIDU,
    RGD_PROV_AMAP,
    RGD_PROV_YANDEX,
    RGD_PROV_GOOGLE,
    RGD_PROV_WAZE,
    RGD_PROV_TWOGIS,
    RGD_PROV_TOMTOM,
    RGD_PROV_SYGIC,
    RGD_PROV_HERE,
    RGD_PROV_OSMAND,
    RGD_PROV_MAPY_COM,
    RGD_PROV_PETAL,
    RGD_PROV_MAGIC_EARTH,
    RGD_PROV_ORGANIC_MAPS,
    RGD_PROV_COMAPS,
    RGD_PROV_COYOTE,
    RGD_PROV_FLITSMEISTER,
    RGD_PROV_BLITZER,
    RGD_PROV_GARMIN,
    RGD_PROV_NAVIGON,
    RGD_PROV_KAKAO,
    RGD_PROV_NAVER,
    RGD_PROV_TMAP,
    RGD_PROV_YAHOO,
    RGD_PROV_TENCENT
} rgd_nav_provider_t;

static bool rgd_has_prefix(const char* s, const char* prefix) {
    size_t n = strlen(prefix);
    return strncmp(s, prefix, n) == 0;
}

/* Match NavigationStack.sourceKey() + bus_text_str() sanitization: trim
 * leading/trailing ASCII <= 0x20 and UTF-8 NBSP (0xC2 0xA0), replace interior
 * NBSP and control bytes (< 0x20) with ' ', and lowercase ASCII plus Cyrillic
 * uppercase (А..Я, І). Returns false only if trimmed output exceeds out_cap. */
static bool rgd_normalize_source_name(const char* src, char* out, size_t out_cap) {
    if (!out || out_cap == 0) return false;
    if (!src) {
        out[0] = '\0';
        return true;
    }
    const unsigned char* s = (const unsigned char*)src;
    const unsigned char* e = s + strlen(src);
    while (s < e) {
        if (s[0] <= ' ') { s++; continue; }
        if (s + 1 < e && s[0] == 0xC2 && s[1] == 0xA0) { s += 2; continue; }
        break;
    }
    while (e > s) {
        if (e[-1] <= ' ') { e--; continue; }
        if (e - s >= 2 && e[-2] == 0xC2 && e[-1] == 0xA0) { e -= 2; continue; }
        break;
    }
    size_t len = 0;
    while (s < e) {
        unsigned char b0 = s[0];
        if (b0 == 0xC2 && s + 1 < e && s[1] == 0xA0) {
            s += 2;
            if (len + 1 >= out_cap) { out[0] = '\0'; return false; }
            out[len++] = ' ';
        } else if (b0 == 0xD0 && s + 1 < e
                && ((s[1] >= 0x90 && s[1] <= 0xAF) || s[1] == 0x86)) {
            unsigned char b1 = s[1];
            unsigned char o0, o1;
            if (b1 == 0x86) {
                o0 = 0xD1; o1 = 0x96;
            } else if (b1 <= 0x9F) {
                o0 = 0xD0; o1 = (unsigned char)(b1 + 0x20);
            } else {
                o0 = 0xD1; o1 = (unsigned char)(b1 - 0x20);
            }
            s += 2;
            if (len + 2 >= out_cap) { out[0] = '\0'; return false; }
            out[len++] = (char)o0;
            out[len++] = (char)o1;
        } else {
            unsigned char c = b0;
            if (c < ' ') c = ' ';
            else if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
            s++;
            if (len + 1 >= out_cap) { out[0] = '\0'; return false; }
            out[len++] = (char)c;
        }
    }
    out[len] = '\0';
    return true;
}

/* Provider identity for source-boundary checks (mirrors NavigationStack in
 * Java). Compensation-stack apps (Baidu/AMap/Yandex) and known third-party
 * DEFAULT apps are distinct providers. Apple Maps (which alternates its
 * localized CRAccNavProvider display name on any iOS language with hardcoded
 * GeoServices "Apple Maps") stays in RGD_PROV_OTHER so "<localized> <-> Apple Maps"
 * never clears cached maneuvers or bypasses reroute state=0 debounce. */
static rgd_nav_provider_t rgd_provider_for_normalized(const char* norm) {
    if (!norm || norm[0] == '\0') return RGD_PROV_OTHER;
    if (strcmp(norm, "\xe7\x99\xbe\xe5\xba\xa6\xe5\x9c\xb0\xe5\x9b\xbe") == 0)
        return RGD_PROV_BAIDU;
    if (strcmp(norm, "amap") == 0
            || strcmp(norm, "\xe9\xab\x98\xe5\xbe\xb7\xe5\x9c\xb0\xe5\x9b\xbe") == 0
            || strcmp(norm, "\xe9\xab\x98\xe5\xbe\xb7\xe5\x9c\xb0\xe5\x9c\x96") == 0
            || strcmp(norm, "amapiphone") == 0)
        return RGD_PROV_AMAP;
    if (strcmp(norm, "yandex navi") == 0
            || strcmp(norm, "yandex navigator") == 0
            || strcmp(norm, "yandexnavimaps") == 0
            || strcmp(norm, "\xd0\xbd\xd0\xb0\xd0\xb2\xd0\xb8\xd0\xb3\xd0\xb0\xd1\x82\xd0\xbe\xd1\x80") == 0
            || strcmp(norm, "\xd0\xbd\xd0\xb0\xd0\xb2\xd1\x96\xd0\xb3\xd0\xb0\xd1\x82\xd0\xbe\xd1\x80") == 0
            || strcmp(norm, "yandex maps") == 0
            || strcmp(norm, "yandexmaps") == 0
            || strcmp(norm, "\xd1\x8f\xd0\xbd\xd0\xb4\xd0\xb5\xd0\xba\xd1\x81 \xd0\xba\xd0\xb0\xd1\x80\xd1\x82\xd1\x8b") == 0
            || strcmp(norm, "\xd1\x8f\xd0\xbd\xd0\xb4\xd0\xb5\xd0\xba\xd1\x81 \xd0\xba\xd0\xb0\xd1\x80\xd1\x82\xd0\xb8") == 0)
        return RGD_PROV_YANDEX;
    if (rgd_has_prefix(norm, "google"))
        return RGD_PROV_GOOGLE;
    if (strcmp(norm, "waze") == 0 || rgd_has_prefix(norm, "waze "))
        return RGD_PROV_WAZE;
    if (strcmp(norm, "2gis") == 0 || rgd_has_prefix(norm, "2gis ")
            || strcmp(norm, "2\xd0\xb3\xd0\xb8\xd1\x81") == 0
            || rgd_has_prefix(norm, "2\xd0\xb3\xd0\xb8\xd1\x81 "))
        return RGD_PROV_TWOGIS;
    if (strcmp(norm, "tomtom") == 0 || rgd_has_prefix(norm, "tomtom ")
            || strcmp(norm, "amigo") == 0 || rgd_has_prefix(norm, "amigo "))
        return RGD_PROV_TOMTOM;
    if (strcmp(norm, "sygic") == 0 || rgd_has_prefix(norm, "sygic "))
        return RGD_PROV_SYGIC;
    if (strcmp(norm, "here") == 0 || rgd_has_prefix(norm, "here "))
        return RGD_PROV_HERE;
    if (strcmp(norm, "osmand") == 0 || rgd_has_prefix(norm, "osmand "))
        return RGD_PROV_OSMAND;
    if (strcmp(norm, "mapy.cz") == 0 || strcmp(norm, "mapy.com") == 0)
        return RGD_PROV_MAPY_COM;
    if (strcmp(norm, "petal") == 0 || rgd_has_prefix(norm, "petal "))
        return RGD_PROV_PETAL;
    if (strcmp(norm, "magic earth") == 0)
        return RGD_PROV_MAGIC_EARTH;
    if (strcmp(norm, "organic maps") == 0)
        return RGD_PROV_ORGANIC_MAPS;
    if (strcmp(norm, "comaps") == 0)
        return RGD_PROV_COMAPS;
    if (strcmp(norm, "coyote") == 0 || rgd_has_prefix(norm, "coyote "))
        return RGD_PROV_COYOTE;
    if (strcmp(norm, "flitsmeister") == 0)
        return RGD_PROV_FLITSMEISTER;
    if (rgd_has_prefix(norm, "blitzer"))
        return RGD_PROV_BLITZER;
    if (strcmp(norm, "garmin") == 0 || rgd_has_prefix(norm, "garmin "))
        return RGD_PROV_GARMIN;
    if (strcmp(norm, "navigon") == 0 || rgd_has_prefix(norm, "navigon "))
        return RGD_PROV_NAVIGON;
    if (rgd_has_prefix(norm, "kakao") || rgd_has_prefix(norm, "\xec\xb9\xb4\xec\xb9\xb4\xec\x98\xa4"))
        return RGD_PROV_KAKAO;
    if (rgd_has_prefix(norm, "naver") || rgd_has_prefix(norm, "\xeb\x84\xa4\xec\x9d\xb4\xeb\xb2\x84"))
        return RGD_PROV_NAVER;
    if (strcmp(norm, "tmap") == 0 || strcmp(norm, "t map") == 0)
        return RGD_PROV_TMAP;
    if (strcmp(norm, "yahoo") == 0 || rgd_has_prefix(norm, "yahoo ")
            || rgd_has_prefix(norm, "yahoo!"))
        return RGD_PROV_YAHOO;
    if (strcmp(norm, "\xe8\x85\xbe\xe8\xae\xaf\xe5\x9c\xb0\xe5\x9b\xbe") == 0
            || strcmp(norm, "\xe9\xa8\xb0\xe8\xa8\x8a\xe5\x9c\xb0\xe5\x9c\x96") == 0)
        return RGD_PROV_TENCENT;
    return RGD_PROV_OTHER;
}

/* Decide whether prev -> next crosses a provider boundary.
 * Unlisted OTHER names may flip to/from literal "apple maps" ONLY on Apple's
 * observed CRAccNavProvider <-> GeoServices lifecycle edges (LOADING -> active
 * "apple maps", active "apple maps" -> NO_ROUTE_SET, or a localized alias
 * already confirmed on LOADING -> "apple maps" in this session). Active 1 -> 1
 * switches to any novel unlisted app (e.g. MapQuest) remain boundaries.
 * Case folding covers ASCII + Cyrillic; native route_generation stays
 * authoritative for any rarer Unicode case difference. */
static bool rgd_is_source_boundary(const char* prev, const char* next,
                                   uint8_t prev_state, uint8_t next_state,
                                   bool loading_source_explicit,
                                   char* apple_alias, size_t apple_alias_cap,
                                   bool* out_next_empty) {
    char prev_norm[sizeof(g_rgd.update_cache.source_name)];
    char next_norm[sizeof(g_rgd.update_cache.source_name)];
    bool prev_ok = rgd_normalize_source_name(prev, prev_norm, sizeof(prev_norm));
    bool next_ok = rgd_normalize_source_name(next, next_norm, sizeof(next_norm));
    bool prev_empty = prev_ok && prev_norm[0] == '\0';
    bool next_empty = next_ok && next_norm[0] == '\0';
    if (out_next_empty) *out_next_empty = next_empty;
    if (prev_empty) return false;
    if (next_empty) return true;
    rgd_nav_provider_t pp = prev_ok ? rgd_provider_for_normalized(prev_norm) : RGD_PROV_OTHER;
    rgd_nav_provider_t np = next_ok ? rgd_provider_for_normalized(next_norm) : RGD_PROV_OTHER;
    if (pp != np) return true;
    if (pp != RGD_PROV_OTHER) return false;
    if (prev_ok && next_ok && strcmp(prev_norm, next_norm) == 0) return false;
    if (!prev_ok && !next_ok && prev && next && strcmp(prev, next) == 0) return false;
    bool prev_is_apple = prev_ok && strcmp(prev_norm, "apple maps") == 0;
    bool next_is_apple = next_ok && strcmp(next_norm, "apple maps") == 0;
    if (prev_is_apple || next_is_apple) {
        const char* other_norm = prev_is_apple
            ? (next_ok ? next_norm : next)
            : (prev_ok ? prev_norm : prev);
        bool known_alias = (apple_alias && apple_alias[0] != '\0' && other_norm
                            && strcmp(other_norm, apple_alias) == 0);
        bool loading_to_apple = (loading_source_explicit
                                 && next_is_apple && prev_state == RGD_STATE_LOADING
                                 && (next_state == RGD_STATE_PROCEED_TO_ROUTE
                                     || next_state == RGD_STATE_ROUTE_SET
                                     || next_state == RGD_STATE_REROUTING));
        bool apple_to_zero = (prev_is_apple && next_state == RGD_STATE_NO_ROUTE_SET);
        if (known_alias || loading_to_apple || apple_to_zero) {
            if (loading_to_apple && apple_alias && apple_alias_cap > 0 && other_norm) {
                snprintf(apple_alias, apple_alias_cap, "%s", other_norm);
            }
            return false;
        }
    }
    return true;
}

/* Message handler - incoming 0x5201/0x5202/0x5204 */
static bool rgd_message_handler(hook_context_t* ctx, const iap2_frame_t* frame) {
    if (!ctx || !frame || ctx->direction != MSG_DIR_INCOMING || !ctx->raw_buf ||
        ctx->raw_len < frame->frame_len)
        return false;
    rgd_lazy_init();  /* Ensure bus/session state is ready */

    if (frame->msgid == IAP2_MSG_ROUTE_GUIDANCE_UPDATE) {
#if RGD_TRACE_RAW_FULL
        rgd_log_raw_packet("RGD 0x5201 raw", ctx->raw_buf, frame->frame_len);
#endif

        rgd_update_t upd;
        if (!rgd_parse_update(ctx->raw_buf, frame->frame_len, &upd)) {
            LOG_WARN(LOG_MODULE, "Ignored malformed RGD message 0x%04X", frame->msgid);
            return false; /* Preserve stock dispatch; publish no partial delta. */
        }
        rgd_mark_first_response(frame->msgid);

        LOG_INFO(LOG_MODULE, "Update: state=%u road=\"%s\" dest=\"%s\" lane_event=%d lane_showing=%d man_first=%d source_present=%u source=\"%s\"",
                 upd.route_state, upd.current_road, upd.destination,
                 (upd.present & RGD_UPD_LANE_INDEX) ? (int)upd.lane_guidance_index : -1,
                 (upd.present & RGD_UPD_LANE_SHOWING) ? (int)upd.lane_guidance_showing : -1,
                 upd.maneuver_list_count ? (int)upd.maneuver_list[0] : -1,
                 (upd.present & RGD_UPD_SOURCE_NAME) ? 1u : 0u, upd.source_name);

        /* Never relabel cached maneuvers from one provider as another. The
         * first late source name enriches an unknown source without clearing
         * its data. Explicit empty after a named source is a boundary too.
         * Hold g_rgd_debounce_lock across update_cache reads/writes so
         * rgd_periodic_tick() on the heartbeat thread cannot race with us. */
        pthread_mutex_lock(&g_rgd_debounce_lock);
        uint8_t boundary_prev_state = g_rgd.last_route_state;
        uint8_t boundary_next_state = (upd.present & RGD_UPD_ROUTE_STATE)
            ? upd.route_state : boundary_prev_state;
        bool next_source_empty = false;
        bool source_changed = (upd.present & RGD_UPD_SOURCE_NAME)
            && (g_rgd.update_cache.present & RGD_UPD_SOURCE_NAME)
            && rgd_is_source_boundary(g_rgd.update_cache.source_name, upd.source_name,
                                      boundary_prev_state, boundary_next_state,
                                      g_rgd_loading_source_explicit,
                                      g_rgd_apple_alias, sizeof(g_rgd_apple_alias),
                                      &next_source_empty);
        if (source_changed) {
            bool explicit_zero = ((upd.present & RGD_UPD_ROUTE_STATE) && upd.route_state == RGD_STATE_NOT_ACTIVE)
                || ((upd.present & RGD_UPD_SOURCE_SUPPORTS_RG) && upd.source_supports_route_guidance == 0)
                || next_source_empty;
            bool keep_staged = !explicit_zero
                && (g_rgd.last_route_state == RGD_STATE_NOT_ACTIVE || rgd_update_has_active_evidence(&upd));
            LOG_INFO(LOG_MODULE, "Navigation source changed: \"%s\" -> \"%s\"; clearing route cache (keep_staged=%d)",
                     g_rgd.update_cache.source_name, upd.source_name, keep_staged ? 1 : 0);
            rgd_update_cache_reset();
            g_rgd_apple_alias[0] = '\0';
            g_rgd_loading_source_explicit = false;
            rgd_reset_for_source_change(keep_staged);
            rgd_cancel_pending_zero_locked("source changed", g_rgd.last_route_state);
        }

        /*
         * Track update presence and handle route_state transitions.
         *
         * CarPlay-aware zero handling:
         * - state=0 is a pending reset frame, not immediately a route end.
         * - state=0 after REROUTING has no timeout; bad connectivity can
         *   keep Maps in reroute for a long time.
         * - any active route evidence cancels the pending zero.
         * - hard clear still bypasses this path via rgd_clear_state() or
         *   source_supports_rg=0.
         */
        g_rgd.have_update = true;
        bool suppress_update = false;
        bool hard_clear = (upd.present & RGD_UPD_SOURCE_SUPPORTS_RG)
                       && upd.source_supports_route_guidance == 0;
        /* Support loss is authoritative even when the phone omits route_state.
         * Clear native slots as well as Java, so a new provider cannot receive
         * full snapshots containing the old provider's cached maneuvers. */
        if (hard_clear) {
            upd.route_state = RGD_STATE_NOT_ACTIVE;
            upd.present |= RGD_UPD_ROUTE_STATE;
        }
        bool active_evidence = rgd_update_has_active_evidence(&upd);

        if (upd.present & RGD_UPD_ROUTE_STATE) {
            uint8_t prev_state = g_rgd.last_route_state;
            g_rgd.last_route_state = upd.route_state;

            if (upd.route_state == 0) {
                g_rgd_apple_alias[0] = '\0';
                g_rgd_loading_source_explicit = false;
                if (hard_clear) {
                    LOG_INFO(LOG_MODULE, "Route hard clear: source_supports_rg=0");
                    rgd_update_cache_reset();
                    rgd_maneuver_map_reset();
                    rgd_cancel_pending_zero_locked("hard clear", 0);
                    g_rgd.emitted_route_state = 0;
                } else if (g_rgd.emitted_route_state == 0) {
                    /* Already emitted state=0 (or never emitted anything yet) —
                     * pass through.  Re-emitting state=0 is a no-op for Java.
                     * Flush any pre-activation 0x5202/0x5204 slots that arrived
                     * before this explicit state=0 cancelled them. */
                    if (rgd_has_cached_maneuver_or_lane()) {
                        rgd_maneuver_map_reset();
                    }
                } else {
                    uint64_t now = now_monotonic_ms();
                    bool from_reroute = (prev_state == RGD_STATE_REROUTING)
                                     || (g_rgd.emitted_route_state == RGD_STATE_REROUTING);

                    rgd_route_cache_reset();
                    if (prev_state > 0 || rgd_has_cached_maneuver_or_lane()) {
                        LOG_INFO(LOG_MODULE,
                                 "Route reset frame (state %u->0): flushing slot cache, holding Java update",
                                 prev_state);
                        rgd_maneuver_map_reset();
                    }
                    if (g_rgd.state_zero_started_ms == 0) {
                        g_rgd.state_zero_started_ms = now;
                        g_rgd.state_zero_from_reroute = from_reroute;
                        g_rgd.state_zero_deadline_ms = from_reroute
                            ? 0
                            : (now + ROUTE_ZERO_NORMAL_GRACE_MS);
                    }
                    suppress_update = true;
                }
            } else {
                /* state > 0 */
                if (g_rgd.state_zero_started_ms != 0) {
                    rgd_cancel_pending_zero_locked("route_state>0", upd.route_state);
                }
                g_rgd.emitted_route_state = upd.route_state;
            }
        } else if (active_evidence) {
            rgd_cancel_pending_zero_locked("active 0x5201", g_rgd.last_route_state);
        } else if (!hard_clear) {
            if (g_rgd.state_zero_started_ms != 0) {
                suppress_update = true;
                LOG_DEBUG(LOG_MODULE, "Route reset pending: suppressing reset-only 0x5201");
            }
        }
        if (g_rgd.last_route_state == RGD_STATE_LOADING) {
            if (upd.present & RGD_UPD_SOURCE_NAME) {
                char norm_tmp[sizeof(upd.source_name)];
                bool ok = rgd_normalize_source_name(upd.source_name, norm_tmp, sizeof(norm_tmp));
                g_rgd_loading_source_explicit = (!ok || norm_tmp[0] != '\0');
            }
        } else {
            g_rgd_loading_source_explicit = false;
        }
        if (!suppress_update || source_changed)
            write_bus_update_partial(&upd);
        else if (upd.present & RGD_UPD_SOURCE_NAME) {
            /* Debounce suppresses route content, not provider identity. A late
             * name may be sent only once, while the route is temporarily zero. */
            memcpy(g_rgd.update_cache.source_name, upd.source_name, sizeof(upd.source_name));
            g_rgd.update_cache.present |= RGD_UPD_SOURCE_NAME;
        }
        {
            bool bind_all = (upd.present & RGD_UPD_SOURCE_NAME) != 0;
            for (int i = 0; i < MANEUVER_CACHE_SIZE; i++) {
                if (bind_all || g_rgd.slot_origin[i] == 1)
                    g_rgd.slot_origin[i] = 0;
                if (bind_all || g_rgd.lane_slot_origin[i] == 1)
                    g_rgd.lane_slot_origin[i] = 0;
            }
        }
        pthread_mutex_unlock(&g_rgd_debounce_lock);
    }
    else if (frame->msgid == IAP2_MSG_ROUTE_GUIDANCE_MANEUVER) {
#if RGD_TRACE_RAW_FULL
        rgd_log_raw_packet("RGD 0x5202 raw", ctx->raw_buf, frame->frame_len);
#endif

        rgd_maneuver_t man;
        if (!rgd_parse_maneuver(ctx->raw_buf, frame->frame_len, &man)) {
            LOG_WARN(LOG_MODULE, "Ignored malformed RGD message 0x%04X", frame->msgid);
            return false; /* Preserve stock dispatch; publish no partial delta. */
        }
        rgd_mark_first_response(frame->msgid);

        if ((man.present & RGD_MAN_TYPE)
                && man.maneuver_type > MAN_TYPE_CHANGE_HIGHWAY_RIGHT) {
            LOG_WARN(LOG_MODULE, "Unknown maneuver type: idx=%u index_present=%u type=%u junction_present=%u junction=%u desc=\"%s\"",
                     man.index, (unsigned)((man.present & RGD_MAN_INDEX) != 0),
                     man.maneuver_type,
                     (unsigned)((man.present & RGD_MAN_JUNCTION_TYPE) != 0),
                     man.junction_type, man.description);
        }
        LOG_INFO(LOG_MODULE, "Maneuver: idx=%u type=%u desc=\"%s\" type_present=%u junction_present=%u junction=%u side_present=%u side=%u angle=%d roads=%u",
                 man.index, man.maneuver_type, man.description,
                 (unsigned)((man.present & RGD_MAN_TYPE) != 0),
                 (unsigned)((man.present & RGD_MAN_JUNCTION_TYPE) != 0),
                 man.junction_type,
                 (unsigned)((man.present & RGD_MAN_DRIVING_SIDE) != 0),
                 man.driving_side,
                 (int)man.exit_angle,
                 (unsigned)man.junction_angle_count);
        rgd_cancel_pending_zero("0x5202 maneuver");
        write_bus_maneuver_partial(&man);
    }
    else if (frame->msgid == IAP2_MSG_ROUTE_GUIDANCE_LANE) {
#if RGD_TRACE_RAW_FULL
        rgd_log_raw_packet("RGD 0x5204 raw", ctx->raw_buf, frame->frame_len);
#endif

        rgd_lane_guidance_t lane;
        if (!rgd_parse_lane_guidance(ctx->raw_buf, frame->frame_len, &lane)) {
            LOG_WARN(LOG_MODULE, "Ignored malformed RGD message 0x%04X", frame->msgid);
            return false; /* Preserve stock dispatch; publish no partial delta. */
        }
        rgd_mark_first_response(frame->msgid);

        LOG_INFO(LOG_MODULE, "Lane guidance: idx=%u lanes=%u desc=\"%s\"",
                 lane.lane_guidance_index, lane.lane_count, lane.lane_guidance_description);
        rgd_cancel_pending_zero("0x5204 lane");
        for (int li = 0; li < lane.lane_count && li < MAX_LANE_GUIDANCE; li++) {
            const rgd_lane_t* l = &lane.lanes[li];
            char abuf[128];
            int ao = 0;
            for (int ai = 0; ai < l->angle_count && ai < MAX_LANE_ANGLES; ai++)
                ao += snprintf(abuf + ao, sizeof(abuf) - (size_t)ao, "%s%d",
                               ai > 0 ? "," : "", (int)l->angles[ai]);
            if (l->angle_count == 0) abuf[0] = '\0';
            LOG_INFO(LOG_MODULE, "  lane[%d] pos=%u dir=%d status=%u angles(%u)=[%s]",
                     li, l->position, (int)l->direction, l->status,
                     l->angle_count, abuf);
        }
        write_bus_lane_guidance_partial(&lane);
    }

    return false;
}

/* Transport send callback - trigger 0x5200 injection on 0xFFFB */
static void rgd_transport_handler(hook_context_t* ctx, uint16_t msgid) {
    (void)ctx;

    /* LocationInfo remains the earliest trigger. rgd_request_updates() now
     * contains the retry/backoff gate, so later LocationInfo frames are also a
     * safe recovery opportunity after a phone/HU warm-start race. */
    if (msgid == IAP2_MSG_LOCATION_INFO && hook_is_ready()) {
        rgd_request_updates();
    }
}

/* Identify patcher */
static size_t rgd_identify_patcher(hook_context_t* ctx, uint8_t* buf, size_t len, size_t max_len) {
    rgd_lazy_init();  /* Ensure initialized */
    if (!buf || len < 6) return len;

    uint16_t existing_len = 0;
    size_t existing_off = iap2_find_tlv_offset(buf + 6, len - 6, IDENT_TLV_ROUTE_GUIDANCE_COMPONENT, &existing_len);
    bool existing_found = (existing_len > 0);

    if (existing_found) {
        existing_off += 6;
        uint16_t comp_id = rgd_extract_component_id(buf + existing_off, existing_len);
        if (comp_id != 0) {
            pthread_mutex_lock(&g_rgd_start_lock);
            g_rgd.component_id = comp_id;
            pthread_mutex_unlock(&g_rgd_start_lock);
            LOG_INFO(LOG_MODULE, "Found existing 0x001E component=0x%04X", comp_id);
        }
    } else if (cp_dio_owner_is_wireless()) {
        /* Wireless BT RFCOMM intentionally omits 0x001E so only the Wi-Fi
         * iAPChannel tunnel declares RouteGuidanceDisplayComponent.  Clear
         * valid flags explicitly and clear any active route/sticky bus state
         * when returning from Wi-Fi tunnel to RFCOMM without emitting 0x5203. */
        bool need_clear;
        pthread_mutex_lock(&g_rgd_start_lock);
        need_clear = g_rgd.active || g_rgd.sent_5200 || g_rgd.got_520x;
        g_rgd.component_valid = false;
        ++g_rgd.start_gen;
        if (ctx) {
            ctx->rgd_component_valid = false;
        }
        pthread_mutex_unlock(&g_rgd_start_lock);
        if (need_clear) {
            rgd_clear_state("link_no_rgd");
        }
        LOG_INFO(LOG_MODULE, "Wireless Identify omits 0x001E; RGD deferred to Wi-Fi tunnel");
        return len;
    } else {
        LOG_INFO(LOG_MODULE, "Appending 0x001E component=0x%04X", g_rgd.component_id);
    }

    uint16_t active_comp_id;
    pthread_mutex_lock(&g_rgd_start_lock);
    active_comp_id = g_rgd.component_id;
    pthread_mutex_unlock(&g_rgd_start_lock);

    uint8_t new_tlv[256];
    size_t new_tlv_len = rgd_build_component_tlv(new_tlv, sizeof(new_tlv), active_comp_id);
    if (new_tlv_len == 0) return len;

    size_t new_len = existing_found ? (len - existing_len + new_tlv_len) : (len + new_tlv_len);
    if (new_len > max_len) {
        /* Grow the NmeArray storage instead of skipping.  Skipping left RGD disabled: the phone
         * never learns the HU supports route guidance -> count=0, no maneuvers ("RGI не идёт").
         * The old prod impl reallocated this buffer without the feared heap corruption, so on this
         * platform the array's storage is malloc-compatible.  Grow, then patch into the new buffer. */
        size_t new_cap = 0;
        uint8_t* grown = hook_identify_grow(ctx, len, new_len, &new_cap);
        if (!grown) {
            LOG_WARN(LOG_MODULE, "Identify patch skipped: resize failed (need %zu > cap %zu)",
                     new_len, max_len);
            return len;
        }
        buf = grown;
        max_len = new_cap;
        LOG_INFO(LOG_MODULE, "Identify buffer grown to %zu (need %zu)", new_cap, new_len);
    }

    if (existing_found) {
        size_t after_off = existing_off + existing_len;
        size_t after_len = len - after_off;
        if (after_len > 0) memmove(buf + existing_off + new_tlv_len, buf + after_off, after_len);
        memcpy(buf + existing_off, new_tlv, new_tlv_len);
    } else {
        memcpy(buf + len, new_tlv, new_tlv_len);
    }

    write_be16(buf + 2, (uint16_t)new_len);
    if (ctx && ctx->_priv) {
        *(unsigned int*)((char*)ctx->_priv + 4) = (unsigned int)new_len;
    }

    pthread_mutex_lock(&g_rgd_start_lock);
    if (ctx) {
        ctx->rgd_component_id = active_comp_id;
        ctx->rgd_component_valid = true;
        ctx->identify_patched = true;
    }
    g_rgd.component_valid = true;
    /* During an already-authenticated wireless handoff (RFCOMM -> tunnel),
     * hold 1 Hz tick retries until HOOK_EVENT_RESYNC flushes the old queue and
     * emits the single fresh 0x5200, preventing a duplicate 0x5200 pair. */
    g_rgd.handoff_hold = (cp_dio_owner_is_wireless() && ctx && ctx->auth_done);
    ++g_rgd.start_gen;
    pthread_mutex_unlock(&g_rgd_start_lock);

    LOG_INFO(LOG_MODULE, "Identify patched: %zu -> %zu bytes", len, new_len);
    return new_len;
}

/* State handler */
static void rgd_state_handler(hook_context_t* ctx, int event, void* event_data) {
    (void)event_data;

    switch (event) {
        case HOOK_EVENT_RESYNC:
            pthread_mutex_lock(&g_rgd_start_lock);
            g_rgd.handoff_hold = false;
            g_rgd.got_520x=false;g_rgd.last_5200_ms=0;g_rgd.start_5200_attempts=0;
            ++g_rgd.start_gen;
            pthread_mutex_unlock(&g_rgd_start_lock);
            rgd_request_updates();
            break;
        case HOOK_EVENT_AUTH_DONE:
            pthread_mutex_lock(&g_rgd_start_lock);
            g_rgd.handoff_hold = false;
            pthread_mutex_unlock(&g_rgd_start_lock);
            break;
        case HOOK_EVENT_IDENTIFY_START:
            /* dio_manager may survive a fast phone reconnect.  Never carry
             * got_520x/retry state into the new iAP2 identification cycle. */
            rgd_clear_state("new_identify");
            break;
        case HOOK_EVENT_SHUTDOWN:
            /* Process teardown is not a live protocol transition.  Never call
             * stock SendIAP2 from an ELF destructor: the link may already be
             * gone and the synchronous call has no timeout. */
            rgd_clear_state("shutdown");
            break;
        case HOOK_EVENT_DISCONNECT:
            rgd_stop_updates();
            rgd_clear_state("disconnect");
            break;
        case HOOK_EVENT_IDENTIFY_END:
            /* IdentifyEnd means the phone accepted the component we just
             * advertised.  The old code cleared component_valid if 0x5200 had
             * not already won the startup race, making every later request
             * impossible. Preserve it; the heartbeat will request/retry as soon
             * as auth + injection context make hook_is_ready() true. */
            if (!g_rgd.active) {
                LOG_INFO(LOG_MODULE,
                         "Identify ended before RGI became active; retaining component=0x%04X valid=%d ctx_valid=%d",
                         g_rgd.component_id, g_rgd.component_valid ? 1 : 0,
                         (ctx && ctx->rgd_component_valid) ? 1 : 0);
            }
            break;
    }
}

/* Public API */

/* Periodic tick (1 Hz from bus timer thread).
 *
 * Flushes non-reroute pending state=0 when iOS goes silent after a
 * single reset message.  Reroute reset frames deliberately do not time
 * out: Maps can remain in REROUTING for a long time with poor network,
 * and route teardown must then come from hard-clear/disconnect evidence.
 *
 * Cross-thread safety: this runs on the bus timer thread, while the iAP2
 * handler thread may concurrently run rgd_message_handler().  All access to
 * g_rgd.update_cache and slot/lane caches is serialized under
 * g_rgd_debounce_lock, so on timeout we reset the caches and emit a
 * consistent sticky snapshot via write_bus_snapshot_from_cache().
 *
 * Idempotent: re-emitting state=0 to a Java side that already saw it
 * is a no-op (Java's RG handler short-circuits identical states). */
void rgd_periodic_tick(void) {
    /* Recover an already-active phone navigation session when the first 0x5200
     * raced Maps restoration and produced no initial snapshot.  This is a
     * no-op after any 0x5201/2/4 and is rate-limited inside the request helper. */
    rgd_request_updates();

    pthread_mutex_lock(&g_rgd_debounce_lock);
    if (g_rgd.state_zero_started_ms == 0 || g_rgd.emitted_route_state == 0) {
        pthread_mutex_unlock(&g_rgd_debounce_lock);
        return;
    }
    if (g_rgd.state_zero_from_reroute || g_rgd.state_zero_deadline_ms == 0) {
        pthread_mutex_unlock(&g_rgd_debounce_lock);
        return;
    }
    uint64_t now = now_monotonic_ms();
    if (now < g_rgd.state_zero_deadline_ms) {
        pthread_mutex_unlock(&g_rgd_debounce_lock);
        return;
    }
    uint64_t elapsed = now - g_rgd.state_zero_started_ms;

    /* Serialize the deferred stop with cancellation by active evidence and
     * update_cache mutations under g_rgd_debounce_lock.  Reset route fields
     * while preserving source_name, clear maneuver/lane caches, and emit a
     * full sticky snapshot so route_generation, source_name, and lg* stay
     * consistent with update_cache. */
    g_rgd.emitted_route_state = 0;
    g_rgd.state_zero_started_ms = 0;
    g_rgd.state_zero_deadline_ms = 0;
    g_rgd.state_zero_from_reroute = false;
    rgd_route_cache_reset();
    g_rgd_apple_alias[0] = '\0';
    g_rgd_loading_source_explicit = false;
    rgd_maneuver_map_reset();
    g_rgd.update_cache.route_state = RGD_STATE_NOT_ACTIVE;
    g_rgd.update_cache.maneuver_count = 0;
    g_rgd.update_cache.present |= RGD_UPD_ROUTE_STATE | RGD_UPD_MANEUVER_COUNT;
    write_bus_snapshot_from_cache(-1, NULL, NULL);
    pthread_mutex_unlock(&g_rgd_debounce_lock);

    LOG_INFO(LOG_MODULE, "Route reset timeout: emitting deferred state=0 to Java (elapsed=%llums)",
             (unsigned long long)elapsed);
}

/* Called lazily on first message — now only used to mark initialization
 * boundary and (re)publish the cleared snapshot over the bus. */
static void rgd_lazy_init(void) {
    static bool initialized = false;
    if (initialized) return;
    initialized = true;
    rgd_clear_state("init");
    /* Wire the bus timer to drive our 1 Hz pending-zero flush. */
    bus_set_periodic_tick(rgd_periodic_tick);
    LOG_INFO(LOG_MODULE, "Route Guidance module initialized");
}

void rgd_shutdown(void) {
    /* Defensive: deregister our 1 Hz tick before tearing down state.
     * Avoids a heartbeat-thread callback racing with a half-disposed
     * RGD module during process shutdown. */
    bus_set_periodic_tick(NULL);
    /* Do not emit 0x5203 while dio_manager/DSI is already exiting.  A blocking
     * stock SendIAP2 here prevented the child from completing destruction and
     * SI eventually killed it as TIMEOUT_WATCHDOG. */
    rgd_clear_state("module_shutdown");
}
