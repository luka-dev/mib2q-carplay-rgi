<a id="mhi2q-carplay-cluster-integration"></a>

# Wireless CarPlay for Audi MHI2Q

Keep the map in the Virtual Cockpit and control CarPlay with the factory touchpad and buttons. External amplifiers support 5.1 surround sound, with discrete 5.1.2 Dolby Atmos available on upgraded B&O systems.

<p align="center">
  <a href="assets/gallery/vc_full_map.jpeg"><img src="assets/gallery/vc_full_map.jpeg" alt="Google Maps across the Audi Virtual Cockpit with the next turn beside the speedometer" width="100%" /></a>
</p>

<p align="center">
  <a href="#requirements"><strong>Check compatibility</strong></a> ·
  <a href="https://github.com/luka-dev/mib2q-carplay-rgi/releases/latest"><strong>Download the latest release</strong></a> ·
  <a href="#installation"><strong>Installation guide</strong></a>
</p>

<a id="contents"></a>

[Wireless CarPlay](#wireless-carplay) · [Maps & HUD](#virtual-cockpit-and-hud) · [Surround sound & Dolby Atmos](#audio-and-upmix) · [App shortcuts](#calls-and-controls) · [Touchpad & buttons](#mmi-touchpad-and-console-buttons)

[Charge-only USB](#charge-only-usb) · [Amplifier upgrade](#amp-512-upgrade) · [MMI settings](#mmi-settings) · [Troubleshooting](#logging) · [Uninstall](#uninstall) · [Build & docs](#build)

<a id="gallery"></a>
<a id="features"></a>
<a id="carplay-on-the-factory-mmi"></a>

## What's included

<a id="wireless-carplay"></a>

### 📶 Wireless CarPlay

Pair your iPhone over Bluetooth. The MMI uses its own Wi-Fi for CarPlay, leaving the USB port free. No dongle is required.

- **Factory CarPlay USB hub** — use a cable or Wi-Fi. You can enable each connection independently under **CarPlay settings → Connection**.
- **Charge-only USB port** — the installer detects the missing MFi chip and sets up wireless-only CarPlay on compatible units. Audi Smartphone Interface still needs to be enabled. [Check the requirements](#charge-only-usb)

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/connection_manager.png" alt="Connection manager with the iPhone Wi-Fi row ticked and the USB row unticked" width="70%" />
  <br /><em>In Connection manager, the tick beside the Wi-Fi icon confirms a wireless session.</em>
</p>

[Pair your iPhone](#connect-your-iphone) · [Wireless firmware compatibility](docs/wireless-carplay/README.md#firmware-compatibility)

<a id="virtual-cockpit-and-hud"></a>

### 🗺️ Virtual Cockpit maps and HUD

**Keep the map behind the wheel** while you use another app on the centre screen. Press **VIEW** to change the cluster layout and turn the steering-wheel roller to zoom. The map can stay visible without an active route. Both wired and wireless connections request up to 30 FPS by default. [Wired measurements](docs/altscreen-and-video/WIRED_PERFORMANCE_2026-10-21.md)

**Follow the next turn** with 3D arrows, lane guidance, roundabout exits and a distance bar. On cars with a head-up display, directions also appear on the windscreen. Press the left steering-wheel roller to switch between road details and arrival information.

<p align="center">
  <img src="assets/gallery/vc_lane_guidance.jpeg" alt="Virtual Cockpit highlighting the recommended lanes below the turn arrow" width="35%" />
  <img src="assets/gallery/hud_lane_guidance.jpeg" alt="Head-up display projecting a turn arrow and lane guidance onto the windscreen" width="35%" />
  <br /><em>Lane guidance in the Virtual Cockpit and on the head-up display.</em>
</p>

Apple Maps, Google Maps and AMap (Gaode) can supply turn data. The Waze versions tested draw directions inside the map without sending separate arrows to the car. Audi guidance returns when CarPlay guidance ends.

<a id="day-and-night-map-views"></a>

[Map settings](#cluster-map-settings) · [Day view](assets/gallery/vc_day_nav.jpeg) · [Night view](assets/gallery/vc_night_nav.jpeg) · [Turn animation](assets/gallery/maneuver_demo.gif) · [App support](docs/cluster-and-rgi/THIRD_PARTY_NAV_APPS.md)

<a id="apple-maps-destination"></a>

#### Send a destination to Audi Navigation

In Apple Maps, choose **Share with Audi** and confirm the destination on the MMI. Under **CarPlay settings → Cluster & Navigation → Apple Maps Destination**, choose **Switch to Audi Nav** to open the factory map or **Stay in CarPlay** to keep CarPlay on the centre screen while Audi guides you. This works over USB and Wi-Fi on cars with Audi Navigation. [Destination sharing guide](docs/cluster-and-rgi/DESTINATION_SHARING.md)

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/apple_maps_destination.png" alt="Apple Maps Destination set to Switch to Audi Nav in CarPlay settings" width="70%" />
</p>

<a id="audio-and-upmix"></a>

### 🔊 Stereo UpMix, 5.1 and Dolby Atmos

The music source determines which sound profile the MMI uses. The amplifier determines which speakers and controls are available.

| Audio from the iPhone | What you can hear |
| --- | --- |
| **Stereo · 2.0** | Choose **Off**, **Normal** or **Intense** for UpMix on an external amplifier. SCENE and MaskNet process stereo music only. The built-in MMI amplifier plays stereo. |
| **Native 5.1** | Stock external B&O and Bose amplifiers play six discrete channels. An upgraded B&O system can also create a height pair with **Height effect**. |
| **Native 5.1.2 · Dolby Atmos** | A compatible B&O J525 with the [5.1.2 firmware upgrade](#amp-512-upgrade) plays eight discrete channels, including the two A-pillar height channels. |

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/sound_processing.png" alt="Sound processing menu listing General, CarPlay 2.0, CarPlay 5.1 and CarPlay 5.1.2" width="48%" />
  <img src="assets/gallery/mmi_dolby_now_playing_drawer.jpeg" alt="Audi Now Playing drawer with the Dolby Double-D icon beside Apple CarPlay" width="48%" />
  <br /><em>Sound profiles on an upgraded B&amp;O system and the Dolby indicator during 5.1.2 playback.</em>
</p>

<a id="per-source-sound-processing-profiles"></a>

Open **Sound → Sound effects → Sound processing** to adjust each [sound profile](#sound-profiles) independently. On upgraded B&O systems, **Centre management** mixes part of the front pair into the centre speaker for native 5.1 and 5.1.2. Both profiles default to **On**. Calls, Siri and navigation prompts use their own audio routes. The **General** profile covers radio, Bluetooth and other Audi sources.

[Amplifier compatibility](docs/audio/ODIS_AMP_MAPPING.md#external-amplifier-support) · [Audio guide](docs/audio/README.md) · [Apple Music test playlist](https://music.apple.com/us/playlist/metal-in-spatial-audio/pl.1bb503283a634b8ba0049decf47a59e4)

<a id="calls-and-controls"></a>

### 📞 App shortcuts, calls and parking

**Pin an app to buttons 1–8.** Connect your iPhone, open **CarPlay settings → Buttons → Assign App to Favorite**, highlight an app and hold a physical preset button. A short press launches the saved app.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/assign_app.png" alt="Assign App to Favorite list with Messages highlighted" width="48%" />
  <img src="assets/gallery/pdc_over_carplay.jpeg" alt="Parking sensor display beside the CarPlay music screen" width="48%" />
</p>

- **Phone** — answer or end calls from the steering wheel. The Virtual Cockpit shows [incoming calls](assets/gallery/vc_incoming_call.jpeg), recent calls and favourites. You can also mute, hold or switch calls and use the keypad.
- **Siri** — tap the steering-wheel voice button or use a long press.
- **Media** — see [album artwork](assets/gallery/cover_art.jpeg) on the Virtual Cockpit media tab.
- **Parking** — keep CarPlay visible alongside the parking sensor display.

[Empty app list or connection problems?](#logging) · [Vehicle data](docs/connect-and-usb/VEHICLE_DATA_TO_PHONE.md) · [Video pacing](docs/altscreen-and-video/DECODER_QUEUE_PATCH.md)

<a id="mmi-touch-cursor-on-the-carplay-screen"></a>
<a id="mmi-touchpad-and-console-buttons"></a>

### 👆 MMI touchpad and console buttons

Open **CarPlay settings → Touchpad** on the MMI and choose **Cursor** for a pointer or **D-pad** for directional swipes. In Cursor mode, slide one finger to aim the ring and press the knob to click. Use two fingers to pan or scroll, or pinch to zoom in supported apps. Turn the knob to return to rotary navigation.

[Watch the touchpad demo](assets/gallery/mmi_touch_cursor_keyboard.mp4) · [Gestures and compatible hardware](docs/reference/MMI_TOUCH_CURSOR.md)

<a id="navmap-media-tel-and-radio"></a>

#### Console button shortcuts

Each console button (`MENU`, `NAV/MAP`, `MEDIA`, `TEL`, `RADIO`) has its own assignment under **CarPlay settings → Buttons**. While your iPhone is connected, a short press opens the assigned CarPlay screen.

| Action | What a short press opens | Default button |
| --- | --- | --- |
| **Off** | Keeps the button's normal Audi function | **MENU** |
| **CarPlay Home** | The CarPlay home screen | — |
| **Maps** | The app guiding your current route, or your default navigation app | **NAV/MAP** |
| **Media App** | The current audio app library (falls back to **Now Playing** if unsupported) | **MEDIA** |
| **Now Playing** | Playback controls for the current track | **RADIO** |
| **Phone** | The **Phone** app, or the active in-call screen | **TEL** |

- **Hold Key for Car Function** is on by default. Hold a remapped button for its normal Audi function or release it after a short press to open CarPlay. Turn this setting off for an immediate response on press.
- **FM/DAB radio** — set **RADIO Key** to **Off** to keep the factory radio shortcut. Upgrades preserve earlier **Console Keys Open CarPlay** and **RADIO Key Opens Radio** preferences until you change them.

<a id="installation"></a>
<a id="deployment"></a>

## 📦 Installation

**Use at your own risk.** This mod modifies MMI system software. The installer backs up replaced system files, but backups do not guarantee recovery from a failed install. The authors are not responsible for damage, bricked units or warranty issues.

> [!WARNING]
> **Verify your MMI software version first and remove any other CarPlay mods beforehand.**
> **Uninstall the CarPlay mod before updating the MMI firmware.** Reinstall it after the update. If the installer or uninstaller reports a stock backup mismatch, keep the backups and verify the installed firmware before attempting recovery. Restoring files from a different firmware version can prevent the MMI from starting.

> Installing on older or incompatible firmware — or on top of conflicting CarPlay mods — can leave the MMI stuck on the Audi logo. If your MMI gets stuck after installation, follow the [rescue card guide](rescue_MoreIncredibleBash/README.md).

<a id="requirements"></a>

### 1. Check compatibility

This package is built for **Audi MHI2Q**. Check both your equipment and your full MMI firmware version before starting:

| Feature | Required equipment & prerequisites |
| --- | --- |
| **Wireless CarPlay** | Compatible MHI2Q firmware, CarPlay FEC (`00060800`) and 5F CarPlay / USB=`iPod` coding enabled. Works with a factory CarPlay USB hub (wired + wireless) or a **charge-only USB port without an MFi chip** (wireless-only). [Charge-only USB](#charge-only-usb) · [Checked firmware](docs/wireless-carplay/README.md#firmware-compatibility) |
| **Virtual Cockpit & HUD** | Compatible Audi Virtual Cockpit (the G24 cluster lacks the map layout). Windshield arrows also require a factory HUD. |
| **5.1 / 5.1.2 & UpMix** | External amplifier (B&O or Bose) for `5.1` and stereo UpMix. Discrete `5.1.2` Dolby Atmos requires flashing the custom B&O J525 firmware via the **Red Engineering Menu** ([instructions](#amp-512-upgrade)). Built-in MMI amplifiers play in stereo. |

| Region | Firmware trains recognised by the installer |
| --- | --- |
| **US** — North America | `MHI2Q_US_AUG22_P5087`, `MHI2Q_US_AUG22_P5145` |
| **ER** — Europe / RoW | `MHI2Q_ER_AUG22_P5092`, `MHI2Q_ER_AUG22_P5152` |
| **JP** — Japan | `MHI2Q_JP_AUG22_P1017` |
| **CN** — China | `MHI2Q_CN_AUG22_K1004`, `MHI2Q_CN_AUG22_P1301`, `MHI2Q_CN_AUG22_P1404` |

On an unlisted Audi MHI2Q train, the first run stops with a warning; running the script a second time before rebooting proceeds at your own risk (binary patches still verify target files and skip mismatched components). A readable Audi MHI2Q firmware ID is always required.

### 2. Optional preparation (before installing CarPlay)

Skip straight to [Step 3 — Install with M.I.B.](#install-with-mib) if your car already has factory Audi Smartphone Interface enabled and you are keeping stock amplifier firmware.

<a id="charge-only-usb"></a>

#### Option A: Charge-only USB port or missing CarPlay FEC (Wireless-only CarPlay)

Cars with a **charge-only USB port** lack the factory CarPlay USB hub and its hardware MFi chip, so wired CarPlay cannot work over USB. During installation, this package probes the MMI for a hardware MFi chip automatically:

- **Factory CarPlay USB hub present:** keeps your stock hardware MFi chip untouched (wired + wireless).
- **No MFi hub (charge-only USB):** automatically installs a bundled file-backed MFi identity for **wireless-only CarPlay** while the USB port continues charging your phone (advanced users can override it via `mod/mfi/certificate.p7b` and `mod/mfi/identity.pk8` on the SD card).
- **CarPlay FEC (`00060800`) and USB=`iPod` coding required:** Audi Smartphone Interface, CarPlay coding and 5F byte 19 USB configuration = `iPod` must all be enabled; otherwise authentication succeeds but stock Smartphone Integrator refuses to launch CarPlay (even over Wi-Fi). If factory FEC `00060800` is already valid and only CarPlay or USB coding is off (`USB_FULL` / `CHARGING_ONLY` / `OFF`), GEM → **M.I.B.** → **patch_unit_aio** → **carplay_activation** → **CarPlay & Android Auto activation** writes the coding without flashing `PATCH AIO` (you can ignore the static `"AIO Patch function has to be run 1st!"` text on that screen when factory FEC `00060800` is already active).

**Enabling CarPlay FEC with the M.I.B. AIO patch:**

1. **Note your exact MMI firmware train** from MMI **Version information** or the Red Engineering Menu (for example `MHI2Q_ER_AUG22_P5092` or `MHI2Q_US_AUG22_P5087`).
2. **Prepare an M.I.B. SD card** following the [M.I.B. setup and SD card guide](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki/Prepare-M.I.B-SD-card-&-install-M.I.B).
3. **Add the patch folder for your train.** Download `20230926_M.I.B_Patches.7z` from [mibvault.com (MHI2 - HARMAN)](https://mibvault.com/files/MHI2%20-%20HARMAN), extract the matching pre-patched `ifs-root-stage2` folder for your exact train, and place it under `/patches/` on the SD card (for example `/patches/MHI2Q_ER_AUG22_P5092_MU1329_PATCH`).
4. **Run `PATCH AIO` in the Green Engineering Menu (GEM).** Insert the card into **SD1**, open GEM → **M.I.B.** → **patch_unit_aio** (`PATCH AIO`) → **PATCH NOW: Patch | add FECs | enable CP/AA coding | and more**. M.I.B. backs up the unit, enables CarPlay/Android Auto coding, flashes patched `ifs-root-stage2`, adds FEC `00060800`, and reboots the MMI. Keep stable power connected and **never** press Back or remove the SD card while flashing.
5. **Confirm FEC activation.** After reboot, verify **Audi smartphone interface** appears in the MMI menu (and `00060800` is listed as valid under Red Engineering Menu → **FEC/SWaP**), then proceed to [Step 3 — Install with M.I.B.](#install-with-mib).

[M.I.B. project](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash) · [M.I.B. menu structure](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki/M.I.B-MENU-STRUCTURE) · [File-backed MFi technical details](docs/wireless-carplay/FILE_MFI.md)

<a id="amp-512-upgrade"></a>

#### Option B: Discrete 5.1.2 Dolby Atmos — custom B&O J525 amplifier firmware

Stock external B&O and Bose amplifiers are limited to 6 discrete channels (`5.1`). To unlock discrete 8-channel **5.1.2 Dolby Atmos** (separate overhead A-pillar height channels, `Height effect`, and the **CarPlay 5.1.2** Sound processing profile), flash the custom amplifier firmware from [`amp_upgrade_SWUP/`](amp_upgrade_SWUP/README.txt) through the **Red Engineering Menu**:

| SWDL device | Part number / ID | Supported vehicles & hardware |
| --- | --- | --- |
| `AMP16bAPN` | `8W0 035 465` / `PA00003` | B9 A4 / A5 / S4 / S5 / RS5 (`H10`, `H11`) |
| `AMP16qAPN` | `80A 035 223 A` / `AD602` | Q5 / SQ5 (`H02`–`H06`) |

1. **Prepare a FAT32 SD card.** Copy the contents of [`amp_upgrade_SWUP/`](amp_upgrade_SWUP/README.txt) directly to the root of a FAT32 SD card (`metainfo2.txt`, `AMP16bAPN/`, `AMP16qAPN/`, `common/`).
2. **Start a Standard update in the Red Engineering Menu.** Insert the SD card into **SD1**, open **Red Engineering Menu → Update → SD1 → Standard**, and let the MMI decide which amplifier modules need updating. The package is scoped exclusively to `AMP16bAPN` and `AMP16qAPN` (`ExclusiveUpdate`), and letting the MMI choose automatically updates **AMP Bootloader** as well if yours is outdated.
3. **Wait for completion.** Keep stable battery power connected and do not interrupt flashing until the update finishes and the MMI reboots.
4. **Run the CarPlay M.I.B. installer.** The SWUP package writes the `/HBpersistence/SWDL/amp_512` marker on RCC. Running [Step 3 — Install with M.I.B.](#install-with-mib) afterward automatically detects the upgraded amplifier, switches `deva-ctrl-qc.so` and `Speaker_cal.acdb` to 8-channel TDM, and activates `AUDIO_AMP_MODE=external_512`.

> [!NOTE]
> **Already on firmware `0420`?** If **Standard** marks `AMP Application` as `N/A`, enable User-Defined SWDL in M.I.B. / GEM and run **Update → SD1 → User-Defined** instead — select **AMP Application**, and leave any module the MMI already flagged for update enabled.

**Rollback to stock `0420`:** Flash [`amp_rollback_SWUP/`](amp_rollback_SWUP/README.txt) through the Red Engineering Menu the same way (using **User-Defined → AMP Application** if Standard skips matching version `0420`), then re-run [Step 3 — Install with M.I.B.](#install-with-mib) to restore 6-channel `5.1`.

<a id="install-with-mib"></a>

### 3. Install with M.I.B.

Use an SD card with M.I.B. installed and access to the Green Engineering Menu ([M.I.B. setup instructions](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash)).

Download the prepared `install_*.zip` from **Assets** on the [latest release](https://github.com/luka-dev/mib2q-carplay-rgi/releases/latest) (the separate **Source code** archive is for development).

1. **Unzip `install_*.zip`** on your computer — it contains a `mod` folder directly inside.
2. **Copy that `mod` folder to the root of your M.I.B. SD card**, alongside `apps` and `esd`. Merge folders and replace matching files if prompted, keeping all files inside `carplay` together:

   ```text
   M.I.B. SD card/
   ├── apps/                 <- already on the card
   ├── esd/                  <- already on the card
   └── mod/
       ├── custom.sh         <- copy from the ZIP, replacing any existing file
       ├── command.sh        <- copy from the ZIP, replacing any existing file
       └── carplay/          <- copy this folder with all its contents
   ```

   Make sure `custom.sh` sits directly inside `mod/` on the SD card root.

   **Wi-Fi settings.** Wireless installs and upgrades request **channel 1** and **15 dBm** transmit power. The installer skips both settings if it cannot read the previous values or the required tools are unavailable. Record your previous values under **M.I.B. → Network configuration → WLAN channel** if you want to restore them later. [How the installer applies these settings](docs/build-and-deploy/DEPLOY_AND_RELEASE.md#wi-fi-defaults)

3. **Disconnect your iPhone and insert the card into SD1.** CarPlay must stay disconnected while the installer runs.
4. **Run the installer from the Green Engineering Menu.** Find your car's button combination in the [M.I.B. menu and reboot shortcuts](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki/%22hidden-menus%22---key-combinations), then select **m.i.b. → Advanced Settings → Run Custom Script** (called **Run individual script** on M.I.B. V3.7.1 and older).
5. **Wait for saving to finish.** Keep the card inserted and the iPhone disconnected through the saving countdown. Record any error message before restarting if installation fails.
6. **Let the MMI restart.** The installer requests a clean reboot automatically (if the final screen asks you to reboot manually, use your car's [MMI reboot shortcut](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki/%22hidden-menus%22---key-combinations)).

<a id="connect-your-iphone"></a>
<a id="reboot-and-check"></a>

### 4. Connect your iPhone and verify

**First-time connection**

- **Wireless:** Enable Bluetooth and Wi-Fi on your iPhone, then pair over Bluetooth and accept the CarPlay prompt. A fresh wireless install normally clears saved CarPlay **and** Bluetooth pairings and enables MMI Wi-Fi hotspot SSID visibility, so re-pair previously connected phones after the reboot. In-place upgrades keep existing pairings and also enable hotspot SSID visibility. While Wireless CarPlay is enabled, Wi-Fi and hotspot visibility are kept on automatically (turn off **Wireless CarPlay** in **CarPlay settings → Connection** first if you want to disable or hide the hotspot).
- **USB:** Plug the iPhone into the MMI's CarPlay USB port and verify **USB CarPlay** is on in **CarPlay settings → Connection**.

**Quick setup check**

- **Wireless:** Unplug USB, open CarPlay, and confirm your iPhone's **Wi-Fi** row is ticked under **Settings → Connection manager → Audi smartphone**.
- **Virtual Cockpit & HUD:** Start a route in Apple Maps and open the cluster's navigation view — check for the next turn beside the map (and on the windshield if equipped with a HUD).
- **Audio:** On an external amplifier, toggle **UpMix** (`Off` ↔ `Normal`) during a stereo track. For native `5.1` / `5.1.2`, enable **Spatial Audio**, reconnect the iPhone, and play a Dolby Atmos track in Apple Music.

<a id="uninstall"></a>

### 5. Uninstall

1. Disconnect your iPhone.
2. Download `uninstall_*.zip` from the release, unzip it, and copy its `mod` folder to the root of your M.I.B. SD card (replacing `custom.sh` and `command.sh`).
3. Insert the card into **SD1** and run **m.i.b. → Advanced Settings → Run Custom Script** (or **Run individual script**) in the Green Engineering Menu.
4. Wait for saving to finish and for `DONE (uninstall). Reboot the HU.` to appear, then restart the MMI.

The uninstaller restores saved system files and removes files added by this mod. The saved hotspot channel and transmit power remain in the MMI. To restore your previous values, open **M.I.B. → Network configuration → WLAN channel**, set both sliders, save and reboot. M.I.B.'s conflicting `NavActiveIgnore` add-on is removed during installation and is not restored by uninstalling. [Installer details](docs/build-and-deploy/DEPLOY_AND_RELEASE.md#-the-mib-sd-install)

<a id="mmi-settings"></a>

## ⚙️ CarPlay settings

Open **Sound → CarPlay settings**, or go to **Main Menu → Settings → Connection manager**, highlight **Audi smartphone interface**, push the rotary knob **right** and select **CarPlay settings**. The menu is accessible even when no iPhone is connected.

### Connection

| Setting | What it does |
| --- | --- |
| **Wireless CarPlay** | Allows the iPhone to connect over Wi-Fi on compatible installations. On by default. |
| **USB CarPlay** | Allows wired CarPlay. Turn off to charge over USB while staying on wireless CarPlay. On by default. |
| **Car Wi-Fi Internet** | Lets the iPhone use the car's SIM over CarPlay Wi-Fi. Off by default so the iPhone uses its own cellular data (and suppresses the MMI's unsolicited *"No data connection, please insert SIM card"* hotspot popup on SIM-less cars). Available when Wireless CarPlay is enabled. |

### Audio

| Setting | What it does |
| --- | --- |
| **Spatial Audio** — On / Off | Enables multichannel playback (`5.1`, or discrete `5.1.2` Dolby Atmos on upgraded B&O J525 amplifiers) in supported apps. Reconnect the iPhone after changing. |
| **UpMix** — Off / Normal / Intense | Adjusts stereo-to-surround upmixing live while music plays. |

Both settings require an external amplifier and active audio processing. The built-in amplifier leaves them greyed out. **Intense** is the default UpMix level. [Sound system details](#audio-and-upmix)

<a id="sound-profiles"></a>

### Sound processing profiles (`Sound → Sound effects → Sound processing`)

| Profile | Controls |
| --- | --- |
| **General** | **Sound processing** (`On` / `Off` linear bypass), **Surround level** (`Off..Max` rotary dial) and **3D effect** (`Off / Low / Medium / High`) for Radio, Media, Bluetooth and disconnected CarPlay. |
| **CarPlay 2.0** | **UpMix** (`Off / Normal / Intense`), **Surround level** (auto-disabled while UpMix is active), **Height effect** (`Off / 0 dB / +3 dB / +6 dB` with UpMix on 5.1.2 systems; **3D effect** on 5.1 systems), **Centre balance** and **Rear balance** (`-3 / 0 / +3 dB`, active with UpMix). |
| **CarPlay 5.1** | **Surround level** (`Off..Max` rotary dial), **Height effect** (`Off / 0 dB / +3 dB / +6 dB` on 5.1.2 systems; **3D effect** on 5.1 systems), **Centre management** (On by default on upgraded 5.1.2 systems), **Centre balance** and **Rear balance** (`-3 / 0 / +3 dB`). |
| **CarPlay 5.1.2** *(upgraded B&O)* | **Height bass management** and **Centre management** (both on by default), plus **Centre balance** and **Rear balance** (−3 / 0 / +3 dB). The amplifier’s height trim stays at 0 dB. |

[Centre management](docs/audio/DISCRETE_5_1_ROUTING.md#centre-management) blends some of the front left and right channels into the centre. It can bring voices closer to the middle and narrow the front stage. Switch it off separately in each profile for isolated channel tests. Stereo and stock six-channel systems are unaffected.

**Height bass management** adds a low-pass copy of the two height signals to the front left and right channels using a 450 Hz filter. The original height channels stay intact.

<a id="cluster-map-settings"></a>

### Cluster & Navigation

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/apple_maps_view.png" alt="Apple Maps View set to Complementary, showing the two-screen guidance hint" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/cluster_scale.png" alt="Cluster Scale set to Standard at 1440 × 542 with a reconnect reminder" width="48%" />
  <br /><em>Enable Maps on Cluster to change Apple Maps View and Cluster Scale. Reconnect CarPlay to apply either change.</em>
</p>

| Setting | What it does |
| --- | --- |
| **Maps on Cluster** — On / Off | Shows or hides the CarPlay map. Reconnect the iPhone if the map was unavailable when the session started. |
| **Maneuver Cards Position** — Left / Center / Right | Moves the phone's turn cards and ETA on the cluster map live. Available with **Maps on Cluster**. |
| **Apple Maps View** — Complementary / Synchronized | Choose an overview on one screen and detailed guidance on the other (**Complementary**, default), or request detailed guidance on both screens (**Synchronized**). |
| **Cluster Scale** — Standard / Medium / Compact | Requests a map stream at 1440 × 542, 1792 × 672 or 1920 × 720 respectively. The MMI scales the higher resolutions to fit the same 1440 × 542 display. |
| **Route Guidance** — On / Off | Shows or hides the car's turn arrows in the cluster and HUD immediately. |
| **Map Cards during Guidance** — Hidden / Shown | Shows or hides the phone's turn cards alongside the car's own arrows. Available with **Maps on Cluster** and **Route Guidance**. |
| **Guidance Maneuver Preview** — Always next maneuver / Follow road when far / Hidden | Controls whether distant turns show immediately, as a straight-ahead arrow, or stay hidden until near (status bar text and left steering-wheel roller keep working). Available with **Route Guidance**. |
| **Preview Timing** — Early / Medium / Late | Distance threshold before a turn switches to the maneuver: Early (1500 m city / 3000 m highway), Medium (750 m / 2000 m) or Late (350 m / 1600 m). Available with **Follow road when far** or **Hidden**. |
| **Apple Maps Destination** — Switch to Audi Nav / Stay in CarPlay | After you [share a destination](#apple-maps-destination) and confirm it, open Audi Navigation (default) or return to CarPlay if it was already on screen. |

### Touchpad

| Setting | What it does |
| --- | --- |
| **Touchpad Mode** — Cursor / D-pad | Switches between the open ring pointer and directional swipes. |
| **Cursor Speed** — Very Slow / Slow / Normal / Fast | Adjusts pointer speed in Cursor mode. |

### Buttons

| Setting | What it does |
| --- | --- |
| **MENU / NAV / MEDIA / TEL / RADIO Key** | Sets which CarPlay screen a short press opens while CarPlay is connected (`Off` keeps the Audi function). [Button assignments](#navmap-media-tel-and-radio) |
| **Hold Key for Car Function** — On / Off | Press and hold a remapped key to use its normal Audi function. On by default. |
| **Assign App to Favorite** | Lists CarPlay apps from the connected iPhone; highlight an app and press-and-hold preset button `1–8` to pin it. |

All touchpad and button changes apply immediately.

<a id="logging"></a>

## 📝 Troubleshooting and logs

| What you see | What to check |
| --- | --- |
| **CarPlay works over USB, but no Wi-Fi row appears** | Confirm your firmware passes [wireless checks](docs/wireless-carplay/README.md#firmware-compatibility), verify **CarPlay settings → Connection → Wireless CarPlay** is on, and re-pair over Bluetooth. |
| **MMI shows *"No data connection, please insert SIM card"* on a SIM-less car** | Wireless CarPlay requires the MMI Wi-Fi hotspot to stay on (do not disable MMI Wi-Fi). Keep **CarPlay settings → Connection → Car Wi-Fi Internet** **Off** (the default) so the unsolicited hotspot SIM popup is suppressed automatically; explicit Audi connect / Navigation / Phone dialogs remain unchanged. You can also turn off the MMI's own **Data module** in stock Connection manager settings if you never use a SIM. |
| **Car pairs over Bluetooth/Wi-Fi, then ticks and unticks without launching CarPlay** | Check `carplay_wireless.log` and `sloginfo_mmx.txt` (`appFecInfo`). Confirm CarPlay FEC (`00060800`) and 5F CarPlay / USB=`iPod` coding (byte 19 bits 6–7 = `3`) are enabled. Confirmed missing FEC (`carplay=DENIED`) requires M.I.B. `PATCH AIO`; if FEC `00060800` is already valid (`carplay=GRANTED`) and only CarPlay or USB coding is wrong (`USB_FULL` / `CHARGING_ONLY` / `OFF`, or CarPlay bit off with `USB=iPod`), run M.I.B. `patch_unit_aio → carplay_activation → CarPlay & Android Auto activation` (coding only, no flash). [Charge-only USB setup](#charge-only-usb) · [File-backed MFi](docs/wireless-carplay/FILE_MFI.md) |
| **Cluster map appears, but no turn arrows show** | Start a route in Apple Maps or Google Maps and confirm **Route Guidance** is enabled. Maps and turn arrows use separate app feeds. [Navigation app support](docs/cluster-and-rgi/THIRD_PARTY_NAV_APPS.md) |
| **Spatial Audio and UpMix are greyed out** | Built-in MMI amplifiers are stereo-only. On an external amplifier, verify the installer recognised the amp and enabled audio processing. [Audio overview](#audio-and-upmix) |
| **Dolby Atmos plays as 5.1 instead of 5.1.2** | Confirm your B&O J525 amplifier is supported (`AMP16bAPN` / `AMP16qAPN`), flash [`amp_upgrade_SWUP/`](amp_upgrade_SWUP/README.txt) via the Red Engineering Menu, and re-run the CarPlay M.I.B. installer afterward. [5.1.2 amp upgrade](#amp-512-upgrade) |
| **Assign App to Favorite list is empty** | On your iPhone, open **Settings → General → CarPlay**, select your Audi, tap **Forget This Car**, and reconnect so iOS sends the app list on a fresh pairing. |

### Collecting diagnostic logs

Every release includes a separate `logging_*.zip` in **Assets** ([latest release](https://github.com/luka-dev/mib2q-carplay-rgi/releases/latest)):

1. Unzip `logging_*.zip` and copy its `mod` folder to the root of your M.I.B. SD card, replacing the previous scripts.
2. Run it from the same Green Engineering Menu option used for installation — this saves existing logs and enables verbose logging.
3. Reconnect your iPhone and reproduce the issue.
4. Run the logging script again **before restarting the MMI** (restarting clears session logs).
5. Attach the newest numbered folder inside `carplay_logs` on the SD card to your bug report, along with your full MMI firmware version, release package, iPhone model and iOS version.

For SSH commands and detailed diagnostics, see [log collection](docs/build-and-deploy/DEPLOY_AND_RELEASE.md#collecting-logs) and [logging options](docs/build-and-deploy/BUILD_SYSTEM.md#logging-options).

<a id="build"></a>
<a id="manual-install"></a>
<a id="repository-layout"></a>

## 🔧 Build from source

To compile your own installation package, start with the [Build System](docs/build-and-deploy/BUILD_SYSTEM.md) guide. For package contents and manual installation over SSH, see [Deploy and Release](docs/build-and-deploy/DEPLOY_AND_RELEASE.md).

<a id="documentation"></a>

## 📚 Technical documentation

The guides in [`docs/`](docs/README.md) cover implementation, reverse engineering, test results and development notes. Browse the [topic index](docs/README.md#notes-by-topic) for individual guides.

<details>
<summary>Explore the project by topic</summary>

<!-- BEGIN generated:visual-map -->
```mermaid
---
config:
  theme: base
  mindmap:
    padding: 8
    maxNodeWidth: 150
  themeVariables:
    git0: "#354961"
    gitBranchLabel0: "#ffffff"
    cScale0: "#354961"
    cScaleLabel0: "#ffffff"
    cScale1: "#396276"
    cScaleLabel1: "#ffffff"
    cScale2: "#306c63"
    cScaleLabel2: "#ffffff"
    cScale3: "#465c86"
    cScaleLabel3: "#ffffff"
    cScale4: "#4c5e8a"
    cScaleLabel4: "#ffffff"
    cScale5: "#316b78"
    cScaleLabel5: "#ffffff"
    cScale6: "#326e70"
    cScaleLabel6: "#ffffff"
    cScale7: "#46677c"
    cScaleLabel7: "#ffffff"
    cScale8: "#835d45"
    cScaleLabel8: "#ffffff"
    cScale9: "#635983"
    cScaleLabel9: "#ffffff"
    cScale10: "#745e43"
    cScaleLabel10: "#ffffff"
    cScale11: "#765771"
    cScaleLabel11: "#ffffff"
---
mindmap
  root((MHI2Q CarPlay))
    Wireless CarPlay
      Pairing
      Wi-Fi audio
    Audio
      Spatial Audio
      SCENE UpMix
    Virtual Cockpit
      HUD
      Lane guidance
    AltScreen
      Cluster maps
      Video pacing
    USB
      Wired sessions
      Reconnect
    MMI controls
      Touch cursor
      Console keys
    Factory firmware
      AirPlay
      Audio driver
    CarPlay lab
      QNX emulator
      Media tests
    Build & install
      M.I.B. package
      Recovery
    Releases
      Release notes
    Research
      Virtual Cabin
      Dolby Atmos
    Source records
      Vehicle logs
      Audio captures
```
<!-- END generated:visual-map -->

</details>

| Topic | Guide |
| --- | --- |
| Surround sound, UpMix and amplifiers | [Audio](docs/audio/README.md) |
| Turn arrows, lanes, HUD and calls | [Cluster and route guidance](docs/cluster-and-rgi/README.md) |
| Cluster maps, video and steering-wheel input | [AltScreen and video](docs/altscreen-and-video/README.md) |
| Wireless CarPlay and firmware compatibility | [Wireless CarPlay](docs/wireless-carplay/README.md#firmware-compatibility) |
| USB connection and reconnection | [Connect and USB](docs/connect-and-usb/README.md) |
| Emulators and test tools | [CarPlay laboratory](docs/carplay-lab/README.md) |
| Building and installing packages | [Build and deploy](docs/build-and-deploy/README.md) |
| How the components work together | [Architecture](docs/reference/ARCHITECTURE.md) |

Before changing the code, read [known pitfalls](docs/LANDMINES.md).

<a id="help-wanted"></a>

## 🤝 Help wanted

Bug reports, fixes, documentation improvements and test reports from other cars are welcome. Please include your MMI software version and sound system, and describe what worked or failed. The [log collection steps](#logging) help us investigate problems.

<a id="license"></a>

## 📄 License

Project code and documentation are licensed under the GNU General Public License v3.0 or later. Stock firmware, JARs, fonts and other third-party material retain their owners' terms. [License](LICENSE) · [Third-party notices](NOTICE.md)

<a id="references"></a>

## 🔗 References

Thanks for the prior work and knowledge that helped figure this out:

- [EthanArbuckle/iPhone18-3_26.1_23B85_Restore](https://github.com/EthanArbuckle/iPhone18-3_26.1_23B85_Restore)
- [adi961/mib2-android-auto-vc](https://github.com/adi961/mib2-android-auto-vc)
- [OneB1t/VcMOSTRenderMqb](https://github.com/OneB1t/VcMOSTRenderMqb)
- [@fifthBro](https://t.me/fifthBro)
- [xPaiiN](https://github.com/xPaiiN) for telephony magic
- [Matze89x](https://github.com/Matze89x) for actively testing experimental stuff
- [chefranov](https://github.com/chefranov) for OPS background swap

Thanks also to everyone who contributed changes, tested on a car or reported a bug.
