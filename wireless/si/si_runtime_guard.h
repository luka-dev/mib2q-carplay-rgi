#ifndef SI_RUNTIME_GUARD_H
#define SI_RUNTIME_GUARD_H
#include <stddef.h>
#include <stdint.h>
#include "si_protocol.h"

/* A failed read is an ordinary error, never a process-wide signal handler. */
typedef int (*si_read_memory)(void *, uint32_t, void *, size_t);
struct si_ready_snapshot { uint32_t controller, impl, listener; };

#define SI_CONTROLLER_IMPL_OFF 0xcc4u
#define SI_IMPL_STATE_OFF 0x90u

#ifdef SI_CN
#include "si_firmware_profiles.h"
/* Available after the first successful image check. */
const struct si_firmware_profile *si_guard_profile(void);
#endif
int si_guard_candidate(si_read_memory read_memory, void *ctx);
const struct si_cave_header *si_guard_header(void);
int si_guard_ready(si_read_memory read_memory, void *ctx,
                   struct si_ready_snapshot *snapshot);
#endif
