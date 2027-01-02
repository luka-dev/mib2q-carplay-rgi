# MU1316 HMI lab

This directory owns the head-unit emulator. The sibling [vphone](../vphone/) directory owns the iOS guest. Both MU1316 boot profiles run on the same patched QEMU 9.1.0 executable. The original graphics, keypad and host USB sources were imported from the October 22 BSP (archive SHA-256 `662834d113a4089d9394c616c4817b2bb81278c3ce84578ef6adbb18f50cac97`). The base is the October 22 ARM `virt` machine with direct IFS loading, a virtual keypad and 1024×480 paravirtual graphics. The device sources, renderer and QEMU changes are in [engine/](engine/).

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

The guest builder uses the October BSP, original split images, three MU1316 shared libraries, JDK 8 and the QNX 6.5 ARM toolchain Docker image (selectable with `--toolchain`). Input hashes are in [profiles/](profiles/). The prepared kit can be reused across installer revisions. To transfer it:

```sh
# Prepared host
tar -C "$HOME/.local/share/mhi2-carplay" -cf - mu1316 | zstd -T2 -3 -o mu1316-virt-kit.tar.zst
shasum -a 256 mu1316-virt-kit.tar.zst > mu1316-virt-kit.sha256
# New host, from the directory containing both transferred files
shasum -a 256 -c mu1316-virt-kit.sha256
mkdir -p "$HOME/.local/share/mhi2-carplay"
test ! -e "$HOME/.local/share/mhi2-carplay/mu1316" && zstd -dc mu1316-virt-kit.tar.zst | tar -C "$HOME/.local/share/mhi2-carplay" -xf -
```

## Firmware profiles

`--profile` selects the head-unit firmware for `pin`, `prepare`, `fast`, `menu` and `ui-e2e`. Each profile has its own kit directory under `~/.local/share/mhi2-carplay/`.

| Profile | Train | Pins |
| --- | --- | --- |
| `mu1316` (default) | `MHI2Q_US_AUG22_P5087` | in the repository |
| `mu1329-p5092` | `MHI2Q_ER_AUG22_P5092` | recorded from your own copy |
| `mu1329-p5152` | `MHI2Q_ER_AUG22_P5152` | recorded from your own copy |

The European trains have no pins in the repository yet. If you own one, record them once and prepare the kit:

```sh
./lab.sh pin --profile mu1329-p5092 --images "$ER_IMAGES" --firmware "$ER_EXTRACTED"
./lab.sh prepare --profile mu1329-p5092 --bsp "$MHI2Q_BSP_ZIP" --images "$ER_IMAGES" \
  --firmware "$ER_EXTRACTED" --jdk "$JAVA8_HOME"
./lab.sh menu --profile mu1329-p5092 --installer "$WIRED_ZIP"
```

`--images` holds `app.img`, `hmi.img` and `system.img`, split the same way as for MU1316. `--firmware` holds the extracted `ifs2/` tree. `pin` writes hashes only, to `~/.local/share/mhi2-carplay/pins/<profile>.json`. Contributing that file is enough to pin the train for everyone: copy its `pins` and `lsd_jxe_size` into the profile. For P5092, `pin` also checks the known size of `lsd.jxe`, which differs between trains. For P5152 that size is unknown, so check the origin of the files yourself. `result.json` reports the train and whether its pins came from the repository.

The European profiles boot the ER app, HMI and system images. The boot image still comes from the October BSP, so its early services and `/config` are the MU1316 ones. No European kit has been booted yet. The wired, live and display profiles remain MU1316 only.

## USB and vphone

The default controller is OHCI, matching the driver in the menu kit. The same executable accepts `-M virt,mhi2q-ehci=on` for a receiver guest with an EHCI driver. It includes high-speed USB network descriptors and native polling on Darwin. The wired profile also enables the independent ChipIdea USB4 controller from the MHI2Q hardware emulator (W12 snapshot `5a32d180efca922990db7699e553cb89ed63a7c9`). It uses MMIO address `0x12530000` and IRQ 247. To check the device trees after building, run `python3 -m unittest tests.carplay_lab.mhi2q.test_engine` from the repository root.

To prepare the iOS side on a compatible Apple Silicon Mac, complete Launchpad Host Setup and run `scripts/carplay_lab.sh provision` at the repository root. [vphone setup](../../../docs/carplay-lab/VPHONE_LAB.md)

