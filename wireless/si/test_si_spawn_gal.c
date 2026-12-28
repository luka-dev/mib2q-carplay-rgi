/* The adapter's spawn() for children.gal: the variable of a wireless Android Auto session is
 * added for a phone SI admitted, and every other start of gal goes through unchanged. */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>
#include "si_envv.h"
#include "si_protocol.h"
#include "si_runtime_guard.h"
#include "si_controller.h"
#include "si_native.h"
/* The ARM barriers of the cave publication, which this test never reaches. */
#define volatile(...) ("")
#include "si_adapter.c"
#undef volatile
#include <assert.h>

static int transport_app, transport, child_app, started, wired_started, spawns;
static const char *mode_seen;

/* What the rest of the adapter would answer. */
int si_native_child_transport(uint32_t app) { transport_app = (int)app; return app == 1u ? transport : -1; }
int si_control_child(uint32_t app, uint32_t *session, uint32_t *link) {
    if (child_app != (int)app) return 0;
    *session = 5; *link = 9; return 1;
}
void si_control_child_started(uint32_t session, uint32_t pid) { assert(session == 5 && pid == 77); ++started; }
void si_control_wired_child_started(uint32_t pid) { (void)pid; ++wired_started; }
uint64_t si_control_epoch(void) { return 1; }

static int fake_spawn(const char *path, int fd_count, const int *map, const void *inherit,
                      char *const *argv, char *const *envp) {
    (void)path; (void)fd_count; (void)map; (void)inherit; (void)argv;
    ++spawns; mode_seen = NULL;
    int stock = 0;
    for (int i = 0; envp[i]; ++i) {
        if (!strncmp(envp[i], "AA_WIRELESS_MODE=", 17)) mode_seen = envp[i] + 17;
        if (!strcmp(envp[i], "IPL_CONFIG_DIR_GAL=/etc/eso/production")) stock = 1;
        assert(strncmp(envp[i], "CP_SI", 5) && strncmp(envp[i], "CARPLAY_", 8));
    }
    assert(stock);
    return 77;
}
static int start_gal(int phone, int admitted_app) {
    char *argv[] = {"aa_startup.sh", NULL};
    char *envp[] = {"IPL_CONFIG_DIR_GAL=/etc/eso/production", "CP_SI_EPOCH=leak", NULL};
    transport = phone; child_app = admitted_app;
    return spawn("/mnt/app/root/hooks/aa_startup.sh", 0, NULL, NULL, argv, envp);
}

int main(void) {
    real_spawn = fake_spawn;
    setenv("IPL_CONFIG_DIR_SMARTPHONE_INTEGRATOR", "/etc/eso/production", 1);
    setenv("CARPLAY_SI_HOOK", "1", 1); setenv("CARPLAY_SI_HOOK_WIRELESS", "1", 1);
    setenv("CARPLAY_SI_HOOK_CHILD", "carplay_startup.sh", 1);
    cfg_ensure();
    assert(g_cfg.env_on && g_cfg.wireless);
    g_stat.published = 1;

    /* A phone SI admitted over Wi-Fi. */
    assert(start_gal(1, 1) == 77 && transport_app == 1 && mode_seen && !strcmp(mode_seen, "1") && started == 1);
    /* A cable, or a phone SI does not know: stock environment, never refused. */
    assert(start_gal(0, -1) == 77 && !mode_seen);
    assert(start_gal(-1, -1) == 77 && !mode_seen);
    /* A wireless start that lost its admission fails instead of becoming a cable session. */
    int before = spawns;
    assert(start_gal(1, -1) == -1 && errno == ECANCELED && spawns == before);
    /* A CarPlay admission does not start gal. */
    assert(start_gal(1, 0) == -1 && spawns == before);
    /* The adapter has no hold on SI: stock. */
    g_stat.published = 0;
    assert(start_gal(1, 1) == 77 && !mode_seen);
    g_stat.published = 1; g_cfg.wireless = 0;
    assert(start_gal(1, 1) == -1);
    assert(started == 1 && !wired_started);
    puts("SI gal spawn: wireless variable, cable and unknown phones untouched, lost admission refused PASS");
    return 0;
}
