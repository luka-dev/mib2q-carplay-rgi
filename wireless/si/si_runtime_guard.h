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

/* Native FakeConnectJob virtual slots, without the two ABI prefix words:
 * five on US/ER/JP, six on the CN trains. */
#define SI_MIN_JOB_SLOTS 3u
#define SI_MAX_JOB_SLOTS 8u

int si_guard_candidate(si_read_memory read_memory, void *ctx);
/* Both are read from the unit's own SI code by si_guard_candidate; 0 before it passes. */
uint32_t si_guard_dispatch_offset(void);
uint32_t si_guard_job_slots(void);
const struct si_cave_header *si_guard_header(void);
int si_guard_ready(si_read_memory read_memory, void *ctx,
                   struct si_ready_snapshot *snapshot);
#endif
