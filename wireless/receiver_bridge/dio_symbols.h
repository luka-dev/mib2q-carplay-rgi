/* Runtime firmware-agnostic symbol & guard resolver for MHI2Q dio_manager.
 *
 * Replaces hardcoded MU1316 (US P5087) addresses across capture_probe.c,
 * bridge.c, property_handoff.c, si_transport.c, si_location.c, and
 * now_playing.c. Resolves every required function, callsite, rodata literal,
 * and vtable slot dynamically from dio_manager's mapped ELF32 PT_LOAD segments
 * and dynamic symbols (.dynsym via dlsym), with strict uniqueness, branch-
 * target, thunk, and prologue verification. Fails closed (returns NULL) on any
 * mismatch.
 *
 * Zero ELF constructors (.init_array remains compiler-only); resolved lazily
 * once via pthread_once. Define CARPLAY_DIO_SYMBOLS_IMPL in exactly one
 * translation unit (capture_probe.c, or standalone unit test).
 */
#ifndef CARPLAY_DIO_SYMBOLS_H
#define CARPLAY_DIO_SYMBOLS_H

#include <stddef.h>
#include <stdint.h>

struct mhi2q_dio_symbols {
    int valid;
    int fail_stage;

    /* Group A: CDIOManager capture (capture_probe.c) */
    uint32_t dio_manager_vptr;
    uint32_t dio_manager_dtor;
    uint32_t init_fn;
    uint32_t manager_new_return;
    uint32_t next_new_return;

    /* Group B: managed mDNS kill guard (capture_probe.c) */
    uint32_t kill_stop_call;
    uint32_t kill_caller;

    /* Group C: interfaceName carplay0 -> uap0 (capture_probe.c) */
    uint32_t iface_set_site;
    uint32_t iface_caller;
    uint32_t iface_prop;

    /* Group D: bridge start/stop/display dims (bridge.c) */
    uint32_t display_dims_fn;
    uint32_t start_airplay_fn;
    uint32_t stop_airplay_fn;

    /* Group E: copy-property handoff (property_handoff.c) */
    uint32_t delegate_slot3;
    uint32_t delegate_slot5;
    uint32_t delegate_slot6;
    uint32_t set_delegate_call;
    uint32_t set_delegate_caller;
    uint32_t prop_post_wait;
    uint32_t prop_wait_wrapper;
    uint32_t prop_wait_entry;
    uint32_t prop_worker_result;
    uint32_t prop_copy_helper;
    uint32_t prop_signal_entry;
    uint32_t prop_dtor_release;

    /* Group F: CSIService transport adapter (si_transport.c) */
    uint32_t si_svc_vtable;
    uint32_t si_svc_init_fn;
    uint32_t si_svc_setup_fn;
    uint32_t si_svc_notify_slot;
    uint32_t si_svc_notify_fn;
    uint32_t si_svc_notify_thunk;
    uint32_t si_svc_state_fn;
    uint32_t sharedptr_assign;

    /* Group G: CIAP2ServiceCinemo vehicle NMEA (si_location.c) */
    uint32_t si_loc_primary_slot;
    uint32_t si_loc_secondary_slot;
    uint32_t si_loc_primary_fn;
    uint32_t si_loc_secondary_fn;

    /* Group H: Now Playing listener & emitters (now_playing.c) */
    uint32_t np_track;
    uint32_t np_playback;
    uint32_t np_elapsed;
    uint32_t np_resolve_listener;
};

typedef uint32_t (*mhi2q_dio_sym_lookup_fn)(const char *name, void *ctx);

const struct mhi2q_dio_symbols *mhi2q_dio_symbols(void);
int mhi2q_dio_symbols_resolve_from(const uint8_t *rx_mem, uint32_t rx_va, uint32_t rx_size,
                                   const uint8_t *rw_mem, uint32_t rw_va, uint32_t rw_size,
                                   mhi2q_dio_sym_lookup_fn lookup, void *lookup_ctx,
                                   struct mhi2q_dio_symbols *out);

#ifdef CARPLAY_DIO_SYMBOLS_IMPL

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct dio_arm_word {
    uint32_t value;
    uint32_t mask;
};

/* Masked ARM32 signatures verified across US_P5087, ER_P5092, JP_P1017,
 * CN_K1004, and CN_P1404 dio_manager binaries. Branch imm24 (0xFF000000) and
 * PC-relative literal loads (0xFFFFF000) are masked; all opcodes, registers,
 * struct offsets, and immediates are exact. */
