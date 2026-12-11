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
typedef void *(*cf_arrm_t)(void *, long, const void *);             /* CFArrayCreateMutable       */
typedef int   (*cf_arrappc_t)(void *, const char *, int);          /* CFArrayAppendCString(arr,str,len=-1) */
typedef void  (*cf_arrapp_t)(void *, const void *);                /* CFArrayAppendValue         */
typedef int   (*cf_arrappi64_t)(void *, int64_t);                   /* CFArrayAppendInt64         */
typedef void *(*cf_ret_t)(void *);                                 /* CFRetain                   */
typedef void  (*cf_rel_t)(void *);                                 /* CFRelease                  */
typedef void  (*cf_dictset_t)(void *, const void *, const void *); /* CFDictionarySetValue       */
typedef void *(*cf_dictm_t)(void *, long, const void *, const void *); /* CFDictionaryCreateMutable */
typedef int   (*cf_dictseti_t)(void *, const void *, int64_t);     /* CFDictionarySetInt64 -> OSStatus */
typedef int64_t (*fn_cfdict_geti64_t)(void *, const void *, void *); /* CFDictionaryGetInt64      */
typedef int64_t (*fn_cf_geti64_t)(void *, void *);                  /* CFGetInt64                 */
typedef void *(*fn_cfdict_getval_t)(void *, const void *);          /* CFDictionaryGetValue       */
typedef unsigned long (*fn_cf_typeof_t)(const void *);              /* CFGetTypeID                */
typedef unsigned long (*fn_cf_typeid_t)(void);                      /* CF*GetTypeID               */
typedef int (*fn_cf_getcstr_t)(const void *, char *, long, uint32_t); /* CFStringGetCString       */
/* AirPlayReceiverSessionScreen_CopyDisplaysInfo(screenSession, outErr) — 280 ref
 * ignores the session arg ((void)inSession) and builds the MAIN display dict via
 * ScreenCopyMain(); we pass NULL. */
typedef void *(*fn_copydisp_t)(void *, void *);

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
static int             g_advert_night_mode;
static int             g_advert_zone_mode;
/* ALT_ADVERT_LEGACY_MARKER seen when this tree was built: publish "displays" only
 * (no displayPanels, no cluster properties, no altScreenSuggestUIURLs). */
static int             g_advert_legacy;
/* Card display experiment (card_display.h): set when this tree carries the third, card-only
 * display; the dict is borrowed (the retained array holds it).  0/NULL without the
 * marker, which keeps every path below byte-for-byte today's. */
static int             g_advert_card;
static void           *g_advert_card_dict;
static uint32_t        g_advert_sequence;
/* Seeded from stock /info's nightMode, then updated by the
 * dio->libairplay AirPlayReceiverSessionSetNightMode boundary call.  The /info
 * value is dio's startInNightMode byte, written only at startService and never by
 * requestNightMode (dio 0x167ccc): once dio has set the mode for a session, that
 * session's later /info must not overwrite it (issue #40: main day, cluster night). */
static volatile int g_alt_night_mode;
static void *volatile g_alt_night_dio_session;
static void advert_apply_night_locked(int night);
static int alt_zone_mode_get(void);
static const char *alt_cluster_url(void);
static const char *alt_cluster_url_for_mode(int mode);
static const char *alt_cluster_url_select(int mode, int allow_card);
static int alt_show_ui_for_mode(uint32_t gen, int mode, const char *reason);
/* card_display.h, included after the receiver primitives */
static void card_log(int warn, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void *build_card_dict(void);
static void alt_card_disarm(const char *why);
static int alt_card_armed_for_advert(int legacy);
static uint32_t alt_card_open(void *session, uint32_t advert_seq);
static void alt_card_close(void *session, const char *end);
static void alt_card_close_superseded(uint32_t sequence);
static void alt_card_note_advertised(void *session);
static uint32_t g_alt_shown_ui_gen;
static const char *g_alt_shown_ui_url;
#if ENABLE_LOGGING
/* Diagnostics only: successful showUI acks so far and the generation of the
 * latest one.  The receiver logs the first IDR after each ack. */
static uint32_t g_alt_showui_ack_seq;
static uint32_t g_alt_showui_ack_gen;
#endif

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
        LOG_INFO(LOG_MODULE, "cf_init ok=%d disp_ok=%d dictm=%p seti=%p copydisp=%p keycb=%p valcb=%p",
                 cf_ok, disp_ok, (void*)cf_dictm, (void*)cf_dictseti, (void*)fn_copydisp,
                 dict_keycb, dict_valcb);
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
        if (cf_arrappc(arr, "altScreen", -1) != 0 ||
            cf_arrappc(arr, "viewAreas", -1) != 0) {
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
            if (cf_arrappc(arr, urls[i], -1) != 0) {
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
#define FULL_SAFE_X     330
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
    (2 * CLASSICSCREEN_SAFE_X + CLASSICSCREEN_SAFE_W != 2 * FULL_SAFE_X + FULL_SAFE_W &&
     2 * SMALLSCREEN_SAFE_X + SMALLSCREEN_SAFE_W != 2 * FULL_SAFE_X + FULL_SAFE_W) ? 1 : -1];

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
/* Third display (card display experiment, marker-gated): a card-only cluster display that is never shown.
 * It must differ from display 0 (110 vs 111 is a uuid compare) and from the cluster. */
#define CARD_DISPLAY_UUID     "C1057E12-A0D1-4E20-B0C0-CA4D0000C0DE"
#define ALT_CARD_DISPLAY_URL  "maps:/car/instrumentcluster/instructioncard"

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
         * measures 20-32 Mbps usable capacity: 24 FPS keeps cluster maps smooth
         * while leaving headroom for main 110@30 (override via ALTSCREEN_WIRELESS_MAX_FPS). */
        return 24;
    }
    return 30;
}

/* legacy != 0 only while ALT_ADVERT_LEGACY_MARKER is armed: the cluster dict then
 * omits "properties" and is published under "displays" alone (legacy-advert diagnostic).
 * allow_card_url == 0 while the tree also carries the card display: the map
 * display never gets /instructioncard. */
