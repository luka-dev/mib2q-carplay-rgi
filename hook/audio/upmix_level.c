/*
 * upmix_level.c — the MMI "CarPlay settings" audio controls, hook side.
 *
 * Java owns the settings (stock HMI persistence, java_patch com/luka/carplay/
 * connectivity/CarPlaySettingsUi.java) and replays sticky CMD_UPMIX [u8 level]
 * and CMD_SPATIAL [u8 enable] over CarplayBus on every hook connect and on live
 * UI changes.  The scene instances pick spa_upmix_level up on their own thread
 * (audio_hook.c); this file never touches audio state.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#include "audio_hook.h"
#include "stereo_upmix.h"
#include "../framework/bus.h"
#include "../framework/logging.h"

DEFINE_LOG_MODULE(UPMIX);

static const char *const kLevelNames[SPA_UPMIX_LEVEL_COUNT] = {
    "off", "normal", "intense"
};

static void upmix_on_cmd(uint16_t type, uint8_t flags, const uint8_t *payload, uint32_t len, void *ctx)
{
    int level;
    (void)type; (void)flags; (void)ctx;
    if (len < 1u || payload[0] >= SPA_UPMIX_LEVEL_COUNT) {
        LOG_WARN(LOG_MODULE, "CMD_UPMIX rejected len=%u level=%u", (unsigned)len, len ? payload[0] : 0u);
        return;
    }
    level = (int)payload[0];
    __atomic_store_n(&spa_upmix_level, level, __ATOMIC_RELEASE);
    spa_settings_mark_received(1);
    LOG_WARN(LOG_MODULE, "upmix level %s (from CarplayBus)", kLevelNames[level]);
}

static void audio_format_to_bus(uint8_t fmt)
{
    bus_send(EVT_AUDIO_FORMAT, BUS_FLAG_STICKY | BUS_FLAG_BINARY, &fmt, 1u);
}

static int audio_ack_bus_ready(void)
{
    return bus_is_connected() ? 1 : 0;
}

static void audio_type_ack_on_cmd(uint16_t type, uint8_t flags, const uint8_t *payload, uint32_t len, void *ctx)
{
    (void)type; (void)flags; (void)ctx;
    if (len < 1u || payload[0] == 0u) {
        LOG_WARN(LOG_MODULE, "CMD_AUDIO_TYPE_ACK rejected len=%u type=%u",
                 (unsigned)len, len ? payload[0] : 0u);
        return;
    }
    spa_audio_on_hmi_ack((int)payload[0]);
}

static void spatial_on_cmd(uint16_t type, uint8_t flags, const uint8_t *payload, uint32_t len, void *ctx)
{
    int enable;
    (void)type; (void)flags; (void)ctx;
    if (len < 1u || payload[0] > 1u) {
        LOG_WARN(LOG_MODULE, "CMD_SPATIAL rejected len=%u enable=%u", (unsigned)len, len ? payload[0] : 0u);
        return;
    }
    enable = payload[0] ? 1 : 0;
    __atomic_store_n(&spa_spatial_enable, enable, __ATOMIC_RELEASE);
    spa_settings_mark_received(2);
    LOG_WARN(LOG_MODULE, "spatial audio %s (from CarplayBus)",
             enable ? "on" : "off");
}

static int audio_cfg_clamp_trim(int8_t db)
{
    if (db < -6) return -6;
    if (db > 6) return 6;
    return (int)db;
}

static void audio_cfg_on_cmd(uint16_t type, uint8_t flags, const uint8_t *payload, uint32_t len, void *ctx)
{
    int h20, h51;
    (void)type; (void)flags; (void)ctx;
    if (len < 2u || payload[0] > 1u || payload[1] > 1u) {
        LOG_WARN(LOG_MODULE, "CMD_AUDIO_CFG rejected len=%u", (unsigned)len);
        return;
    }
    if (len >= 9u && payload[2] > 1u) {
        LOG_WARN(LOG_MODULE, "CMD_AUDIO_CFG rejected hbm512=%u", (unsigned)payload[2]);
        return;
    }
    if (len == 10u || (len >= 11u && (payload[9] > 1u || payload[10] > 1u))) {
        LOG_WARN(LOG_MODULE, "CMD_AUDIO_CFG rejected centre management len=%u", (unsigned)len);
        return;
    }
    h20 = payload[0] ? 1 : 0;
    h51 = payload[1] ? 1 : 0;
    __atomic_store_n(&spa_height_20, h20, __ATOMIC_RELEASE);
    __atomic_store_n(&spa_height_51, h51, __ATOMIC_RELEASE);
    if (len >= 9u) {
        int hbm512 = payload[2] ? 1 : 0;
        int c20    = audio_cfg_clamp_trim((int8_t)payload[3]);
        int r20    = audio_cfg_clamp_trim((int8_t)payload[4]);
        int c51    = audio_cfg_clamp_trim((int8_t)payload[5]);
        int r51    = audio_cfg_clamp_trim((int8_t)payload[6]);
        int c512   = audio_cfg_clamp_trim((int8_t)payload[7]);
        int r512   = audio_cfg_clamp_trim((int8_t)payload[8]);
        /* Older senders omit both flags and keep the default. */
        int cm51   = len >= 11u ? payload[9] : 1;
        int cm512  = len >= 11u ? payload[10] : 1;
        __atomic_store_n(&spa_centre_mgmt_51, cm51, __ATOMIC_RELEASE);
        __atomic_store_n(&spa_centre_mgmt_512, cm512, __ATOMIC_RELEASE);
        __atomic_store_n(&spa_height_bm_512, hbm512, __ATOMIC_RELEASE);
        __atomic_store_n(&spa_trim_c_20, c20, __ATOMIC_RELEASE);
        __atomic_store_n(&spa_trim_r_20, r20, __ATOMIC_RELEASE);
        __atomic_store_n(&spa_trim_c_51, c51, __ATOMIC_RELEASE);
        __atomic_store_n(&spa_trim_r_51, r51, __ATOMIC_RELEASE);
        __atomic_store_n(&spa_trim_c_512, c512, __ATOMIC_RELEASE);
        __atomic_store_n(&spa_trim_r_512, r512, __ATOMIC_RELEASE);
        spa_settings_mark_received(4);
        LOG_WARN(LOG_MODULE,
                 "audio cfg h20=%d h51=%d hbm512=%d trim(2.0=%+d/%+d 5.1=%+d/%+d 5.1.2=%+d/%+d dB) cm51=%d cm512=%d",
                 h20, h51, hbm512, c20, r20, c51, r51, c512, r512, cm51, cm512);
        return;
    }
    spa_settings_mark_received(4);
    LOG_WARN(LOG_MODULE, "audio height cfg h20=%d h51=%d (from CarplayBus)",
             h20, h51);
}