static const struct dio_arm_word DIO_SIG_INIT_FN[] = {
    {0xe92d45f0u, 0xffffffffu}, {0xe1a04000u, 0xffffffffu}, {0xe59f5000u, 0xfffff000u}, {0xe24dd01cu, 0xffffffffu},
    {0xe1a06001u, 0xffffffffu}, {0xe1a08002u, 0xffffffffu}, {0xe08f5005u, 0xffffffffu}, {0xeb000000u, 0xff000000u},
    {0xe5846050u, 0xffffffffu}, {0xe59f3000u, 0xfffff000u}, {0xe3a00e2fu, 0xffffffffu}, {0xe7957003u, 0xffffffffu},
    {0xe1a01007u, 0xffffffffu}, {0xeb000000u, 0xff000000u}, {0xe2841040u, 0xffffffffu}, {0xe1a06000u, 0xffffffffu},
    {0xeb000000u, 0xff000000u}, {0xe3560000u, 0xffffffffu}, {0xe5846038u, 0xffffffffu}, {0x0a000000u, 0xff000000u},
    {0xe3a00070u, 0xffffffffu}, {0xe1a01007u, 0xffffffffu}, {0xeb000000u, 0xff000000u}, {0xe1a06000u, 0xffffffffu},
    {0xeb000000u, 0xff000000u}, {0xe3560000u, 0xffffffffu}
};
static const struct dio_arm_word DIO_SIG_KILL_STOP[] = {
    {0xe3580000u, 0xffffffffu}, {0xe1a00005u, 0xffffffffu}, {0x13a0100fu, 0xffffffffu}, {0x03a01009u, 0xffffffffu},
    {0xeb000000u, 0xff000000u}
};
static const struct dio_arm_word DIO_SIG_IFACE_SET[] = {
    {0xe794200au, 0xffffffffu}, {0xe084c00cu, 0xffffffffu}, {0xe98d1100u, 0xffffffffu}, {0xe3e0c000u, 0xffffffffu},
    {0xe58dc00cu, 0xffffffffu}, {0xeb000000u, 0xff000000u}, {0xe5951008u, 0xffffffffu}, {0xe5913200u, 0xffffffffu}
};
static const struct dio_arm_word DIO_SIG_SET_DELEGATE[] = {
    {0xe1a01008u, 0xffffffffu}, {0xe595000cu, 0xffffffffu}, {0xe0848006u, 0xffffffffu}, {0xe58d2080u, 0xffffffffu},
    {0xe58d304cu, 0xffffffffu}, {0xeb000000u, 0xff000000u}, {0xe3a0c000u, 0xffffffffu}, {0xe595000cu, 0xffffffffu}
};
static const struct dio_arm_word DIO_SIG_DISPLAY_DIMS[] = {
    {0xe3510000u, 0xffffffffu}, {0xe59f2000u, 0xfffff000u}, {0xe1a03000u, 0xffffffffu}, {0xe08f2002u, 0xffffffffu},
    {0x0a000000u, 0xff000000u}, {0xe3510001u, 0xffffffffu}, {0x0a000000u, 0xff000000u}, {0xe3510002u, 0xffffffffu},
    {0x13a02000u, 0xffffffffu}, {0x15802000u, 0xffffffffu}, {0x15802004u, 0xffffffffu}, {0x0a000000u, 0xff000000u}
};
static const struct dio_arm_word DIO_SIG_START_AIRPLAY[] = {
    {0xe92d40f0u, 0xffffffffu}, {0xe59f4000u, 0xfffff000u}, {0xe59f3000u, 0xfffff000u}, {0xe1a07000u, 0xffffffffu},
    {0xe08f4004u, 0xffffffffu}, {0xe24dd034u, 0xffffffffu}, {0xe1a06001u, 0xffffffffu}, {0xe7940003u, 0xffffffffu}
};
static const struct dio_arm_word DIO_SIG_STOP_AIRPLAY[] = {
    {0xe92d4070u, 0xffffffffu}, {0xe59f4000u, 0xfffff000u}, {0xe59f6000u, 0xfffff000u}, {0xe1a05000u, 0xffffffffu},
    {0xe08f4004u, 0xffffffffu}, {0xe24dd008u, 0xffffffffu}, {0xe7940006u, 0xffffffffu}, {0xe1d033f8u, 0xffffffffu},
    {0xe3530002u, 0xffffffffu}, {0xda000000u, 0xff000000u}, {0xe5950168u, 0xffffffffu}, {0xe3500000u, 0xffffffffu},
    {0x0a000000u, 0xff000000u}, {0xeb000000u, 0xff000000u}, {0xe5953168u, 0xffffffffu}, {0xe1a00003u, 0xffffffffu}
};
static const struct dio_arm_word DIO_SIG_PROP_POST_WAIT[] = {
    {0xeb000000u, 0xff000000u}, {0xe1a00004u, 0xffffffffu}, {0xe3e01000u, 0xffffffffu}, {0xeb000000u, 0xff000000u}
};
static const struct dio_arm_word DIO_SIG_PROP_WAIT_WRAP[] = {
    {0xe2800e19u, 0xffffffffu}, {0xe3a02000u, 0xffffffffu}, {0xea000000u, 0xff000000u}
};
static const struct dio_arm_word DIO_SIG_PROP_WAIT_ENT[] = {
    {0xe92d4ff0u, 0xffffffffu}, {0xe1a07001u, 0xffffffffu}, {0xe59f1000u, 0xfffff000u}, {0xe24dd044u, 0xffffffffu},
    {0xe2806010u, 0xffffffffu}, {0xe1a04000u, 0xffffffffu}, {0xe1a00006u, 0xffffffffu}, {0xe58d2020u, 0xffffffffu}
};
static const struct dio_arm_word DIO_SIG_PROP_WORKER[] = {
    {0xe58411f0u, 0xffffffffu}, {0x058431f4u, 0xffffffffu}, {0x0a000000u, 0xff000000u}, {0xe1a02005u, 0xffffffffu},
    {0xe1a00004u, 0xffffffffu}, {0xe1a03001u, 0xffffffffu}, {0xe284cf7du, 0xffffffffu}, {0xe58dc000u, 0xffffffffu},
    {0xeb000000u, 0xff000000u}, {0xe58401f0u, 0xffffffffu}, {0xe2840e19u, 0xffffffffu}, {0xe28dd00cu, 0xffffffffu},
    {0xe8bd4030u, 0xffffffffu}, {0xea000000u, 0xff000000u}
};
static const struct dio_arm_word DIO_SIG_PROP_SIGNAL[] = {
    {0xe92d40f0u, 0xffffffffu}, {0xe2806010u, 0xffffffffu}, {0xe24dd00cu, 0xffffffffu}, {0xe1a05000u, 0xffffffffu},
    {0xe1a00006u, 0xffffffffu}, {0xe59f4000u, 0xfffff000u}, {0xeb000000u, 0xff000000u}, {0xe08f4004u, 0xffffffffu}
};
static const struct dio_arm_word DIO_SIG_PROP_DTOR_REL[] = {
    {0xe59401f0u, 0xffffffffu}, {0xe3500000u, 0xffffffffu}, {0x0a000000u, 0xff000000u}, {0xeb000000u, 0xff000000u},
    {0xe59402e0u, 0xffffffffu}
};
static const struct dio_arm_word DIO_SIG_SI_SVC_STATE[] = {
    {0xe92d40f0u, 0xffffffffu}, {0xe59f4000u, 0xfffff000u}, {0xe59f5000u, 0xfffff000u}, {0xe24dd00cu, 0xffffffffu},
    {0xe08f4004u, 0xffffffffu}, {0xe1a07000u, 0xffffffffu}, {0xe1a06001u, 0xffffffffu}, {0xe7943005u, 0xffffffffu}
};
static const struct dio_arm_word DIO_SIG_SI_SVC_INIT[] = {
    {0xe5913000u, 0xffffffffu}, {0xe92d41f0u, 0xffffffffu}, {0xe3530000u, 0xffffffffu}, {0xe59f4000u, 0xfffff000u}
};
static const struct dio_arm_word DIO_SIG_SI_SVC_SETUP[] = {
    {0xe92d4ff0u, 0xffffffffu}, {0xe59f4000u, 0xfffff000u}, {0xe59f6000u, 0xfffff000u}, {0xe1a05000u, 0xffffffffu}
};
static const struct dio_arm_word DIO_SIG_SI_LOC_FN[] = {
    {0xe5d030c4u, 0xffffffffu}, {0xe92d47f0u, 0xffffffffu}, {0xe3530000u, 0xffffffffu}, {0xe59f4000u, 0xfffff000u}
};
static const struct dio_arm_word DIO_SIG_NP_TRACK[] = {
    {0xe92d4070u, 0xffffffffu}, {0xe1a05001u, 0xffffffffu}, {0xe1a06000u, 0xffffffffu}, {0xeb000000u, 0xff000000u},
    {0xe1a01005u, 0xffffffffu}, {0xedd60b04u, 0xffffffffu}, {0xe5962008u, 0xffffffffu}, {0xe4d13004u, 0xffffffffu},
    {0xe1a04000u, 0xffffffffu}, {0xe2800020u, 0xffffffffu}, {0xedc40b04u, 0xffffffffu}, {0xe5842008u, 0xffffffffu}
};
static const struct dio_arm_word DIO_SIG_NP_PLAYBACK[] = {
    {0xe92d4070u, 0xffffffffu}, {0xe1a05001u, 0xffffffffu}, {0xe1a06000u, 0xffffffffu}, {0xeb000000u, 0xff000000u},
    {0xe595c000u, 0xffffffffu}, {0xedd60b04u, 0xffffffffu}, {0xe596e008u, 0xffffffffu}, {0xe285100cu, 0xffffffffu},
    {0xe995000cu, 0xffffffffu}, {0xe1a04000u, 0xffffffffu}, {0xe2800028u, 0xffffffffu}, {0xedc40b04u, 0xffffffffu}
};
static const struct dio_arm_word DIO_SIG_NP_ELAPSED[] = {
    {0xe92d4070u, 0xffffffffu}, {0xe1a04000u, 0xffffffffu}, {0xe1a05001u, 0xffffffffu}, {0xeb000000u, 0xff000000u},
    {0xe5942008u, 0xffffffffu}, {0xedd40b04u, 0xffffffffu}, {0xe3a01000u, 0xffffffffu}, {0xe580501cu, 0xffffffffu},
    {0xedc00b04u, 0xffffffffu}, {0xe5802008u, 0xffffffffu}, {0xe8bd4070u, 0xffffffffu}, {0xea000000u, 0xff000000u}
};
static const struct dio_arm_word DIO_SIG_NP_REG_CALL[] = {
    {0xe000200au, 0xffffffffu}, {0xe001300bu, 0xffffffffu}, {0xe1a00008u, 0xffffffffu}, {0xe1c42ff8u, 0xffffffffu},
    {0xeb000000u, 0xff000000u}, {0xe59d0008u, 0xffffffffu}, {0xeb000000u, 0xff000000u}, {0xe1a03001u, 0xffffffffu},
    {0xe00bb001u, 0xffffffffu}, {0xe59f1000u, 0xfffff000u}, {0xe1a02000u, 0xffffffffu}, {0xe00aa000u, 0xffffffffu}
};
static const struct dio_arm_word DIO_SIG_NP_RESOLVE[] = {
    {0xe92d47f0u, 0xffffffffu}, {0xe59f4000u, 0xfffff000u}, {0xe59f5000u, 0xfffff000u}, {0xe1a06000u, 0xffffffffu},
    {0xe08f4004u, 0xffffffffu}, {0xe1a07001u, 0xffffffffu}, {0xe7940005u, 0xffffffffu}, {0xeb000000u, 0xff000000u},
    {0xe3500000u, 0xffffffffu}, {0x0a000000u, 0xff000000u}, {0xeb000000u, 0xff000000u}, {0xe59fe000u, 0xfffff000u}
};

