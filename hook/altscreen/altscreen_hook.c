/*
 * CarPlay AltScreen — MHI2Q. dio-side `extendedFeatures` injector (LD_PRELOAD).
 *
 * VERIFIED iOS 26.6 activation path:
 *   - /info advertises a distinct cluster display in displays/displayPanels;
 *   - the RTSP control-SETUP response enables "altScreen";
 *   - iOS offers stream type 111;
 *   - this hook owns its TCP receive/decrypt/AVCC->Annex-B path and forwards to
 *     the external altscreen_render process.
 *
 * Mechanism (no dio binary patch): STOCK 210 libairplay has NO extendedFeatures
 * support — 0 occurrences of the string in the binary, so its /info builder never
 * reads config[extendedFeatures].  (Storing the key via SetProperty — the previous
 * approach — is therefore a no-op on stock; it only surfaces on the 280/from-source
 * lib.)  Instead we interpose the /info builder AirPlayCopyServerInfo itself and add
 *     info["extendedFeatures"] = ["altScreen", "viewAreas"]
 * to the CFMutableDictionary it returns, just before dio serializes it into the HTTP
 * /info response the phone reads.  dio imports AirPlayCopyServerInfo → interposable.
 *
 * Safety: CF objects are built with libairplay's own CFLite via dlsym (hand-built
 * CFStrings vs libairplay's interned CFLite constants was the "displays"-era crash);
 * the value is a fresh CFArray the dict retains.  No __thread (QNX emutls).  Deploy
 * only while dio_manager is stopped; never kill -9 it.
 *
 * The /info path also injects info["displays"] = [main, cluster] — main from the stock
 * builder AirPlayReceiverSessionScreen_CopyDisplaysInfo, cluster synthesized with
 * properties:["Instrument Cluster"] + type:111 → iOS-26.1 hasGaugeClusterScreen
 * (gate verified in CarKit CARSessionConfiguration.mm:956 + CARDisplayInfo.mm:409).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#include "../framework/common.h"
#include "../framework/logging.h"
#include "../framework/bus.h"
#include "altscreen_hook.h"
#include "maps_profile.h"
#include "altscreen_av.h"
#include "../../common/alt_timing_stats.h"
#include "avcc_config.h"
#include "command_policy.h"
#include "receiver_io.h"
#include "../../common/alt_monotonic_condition.h"
#ifdef __QNX__
#include "receiver_runtime.h"
#endif
#ifdef CARPLAY_WIRELESS_ALT
#include "../wireless/media.h"
#include "../wireless/paired_screen_crypto.h"
#endif
#if ENABLE_LOGGING || ENABLE_ALTSCREEN_PACE_TRACE
#include "pace_trace.h"
#include "sender_telemetry.h"
#endif

#include <unistd.h>
#include <pthread.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>   /* realloc/free (self-contained receiver) */
#include <errno.h>
#include <string.h>   /* memcpy */
#include <poll.h>
#include <stdio.h>    /* snprintf for avcC diagnostics */
#include <sys/time.h> /* rate-limit key-frame recovery without frame-rate assumptions */
#include <fcntl.h>    /* explicit O_NONBLOCK on accepted stream socket */
#include <time.h>     /* clock_gettime + timespec for the bounded alt_setup close-wait (R2) */
#include <sys/socket.h>

DEFINE_LOG_MODULE(altscreen);

#define CFENC_UTF8        0x08000100              /* kCFStringEncodingUTF8            */

/* ── libairplay CFLite builders (resolved lazily; all are dio imports) ─────────── */
typedef void *(*cf_str_t)(void *, const char *, unsigned);          /* CFStringCreateWithCString */
typedef void *(*cf_arrm_t)(void *, int, const void *);              /* CFArrayCreateMutable       */
typedef int   (*cf_arrappc_t)(void *, const char *, size_t);        /* CFArrayAppendCString(arr,str,len=SIZE_MAX) */
typedef void  (*cf_arrapp_t)(void *, const void *);                 /* CFArrayAppendValue         */
typedef int   (*cf_arrappi64_t)(void *, int64_t);                   /* CFArrayAppendInt64         */
typedef void *(*cf_ret_t)(void *);                                  /* CFRetain                   */
typedef void  (*cf_rel_t)(void *);                                  /* CFRelease                  */
typedef void  (*cf_dictset_t)(void *, const void *, const void *);  /* CFDictionarySetValue       */
typedef void *(*cf_dictm_t)(void *, int, const void *, const void *); /* CFDictionaryCreateMutable */
typedef int   (*cf_dictseti_t)(void *, const void *, int64_t);      /* CFDictionarySetInt64 -> OSStatus */
typedef int64_t (*fn_cfdict_geti64_t)(void *, const void *, int32_t *); /* CFDictionaryGetInt64  */
typedef int64_t (*fn_cf_geti64_t)(void *, int32_t *);               /* CFGetInt64                 */
typedef void *(*fn_cfdict_getval_t)(void *, const void *);          /* CFDictionaryGetValue       */
typedef uint32_t (*fn_cf_typeof_t)(const void *);                   /* CFGetTypeID                */
typedef uint32_t (*fn_cf_typeid_t)(void);                           /* CF*GetTypeID               */
typedef uint8_t (*fn_cf_getcstr_t)(const void *, char *, int, uint32_t); /* CFStringGetCString    */
/* AirPlayReceiverSessionScreen_CopyDisplaysInfo(screenSession, outErr) — 280 ref
 * ignores the session arg ((void)inSession) and builds the MAIN display dict via
 * ScreenCopyMain(); we pass NULL. */
typedef void *(*fn_copydisp_t)(void *, int32_t *);

static cf_str_t     cf_str;
static cf_arrm_t    cf_arrm;
static cf_arrappc_t cf_arrappc;
static cf_arrapp_t  cf_arrapp;
static cf_arrappi64_t cf_arrappi64;
static cf_ret_t     cf_ret;
static cf_rel_t     cf_rel;
static cf_dictset_t cf_dictset;
static cf_dictm_t   cf_dictm;
static cf_dictseti_t cf_dictseti;
static fn_cfdict_geti64_t cf_geti64;
static fn_cf_geti64_t cf_geti64_value;
static fn_copydisp_t fn_copydisp;
static fn_cfdict_getval_t cf_getval;   /* resolved in alt_resolve(); used by main_disp_modernize */
static fn_cf_typeof_t cf_typeof;
static fn_cf_typeid_t cf_arrtype;
static fn_cf_typeid_t cf_strtype;
static fn_cf_typeid_t cf_dicttype;
static fn_cf_getcstr_t cf_getcstr;
static const void  *arr_cb;          /* array callbacks constant (CFLite)            */
static const void  *dict_keycb;      /* dictionary key callbacks constant            */
static const void  *dict_valcb;      /* dictionary value callbacks constant          */
static const void  *cf_bool_true;    /* kCFLBooleanTrue singleton ref (dereferenced) */
static const void  *cf_bool_false;   /* kCFLBooleanFalse singleton ref (dereferenced)*/
static int          cf_bool_fallback_warned;
static int          cf_ok = -1;      /* extendedFeatures (#1a) builders ready         */
static int          disp_ok = -1;    /* displays (#1b) builders ready                 */
static pthread_mutex_t cf_lock = PTHREAD_MUTEX_INITIALIZER;
/* The control SETUP precedes /info on iOS 26.6. Retain the exact validated
 * display tree built before enabling altScreen and reuse it for /info, so the
 * feature flag and its two-display contract are one transaction. */
static pthread_mutex_t advert_lock = PTHREAD_MUTEX_INITIALIZER;
static void           *g_advert_session;
static void           *g_advert_displays;
static void           *g_advert_features;
static void           *g_advert_suggest_urls;
static int             g_advert_ready;
static int             g_advert_published;
static int             g_advert_zone_mode;
static int             g_advert_map_view;
static int             g_advert_scale;
static uint32_t        g_advert_sequence;
/* Seeded from stock /info's nightMode, then updated by the
 * dio->libairplay AirPlayReceiverSessionSetNightMode boundary call.  The /info
 * value is dio's startInNightMode byte, written only at startService and never by
 * requestNightMode (dio 0x167ccc): once dio has set the mode for a session, that
 * session's later /info must not overwrite it (issue #40: main day, cluster night).
 * All three fields are guarded by advert_lock (leaf among altscreen locks; never
 * acquire alt_lock, cf_lock, or g_alt_cmd_lock while holding it). */
static int      g_alt_night_mode;
static void    *g_alt_night_dio_session;
static uint64_t g_alt_night_seq = 1;
static void advert_apply_night_locked(int night);
static int  alt_night_mode_snapshot(uint64_t *seq_out);
static int  alt_night_mode_get(void);
static int  alt_night_sync(uint32_t gen, const char *reason);
static int alt_zone_mode_get(void);
static const char *alt_cluster_url(void);
static const char *alt_cluster_url_for_mode(int mode);
static const char *alt_cluster_initial_url(int mode);
static int alt_show_ui_needs_auto_prime(int mode, const char *url);
static int alt_show_ui_url(uint32_t gen, int mode, const char *url,
                           const char *reason, int chain_followup, uint64_t intent_seq);
static int alt_show_ui_for_mode(uint32_t gen, int mode, const char *reason);

/* Heap-free ring for showUI completion context + accepted vs pending tracking
 * + monotonic UI intent sequence (#212). Protected by g_alt_ui_lock (leaf lock,
 * never held across CF/SDK/command_worker calls) so 64-bit intent sequences are
 * safe on 32-bit ARMv7 and retired queue items never leak heap memory. */
#define ALT_UI_CTX_SLOTS 64U
typedef struct {
    uint32_t token;
    uint32_t gen;
    int mode;
    int chain_followup;
    uint64_t intent_seq;
    const char *url;
} alt_showui_ctx_t;

static pthread_mutex_t g_alt_ui_lock = PTHREAD_MUTEX_INITIALIZER;
static alt_showui_ctx_t g_alt_ui_ring[ALT_UI_CTX_SLOTS];
static uint32_t g_alt_ui_next_token = 1;
static uint32_t g_alt_ui_started_gen;
static uint32_t g_alt_ui_accepted_gen;
static uint32_t g_alt_ui_accepted_token;
static const char *g_alt_ui_accepted_url;
static uint32_t g_alt_ui_pending_gen;
static uint32_t g_alt_ui_pending_token;
static const char *g_alt_ui_pending_url;
static int g_alt_ui_pending_chain;
static uint64_t g_alt_ui_pending_seq;
static uint32_t g_alt_ui_retry_gen;
static uint64_t g_alt_ui_retry_seq;
static uint64_t g_alt_ui_intent_seq = 1;
static void alt_command_ui_advance_watermark(uint64_t new_seq);
static void alt_ui_flush_deferred_retry(void);
static int alt_resume_needed(uint32_t gen);
static void alt_resume_failed(uint32_t gen);

static uint64_t alt_ui_intent_bump(void)
{
    uint64_t seq;
    pthread_mutex_lock(&g_alt_ui_lock);
    seq = ++g_alt_ui_intent_seq;
    g_alt_ui_retry_gen = 0;
    g_alt_ui_retry_seq = 0;
    pthread_mutex_unlock(&g_alt_ui_lock);
    alt_command_ui_advance_watermark(seq);
    return seq;
}

static uint64_t alt_ui_intent_get(void)
{
    uint64_t seq;
    pthread_mutex_lock(&g_alt_ui_lock);
    seq = g_alt_ui_intent_seq;
    pthread_mutex_unlock(&g_alt_ui_lock);
    return seq;
}

/* the CFLite array-callbacks constant has moved names across builds; try both */
static const void *resolve_arr_cb(void)
{
    static const char *names[] = {
        "kCFTypeArrayCallBacks", "kCFLArrayCallBacksCFLTypes",
        "kCFLTypeArrayCallBacks", 0
    };
    int i;
    for (i = 0; names[i]; i++) {
        void *p = dlsym(RTLD_DEFAULT, names[i]);
        if (p) { LOG_INFO(LOG_MODULE, "array cb = %s (%p)", names[i], p); return p; }
    }
    return 0;   /* none resolved → injection is disabled (a NULL-callbacks array does
                 * NOT retain appended values, so our append+CFRelease would dangle) */
}

/* NB: no lock-free fast path — the ready flag gates MULTIPLE function-pointer
 * writes, and on weakly-ordered ARM a lock-free reader could observe the flag
 * set before the pointers.  cf_init/alt_resolve are cold (per /info, per SETUP,
 * per command — never per video frame), so always taking the mutex is free. */
static int cf_init(void)
{
    pthread_mutex_lock(&cf_lock);
    /* Retry until ready (!=1), not just once (<0): a first /info that lost a
     * symbol-resolution race must not latch cf_ok=0 for the whole boot and leave
     * altScreen silently dark.  Cold path (per /info/SETUP/command), so re-running
     * the dlsym batch until it resolves is free; it stops once cf_ok==1. */
    if (cf_ok != 1) {
        cf_str     = (cf_str_t)     dlsym(RTLD_DEFAULT, "CFStringCreateWithCString");
        cf_arrm    = (cf_arrm_t)    dlsym(RTLD_DEFAULT, "CFArrayCreateMutable");
        cf_arrappc = (cf_arrappc_t) dlsym(RTLD_DEFAULT, "CFArrayAppendCString");
        cf_arrapp  = (cf_arrapp_t)  dlsym(RTLD_DEFAULT, "CFArrayAppendValue");
        cf_arrappi64 = (cf_arrappi64_t)dlsym(RTLD_DEFAULT, "CFArrayAppendInt64");
        cf_ret     = (cf_ret_t)     dlsym(RTLD_DEFAULT, "CFRetain");
        cf_rel     = (cf_rel_t)     dlsym(RTLD_DEFAULT, "CFRelease");
        cf_dictset = (cf_dictset_t) dlsym(RTLD_DEFAULT, "CFDictionarySetValue");
        cf_dictm   = (cf_dictm_t)   dlsym(RTLD_DEFAULT, "CFDictionaryCreateMutable");
        cf_dictseti= (cf_dictseti_t)dlsym(RTLD_DEFAULT, "CFDictionarySetInt64");
        cf_geti64  = (fn_cfdict_geti64_t)dlsym(RTLD_DEFAULT, "CFDictionaryGetInt64");
        cf_geti64_value = (fn_cf_geti64_t)dlsym(RTLD_DEFAULT, "CFGetInt64");
        fn_copydisp= (fn_copydisp_t)dlsym(RTLD_DEFAULT, "AirPlayReceiverSessionScreen_CopyDisplaysInfo");
        cf_typeof  = (fn_cf_typeof_t) dlsym(RTLD_DEFAULT, "CFGetTypeID");
        cf_arrtype = (fn_cf_typeid_t) dlsym(RTLD_DEFAULT, "CFArrayGetTypeID");
        cf_strtype = (fn_cf_typeid_t) dlsym(RTLD_DEFAULT, "CFStringGetTypeID");
        cf_dicttype= (fn_cf_typeid_t) dlsym(RTLD_DEFAULT, "CFDictionaryGetTypeID");
        cf_getcstr = (fn_cf_getcstr_t)dlsym(RTLD_DEFAULT, "CFStringGetCString");
        arr_cb     = resolve_arr_cb();
        dict_keycb = dlsym(RTLD_DEFAULT, "kCFLDictionaryKeyCallBacksCFLTypes");
        dict_valcb = dlsym(RTLD_DEFAULT, "kCFLDictionaryValueCallBacksCFLTypes");
        {
            /* libairplay.so exports kCFLBooleanTrue/False as CFLBooleanRef pointers
             * (same indirection as kCFBooleanTrue/False; see audio_hook.c).  Resolve
             * as a matched pair so CFLite and CF singletons are never mixed. */
            const void * const *bt = (const void * const *)dlsym(RTLD_DEFAULT, "kCFLBooleanTrue");
            const void * const *bf = (const void * const *)dlsym(RTLD_DEFAULT, "kCFLBooleanFalse");
            if (bt && bf && *bt && *bf) {
                cf_bool_true  = *bt;
                cf_bool_false = *bf;
            } else {
                bt = (const void * const *)dlsym(RTLD_DEFAULT, "kCFBooleanTrue");
                bf = (const void * const *)dlsym(RTLD_DEFAULT, "kCFBooleanFalse");
                if (bt && bf && *bt && *bf) {
                    cf_bool_true  = *bt;
                    cf_bool_false = *bf;
                } else {
                    cf_bool_true  = NULL;
                    cf_bool_false = NULL;
                }
            }
        }
        /* #1a needs: a mutable array + a way to add the implemented feature keys + CFStringCreate (the
         * /info key) + CFDictionarySetValue (add the key to the returned dict). */
        cf_ok = (arr_cb && cf_arrm && (cf_arrappc || (cf_str && cf_arrapp)) &&
                 cf_str && cf_dictset && cf_geti64 && cf_geti64_value &&
                 cf_ret && cf_rel) ? 1 : 0;
        /* #1b (displays) additionally needs: mutable dict + SetInt64 + AppendValue (dicts
         * can't go via AppendCString) + both dict callbacks + the stock main-display
         * builder.  If any is missing we still advertise extendedFeatures (#1a). */
        disp_ok = (cf_ok && cf_dictm && cf_dictseti && cf_arrapp && cf_dictset && cf_str &&
                   dict_keycb && dict_valcb && fn_copydisp) ? 1 : 0;
        LOG_INFO(LOG_MODULE, "cf_init ok=%d disp_ok=%d dictm=%p seti=%p copydisp=%p keycb=%p valcb=%p bt=%p bf=%p",
                 cf_ok, disp_ok, (void*)cf_dictm, (void*)cf_dictseti, (void*)fn_copydisp,
                 dict_keycb, dict_valcb, cf_bool_true, cf_bool_false);
    }
    pthread_mutex_unlock(&cf_lock);
    return cf_ok;
}

/* Build the /info extended-feature advert with libairplay's own CFLite;
 * caller CFReleases.  The hook implements both contracts: altScreen owns stream
 * 111 and viewAreas supplies a non-empty display.viewAreas array plus the
 * updateViewArea command path. */
static void *build_extfeatures(void)
{
    void *arr = cf_arrm(0, 2, arr_cb);
    if (!arr) return 0;
    if (cf_arrappc) {
        if (cf_arrappc(arr, "altScreen", SIZE_MAX) != 0 ||
            cf_arrappc(arr, "viewAreas", SIZE_MAX) != 0) {
            if (cf_rel) cf_rel(arr);
            return 0;
        }
    } else {
        void *s = cf_str(0, "altScreen", CFENC_UTF8);
        if (!s) { if (cf_rel) cf_rel(arr); return 0; }
        cf_arrapp(arr, s);
        if (cf_rel) cf_rel(s);   /* AppendValue retains */
        s = cf_str(0, "viewAreas", CFENC_UTF8);
        if (!s) { if (cf_rel) cf_rel(arr); return 0; }
        cf_arrapp(arr, s);
        if (cf_rel) cf_rel(s);
    }
    return arr;
}

/* Build the top-level /info altScreenSuggestUIURLs array so CarKit's
 * CARHandleSuggestUI filter (CarKit.mm:3945-4009) intersects the app's
 * suggested cluster URLs instead of returning an empty urls:[] list. */
static void *build_suggest_urls(void)
{
    static const char *const urls[] = {
        "maps:/car/instrumentcluster",
        "maps:/car/instrumentcluster/map",
        "maps:/car/instrumentcluster/instructioncard",
        "maps:/",
        NULL
    };
    void *arr = cf_arrm(0, 4, arr_cb);
    int i;
    if (!arr) return 0;
    for (i = 0; urls[i]; ++i) {
        if (cf_arrappc) {
            if (cf_arrappc(arr, urls[i], SIZE_MAX) != 0) {
                if (cf_rel) cf_rel(arr);
                return 0;
            }
        } else {
            void *s = cf_str(0, urls[i], CFENC_UTF8);
            if (!s) {
                if (cf_rel) cf_rel(arr);
                return 0;
            }
            cf_arrapp(arr, s);
            if (cf_rel) cf_rel(s);
        }
    }
    return arr;
}

/* ── #1b: build the 2-display `displays` array ─────────────────────────────────
 * iOS-26.1 sets hasGaugeClusterScreen iff the /info `displays` array contains a
 * display whose `properties` array holds "Instrument Cluster" (verified in CarKit
 * CARSessionConfiguration.mm:956 + CARDisplayInfo.mm:409).  Stock 210 emits NO
 * displays array, so we build [main, cluster]: main from the stock display-info
 * builder (real ScreenCopyMain uuid/size), cluster synthesized. */
static int set_str(void *d, const char *key, const char *val)
{
    void *k = cf_str(0, key, CFENC_UTF8);
    void *v = cf_str(0, val, CFENC_UTF8);
    if (k && v) cf_dictset(d, k, v);
    if (v && cf_rel) cf_rel(v);
    if (k && cf_rel) cf_rel(k);
    return (k && v) ? 0 : -1;
}
static int set_i64(void *d, const char *key, int64_t val)
{
    void *k = cf_str(0, key, CFENC_UTF8);
    int rc = k ? cf_dictseti(d, k, val) : -1;
    if (k && cf_rel) cf_rel(k);
    return rc;
}
/* AirPlaySender reads per-display "nightMode", "limitedUI" and "cornerMasks"
 * via FigCFDictionaryGetBooleanIfPresent, which strictly requires CFBoolean
 * (CFNumber(1) is ignored as absent -> false; issue #166). */
static int set_bool(void *d, const char *key, int val)
{
    void *k;
    if (!cf_bool_true || !cf_bool_false) {
        int have_i64 = (cf_dictseti && cf_str) ? 1 : 0;
        if (!__atomic_exchange_n(&cf_bool_fallback_warned, 1, __ATOMIC_RELAXED))
            LOG_WARN(LOG_MODULE,
                     "CFBoolean singletons unavailable (true=%p false=%p); %s",
                     cf_bool_true, cf_bool_false,
                     have_i64 ? "falling back to set_i64" : "cannot encode boolean");
        return have_i64 ? set_i64(d, key, val ? 1 : 0) : -1;
    }
    if (!cf_str || !cf_dictset) return -1;
    k = cf_str(0, key, CFENC_UTF8);
    if (!k) return -1;
    cf_dictset(d, k, val ? cf_bool_true : cf_bool_false);
    if (cf_rel) cf_rel(k);
    return 0;
}

/* Audi Kombi (instrument-cluster) panel — from firmware qcdisplaycfg_MMX2.xml
 * "Audi 1440x542 Kombi panel" (uVisWidth 1440 / uVisHeight 542); LVDS2 = Cluster
 * Display (displaymanager.json id 4).  CarPlay encodes the 111 stream at the size
 * we advertise here, so this MUST equal the panel. */
#define CLUSTER_W       1440
#define CLUSTER_H       542

/* Physical panel size in millimetres, as widthPhysical/heightPhysical.
 *
 * The Audi Virtual Cockpit is a 12.3" panel: 1440x542 across a 312.4 mm diagonal is 4.93 px/mm,
 * i.e. 292 x 110 mm at ~125 dpi.  This used to advertise 180 x 68, which is 8.00 px/mm = 203 dpi
 * and implies a 7.6" cluster - wrong by a wide margin, and wrong in the direction that matters.
 *
 * Stock advertises 188 x 88 for the main panel (AbstractTerminalModeConfiguration:
 * sysConst(522) == 2 ? 188 : 152 / 88 : 91), i.e. 5.45 px/mm = 138 dpi, implying 8.17" - which
 * matches the real 8.25" screen.  292 x 110 implies 12.28" against a real 12.3", so the cluster is
 * legitimately slightly COARSER than the main screen (125/138 = 0.91x).  180 x 68 claimed the
 * opposite and by a lot (1.47x) for a panel it described as 7.6".
 *
 * NOTE, so nobody rebuilds a story on this: this is a correctness fix, not a known fix for the
 * old-iOS connect failures.  iOS <= 26 does carry a single car-wide zoomFactor
 * (-[CRCarKitServiceAgent fetchCarPlayControlAdvertisingForUSBWithReply:] ->
 * initWithDisplayScaleMode:zoomFactor:) where iOS 27 uses zoomFactorByDisplayIndex, but that zoom
 * is looked up from the phone's own CRCarPlayCapabilities store by vehicle UUID - it is NOT derived
 * from these fields.  Where our physical size is actually read is CarKit's display parsing, which
 * has not been decompiled for this field.  See docs/connect-and-usb/IOS_VERSION_GATE.md. */
#define CLUSTER_PHYS_W  292
#define CLUSTER_PHYS_H  110

