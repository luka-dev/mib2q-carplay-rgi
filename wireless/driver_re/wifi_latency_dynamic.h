#ifndef WIFI_LATENCY_DYNAMIC_H
#define WIFI_LATENCY_DYNAMIC_H
#include <stdint.h>

#define WL_CONFIG_MAGIC 0x584C574Du /* 'MWLX' */
#define WL_CONFIG_ABI   1u
#define WL_MAX_GUARDS   10u

struct wl_stack_guard {
    uint32_t address;
    uint32_t length;
    uint32_t hash;
};

/* Immutable RX-segment config table filled on-device by wifi_runtime.py
 * from the target unit's own /sbin/io-pkt-v6-hc and devnp-mrvl_wlan-sdiorm.so. */
struct wl_patch_config {
    uint32_t magic;
    uint32_t abi_version;
    uint32_t code_load_va;
    uint32_t state_load_va;
    uint32_t io_mutex_lock;
    uint32_t io_mutex_unlock;
    uint32_t io_mutex_trylock;
    uint32_t io_dlsym;
    uint32_t io_dlopen;
    uint32_t io_ticks;
    uint32_t io_hz;
    uint32_t io_context_callback;
    uint32_t io_co_init;
    uint32_t io_co_reset;
    uint32_t io_co_stop;
    uint32_t va_lookup;
    uint32_t rx_tail_resume_orig;
    uint32_t rx_tail_resume_skip;
    uint32_t guard_count;
    struct wl_stack_guard guards[WL_MAX_GUARDS];
};

extern const volatile struct wl_patch_config wl_patch_cfg;
#endif
