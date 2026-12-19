<a id="mhi2q-carplay-cluster-integration"></a>

# Wireless CarPlay, Virtual Cockpit maps and 5.1 / 5.1.2 Dolby Atmos for Audi MHI2Q

One M.I.B. installer brings native wireless CarPlay, instrument cluster navigation, multichannel surround audio and MMI touch controls to compatible Audi MHI2Q head units.

- **Wireless CarPlay without a dongle.** Uses the MMI's own Bluetooth and Wi-Fi. Cars with a factory CarPlay USB hub keep wired + wireless; cars with a **charge-only USB port** (no MFi hub) get **wireless-only CarPlay** automatically with no hardware retrofit.
- **Maps, guidance and calls in the Virtual Cockpit & HUD.** Full cluster map (up to 30 fps), 3D turn arrows, lane guidance, album art and phone controls behind the steering wheel — plus windshield directions on HUD-equipped cars.
- **5.1 Spatial Audio, discrete 5.1.2 Dolby Atmos and UpMix.** Native 5.1 on stock external amplifiers, discrete 8-channel **5.1.2 Dolby Atmos** with custom B&O J525 amplifier firmware, stereo UpMix and per-source **Sound processing** profiles.
- **MMI touch cursor, console keys and app presets.** Point, drag and pinch on the touchpad, assign CarPlay actions to `MENU` / `NAV` / `MEDIA` / `TEL` / `RADIO`, and pin CarPlay apps to buttons `1–8`.

<p align="center">
  <img src="assets/gallery/vc_full_map.jpeg" alt="Google Maps fills the Audi Virtual Cockpit, with the next turn above the speedometer" width="840" />
</p>

<p align="center">
  <a href="https://github.com/luka-dev/mib2q-carplay-rgi/releases/latest"><strong>⬇️ Download the latest release</strong></a> ·
  <a href="#requirements">Check compatibility</a> ·
  <a href="#install-with-mib">Install with M.I.B.</a>
</p>

<a id="contents"></a>

