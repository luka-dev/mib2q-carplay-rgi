<a id="mhi2q-carplay-cluster-integration"></a>

# Wireless CarPlay, Virtual Cockpit maps and 5.1 / 5.1.2 Dolby Atmos sound for Audi MHI2Q

- **Wireless CarPlay without a dongle — even with a charge-only USB port.** Leave your iPhone in your pocket. On a compatible factory MMI, the car’s own Bluetooth and Wi-Fi handle the connection. Cars with a CarPlay USB hub keep wired CarPlay over USB; cars with a **charge-only USB port** (no MFi hub) can run **wireless-only CarPlay** automatically with no hardware retrofit.
- **Your route in the Virtual Cockpit.** Keep the CarPlay map and next turn behind the steering wheel while the centre screen shows your music. On cars with a head-up display, turn arrows and lane guidance also appear on the windshield.
- **Surround and discrete 5.1.2 Dolby Atmos through your Audi speakers.** Hear supported Apple Music Spatial Audio tracks in 5.1 on stock external amplifiers (B&O / Bose), or discrete 8-channel **5.1.2 Dolby Atmos** on upgraded B&O J525 amplifiers ([`amp_upgrade_SWUP/`](amp_upgrade_SWUP/README.txt)). For stereo tracks, UpMix keeps vocals up front and spreads ambience around the cabin, with per-source **Sound processing** profiles in the MMI.

<p align="center">
  <img src="assets/gallery/vc_full_map.jpeg" alt="Google Maps fills the Audi Virtual Cockpit, with the next turn above the speedometer" width="840" />
</p>

