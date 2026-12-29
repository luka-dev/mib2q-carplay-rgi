/* Upgrade MU1316's stock single-contact Eso_TouchScreen HID in-place to a
 * 2-contact transducer-indexed multitouch descriptor (129 bytes, 10-byte
 * reports — Apple Virtualization.framework / iOS IOHIDDigitizer layout).
 *
 * Why transducer-indexed (Usage 0x38 + In Range 0x32 + Touch 0x33) instead of
 * stock libairplay's HIDMultiTouchScreenCreateDescriptor (117 bytes):
 *  - Verified live against iOS 26.6.2 backboardd: stock 117-byte descriptor
 *    omits Transducer Index (0x38), so iOS maps BOTH finger slots to
 *    pathIndex=0 ("range-in for pathIndex with existing contact -- using
 *    existing: pathIndex: 0") and never recognizes a 2-finger pinch.
 *  - Adding 6-bit Transducer Index (0x38) + 1-bit In Range (0x32) + 1-bit
 *    Touch (0x33) keeps each finger slot at 5 bytes (10 bytes total for 2
 *    contacts):
 *      slot 0: byte 0 = 0xC0 (index=0, inRange=1, touch=1) or 0x00 (lifted)
 *      slot 1: byte 5 = 0xC1 (index=1, inRange=1, touch=1) or 0x01 (lifted)
 *  - Upgrading Eso_TouchScreen's hidDescriptor in-place on the very first
 *    /info (even when session is NULL) keeps native uuid, displayUUID,
 *    countryCode, productID, vendorID, and HIDBrowser wiring intact.
 *  - Stock 5-byte single-contact reports from dio_manager are transparently
 *    promoted to 10-byte transducer-indexed reports in HIDDevicePostReport;
 *    2-contact pinch reports post directly to the same Eso_TouchScreen handle. */
#include "pinch.h"
#include "../framework/bus.h"
#include "../framework/logging.h"

DEFINE_LOG_MODULE(PAD);

#define PINCH_READY 0x0042
#define PINCH_INPUT 0x011c

#define FINGER_FLAG_ACTIVE 0xC0u /* bit 6 = In Range (0x32), bit 7 = Touch (0x33) */

#define TOUCH_FINGER_DESC \
    0x05, 0x0d,             /*   Usage Page (Digitizer) */ \
    0x09, 0x22,             /*   Usage (Finger) */ \
    0xa1, 0x02,             /*   Collection (Logical) */ \
    0x09, 0x38,             /*     Usage (Transducer Index) */ \
    0x15, 0x00,             /*     Logical Minimum (0) */ \
    0x25, 0x3f,             /*     Logical Maximum (63) */ \
    0x75, 0x06,             /*     Report Size (6) */ \
    0x95, 0x01,             /*     Report Count (1) */ \
    0x81, 0x02,             /*     Input (Data, Var, Abs) */ \
    0x09, 0x32,             /*     Usage (In Range) */ \
    0x09, 0x33,             /*     Usage (Touch) */ \
    0x15, 0x00,             /*     Logical Minimum (0) */ \
    0x25, 0x01,             /*     Logical Maximum (1) */ \
    0x75, 0x01,             /*     Report Size (1) */ \
    0x95, 0x02,             /*     Report Count (2) */ \
    0x81, 0x02,             /*     Input (Data, Var, Abs) */ \
    0x05, 0x01,             /*     Usage Page (Generic Desktop) */ \
    0x09, 0x30,             /*     Usage (X) */ \
    0x15, 0x00,             /*     Logical Minimum (0) */ \
    0x26, 0xff, 0x03,       /*     Logical Maximum (1023) */ \
    0x75, 0x10,             /*     Report Size (16) */ \
    0x95, 0x01,             /*     Report Count (1) */ \
    0x81, 0x02,             /*     Input (Data, Var, Abs) */ \
    0x09, 0x31,             /*     Usage (Y) */ \
    0x15, 0x00,             /*     Logical Minimum (0) */ \
    0x26, 0xdf, 0x01,       /*     Logical Maximum (479) */ \
    0x75, 0x10,             /*     Report Size (16) */ \
    0x95, 0x01,             /*     Report Count (1) */ \
    0x81, 0x02,             /*     Input (Data, Var, Abs) */ \
    0xc0                    /*   End Collection */

