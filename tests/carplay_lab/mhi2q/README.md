# MU1316 integration tests

Choose the entry point by the result you want to observe.

| Result | Runner and evidence |
| --- | --- |
| Load the installer JAR in stock J9 and confirm the installer hook and stock AirPlay library are mapped in the same live `dio_manager` | `scripts/carplay_lab.sh hmi fast` runs headless on a generic ARM QEMU `virt` machine. |
| Render the Audi menu from the split MU1316 images | `scripts/carplay_lab.sh hmi menu` runs J9/LSD/Kanzi on `virt` with the paravirtual graphics engine. The October 22 launcher is `mhi2q-qemu/scripts/run/run_hmi.sh` in `mhi2q-qemu.zip`. It loads the IFS directly and uses a 12.5 MHz guest counter and adaptive icount. Select the engine explicitly. |
| Observe Maps and touch on a native wired iPhone VM | The [October wired receiver](../vphone/wired_native.py) used a private EHCI QEMU with native poll on Darwin. Its USB measurements and receiver prerequisites are in the [wired report](../../../docs/altscreen-and-video/WIRED_30FPS_INVESTIGATION.md). The native wireless profile has a [separate runbook](../../../docs/carplay-lab/NATIVE_WIRELESS_QNX.md). |
| Observe the original MMX/RCC/IOC hardware and HMI together | Use the separate `mhi2q-emu` hardware-board project. Its tracked `docs/work-notes/W34/whole-board-speed-census-20261117.md` records the frozen private-COW profile and the first verified menu frame. The census is an instrumented run. |

## On a new host

The vphone profile targets a compatible Apple Silicon Mac with the pinned Launchpad Core Bundle and Host Setup completed. To create or reuse that guest, run:

```sh
scripts/carplay_lab.sh provision
```

Provisioning checks the live iOS version, preserves the VM identity under the vphone library's parent directory and recreates the checkout-local receipt. [Launchpad setup](../../../docs/carplay-lab/VPHONE_LAB.md)

For the HMI test, copy the prepared `mu1316` fixture directory to `~/.local/share/mhi2-carplay/mu1316/`, or use `--kit DIR`. A kit contains `app.img`, `hmi.img`, `system.img`, `fast.ifs`, `menu.ifs` and `manifest.json`. Kits contain firmware-derived images and are stored outside the checkout. The scripts check the stock image fingerprints and the boot-image hashes before each run.

To prepare the kit from local inputs once:

```sh
scripts/carplay_lab.sh hmi-prepare --bsp "$MHI2Q_BSP_ZIP" --images "$MU1316_IMAGES" \
  --firmware "$MU1316_EXTRACTED" --jdk "$JAVA8_HOME"
```

The builder uses the pinned files from the October BSP archive, the original split images, three MU1316 shared libraries and a local Docker image with the QNX 6.5 ARM toolchain (`--toolchain`). The expected input hashes are in [mu1316.json](mu1316.json). A prepared kit is reusable across installer revisions. To transfer it to another Mac:

```sh
# On the prepared host
tar -C "$HOME/.local/share/mhi2-carplay" -cf - mu1316 | zstd -T2 -3 -o mu1316-virt-kit.tar.zst
shasum -a 256 mu1316-virt-kit.tar.zst > mu1316-virt-kit.sha256
# In the directory containing both transferred files, on the new host
shasum -a 256 -c mu1316-virt-kit.sha256
mkdir -p "$HOME/.local/share/mhi2-carplay"
test ! -e "$HOME/.local/share/mhi2-carplay/mu1316" && zstd -dc mu1316-virt-kit.tar.zst | tar -C "$HOME/.local/share/mhi2-carplay" -xf -
```

```sh
scripts/carplay_lab.sh hmi fast --installer "$WIRED_ZIP"
scripts/carplay_lab.sh hmi menu --installer "$WIRED_ZIP" --qemu "$MHI2Q_MENU_QEMU" --timeout 300
```

Each invocation starts a private guest and stores the serial log, host log, payload hashes, engine hash and timing in a fresh directory under `build/mhi2q-lab/`. Menu acceptance also requires the stock startup event and bright label regions on the 1024×480 home screen. The host saves the frame as `menu.ppm`. These tests can run with the phone stopped. A wired CarPlay session and gesture delivery require the receiver and phone profile above.

The October paravirtual engine can be rebuilt from that same BSP archive on macOS. This builds the host renderer and the QEMU sources in the archive in a private directory. It needs Xcode command-line tools, Python 3.12, Ninja and the QEMU host dependencies. The bundled libfdt source is selected explicitly.

```sh
tests/carplay_lab/mhi2q/build_engine.sh "$MHI2Q_BSP_ZIP" "$PWD/build/mu1316-engine"
export MHI2Q_MENU_QEMU="$PWD/build/mu1316-engine/mhi2q-qemu/host/qemu/build/qemu-system-arm"
```

The wired receiver benchmark additionally changes the USB controller to EHCI and uses native poll. Its builder can take the explicit baseline build above through `--base-qemu`. That host binary requires a guest image built for EHCI. The split-image menu profile uses OHCI.

## Verified on November 18, 2026

With the continuous-pair wired installer, the headless J9/DIO check took 3.40 seconds. The October graphics engine showed the Audi home menu after 118.72 seconds of host time from QEMU launch. The screenshot showed Vehicle, Sound, Radio, Media and Telephone. The guest also reported version warnings for `diag.jar` and `lang_data.zip`. The menu check covers startup and rendering. These timings exclude kit preparation and the host build.

The rebuilt EHCI variant exposed `platform-ehci-usb` in the running QEMU device tree. A fresh end-to-end vphone gesture measurement still needs a matching wired receiver guest.