/* Instrument-cluster calibration grid is 16 columns (A..P) by 6 rows on the
 * 1440x542 panel: one column is exactly 90 px; the row boundaries are rounded
 * to 0/90/181/271/361/452/542.
 *
 * CarKit 26.6 represents CARScreenViewArea.visibleFrame and safeFrame as two
 * separate CGRects.  The 1440x542 cluster stream is rejected during activation
 * when either declared visibleFrame is reduced to our physical safe region, so
 * both advertised view areas must retain the full encoded visibleFrame.  The
 * physical non-rectangular masks cannot be represented exactly; keep critical
 * UI in the nested safe frame:
 *
 *   fullscreen rectangular safeArea: x 330..1110, y 88..382 = (330,88) 780x294
 *              (clears the left/right small-stage gauge bezels in D4..D5 and M4..M5)
 *   sportscreen rectangular safeArea (compact Sport layout):
 *              = x 108..456, y 88..382 = (108,88) 348x294
 *              (clears the top-left bezel in B2 and the central tachometer in F3..F4)
 *   classicscreen compact safeArea, between the two big gauges, 2 px left of centre:
 *              = x 538..898, y 88..382 = (538,88) 360x294
 *
 * Top/bottom edges: the VC top header border ends at y=84 and the translucent
 * NavStatus bar ("10ft ... 100ft N" in fullscreen, "offroad" in small stage)
 * starts at y=384 over row 5 while row 6 is behind the clock/temperature bar.
 * Maps anchors its bottom text to the safeArea edge, so y=88..382 keeps the
 * full safe frame strictly between both bars (calibration-grid photos,
 * 2026-09-19 and 2026-11-04).
 *
 * The background may render under a physical mask; route focus and critical UI
 * stay inside these nested safe rectangles. */
/* 332 (2 px right of centre: 2*332+780 = 1444 > 1440): CarPlaySupport's
 * CPSInstrumentClusterCardLayout picks the automatic side from safe midX vs
 * display midX (tie -> RHD). Keeping midX strictly > display midX makes the
 * automatic fullscreen layout deterministically Right (3) on both LHD and RHD
 * cars without needing a steering-side flag (#212). */
#define FULL_SAFE_X     332
#define FULL_SAFE_Y      88
#define FULL_SAFE_W     780
#define FULL_SAFE_H     294

/* Zone safe areas run y=88..382 (294 px tall): CarPlaySupport's
 * CPSInstrumentClusterCardLayout treats a safe area narrower than ~498 px (660 px at its
 * 0.153 mm reference pitch, our pitch 292/1440 mm) as "narrow" and then needs
 * 0.3*height > ~86.8 px for the centred card layout; below that it logs "Undefined layout
 * (0), will not show cluster content" and hides ETA and turn card for third-party apps. */
#define SMALLSCREEN_SAFE_X      108
#define SMALLSCREEN_SAFE_Y       88
#define SMALLSCREEN_SAFE_W      348
#define SMALLSCREEN_SAFE_H      294
/* Not 540: a view-area switch between two safe areas with the same centre x (540+360/2 ==
 * 330+780/2 == 720) leaves a third-party app's maneuver card at the compact width against
 * the left edge of the fullscreen safe area until the next showUI with another position.
 * Sport <-> fullscreen, whose centres differ, never did. With the compact area 2 px off
 * centre the phone lays the card out again by itself (iOS 26.6.2, Waze, card position
 * Centre, 2026-12-07; issue #119). */
#define CLASSICSCREEN_SAFE_X    538
#define CLASSICSCREEN_SAFE_W    360
typedef char alt_safe_centres_differ[
    (2 * FULL_SAFE_X + FULL_SAFE_W > CLUSTER_W &&
     FULL_SAFE_X + FULL_SAFE_W <= CLUSTER_W &&
     2 * CLASSICSCREEN_SAFE_X + CLASSICSCREEN_SAFE_W != 2 * FULL_SAFE_X + FULL_SAFE_W &&
     2 * SMALLSCREEN_SAFE_X + SMALLSCREEN_SAFE_W != 2 * FULL_SAFE_X + FULL_SAFE_W) ? 1 : -1];

/* Hi-res cluster render presets (downscaled in altscreen_render via single-pass
 * 8-tap RGSS + FidelityFX CAS onto the native 1440x542 panel; #190):
 *   0 = Standard  1440x542 (1.00x native, 1-tap highp)
 *   1 = Balanced  1792x672 (1.24x, 128x32 aligned, 0 H.264/32m padding)
 *   2 = Compact   1920x720 (1.33x, 128x16 aligned, 0 H.264 padding, MIB3 VC native)
 * All safeArea coordinates are even (clean @2x points) and preserve the #119
 * off-centre Classic invariant and #212 right-of-centre fullscreen invariant. */
enum {
    ALT_SCALE_STANDARD = 0,
    ALT_SCALE_BALANCED = 1,
    ALT_SCALE_COMPACT  = 2
};

#define BALANCED_W                1792
#define BALANCED_H                 672
#define BALANCED_FULL_SAFE_X       412
#define BALANCED_FULL_SAFE_Y       108
#define BALANCED_FULL_SAFE_W       972
#define BALANCED_FULL_SAFE_H       364
#define BALANCED_SMALL_SAFE_X      134
#define BALANCED_SMALL_SAFE_W      432
#define BALANCED_CLASSIC_SAFE_X    670
#define BALANCED_CLASSIC_SAFE_W    448

#define COMPACT_W                 1920
#define COMPACT_H                  720
#define COMPACT_FULL_SAFE_X        442
#define COMPACT_FULL_SAFE_Y        116
#define COMPACT_FULL_SAFE_W       1040
#define COMPACT_FULL_SAFE_H        392
#define COMPACT_SMALL_SAFE_X       144
#define COMPACT_SMALL_SAFE_W       464
#define COMPACT_CLASSIC_SAFE_X     716
#define COMPACT_CLASSIC_SAFE_W     480

typedef char alt_hires_safe_centres_differ[
    (2 * BALANCED_FULL_SAFE_X + BALANCED_FULL_SAFE_W > BALANCED_W &&
     2 * COMPACT_FULL_SAFE_X  + COMPACT_FULL_SAFE_W  > COMPACT_W &&
     2 * BALANCED_CLASSIC_SAFE_X + BALANCED_CLASSIC_SAFE_W != 2 * BALANCED_FULL_SAFE_X + BALANCED_FULL_SAFE_W &&
     2 * BALANCED_SMALL_SAFE_X   + BALANCED_SMALL_SAFE_W   != 2 * BALANCED_FULL_SAFE_X + BALANCED_FULL_SAFE_W &&
     2 * COMPACT_CLASSIC_SAFE_X  + COMPACT_CLASSIC_SAFE_W  != 2 * COMPACT_FULL_SAFE_X  + COMPACT_FULL_SAFE_W &&
     2 * COMPACT_SMALL_SAFE_X    + COMPACT_SMALL_SAFE_W    != 2 * COMPACT_FULL_SAFE_X  + COMPACT_FULL_SAFE_W &&
     BALANCED_FULL_SAFE_X + BALANCED_FULL_SAFE_W <= BALANCED_W &&
     BALANCED_FULL_SAFE_Y + BALANCED_FULL_SAFE_H <= BALANCED_H &&
     BALANCED_SMALL_SAFE_X + BALANCED_SMALL_SAFE_W <= BALANCED_W &&
     BALANCED_CLASSIC_SAFE_X + BALANCED_CLASSIC_SAFE_W <= BALANCED_W &&
     COMPACT_FULL_SAFE_X  + COMPACT_FULL_SAFE_W  <= COMPACT_W &&
     COMPACT_FULL_SAFE_Y  + COMPACT_FULL_SAFE_H  <= COMPACT_H &&
     COMPACT_SMALL_SAFE_X + COMPACT_SMALL_SAFE_W <= COMPACT_W &&
     COMPACT_CLASSIC_SAFE_X + COMPACT_CLASSIC_SAFE_W <= COMPACT_W &&
     ((BALANCED_W | BALANCED_H | BALANCED_FULL_SAFE_X | BALANCED_FULL_SAFE_Y |
       BALANCED_FULL_SAFE_W | BALANCED_FULL_SAFE_H | BALANCED_SMALL_SAFE_X |
       BALANCED_SMALL_SAFE_W | BALANCED_CLASSIC_SAFE_X | BALANCED_CLASSIC_SAFE_W |
       COMPACT_W | COMPACT_H | COMPACT_FULL_SAFE_X | COMPACT_FULL_SAFE_Y |
       COMPACT_FULL_SAFE_W | COMPACT_FULL_SAFE_H | COMPACT_SMALL_SAFE_X |
       COMPACT_SMALL_SAFE_W | COMPACT_CLASSIC_SAFE_X | COMPACT_CLASSIC_SAFE_W) & 1) == 0) ? 1 : -1];

typedef struct {
    int w, h;
    int full_x, full_y, full_w, full_h;
    int small_x, small_y, small_w, small_h;
    int classic_x, classic_w;
} alt_cluster_geom_t;

static const alt_cluster_geom_t g_alt_geoms[3] = {
    { CLUSTER_W, CLUSTER_H,
      FULL_SAFE_X, FULL_SAFE_Y, FULL_SAFE_W, FULL_SAFE_H,
      SMALLSCREEN_SAFE_X, SMALLSCREEN_SAFE_Y, SMALLSCREEN_SAFE_W, SMALLSCREEN_SAFE_H,
      CLASSICSCREEN_SAFE_X, CLASSICSCREEN_SAFE_W },
    { BALANCED_W, BALANCED_H,
      BALANCED_FULL_SAFE_X, BALANCED_FULL_SAFE_Y, BALANCED_FULL_SAFE_W, BALANCED_FULL_SAFE_H,
      BALANCED_SMALL_SAFE_X, BALANCED_FULL_SAFE_Y, BALANCED_SMALL_SAFE_W, BALANCED_FULL_SAFE_H,
      BALANCED_CLASSIC_SAFE_X, BALANCED_CLASSIC_SAFE_W },
    { COMPACT_W, COMPACT_H,
      COMPACT_FULL_SAFE_X, COMPACT_FULL_SAFE_Y, COMPACT_FULL_SAFE_W, COMPACT_FULL_SAFE_H,
      COMPACT_SMALL_SAFE_X, COMPACT_FULL_SAFE_Y, COMPACT_SMALL_SAFE_W, COMPACT_FULL_SAFE_H,
      COMPACT_CLASSIC_SAFE_X, COMPACT_CLASSIC_SAFE_W }
};

/* one rect dict, iOS keys: {originXPixels, originYPixels, widthPixels, heightPixels}
 * (CarKit CROrigin/CRSizeFromAirPlayDictionary). */
static void *build_rect(int64_t x, int64_t y, int64_t w, int64_t h)
{
    void *d = cf_dictm(0, 0, dict_keycb, dict_valcb);
    if (!d) return 0;
    if (set_i64(d, "originXPixels", x) != 0 ||
        set_i64(d, "originYPixels", y) != 0 ||
        set_i64(d, "widthPixels",   w) != 0 ||
        set_i64(d, "heightPixels",  h) != 0) {
        if (cf_rel) cf_rel(d);
        return 0;
    }
    return d;
}

/* one viewArea: visible frame (top-level rect) + "safeArea" sub-rect
 * (CarKit CRViewArea initWithAirPlayDictionary:). */
static void *build_viewarea(int64_t x, int64_t y, int64_t w, int64_t h,
                            int64_t sx, int64_t sy, int64_t sw, int64_t sh)
{
    void *va = build_rect(x, y, w, h);
    if (!va) return 0;
    void *safe = build_rect(sx, sy, sw, sh);
    void *k = safe ? cf_str(0, "safeArea", CFENC_UTF8) : NULL;
    if (!safe || !k) {
        if (k && cf_rel) cf_rel(k);
        if (safe && cf_rel) cf_rel(safe);
        if (cf_rel) cf_rel(va);
        return 0;
    }
    cf_dictset(va, k, safe);
    if (cf_rel) cf_rel(k);
    if (cf_rel) cf_rel(safe);
    return va;
}

/* One initialVideoStreams entry.  CarKit CARStreamInfo::initWithDictionary reads origin
 * (CROriginFromAirPlayDictionary → originXPixels/originYPixels), uuid, zIndex.  CARDisplayInfo
 * REQUIRES initialVideoStreams to be a present, valid NSArray or it returns nil → the phone
 * rejects the display and teardown-loops the session (verified in the iOS 26.1 CarKit decompile). */
static void *build_stream(const char *uuid)
{
    void *d = cf_dictm(0, 0, dict_keycb, dict_valcb);
    if (!d) return 0;
    if (set_i64(d, "originXPixels", 0) != 0 ||
        set_i64(d, "originYPixels", 0) != 0 ||
        set_str(d, "uuid", uuid) != 0 ||
        set_i64(d, "zIndex", 0) != 0) {
        if (cf_rel) cf_rel(d);
        return 0;
    }
    return d;
}
static void *build_stream_array(const char *uuid)
{
    /* initialVideoStreams must be a NON-empty array: an empty one passes the parser but the session
     * has no video stream to run → the phone sets up streams then instantly tears down (Dur=0s).  A
     * present stream (origin + uuid + zIndex) keeps the session alive (observed: 23s + main decoder
     * start with a stream, vs 0s with empty). */
    void *arr = cf_arrm(0, 1, arr_cb);
    if (!arr) return 0;
    void *s = build_stream(uuid);
    if (!s) { if (cf_rel) cf_rel(arr); return 0; }
    cf_arrapp(arr, s);
    if (cf_rel) cf_rel(s);
    return arr;
}

/* Same as build_stream/_array but keys "uuid" to an existing CFString (borrowed,
 * CFDictionarySetValue retains it) instead of a C literal — used for the MAIN
 * display, whose stream uuid MUST equal the real ScreenCopyMain display uuid. */
static void *build_stream_array_cf(void *uuidCF)
{
    void *d;
    void *k;
    void *arr = cf_arrm(0, 1, arr_cb);
    if (!arr || !uuidCF) goto fail;
    d = cf_dictm(0, 0, dict_keycb, dict_valcb);
    if (!d) goto fail;
    if (set_i64(d, "originXPixels", 0) != 0 ||
        set_i64(d, "originYPixels", 0) != 0) {
        if (cf_rel) cf_rel(d);
        goto fail;
    }
    k = cf_str(0, "uuid", CFENC_UTF8);
    if (!k) { if (cf_rel) cf_rel(d); goto fail; }
    cf_dictset(d, k, uuidCF);
    if (cf_rel) cf_rel(k);
    if (set_i64(d, "zIndex", 0) != 0) {
        if (cf_rel) cf_rel(d);
        goto fail;
    }
    cf_arrapp(arr, d);
    if (cf_rel) cf_rel(d);
    return arr;

fail:
    if (arr && cf_rel) cf_rel(arr);
    return 0;
}

#define CLUSTER_DISPLAY_UUID "C1057E12-A0D1-4E20-B0C0-1057E12A0D10"

static int alt_cluster_max_fps(void)
{
    if (cp_dio_owner_is_wireless()) {
        const char *v = getenv("ALTSCREEN_WIRELESS_MAX_FPS");
        if (v && *v) {
            char *end = NULL;
            long n = strtol(v, &end, 10);
            if (end && *end == '\0' && n >= 5 && n <= 60) return (int)n;
        }
        /* Post-Wave-1 wireless 2.4 GHz uap0 (WMM VI A-MPDU + BA 32/32, non-RED PF)
         * measures 20-32 Mbps usable capacity: 30 FPS matches the 30 Hz cluster
         * output cadence 1:1 without 4:5 pulldown judder (override via ALTSCREEN_WIRELESS_MAX_FPS). */
        return 30;
    }
    return 30;
}

static int alt_map_view_get(void);
static int alt_scale_get(void);

static const alt_cluster_geom_t *alt_geom_for_scale(int s)
{
    if (s < ALT_SCALE_STANDARD || s > ALT_SCALE_COMPACT)
        s = ALT_SCALE_STANDARD;
    return &g_alt_geoms[s];
}

static void *build_cluster_dict_cfg(int night, int zone_mode, int map_view, int scale)
{
    const alt_cluster_geom_t *g = alt_geom_for_scale(scale);
    int properties_ok = 0;
    int view_areas_ok = 0;
    int initial_stream_ok = 0;
    int adjacent_ok = 0;
    int initial_area = (zone_mode == 1) ? 1 : ((zone_mode == 2) ? 2 : 0);
    void *d = cf_dictm(0, 0, dict_keycb, dict_valcb);
    if (!d) return 0;
    if (set_str(d, "name", "Instrument Cluster") != 0 ||
        set_i64(d, "type", 111) != 0 ||
        /* Both wired and wireless default to 30 FPS to match the 30 Hz VC encoder
         * (wireless remains overridable via ALTSCREEN_WIRELESS_MAX_FPS). */
        set_i64(d, "maxFPS", alt_cluster_max_fps()) != 0 ||
        set_i64(d, "widthPixels", g->w) != 0 ||
        set_i64(d, "heightPixels", g->h) != 0 ||
        set_i64(d, "widthPhysical", CLUSTER_PHYS_W) != 0 ||
        set_i64(d, "heightPhysical", CLUSTER_PHYS_H) != 0)
        goto fail;
    /* CarKit's CARDisplayInfo parser reads the display identifier as "uid" (verified in the
     * iOS 26.1 CarKit decompile — initWithPhysicalScreenDictionary reads objectForKey:@"uid";
     * a missing uid → CARDisplayInfo init returns nil → the whole displays array is rejected →
     * the phone teardown-loops the session).  We previously sent "uuid" → that was the reject. */
    if (set_str(d, "uid", CLUSTER_DISPLAY_UUID) != 0)
        goto fail;  /* CarKit displayPanels reads "uid" */
    /* AirPlaySender's raw "displays" path reads "uuid" and picks stream 110 vs 111 by whether a
     * display's uuid DIFFERS from display-0's uuid (VERIFIED in iOS 26.6 AirPlaySender: 110/111 is a
     * UUID compare, NOT the type:111 field).  The dict is injected under BOTH "displays" (uuid consumer)
     * and "displayPanels" (uid consumer), so carry BOTH ids.  Cluster uuid MUST differ from main's. */
    if (set_str(d, "uuid", CLUSTER_DISPLAY_UUID) != 0)
        goto fail;
    /* properties = ["Instrument Cluster", "showsInstruments"] (Complementary, default)
     * or ["Instrument Cluster"] (Synchronized, #148):
     *  - "Instrument Cluster" → CarKit supportsInstrumentClusterContent (+0xB).  NOTE
     *    (verified 26.6): this is NOT the stream-111 gate and NOT hasGaugeClusterScreen
     *    (that predicate = supportsDDPContent).  The 111 gate is the negotiated
     *    enabledFeatures altScreen flag + raw displays count>=2 + UUID≠display0.  Kept
     *    because CarKit's physical-panel model still parses it.
     *  - "showsInstruments"   → CarKit showsInstruments (+0xD), which
     *    initWithPhysicalScreenDictionary defaults to NO (unlike MHI3's legacy
     *    logical-screen displays[] path, where secondary displays default to YES).
     *    DashBoard sets CRSUIInstrumentClusterSceneSettings.displayLocation =
     *    showsInstruments ^ 1 (0 = Instrument Cluster, 1 = Center Console), and Maps'
     *    CarHybridInstrumentClusterNavigationModeController only binds the cluster scene
     *    to the complementary instrumentClusterCameraStyle (3D tracking vs 2D overview)
     *    when displayLocation is 0 or 3; omitting it (displayLocation == 1) mirrors the
     *    center-console camera style on both screens (#78, #148). */
    {
        const char *props[3];
        int nprops = 0;
        props[nprops++] = "Instrument Cluster";
        if (map_view == 0)
            props[nprops++] = "showsInstruments";
        props[nprops] = NULL;
        void *k   = cf_str(0, "properties", CFENC_UTF8);
        void *arr = cf_arrm(0, nprops, arr_cb);
        if (k && arr) {
            int i;
            properties_ok = 1;
            for (i = 0; props[i]; ++i) {
                if (cf_arrappc) {
                    if (cf_arrappc(arr, props[i], SIZE_MAX) != 0) {
                        properties_ok = 0;
                        break;
                    }
                } else {
                    void *s = cf_str(0, props[i], CFENC_UTF8);
                    if (!s) {
                        properties_ok = 0;
                        break;
                    }
                    cf_arrapp(arr, s);
                    if (cf_rel) cf_rel(s);
                }
            }
            if (properties_ok) cf_dictset(d, k, arr);
        }
        if (arr && cf_rel) cf_rel(arr);
        if (k && cf_rel) cf_rel(k);
    }
    if (!properties_ok) goto fail;
    /* [0] fullscreen, [1] sportscreen (compact left), [2] classicscreen
     * (same compact size, centered). The encoded and visible frame stays 1440x542;
     * the entries carry different nested safe frames.  Match MHI3
     * AirPlayScreenDictSetViewAreas by declaring the initial current/adjacent
     * state alongside the array; these are display-level keys, not fields of
     * the individual view-area dictionaries. */
    {
        void *k   = cf_str(0, "viewAreas", CFENC_UTF8);
        void *arr = cf_arrm(0, 3, arr_cb);
        if (arr) {
            void *full = build_viewarea(0, 0, g->w, g->h,
                                        g->full_x, g->full_y,
                                        g->full_w, g->full_h);
            void *split = build_viewarea(0, 0, g->w, g->h,
                                         g->small_x, g->small_y,
                                         g->small_w, g->small_h);
            void *classic = build_viewarea(0, 0, g->w, g->h,
                                           g->classic_x, g->small_y,
                                           g->classic_w, g->small_h);
            if (full && split && classic && k) {
                cf_arrapp(arr, full);
                cf_arrapp(arr, split);
                cf_arrapp(arr, classic);
                cf_dictset(d, k, arr);
                view_areas_ok = 1;
                LOG_INFO(LOG_MODULE,
                         "declared viewAreas (scale=%d): visible=(0,0 %dx%d); fullscreen=(%d,%d %dx%d); sportscreen=(%d,%d %dx%d); classicscreen=(%d,%d %dx%d)",
                         (int)(g - g_alt_geoms), g->w, g->h,
                         g->full_x, g->full_y, g->full_w, g->full_h,
                         g->small_x, g->small_y, g->small_w, g->small_h,
                         g->classic_x, g->small_y, g->classic_w, g->small_h);
            }
            if (full && cf_rel) cf_rel(full);
            if (split && cf_rel) cf_rel(split);
            if (classic && cf_rel) cf_rel(classic);
            if (cf_rel) cf_rel(arr);
        }
        if (k && cf_rel) cf_rel(k);
    }
    if (!view_areas_ok || set_i64(d, "initialViewArea", initial_area) != 0) goto fail;
    {
        void *k = cf_str(0, "adjacentViewAreas", CFENC_UTF8);
        void *a = cf_arrm(0, initial_area == 0 ? 0 : 1, arr_cb);
        if (k && a && (initial_area == 0 || (cf_arrappi64 && cf_arrappi64(a, 0) == 0))) {
            cf_dictset(d, k, a);
            adjacent_ok = 1;
        }
        if (a && cf_rel) cf_rel(a);
        if (k && cf_rel) cf_rel(k);
    }
    if (!adjacent_ok) goto fail;
    if (set_str(d, "initialURL", alt_cluster_initial_url(zone_mode)) != 0) goto fail;
    /* Extra fields a real HU (MHI3 libairplay 450) sends in each display dict — our subset was
     * incomplete, which the phone accepts to ADD the car but rejects at SESSION start (0s teardown).
     *
     * Do NOT advertise a cluster primaryInputDevice here. The MHI3 alt-screen
     * dictionary helper omits both features and primaryInputDevice, and the live
     * virtual-knob experiment proved its HID reports control the main CarPlay UI,
     * not the instrument-cluster scene. Cluster map zoom is the UUID-addressed
     * changeMapZoomLevel session command below. */
    if (set_bool(d, "cornerMasks", 0) != 0 ||
        set_bool(d, "nightMode",   night ? 1 : 0) != 0 ||
        set_bool(d, "limitedUI",   0) != 0)
        goto fail;
    {   /* limitedUIElements = [] */
        void *k = cf_str(0, "limitedUIElements", CFENC_UTF8);
        void *a = cf_arrm(0, 0, arr_cb);
        if (k && a) cf_dictset(d, k, a);
        if (a && cf_rel) cf_rel(a);
        if (k && cf_rel) cf_rel(k);
    }
    /* REQUIRED by CarKit (else display rejected → teardown loop) */
    {
        void *k   = cf_str(0, "initialVideoStreams", CFENC_UTF8);
        void *arr = build_stream_array(CLUSTER_DISPLAY_UUID);
        if (k && arr) {
            cf_dictset(d, k, arr);
            initial_stream_ok = 1;
        }
        if (arr && cf_rel) cf_rel(arr);
        if (k && cf_rel) cf_rel(k);
    }
    if (!initial_stream_ok) goto fail;
    return d;

fail:
    LOG_ERROR(LOG_MODULE,
              "cluster display build incomplete — refusing altScreen advert");
    if (cf_rel) cf_rel(d);
    return 0;
}

/* stock CopyDisplaysInfo emits the OLD 210 schema (identifier key "uuid", NO initialVideoStreams);
 * iOS-26.1 CarKit needs "uid" + a present "initialVideoStreams" array or it rejects the display →
 * the phone teardown-loops the session.  Patch the stock main dict into the modern schema. */