static void upmix_init(void)
{
    bus_set_sticky(EVT_AUDIO_FORMAT, true);
    bus_set_policy(EVT_AUDIO_FORMAT, BUS_POLICY_LOSSY);
    bus_on(CMD_UPMIX, upmix_on_cmd, NULL);
    bus_on(CMD_SPATIAL, spatial_on_cmd, NULL);
    bus_on(CMD_AUDIO_CFG, audio_cfg_on_cmd, NULL);
    bus_on(CMD_AUDIO_TYPE_ACK, audio_type_ack_on_cmd, NULL);
    spa_audio_set_hmi_ack_ready_fn(audio_ack_bus_ready);
    spa_audio_format_set_notifier(audio_format_to_bus);
    LOG_WARN(LOG_MODULE, "audio ctrl listeners registered (defaults: upmix=%s spatial=%d h20=%d h51=%d)%s",
             kLevelNames[spa_upmix_level],
             spa_spatial_enable,
             spa_height_20,
             spa_height_51,
             spa_audio_external_amp() ? "" : " -- inactive: no external amplifier");
}

static void upmix_shutdown(void)
{
    spa_audio_format_set_notifier(NULL);
    spa_audio_set_hmi_ack_ready_fn(NULL);
    bus_off(CMD_AUDIO_TYPE_ACK);
    bus_off(CMD_AUDIO_CFG);
    bus_off(CMD_UPMIX);
    bus_off(CMD_SPATIAL);
}

const hook_module_def_t upmix_level_module_def = {
    .name = "upmix_level",
    .priority = HOOK_PRIORITY_LOW,
    .on_init = upmix_init,
    .on_shutdown = upmix_shutdown,
};