One installer includes all features. Availability depends on your MMI firmware and equipment.
[⬇️ **Download the latest release**](https://github.com/luka-dev/mib2q-carplay-rgi/releases/latest) · [Check compatibility](#requirements)

<a id="contents"></a>

[Wireless CarPlay](#wireless-carplay) · [Virtual Cockpit and HUD](#virtual-cockpit-and-hud) · [5.1 / 5.1.2 audio and UpMix](#audio-and-upmix) · [MMI touchpad and console buttons](#mmi-touchpad-and-console-buttons)

[Compatibility](#requirements) · [Install](#install-with-mib) · [CarPlay settings](#mmi-settings) · [Troubleshooting](#logging) · [Uninstall](#uninstall) · [Build and documentation](#build)

<a id="gallery"></a>
<a id="features"></a>
<a id="carplay-on-the-factory-mmi"></a>

## 🚘 CarPlay on the factory MMI

<a id="wireless-carplay"></a>

### 📶 Wireless CarPlay

Pair your iPhone over Bluetooth for the first connection. The MMI’s own Wi-Fi carries the
CarPlay session, leaving the USB port free. You can choose the wired connection when you want it.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/connection.png" alt="MMI CarPlay settings with Wireless CarPlay and USB CarPlay enabled and Car Wi-Fi Internet unchecked" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/connection_manager.png" alt="MMI Connection manager showing the test iPhone with Wi-Fi checked and USB unchecked" width="48%" />
</p>

In **CarPlay settings → Connection**, you can enable wireless and USB independently.
The **Connection manager** screenshot from the MHI2Q emulator shows a test iPhone under
**Audi smartphone**. The tick marks Wi-Fi as active. Select the USB row to switch to the cable.
[First-time connection](#connect-your-iphone) · [Wireless firmware compatibility](docs/wireless-carplay/README.md#firmware-compatibility)

<a id="charge-only-usb"></a>

#### 🔌 Cars with a charge-only USB port (no MFi hub — Wireless-only CarPlay)

Cars equipped with a **charge-only USB port** lack the factory CarPlay USB hub and its hardware
MFi authentication chip, so wired CarPlay cannot work over USB. This package now enables
**Wireless-only CarPlay** on those cars with no USB hub retrofit required:

- **Automatic hardware detection.** During installation, the installer probes the MMI for a
  hardware MFi coprocessor. Cars with a factory CarPlay USB hub keep using their stock hardware
  chip untouched. Cars without a hardware MFi chip automatically receive a bundled file-backed
  MFi identity (no manual certificate setup needed; advanced users can optionally override it
  with their own `mod/mfi/certificate.p7b` and `mod/mfi/identity.pk8` on the SD card).
- **Wireless-only by hardware.** Because a charge-only USB port has no data lines to the MMI,
  CarPlay connects exclusively over Bluetooth + Wi-Fi; the USB port continues to charge your phone.
- **CarPlay FEC (`00060800`) still required.** Audi Smartphone Interface (CarPlay FEC) and
  CarPlay coding must be enabled on the MMI before installing this package. Without a valid
  CarPlay FEC, MFi authentication completes but the MMI's Smartphone Integrator denies the session.

**Enabling CarPlay FEC with the M.I.B. AIO patch** (for cars without factory Audi Smartphone Interface):

1. **Note your exact MMI firmware train** from MMI **Version information** or the Red Engineering Menu
   (for example `MHI2Q_ER_AUG22_P5092` or `MHI2Q_US_AUG22_P5087`).
2. **Prepare an M.I.B. SD card** following the official
   [M.I.B. setup and SD card guide](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki/Prepare-M.I.B-SD-card-&-install-M.I.B).
3. **Add the patch folder for your firmware train.** Download `20230926_M.I.B_Patches.7z` from
   [mibvault.com (MHI2 - HARMAN)](https://mibvault.com/files/MHI2%20-%20HARMAN), extract the
   matching pre-patched `ifs-root-stage2` folder for your exact train, and place it under
   `/patches/` on the SD card (for example `/patches/MHI2Q_ER_AUG22_P5092_MU1329_PATCH`).
4. **Run the AIO patch in the Green Engineering Menu (GEM).** Insert the SD card into **SD1**, open GEM
   → **M.I.B.** → **patch_unit_aio** (`PATCH AIO`) → **PATCH NOW: Patch | add FECs | enable CP/AA coding | and more**.
   M.I.B. automatically backs up the unit, enables CarPlay/Android Auto coding, flashes the patched
   `ifs-root-stage2`, adds the Apple CarPlay FEC (`00060800`) to `FecContainer.fec`, and reboots the MMI.
   Keep stable power connected and **never** press Back or remove the SD card while flashing.
5. **Confirm and install this package.** After the MMI reboots, check that **Audi smartphone interface**
   is present in the MMI menu (and `00060800` is listed as valid under Red Engineering Menu → **FEC/SWaP**),
   then follow [Install with M.I.B.](#install-with-mib) below.

[M.I.B. project](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash) · [M.I.B. menu overview](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki/M.I.B-MENU-STRUCTURE) · [Imported MFi identity details](docs/wireless-carplay/FILE_MFI.md)

<a id="virtual-cockpit-and-hud"></a>

### 🗺️ Maps and directions behind the steering wheel

<p align="center">
  <img src="assets/gallery/vc_rs4_night_nav.jpeg" alt="CarPlay map in the RS4 Virtual Cockpit at night" width="49%" />
  <img src="assets/gallery/maneuver_demo.gif" alt="Turn guidance changing as the car approaches a maneuver" width="42%" />
</p>

- **CarPlay map in the Virtual Cockpit.** See the map even when no route is active.
  Classic, Sport and expanded map views are supported where available on your cluster.
  Press **VIEW** to change the layout and use the steering-wheel map roller to zoom.
  Apple Maps can show a separate driving view on the cluster while you use the centre screen.
- **Turn-by-turn directions.** See 3D turn arrows, roundabout exits, the distance to the next
  turn and recommended lanes beside the map. The distance bar fills as you approach the turn.
- **Road names and arrival time.** Long road names scroll. Press **OK** on the left
  steering-wheel roller to switch between road information and arrival time / time remaining.
- **Head-up display.** If your car has a HUD, turn arrows, lane guidance and distance also
  appear on the windshield.
- **Album art.** The Virtual Cockpit media tab shows the cover of the music playing in CarPlay.

<p align="center">
  <img src="assets/gallery/vc_lane_guidance.jpeg" alt="Recommended lanes below the next turn on the instrument cluster" width="32%" />
  <img src="assets/gallery/hud_roundabout.jpeg" alt="Head-up display showing a roundabout exit" width="31%" />
  <img src="assets/gallery/hud_lane_guidance.jpeg" alt="Head-up display showing a turn with lane guidance" width="31%" />
</p>

Apple Maps and Google Maps supply directions that the car can draw on the cluster and HUD.
AMap (Gaode) also supports this with guidance enabled in the app. The Waze versions tested
can show directions inside the map and omit the data needed for the car's own arrows. When
CarPlay guidance ends, the cluster restores the available factory navigation data.
[Navigation app support](docs/cluster-and-rgi/THIRD_PARTY_NAV_APPS.md)

The cluster map requests up to **30 fps**. In a short wired session on a car, frames arrived
at the cluster renderer at **29.64 fps** on average. The rate depends on the phone, app and
connection. [Wired measurements](docs/altscreen-and-video/WIRED_PERFORMANCE_2026-10-21.md)

#### Day and night map views

<p align="center">
  <img src="assets/gallery/vc_day_nav.jpeg" alt="Daytime CarPlay navigation on the instrument cluster" width="46%" />
  <img src="assets/gallery/vc_night_nav.jpeg" alt="Night navigation on the instrument cluster" width="44%" />
</p>

<a id="audio-and-upmix"></a>

### 🔊 Spatial Audio (5.1 / 5.1.2 Dolby Atmos), UpMix and Sound Processing

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/audio.png" alt="MMI CarPlay audio settings showing Spatial Audio enabled with the Dolby icon and UpMix set to Normal" width="48%" />
  <img src="assets/gallery/spatial_audio_now_playing.jpeg" alt="Apple Music Now Playing on CarPlay showing the Dolby Atmos badge" width="48%" />
</p>

<p align="center">
  <img src="assets/gallery/mmi_dolby_now_playing_bar.jpeg" alt="Audi MMI bottom Now Playing bar showing the CarPlay icon and monochrome Dolby Double-D indicator" width="48%" />
  <img src="assets/gallery/mmi_dolby_now_playing_drawer.jpeg" alt="Audi MMI expanded Now Playing drawer showing Apple CarPlay with the Dolby Double-D icon during 5.1.2 playback" width="48%" />
</p>

- **Spatial Audio (5.1 and discrete 5.1.2 Dolby Atmos).** Supported Apple Music Spatial Audio /
  Dolby Atmos tracks play natively over the buffered stream — 5.1 on stock external amplifiers,
  or full discrete 8-channel **5.1.2** (front, centre, LFE, surround and discrete height channels)
  on B&O J525 amplifiers running the companion 5.1.2 firmware ([`amp_upgrade_SWUP/`](amp_upgrade_SWUP/README.txt),
  reversible via [`amp_rollback_SWUP/`](amp_rollback_SWUP/README.txt)). The MMI Now Playing drawer
  displays a live monochrome format badge (**2.0**, **5.1**, or the Dolby Double-D icon for
  discrete `5.1.2`).
- **UpMix for ordinary music.** Expands stereo music from apps such as Spotify and YouTube Music
  into multichannel surround sound (`SCENE` + mask-net DSP). Vocals stay focused at the front,
  while instruments and ambience extend around the cabin (including optional **Height effect**
  on 5.1.2 systems). Choose **Off**, **Normal** or **Intense**.
- **Per-source Sound processing profiles.** In the MMI's **Sound → Sound effects → Sound processing**
  submenu, configure separate amplifier and DSP profiles for **General** (Radio, Media, BT),
  **CarPlay 2.0**, **CarPlay 5.1**, and **CarPlay 5.1.2** — switching smoothly between formats
  without amplifier DSP mute dropouts, and automatically falling back to **General** on any
  non-CarPlay source or disconnect.
- **Normal voice audio.** Calls, Siri and navigation prompts keep their normal voice playback.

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

Cars with the MMI's built-in amplifier use stereo. **Spatial Audio** and **UpMix** stay
visible and greyed out. On a car with an external amplifier, the controls become available
when the MMI detects the amplifier and the installed audio configuration allows processing.
Bose uses an **AudioPilot** checkbox for road-noise compensation; B&O variants use a level
control. A **Subwoofer** control is available on equipped systems.

See [audio documentation](docs/audio/README.md) for the audio processing and
[amplifier comparison](docs/audio/ODIS_AMP_MAPPING.md#external-amplifier-support) for compatibility details.

<a id="calls-and-controls"></a>

### 📞 Calls, App Shortcuts and everyday controls

- **Assign CarPlay apps to console favourite buttons (1–8).** Under **CarPlay settings →
  Assign App to Favorite**, browse the live list of CarPlay apps from the connected iPhone and
  press-and-hold any physical preset button `1–8` to pin that app (with its native app icon in
  the MMI preset bar) for one-touch launching.

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/controls_assign_entry.png" alt="CarPlay settings Controls showing Hold Key for Car Function and Assign App to Favorite" width="48%" />
  <img src="assets/gallery/mmi_carplay_settings/assign_app.png" alt="Assign App to Favorite submenu listing CarPlay apps with rounded icons" width="48%" />
</p>

- **Calls on the Virtual Cockpit phone tab.** See the caller's name and number, call status,
  timer, recent calls and favourites. Answer, reject or end calls from the steering wheel;
  hold, mute, call waiting and keypad dialling are also available. Caller photos are not available.
- **Siri with a short press.** Press the steering-wheel voice button briefly to open Siri
  while CarPlay is connected. A long press still works.
- **Parking sensors beside CarPlay.** The parking sensor display can appear alongside CarPlay
  instead of covering the whole screen.
- **Car information for the iPhone.** Sends wheel speed, remaining fuel range, outside temperature
  and the low-fuel warning for apps that use them.
- **Improved USB reconnection.** Includes fixes for CarPlay failing to reconnect after the
  iPhone is unplugged and plugged back in.
- **Main-screen video buffering.** On compatible firmware, the installer limits the decode
  and display queues to two commands each. This limits how much work can build up during
  playback. [Verified decoder patches](docs/altscreen-and-video/DECODER_QUEUE_PATCH.md)

#### Parking sensors, album art and the cluster phone tab

<p align="center">
  <img src="assets/gallery/pdc_over_carplay.jpeg" alt="Front parking sensor overlay beside CarPlay" width="45%" />
  <img src="assets/gallery/cover_art.jpeg" alt="Album cover on the Virtual Cockpit media tab" width="45%" />
</p>

<p align="center">
  <img src="assets/gallery/vc_incoming_call.jpeg" alt="Incoming CarPlay call on the instrument cluster" width="32%" />
  <img src="assets/gallery/vc_call_list.jpeg" alt="Recent calls on the cluster phone tab" width="27%" />
  <img src="assets/gallery/vc_phone_favorites.jpeg" alt="Phone favourites on the cluster" width="33%" />
</p>

<a id="mmi-touch-cursor-on-the-carplay-screen"></a>
<a id="mmi-touchpad-and-console-buttons"></a>

### 👆 MMI touchpad and console buttons

Use the MMI touchpad to point at items on the CarPlay screen, or press a console
button to jump straight to your map, audio or phone. The reference setup is the
Audi B9 circular touch controller with a 1024 × 480 centre display.
Slide one finger to point the ring at an app icon, a map control or a letter on the
keyboard. Press the knob to click. The open centre of the ring keeps the target
visible as you aim.

<p align="center">
  <a href="assets/gallery/mmi_touch_cursor_keyboard.mp4"><img src="assets/gallery/mmi_touch_cursor_keyboard.webp" alt="A white ring cursor moving between letters on the CarPlay keyboard" width="35%" /></a>
  <a href="assets/gallery/mmi_carplay_settings/controls.png"><img src="assets/gallery/mmi_carplay_settings/controls.png" alt="MMI Controls menu with Touchpad Mode set to Cursor, Cursor Speed set to Normal and per-key console button assignments" width="61%" /></a>
</p>

To drag, place two fingers on the pad and slide them together. The drag starts at
the ring, so you can pan a map or scroll a list from the spot you point to.
Pinch or spread two fingers to zoom in map apps that support it. Turn the knob
to return to rotary navigation.

Open **CarPlay settings → Controls** to choose how the pad works. **Cursor** gives you
the ring pointer. **D-pad** lets you swipe between items. In Cursor mode, choose
**Very Slow**, **Slow**, **Normal** or **Fast** under **Cursor Speed**. Changes take
effect immediately. [Hardware and gesture details](docs/reference/MMI_TOUCH_CURSOR.md)

<a id="navmap-media-tel-and-radio"></a>

Each console button has its own row under **CarPlay settings → Controls**. While your iPhone
is connected, a short press opens the CarPlay screen you chose for that button:

| Choice | What a short press opens |
| --- | --- |
| **Off** | Nothing in CarPlay: the button keeps its usual Audi function. |
| **CarPlay Home** | The CarPlay home screen. |
| **Maps** | The app guiding your current route. With no route active, it opens your default navigation app. |
| **Media App** | The current audio app, so you can browse its library. Opens **Now Playing** if the MMI uses the older CarPlay screen request or can’t identify a supported player. |
| **Now Playing** | **Now Playing**, with playback controls for the current track. |
| **Phone** | The **Phone** app, or the in-call screen if you’re already on a call. |

| Console button | Default |
| --- | --- |
| **MENU** | Off |
| **NAV/MAP** | Maps |
| **MEDIA** | Media App |
| **TEL** | Phone |
| **RADIO** | Now Playing |

If you listen to the radio while CarPlay is connected, set **RADIO Key** to **Off** and, if you
like, **MEDIA Key** to **Now Playing**. To get the CarPlay home screen on MENU, set **MENU Key**
to **CarPlay Home**.

**Hold Key for Car Function** is on by default: press and hold a button that opens CarPlay and
it does its usual Audi function instead, so MENU still reaches the MMI menu. The CarPlay
screen then opens when you release the button. Turn the setting off to open it the moment
you press.

An update keeps what you had: buttons follow the earlier **Console Keys Open CarPlay** and
**RADIO Key Opens Radio** switches until you change them.

<a id="installation"></a>
<a id="deployment"></a>

## 📦 Installation

**Use at your own risk.** This mod changes the MMI system software. The installer saves backups
of the system files it replaces, but these do not guarantee recovery from a failed installation.
The authors are not responsible for damage, bricked units or warranty issues.

> [!WARNING]
> **Check your MMI software version before installing.** On older firmware the MMI can get
> stuck on the Audi logo. The CarPlay package assumes the factory firmware is already installed.
> If your MMI is stuck on the logo after installation, see the [rescue card guide](rescue_MoreIncredibleBash/README.md).

<a id="requirements"></a>

### Check compatibility first

Start with the full software version shown in your MMI. This package is for **Audi MHI2Q**.
Then check the equipment for the features you want.

| Feature | What your car needs |
| --- | --- |
| Wireless CarPlay | Compatible MMI software and CarPlay FEC enabled. Works with a factory CarPlay USB hub (wired + wireless) or a **charge-only USB port without an MFi chip** (**wireless-only**). [Charge-only USB](#charge-only-usb) · [Checked firmware](docs/wireless-carplay/README.md#firmware-compatibility) |
| Cluster map and directions | A compatible Audi Virtual Cockpit. The G24 cluster lacks the layout used for the map. Windshield directions also require a head-up display. |
| 5.1 / 5.1.2 music and stereo UpMix | A compatible external amplifier (B&O or Bose) for 5.1 and stereo UpMix. Discrete 5.1.2 Dolby Atmos also requires a B&O J525 amplifier running the companion [`amp_upgrade_SWUP/`](amp_upgrade_SWUP/README.txt) firmware. Cars with the MMI’s built-in amplifier play in stereo. |

| Region | Firmware recognised by the current installer |
| --- | --- |
| **US** — North America | `MHI2Q_US_AUG22_P5087`, `MHI2Q_US_AUG22_P5145` |
| **ER** — Europe / rest of world | `MHI2Q_ER_AUG22_P5092`, `MHI2Q_ER_AUG22_P5152` |
| **JP** — Japan | `MHI2Q_JP_AUG22_P1017` |
| **CN** — China | `MHI2Q_CN_AUG22_K1004`, `MHI2Q_CN_AUG22_P1404` |

On an unlisted Audi MHI2Q version, the first run stops with a warning. A second run before
the MMI restarts proceeds if you choose to accept the risk. Individual binary patches still
check the files on the unit and can skip a component. Installation requires a readable Audi MHI2Q firmware ID.

**Other CarPlay mods:** uninstall any other CarPlay mods using their own uninstallers before
proceeding. Conflicting mods can cause malfunctions or brick the MMI.

<a id="install-with-mib"></a>

### Install with M.I.B.

Use an SD card with M.I.B. installed and access to the Green Engineering Menu. If you are
setting up the card for the first time, follow the [M.I.B. setup instructions](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash).

Download the prepared `install_*.zip` from **Assets** for your release. The separate
**Source code** download is for development. [Download the latest release](https://github.com/luka-dev/mib2q-carplay-rgi/releases/latest)

1. **Unzip the installation package on your computer.**
   Open the `install_MoreIncredibleBash` folder inside it.

2. **Copy its `mod` folder to your M.I.B. SD card.**
   Put it at the top level of the card, alongside the existing `apps` and `esd` folders.
   Merge the folders and replace matching files if asked. Keep all files inside `carplay` together.

   ```text
   M.I.B. SD card/
   ├── apps/                 <- already on the card
   ├── esd/                  <- already on the card
   └── mod/
       ├── custom.sh         <- copy from the ZIP, replacing any existing file
       ├── command.sh        <- copy from the ZIP, replacing any existing file
       └── carplay/          <- copy this folder with all its contents
   ```

   Check that `custom.sh` is directly inside `mod`. Do not put the outer
   `install_MoreIncredibleBash` folder on the card.

3. **Disconnect your iPhone and insert the card into SD1.**
   CarPlay must be disconnected while the installer runs.

4. **Open the Green Engineering Menu and run the installer.**
   Find the button combination for your car in the
   [M.I.B. menu and reboot shortcuts](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki/%22hidden-menus%22---key-combinations).
   Select **m.i.b. → Advanced Settings → Run Custom Script**.
   On M.I.B. V3.7.1 and older, the same option is called **Run individual script**.

5. **Let the installer finish saving.** Leave the card in place and the iPhone disconnected
   through the saving countdown. If installation fails, record the message before restarting.

6. **Wait for the MMI to restart.** The current installer requests a clean reboot automatically.
   If the final message asks you to reboot the head unit (HU), use your car's
   [MMI reboot shortcut](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki/%22hidden-menus%22---key-combinations).
   Once the MMI has started, connect your iPhone using either method below.

### Connect your iPhone

**Wireless.** Enable Bluetooth and Wi-Fi on the iPhone and Wi-Fi
on the MMI. Pair over Bluetooth and accept the CarPlay prompt. A fresh wireless installation
normally clears saved CarPlay pairings, so you may need to pair a familiar phone again.

**USB.** Plug the iPhone into the MMI’s CarPlay USB port. Check that **USB CarPlay** is on in
**CarPlay settings → Connection**.

<a id="reboot-and-check"></a>

### Check your setup

- **Wireless connection.** With the cable unplugged, open CarPlay. In **Settings → Connection manager → Audi smartphone**, check that the Wi-Fi row for your iPhone is selected.
- **Virtual Cockpit and HUD.** Start a route in Apple Maps and open the cluster’s navigation view. Look for the next turn beside the map and, on cars with a HUD, on the windshield.
- **Surround sound.** On an external amplifier, play a familiar stereo track and switch **UpMix** between **Off** and **Normal** while it plays. For native 5.1, enable **Spatial Audio**, reconnect the iPhone and play a supported Apple Music track. [Audio controls](#audio-and-upmix)

<a id="uninstall"></a>

### Uninstall

1. Disconnect your iPhone.
2. Download the separate `uninstall_*.zip` from the release and open `uninstall_MoreIncredibleBash`. Copy its `mod` folder
   to the top level of the M.I.B. SD card, replacing `custom.sh` and `command.sh`.
3. Insert the card into **SD1** and run **m.i.b. → Advanced Settings → Run Custom Script**
   (or **Run individual script**) in the Green Engineering Menu.
4. Wait for the saving step to finish and for `DONE (uninstall). Reboot the HU.` to appear.
5. Restart the MMI.

The uninstaller restores the saved system files and removes the files added by this mod.
M.I.B.'s conflicting `NavActiveIgnore` add-on is removed during installation and is not restored
by uninstalling. See the [installer details](docs/build-and-deploy/DEPLOY_AND_RELEASE.md#-the-mib-sd-install).

<a id="mmi-settings"></a>

## ⚙️ CarPlay settings

Open **Sound → CarPlay settings**, or go to **Main Menu → Settings → Connection manager**,
highlight **Audi smartphone interface**, push the rotary knob **to the right** and select
**CarPlay settings**. The menu is available even when the iPhone is disconnected.

### Connection

| Setting | What it does |
| --- | --- |
| **Wireless CarPlay** | Allows the iPhone to connect over Wi-Fi on compatible installations. On by default. |
| **USB CarPlay** | Allows wired CarPlay. Turn it off to charge the iPhone by USB while using wireless CarPlay. On by default. |
| **Car Wi-Fi Internet** | Lets the iPhone use the car's SIM for internet over the CarPlay Wi-Fi connection. Off by default, so the iPhone uses its own mobile data. Available when Wireless CarPlay is enabled. |

### Audio

| Setting | What it does |
| --- | --- |
| **Spatial Audio** — On / Off | Enables multichannel playback (5.1, or discrete 5.1.2 Dolby Atmos on upgraded B&O J525 amplifiers) in supported apps. Reconnect the iPhone for the new audio format. |
| **UpMix** — Off / Normal / Intense | Adjusts the surround effect for stereo music while it plays. |

Both settings require an external amplifier and active audio processing. [Sound system details](#audio-and-upmix)

### Sound processing profiles (`Sound → Sound effects → Sound processing`)

| Profile | Controls |
| --- | --- |
| **General** | **Sound processing** (On / Off linear bypass), **Surround level** (`Off..Max` rotary dial), and **3D effect** (`Off / Low / Medium / High`) for Radio, Media, Bluetooth and disconnected CarPlay. |
| **CarPlay 2.0** | **UpMix** (`Off / Normal / Intense`), **Surround level** (automatically disabled while UpMix is active to prevent double upmix), and **Height effect** (`Off / Low / Medium / High`, active with UpMix on 5.1.2 systems; **3D effect** on 5.1 systems). |
| **CarPlay 5.1** | **Surround level** (`Off..Max` rotary dial) and **Height effect** (`Off / Low / Medium / High`, synthesizes overhead height channels from discrete 5.1 on 5.1.2 systems; **3D effect** on 5.1 systems). |
| **CarPlay 5.1.2** *(5.1.2 systems)* | **Height level** (`Off / Low (0 dB) / Medium (+3 dB) / High (+6 dB)`) trims the discrete overhead A-pillar speakers during native Dolby Atmos 5.1.2 playback. |

### Cluster & Navigation

<p align="center">
  <img src="assets/gallery/mmi_carplay_settings/cluster_navigation.png" alt="MMI CarPlay settings Cluster and Navigation options including Preview Timing" width="56%" />
</p>

| Setting | What it does |
| --- | --- |
| **Maps on Cluster** — On / Off | Shows or hides the CarPlay map. Reconnect the iPhone if the map display was unavailable when the session started. |
| **Maneuver Cards Position** — Left / Center / Right | Moves the phone's turn cards and arrival time on the cluster map during the session. Available with Maps on Cluster. |
| **Route Guidance** — On / Off | Shows or hides the car's turn arrows in the cluster and HUD immediately. |
| **Map Cards during Guidance** — Hidden / Shown | Shows or hides the phone's turn cards alongside the car's own guidance. Available with Maps on Cluster and Route Guidance enabled. |
| **Guidance Maneuver Preview** — Always next maneuver / Follow road when far / Hidden | Shows the next turn early, a straight-ahead arrow until you get closer, or hides the cluster and HUD guidance until the turn is near. While hidden, the status bar text and the left steering-wheel roller keep working. Available with Route Guidance enabled. |
| **Preview Timing** — Early / Medium / Late | Chooses how far before a turn Follow road or Hidden switches to the maneuver: Early (1500 m city / 3000 m highway), Medium (750 m / 2000 m), or Late (350 m / 1600 m). Available with Follow road when far or Hidden. |

### Controls

| Setting | What it does |
| --- | --- |
| **Touchpad Mode** — Cursor / D-pad | Switches between pointing with the ring and directional swipes. |
| **Cursor Speed** — Very Slow / Slow / Normal / Fast | Adjusts pointer travel in Cursor mode. |
| **MENU Key**, **NAV Key**, **MEDIA Key**, **TEL Key**, **RADIO Key** — Off / CarPlay Home / Maps / Media App / Now Playing / Phone | The CarPlay screen a short press of that console button opens while CarPlay is connected. Off keeps the button's Audi function. [Button assignments](#navmap-media-tel-and-radio) |
| **Hold Key for Car Function** — On / Off | Press and hold a button that opens CarPlay to use its Audi function. On by default. |
| **Assign App to Favorite** | Lists CarPlay apps from the connected iPhone; highlight any app and press-and-hold physical preset button `1–8` to pin it for one-touch launching. |

Control changes apply immediately.

<a id="logging"></a>

## 📝 Troubleshooting and logs

| What you see | What to check |
| --- | --- |
| CarPlay works over USB, but the iPhone has no Wi-Fi row | Check that your firmware passes the [wireless checks](docs/wireless-carplay/README.md#firmware-compatibility). Then check **CarPlay settings → Connection → Wireless CarPlay** and pair the phone. |
| Charge-only USB car (no MFi hub) pairs, then drops without opening CarPlay | Make sure the CarPlay FEC (Audi Smartphone Interface) is enabled on the MMI (for example via M.I.B. AIO). Without the FEC, MFi auth succeeds but Smartphone Integrator denies the session. [Hub-less MFi details](docs/wireless-carplay/FILE_MFI.md) |
| The cluster map appears, but the car shows no turn arrows | Start a route in Apple Maps or Google Maps and enable **Route Guidance**. The map and the car's arrows depend on different information from the navigation app. [App support](docs/cluster-and-rgi/THIRD_PARTY_NAV_APPS.md) |
| Spatial Audio and UpMix are greyed out | The built-in amplifier uses stereo. On a car with an external amplifier, check whether the installer recognised it and enabled audio processing. [Audio settings](#audio-and-upmix) |

Every release includes a separate `logging_*.zip` in **Assets**. Download and extract
that ZIP to collect diagnostic logs with M.I.B. [Latest release](https://github.com/luka-dev/mib2q-carplay-rgi/releases/latest)

1. Copy the `mod` folder from `logging_MoreIncredibleBash` to the top level
   of your M.I.B. SD card, replacing the previous scripts.
2. Run it from the same Green Engineering Menu option used for installation.
   This saves the current logs and turns on more detailed logging.
3. Reconnect the iPhone and reproduce the problem.
4. Run the logging script again **before restarting the MMI**. Restarting clears the session logs.
5. Attach the newest numbered folder inside `carplay_logs` on the SD card to your bug report.

Include the full MMI software version, installation package, iPhone model and iOS version.
For connection problems, note which row was selected before and after plugging in the cable.
For navigation or audio, name the app and describe what you expected to see or hear.

For log files, SSH commands and diagnostic details, see
[log collection](docs/build-and-deploy/DEPLOY_AND_RELEASE.md#collecting-logs) and
[logging options](docs/build-and-deploy/BUILD_SYSTEM.md#logging-options).

<a id="build"></a>
<a id="manual-install"></a>
<a id="repository-layout"></a>

## 🔧 Build from source

To compile your own installation package, start with the [Build System](docs/build-and-deploy/BUILD_SYSTEM.md)
guide. For package contents and manual installation over SSH, see
[Deploy and Release](docs/build-and-deploy/DEPLOY_AND_RELEASE.md).

<a id="documentation"></a>

## 📚 Technical documentation

The guides in [`docs/`](docs/README.md) cover implementation, reverse engineering, test results
and development work. Browse the [topic index](docs/README.md#notes-by-topic) for individual guides.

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

Bug reports, fixes, documentation improvements and test reports from other cars are welcome.
Please include your MMI software version and sound system, and describe what worked or failed.
The [log collection steps](#logging) help us investigate problems.

<a id="license"></a>

## 📄 License

Project code and documentation are licensed under the GNU General Public License v3.0 or later.
Stock firmware, JARs, fonts and other third-party material retain their owners' terms. [License](LICENSE) · [Third-party notices](NOTICE.md)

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
