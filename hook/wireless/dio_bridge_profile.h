/* Production profile of wireless/receiver_bridge compiled into
 * libcarplay_hook.so (HOOK_WIRELESS=1). It is the former
 * libdio_receiver_bridge.stock210 build: exact MU1316 stock AirPlay 210
 * receiver, SI-bound transport, guarded copy-property handoff, CPRX on
 * 127.0.0.1:57343. Each dio_bridge_*.c includes this header and then exactly
 * one bridge source, so the bridge stays one source of truth for the lab
 * objects built by wireless/receiver_bridge/build_offline.py.
 *
 * Capture-only, fake-media and QEMU experiment code is selected by the macros
 * rejected below; none of them may reach the shipped hook. */
#ifndef CARPLAY_DIO_BRIDGE_PROFILE_H
#define CARPLAY_DIO_BRIDGE_PROFILE_H

#if !HOOK_WIRELESS
#error "the receiver bridge is part of the wireless hook build only"
#endif

#if \
    defined(MHI2Q_BRIDGE_QEMU_ACTIVE_SESSION) || \
    defined(MHI2Q_BRIDGE_QEMU_FORCE_BUSY_TEARDOWN) || \
    defined(MHI2Q_BRIDGE_QEMU_PROPERTY_RACE) || \
    defined(MHI2Q_BRIDGE_QEMU_QUIESCE) || \
    defined(MHI2Q_BRIDGE_QEMU_REPEAT_MEDIA) || \
    defined(MHI2Q_BRIDGE_QEMU_SELFTEST) || \
    defined(MHI2Q_BRIDGE_QEMU_TEARDOWN) || \
    defined(MHI2Q_BRIDGE_QEMU_UNGUARDED_DRAIN) || \
    defined(MHI2Q_BRIDGE_STOCK_QEMU) || \
    defined(MHI2Q_CAPTURE_AIRPLAY280_ABI_FIXED) || \
    defined(MHI2Q_CAPTURE_AIRPLAY280_TRACE) || \
    defined(MHI2Q_CAPTURE_BRIDGE_DRIVES_START) || \
    defined(MHI2Q_CAPTURE_BT_PROPERTY_DIRECT_QEMU) || \
    defined(MHI2Q_CAPTURE_BT_PROPERTY_HANDOFF_QEMU) || \
    defined(MHI2Q_CAPTURE_BT_PROPERTY_RESET_QEMU) || \
    defined(MHI2Q_CAPTURE_BT_PROPERTY_TRACE_QEMU) || \
    defined(MHI2Q_CAPTURE_DIAGNOSTIC) || \
    defined(MHI2Q_CAPTURE_DUMP_INFO_QEMU) || \
    defined(MHI2Q_CAPTURE_DUMP_TXT_QEMU) || \
    defined(MHI2Q_CAPTURE_EXISTING_HOOK_QEMU) || \
    defined(MHI2Q_CAPTURE_HTTP_DELEGATE_QEMU) || \
    defined(MHI2Q_CAPTURE_HTTP_HEADER_QEMU) || \
    defined(MHI2Q_CAPTURE_IFACE_LO0_QEMU) || \
    defined(MHI2Q_CAPTURE_INDEPENDENT_SRP_QEMU) || \
    defined(MHI2Q_CAPTURE_INPUT_ONLY_OMX_QEMU) || \
    defined(MHI2Q_CAPTURE_INPUT_QEMU) || \
    defined(MHI2Q_CAPTURE_MOCK_MAC_QEMU) || \
    defined(MHI2Q_CAPTURE_NATIVE_UI_QEMU) || \
    defined(MHI2Q_CAPTURE_PAIRING_IDENTITY_QEMU) || \
    defined(MHI2Q_CAPTURE_QEMU_HOLD_STOCK_RUNLOOP) || \
    defined(MHI2Q_CAPTURE_QEMU_REPEAT_MEDIA) || \
    defined(MHI2Q_CAPTURE_REQUEST_MAPS_UI_QEMU) || \
    defined(MHI2Q_CAPTURE_REQUEST_MUSIC_UI_QEMU) || \
    defined(MHI2Q_CAPTURE_RESTART_QEMU) || \
    defined(MHI2Q_CAPTURE_SCREEN_AUDIO_QEMU) || \
    defined(MHI2Q_CAPTURE_SCREEN_DATA_QEMU) || \
    defined(MHI2Q_CAPTURE_SEED_BT_IDS_QEMU) || \
    defined(MHI2Q_CAPTURE_SEED_DISPLAY) || \
    defined(MHI2Q_CAPTURE_SIGSEGV_QEMU) || \
    defined(MHI2Q_CAPTURE_SKIP_HID_QEMU) || \
    defined(MHI2Q_CAPTURE_SOFT_RESTART_QEMU) || \
    defined(MHI2Q_CAPTURE_SOFTWARE_MFI_QEMU) || \
    defined(MHI2Q_CAPTURE_STAGE_MDNSD_QEMU) || \
    defined(MHI2Q_CAPTURE_START_EXPERIMENT) || \
    defined(MHI2Q_CAPTURE_STOP_QEMU) || \
    defined(MHI2Q_CAPTURE_TRACKF_GATE_QEMU) || \
    defined(MHI2Q_CAPTURE_UNICODE_DTOR_QEMU) || \
    defined(MHI2Q_CAPTURE_VIDEO_LONG_QEMU) || \
    defined(MHI2Q_CAPTURE_VIDEO_MEMORY_QEMU) || \
    defined(MHI2Q_CAPTURE_VIDEO_QEMU) || \
    defined(MHI2Q_CAPTURE_WIRELESS_HOOK_QEMU) || \
    defined(MHI2Q_CAPTURE_WIRELESS_MEDIA_QEMU) || \
    defined(MHI2Q_PROPERTY_HANDOFF_ALLOW_DIOPROBE_QEMU) || \
    defined(MHI2Q_PROPERTY_HANDOFF_FORCE_GUARD_FAIL_QEMU) || \
    defined(MHI2Q_PROPERTY_HANDOFF_RACE_QEMU) || \
    defined(CARPLAY_SI_QEMU_HMI) || \
    defined(MHI2Q_STOCK210_LIFECYCLE_QEMU) || \
    defined(MHI2Q_VPHONE_AUDIO_PERIPHERAL)

#error "lab-only receiver-bridge macro set for the production hook"
#endif

#define MHI2Q_BRIDGE_UNIFIED_HOOK 1
#define MHI2Q_CAPTURE_BRIDGE 1
#define MHI2Q_BRIDGE_PRESTART 1
#define MHI2Q_BRIDGE_DISPLAY_MODE 0
#define MHI2Q_CAPTURE_INTERFACE_NAME "uap0"
#define MHI2Q_BRIDGE_STOCK210 1
#define MHI2Q_BRIDGE_SI_TRANSPORT 1
#define MHI2Q_BRIDGE_PROPERTY_HANDOFF 1

/* The bridge was always built -Wall -Wextra -Werror; keep that discipline
 * inside the hook's more permissive command line. */
#pragma GCC diagnostic error "-Wall"
#pragma GCC diagnostic error "-Wextra"
#endif