static void *build_cluster_dict_ex(int night, int zone_mode, int legacy, int allow_card_url)
{
    int properties_ok = 0;
    int view_areas_ok = 0;
    int initial_stream_ok = 0;
    int adjacent_ok = 0;
    int initial_area = (zone_mode == 1) ? 1 : ((zone_mode == 2) ? 2 : 0);
    void *d = cf_dictm(0, 0, dict_keycb, dict_valcb);
    if (!d) return 0;
    if (set_str(d, "name", "Instrument Cluster") != 0 ||
        set_i64(d, "type", 111) != 0 ||
        /* Wired keeps stock dio_manager.json maxFPS=30; wireless defaults to 15
         * (overridable via ALTSCREEN_WIRELESS_MAX_FPS) to protect main 110 bitrate. */
        set_i64(d, "maxFPS", alt_cluster_max_fps()) != 0 ||
        set_i64(d, "widthPixels", CLUSTER_W) != 0 ||
        set_i64(d, "heightPixels", CLUSTER_H) != 0 ||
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
    /* properties = ["Instrument Cluster", "showsInstruments"]:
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
     *    when displayLocation is 0 or 3; displayLocation == 1 mirrors the center-console
     *    camera style on both screens (#78).
     * The opt-in legacy-advert diagnostic omits the key entirely. */
    if (!legacy) {
        static const char *const props[] = {
            "Instrument Cluster",
            "showsInstruments",
            NULL
        };
        void *k   = cf_str(0, "properties", CFENC_UTF8);
        void *arr = cf_arrm(0, 2, arr_cb);
        if (k && arr) {
            int i;
            properties_ok = 1;
            for (i = 0; props[i]; ++i) {
                if (cf_arrappc) {
                    if (cf_arrappc(arr, props[i], -1) != 0) {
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
    if (!legacy && !properties_ok) goto fail;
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
            void *full = build_viewarea(0, 0, CLUSTER_W, CLUSTER_H,
                                        FULL_SAFE_X, FULL_SAFE_Y,
                                        FULL_SAFE_W, FULL_SAFE_H);
            void *split = build_viewarea(0, 0, CLUSTER_W, CLUSTER_H,
                                         SMALLSCREEN_SAFE_X, SMALLSCREEN_SAFE_Y,
                                         SMALLSCREEN_SAFE_W, SMALLSCREEN_SAFE_H);
            void *classic = build_viewarea(0, 0, CLUSTER_W, CLUSTER_H,
                                           CLASSICSCREEN_SAFE_X, SMALLSCREEN_SAFE_Y,
                                           CLASSICSCREEN_SAFE_W, SMALLSCREEN_SAFE_H);
            if (full && split && classic && k) {
                cf_arrapp(arr, full);
                cf_arrapp(arr, split);
                cf_arrapp(arr, classic);
                cf_dictset(d, k, arr);
                view_areas_ok = 1;
                LOG_INFO(LOG_MODULE,
                         "declared viewAreas: visible=(0,0 %dx%d); fullscreen=(%d,%d %dx%d); sportscreen=(%d,%d %dx%d); classicscreen=(%d,%d %dx%d)",
                         CLUSTER_W, CLUSTER_H,
                         FULL_SAFE_X, FULL_SAFE_Y, FULL_SAFE_W, FULL_SAFE_H,
                         SMALLSCREEN_SAFE_X, SMALLSCREEN_SAFE_Y, SMALLSCREEN_SAFE_W, SMALLSCREEN_SAFE_H,
                         CLASSICSCREEN_SAFE_X, SMALLSCREEN_SAFE_Y, CLASSICSCREEN_SAFE_W, SMALLSCREEN_SAFE_H);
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
    if (set_str(d, "initialURL", alt_cluster_url_select(zone_mode, allow_card_url)) != 0) goto fail;
    /* Extra fields a real HU (MHI3 libairplay 450) sends in each display dict — our subset was
     * incomplete, which the phone accepts to ADD the car but rejects at SESSION start (0s teardown).
     *
     * Do NOT advertise a cluster primaryInputDevice here. The MHI3 alt-screen
     * dictionary helper omits both features and primaryInputDevice, and the live
     * virtual-knob experiment proved its HID reports control the main CarPlay UI,
     * not the instrument-cluster scene. Cluster map zoom is the UUID-addressed
     * changeMapZoomLevel session command below. */
    set_i64(d, "cornerMasks",        0);
    set_i64(d, "nightMode",          night ? 1 : 0);
    set_i64(d, "limitedUI",          0);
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
static void *build_cluster_dict(int night, int zone_mode, int legacy)
{
    return build_cluster_dict_ex(night, zone_mode, legacy, 1);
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
    set_i64(mainDisp, "cornerMasks",        0);
    set_i64(mainDisp, "nightMode",          night ? 1 : 0);
    set_i64(mainDisp, "limitedUI",          0);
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

/* *card != 0 asks for the experimental third display [main, map cluster, card].  It is built
 * before the cluster, so a card failure clears *card and yields exactly today's
 * 2-display tree.  *cardDictOut is borrowed (the returned array holds it). */
static void *build_displays(int night, int zone_mode, int legacy, int *card, void **cardDictOut)
{
    int err = 0;
    void *cardDict = NULL;
    *cardDictOut = NULL;
    void *mainDisp = fn_copydisp(0, &err);      /* arg ignored; builds via ScreenCopyMain */
    if (!mainDisp) {
        /* Without the stock main (display-0) the array degrades to just [cluster];
         * iOS's 110-vs-111 UUID compare and CarKit's display-0 assumptions then
         * reject the whole displays set and teardown-loop the session.  This can
         * happen on an early /info before graphics is up, so publish NEITHER key
         * this request (caller skips injection); a later /info retries. */
        LOG_ERROR(LOG_MODULE, "build_displays: stock main unavailable err=%d%s — skipping displays this /info",
                  err, ap_status(err));
        return 0;
    }
    if (main_disp_modernize(mainDisp, night) != 0) {
        if (cf_rel) cf_rel(mainDisp);
        return 0;
    }
    if (*card) {
        cardDict = build_card_dict();
        if (!cardDict) {
            *card = 0;
            alt_card_disarm("card display dict build failed");
        }
    }
    void *cluster  = *card ? build_cluster_dict_ex(night, zone_mode, legacy, 0)
                           : build_cluster_dict(night, zone_mode, legacy);
    if (!cluster) {
        if (cf_rel) cf_rel(mainDisp);
        if (cardDict && cf_rel) cf_rel(cardDict);
        return 0;
    }
    void *arr = cf_arrm(0, *card ? 3 : 2, arr_cb);
    if (!arr) {
        if (cf_rel) cf_rel(mainDisp);
        if (cluster && cf_rel)  cf_rel(cluster);
        if (cardDict && cf_rel) cf_rel(cardDict);
        return 0;
    }
    cf_arrapp(arr, mainDisp); if (cf_rel) cf_rel(mainDisp);
    if (cluster)  { cf_arrapp(arr, cluster);  if (cf_rel) cf_rel(cluster);  }
    if (cardDict) {   /* display order main, map, card -> iOS stream order 110, 111, 111 */
        cf_arrapp(arr, cardDict);
        if (cf_rel) cf_rel(cardDict);
        *cardDictOut = cardDict;
    }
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
    g_advert_night_mode = 0;
    g_advert_zone_mode = 0;
    g_advert_legacy = 0;
    g_advert_card = 0;
    g_advert_card_dict = NULL;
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
{ *(void **)(&cluster_capture) = dlsym(RTLD_DEFAULT,"probe_alt_video"); }
static void cluster_capture_native(const void *data, uint32_t length)
{
    pthread_once(&cluster_capture_once,cluster_capture_resolve);
    if (cluster_capture) cluster_capture(data,length);
}
#endif

/* alt_waze_card settings file and the bare-root test switch: QNX paths only, like the
 * diagnostic markers below; host builds read no file unless a test predefines the path. */
#ifndef ALT_SETTINGS_FILE
#if defined(__QNX__) || defined(__QNXNTO__)
#define ALT_SETTINGS_FILE "/tmp/carplay_settings"
#else
#define ALT_SETTINGS_FILE ((const char *)0)
#endif
#endif
#ifndef ALT_BARE_ROOT_MARKER
#if defined(__QNX__) || defined(__QNXNTO__)
#define ALT_BARE_ROOT_MARKER "/tmp/carplay_bare_root_url"
#else
#define ALT_BARE_ROOT_MARKER ((const char *)0)
#endif
#endif
/* Opt-in cluster diagnostics.  Each marker lives in RAM /tmp, so a reboot is the
 * rollback; with no marker present nothing below changes behaviour.  The paths are
 * compile-time literals in the product.  Host builds never read /tmp (the
 * renderer's cap111 gate): a stray file on a development machine cannot arm a
 * diagnostic in a test that includes this hook; only a test arms one, by
 * predefining its path. */
#ifndef ALT_URL_DIAG_MARKER
#if defined(__QNX__) || defined(__QNXNTO__)
#define ALT_URL_DIAG_MARKER "/tmp/carplay_alt_url_diag"
#else
#define ALT_URL_DIAG_MARKER ((const char *)0)
#endif
#endif
#ifndef ALT_ADVERT_LEGACY_MARKER
#if defined(__QNX__) || defined(__QNXNTO__)
#define ALT_ADVERT_LEGACY_MARKER "/tmp/carplay_alt_advert_legacy"
#else
#define ALT_ADVERT_LEGACY_MARKER ((const char *)0)
#endif
#endif
/* Card display experiment (card_display.h): read once per advert tree. */
#ifndef ALT_CARD_DISPLAY_MARKER
#if defined(__QNX__) || defined(__QNXNTO__)
#define ALT_CARD_DISPLAY_MARKER "/tmp/carplay_alt_card_display"
#else
#define ALT_CARD_DISPLAY_MARKER ((const char *)0)
#endif
#endif
#ifndef ALT_CARD_CAPTURE_PATH
#define ALT_CARD_CAPTURE_PATH "/tmp/carplay_cap111b.h264"
#endif
#define ALT_CARD_CAPTURE_LIMIT  (12u * 1024u * 1024u)   /* = cap111 */
#define ALT_CARD_MIN_SESSION_US (20u * 1000000u)        /* self-disarm threshold */
#define ALT_CARD_NIGHT_MODE     0                        /* fixed: the card frames seen so far were day */
#define ALT_CARD_MAP_HEALTHY_FRAMES 30u
enum { ALT_ROLE_MAP = 0, ALT_ROLE_CARD = 1 };
#define ALT_ROLE_BIT(r) (1u << (r))
#define ALT_ROLE_ALL    (ALT_ROLE_BIT(ALT_ROLE_MAP) | ALT_ROLE_BIT(ALT_ROLE_CARD))
/* Every access()/unlink() of a marker goes through these pointers (a test may
 * point a macro at a char buffer; testing the macro itself would trip -Waddress). */
static const char *const alt_card_marker_path = ALT_CARD_DISPLAY_MARKER;
static const char *const alt_url_diag_marker_path = ALT_URL_DIAG_MARKER;
static const char *const alt_advert_legacy_marker_path = ALT_ADVERT_LEGACY_MARKER;
static const char *const alt_settings_file_path = ALT_SETTINGS_FILE;
static const char *const alt_bare_root_marker_path = ALT_BARE_ROOT_MARKER;

enum {
    ALT_URL_MODE_MAP_WHEN_RGI = 0,
    ALT_URL_MODE_CARDS_ALWAYS = 1
};

enum {
    ALT_LAYOUT_LEFT   = 0,
    ALT_LAYOUT_CENTER = 1,
    ALT_LAYOUT_RIGHT  = 2
};

static volatile int g_alt_user_enable = 1;
static volatile int g_alt_url_mode = ALT_URL_MODE_MAP_WHEN_RGI;
static volatile int g_alt_layout = ALT_LAYOUT_RIGHT;
/* URL diagnostic mapping (alt_cluster_url_for_mode), armed by ALT_URL_DIAG_MARKER.
 * Refreshed at every SETUP (alt_settings_wait) and at every CMD_ALT_CFG (cfg_on_cmd);
 * the new mapping takes effect at the next showUI. */
static volatile int g_alt_url_diag;

static pthread_mutex_t g_alt_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_alt_cfg_cond = PTHREAD_COND_INITIALIZER;
static int g_alt_cfg_received = 0;
static int g_alt_cfg_timed_out = 0;

static int alt_url_diag_get(void) { return __atomic_load_n(&g_alt_url_diag, __ATOMIC_ACQUIRE); }
/* One access(); logs only when the armed state changes. */
static void alt_url_diag_refresh(void)
{
    int diag = alt_url_diag_marker_path && access(alt_url_diag_marker_path, F_OK) == 0;
    if (diag != alt_url_diag_get()) {
        __atomic_store_n(&g_alt_url_diag, diag, __ATOMIC_RELEASE);
        LOG_WARN(LOG_MODULE, "alt: url diag armed=%d", diag);
    }
}
/* Third-party navigation turn card (Waze): g_alt_nav_card is the live source state
 * from rgd_hook.c (altscreen_nav_card_update), g_alt_nav_card_pref the
 * alt_waze_card=0|1 setting (default on). */
static volatile int g_alt_nav_card;
static volatile int g_alt_nav_card_pref = 1;
static int alt_nav_card_get(void) { return __atomic_load_n(&g_alt_nav_card, __ATOMIC_ACQUIRE); }
static int alt_nav_card_pref_get(void) { return __atomic_load_n(&g_alt_nav_card_pref, __ATOMIC_ACQUIRE); }
static void alt_nav_card_pref_set(int v) { __atomic_store_n(&g_alt_nav_card_pref, v ? 1 : 0, __ATOMIC_RELEASE); }
/* alt_waze_card=0|1 from the settings file: the CMD_ALT_CFG bus payload carries only
 * enable/url/layout.  Missing file or key keeps the default (on). */
static void alt_settings_file_load(void)
{
    FILE *f;
    char line[64];
    int val;
    if (!alt_settings_file_path) return;
    f = fopen(alt_settings_file_path, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "alt_waze_card=%d", &val) == 1 && (val == 0 || val == 1)) alt_nav_card_pref_set(val);
    }
    fclose(f);
}
static int alt_user_enable_get(void) { return __atomic_load_n(&g_alt_user_enable, __ATOMIC_ACQUIRE); }
static void alt_user_enable_set(int v) { __atomic_store_n(&g_alt_user_enable, v ? 1 : 0, __ATOMIC_RELEASE); }
static int alt_url_mode_get(void) { return __atomic_load_n(&g_alt_url_mode, __ATOMIC_ACQUIRE); }
static void alt_url_mode_set(int v) { __atomic_store_n(&g_alt_url_mode, v ? 1 : 0, __ATOMIC_RELEASE); }
static int alt_layout_get(void) { return __atomic_load_n(&g_alt_layout, __ATOMIC_ACQUIRE); }
static void alt_layout_set(int v)
{
    if (v < ALT_LAYOUT_LEFT || v > ALT_LAYOUT_RIGHT) v = ALT_LAYOUT_RIGHT;
    __atomic_store_n(&g_alt_layout, v, __ATOMIC_RELEASE);
}

/* Wait briefly (<=300 ms, at most once per process) for Java's connect-time
 * sticky CMD_ALT_CFG replay over CarplayBus before /info or SETUP response. */
static void alt_settings_wait(void)
{
    alt_url_diag_refresh();
    alt_settings_file_load();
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
    /* Card display: a newer control SETUP ends the card record of a session that never sent
     * TEARDOWN.  First, before any early return and before the marker is read, so a
     * short session's self-disarm already applies to this connect.  No-op without
     * an open record (always without the marker). */
    alt_card_close_superseded(sequence);
    if (!g_forward_available) return 0;
    alt_settings_wait();
    if (!alt_user_enable_get()) return 0;
    void *displays = NULL;
    void *features = NULL;
    void *suggest_urls = NULL;
    int night_mode = g_alt_night_mode ? 1 : 0;
    int zone_mode = alt_zone_mode_get();
    int legacy = 0;
    int card = 0;
    void *cardDict = NULL;
    if (alt_wireless_blocked() || !session ||
        !env_on("ALTSCREEN_ADVERT_DISPLAYS") || disp_ok != 1)
        goto fail;
    /* Opt-in diagnostics, decided once for the tree this session will publish. */
    legacy = alt_advert_legacy_marker_path && access(alt_advert_legacy_marker_path, F_OK) == 0;
    card = alt_card_armed_for_advert(legacy);
    if (alt_url_diag_get())
        LOG_WARN(LOG_MODULE, "alt: url diag armed=1 layout=%d -> initialURL %s",
                 alt_layout_get(), alt_cluster_url_select(zone_mode, !card));
    if (legacy)
        LOG_WARN(LOG_MODULE,
                 "alt: advert legacy armed=1 (displays only, no displayPanels/properties/suggestURLs)");
    displays = build_displays(night_mode, zone_mode, legacy, &card, &cardDict);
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
    g_advert_night_mode = night_mode;
    g_advert_zone_mode = zone_mode;
    g_advert_legacy = legacy;
    g_advert_card = card;
    g_advert_card_dict = cardDict;
    /* Card display: the card record opens with the tree it belongs to, so records open in
     * control-SETUP order (g_card_lock is a leaf below advert_lock). */
    if (card) alt_card_open(session, sequence);
    pthread_mutex_unlock(&advert_lock);
    LOG_INFO(LOG_MODULE,
             "altScreen advert preflight OK session=%p (real main uuid + %d displays)",
             session, card ? 3 : 2);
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

static int advert_published_state(void *session, int *night_out, int *zone_out)
{
    int ok = 0;
    pthread_mutex_lock(&advert_lock);
    if (g_advert_published && (!session || g_advert_session == session)) {
        if (night_out) *night_out = g_advert_night_mode;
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
        /* MU1316 dio's serverCopyPropertyCallback returns its startInNightMode
         * byte for the stock top-level /info key "nightMode" (dio 0x160484-
         * 0x1604C4).  This is the one hook-only seam that also covers a phone
         * connected while the HU is already in night mode: read it before
         * replacing displays, cache it for first-IDR replay, and advertise the
         * same value in both main and cluster panel dictionaries. */
        int nightErr = 0;
        int infoNight = 0;
        void *nightKey = NULL;
        if (g_alt_night_dio_session == session) {
            infoNight = g_alt_night_mode ? 1 : 0;
            set_i64(info, "nightMode", infoNight);      /* the top-level key too */
            LOG_INFO(LOG_MODULE,
                     "cluster nightMode=%d kept from dio (stock /info value is stale)", infoNight);
        } else if ((nightKey = cf_str(0, "nightMode", CFENC_UTF8)) != NULL) {
            int64_t value = cf_geti64(info, nightKey, &nightErr);
            if (!nightErr) {
                infoNight = value ? 1 : 0;
                g_alt_night_mode = infoNight;
                LOG_INFO(LOG_MODULE,
                         "seeded cluster nightMode=%d from stock /info", infoNight);
            } else {
                infoNight = g_alt_night_mode ? 1 : 0;
                LOG_WARN(LOG_MODULE,
                         "stock /info nightMode unavailable err=%d%s; retaining cached=%d",
                         nightErr, ap_status(nightErr), infoNight);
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
             * the whole session.
             *
             * Opt-in exception (ALT_ADVERT_LEGACY_MARKER, captured with this tree at preflight): the
             * legacy-advert diagnostic publishes the same array under "displays" only and leaves out displayPanels
             * and altScreenSuggestUIURLs.  The retained suggest array is still built so the ready
             * checks above stay identical; it is simply not published.  The "car won't add" outcome
             * above is one possible result of that test; removing the marker (reboot) restores this
             * contract at the next control SETUP. */
            void *dv;
            void *fv;
            void *uv;
            void *fk;
            void *dk;
            void *pk;
            void *uk;
            int legacy = g_advert_legacy;
            dv = (g_advert_ready && g_advert_session == session)
                ? g_advert_displays : NULL;
            fv = (g_advert_ready && g_advert_session == session)
                ? g_advert_features : NULL;
            uv = (g_advert_ready && g_advert_session == session)
                ? g_advert_suggest_urls : NULL;
            fk = (dv && fv && uv) ? cf_str(0, "extendedFeatures", CFENC_UTF8) : 0;
            dk = dv ? cf_str(0, "displays", CFENC_UTF8) : 0;
            pk = (dv && !legacy) ? cf_str(0, "displayPanels", CFENC_UTF8) : 0;
            uk = (uv && !legacy) ? cf_str(0, "altScreenSuggestUIURLs", CFENC_UTF8) : 0;
            if (dv && fv && uv && fk && dk && (legacy || (pk && uk))) {
                /* Mutate the retained array only before its first publication;
                 * subsequent /info dictionaries may still retain it. Runtime
                 * night changes are carried by the generation-scoped command. */
                if (!g_advert_published) {
                    advert_apply_night_locked(infoNight);
                    g_advert_night_mode = infoNight;
                }
                cf_dictset(info, fk, fv);
                cf_dictset(info, dk, dv);
                if (!legacy) {
                    cf_dictset(info, pk, dv);
                    cf_dictset(info, uk, uv);
                }
                g_advert_published = 1;
                if (g_advert_card) {
                    alt_card_note_advertised(session);   /* leaf lock under advert_lock */
                    card_log(1, "injected 3-display contract into /info=%p", info);
                }
                if (legacy)
                    LOG_WARN(LOG_MODULE,
                             "injected legacy extendedFeatures+displays contract into /info=%p (no displayPanels/altScreenSuggestUIURLs)",
                             info);
                else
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
typedef int      (*fn_aes_ctr_update_t)(void *ctx, const uint8_t *src, uint32_t len, uint8_t *dst); /* AES_CTR_Update */
typedef int      (*fn_aes_ctr_final_t)(void *ctx);                                              /* AES_CTR_Final */
typedef int      (*fn_sess_sendcmd_t)(void *, void *, void *, void *); /* AirPlayReceiverSessionSendCommand(session, cmdDict{type,params}, completion, ctx) */
typedef void     (*fn_derive_aes_t)(const uint8_t *, int, uint64_t, uint8_t *, uint8_t *);
typedef int      (*fn_srv_sockopen_t)(int, int, int, int, int *, int, int *);
typedef void     (*fn_sock_setqos_t)(int, int);
typedef int      (*fn_sock_accept_t)(int, int, int *, void *);
typedef long     (*fn_cfarr_count_t)(void *);
typedef void *   (*fn_cfarr_getidx_t)(void *, long);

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
static int  alt_send_cluster_night_mode(uint32_t gen, int night, const char *reason);
static int  alt_request_cluster_idr(uint32_t gen, const char *reason);
static uint32_t alt_generation_for_session(void *session);
static void alt_command_revoke(uint32_t gen);
static void *alt_params_new(int wantUuid);
static void alt_cmd_done(int status, void *resp, void *ctx);
static int  alt_generation_is_current(uint32_t gen);
static fn_derive_aes_t      derive_aes;
static int alt_send_async_for_gen_key(uint32_t gen, void *cmd, void *completion, void *ctx,
                                      unsigned key);   /* command_worker.h */
static int alt_setup_role(void *session, void *streamDesc, void *responseParams, int role,
                          uint32_t cardSeq);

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
        if (display == g_advert_card_dict) continue;   /* card nightMode is fixed */
        if (display) set_i64(display, "nightMode", night ? 1 : 0);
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
    /* Card display: ALT_ROLE_MAP (memset default) or ALT_ROLE_CARD, the card record
     * that set it up (0 = no record: today's single-111 behaviour) and its connID
     * (written under alt_lock in card records only; per-stream teardown naming). */
    int         role;
    uint32_t    cardSeq;
    int64_t     connID;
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

#include "card_display.h"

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
    /* Diagnostic mode keeps its 1 Hz sender samples.  The default WARN log gets
     * the same line at most once per 10 s (monotonic), so a black cluster can be
     * told apart from a phone that submits no surfaces without carplay_verbose. */
    uint64_t sender_interval_us = sender_trace ? UINT64_C(1000000) : UINT64_C(10000000);
    int sender_ready = 0;
    if (sender_trace) io = &io_stats;
    memset(&pace, 0, sizeof(pace));
    memset(&sender_parser, 0, sizeof(sender_parser));
#endif
#if ENABLE_LOGGING
    /* Acks completed before this receiver started are not attributed to it. */
    uint32_t showui_ack_seen = __atomic_load_n(&g_alt_showui_ack_seq, __ATOMIC_ACQUIRE);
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
                int adv_night = -1, adv_zone = -1;
                int have_adv = advert_published_state(slot->session, &adv_night, &adv_zone);
                int cur_night = g_alt_night_mode ? 1 : 0;
                int cur_zone = alt_zone_mode_get();
                stream_has_idr = 1;
                LOG_WARN(LOG_MODULE,
                         "alt recv: first IDR arrived at frame#%lu (body=%u)",
                         nframes, bodySize);
                /* A live video stream is only the canvas.  Select the Maps instrument-cluster
                 * UI explicitly; nightMode and viewArea only need a follow-up command when
                 * their state changed after /info was published. */
                alt_kick_show_ui(av_gen);
                if (!have_adv || cur_night != adv_night)
                    alt_send_cluster_night_mode(av_gen, cur_night, "first-IDR");
                if (!have_adv || cur_zone != adv_zone)
                    alt_kick_viewarea(av_gen);
            } else if (frame_valid && !is_idr && !stream_has_idr) {
                alt_request_cluster_idr(av_gen, "stream-start");
            }
#if ENABLE_LOGGING
            /* First IDR after each accepted showUI: did the phone re-encode after the
             * scene re-select, and how large is that picture (a tiny IDR suggests
             * black)?  One atomic load per IDR; at most one line per ack. */
            if (is_idr) {
                uint32_t ack_seq = __atomic_load_n(&g_alt_showui_ack_seq, __ATOMIC_ACQUIRE);
                if (ack_seq != showui_ack_seen) {
                    showui_ack_seen = ack_seq;
                    if (__atomic_load_n(&g_alt_showui_ack_gen, __ATOMIC_RELAXED) == av_gen)
                        LOG_WARN(LOG_MODULE, "alt recv: post-showUI IDR frame#%lu body=%u ack#%u",
                                 nframes, bodySize, (unsigned)ack_seq);
                }
            }
#endif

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
            if (slot->cardSeq)   /* card display summary */
                alt_card_note_map_frame(slot->cardSeq, is_idr, frame_meta.received_us);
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
        else if (opcode == 5) {
            uint64_t now = alt_pace_now_us();
            ++sender_seen;
            /* The native payload is plaintext; never advance the AES stream
             * for telemetry. Bound diagnostic parsing/logging to at most 1 Hz
             * (10 s without diagnostic mode).
             * Its counters describe the phone's own reporting interval. */
            if (!now || (sender_last_us &&
                (now < sender_last_us || now - sender_last_us < sender_interval_us))) {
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
    /* set under alt_lock before pthread_create; stable until threadExited */
    int        card = slot->role == ALT_ROLE_CARD;
    free(threadArg);

#ifdef __QNX__
    /* The capture-only card receiver keeps the default priority: it never
     * competes with the map receiver. */
    if (!card) {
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
    if (card) alt_card_recv_loop(slot, fd, av_gen);   /* capture-only: no altav_* */
    else alt_recv_loop(slot, fd, av_gen);

done:
    if (fd >= 0) close(fd);
    /* Only close the renderer transport if WE still own it — a superseded receiver's
     * exit must not tear down the new owner's connection (that caused black 111 on
     * fast reconnect).  The card receiver never touched the transport. */
    if (!card) altav_shutdown_if_owner(av_gen);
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
 * created: the hook owns the socket and decrypts the AirPlay screen wire itself.
 * role/cardSeq: ALT_ROLE_MAP/0 is today's single-111 stream (alt_setup).  In a card
 * record (cardSeq != 0) only same-role slots of the record are retired, and the
 * card role is capture-only: no transport claim, never the command target. */
static int alt_setup_role(void *session, void *streamDesc, void *responseParams, int role,
                          uint32_t cardSeq)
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
        if (cardSeq && old->cardSeq == cardSeq && old->role != role) continue;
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
    if (slot) {
        slot->settingUp = 1;
        slot->role = role;
        slot->cardSeq = cardSeq;
    }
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
    if (cardSeq) {
        pthread_mutex_lock(&alt_lock);
        slot->connID = connID;
        pthread_mutex_unlock(&alt_lock);
    }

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
    if (role == ALT_ROLE_CARD) {
        /* capture-only: no transport claim, never the command target */
    } else if (altav_claim(av_gen)) {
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
    if (cardSeq) {
        card_log(1, "role=%s set up port=%d connID=%llu gen=%u%s", alt_role_name(role), port,
                 (unsigned long long)connID, (unsigned)av_gen,
                 role == ALT_ROLE_CARD ? " (capture-only, no transport)" : "");
    }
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

static int alt_setup(void *session, void *streamDesc, void *responseParams)
{
    return alt_setup_role(session, streamDesc, responseParams, ALT_ROLE_MAP, 0);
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
    typedef unsigned long (*fn_typeof_t)(const void *);
    typedef unsigned long (*fn_typeid_t)(void);
    typedef int (*fn_getcstr_t)(const void *, char *, long, uint32_t);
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
                        negOk = (cf_arrappc(neg, "altScreen", -1) == 0 &&
                                 cf_arrappc(neg, "viewAreas", -1) == 0);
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
                alt_card_close(session, "enabledFeatures-failed");   /* never advertised */
                LOG_ERROR(LOG_MODULE,
                          "control SETUP: enabledFeatures build failed — display advert rolled back");
            }
        } else if (isControlSetup) {
            LOG_WARN(LOG_MODULE,
                     "control SETUP: altScreen/viewAreas not enabled because display preflight failed");
        }

        uint32_t cardSeq = alt_card_seq_for_session(session);
        if (cardSeq) {
            /* Card record: log every descriptor, bind each 111 to map/card */
            alt_card_log_streams(request, "SETUP", setupSequence);
            int arc = alt_card_setup_streams(session, request, respOut, cardSeq, &setupHas111);
            if (arc != 0) ret = arc;  /* never return success without every 111 dataPort */
        } else {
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
    /* Card record: a per-stream TEARDOWN that names one 111 stream stops only
     * that role.  No record: selective == 0, stopMask == ALL = today. */
    int selective = 0;
    unsigned stopMask = ALT_ROLE_ALL;
    int stopsMap;
    uint32_t cardSeq = alt_card_seq_for_session(session);

    if (request && alt_resolve() == 1) {
        if (cardSeq) {
            unsigned named;
            int guessed = 0;
            alt_card_log_streams(request, "TEARDOWN", 0);
            named = alt_card_teardown_roles(session, request, cardSeq, &guessed);
            requestHas111 = (named != 0);
            if (named && named != ALT_ROLE_ALL) {
                selective = 1;
                stopMask = named;
            }
            if (guessed) {   /* role binding is unverified from here on */
                alt_card_note_guess(cardSeq);
                alt_card_disarm("TEARDOWN 111 entry named no stream (the card was stopped, a guess)");
            }
        } else {
            requestHas111 = (alt_find_111(request) != NULL);
        }
        if (requestHas111) tearDownAlt = 1;
    }
    stopsMap = !selective || (stopMask & ALT_ROLE_BIT(ALT_ROLE_MAP));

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
            if (selective && !(stopMask & ALT_ROLE_BIT(slot->role))) continue;
            haveSlot = 1;
            slot->closing = 1;
            slot->stop = 1;
        }
        alt_deadline_after_ms(&setupDeadline, ALT_TEARDOWN_SETUP_WAIT_MS);
        for (;;) {
            int setupActive = 0;
            for (i = 0; i < ALT_MAX_SESSIONS; ++i) {
                if (selective && !(stopMask & ALT_ROLE_BIT(alt_slots[i].role))) continue;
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
        if (g_alt_session == session && stopsMap) {
            revokedCommandGen = g_alt_session_gen;
            g_alt_session = NULL;
            g_alt_session_gen = 0;
        }
        for (i = 0; i < ALT_MAX_SESSIONS; ++i) {
            altslot_t *slot = &alt_slots[i];
            if (!slot->inUse || slot->session != session) continue;
            if (selective && !(stopMask & ALT_ROLE_BIT(slot->role))) continue;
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
    /* stopping only the card keeps the advert and the map's state */
    if (tearDownAlt && stopsMap) advert_clear_for_session(session);
    if (selective)
        card_log(1, "TEARDOWN stopped role(s)%s%s only session=%p",
                 (stopMask & ALT_ROLE_BIT(ALT_ROLE_MAP)) ? " map" : "",
                 (stopMask & ALT_ROLE_BIT(ALT_ROLE_CARD)) ? " card" : "", session);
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
    if (request == NULL && cardSeq) alt_card_close(session, "teardown");   /* session end */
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
    __atomic_store_n(&g_alt_zone_mode, mode, __ATOMIC_RELEASE);
}
static int alt_rgi_active_get(void) { return __atomic_load_n(&g_alt_rgi_active, __ATOMIC_ACQUIRE); }
static void alt_rgi_active_set(int active) {
    __atomic_store_n(&g_alt_rgi_active, active, __ATOMIC_RELEASE);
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
    if (status != 0 || !alt_user_enable_get() || mode != alt_zone_mode_get() ||
        __atomic_load_n(&g_alt_shown_ui_gen, __ATOMIC_ACQUIRE) != gen)
        return;

    /* A zone that keeps the URL needs nothing more: the phone lays the card out
     * again by itself (see the safe-area centre note at CLASSICSCREEN_SAFE_X). */
    const char *want_url = alt_cluster_url_for_mode(mode);
    const char *shown_url = __atomic_load_n(&g_alt_shown_ui_url, __ATOMIC_ACQUIRE);
    if (shown_url && strcmp(want_url, shown_url))
        (void)alt_show_ui_for_mode(gen, mode, "viewArea-ack");
}

static uint32_t alt_generation_for_session(void *session)
{
    uint32_t gen = 0;
    pthread_mutex_lock(&alt_lock);
    if (g_alt_session && (!session || g_alt_session == session)) {
        altslot_t *s = alt_slot_find_generation(g_alt_session,
                                                g_alt_session_gen);
        if (s && s->threadCreated && !s->threadExited &&
            !s->closing && !s->stop)
            gen = g_alt_session_gen;
    }
    pthread_mutex_unlock(&alt_lock);
    return gen;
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
    if (rc != 0 && (!gen || alt_generation_is_current(gen))) zone_send_ack(mode, rc); /* no async completion on sync failure */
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

/* showUI carries the immutable transport generation in ctx for logging.
 * Do not chain forceKeyFrame on completion: each keyframe request triggers
 * ~1s of heavy refining P-frames from the phone. */
static void alt_showui_done(int status, void *resp, void *ctx)
{
    uint32_t gen = (uint32_t)(uintptr_t)ctx;
    (void)resp;
#if ENABLE_LOGGING
    if (status == 0) {   /* arms the receiver's one post-showUI IDR line */
        __atomic_store_n(&g_alt_showui_ack_gen, gen, __ATOMIC_RELAXED);
        (void)__sync_add_and_fetch(&g_alt_showui_ack_seq, 1);
    }
#endif
    LOG_WARN(LOG_MODULE, "session command 'showUI' ack: gen=%u status=%d%s",
             (unsigned)gen, status, ap_status(status));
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

/* ship {type, params} with the logging completion; consumes (releases) params. */
static int alt_ship(uint32_t gen, const char *type, void *params) {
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
                       : !strcmp(type, "setNightMode") ? ALT_COMMAND_NIGHT_MODE
                                                       : ALT_COMMAND_GENERIC;
        if (!strcmp(type, "showUI"))
            rc = alt_send_async_for_gen_key(gen, cmd, (void *)alt_showui_done,
                                            (void *)(uintptr_t)gen, key);
        else
            rc = alt_send_async_for_gen_key(gen, cmd, (void *)alt_cmd_done, (void *)type, key);
        LOG_INFO(LOG_MODULE, "session cmd '%s' shipped gen=%u rc=%d%s", type, (unsigned)gen, rc, ap_status(rc));
    }
done:
    if (pk && cf_rel) cf_rel(pk);
    if (cmd && cf_rel) cf_rel(cmd);
    if (cf_rel)
        cf_rel(params);
    return rc;
}

/* Stock 210's SetNightMode command has no display UUID, so CarKit applies it
 * to the primary screen and to secondary screens which do NOT advertise a
 * per-display nightMode.  Our cluster does advertise that key, therefore the
 * same command must be repeated with its UUID.  CarKit accepts NSNumber here
 * (it reads boolValue), so set_i64 produces the same boolean semantics without
 * depending on CFLite's private boolean singleton symbols. */
static int alt_send_cluster_night_mode(uint32_t gen, int night, const char *reason)
{
    void *p = alt_params_new(1);
    int rc;
    if (!p) return kNoMemoryErr;
    if (set_i64(p, "nightMode", night ? 1 : 0) != 0) {
        cf_rel(p);
        return kNoMemoryErr;
    }
    rc = alt_ship(gen, "setNightMode", p);
    LOG_INFO(LOG_MODULE,
             "alt: cluster nightMode=%d uuid=%s reason=%s rc=%d%s",
             night ? 1 : 0, CLUSTER_DISPLAY_UUID,
             reason ? reason : "?", rc, ap_status(rc));
    return rc;
}

/* This is a proven LD_PRELOAD boundary seam: MU1316 dio_manager imports and
 * calls AirPlayReceiverSessionSetNightMode at 0x155898 with
 * (session, requestedNightMode, NULL, NULL).  Preserve stock/main-screen
 * behaviour and mirror the same state to the UUID-addressed cluster display.
 * The initial value is already seeded from stock /info; any pre-session call is
 * also retained and replayed at the first stream-111 IDR, after
 * g_alt_session becomes valid. */
typedef int (*fn_sess_set_night_t)(void *, int, void *, void *);
HOOK_EXPORT int AirPlayReceiverSessionSetNightMode(void *session, int night,
                                       void *completion, void *context)
{
    static fn_sess_set_night_t real;
    int rc;
    int clusterRc = kUnsupportedErr;

    if (!real)
        real = (fn_sess_set_night_t)dlsym(RTLD_NEXT,
                                          "AirPlayReceiverSessionSetNightMode");
    if (!real) {
        LOG_ERROR(LOG_MODULE, "SetNightMode real==NULL");
        return kBadReferenceErr;
    }

    g_alt_night_mode = night ? 1 : 0;
    g_alt_night_dio_session = session;   /* this session's /info no longer seeds it */
    rc = real(session, night, completion, context);
    if (env_on("ALTSCREEN_HANDLE_ALT")) {
        uint32_t gen = alt_generation_for_session(session);
        if (gen)
            clusterRc = alt_send_cluster_night_mode(gen, g_alt_night_mode,
                                                    "dio-update");
    }

    LOG_INFO(LOG_MODULE,
             "AirPlayReceiverSessionSetNightMode night=%d stock_rc=%d%s cluster_rc=%d%s",
             g_alt_night_mode, rc, ap_status(rc), clusterRc, ap_status(clusterRc));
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
    int rc = zone_send_mode(gen, mode, 0, NULL);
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
 *              maneuvers and ETA come from BAP/KDK.
 * Opt-in URL diagnostic (ALT_URL_DIAG_MARKER, black-cluster/Waze test): after the
 * unchanged RGI line, the Maneuver Cards Position setting picks the URL in EVERY zone:
 *   Left -> bare root (itemType 3, no query), Center -> bare /instructioncard
 *   (itemType 2, card only: does iOS draw a Waze turn card there? 2026-11-16 car test:
 *   none under bare root, topAligned or rightAligned), Right -> today's fullscreen
 *   rightAligned root+query.
 * So RGI active + map-when-RGI still gives /map; any other state (RGI inactive in
 * either url_mode, or RGI active with cards always) uses the mapping.  cfg_on_cmd
 * re-reads the marker and applies a Position change live, and a url_mode toggle
 * while RGI is inactive re-sends showUI with the identical URL pointer (same-URL
 * re-select). */
#define ALT_CLUSTER_URL_PLAIN          "maps:/car/instrumentcluster"
#define ALT_CLUSTER_URL_RGI_OFF_LEFT   "maps:/car/instrumentcluster?showETA=yes&maneuverLayout=leftAligned&showSpeedLimit=no"
#define ALT_CLUSTER_URL_RGI_OFF_CENTER "maps:/car/instrumentcluster?showETA=yes&maneuverLayout=topAligned&showSpeedLimit=no"
#define ALT_CLUSTER_URL_RGI_OFF_RIGHT  "maps:/car/instrumentcluster?showETA=yes&maneuverLayout=rightAligned&showSpeedLimit=no"
#define ALT_CLUSTER_URL_RGI_ON         "maps:/car/instrumentcluster/map?showETA=no&maneuverLayout=topAligned&showSpeedLimit=no"
#define ALT_CLUSTER_URL_CARD_ONLY      "maps:/car/instrumentcluster/instructioncard"
/* Test switch for the Waze cluster map: while this file exists (RAM, /tmp, armed by the SD card),
 * showUI asks for the bare root URL, the one that showed Waze's map under MIBSI.  No file = unchanged. */
#define ALT_CLUSTER_URL_BARE_ROOT      "maps:/car/instrumentcluster"

/* allow_card == 0 while a card display record is open: the map display never
 * gets /instructioncard and falls through to today's map URLs.  allow_card == 1 is
 * today's function. */
static const char *alt_cluster_url_select(int mode, int allow_card)
{
    if (alt_bare_root_marker_path && access(alt_bare_root_marker_path, F_OK) == 0) {
        return ALT_CLUSTER_URL_BARE_ROOT;
    }
    if (alt_rgi_active_get() && alt_url_mode_get() == ALT_URL_MODE_MAP_WHEN_RGI) {
        return ALT_CLUSTER_URL_RGI_ON;
    }
    /* A named source without route-guidance support (Waze) is guiding: its turn
     * card is the only guidance there is, in every zone (zone-free pointer). */
    if (allow_card && alt_nav_card_get() && alt_nav_card_pref_get()) {
        return ALT_CLUSTER_URL_CARD_ONLY;
    }
    if (alt_url_diag_get()) {
        switch (alt_layout_get()) {
        case ALT_LAYOUT_LEFT:
            return ALT_CLUSTER_URL_PLAIN;
        case ALT_LAYOUT_CENTER:
            return allow_card ? ALT_CLUSTER_URL_CARD_ONLY : ALT_CLUSTER_URL_PLAIN;
        default:
            return ALT_CLUSTER_URL_RGI_OFF_RIGHT;
        }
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

static const char *alt_cluster_url_for_mode(int mode)
{
    return alt_cluster_url_select(mode, !alt_card_guard_get());
}

static const char *alt_cluster_url(void)
{
    return alt_cluster_url_for_mode(alt_zone_mode_get());
}

static int alt_show_ui_for_mode(uint32_t gen, int mode, const char *reason)
{
    const char *url = alt_cluster_url_for_mode(mode);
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
    int rc = alt_ship(gen, "showUI", p);
    if (rc == 0) {
        __atomic_store_n(&g_alt_shown_ui_url, url, __ATOMIC_RELEASE);
        __atomic_store_n(&g_alt_shown_ui_gen, gen, __ATOMIC_RELEASE);
    }
    LOG_WARN(LOG_MODULE, "alt: showUI mode=%s rgi=%d reason=%s uuid=%s url=%s rc=%d%s",
             alt_zone_name(mode), (int)alt_rgi_active_get(),
             reason ? reason : "?", CLUSTER_DISPLAY_UUID, url, rc, ap_status(rc));
    return rc;
}

static void alt_kick_show_ui(uint32_t gen)
{
    alt_show_ui_for_mode(gen, alt_zone_mode_get(), "first-IDR");
}

/* Java's confirmed RGI presentation edge.  Cached like the zone mode so a
 * pre-session edge is applied on the first IDR; a live session re-targets the
 * Maps scene at once (alt_show_ui_for_mode resolves the current generation). */
static void rgi_on_cmd(uint16_t type, uint8_t flags, const uint8_t *payload, uint32_t len, void *ctx)
{
    (void)type; (void)flags; (void)ctx;
    if (!payload || len < 1) return;
    int active = payload[0] ? 1 : 0;
    if (active == alt_rgi_active_get()) return;
    alt_rgi_active_set(active);
    int rc = alt_show_ui_for_mode(0, alt_zone_mode_get(), "rgi-edge");
    LOG_WARN(LOG_MODULE, "alt: RGI presentation=%d -> cluster url %s rc=%d%s",
             active, alt_cluster_url(), rc, ap_status(rc));
}

/* rgd_hook.c (iAP2 receive thread / disconnect): a third-party source without
 * route-guidance support started (on=1) or ended (on=0).  Cached like the RGI
 * edge, so a pre-session change applies on the first IDR; a live session gets
 * showUI at once.  Logs every edge with the source name. */
void altscreen_nav_card_update(int on, const char *source)
{
    int rc;
    on = on ? 1 : 0;
    if (__atomic_exchange_n(&g_alt_nav_card, on, __ATOMIC_ACQ_REL) == on) return;
    if (!alt_nav_card_pref_get()) {
        LOG_WARN(LOG_MODULE, "alt: nav source \"%s\" card=%d (alt_waze_card=0: map kept)",
                 source ? source : "", on);
        return;
    }
    rc = alt_show_ui_for_mode(0, alt_zone_mode_get(), "nav-source");
    LOG_WARN(LOG_MODULE, "alt: nav source \"%s\" card=%d -> cluster url %s rc=%d%s",
             source ? source : "", on, alt_cluster_url(), rc, ap_status(rc));
}

static void cfg_on_cmd(uint16_t type, uint8_t flags, const uint8_t *payload, uint32_t len, void *ctx)
{
    int en, url_mode, layout;
    int url_changed, was_received;
    (void)type; (void)flags; (void)ctx;
    if (!payload || len < 3) return;
    /* A marker armed mid-session applies at this Position / Map Cards change. */
    alt_url_diag_refresh();
    en = payload[0] ? 1 : 0;
    url_mode = payload[1] ? 1 : 0;
    layout = (payload[2] <= 2) ? (int)payload[2] : ALT_LAYOUT_RIGHT;
    url_changed = (url_mode != alt_url_mode_get()) || (layout != alt_layout_get());
    alt_user_enable_set(en);
    alt_url_mode_set(url_mode);
    alt_layout_set(layout);
    pthread_mutex_lock(&g_alt_cfg_lock);
    was_received = g_alt_cfg_received;
    g_alt_cfg_received = 1;
    pthread_cond_broadcast(&g_alt_cfg_cond);
    pthread_mutex_unlock(&g_alt_cfg_lock);
    if (was_received && url_changed && en) {
        int rc = alt_show_ui_for_mode(0, alt_zone_mode_get(), "cfg-change");
        (void)rc;
        LOG_WARN(LOG_MODULE, "alt: cfg enable=%d url_mode=%d layout=%d -> cluster url %s rc=%d%s",
                 en, url_mode, layout, alt_cluster_url(), rc, ap_status(rc));
    } else {
        LOG_INFO(LOG_MODULE, "alt: cfg enable=%d url_mode=%d layout=%d%s",
                 en, url_mode, layout, was_received ? "" : " (initial bus sync)");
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
