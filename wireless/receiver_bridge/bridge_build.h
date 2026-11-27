/* Build profile shared by every receiver-bridge translation unit.
 *
 * Standalone lab objects (build_offline.py, tests/carplay_lab) keep their
 * historical behaviour: default ELF visibility, an image-guard constructor,
 * and a bridge that is active unless the owner helper said "wired".
 *
 * MHI2Q_BRIDGE_UNIFIED_HOOK is set only by hook/wireless/dio_bridge_profile.h
 * when the production bridge is compiled into libcarplay_hook.so. That one
 * library is preloaded into wired and wireless dio_manager alike, so:
 *   - only the interposers carry default visibility (the hook is built with
 *     -fvisibility=hidden and an exact export allowlist);
 *   - no ELF constructor is emitted (the hook's .init_array is compiler-only);
 *   - the bridge is active solely for CARPLAY_DIO_OWNER_MODE=wireless, the same
 *     rule as cp_dio_owner_is_wireless() in hook/framework/common.h. In any
 *     other mode every interposer is a plain pass-through to the stock symbol;
 *   - it yields to a standalone bridge or capture probe preloaded beside the
 *     hook (lab/QEMU fixtures, or a not yet repackaged kit). Those objects
 *     export mhi2q_probe_manager; the hook keeps it hidden, which the build
 *     verifies. Exactly one bridge therefore owns the manager capture, the
 *     SI vtable slots and the CPRX listener, never two.
 */
#ifndef MHI2Q_RECEIVER_BRIDGE_BUILD_H
#define MHI2Q_RECEIVER_BRIDGE_BUILD_H
#include <stdlib.h>
#include <string.h>
#ifdef MHI2Q_BRIDGE_UNIFIED_HOOK
#include <dlfcn.h>
#endif

#ifdef MHI2Q_BRIDGE_UNIFIED_HOOK
#define MHI2Q_BRIDGE_EXPORT __attribute__((visibility("default")))
#else
#define MHI2Q_BRIDGE_EXPORT
#endif

static inline int mhi2q_bridge_owner_active(void)
{
    const char *mode = getenv("CARPLAY_DIO_OWNER_MODE");
#ifdef MHI2Q_BRIDGE_UNIFIED_HOOK
    return mode && strcmp(mode, "wireless") == 0 &&
        !dlsym(RTLD_DEFAULT, "mhi2q_probe_manager");
#else
    return !(mode && strcmp(mode, "wired") == 0);
#endif
}
#endif
