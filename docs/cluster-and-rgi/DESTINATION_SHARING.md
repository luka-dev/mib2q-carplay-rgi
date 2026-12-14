# Apple Maps Destination Sharing to MMI Navigation

*Forward a destination from Apple Maps ("Share with Audi") directly to Audi MHI2Q's native navigation over iAP2 Destination Information (`0x10DA`–`0x10DD`), in both wired and wireless CarPlay.*

---

## Status

| Layer | Component | What it does | Truth |
|---|---|---|---|
| Installer | `install_MoreIncredibleBash/mod/custom.sh` | Registers `0x10DA`/`0x10DC`/`0x10DD` (sent) and `0x10DB` (received) in `dio_manager.json` | **[code] [car]** |
| Native hook | `hook/destination/dest_hook.c` | Runs at `HOOK_PRIORITY_LAST` (after `vehicle_hook`) to inject `MapsDisplayName` (sub-TLV `8`, `"Audi"`) into Identify without clobbering `EngineType`, sends `0x10DA` after both `IDENTIFY_OK` and `AUTH_DONE` (+2 s settle with bounded retry, and immediately on `HOOK_EVENT_RESYNC`), decodes `0x10DB` Q10.22/float64 coordinates, replies `0x10DD` immediately, publishes `EVT_DESTINATION` (`0x004A`) | **[code] [car]** |
| Wireless CarPlay | `wireless/daemon/src/control.rs`, `receiver_control.rs`, `hook/framework/hook_framework.c` | Advertises `0x10DA`/`0x10DC`/`0x10DD`, `0x10DB`, and `maps_display_name` (honoring `IAP2_DESTINATION_SHARING` and `IAP2_MAPS_DISPLAY_NAME`) in Wireless Identify; routes `0x10DB` inbound and `0x10DA`/`0x10DC`/`0x10DD` outbound through the semantic bridge | **[code] [car]** |
| Java MMI handoff | `java_patch/com/luka/carplay/core/DestinationSharingModule.java` | Presents Audi's native confirmation popup (`3300001`) while preserving and restoring the stock eCall `ButtonListener`s on `3300018`/`3300020`, invokes serialized `NaviADBService.setDestination(lon, lat, name)` on driver confirmation, then switches to native Audi Nav or resumes CarPlay | **[code] [car]** |
| CarPlay Settings UI | `CarPlaySettingsUi.java`, `ConsoleKeyCarPlay.java`, `deploy/lang/upmix_lang.py` | Adds **Apple Maps Destination** (*Switch to Audi Nav* / *Stay in CarPlay*, default *Switch to Audi Nav*) under **Cluster & Navigation**, localized in all 25 MMI languages | **[code] [car]** |
| Host tests | `tests/dest_hook_test.c`, `tests/DestinationSharingTest.java`, `tests/upmix_lang_test.py`, `tests/CarPlaySettingsAvailabilityTest.java`, `scripts/test_install_dio.sh` | Wired into `scripts/run_tests.sh` and `scripts/test_java_transports.sh`; verifies Identify patching, `EngineType` preservation, `0x10DB` decoding, UTF-8/newline safety, `0x10DD` TLV encoding, listener preservation, confirmation popup & handoff, 25-language lockstep, and `dio_manager.json` patching | **[code]** |

Provenance: `hook/destination/dest_hook.c`, `hook/framework/hook_framework.c`, `wireless/daemon/src/control.rs`, `wireless/daemon/src/receiver_control.rs`, `java_patch/com/luka/carplay/core/DestinationSharingModule.java`, `java_patch/com/luka/carplay/connectivity/CarPlaySettingsUi.java`, `java_patch/com/luka/carplay/input/ConsoleKeyCarPlay.java`, and live car traces on Audi Q5 MHI2Q + iOS 27 (contributed by `@tom-theret`).

---

## End-to-End Architecture

