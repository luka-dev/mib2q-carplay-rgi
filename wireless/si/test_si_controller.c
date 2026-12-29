/* Execute the actual parser/ledger/policy with observable native-operation
 * boundaries. Native ARM helpers and the physical HU are separate checks. */
#include "si_controller.h"
#include "si_envv.h"
#include "si_policy.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint64_t g_fake_ms = 10000;
static uint64_t fake_clock(void) { return g_fake_ms; }

struct mock { struct si_native_status s; unsigned adds, removes, starts, stops, child_events; int child_alive; int fail_next_wired_start; int fail_next_wireless_start; int async_stop; uint32_t next_id; };
static int snap(void *v,struct si_native_status *s) { *s=((struct mock *)v)->s; return 1; }
static int upsert(void *v,uint32_t *id,const char *key,const char *name) {
    struct mock *m=v; assert(*key && *name); ++m->adds;
    if (!*id) { if (!m->next_id) m->next_id=100; *id=m->next_id++; }
    return SI_OK;
}
static int remove_phone(void *v,uint32_t id) { assert(id>=100); ++((struct mock *)v)->removes; return SI_OK; }
static int start(void *v,uint32_t id,uint32_t app) {
    struct mock *m=v;
    if (id<100 && m->fail_next_wired_start) { m->fail_next_wired_start=0; return SI_UNAVAILABLE; }
    if (id>=100 && m->fail_next_wireless_start) { int rc=m->fail_next_wireless_start; m->fail_next_wireless_start=0; return rc; }
    if (id>=100) { assert(si_control_prepare(id)); assert(si_control_connect_wireless(v,id)==1); }
    m->s.app=(int32_t)app; m->s.state=16; m->s.device=id; ++m->starts; return SI_OK;
}
static int stop(void *v,uint32_t id) {
    struct mock *m=v;
    if (m->s.app==-1) return SI_OK; /* si_native.c cancel(): nothing runs, nothing to stop */
    assert(m->s.device==id); ++m->stops;
    if (m->async_stop) return SI_OK; /* the child is still ending */
    m->s.app=-1; m->s.state=0; m->s.device=0; return SI_OK;
}
static int alive(void *v,uint32_t pid) { assert(pid==1234||pid==1235); return ((struct mock *)v)->child_alive; }
static int child_state(void *v,uint32_t kind,uint32_t state,uint32_t cookie) {
    (void)kind;(void)cookie;
    struct mock *m=v;++m->child_events;m->s.state=(int32_t)state;return SI_OK;
}
static const struct si_native_ops ops={snap,upsert,remove_phone,start,stop,alive,child_state};
static uint32_t serial;
static struct si_request request(unsigned op) {
    struct si_request r; memset(&r,0,sizeof(r));
    r.operation=(uint8_t)op; r.request_id=++serial; r.si_epoch=0x1122334455667788ULL;
    r.daemon_epoch=7; r.link_generation=3;
    strcpy(r.phone_key,"bt:01:02:03:04:05:06"); strcpy(r.name,"iPhone"); return r;
}
static struct si_reply execute(struct mock *m,struct si_request *r) {
    struct si_reply reply; unsigned slot;
    if (si_control_submit(r,&slot,&reply)) { si_control_execute(slot,m); si_control_result(slot,&reply); }
    return reply;
}
static void init(struct mock *m) {
    memset(m,0,sizeof(*m)); m->s.app=-1; serial=0; g_fake_ms=10000;
    si_control_set_clock_for_test(fake_clock);
    setenv("CARPLAY_SI_POLICY_PATH", "/tmp/test_si_policy_none.conf", 1);
    setenv("CARPLAY_SI_SETTINGS_PATH", "/tmp/test_si_settings_none", 1);
    unlink("/tmp/test_si_policy_none.conf");
    unlink("/tmp/test_si_settings_none");
    si_control_init(0x1122334455667788ULL,&ops);
    struct si_request hello=request(SI_HELLO); hello.si_epoch=0;
    assert(execute(m,&hello).result==SI_OK);
}
static void put32(unsigned char *p,uint32_t n) { for(unsigned i=0;i<4;++i)p[i]=(unsigned char)(n>>(8*i)); }
static void parser(void) {
    unsigned char f[SI_WIRE_SIZE]={0}, response[SI_WIRE_SIZE]; struct si_request r;
    memcpy(f,"SIW2",4); f[4]=2; f[5]=SI_UPSERT_PHONE;
    put32(f+8,SI_WIRE_SIZE); put32(f+12,1); put32(f+16,5); put32(f+24,7); put32(f+28,3);
    strcpy((char *)f+32,"bt:01:02:03:04:05:06"); strcpy((char *)f+64,"iPhone");
    assert(si_wire_decode(f,&r));
    for(unsigned i=0;i<32;++i) {
        unsigned char old=f[i];
        if (i<12 || (i>=164)) { f[i]^=0x80; assert(!si_wire_decode(f,&r)); f[i]=old; }
    }
    f[164]=1; assert(!si_wire_decode(f,&r)); f[164]=0;
    f[64]=0xc0; f[65]=0x80; f[66]=0; assert(!si_wire_decode(f,&r));
    f[64]=0xed; f[65]=0xa0; f[66]=0x80; f[67]=0; assert(!si_wire_decode(f,&r));
    f[64]=0xf4; f[65]=0x90; f[66]=0x80; f[67]=0x80; f[68]=0; assert(!si_wire_decode(f,&r));
    memset(f+64,0,96); memcpy(f+64,"\xd0\xa2\xd0\xb5\xd1\x81\xd1\x82",8); assert(si_wire_decode(f,&r));
    struct si_reply reply={0}; reply.result=SI_STALE; reply.app=-1; reply.si_epoch=0x1122334455667788ULL;
    si_wire_reply(&reply,response); assert(!memcmp(response,"SIR2",4)); assert(response[32]==SI_STALE && response[44]==255);
    unsigned x=47426351;
    for(unsigned n=0;n<20000;++n) {
        unsigned char mutated[SI_WIRE_SIZE]; memcpy(mutated,f,sizeof(f));
        x=x*1664525+1013904223; unsigned index=x%SI_WIRE_SIZE;
        x=x*1664525+1013904223; mutated[index]^=(unsigned char)(1+(x%255));
        (void)si_wire_decode(mutated,&r);
    }
}
static void child_state_lifetime(void) {
    struct mock m;init(&m);struct si_request add=request(SI_UPSERT_PHONE),activate=request(SI_ACTIVATE);
    assert(execute(&m,&add).result==SI_OK&&execute(&m,&activate).result==SI_OK);
    m.child_alive=1;si_control_child_started(1,1234);si_control_tick(&m);
    struct si_child_state event={0x1122334455667788ULL,1234,1,3,1,1,0,0},decoded;
    unsigned char frame[SI_CHILD_STATE_SIZE];si_child_state_encode(&event,frame);
    assert(si_child_state_decode(frame,sizeof(frame),&decoded)&&decoded.epoch==event.epoch&&
           decoded.child==event.child&&decoded.session==event.session&&decoded.link==event.link&&
           decoded.sequence==event.sequence&&decoded.state==event.state&&!decoded.kind&&!decoded.cookie);
    for(unsigned length=0;length<sizeof(frame);++length)assert(!si_child_state_decode(frame,length,&decoded));
    frame[168]=1;assert(!si_child_state_decode(frame,sizeof(frame),&decoded));frame[168]=0;
    unsigned slot;struct si_reply reply;
    assert(si_control_submit_child_state(&event,&slot,&reply));
    si_control_execute(slot,&m);si_control_result(slot,&reply);assert(reply.result==SI_OK&&m.child_events==1);
    assert(!si_control_submit_child_state(&event,&slot,&reply)&&reply.result==SI_OK&&m.child_events==1);
    event.state=5;assert(!si_control_submit_child_state(&event,&slot,&reply)&&reply.result==SI_BAD_REQUEST);
    event.state=1;++event.sequence;
    for(unsigned wrong=0;wrong<4;++wrong) {
        struct si_child_state old=event;
        if (wrong == 0) ++old.epoch;
        else if (wrong == 1) ++old.link;
        else if (wrong == 2) ++old.session;
        else if (wrong == 3) ++old.child;
        assert(!si_control_submit_child_state(&old,&slot,&reply)&&reply.result==SI_STALE);
    }
    assert(si_control_submit_child_state(&event,&slot,&reply));si_control_child_started(1,1235);
    si_control_execute(slot,&m);si_control_result(slot,&reply);assert(reply.result==SI_STALE&&m.child_events==1);
    si_control_child_started(1,1234);++event.sequence;
    assert(si_control_submit_child_state(&event,&slot,&reply));
    /* Deliver after a new attempt, including PID reuse. */
    m.s.app=-1;m.s.device=0;m.child_alive=0;si_control_tick(&m);
    activate=request(SI_ACTIVATE);assert(execute(&m,&activate).session_generation==2);
    si_control_child_started(2,1234);m.child_alive=1;
    si_control_execute(slot,&m);si_control_result(slot,&reply);assert(reply.result==SI_STALE&&m.child_events==1);
    event.session=2;event.sequence=1;
    assert(si_control_submit_child_state(&event,&slot,&reply));m.s.device=1;
    si_control_execute(slot,&m);si_control_result(slot,&reply);assert(reply.result==SI_STALE&&m.child_events==1);
    unsigned random=17;
    for(unsigned i=0;i<20000;++i) {
        unsigned char mutation[SI_CHILD_STATE_SIZE];memcpy(mutation,frame,sizeof(frame));
        random=random*1664525+1013904223;unsigned index=random%sizeof(frame);
        random=random*1664525+1013904223;mutation[index]^=(unsigned char)(1+random%255);
        (void)si_child_state_decode(mutation,sizeof(mutation),&decoded);
    }
    puts("SI bound ASI state: source tuple, duplicate ACK, delayed PID/session/wired handoff and 20000 mutations PASS");
    for(unsigned kind=SI_ASI_STATE;kind<=SI_ASI_RESTART;++kind) {
        init(&m);add=request(SI_UPSERT_PHONE);activate=request(SI_ACTIVATE);
        assert(execute(&m,&add).result==SI_OK&&execute(&m,&activate).result==SI_OK);
        m.child_alive=1;si_control_child_started(1,1234);si_control_tick(&m);
        event.epoch=0x1122334455667788ULL;event.child=1234;event.session=1;event.link=3;
        event.sequence=1;event.kind=kind;event.cookie=kind==SI_ASI_WATCHDOG?65535:0;
        event.state=kind==SI_ASI_STATE?1:kind==SI_ASI_WATCHDOG?3:kind==SI_ASI_FLUSH?255:0;
        si_child_state_encode(&event,frame);assert(si_child_state_decode(frame,sizeof(frame),&decoded));
        assert(decoded.kind==kind&&decoded.cookie==event.cookie&&decoded.state==event.state);
        assert(si_control_submit_child_state(&event,&slot,&reply));si_control_execute(slot,&m);
        si_control_result(slot,&reply);assert(reply.result==SI_OK&&m.child_events==1);
        ++event.sequence;assert(si_control_submit_child_state(&event,&slot,&reply));
        si_control_child_started(1,1235);si_control_execute(slot,&m);si_control_result(slot,&reply);
        assert(reply.result==SI_STALE&&m.child_events==1);
        frame[4]=1;assert(!si_child_state_decode(frame,sizeof(frame),&decoded));
    }
    puts("SI all ASI controls: state/watchdog/flush/teardown/restart carry the original child context PASS");
}
static uint32_t get32(const unsigned char *p) {
    return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
}
static struct si_reply snapshot(struct mock *m) {
    struct si_request s=request(SI_SNAPSHOT); struct si_reply r=execute(m,&s);
    assert(r.result==SI_OK); return r;
}
/* SI publishes one wired-release per wired CarPlay session, only after the
 * native context is idle and the wired DIO child has exited, and without
 * any wireless phone ever having been bound. */
