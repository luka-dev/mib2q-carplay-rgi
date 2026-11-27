/* MU1316's DIO sends five-byte, single-contact touchscreen reports. Register
 * a second HID with libairplay's own multitouch descriptor for pinch only.
 * The stock touchscreen supplies its main-screen UUID and still owns taps/pans. */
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
    ref (*copy)(ref,ref,ref,int *);
    int (*set)(ref,ref,ref,ref);
    int (*create)(ref *,ref);
    int (*reg)(ref);
    int (*dereg)(ref);
    int (*descriptor)(uint8_t **,size_t *,const geometry_t *);
    int (*post)(ref,const void *,size_t);
    unsigned char (*equal)(ref,ref);
    void (*release)(ref);
} api;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static ref device, owner;
static void *library;
static uint32_t token;
static uint64_t last_sample;
static uint8_t last_report[10];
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
    }
    held = false;
}
static void close_device(void) {
    lift();
    if (device) {
        api.dereg(device);
        api.release(device);
        device = NULL;
        publish();
    }
    owner = NULL;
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
static ref screen_uuid(void) {
    ref list = api.devices(NULL), name = key("Eso_TouchScreen"), uuid = NULL;
    if (list && name) {
        long i, count = api.count(list);
        for (i = 0; i < count && !uuid; i++) {
            ref d = api.at(list,i);
            ref found = property(d,"name");
            if (found && api.equal(found,name)) uuid = property(d,"displayUUID");
            if (found) api.release(found);
        }
    }
    if (list) api.release(list);
    if (name) api.release(name);
    return uuid;
}
static ref create_device(ref uuid) {
    const geometry_t geometry = {1023,479,2};
    size_t size = 0;
    uint8_t *bytes = NULL;
    ref d = NULL, data = NULL, name = NULL;
    if (api.descriptor(&bytes,&size,&geometry) == 0 && size == 117) {
        data = api.data(NULL,bytes,(long)size);
        name = key("MMI two-finger input");
        bool registered = api.create(&d,NULL) == 0 && d && set_property(d,"displayUUID",uuid)
            && set_property(d,"hidDescriptor",data) && set_property(d,"name",name) && api.reg(d) == 0;
        if (!registered && d) { api.release(d); d = NULL; }
    }
    free(bytes);
    if (data) api.release(data);
    if (name) api.release(name);
    return d;
}

void cursor_pinch_prepare(void *session) {
    if (!session) return;
    pthread_mutex_lock(&mutex);
    if (ready && (!device || owner != session)) {
        close_device();
        ref uuid = screen_uuid();
        if (uuid) {
            device = create_device(uuid);
            api.release(uuid);
            if (device) {
                owner = session;
                LOG_INFO(LOG_MODULE, "registered two-contact HID for main display");
                if (!++token) ++token;
                publish();
            }
        }
    }
    pthread_mutex_unlock(&mutex);
}

static unsigned le16(const uint8_t *p) { return p[0] + ((unsigned)p[1] << 8); }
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
            last_report[0] = last_report[5] = 1;
            memcpy(last_report+1,p+5,4); memcpy(last_report+6,p+9,4);
            held = true;
            int rc = api.post(device,last_report,sizeof(last_report));
            if (p[4] == 1)
                LOG_INFO(LOG_MODULE, "pinch press (%u,%u)-(%u,%u) rc=%d",
                         le16(p+5), le16(p+7), le16(p+9), le16(p+11), rc);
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
    if (session == owner) close_device();
    pthread_mutex_unlock(&mutex);
}
static void init(void) {
    pthread_mutex_lock(&mutex);
    library = dlopen("/mnt/app/eso/lib/libairplay.so", RTLD_NOW | RTLD_LOCAL);
    if (!library) goto done;
#define RESOLVE(field,symbol) if (!(api.field = dlsym(library,symbol))) goto done
    RESOLVE(devices,"HIDCopyDevices"); RESOLVE(count,"CFArrayGetCount"); RESOLVE(at,"CFArrayGetValueAtIndex");
    RESOLVE(string,"CFStringCreateWithCString"); RESOLVE(data,"CFDataCreate"); RESOLVE(equal,"CFEqual");
    RESOLVE(release,"CFRelease"); RESOLVE(copy,"HIDDeviceCopyProperty"); RESOLVE(set,"HIDDeviceSetProperty");
    RESOLVE(create,"HIDDeviceCreateVirtual"); RESOLVE(reg,"HIDRegisterDevice"); RESOLVE(dereg,"HIDDeregisterDevice");
    RESOLVE(descriptor,"HIDMultiTouchScreenCreateDescriptor"); RESOLVE(post,"HIDDevicePostReport");
#undef RESOLVE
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
    ready = false; close_device();
    if (library) { dlclose(library); library = NULL; }
    pthread_mutex_unlock(&mutex);
}
const hook_module_def_t cursor_pinch_module = {
    .name="cursor-pinch", .priority=HOOK_PRIORITY_LOW,
    .on_init=init, .on_shutdown=shutdown_module, .airplay={.on_setup_request=setup, .on_teardown=teardown}
};