```mermaid
sequenceDiagram
    participant iOS as iPhone (Apple Maps)
    participant hook as C hook (dest_hook.c)
    participant bus as CarplayBus (:19810)
    participant java as DestinationSharingModule
    participant mmi as Audi MMI (Popup 3300001 & NaviADBService)

    Note over iOS,hook: Wired (Cinemo iAP2) or Wireless (wireless-daemon semantic bridge)
    hook->>iOS: 0x1D01 Identify (+0x10DA/B/C/D, MapsDisplayName="Audi")
    iOS-->>hook: 0x1D02 IdentifyAccepted + 0xAA05 AuthComplete
    hook->>iOS: 0x10DA StartDestinationInformation (auth+identify + 2 s / resync)
    Note over iOS: Apple Maps shows "Share with Audi" button
    iOS->>hook: 0x10DB DestinationInformation (uid, name, Q10.22 lat/lon)
    hook->>iOS: 0x10DD DestinationInformationStatus (< 3 s: 0x0000=UUID, 0x0002={0x0002|0x0004})
    hook->>bus: EVT_DESTINATION (0x004A: uid, name, lat, lon)
    bus->>java: onFrame(EVT_DESTINATION)
    java->>mmi: Save stock listeners & showPopup(3300001)
    Note over mmi: Driver taps "Start Navigation" (3300018) or "Cancel" (3300020)
    mmi-->>java: keyTyped(3300018)
    java->>mmi: Dismiss popup & restore stock listeners
    java->>mmi: NaviADBService.setDestination(lon, lat, name)
    alt Mode = Switch to Audi Nav (default)
        java->>mmi: ConsoleKeyCarPlay.openStockNav()
    else Mode = Stay in CarPlay (or Cancel while CarPlay was on screen)
        java->>mmi: ConsoleKeyCarPlay.resumeCarPlayScreen() -> requestUI(0)
    end
```

---

## iAP2 Wire Protocol (`0x10DA`–`0x10DD`)

### 1. Identification (`0x1D01`)

For iOS to expose the **"Share with Audi"** action in Apple Maps, the iAP2 Identification exchange must carry both the Destination Information message IDs and a non-empty `MapsDisplayName`:

| Identification field | Required values | Where configured |
|---|---|---|
| `MessagesSentByAccessory` (`0x0006`) | `0x10DA` (`StartDestinationInformation`), `0x10DC` (`StopDestinationInformation`), `0x10DD` (`DestinationInformationStatus`) | `dio_manager.json` (`install_MoreIncredibleBash/mod/custom.sh`) for wired; `wireless/daemon/src/control.rs` for wireless **[code]** |
| `MessagesReceivedFromDevice` (`0x0007`) | `0x10DB` (`DestinationInformation`) | Same as above **[code]** |
| `VehicleInformationComponent` (`0x0014`) → sub-TLV `0x0008` (`MapsDisplayName`, plus `0x0006` `DisplayName` if absent) | `"Audi"` (override via `IAP2_MAPS_DISPLAY_NAME`; wireless falls back to `CP_VEHICLE_DISPLAY_NAME`) | Patched in `dest_hook.c` (`dest_on_identify`, `HOOK_PRIORITY_LAST`, after `vehicle_hook`) for wired; `maps_display_name` in `control.rs` for wireless **[code]** |

If `dio_manager.json` has not been patched with `0x10DA`–`0x10DD`, `dest_on_identify()` detects the missing IDs, logs a warning, and leaves Destination Sharing inactive without touching Identify.

### 2. `StartDestinationInformation` (`0x10DA`) Timing & Wireless Resync