Build the wired IFS from the prepared kit and the October BSP with the same QNX Docker toolchain. For OTG, point `MU1316_MIFS` at `MMX2QC/mifs-stage1/10/default/mifs.mbn` in your MU1316 firmware. The builder verifies the container and kernel hashes and extracts the stock process manager required by `io-otg-cinemo`. Omitting `--mifs` selects the SDK kernel for host-only checks. Keep the generated `wired.ifs` and its sibling `wired.persist.img` together. QEMU loads the formatted QNX6 volume into private guest RAM on each boot. From this directory:

```sh
./lab.sh wired-prepare --bsp "$MHI2Q_BSP_ZIP" --mifs "$MU1316_MIFS"
./lab.sh wired --menu --installer "$WIRED_ZIP"
# Retained USB diagnostics (disabled)
# ./lab.sh wired otg-host --installer "$WIRED_ZIP"
# ./lab.sh wired otg-phone --installer "$WIRED_ZIP"
# ./lab.sh wired otg --menu --installer "$WIRED_ZIP"
# ./lab.sh wired iap --installer "$WIRED_ZIP"
# ./lab.sh wired otg-ncm --menu --installer "$WIRED_ZIP"
# ./lab.sh wired usb --installer "$WIRED_ZIP"
```

The active wired profile uses the vphone NCM network bridge. Omitting the transport selects `ncm`. The guest uses its EHCI network adapter (`ecm0`), starts PPS and the smartphone integrator, and skips the USB publishers and OTG role switching. The serial log records `MHI2Q_NCM_BRIDGE`. Run `wired-prepare` after switching from an older guest image. To restore a USB diagnostic, uncomment its entry in `ENABLED_TRANSPORTS` in [wired.py](wired.py). The `usb` entry also controls `usb-capture`.

`otg` runs without a phone or macOS administrator privileges. It requests device mode through the stock Audi PPS publisher. A QEMU test host reads the device and configuration descriptors from the guest driver, selects the NCM data interface and reads back the selected configuration and alternate setting. The check also requires an active QNX `carplay0` and confirmation from the native OTG helper that the host configured it. The test host starts as soon as QNX publishes the device node to meet the helper’s eight-second guest timeout. The run saves the transactions in `usb4.log` and the descriptors in `result.json`. Add `--menu` to require a visible Audi home screen with the integrator running.

`otg-host` exercises the other direction on the dual-role USB4 controller. The firmware starts its ChipIdea host driver via the stock host-mode script. QNX then enumerates a read-only QEMU disk (`46f4:0001`) on `/dev/io-usb/otg` (`usb-bus.1`). The sibling MU1316 `mifs-stage2/10/default/ifs2.img` supplies the driver's `libpmic_client.so` dependency during `wired-prepare`. For a relocated stage 2 image, pass `--ifs2 PATH`. The host manager can create its device node even when this library is missing, so the check requires the actual vendor and product IDs.

`otg-phone` uses the same USB4 port and checks the owned running vphone for `05ac:12a8` from QNX. Like `usb`, it needs macOS USB capture access and can briefly disconnect the phone from the host. `usb` exercises the separate platform controller (`usb-bus.0`). Both phone checks cover the direction before role reversal. For the opposite direction the iOS USB tree must contain the Audi accessory.

`./lab.sh wired iap --installer "$WIRED_ZIP"` checks the first iAP2 link announcement on the accessory's separate vendor bulk IN endpoint. Rebuild the wired image with `wired-prepare` to include the guest file-descriptor snapshots. The default run polls after SI startup and a DIO descriptor listing. With `wired iap --menu`, the guest samples DIO descriptors every ten guest seconds. The host starts the endpoint poll only after it sees `HMI STARTUP FINISHED` followed by a complete listing for `dio_manager`. Both modes require Cinemo to confirm USB configuration and poll the endpoint for up to 15 host seconds. The report includes bytes received, NAKs, whether the detection sequence arrived, and whether `dio_manager` had `/dev/otg-cinemo` open at the snapshot. This check can fail even when USB enumeration and NCM pass.

On November 19 the stock OTG helper configured successfully. Endpoint 1 returned 111 NAKs and zero bytes. QNX had published `/dev/otg-cinemo`, and the running DIO process had no file descriptor for it at the snapshot. Starting the smartphone integrator before requesting device mode and launching DIO after configuration produced the same file-descriptor observation. The event that prompts stock DIO to open the port still needs verification. A paired run on the same IFS later observed 247 NAKs before HMI startup completed and 220 NAKs after completion, with zero EP1 bytes in each 15-second poll. The post-startup serial log contained 19 readable DIO snapshots without the OTG descriptor and one unreadable snapshot. Both runs used the QEMU USB test host.

