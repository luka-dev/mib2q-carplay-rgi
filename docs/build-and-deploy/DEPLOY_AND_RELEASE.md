# Deploy and Release

## 📦 Build and package

Run `scripts/prepare_install.sh` from the repository root to build the unified release archives (USB + Wireless CarPlay, cluster renderers, APAC audio, UpMix and MMI controls). Pass `--no-build` to re-verify and repack existing build outputs without recompiling. Each run stages `build/release/{install,uninstall,logging}/mod/` and writes three flat ZIP archives with `mod/` directly at the ZIP root, plus the rescue card. Publish all four with every release. [Packaging script](../../scripts/prepare_install.sh)

| Archive | Staged folder | Operation |
| --- | --- | --- |
| `build/install_<stamp>.zip` | `build/release/install/mod/` | Install or update CarPlay |
| `build/uninstall_<stamp>.zip` | `build/release/uninstall/mod/` | Restore stock backups and remove project files |
| `build/logging_<stamp>.zip` | `build/release/logging/mod/` | Collect logs and enable verbose logging |
| `build/rescue_<stamp>.zip` | [`rescue_MoreIncredibleBash/`](../../rescue_MoreIncredibleBash/README.md) | Take the CarPlay jar off a unit stuck on the boot logo |

### The artifact map