- **Wired CarPlay**: Cinemo's `ICinemoIAP::SendIAP2` rejects injected frames with `rc=13` at `HOOK_EVENT_AUTH_DONE + 0 ms` while the post-auth burst is still settling **[car]**. Once both `HOOK_EVENT_IDENTIFY_OK` and `HOOK_EVENT_AUTH_DONE` have completed (in either order), `dest_hook.c` wakes a single joinable worker thread (`dest_worker_main`) that waits **2 seconds** on a `CLOCK_MONOTONIC` condition variable (aborting immediately on disconnect, new Identify, or shutdown) and retries up to 5 times on `HOOK_ERR_BUSY`.
- **Wireless CarPlay**: The initial iAP2 authentication runs over Bluetooth RFCOMM (`CP_IAP2_BEGIN`), and once the Wi-Fi `iAPChannel` tunnel authenticates, `wireless_iap2_receive()` fires `HOOK_EVENT_RESYNC`. `dest_on_state(HOOK_EVENT_RESYNC)` resets `g_dest_started = false` and immediately re-sends `0x10DA` over the Wi-Fi tunnel (with worker retry if busy) so Destination Sharing stays armed after the Bluetooth → Wi-Fi handoff **[code]**.
- **Disconnect vs. Teardown**: `HOOK_EVENT_DISCONNECT` sends `StopDestinationInformation` (`0x10DC`) if `0x10DA` was active. `HOOK_EVENT_SHUTDOWN` / `dest_shutdown()` joins the worker thread cleanly and does not call synchronous `SendIAP2` during process teardown.

### 3. `DestinationInformation` (`0x10DB`) Decoding

Confirmed from live iOS traces **[car]**:

| Top-level TLV ID | Name | Wire format |
|---|---|---|
| `0x0000` | `UniqueIdentifier` | NUL-terminated UTF-8 UUID string (e.g. `918DB51D-36D7-46B3-A9D2-9881E7628095`) |
| `0x0001` | `Name` | NUL-terminated UTF-8 display name |
| `0x0002` | `CenterCoordinate` | Group containing sub-TLVs `0x0000` (`Latitude`) and `0x0001` (`Longitude`) |
| `0x0003` | `Address` | NUL-terminated UTF-8 multiline street address (used as display-name fallback when `0x0001` is omitted) |
| `0x0004` | `EntryPoint` | Group containing sub-TLVs `0x0000` (`Latitude`) and `0x0001` (`Longitude`) — used as fallback if `CenterCoordinate` is absent |

**Coordinate encoding**: iOS encodes `Latitude` and `Longitude` as **4-byte big-endian signed Q10.22 fixed-point integers** (`degrees = (double)int32_be / 4194304.0`, i.e., divided by 2^22) **[car]**. `dest_hook.c` also accepts 8-byte big-endian IEEE-754 `double` as a fallback, sanitizes control/newline characters and truncates UTF-8 cleanly, and rejects out-of-range coordinates (`|lat| > 90`, `|lon| > 180`) or `(0, 0)`.

### 4. `DestinationInformationStatus` (`0x10DD`) Wire Format

Apple requires `0x10DD` within **3 seconds** of `0x10DB` (otherwise Apple Maps displays *"Expired"*). `dest_hook.c` therefore replies immediately from `dest_on_message()` before publishing `EVT_DESTINATION`.

The exact TLV schema was verified against iOS `accessoryd`'s `_iap2_destinationSharing_DestinationInformationStatus` **[decompile] [car]**:

| TLV ID | Name | Type & behavior in iOS `accessoryd` |
|---|---|---|
| `0x0000` | `UniqueIdentifier` | `utf8` — echoed from `0x10DB` `0x0000` |
| `0x0001` | `FailureOccurred` | `none` (0-byte flag) — presence sets `failure = 1` (`success = 0`). **Must be omitted on success.** |
| `0x0002` | `ParametersSuccessfullyUsed` | `group` — creates the `CFArray` passed as `supportedParams` to `EAAccessoryManager`. Sub-TLVs must be **0-byte void flags** with ID `2` (`CenterCoordinate`), `3` (`Address`), or `4` (`EntryPoint`). |