`otg-ncm` extends the OTG test host with a CDC-NCM relay. It negotiates the NTB size with MU1316, transfers Ethernet frames on the Audi USB bulk endpoints, and forwards them to the owned vphone NCM interface. QNX runs a unicast ping on `carplay0` and browses `_carplay-ctrl._tcp` with the firmware's Bonjour tools. The result records the verified replies and the two frame counts. A transport pass measures IP connectivity. The vphone USB tree and the actual HMI display are separate observations.

Run the phone transport checks sequentially. `ncm` joins the guest's high-speed USB Ethernet adapter to the owned vphone NCM interface. It reads the link-local address of iOS `en2` using the Launchpad guest RPC and checks for unicast echo replies from that address in the QNX serial log. `--menu` starts the stock `smartphone_integrator` with its service-manager arguments, keeps the link open through J9/DIO startup and saves the Audi home screen. The menu check fails if the integrator exits before the capture. The macOS user needs capture access on the owned NCM interface.

`usb` tests direct enumeration of the Launchpad virtual iPhone. In the November 18 authorized capture, stock QNX read Apple `05ac:12a8` and the Apple Mobile Device + NCM configuration. An ordinary macOS process can receive libusb ACCESS when the host driver owns the interface. Direct capture can briefly disconnect the virtual phone from macOS. Results appear under `build/mhi2q-lab/`.

The retained USB profiles run stock PPS and both MU1316 `usblauncher` publishers before starting SI. The lab uses a direct root port, so it starts the idle OTG publisher with the stock MediaConnector 2.5 flags. The serial log records the OTG control object at SI startup. In `wired otg-ncm --menu`, `ios-usb.json` records the phone's own USB tree while the Audi menu is visible. Rebuild the image with `wired-prepare` after updating the boot scripts.

