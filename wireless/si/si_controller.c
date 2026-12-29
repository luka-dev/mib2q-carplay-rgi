#include "si_controller.h"
#include "si_policy.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct phone {
    char key[SI_PHONE_KEY_SIZE], name[SI_PHONE_NAME_SIZE];
    uint32_t id, app, daemon, link, session, child;
    uint32_t state_sequence;
    int present, removing, forgetting, cancelling, media_cancelled;
    uint64_t seen_ms;
};
struct transaction {
    int state; /* 0 free, 1 queued, 2 executing, 3 retained result */
    uint64_t serial;
    struct si_request request;
    struct si_reply reply;
};
static struct {
    uint64_t epoch, serial, first_seen_ms;
    uint32_t generation, active, activating_device, wired_pending, wired_app, handover_pending, daemon_epoch;
    /* Wired CarPlay ownership as observed on the controller thread. */
    uint32_t wired_device, wired_child, wired_release;
    uint32_t manual_connect;
    uint64_t manual_connect_until_ms;
    uint64_t last_wireless_end_ms;
    uint32_t last_wireless_device;
    uint32_t manual_switch_pending;
    uint64_t manual_switch_deadline_ms;
    int wired_draining;
    uint64_t wired_drain_since_ms;
    int had_session;
    struct si_native_ops ops;
    struct si_policy policy;
    struct phone phones[SI_CONTROL_PHONES];
    struct transaction requests[SI_CONTROL_REQUESTS];
    struct { uint32_t epoch, high; } daemons[8];
    struct si_native_status native;
    struct si_media_target ended;
    int media_pending;
} control;
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static uint64_t (*test_clock_fn)(void);
#define SI_CHILD_EVENT 8u
uint64_t si_control_epoch(void) { return control.epoch; }

void si_control_set_clock_for_test(uint64_t (*fn)(void)) {
    pthread_mutex_lock(&lock);
    test_clock_fn = fn;
    pthread_mutex_unlock(&lock);
}

static uint64_t now_ms(void) {
    if (test_clock_fn) return test_clock_fn();
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC,&t)) return 0;
    return (uint64_t)t.tv_sec*1000+(unsigned)t.tv_nsec/1000000;
}
static struct phone *phone_by_key(const char *key) {
    for (unsigned i=0;i<SI_CONTROL_PHONES;++i)
        if (control.phones[i].key[0] && !strcmp(control.phones[i].key,key)) return &control.phones[i];
    return NULL;
}
static struct phone *phone_by_id(uint32_t id) {
    if (id) for (unsigned i=0;i<SI_CONTROL_PHONES;++i)
        if (control.phones[i].id==id) return &control.phones[i];
    return NULL;
}
static int phone_live(const struct phone *p) {
    return p && p->present && !p->removing;
}
static int gal_key(const char *key) {
    return strncmp(key,SI_GAL_KEY_PREFIX,sizeof(SI_GAL_KEY_PREFIX)-1)==0;
}
static int app_enabled(const struct phone *p) {
    return p->app==1 ? control.policy.wireless_aa_enabled : control.policy.wireless_enabled;
}
static void fill(struct si_reply *r, struct phone *p) {
    r->si_epoch=control.epoch; r->app=control.native.app;
    r->app_state=control.native.state; r->active_device=control.native.device;
    r->wired_release=control.wired_release;
    r->manual_connect=control.manual_connect;
    r->wired_active=(control.wired_pending!=0) || (control.wired_device!=0) ||
        (control.native.app!=-1 && !phone_by_id(control.native.device));
    if (p) {
        r->device_id=p->id; r->session_generation=p->session;
        r->child_pid=p->child; r->present=(uint32_t)p->present;
    } else {
        r->device_id=0; r->session_generation=0;
        r->child_pid=0; r->present=0;
    }
}
void si_control_init(uint64_t epoch, const struct si_native_ops *ops) {
    pthread_mutex_lock(&lock);
    memset(&control,0,sizeof(control)); control.epoch=epoch;
    control.ops=*ops; control.native.app=-1;
    si_policy_init(&control.policy);
    si_policy_load(&control.policy);
    pthread_mutex_unlock(&lock);
}
void si_control_policy_snapshot(int *wireless, int *usb, int *auto_conn, char *last_used, size_t last_cap) {
    pthread_mutex_lock(&lock);
    if (wireless)  *wireless  = control.policy.wireless_enabled;
    if (usb)       *usb       = control.policy.usb_enabled;
    if (auto_conn) *auto_conn = control.policy.auto_connect;
    if (last_used && last_cap) snprintf(last_used, last_cap, "%s", control.policy.last_used_key);
    pthread_mutex_unlock(&lock);
}