#define DIO_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

static int dio_read_u32(const uint8_t *mem, uint32_t base_va, uint32_t size,
                        uint32_t va, uint32_t *out)
{
    uint32_t off;
    if (!mem || size < 4u || va < base_va) return 0;
    off = va - base_va;
    if ((off & 3u) != 0u || off > size - 4u) return 0;
    memcpy(out, mem + off, 4u);
    return 1;
}

static int dio_decode_branch(uint32_t pc, uint32_t insn, uint32_t *target)
{
    uint32_t imm24;
    if ((insn & 0x0e000000u) != 0x0a000000u) return 0;
    imm24 = insn & 0x00ffffffu;
    if (imm24 & 0x00800000u) imm24 |= 0xff000000u;
    *target = pc + 8u + (imm24 << 2);
    return 1;
}

static int dio_match_at(const uint8_t *rx_mem, uint32_t rx_va, uint32_t rx_size,
                        uint32_t va, const struct dio_arm_word *pat, size_t n)
{
    size_t i;
    uint32_t off;
    if (!rx_mem || n == 0 || va < rx_va || rx_size < n * 4u) return 0;
    off = va - rx_va;
    if ((off & 3u) != 0u || off > rx_size - (uint32_t)(n * 4u)) return 0;
    for (i = 0; i < n; ++i) {
        uint32_t w;
        memcpy(&w, rx_mem + off + i * 4u, 4u);
        if ((w & pat[i].mask) != pat[i].value) return 0;
    }
    return 1;
}