static const uint8_t k_multitouch_descriptor[129] = {
    0x05, 0x0d,             /* Usage Page (Digitizer) */
    0x09, 0x04,             /* Usage (Touch Screen) */
    0xa1, 0x01,             /* Collection (Application) */
    TOUCH_FINGER_DESC,
    TOUCH_FINGER_DESC,
    0xc0                    /* End Collection */
};

typedef void *ref;
static struct {
    ref (*devices)(int *);
    int (*count)(ref);
    ref (*at)(ref,int);
    ref (*string)(ref,const char *,uint32_t);
    ref (*data)(ref,const uint8_t *,int);
    int (*data_len)(ref);
    ref (*copy)(ref,ref,ref,int *);
    int (*set)(ref,ref,ref,ref);
    int (*post)(ref,const void *,size_t);
    unsigned char (*equal)(ref,ref);
    ref (*retain)(ref);
    void (*release)(ref);
} api;

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static ref device, owner;
static void *g_upgraded_dev;
static void *library;
static uint32_t token;
static uint32_t desired_ready;
static bool ready_dirty;
static uint64_t last_sample;
static uint8_t last_report[10];
static uint32_t pinch_frames;
static bool ready, held;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void publish_locked(uint32_t value) {
    desired_ready = value;
    uint8_t p[] = {value >> 24, value >> 16, value >> 8, value};
    ready_dirty = (bus_send(PINCH_READY, BUS_FLAG_BINARY | BUS_FLAG_STICKY, p, sizeof(p)) != HOOK_OK);
}

static void lift(void) {
    if (held && device) {
        last_report[0] = 0x00u; /* index 0, out-of-range, lifted */
        last_report[5] = 0x01u; /* index 1, out-of-range, lifted */
        api.post(device,last_report,sizeof(last_report));
        LOG_INFO(LOG_MODULE, "pinch lift frames=%u", (unsigned)pinch_frames);
    }
    held = false;
    pinch_frames = 0;
}

static ref key(const char *name) { return api.string(NULL,name,0x08000100); }

static ref property(ref d,const char *name) {
    ref k = key(name);
    if (!k) return NULL;
    ref value = api.copy(d,k,NULL,NULL);
    api.release(k);
    return value;
}

static bool set_property(ref d,const char *name,ref value) {
    ref k = key(name);
    bool ok = k && value && api.set(d,k,NULL,value) == 0;
    if (k) api.release(k);
    return ok;
}

/* Locate stock Eso_TouchScreen in libairplay's registered HID list.
 * Caller releases the returned ref if non-NULL. */
static ref find_touchscreen(void) {
    ref list = api.devices(NULL), name = key("Eso_TouchScreen"), target = NULL;
    if (list && name) {
        long i, count = api.count(list);
        for (i = 0; i < count && !target; i++) {
            ref d = api.at(list,i);
            ref found = property(d,"name");
            if (found && api.equal(found,name)) {
                target = d;
                api.retain(target);
            }
            if (found) api.release(found);
        }
    }
    if (list) api.release(list);
    if (name) api.release(name);
    return target;
}

static bool upgrade_touchscreen_descriptor(ref d, long *old_len_out, size_t *new_len_out) {
    long old_len = -1;
    ref old_desc = property(d, "hidDescriptor");
    if (old_desc) {
        if (api.data_len) old_len = api.data_len(old_desc);
        api.release(old_desc);
    }
    if (old_len_out) *old_len_out = old_len;
    ref data = api.data(NULL, k_multitouch_descriptor, (int)sizeof(k_multitouch_descriptor));
    if (!data) return false;
    bool ok = set_property(d,"hidDescriptor",data);
    api.release(data);
    if (ok && new_len_out) *new_len_out = sizeof(k_multitouch_descriptor);
    return ok;
}

