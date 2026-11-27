/* Upgrade MU1316's stock single-contact Eso_TouchScreen HID in-place to
 * libairplay's native 2-contact multitouch descriptor (117 bytes, 10-byte
 * reports — matching factory Audi MHI3 single-TouchScreen architecture).
 *
 * Why in-place upgrade instead of a second virtual TouchScreen HID:
 *  - Stock dio_manager already registers Eso_TouchScreen with native uuid,
 *    displayUUID, countryCode, productID, vendorID, and HIDBrowser wiring.
 *  - Upgrading its hidDescriptor on the very first /info (even when session
 *    is NULL) guarantees iOS sees ONE 2-contact TouchScreen from /info #1.
 *  - Stock 5-byte single-contact reports from dio_manager are transparently
 *    promoted to 10-byte reports (slot 0 = single touch, slot 1 = lifted)
 *    in HIDDevicePostReport; 2-contact pinch reports post directly to the
 *    same Eso_TouchScreen handle. */
#include "pinch.h"
#include "../framework/bus.h"
#include "../framework/logging.h"

DEFINE_LOG_MODULE(PAD);

#define PINCH_READY 0x0042
#define PINCH_INPUT 0x011c
typedef void *ref;
typedef struct { uint16_t max_x, max_y; uint32_t slots; } geometry_t;
static struct {
    ref (*devices)(int *);
    long (*count)(ref);
    ref (*at)(ref,long);
    ref (*string)(ref,const char *,uint32_t);
    ref (*data)(ref,const uint8_t *,long);
    long (*data_len)(ref);
    ref (*copy)(ref,ref,ref,int *);
    int (*set)(ref,ref,ref,ref);
    int (*descriptor)(uint8_t **,size_t *,const geometry_t *);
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
static uint64_t last_sample;
static uint8_t last_report[10];
static uint32_t pinch_frames;
static bool ready, held;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void publish(void) {
    uint32_t value = device ? token : 0;
    uint8_t p[] = {value >> 24, value >> 16, value >> 8, value};
    bus_send(PINCH_READY, BUS_FLAG_BINARY | BUS_FLAG_STICKY, p, sizeof(p));
}

static void lift(void) {
    if (held && device) {
        last_report[0] = last_report[5] = 0;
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
    const geometry_t geometry = {1023,479,2};
    uint8_t *bytes = NULL;
    size_t size = 0;
    long old_len = -1;
    ref old_desc = property(d, "hidDescriptor");
    if (old_desc) {
        if (api.data_len) old_len = api.data_len(old_desc);
        api.release(old_desc);
    }
    if (old_len_out) *old_len_out = old_len;
    if (api.descriptor(&bytes,&size,&geometry) != 0 || size != 117) {
        free(bytes);
        return false;
    }
    ref data = api.data(NULL,bytes,(long)size);
    free(bytes);
    if (!data) return false;
    bool ok = set_property(d,"hidDescriptor",data);
    api.release(data);
    if (ok && new_len_out) *new_len_out = size;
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
            publish();
        } else {
            LOG_WARN(LOG_MODULE, "failed to upgrade Eso_TouchScreen (%p) descriptor", eso);
        }
    } else if (session && owner != session) {
        owner = session;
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
        uint8_t buf[10];
        memcpy(buf, report, 5u);
        memset(buf + 5u, 0, 5u);
        /* HIDMultiTouchScreenCreateDescriptor declares LogicalMin=1 for X/Y on active tips. */
        if (buf[0]) {
            if (buf[1] == 0 && buf[2] == 0) buf[1] = 1;
            if (buf[3] == 0 && buf[4] == 0) buf[3] = 1;
        }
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
    if (device && requested == token) {
        if (p[4] == 0) lift();
        else if (p[4] == 3) { if (held) last_sample = now_ms(); }
        else if (p[4] == 1 || held) {
            if (p[4] == 1) lift();
            unsigned x1 = le16(p+5), y1 = le16(p+7), x2 = le16(p+9), y2 = le16(p+11);
            if (x1 < 1u) x1 = 1u;
            if (y1 < 1u) y1 = 1u;
            if (x2 < 1u) x2 = 1u;
            if (y2 < 1u) y2 = 1u;
            last_report[0] = 1; put_le16(last_report+1, x1); put_le16(last_report+3, y1);
            last_report[5] = 1; put_le16(last_report+6, x2); put_le16(last_report+8, y2);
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
    pthread_mutex_unlock(&mutex);
}

static void setup(hook_setup_ctx_t *setup) {
    if (setup) cursor_pinch_prepare(setup->session);
}

static void teardown(void *session,void *request,int reason) {
    (void)reason;
    if (request) return;
    pthread_mutex_lock(&mutex);
    if (session == owner) {
        /* Release any in-flight 2-contact pinch, but keep device + g_upgraded_dev intact:
         * Eso_TouchScreen belongs to dio_manager and keeps its 117-byte multitouch
         * descriptor across sessions, so 5->10 byte promotion must stay active. */
        lift();
        owner = NULL;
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
    RESOLVE(descriptor,"HIDMultiTouchScreenCreateDescriptor");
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
    publish();
    if (library) { dlclose(library); library = NULL; }
    pthread_mutex_unlock(&mutex);
}

const hook_module_def_t cursor_pinch_module = {
    .name="cursor-pinch", .priority=HOOK_PRIORITY_LOW,
    .on_init=init, .on_shutdown=shutdown_module, .airplay={.on_setup_request=setup, .on_teardown=teardown}
};