static size_t dio_scan_sig(const uint8_t *rx_mem, uint32_t rx_va, uint32_t rx_size,
                           const struct dio_arm_word *pat, size_t n,
                           uint32_t *hits, size_t max_hits)
{
    size_t count = 0;
    uint32_t words;
    uint32_t i;
    if (!rx_mem || n == 0 || rx_size < n * 4u) return 0;
    words = rx_size / 4u;
    for (i = 0; i + (uint32_t)n <= words; ++i) {
        uint32_t w0;
        size_t j;
        memcpy(&w0, rx_mem + i * 4u, 4u);
        if ((w0 & pat[0].mask) != pat[0].value) continue;
        for (j = 1; j < n; ++j) {
            uint32_t wj;
            memcpy(&wj, rx_mem + (i + (uint32_t)j) * 4u, 4u);
            if ((wj & pat[j].mask) != pat[j].value) break;
        }
        if (j == n) {
            if (count < max_hits) hits[count] = rx_va + i * 4u;
            ++count;
        }
    }
    return count;
}

static int dio_scan_unique(const uint8_t *rx_mem, uint32_t rx_va, uint32_t rx_size,
                           const struct dio_arm_word *pat, size_t n, uint32_t *out)
{
    uint32_t hit = 0;
    if (dio_scan_sig(rx_mem, rx_va, rx_size, pat, n, &hit, 1u) != 1u) return 0;
    *out = hit;
    return 1;
}

