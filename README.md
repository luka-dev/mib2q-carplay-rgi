<a id="mhi2q-carplay-cluster-integration"></a>

# Wireless CarPlay, Virtual Cockpit maps and 5.1.2 Dolby Atmos for Audi MHI2Q

Follow the route in your Virtual Cockpit while the centre screen shows what’s playing. One M.I.B. installer brings wireless CarPlay, cluster navigation, surround sound and touchpad controls to compatible Audi MHI2Q systems.

<p align="center">
  <img src="assets/gallery/vc_full_map.jpeg" alt="Google Maps fills the Audi Virtual Cockpit, with the next turn above the speedometer" width="840" />
</p>

<p align="center">
  <a href="https://github.com/luka-dev/mib2q-carplay-rgi/releases/latest"><strong>⬇️ Download the latest release</strong></a> ·
  <a href="#requirements">Check compatibility</a> ·
  <a href="#install-with-mib">Install with M.I.B.</a>
</p>

- **Wireless CarPlay without a dongle.** Pair over Bluetooth and connect over the MMI’s Wi-Fi. A factory CarPlay USB hub gives you both wired and wireless connections. A **charge-only USB port** works with wireless CarPlay and keeps charging your iPhone.
- **Virtual Cockpit and HUD.** Follow maps at up to **30 fps**, see the next turn and lane on the windscreen with a factory HUD, and take calls from the wheel. You can also send a place from Apple Maps to Audi Navigation.
- **Stereo UpMix, 5.1 Spatial Audio and 5.1.2 Dolby Atmos.** Expand stereo with SCENE UpMix or play native 5.1 on supported external amplifiers. With the optional B&O J525 upgrade, Atmos tracks send two discrete height channels to the A-pillars.
- **MMI touch cursor, console keys and app presets.** Point, drag and pinch on the touchpad, assign CarPlay actions to `MENU` / `NAV` / `MEDIA` / `TEL` / `RADIO`, and pin CarPlay apps to buttons `1–8`.

<a id="contents"></a>

