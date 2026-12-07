# Port to the Suding / `jiuyangzhouC` V851SE wireless CarPlay dongle (Audi MIB2Q)

This directory is a community port of the Virtual Cockpit (instrument-cluster)
map relay to a **different hardware target** than the one this repository was
written for. It was validated live on an Audi with a MIB2Q head unit.

It is a hybrid of two upstream projects:

- **[luka-dev/mib2q-carplay-rgi](https://github.com/luka-dev/mib2q-carplay-rgi)**
  (this repo) — the AirPlay cluster/altScreen protocol: the `/info` display
  tree, the `enabledFeatures` (`altScreen` / `viewAreas`) gate that makes iOS
  offer screen stream type 111, the cluster display UUID and the 1440×542
  geometry. All of that comes from
  `docs/altscreen-and-video/ALTSCREEN_CLUSTER_VIDEO.md`.
- **[OMKE/wireless-carplay-virtual-cockpit](https://github.com/OMKE/wireless-carplay-virtual-cockpit)**
  — the relay structure (`src/altscreen.c`) that this hook is modeled on. The
  OMKE project targets the Smart Box AX1800M (MHI2Q); this port reimplements
  the same idea on the V851SE for an ARM/musl target.

> **Note:** luka's own installer targets the factory MMI directly (dongle-less
> wireless CarPlay). This port instead runs *on* a cheap third-party CarPlay
> dongle and makes it drive the cluster. It is included here as a reference for
> anyone with the same dongle, not as part of luka's installer.

---

## Hardware this was validated on

| | |
|---|---|
| Dongle | Suding / `jiuyangzhouC` V851SE wireless CarPlay adapter (sold as "AutoLink") |
| Firmware | `202503140028C` |
| SoC | Allwinner **V851SE** (`sun8iw21p1`), armv7l, musl, OpenWrt/Tina |
| Wi-Fi/BT | AIC8800 |
| Flash | SPI NAND **F35SQA001G**, 128 MB |
| Head unit | **Audi MIB2Q** (`iap model:MIB2` in the dongle log) |
| Phone | iPhone, iOS (wireless CarPlay) |
| Validated | 2026-12-01, map on the Virtual Cockpit, no graphical bugs |

If your dongle reports a different firmware build, a different SoC, or a
different `libSdCarplay.so` MD5, **do not assume the offsets below apply** — see
"Re-deriving the offsets".

---

## What the stock dongle does wrong

Same root cause as upstream, different binary. The dongle's own
`libSdCarplay.so`:

- `airPlayGetPropertyFromNativeHU()` deletes every display with index != 0 from
  the car's `/info` before it reaches the iPhone, so the phone never sees the
  cluster display and never offers screen stream type 111;
- the AirPlay receiver has no `enabledFeatures` handling and logs
  `### Unsupported stream type: 111`.

## What this port does

1. **1-byte patch** to `libSdCarplay.so` (`beq`→`b` at file offset `0x4bb2f`)
   so the cluster display survives the `/info` advert. This is the ARM
   equivalent of OMKE's "nostrip" patch.
2. An `LD_PRELOAD` relay (`hook.c`) that:
   - appends `altScreen` / `viewAreas` to the control-SETUP `enabledFeatures`
     and to `/info` `extendedFeatures` (the iOS gate luka documents),
   - lets stock set up stream 110 (centre screen), opens its own listener and
     adds `{type:111, dataPort}` to the SETUP response,
   - decrypts the phone's 111 stream (ChaCha20-Poly1305 with pair-verify, else
     AES-CTR) and
   - opens a **second** AirPlay screen stream (type 111, cluster UUID) against
     the car and forwards the frames, re-encrypted with the car session key.
3. A patched `S11carplay_init` that only adds the preload for `sdDongle` and
   **falls back to the stock binary** if the hook fails to load, so a bad build
   can't brick CarPlay.

Full reverse-engineering notes (addresses, session offsets, crypto, the
car-side sender) are in `TECHNICAL.md`; the live validation log is in
`VALIDATION.md`.

---

## Files

