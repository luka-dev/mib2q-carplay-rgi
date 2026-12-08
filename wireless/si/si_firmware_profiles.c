#include "si_firmware_profiles.h"
#include <stddef.h>

static const struct si_firmware_profile profiles[] = {
#include "si_cn_profiles.inc"
};

const struct si_firmware_profile *si_profile_match(const struct si_cave_header *hdr) {
    for (size_t i = 0; i < sizeof(profiles) / sizeof(profiles[0]); ++i) {
        const struct si_firmware_profile *p = &profiles[i];
        if (hdr->controller_ptr == p->controller_ptr &&
            hdr->registration_array == p->registration_array &&
            hdr->listener_dispatch == p->listener_dispatch &&
            hdr->job_vtable == p->job_vtable)
            return p;
    }
    return NULL;
}