- **Features** · [Wireless CarPlay](#wireless-carplay) · [Virtual Cockpit & HUD](#virtual-cockpit-and-hud) · [5.1 / 5.1.2 Audio & UpMix](#audio-and-upmix) · [Calls & App Shortcuts](#calls-and-controls) · [Touchpad & Console Keys](#mmi-touchpad-and-console-buttons)
- **Setup & reference** · [Which ZIP?](#installation) · [Compatibility](#requirements) · [Charge-only USB](#charge-only-usb) · [5.1.2 Amp Upgrade](#amp-512-upgrade) · [Install](#install-with-mib) · [CarPlay Settings](#mmi-settings) · [Troubleshooting](#logging) · [Uninstall](#uninstall) · [Build & Docs](#build)

<a id="gallery"></a>
<a id="features"></a>
<a id="carplay-on-the-factory-mmi"></a>

## 🚘 What's included

<a id="wireless-carplay"></a>

### 📶 Wireless CarPlay

Pair your iPhone over Bluetooth. Once CarPlay connects, the MMI’s Wi-Fi carries the session. Leave the phone in your pocket or plug it in to charge. If you prefer to stay wireless while charging, turn off **USB CarPlay**.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/connection.png" alt="MMI CarPlay settings with Wireless CarPlay and USB CarPlay enabled and Car Wi-Fi Internet unchecked" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/connection_manager.png" alt="MMI Connection manager showing the test iPhone with Wi-Fi checked and USB unchecked" width="48%" />
</p>

Open **CarPlay settings → Connection** to enable wireless and USB independently. In **Connection manager → Audi smartphone**, the tick shows which connection is active. On cars with a CarPlay USB hub, enable **USB CarPlay** and select the USB row to switch to the cable. [Check the connection in your car](#connect-your-iphone)

> [!NOTE]
> **Have a charge-only USB port (no MFi hub)?** The installer probes for a hardware MFi chip automatically and enables **wireless-only CarPlay** on hub-less cars — no USB hub retrofit required. Audi Smartphone Interface (CarPlay FEC `00060800`) must still be enabled on the MMI first.
> See [Charge-only USB setup](#charge-only-usb) · [First-time connection](#connect-your-iphone) · [Wireless firmware compatibility](docs/wireless-carplay/README.md#firmware-compatibility)

<a id="virtual-cockpit-and-hud"></a>

### 🗺️ Virtual Cockpit maps and HUD

<p align="center">
  <img src="assets/gallery/vc_rs4_night_nav.jpeg" alt="CarPlay map in the RS4 Virtual Cockpit at night" width="49%" />
  <img src="assets/gallery/maneuver_demo.gif" alt="Turn guidance changing as the car approaches a maneuver" width="42%" />
</p>

- **Keep the map in view.** Use Classic, Sport or the expanded map layout. Press **VIEW** to change the layout and turn the left steering-wheel roller to zoom. The map also works without a route. Both USB and Wi-Fi request up to **30 fps**. A [wired test in the car](docs/altscreen-and-video/WIRED_PERFORMANCE_2026-10-21.md) averaged **29.64 fps**.
- **See the next turn.** Follow 3D arrows, roundabout exits, lane guidance and a distance bar in the cluster and on the optional HUD. Long road names scroll. Press **OK** on the left roller to switch between road information and arrival time with time remaining.

<p align="center">
  <img src="assets/gallery/vc_lane_guidance.jpeg" alt="Recommended lanes below the next turn on the instrument cluster" width="31%" />
  <img src="assets/gallery/hud_roundabout.jpeg" alt="Head-up display showing a roundabout exit" width="31%" />
  <img src="assets/gallery/hud_lane_guidance.jpeg" alt="Head-up display showing a turn with lane guidance" width="31%" />
</p>

**Which apps show arrows?** Apple Maps, Google Maps and AMap (Gaode, with guidance enabled) send turn data to Audi. The Waze versions tested show directions inside the map only. The cluster status bar returns to factory data when CarPlay guidance ends; turn off **Route Guidance** or disconnect CarPlay to give the turn arrows back to Audi navigation. [Navigation app support](docs/cluster-and-rgi/THIRD_PARTY_NAV_APPS.md)

#### Day and night map views

The MMI sends the car’s day or night setting to CarPlay at startup. In Sport mode, the map sits beside the central dial.

<p align="center">
  <img src="assets/gallery/vc_day_nav.jpeg" alt="Daytime CarPlay navigation on the instrument cluster" width="46%" />
  <img src="assets/gallery/vc_night_nav.jpeg" alt="Night navigation on the instrument cluster" width="44%" />
</p>

#### Two screens, two ways to follow a route

**Apple Maps View** lets you keep an overview on one screen and detailed guidance on the other (**Complementary**, the default). Choose **Synchronized** for detailed guidance on both.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/apple_maps_view.png" alt="Apple Maps View set to Complementary in CarPlay settings" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/cluster_scale.png" alt="Cluster Scale set to Standard in CarPlay settings" width="48%" />
</p>

**Cluster Scale** changes how much of the map fits behind the wheel. Start with **Standard** for the original size. Try **Medium** or **Compact** for more of the surrounding roads. Street names can appear smaller. Change either setting under [Cluster & Navigation](#cluster-navigation) and reconnect CarPlay.

#### 📍 From Apple Maps to Audi Navigation

Find a place on your iPhone, tap **Share with Audi** in Apple Maps and confirm the destination on the MMI. Audi Navigation can start guidance without making you enter the address again. This works over Wi-Fi and USB on cars with factory navigation.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/apple_maps_destination.png" alt="Apple Maps Destination set to Switch to Audi Nav, above the Touchpad section" width="66%" />
</p>

**Switch to Audi Nav** opens the factory map after confirmation. **Stay in CarPlay** takes you back to CarPlay if it was on screen when you shared the destination. [How destination sharing works](docs/cluster-and-rgi/DESTINATION_SHARING.md)

*The three settings screens above were captured on MHI2Q MU1316 in QEMU.*

<a id="audio-and-upmix"></a>

### 🔊 Spatial Audio (5.1 / 5.1.2 Dolby Atmos), UpMix and Sound Processing

<p align="center">
  <img src="assets/gallery/spatial_audio_now_playing.jpeg" alt="Apple Music Now Playing on CarPlay showing the Spatial Audio badge (discrete 5.1)" width="48%" />
  <img src="assets/gallery/dolby_atmos_now_playing.jpeg" alt="Apple Music Now Playing on CarPlay showing the Dolby Atmos badge (discrete 5.1.2 on B&O with custom firmware)" width="48%" />
</p>

*Apple Music shows Spatial Audio in the 5.1 example on the left and Dolby Atmos in the 5.1.2 example on the right with the [B&O J525 upgrade](#amp-512-upgrade).*

Enable **Spatial Audio** in **CarPlay settings → Audio**, reconnect your iPhone and try a track from [Metal in Spatial Audio](https://music.apple.com/us/playlist/metal-in-spatial-audio/pl.1bb503283a634b8ba0049decf47a59e4). Check the MMI Now Playing bar or expand the drawer to see the active format.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/audio.png" alt="MMI CarPlay audio settings showing Spatial Audio enabled with the Dolby icon and UpMix set to Normal" width="48%" />
  <img src="assets/gallery/mmi_dolby_now_playing_drawer.jpeg" alt="Audi MMI expanded Now Playing drawer showing Apple CarPlay with the Dolby Double-D icon during 5.1.2 playback" width="48%" />
</p>

| MMI badge | What you hear |
| --- | --- |
| **2.0** | Stereo. For music from apps such as Spotify or YouTube Music, choose **Normal** or **Intense** (default) to expand the sound with **SCENE UpMix** on an external amplifier. **Off** keeps SCENE out of the mix. |
| **5.1** | Six discrete channels on supported B&O and Bose systems. On upgraded B&O systems, **Height effect** can derive an overhead pair from the front and surround channels. |
| **Dolby Double-D** | **5.1.2** on upgraded B&O J525 systems. The track supplies all eight channels, including the two A-pillar heights. |

**SCENE processes stereo only.** With UpMix active, MaskNet v2 uses a separate estimate of the lead vocal on upgraded B&O systems. Stock external amplifiers keep the previous vocal model. Native 5.1 and 5.1.2 bypass SCENE.

**Voice messages during a music pause.** In our Telegram test, the message played through the front left and right speakers. Music resumed with its saved settings. For real-time stereo, the iPhone’s Now Playing status must be **Playing** for UpMix to engage. Music apps that omit this status can also play in plain stereo. Calls, Siri and navigation prompts use separate audio paths.

<a id="per-source-sound-profiles"></a>

#### Per-source Sound processing profiles

Open **Sound → Sound effects → Sound processing**. The MMI remembers changes separately for each format and returns to **General** for radio, Bluetooth and other Audi sources.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/sound_menu.png" alt="Audi MMI Sound: Entertainment menu with Sound effects and CarPlay settings shortcut" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/sound_effects.png" alt="Audi MMI Sound effects menu with Focus and Sound processing" width="48%" />
</p>

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/sound_processing.png" alt="Sound processing profiles list showing General, and CarPlay 2.0, CarPlay 5.1 and CarPlay 5.1.2 with leading 2.0, 5.1 and Dolby Double-D badges" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/sound_processing_general.png" alt="General Sound processing profile with Sound processing switch, Surround level rotary icon and 3D effect" width="48%" />
</p>

On upgraded B&O systems, **CarPlay 2.0** and **CarPlay 5.1** both offer **Height effect**. In stereo it works with UpMix. In 5.1 the MMI derives the two height channels from the front and surround pairs.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/sound_processing_cp20.png" alt="CarPlay 2.0 with UpMix, Height effect and separate centre and rear balance" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/sound_processing_cp51.png" alt="CarPlay 5.1 with Height effect, Centre management and separate centre and rear balance" width="48%" />
</p>

In **CarPlay 5.1.2**, the track supplies both height channels. **Height bass management** uses a 450 Hz low-pass filter to send a copy of the bass from the height channels to the front left and right speakers. The overhead signals stay intact.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/sound_processing_cp512.png" alt="CarPlay 5.1.2 with Height bass management and Centre management enabled. Bass below 450 Hz from the height channels is copied to the front left and right channels." width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/sound_processing_centre.png" alt="Centre balance set to 0 dB with +3 dB highlighted in the dropdown" width="48%" />
</p>

*The tick marks the saved setting. Here Centre balance is still at 0 dB, with +3 dB highlighted.*

If voices sound closer to one door, try **Centre management**. It adds some of the left and right mix to the centre speaker while preserving both front channels. Instruments can move towards the middle too. **Centre balance** adjusts the resulting level. On upgraded B&O systems, Centre management is on by default and saved separately for 5.1 and 5.1.2.

Set **UpMix** to **Normal** or **Intense** for stereo surround. For **Height effect**, **0 dB** keeps the effect active at its base level. Choose **Off** to disable it.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/sound_processing_upmix.png" alt="Stereo UpMix choices of Off, Normal and Intense" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/sound_processing_height.png" alt="Height effect choices of Off, 0, +3 and +6 dB" width="48%" />
</p>

*CarPlay profile screens captured in QEMU on MU1316 with a simulated B&O 5.1.2 amplifier.* [All sound profile settings](#sound-profiles)

> [!IMPORTANT]
> **Already installed the B&O 5.1.2 upgrade from [13 December 2026](https://github.com/luka-dev/mib2q-carplay-rgi/releases/tag/MHI2Q-2026-12-13)?** Update only the MMI with the [CarPlay installer](#install-with-mib). Both amplifier packages are unchanged. For a first 5.1.2 installation, check [supported B&O J525 hardware](#amp-512-upgrade) before flashing.

Cars with the MMI's built-in amplifier play in stereo (**Spatial Audio** and **UpMix** remain visible and greyed out). On external amplifiers, Bose uses an **AudioPilot** toggle while B&O uses a level control, and **Subwoofer** appears on equipped cars.
[Audio documentation](docs/audio/README.md) · [Amplifier compatibility](docs/audio/ODIS_AMP_MAPPING.md#external-amplifier-support)

<a id="calls-and-controls"></a>

### 📞 Calls, App Shortcuts and everyday controls

- **Pin CarPlay apps to buttons `1–8`.** Open **CarPlay settings → Buttons → Assign App to Favorite**, highlight an app and hold a preset button to save it with its icon. Tap the preset to open the app after reconnecting.
- **Calls on the Virtual Cockpit phone tab.** Displays caller name and number, timer, recent calls and favourites, with steering-wheel answer/reject/end plus hold, mute, call waiting and keypad dialling (caller photos are not available).
- **Wireless calls and Siri.** Wireless CarPlay supports 24 kHz Opus calls on MMIs with the upgraded voice driver. Stock drivers retain 16 kHz support. A short or long press of the steering-wheel voice button opens Siri while CarPlay is connected.
- **Parking and album art.** The parking sensor panel sits beside CarPlay. The Virtual Cockpit media tab shows the album cover and keeps it in view when a player sends lyrics as the track title.
- **Vehicle data and USB reconnection.** The MMI shares wheel speed, fuel range, outside temperature and low-fuel warnings with iOS. The package also addresses hangs when reconnecting over USB and limits the [main-screen video queues](docs/altscreen-and-video/DECODER_QUEUE_PATCH.md) to two commands each on supported firmware.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/controls_assign_entry.png" alt="Hold Key for Car Function and Assign App to Favorite below the console key assignments" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/assign_app.png" alt="Assign App to Favorite submenu listing CarPlay apps with rounded icons" width="48%" />
</p>

> [!TIP]
> **App missing?** With CarPlay connected, select **Refresh app list**. If you’ve paired multiple phones, check which iPhone is selected. If the menu asks for **Enhanced Integration**, [pair the phone again](#logging).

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

Use the MMI touchpad as a pointer on the CarPlay screen, or remap the console buttons to jump directly to maps, media or phone. The reference setup uses the Audi B9 circular touchpad with the 1024 × 480 centre display. The settings screen is from MU1316 in QEMU.

<p align="center">
  <a href="assets/gallery/mmi_touch_cursor_keyboard.mp4"><img src="assets/gallery/mmi_touch_cursor_keyboard.webp" alt="A white ring cursor moving between letters on the CarPlay keyboard" width="35%" /></a>
  <img src="assets/gallery/mmi_carplay_settings/touchpad_cursor_speed.png" alt="Touchpad section with Touchpad Mode set to Cursor and Cursor Speed set to Normal in MU1316 QEMU" width="61%" />
</p>

- **Point and click.** Slide one finger to move the ring and press the knob to click. [Watch the keyboard demo](assets/gallery/mmi_touch_cursor_keyboard.mp4).
- **Drag and zoom.** Slide two fingers together to pan a map or scroll a list from the ring. Pinch or spread to zoom in supported apps. Turn the knob to return to rotary navigation.
- **Modes and speed.** Under **CarPlay settings → Touchpad**, choose **Cursor** or **D-pad** swiping. Cursor speed changes immediately. [Hardware and gestures](docs/reference/MMI_TOUCH_CURSOR.md)

<a id="navmap-media-tel-and-radio"></a>

#### Console button shortcuts

Choose a shortcut for each console key in **CarPlay settings → Buttons**. A short press opens the assigned screen while the iPhone is connected.

| Action | What a short press opens | Default button |
| --- | --- | --- |
| **Off** | Keeps the button's normal Audi function | **MENU** |
| **CarPlay Home** | The CarPlay home screen | — |
| **Maps** | The app guiding your current route, or your default navigation app | **NAV/MAP** |
| **Media App** | The current audio app library (falls back to **Now Playing** if unsupported) | **MEDIA** |
| **Now Playing** | Playback controls for the current track | **RADIO** |
| **Phone** | The **Phone** app, or the active in-call screen | **TEL** |

- **Hold Key for Car Function** is on by default. Hold a remapped button for its Audi function or release it after a short press for CarPlay. Turn this option off to open CarPlay on press. **MEDIA** and **RADIO** go further with the option on: a hold always brings up Audi's own Media or Radio. While that is showing, a short press works as the factory key (it steps through the sources in Media) and another hold goes back to CarPlay. The sources that **MEDIA** steps through include CarPlay, right after the current one: stop there and CarPlay opens. Anywhere else, a short press opens what is playing: Audi's Media while a USB stick or another car source plays, CarPlay otherwise. If the car had the audio, opening the CarPlay player gives it back to the iPhone and resumes the music.
- **Listen to FM or DAB during CarPlay.** Set **RADIO Key** to **Off** and optionally **MEDIA Key** to **Now Playing**. Upgrades preserve earlier **Console Keys Open CarPlay** and **RADIO Key Opens Radio** preferences until you change them.

<a id="installation"></a>
<a id="deployment"></a>

## 📦 Installation

### Which download do I need?

Choose a ZIP under **Assets** on the [release page](https://github.com/luka-dev/mib2q-carplay-rgi/releases/latest).

| What you want to do | Download |
| --- | --- |
| Install CarPlay or update this mod on the same MMI firmware | [`install_*.zip`](#install-with-mib) |
| Recover an MMI stuck on the Audi logo ([prepare this card](rescue_MoreIncredibleBash/README.md) **before** you install) | `rescue_*.zip` |
| Collect logs for a bug report | [`logging_*.zip`](#logging) |
| Remove the MMI mod | [`uninstall_*.zip`](#uninstall) |
| Upgrade a supported B&O J525 to 5.1.2 for the first time | [`amp_upgrade_512_SWUP-2026-12-13.zip`](#amp-512-upgrade) |
| Return that amplifier to stock 5.1 | [`amp_rollback_SWUP-2026-12-13.zip`](#amp-512-upgrade) |

**Updating from 13 December 2026?** Keep the existing 5.1.2 amplifier firmware. The CarPlay installer alone updates the MMI. The two amplifier ZIPs have their own date and use the Red Engineering Menu.

**Use at your own risk.** This mod modifies MMI system software. The installer backs up replaced system files, but backups do not guarantee recovery from a failed install. The authors are not responsible for damage, bricked units or warranty issues.

> [!WARNING]
> **Verify your MMI software version first and remove any other CarPlay mods beforehand.**
> **Uninstall the CarPlay mod before updating the MMI firmware.** Reinstall it after the update. If the installer or uninstaller reports a stock backup mismatch, keep the backups and verify the installed firmware before attempting recovery. Restoring files from a different firmware version can prevent the MMI from starting.

> Installing on older or incompatible firmware — or on top of conflicting CarPlay mods — can leave the MMI stuck on the Audi logo. Prepare the [rescue card](rescue_MoreIncredibleBash/README.md) from `rescue_*.zip` **before** installing, on a second SD card: it is what gets a stuck MMI back.

<a id="requirements"></a>

### 1. Check compatibility

Check your equipment and full software version under **Version information**. The installer recognises the Audi MHI2Q trains below.

Not sure, or your train is not listed? See [Compatibility and common questions](docs/build-and-deploy/COMPATIBILITY_FAQ.md).

| Feature | Required equipment & prerequisites |
| --- | --- |
| **Wireless CarPlay** | Compatible MHI2Q firmware, CarPlay FEC (`00060800`) and 5F CarPlay / USB=`iPod` coding enabled. Works with a factory CarPlay USB hub (wired + wireless) or a **charge-only USB port without an MFi chip** (wireless-only). [Charge-only USB](#charge-only-usb) · [Checked firmware](docs/wireless-carplay/README.md#firmware-compatibility) |
| **Virtual Cockpit & HUD** | Compatible Audi Virtual Cockpit (the G24 cluster lacks the map layout). Windshield arrows also require a factory HUD. |
| **5.1 / 5.1.2 & UpMix** | External B&O or Bose amplifier for `5.1` and stereo UpMix. Discrete `5.1.2` Dolby Atmos requires a supported B&O J525 with [custom firmware](#amp-512-upgrade). Built-in MMI amplifiers play in stereo. |

| Region | Firmware trains recognised by the installer |
| --- | --- |
| **US** — North America | `MHI2Q_US_AUG22_P5087`, `MHI2Q_US_AUG22_P5145` |
| **ER** — Europe / RoW | `MHI2Q_ER_AUG22_P5092`, `MHI2Q_ER_AUG22_P5152` |
| **JP** — Japan | `MHI2Q_JP_AUG22_P1017` |
| **CN** — China | `MHI2Q_CN_AUG22_K1004`, `MHI2Q_CN_AUG22_P1002`, `MHI2Q_CN_AUG22_P1301`, `MHI2Q_CN_AUG22_P1404` |

On an unlisted Audi MHI2Q train, the first run stops with a warning. A second run before rebooting proceeds at your own risk. Binary patches still verify their targets and skip mismatched components. The installer always requires a readable Audi MHI2Q firmware ID.

### 2. Optional preparation (before installing CarPlay)

Go directly to [Step 3 — Install with M.I.B.](#install-with-mib) if Audi Smartphone Interface is already enabled and you are keeping your current amplifier firmware, including a previously installed 5.1.2 upgrade.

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

Stock external B&O and Bose systems support up to six discrete channels. For eight-channel **5.1.2 Dolby Atmos**, check your B&O amplifier against the table before using the [custom firmware](amp_upgrade_SWUP/README.txt). This optional upgrade also enables **Height effect** for stereo UpMix and 5.1, plus **Centre management** for native 5.1 and 5.1.2.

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

   **Wi-Fi settings.** Before a wireless install or upgrade, record your current values under **M.I.B. → Network configuration → WLAN channel**. The installer requests **channel 1** and **15 dBm** transmit power when it can read the existing values and the required tools are available. Actual power depends on the radio. Saved settings survive uninstall. Wired-only installs skip this step. [How the installer applies these settings](docs/build-and-deploy/DEPLOY_AND_RELEASE.md#wi-fi-defaults)

3. **Disconnect your iPhone and insert the card into SD1.** CarPlay must stay disconnected while the installer runs.
4. **Run the installer from the Green Engineering Menu.** Find your car's button combination in the [M.I.B. menu and reboot shortcuts](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki/%22hidden-menus%22---key-combinations), then select **m.i.b. → Advanced Settings → Run Custom Script** (called **Run individual script** on M.I.B. V3.7.1 and older).
5. **Wait for saving to finish.** Keep the card inserted and the iPhone disconnected through the saving countdown. Record any error message before restarting if installation fails.
6. **Let the MMI restart.** The installer requests a clean reboot automatically (if the final screen asks you to reboot manually, use your car's [MMI reboot shortcut](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki/%22hidden-menus%22---key-combinations)).

<a id="connect-your-iphone"></a>
<a id="reboot-and-check"></a>

### 4. Connect your iPhone and verify

**First-time connection**

- **Wireless.** Enable Bluetooth and Wi-Fi on your iPhone, then pair over Bluetooth and accept the CarPlay prompt. A fresh wireless install normally clears saved CarPlay **and** Bluetooth pairings and enables MMI Wi-Fi hotspot SSID visibility, so re-pair previously connected phones after the reboot. In-place upgrades keep existing pairings and also enable hotspot SSID visibility. While Wireless CarPlay is enabled, Wi-Fi and hotspot visibility are kept on automatically (turn off **Wireless CarPlay** in **CarPlay settings → Connection** first if you want to disable or hide the hotspot).
- **USB.** On cars with a CarPlay USB hub, plug the iPhone into the CarPlay port and verify **USB CarPlay** is on in **CarPlay settings → Connection**.

**Quick setup check**

<p align="center">
  <img src="assets/gallery/wireless_carplay_connection_manager.jpeg" alt="In-car Connection manager showing the active Wi-Fi connection above the USB option" width="56%" />
</p>

*In the car, look for the tick next to the Wi-Fi symbol under Audi smartphone.*

- **Wireless.** Unplug USB and confirm that CarPlay stays connected. Open **Settings → Connection manager** and compare the active row with the photo above.
- **Virtual Cockpit & HUD.** Start a route in Apple Maps and open the cluster's navigation view — check for the next turn beside the map (and on the windshield if equipped with a HUD).
- **Audio.** On an external amplifier, play a stereo track and switch **UpMix** between **Off** and **Normal**. To check native surround, enable **Spatial Audio**, reconnect and play a supported Apple Music track. Check the [format badge](#audio-and-upmix) in the MMI drawer.

<a id="uninstall"></a>

### 5. Uninstall

1. Disconnect your iPhone.
2. Download `uninstall_*.zip` from the release, unzip it, and copy its `mod` folder to the root of your M.I.B. SD card (replacing `custom.sh` and `command.sh`).
3. Insert the card into **SD1** and run **m.i.b. → Advanced Settings → Run Custom Script** (or **Run individual script**) in the Green Engineering Menu.
4. Wait for saving to finish and for `DONE (uninstall). Reboot the HU.` to appear, then restart the MMI.

The uninstaller restores saved MMI files and removes files added by this mod. **Amplifier firmware is separate.** See [amplifier rollback](#amp-512-upgrade) if you also want to return an upgraded J525 to stock.

The saved hotspot channel and transmit power remain in the MMI. To restore your previous values, open **M.I.B. → Network configuration → WLAN channel**, set both sliders, save and reboot. M.I.B.'s conflicting `NavActiveIgnore` add-on is removed during installation and is not restored by uninstalling. [Installer details](docs/build-and-deploy/DEPLOY_AND_RELEASE.md#-the-mib-sd-install)

<a id="mmi-settings"></a>

## ⚙️ CarPlay settings

Open **Sound → CarPlay settings**, or go to **Main Menu → Settings → Connection manager**, highlight **Audi smartphone interface**, push the rotary knob **right** and select **CarPlay settings**. The menu is accessible even when no iPhone is connected. Press **Back** to return to Sound if you entered from there.

### Connection

| Setting | What it does |
| --- | --- |
| **Wireless CarPlay** | Allows the iPhone to connect over Wi-Fi on compatible installations. On by default. |
| **USB CarPlay** | Allows wired CarPlay. Turn off to charge over USB while staying on wireless CarPlay. On by default. |
| **Car Wi-Fi Internet** | Off by default. The iPhone uses its own cellular data and the MMI suppresses the automatic hotspot SIM prompt. Turn it on to use the car’s SIM. After a cold start the MMI waits for mobile data, then allows CarPlay to connect even if the car stays offline. Requires Wireless CarPlay. |

### Startup

| Setting | What it does |
| --- | --- |
| **Start Screen** — iPhone decides / CarPlay Home / Maps / Now Playing | The first CarPlay screen of each connection, requested once when CarPlay first appears on the MMI. It does not switch the MMI to CarPlay by itself, except after the MMI was switched off and on with Auto-Play Music on, and a console key, favourite or call takes precedence. The default is Now Playing; **iPhone decides** leaves the choice to the iPhone. |
| **Auto-Play Music** | On by default. Whatever the car played last, the MMI presses Play if no music is running a few seconds after connecting, or if it stops by itself within seconds of starting or as a console key opens the player. Turn it off to leave resuming to the iPhone. It also starts music you had paused, and takes over from a playing radio. Pressing MEDIA or RADIO for the car's own source just after connecting, or picking one on the screen once the iPhone's music runs, stops it. Switching the MMI off and on while CarPlay stays connected counts as connecting: CarPlay opens on the Start Screen and the music starts, unless you press a key first. |

### Audio

| Setting | What it does |
| --- | --- |
| **Spatial Audio** — On / Off | Enables multichannel playback (`5.1`, or discrete `5.1.2` Dolby Atmos on upgraded B&O J525 amplifiers) in supported apps. Reconnect the iPhone after changing. |
| **UpMix** — Off / Normal / Intense | Changes stereo UpMix while music plays. The default is **Intense**. Native 5.1 and 5.1.2 bypass UpMix. |

Both settings require an external amplifier and active audio processing. [Sound system details](#audio-and-upmix)

<a id="sound-profiles"></a>

### Sound processing profiles (`Sound → Sound effects → Sound processing`)

| Profile | Controls |
| --- | --- |
| **General** | **Sound processing** (`On` / `Off` linear bypass), **Surround level** (`Off..Max` rotary dial) and **3D effect** (`Off / Low / Medium / High`) for Radio, Media, Bluetooth and disconnected CarPlay. |
| **CarPlay 2.0** | Choose **UpMix**. With it on, **Centre balance** and **Rear balance** are active and **Surround level** is disabled. Upgraded B&O systems offer **Height effect** with UpMix. Stock external systems show **3D effect**. |
| **CarPlay 5.1** | **Surround level**, **Centre balance** and **Rear balance**. Upgraded B&O systems add **Height effect** and **Centre management**. Stock external systems show **3D effect**. |
| **CarPlay 5.1.2** | On upgraded B&O systems, adjust **Centre balance** and **Rear balance**. **Height bass management** and **Centre management** both default to **On**. The amplifier’s height trim stays at 0 dB. |

- **Centre balance** and **Rear balance** each offer **−3 / 0 / +3 dB**. Each CarPlay profile stores its own values.
- **Height effect** offers **Off / 0 / +3 / +6 dB** for the overhead pair derived from stereo UpMix or 5.1. Native Atmos supplies its own height channels.
- **[Centre management](docs/audio/DISCRETE_5_1_ROUTING.md#centre-management)** defaults to **On** separately in 5.1 and 5.1.2 on upgraded B&O systems. For a centre-channel test, turn it off and set **Centre balance** to **0 dB** in the profile you are testing.

<a id="cluster-navigation"></a>

### Cluster & Navigation

The earlier layout below shows the guidance options. The current menu adds **Apple Maps View** and **Cluster Scale** above **Route Guidance**, plus **Apple Maps Destination** below **Preview Timing**.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/cluster_navigation.png" alt="MMI CarPlay settings Cluster and Navigation options including Preview Timing" width="56%" />
</p>

| Setting | What it does |
| --- | --- |
| **Maps on Cluster** — On / Off | Shows or hides the CarPlay map. Reconnect the iPhone if the map was unavailable when the session started. |
| **Maneuver Cards Position** — Left / Center / Right | Moves the phone's turn cards and ETA on the cluster map live. Available with **Maps on Cluster**. |
| **Apple Maps View** — Complementary / Synchronized | Shows route overview on one screen and detailed view on the other (**Complementary**, default), or detailed view on both screens (**Synchronized**). Applies on the next CarPlay session. Available with **Maps on Cluster**. |
| **Cluster Scale** — Standard / Medium / Compact | Requests a map stream of **1440 × 542** (default), **1792 × 672** or **1920 × 720**. The MMI scales it to the same 1440 × 542 display. Requires **Maps on Cluster**. Reconnect to apply. |
| **Route Guidance** — On / Off | Shows or hides the car's turn arrows in the cluster and HUD immediately. |
| **Map Cards during Guidance** — Hidden / Shown | Shows or hides the phone's turn cards alongside the car's own arrows. Available with **Maps on Cluster** and **Route Guidance**. |
| **Guidance Maneuver Preview** — Always next maneuver / Follow road when far / Hidden | Controls whether distant turns show immediately, as a straight-ahead arrow, or stay hidden until near (status bar text and left steering-wheel roller keep working). Available with **Route Guidance**. |
| **Preview Timing** — Early / Medium / Late | Distance threshold before a turn switches to the maneuver: Early (1500 m city / 3000 m highway), Medium (750 m / 2000 m) or Late (350 m / 1600 m). Available with **Follow road when far** or **Hidden**. |
| **Apple Maps Destination** — Switch to Audi Nav / Stay in CarPlay | After you accept a shared place, open Audi Navigation (default) or return to CarPlay if it was on screen when the request arrived. |

### Touchpad

**Looking for Controls?** The earlier layout below combined two sections. Open **Touchpad** for gestures and pointer speed, or **Buttons** for shortcuts and favourite apps.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/controls.png" alt="Previous Controls section with touchpad mode, cursor speed and console key assignments" width="56%" />
</p>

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
| **Map size or Apple Maps View did not change** | Enable **Maps on Cluster**, choose a view or scale in [Cluster & Navigation](#cluster-navigation) and reconnect CarPlay. The steering-wheel roller controls zoom separately. |
| **Spatial Audio and UpMix are greyed out** | Built-in MMI amplifiers are stereo-only. On an external amplifier, verify the installer recognised the amp and enabled audio processing. [Audio overview](#audio-and-upmix) |
| **Dolby Atmos plays as 5.1 instead of 5.1.2** | Check **Spatial Audio**, reconnect, and try a supported track. Stock B&O and Bose systems top out at 5.1. If your J525 already has the 13 December upgrade, check that the CarPlay installer ran after the amplifier update. [Supported amplifiers and installation order](#amp-512-upgrade) |
| **Voices sound close to one door** | On upgraded B&O systems, open the active [sound profile](#sound-profiles) and compare **Centre management** on and off at the same volume. Adjust **Centre balance** separately for 5.1 and 5.1.2. |
| **A voice note or music app plays through the front speakers only** | Real-time stereo uses the front pair when the iPhone does not report **Playing**. Resume a music track and check **UpMix** in CarPlay 2.0. |
| **An app's spoken alerts lower Apple Music instead of playing with it** | Seen with Blitzer.de set to its media channel on a car with a B&O 5.1 amplifier: with **Spatial Audio** on, the alerts play as navigation announcements. Turn **Spatial Audio** off and reconnect the iPhone. Apple Music then plays in stereo, with **UpMix** if it is on. Spotify is not affected. ([#284](https://github.com/luka-dev/mib2q-carplay-rgi/issues/284)) |
| **Assign App to Favorite list is empty** | Connect CarPlay, check the selected iPhone and use **Refresh app list**. If the MMI asks for Enhanced Integration, open **Settings → General → CarPlay** on the iPhone, select your Audi, tap **Forget This Car** and pair again. |

More answers on older firmware, wireless adapters and navigation apps: [Compatibility and common questions](docs/build-and-deploy/COMPATIBILITY_FAQ.md).

### Collecting diagnostic logs

Every release includes a separate `logging_*.zip` in **Assets** ([latest release](https://github.com/luka-dev/mib2q-carplay-rgi/releases/latest)):

1. Unzip `logging_*.zip` and copy its `mod` folder to the root of your M.I.B. SD card, replacing the previous scripts.
2. Run it from the same Green Engineering Menu option used for installation — this saves existing logs and enables verbose logging.
3. Reconnect your iPhone and reproduce the issue.
4. Run the logging script again **before restarting the MMI** (restarting clears session logs).
5. Attach the newest numbered folder inside `carplay_logs` on the SD card (for example `003`) to your bug report, along with your full MMI firmware version, release package, iPhone model and iOS version.
6. Keep the matching `-private` folder (`003-private`) to yourself: it holds the crash dumps, which cannot be cleaned of personal data. Issues are public. Send one of its files only if a developer asks for it, and privately.

Phone and Wi-Fi names, addresses, serial numbers, coordinates and destinations are replaced by placeholders in the numbered folder. The names of the roads you were guided along remain, so read through it before you post it if that matters to you.

**The problem comes and goes, or the MMI restarts.** Verbose logging stops when the MMI restarts. Run the script once after each start, then drive as usual and run it again when the problem appears.

**The screen is frozen.** If only CarPlay is stuck and the MMI menus still work, run the script right away. If nothing responds, wait a few minutes before restarting. After a restart, run it anyway: the session logs are gone, but crash dumps stay on the MMI and are collected.

**The MMI crashed or restarted.** Attach the last two completed numbered folders created by the current logging script (older pre-redaction folders on a reused SD card are not cleaned). Crash dumps are saved in the matching `-private` folders (compared against the immediately previous save) — keep them on the SD card and share them privately only if asked.

> [!WARNING]
> **Check before posting.** Only upload numbered folders created by the current logging script (`003`), never an older uncleaned folder or `-private` (`003-private`). The numbered folder replaces common phone and Wi-Fi names, MAC/IPv6 addresses, serial numbers, coordinates and destinations with placeholders, but road and maneuver names stay so guidance issues can be read, and unfamiliar third-party log formats may still contain personal text. Never attach `-private` to a public issue — it holds raw crash dumps, diagnostic archives, opaque captures and the placeholder map.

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
