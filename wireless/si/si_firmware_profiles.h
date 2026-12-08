#ifndef SI_FIRMWARE_PROFILES_H
#define SI_FIRMWARE_PROFILES_H

#include "si_protocol.h"

/* Native FakeConnectJob virtual slots, excluding both ABI prefix words. */
#define SI_MAX_JOB_SLOTS 6u

struct si_firmware_profile {
    const char *train;
    uint32_t controller_ptr;
    uint32_t registration_array;
    uint32_t listener_dispatch;
    uint32_t job_vtable;
    uint32_t listener_vtable;
    uint32_t dispatch_off;
    uint32_t job_slots;
    uint32_t wait_seconds;
};

/* Match only the immutable ABI 3 addresses. Live listener checks follow
 * after native controller startup, before publication and on each job. */
const struct si_firmware_profile *si_profile_match(const struct si_cave_header *hdr);

#endif