static int dio_scan_unique_bytes(const uint8_t *mem, uint32_t base_va, uint32_t size,
                                 const uint8_t *needle, size_t nlen, uint32_t *out)
{
    size_t count = 0;
    uint32_t i;
    if (!mem || !needle || nlen == 0 || size < nlen) return 0;
    for (i = 0; i <= size - (uint32_t)nlen; ++i) {
        if (mem[i] == needle[0] && memcmp(mem + i, needle, nlen) == 0) {
            *out = base_va + i;
            if (++count > 1u) return 0;
        }
    }
    return count == 1u;
}

int mhi2q_dio_symbols_resolve_from(const uint8_t *rx_mem, uint32_t rx_va, uint32_t rx_size,
                                   const uint8_t *rw_mem, uint32_t rw_va, uint32_t rw_size,
                                   mhi2q_dio_sym_lookup_fn lookup, void *lookup_ctx,
                                   struct mhi2q_dio_symbols *out)
{
    static const uint8_t iface_literal[22] = {
        0x56, 0x07, 0x01, 0x00, 0xff, 0xff, 0xff, 0x7f,
        'i', 'n', 't', 'e', 'r', 'f', 'a', 'c', 'e', 'N', 'a', 'm', 'e', 0x00
    };
    uint32_t vtv_mgr, vtv_csi, vtv_iap;
    uint32_t insn, target;
    uint32_t worker_hits[4];
    size_t worker_count;
    size_t i;
    uint32_t reg_call_site, reg_fn;
    unsigned thunk_hits;

    if (!rx_mem || !rw_mem || !lookup || !out) return 0;
    memset(out, 0, sizeof(*out));

    /* Group A: CDIOManager vptr, dtor, and CDIOController::init allocation sites */
    out->fail_stage = 1;
    vtv_mgr = lookup("_ZTVN3dio11CDIOManagerE", lookup_ctx);
    if (!vtv_mgr) return 0;
    out->dio_manager_vptr = vtv_mgr + 8u;
    if (!dio_read_u32(rw_mem, rw_va, rw_size, out->dio_manager_vptr, &out->dio_manager_dtor)) return 0;
    if (!dio_read_u32(rx_mem, rx_va, rx_size, out->dio_manager_dtor, &insn)) return 0;

    out->fail_stage = 2;
    if (!dio_scan_unique(rx_mem, rx_va, rx_size, DIO_SIG_INIT_FN, DIO_ARRAY_LEN(DIO_SIG_INIT_FN), &out->init_fn))
        return 0;
    out->manager_new_return = out->init_fn + 0x38u;
    out->next_new_return = out->init_fn + 0x5cu;

    /* Group B: managed mDNS kill callsite */
    out->fail_stage = 3;
    if (!dio_scan_unique(rx_mem, rx_va, rx_size, DIO_SIG_KILL_STOP, DIO_ARRAY_LEN(DIO_SIG_KILL_STOP), &out->kill_stop_call))
        return 0;
    out->kill_caller = out->kill_stop_call + 0x14u;

    /* Group C: interfaceName carplay0 -> uap0 callsite & rodata CFLString */
    out->fail_stage = 4;
    if (!dio_scan_unique(rx_mem, rx_va, rx_size, DIO_SIG_IFACE_SET, DIO_ARRAY_LEN(DIO_SIG_IFACE_SET), &out->iface_set_site))
        return 0;
    out->iface_caller = out->iface_set_site + 0x18u;
    if (!dio_scan_unique_bytes(rx_mem, rx_va, rx_size, iface_literal, sizeof(iface_literal), &out->iface_prop))
        return 0;

    /* Group D: display dimensions, StartAirPlay, StopAirPlay */
    out->fail_stage = 5;
    if (!dio_scan_unique(rx_mem, rx_va, rx_size, DIO_SIG_DISPLAY_DIMS, DIO_ARRAY_LEN(DIO_SIG_DISPLAY_DIMS), &out->display_dims_fn))
        return 0;
    if (!dio_scan_unique(rx_mem, rx_va, rx_size, DIO_SIG_START_AIRPLAY, DIO_ARRAY_LEN(DIO_SIG_START_AIRPLAY), &out->start_airplay_fn))
        return 0;
    if (!dio_scan_unique(rx_mem, rx_va, rx_size, DIO_SIG_STOP_AIRPLAY, DIO_ARRAY_LEN(DIO_SIG_STOP_AIRPLAY), &out->stop_airplay_fn))
        return 0;

