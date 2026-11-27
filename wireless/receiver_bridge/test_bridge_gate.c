/* Host test of the owner-mode gate. Build twice: plain for the standalone lab
 * bridge, and with -DMHI2Q_BRIDGE_UNIFIED_HOOK for the bridge compiled into
 * libcarplay_hook.so, where anything but "wireless" must stay stock; and with
 * -DTEST_STANDALONE_BRIDGE_LOADED -rdynamic as well, where it must yield. */
#define _GNU_SOURCE
#include "bridge_build.h"
#include <assert.h>
#include <stdio.h>

#ifdef TEST_STANDALONE_BRIDGE_LOADED
/* Stands in for a separately preloaded lab bridge (link with -rdynamic). */
void *mhi2q_probe_manager(void);
void *mhi2q_probe_manager(void) { return NULL; }
#endif

int main(void)
{
    unsetenv("CARPLAY_DIO_OWNER_MODE");
#ifdef MHI2Q_BRIDGE_UNIFIED_HOOK
    assert(!mhi2q_bridge_owner_active());
#else
    assert(mhi2q_bridge_owner_active());
#endif
    setenv("CARPLAY_DIO_OWNER_MODE", "wired", 1);
    assert(!mhi2q_bridge_owner_active());
    setenv("CARPLAY_DIO_OWNER_MODE", "wireless", 1);
#if defined(MHI2Q_BRIDGE_UNIFIED_HOOK) && defined(TEST_STANDALONE_BRIDGE_LOADED)
    assert(!mhi2q_bridge_owner_active());
    puts("unified hook bridge gate: yields to a standalone bridge");
    return 0;
#else
    assert(mhi2q_bridge_owner_active());
#endif
    setenv("CARPLAY_DIO_OWNER_MODE", "", 1);
#ifdef MHI2Q_BRIDGE_UNIFIED_HOOK
    assert(!mhi2q_bridge_owner_active());
    setenv("CARPLAY_DIO_OWNER_MODE", "wireless ", 1);
    assert(!mhi2q_bridge_owner_active());
    puts("unified hook bridge gate: wireless only");
#else
    assert(mhi2q_bridge_owner_active());
    puts("standalone bridge gate: active unless wired");
#endif
    return 0;
}