The stock wired session requires the phone to enumerate the head unit after USB role reversal. The November 18 iOS USB tree contains an xHCI controller with a virtual keyboard and touch screen. The MU1316 guest now exposes Audi `1a96:2018` on USB4 and brings up `carplay0`. In the standalone OTG check the host is QEMU. The network relay carries the Ethernet function. The separate iAP2 USB interface still needs a peer on the iOS USB host. Apple documents that `VZUSBDevice` represents objects supplied by Virtualization.framework. This API does not expose custom endpoint callbacks for the QEMU device. [VZUSBDevice](https://developer.apple.com/documentation/virtualization/vzusbdevice) The next milestone is to see the Audi device in the running phone’s USB tree and capture a live CarPlay frame on the HMI. [Stock USB sequence](../../../docs/connect-and-usb/USB_AND_NCM_CONNECT.md)

The bench Mac runs macOS 26.5.1. Apple's USB passthrough API starts in macOS 27 and takes an accessory already present on the Mac. The QEMU USB4 device exists on QEMU's bus. vphone 2.17.1 still configures a USB touch screen and keyboard, with no accessory input in its VM configuration. [Apple USB passthrough configuration](https://developer.apple.com/documentation/virtualization/vzusbpassthroughdeviceconfiguration) · [vphone 2.17.1 VM configuration](https://github.com/Lakr233/vphone-cli/blob/1316940501398ea279f960ee7d838f93885730d4/VPhoneExecutable/VPhoneVirtualization/UI/VirtualMachine/VPhoneVirtualMachine.swift#L266-L280)

The guest can write the seeded QNX6 volume. The startup car-coding writer still logs a dead persistence proxy. Its service readiness remains open.

To verify native media presentation without a phone, rebuild the engine and wired image, then run from this directory:

```sh
./lab.sh display-check --installer "$WIRED_ZIP"
```

The test waits for the Audi home menu. A QNX client opens a full-screen RGBA window in the stock `media` class on display 4 and posts two different quadrant patterns. The host reads each frame from the QEMU console and checks every RGB byte, including row order. It then releases the client and checks the Audi menu again. `result.json`, `before.ppm`, `media-0.ppm`, `media-1.ppm` and `menu.ppm` are saved under `build/mhi2q-lab/display-*/`. This exercise covers presentation downstream of video decoding.

The wired image builds the WFD backend with the display numbers from MU1316's `graphics_MMX2.conf`. Screen binds pipeline 1 to the 1440×542 cluster and pipeline 2 to the 1024×480 central display (port 4). The media and capture pipelines are available on port 4. The backend keeps the two display framebuffers separate, advertises unity scaling to Screen and supplies the shared-buffer descriptor at the offset expected by MU1316. While a full-screen RGBA8888 or RGBX8888 window occupies pipeline 6, its committed pixels appear on the central QEMU console. Releasing the window restores the HMI’s OpenGL output. The serial log records the actual bindings and `result.json` reports `main_display_configured`.

On November 19 a QNX process enumerated `OMX.qcom.video.decoder.avc` through the stock OpenMAX core. With the stage 2 `libpmem_client.so` and the guest graphics paths, it also loaded the firmware's `libmmiVdec_asic_AF.so` directly. With the default virtual board, the core's own component loader logged `DLL mmiVdec Failed To Load!` and returned `0x80001006`. In a disposable guest, setting the QNX machine name to the recorded HU value `APQ8064_65536_MMX2_Rev:1` let OpenMAX enter the Qualcomm AVC component. Its controller then logged `failed to create mmki driver` and returned `0x80001000` before receiving video input. The wired profile now supplies that board name and starts the stock `videoCore` service when built with both stock stages. The serial marker `MHI2Q_VIDEOCORE_DEVMGR_READY` records that its character device exists. In the subsequent component test the service created `/dev/VideoCore/Vdec1`. The client waited for a reply from `videoCore` while its `vcdWorker` thread was waiting for an interrupt. No AVC frame was decoded in that test.

`menu.ppm` captures the central QEMU console. In the November 19 display test, before media-plane presentation was implemented, the Audi menu was visible there, while the guest's `/dev/shmem/wfd_fb` contained only zeroes and the stock `screenshot -display=4` utility returned a `screen_read_display` error. Verifying wired projection requires a live phone session and evidence that its video reached the central display.

The October receiver recorded Maps video from vphone. Its receiver process used QEMU’s `usb-net` attached to a local socket. The host bridge forwarded Ethernet frames between that socket and the phone’s USB NCM interface. [October receiver](../vphone/wired_native.py) · [NCM bridge](../vphone/ethernet.py) A fresh wired CarPlay session and first Maps frame on this stock HMI remain unverified. The menu guest still reports version warnings for `diag.jar` and `lang_data.zip`. [Historical wired measurements](../../../docs/altscreen-and-video/WIRED_30FPS_INVESTIGATION.md)

On November 19 the stock HMI browsed `_carplay-ctrl._tcp.local.` on `ecm0` with Apple Maps open in the foreground on vphone. Both the guest and the phone-facing Mac interface captured eight queries, with no matching response or TCP traffic. The phone answered three distinct guest pings. All seven HMI samples over 30 seconds showed the Audi home menu. The wired result reports `bonjour_browse_started` and `bonjour_service_added` independently of the transport check. The stock MU1316 configuration assigns wired iAP2 to `/dev/otg-cinemo`, a separate channel absent from this direct NCM profile.

The direct NCM menu run also saves the phone's USB tree in `ios-usb.json` while both guests are running. A separate, offline QEMU test verified both bulk pipes behind the real MU1316 `io-otg-cinemo` driver. After USB configuration, a disposable QNX client read seven known bytes on `/dev/otg-cinemo` from endpoint 2 and wrote a distinct eight-byte reply that arrived on endpoint 1. With the stock DIO process alone, the controller accepted a six-byte iAP2 detection request on endpoint 2 and returned zero bytes on endpoint 1 over 15 seconds. DIO had no descriptor open for the driver in the sample. The guest also lacked `/dev/i2c8`, which the production DIO configuration selects for accessory authentication. These observations locate separate dependencies for starting a native session.

On November 20, after a fresh start of vphone (Launchpad bundle 2.9.2, iOS 26.6.2), a read-only descriptor query on macOS found one configuration on the phone (05ac:12a8). It exposed the Apple vendor interface (ff/fe/02) and two CDC-NCM functions. It exposed no HID interface (class 03). In the same boot, the iOS guest's USB host tree listed its virtual keyboard and touch screen only. For wired MU1316 the first missing observation is the phone enumerating the Audi accessory (1a96:2018) after the role change. The earlier receiver used DiPlay for accessory authentication later in the exchange. The stock-HMI tests have yet to record a phone authentication challenge.
