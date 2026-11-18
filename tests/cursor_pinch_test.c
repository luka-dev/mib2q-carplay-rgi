#include <assert.h>
#include <stdio.h>
#include "../hook/touch_cursor/pinch.c"

/* Exercise the real bus command path, substituting only the final HID API. */
static int posts, deregisters, releases;
static uint8_t observed[10];
static int post(ref d,const void *p,size_t size) {
    assert(d == device && size == sizeof(observed));
    memcpy(observed,p,size); posts++; return 0;
}
static int dereg(ref d) { assert(d == device); deregisters++; return 0; }
static void drop(ref d) { assert(d == device); releases++; }
void bus_set_sticky(uint16_t t,bool s) { (void)t; (void)s; }
hook_result_t bus_on(uint16_t t,bus_handler_t h,void *c) { (void)t; (void)h; (void)c; return HOOK_OK; }
void bus_off(uint16_t t) { (void)t; }
hook_result_t bus_send(uint16_t t,uint8_t f,const uint8_t *p,uint32_t n) {
    assert(t == PINCH_READY && f == (BUS_FLAG_BINARY | BUS_FLAG_STICKY) && n == 4 && p);
    return HOOK_OK;
}
int main(void) {
    uint8_t p[] = {1,2,3,4,1, 100,0,17,0, 0xab,3,0x37,1};
    uint8_t expected[] = {1,100,0,17,0, 1,0xab,3,0x37,1};
    device = &device; owner = &owner; token = 0x01020304;
    api.post=post; api.release=drop; api.dereg=dereg;
    command(0,0,p,sizeof(p),NULL);
    command(0,BUS_FLAG_BINARY,p,sizeof(p)-1,NULL);
    p[3] = 0; command(0,BUS_FLAG_BINARY,p,sizeof(p),NULL); p[3] = 4;
    p[4] = 2; command(0,BUS_FLAG_BINARY,p,sizeof(p),NULL);
    assert(!posts);
    p[4] = 1; command(0,BUS_FLAG_BINARY,p,sizeof(p),NULL);
    assert(held && posts == 1 && !memcmp(observed,expected,10));
    p[4] = 3; command(0,BUS_FLAG_BINARY,p,sizeof(p),NULL);
    assert(held && posts == 1);
    p[4] = 2; p[5] = 110; command(0,BUS_FLAG_BINARY,p,sizeof(p),NULL);
    assert(held && posts == 2 && observed[1] == 110);
    last_sample = now_ms()-501; cursor_pinch_tick();
    assert(!held && posts == 3 && !observed[0] && !observed[5]);
    command(0,BUS_FLAG_BINARY,p,sizeof(p),NULL);
    assert(posts == 3);
    p[4] = 1; command(0,BUS_FLAG_BINARY,p,sizeof(p),NULL);
    teardown(&device,NULL,0); teardown(owner,&p,0);
    assert(device && held);
    teardown(owner,NULL,0);
    assert(!device && !held && posts == 5 && deregisters == 1 && releases == 1);
    puts("Pinch HID PASS (reports, stale input, watchdog release, scoped teardown)");
}