int si_control_submit(const struct si_request *r, unsigned *slot, struct si_reply *reply) {
    pthread_mutex_lock(&lock);
    memset(reply,0,sizeof(*reply)); reply->operation=r->operation; reply->request_id=r->request_id;
    fill(reply,phone_by_key(r->phone_key));
    if (r->operation<SI_HELLO || r->operation>SI_FORGET_PEER) {
        reply->result=SI_BAD_REQUEST; pthread_mutex_unlock(&lock); return 0;
    }
    if (r->operation!=SI_HELLO && (r->si_epoch!=control.epoch || r->daemon_epoch!=control.daemon_epoch)) {
        reply->result=SI_STALE; pthread_mutex_unlock(&lock); return 0;
    }
    for (unsigned i=0;i<SI_CONTROL_REQUESTS;++i) {
        struct transaction *t=&control.requests[i];
        if (t->state && t->request.operation!=SI_CHILD_EVENT && t->request.daemon_epoch==r->daemon_epoch &&
            t->request.request_id==r->request_id) {
            if (memcmp(&t->request,r,sizeof(*r))) reply->result=SI_BAD_REQUEST;
            else { *reply=t->reply; if (t->state!=3) reply->result=SI_PENDING; }
            *slot=i; pthread_mutex_unlock(&lock); return 0;
        }
    }
    unsigned daemon=8;
    for (unsigned i=0;i<8;++i) if (control.daemons[i].epoch==r->daemon_epoch) { daemon=i; break; }
    if (r->operation==SI_HELLO && daemon!=8 && control.daemon_epoch && r->daemon_epoch!=control.daemon_epoch) {
        reply->result=SI_STALE; pthread_mutex_unlock(&lock); return 0;
    }
    if (daemon==8) for (unsigned i=0;i<8;++i) if (!control.daemons[i].epoch) { daemon=i; break; }
    if (daemon==8 && r->operation==SI_HELLO) {
        /* Evict the oldest inactive daemon epoch so >8 daemon restarts never wedge SI_BUSY. */
        uint32_t oldest_epoch=UINT32_MAX;
        for (unsigned i=0;i<8;++i) {
            if (control.daemons[i].epoch!=control.daemon_epoch && control.daemons[i].epoch<oldest_epoch) {
                oldest_epoch=control.daemons[i].epoch;
                daemon=i;
            }
        }
        if (daemon!=8) {
            control.daemons[daemon].epoch=0;
            control.daemons[daemon].high=0;
        }
    }
    if (daemon==8 || (control.daemons[daemon].epoch && r->request_id<=control.daemons[daemon].high)) {
        reply->result=daemon==8?SI_BUSY:SI_STALE; pthread_mutex_unlock(&lock); return 0;
    }
    unsigned chosen=SI_CONTROL_REQUESTS; uint64_t oldest=UINT64_MAX;
    for (unsigned i=0;i<SI_CONTROL_REQUESTS;++i) {
        struct transaction *t=&control.requests[i];
        if (!t->state) { chosen=i; break; }
        if (t->state==3 && t->serial<oldest) { oldest=t->serial; chosen=i; }
    }
    if (chosen==SI_CONTROL_REQUESTS) { reply->result=SI_BUSY; pthread_mutex_unlock(&lock); return 0; }
    struct transaction *t=&control.requests[chosen];
    memset(t,0,sizeof(*t)); t->request=*r; t->reply=*reply;
    t->reply.result=SI_PENDING; t->serial=++control.serial; t->state=1;
    control.daemons[daemon].epoch=r->daemon_epoch; control.daemons[daemon].high=r->request_id;
    *slot=chosen; *reply=t->reply;
    pthread_mutex_unlock(&lock); return 1;
}
void si_control_reject(unsigned slot) {
    pthread_mutex_lock(&lock);
    if (slot<SI_CONTROL_REQUESTS && control.requests[slot].state==1) {
        control.requests[slot].state=3;
        control.requests[slot].reply.result=SI_UNAVAILABLE;
    }
    pthread_mutex_unlock(&lock);
}
void si_control_result(unsigned slot, struct si_reply *r) {
    pthread_mutex_lock(&lock);
    if (slot<SI_CONTROL_REQUESTS) *r=control.requests[slot].reply;
    else { memset(r,0,sizeof(*r)); r->result=SI_BAD_REQUEST; }
    pthread_mutex_unlock(&lock);
}

