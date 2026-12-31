# Rescue card: HMI stuck on the boot logo

For a unit whose HMI no longer boots after a CarPlay install: the splash screen keeps coming back and GEM and M.I.B. are unreachable. This card removes the CarPlay jar without opening the unit, and puts the stock `usblauncher_otg.lua` and `medialauncher.json` back if the installer patched them. Removing the jar was confirmed on the car on 2026-09-26 (issue #24); restoring `medialauncher.json` has only been tested on a simulated unit.

## Prepare the SD card

Do this **before** installing CarPlay, on a second SD card, and keep it in the car. Every release ships these files as `rescue_*.zip`.

1. Put the **M.I.B. 3.7.1** build ([release](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/releases/tag/V3.7.1)) on a FAT32 SD card as usual.
2. Extract `rescue_*.zip` (or copy this folder's files) over it, replacing the existing ones:
   - `Swdlautorun.txt` goes in the card root. It enables SWDL autorun.
   - `Launcher/stuff.sh` replaces M.I.B.'s. It is M.I.B.'s own script with two blocks added at the start: one deletes `carplay_hook.jar` and `carplay_hook_cn.jar` from `/mnt/app/eso/hmi/lsd/jars`, the other copies the `.carplay-stock` backups of `/mnt/system/etc/usblauncher_otg.lua` and `/mnt/system/etc/eso/production/medialauncher.json` over the patched files (only when a backup exists; the backups stay for the uninstaller).

A card prepared from an older release does not restore `medialauncher.json`, which starts the unit's own media player. Copy the current files over it before you install a build with the USB upmix.

## Use

1. Battery off.
2. Insert the SD card.
3. Battery on.
4. Ignition on, or start the engine.
5. Leave it for a while. On the confirmed car the screen went splash → black → splash → black, and then a hard reset with the button combination was needed.
6. The red SWDL menu appears on the screen. Press **Continue**, then **Cancel**, and remove the SD card.
7. The HMI boots normally.

Afterwards, install CarPlay again with the current installer (it patches both files again from their kept backups). It reads the firmware version from E2P and installs the matching jar, or none.

If the unit got stuck because its own media player did not start with the USB upmix, put an empty `no_usb_upmix.txt` in the install card's `mod` folder first. The installer then leaves `medialauncher.json` stock.

## If the red SWDL menu does not appear

These points come from an owner who recovered an A4 this way ([#64](https://github.com/luka-dev/mib2q-carplay-rgi/issues/64)):

- The M.I.B. files include a `_Swdlautorun.txt`. Delete it, so that the card root has only `Swdlautorun.txt`.
- After disconnecting the battery, wait 5 to 10 minutes for the MMI to shut down completely.
- One hard reset may not be enough. Wait 2 to 5 minutes, do the first one, let the splash → black sequence run again, wait another 2 to 5 minutes and do a second one.