static int main_disp_modernize(void *mainDisp, int night)
{
    if (!mainDisp) return -1;
    /* The stock dict already carries the REAL main display uuid (from
     * ScreenCopyMain via CopyDisplaysInfo — the SAME value
     * AirPlayReceiverSessionScreen_CopyDisplayUUID returns when the stock main
     * decoder matches the incoming 110 video stream).  iOS-26.1 CarKit routes
     * main video by the modern "uid"/"initialVideoStreams" uuid, so those MUST
     * equal the real main uuid; a fabricated uid (the old A0000000… constant)
     * routed main video to a stream the stock decoder never owned -> MAIN 110
     * BLACK.  Mirror how the cluster keeps uuid==uid==stream-uuid self-consistent
     * (RE-confirmed: iOS AirPlaySender fetch-once /info + MHI3 never fabricates). */
    void *realUuid = 0;
    {
        void *kuuid = cf_str(0, "uuid", CFENC_UTF8);
        if (kuuid && cf_getval) realUuid = cf_getval(mainDisp, kuuid);  /* borrowed */
        if (kuuid && cf_rel) cf_rel(kuuid);
    }
    if (realUuid) {
        void *kuid = cf_str(0, "uid", CFENC_UTF8);          /* uid = real main uuid */
        if (!kuid) {
            LOG_ERROR(LOG_MODULE,
                      "main display: uid key allocation failed — refusing partial advert");
            return -1;
        }
        cf_dictset(mainDisp, kuid, realUuid);
        if (cf_rel) cf_rel(kuid);
        LOG_INFO(LOG_MODULE, "main display: uid+stream = real ScreenCopyMain uuid (no fabrication)");
    } else {
        /* Never fabricate the main identity. Raw uuid, physical uid and
         * initialVideoStreams uuid must all name the stock type-110 screen. */
        LOG_ERROR(LOG_MODULE,
                  "main display: stock uuid missing — refusing altScreen advert");
        return -1;
    }
    /* What does stock actually claim for the main panel?  The whole density argument behind
     * CLUSTER_PHYS_W/H assumes stock reports a real physical size here; nothing in the firmware
     * configs states one (gal.json leaves physicalDisplayWidth at 0, "use the values provided by
     * the HMI"), so measure it instead of assuming.  If the physical pair comes back 0 the phone
     * has no density for display 0, and the cluster's numbers cannot be inconsistent with it -
     * which would make CLUSTER_PHYS_W/H merely truthful rather than the mechanism.
     * Needs `touch /mnt/app/carplay_verbose`: production runs at WARN. */
    if (cf_geti64) {
        static int logged;
        if (!logged) {
            logged = 1;
            int64_t v[4] = { 0, 0, 0, 0 };
            static const char *keys[4] =
                { "widthPixels", "heightPixels", "widthPhysical", "heightPhysical" };
            for (unsigned i = 0; i < 4; i++) {
                void *k = cf_str(0, keys[i], CFENC_UTF8);
                if (k) {
                    v[i] = cf_geti64(mainDisp, k, NULL);
                    if (cf_rel) cf_rel(k);
                }
            }
            LOG_INFO(LOG_MODULE,
                     "stock main panel: %lldx%lld px, physical %lldx%lld mm (0 = absent or zero)",
                     (long long)v[0], (long long)v[1], (long long)v[2], (long long)v[3]);
        }
    }
    /* Native MMI touchpad.  Stock dio registers the HID trackpad ("Eso_TrackPad") but builds
     * "features" from the knob and touchscreen flags only, never bit 0x10, and sends no
     * primaryInputDevice.  iOS then picks CarPlay knob focus mode, which has no swipe
     * recognizer: a pad touch only highlights the focused item.  Trackpad focus mode
     * (_UIFocusBehavior_CarPlayTouchpad) needs features & 0x10 and primaryInputDevice 2
     * (CarKit CARScreenInfo: 1 touch, 2 trackpad, 3/4 knob; 0 = pick touch > knob > trackpad).
     * See docs/reference/ARCHITECTURE.md, "MMI touchpad".
     * DISABLED 2026-10-13: in trackpad mode Apple Music on iOS 27.2 beta aborts on any pad
     * input (UIKit NSAssert "pan-gesture-based focus movement without a touchpad"; every
     * other app is fine).  The pad goes through the Java DPAD bridge (TouchpadController)
     * in knob focus mode again.  Flip to #if 1 once iOS is fixed. */
#if 0
    {
        int64_t features = 0;
        void *k = cf_str(0, "features", CFENC_UTF8);
        if (k && cf_geti64) features = cf_geti64(mainDisp, k, NULL);
        if (k && cf_rel) cf_rel(k);
        set_i64(mainDisp, "features", features | 0x10);
        LOG_INFO(LOG_MODULE, "main display: features 0x%llx -> 0x%llx",
                 (unsigned long long)features, (unsigned long long)(features | 0x10));
    }
    /* complete the main dict like a real HU (MHI3 set) — see build_cluster_dict note.
     * MHI2Q has no touchscreen hardware, so the pad is always the primary input. */
    set_i64(mainDisp, "primaryInputDevice", 2);
#else
    /* complete the main dict like a real HU (MHI3 set) — see build_cluster_dict note.
     * 0 = iOS picks (touch > knob > trackpad): knob focus mode, stock features. */
    set_i64(mainDisp, "primaryInputDevice", 0);
#endif
    if (set_bool(mainDisp, "cornerMasks", 0) != 0 ||
        set_bool(mainDisp, "nightMode",   night ? 1 : 0) != 0 ||
        set_bool(mainDisp, "limitedUI",   0) != 0) {
        LOG_ERROR(LOG_MODULE,
                  "main display: boolean flag build failed — refusing altScreen advert");
        return -1;
    }
    {
        void *k = cf_str(0, "limitedUIElements", CFENC_UTF8);
        void *a = cf_arrm(0, 0, arr_cb);
        if (k && a) cf_dictset(mainDisp, k, a);
        if (a && cf_rel) cf_rel(a);
        if (k && cf_rel) cf_rel(k);
    }
    void *kivs = cf_str(0, "initialVideoStreams", CFENC_UTF8);
    void *ivs  = build_stream_array_cf(realUuid);
    if (kivs && ivs) cf_dictset(mainDisp, kivs, ivs);
    if (ivs && cf_rel) cf_rel(ivs);
    if (kivs && cf_rel) cf_rel(kivs);
    if (!kivs || !ivs) {
        LOG_ERROR(LOG_MODULE,
                  "main display: initialVideoStreams build failed — refusing altScreen advert");
        return -1;
    }
    return 0;
}

static void *build_displays(int night, int zone_mode, int map_view, int scale)
{
    int32_t err = 0;
    void *mainDisp = fn_copydisp(0, &err);      /* arg ignored; builds via ScreenCopyMain */
    if (!mainDisp) {
        /* Without the stock main (display-0) the array degrades to just [cluster];
         * iOS's 110-vs-111 UUID compare and CarKit's display-0 assumptions then
         * reject the whole displays set and teardown-loop the session.  This can
         * happen on an early /info before graphics is up, so publish NEITHER key
         * this request (caller skips injection); a later /info retries. */
        LOG_ERROR(LOG_MODULE, "build_displays: stock main unavailable err=%d%s — skipping displays this /info",
                  (int)err, ap_status(err));
        return 0;
    }
    if (main_disp_modernize(mainDisp, night) != 0) {
        if (cf_rel) cf_rel(mainDisp);
        return 0;
    }
    void *cluster  = build_cluster_dict_cfg(night, zone_mode, map_view, scale);
    if (!cluster) {
        if (cf_rel) cf_rel(mainDisp);
        return 0;
    }
    void *arr = cf_arrm(0, 2, arr_cb);
    if (!arr) {
        if (cf_rel) cf_rel(mainDisp);
        if (cluster && cf_rel)  cf_rel(cluster);
        return 0;
    }
    cf_arrapp(arr, mainDisp); if (cf_rel) cf_rel(mainDisp);
    if (cluster)  { cf_arrapp(arr, cluster);  if (cf_rel) cf_rel(cluster);  }
    return arr;
}

static void advert_clear_locked(void)
{
    if (g_advert_displays && cf_rel) cf_rel(g_advert_displays);
    if (g_advert_features && cf_rel) cf_rel(g_advert_features);
    if (g_advert_suggest_urls && cf_rel) cf_rel(g_advert_suggest_urls);
    g_advert_displays = NULL;
    g_advert_features = NULL;
    g_advert_suggest_urls = NULL;
    g_advert_session = NULL;
    g_advert_ready = 0;
    g_advert_published = 0;
    g_advert_zone_mode = 0;
    g_advert_map_view = 0;
    g_advert_scale = 0;
}

static void advert_clear_for_session(void *session)
{
    pthread_mutex_lock(&advert_lock);
    if (!session || g_advert_session == session) advert_clear_locked();
    /* a later session reusing this address seeds from its own /info again */
    if (!session || g_alt_night_dio_session == session) g_alt_night_dio_session = NULL;
    pthread_mutex_unlock(&advert_lock);
}

/* ── the injector: interpose the stock /info builder ───────────────────────────
 *
 * WHY here and not AirPlayReceiverServerSetProperty(config): stock 210 libairplay
 * has NO `extendedFeatures` support at all (0 occurrences of the string in the
 * binary) — its AirPlayCopyServerInfo never reads config[extendedFeatures], so
 * storing the key in config is a no-op on stock (that path only works on the
 * 280/from-source lib).  Instead we interpose AirPlayCopyServerInfo itself and
 * add the key directly to the /info dict it returns, right before dio serializes
 * it into the HTTP /info response the phone reads.
 *
 * Signature (280 ref, Server.c): CFMutableDictionaryRef AirPlayCopyServerInfo(
 *   AirPlayReceiverSessionRef session, CFArrayRef qualifier, uint8_t *macAddr,
 *   OSStatus *outErr ).  The returned dict is mutable (CFDictionaryCreateMutable),
 *   so CFDictionarySetValue on it is safe.  The framework owns the interposition
 *   itself (framework/airplay_seams.c) and calls alt_on_server_info below. */
static int alt_resolve(void);

/* env gate by VALUE, not mere presence — `export FOO=0` must DISABLE, not enable
 * (a bare getenv()!=NULL is true even for "0"/"false", which silently kept altScreen
 * on when the launch wrapper set FOO=0 to turn it off). */
static int env_on(const char *name)
{
    const char *v = getenv(name);
    if (!v || !v[0]) return 0;
    if (v[0] == '0' && !v[1]) return 0;
    if (!strcmp(v, "false") || !strcmp(v, "no") || !strcmp(v, "off")) return 0;
    return 1;
}

/* Build and retain the exact display tree which the later /info will publish.
 * CopyDisplaysInfo ignores its session argument and asks stock ScreenCopyMain,
 * so this is the earliest safe point to prove that the negotiated contract can
 * actually be fulfilled. */
/* Explicit QNX laboratory mode: capture the native stream without pretending
 * that the absent hardware renderer presented it. Production has no such mode. */
static int alt_qemu_capture_only(void)
{
#ifdef CARPLAY_WIRELESS_ALT_QEMU
    const char *value = getenv("CP_QEMU_CAPTURE_ONLY");
    return value && !strcmp(value,"1");
#else
    return 0;
#endif
}

static int g_forward_available = 1; /* module init clears this on worker failure */
static int alt_wireless_blocked(void)
{
    if (!cp_dio_owner_is_wireless()) return 0;
#ifdef CARPLAY_WIRELESS_ALT
    return !cp_media_alt_available();
#else
    return 1;
#endif
}
#ifdef CARPLAY_WIRELESS_ALT_QEMU
static pthread_once_t cluster_capture_once = PTHREAD_ONCE_INIT;
static void (*cluster_capture)(const void *, uint32_t);
static void cluster_capture_resolve(void)
{ HOOK_LOAD_SYM(cluster_capture, RTLD_DEFAULT, "probe_alt_video"); }
static void cluster_capture_native(const void *data, uint32_t length)
{
    pthread_once(&cluster_capture_once,cluster_capture_resolve);
    if (cluster_capture) cluster_capture(data,length);
}
#endif

enum {
    ALT_URL_MODE_MAP_WHEN_RGI = 0,
    ALT_URL_MODE_CARDS_ALWAYS = 1
};

enum {
    ALT_LAYOUT_LEFT   = 0,
    ALT_LAYOUT_CENTER = 1,
    ALT_LAYOUT_RIGHT  = 2
};

enum {
    ALT_MAP_VIEW_COMPLEMENTARY = 0,
    ALT_MAP_VIEW_SYNCHRONIZED  = 1
};

static volatile int g_alt_user_enable = 1;
static volatile int g_alt_url_mode = ALT_URL_MODE_MAP_WHEN_RGI;
static volatile int g_alt_layout = ALT_LAYOUT_RIGHT;
static volatile int g_alt_map_view = ALT_MAP_VIEW_COMPLEMENTARY;
static volatile int g_alt_scale = ALT_SCALE_STANDARD;

static pthread_mutex_t g_alt_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_alt_cfg_cond = PTHREAD_COND_INITIALIZER;
static int g_alt_cfg_received = 0;
static int g_alt_cfg_timed_out = 0;

static int alt_user_enable_get(void) { return __atomic_load_n(&g_alt_user_enable, __ATOMIC_ACQUIRE); }
static void alt_user_enable_set(int v) { __atomic_store_n(&g_alt_user_enable, v ? 1 : 0, __ATOMIC_RELEASE); }
static int alt_url_mode_get(void) { return __atomic_load_n(&g_alt_url_mode, __ATOMIC_ACQUIRE); }
static void alt_url_mode_set(int v)
{
    int nv = v ? 1 : 0;
    if (__atomic_exchange_n(&g_alt_url_mode, nv, __ATOMIC_ACQ_REL) != nv)
        (void)alt_ui_intent_bump();
}
static int alt_layout_get(void) { return __atomic_load_n(&g_alt_layout, __ATOMIC_ACQUIRE); }
static void alt_layout_set(int v)
{
    if (v < ALT_LAYOUT_LEFT || v > ALT_LAYOUT_RIGHT) v = ALT_LAYOUT_RIGHT;
    if (__atomic_exchange_n(&g_alt_layout, v, __ATOMIC_ACQ_REL) != v)
        (void)alt_ui_intent_bump();
}
static int alt_map_view_get(void) { return __atomic_load_n(&g_alt_map_view, __ATOMIC_ACQUIRE); }
static void alt_map_view_set(int v)
{
    __atomic_store_n(&g_alt_map_view,
                     v == ALT_MAP_VIEW_SYNCHRONIZED ? ALT_MAP_VIEW_SYNCHRONIZED : ALT_MAP_VIEW_COMPLEMENTARY,
                     __ATOMIC_RELEASE);
}
static int alt_scale_get(void) { return __atomic_load_n(&g_alt_scale, __ATOMIC_ACQUIRE); }
static void alt_scale_set(int v)
{
    if (v < ALT_SCALE_STANDARD || v > ALT_SCALE_COMPACT)
        v = ALT_SCALE_STANDARD;
    __atomic_store_n(&g_alt_scale, v, __ATOMIC_RELEASE);
}

/* Wait briefly (<=300 ms, at most once per process) for Java's connect-time
 * sticky CMD_ALT_CFG replay over CarplayBus before /info or SETUP response. */
static void alt_settings_wait(void)
{
    if (__atomic_load_n(&g_alt_cfg_received, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&g_alt_cfg_lock);
    if (!g_alt_cfg_received && !g_alt_cfg_timed_out) {
        struct timespec ts;
        if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
            ts.tv_nsec += 300000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            while (!g_alt_cfg_received) {
                int rc = pthread_cond_timedwait(&g_alt_cfg_cond, &g_alt_cfg_lock, &ts);
                if (rc == ETIMEDOUT) {
                    g_alt_cfg_timed_out = 1;
                    break;
                }
                if (rc != 0 && rc != EINTR) break;
            }
        }
    }
    pthread_mutex_unlock(&g_alt_cfg_lock);
}

static int advert_preflight(void *session, uint32_t sequence)
{
    if (!g_forward_available) return 0;
    alt_settings_wait();
    if (!alt_user_enable_get()) return 0;
    void *displays = NULL;
    void *features = NULL;
    void *suggest_urls = NULL;
    int night_mode = alt_night_mode_get();
    int zone_mode = alt_zone_mode_get();
    int map_view = alt_map_view_get();
    int scale = alt_scale_get();
    if (alt_wireless_blocked() || !session ||
        !env_on("ALTSCREEN_ADVERT_DISPLAYS") || disp_ok != 1)
        goto fail;
    displays = build_displays(night_mode, zone_mode, map_view, scale);
    if (!displays) goto fail;
    features = build_extfeatures();
    if (!features) goto fail;
    suggest_urls = build_suggest_urls();
    if (!suggest_urls) goto fail;

    pthread_mutex_lock(&advert_lock);
    /* A slow control SETUP from the superseded RTSP session must never replace
     * the retained /info tree prepared by a newer SETUP. The sequence is
     * assigned at interpose entry, before stock work can reorder completions. */
    if ((int32_t)(sequence - g_advert_sequence) <= 0) {
        uint32_t ownerSequence = g_advert_sequence;
        pthread_mutex_unlock(&advert_lock);
        if (cf_rel) cf_rel(displays);
        if (cf_rel) cf_rel(features);
        if (cf_rel) cf_rel(suggest_urls);
        LOG_INFO(LOG_MODULE,
                 "altScreen advert preflight ignored stale session=%p seq=%u owner=%u",
                 session, (unsigned)sequence, (unsigned)ownerSequence);
        return 0;
    }
    advert_clear_locked();
    g_advert_sequence = sequence;
    g_advert_session = session;
    g_advert_displays = displays;
    g_advert_features = features;
    g_advert_suggest_urls = suggest_urls;
    g_advert_ready = 1;
    g_advert_published = 0;
    g_advert_zone_mode = zone_mode;
    g_advert_map_view = map_view;
    g_advert_scale = scale;
    pthread_mutex_unlock(&advert_lock);
    LOG_INFO(LOG_MODULE,
             "altScreen advert preflight OK session=%p (real main uuid + 2 displays)",
             session);
    return 1;

fail:
    if (displays && cf_rel) cf_rel(displays);
    if (features && cf_rel) cf_rel(features);
    if (suggest_urls && cf_rel) cf_rel(suggest_urls);
    pthread_mutex_lock(&advert_lock);
    /* A newer failed preflight also retires an older cached contract. Otherwise
     * an even older SETUP which completes late could reclaim the advert owner. */
    if ((int32_t)(sequence - g_advert_sequence) > 0) {
        advert_clear_locked();
        g_advert_sequence = sequence;
    } else if (sequence == g_advert_sequence && g_advert_session == session) {
        advert_clear_locked();
    }
    pthread_mutex_unlock(&advert_lock);
    LOG_WARN(LOG_MODULE,
             "altScreen advert preflight FAILED session=%p disp_ok=%d gate=%d — feature not enabled",
             session, disp_ok, env_on("ALTSCREEN_ADVERT_DISPLAYS"));
    return 0;
}

static int alt_night_mode_snapshot(uint64_t *seq_out)
{
    int night;
    pthread_mutex_lock(&advert_lock);
    night = g_alt_night_mode ? 1 : 0;
    if (seq_out) *seq_out = g_alt_night_seq;
    pthread_mutex_unlock(&advert_lock);
    return night;
}

static int alt_night_mode_get(void)
{
    return alt_night_mode_snapshot(NULL);
}

static int advert_published_state(void *session, int *zone_out)
{
    int ok = 0;
    pthread_mutex_lock(&advert_lock);
    if (g_advert_published && (!session || g_advert_session == session)) {
        if (zone_out) *zone_out = g_advert_zone_mode;
        ok = 1;
    }
    pthread_mutex_unlock(&advert_lock);
    return ok;
}

static int advert_ready_for_session(void *session)
{
    int ready;
    pthread_mutex_lock(&advert_lock);
    ready = g_advert_ready && g_advert_session == session &&
            g_advert_displays != NULL && g_advert_features != NULL &&
            g_advert_suggest_urls != NULL;
    pthread_mutex_unlock(&advert_lock);
    return ready;
}

/* /info seam (module def's on_server_info).  The framework owns
 * AirPlayCopyServerInfo and hands us the mutable dictionary stock just built.
 *
 * Advertise only when every primitive required by the self-contained 111
 * receiver resolves.  A partial advert would make iOS demand a contract the
 * stock receiver cannot satisfy and can restart the whole CarPlay session. */
static void alt_on_server_info(void *session, void *info)
{
    /* Production stream111 uses legacy AES and stays blocked for paired
     * media. Only the explicit QEMU build adds an authenticated alternative. */
    if (alt_wireless_blocked()) return;
    if (!alt_user_enable_get()) return;
    if (cf_init() == 1 && env_on("ALTSCREEN_HANDLE_ALT") &&
        alt_resolve() == 1 && advert_ready_for_session(session)) {
        /* Hold the retained contract stable until BOTH extendedFeatures and
         * display arrays have been inserted. Teardown may otherwise clear the
         * cache between the optimistic ready check and the second half of
         * /info, producing the exact partial advert this preflight prevents. */
        pthread_mutex_lock(&advert_lock);
        if (!g_advert_ready || g_advert_session != session ||
            !g_advert_displays || !g_advert_features || !g_advert_suggest_urls) {
            pthread_mutex_unlock(&advert_lock);
            return;
        }
        /* If CMD_ALT_CFG updated map_view or scale between advert_preflight()
         * and first publication (e.g. after alt_settings_wait() timed out),
         * rebuild displays unlocked so /info reflects the latest setting. */
        {
            int rebuild_try;
            for (rebuild_try = 0; rebuild_try < 2; ++rebuild_try) {
                int want_mv, want_sc, want_night, want_zone;
                uint32_t want_seq;
                void *rebuilt;
                if (g_advert_published || disp_ok != 1) break;
                want_mv = alt_map_view_get();
                want_sc = alt_scale_get();
                if (g_advert_map_view == want_mv && g_advert_scale == want_sc) break;
                want_night = g_alt_night_mode ? 1 : 0;
                want_zone = g_advert_zone_mode;
                want_seq = g_advert_sequence;
                pthread_mutex_unlock(&advert_lock);
                rebuilt = build_displays(want_night, want_zone, want_mv, want_sc);
                pthread_mutex_lock(&advert_lock);
                if (!rebuilt) break;
                if (g_advert_ready && !g_advert_published &&
                    g_advert_session == session && g_advert_sequence == want_seq) {
                    if (g_advert_displays && cf_rel) cf_rel(g_advert_displays);
                    g_advert_displays = rebuilt;
                    g_advert_map_view = want_mv;
                    g_advert_scale = want_sc;
                } else {
                    if (cf_rel) cf_rel(rebuilt);
                    break;
                }
            }
            if (!g_advert_ready || g_advert_session != session ||
                !g_advert_displays || !g_advert_features || !g_advert_suggest_urls) {
                pthread_mutex_unlock(&advert_lock);
                return;
            }
        }
        /* MU1316 dio's serverCopyPropertyCallback returns its startInNightMode
         * byte for the stock top-level /info key "nightMode" (dio 0x160484-
         * 0x1604C4).  This is the one hook-only seam that also covers a phone
         * connected while the HU is already in night mode: read it before
         * replacing displays, cache it for first-IDR replay, and advertise the
         * same value in both main and cluster panel dictionaries. */
        int32_t nightErr = 0;
        int infoNight = 0;
        void *nightKey = NULL;
        if (g_alt_night_dio_session == session) {
            infoNight = g_alt_night_mode ? 1 : 0;
            if (set_bool(info, "nightMode", infoNight) == 0)
                LOG_INFO(LOG_MODULE,
                         "cluster nightMode=%d kept from dio (stock /info value is stale)", infoNight);
            else
                LOG_WARN(LOG_MODULE,
                         "cluster nightMode=%d kept from dio, but updating top-level /info failed", infoNight);
        } else if ((nightKey = cf_str(0, "nightMode", CFENC_UTF8)) != NULL) {
            int64_t value = cf_geti64(info, nightKey, &nightErr);
            if (!nightErr) {
                infoNight = value ? 1 : 0;
                if (g_alt_night_mode != infoNight) {
                    g_alt_night_mode = infoNight;
                    ++g_alt_night_seq;
                }
                LOG_INFO(LOG_MODULE,
                         "seeded cluster nightMode=%d from stock /info", infoNight);
            } else {
                infoNight = g_alt_night_mode ? 1 : 0;
                LOG_WARN(LOG_MODULE,
                         "stock /info nightMode unavailable err=%d%s; retaining cached=%d",
                         (int)nightErr, ap_status(nightErr), infoNight);
            }
            if (cf_rel) cf_rel(nightKey);
        } else {
            infoNight = g_alt_night_mode ? 1 : 0;
        }

        /* Build all three keys before mutating the response, then commit the
         * complete feature+display shape together. */
        {
            /* iOS reads BOTH keys:
             *  - "displays"      → Activate.mm:822 = the display-COUNT gate (needs count vs altScreen-flag).
             *  - "displayPanels" → CARSessionConfiguration builds _displays (→ hasGaugeClusterScreen =
             *    _displays contains "Instrument Cluster") via initWithPhysicalScreenDictionary — which reads
             *    exactly our shape (uid/widthPixels/widthPhysical/properties/initialVideoStreams).
             * Providing only "displays" (LOGICAL-screen schema) leaves the cluster unrecognized → carkitd
             * never proposes "altScreen" → the 2-display count is rejected ("car won't add").
             *
             * Build the [main,cluster] array ONCE and publish it under both keys (cf_dictset retains, so a
             * single object under two keys is safe; the two arrays are byte-identical anyway).  This avoids
             * a second full CF-tree build AND a second stock ScreenCopyMain per /info (latency on the
             * negotiation path).  build_displays() returns NULL when the stock main (display-0) is
             * unavailable — publish NEITHER key then, rather than a display-0-less array that teardown-loops
             * the whole session. */
            void *dv;
            void *fv;
            void *uv;
            void *fk;
            void *dk;
            void *pk;
            void *uk;
            dv = (g_advert_ready && g_advert_session == session)
                ? g_advert_displays : NULL;
            fv = (g_advert_ready && g_advert_session == session)
                ? g_advert_features : NULL;
            uv = (g_advert_ready && g_advert_session == session)
                ? g_advert_suggest_urls : NULL;
            fk = (dv && fv && uv) ? cf_str(0, "extendedFeatures", CFENC_UTF8) : 0;
            dk = dv ? cf_str(0, "displays", CFENC_UTF8) : 0;
            pk = dv ? cf_str(0, "displayPanels", CFENC_UTF8) : 0;
            uk = uv ? cf_str(0, "altScreenSuggestUIURLs", CFENC_UTF8) : 0;
            if (dv && fv && uv && fk && dk && pk && uk) {
                /* Mutate the retained array only before its first publication;
                 * subsequent /info dictionaries may still retain it. Runtime
                 * night changes are carried by the generation-scoped command. */
                if (!g_advert_published) {
                    advert_apply_night_locked(infoNight);
                }
                cf_dictset(info, fk, fv);
                cf_dictset(info, dk, dv);
                cf_dictset(info, pk, dv);
                cf_dictset(info, uk, uv);
                g_advert_published = 1;
                LOG_INFO(LOG_MODULE,
                         "injected atomic extendedFeatures+displays+displayPanels+altScreenSuggestUIURLs contract into /info=%p",
                         info);
            } else {
                LOG_ERROR(LOG_MODULE,
                          "atomic /info contract skipped fv=%p dv=%p uv=%p fk=%p dk=%p pk=%p uk=%p",
                          fv, dv, uv, fk, dk, pk, uk);
            }
            if (fk && cf_rel) cf_rel(fk);
            if (dk && cf_rel) cf_rel(dk);
            if (pk && cf_rel) cf_rel(pk);
            if (uk && cf_rel) cf_rel(uk);
        }
        pthread_mutex_unlock(&advert_lock);
    }
}