int si_control_submit_child_state(const struct si_child_state *s,unsigned *slot,struct si_reply *r) {
    pthread_mutex_lock(&lock);
    memset(r,0,sizeof(*r));r->operation=SI_CHILD_EVENT;r->request_id=s->sequence;
    struct phone *p=phone_by_id(control.active);fill(r,p);r->result=SI_STALE;
    if(!p||s->epoch!=control.epoch||s->child!=p->child||s->session!=p->session||
       s->link!=p->link||s->kind>SI_ASI_RESTART||!s->sequence||!control.ops.child_state)goto rejected;
    for(unsigned i=0;i<SI_CONTROL_REQUESTS;++i) {
        struct transaction *t=&control.requests[i];
        if(t->state&&t->request.operation==SI_CHILD_EVENT&&t->request.child_pid==s->child&&
           t->request.session_generation==s->session&&t->request.si_epoch==s->epoch&&
           t->request.state_sequence==s->sequence) {
            if(t->request.native_state!=s->state||t->request.link_generation!=s->link||
               t->request.event_kind!=s->kind||t->request.event_cookie!=s->cookie)r->result=SI_BAD_REQUEST;
            else {*r=t->reply;if(t->state!=3)r->result=SI_PENDING;}
            *slot=i;goto rejected;
        }
    }
    if(s->sequence<=p->state_sequence)goto rejected;
    unsigned chosen=SI_CONTROL_REQUESTS;uint64_t oldest=UINT64_MAX;
    for(unsigned i=0;i<SI_CONTROL_REQUESTS;++i) {
        struct transaction *t=&control.requests[i];
        if(!t->state){chosen=i;break;}
        if(t->state==3&&t->serial<oldest){oldest=t->serial;chosen=i;}
    }
    if(chosen==SI_CONTROL_REQUESTS){r->result=SI_BUSY;goto rejected;}
    struct transaction *t=&control.requests[chosen];memset(t,0,sizeof(*t));
    t->request.operation=SI_CHILD_EVENT;t->request.si_epoch=s->epoch;
    t->request.daemon_epoch=p->daemon;t->request.link_generation=s->link;
    t->request.session_generation=s->session;t->request.child_pid=s->child;
    t->request.native_state=s->state;t->request.state_sequence=s->sequence;
    t->request.event_kind=s->kind;t->request.event_cookie=s->cookie;
    memcpy(t->request.phone_key,p->key,sizeof(p->key));
    t->reply=*r;t->reply.result=SI_PENDING;t->serial=++control.serial;t->state=1;
    *slot=chosen;*r=t->reply;pthread_mutex_unlock(&lock);return 1;
rejected:
    pthread_mutex_unlock(&lock);return 0;
}

/* Only the controller thread calls execute/tick and native operations. Never
 * hold the bookkeeping mutex across a native call: prepare and spawn reenter. */