    /* Group E: copy-property handoff callbacks, wait/signal chain, and dtor release */
    out->fail_stage = 6;
    out->delegate_slot3 = lookup("_ZN3dio11CDIOManager28s_serverCopyPropertyCallbackEP28AirPlayReceiverServerPrivateP9CFLStringPKvPiPv", lookup_ctx);
    out->delegate_slot5 = lookup("_ZN3dio11CDIOManager24s_sessionCreatedCallbackEP28AirPlayReceiverServerPrivateP29AirPlayReceiverSessionPrivatePv", lookup_ctx);
    out->delegate_slot6 = lookup("_ZN3dio11CDIOManager31s_sessionCreationFailedCallbackEP28AirPlayReceiverServerPrivateiPv", lookup_ctx);
    if (!out->delegate_slot3 || !out->delegate_slot5 || !out->delegate_slot6) return 0;
    if (!dio_scan_unique(rx_mem, rx_va, rx_size, DIO_SIG_SET_DELEGATE, DIO_ARRAY_LEN(DIO_SIG_SET_DELEGATE), &out->set_delegate_call))
        return 0;
    out->set_delegate_caller = out->set_delegate_call + 0x18u;

    out->fail_stage = 7;
    out->prop_post_wait = out->delegate_slot3 + 0x5cu;
    if (!dio_match_at(rx_mem, rx_va, rx_size, out->prop_post_wait, DIO_SIG_PROP_POST_WAIT, DIO_ARRAY_LEN(DIO_SIG_PROP_POST_WAIT)))
        return 0;
    if (!dio_read_u32(rx_mem, rx_va, rx_size, out->prop_post_wait + 12u, &insn) ||
        !dio_decode_branch(out->prop_post_wait + 12u, insn, &out->prop_wait_wrapper))
        return 0;
    if (!dio_match_at(rx_mem, rx_va, rx_size, out->prop_wait_wrapper, DIO_SIG_PROP_WAIT_WRAP, DIO_ARRAY_LEN(DIO_SIG_PROP_WAIT_WRAP)))
        return 0;
    if (!dio_read_u32(rx_mem, rx_va, rx_size, out->prop_wait_wrapper + 8u, &insn) ||
        !dio_decode_branch(out->prop_wait_wrapper + 8u, insn, &out->prop_wait_entry))
        return 0;
    if (!dio_match_at(rx_mem, rx_va, rx_size, out->prop_wait_entry, DIO_SIG_PROP_WAIT_ENT, DIO_ARRAY_LEN(DIO_SIG_PROP_WAIT_ENT)))
        return 0;

    out->fail_stage = 8;
    worker_count = dio_scan_sig(rx_mem, rx_va, rx_size, DIO_SIG_PROP_WORKER, DIO_ARRAY_LEN(DIO_SIG_PROP_WORKER),
                                worker_hits, DIO_ARRAY_LEN(worker_hits));
    if (worker_count < 1u || worker_count > 2u) return 0;
    for (i = 0; i < worker_count; ++i) {
        uint32_t sig_va = 0, helper_va = 0;
        if (!dio_read_u32(rx_mem, rx_va, rx_size, worker_hits[i] + 0x34u, &insn) ||
            !dio_decode_branch(worker_hits[i] + 0x34u, insn, &sig_va))
            return 0;
        if (!dio_read_u32(rx_mem, rx_va, rx_size, worker_hits[i] + 0x20u, &insn) ||
            !dio_decode_branch(worker_hits[i] + 0x20u, insn, &helper_va))
            return 0;
        if (i == 0) {
            out->prop_signal_entry = sig_va;
            out->prop_copy_helper = helper_va;
            out->prop_worker_result = worker_hits[i] + 0x0cu;
        } else if (sig_va != out->prop_signal_entry) {
            return 0;
        }
    }
    if (!dio_match_at(rx_mem, rx_va, rx_size, out->prop_signal_entry, DIO_SIG_PROP_SIGNAL, DIO_ARRAY_LEN(DIO_SIG_PROP_SIGNAL)))
        return 0;
    out->prop_dtor_release = out->dio_manager_dtor + 0x184u;
    if (!dio_match_at(rx_mem, rx_va, rx_size, out->prop_dtor_release, DIO_SIG_PROP_DTOR_REL, DIO_ARRAY_LEN(DIO_SIG_PROP_DTOR_REL)))
        return 0;