- **Features:** [Wireless CarPlay](#wireless-carplay) · [Virtual Cockpit & HUD](#virtual-cockpit-and-hud) · [5.1 / 5.1.2 Audio & UpMix](#audio-and-upmix) · [Calls & App Shortcuts](#calls-and-controls) · [Touchpad & Console Keys](#mmi-touchpad-and-console-buttons)
- **Setup & reference:** [Compatibility](#requirements) · [Charge-only USB](#charge-only-usb) · [5.1.2 Amp Upgrade](#amp-512-upgrade) · [Install](#install-with-mib) · [CarPlay Settings](#mmi-settings) · [Troubleshooting](#logging) · [Uninstall](#uninstall) · [Build & Docs](#build)

<a id="gallery"></a>
<a id="features"></a>
<a id="carplay-on-the-factory-mmi"></a>

## 🚘 What's included

<a id="wireless-carplay"></a>

### 📶 Wireless CarPlay

Pair your iPhone over Bluetooth for the first connection. The MMI's own Wi-Fi carries the CarPlay session while leaving the USB port free, and you can switch back to USB anytime.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/connection.png" alt="MMI CarPlay settings with Wireless CarPlay and USB CarPlay enabled and Car Wi-Fi Internet unchecked" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/connection_manager.png" alt="MMI Connection manager showing the test iPhone with Wi-Fi checked and USB unchecked" width="48%" />
</p>

Enable wireless and USB independently in **CarPlay settings → Connection**. In **Connection manager** (emulator screenshot above), the tick under **Audi smartphone** shows Wi-Fi as active; select the USB row to switch to the cable.

> [!NOTE]
> **Have a charge-only USB port (no MFi hub)?** The installer probes for a hardware MFi chip automatically and enables **wireless-only CarPlay** on hub-less cars — no USB hub retrofit required. Audi Smartphone Interface (CarPlay FEC `00060800`) must still be enabled on the MMI first.
> See [Charge-only USB setup](#charge-only-usb) · [First-time connection](#connect-your-iphone) · [Wireless firmware compatibility](docs/wireless-carplay/README.md#firmware-compatibility)

<a id="virtual-cockpit-and-hud"></a>

### 🗺️ Virtual Cockpit maps and HUD

<p align="center">
  <img src="assets/gallery/vc_rs4_night_nav.jpeg" alt="CarPlay map in the RS4 Virtual Cockpit at night" width="49%" />
  <img src="assets/gallery/maneuver_demo.gif" alt="Turn guidance changing as the car approaches a maneuver" width="42%" />
</p>

- **Cluster map (up to 30 fps).** Shows the CarPlay map even without an active route across Classic, Sport and expanded layouts (**VIEW** switches layout; the steering-wheel roller zooms). Apple Maps can show a separate driving view on the cluster while you use the centre screen. Measured at **29.64 fps** average in a wired car test ([measurements](docs/altscreen-and-video/WIRED_PERFORMANCE_2026-10-21.md)).
- **Turn-by-turn directions & HUD.** Displays 3D turn arrows, roundabout exits, lane guidance and a filling distance bar in the cluster and on the windshield HUD where equipped. Long road names scroll; press **OK** on the left steering-wheel roller to toggle road info vs. arrival time / time remaining.
- **Album art.** Shows the current CarPlay track cover on the Virtual Cockpit media tab.
- **Send destination from Apple Maps to Audi Navigation.** Share a destination from Apple Maps ("Share with Audi") over wired or wireless CarPlay, confirm it on the native MMI popup, and start guidance in factory Audi Navigation. [Destination sharing](docs/cluster-and-rgi/DESTINATION_SHARING.md)

<p align="center">
  <img src="assets/gallery/vc_lane_guidance.jpeg" alt="Recommended lanes below the next turn on the instrument cluster" width="31%" />
  <img src="assets/gallery/hud_roundabout.jpeg" alt="Head-up display showing a roundabout exit" width="31%" />
  <img src="assets/gallery/hud_lane_guidance.jpeg" alt="Head-up display showing a turn with lane guidance" width="31%" />
</p>

**Navigation app support:** Apple Maps, Google Maps and AMap (Gaode, with guidance enabled) send turn data for native cluster and HUD arrows. Tested Waze versions draw guidance inside the map without supplying arrow telemetry. Factory navigation data returns when CarPlay guidance ends. [Full app breakdown](docs/cluster-and-rgi/THIRD_PARTY_NAV_APPS.md)

#### Day and night map views

<p align="center">
  <img src="assets/gallery/vc_day_nav.jpeg" alt="Daytime CarPlay navigation on the instrument cluster" width="46%" />
  <img src="assets/gallery/vc_night_nav.jpeg" alt="Night navigation on the instrument cluster" width="44%" />
</p>

<a id="audio-and-upmix"></a>

### 🔊 Spatial Audio (5.1 / 5.1.2 Dolby Atmos), UpMix and Sound Processing

<p align="center">
  <img src="assets/gallery/spatial_audio_now_playing.jpeg" alt="Apple Music Now Playing on CarPlay showing the Spatial Audio badge (discrete 5.1)" width="48%" />
  <img src="assets/gallery/dolby_atmos_now_playing.jpeg" alt="Apple Music Now Playing on CarPlay showing the Dolby Atmos badge (discrete 5.1.2 on B&O with custom firmware)" width="48%" />
</p>

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/audio.png" alt="MMI CarPlay audio settings showing Spatial Audio enabled with the Dolby icon and UpMix set to Normal" width="48%" />
  <img src="assets/gallery/mmi_dolby_now_playing_drawer.jpeg" alt="Audi MMI expanded Now Playing drawer showing Apple CarPlay with the Dolby Double-D icon during 5.1.2 playback" width="48%" />
</p>

<p align="center">
  <em><strong>Top-left:</strong> <code>Spatial Audio</code> (discrete 5.1 on stock external B&amp;O and Bose amplifiers). <strong>Top-right &amp; bottom-right:</strong> discrete 5.1.2 <strong>Dolby Atmos</strong> (Apple Music <code>Dolby Atmos</code> badge and MMI Double-D indicator) — available <strong>only with a Bang &amp; Olufsen (B&amp;O J525) amplifier running the <a href="#amp-512-upgrade">custom 5.1.2 firmware</a></strong>.</em>
</p>

- **Spatial Audio (5.1 and discrete 5.1.2 Dolby Atmos).** Supported Apple Music Spatial Audio / Dolby Atmos tracks play natively over the buffered stream — **5.1** on stock external amplifiers (B&O / Bose), or full discrete 8-channel **5.1.2** (front, centre, LFE, surround and dedicated A-pillar heights) on upgraded B&O J525 amplifiers. The MMI Now Playing bar and drawer show a live monochrome format badge (**2.0**, **5.1**, or the Dolby Double-D icon for `5.1.2`). Looking for tracks to test it with? Apple Music's [Metal in Spatial Audio](https://music.apple.com/us/playlist/metal-in-spatial-audio/pl.1bb503283a634b8ba0049decf47a59e4) playlist is a great starting point.
- **UpMix for stereo music.** Expands stereo tracks from apps such as Spotify and YouTube Music into multichannel surround (`SCENE` + mask-net DSP), keeping vocals anchored up front while spreading ambience around the cabin — choose **Off**, **Normal** or **Intense** (default: **Intense**, with optional **Height effect** on 5.1.2 systems).
- **Per-source Sound processing profiles.** Configure separate DSP profiles under **Sound → Sound effects → Sound processing** for **General** (Radio, Media, BT), **CarPlay 2.0**, **CarPlay 5.1** and **CarPlay 5.1.2** — switching smoothly between formats without DSP mute dropouts and falling back to **General** automatically on disconnect or non-CarPlay sources.
- **Voice stays clean.** Calls, Siri and navigation prompts keep their normal voice playback.

#### Per-source Sound processing profiles

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/sound_menu.png" alt="Audi MMI Sound: Entertainment menu with Sound effects and CarPlay settings shortcut" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/sound_effects.png" alt="Audi MMI Sound effects menu with Focus and Sound processing" width="48%" />
</p>

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/sound_processing.png" alt="Sound processing profiles list showing General, and CarPlay 2.0, CarPlay 5.1 and CarPlay 5.1.2 with leading 2.0, 5.1 and Dolby Double-D badges" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/sound_processing_general.png" alt="General Sound processing profile with Sound processing switch, Surround level rotary icon and 3D effect" width="48%" />
</p>

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/sound_processing_cp20.png" alt="CarPlay 2.0 Sound processing profile with UpMix, disabled Surround level hint and Height effect" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/sound_processing_cp512.png" alt="CarPlay 5.1.2 Sound processing profile with Height level dropdown (Off, Low, Medium, High)" width="48%" />
</p>

> [!IMPORTANT]
> **Discrete 5.1.2 Dolby Atmos requires custom amplifier firmware.** Stock external B&O and Bose amplifiers support up to 6 channels (`5.1`). To unlock discrete 8-channel `5.1.2`, install the companion custom B&O J525 firmware ([`amp_upgrade_SWUP/`](amp_upgrade_SWUP/README.txt)) through the **Red Engineering Menu** before running the CarPlay installer — see [5.1.2 amplifier firmware upgrade](#amp-512-upgrade).

Cars with the MMI's built-in amplifier play in stereo (**Spatial Audio** and **UpMix** remain visible and greyed out). On external amplifiers, Bose uses an **AudioPilot** toggle while B&O uses a level control, and **Subwoofer** appears on equipped cars.
[Audio documentation](docs/audio/README.md) · [Amplifier compatibility](docs/audio/ODIS_AMP_MAPPING.md#external-amplifier-support)

<a id="calls-and-controls"></a>

### 📞 Calls, App Shortcuts and everyday controls

- **Pin CarPlay apps to buttons `1–8`.** Open **CarPlay settings → Buttons → Assign App to Favorite**, highlight any app from the connected iPhone, and press-and-hold a physical preset button `1–8` to save it with its native icon for one-touch launching.
- **Calls on the Virtual Cockpit phone tab.** Displays caller name and number, timer, recent calls and favourites, with steering-wheel answer/reject/end plus hold, mute, call waiting and keypad dialling (caller photos are not available).
- **Short-press Siri.** Tap the steering-wheel voice button briefly while CarPlay is connected to open Siri (a long press still works).
- **Parking sensors beside CarPlay.** Shows the PDC overlay alongside CarPlay instead of covering the entire screen.
- **Vehicle telemetry, USB reconnection & video pacing.** Sends wheel speed, fuel range, outside temperature and low-fuel warnings to iOS; fixes USB replug hangs; caps main-screen decode and display queues to two commands each on supported firmware ([verified decoder patches](docs/altscreen-and-video/DECODER_QUEUE_PATCH.md)).

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/controls_assign_entry.png" alt="CarPlay settings Controls showing Hold Key for Car Function and Assign App to Favorite" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/assign_app.png" alt="Assign App to Favorite submenu listing CarPlay apps with rounded icons" width="48%" />
</p>

> [!WARNING]
> **Assign App to Favorite list is empty?** On your iPhone, open **Settings → General → CarPlay**, select your Audi, tap **Forget This Car**, and reconnect. iOS needs a fresh CarPlay pairing to populate the app list.

<p align="center">
  <img src="assets/gallery/pdc_over_carplay.jpeg" alt="Front parking sensor overlay beside CarPlay" width="45%" />
  <img src="assets/gallery/cover_art.jpeg" alt="Album cover on the Virtual Cockpit media tab" width="48%" />
</p>

<p align="center">
  <img src="assets/gallery/vc_incoming_call.jpeg" alt="Incoming CarPlay call on the instrument cluster" width="32%" />
  <img src="assets/gallery/vc_call_list.jpeg" alt="Recent calls on the cluster phone tab" width="27%" />
  <img src="assets/gallery/vc_phone_favorites.jpeg" alt="Phone favourites on the cluster" width="33%" />
</p>

<a id="mmi-touch-cursor-on-the-carplay-screen"></a>
<a id="mmi-touchpad-and-console-buttons"></a>

### 👆 MMI touchpad and console buttons

Use the MMI touchpad as a pointer on the CarPlay screen, or remap the console buttons to jump directly to maps, media or phone. The reference setup is the Audi B9 circular touchpad with the 1024 × 480 centre display.

<p align="center">
  <a href="assets/gallery/mmi_touch_cursor_keyboard.mp4"><img src="assets/gallery/mmi_touch_cursor_keyboard.webp" alt="A white ring cursor moving between letters on the CarPlay keyboard" width="35%" /></a>
  <a href="assets/gallery/mmi_carplay_settings/controls.png"><img src="assets/gallery/mmi_carplay_settings/controls.png" alt="MMI Controls menu with Touchpad Mode set to Cursor, Cursor Speed set to Normal and per-key console button assignments" width="61%" /></a>
</p>

- **Point & click:** Slide one finger to aim the open ring cursor without obscuring the target; press the knob to click.
- **Drag & zoom:** Slide two fingers together to pan a map or scroll a list starting at the ring; pinch or spread two fingers to zoom in supported map apps. Turn the knob anytime to return to rotary navigation.
- **Modes & speed:** Under **CarPlay settings → Touchpad**, switch between **Cursor** (`Very Slow` / `Slow` / `Normal` / `Fast`) and **D-pad** swiping. Changes apply immediately. [Hardware and gesture details](docs/reference/MMI_TOUCH_CURSOR.md)

<a id="navmap-media-tel-and-radio"></a>

#### Console button shortcuts

Each console button (`MENU`, `NAV/MAP`, `MEDIA`, `TEL`, `RADIO`) has its own assignment under **CarPlay settings → Buttons**. While your iPhone is connected, a short press opens the assigned CarPlay screen:

| Action | What a short press opens | Default button |
| --- | --- | --- |
| **Off** | Keeps the button's normal Audi function | **MENU** |
| **CarPlay Home** | The CarPlay home screen | — |
| **Maps** | The app guiding your current route, or your default navigation app | **NAV/MAP** |
| **Media App** | The current audio app library (falls back to **Now Playing** if unsupported) | **MEDIA** |
| **Now Playing** | Playback controls for the current track | **RADIO** |
| **Phone** | The **Phone** app, or the active in-call screen | **TEL** |

- **Hold Key for Car Function** *(On by default)*: press and hold any remapped button to perform its normal Audi function (the CarPlay screen opens on release; turn this off for instant press-down response).
- **Tips & upgrades:** If you listen to FM/DAB radio during CarPlay, set **RADIO Key** to **Off** (and optionally **MEDIA Key** to **Now Playing**). Upgrades preserve earlier **Console Keys Open CarPlay** and **RADIO Key Opens Radio** preferences until you change them.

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

   **Wi-Fi settings.** Wireless installs and upgrades set the MMI hotspot to **channel 1** and request **15 dBm** transmit power. Record your previous values under **M.I.B. → Network configuration → WLAN channel** if you want to restore them later. [How the installer applies these settings](docs/build-and-deploy/DEPLOY_AND_RELEASE.md#wi-fi-defaults)

3. **Disconnect your iPhone and insert the card into SD1.** CarPlay must stay disconnected while the installer runs.
4. **Run the installer from the Green Engineering Menu.** Find your car's button combination in the [M.I.B. menu and reboot shortcuts](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki/%22hidden-menus%22---key-combinations), then select **m.i.b. → Advanced Settings → Run Custom Script** (called **Run individual script** on M.I.B. V3.7.1 and older).
5. **Wait for saving to finish.** Keep the card inserted and the iPhone disconnected through the saving countdown. Record any error message before restarting if installation fails.
6. **Let the MMI restart.** The installer requests a clean reboot automatically (if the final screen asks you to reboot manually, use your car's [MMI reboot shortcut](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki/%22hidden-menus%22---key-combinations)).

<a id="connect-your-iphone"></a>
<a id="reboot-and-check"></a>

### 4. Connect your iPhone and verify

**First-time connection:**

- **Wireless:** Enable Bluetooth and Wi-Fi on your iPhone, then pair over Bluetooth and accept the CarPlay prompt. A fresh wireless install normally clears saved CarPlay **and** Bluetooth pairings and enables MMI Wi-Fi hotspot SSID visibility, so re-pair previously connected phones after the reboot. In-place upgrades keep existing pairings and also enable hotspot SSID visibility. While Wireless CarPlay is enabled, Wi-Fi and hotspot visibility are kept on automatically (turn off **Wireless CarPlay** in **CarPlay settings → Connection** first if you want to disable or hide the hotspot).
- **USB:** Plug the iPhone into the MMI's CarPlay USB port and verify **USB CarPlay** is on in **CarPlay settings → Connection**.

**Quick setup check:**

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

Both settings require an external amplifier and active audio processing. [Sound system details](#audio-and-upmix)

### Sound processing profiles (`Sound → Sound effects → Sound processing`)

| Profile | Controls |
| --- | --- |
| **General** | **Sound processing** (`On` / `Off` linear bypass), **Surround level** (`Off..Max` rotary dial) and **3D effect** (`Off / Low / Medium / High`) for Radio, Media, Bluetooth and disconnected CarPlay. |
| **CarPlay 2.0** | **UpMix** (`Off / Normal / Intense`), **Surround level** (auto-disabled while UpMix is active), **Height effect** (`Off / 0 dB / +3 dB / +6 dB` with UpMix on 5.1.2 systems; **3D effect** on 5.1 systems), **Centre balance** and **Rear balance** (`-3 / 0 / +3 dB`, active with UpMix). |
| **CarPlay 5.1** | **Surround level** (`Off..Max` rotary dial), **Height effect** (`Off / 0 dB / +3 dB / +6 dB` on 5.1.2 systems; **3D effect** on 5.1 systems), **Centre management** (On by default on upgraded 5.1.2 systems), **Centre balance** and **Rear balance** (`-3 / 0 / +3 dB`). |
| **CarPlay 5.1.2** *(5.1.2 systems)* | Amplifier height trim locked at `0 dB`; **Height bass management** (`<450 Hz → door woofers`, On/Off), **Centre management** (On by default on upgraded 5.1.2 systems), **Centre balance** and **Rear balance** (`-3 / 0 / +3 dB`) for native Dolby Atmos `5.1.2`. |

[Centre management](docs/audio/DISCRETE_5_1_ROUTING.md#centre-management) blends some of the front left and right channels into the centre. It can bring voices closer to the middle and narrow the front stage. Switch it off separately in each profile for isolated channel tests. Stereo and stock six-channel systems are unaffected.

### Cluster & Navigation

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/cluster_navigation.png" alt="MMI CarPlay settings Cluster and Navigation options including Preview Timing" width="56%" />
</p>

| Setting | What it does |
| --- | --- |
| **Maps on Cluster** — On / Off | Shows or hides the CarPlay map. Reconnect the iPhone if the map was unavailable when the session started. |
| **Maneuver Cards Position** — Left / Center / Right | Moves the phone's turn cards and ETA on the cluster map live. Available with **Maps on Cluster**. |
| **Apple Maps View** — Complementary / Synchronized | Shows route overview on one screen and detailed view on the other (**Complementary**, default), or detailed view on both screens (**Synchronized**). Applies on the next CarPlay session. Available with **Maps on Cluster**. |
| **Cluster Scale** — Standard (1440x542) / Medium (1792x672) / Compact (1920x720) | Renders the cluster map at higher resolution and downscales onto the 1440x542 panel with an 8-tap RGSS + CAS shader for more map area. Applies on the next CarPlay session. Available with **Maps on Cluster**. |
| **Route Guidance** — On / Off | Shows or hides the car's turn arrows in the cluster and HUD immediately. |
| **Map Cards during Guidance** — Hidden / Shown | Shows or hides the phone's turn cards alongside the car's own arrows. Available with **Maps on Cluster** and **Route Guidance**. |
| **Guidance Maneuver Preview** — Always next maneuver / Follow road when far / Hidden | Controls whether distant turns show immediately, as a straight-ahead arrow, or stay hidden until near (status bar text and left steering-wheel roller keep working). Available with **Route Guidance**. |
| **Preview Timing** — Early / Medium / Late | Distance threshold before a turn switches to the maneuver: Early (1500 m city / 3000 m highway), Medium (750 m / 2000 m) or Late (350 m / 1600 m). Available with **Follow road when far** or **Hidden**. |
| **Apple Maps Destination** — Switch to Audi Nav / Stay in CarPlay | Chooses whether accepting a destination shared from Apple Maps switches the centre screen to factory Audi Navigation (default) or stays in CarPlay. |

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