/* ════════════════════════════════════════════════════════════════════════════
 * #2 handle_alt — accept + bring up the altScreen 111 stream.
 *
 * Self-contained receiver built from stock libairplay 210.81 public primitives:
 * the main session AES key + streamConnectionID derivation, ServerSocketOpen,
 * SocketAccept and AES-CTR.  It deliberately creates no stock ScreenStream or
 * AirPlayReceiverSessionScreen object, so stream 111 cannot collide with the
 * stock type-110 Screen/OMX pipeline.
 *
 * Gated by env ALTSCREEN_HANDLE_ALT (dark by default).  Fail-safe: if any stock
 * symbol is missing, handle_alt is skipped and /info advertise still works.
 * ════════════════════════════════════════════════════════════════════════════ */

/* stock session struct offsets (bytes, MU1316 210.81) */
#define OFF_SERVER          12    /* session+12  = server*                        */
#define OFF_FAMILY          85    /* session+85  = peerAddr sa_family (u8)         */
#define OFF_AESKEY          456   /* session+456 = aesSessionKey                  */
#define SVR_OFF_QOSDISABLED 452   /* server+452  = qosDisabled (u8)               */
#define ALT_STREAM_TYPE     111

/* Exported stock function pointers (resolved lazily via RTLD_DEFAULT).
 * The convenience AirPlayReceiverSessionForceKeyFrame export is intentionally
 * not used: stock 210 omits params.uuid, so iOS targets stream 110. */
/* stock AES-CTR exports (self-contained receiver decrypts opcode-0 bodies itself, no stock ScreenStream) */
typedef int      (*fn_aes_ctr_init_t)(void *ctx, const uint8_t *key, const uint8_t *iv);        /* AES_CTR_Init  */
typedef int      (*fn_aes_ctr_update_t)(void *ctx, const uint8_t *src, size_t len, uint8_t *dst); /* AES_CTR_Update */
typedef void     (*fn_aes_ctr_final_t)(void *ctx);                                              /* AES_CTR_Final */
typedef int      (*fn_sess_sendcmd_t)(void *, void *, void *, void *); /* AirPlayReceiverSessionSendCommand(session, cmdDict{type,params}, completion, ctx) */
typedef void     (*fn_derive_aes_t)(const uint8_t *, size_t, uint64_t, uint8_t *, uint8_t *);
typedef int      (*fn_srv_sockopen_t)(int, int, int, int, int *, int, int *);
typedef int      (*fn_sock_setqos_t)(int, int);
typedef int      (*fn_sock_accept_t)(int, int, int *, void *);
typedef int      (*fn_cfarr_count_t)(void *);
typedef void *   (*fn_cfarr_getidx_t)(void *, int);

static fn_aes_ctr_init_t    aes_ctr_init;
static fn_aes_ctr_update_t  aes_ctr_update;
static fn_aes_ctr_final_t   aes_ctr_final;
static fn_sess_sendcmd_t    sess_sendcmd;   /* session-level {type,params} command shipper (zone switch) */
/* Receiver-owned session commands carry `gen`: the transport generation of the receiver
 * issuing them. gen>0 is dropped unless it still equals g_alt_session_gen, so neither an
 * immediate command nor a delayed async completion from a superseded stream-111 receiver
 * can command the NEW session. Java/BAP callers resolve gen=0 to the current generation
 * before any command whose completion can trigger follow-up work. */
static void alt_kick_viewarea(uint32_t gen);
static void alt_kick_show_ui(uint32_t gen);
static int alt_zone_mode_get(void);
static int  alt_show_ui_for_mode(uint32_t gen, int mode, const char *reason);
static int  alt_request_cluster_idr(uint32_t gen, const char *reason);
static uint32_t alt_generation_for_session(void *session);
static void alt_command_revoke(uint32_t gen);
static void *alt_params_new(int wantUuid);
static void alt_cmd_done(int status, void *resp, void *ctx);
static int  alt_generation_is_current(uint32_t gen);
static fn_derive_aes_t      derive_aes;

/* Main AirPlay session belonging to the newest committed altScreen transport claim;
 * cleared on teardown. Read by CMD_ALT_ZONE to target AirPlayReceiverSessionSendCommand.
 * Single altScreen session assumed; all accesses that can race teardown use alt_lock. */
static void *volatile g_alt_session;
/* Transport generation that owns g_alt_session (set + cleared with it under alt_lock).
 * A receiver-owned command shipped with gen>0 is dropped unless gen==g_alt_session_gen. */
static uint32_t g_alt_session_gen;
static fn_srv_sockopen_t    srv_sockopen;
static fn_sock_setqos_t     sock_setqos;
static fn_sock_accept_t     sock_accept;
static fn_cfarr_count_t     cf_arrcount;
static fn_cfarr_getidx_t    cf_arridx;

/* advert_lock is held. Keep the retained display tree consistent with the
 * authoritative top-level nightMode from the same /info response. */
static void advert_apply_night_locked(int night)
{
    long i;
    if (!g_advert_displays || !cf_arrcount || !cf_arridx) return;
    for (i = 0; i < cf_arrcount(g_advert_displays); ++i) {
        void *display = cf_arridx(g_advert_displays, i);
        if (display && set_bool(display, "nightMode", night ? 1 : 0) != 0)
            LOG_WARN(LOG_MODULE, "failed to apply nightMode=%d to display[%ld]",
                     night ? 1 : 0, i);
    }
}

static int alt_enabled = -1;    /* env ALTSCREEN_HANDLE_ALT */
static int alt_syms_ok = -1;
static pthread_mutex_t alt_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t alt_cond = PTHREAD_COND_INITIALIZER;

/* All hook-originated AirPlay /command traffic is serialized off stock dio,
 * receiver and HTTP-completion threads.  SendCommand eventually enters
 * HTTPClientSendMessage and has no caller-visible timeout on stock 210; even
 * without alt_lock held, calling it from dio's SetNightMode boundary could
 * suppress the SI heartbeat.  Queue entries retain an immutable command and
 * the exact committed stream generation. */
#define ALT_CMD_SHUTDOWN_WAIT_MS 750
#define ALT_CMD_SUPERSEDED (-ECANCELED)
typedef alt_command_item_t alt_cmd_item_t;
static pthread_mutex_t g_alt_cmd_lock = PTHREAD_MUTEX_INITIALIZER;
static alt_monotonic_condition_t g_alt_cmd_clock = {.fallback = PTHREAD_COND_INITIALIZER,
                                                    .active = &g_alt_cmd_clock.fallback};
static pthread_t g_alt_cmd_thread;
static alt_command_policy_t g_alt_commands = {.zoom_interval_us = ALT_ZOOM_INTERVAL_US,
                                              .zoom_tail_us = ALT_ZOOM_TAIL_US};
static int g_alt_cmd_created, g_alt_cmd_shutdown, g_alt_cmd_exited;

static int alt_resolve(void) {
    pthread_mutex_lock(&alt_lock);   /* no lock-free fast path — see cf_init note */
    /* Retry until ready (!=1), not just once (<0): same startup-race reasoning as
     * cf_init — never latch a transient miss as "altScreen off for this boot". */
    if (alt_syms_ok != 1) {
        if (cf_init() != 1) { alt_syms_ok = 0; pthread_mutex_unlock(&alt_lock); return 0; }
        aes_ctr_init    = (fn_aes_ctr_init_t)   dlsym(RTLD_DEFAULT, "AES_CTR_Init");
        aes_ctr_update  = (fn_aes_ctr_update_t) dlsym(RTLD_DEFAULT, "AES_CTR_Update");
        aes_ctr_final   = (fn_aes_ctr_final_t)  dlsym(RTLD_DEFAULT, "AES_CTR_Final");
        sess_sendcmd    = (fn_sess_sendcmd_t)   dlsym(RTLD_DEFAULT, "AirPlayReceiverSessionSendCommand");
        derive_aes      = (fn_derive_aes_t)     dlsym(RTLD_DEFAULT, "AirPlay_DeriveAESKeySHA512ForScreen");
        srv_sockopen    = (fn_srv_sockopen_t)   dlsym(RTLD_DEFAULT, "ServerSocketOpen");
        sock_setqos     = (fn_sock_setqos_t)    dlsym(RTLD_DEFAULT, "SocketSetQoS");
        sock_accept     = (fn_sock_accept_t)    dlsym(RTLD_DEFAULT, "SocketAccept");
        cf_getval       = (fn_cfdict_getval_t)  dlsym(RTLD_DEFAULT, "CFDictionaryGetValue");
        cf_arrcount     = (fn_cfarr_count_t)    dlsym(RTLD_DEFAULT, "CFArrayGetCount");
        cf_arridx       = (fn_cfarr_getidx_t)   dlsym(RTLD_DEFAULT, "CFArrayGetValueAtIndex");
        /* Only symbols used by the live self-contained 111 path are critical. */
        alt_syms_ok = (sess_sendcmd && derive_aes &&
                       srv_sockopen && sock_accept &&
                       aes_ctr_init && aes_ctr_update && aes_ctr_final &&
                       cf_geti64 && cf_getval && cf_arrcount && cf_arridx &&
                       cf_dictm && cf_dictset && cf_dictseti && cf_arrapp) ? 1 : 0;
        LOG_INFO(LOG_MODULE, "alt_resolve syms_ok=%d", alt_syms_ok);
    }
    pthread_mutex_unlock(&alt_lock);
    return alt_syms_ok;
}

/* hook-side alt-screen state (stock has no altScreen slots) */
typedef struct {
    void       *session;     /* key */
    int         altSock;     /* listen socket */
    pthread_t   thread;
    int         threadCreated; /* pthread is joinable until one owner reaps it */
    int         threadExited;  /* receiver returned; safe for SETUP to reap */
    int         threadReaping; /* exactly one SETUP/TEARDOWN owns pthread_join */
    int         settingUp;
    int         closing;
    uint32_t    generation;
    uint32_t    avGeneration; /* global transport-owner generation for exact lookup */
    int         inUse;
    uint8_t     key[16];     /* self-contained receiver: AES-CTR key ...  */
    uint8_t     iv[16];      /* ... + iv (derived in alt_setup)           */
#ifdef CARPLAY_WIRELESS_ALT
    int paired;
    uint8_t paired_key[32];
#endif
    volatile int stop;       /* teardown sets =1 → recv poll-loop exits (unblocks join) */
} altslot_t;
typedef struct {
    altslot_t *slot;
    uint32_t generation;   /* per-slot generation (slot-state reuse guard) */
    uint32_t av_gen;       /* global transport-owner generation (altav ownership) */
    int listenSock;
} altthread_arg_t;
#define ALT_MAX_SESSIONS 4
/* TearDown may wait for an in-progress SETUP to stop touching stock session
 * fields. Receiver collection itself is always deferred until threadExited. */
#define ALT_TEARDOWN_SETUP_WAIT_MS 2500
static altslot_t alt_slots[ALT_MAX_SESSIONS];
/* Monotonic transport-owner generation, assigned per successfully-created receiver
 * (guarded by alt_lock).  Distinct from the per-slot generation: it is GLOBAL so a
 * later receiver on any slot supersedes every earlier one as the single altav owner. */
static uint32_t g_alt_gen_counter = 0;

static int alt_slot_is_current_locked(const altslot_t *slot)
{
    return slot && g_alt_session && slot->session == g_alt_session &&
           slot->avGeneration != 0 &&
           slot->avGeneration == g_alt_session_gen;
}

/* SETUP never reuses a live receiver slot.  It retires the old generation and
 * allocates another slot, so the RTSP thread is not held for up to 1.8 seconds
 * while the old receiver leaves a stock/socket call. */
static altslot_t *alt_slot_alloc(void *session) /* caller holds alt_lock */
{
    int i;
    for (i = 0; i < ALT_MAX_SESSIONS; i++) {
        if (!alt_slots[i].inUse) {
            memset(&alt_slots[i], 0, sizeof(alt_slots[i]));
            alt_slots[i].session = session;
            alt_slots[i].altSock = -1;
            alt_slots[i].inUse = 1;
            return &alt_slots[i];
        }
    }
    return NULL;
}

static altslot_t *alt_slot_find_generation(void *session, uint32_t avGeneration)
{
    int i;
    for (i = 0; i < ALT_MAX_SESSIONS; i++) {
        altslot_t *slot = &alt_slots[i];
        if (slot->inUse && slot->session == session &&
            slot->avGeneration == avGeneration)
            return slot;
    }
    return NULL;
}

static void alt_deadline_after_ms(struct timespec *deadline, long ms);

/* pthread_cond_timedwait uses an absolute CLOCK_REALTIME deadline on QNX 6.5. */
static void alt_deadline_after_ms(struct timespec *deadline, long ms)
{
    clock_gettime(CLOCK_REALTIME, deadline);
    deadline->tv_sec += ms / 1000L;
    deadline->tv_nsec += (ms % 1000L) * 1000000L;
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_sec++;
        deadline->tv_nsec -= 1000000000L;
    }
}

/* Collect only a receiver which has already published threadExited.  There is
 * no wait here: SETUP/TEARDOWN merely set stop and close the listener; a later
 * GC pass performs this guaranteed-fast join. */
static int alt_reap_exited_thread(altslot_t *slot)
{
    pthread_t thread;
    uint32_t generation;

    if (!slot) return 0;
    pthread_mutex_lock(&alt_lock);
    if (!slot->threadCreated) {
        pthread_mutex_unlock(&alt_lock);
        return 0;
    }
    if (!slot->threadExited || slot->threadReaping) {
        pthread_mutex_unlock(&alt_lock);
        return -1;
    }
    slot->threadReaping = 1;
    thread = slot->thread;
    generation = slot->generation;
    pthread_mutex_unlock(&alt_lock);

    pthread_join(thread, NULL);

    pthread_mutex_lock(&alt_lock);
    if (slot->generation == generation) {
        slot->threadCreated = 0;
        slot->threadExited = 0;
    }
    slot->threadReaping = 0;
    pthread_cond_broadcast(&alt_cond);
    pthread_mutex_unlock(&alt_lock);
    return 0;
}

/* Reclaim slots whose receiver has already EXITED (a superseded stream on
 * fast reconnect) but whose stock TearDown never arrived.  Without this a few missed
 * teardowns fill all ALT_MAX_SESSIONS and every later SETUP fails with -6728.  Caller must
 * NOT hold alt_lock.  Exact transport generation, not the possibly-reused
 * session pointer, identifies the current slot. */
static void alt_gc_exited_slots(void)
{
    int i;
    for (i = 0; i < ALT_MAX_SESSIONS; i++) {
        altslot_t *slot = &alt_slots[i];
        int eligible = 0;
        pthread_mutex_lock(&alt_lock);
        if (slot->inUse && slot->threadCreated && slot->threadExited &&
            !slot->threadReaping && !slot->settingUp &&
            !alt_slot_is_current_locked(slot))
            eligible = 1;
        pthread_mutex_unlock(&alt_lock);
        if (!eligible) continue;
        alt_reap_exited_thread(slot);
        pthread_mutex_lock(&alt_lock);
        if (slot->inUse && !slot->threadCreated && !slot->settingUp &&
            !alt_slot_is_current_locked(slot)) {
            LOG_INFO(LOG_MODULE, "alt: reclaimed orphaned exited slot session=%p", slot->session);
            memset(slot, 0, sizeof(*slot));
        }
        pthread_mutex_unlock(&alt_lock);
    }
}

/* _AddResponseStream replica (stock sub_26EFC): append desc to resp["streams"] */
static int alt_add_response_stream(void *responseParams, void *streamDesc)
{
    void *kstreams = cf_str(0, "streams", CFENC_UTF8);
    int added = 0;
    if (!kstreams) return -1;
    void *arr = cf_getval(responseParams, kstreams);
    if (arr) {
        cf_arrapp(arr, streamDesc);
        added = 1;
    } else {
        arr = cf_arrm(0, 0, arr_cb);
        if (arr) {
            cf_arrapp(arr, streamDesc);
            cf_dictset(responseParams, kstreams, arr);
            if (cf_rel) cf_rel(arr);
            added = 1;
        }
    }
    if (cf_rel) cf_rel(kstreams);
    return added ? 0 : -1;
}

/* ── self-contained 111 receiver ─────────────────────────────────────────────
 * Read the phone's encrypted TCP stream (our own socket from alt_setup), AES-CTR
 * decrypt the video bodies, convert AVCC→Annex-B, forward to altscreen_render.
 * We do NOT hand the socket to a stock ScreenStream: that path binds the MAIN
 * display and creates a second in-process OMX decoder -> black main +
 * OMX FreeBufferUnexpected crash (verified on-unit).  Wire = 128-byte screen header
 * + body, matching stock ProcessFrames (sub_2b154 reads 128 @0x2b450, body @0x2b510):
 *   hdr[0..3]=bodySize(LE), hdr[4]=opcode.  opcode 1 = unencrypted avcC config;
 *   opcode 0 = AES-CTR-encrypted AVCC access unit; 2/4 need no reply;
 *   plaintext opcode 5 carries optional numeric sender diagnostics. */

#define ALT_HDR_SIZE  128
#define ALT_MAX_BODY  (4u * 1024 * 1024)
#if ENABLE_LOGGING || ENABLE_ALTSCREEN_PACE_TRACE
static uint64_t alt_pace_now_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000) + (uint64_t)ts.tv_nsec / 1000;
}

static void alt_pace_report(alt_pace_trace_t *s, uint32_t generation, alt_receiver_io_t *io)
{
#if !ENABLE_ALTSCREEN_PACE_TRACE
    if (!log_verbose()) { alt_pace_reset_window(s); return; }   /* only with carplay_verbose */
#endif
    /* Bounded asynchronous writer, one aggregate per 300 video access units.
     * read includes network waits; work includes decrypt/command/queue submission.
     * Arrival alone cannot distinguish a slow sender from local backpressure. */
    log_write(LOG_LEVEL_WARN, "altscreen",
        "111 pace gen=%u n=%u fwd=%u arrival_us=%llu/%llu samples=%u zero=%u "
        "read_us=%llu/%llu work_us=%llu/%llu pts_us=%llu/%llu pts_n=%u bad=%u "
        "recv_calls=%llu poll_calls=%llu would_block=%llu bytes=%llu",
        (unsigned)generation, s->frames, s->forwarded,
        (unsigned long long)alt_pace_mean(&s->arrival), (unsigned long long)s->arrival.max,
        s->arrival.count, s->arrival.zero,
        (unsigned long long)alt_pace_mean(&s->read), (unsigned long long)s->read.max,
        (unsigned long long)alt_pace_mean(&s->work), (unsigned long long)s->work.max,
        (unsigned long long)alt_pace_mean(&s->pts), (unsigned long long)s->pts.max,
        s->pts.count, s->pts_invalid,
        (unsigned long long)io->recv_calls, (unsigned long long)io->poll_calls,
        (unsigned long long)io->would_block, (unsigned long long)io->bytes);
    alt_pace_reset_window(s);
    memset(io, 0, sizeof(*io));
}
#endif