void cursor_pinch_prepare(void *session) {
    pthread_mutex_lock(&mutex);
    if (!ready) {
        pthread_mutex_unlock(&mutex);
        return;
    }
    ref eso = find_touchscreen();
    if (!eso) {
        if (session) {
            LOG_WARN(LOG_MODULE, "Eso_TouchScreen not found during pinch prepare (session=%p)", session);
        }
        pthread_mutex_unlock(&mutex);
        return;
    }
    if (eso != device) {
        long old_len = -1;
        size_t new_len = 0;
        if (upgrade_touchscreen_descriptor(eso, &old_len, &new_len)) {
            lift();
            if (device) api.release(device);
            device = eso;
            eso = NULL; /* ownership transferred */
            __atomic_store_n(&g_upgraded_dev, device, __ATOMIC_RELEASE);
            if (session) owner = session;
            if (!++token) ++token;
            LOG_INFO(LOG_MODULE, "upgraded Eso_TouchScreen (%p) to 2-contact multitouch (%ld -> %zu B)",
                     device, old_len, new_len);
            publish_locked(owner ? token : 0);
        } else {
            LOG_WARN(LOG_MODULE, "failed to upgrade Eso_TouchScreen (%p) descriptor", eso);
            if (session && owner && owner != session) {
                /* Do not leave a previous phone's owner/token live across a takeover. */
                lift();
                owner = NULL;
                if (!++token) ++token;
                publish_locked(0);
            }
        }
    } else if (session && owner != session) {
        /* A new phone may take over before the previous owner's teardown. */
        if (owner) {
            lift();
            if (!++token) ++token;
        }
        owner = session;
        publish_locked(token);
    } else if (ready_dirty) {
        publish_locked(desired_ready);
    }
    if (eso) api.release(eso);
    pthread_mutex_unlock(&mutex);
}

int cursor_pinch_intercept_post(void *hid_device, const void *report, size_t report_len,
                                cursor_pinch_hid_post_fn real_post) {
    if (!real_post) return -1;
    void *target = __atomic_load_n(&g_upgraded_dev, __ATOMIC_ACQUIRE);
    if (!target || hid_device != target) {
        return real_post(hid_device, report, report_len);
    }
    if (report_len == 5u && report) {
        pthread_mutex_lock(&mutex);
        bool active_pinch = held;
        pthread_mutex_unlock(&mutex);
        if (active_pinch) return 0;
        const uint8_t *in = (const uint8_t *)report;
        uint8_t buf[10];
        /* Slot 0 = transducer index 0 (InRange|Touch when stock tip bit is set).
         * Slot 1 = transducer index 1 (out-of-range, lifted). */
        buf[0] = (in[0] & 1u) ? (uint8_t)(FINGER_FLAG_ACTIVE | 0u) : 0x00u;
        memcpy(buf + 1u, in + 1u, 4u);
        buf[5] = 0x01u;
        memset(buf + 6u, 0, 4u);
        return real_post(hid_device, buf, sizeof(buf));
    }
    return real_post(hid_device, report, report_len);
}

#if !ENABLE_STATE_TRACE && !defined(CURSOR_PINCH_TESTING)
HOOK_EXPORT int HIDDevicePostReport(void *hid_device, const void *report, size_t report_len) {
    static cursor_pinch_hid_post_fn real_post;
    if (!real_post) {
        real_post = (cursor_pinch_hid_post_fn)dlsym(RTLD_NEXT, "HIDDevicePostReport");
    }
    return cursor_pinch_intercept_post(hid_device, report, report_len, real_post);
}
#endif

static unsigned le16(const uint8_t *p) { return p[0] + ((unsigned)p[1] << 8); }
static void put_le16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v & 0xFFu); p[1] = (uint8_t)(v >> 8); }

static void command(uint16_t type,uint8_t flags,const uint8_t *p,uint32_t len,void *ctx) {
    (void)type; (void)ctx;
    if (flags != BUS_FLAG_BINARY || len != 13 || !p || p[4] > 3 ||
            le16(p+5) >= 1024 || le16(p+7) >= 480 || le16(p+9) >= 1024 || le16(p+11) >= 480)
        return;
    uint32_t requested = ((uint32_t)p[0]<<24) | ((uint32_t)p[1]<<16) | ((uint32_t)p[2]<<8) | p[3];
    pthread_mutex_lock(&mutex);
    if (device && owner && requested == token) {
        if (p[4] == 0) lift();
        else if (p[4] == 3) { if (held) last_sample = now_ms(); }
        else if (p[4] == 1 || held) {
            if (p[4] == 1) lift();
            unsigned x1 = le16(p+5), y1 = le16(p+7), x2 = le16(p+9), y2 = le16(p+11);
            last_report[0] = (uint8_t)(FINGER_FLAG_ACTIVE | 0u);
            put_le16(last_report+1, x1); put_le16(last_report+3, y1);
            last_report[5] = (uint8_t)(FINGER_FLAG_ACTIVE | 1u);
            put_le16(last_report+6, x2); put_le16(last_report+8, y2);
            held = true;
            pinch_frames++;
            int rc = api.post(device,last_report,sizeof(last_report));
            if (p[4] == 1)
                LOG_INFO(LOG_MODULE, "pinch press (%u,%u)-(%u,%u) rc=%d",
                         x1, y1, x2, y2, rc);
            if (rc != 0) {
                LOG_WARN(LOG_MODULE, "pinch HIDDevicePostReport failed rc=%d op=%u", rc, p[4]);
                lift();
            }
            last_sample = now_ms();
        }
    }
    pthread_mutex_unlock(&mutex);
}