| Card location under `mod/carplay/` | Contents and destination |
| --- | --- |
| `root/mnt/app/root/hooks/` | Hook, renderers, atlas, `carplay.env`, static startup scripts, APAC library and SCENE model. |
| `root/mnt/app/eso/hmi/lsd/jars/` | Regional Java archives. The installer selects the variant for the unit. |
| `root/mnt/app/eso/hmi/lsd/images/` | Static MMI UI image assets (`carplay_badge_20.png`, `carplay_badge_51.png`, `carplay_dolby_atmos.png`). |
| `manifest.txt`, `build_info.txt` | Raw-copy file list and package identity, including commit, build date and audio/wireless selection. |
| `binpatch.py` | Patches the unit’s own SI, BT stack, AirPlay receiver, audio driver (`deva` or `deva_512` + `acdb_512`), display manager and MCD where the respective checks pass. |
| `wifi_runtime.py`, `wifi/runtime/` | Wi-Fi patcher, code/state payloads and manifest. The patcher checks the resident driver and io-pkt. |
| `wireless/` | Wireless integration included in the release ZIP. The installer checks the unit’s firmware before activation. [Firmware compatibility](../wireless-carplay/README.md#firmware-compatibility) |
| `carplay_child.json`, `ncm/` | SI child definition and USB reconnect resources. |

### Firmware and model identities

The [stock patch catalog](../stock-patches/README.md) records reference firmware identities, expected binary changes and the checks each patcher performs. The packager verifies the Wi-Fi payload hashes. The installer preserves the first stock backup of files it patches. Reference binaries from a particular firmware are useful for reproducing a change on the host.

## 💾 The M.I.B. SD install

For the owner-facing steps and supported firmware list, use the
[root installation guide](../../README.md#installation).

> [!WARNING]
> Update the MMI to a supported firmware version **before** installing.
> Older or unsupported software can brick the unit or leave it stuck at the Audi logo.
> The installer does not update the MMI firmware.

The installer reads the E2P train before replacing any payload file. An unreadable train or a unit outside Audi MHI2Q stops installation. An unverified Audi train and a conflicting mod each produce a warning on first detection. A repeat run in the same power cycle can acknowledge that warning. Each binary patch still uses its own compatibility checks.

For 5.1 / 5.1.2 and UpMix, `gate_audio` writes a single `AUDIO_AMP_MODE` (`stock`, `internal`, `external`, or `external_512`) into `/mnt/app/root/hooks/carplay.env`: external amplifier coding + `deva` selects `external` (6ch 5.1); external coding + `/HBpersistence/SWDL/amp_512` (installed by [amp_upgrade_SWUP](../../amp_upgrade_SWUP/README.txt)) atomically stages and activates the paired `deva_512` + `acdb_512` patches and selects `external_512` (8ch 5.1.2 Dolby Atmos); internal coding selects `internal` (stereo music with 48 kHz nav / 24 kHz voice rate upgrades). [Amplifier support](../audio/ODIS_AMP_MAPPING.md#external-amplifier-support)

Extract `install_<stamp>.zip` and copy its `mod/` folder to the root of the M.I.B. card. The folder already contains `mod/carplay/`, its manifest, and the payloads listed above.

To install, run the M.I.B. custom-script entry with CarPlay disconnected. Its name depends on the M.I.B. build:

| M.I.B. build | GEM entry | Runs |
|---|---|---|
| Release zips, tags up to **V3.7.1** | **Advanced Settings → Run individual script** ("Place command.sh with script in /mod/ folder in M.I.B SD root") | `/mod/command.sh` via `esd/scripts/individual.sh` |
| `main` since `e531867` (2024-07-05, "More clear naming") | **Advanced Settings → Run Custom Script** ("Run /mod/custom.sh from m.i.b. SD") | `/mod/custom.sh` via `esd/scripts/custom.sh` |

Until 2026-09-24 the package shipped only `custom.sh`, so on a release-zip M.I.B. the entry printed "Nothing to do!" and nothing was installed. The package now also ships `mod/command.sh`, a three-line forwarder to `custom.sh` (a symlink is impossible: the SD card is FAT). The M.I.B. launcher also sources `/mod/command.sh` while it installs M.I.B. itself (`apps/launcher:114-117`); `$0` is then the launcher, so the forwarder does nothing. The install and uninstall folders carry the forwarder.

The installer runs on MMX, remounts the target filesystems, checks the payload list and firmware, then activates files by rename. It removes conflicting NavActiveIgnore jars, applies the stock component patches, records the audio capabilities and configures the SI child, NCM, firewall, DIO and language resources. A fresh wireless installation also requests clearing saved CarPlay and Bluetooth pairings by default, and both fresh installs and upgrades request enabling MMI Wi-Fi hotspot SSID visibility. [Installer](../../install_MoreIncredibleBash/mod/custom.sh)

If the power goes away during an install or an uninstall, run the same card again. The next run first removes the temporary files and the Wi-Fi patch lock the interrupted run left (`clean_leftovers` in `stock_guard.sh`), then finishes the job. `tests/test_install_power_cut.py` cuts a synthetic unit at every file operation and checks that both a second install and an uninstall end in the exact expected state.

After a successful install the script flushes persistence and waits 20 seconds by default. On QNX it then requests a clean IOC reboot. When automatic reboot is disabled or the IOC command is unavailable or fails, the console asks for a clean manual restart.

#### Wi-Fi defaults

Every wireless install and upgrade sets the MMI hotspot to **channel 1**, **15 dBm**, and disables **ED-MAC (ETSI LBT)** when present (`0`). No card configuration file is required. Wired-only installs skip this step. The installer reads the ConMan integers (partition `0x3F57B91D`, keys `3`, `4`, and optional key `5`) and records the old and new settings in the install log. It writes only changed values with the native persistence writer and verifies each readback (an absent key `5` is already treated as `0` by ConMan and left untouched). If the tools or original channel/power values are unavailable, the installer warns and skips all writes. If a write fails or the readback differs, it attempts to restore the original values and reports the failure.

After a channel change, Wireless CarPlay waits for the new hotspot configuration before advertising the channel. Check `Channel` and `TxPowerLevel` in the logging package's `uaputl_cfg_redacted.txt` after reboot. The wireless startup script also requests 15 dBm when the access point resets. The radio may limit the applied power. Check the driver readback in `carplay_wireless.log`.

The saved hotspot settings survive uninstall. To restore your previous values after uninstalling, use **M.I.B. → Network configuration → WLAN channel**, save and reboot.

#### Checking the installation

Watch the install output for `dio_manager.json: all hook message IDs registered` (or `dio_manager.json IDs already registered`). A `WARN dio_manager.json …` layout-mismatch line means the file had an unexpected layout, was left as-is, and stops the installer before language patching and wireless preparation; fix the file using the [manual step](#-route-guidance-message-ids-in-dio_managerjson) (or re-run once aligned), or route guidance, telephony, AppLinks, and Destination Sharing will not work.

To check an install on the unit (the mod only becomes active after a reboot):

```bash
grep carplay_startup.sh /mnt/system/etc/eso/production/smartphone_integrator.json
grep '6030:6032' /mnt/system/etc/pf.conf /mnt/system/etc/pf.ecm0.conf
grep -c '"0x5204"' /mnt/system/etc/eso/production/dio_manager.json
grep -c '"0x4171"' /mnt/system/etc/eso/production/dio_manager.json
```

Both counts must be 1. The unit's `grep` has no working `-o`, so check a representative ID from each set. The full list is in the table below.

On a car with the LTE modem the live profile is `pf.ecm0.conf`, not `pf.conf`.

**Uninstall before updating MMI firmware.** The installer saves the E2P firmware train in `/mnt/app/root/.carplay-stock-train` before changing the payload. Both cards stop if a recorded train differs or cannot be read. They also compare the current Bluetooth stack, smartphone integrator and Wi-Fi driver with their backups, including on older installations without a train record. The older format cannot prove the original train. If the check fails, preserve the backups for recovery and verify the installed firmware. A second run does not override this check.

To uninstall, extract `uninstall_<stamp>.zip`, copy its `mod/` folder onto the card root, and run the same menu entry. The uninstaller moves each critical file’s adjacent `*.carplay-stock` backup back into place, including the Wi-Fi driver, then restores any remaining backups. If a critical restore fails, it preserves runtime files for a retry. [Uninstaller](../../uninstall_MoreIncredibleBash/mod/custom.sh)

### Collecting logs

Download `logging_*.zip` from **Assets** in the [latest release](https://github.com/luka-dev/mib2q-carplay-rgi/releases/latest). Extract the ZIP, copy its `mod/` folder to the root of the M.I.B. SD card and run it through the same menu entry used for installation.

```mermaid
flowchart LR
  accTitle: Two-run log collection with verbose
  accDescr: The first run saves the current logs into the next numbered folder and creates the verbose marker. After a phone reconnect and a CarPlay session, the second run saves the verbose session into the following folder.

  run_1["💾 Run 1: save NNN"] --> marker["/tmp/carplay_verbose created"]
  marker --> reconnect["📱 Reconnect phone, use CarPlay"]
  reconnect --> run_2["💾 Run 2: save NNN+1 with verbose logs"]

  classDef primary fill:#dbeafe,stroke:#2563eb,stroke-width:2px,color:#1e3a5f
  classDef success fill:#dcfce7,stroke:#16a34a,stroke-width:2px,color:#14532d
  class run_1,run_2 success
  class marker,reconnect primary
```

- **Where:** `<card>/carplay_logs/NNN/`, where `NNN` is the highest existing number + 1, so a deleted older folder is never reused. The unit clock is often wrong, so `info.txt` records what it said and whether verbose was already on. A read-only card is remounted writable (`mount -uw`, trying `sda0`, `sdb0`, `usb0_0`).
- **What:**

| In the folder | Content |
|---|---|
| `tmp/` | `/tmp/*.log*`, `carplay_*`, `spatial_*`, `*.pid`; never the shared-memory objects that also live in `/tmp` |
| `config/` | `dio_manager.json`, `smartphone_integrator.json`, `pf.conf`, `pf.ecm0.conf` |
| `*.txt` | `sloginfo` of MMX and RCC, `pidin ar` / `info`, `mount`, `df`, `ifconfig`, `netstat -rn`, `pfctl -sr`, the hook and jar listing, every `*.carplay-stock`, the `/tmp` and core listings |

| In `NNN-private/` | Content |
|---|---|
| `core/` | crash dumps from `/mnt/ota/system/core`, except those already in the previous save |
| `si_errors/` | the five newest `smartphone_integrator_error_*.tar.gz` |
| `tmp/*.bplist`, `tmp/*.bin`, `tmp/*.png`, `tmp/*.jpg` | binary property lists, opaque PCM/packet captures and cached app icons |
| `uncleaned/` | any text file that could not be cleaned (relative path preserved) |
| `placeholders.txt` | what each placeholder stands for |

- **Personal data:** files are collected in `NNN-pending/` and renamed to `NNN/` only after cleaning succeeds, so an interrupted run never publishes raw logs under a numbered folder. The same value gets the same placeholder in every file (`<mac-1>`, `<name-1>`, `<wifi-1>`, `<ipv6-1>`, `<udid-1>`, `<vin-1>`, `<mail-1>`, `<tel-1>`), so a phone can still be followed from one log to another. Serial numbers, passwords, coordinates, NMEA positions and destinations are removed. Road and maneuver names stay, because guidance bugs cannot be read without them. A file that could not be cleaned is moved to `NNN-private/uncleaned/`, never left in `NNN/`.
- **Verbose:** the run ends by creating `/tmp/carplay_verbose` ([what it switches on](BUILD_SYSTEM.md)). The hook and the Java log read it at the next phone connect, `altscreen_render` at its next report. The marker is in RAM, so a reboot turns verbose off again.
- **Check:** `scripts/test_logging_mib.sh` runs it on a fake card under every shell found (ksh93, mksh from the pdksh line like QNX 6.5 `/bin/sh`, dash, sh), and tests cleaning with every available awk (the unit ships GNU Awk 3.1.5).

#### Main display stalls during or after a call

Compare the same time interval in the second run's `tmp/carplay_java.log` and
`tmp/carplay_hook.log`. Use the existing `cluster calls` and `calls: active` entries
to locate call transitions. The following markers need verbose logging.

| Marker | What it establishes |
|---|---|
| Java `[MainScreen] requestModeChange` or `requestUI(0)` | The controller reached the main screen mode or generic UI dispatch path. |
| Java `[MainScreen] requestUI2 source=…` | A targeted request reached dispatch. `dial` and `cluster-dial` identify direct MMI and cluster calls. `console` identifies a direct shortcut. `parked` replaces a generic UI request with a pending target. `handover` sends the target when the phone regains the screen. These markers omit the number and URL. |
| Java `[MainScreen] owner=MAINUNIT` or `owner=DEVICE` | A valid DSI resource report named the MMI or the phone as main screen owner. Look for a return to DEVICE after leaving the MMI menu. |
| Java `[MainScreen] first input returned` | A local rotary, button or touch call returned from the DSI proxy. The marker appears once after a phone ownership report or a change to the cluster call summary. Cursor movement alone does not count. |
| Hook `110 stats` | Main screen data reached the wireless reader during this interval. Decoder output and display presentation remain unverified. |

One dial action can produce both `parked` and `handover` entries. The first
dispatch leaves the target available for the DEVICE ownership callback.

If local input returns but the screen stops responding, inspect nearby `events stall`
entries for `hidSendReport` or `changeModes`. Local return cannot prove delivery to the phone.
Check for `shut down wireless screen 110 socket` if video stops. The reader prints statistics
only as data arrives, so a quiet interval alone cannot distinguish a static screen from a stall.
Review excerpts for personal information before sharing them.

## 🔧 Manual install (without M.I.B.)

For a bench install from an authorized MMX shell, use the complete prepared install folder and its `mod/custom.sh`. Keep `mod/carplay/` beside the script so the same firmware checks, regional JAR selection, per-unit binary patching and rollback procedures apply. Set `CARPLAY_AUTO_REBOOT=0` for a session where the operator will restart the unit separately. Coordinate activation with the vehicle operator.

## 🧭 Route-guidance message IDs in dio_manager.json

Route guidance needs **two** things, and the installer provides only one:

1. **The hook's Identify patch** (automatic). `rgd_identify_patcher` adds or replaces the route-guidance component `0x001E` in the outgoing iAP2 Identify, so iOS offers route guidance at all (`hook/routeguidance/rgd_hook.c:1547-1611`). It does not touch any message-ID list.
2. **The message-ID registration** (done by `custom.sh`, or by hand as below). The Cinemo iAP2 SDK inside `dio_manager` only passes messages listed in `/mnt/system/etc/eso/production/dio_manager.json`. Without the IDs, iOS sends route guidance and the SDK drops it; iOS also never sends lane guidance (`0x5204`) unless it is in the received list. **[car]** (early development; recorded in the original deployment guide)

Stock MU1316 P5087 lists none of them (checked against the firmware copy of `dio_manager.json`, lines 164 and 177). Add:

| List | IDs to add | Messages |
|---|---|---|
| `MessagesSentByAccessory` | `0x5200`, `0x5203` | StartRouteGuidanceUpdates, StopRouteGuidanceUpdates |
| `MessagesReceivedFromDevice` | `0x5201`, `0x5202`, `0x5204` | RouteGuidanceUpdate, RouteGuidanceManeuverUpdate, LaneGuidanceInformation |
| `MessagesSentByAccessory` | `0x415B`, `0x415C`, `0x415D`, `0x415F`, `0x4160`, `0x4170` | AcceptCall, EndCall, SwapCalls, HoldStatusUpdate, MuteStatusUpdate, StartListUpdates ([CarPlay Telephony](../cluster-and-rgi/CARPLAY_TELEPHONY.md)) |
| `MessagesReceivedFromDevice` | `0x4171` | ListUpdate (recents and favorites) |
| `MessagesSentByAccessory` | `0xA101` | VehicleStatusUpdate ([Vehicle Data To Phone](../connect-and-usb/VEHICLE_DATA_TO_PHONE.md)) |
| `MessagesReceivedFromDevice` | `0xA100`, `0xA102` | Start/StopVehicleStatusUpdates |
| `MessagesSentByAccessory` | `0xAD00`, `0xAD02`, `0xAD03` | AppLinks discovery (`StartAppLinks`, `StopAppLinks`, `RequestAppLinkIcon`) |
| `MessagesReceivedFromDevice` | `0xAD01`, `0xAD04` | AppLinks catalog updates and icon transfer setup |
| `MessagesSentByAccessory` | `0x10DA`, `0x10DC`, `0x10DD` | Start/StopDestinationSharingUpdates, DestinationInformationStatus ([Destination Sharing](../cluster-and-rgi/DESTINATION_SHARING.md)) |
| `MessagesReceivedFromDevice` | `0x10DB` | DestinationInformation (Apple Maps "Share with Audi") |
| `"nmea"` | bit `0x08` ORed in (`0x0003` → `0x000B`) | PASCD / VehicleSpeedData advertised; the hook sends the sentences |

Without the telephony IDs the call screen still works (it comes from stock `DSICarplay`); only the cluster's recents/favorites lists, hold/resume and mic mute are missing. If iOS rejects the telephony IDs in Identify, Cinemo removes them from its identification pool by itself and continues (`OnIdentificationRejected`, `libNmeVfs.so@0xE438C`). **[decompile]**

The file is not strict JSON: it carries `##` comment lines above each list, so edit the two list lines as text and do not run it through a JSON tool.

**Installer.** `patch_dio()` in `custom.sh` (`install_MoreIncredibleBash/mod/custom.sh:114-157`) does this in plain ksh, like the PF edit. It reads the file line by line, appends each missing ID before the list's closing `]`, and leaves `##` lines alone. It refuses to write unless it found exactly one of each list and every ID in `DIO_SENT_IDS` / `DIO_RECV_IDS` is present afterwards. It backs up the stock file once as `dio_manager.json.carplay-stock` (so both uninstall paths restore it), then swaps the file in with an atomic rename. Re-running it is a no-op. `scripts/test_install_dio.sh` checks all of that under ksh, dash and sh. **[code]**

**By hand (manual installs).** If you install without the M.I.B. script, or the installer printed a `WARN`, do the same over SSH after the files are in place and **before** the reboot (`dio_manager` reads the file only at start). On the host, in a `#!/bin/bash` script, with `HU` set to your unit's SSH target:

```bash
F=/mnt/system/etc/eso/production/dio_manager.json

# 1. Make /mnt/system writable and keep a stock backup once.
#    The uninstaller renames every *.carplay-stock back, so this also covers removal.
ssh -n "$HU" "mount -uw /mnt/system; [ -e $F.carplay-stock ] || cp -p $F $F.carplay-stock"

# 2. Pull the file and add the IDs on the host. Re-running is a no-op.
ssh -n "$HU" "cat $F" > dio_manager.json
python3 - dio_manager.json <<'PY'
import re, sys
path = sys.argv[1]
text = open(path).read()
add = {"MessagesSentByAccessory": ["0x5200", "0x5203", "0x415B", "0x415C", "0x415D", "0x415F", "0x4160", "0x4170", "0xA101", "0xAD00", "0xAD02", "0xAD03", "0x10DA", "0x10DC", "0x10DD"],
       "MessagesReceivedFromDevice": ["0x5201", "0x5202", "0x5204", "0x4171", "0xA100", "0xA102", "0xAD01", "0xAD04", "0x10DB"]}
for key, ids in add.items():
    m = re.search(r'"%s"\s*:\s*\[([^\]]*)\]' % key, text)
    have = [h.upper() for h in re.findall(r'"(0x[0-9A-Fa-f]+)"', m.group(1))]
    new = [i for i in ids if i.upper() not in have]
    if new:
        text = text[:m.end(1)] + "".join(', "%s"' % i for i in new) + text[m.end(1):]
# NMEA bitmask: add PASCD (0x08) so dio advertises VehicleSpeedData.
text = re.sub(r'"nmea":"(0x[0-9A-Fa-f]+)"', lambda m: '"nmea":"0x%04X"' % (int(m.group(1), 16) | 8), text)
open(path, "w").write(text)
PY

# 3. Push it back atomically (the unit has no scp), then flush to flash.
ssh "$HU" "cat > $F.new" < dio_manager.json
ssh -n "$HU" "chmod 644 $F.new && mv $F.new $F && sync"

# 4. Verify on the host copy: every ID must be listed.
grep -oE '"0x(520[0-4]|415[BCDF]|4160|417[01]|A10[0-2]|AD0[0-4]|10D[A-D])"' dio_manager.json | sort -u
```

Then disconnect CarPlay and have the owner reboot the HU (never reboot it unasked, see below). After the reboot, start a route in Apple Maps: the cluster must show the turn card and the HUD arrow. If nothing appears, check the file again with the grep above: when the IDs are missing the SDK drops the messages before the hook sees them, so the hook logs nothing about them. (The hook's WARN `Unknown 0x52xx msgid=…`, `hook/framework/hook_framework.c:360-368`, covers only IDs that do arrive but that the hook does not handle.)

To undo only this step: `ssh -n "$HU" "mount -uw /mnt/system; mv $F.carplay-stock $F; sync"`, then reboot.

The runtime side of the install (which process owns what, the generation monitor, why renderers are never `servicemgr` services) is in [Architecture](../reference/ARCHITECTURE.md).

## 🌐 SSH deploy and its traps

No SSH deploy script remains in `scripts/`. A push over SSH is done by hand; the development unit answers at `root@10.173.189.1` (or other `10.173.189.x` addresses), which is that unit's own setup, not a stock address. The unit has a bare QNX environment, and a naive copy fails in four ways:

| Trap | Fix |
|---|---|
| The unit has no remote `scp` binary | Push with `ssh host 'cat > /path/file.new' < local`, then `chmod`, `mv` and `sync`. |
| sshd rate-limits repeated password logins | Open one multiplexed master (`ControlMaster=auto`, with a `ControlPath` under 104 bytes) and reuse it. The first call goes through `sshpass`; the rest are plain `ssh`. |
| `ssh` inside `while read` eats the loop's stdin | Always use `ssh -n` (or `< /dev/null`) in loops. |
| zsh does not word-split unquoted `$OPTS` | Put deploy snippets in a `#!/bin/bash` script, not inline. |

The login banner prints on STDOUT even for `ssh host cmd`, so a binary read-back has to print a marker first (`echo __BEGIN__; cat f`) and strip everything up to it. The unit has no `scp`, `tar`, `cksum`, `sha256sum` or `base64`, so the only end-to-end check is to read the file back and `cmp` it locally. `/mnt/app` stays read-only until `mount -uw /mnt/app`. `/tmp` maps to `/dev/shmem`, which cannot hold directories. Source: `memory/audi_ssh_transport_traps.md`.

## ⚠️ Never reboot the unit unasked

This is a hard rule, not a preference: the user is usually sitting in the car.

- **Deploying files is fine; restarting is not.** Copy the artifacts, report what is staged, and say plainly that it needs a restart to take effect. Then **stop and wait**. Approval to deploy is not approval to reboot, and approval once is not approval the next time. See `memory/feedback_never_reboot_unit.md`.
- **The C hook** (`libcarplay_hook.so`) is loaded per fork. `carplay_startup.sh` adds `LD_PRELOAD` only to its own `dio_manager` (`deploy/smartphone_integrator/carplay_startup.sh:50`), so a new `dio_manager` generation picks up a redeployed `.so`.
- **The jar is different.** `carplay_hook.jar` is on j9's `-Xbootclasspath`, so it does nothing until the JVM restarts. Killing j9 counts as a critical-process death and **restarts the whole system** (about 50 s): SSH drops and the screen goes black mid-drive. Always warn before killing j9. See `memory/java_jar_deploy_reboots_unit.md` and [Landmines](../LANDMINES.md).

The install is atomic per file (a rename on the same partition), not a transaction across both flash partitions. The next clean restart activates the release.

Provenance: `install_MoreIncredibleBash/mod/custom.sh`, `uninstall_MoreIncredibleBash/mod/custom.sh`, `deploy/smartphone_integrator/README.md`, `deploy/pf/README.md`.

History: the pre-TCP releases installed the hook by adding `LD_PRELOAD` directly to the SI JSON and the jar by prepending it to `CLASSPATH` in `navigation.json`, plus a patched `komoviewstyle.conf`; see [Archive and History](../reference/archive/ARCHIVE_AND_HISTORY.md).

**Related:** [Upmix Listening and Deploy Log](../audio/archive/UPMIX_LISTENING_AND_DEPLOY_LOG.md) — the upmix deploy chronology and its SSH notes.


---

## 📚 Sources

Merged originals were removed from the tree after this note absorbed them; they remain in git history (commit 23972aa).

- `RELEASE_ARTIFACTS`: the source → on-unit map, SD layout and firmware/model hashes.
- `DEPLOYMENT`: install/uninstall steps and process ownership.
- `oldREADME`: the pre-TCP device paths.