static void alt_recv_loop(altslot_t *slot, int fd, uint32_t av_gen)
{
    uint8_t  aesctx[512] __attribute__((aligned(16)));
    int      aes_ready = 0;
    uint8_t  ls = 4;
    uint8_t  hdr[ALT_HDR_SIZE];
    uint8_t  cfg[4096];
    uint8_t *body = NULL;
    uint32_t bodycap = 0;
    unsigned long nframes = 0;
    int stream_has_idr = 0;
    int renderer_wait_idr = 1;
    unsigned invalid_au_streak = 0;
    alt_receiver_io_t *io = NULL;

#if ENABLE_LOGGING || ENABLE_ALTSCREEN_PACE_TRACE
    alt_pace_trace_t pace;
    alt_receiver_io_t io_stats = {0};
    alt_sender_parser_t sender_parser;
    uint64_t sender_last_us = 0;
    unsigned sender_seen = 0, sender_parsed = 0, sender_invalid = 0, sender_throttled = 0;
    int sender_trace = ENABLE_ALTSCREEN_PACE_TRACE || log_verbose();
    int sender_ready = 0;
    if (sender_trace) io = &io_stats;
    memset(&pace, 0, sizeof(pace));
    memset(&sender_parser, 0, sizeof(sender_parser));
#endif

    int use_aes = 1;
#ifdef CARPLAY_WIRELESS_ALT
    cp_screen_crypto paired_crypto = {0,0};
    use_aes = !slot->paired;
#endif
    if (use_aes && (!aes_ctr_init || !aes_ctr_update ||
        aes_ctr_init(aesctx, slot->key, slot->iv) != 0)) {
        LOG_ERROR(LOG_MODULE, "alt recv: AES-CTR initialization failed");
        return;
    }
    aes_ready = use_aes;
#if ENABLE_LOGGING || ENABLE_ALTSCREEN_PACE_TRACE
    if (sender_trace) sender_ready = alt_sender_parser_init(&sender_parser, RTLD_DEFAULT) == 0;
    log_write(LOG_LEVEL_WARN, "altscreen", "111 pace begin gen=%u maxFPS=%d; times are mean/max microseconds",
              (unsigned)av_gen, alt_cluster_max_fps());
#endif

    /* iOS starts stream 111 with an IDR access unit; only ask for a keyframe
     * when a non-IDR arrives while the decoder is still waiting for one. */

    for (;;) {
        /* A later receiver (fast reconnect) may have claimed the single renderer
         * transport.  Once superseded, exit BEFORE reading/forwarding/commanding so
         * this stream can neither touch the new owner's connection nor send control
         * commands (ForceKeyFrame/showUI) into the new session. */
        if (!altav_is_owner(av_gen)) {
            LOG_INFO(LOG_MODULE, "alt recv: superseded (gen=%u no longer owner) — exiting", (unsigned)av_gen);
            break;
        }
#if ENABLE_LOGGING || ENABLE_ALTSCREEN_PACE_TRACE
        uint64_t read_started_us = alt_pace_now_us();
#endif
        if (alt_receiver_read_exact(fd, hdr, ALT_HDR_SIZE, &slot->stop, io) != 0) {
            LOG_INFO(LOG_MODULE,
                     "alt recv: header read ended stop=%d errno=%d after %lu frames",
                     slot->stop, errno, nframes);
            break;
        }
        uint32_t bodySize = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) |
                            ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
        uint8_t opcode = hdr[4];
        if (bodySize > ALT_MAX_BODY) {
            LOG_ERROR(LOG_MODULE, "alt recv: invalid bodySize=%u opcode=%u", bodySize, opcode);
            break;                                         /* fail-closed on garbage length */
        }
        if (bodySize > bodycap) {
            uint8_t *nb = (uint8_t *)realloc(body, bodySize);
            if (!nb) break;
            body = nb; bodycap = bodySize;
        }
        if (bodySize && alt_receiver_read_exact(fd, body, bodySize, &slot->stop, io) != 0) {
            LOG_INFO(LOG_MODULE,
                     "alt recv: body read ended opcode=%u body=%u stop=%d errno=%d after %lu frames",
                     opcode, bodySize, slot->stop, errno, nframes);
            break;
        }

        if (opcode == 1) {                                /* avcC config (NOT encrypted) */
            uint32_t clen = 0;
            float cfgWidth = 0.0f, cfgHeight = 0.0f;
            char avccHex[129];
            uint32_t hi, hn = (bodySize < 64U) ? bodySize : 64U;

            /* AirPlayScreenHeader.params[1].f32[0..1] are the sender's actual
             * encoded width/height (header offsets 16 and 20). */
            memcpy(&cfgWidth,  hdr + 16, sizeof(cfgWidth));
            memcpy(&cfgHeight, hdr + 20, sizeof(cfgHeight));
            for (hi = 0; hi < hn; ++hi)
                snprintf(avccHex + (hi * 2), sizeof(avccHex) - (hi * 2), "%02x", body[hi]);
            avccHex[hn * 2] = 0;

            int config_ls = alt_video_config_to_annexb(body, bodySize,
                                                       cfg, sizeof(cfg), &clen);
            if (config_ls == 0) {
                LOG_INFO(LOG_MODULE,
                         "alt recv: screen-state config flags=0x%02x body=%u; keeping avcC",
                         hdr[6], bodySize);
                continue;
            }
            if (config_ls < 0) {
                LOG_ERROR(LOG_MODULE, "alt recv: invalid or oversized avcC config (%u bytes)", bodySize);
                break;
            }
            ls = (uint8_t)config_ls;
#ifdef CARPLAY_WIRELESS_ALT_QEMU
            if (slot->paired) cluster_capture_native(cfg,clen);
#endif
            if (altav_enqueue_config(av_gen, cfg, clen) != 0) break;
            LOG_INFO(LOG_MODULE,
                     "alt recv: avcC config encoded=%dx%d body=%u lengthSize=%u annexb=%u bytes=%s%s",
                     (int)(cfgWidth + 0.5f), (int)(cfgHeight + 0.5f), bodySize, ls, clen,
                     avccHex, (bodySize > hn) ? "..." : "");
        } else if (opcode == 0) {                         /* encrypted AVCC video access unit */
            int is_idr,frame_valid;
            alt_avcc_frame_t prepared;
            alt_frame_meta_t frame_meta;
            unsigned meta_i;
            memset(&frame_meta, 0, sizeof(frame_meta));
            frame_meta.sequence = nframes + 1;
            frame_meta.received_us = alt_timing_now_us();
            for (meta_i = 0; meta_i < 8; ++meta_i)
                frame_meta.sender_pts |= (uint64_t)hdr[8 + meta_i] << (8 * meta_i);
#if ENABLE_LOGGING || ENABLE_ALTSCREEN_PACE_TRACE
            uint64_t arrived_us = alt_pace_now_us();
            uint64_t sender_pts = 0;
            int pace_forwarded = 0;
            unsigned pace_i;
            for (pace_i = 0; pace_i < 8; pace_i++)
                sender_pts |= (uint64_t)hdr[8 + pace_i] << (8 * pace_i);
#endif
            int crypto_error;
#ifdef CARPLAY_WIRELESS_ALT
            if (slot->paired)
                crypto_error=cp_screen_open(&paired_crypto,slot->paired_key,hdr,body,&bodySize,cp_pair_open);
            else
#endif
                crypto_error=aes_ctr_update(aesctx, body, bodySize, body);
            if (crypto_error != 0) {
                LOG_ERROR(LOG_MODULE, "alt recv: screen authentication/decryption failed rc=%d", crypto_error);
                break;
            }
            frame_valid=alt_avcc_prepare(body,bodySize,ls,ls==4,&prepared)==0;
            is_idr=frame_valid && prepared.idr;
            if (!frame_valid) {
                char auHex[49];
                uint32_t hi, hn = (bodySize < 24U) ? bodySize : 24U;
                for (hi = 0; hi < hn; ++hi)
                    snprintf(auHex + (hi * 2), sizeof(auHex) - (hi * 2), "%02x", body[hi]);
                auHex[hn * 2] = 0;
                ++invalid_au_streak;
                LOG_WARN(LOG_MODULE,
                         "alt recv: invalid AU frame#%lu body=%u ls=%u streak=%u bytes=%s%s",
                         nframes, bodySize, (unsigned)ls, invalid_au_streak,
                         auHex, (bodySize > hn) ? "..." : "");
                if (!stream_has_idr || invalid_au_streak >= 30U) {
                    if (!alt_qemu_capture_only()) altav_note_input_loss(av_gen);
                    renderer_wait_idr = 1;
                }
                alt_request_cluster_idr(av_gen, "invalid-AU");
            } else {
                invalid_au_streak = 0;
            }
            /* Re-check ownership here: the header/body read above waits for
             * data in 60 ms ticks, during which a reconnect may supersede us. The control
             * commands below target g_alt_session and must never run for a stale stream. */
            if (!altav_is_owner(av_gen)) break;
#ifdef CARPLAY_WIRELESS_ALT_QEMU
            if (slot->paired && frame_valid && prepared.annexb)
                cluster_capture_native(body,prepared.annexb_len);
#endif
            if (is_idr && !stream_has_idr) {
                int adv_zone = -1;
                int have_adv = advert_published_state(slot->session, &adv_zone);
                int cur_zone = alt_zone_mode_get();
                stream_has_idr = 1;
                LOG_INFO(LOG_MODULE,
                         "alt recv: first IDR arrived at frame#%lu (body=%u)",
                         nframes, bodySize);
                /* Apply corrective viewArea before showUI when zone state changed after /info
                 * so any viewArea-driven relayout precedes or re-primes showUI (#212). */
                if (!have_adv || cur_zone != adv_zone)
                    alt_kick_viewarea(av_gen);
                alt_kick_show_ui(av_gen);
                {
                    int night_rc = alt_night_sync(av_gen, "first-IDR");
                    if (night_rc != 0 && night_rc != kWouldBlockErr)
                        LOG_WARN(LOG_MODULE,
                                 "alt: first-IDR nightMode sync failed gen=%u rc=%d%s",
                                 (unsigned)av_gen, night_rc, ap_status(night_rc));
                }
            } else if (frame_valid && !is_idr && !stream_has_idr) {
                alt_request_cluster_idr(av_gen, "stream-start");
            }

            if (!alt_qemu_capture_only() && altav_take_failure(av_gen)) {
                renderer_wait_idr = 1;

            }
            if (is_idr && renderer_wait_idr) {
                renderer_wait_idr = 0;
                LOG_INFO(LOG_MODULE,
                         "alt recv: WAIT_IDR gate OPEN at frame#%lu body=%u — decoder may resume",
                         nframes, bodySize);
            }
            if (nframes < 6 && bodySize >= 8)
                LOG_INFO(LOG_MODULE, "alt recv frame#%lu body=%u dec[0..7]=%02x %02x %02x %02x %02x %02x %02x %02x nalhdr@ls=0x%02x",
                         nframes, bodySize, body[0],body[1],body[2],body[3],body[4],body[5],body[6],body[7],
                         (bodySize > ls) ? body[ls] : 0);

            /* A fresh OMX decoder must never see a P-frame before an IDR. If the
             * localhost link failed, leave it disconnected and drop decrypted
             * P-frames until iOS answers the cluster-targeted keyframe request.
             * The first IDR then reconnects, replays cached SPS/PPS, and opens
             * decoding with a valid random-access picture. */
            if (frame_valid && !renderer_wait_idr && !alt_qemu_capture_only()) {
                int forward_rc = altav_enqueue_owned(av_gen, &body, &bodycap, &prepared, &frame_meta);
#if ENABLE_LOGGING || ENABLE_ALTSCREEN_PACE_TRACE
                pace_forwarded = forward_rc >= 0;
#endif
                if (forward_rc < 0) {
                    renderer_wait_idr = 1;
                    alt_request_cluster_idr(av_gen, "renderer-link-lost");

                    LOG_INFO(LOG_MODULE,
                             "alt recv: renderer link lost — WAIT_IDR gate CLOSED");
                } else if (forward_rc > 0) {
                    LOG_INFO(LOG_MODULE,
                             "alt recv: renderer connected on IDR-safe access unit");
                }
            } else if (!alt_qemu_capture_only() && (nframes & 0x7f) == 0) {
                LOG_INFO(LOG_MODULE,
                         "alt recv: dropping frame pending fresh IDR (frame#%lu body=%u)",
                         nframes, bodySize);
            }
            ++nframes;
            /* Recovery retries are generation-scoped and timer-driven by the
             * forwarder, including when this phone scene produces no frames. */
#if ENABLE_LOGGING || ENABLE_ALTSCREEN_PACE_TRACE
            {
                uint64_t done_us = alt_pace_now_us();
                alt_pace_record(&pace, arrived_us,
                    arrived_us >= read_started_us ? arrived_us - read_started_us : 0,
                    done_us >= arrived_us ? done_us - arrived_us : 0,
                    sender_pts, pace_forwarded);
                if (pace.frames >= 300) alt_pace_report(&pace, av_gen, &io_stats);
            }
#endif
            if ((nframes & 0xFF) == 0)
                LOG_INFO(LOG_MODULE,
                         "alt recv: %lu video frames received (last body=%u waitIDR=%d)",
                         nframes, bodySize, renderer_wait_idr);
        }
#if ENABLE_LOGGING || ENABLE_ALTSCREEN_PACE_TRACE
        else if (opcode == 5 && sender_trace) {
            uint64_t now = alt_pace_now_us();
            ++sender_seen;
            /* The native payload is plaintext; never advance the AES stream
             * for telemetry. Bound diagnostic parsing/logging to at most 1 Hz.
             * Its counters describe the phone's own reporting interval. */
            if (!now || (sender_last_us &&
                (now < sender_last_us || now - sender_last_us < 1000000))) {
                ++sender_throttled;
            } else {
                alt_sender_sample_t sample;
                sender_last_us = now;
                if (sender_ready && alt_sender_parse(&sender_parser, body, bodySize, &sample) == 0) {
                    char fields[768];
                    alt_sender_format(&sample, fields, sizeof(fields));
                    ++sender_parsed;
                    log_write(LOG_LEVEL_WARN, "altscreen",
                        "111 sender gen=%u after_au=%lu valid=0x%x %s",
                        (unsigned)av_gen, nframes, (unsigned)sample.valid, fields);
                } else ++sender_invalid;
            }
        }
#endif
        /* opcodes 2/4: body already consumed; stock also needs no reply. */
    }

#if ENABLE_LOGGING || ENABLE_ALTSCREEN_PACE_TRACE
    if (pace.frames) alt_pace_report(&pace, av_gen, &io_stats);
    if (sender_trace)
        log_write(LOG_LEVEL_WARN, "altscreen",
            "111 sender summary gen=%u seen=%u parsed=%u invalid=%u throttled=%u available=%d",
            (unsigned)av_gen, sender_seen, sender_parsed, sender_invalid, sender_throttled, sender_ready);
    alt_sender_parser_close(&sender_parser);
#endif
    if (aes_ready && aes_ctr_final) aes_ctr_final(aesctx);
    free(body);
}

/* receiver thread — self-contained (own socket read; NO stock ScreenStream) */
static void *alt_thread_main(void *arg)
{
    altthread_arg_t *threadArg = (altthread_arg_t *)arg;
    altslot_t *slot = threadArg->slot;
    uint32_t generation = threadArg->generation;
    uint32_t av_gen = threadArg->av_gen;
    int        listenSock = threadArg->listenSock;
    int        fd = -1;
    int        ls;
    free(threadArg);

#ifdef __QNX__
    {
        alt_receiver_set_priority_t set_priority =
            (alt_receiver_set_priority_t)dlsym(RTLD_DEFAULT, "SetCurrentThreadPriority");
        alt_receiver_schedule_t schedule = alt_receiver_schedule(set_priority);
        log_write(LOG_LEVEL_WARN, "altscreen",
            "111 receiver schedule gen=%u requested=%d rc=%d "
            "before=%d/%d get=%d after=%d/%d get=%d",
            (unsigned)av_gen, schedule.requested, schedule.result,
            schedule.before_policy, schedule.before_priority, schedule.before_error,
            schedule.after_policy, schedule.after_priority, schedule.after_error);
    }
#endif

    /* Use a finite accept tick.  Cross-thread close normally wakes QNX
     * SocketAccept, but this loop does not depend on that undocumented detail:
     * teardown's stop flag is observed within one second even if close alone
     * leaves the wrapper asleep.  Exited slots are collected by SETUP GC. */
    while (!slot->stop) {
        fd = -1;
        if (sock_accept(listenSock, 1, &fd, NULL) == 0 && fd >= 0) break;
    }
    if (fd < 0 || slot->stop) goto done;
    {
        int receive_buffer = -1, receive_low_water = -1;
        socklen_t size = sizeof(receive_buffer);
        int buffer_rc = getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer, &size);
        int buffer_error = buffer_rc ? errno : 0;
        size = sizeof(receive_low_water);
        int low_water_rc = getsockopt(fd, SOL_SOCKET, SO_RCVLOWAT, &receive_low_water, &size);
        int low_water_error = low_water_rc ? errno : 0;
        log_write(LOG_LEVEL_WARN, "altscreen",
            "111 receiver socket gen=%u rcvbuf=%d get=%d errno=%d rcvlowat=%d get=%d errno=%d",
            (unsigned)av_gen, receive_buffer, buffer_rc, buffer_error,
            receive_low_water, low_water_rc, low_water_error);
    }
    /* Preserve the stock accepted-socket mode explicitly. The read helper also
     * uses MSG_DONTWAIT per call, so cancellation never depends on a readiness
     * observation remaining valid until the next socket operation. */
    {
        int fdFlags = fcntl(fd, F_GETFL, 0);
        if (fdFlags >= 0 && fcntl(fd, F_SETFL, fdFlags | O_NONBLOCK) != 0)
            LOG_WARN(LOG_MODULE, "alt: failed to set accepted fd non-blocking errno=%d", errno);
    }
    /* claim + close the listen socket (teardown may race to close it too — the
     * -1 sentinel under alt_lock ensures exactly one close). */
    pthread_mutex_lock(&alt_lock);
    if (slot->generation == generation && slot->altSock == listenSock) {
        ls = slot->altSock;
        slot->altSock = -1;
        pthread_cond_broadcast(&alt_cond);
    } else {
        ls = -1;
    }
    pthread_mutex_unlock(&alt_lock);
    if (ls >= 0) close(ls);

    LOG_INFO(LOG_MODULE, "alt-screen receiver started (self-contained)");
#ifdef CARPLAY_WIRELESS_ALT
    /* The instrument scene may be empty until selected. Wait for the actual
     * stream socket, after committed SETUP, before selecting that native UI. */
    if (slot->paired) alt_show_ui_for_mode(av_gen,alt_zone_mode_get(),"paired-stream-connected");
#endif
    alt_recv_loop(slot, fd, av_gen);

done:
    if (fd >= 0) close(fd);
    /* Only close the renderer transport if WE still own it — a superseded receiver's
     * exit must not tear down the new owner's connection (that caused black 111 on
     * fast reconnect). */
    altav_shutdown_if_owner(av_gen);
#ifdef CARPLAY_WIRELESS_ALT
    /* No reaper may reuse this slot until threadExited is published below. */
    {
        volatile uint8_t *key_bytes = slot->paired_key;
        unsigned key_index;
        for (key_index=0; key_index<sizeof(slot->paired_key); ++key_index) key_bytes[key_index]=0;
    }
#endif
    /* This log is intentionally before threadExited.  Once the terminal flag
     * is published, the reaper may call pthread_join and must not wait behind
     * a potentially blocking logger write. */
    LOG_INFO(LOG_MODULE, "alt-screen receiver thread exit generation=%u",
             (unsigned)generation);
    pthread_mutex_lock(&alt_lock);
    if (slot->generation == generation && slot->threadCreated) {
        slot->threadExited = 1;
        pthread_cond_broadcast(&alt_cond);
    }
    pthread_mutex_unlock(&alt_lock);
    return NULL;
}

/* SETUP response and transport for stream type 111.  No stock Screen object is
 * created: the hook owns the socket and decrypts the AirPlay screen wire itself. */
static int alt_setup(void *session, void *streamDesc, void *responseParams)
{
    altslot_t *slot;
    void  *server;
    int    err = kAlreadyInitializedErr, family, port = 0, sock = -1, started = 0;
    int    retiredListeners[ALT_MAX_SESSIONS];
    int    retiredCount = 0;
    int    applyQos = 0;
    int64_t connID;
    uint8_t key[16], iv[16];
    void  *rdesc = NULL;
    altthread_arg_t *threadArg = NULL;
    uint32_t av_gen = 0;   /* transport-owner generation for THIS receiver (claimed on success) */
    uint32_t revokedCommandGen = 0;

    int i;

    alt_gc_exited_slots();   /* reclaim orphaned exited slots so a fresh slot is available */

    /* Pointer reuse is normal on a fast reconnect.  Retire every older slot
     * carrying this address, but never wait for its receiver.  Closing the
     * listening socket plus stop makes it leave asynchronously; the exact
     * avGeneration guard prevents it from targeting the new session. */
    pthread_mutex_lock(&alt_lock);
    for (i = 0; i < ALT_MAX_SESSIONS; ++i) {
        altslot_t *old = &alt_slots[i];
        if (!old->inUse || old->session != session) continue;
        old->closing = 1;
        old->stop = 1;
        if (old->altSock >= 0) {
            retiredListeners[retiredCount++] = old->altSock;
            old->altSock = -1;
        }
        if (alt_slot_is_current_locked(old)) {
            revokedCommandGen = g_alt_session_gen;
            g_alt_session = NULL;
            g_alt_session_gen = 0;
        }
        if (!old->threadCreated && !old->settingUp &&
            !old->threadReaping)
            memset(old, 0, sizeof(*old));
    }
    pthread_mutex_unlock(&alt_lock);
    if (revokedCommandGen) alt_command_revoke(revokedCommandGen);
    for (i = 0; i < retiredCount; ++i) close(retiredListeners[i]);

    /* A receiver which was already terminal can now be joined without any
     * wait.  A still-running one keeps its old slot until a future GC pass. */
    alt_gc_exited_slots();

    pthread_mutex_lock(&alt_lock);
    slot = alt_slot_alloc(session);
    if (slot) slot->settingUp = 1;
    pthread_mutex_unlock(&alt_lock);
    if (!slot) {
        LOG_ERROR(LOG_MODULE,
                  "alt_setup: all %d receiver slots are still retiring; refusing without blocking",
                  ALT_MAX_SESSIONS);
        return kNoMemoryErr;
    }
    LOG_INFO(LOG_MODULE, "alt_setup: begin session=%p streamDesc=%p (OFF aes=%d fam=%d srv=%d)",
             session, streamDesc, OFF_AESKEY, OFF_FAMILY, OFF_SERVER);

    {
        void *kconn = cf_str(0, "streamConnectionID", CFENC_UTF8);
        connID = kconn ? cf_geti64(streamDesc, kconn, NULL) : 0;
        if (kconn && cf_rel) cf_rel(kconn);
    }
    if (!connID) { LOG_ERROR(LOG_MODULE, "alt_setup: connID missing (streamConnectionID absent)"); err = kVersionErr; goto fail; }
    LOG_INFO(LOG_MODULE, "alt_setup: connID=%llu", (unsigned long long)connID);

    int use_legacy = 1;
#ifdef CARPLAY_WIRELESS_ALT
    if (cp_dio_owner_is_wireless()) {
        err=cp_media_alt_claim(session,(uint64_t)connID,slot->paired_key);
        if(err)goto fail;
        slot->paired=1;
        use_legacy=0;
        LOG_INFO(LOG_MODULE,"paired stream 111: fresh authenticated key claimed");
    }
#endif
    if (use_legacy) {
        derive_aes((const uint8_t *)((char *)session + OFF_AESKEY), 16, (uint64_t)connID, key, iv);
        /* Self-contained receiver; no stock ScreenStream. */
        memcpy(slot->key, key, 16);
        memcpy(slot->iv,  iv,  16);
        memset(key, 0, sizeof(key));
        memset(iv, 0, sizeof(iv));
    }

    family = *(uint8_t *)((char *)session + OFF_FAMILY);
    /* Snapshot every remaining stock-session field before ServerSocketOpen.
     * If TearDown's bounded setup wait expires while that stock primitive is
     * blocked, the resumed setup must not dereference a freed session. */
    server = *(void **)((char *)session + OFF_SERVER);
    applyQos = (server && sock_setqos &&
                !*(uint8_t *)((char *)server + SVR_OFF_QOSDISABLED));
    /* Native altScreen uses the adjacent preferred port: MHI3
     * AirPlayReceiverSessionSetup@0x63eb0-0x63ed8 selects -6030 for type 110 and
     * -6031 for type 111. Sharing -6030 races stock 210's main listener. */
    err = srv_sockopen(family, 1 /*SOCK_STREAM*/, 6 /*IPPROTO_TCP*/, -6031, &port, -180224, &sock);
    LOG_INFO(LOG_MODULE, "alt_setup: srv_sockopen err=%d%s port=%d sock=%d family=%d",
             err, ap_status(err), port, sock, family);
    if (err) goto fail;

    pthread_mutex_lock(&alt_lock);
    if (slot->closing || !slot->settingUp || !slot->inUse ||
        slot->session != session) {
        pthread_mutex_unlock(&alt_lock);
        err = kAlreadyInitializedErr;
        goto fail;
    }
    pthread_mutex_unlock(&alt_lock);
    if (applyQos) sock_setqos(sock, 12);

    /* Build the response descriptor before starting the acceptor.  The response
     * cannot leave this function before the thread is live; if thread creation
     * fails, the interpose propagates the error and the response is discarded. */
    rdesc = cf_dictm(0, 0, dict_keycb, dict_valcb);
    if (!rdesc) { err = kNoMemoryErr; goto fail; }
    set_i64(rdesc, "type", ALT_STREAM_TYPE);
    set_i64(rdesc, "dataPort", port);
#ifdef CARPLAY_WIRELESS_ALT
    if (slot->paired) set_i64(rdesc,"streamConnectionID",connID);
#endif
    /* Start the acceptor before publishing its descriptor into the response.
     * This keeps failure transactional: a pthread failure cannot leave a dead
     * type-111/dataPort entry in an otherwise-successful stock SETUP response. */
    threadArg = (altthread_arg_t *)calloc(1, sizeof(*threadArg));
    if (!threadArg) { err = kNoMemoryErr; goto fail; }
    pthread_mutex_lock(&alt_lock);
    if (slot->closing || !slot->settingUp) {
        pthread_mutex_unlock(&alt_lock);
        err = kAlreadyInitializedErr;
        goto fail;
    }
    slot->generation++;
    if (slot->generation == 0) slot->generation = 1;
    av_gen = ++g_alt_gen_counter;
    if (av_gen == 0) av_gen = ++g_alt_gen_counter;   /* 0 = unclaimed sentinel; never assign it */
    slot->avGeneration = av_gen;
    slot->altSock = sock;
    slot->threadExited = 0;
    threadArg->slot = slot;
    threadArg->generation = slot->generation;
    threadArg->av_gen = av_gen;
    threadArg->listenSock = sock;
    if (pthread_create(&slot->thread, NULL, alt_thread_main, threadArg) == 0) {
        slot->threadCreated = 1;
        started = 1;
        threadArg = NULL;              /* receiver owns it */
        sock = -1;                    /* slot/thread owns the listener now */
    } else {
        slot->altSock = -1;
    }
    pthread_mutex_unlock(&alt_lock);
    if (!started) { err = kNoMemoryErr; goto fail; }
    if (alt_add_response_stream(responseParams, rdesc) != 0) {
        err = kNoMemoryErr;
        goto fail;
    }
    if (cf_rel) { cf_rel(rdesc); rdesc = NULL; }
    /* Commit the SETUP atomically with respect to Java/BAP/dio session commands. Until
     * the response descriptor exists and the monotonic transport claim succeeds,
     * no command may target this new session. Publishing it before this point allowed a
     * gen=0 command to run while the new control SETUP was still being built. Hold
     * alt_lock across claim+publication. No altav path holds
     * g_lock while acquiring alt_lock, so the alt_lock -> g_lock order cannot deadlock.
     * A slower older SETUP whose claim is rejected still returns its already-built
     * response, but it never becomes the command target; its receiver observes that it
     * is not transport owner and exits after the connection arrives. */
    pthread_mutex_lock(&alt_lock);
    if (slot->closing || !slot->settingUp || !slot->inUse ||
        slot->session != session) {
        pthread_mutex_unlock(&alt_lock);
        err = kAlreadyInitializedErr;
        goto fail;
    }
    if (altav_claim(av_gen)) {
        g_alt_session = session;
        g_alt_session_gen = av_gen;
    } else {
        LOG_INFO(LOG_MODULE,
                 "alt_setup: gen=%u committed response but not session target (newer owner won)",
                 (unsigned)av_gen);
    }
    slot->settingUp = 0;
    pthread_cond_broadcast(&alt_cond);
    pthread_mutex_unlock(&alt_lock);

    /* The acceptor is live before this function returns and the response is sent. */
    LOG_INFO(LOG_MODULE, "alt-screen set up on port %d connID=%llu",
             port, (unsigned long long)connID);
    return 0;

fail:
    if (rdesc && cf_rel) cf_rel(rdesc);
    if (threadArg) free(threadArg);
    if (sock >= 0) { close(sock); sock = -1; }
    pthread_mutex_lock(&alt_lock);
    if (g_alt_session == session && g_alt_session_gen == slot->avGeneration) {
        revokedCommandGen = g_alt_session_gen;
        g_alt_session = NULL;
        g_alt_session_gen = 0;
    }
    /* A started receiver owns the slot until it publishes threadExited.  Stop
     * it and defer collection; failure must not add a synchronous join to the
     * RTSP SETUP path. */
    if (!slot->threadCreated) {
        memset(slot, 0, sizeof(*slot));
    } else {
        slot->stop = 1;
        slot->closing = 1;
        sock = slot->altSock;
        slot->altSock = -1;
    }
    if (slot->inUse) slot->settingUp = 0;
    pthread_cond_broadcast(&alt_cond);
    pthread_mutex_unlock(&alt_lock);
    if (revokedCommandGen) alt_command_revoke(revokedCommandGen);
    if (sock >= 0) close(sock);
    LOG_ERROR(LOG_MODULE, "alt-screen setup failed err=%d%s", err, ap_status(err));
    return err;
}