> **Important (`wifid` / `SpringBoard` crash guard):** If `0x0002` is omitted completely, `accessoryd` passes `supportedParams = nil` over XPC to `-[EAAccessoryManager destinationSharingStatus:forDestinationUUID:supportedParams:forUUID:]`, which throws `NSInvalidArgumentException` in every subscribed daemon (`wifid`, `SpringBoard`) and resprings the iPhone **[car]**.
>
> `dest_build_status()` therefore always emits `0x0002`:
> - **Success**: `0x0000` (UUID) + `0x0002` group containing void sub-TLV `0x0002` (`CenterCoordinate`) or `0x0004` (`EntryPoint`), **no `0x0001`**.
> - **Failure**: `0x0000` (UUID) + `0x0001` (`00 04 00 01`) + empty `0x0002` (`00 04 00 02`) so `supportedParams` is still a non-nil empty array.

---

## Wireless CarPlay Support

In Wireless CarPlay, `wireless-daemon` owns the iAP2 control session and bridges semantic messages to `libcarplay_hook.so` over loopback TCP:

1. `wireless/daemon/src/control.rs`:
   - Advertises `0x10DA`, `0x10DC`, `0x10DD` in `messages_sent_by_accessory` and `0x10DB` in `messages_received_from_accessory` unless `IAP2_DESTINATION_SHARING=0`.
   - Sets `maps_display_name` (sub-TLV `8`) in `VehicleInformationComponent` from `IAP2_MAPS_DISPLAY_NAME` (falling back to `CP_VEHICLE_DISPLAY_NAME` / factory manufacturer).
   - Accepts inbound `0x10DB` in `Phase::Authenticated` and queues it into `self.semantic`.
2. `hook/framework/hook_framework.c`:
   - `wireless_iap2_receive()` whitelists `case 0x10db:` in `CP_IAP2_CONTROL` so `dispatch_message()` delivers it to `dest_hook.c`.
   - `hook_inject_frame()` routes `dest_hook`'s `0x10DA`, `0x10DC`, and `0x10DD` calls into `semantic_send()`.
3. `wireless/daemon/src/receiver_control.rs`:
   - Allows `0x10da | 0x10dc | 0x10dd` in `OP_IAP2_POLL` semantic output forwarding to the iPhone.

---

## Hook → Java Bus (`EVT_DESTINATION`)

`dest_hook.c` publishes a non-sticky text frame on `CarplayBus` (`127.0.0.1:19810`):

- **Type**: `EVT_DESTINATION = 0x004A` (`hook/framework/bus_protocol.h`, `CarplayBus.java`)
- **Format**: `key:type:value\n`
  - `uid:s:<uuid>` (if present)
  - `name:s:<display name>` (if present)
  - `lat:s:<%.7f>`
  - `lon:s:<%.7f>`

---

## Java MMI Handoff & CarPlay Settings UI

### Confirmation Popup & Navigation Start

`DestinationSharingModule` (started by `CarPlayApp`) listens for `EVT_DESTINATION` (`0x004A`), validates coordinates (including rejecting `(0.0, 0.0)`), debounces duplicate handoffs (3 s window), and **never** starts guidance without explicit driver confirmation:

1. Opens Audi's stock destination confirmation popup (`3300001`, from `EcallApplicationEvo` / `DestinationPopupHandler`, verified in `US_MU1316_lsd.jar`, `EU_MU1329_lsd.jar`, `CN_MU1003_lsd.jar`, and `CN_MU1404_lsd.jar`) serialized under `popupLock` off the bus thread:
   - `3300016` — destination name (fallback `"Apple Maps"`)
   - `3300017` — coordinates (`"lat, lon"`)
   - `3300019` — `"Apple Maps"`
   - `3300018` — **Start Navigation** button
   - `3300020` — **Cancel** button
   - Captures the original `ButtonListener` on `3300018` and `3300020` via `RgiButtonAccess` before binding a generation-guarded listener, and restores the original listeners on dismiss/error/stop so stock eCall / Audi connect destination popups continue working.