    /* Group F: CSIService vtable, notify thunk (sub r0, r0, #44; b notify), state helper, SharedPtr::operator= */
    out->fail_stage = 9;
    vtv_csi = lookup("_ZTVN3dio10CSIServiceE", lookup_ctx);
    if (!vtv_csi) return 0;
    out->si_svc_vtable = vtv_csi + 8u;
    if (!dio_read_u32(rw_mem, rw_va, rw_size, out->si_svc_vtable + 0u, &out->si_svc_init_fn) ||
        !dio_read_u32(rw_mem, rw_va, rw_size, out->si_svc_vtable + 4u, &out->si_svc_setup_fn) ||
        !dio_read_u32(rw_mem, rw_va, rw_size, out->si_svc_vtable + 14u * 4u, &out->si_svc_notify_fn))
        return 0;
    if (!dio_match_at(rx_mem, rx_va, rx_size, out->si_svc_init_fn, DIO_SIG_SI_SVC_INIT, DIO_ARRAY_LEN(DIO_SIG_SI_SVC_INIT)) ||
        !dio_match_at(rx_mem, rx_va, rx_size, out->si_svc_setup_fn, DIO_SIG_SI_SVC_SETUP, DIO_ARRAY_LEN(DIO_SIG_SI_SVC_SETUP)))
        return 0;
    thunk_hits = 0;
    for (i = 15u; i < 36u; ++i) {
        uint32_t slot_va = out->si_svc_vtable + (uint32_t)(i * 4u);
        uint32_t fn_va = 0, w0 = 0, w1 = 0;
        if (!dio_read_u32(rw_mem, rw_va, rw_size, slot_va, &fn_va)) break;
        if (dio_read_u32(rx_mem, rx_va, rx_size, fn_va, &w0) && w0 == 0xe240002cu &&
            dio_read_u32(rx_mem, rx_va, rx_size, fn_va + 4u, &w1) &&
            dio_decode_branch(fn_va + 4u, w1, &target) && target == out->si_svc_notify_fn) {
            out->si_svc_notify_slot = slot_va;
            out->si_svc_notify_thunk = fn_va;
            ++thunk_hits;
        }
    }
    if (thunk_hits != 1u) return 0;
    if (!dio_scan_unique(rx_mem, rx_va, rx_size, DIO_SIG_SI_SVC_STATE, DIO_ARRAY_LEN(DIO_SIG_SI_SVC_STATE), &out->si_svc_state_fn))
        return 0;
    out->sharedptr_assign = lookup("_ZN4util20SharedPtrDefaultBaseaSERKS0_", lookup_ctx);
    if (!out->sharedptr_assign) return 0;

    /* Group G: CIAP2ServiceCinemo vehicle NMEA slots & thunk (sub r0, r0, #4; b primary) */
    out->fail_stage = 10;
    vtv_iap = lookup("_ZTVN3dio18CIAP2ServiceCinemoE", lookup_ctx);
    if (!vtv_iap) return 0;
    out->si_loc_primary_slot = vtv_iap + 0x1cu;
    if (!dio_read_u32(rw_mem, rw_va, rw_size, out->si_loc_primary_slot, &out->si_loc_primary_fn)) return 0;
    if (!dio_match_at(rx_mem, rx_va, rx_size, out->si_loc_primary_fn, DIO_SIG_SI_LOC_FN, DIO_ARRAY_LEN(DIO_SIG_SI_LOC_FN)))
        return 0;
    thunk_hits = 0;
    for (i = 0x20u; i < 0x150u; i += 4u) {
        uint32_t slot_va = vtv_iap + (uint32_t)i;
        uint32_t fn_va = 0, w0 = 0, w1 = 0;
        if (!dio_read_u32(rw_mem, rw_va, rw_size, slot_va, &fn_va)) break;
        if (dio_read_u32(rx_mem, rx_va, rx_size, fn_va, &w0) && w0 == 0xe2400004u &&
            dio_read_u32(rx_mem, rx_va, rx_size, fn_va + 4u, &w1) &&
            dio_decode_branch(fn_va + 4u, w1, &target) && target == out->si_loc_primary_fn) {
            out->si_loc_secondary_slot = slot_va;
            out->si_loc_secondary_fn = fn_va;
            ++thunk_hits;
        }
    }
    if (thunk_hits != 1u) return 0;

    /* Group H: Now Playing emitters & listener-map resolver */
    out->fail_stage = 11;
    if (!dio_scan_unique(rx_mem, rx_va, rx_size, DIO_SIG_NP_TRACK, DIO_ARRAY_LEN(DIO_SIG_NP_TRACK), &out->np_track))
        return 0;
    if (!dio_scan_unique(rx_mem, rx_va, rx_size, DIO_SIG_NP_PLAYBACK, DIO_ARRAY_LEN(DIO_SIG_NP_PLAYBACK), &out->np_playback))
        return 0;
    if (out->np_playback < rx_va + 0x30u) return 0;
    out->np_elapsed = out->np_playback - 0x30u;
    if (!dio_match_at(rx_mem, rx_va, rx_size, out->np_elapsed, DIO_SIG_NP_ELAPSED, DIO_ARRAY_LEN(DIO_SIG_NP_ELAPSED)))
        return 0;