/* find a type==111 stream desc in the request's "streams" array */
static void *alt_find_stream_type(void *request, int streamType)
{
    void *kstreams = cf_str(0, "streams", CFENC_UTF8);
    void *ktype    = cf_str(0, "type", CFENC_UTF8);
    void *found = NULL;
    if (kstreams && ktype) {
        void *arr = cf_getval(request, kstreams);
        if (arr) {
            long n = cf_arrcount(arr), i;
            for (i = 0; i < n; i++) {
                void *sd = cf_arridx(arr, i);
                if (sd && cf_geti64(sd, ktype, NULL) == streamType) { found = sd; break; }
            }
        }
    }
    if (kstreams && cf_rel) cf_rel(kstreams);
    if (ktype && cf_rel) cf_rel(ktype);
    return found;
}

static void *alt_find_111(void *request)
{
    return alt_find_stream_type(request, ALT_STREAM_TYPE);
}

/* Enhanced Siri probe, step 1 of docs/altscreen-and-video/ENHANCED_SIRI_CONTRACT.md: log
 * the phone's control-SETUP feature proposal.  Behaviour is unchanged; the line only tells
 * whether this phone would ever propose "enhancedSiri" to this car (WARN, so it reaches the
 * default log). */
static void alt_log_phone_features(void *request)
{
    typedef uint32_t (*fn_typeof_t)(const void *);
    typedef uint32_t (*fn_typeid_t)(void);
    typedef uint8_t (*fn_getcstr_t)(const void *, char *, int, uint32_t);
    fn_typeof_t typeOf = (fn_typeof_t)dlsym(RTLD_DEFAULT, "CFGetTypeID");
    fn_typeid_t arrayType = (fn_typeid_t)dlsym(RTLD_DEFAULT, "CFArrayGetTypeID");
    fn_typeid_t stringType = (fn_typeid_t)dlsym(RTLD_DEFAULT, "CFStringGetTypeID");
    fn_getcstr_t getCStr = (fn_getcstr_t)dlsym(RTLD_DEFAULT, "CFStringGetCString");
    char list[320];
    size_t w = 0;
    int siri = 0;
    long n, i;
    void *k, *arr;
    if (!typeOf || !arrayType || !stringType || !getCStr) return;
    k = cf_str(0, "features", CFENC_UTF8);
    arr = k ? cf_getval(request, k) : NULL;
    if (k && cf_rel) cf_rel(k);
    if (!arr || typeOf(arr) != arrayType()) return;
    list[0] = 0;
    n = cf_arrcount(arr);
    for (i = 0; i < n; i++) {
        void *e = cf_arridx(arr, i);
        char name[48];
        int r;
        if (!e || typeOf(e) != stringType()) continue;
        if (!getCStr(e, name, sizeof(name), CFENC_UTF8)) continue;
        if (!strcmp(name, "enhancedSiri")) siri = 1;
        r = snprintf(list + w, sizeof(list) - w, "%s%s", w ? "," : "", name);
        if (r < 0 || (size_t)r >= sizeof(list) - w) break;
        w += (size_t)r;
    }
    LOG_WARN(LOG_MODULE, "control SETUP: phone proposes %ld features [%s]; enhancedSiri %s",
             n, list, siri ? "PROPOSED" : "not proposed");
}

/* SETUP seam (module def's on_setup_response).  The framework owns
 * AirPlayReceiverSessionSetup; stock handles 100/101/110 and skips 111, then we
 * negotiate altScreen and bring 111 up ourselves, appending its descriptor to
 * the response. */
static void alt_on_setup_response(hook_setup_ctx_t *setup)
{
    if (alt_wireless_blocked()) return;
    void *session = setup->session;
    void *request = setup->request;
    void *respOut = setup->response;
    uint32_t setupSequence = setup->sequence;
    int ret = setup->result;
    int setupIsControl = 0;
    int setupHas111 = 0;

    if (alt_enabled < 0) alt_enabled = env_on("ALTSCREEN_HANDLE_ALT") ? 1 : 0;
    alt_settings_wait();

    if (alt_enabled && alt_user_enable_get() && ret == 0 && respOut && session && request && alt_resolve() == 1) {
        /* NEGOTIATION — the REAL altScreen gate (VERIFIED against iOS 26.6 AirPlaySender/CarKit disasm):
         * The feature exchange is ASYMMETRIC — the phone proposes in the control-SETUP *request* under
         * "features", but reads the NEGOTIATED set from the SETUP *response* under **"enabledFeatures"**
         * (apsession_ensureControlStreamSetup@0x22786DB80 typed-gets response["enabledFeatures"];
         * "enabledFeatures"@0x2278FE1DC vs request "features"@0x2278FE4F4 — verified).  carEndpoint_Activate
         * then sets endpoint[+0x3E] = CFArrayContainsValue(enabled, CFSTR("altScreen")); carEndpoint_setupStreams
         * makes a stream per display iff (raw displays count>=2 && endpoint[+0x3E]); 110 vs 111 by UUID≠display0.
         * /info extendedFeatures is a SEPARATE message and does NOT set +0x3E.  Stock 210 writes no response
         * enabledFeatures → altScreen never negotiates → no 111.
         *   - Seed from the receiver's EXISTING response enabledFeatures and add only the two contracts this
         *     hook implements: altScreen and viewAreas. Each string in
         *     that array flips a sibling endpoint flag (viewAreas+0x3D, altScreen+0x3E, uiContext+0x3F,
         *     enhancedSiri+0x39), so NEVER echo the phone's proposal — that could falsely enable features
         *     stock doesn't implement.
         *   - Scope to the control SETUP: the request carries the "features" proposal key (media SETUPs don't). */
        void *kReq = cf_str(0, "features", CFENC_UTF8);
        int isControlSetup = (kReq && cf_getval(request, kReq) != 0);
        setupIsControl = isControlSetup;
        if (kReq && cf_rel) cf_rel(kReq);
        if (isControlSetup) alt_log_phone_features(request);
        if (isControlSetup && advert_preflight(session, setupSequence)) {
            int featureEnabled = 0;
            void *kEnab = cf_str(0, "enabledFeatures", CFENC_UTF8);
            if (kEnab) {
                void *cur  = cf_getval(respOut, kEnab);            /* receiver's existing accepted set (usually NULL on 210) */
                long  curN = (cur && cf_arrcount) ? cf_arrcount(cur) : -1;
                void *neg  = cf_arrm(0, 0, arr_cb);
                if (neg) {
                    long i;
                    int negOk = 1;
                    for (i = 0; i < curN; i++) {                    /* preserve stock-accepted features */
                        void *e = cf_arridx(cur, i);
                        if (e) cf_arrapp(neg, e);
                    }
                    if (cf_arrappc) {
                        negOk = (cf_arrappc(neg, "altScreen", SIZE_MAX) == 0 &&
                                 cf_arrappc(neg, "viewAreas", SIZE_MAX) == 0);
                    } else {
                        void *s = cf_str(0, "altScreen", CFENC_UTF8);
                        if (s) { cf_arrapp(neg, s); if (cf_rel) cf_rel(s); }
                        else negOk = 0;
                        s = cf_str(0, "viewAreas", CFENC_UTF8);
                        if (s) { cf_arrapp(neg, s); if (cf_rel) cf_rel(s); }
                        else negOk = 0;
                    }
                    if (negOk) {
                        cf_dictset(respOut, kEnab, neg); /* existing + contracts implemented by this hook */
                        featureEnabled = 1;
                        LOG_INFO(LOG_MODULE,
                                 "control SETUP: response enabledFeatures merged (existing count=%ld) + altScreen + viewAreas",
                                 curN);
                    }
                    if (cf_rel) cf_rel(neg);
                }
                if (cf_rel) cf_rel(kEnab);
            }
            if (!featureEnabled) {
                advert_clear_for_session(session);
                LOG_ERROR(LOG_MODULE,
                          "control SETUP: enabledFeatures build failed — display advert rolled back");
            }
        } else if (isControlSetup) {
            LOG_WARN(LOG_MODULE,
                     "control SETUP: altScreen/viewAreas not enabled because display preflight failed");
        }

        void *altDesc = alt_find_111(request);
        if (altDesc) {
            setupHas111 = 1;
            LOG_INFO(LOG_MODULE, "SETUP: 111 stream offered — bringing up altScreen");
            int arc = alt_setup(session, altDesc, respOut);
            LOG_INFO(LOG_MODULE, "SETUP: alt_setup returned %d", arc);
            if (arc != 0) ret = arc;  /* never return HTTP success without a usable 111 dataPort */
        } else {
            LOG_INFO(LOG_MODULE, "SETUP: no 111 stream in request (phone did not offer altScreen)");
        }
    } else if (alt_enabled && ret == 0) {
        LOG_INFO(LOG_MODULE, "SETUP: alt gated off in interpose (resp=%p session=%p resolve=%d)",
                 respOut, session, alt_resolve());
    }
    LOG_INFO(LOG_MODULE, "SETUP seq=%u control=%d alt111=%d ret=%d",
             (unsigned)setupSequence, setupIsControl, setupHas111, ret);
    setup->result = ret;
}

/* TearDown seam (module def's on_teardown).  A non-NULL request is a per-stream
 * teardown; only stop our receiver when that request actually contains type
 * 111 — stock also calls this entry for unrelated streams while altScreen
 * remains live. A receiver never dereferences the stock session pointer; only
 * an in-progress SETUP does, so TearDown waits for that bounded transaction but
 * leaves receiver joins to exited-slot GC. */
static void alt_on_teardown(void *session, void *request, int reason)
{
    uint32_t revokedCommandGen = 0;
    int requestHas111 = 0;
    int tearDownAlt = (request == NULL);
    int setupTimedOut = 0;
    int listeners[ALT_MAX_SESSIONS];
    int listenerCount = 0;
    int haveSlot = 0;
    int i;

    if (request && alt_resolve() == 1) {
        requestHas111 = (alt_find_111(request) != NULL);
        if (requestHas111) tearDownAlt = 1;
    }

    LOG_INFO(LOG_MODULE,
             "altScreen teardown session=%p request=%p reason=%d alt111=%d action=%s",
             session, request, reason, requestHas111,
             tearDownAlt ? "stop-alt" : "preserve-alt");

    pthread_mutex_lock(&alt_lock);
    if (tearDownAlt) {
        struct timespec setupDeadline;
        int waitRc = 0;

        for (i = 0; i < ALT_MAX_SESSIONS; ++i) {
            altslot_t *slot = &alt_slots[i];
            if (!slot->inUse || slot->session != session) continue;
            haveSlot = 1;
            slot->closing = 1;
            slot->stop = 1;
        }
        alt_deadline_after_ms(&setupDeadline, ALT_TEARDOWN_SETUP_WAIT_MS);
        for (;;) {
            int setupActive = 0;
            for (i = 0; i < ALT_MAX_SESSIONS; ++i) {
                if (alt_slots[i].inUse && alt_slots[i].session == session &&
                    alt_slots[i].settingUp) {
                    setupActive = 1;
                    break;
                }
            }
            if (!setupActive || waitRc == ETIMEDOUT) {
                setupTimedOut = setupActive;
                break;
            }
            waitRc = pthread_cond_timedwait(&alt_cond, &alt_lock,
                                            &setupDeadline);
        }
        if (setupTimedOut) {
            LOG_WARN(LOG_MODULE,
                     "altScreen TearDown: setup still active after %d ms; revoking generation and deferring slot GC",
                     ALT_TEARDOWN_SETUP_WAIT_MS);
        }

        /* Revoke command ownership and wake every generation sharing this
         * possibly-reused session address. */
        if (g_alt_session == session) {
            revokedCommandGen = g_alt_session_gen;
            g_alt_session = NULL;
            g_alt_session_gen = 0;
        }
        for (i = 0; i < ALT_MAX_SESSIONS; ++i) {
            altslot_t *slot = &alt_slots[i];
            if (!slot->inUse || slot->session != session) continue;
            if (slot->altSock >= 0) {
                listeners[listenerCount++] = slot->altSock;
                slot->altSock = -1;
            }
            if (!slot->threadCreated && !slot->settingUp &&
                !slot->threadReaping)
                memset(slot, 0, sizeof(*slot));
        }
        pthread_cond_broadcast(&alt_cond);
    }
    pthread_mutex_unlock(&alt_lock);
    if (revokedCommandGen) alt_command_revoke(revokedCommandGen);
    for (i = 0; i < listenerCount; ++i) close(listeners[i]);
    if (tearDownAlt) advert_clear_for_session(session);
    if (haveSlot && tearDownAlt) {
        alt_gc_exited_slots();
        if (setupTimedOut)
            LOG_WARN(LOG_MODULE,
                     "altScreen teardown proceeding with setup cleanup deferred session=%p",
                     session);
        else
            LOG_INFO(LOG_MODULE,
                     "altScreen torn down; receiver cleanup is asynchronous session=%p",
                     session);
    } else if (tearDownAlt) {
        LOG_INFO(LOG_MODULE, "altScreen teardown had no receiver session=%p", session);
    } else if (haveSlot) {
        LOG_INFO(LOG_MODULE,
                 "per-stream TEARDOWN has no 111 - preserving altScreen session=%p",
                 session);
    }
}

/* ════════════════════════════════════════════════════════════════════════════
 * working zone (fullscreen / sportscreen / classicscreen) live-switch — Java-driven via the bus.
 *
 * Three full-frame view areas are PREDECLARED in /info, with different nested
 * safeArea geometry: fullscreen=[0], sportscreen=[1], classicscreen=[2].
 * Switching is a plain
 * session command — NOT a stream reconfig: we ship {type:"updateViewArea",
 * params:{uuid,viewAreaIndex,animationDurationMillis,adjacentViewAreas}} via the
 * stock generic command shipper
 * AirPlayReceiverSessionSendCommand (POST /command, binary-plist body).  The
 * phone (CarKit _sessionUpdatesQueue_handleViewAreaChangeWithPayload) reads those
 * keys, bounds-checks the index against the declared viewAreas, and applies the
 * change.  Match MHI3 AirPlayReceiverSessionViewAreaUpdate exactly by always
 * carrying `adjacentViewAreas`: [] clears it in fullscreen, [0] tells CarKit
 * that view-area 0 is adjacent while smallscreen area 1 is current.  iOS stores this as
 * CARScreenInfo.adjacentViewArea separately from currentViewArea, so omitting it
 * is observably different from the native helper. Verified: stock 210 exports
 * the generic shipper and it does NOT whitelist command types.
 *
 * CONFIRMATION: we pass a completion callback to SendCommand.  libairplay's
 * response handler (sub_28CF0) parses the phone's POST /command reply and calls
 * completion(int status, CFDictionaryRef resp|NULL, void *ctx) — status 0 = the
 * phone accepted/applied the switch.  We relay it to Java as CMD_ALT_ZONE_ACK so
 * the focus arbiter knows the zone actually changed (and can retry on failure).
 * The requested mode rides in ctx (two low bits). If SendCommand fails
 * synchronously the completion never fires, so we ack that error inline.
 * ════════════════════════════════════════════════════════════════════════════ */
enum {
    ALT_ZONE_FULLSCREEN = 0,
    ALT_ZONE_SPORTSCREEN = 1,
    ALT_ZONE_CLASSICSCREEN = 2
};
static volatile int g_alt_zone_mode = ALT_ZONE_FULLSCREEN;
/* Java's confirmed RGI presentation (CMD_ALT_RGI); selects the Maps cluster URL. */
static volatile int g_alt_rgi_active = 0;

static int alt_zone_mode_get(void) { return __atomic_load_n(&g_alt_zone_mode, __ATOMIC_ACQUIRE); }
static void alt_zone_mode_set(int mode) {
    if (__atomic_exchange_n(&g_alt_zone_mode, mode, __ATOMIC_ACQ_REL) != mode)
        (void)alt_ui_intent_bump();
}
static int alt_rgi_active_get(void) { return __atomic_load_n(&g_alt_rgi_active, __ATOMIC_ACQUIRE); }
static void alt_rgi_active_set(int active) {
    int na = active ? 1 : 0;
    if (__atomic_exchange_n(&g_alt_rgi_active, na, __ATOMIC_ACQ_REL) != na)
        (void)alt_ui_intent_bump();
}

static const char *alt_zone_name(int mode) {
    if (mode == ALT_ZONE_SPORTSCREEN) return "sportscreen";
    if (mode == ALT_ZONE_CLASSICSCREEN) return "classicscreen";
    return "fullscreen";
}

static void zone_send_ack(int mode, int status)
{
    uint8_t ack[5];
    ack[0] = (uint8_t)mode;
    ack[1] = (uint8_t)(status);
    ack[2] = (uint8_t)(status >> 8);
    ack[3] = (uint8_t)(status >> 16);
    ack[4] = (uint8_t)(status >> 24);
    bus_send(CMD_ALT_ZONE_ACK, 0, ack, sizeof(ack));
}

static void zone_post_ack_show_ui(uint32_t gen, int mode, int status)
{
    int have_ui, pending, resume;
    const char *last_url = NULL;
    if (!alt_user_enable_get() || mode != alt_zone_mode_get() || status == ALT_CMD_SUPERSEDED)
        return;

    resume = alt_resume_needed(gen);
    if (status && !resume) return;
    pthread_mutex_lock(&g_alt_ui_lock);
    have_ui = (g_alt_ui_started_gen == gen);
    pending = g_alt_ui_pending_gen == gen && g_alt_ui_pending_seq == g_alt_ui_intent_seq;
    if (g_alt_ui_pending_gen == gen && g_alt_ui_pending_url)
        last_url = g_alt_ui_pending_url;
    else if (g_alt_ui_accepted_gen == gen && g_alt_ui_accepted_url)
        last_url = g_alt_ui_accepted_url;
    pthread_mutex_unlock(&g_alt_ui_lock);
    /* A zone change supersedes a queued resume before the worker can send
     * it. Even if the map-only URL is identical across zones, its pre-stop
     * acceptance cannot restore the scene. A failed resize must not strand
     * the user on a stopped map either. */
    if (resume) {
        if (!pending) {
            int rc = alt_show_ui_for_mode(gen, mode, "map-visible");
            if (rc && rc != ALT_CMD_SUPERSEDED) alt_resume_failed(gen);
        }
        return;
    }
    if (!have_ui)
        return;

    /* Re-assert showUI whenever nothing was accepted yet, the URL changes, OR
     * fullscreen wants a non-automatic card position (Left/Center): in iOS
     * CarPlaySupport, viewDidLayoutSubviews replaces the auto-created layout
     * (showETAWithTurnCard=1) with initWithLayout: (flag 0) unless
     * setLayoutOverride: mutates it from the automatic position (#212). */
    const char *want_url = alt_cluster_url_for_mode(mode);
    if (!last_url || alt_show_ui_needs_auto_prime(mode, want_url) ||
        strcmp(want_url, last_url))
        (void)alt_show_ui_for_mode(gen, mode, "viewArea-ack");
}

/* SDK completion runs on libairplay's HTTP-client thread; pending cancellation
 * or synchronous send failure completes on the producer/command worker.
 * bus_send is mutex-backed/thread-safe for all these callers. */
static void zone_cmd_done(int status, void *resp, void *ctx)
{
    uintptr_t packed = (uintptr_t)ctx;
    int mode = (int)(packed & 3U);
    uint32_t gen = (uint32_t)(packed >> 2);
    (void)resp;
    if (!gen || !alt_generation_is_current(gen)) {
        LOG_INFO(LOG_MODULE,
                 "updateViewArea stale ack dropped: mode=%d gen=%u status=%d%s",
                 mode, (unsigned)gen, status, ap_status(status));
        return;
    }
    LOG_INFO(LOG_MODULE, "updateViewArea ack: mode=%d gen=%u status=%d%s",
             mode, (unsigned)gen, status, ap_status(status));
    zone_send_ack(mode, status);
    zone_post_ack_show_ui(gen, mode, status);
}

static void initial_zone_cmd_done(int status, void *resp, void *ctx)
{
    uintptr_t packed = (uintptr_t)ctx;
    int mode = (int)(packed & 3U);
    uint32_t gen = (uint32_t)(packed >> 2);
    (void)resp;
    if (!gen || !alt_generation_is_current(gen))
        return;
    LOG_INFO(LOG_MODULE, "initial updateViewArea ack: mode=%d gen=%u status=%d%s",
             mode, (unsigned)gen, status, ap_status(status));
    zone_post_ack_show_ui(gen, mode, status);
}

static uint32_t alt_generation_snapshot(void *session, uint32_t *active_out)
{
    uint32_t active = 0;
    uint32_t match = 0;
    pthread_mutex_lock(&alt_lock);
    if (g_alt_session) {
        altslot_t *s = alt_slot_find_generation(g_alt_session,
                                                g_alt_session_gen);
        if (s && s->threadCreated && !s->threadExited &&
            !s->closing && !s->stop) {
            active = g_alt_session_gen;
            if (!session || g_alt_session == session)
                match = active;
        }
    }
    pthread_mutex_unlock(&alt_lock);
    if (active_out)
        *active_out = active;
    return match;
}

static uint32_t alt_generation_for_session(void *session)
{
    return alt_generation_snapshot(session, NULL);
}

static int alt_generation_is_current(uint32_t gen)
{
    return gen != 0 && alt_generation_for_session(NULL) == gen;
}

/* Acquire a retained live altScreen session. Stock 210
 * AirPlayReceiverSessionSendCommand@0x28460 dereferences session+704 at 0x28468,
 * before its own conditional CFRetain at 0x28548. Retain while holding alt_lock,
 * then DROP the lock for the stock call: a wedged HTTP client can no longer pin
 * TEARDOWN behind alt_lock, while the external retain prevents session UAF.
 * Returns the retained target, or NULL if no active session/shipper. */
static void *alt_retain_session_for_gen(uint32_t gen)
{
    void *sess = NULL;
    pthread_mutex_lock(&alt_lock);
    /* gen==0: Java/BAP/dio command — deliberately targets the current session.  gen>0:
     * receiver-owned command — additionally require g_alt_session_gen to still equal it,
     * checked HERE under alt_lock right before the call, so a supersede between a caller's
     * owner check and this send cannot leak the command into the NEW session.
     *
     * R3: also require an in-use slot with a created, not-exited receiver — g_alt_session
     * can momentarily dangle if a stock session is freed without a TearDown that clears it;
     * this avoids sess_sendcmd on a stale pointer (use-after-free). */
    if (sess_sendcmd && cf_ret && cf_rel && g_alt_session &&
        (gen == 0 || g_alt_session_gen == gen)) {
        altslot_t *s = alt_slot_find_generation(g_alt_session,
                                                g_alt_session_gen);
        if (s && s->threadCreated && !s->threadExited &&
            !s->closing && !s->stop) {
            sess = cf_ret(g_alt_session);
        }
    }
    pthread_mutex_unlock(&alt_lock);
    return sess;
}

static int alt_send_locked_for_gen(uint32_t gen, void *cmd, void *completion, void *ctx)
{
    int rc = kUnsupportedErr;
    void *sess = alt_retain_session_for_gen(gen);
    if (sess) {
        rc = sess_sendcmd(sess, cmd, completion, ctx);
        cf_rel(sess);
    }
    return rc;
}

