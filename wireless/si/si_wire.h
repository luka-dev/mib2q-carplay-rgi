#ifndef CARPLAY_SI_WIRE_H
#define CARPLAY_SI_WIRE_H
#include <stddef.h>
#include <stdint.h>

/* Fixed-size, explicitly little-endian frames; no wire-to-struct casts. */
#define SI_WIRE_SIZE 192u
#define SI_PHONE_KEY_SIZE 32u
#define SI_PHONE_NAME_SIZE 96u
#define SI_WIRE_VERSION 2u
/* Opcode 8 is reserved for the private SIA3 child-state reply (si_state.c). */
enum si_operation { SI_HELLO=1, SI_SNAPSHOT, SI_UPSERT_PHONE, SI_ACTIVATE,
                    SI_CANCEL, SI_REMOVE_PHONE, SI_DETACH_PEER,
                    SI_SET_POLICY=9, SI_RECORD_REFUSAL=10, SI_CLEAR_REFUSAL=11,
                    SI_FORGET_PEER=12 };
/* Request flags byte (frame[6], bits 0..4; upper bits must stay 0). */
#define SI_FLAG_MANUAL    0x01u  /* SI_ACTIVATE: explicit manual connect / handover */
#define SI_FLAG_PERM      0x02u  /* SI_RECORD_REFUSAL: persist across reboots */
/* The phone runs Android Auto (native app 1, gal) instead of CarPlay (app 0). Its key starts
 * with SI_GAL_KEY_PREFIX. An SI that predates the flag answers SI_BAD_REQUEST, so it never
 * starts CarPlay for such a phone. */
#define SI_FLAG_APP_GAL   0x10u  /* SI_UPSERT_PHONE */
#define SI_GAL_KEY_PREFIX "aa:"
#define SI_POL_WIRELESS   0x01u  /* SI_SET_POLICY: allow Wireless CarPlay */
#define SI_POL_USB        0x02u  /* SI_SET_POLICY: allow USB CarPlay & preemption */
#define SI_POL_AUTO       0x04u  /* SI_SET_POLICY: allow automatic CarPlay activation */
#define SI_POL_HFP_ACTIVE 0x08u  /* SI_SET_POLICY: native HU HFP call active (volatile) */
#define SI_POL_WIRELESS_AA 0x10u /* SI_SET_POLICY: allow Wireless Android Auto (off unless set) */
#define SI_FLAGS_MASK     0x1Fu

/* Result codes 8..11 classify native SI activation denials (issue #193).
 * New daemon + old SI stays compatible (7 -> PermissionDenied); install updates
 * both together because an older daemon treats unknown codes >7 as generic I/O
 * errors rather than PermissionDenied. */
enum si_result { SI_OK=0, SI_BAD_REQUEST=1, SI_STALE=2, SI_BUSY=3,
                 SI_NOT_FOUND=4, SI_UNAVAILABLE=5, SI_PENDING=6, SI_DENIED=7,
                 SI_DENIED_CODING=8, SI_DENIED_FEC=9, SI_DENIED_METHOD=10,
                 SI_DENIED_FEC_CODING=11 };
struct si_request {
    uint8_t operation;
    uint8_t flags;
    uint32_t request_id, daemon_epoch, link_generation, session_generation;
    uint64_t si_epoch;
    char phone_key[SI_PHONE_KEY_SIZE];
    char name[SI_PHONE_NAME_SIZE];
    /* Internal only: never decoded from SIW2 daemon requests. */
    uint32_t child_pid, native_state, state_sequence;
    uint32_t event_kind,event_cookie;
};
/* Reply word 60 is shared, so the 192-byte SIR2 frame keeps its size, its
 * version and every zero-checked byte: bit 0 phone present, bit 1 a wired
 * CarPlay session currently owns SI, bits 2..7 manual-connect counter from
 * HMI connectDevice taps, bits 8..31 the wired-release counter.
 * A daemon that predates the counters never read those bits; an SI that
 * predates them sends 0, which reads as "no release / no manual connect". */
#define SI_REPLY_PRESENT       0x01u
#define SI_REPLY_WIRED_ACTIVE  0x02u
#define SI_REPLY_MANUAL_SHIFT  2u
#define SI_MANUAL_CONNECT_MASK 0x3Fu
#define SI_REPLY_RELEASE_SHIFT 8u
#define SI_WIRED_RELEASE_MASK  0x00FFFFFFu
struct si_reply {
    uint8_t operation;
    uint32_t request_id, result, device_id, session_generation;
    uint64_t si_epoch;
    int32_t app, app_state;
    uint32_t active_device, child_pid, present;
    /* Counts wired CarPlay sessions that SI has fully released (native
     * context idle and the wired DIO child gone) in this SI epoch. */
    uint32_t wired_release, wired_active;
    /* Incremented whenever HMI clicks a wireless phone in SI while no
     * wireless admission is active, waking wireless-daemon immediately. */
    uint32_t manual_connect;
};
int si_wire_decode(const unsigned char frame[SI_WIRE_SIZE], struct si_request *out);
void si_wire_reply(const struct si_reply *reply, unsigned char frame[SI_WIRE_SIZE]);
#endif
