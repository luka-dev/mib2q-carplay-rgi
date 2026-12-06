# Wired CarPlay lab handoff

The lab pairs a virtual iPhone (vphone) with an emulated Audi MHI2Q head unit running MU1316. The original working checkout is `/Users/luka/Desktop/AUDI_2/Patches/mhi2-carplay`. Work with agy through delegate.

The goal is to open Maps on vphone and see the live map on the emulated MMI’s central CarPlay display. Save a log from one session and two MHI2Q frames from that same session, one before panning and one after. The frames should show the map moving in response to input.

## Recorded setup and observations

1. The Mac ran macOS 26.5.1 and vphone-launchpad bundle 2.9.2. The VM was named `mhi2-carplay` and ran iOS 26.6.2. The head-unit setup is in `tests/carplay_lab/mhi2q`, and the phone setup is in `tests/carplay_lab/vphone`. The sibling `../rust-hmi` is an older emulator.

2. The direct NCM profile carries Ethernet and skips the USB role switch. With Maps open, the phone answered three pings. Eight discovery queries for `_carplay-ctrl._tcp.local.` went unanswered, and no TCP connection opened. All seven screenshots taken over 30 seconds showed the Audi menu.

3. On a physical MU1316, the phone becomes the USB host after the role switch and enumerates the Audi head unit as `1a96:2018`. The Audi exposes an iAP2 channel served by `/dev/otg-cinemo` in QNX and a separate NCM interface. On the bench, the Mac saw vphone as `05ac:12a8`. The iOS guest saw only the virtual keyboard and touchscreen on its own USB controller. The first missing observation was the Audi device in vphone’s USB tree.

4. Two QNX emulator tests used the QEMU test USB host. In isolation, a client read seven bytes and returned eight. With stock DIO, the controller accepted the six-byte iAP2 discovery request and returned zero bytes in 15 seconds. Neither test used vphone as its host.

5. An earlier standalone lab receiver received live H.264 video of Maps from vphone. It used a DiPlay software signature that the owner called the “DiPlay DIAG signature.” Take that difference into account when comparing the two paths. The stock run had yet to record an authentication request from the phone. The absence of `/dev/i2c8` alone does not explain why iOS failed to enumerate the Audi.

6. The QEMU central display passed `lab.sh display-check`. It showed two 1024×480 test images with pixel-exact output, then returned to the Audi menu. That run did not establish live H.264 decode and presentation through the stock MU1316 path.

## Where to start

Read the [head-unit lab guide](README.md), [USB and NCM connection guide](../../../docs/connect-and-usb/USB_AND_NCM_CONNECT.md) and [vphone lab guide](../../../docs/carplay-lab/VPHONE_LAB.md). Compare the earlier successful run with the stock run. In each case, which component opened the control channel to the phone, and over which transport? Ask agy to check the conclusion independently.

Then investigate how to present the emulated Audi USB device to vphone’s guest USB controller. The earlier review found no documented API for this on macOS 26.5.1. Apple added USB passthrough in macOS 27, but compatibility with vphone and a USB device that exists inside QEMU had yet to be tested. Keep the working Mac on its current OS for this investigation. Retain direct NCM as the default profile and run USB experiments in a separate profile.

## Local artifacts

- `build/mhi2q-lab/usb-inventory-kpPoAv/` records what the Mac and the iOS guest saw during the same boot.
- `build/mhi2q-lab/wired-ncm-47f2t5j0/frame-check.json` records the network and MMI state with Maps open.
- `build/mhi2q-lab/wired-iap-4m7po_wr/result.json` records the initial iAP2 request with stock DIO.
- `build/mhi2q-lab/wired-iap-98q_6bx0/result.json` records the bulk-transfer test with the standalone QNX client.
- `build/mhi2q-lab/display-k9cw_es_/result.json` records the central display test.

If the Audi connects to vphone, trace one session from the appearance of `1a96:2018` in iOS through bidirectional iAP2 traffic to the first video frame and the map’s response to input. If the run stops earlier, record the last observed event on each side and attach the logs from that run.
