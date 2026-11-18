# MU1316 HMI lab

This directory owns the head-unit emulator. The sibling [vphone](../vphone/) directory owns the iOS guest. Both MU1316 boot profiles run on the same patched QEMU 9.1.0 executable. The device sources were imported from the October 22 BSP (archive SHA-256 `662834d113a4089d9394c616c4817b2bb81278c3ce84578ef6adbb18f50cac97`). The base is the October 22 ARM `virt` machine with direct IFS loading, a virtual keypad and 1024×480 paravirtual graphics. The device sources, renderer and QEMU changes are in [engine/](engine/).

## Build and run

From this directory on a Mac with Xcode command-line tools and Homebrew:

```sh
brew install python@3.12 ninja pkg-config glib pixman dtc libslirp
./lab.sh build
./lab.sh fast --installer "$WIRED_ZIP"
./lab.sh menu --installer "$WIRED_ZIP"
```

The build downloads the official `qemu-9.1.0.tar.xz` and verifies its SHA-256 before extracting it. For an offline build use `./lab.sh build --archive /path/to/qemu-9.1.0.tar.xz`. The [builder](engine_build.py) applies the tracked changes and builds the renderer as part of QEMU. After editing files in `engine/`, repeat `./lab.sh build` for an incremental build. From the repository root the same commands are `scripts/carplay_lab.sh hmi-build` and `scripts/carplay_lab.sh hmi fast|menu --installer "$WIRED_ZIP"`.

| Profile | Passing evidence |
| --- | --- |
| `fast` | Stock J9 loads the installer JAR and stock `dio_manager` maps the installer hook alongside the stock AirPlay library. |
| `menu` | The same checks, plus the Audi HMI startup event and a frame with visible menu labels. The run saves `menu.ppm`. |

Each invocation starts a fresh guest and saves serial and host logs, binary and payload fingerprints, and elapsed host time in `build/mhi2q-lab/`. A prepared guest kit is required for both profiles. The two checks run independently of the phone.

## Guest kit on a new host

Copy the prepared `mu1316/` directory to `~/.local/share/mhi2-carplay/mu1316/`, or pass `--kit DIR`. It contains `app.img`, `hmi.img`, `system.img`, `fast.ifs`, `menu.ifs` and `manifest.json`. The launcher checks the fingerprints and boot recipe on each run. To rebuild it from your MU1316 firmware assets:

```sh
./lab.sh prepare --bsp "$MHI2Q_BSP_ZIP" --images "$MU1316_IMAGES" \
  --firmware "$MU1316_EXTRACTED" --jdk "$JAVA8_HOME"
```

The guest builder uses the October BSP, original split images, three MU1316 shared libraries, JDK 8 and the QNX 6.5 ARM toolchain Docker image (selectable with `--toolchain`). Input hashes are in [mu1316.json](mu1316.json). The prepared kit can be reused across installer revisions. To transfer it:

```sh
# Prepared host
tar -C "$HOME/.local/share/mhi2-carplay" -cf - mu1316 | zstd -T2 -3 -o mu1316-virt-kit.tar.zst
shasum -a 256 mu1316-virt-kit.tar.zst > mu1316-virt-kit.sha256
# New host, from the directory containing both transferred files
shasum -a 256 -c mu1316-virt-kit.sha256
mkdir -p "$HOME/.local/share/mhi2-carplay"
test ! -e "$HOME/.local/share/mhi2-carplay/mu1316" && zstd -dc mu1316-virt-kit.tar.zst | tar -C "$HOME/.local/share/mhi2-carplay" -xf -
```

## USB and vphone

The default controller is OHCI, matching the driver in the menu kit. The same executable accepts `-M virt,mhi2q-ehci=on` for a receiver guest with an EHCI driver. It includes high-speed USB network descriptors and native polling on Darwin. To check both device trees after building, run `python3 -m unittest tests.carplay_lab.mhi2q.test_engine` from the repository root.

To prepare the iOS side on a compatible Apple Silicon Mac, complete Launchpad Host Setup and run `scripts/carplay_lab.sh provision` at the repository root. [vphone setup](../../../docs/carplay-lab/VPHONE_LAB.md)

The October wired experiment recorded Maps video from vphone. A fresh end-to-end run on this consolidated engine requires a compatible wired receiver guest and remains open. The menu guest still reports version warnings for `diag.jar` and `lang_data.zip`. [Historical wired measurements](../../../docs/altscreen-and-video/WIRED_30FPS_INVESTIGATION.md)