2. If popup `3300001` is unavailable on a unit, falls back to `NaviADBService.showDestinationInMap(lon, lat, name)` (previews pin without auto-starting guidance).
3. On **Start Navigation** (`3300018`), dismisses the popup, restores the stock listeners, and calls `NaviADBService.setDestination(lon, lat, name)` serialized under `NAVI_LOCK` (note Audi's `(longitude, latitude, name)` parameter order).

### Post-Confirmation Screen Behavior & Black-Screen Fix

Because popup `3300001` is a full-screen native Audi modal, opening it revokes `screen` + `mainAudio` from CarPlay and tears down the AirPlay video stream (`_ScreenTearDown`). On dismissal, the MMI returns to screen `3200000` (CarPlay) without re-requesting `screen controller` from iOS, which otherwise leaves a ~13 s black screen **[car]**.

`CarPlaySettingsUi` adds **Apple Maps Destination** under **Cluster & Navigation**:

| Choice | Value | Behavior after driver confirms popup |
|---|---|---|
| **Switch to Audi Nav** *(default)* | `0` (`DEST_SHARING_AUDI_NAV`) | Calls `ConsoleKeyCarPlay.openStockNav(fw)` (invokes the stock `NAV` console key listener, bypassing CarPlay key diversion) after `NaviADBService.setDestination()` to switch straight to native Audi Navigation |
| **Stay in CarPlay** | `1` (`DEST_SHARING_STAY_CARPLAY`) | Immediately calls `ConsoleKeyCarPlay.resumeCarPlayScreen()` (`DSICarplay.requestUI(0)`) if CarPlay was on screen before the popup, avoiding a black screen while `NaviADBService` resolves coordinates, and verifies CarPlay remains active in `finally` |

Cancelling the popup (`3300020`) calls `ConsoleKeyCarPlay.resumeCarPlayScreen()` **only if CarPlay owned the screen before the popup opened**, so cancelling while on Radio/Media/Audi Nav keeps the driver on that screen.

**Persistence & UI IDs** (`CarPlaySettingsUi.java` + `deploy/lang/upmix_lang.py`, all 25 MMI languages):

- Persistence key (`IStorageAccess`, namespace `1009`): `KEY_DEST_SHARING = 1035` (`1027` remains reserved from legacy `KEY_AUDIO_FORMAT`; `1028..1034` belong to `SoundProcessingProfiles`)
- Model ID: `MODEL_DEST_SHARING = 2500524` (`INTERNAL_ID_DEST_SHARING = 2509949`)
- `HMIConnectivityEvoHigh` string slots `1579..1582` (`2501579..2501582`):
  - `TEXT_DEST_SHARING` (`2501579`): `"Apple Maps Destination"`
  - `TEXT_DEST_SHARING_AUDI_NAV` (`2501580`): `"Switch to Audi Nav"`
  - `TEXT_DEST_SHARING_CARPLAY` (`2501581`): `"Stay in CarPlay"`
  - `TEXT_DEST_SHARING_HINT` (`2501582`): `"Choose what happens after accepting a destination shared from Apple Maps"`

---

## Configuration (Environment Variables)

| Variable | Default | Effect |
|---|---|---|
| `IAP2_DESTINATION_SHARING` | enabled | Set to `0`, `no`, `false`, or `off` to disable Destination Sharing (both wired `dest_hook.c` and wireless `wireless-daemon`) |
| `IAP2_MAPS_DISPLAY_NAME` | `"Audi"` (wired) / `CP_VEHICLE_DISPLAY_NAME` (wireless) | Name displayed on the Apple Maps share button in iOS |

---

## Testing & Verification

```bash
# C hook + installer + lang tests (includes ASan/UBSan dest_hook_test)
bash scripts/run_tests.sh

# Java patch compilation + host transport & module tests (includes DestinationSharingTest)
bash scripts/test_java_transports.sh

# Wireless daemon Rust tests (includes Destination Sharing Identification & 0x10DB routing)
cargo test --manifest-path wireless/daemon/Cargo.toml --features software-mfi-test
```