#include "command_worker.h"

/* Build and ship one of the three predeclared view-area indexes. */
static int zone_send_mode(uint32_t gen, int mode, int dur, void *completion)
{
    int index, rc = kNoMemoryErr;
    void *params = NULL, *cmd = NULL, *adj = NULL, *pk = NULL, *ak = NULL;

    if (!gen) gen = alt_generation_for_session(NULL);
    if (!gen) return kUnsupportedErr; /* callback context and queued command use one snapshot */

    if (mode == ALT_ZONE_SPORTSCREEN) index = 1;
    else if (mode == ALT_ZONE_CLASSICSCREEN) index = 2;
    else { mode = ALT_ZONE_FULLSCREEN; index = 0; }
    if (cf_init() != 1 || !cf_dictm || !dict_keycb || !dict_valcb ||
        !cf_dictset || !cf_str || !cf_dictseti || !cf_arrm || !arr_cb ||
        !cf_arrappi64) {
        LOG_ERROR(LOG_MODULE, "updateViewArea: CF symbols unresolved");
        return kUnsupportedErr;
    }

    params = cf_dictm(0, 0, dict_keycb, dict_valcb);
    cmd = cf_dictm(0, 0, dict_keycb, dict_valcb);
    adj = cf_arrm(0, mode == ALT_ZONE_FULLSCREEN ? 0 : 1, arr_cb);
    if (params && cmd && adj) {
        if (set_str(params, "uuid", CLUSTER_DISPLAY_UUID) != 0 ||
            set_i64(params, "viewAreaIndex", index) != 0 ||
            set_i64(params, "animationDurationMillis", dur) != 0 ||
            (mode != ALT_ZONE_FULLSCREEN && cf_arrappi64(adj, 0) != 0)) goto done;
        ak = cf_str(0, "adjacentViewAreas", CFENC_UTF8);
        if (!ak) goto done;
        cf_dictset(params, ak, adj);
        if (set_str(cmd, "type", "updateViewArea") != 0) goto done;
        pk = cf_str(0, "params", CFENC_UTF8);
        if (!pk) goto done;
        cf_dictset(cmd, pk, params);
        uintptr_t packed = (((uintptr_t)(gen & 0x3FFFFFFFU)) << 2) |
                           (uintptr_t)(mode & 3);
        rc = alt_send_async_for_gen_key(gen, cmd, completion,
                                    completion ? (void *)packed : NULL, ALT_COMMAND_VIEW_AREA);
        LOG_INFO(LOG_MODULE,
                 "updateViewArea ship mode=%s index=%d adjacent=%s dur=%dms rc=%d%s",
                 alt_zone_name(mode), index,
                 mode == ALT_ZONE_FULLSCREEN ? "[]" : "[0]", dur, rc, ap_status(rc));
    }
done:
    if (ak && cf_rel) cf_rel(ak);
    if (pk && cf_rel) cf_rel(pk);
    if (adj && cf_rel) cf_rel(adj);
    if (params && cf_rel) cf_rel(params);
    if (cmd && cf_rel) cf_rel(cmd);
    return rc;
}

static void zone_on_cmd(uint16_t type, uint8_t flags, const uint8_t *payload, uint32_t len, void *ctx)
{
    (void)type; (void)flags; (void)ctx;
    if (!payload || len < 1) return;
    int mode = payload[0] == ALT_ZONE_SPORTSCREEN ? ALT_ZONE_SPORTSCREEN
        : (payload[0] == ALT_ZONE_CLASSICSCREEN
            ? ALT_ZONE_CLASSICSCREEN : ALT_ZONE_FULLSCREEN);
    int dur = (len >= 3) ? (payload[1] | (payload[2] << 8)) : 250;
    int rc;
    uint32_t gen;

    /* Cache even before the RTSP session exists. The first IDR will apply the
     * latest Audi mode, making fast reconnect and pre-session View presses safe. */
    alt_zone_mode_set(mode);
    gen = alt_generation_for_session(NULL);
    rc = zone_send_mode(gen, mode, dur, (void *)zone_cmd_done);
    if (rc != 0 && (!gen || alt_generation_is_current(gen))) {
        zone_send_ack(mode, rc); /* no async completion on sync failure */
        if (gen) zone_post_ack_show_ui(gen, mode, rc);
    }
}

/* ════════════════════════════════════════════════════════════════════════════
 * MHI3-ported session commands — same {type,params}+SendCommand pattern as
 * the zone switch, so factored into one shipper.  Each targets the cluster
 * (CLUSTER_DISPLAY_UUID).
 *
 * NOTE: changeMapZoomLevel is a SEMANTIC command (zoomDirection int), NOT a HID
 * report — it zooms the map deterministically regardless of input focus, unlike
 * the knob (whose rotation the CarPlay UI interprets contextually).
 * RE recipes (MHI3 450, keys verified): changeMapZoomLevel{uuid,zoomDirection}.
 * ════════════════════════════════════════════════════════════════════════════ */

/* logging completion — confirmation for the fire-and-relay commands.  ctx = the
 * (static-literal) command type, so it stays valid until the async reply. */
static void alt_cmd_done(int status, void *resp, void *ctx)
{
    (void)resp;
    const char *type = ctx ? (const char *)ctx : "?";
    LOG_INFO(LOG_MODULE, "session command '%s' ack: status=%d%s", type, status, ap_status(status));

}

static int alt_resume_needed(uint32_t gen)
{
    int resume;
    pthread_mutex_lock(&g_alt_cmd_lock);
    resume = gen && g_alt_resume_gen == gen && !g_alt_map_hidden;
    pthread_mutex_unlock(&g_alt_cmd_lock);
    return resume;
}

/* A queued stop is not proof the phone stopped. Suppress recovery traffic
 * only after its ACK. A late reply cannot affect a subsequent tab switch. */
static void alt_stopui_done(int status, void *resp, void *ctx)
{
    uint32_t token = (uint32_t)(uintptr_t)ctx;
    (void)resp;
    pthread_mutex_lock(&g_alt_cmd_lock);
    if (g_alt_map_hidden && g_alt_stop_gen && g_alt_stop_token == token) {
        g_alt_stop_acked = status == 0;
        if (status) g_alt_stop_gen = 0;
    }
    pthread_mutex_unlock(&g_alt_cmd_lock);
    LOG_INFO(LOG_MODULE, "alt: stopUI token=%u status=%d%s", token, status, ap_status(status));
}

/* Preserve one wake-up if the queue was full when the driver returned.
 * The worker calls this after retiring an item. Also try on the producer
 * in case the worker already drained the queue before we armed the retry. */
static void alt_resume_flush(void)
{
    uint32_t gen = 0;
    pthread_mutex_lock(&g_alt_cmd_lock);
    if (g_alt_resume_deferred && g_alt_commands.count < ALT_COMMAND_CAPACITY) {
        gen = g_alt_resume_gen;
        g_alt_resume_deferred = 0;
    }
    pthread_mutex_unlock(&g_alt_cmd_lock);
    if (gen && alt_generation_is_current(gen)) {
        int rc = alt_show_ui_for_mode(gen, alt_zone_mode_get(), "map-visible");
        if (rc && rc != ALT_CMD_SUPERSEDED) {
            pthread_mutex_lock(&g_alt_cmd_lock);
            if (gen == g_alt_resume_gen) g_alt_resume_failed = 1;
            pthread_mutex_unlock(&g_alt_cmd_lock);
        }
    }
}

static void alt_resume_failed(uint32_t gen)
{
    pthread_mutex_lock(&g_alt_cmd_lock);
    if (gen && gen == g_alt_resume_gen) {
        if (!g_alt_resume_retried) {
            g_alt_resume_retried = g_alt_resume_deferred = 1;
        } else {
            g_alt_resume_failed = 1; /* allow the next explicit LVDS report */
        }
    }
    pthread_mutex_unlock(&g_alt_cmd_lock);
    alt_resume_flush();
}

/* showUI passes a ring token in ctx (heap-free, full 32-bit gen + 64-bit intent_seq).
 * Accepted state is recorded ONLY on status==0 here (queue admission is tracked
 * separately in pending_*). When chain_followup is set (Step 1 primed automatic
 * Right for #212), an accepted ACK ships Step 2 (wanted Left/Center) if intent_seq
 * is still current; a non-superseded Step 1 failure falls back directly to wanted
 * once (chain=0) so initialURL=Right never strands a Left/Center preference. */
static void alt_showui_done(int status, void *resp, void *ctx)
{
    uint32_t token = (uint32_t)(uintptr_t)ctx;
    alt_showui_ctx_t info;
    int valid = 0;
    (void)resp;
    memset(&info, 0, sizeof(info));
    if (token) {
        pthread_mutex_lock(&g_alt_ui_lock);
        alt_showui_ctx_t *slot = &g_alt_ui_ring[token % ALT_UI_CTX_SLOTS];
        if (slot->token == token) {
            info = *slot;
            valid = 1;
            if (g_alt_ui_pending_token == token) {
                g_alt_ui_pending_token = 0;
                g_alt_ui_pending_gen = 0;
                g_alt_ui_pending_url = NULL;
                g_alt_ui_pending_chain = 0;
                g_alt_ui_pending_seq = 0;
            }
            /* Track what URL the phone actually accepted (monotonic by token per
             * generation) even if our desired intent advanced while in flight,
             * so a subsequent viewArea-ack sees the real phone URL and corrects it. */
            if (status == 0 && info.gen && info.url &&
                (info.gen != g_alt_ui_accepted_gen ||
                 (int32_t)(token - g_alt_ui_accepted_token) > 0)) {
                g_alt_ui_accepted_gen = info.gen;
                g_alt_ui_accepted_token = token;
                g_alt_ui_accepted_url = info.url;
            }
        }
        pthread_mutex_unlock(&g_alt_ui_lock);
    }
    LOG_INFO(LOG_MODULE, "session command 'showUI' ack: gen=%u chain=%d status=%d%s",
             (unsigned)info.gen, info.chain_followup, status, ap_status(status));
    if (valid && info.gen && status != ALT_CMD_SUPERSEDED) {
        int resumed = 0, retry = 0;
        pthread_mutex_lock(&g_alt_cmd_lock);
        if (!g_alt_map_hidden && g_alt_resume_gen == info.gen &&
            info.intent_seq == g_alt_cmd_ui_seq) {
            if (status == 0) {
                g_alt_resume_gen = 0;
                g_alt_resume_deferred = g_alt_resume_failed = 0;
                resumed = 1;
            } else if (!info.chain_followup) {
                /* The ETA prime already has its own fallback below. Bound an
                 * ordinary resume retry to one per visible edge. */
                retry = 1;
            }
        }
        pthread_mutex_unlock(&g_alt_cmd_lock);
        if (resumed && alt_generation_is_current(info.gen))
            (void)alt_request_cluster_idr(info.gen, "showUI-accepted");
        if (retry) alt_resume_failed(info.gen);
    }
    if (!valid || !info.chain_followup || status == ALT_CMD_SUPERSEDED)
        return;
    if (!info.gen || !alt_generation_is_current(info.gen) ||
        !alt_user_enable_get() || alt_zone_mode_get() != ALT_ZONE_FULLSCREEN)
        return;
    if (alt_ui_intent_get() != info.intent_seq)
        return;
    const char *want_url = alt_cluster_url_for_mode(ALT_ZONE_FULLSCREEN);
    if (!alt_show_ui_needs_auto_prime(ALT_ZONE_FULLSCREEN, want_url))
        return;
    int rc = alt_show_ui_url(info.gen, ALT_ZONE_FULLSCREEN, want_url,
                             status == 0 ? "eta-settle" : "eta-prime-fallback",
                             0, info.intent_seq);
    if (rc == kNoResourcesErr) {
        pthread_mutex_lock(&g_alt_ui_lock);
        if (g_alt_ui_intent_seq == info.intent_seq) {
            g_alt_ui_retry_gen = info.gen;
            g_alt_ui_retry_seq = info.intent_seq;
        }
        pthread_mutex_unlock(&g_alt_ui_lock);
    }
}

static void alt_ui_flush_deferred_retry(void)
{
    alt_resume_flush();
    uint32_t gen = 0;
    uint64_t seq = 0;
    pthread_mutex_lock(&g_alt_ui_lock);
    if (g_alt_ui_retry_gen) {
        gen = g_alt_ui_retry_gen;
        seq = g_alt_ui_retry_seq;
        g_alt_ui_retry_gen = 0;
        g_alt_ui_retry_seq = 0;
    }
    pthread_mutex_unlock(&g_alt_ui_lock);
    if (!gen || !alt_generation_is_current(gen) || !alt_user_enable_get() ||
        alt_zone_mode_get() != ALT_ZONE_FULLSCREEN || alt_ui_intent_get() != seq)
        return;
    const char *want_url = alt_cluster_url_for_mode(ALT_ZONE_FULLSCREEN);
    if (!alt_show_ui_needs_auto_prime(ALT_ZONE_FULLSCREEN, want_url))
        return;
    int rc = alt_show_ui_url(gen, ALT_ZONE_FULLSCREEN, want_url, "eta-retry", 0, seq);
    if (rc == kNoResourcesErr) {
        pthread_mutex_lock(&g_alt_ui_lock);
        if (g_alt_ui_intent_seq == seq) {
            g_alt_ui_retry_gen = gen;
            g_alt_ui_retry_seq = seq;
        }
        pthread_mutex_unlock(&g_alt_ui_lock);
    }
}

/* new params dict (uuid preset when wantUuid); NULL if CF syms not ready. */
static void *alt_params_new(int wantUuid)
{
    if (cf_init() != 1 ||
        !cf_dictm || !dict_keycb || !dict_valcb || !cf_dictset || !cf_str || !cf_dictseti)
        return NULL;
    void *p = cf_dictm(0, 0, dict_keycb, dict_valcb);
    if (p && wantUuid && set_str(p, "uuid", CLUSTER_DISPLAY_UUID) != 0) {
        if (cf_rel) cf_rel(p);
        return NULL; /* never send a cluster command with no display address */
    }
    return p;
}

static int alt_ship_show_ui(uint32_t gen, int mode, const char *url, void *params,
                            int chain_followup, uint64_t intent_seq) {
    if (!params)
        return kNoMemoryErr;
    int rc = kNoMemoryErr;
    uint32_t token = 0;
    void *cmd = cf_dictm(0, 0, dict_keycb, dict_valcb), *pk = NULL;
    if (cmd) {
        if (set_str(cmd, "type", "showUI") != 0) goto done;
        pk = cf_str(0, "params", CFENC_UTF8);
        if (!pk) goto done;
        cf_dictset(cmd, pk, params);
        pthread_mutex_lock(&g_alt_ui_lock);
        token = ++g_alt_ui_next_token;
        if (!token) token = ++g_alt_ui_next_token;
        alt_showui_ctx_t *slot = &g_alt_ui_ring[token % ALT_UI_CTX_SLOTS];
        slot->token = token;
        slot->gen = gen;
        slot->mode = mode;
        slot->chain_followup = chain_followup ? 1 : 0;
        slot->intent_seq = intent_seq;
        slot->url = url;
        g_alt_ui_started_gen = gen;
        g_alt_ui_pending_token = token;
        g_alt_ui_pending_gen = gen;
        g_alt_ui_pending_url = url;
        g_alt_ui_pending_chain = chain_followup ? 1 : 0;
        g_alt_ui_pending_seq = intent_seq;
        pthread_mutex_unlock(&g_alt_ui_lock);

        rc = alt_send_async_for_gen_key_seq(gen, cmd, (void *)alt_showui_done,
                                            (void *)(uintptr_t)token,
                                            ALT_COMMAND_SHOW_UI, intent_seq);
        if (rc != 0) {
            pthread_mutex_lock(&g_alt_ui_lock);
            if (g_alt_ui_pending_token == token) {
                g_alt_ui_pending_token = 0;
                g_alt_ui_pending_gen = 0;
                g_alt_ui_pending_url = NULL;
                g_alt_ui_pending_chain = 0;
                g_alt_ui_pending_seq = 0;
            }
            pthread_mutex_unlock(&g_alt_ui_lock);
        }
        LOG_INFO(LOG_MODULE, "session cmd 'showUI' %s gen=%u chain=%d rc=%d%s",
                 rc == ALT_CMD_SUPERSEDED ? "superseded" : "shipped",
                 (unsigned)gen, chain_followup ? 1 : 0, rc, ap_status(rc));
    }
done:
    if (pk && cf_rel) cf_rel(pk);
    if (cmd && cf_rel) cf_rel(cmd);
    if (cf_rel)
        cf_rel(params);
    return rc;
}

/* ship {type, params} with the logging completion; consumes (releases) params. */
static int alt_ship_seq(uint32_t gen, const char *type, void *params, uint64_t seq) {
    if (!params)
        return kNoMemoryErr;
    int rc = kNoMemoryErr;
    void *cmd = cf_dictm(0, 0, dict_keycb, dict_valcb), *pk = NULL;
    if (cmd) {
        if (set_str(cmd, "type", type) != 0) goto done;
        pk = cf_str(0, "params", CFENC_UTF8);
        if (!pk) goto done;
        cf_dictset(cmd, pk, params);
        unsigned key = !strcmp(type, "showUI")         ? ALT_COMMAND_SHOW_UI
                       : !strcmp(type, "stopUI")       ? ALT_COMMAND_STOP_UI
                       : !strcmp(type, "setNightMode") ? ALT_COMMAND_NIGHT_MODE
                                                       : ALT_COMMAND_GENERIC;
        if (key == ALT_COMMAND_STOP_UI)
            rc = alt_send_async_for_gen_key_seq(gen, cmd, (void *)alt_stopui_done, NULL, key, seq);
        else if (!strcmp(type, "showUI"))
            rc = alt_send_async_for_gen_key_seq(gen, cmd, (void *)alt_showui_done,
                                                NULL, key, seq);
        else
            rc = alt_send_async_for_gen_key_seq(gen, cmd, (void *)alt_cmd_done,
                                                (void *)type, key, seq);
        LOG_INFO(LOG_MODULE, "session cmd '%s' %s gen=%u rc=%d%s", type,
                 rc == ALT_CMD_SUPERSEDED ? "superseded" : "shipped",
                 (unsigned)gen, rc, ap_status(rc));
    }
done:
    if (pk && cf_rel) cf_rel(pk);
    if (cmd && cf_rel) cf_rel(cmd);
    if (cf_rel)
        cf_rel(params);
    return rc;
}

static int alt_ship(uint32_t gen, const char *type, void *params) {
    return alt_ship_seq(gen, type, params, 0);
}

/* Stock 210's SetNightMode command has no display UUID, so CarKit applies it
 * to the primary screen and to secondary screens which do NOT advertise a
 * per-display nightMode.  Our cluster does advertise that key, therefore the
 * same command must be repeated with its UUID.  Match Apple's SDK
 * (AirPlayReceiverSession.c) by sending a CFBoolean when resolved (set_bool
 * falls back to set_i64 otherwise, which _carEndpoint_setNightMode accepts). */
static int alt_send_cluster_night_mode_seq(uint32_t gen, int night, const char *reason,
                                           uint64_t seq)
{
    void *p = alt_params_new(1);
    int rc;
    if (!p) {
        LOG_WARN(LOG_MODULE,
                 "alt: cluster nightMode=%d build failed (params) gen=%u reason=%s seq=%llu",
                 night ? 1 : 0, (unsigned)gen, reason ? reason : "?", (unsigned long long)seq);
        return kNoMemoryErr;
    }
    if (set_bool(p, "nightMode", night ? 1 : 0) != 0) {
        cf_rel(p);
        LOG_WARN(LOG_MODULE,
                 "alt: cluster nightMode=%d build failed (set_bool) gen=%u reason=%s seq=%llu",
                 night ? 1 : 0, (unsigned)gen, reason ? reason : "?", (unsigned long long)seq);
        return kNoMemoryErr;
    }
    rc = alt_ship_seq(gen, "setNightMode", p, seq);
    if (rc == 0 || rc == ALT_CMD_SUPERSEDED)
        LOG_INFO(LOG_MODULE,
                 "alt: cluster nightMode=%d gen=%u uuid=%s reason=%s seq=%llu rc=%d%s",
                 night ? 1 : 0, (unsigned)gen, CLUSTER_DISPLAY_UUID,
                 reason ? reason : "?", (unsigned long long)seq, rc, ap_status(rc));
    else
        LOG_WARN(LOG_MODULE,
                 "alt: cluster nightMode=%d gen=%u uuid=%s reason=%s seq=%llu rc=%d%s",
                 night ? 1 : 0, (unsigned)gen, CLUSTER_DISPLAY_UUID,
                 reason ? reason : "?", (unsigned long long)seq, rc, ap_status(rc));
    return rc;
}

/* Snapshot (nightMode, g_alt_night_seq) under advert_lock and enqueue without
 * nesting locks.  g_alt_cmd_night_seq inside g_alt_cmd_lock rejects any stale
 * snapshot (so a racing first-IDR can never overwrite or flash behind a newer
 * SetNightMode).  Re-checks up to 8 times if g_alt_night_seq advanced past the
 * submitted/watermarked sequence (e.g. concurrent /info seeding). */
static int alt_night_sync(uint32_t gen, const char *reason)
{
    int rc;
    int attempts = 0;
    if (!gen) {
        gen = alt_generation_for_session(NULL);
        if (!gen)
            return kUnsupportedErr;
    }
    for (;;) {
        uint64_t seq = 0, after = 0, wm = 0;
        int night = alt_night_mode_snapshot(&seq);
        rc = alt_send_cluster_night_mode_seq(gen, night, reason, seq);
        if (rc == ALT_CMD_SUPERSEDED) {
            if (!alt_command_night_watermark(gen, &wm))
                return kUnsupportedErr;
            (void)alt_night_mode_snapshot(&after);
            if (after <= wm)
                return 0;
        } else if (rc != 0) {
            return rc;
        } else {
            (void)alt_night_mode_snapshot(&after);
            if (after == seq)
                return 0;
            /* Read watermark before re-sampling seq so after <= wm is exact. */
            if (!alt_command_night_watermark(gen, &wm))
                return kUnsupportedErr;
            (void)alt_night_mode_snapshot(&after);
            if (after <= wm)
                return 0;
        }
        if (++attempts >= 8) {
            LOG_WARN(LOG_MODULE,
                     "alt: cluster nightMode sync lag after %d attempts gen=%u reason=%s seq=%llu cur=%llu",
                     attempts, (unsigned)gen, reason ? reason : "?",
                     (unsigned long long)seq, (unsigned long long)after);
            return kWouldBlockErr;
        }
    }
}

/* This is a proven LD_PRELOAD boundary seam: MU1316 dio_manager imports and
 * calls AirPlayReceiverSessionSetNightMode at 0x155898 with
 * (session, requestedNightMode, NULL, NULL).  SDK signature takes Boolean
 * (uint8_t).  Preserve stock/main-screen behaviour and mirror the same state to
 * the UUID-addressed cluster display.  The initial value is already seeded from
 * stock /info; any pre-session call is also retained and replayed at the first
 * stream-111 IDR, after g_alt_session becomes valid. */
typedef int (*fn_sess_set_night_t)(void *, uint8_t, void *, void *);
HOOK_EXPORT int AirPlayReceiverSessionSetNightMode(void *session, uint8_t night,
                                       void *completion, void *context)
{
    static fn_sess_set_night_t real;
    fn_sess_set_night_t fn = __atomic_load_n(&real, __ATOMIC_ACQUIRE);
    int rc;
    int clusterRc = kUnsupportedErr;
    uint8_t night_val = night ? 1u : 0u;
    uint32_t active_gen = 0, sess_gen = 0;
    int committed = 0;

    if (!fn) {
        fn = (fn_sess_set_night_t)dlsym(RTLD_NEXT,
                                        "AirPlayReceiverSessionSetNightMode");
        if (fn)
            __atomic_store_n(&real, fn, __ATOMIC_RELEASE);
    }
    if (!fn) {
        LOG_ERROR(LOG_MODULE, "SetNightMode real==NULL");
        return kBadReferenceErr;
    }

    if (session != NULL) {
        sess_gen = alt_generation_snapshot(session, &active_gen);
        pthread_mutex_lock(&advert_lock);
        int own_session = (g_advert_session == session) ||
                          (g_advert_session == NULL && active_gen == 0);
        if (own_session && sess_gen == 0) {
            /* Pre-session call: retain immediately so /info and first-IDR observe it
             * even if stock SendCommand is not yet ready or runs concurrently. */
            g_alt_night_mode = night_val ? 1 : 0;
            g_alt_night_dio_session = session;
            ++g_alt_night_seq;
            committed = 1;
        }
        pthread_mutex_unlock(&advert_lock);
    }
    rc = fn(session, night_val, completion, context);
    if (rc == 0 && session != NULL) {
        uint32_t gen = alt_generation_for_session(session);
        if (gen != 0) {
            int sync_ok = 0;
            /* Only commit/sync if no newer session took g_advert_session; for live
             * sessions (not yet committed), commit only after stock succeeded. */
            pthread_mutex_lock(&advert_lock);
            if (g_advert_session == NULL || g_advert_session == session) {
                if (!committed) {
                    g_alt_night_mode = night_val ? 1 : 0;
                    g_alt_night_dio_session = session;
                    ++g_alt_night_seq;
                }
                sync_ok = 1;
            }
            pthread_mutex_unlock(&advert_lock);
            if (sync_ok && env_on("ALTSCREEN_HANDLE_ALT"))
                clusterRc = alt_night_sync(gen, "dio-update");
        }
    } else if (rc != 0 && sess_gen != 0) {
        LOG_WARN(LOG_MODULE,
                 "AirPlayReceiverSessionSetNightMode stock failed night=%u stock_rc=%d%s; skipping cluster sync",
                 (unsigned)night_val, rc, ap_status(rc));
    }

    LOG_INFO(LOG_MODULE,
             "AirPlayReceiverSessionSetNightMode night=%u stock_rc=%d%s cluster_rc=%d%s",
             (unsigned)night_val, rc, ap_status(rc), clusterRc, ap_status(clusterRc));
    return rc; /* a cluster-only failure must never break stock main CarPlay */
}

