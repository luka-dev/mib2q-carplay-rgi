#ifndef CARPLAY_SI_POLICY_H
#define CARPLAY_SI_POLICY_H
#include "si_wire.h"
#include <stdint.h>

#define SI_POLICY_MAX_PHONES    8u
#define SI_LAST_USED_GRACE_MS   6000u

/* Authoritative native SI connection policy & per-phone refusal/priority ledger.
 * Persisted atomically on /mnt/persist/carplay/wireless_policy.conf
 * (or CARPLAY_SI_POLICY_PATH in host/QEMU tests). */
struct si_policy_phone {
    char key[SI_PHONE_KEY_SIZE];
    int known;            /* Persisted phone previously authorized for Wireless CarPlay */
    int denied;           /* Persisted "No + Remember" refusal */
    int trip_suppressed;  /* Trip-scoped "No" / manual Disconnect (resets on cold boot) */
};

struct si_policy {
    int wireless_enabled; /* Default 1: allow Wireless CarPlay activation */
    int usb_enabled;      /* Default 1: allow Wired USB CarPlay (& USB preemption of Wireless) */
    int auto_connect;     /* Default 1: allow background auto-activation */
    int bt_guard;         /* Default 1: suppress non-CarPlay BT profiles for known CarPlay phones */
    char last_used_key[SI_PHONE_KEY_SIZE];
    struct si_policy_phone phones[SI_POLICY_MAX_PHONES];
    uint64_t settings_mtime;
    int settings_loaded;
    int hfp_call_active;  /* 1 while native HU Bluetooth HFP call is active (defer auto wireless) */
    uint64_t hfp_mtime;
    int hfp_loaded;
    char store_path[160];
    char settings_path[160];
    char hfp_path[160];
};

void si_policy_init(struct si_policy *p);
void si_policy_load(struct si_policy *p);
int  si_policy_save(const struct si_policy *p);
void si_policy_sync_settings_file(struct si_policy *p);

void si_policy_set_flags(struct si_policy *p, uint8_t pol_flags);
void si_policy_set_last_used(struct si_policy *p, const char *key);
void si_policy_record_refusal(struct si_policy *p, const char *key, int permanent);
void si_policy_clear_refusal(struct si_policy *p, const char *key);
int  si_policy_is_refused(const struct si_policy *p, const char *key);
int  si_policy_should_defer_for_last_used(const struct si_policy *p, const char *key,
                                          uint64_t first_seen_ms, uint64_t now_ms,
                                          int had_any_session);
#endif