int si_control_media_target(struct si_media_target *out) {
    pthread_mutex_lock(&lock);
    struct phone *p=phone_by_id(control.active);
    int valid=p && p->child>1 && !p->media_cancelled && control.native.app==0 && control.native.device==p->id;
    if(valid){out->epoch=control.epoch;out->device=p->id;out->session=p->session;out->link=p->link;out->child=p->child;}
    pthread_mutex_unlock(&lock);return valid;
}
void si_control_media_ended(const struct si_media_target *target) {
    pthread_mutex_lock(&lock);control.ended=*target;control.media_pending=1;pthread_mutex_unlock(&lock);
}
void si_control_tick(void *ctx) {
    struct si_native_status state;
    if (!control.ops.snapshot(ctx,&state)) return;
    pthread_mutex_lock(&lock);
    control.native=state;
    struct phone *active=phone_by_id(control.active);
    uint32_t pid=active?active->child:0;
    /* Wired CarPlay owns SI while app 0 runs for a device that is no
     * wireless phone. Once that stops being true the session is draining. */
    if (state.app==0 && state.device && !phone_by_id(state.device)) {
        control.wired_device=state.device; control.wired_draining=0; control.wired_drain_since_ms=0;
    } else if (control.wired_device) {
        if (!control.wired_draining) control.wired_drain_since_ms=now_ms();
        control.wired_draining=1;
    }
    int wired_draining=control.wired_draining;
    uint32_t wired_pid=wired_draining?control.wired_child:0;
    pthread_mutex_unlock(&lock);
    int alive=pid && control.ops.alive(ctx,pid);
    int wired_alive=wired_pid && control.ops.alive(ctx,wired_pid);
    uint64_t t_now=now_ms();
    pthread_mutex_lock(&lock);
    uint32_t deferred_manual_id = 0;
    if (control.manual_switch_pending) {
        int switch_expired = control.manual_switch_deadline_ms && t_now >= control.manual_switch_deadline_ms;
        if (!control.policy.wireless_enabled || switch_expired ||
            !phone_live(phone_by_id(control.manual_switch_pending))) {
            control.manual_switch_pending = 0;
            control.manual_switch_deadline_ms = 0;
        }
    }
    if (active && state.app==-1 && !alive) {
        control.last_wireless_device = active->id;
        active->child=0; active->cancelling=0; control.active=0;
        control.last_wireless_end_ms=t_now;
        if (control.manual_switch_pending) {
            if (phone_live(phone_by_id(control.manual_switch_pending))) {
                deferred_manual_id = control.manual_switch_pending;
            }
            control.manual_switch_pending = 0;
            control.manual_switch_deadline_ms = 0;
        }
    }
    for (unsigned i=0;i<SI_CONTROL_PHONES;++i) {
        struct phone *p=&control.phones[i];
        if (p->cancelling && p->id!=control.active && (state.app==-1 || p->id!=state.device)) {
            p->cancelling=0;
        }
    }
    /* Bound a hung wired DIO child so it cannot permanently block wireless admission. */
    int wired_drain_timed_out = wired_draining && control.wired_draining && state.app==-1
        && control.wired_drain_since_ms && t_now>=control.wired_drain_since_ms
        && (t_now - control.wired_drain_since_ms) >= 10000ULL;
    if (wired_draining && control.wired_draining && (!wired_alive || wired_drain_timed_out) && state.app==-1) {
        /* Published once per wired session, and only once both the native SI
         * context is idle (app == -1) and its DIO child is gone (or timed out)
         * AND no replacement USB device is already queued in wired_pending. */
        control.wired_device=0; control.wired_child=0; control.wired_draining=0;
        control.wired_drain_since_ms=0;
        if (!control.wired_pending) {
            control.wired_release=(control.wired_release+1u)&SI_WIRED_RELEASE_MASK;
        }
    }
    uint32_t media_cancel=0;
    if(control.media_pending) {
        struct si_media_target t=control.ended;control.media_pending=0;
        if(active && !active->media_cancelled && t.epoch==control.epoch && t.device==control.active &&
           t.session==active->session && t.link==active->link && t.child==active->child &&
           state.app==0 && state.device==active->id) {
            active->media_cancelled=1;active->cancelling=1;media_cancel=active->id;
        }
    }
    uint32_t wired=0, app=0, handover=0, handover_app=0;
    if (!control.active && state.app==-1 && !control.wired_draining) {
        if (control.wired_pending) {
            wired=control.wired_pending; app=control.wired_app; control.wired_pending=0;
            control.wired_device=wired; control.wired_draining=0; control.wired_drain_since_ms=0;
            control.handover_pending=0; control.manual_switch_pending=0; control.manual_switch_deadline_ms=0;
        } else if (control.handover_pending) {
            struct phone *hp=phone_by_id(control.handover_pending);
            control.handover_pending=0;
            control.manual_switch_pending=0;
            control.manual_switch_deadline_ms=0;
            if (hp && hp->present && !hp->removing && app_enabled(hp) &&
                control.generation<UINT32_MAX) {
                hp->session=++control.generation;
                hp->media_cancelled=0;
                hp->cancelling=0;
                hp->seen_ms=now_ms();
                control.active=hp->id;
                control.had_session=1;
                si_policy_set_last_used(&control.policy,hp->key);
                handover=hp->id; handover_app=hp->app;
            }
        }
    }
    pthread_mutex_unlock(&lock);
    if (deferred_manual_id && !wired && !handover) si_control_manual_connect(deferred_manual_id);
    for (unsigned i=0;i<SI_CONTROL_PHONES;++i) {
        struct phone *p=&control.phones[i];
        pthread_mutex_lock(&lock);
        /* An idle SI can still report the last device id, but never remove or
         * free a slot while its DIO child still owns control.active. */
        uint32_t id=p->removing && p->id!=control.active && (state.app==-1 || p->id!=state.device)?p->id:0;
        int need_remove=id && p->present;
        int clear_only=id && !p->present;
        pthread_mutex_unlock(&lock);
        if (clear_only || (need_remove && control.ops.remove(ctx,id)==SI_OK)) {
            pthread_mutex_lock(&lock);
            if (p->forgetting) {
                memset(p,0,sizeof(*p));
            } else {
                p->present=0; p->removing=0; p->cancelling=0;
            }
            pthread_mutex_unlock(&lock);
        }
    }
    if(media_cancel)(void)control.ops.cancel(ctx,media_cancel);
    if (wired) {
        if (control.ops.activate(ctx,wired,app)!=SI_OK) {
            /* Aborted USB preemption (cable pulled during wireless drain or native
             * activate failed): clear wired_device & publish wired_release so wireless recovers! */
            pthread_mutex_lock(&lock);
            if (control.wired_device==wired) control.wired_device=0;
            control.wired_draining=0; control.wired_drain_since_ms=0;
            control.wired_release=(control.wired_release+1u)&SI_WIRED_RELEASE_MASK;
            pthread_mutex_unlock(&lock);
        }
    } else if (handover) {
        pthread_mutex_lock(&lock); control.activating_device=handover; pthread_mutex_unlock(&lock);
        int hrc = control.ops.activate(ctx,handover,handover_app);
        pthread_mutex_lock(&lock); control.activating_device=0; pthread_mutex_unlock(&lock);
        if (hrc!=SI_OK) {
            pthread_mutex_lock(&lock);
            if (control.active==handover) control.active=0;
            pthread_mutex_unlock(&lock);
        }
    }
}

