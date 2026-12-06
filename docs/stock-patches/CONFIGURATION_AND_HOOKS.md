# Configuration and project libraries

## Firewall profiles

`patch_pf` widens the wired inbound TCP range from `6030` to `6030:6032` for AltScreen and buffered audio. With wireless active, it also installs local access-point rules for discovery, control and media. The installer keeps stock SDIO and io-pkt. The October proposal to classify traffic by a fixed iPhone address was dropped. [Installer](../../install_MoreIncredibleBash/mod/custom.sh) · [PF profiles](../connect-and-usb/PF_FIREWALL.md)

## 🔧 Other changes to stock configuration

These are functional installation and connection fixes; they are not additional Wi-Fi/SDIO performance patches.

| File/area | Change | Source and boundaries |
| --- | --- | --- |
| `smartphone_integrator.json`, child `carplay` | Launch via `carplay_startup.sh`; other children remain | `patch_json()`, [template](../../deploy/smartphone_integrator/carplay_child.json) |
| SI `usb.otgStackCleanupScript` | Generation-aware cleanup instead of unconditional teardown of new NCM | `patch_otg_cleanup()`, [race condition analysis](../connect-and-usb/USB_REPLUG_RECOVERY.md) |
| `startncm.sh`, `stopncm.sh` | USB generation transfer: late teardown of old session does not destroy new `carplay0` | `patch_ncm()`, only known stock/own versions |
| `usblauncher_otg.lua` | Two lines for NCM start/stop, bus/dev/iface arguments; account for CarLife | `ncm_lua()`, unique expected lines, unknown layout left |
| `dio_manager.json` | Register hook messages in the correct directions; NMEA mask `OR 0x08` for PASCD | `patch_dio()`, [DIO registration](../build-and-deploy/DEPLOY_AND_RELEASE.md) |
| `lang_data.zip` | Localized sound and CarPlay connection settings in `HMIToneEvoHigh` and `HMIConnectivityEvoHigh` | [Language patcher](../../deploy/lang/upmix_lang.py) |
| `mcd.conf` | Active priority `11,10` → `11,3` | [MCD description](mcd.md) |

Implementation and checks for known layout are in [custom.sh](../../install_MoreIncredibleBash/mod/custom.sh). Stock backups use `.carplay-stock`; the first copy is saved during updates. Restoring the entire `lang_data.zip` will also undo later foreign changes to this ZIP.

## 📦 libcarplay_hook.so

The project hook adds AltScreen, route guidance, audio processing, session lifecycle handling and runtime decoder checks.

| Function | Document/Source |
| --- | --- |
| Maps 30 FPS | [Final Policy](../altscreen-and-video/MAPS_30FPS_PROFILE.md), [maps_profile.h](../../hook/altscreen/maps_profile.h) |
| Decoder runtime | [decoder_optimize_hook.c](../../hook/decoder_optimize/decoder_optimize_hook.c) |
| Video | [VIDEO_PIPELINE](../altscreen-and-video/VIDEO_PIPELINE.md) |
| Buffered Audio | [BUFFERED_AUDIO_PATH](../audio/BUFFERED_AUDIO_PATH.md) |
| 5.1 Routing | [DISCRETE_5_1_ROUTING](../audio/DISCRETE_5_1_ROUTING.md) |

The Maps policy appends PPID `bf889dfdaea54096` to a valid IdentificationInfo message that lacks a top-level PPID when there is room to grow the message. Existing PPIDs take precedence. The profile requests a sender target of 30 FPS.

## 📦 libcarplay_apac.so

The project’s APAC decoder provides decoded audio to the hook. See [APAC decoding and six-channel downmix](../audio/APAC_CODEC.md) and [driver geometry](deva-ctrl-qc.so.md).

## Package contents

The [packager](../../scripts/prepare_install.sh) checks the Wi-Fi code and state hashes against `payload_manifest.json`. In the standard package it stages the Wi-Fi payload and wireless stack separately from the raw-copy manifest. The [deployment guide](../build-and-deploy/DEPLOY_AND_RELEASE.md) lists the card layout and build options.