    out->fail_stage = 12;
    if (!dio_scan_unique(rx_mem, rx_va, rx_size, DIO_SIG_NP_REG_CALL, DIO_ARRAY_LEN(DIO_SIG_NP_REG_CALL), &reg_call_site))
        return 0;
    if (!dio_read_u32(rx_mem, rx_va, rx_size, reg_call_site + 16u, &insn) ||
        !dio_decode_branch(reg_call_site + 16u, insn, &reg_fn))
        return 0;
    if (reg_fn < rx_va + 0xe0u) return 0;
    out->np_resolve_listener = reg_fn - 0xe0u;
    if (!dio_match_at(rx_mem, rx_va, rx_size, out->np_resolve_listener, DIO_SIG_NP_RESOLVE, DIO_ARRAY_LEN(DIO_SIG_NP_RESOLVE)))
        return 0;

    out->fail_stage = 0;
    out->valid = 1;
    return 1;
}

static struct mhi2q_dio_symbols g_dio_symbols;
static pthread_once_t g_dio_symbols_once = PTHREAD_ONCE_INIT;

static uint32_t dio_live_dlsym(const char *name, void *ctx)
{
    void *sym;
    (void)ctx;
    sym = dlsym(RTLD_DEFAULT, name);
    return (uint32_t)(uintptr_t)sym;
}

static void dio_symbols_init_once(void)
{
    const uint8_t *base;
    uint32_t e_phoff;
    uint16_t e_type, e_machine, e_phentsize, e_phnum, i;
    uint32_t rx_va = 0, rx_size = 0;
    uint32_t rw_va = 0, rw_size = 0;
    char msg[128];
    int len;

    if (sizeof(void *) != 4u) return;
    base = (const uint8_t *)(uintptr_t)0x00100000u;
    if (memcmp(base, "\x7f" "ELF", 4u) != 0 || base[4] != 1u || base[5] != 1u) return;
    memcpy(&e_type, base + 16u, 2u);
    memcpy(&e_machine, base + 18u, 2u);
    memcpy(&e_phoff, base + 28u, 4u);
    memcpy(&e_phentsize, base + 42u, 2u);
    memcpy(&e_phnum, base + 44u, 2u);
    if (e_type != 2u || e_machine != 40u || e_phentsize != 32u ||
        e_phnum < 2u || e_phnum > 16u || e_phoff > 0x1000u) return;

    for (i = 0; i < e_phnum; ++i) {
        const uint8_t *ph = base + e_phoff + (uint32_t)i * 32u;
        uint32_t p_type, p_vaddr, p_filesz, p_flags;
        memcpy(&p_type, ph + 0u, 4u);
        memcpy(&p_vaddr, ph + 8u, 4u);
        memcpy(&p_filesz, ph + 16u, 4u);
        memcpy(&p_flags, ph + 24u, 4u);
        if (p_type != 1u || p_filesz == 0u) continue;
        if ((p_flags & 1u) != 0u && rx_size == 0u) {
            rx_va = p_vaddr;
            rx_size = p_filesz;
        } else if ((p_flags & 2u) != 0u && rw_size == 0u) {
            rw_va = p_vaddr;
            rw_size = p_filesz;
        }
    }
    if (rx_va != 0x00100000u || rx_size < 0x10000u || rx_size > 0x400000u ||
        rw_va < rx_va + rx_size || rw_size < 0x1000u || rw_size > 0x200000u)
        return;

    if (!mhi2q_dio_symbols_resolve_from((const uint8_t *)(uintptr_t)rx_va, rx_va, rx_size,
                                        (const uint8_t *)(uintptr_t)rw_va, rw_va, rw_size,
                                        dio_live_dlsym, NULL, &g_dio_symbols)) {
        len = snprintf(msg, sizeof(msg), "[dio-symbols] image guard failed stage=%d\n",
                       g_dio_symbols.fail_stage);
        if (len > 0 && (size_t)len < sizeof(msg)) (void)write(2, msg, (size_t)len);
    }
}

const struct mhi2q_dio_symbols *mhi2q_dio_symbols(void)
{
    pthread_once(&g_dio_symbols_once, dio_symbols_init_once);
    return g_dio_symbols.valid ? &g_dio_symbols : NULL;
}

#endif /* CARPLAY_DIO_SYMBOLS_IMPL */
#endif /* CARPLAY_DIO_SYMBOLS_H */