void si_control_execute(unsigned slot, void *ctx) {
    if (slot>=SI_CONTROL_REQUESTS) return;
    pthread_mutex_lock(&lock);
    struct transaction *t=&control.requests[slot];
    if (t->state!=1) { pthread_mutex_unlock(&lock); return; }
    t->state=2; struct si_request r=t->request;
    pthread_mutex_unlock(&lock);
    si_control_tick(ctx);
    pthread_mutex_lock(&lock);
    struct phone *p=phone_by_key(r.phone_key);
    unsigned result=SI_OK;
    if(r.operation==SI_CHILD_EVENT) {
        int valid=p&&control.active==p->id&&r.si_epoch==control.epoch&&
            p->session==r.session_generation&&p->link==r.link_generation&&
            p->child==r.child_pid&&control.native.app==0&&control.native.device==p->id&&
            r.state_sequence>p->state_sequence&&control.ops.child_state;
        if(valid) {
            p->state_sequence=r.state_sequence;
            if (r.event_kind==SI_ASI_STATE && (r.native_state==3 || r.native_state==5)) {
                control.had_session=1;
                si_policy_set_last_used(&control.policy,p->key);
            }
        }
        pthread_mutex_unlock(&lock);
        result=valid?(unsigned)control.ops.child_state(ctx,r.event_kind,r.native_state,r.event_cookie):SI_STALE;
        pthread_mutex_lock(&lock);t->state=3;t->reply.result=result;fill(&t->reply,p);
        pthread_mutex_unlock(&lock);return;
    }
    if (r.operation!=SI_HELLO && (r.si_epoch!=control.epoch || r.daemon_epoch!=control.daemon_epoch)) result=SI_STALE;
    else if (r.operation==SI_HELLO) control.daemon_epoch=r.daemon_epoch;
    else if (r.operation==SI_SET_POLICY) {
        si_policy_set_flags(&control.policy, r.flags);
    } else if (r.operation==SI_RECORD_REFUSAL) {
        si_policy_record_refusal(&control.policy, r.phone_key, (r.flags & SI_FLAG_PERM) != 0);
    } else if (r.operation==SI_CLEAR_REFUSAL) {
        si_policy_clear_refusal(&control.policy, r.phone_key);
    } else if (r.operation==SI_FORGET_PEER) {
        si_policy_forget_peer(&control.policy, r.phone_key);
    } else if (r.operation==SI_UPSERT_PHONE && ((r.flags&SI_FLAG_APP_GAL)!=0)!=gal_key(r.phone_key)) {
        result=SI_BAD_REQUEST;
    } else if (r.operation==SI_UPSERT_PHONE) {
        if (!p) for (unsigned i=0;i<SI_CONTROL_PHONES;++i) {
            if (!control.phones[i].key[0]) { p=&control.phones[i]; break; }
        }
        if (!p) result=SI_BUSY;
        else if (p->removing || (control.active==p->id && p->cancelling) ||
                 (control.active==p->id && p->daemon &&
                 (p->daemon!=r.daemon_epoch || p->link!=r.link_generation) &&
                 (r.session_generation!=p->session || r.link_generation!=p->link))) result=SI_BUSY;
        else if (p->daemon==r.daemon_epoch && p->link>r.link_generation) result=SI_STALE;
    } else if (r.operation!=SI_HELLO && r.operation!=SI_SNAPSHOT && !p) result=SI_NOT_FOUND;
    else if (p && r.operation!=SI_HELLO && r.operation!=SI_SNAPSHOT &&
             (p->daemon!=r.daemon_epoch || p->link!=r.link_generation)) result=SI_STALE;
    if (result==SI_OK && p && r.operation!=SI_UPSERT_PHONE) p->seen_ms=now_ms();
    uint32_t id=p?p->id:0;
    uint32_t handover_cancel=0;
    int handover_deferred=0;
    uint64_t activate_now=now_ms();
    int manual_window = control.manual_connect_until_ms &&
        activate_now <= control.manual_connect_until_ms;
    int manual = ((r.flags & SI_FLAG_MANUAL) != 0) || manual_window;
    if (result==SI_OK && r.operation==SI_ACTIVATE) {
        if (!p->present || p->removing || control.wired_pending || control.wired_draining) result=SI_UNAVAILABLE;
        else if (p->cancelling) result=SI_BUSY;
        else if (!app_enabled(p)) result=SI_DENIED;
        else if (!manual && !control.policy.auto_connect) result=SI_DENIED;
        else if (!manual && si_policy_is_refused(&control.policy, p->key)) result=SI_DENIED;
        else if (!manual && control.policy.hfp_call_active) result=SI_BUSY;
        else if (r.session_generation && (control.active!=id || r.session_generation!=p->session)) result=SI_STALE;
        else if ((control.native.app!=-1 && control.native.device!=id) ||
                 (control.active && control.active!=id)) {
            /* Strict Single-Owner Rule:
             * - Auto-connect NEVER preempts an already active phone (First-Connected-Wins!).
             * - Manual switch between two Wireless phones runs clean serial handover. */
            if (manual && control.active && control.active!=id && phone_by_id(control.active)) {
                si_policy_clear_refusal(&control.policy, p->key);
                control.manual_connect_until_ms = 0;
                control.manual_switch_pending = 0;
                control.manual_switch_deadline_ms = 0;
                control.handover_pending = id;
                handover_deferred = 1;
                if (control.native.app!=-1 && control.native.device==control.active)
                    handover_cancel = control.active;
                { struct phone *old_p = phone_by_id(control.active); if (old_p) old_p->cancelling = 1; }
            } else {
                result=SI_BUSY;
            }
        } else if (!manual && si_policy_should_defer_for_last_used(&control.policy, p->key,
                                                                   control.first_seen_ms, activate_now,
                                                                   control.had_session)) {
            /* Cold-start preference: let last_used phone connect first during grace window. */
            result=SI_BUSY;
        } else if (control.active==id && p->session) {
            if (r.session_generation && r.session_generation!=p->session) result=SI_STALE;
            else if (!(control.native.app!=-1 && control.native.device==id) && p->child) result=SI_BUSY;
        } else if (r.session_generation) result=SI_STALE;
        else if (control.generation==UINT32_MAX) result=SI_UNAVAILABLE;
        else {
            if (manual) {
                si_policy_clear_refusal(&control.policy, p->key);
                control.manual_connect_until_ms = 0;
            }
            control.manual_switch_pending = 0;
            control.manual_switch_deadline_ms = 0;
            p->session=++control.generation; p->media_cancelled=0; p->cancelling=0; control.active=id;
        }
    }
    if (result==SI_OK && p && (r.operation==SI_CANCEL || r.operation==SI_REMOVE_PHONE || r.operation==SI_DETACH_PEER) &&
        r.session_generation!=p->session) result=SI_STALE;
    int already=control.native.app!=-1 && control.native.device==id;
    int owner=id && control.active==id;
    pthread_mutex_unlock(&lock);
    if (result==SI_OK) {
        switch (r.operation) {
        case SI_UPSERT_PHONE:
            result=control.ops.upsert(ctx,&id,r.phone_key,r.name);
            if (result==SI_OK) {
                uint64_t tnow=now_ms();
                pthread_mutex_lock(&lock);
                memcpy(p->key,r.phone_key,sizeof(p->key)); memcpy(p->name,r.name,sizeof(p->name));
                p->id=id; p->app=gal_key(r.phone_key); p->present=1; p->daemon=r.daemon_epoch; p->link=r.link_generation; p->seen_ms=tnow;
                if (!control.first_seen_ms) control.first_seen_ms=tnow;
                pthread_mutex_unlock(&lock);
            }
            break;
        case SI_ACTIVATE:
            if (handover_deferred) {
                /* Serial handover: stop old wireless phone; tick() launches new phone once old exits. */
                if (handover_cancel) (void)control.ops.cancel(ctx, handover_cancel);
            } else {
                if (!already) {
                    pthread_mutex_lock(&lock); uint32_t phone_app=p->app; control.activating_device=id; pthread_mutex_unlock(&lock);
                    result=control.ops.activate(ctx,id,phone_app);
                    pthread_mutex_lock(&lock); control.activating_device=0; pthread_mutex_unlock(&lock);
                }
                if (result==SI_OK) {
                    pthread_mutex_lock(&lock);
                    control.had_session=1;
                    si_policy_set_last_used(&control.policy,p->key);
                    pthread_mutex_unlock(&lock);
                } else {
                    pthread_mutex_lock(&lock);
                    if (control.active==id) control.active=0;
                    pthread_mutex_unlock(&lock);
                }
            }
            break;
        case SI_CANCEL:
            pthread_mutex_lock(&lock);
            if (already || control.active==id) p->cancelling=1;
            if (control.handover_pending==id) control.handover_pending=0;
            if (control.manual_switch_pending==id) {
                control.manual_switch_pending=0;
                control.manual_switch_deadline_ms=0;
            }
            pthread_mutex_unlock(&lock);
            if (already) result=control.ops.cancel(ctx,id);
            break;
        case SI_REMOVE_PHONE:
        case SI_DETACH_PEER:
            if (r.operation==SI_DETACH_PEER && already &&
                (control.native.state==3 || control.native.state==5)) {
                pthread_mutex_lock(&lock); p->removing=2; pthread_mutex_unlock(&lock);
                break;
            }
            if (already || owner) {
                pthread_mutex_lock(&lock); p->removing=1; pthread_mutex_unlock(&lock);
                if (already) result=control.ops.cancel(ctx,id);
            } else {
                result=control.ops.remove(ctx,id);
                if (result==SI_OK) { pthread_mutex_lock(&lock); p->present=0; p->cancelling=0; pthread_mutex_unlock(&lock); }
            }
            break;
        case SI_FORGET_PEER:
            if (!p) break;
            if (already || owner) {
                /* control.active still names this slot until the DIO child exits, even
                 * when native SI is idle. Clearing the slot here would leave a dangling
                 * owner that no tick can release; let tick() finish the removal and free
                 * the slot once the child has exited. */
                pthread_mutex_lock(&lock);
                p->removing=1;
                p->forgetting=1;
                if (control.handover_pending==id) control.handover_pending=0;
                if (control.manual_switch_pending==id) {
                    control.manual_switch_pending=0;
                    control.manual_switch_deadline_ms=0;
                }
                pthread_mutex_unlock(&lock);
                if (already) result=control.ops.cancel(ctx,id);
            } else {
                if (p->present) result=control.ops.remove(ctx,id);
                if (result==SI_OK) {
                    pthread_mutex_lock(&lock);
                    if (control.handover_pending==id) control.handover_pending=0;
                    if (control.manual_switch_pending==id) {
                        control.manual_switch_pending=0;
                        control.manual_switch_deadline_ms=0;
                    }
                    memset(p,0,sizeof(*p)); p=NULL;
                    pthread_mutex_unlock(&lock);
                }
            }
            break;
        default: break;
        }
    }
    si_control_tick(ctx);
    pthread_mutex_lock(&lock);
    t->reply.result=result; fill(&t->reply,p); t->state=3;
    pthread_mutex_unlock(&lock);
}
int si_control_wireless(uint32_t id) {
    pthread_mutex_lock(&lock); struct phone *p=phone_by_id(id);
    int yes=p!=NULL; pthread_mutex_unlock(&lock); return yes;
}
int si_control_wireless_app(uint32_t id) {
    pthread_mutex_lock(&lock); struct phone *p=phone_by_id(id);
    int app=p?(int)p->app:-1; pthread_mutex_unlock(&lock); return app;
}
int si_control_prepare(uint32_t id) {
    pthread_mutex_lock(&lock); struct phone *p=phone_by_id(id);
    int yes=p && p->present && !p->removing && !p->cancelling && !control.wired_pending &&
        now_ms()-p->seen_ms<30000 && control.active==id && p->session;
    pthread_mutex_unlock(&lock); return yes;
}
static void write_manual_peer_file(uint32_t seq, const char *key) {
    const char *path = getenv("CARPLAY_SI_MANUAL_PEER_PATH");
    if (!path || !path[0]) path = "/tmp/carplay_manual_peer";
    if (!key || !key[0]) {
        unlink(path);
        return;
    }
    char buf[SI_PHONE_KEY_SIZE + 24];
    int len = snprintf(buf, sizeof(buf), "%u %s\n", (unsigned)seq, key);
    if (len <= 0) return;
    char tmp[192];
    int renamed = 0;
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) < (int)sizeof(tmp)) {
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            int ok = write(fd, buf, (size_t)len) == (ssize_t)len;
            if (close(fd) != 0) ok = 0;
            if (ok && rename(tmp, path) == 0) renamed = 1;
            else unlink(tmp);
        }
    }
    if (!renamed) {
        /* QNX RAM /tmp can refuse cross-entry rename over an existing file; fall back to direct write. */
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            (void)write(fd, buf, (size_t)len);
            (void)close(fd);
        }
    }
}
int si_control_connect_wireless(void *ctx, uint32_t id) {
    pthread_mutex_lock(&lock);
    int allowed = (control.activating_device == id) && phone_by_id(id) != NULL;
    uint32_t prev_active = control.active;
    int was_active = (prev_active != 0);
    pthread_mutex_unlock(&lock);
    if (allowed) return 1;
    /* Unsolicited connectDevice from native SI / HMI (for example, auto-reconnect
     * milliseconds after DISCONNECTED): never spawn an empty dio_manager outside
     * an explicit SI_ACTIVATE, which starts HMI's 10 s timeout while offline. */
    si_control_tick(ctx);
    uint64_t t = now_ms();
    pthread_mutex_lock(&lock);
    int recent_end = control.last_wireless_end_ms && t >= control.last_wireless_end_ms &&
        (t - control.last_wireless_end_ms) < 2000ULL;
    /* Suppress immediate same-device bounce (<2 s), but allow explicit switch to a
     * DIFFERENT wireless peer right after Phone A deactivated in Connection Manager. */
    int same_recent = recent_end && control.last_wireless_device == id;
    int target_exists = phone_live(phone_by_id(id));
    int switch_active = target_exists && app_enabled(phone_by_id(id)) &&
        control.active != 0 && control.active != id &&
        !control.wired_pending && !control.wired_draining;
    uint32_t cancel_old = 0;
    if (switch_active) {
        cancel_old = control.active;
        { struct phone *old_p = phone_by_id(cancel_old); if (old_p) old_p->cancelling = 1; }
        control.manual_switch_pending = id;
        control.manual_switch_deadline_ms = t + 15000ULL;
    }
    int idle = !switch_active && !same_recent && !control.active &&
        (!was_active || prev_active != id) &&
        !control.wired_pending && !control.wired_draining && control.native.app == -1;
    pthread_mutex_unlock(&lock);
    if (cancel_old) {
        (void)control.ops.cancel(ctx, cancel_old);
        return 0;
    }
    if (idle) si_control_manual_connect(id);
    return 0;
}
void si_control_manual_connect(uint32_t id) {
    pthread_mutex_lock(&lock);
    struct phone *p=phone_by_id(id);
    if ((p?app_enabled(p):control.policy.wireless_enabled) && !control.wired_pending && !control.wired_draining) {
        char key_copy[SI_PHONE_KEY_SIZE] = {0};
        if (phone_live(p)) {
            si_policy_clear_refusal(&control.policy, p->key);
            snprintf(key_copy, sizeof(key_copy), "%s", p->key);
        }
        uint32_t next_seq = (control.manual_connect + 1u) & SI_MANUAL_CONNECT_MASK;
        /* Write (or unlink) the sequenced peer file BEFORE publishing control.manual_connect
         * so a concurrent SI_SNAPSHOT never observes next_seq with a stale/missing peer key. */
        write_manual_peer_file(next_seq, key_copy);
        control.manual_connect = next_seq;
        uint64_t t=now_ms();
        control.manual_connect_until_ms = t + 30000ULL;
    }
    pthread_mutex_unlock(&lock);
}
int si_control_before_connect(void *ctx, uint32_t device, uint32_t app) {
    si_control_tick(ctx);
    pthread_mutex_lock(&lock);
    uint32_t current=control.active;
    int is_wired = !phone_by_id(device);
    if (is_wired && app == 0 && !control.policy.usb_enabled) {
        /* USB CarPlay is disabled (charge-only mode): consume/block wired CarPlay
         * connect at SI entry so stock SI never launches wired CarPlay and never
         * disturbs an active wireless session. */
        pthread_mutex_unlock(&lock);
        return 1;
    }
    /* Allowed USB always preempts active Wireless cleanly via serial handover. */
    int preempt = current && current!=device && is_wired;
    if (preempt) {
        if (!control.wired_pending) { control.wired_pending=device; control.wired_app=app; }
        struct phone *old_p = phone_by_id(current);
        if (old_p) old_p->cancelling = 1;
    }
    pthread_mutex_unlock(&lock);
    if (preempt) (void)control.ops.cancel(ctx,current);
    return preempt;
}
int si_control_child(uint32_t app, uint32_t *session, uint32_t *link) {
    pthread_mutex_lock(&lock); struct phone *p=phone_by_id(control.active);
    int yes=p && p->app==app && p->present && !p->removing && !p->cancelling && !control.wired_pending;
    if (yes) { *session=p->session; *link=p->link; }
    pthread_mutex_unlock(&lock); return yes;
}
void si_control_child_started(uint32_t session, uint32_t pid) {
    pthread_mutex_lock(&lock); struct phone *p=phone_by_id(control.active);
    if (p && p->session==session) {
        if(p->child!=pid)p->state_sequence=0;
        p->child=pid;p->media_cancelled=0;
    }
    pthread_mutex_unlock(&lock);
}
void si_control_wired_child_started(uint32_t pid) {
    pthread_mutex_lock(&lock); control.wired_child=pid; pthread_mutex_unlock(&lock);
}
uint32_t si_control_owner_pid(void) {
    pthread_mutex_lock(&lock); struct phone *p=phone_by_id(control.active);
    uint32_t pid=p?p->child:0; pthread_mutex_unlock(&lock); return pid;
}