void cursor_pinch_tick(void) {
    pthread_mutex_lock(&mutex);
    if (held && now_ms() - last_sample > 500) lift();
    if (ready_dirty) publish_locked(desired_ready);
    pthread_mutex_unlock(&mutex);
}

static void setup_response(hook_setup_ctx_t *setup) {
    if (setup && setup->result == 0 && setup->session)
        cursor_pinch_prepare(setup->session);
}

static void teardown(void *session,void *request,int reason) {
    (void)reason;
    if (request) return;
    pthread_mutex_lock(&mutex);
    if (session && session == owner) {
        /* Release any in-flight 2-contact pinch, but keep device + g_upgraded_dev intact:
         * Eso_TouchScreen belongs to dio_manager and keeps its 129-byte multitouch
         * descriptor across sessions, so 5->10 byte promotion must stay active. */
        lift();
        owner = NULL;
        /* Invalidate delayed commands even if both the HID and TCP survive. */
        if (!++token) ++token;
        publish_locked(0);
    }
    pthread_mutex_unlock(&mutex);
}

static void init(void) {
    pthread_mutex_lock(&mutex);
    library = dlopen("/mnt/app/eso/lib/libairplay.so", RTLD_NOW | RTLD_LOCAL);
    if (!library) goto done;
#define RESOLVE(field,symbol) if (!(api.field = dlsym(library,symbol))) goto done
    RESOLVE(devices,"HIDCopyDevices"); RESOLVE(count,"CFArrayGetCount"); RESOLVE(at,"CFArrayGetValueAtIndex");
    RESOLVE(string,"CFStringCreateWithCString"); RESOLVE(data,"CFDataCreate"); RESOLVE(equal,"CFEqual");
    RESOLVE(retain,"CFRetain"); RESOLVE(release,"CFRelease");
    RESOLVE(copy,"HIDDeviceCopyProperty"); RESOLVE(set,"HIDDeviceSetProperty");
    api.post = dlsym(RTLD_NEXT, "HIDDevicePostReport");
    if (!api.post) api.post = dlsym(library, "HIDDevicePostReport");
    if (!api.post) goto done;
#undef RESOLVE
    api.data_len = dlsym(library, "CFDataGetLength");
    token = (uint32_t)now_ms() ^ ((uint32_t)getpid()<<16);
    ready = true;
done:
    if (!ready) LOG_WARN(LOG_MODULE, "MU1316 multitouch HID API unavailable");
    pthread_mutex_unlock(&mutex);
    bus_set_sticky(PINCH_READY,true);
    pthread_mutex_lock(&mutex);
    publish_locked(0);
    pthread_mutex_unlock(&mutex);
    bus_on(PINCH_INPUT,command,NULL);
}

static void shutdown_module(void) {
    bus_off(PINCH_INPUT);
    pthread_mutex_lock(&mutex);
    ready = false;
    lift();
    __atomic_store_n(&g_upgraded_dev, NULL, __ATOMIC_RELEASE);
    if (device) {
        api.release(device);
        device = NULL;
    }
    owner = NULL;
    publish_locked(0);
    ready_dirty = false;
    if (library) { dlclose(library); library = NULL; }
    pthread_mutex_unlock(&mutex);
}

const hook_module_def_t cursor_pinch_module = {
    .name="cursor-pinch", .priority=HOOK_PRIORITY_LOW,
    .on_init=init, .on_shutdown=shutdown_module, .airplay={.on_setup_response_final=setup_response, .on_teardown=teardown}
};
