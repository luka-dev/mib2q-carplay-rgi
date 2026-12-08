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
#define SI_MAX_JOB_SLOTS 6u
#define SI_CN_LAYOUT_MAGIC 0x314e4353u  /* SCN1 */

/* CN-only record after the ABI 3 header. CRC covers the first five words. */
struct si_cn_layout {
    uint32_t magic;
    uint32_t header_crc;
    uint32_t listener_vtable;
    uint32_t dispatch_off;
    uint32_t job_slots;
    uint32_t crc32;
};
const struct si_cn_layout *si_guard_layout(void);
#endif
int si_guard_candidate(si_read_memory read_memory, void *ctx);
const struct si_cave_header *si_guard_header(void);
int si_guard_ready(si_read_memory read_memory, void *ctx,
                   struct si_ready_snapshot *snapshot);
#endif