static void wired_release(void) {
    struct mock m; init(&m); struct si_reply r=snapshot(&m);
    assert(!r.wired_release && !r.wired_active);
    /* USB CarPlay starts natively: SI app 0 on a device that is no WLAN phone. */
    m.s.app=0; m.s.state=5; m.s.device=1; si_control_wired_child_started(1234); m.child_alive=1;
    si_control_tick(&m); r=snapshot(&m);
    assert(r.wired_active && !r.wired_release && r.active_device==1 && !r.device_id && !r.session_generation);
    /* STOPPED/DISCONNECTED reached, but the wired DIO child still runs: wired_active stays 1
     * until the wired DIO child actually exits so wireless admission cannot race it! */
    m.s.app=-1; m.s.state=0; m.s.device=0;
    for(unsigned i=0;i<5;++i) { si_control_tick(&m); r=snapshot(&m); assert(r.wired_active && !r.wired_release); }
    m.child_alive=0; si_control_tick(&m); r=snapshot(&m);
    assert(r.wired_release==1 && !r.wired_active);
    for(unsigned i=0;i<5;++i) { si_control_tick(&m); assert(snapshot(&m).wired_release==1); } /* exactly once */
    /* The same counter on the wire, inside the unchanged SIR2 v2 frame. */
    unsigned char frame[SI_WIRE_SIZE]; r.present=1; r.wired_active=1; r.wired_release=0xABCDEFu;
    si_wire_reply(&r,frame);
    assert(!memcmp(frame,"SIR2",4) && frame[4]==SI_WIRE_VERSION && get32(frame+8)==SI_WIRE_SIZE);
    assert(get32(frame+60)==(0xABCDEFu<<8|3u));
    for(unsigned i=24;i<32;++i) assert(!frame[i]);
    for(unsigned i=64;i<SI_WIRE_SIZE;++i) assert(!frame[i]); /* old daemons reject any nonzero tail */
    r.present=0; r.wired_active=0; r.wired_release=0; si_wire_reply(&r,frame); assert(!get32(frame+60));
    r.wired_release=UINT32_MAX; si_wire_reply(&r,frame); assert(get32(frame+60)==0xFFFFFF00u);
    /* A child restarted inside one wired session is not a release. */
    m.s.app=0; m.s.device=1; si_control_wired_child_started(1234); m.child_alive=1; si_control_tick(&m);
    m.child_alive=0; si_control_tick(&m); si_control_wired_child_started(1235); m.child_alive=1; si_control_tick(&m);
    r=snapshot(&m); assert(r.wired_active && r.wired_release==1);
    /* A replug before the old child exits cancels the pending release. */
    m.s.app=-1; m.s.device=0; si_control_tick(&m); assert(snapshot(&m).wired_active);
    m.s.app=0; m.s.device=1; si_control_tick(&m); r=snapshot(&m); assert(r.wired_active && r.wired_release==1);
    m.s.app=-1; m.s.device=0; m.child_alive=0; si_control_tick(&m); assert(snapshot(&m).wired_release==2);
    /* A wired child SI never reported still releases once the context is idle,
     * but NEVER while native.app != -1 (otherwise immediate SI_ACTIVATE hits SI_BUSY). */
    m.s.app=0; m.s.device=2; si_control_tick(&m);
    m.s.device=0; /* app still 0 (not -1 yet!): draining, must not release yet */
    si_control_tick(&m); r=snapshot(&m);
    assert(r.wired_active && r.wired_release==2);
    m.s.app=-1; m.s.device=0; si_control_tick(&m);
    r=snapshot(&m);
    assert(!r.wired_active && r.wired_release==3);
    /* Wireless sessions and other SI apps never count as a wired release. */
    struct si_request add=request(SI_UPSERT_PHONE),activate=request(SI_ACTIVATE);
    assert(execute(&m,&add).result==SI_OK); r=execute(&m,&activate);
    assert(r.result==SI_OK && !r.wired_active && r.wired_release==3);
    si_control_child_started(r.session_generation,1234); m.child_alive=1; si_control_tick(&m);
    /* USB preempts wireless, runs, and is unplugged: one more release. */
    assert(si_control_before_connect(&m,1,0)==1); m.child_alive=0; si_control_tick(&m);
    assert(m.s.device==1 && m.s.app==0); si_control_wired_child_started(1235); m.child_alive=1;
    si_control_tick(&m); r=snapshot(&m); assert(r.wired_active && r.wired_release==3);
    m.s.app=-1; m.s.device=0; m.child_alive=0; si_control_tick(&m);
    r=snapshot(&m); assert(r.wired_release==4 && !r.wired_active);
    m.s.app=1; m.s.device=1; si_control_tick(&m); m.s.app=-1; m.s.device=0; si_control_tick(&m);
    assert(snapshot(&m).wired_release==4);
    /* The counter belongs to an SI epoch: a restarted SI starts from zero. */
    init(&m); assert(!snapshot(&m).wired_release);
    puts("SI wired release: once per wired session after child exit, no wireless binding needed, SIR2 v2 frame unchanged PASS");
}
static void manual_connect_wakeup(void) {
    struct mock m; init(&m);
    /* Upsert a phone, disable auto_connect, record refusal, then tap in HMI. */
    struct si_request add=request(SI_UPSERT_PHONE);
    struct si_reply r=execute(&m,&add);
    assert(r.result==SI_OK && r.device_id==100 && r.manual_connect==0);
    struct si_request pol=request(SI_SET_POLICY);
    pol.flags=SI_POL_WIRELESS|SI_POL_USB; /* auto_connect=0 */
    assert(execute(&m,&pol).result==SI_OK);
    struct si_request ref=request(SI_RECORD_REFUSAL);
    assert(execute(&m,&ref).result==SI_OK);
    /* Automatic activate is denied while auto_connect=0 / refused. */
    struct si_request act=request(SI_ACTIVATE);
    assert(execute(&m,&act).result==SI_DENIED);
    /* HMI tap calls si_control_manual_connect(100): bumps word-60 bits 2..7,
     * clears refusal, and grants a 30s manual admission window! */
    si_control_manual_connect(100);
    r=snapshot(&m);
    assert(r.manual_connect==1);
    unsigned char frame[SI_WIRE_SIZE];
    si_wire_reply(&r,frame);
    assert(((get32(frame+60)>>SI_REPLY_MANUAL_SHIFT)&SI_MANUAL_CONNECT_MASK)==1u);
    assert((get32(frame+60)&SI_REPLY_WIRED_ACTIVE)==0u);
    assert((get32(frame+60)>>SI_REPLY_RELEASE_SHIFT)==0u);
    for(unsigned i=24;i<32;++i) assert(!frame[i]);
    for(unsigned i=64;i<SI_WIRE_SIZE;++i) assert(!frame[i]);
    /* Daemon's follow-up SI_ACTIVATE (without SI_FLAG_MANUAL) succeeds within 30s! */
    act=request(SI_ACTIVATE);
    r=execute(&m,&act);
    assert(r.result==SI_OK && r.session_generation==1 && m.starts==1);
    /* If wireless is globally disabled, manual tap does NOT bump counter. */
    pol=request(SI_SET_POLICY); pol.flags=SI_POL_USB; /* wireless=0 */
    assert(execute(&m,&pol).result==SI_OK);
    si_control_manual_connect(100);
    assert(snapshot(&m).manual_connect==1);
    puts("SI manual connect wakeup: word60 bits 2..7, refusal clear, 30s manual window, wireless=0 gate PASS");
}
static void unsolicited_connect_blocked_after_disconnect(void) {
    struct mock m; init(&m);
    struct si_request add=request(SI_UPSERT_PHONE), act=request(SI_ACTIVATE);
    assert(execute(&m,&add).result==SI_OK);
    struct si_reply r=execute(&m,&act);
    assert(r.result==SI_OK && r.device_id==100 && m.starts==1);
    si_control_child_started(r.session_generation,1234); m.child_alive=1;
    si_control_tick(&m);
    /* Phone drops Wi-Fi: dio_manager exits cleanly (DISCONNECTED) and native SI
     * immediately calls connectDevice(100) 39 ms later before the 1 s tick! */
    m.s.app=-1; m.s.state=0; m.s.device=0; m.child_alive=0;
    assert(si_control_connect_wireless(&m,100)==0);
    assert(!si_control_prepare(100)); /* active cleared immediately */
    assert(snapshot(&m).manual_connect==0); /* auto-reconnect is NOT a manual tap */
    /* Still within 2 s cooldown: suppressed without manual_connect. */
    g_fake_ms += 500;
    assert(si_control_connect_wireless(&m,100)==0);
    assert(snapshot(&m).manual_connect==0);
    /* After >2 s idle: genuine user tap in HMI triggers manual_connect wakeup! */
    g_fake_ms += 2500;
    assert(si_control_connect_wireless(&m,100)==0);
    assert(snapshot(&m).manual_connect==1);
    puts("SI unsolicited connect guard: blocks post-DISCONNECTED auto-respawn, preserves idle manual tap PASS");
}
/* Wireless Android Auto: native app 1, off unless the policy allows it, one owner at a time. */
static void wireless_gal(void) {
    struct mock m; init(&m);
    struct si_request up=request(SI_UPSERT_PHONE), act=request(SI_ACTIVATE);
    strcpy(up.phone_key,"aa:11:22:33:44:55:66"); strcpy(act.phone_key,up.phone_key);

    /* The flag and the key say the same thing, or nothing is added. */
    assert(execute(&m,&up).result==SI_BAD_REQUEST && !m.adds);
    struct si_request carplay=request(SI_UPSERT_PHONE); carplay.flags=SI_FLAG_APP_GAL;
    assert(execute(&m,&carplay).result==SI_BAD_REQUEST && !m.adds);
    carplay=request(SI_UPSERT_PHONE);
    assert(execute(&m,&carplay).result==SI_OK && si_control_wireless_app(100)==0);

    up.request_id=++serial; up.flags=SI_FLAG_APP_GAL;
    struct si_reply r=execute(&m,&up);
    assert(r.result==SI_OK && si_control_wireless_app(r.device_id)==1 && si_control_wireless_app(7)==-1);

    /* Off by default, and with the flags an older daemon sends. */
    act.request_id=++serial; assert(execute(&m,&act).result==SI_DENIED && !m.starts);
    si_control_manual_connect(r.device_id);
    assert(snapshot(&m).manual_connect==0);
    struct si_request policy=request(SI_SET_POLICY);
    policy.flags=SI_POL_WIRELESS|SI_POL_USB|SI_POL_AUTO;
    assert(execute(&m,&policy).result==SI_OK);
    act.request_id=++serial; assert(execute(&m,&act).result==SI_DENIED);
    policy.request_id=++serial; policy.flags|=SI_POL_WIRELESS_AA;
    assert(execute(&m,&policy).result==SI_OK);
    si_control_init(0x1122334455667788ULL,&ops); /* the policy survives a restart of SI */
    struct si_request hello=request(SI_HELLO); hello.si_epoch=0; assert(execute(&m,&hello).result==SI_OK);
    up.request_id=++serial; r=execute(&m,&up); assert(r.result==SI_OK);

    act.request_id=++serial; r=execute(&m,&act);
    uint32_t session=0,link=0;
    assert(r.result==SI_OK && m.s.app==1 && m.s.device==r.device_id);
    assert(!si_control_child(0,&session,&link) && si_control_child(1,&session,&link) &&
           session==r.session_generation);
    si_control_child_started(session,1234); m.child_alive=1;
    struct si_media_target target; assert(!si_control_media_target(&target));

    /* No CarPlay phone starts by itself while it runs. */
    carplay.request_id=++serial; assert(execute(&m,&carplay).result==SI_OK);
    struct si_request other=request(SI_ACTIVATE);
    assert(execute(&m,&other).result==SI_BUSY && m.starts==1);

    /* The link is lost: SI stops gal, still reports the old id, and the phone is removed. */
    struct si_request drop=request(SI_REMOVE_PHONE);
    strcpy(drop.phone_key,up.phone_key); drop.session_generation=session;
    m.async_stop=1; unsigned removed=m.removes;
    assert(execute(&m,&drop).result==SI_OK && m.stops==1 && m.removes==removed);
    m.s.app=-1; m.s.state=0; m.child_alive=0;
    si_control_tick(&m);
    assert(m.removes==removed+1 && !si_control_prepare(r.device_id));

    /* It comes back, and a cable takes over. */
    m.async_stop=0; m.s.device=0;
    up.request_id=++serial; ++up.link_generation; assert(execute(&m,&up).result==SI_OK);
    act.request_id=++serial; ++act.link_generation;
    assert(execute(&m,&act).result==SI_OK && m.s.app==1);
    assert(si_control_before_connect(&m,7,1)==1);
    si_control_tick(&m);
    assert(m.s.device==7 && m.s.app==1 && !si_control_child(1,&session,&link));

    unlink("/tmp/test_si_policy_none.conf");
    puts("SI wireless Android Auto: flag/key, policy, start, exclusion, link loss, reconnect, cable PASS");
}
int main(void) {
    wireless_gal();
    child_state_lifetime();
    wired_release();
    manual_connect_wakeup();
    unsolicited_connect_blocked_after_disconnect();
    parser(); struct mock m; init(&m);
    struct si_request add=request(SI_UPSERT_PHONE); struct si_reply result; unsigned slot;
    assert(si_control_submit(&add,&slot,&result)==1);
    unsigned duplicate; assert(si_control_submit(&add,&duplicate,&result)==0 && result.result==SI_PENDING && duplicate==slot);
    si_control_execute(slot,&m); si_control_execute(slot,&m); si_control_result(slot,&result);
    assert(result.result==SI_OK && result.device_id==100 && m.adds==1);
    assert(!si_control_prepare(100)); /* discovery must not auto-start media */
    assert(execute(&m,&add).result==SI_OK && m.adds==1);
    struct si_request conflict=add; strcpy(conflict.name,"different");
    assert(execute(&m,&conflict).result==SI_BAD_REQUEST && m.adds==1);
    struct si_request rename=request(SI_UPSERT_PHONE); strcpy(rename.name,"Renamed");
    assert(execute(&m,&rename).device_id==100 && m.adds==2);
    struct si_request stale=request(SI_ACTIVATE); stale.si_epoch++;
    assert(execute(&m,&stale).result==SI_STALE && m.starts==0);
    stale=request(SI_ACTIVATE); stale.link_generation--;
    assert(execute(&m,&stale).result==SI_STALE && m.starts==0);
    m.s.app=0; m.s.device=1;
    struct si_request activate=request(SI_ACTIVATE);
    assert(execute(&m,&activate).result==SI_BUSY && !m.stops);
    m.s.app=-1; m.s.device=0; activate=request(SI_ACTIVATE);
    result=execute(&m,&activate); assert(result.result==SI_OK && result.session_generation==1 && m.starts==1);
    uint32_t session,link; assert(si_control_child(0,&session,&link) && session==1 && link==3);
    assert(si_envv_child_mode(1,1,si_control_child(0,&session,&link))==1);
    si_control_child_started(session,1234); m.child_alive=1;
    struct si_request wrong=request(SI_CANCEL); wrong.session_generation=99;
    assert(execute(&m,&wrong).result==SI_STALE && !m.stops);
    assert(si_control_before_connect(&m,1,0)==1 && m.stops==1);
    assert(si_envv_child_mode(1,1,si_control_child(0,&session,&link))==-1);
    assert(si_envv_child_mode(0,0,0)==0 && si_envv_child_mode(-1,1,1)==-1);
    si_control_tick(&m); assert(m.starts==1); /* live old PID blocks new child */
    m.child_alive=0; si_control_tick(&m); assert(m.starts==2 && m.s.device==1);
    assert(!si_control_child(0,&session,&link));
    m.s.app=-1; m.s.device=0; activate=request(SI_ACTIVATE);
    result=execute(&m,&activate); assert(result.result==SI_OK && result.session_generation==2);
    wrong=request(SI_CANCEL); wrong.session_generation=1;
    assert(execute(&m,&wrong).result==SI_STALE);
    struct si_request remove=request(SI_REMOVE_PHONE); remove.session_generation=2;
    result=execute(&m,&remove); assert(result.result==SI_OK && !result.present && m.removes==1);
    assert(!si_control_prepare(100));
    add=request(SI_UPSERT_PHONE); assert(execute(&m,&add).device_id==100);
    struct si_request old=add;
    for(unsigned i=0;i<40;++i) { struct si_request s=request(SI_SNAPSHOT); assert(execute(&m,&s).result==SI_OK); }
    assert(execute(&m,&old).result==SI_STALE); /* replay outside result cache */
    struct si_request hello=request(SI_HELLO); hello.daemon_epoch=8; hello.request_id=1; hello.si_epoch=0;
    assert(execute(&m,&hello).result==SI_OK);
    struct si_request previous=request(SI_UPSERT_PHONE); assert(execute(&m,&previous).result==SI_STALE);
    previous.operation=SI_HELLO; assert(execute(&m,&previous).result==SI_STALE);
    /* A new Bluetooth link cannot steal an already active IP session. */
    const int active_states[]={3,5};
    for(unsigned state_case=0;state_case<2;++state_case) {
    init(&m); add=request(SI_UPSERT_PHONE); assert(execute(&m,&add).result==SI_OK);
    activate=request(SI_ACTIVATE); result=execute(&m,&activate);
    assert(result.result==SI_OK); m.s.state=active_states[state_case];
    struct si_request other_link=request(SI_UPSERT_PHONE); ++other_link.link_generation;
    assert(execute(&m,&other_link).result==SI_BUSY && m.adds==1);
    struct si_request detached=request(SI_DETACH_PEER); detached.session_generation=result.session_generation;
    assert(execute(&m,&detached).result==SI_OK && !m.stops && !m.removes);
    si_control_tick(&m); assert(m.s.app==0 && !m.removes && !si_control_prepare(100));
    assert(si_envv_child_mode(1,1,si_control_child(0,&session,&link))==-1);
    m.s.app=-1; m.s.device=0; si_control_tick(&m);
    assert(m.removes==1); /* deferred presence removal after native media ends */
    }
    /* Work admitted before takeover is checked again on the controller. */
    init(&m); add=request(SI_UPSERT_PHONE);
    assert(si_control_submit(&add,&slot,&result)); unsigned queued=slot;
    hello=request(SI_HELLO); hello.daemon_epoch=9; hello.request_id=1; hello.si_epoch=0;
    assert(execute(&m,&hello).result==SI_OK);
    si_control_execute(queued,&m); si_control_result(queued,&result);
    assert(result.result==SI_STALE && !m.adds);
    init(&m);
    for(unsigned i=0;i<SI_CONTROL_REQUESTS;++i) { struct si_request r=request(SI_SNAPSHOT); assert(si_control_submit(&r,&slot,&result)==1); }
    struct si_request full=request(SI_SNAPSHOT); assert(!si_control_submit(&full,&slot,&result) && result.result==SI_BUSY);
    si_control_reject(0); /* one completed retained slot can be reused */
    full=request(SI_SNAPSHOT); assert(si_control_submit(&full,&slot,&result)==1);
    /* Worker media results are values; native cancellation stays on AO and
     * rejects a stale epoch/child or an already-preempting wired context. */
    init(&m);add=request(SI_UPSERT_PHONE);assert(execute(&m,&add).result==SI_OK);
    activate=request(SI_ACTIVATE);result=execute(&m,&activate);
    si_control_child_started(result.session_generation,1234);m.child_alive=1;si_control_tick(&m);
    struct si_media_target target;assert(si_control_media_target(&target));
    struct si_media_target bad_target=target;bad_target.child++;
    si_control_media_ended(&bad_target);si_control_tick(&m);assert(!m.stops);
    bad_target=target;bad_target.epoch++;
    si_control_media_ended(&bad_target);si_control_tick(&m);assert(!m.stops);
    si_control_media_ended(&target);si_control_tick(&m);assert(m.stops==1);
    si_control_media_ended(&target);si_control_tick(&m);assert(m.stops==1);
    assert(!si_control_media_target(&target));
    /* SI_CANCEL must block SI watchdog respawn (si_control_prepare/child == 0)
     * WITHOUT removing the phone from SI's deviceList (no transient detach
     * poison-pill in HMI TMDeviceControl Connecting state). */
    init(&m);
    add=request(SI_UPSERT_PHONE); assert(execute(&m,&add).result==SI_OK);
    activate=request(SI_ACTIVATE); result=execute(&m,&activate);
    assert(result.result==SI_OK && result.device_id==100 && si_control_prepare(100));
    si_control_child_started(result.session_generation,1234); m.child_alive=1;
    struct si_request cancel=request(SI_CANCEL); cancel.session_generation=result.session_generation;
    result=execute(&m,&cancel);
    assert(result.result==SI_OK && result.present==1 && m.stops==1 && m.removes==0);
    assert(!si_control_prepare(100) && !si_control_child(0,&session,&link));
    /* Concurrent connectDevice bounce from HMI during drain must NOT remove phone. */
    assert(si_control_connect_wireless(&m, 100)==0 && m.removes==0);
    struct si_request retry_act=request(SI_ACTIVATE);
    assert(execute(&m,&retry_act).result==SI_BUSY);
    /* Once cancelled child exits, phone stays present in SI deviceList and
     * immediately accepts fresh UPSERT + ACTIVATE on reconnect — even if stock
     * SI leaves a stale device ID in dp+1256 while app == -1. */
    m.s.app=-1; m.s.device=100; m.child_alive=0;
    si_control_tick(&m);
    assert(m.removes==0);
    assert(si_control_connect_wireless(&m, 100)==0 && m.removes==0);
    struct si_request re_add=request(SI_UPSERT_PHONE); re_add.link_generation=4;
    result=execute(&m,&re_add);
    assert(result.result==SI_OK && result.device_id==100 && result.present==1);
    struct si_request re_act=request(SI_ACTIVATE); re_act.link_generation=4;
    result=execute(&m,&re_act);
    assert(result.result==SI_OK && si_control_prepare(100) && m.removes==0);
    puts("SI wire/controller: PASS (native boundaries, stale/replay/full queue, UTF-8, 20000 mutations)");

    /* Stage 1 Policy & Priority Acceptance Tests:
     * 1. Two Wireless phones: First-Connected-Wins (2nd auto-activate returns SI_BUSY, never preempts).
     * 2. Manual Switch: SI_FLAG_MANUAL performs clean serial handover (stops A -> waits exit -> starts B).
     * 3. Last-Used cold-start preference: phone B (last_used) wins over A within 6s grace window;
     *    after grace expires, A connects automatically.
     * 4. USB Priority Rule: USB enabled -> preempts Wireless; USB disabled (charging cable) -> keeps Wireless!
     * 5. Refusal & Auto-Connect OFF: temp/perm refusal blocks auto-connect (SI_DENIED), manual clears it;
     *    permanent refusal & last_used persist atomically across SI restart! */
    {
        struct mock pm;
        const char *pol_path = "/tmp/test_si_policy_stage1.conf";
        const char *set_path = "/tmp/test_si_settings_stage1";
        unlink(pol_path); unlink(set_path);
        setenv("CARPLAY_SI_POLICY_PATH", pol_path, 1);
        setenv("CARPLAY_SI_SETTINGS_PATH", set_path, 1);
        memset(&pm, 0, sizeof(pm)); pm.s.app = -1; serial = 0; g_fake_ms = 20000;
        si_control_init(0x1122334455667788ULL, &ops);
        struct si_request h = request(SI_HELLO); h.si_epoch = 0;
        assert(execute(&pm, &h).result == SI_OK);

        /* Upsert phone A (id=100) and phone B (id=101) */
        struct si_request addA = request(SI_UPSERT_PHONE);
        strcpy(addA.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(addA.name, "PhoneA");
        assert(execute(&pm, &addA).device_id == 100);
        struct si_request addB = request(SI_UPSERT_PHONE);
        strcpy(addB.phone_key, "bt:bb:bb:bb:bb:bb:02"); strcpy(addB.name, "PhoneB");
        assert(execute(&pm, &addB).device_id == 101);

        /* Phone A connects first -> owns CarPlay */
        struct si_request actA = request(SI_ACTIVATE);
        strcpy(actA.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(actA.name, "PhoneA");
        struct si_reply rA = execute(&pm, &actA);
        assert(rA.result == SI_OK && pm.s.device == 100);
        si_control_child_started(rA.session_generation, 1234); pm.child_alive = 1;

        /* Phone B auto-activate -> MUST return SI_BUSY (First-Connected-Wins!) */
        struct si_request actB = request(SI_ACTIVATE);
        strcpy(actB.phone_key, "bt:bb:bb:bb:bb:bb:02"); strcpy(actB.name, "PhoneB");
        assert(execute(&pm, &actB).result == SI_BUSY && pm.s.device == 100 && pm.stops == 0);

        /* USB disabled via policy -> USB CarPlay connect is blocked (returns 1 = consumed)
         * and does NOT preempt active Wireless A! */
        struct si_request set_usb_off = request(SI_SET_POLICY);
        set_usb_off.flags = SI_POL_WIRELESS | SI_POL_AUTO; /* usb=0 */
        assert(execute(&pm, &set_usb_off).result == SI_OK);
        assert(si_control_before_connect(&pm, 1, 0) == 1 && pm.stops == 0 && pm.s.device == 100);
        /* Android Auto (app=1) is unaffected by usb_enabled=0 when idle; wired CarPlay (app=0) is still blocked when idle! */
        pm.s.app = -1; pm.s.device = 0; pm.child_alive = 0; si_control_tick(&pm);
        assert(si_control_before_connect(&pm, 1, 0) == 1 && pm.stops == 0);
        assert(si_control_before_connect(&pm, 1, 1) == 0);
        /* Re-activate Phone A for the manual switch test below */
        actA = request(SI_ACTIVATE);
        strcpy(actA.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(actA.name, "PhoneA");
        rA = execute(&pm, &actA);
        assert(rA.result == SI_OK && pm.s.device == 100);
        si_control_child_started(rA.session_generation, 1234); pm.child_alive = 1;

        /* Manual switch to Phone B -> clean serial handover! */
        struct si_request manB = request(SI_ACTIVATE);
        strcpy(manB.phone_key, "bt:bb:bb:bb:bb:bb:02"); strcpy(manB.name, "PhoneB");
        manB.flags = SI_FLAG_MANUAL;
        assert(execute(&pm, &manB).result == SI_OK && pm.stops == 1);
        /* While old child 1234 is still alive, B does not spawn yet */
        si_control_tick(&pm); assert(pm.s.device == 0);
        /* Once old child exits, tick activates B and persists last_used = PhoneB! */
        pm.child_alive = 0; si_control_tick(&pm);
        assert(pm.s.device == 101 && pm.s.app == 0);
        char lu[SI_PHONE_KEY_SIZE] = {0};
        si_control_policy_snapshot(NULL, NULL, NULL, lu, sizeof(lu));
        assert(strcmp(lu, "bt:bb:bb:bb:bb:bb:02") == 0);

        /* Re-enable USB -> allowed USB cable preempts active Wireless B (User A1)! */
        struct si_request set_usb_on = request(SI_SET_POLICY);
        set_usb_on.flags = SI_POL_WIRELESS | SI_POL_USB | SI_POL_AUTO;
        assert(execute(&pm, &set_usb_on).result == SI_OK);
        assert(si_control_before_connect(&pm, 1, 0) == 1 && pm.stops == 2);
        si_control_tick(&pm);
        assert(pm.s.device == 1); /* Wired phone 1 now owns CarPlay */

        /* Simulate cold boot / SI restart: policy file reloads last_used = PhoneB! */
        memset(&pm, 0, sizeof(pm)); pm.s.app = -1; serial = 0; g_fake_ms = 50000;
        si_control_init(0x2233445566778899ULL, &ops);
        h = request(SI_HELLO); h.si_epoch = 0; h.daemon_epoch = 8;
        assert(execute(&pm, &h).result == SI_OK);
        addA = request(SI_UPSERT_PHONE); addA.si_epoch = 0x2233445566778899ULL; addA.daemon_epoch = 8;
        strcpy(addA.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(addA.name, "PhoneA");
        assert(execute(&pm, &addA).result == SI_OK);
        /* Phone A tries auto-activate 1s after boot (< 6s grace) -> deferred (SI_BUSY) for last_used PhoneB! */
        g_fake_ms += 1000;
        actA = request(SI_ACTIVATE); actA.si_epoch = 0x2233445566778899ULL; actA.daemon_epoch = 8;
        strcpy(actA.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(actA.name, "PhoneA");
        assert(execute(&pm, &actA).result == SI_BUSY);
        /* After 6s grace expires (PhoneB not in car), PhoneA connects automatically! */
        g_fake_ms += SI_LAST_USED_GRACE_MS;
        actA = request(SI_ACTIVATE); actA.si_epoch = 0x2233445566778899ULL; actA.daemon_epoch = 8;
        strcpy(actA.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(actA.name, "PhoneA");
        assert(execute(&pm, &actA).result == SI_OK && pm.s.device == 100);

        /* Record permanent refusal for PhoneA -> blocks auto-activate, manual overrides it */
        pm.s.app = -1; pm.s.device = 0; si_control_tick(&pm);
        struct si_request refA = request(SI_RECORD_REFUSAL);
        refA.si_epoch = 0x2233445566778899ULL; refA.daemon_epoch = 8; refA.flags = SI_FLAG_PERM;
        strcpy(refA.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(refA.name, "PhoneA");
        assert(execute(&pm, &refA).result == SI_OK);
        actA = request(SI_ACTIVATE); actA.si_epoch = 0x2233445566778899ULL; actA.daemon_epoch = 8;
        strcpy(actA.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(actA.name, "PhoneA");
        assert(execute(&pm, &actA).result == SI_DENIED);
        /* Manual connect overrides refusal cleanly */
        actA = request(SI_ACTIVATE); actA.si_epoch = 0x2233445566778899ULL; actA.daemon_epoch = 8; actA.flags = SI_FLAG_MANUAL;
        strcpy(actA.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(actA.name, "PhoneA");
        assert(execute(&pm, &actA).result == SI_OK);

        /* Active Bluetooth HFP phone call protects against background wireless takeover */
        char hfp_path[96];
        snprintf(hfp_path, sizeof(hfp_path), "/tmp/test_si_hfp_%d", (int)getpid());
        unlink(hfp_path);
        setenv("CARPLAY_SI_HFP_PATH", hfp_path, 1);
        memset(&pm, 0, sizeof(pm)); pm.s.app = -1; serial = 0; g_fake_ms = 80000;
        si_control_init(0x33445566778899AAULL, &ops);
        h = request(SI_HELLO); h.si_epoch = 0; h.daemon_epoch = 9;
        assert(execute(&pm, &h).result == SI_OK);
        addA = request(SI_UPSERT_PHONE); addA.si_epoch = 0x33445566778899AAULL; addA.daemon_epoch = 9;
        strcpy(addA.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(addA.name, "PhoneA");
        assert(execute(&pm, &addA).result == SI_OK);
        /* HFP active call guard via SI_SET_POLICY (SI_POL_HFP_ACTIVE) */
        struct si_request hfp_on = request(SI_SET_POLICY);
        hfp_on.si_epoch = 0x33445566778899AAULL; hfp_on.daemon_epoch = 9;
        hfp_on.flags = SI_POL_WIRELESS | SI_POL_USB | SI_POL_AUTO | SI_POL_HFP_ACTIVE;
        assert(execute(&pm, &hfp_on).result == SI_OK);
        actA = request(SI_ACTIVATE); actA.si_epoch = 0x33445566778899AAULL; actA.daemon_epoch = 9;
        strcpy(actA.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(actA.name, "PhoneA");
        assert(execute(&pm, &actA).result == SI_BUSY); /* Deferred while HFP call active! */
        struct si_request hfp_off = request(SI_SET_POLICY);
        hfp_off.si_epoch = 0x33445566778899AAULL; hfp_off.daemon_epoch = 9;
        hfp_off.flags = SI_POL_WIRELESS | SI_POL_USB | SI_POL_AUTO;
        assert(execute(&pm, &hfp_off).result == SI_OK); /* Call ended -> auto-activate succeeds */
        g_fake_ms += SI_LAST_USED_GRACE_MS + 1000;
        actA = request(SI_ACTIVATE); actA.si_epoch = 0x33445566778899AAULL; actA.daemon_epoch = 9;
        strcpy(actA.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(actA.name, "PhoneA");
        assert(execute(&pm, &actA).result == SI_OK);

        /* Verify Phase 3 known= roster & persistent policy flags survive SI reload */
        {
            struct si_policy pol;
            si_policy_init(&pol);
            si_policy_load(&pol);
            /* Both PhoneA and PhoneB activated earlier, so both must be in known= roster */
            int foundA = 0, foundB = 0;
            for (unsigned i = 0; i < SI_POLICY_MAX_PHONES; ++i) {
                if (strcmp(pol.phones[i].key, "bt:aa:aa:aa:aa:aa:01") == 0 && pol.phones[i].known) foundA = 1;
                if (strcmp(pol.phones[i].key, "bt:bb:bb:bb:bb:bb:02") == 0 && pol.phones[i].known) foundB = 1;
            }
            assert(foundA && foundB);
            assert(pol.hfp_call_active == 0);
            /* Policy flags persist via SI_SET_POLICY while volatile HFP does not */
            si_policy_set_flags(&pol, SI_POL_WIRELESS | SI_POL_AUTO | SI_POL_HFP_ACTIVE);
            assert(pol.usb_enabled == 0 && pol.hfp_call_active == 1);
            struct si_policy pol2;
            si_policy_init(&pol2);
            si_policy_load(&pol2);
            assert(pol2.wireless_enabled == 1 && pol2.usb_enabled == 0 && pol2.auto_connect == 1);
            assert(pol2.hfp_call_active == 0);
            foundA = foundB = 0;
            for (unsigned i = 0; i < SI_POLICY_MAX_PHONES; ++i) {
                if (strcmp(pol2.phones[i].key, "bt:aa:aa:aa:aa:aa:01") == 0 && pol2.phones[i].known) foundA = 1;
                if (strcmp(pol2.phones[i].key, "bt:bb:bb:bb:bb:bb:02") == 0 && pol2.phones[i].known) foundB = 1;
            }
            assert(foundA && foundB);
            si_policy_set_flags(&pol2, SI_POL_WIRELESS | SI_POL_USB | SI_POL_AUTO);
        }

        /* Verify wired_active is true immediately during wired_pending handover
         * window (before wired dio_manager starts) and releases cleanly once exited */
        {
            struct si_request snap;
            /* PhoneA is currently active wireless (device 100); keep a live child PID */
            pm.s.app = 0; pm.s.device = 100; pm.child_alive = 1;
            si_control_child_started(1, 1234);
            snap = request(SI_SNAPSHOT); snap.si_epoch = 0x33445566778899AAULL; snap.daemon_epoch = 9;
            strcpy(snap.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(snap.name, "PhoneA");
            struct si_reply r0 = execute(&pm, &snap);
            assert(r0.result == SI_OK && r0.wired_active == 0);
            uint32_t rel_before = r0.wired_release;
            /* USB phone (device 7, <100 in mock) arrives and preempts wireless while child 1234 still draining */
            assert(si_control_before_connect(&pm, 7, 0) == 1);
            pm.s.app = -1; pm.s.device = 0; /* wireless cancelled, child still draining -> wired_pending still set */
            snap = request(SI_SNAPSHOT); snap.si_epoch = 0x33445566778899AAULL; snap.daemon_epoch = 9;
            strcpy(snap.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(snap.name, "PhoneA");
            struct si_reply r1 = execute(&pm, &snap);
            assert(r1.result == SI_OK && r1.wired_active == 1);
            assert(r1.wired_release == rel_before);
            /* Wireless child exits -> tick launches wired device 7 */
            pm.child_alive = 0;
            si_control_tick(&pm);
            assert(pm.s.app == 0 && pm.s.device == 7);
            pm.child_alive = 1;
            si_control_wired_child_started(1235);
            snap = request(SI_SNAPSHOT); snap.si_epoch = 0x33445566778899AAULL; snap.daemon_epoch = 9;
            strcpy(snap.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(snap.name, "PhoneA");
            struct si_reply r2 = execute(&pm, &snap);
            assert(r2.result == SI_OK && r2.wired_active == 1);
            /* USB unplugged -> wired app stops and child 1235 exits -> wired_release increments */
            pm.s.app = -1; pm.s.device = 0; pm.child_alive = 0;
            snap = request(SI_SNAPSHOT); snap.si_epoch = 0x33445566778899AAULL; snap.daemon_epoch = 9;
            strcpy(snap.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(snap.name, "PhoneA");
            struct si_reply r3 = execute(&pm, &snap);
            assert(r3.result == SI_OK && r3.wired_active == 0);
            assert(r3.wired_release == rel_before + 1);

            /* Aborted USB preemption: USB arrives & preempts wireless, then wired activate fails
             * -> wired_release MUST increment so displaced wireless session recovers immediately! */
            actA = request(SI_ACTIVATE); actA.si_epoch = 0x33445566778899AAULL; actA.daemon_epoch = 9;
            strcpy(actA.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(actA.name, "PhoneA");
            struct si_reply rA2 = execute(&pm, &actA);
            assert(rA2.result == SI_OK && pm.s.device == 100);
            si_control_child_started(rA2.session_generation, 1234); pm.child_alive = 1;
            assert(si_control_before_connect(&pm, 8, 0) == 1);
            pm.s.app = -1; pm.s.device = 0; pm.child_alive = 0;
            pm.fail_next_wired_start = 1;
            si_control_tick(&pm);
            assert(pm.s.app == -1 && pm.s.device == 0);
            snap = request(SI_SNAPSHOT); snap.si_epoch = 0x33445566778899AAULL; snap.daemon_epoch = 9;
            strcpy(snap.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(snap.name, "PhoneA");
            struct si_reply r4 = execute(&pm, &snap);
            assert(r4.result == SI_OK && r4.wired_active == 0);
            assert(r4.wired_release == rel_before + 2);

            /* Stuck wired child PID (>10s after app==-1) must time out and release cleanly! */
            pm.s.app = 0; pm.s.device = 9; pm.child_alive = 1;
            si_control_wired_child_started(1235);
            si_control_tick(&pm);
            pm.s.app = -1; pm.s.device = 0; /* app idle, but child 1235 hung alive! */
            si_control_tick(&pm);
            snap = request(SI_SNAPSHOT); snap.si_epoch = 0x33445566778899AAULL; snap.daemon_epoch = 9;
            strcpy(snap.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(snap.name, "PhoneA");
            struct si_reply r5 = execute(&pm, &snap);
            assert(r5.result == SI_OK && r5.wired_active == 1 && r5.wired_release == rel_before + 2);
            g_fake_ms += 10001;
            snap = request(SI_SNAPSHOT); snap.si_epoch = 0x33445566778899AAULL; snap.daemon_epoch = 9;
            strcpy(snap.phone_key, "bt:aa:aa:aa:aa:aa:01"); strcpy(snap.name, "PhoneA");
            struct si_reply r6 = execute(&pm, &snap);
            assert(r6.result == SI_OK && r6.wired_active == 0 && r6.wired_release == rel_before + 3);
        }

        /* SI_FORGET_PEER removes attached phone from DataProxy, clears known/last_used/denied
         * from policy file, and sets volatile trip suppression (auto-connect denied until reboot). */
        {
            struct si_request upF = request(SI_UPSERT_PHONE);
            upF.si_epoch = 0x33445566778899AAULL; upF.daemon_epoch = 9;
            strcpy(upF.phone_key, "bt:ff:ee:dd:cc:bb:09"); strcpy(upF.name, "ForgetPhone");
            struct si_reply urep = execute(&pm, &upF);
            assert(urep.result == SI_OK && urep.device_id != 0);
            struct si_request actF = request(SI_ACTIVATE);
            actF.si_epoch = 0x33445566778899AAULL; actF.daemon_epoch = 9; actF.flags = SI_FLAG_MANUAL;
            strcpy(actF.phone_key, "bt:ff:ee:dd:cc:bb:09"); strcpy(actF.name, "ForgetPhone");
            assert(execute(&pm, &actF).result == SI_OK);
            /* Make phone idle/inactive (still attached in DataProxy) */
            pm.s.app = -1; pm.s.device = 0; pm.child_alive = 0; si_control_tick(&pm);
            unsigned removes_before = pm.removes;
            struct si_request fgt = request(SI_FORGET_PEER);
            fgt.si_epoch = 0x33445566778899AAULL; fgt.daemon_epoch = 9; fgt.link_generation = 0;
            strcpy(fgt.phone_key, "bt:ff:ee:dd:cc:bb:09");
            struct si_reply frep = execute(&pm, &fgt);
            assert(frep.result == SI_OK && frep.device_id == 0);
            assert(pm.removes == removes_before + 1);
            /* Auto-activate is trip-suppressed immediately after forget */
            struct si_request upF2 = request(SI_UPSERT_PHONE);
            upF2.si_epoch = 0x33445566778899AAULL; upF2.daemon_epoch = 9; upF2.link_generation = 2;
            strcpy(upF2.phone_key, "bt:ff:ee:dd:cc:bb:09"); strcpy(upF2.name, "ForgetPhone");
            assert(execute(&pm, &upF2).result == SI_OK);
            actF = request(SI_ACTIVATE);
            actF.si_epoch = 0x33445566778899AAULL; actF.daemon_epoch = 9; actF.link_generation = 2;
            strcpy(actF.phone_key, "bt:ff:ee:dd:cc:bb:09"); strcpy(actF.name, "ForgetPhone");
            assert(execute(&pm, &actF).result == SI_DENIED);
            /* Persisted policy has neither known=, last_used=, nor denied= for ForgetPhone */
            struct si_policy polF;
            si_policy_init(&polF);
            si_policy_load(&polF);
            assert(strcmp(polF.last_used_key, "bt:ff:ee:dd:cc:bb:09") != 0);
            assert(!si_policy_is_refused(&polF, "bt:ff:ee:dd:cc:bb:09"));
            for (unsigned i = 0; i < SI_POLICY_MAX_PHONES; ++i) {
                assert(strcmp(polF.phones[i].key, "bt:ff:ee:dd:cc:bb:09") != 0);
            }
        }

        /* Specific native refusal codes (issue #193) propagate cleanly through
         * si_controller and SIR2 reply framing without leaving an active session. */
        {
            const int reasons[] = {
                SI_DENIED_CODING, SI_DENIED_FEC, SI_DENIED_METHOD, SI_DENIED_FEC_CODING
            };
            struct si_request upR = request(SI_UPSERT_PHONE);
            upR.si_epoch = 0x33445566778899AAULL; upR.daemon_epoch = 9; upR.link_generation = 1;
            strcpy(upR.phone_key, "bt:aa:bb:cc:00:00:19"); strcpy(upR.name, "DeniedPhone");
            assert(execute(&pm, &upR).result == SI_OK);
            for (unsigned i = 0; i < sizeof(reasons) / sizeof(reasons[0]); ++i) {
                unsigned char wire[SI_WIRE_SIZE];
                pm.fail_next_wireless_start = reasons[i];
                struct si_request actR = request(SI_ACTIVATE);
                actR.si_epoch = 0x33445566778899AAULL; actR.daemon_epoch = 9;
                actR.link_generation = 1; actR.flags = SI_FLAG_MANUAL;
                strcpy(actR.phone_key, "bt:aa:bb:cc:00:00:19"); strcpy(actR.name, "DeniedPhone");
                struct si_reply repR = execute(&pm, &actR);
                assert((int)repR.result == reasons[i]);
                assert(repR.app == -1 && repR.active_device == 0 && repR.child_pid == 0);
                assert(!si_control_prepare(repR.device_id));
                si_wire_reply(&repR, wire);
                assert(wire[32] == (unsigned char)reasons[i] &&
                       wire[33] == 0 && wire[34] == 0 && wire[35] == 0);
            }
            /* A subsequent activation succeeds once the native gate allows it. */
            struct si_request actOk = request(SI_ACTIVATE);
            actOk.si_epoch = 0x33445566778899AAULL; actOk.daemon_epoch = 9;
            actOk.link_generation = 1; actOk.flags = SI_FLAG_MANUAL;
            strcpy(actOk.phone_key, "bt:aa:bb:cc:00:00:19"); strcpy(actOk.name, "DeniedPhone");
            assert(execute(&pm, &actOk).result == SI_OK);
            pm.s.app = -1; pm.s.device = 0; pm.child_alive = 0; si_control_tick(&pm);
        }

        /* Native SI is idle again but the DIO child is still exiting. Forgetting the
         * phone now must not free the slot control.active points to: the dangling
         * owner blocked wired CarPlay and every later wireless session. */
        {
            struct mock dm;
            init(&dm);
            struct si_request upD = request(SI_UPSERT_PHONE);
            assert(execute(&dm, &upD).result == SI_OK);
            struct si_request actD = request(SI_ACTIVATE);
            actD.flags = SI_FLAG_MANUAL;
            struct si_reply repD = execute(&dm, &actD);
            assert(repD.result == SI_OK);
            si_control_child_started(repD.session_generation, 1234);
            dm.child_alive = 1;
            dm.s.app = -1; dm.s.device = 0;
            struct si_request fgtD = request(SI_FORGET_PEER);
            assert(execute(&dm, &fgtD).result == SI_OK);
            /* USB arrives while the forgotten phone's child drains. */
            assert(si_control_before_connect(&dm, 77, 0) == 1);
            unsigned starts_before = dm.starts;
            dm.child_alive = 0;
            si_control_tick(&dm);
            assert(dm.starts == starts_before + 1 && dm.s.device == 77 && dm.s.app == 0);
            /* Once USB ends, another phone can start a wireless session. */
            dm.s.app = -1; dm.s.device = 0;
            si_control_tick(&dm);
            struct si_request upN = request(SI_UPSERT_PHONE);
            strcpy(upN.phone_key, "bt:aa:bb:cc:dd:ee:88");
            assert(execute(&dm, &upN).result == SI_OK);
            struct si_request actN = request(SI_ACTIVATE);
            actN.flags = SI_FLAG_MANUAL;
            strcpy(actN.phone_key, "bt:aa:bb:cc:dd:ee:88");
            assert(execute(&dm, &actN).result == SI_OK);
        }

        /* An idle SI may keep reporting the last device id (app == -1). A removal
         * waiting for the session to end must still complete, otherwise the phone
         * stays "removing" and each later UPSERT is answered SI_BUSY. */
        {
            struct mock im;
            init(&im);
            struct si_request upI = request(SI_UPSERT_PHONE);
            struct si_reply repI = execute(&im, &upI);
            assert(repI.result == SI_OK);
            struct si_request actI = request(SI_ACTIVATE);
            actI.flags = SI_FLAG_MANUAL;
            struct si_reply runI = execute(&im, &actI);
            assert(runI.result == SI_OK);
            im.s.state = 3;                       /* native already disconnecting */
            struct si_request detI = request(SI_DETACH_PEER);
            detI.session_generation = runI.session_generation;
            assert(execute(&im, &detI).result == SI_OK);
            assert(im.removes == 0);
            im.s.app = -1; im.s.state = 0;        /* idle, device id still latched */
            assert(im.s.device == repI.device_id);
            si_control_tick(&im);
            assert(im.removes == 1);
            upI = request(SI_UPSERT_PHONE);
            assert(execute(&im, &upI).result == SI_OK);
        }

        /* Active phone forgotten while native SI is idle (latched device id) and DIO
         * child is still alive: remove() must wait until the child exits so a same-link
         * UPSERT cannot revive the phone or let another phone/USB collide with the live
         * child, and once the child exits the slot must be freed so forgetting all
         * SI_CONTROL_PHONES phones never exhausts the roster. */
        {
            struct mock fm;
            init(&fm);
            struct si_request upF = request(SI_UPSERT_PHONE);
            assert(execute(&fm, &upF).result == SI_OK);
            struct si_request actF = request(SI_ACTIVATE);
            actF.flags = SI_FLAG_MANUAL;
            struct si_reply runF = execute(&fm, &actF);
            assert(runF.result == SI_OK);
            si_control_child_started(runF.session_generation, 1234);
            fm.child_alive = 1;
            fm.s.app = -1; fm.s.state = 0; /* latched fm.s.device == runF.device_id */
            struct si_request fgtF = request(SI_FORGET_PEER);
            assert(execute(&fm, &fgtF).result == SI_OK);
            assert(fm.removes == 0);
            /* Same-link UPSERT must NOT revive the phone while its child is alive. */
            struct si_request upF2 = request(SI_UPSERT_PHONE);
            assert(execute(&fm, &upF2).result == SI_BUSY);
            /* A second phone cannot steal control.active or clear it on failed activate. */
            struct si_request upB = request(SI_UPSERT_PHONE);
            strcpy(upB.phone_key, "bt:aa:bb:cc:dd:ee:77");
            assert(execute(&fm, &upB).result == SI_OK);
            struct si_request actB = request(SI_ACTIVATE);
            strcpy(actB.phone_key, "bt:aa:bb:cc:dd:ee:77");
            assert(execute(&fm, &actB).result == SI_BUSY);
            assert(si_control_before_connect(&fm, 77, 0) == 1);
            /* Once child exits, remove() completes and slot is freed. */
            fm.child_alive = 0;
            si_control_tick(&fm);
            assert(fm.removes == 1);
            assert(fm.s.device == 77 && fm.s.app == 0);
            fm.s.app = -1; fm.s.device = 0;
            si_control_tick(&fm);
            /* Forgetting SI_CONTROL_PHONES distinct active phones must not exhaust slots. */
            for (unsigned i = 0; i < SI_CONTROL_PHONES; ++i) {
                struct si_request u = request(SI_UPSERT_PHONE);
                snprintf(u.phone_key, sizeof(u.phone_key), "bt:aa:bb:cc:00:11:%02u", i);
                assert(execute(&fm, &u).result == SI_OK);
                struct si_request a = request(SI_ACTIVATE);
                a.flags = SI_FLAG_MANUAL;
                strcpy(a.phone_key, u.phone_key);
                struct si_reply r = execute(&fm, &a);
                assert(r.result == SI_OK);
                si_control_child_started(r.session_generation, 1234);
                fm.child_alive = 1;
                fm.s.app = -1; fm.s.state = 0;
                struct si_request f = request(SI_FORGET_PEER);
                strcpy(f.phone_key, u.phone_key);
                assert(execute(&fm, &f).result == SI_OK);
                fm.child_alive = 0;
                si_control_tick(&fm);
            }
            struct si_request extra = request(SI_UPSERT_PHONE);
            strcpy(extra.phone_key, "bt:aa:bb:cc:00:11:99");
            assert(execute(&fm, &extra).result == SI_OK);
        }

        /* DETACH with latched device id while DIO child is still alive must wait for
         * child exit before removing and must keep ownership intact until then. */
        {
            struct mock lm;
            init(&lm);
            struct si_request upL = request(SI_UPSERT_PHONE);
            assert(execute(&lm, &upL).result == SI_OK);
            struct si_request actL = request(SI_ACTIVATE);
            actL.flags = SI_FLAG_MANUAL;
            struct si_reply runL = execute(&lm, &actL);
            assert(runL.result == SI_OK);
            si_control_child_started(runL.session_generation, 1234);
            lm.child_alive = 1;
            lm.s.state = 3;
            struct si_request detL = request(SI_DETACH_PEER);
            detL.session_generation = runL.session_generation;
            assert(execute(&lm, &detL).result == SI_OK);
            lm.s.app = -1; lm.s.state = 0; /* latched device id, child still alive */
            si_control_tick(&lm);
            assert(lm.removes == 0);
            struct si_request upL2 = request(SI_UPSERT_PHONE);
            assert(execute(&lm, &upL2).result == SI_BUSY);
            assert(si_control_before_connect(&lm, 77, 0) == 1);
            lm.child_alive = 0;
            si_control_tick(&lm);
            assert(lm.removes == 1);
            assert(lm.s.device == 77 && lm.s.app == 0);
        }

        unlink(pol_path); unlink(set_path); unlink(hfp_path);
        puts("SI Stage 1 Policy: PASS (first-connected-wins, manual handover, last_used grace, USB priority, refusals, HFP call guard, known= roster, bt_guard)");
    }
    return 0;
}