/* Steering-wheel MapScale -> cluster-only map zoom.
 *
 * Live testing proved that a virtual HID knob, even with displayUUID set to the
 * cluster UUID, moves only the main CarPlay UI. iOS 26.6 has a separate semantic
 * path for the instrument cluster: DashBoard matches params.uuid against the
 * cluster display hardwareIdentifier, reads params.zoomDirection, and emits a
 * CRSUIClusterZoomAction. Its wire values are 0=zoom in and nonzero=zoom out.
 *
 * Keep command id 0x0110 so the Java code already running on the HU continues to
 * work without a Java restart. Old Java sends two bytes [step,0]; the second byte
 * is deliberately ignored. A rare accumulated BAP delta (for example -2) is
 * accumulated as bounded pending intent. The shared worker paces semantic
 * actions, drops an old unsent direction on reversal, and never replays stale
 * zoom into a new generation. iOS still owns the actual map animation. */
static void zoom_on_cmd(uint16_t type, uint8_t flags, const uint8_t *payload, uint32_t len,
                        void *ctx) {
    int step, rc;
    (void)type;
    (void)flags;
    (void)ctx;
    if (!payload || len < 1)
        return;
    step = (int)(int8_t)payload[0];
    if (!step)
        return;
    if (env_on("ALTSCREEN_ZOOM_INVERT"))
        step = -step;
    rc = alt_command_zoom(0, step);
    LOG_INFO(LOG_MODULE, "cluster zoom step=%d scheduled rc=%d%s uuid=%s", step, rc,
             ap_status(rc), CLUSTER_DISPLAY_UUID);
}

/* Stock 210 AirPlayReceiverSessionForceKeyFrame sends only
 * {type:"forceKeyFrame"}. iOS 26.6 then falls back to the primary screen stream.
 * Its command handler selects the requested screen through params["uuid"], so
 * build the generic command ourselves and target the
 * cluster UUID explicitly. This request intentionally has no completion callback:
 * recovery is proven by observing an actual type-5 NAL, and retaining a callback
 * for every retry would grow stock 210's asynchronous response queue. */
static int alt_send_cluster_idr_raw(uint32_t gen, const char *reason)
{
    void *p = alt_params_new(1);
    void *cmd = NULL;
    void *pk = NULL;
    int rc = kNoMemoryErr;
    if (!p) return kNoMemoryErr;
    cmd = cf_dictm(0, 0, dict_keycb, dict_valcb);
    if (cmd) {
        if (set_str(cmd, "type", "forceKeyFrame") != 0) goto done;
        pk = cf_str(0, "params", CFENC_UTF8);
        if (!pk) goto done;
        cf_dictset(cmd, pk, p);
        rc = alt_send_async_for_gen_key(gen, cmd, NULL, NULL, ALT_COMMAND_IDR);
    }
done:
    if (pk && cf_rel) cf_rel(pk);
    if (cmd && cf_rel) cf_rel(cmd);
    if (cf_rel) cf_rel(p);
    LOG_INFO(LOG_MODULE,
             "alt: cluster forceKeyFrame uuid=%s reason=%s rc=%d%s",
             CLUSTER_DISPLAY_UUID, reason ? reason : "?", rc, ap_status(rc));
    return rc;
}

static int alt_request_cluster_idr(uint32_t gen,const char *reason)
{
    if (alt_qemu_capture_only()) return alt_send_cluster_idr_raw(gen, reason);
    unsigned kind=ALT_KEYFRAME_RECOVERY;
    if(reason && !strcmp(reason,"stream-start"))kind=ALT_KEYFRAME_START;
    else if(reason && !strcmp(reason,"showUI-accepted"))kind=ALT_KEYFRAME_UI;
    if(!altav_keyframe_permit(gen,kind))return 0; /* coalesced, not a transport failure */
    return alt_send_cluster_idr_raw(gen,reason);
}

/* Apply the latest Audi fullscreen/smallscreen state once the 111 stream is live. The
 * Java command may have arrived before g_alt_session existed; alt_zone_mode_get()
 * intentionally preserves it across that window. */
static void alt_kick_viewarea(uint32_t gen)
{
    int mode = alt_zone_mode_get();
    int rc = zone_send_mode(gen, mode, 0, (void *)initial_zone_cmd_done);
    LOG_INFO(LOG_MODULE, "alt: initial updateViewArea mode=%s rc=%d%s",
             alt_zone_name(mode), rc, ap_status(rc));
}

/* Cluster scene URL (DashBoard -[DBInstrumentClusterURLHandler applySettingsForClusterURL:
 * toSceneSettings:], iOS 26.6 23G71; same keys in iOS 27 24A5418b):
 *   path  maps:/car/instrumentcluster                 -> itemType 3 (map + system cards)
 *         maps:/car/instrumentcluster/map             -> itemType 1 (map only)
 *         maps:/car/instrumentcluster/instructioncard -> itemType 2 (card only)
 *   query showETA / showSpeedLimit / showCompass (Maps branch, iOS 26.6 and 27;
 *           reverified 2026-09-30, docs/cluster-and-rgi/CARPLAY_SPEED_LIMIT.md):
 *           yes|1 -> enabled(1), no|0 -> disabled(2), user -> userPreference(3),
 *           anything else -> disabled; key names are case-sensitive, values are not;
 *           every one defaults to disabled(2) when the key is absent
 *         maneuverLayout=topAligned|leftAligned|rightAligned -> layoutJustification 1|2|3
 *         (any other value, e.g. "no", leaves the justification unset = 0)
 * The CarPlaySupport card controller (CPSInstrumentClusterCardViewController)
 * draws ETA + turn card for third-party apps in ONE platter: layout 1 = centred column
 * (turn card top, ETA bottom), 2/3 = column at the left/right edge of the safe area.
 * Apple Maps reads the same scene settings. With cards and ETA hidden, explicit
 * topAligned adds no client insets. Auto can choose a side layout that still reserves
 * platter width: ETA hiding targets the parent view, while the inset gate checks
 * the child contentView, which trip updates can unhide (26.6 / 27.0 static analysis).
 * The normal protocol is app -> suggestUI{urls:[...]} -> HU chooses -> showUI{uuid,url};
 * stock 210 has no policy layer, so we choose: when the 111 stream first becomes
 * decodable, after an accepted view-area switch when the URL changes, and on every
 * RGI edge from Java (CMD_ALT_RGI is the runtime switch).
 *   Cards visible -> map + cards, ETA on; fullscreen uses the user's layout,
 *                    compact zones use topAligned.
 *   Hide cards when RGI is active -> /map = itemType 1 (map only), ETA off,
 *              topAligned in every zone. The root URL is "anyContent" and Maps keeps
 *              drawing its turn card + ETA there even with showETA=no (seen 2026-09-19);
 *              maneuvers and ETA come from BAP/KDK. */
#define ALT_CLUSTER_URL_RGI_OFF_LEFT   "maps:/car/instrumentcluster?showETA=yes&maneuverLayout=leftAligned&showSpeedLimit=no"
#define ALT_CLUSTER_URL_RGI_OFF_CENTER "maps:/car/instrumentcluster?showETA=yes&maneuverLayout=topAligned&showSpeedLimit=no"
#define ALT_CLUSTER_URL_RGI_OFF_RIGHT  "maps:/car/instrumentcluster?showETA=yes&maneuverLayout=rightAligned&showSpeedLimit=no"
#define ALT_CLUSTER_URL_RGI_ON         "maps:/car/instrumentcluster/map?showETA=no&maneuverLayout=topAligned&showSpeedLimit=no"

static const char *alt_cluster_url_for_mode(int mode)
{
    if (alt_rgi_active_get() && alt_url_mode_get() == ALT_URL_MODE_MAP_WHEN_RGI) {
        return ALT_CLUSTER_URL_RGI_ON;
    }
    if (mode != ALT_ZONE_FULLSCREEN) {
        return ALT_CLUSTER_URL_RGI_OFF_CENTER;
    }
    switch (alt_layout_get()) {
    case ALT_LAYOUT_LEFT:
        return ALT_CLUSTER_URL_RGI_OFF_LEFT;
    case ALT_LAYOUT_CENTER:
        return ALT_CLUSTER_URL_RGI_OFF_CENTER;
    default:
        return ALT_CLUSTER_URL_RGI_OFF_RIGHT;
    }
}

static int alt_show_ui_needs_auto_prime(int mode, const char *url)
{
    /* Fullscreen safeArea midX > display midX -> automatic layout is Right (3).
     * Left (2) and Center (1) differ from automatic, so priming Right first
     * ensures iOS mutates the automatic layout object (keeping showETAWithTurnCard=1)
     * instead of replacing it via initWithLayout: (flag 0) (#212). */
    return mode == ALT_ZONE_FULLSCREEN && url &&
           (strcmp(url, ALT_CLUSTER_URL_RGI_OFF_LEFT) == 0 ||
            strcmp(url, ALT_CLUSTER_URL_RGI_OFF_CENTER) == 0);
}

static const char *alt_cluster_initial_url(int mode)
{
    const char *want = alt_cluster_url_for_mode(mode);
    if (alt_show_ui_needs_auto_prime(mode, want))
        return ALT_CLUSTER_URL_RGI_OFF_RIGHT;
    return want;
}

static const char *alt_cluster_url(void)
{
    return alt_cluster_url_for_mode(alt_zone_mode_get());
}

static int alt_show_ui_url(uint32_t gen, int mode, const char *url,
                           const char *reason, int chain_followup, uint64_t intent_seq)
{
    if (!gen) gen = alt_generation_for_session(NULL);
    if (!gen) {
        LOG_INFO(LOG_MODULE,
                 "alt: showUI skipped (no committed altScreen generation) reason=%s",
                 reason ? reason : "?");
        return kUnsupportedErr;
    }
    void *p = alt_params_new(1);                        /* uuid = cluster display */
    if (!p) return kNoMemoryErr;
    if (set_str(p, "url", url) != 0) {
        cf_rel(p);
        return kNoMemoryErr;
    }
    int rc = alt_ship_show_ui(gen, mode, url, p, chain_followup, intent_seq);
    LOG_INFO(LOG_MODULE, "alt: showUI mode=%s rgi=%d reason=%s chain=%d uuid=%s url=%s rc=%d%s",
             alt_zone_name(mode), (int)alt_rgi_active_get(),
             reason ? reason : "?", chain_followup ? 1 : 0,
             CLUSTER_DISPLAY_UUID, url, rc, ap_status(rc));
    return rc;
}

static int alt_show_ui_for_mode(uint32_t gen, int mode, const char *reason)
{
    uint64_t intent_seq = alt_ui_intent_get();
    const char *want_url = alt_cluster_url_for_mode(mode);
    if (!gen) gen = alt_generation_for_session(NULL);
    pthread_mutex_lock(&g_alt_cmd_lock);
    int hidden = g_alt_map_hidden;
    int stopped = g_alt_stop_gen == gen;
    pthread_mutex_unlock(&g_alt_cmd_lock);
    if (hidden) {
        /* Also reached on first IDR when the session starts on another tab. */
        if (!gen || stopped) return 0;
        return alt_ship(gen, "stopUI", alt_params_new(1));
    }
    if (alt_show_ui_needs_auto_prime(mode, want_url)) {
        int already_accepted_auto, prime_in_flight;
        pthread_mutex_lock(&g_alt_ui_lock);
        already_accepted_auto = (g_alt_ui_accepted_gen == gen && g_alt_ui_accepted_url &&
                                 strcmp(g_alt_ui_accepted_url, ALT_CLUSTER_URL_RGI_OFF_RIGHT) == 0);
        prime_in_flight = (g_alt_ui_pending_gen == gen && g_alt_ui_pending_chain &&
                           g_alt_ui_pending_seq == intent_seq);
        pthread_mutex_unlock(&g_alt_ui_lock);
        int force_reprime = reason &&
                            (strcmp(reason, "viewArea-ack") == 0 ||
                             strcmp(reason, "suggestUI") == 0 ||
                             strcmp(reason, "map-visible") == 0);
        if (prime_in_flight) {
            return 0;
        }
        if (!already_accepted_auto || force_reprime) {
            int rc = alt_show_ui_url(gen, mode, ALT_CLUSTER_URL_RGI_OFF_RIGHT,
                                     reason, 1, intent_seq);
            if (rc != 0 && rc != ALT_CMD_SUPERSEDED && alt_ui_intent_get() == intent_seq) {
                return alt_show_ui_url(gen, mode, want_url, "eta-prime-sync-fallback",
                                       0, intent_seq);
            }
            return rc;
        }
    }
    return alt_show_ui_url(gen, mode, want_url, reason, 0, intent_seq);
}

static void alt_kick_show_ui(uint32_t gen)
{
    alt_show_ui_for_mode(gen, alt_zone_mode_get(), "first-IDR");
}

/* Preserve the stream, decoder and guidance. Only the phone's cluster scene
 * is stopped. Unknown state and an unconfigured hook default to showing it. */
static void alt_map_visibility_set(int hidden, uint32_t observed_gen)
{
    uint32_t gen;
    int rc;
    pthread_mutex_lock(&g_alt_cmd_lock);
    if (hidden == g_alt_map_hidden &&
        !(observed_gen && (hidden ? g_alt_stop_gen != observed_gen : g_alt_resume_failed))) {
        pthread_mutex_unlock(&g_alt_cmd_lock);
        return;
    }
    g_alt_map_hidden = hidden;
    g_alt_resume_gen = 0;
    g_alt_resume_retried = g_alt_resume_deferred = g_alt_resume_failed = 0;
    g_alt_stop_gen = 0;
    g_alt_stop_acked = 0;
    pthread_mutex_unlock(&g_alt_cmd_lock);
    (void)alt_ui_intent_bump();
    /* A replacement session may already have seen its first IDR with the
     * previous tab. Resolve the target after publishing the tab and retiring
     * old commands, without nesting the session and command locks. */
    gen = alt_generation_for_session(NULL);
    if (!gen) return;
    pthread_mutex_lock(&g_alt_cmd_lock);
    if (hidden != g_alt_map_hidden) {
        pthread_mutex_unlock(&g_alt_cmd_lock);
        return;
    }
    if (!hidden) g_alt_resume_gen = gen;
    pthread_mutex_unlock(&g_alt_cmd_lock);
    rc = alt_show_ui_for_mode(gen, alt_zone_mode_get(), hidden ? "map-hidden" : "map-visible");
    if (!hidden && rc && rc != ALT_CMD_SUPERSEDED) alt_resume_failed(gen);
    LOG_WARN(LOG_MODULE, "alt: LVDS map hidden=%d gen=%u queue rc=%d%s",
             hidden, (unsigned)gen, rc, ap_status(rc));
    (void)rc;
}

static void map_visible_on_cmd(uint16_t type, uint8_t flags, const uint8_t *payload,
                               uint32_t len, void *ctx)
{
    (void)type; (void)flags; (void)ctx;
    if (!payload || len != 1 || payload[0] > 1 || !env_on("ALTSCREEN_PAUSE_HIDDEN")) return;
    alt_map_visibility_set(!payload[0], alt_generation_for_session(NULL));
}

/* Java's confirmed RGI presentation edge.  Cached like the zone mode so a
 * pre-session edge is applied on the first IDR; a live session re-targets the
 * Maps scene at once. */
static void rgi_on_cmd(uint16_t type, uint8_t flags, const uint8_t *payload, uint32_t len, void *ctx)
{
    (void)type; (void)flags; (void)ctx;
    if (!payload || len < 1) return;
    int active = payload[0] ? 1 : 0;
    if (active == alt_rgi_active_get()) return;
    alt_rgi_active_set(active);
    uint32_t gen = alt_generation_for_session(NULL);
    int rc = alt_show_ui_for_mode(gen, alt_zone_mode_get(), "rgi-edge");
    if (rc && rc != ALT_CMD_SUPERSEDED) alt_resume_failed(gen);
    LOG_WARN(LOG_MODULE, "alt: RGI presentation=%d -> cluster url %s rc=%d%s",
             active, alt_cluster_url(), rc, ap_status(rc));
}

static void cfg_on_cmd(uint16_t type, uint8_t flags, const uint8_t *payload, uint32_t len, void *ctx)
{
    int en, url_mode, layout, map_view, scale;
    int url_changed, was_received;
    (void)type; (void)flags; (void)ctx;
    if (!payload || len < 5) {
        LOG_WARN(LOG_MODULE, "alt: ignoring short CMD_ALT_CFG len=%u (need >=5)", (unsigned)len);
        return;
    }
    en = payload[0] ? 1 : 0;
    url_mode = payload[1] ? 1 : 0;
    layout = (payload[2] <= 2) ? (int)payload[2] : ALT_LAYOUT_RIGHT;
    map_view = payload[3] ? ALT_MAP_VIEW_SYNCHRONIZED : ALT_MAP_VIEW_COMPLEMENTARY;
    scale = (payload[4] <= ALT_SCALE_COMPACT) ? (int)payload[4] : ALT_SCALE_STANDARD;
    url_changed = (url_mode != alt_url_mode_get()) || (layout != alt_layout_get());
    alt_user_enable_set(en);
    alt_url_mode_set(url_mode);
    alt_layout_set(layout);
    alt_map_view_set(map_view);
    alt_scale_set(scale);
    pthread_mutex_lock(&g_alt_cfg_lock);
    was_received = g_alt_cfg_received;
    __atomic_store_n(&g_alt_cfg_received, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&g_alt_cfg_cond);
    pthread_mutex_unlock(&g_alt_cfg_lock);
    /* A late initial sync can also supersede a queued wake-up. Preserve
     * the usual first-IDR start when there is no resume to replace. */
    uint32_t gen = en && url_changed ? alt_generation_for_session(NULL) : 0;
    if (en && url_changed && (was_received || alt_resume_needed(gen))) {
        int rc = alt_show_ui_for_mode(gen, alt_zone_mode_get(), "cfg-change");
        if (rc && rc != ALT_CMD_SUPERSEDED) alt_resume_failed(gen);
        LOG_WARN(LOG_MODULE, "alt: cfg enable=%d url_mode=%d layout=%d map_view=%d scale=%d -> cluster url %s rc=%d%s",
                 en, url_mode, layout, map_view, scale, alt_cluster_url(), rc, ap_status(rc));
    } else {
        LOG_INFO(LOG_MODULE, "alt: cfg enable=%d url_mode=%d layout=%d map_view=%d scale=%d%s",
                 en, url_mode, layout, map_view, scale, was_received ? "" : " (initial bus sync)");
    }
}

/* RTSP POST /command "suggestUI" (MHI3 libairplay 450.14.2 @ 0x5d080; CarKit
 * _CARHandleSuggestUI).  When a navigation app on the phone (Apple Maps, Google
 * Maps, Waze, Yandex Maps, 2GIS, etc.) activates or changes state, iOS sends
 * {type:"suggestUI", params:{urls:[...]}} over the control channel.  Stock 210
 * forwards unknown commands to CDIOManager, which logs -6714 kNotHandledErr and
 * answers 422 Unprocessable Entity.
 *
 * Claim suggestUI before stock runs so the phone receives 200 OK, log the
 * suggested URL list, and re-assert the cluster scene URL for the current RGI
 * presentation when stream 111 is active (a pre-stream suggestion is satisfied
 * by initialURL in /info and by first-IDR showUI once stream 111 starts). */
static void alt_on_control(hook_control_ctx_t *control)
{
    char cmdName[64];
    char list[384];
    long n = 0;
    uint32_t gen;

    if (!control || control->handled || !control->command) return;
    if (alt_wireless_blocked()) return;
    if (alt_enabled < 0) alt_enabled = env_on("ALTSCREEN_HANDLE_ALT") ? 1 : 0;
    if (!alt_enabled || !alt_user_enable_get()) return;
    if (alt_syms_ok != 1) (void)alt_resolve();
    if (!cf_getcstr) return;
    if (cf_typeof && cf_strtype && cf_typeof(control->command) != cf_strtype()) return;
    if (!cf_getcstr(control->command, cmdName, sizeof(cmdName), CFENC_UTF8)) return;
    if (strcmp(cmdName, "suggestUI") != 0) return;

    if (control->response_out) *control->response_out = NULL;
    control->result = 0;
    control->handled = 1;

    list[0] = '\0';
    if (control->params && cf_str && cf_getval && cf_arrcount && cf_arridx &&
        (!cf_typeof || !cf_dicttype || cf_typeof(control->params) == cf_dicttype())) {
        void *k = cf_str(0, "urls", CFENC_UTF8);
        void *arr = k ? cf_getval((void *)control->params, k) : NULL;
        if (k && cf_rel) cf_rel(k);
        if (arr && (!cf_typeof || !cf_arrtype || cf_typeof(arr) == cf_arrtype())) {
            size_t w = 0;
            long i;
            n = cf_arrcount(arr);
            for (i = 0; i < n; i++) {
                void *e = cf_arridx(arr, i);
                char url[128];
                int r;
                if (!e || (cf_typeof && cf_strtype && cf_typeof(e) != cf_strtype()))
                    continue;
                if (!cf_getcstr(e, url, sizeof(url), CFENC_UTF8))
                    continue;
                r = snprintf(list + w, sizeof(list) - w, "%s%s", w ? "," : "", url);
                if (r < 0 || (size_t)r >= sizeof(list) - w)
                    break;
                w += (size_t)r;
            }
        }
    }

    gen = alt_generation_for_session(control->session);
    if (gen) {
        int rc = alt_show_ui_for_mode(gen, alt_zone_mode_get(), "suggestUI");
        LOG_WARN(LOG_MODULE,
                 "suggestUI: phone suggests %ld urls [%s] session=%p -> showUI gen=%u url=%s rc=%d%s",
                 n, list, control->session, (unsigned)gen, alt_cluster_url(), rc, ap_status(rc));
    } else {
        LOG_WARN(LOG_MODULE,
                 "suggestUI: phone suggests %ld urls [%s] session=%p -> acked (deferred to first-IDR)",
                 n, list, control->session);
    }
}

static void alt_forward_failed(uint32_t gen, void *context)
{
    (void)context;
    if (!alt_qemu_capture_only()) alt_send_cluster_idr_raw(gen, "coordinated-recovery");
}

static void altscreen_init(void)
{
    g_forward_available = altav_async_start(alt_forward_failed, NULL) == 0;
    if (!g_forward_available)
        LOG_ERROR(LOG_MODULE, "AltScreen forwarding worker create failed; advert suppressed");
    bus_on(CMD_ALT_ZOOM, zoom_on_cmd, NULL);
    bus_on(CMD_ALT_ZONE, zone_on_cmd, NULL);
    bus_on(CMD_ALT_RGI, rgi_on_cmd, NULL);
    bus_on(CMD_ALT_CFG, cfg_on_cmd, NULL);
    bus_on(CMD_ALT_MAP_VISIBLE, map_visible_on_cmd, NULL);
    LOG_INFO(LOG_MODULE, "AltScreen injector loaded (control negotiation + self-contained stream 111; cluster ZOOM/ZONE/RGI registered; NIGHT mirrored from stock /info + SetNightMode)");
}

static void altscreen_shutdown(void)
{
    alt_command_worker_shutdown();
    altav_shutdown();
}

/* AltScreen selects the Maps source-rate profile in iAP2 Identify, then
 * enables the feature in the SETUP response, publishes the two-display
 * contract in /info, and owns the
 * type-111 receiver that TearDown must stop.
 * AirPlayReceiverSessionSetNightMode stays interposed here — it has exactly one
 * consumer, so it needs no framework seam. */
const hook_module_def_t altscreen_module_def = {
    .name = "altscreen",
    .priority = HOOK_PRIORITY_NORMAL,
    .on_identify = alt_maps_profile_identify,
    .on_init = altscreen_init,
    .on_shutdown = altscreen_shutdown,
    .airplay = {
        .on_setup_response = alt_on_setup_response,
        .on_server_info = alt_on_server_info,
        .on_teardown = alt_on_teardown,
        .on_control = alt_on_control
    }
};