| File | What it is |
|---|---|
| `hook.c` | the LD_PRELOAD relay (self-contained, builds against the dongle's own libc) |
| `TECHNICAL.md` | RE notes for firmware `202503140028C` (Ghidra addresses, offsets, crypto) |
| `VALIDATION.md` | the live Audi validation log (session keys/handles redacted) |
| `scripts/build.sh` | `zig cc` cross-build (armv7, musl, `-marm`) → `libhook.so` |
| `scripts/patch_libsd.py` | verify + apply the 1-byte libSdCarplay patch |
| `scripts/install.sh` | deploy over ADB (patch + preload + init, with preflight and fallback) |
| `scripts/install_patch_only.sh` | only the 1-byte patch, no relay |
| `scripts/rollback.sh` | restore stock library + init, remove the preload |
| `scripts/verify.sh` | pull `hook.log` and check the validation markers |
| `scripts/check.sh` | static sanity check of a build (no device) |
| `scripts/S11carplay_init` | patched init with per-command preload + stock fallback |
| `scripts/mtd3_to_phys.py` | **recovery tool**, see below |
| `scripts/xfel-spinand-skip-ff-pages.patch` | an xfel fix, see below |

### What is NOT here (on purpose)

- **No vendor binaries.** `libSdCarplay.so` (stock or patched), `sdsdk`,
  `libAirPlay.so`, the rootfs, etc. are the dongle manufacturer's proprietary
  firmware and are not redistributed. You extract your own from your dongle (it
  is the one you own) and patch it with `patch_libsd.py`. `install.sh` reads the
  library off the device, backs it up, verifies the MD5 and patches it in place.
- **No NAND dumps.** The `mtd*.bin` backups contain MFi pairing material, Wi-Fi
  and Bluetooth secrets. Keep them private.
- **No logs with live keys.** `VALIDATION.md` has session keys and handles
  redacted.

---

## Install (on the dongle's Wi-Fi)

The dongle's update CGI passes part of the URL to a shell unsanitised, so
`filename=a;adbd&` starts the (already-present) root `adbd`. The install scripts
use this. It leaves a root shell open to anyone on the dongle's Wi-Fi until you
reboot — only do this at home. (Technique documented by
`kilinccagatay/okbox-v851se-re` and the CatPlay project.)

```sh
# 1. Mac on the dongle's own Wi-Fi (AutoLink-xxxx, 192.168.1.x)
# 2. build the relay (needs zig)
sh scripts/build.sh
# 3. deploy: reads your libSdCarplay.so, backs it up, patches it, installs the relay
sh scripts/install.sh
# 4. reboot the dongle, connect the iPhone, navigate with Maps
sh scripts/verify.sh      # expect "car: cluster forward READY" and "pushed="
```

Revert everything with `sh scripts/rollback.sh`.

### Re-deriving the offsets

`patch_libsd.py` and `install.sh` refuse to touch a `libSdCarplay.so` whose MD5
is not the known stock build (`9db6ab70…`). If yours differs, the display-filter
branch (`airPlayGetPropertyFromNativeHU`, `beq` right after the index compare)
and the exported globals the hook resolves (`gAirPlayClient`, `gPeerAddr`,
`sessionAesKey`, `pairVerifySessionHomeKit`, `g_http_cseq`) have to be found
again for your build; `TECHNICAL.md` says exactly what to look for.

---

## Bonus: SPI-NAND recovery tools

While working on this dongle I bricked it by restoring a `/dev/mtd3` dump the
wrong way, and worked out why. If you ever need to rewrite the `sys` partition
over FEL with [xfel](https://github.com/xboot/xfel), these save you the same
mistake.

- **`scripts/mtd3_to_phys.py`** — on this SoC the `sys` partition uses
  Allwinner's "simulate multiplane" layout: one 256 KB logical (UBI) block =
  two 128 KB physical blocks, and one 4 KB logical page = page *k* of the even
  block + page *k* of the odd block. A plain `adb pull /dev/mtd3` gives you the
  **logical** image; writing that back linearly with xfel puts the UBI VID
  headers in the wrong place and the device won't boot (UBI attaches nothing).
  This script converts a logical dump to the physical layout xfel writes, and
  verifies the conversion by round-tripping. (`--swap` if the half-page order
  turns out inverted on your unit.)
- **`scripts/xfel-spinand-skip-ff-pages.patch`** — a small fix against upstream
  xfel so it leaves all-`0xFF` pages erased instead of programming `0xFF` into
  them. Programming `0xFF` is not the same as an erased page for on-die ECC /
  UBI, and it corrupts the UBIFS volumes (`rootfs_data`, `UDISK`) once the
  device starts writing to them.

These two are independent of the CarPlay relay; they are just here so the next
person with a V851SE dongle doesn't brick it.

---

## Credits & license

Protocol and cluster constants: **luka-dev/mib2q-carplay-rgi**. Relay design:
**OMKE/wireless-carplay-virtual-cockpit**. Port to the V851SE, the ARM 1-byte
patch, the hook implementation and the SPI-NAND recovery tooling: this fork.

This port is published under the same license as the parent repository
(GNU GPLv3). It links against and patches the dongle manufacturer's proprietary
firmware at runtime on the end user's own device; no vendor binaries are
included or redistributed here.
