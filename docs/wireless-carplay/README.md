# Wireless CarPlay on MHI2Q

_Firmware compatibility, session ownership and test coverage for the wireless package._

---

[Documentation home](../README.md) · [Connect and USB](../connect-and-usb/README.md) · [Source tree](../../wireless/)

<p align="center">
  <img src="../../assets/gallery/wireless_carplay_connection_manager.jpeg" alt="MMI Connection manager with wireless CarPlay selected for the iPhone" width="640" />
</p>

In **Settings → Connection manager → Audi smartphone**, the checked Wi-Fi row
shows the selected wireless CarPlay connection. The USB row below it is the wired
option for the same iPhone.

## Firmware compatibility

The wireless installer checks three components from the head unit's factory software.
The table distinguishes independent stock-file checks in this repository from owner-reported vehicle runs.

| MHI2Q firmware | AirPlay receiver | Bluetooth stack | Smartphone Integrator | Installer outcome |
| --- | --- | --- | --- | --- |
| US P5087, ER P5092, JP P1017 | Pass | Pass | Pass | Proceeds with wireless installation |
| CN K1004, CN P1404 | Pass, layout detected | Pass | Pass, layout detected | Proceeds with wireless installation. K1004 wireless session confirmed on the Dec 13 release ([#206](https://github.com/luka-dev/mib2q-carplay-rgi/issues/206)); P1404 connected with an earlier trial CN adapter ([#144](https://github.com/luka-dev/mib2q-carplay-rgi/pull/144)) |
| CN P1301 | Pass (same `libairplay.so` SHA-256 as K1004, [#99](https://github.com/luka-dev/mib2q-carplay-rgi/issues/99)) | Pass (verified on unit) | Pass, layout detected (`+0x10`, 6 job slots) | Proceeds with wireless installation. In-car wireless CarPlay, altscreen (30 FPS target), Apple Maps RGI, speech-recognition mic and VehicleStatus confirmed on a 2020 Q5L (`MHI2Q-2026-12-19-2`, [#216](https://github.com/luka-dev/mib2q-carplay-rgi/issues/216); standby teardown hit pre-fix [#215](https://github.com/luka-dev/mib2q-carplay-rgi/issues/215) and recovered) |
| CN P1002 | Checked at install time | Checked at install time | Checked at install time (`+0x10`, [#143](https://github.com/luka-dev/mib2q-carplay-rgi/pull/143)) | Proceeds with wireless installation using `carplay_hook_cn.jar`; wireless stack binaries are verified on the unit at install time. Trial-overlay wireless video was shown in [#143](https://github.com/luka-dev/mib2q-carplay-rgi/pull/143) and owners reported general success in [#195](https://github.com/luka-dev/mib2q-carplay-rgi/issues/195) and [#211](https://github.com/luka-dev/mib2q-carplay-rgi/issues/211); stock P1002 binaries are not archived in this repository |
| US P5145 | Pass | Pass | Pass | Proceeds with wireless installation. Checked by the installer on an owner's car, where wireless CarPlay then connected ([#129](https://github.com/luka-dev/mib2q-carplay-rgi/issues/129)); the stock files have not been inspected here |
| ER P5152 | Pass | Pass | Pass | Proceeds with wireless installation. Checked by the installer on an owner's car (MU1329), where wireless CarPlay then connected ([#136](https://github.com/luka-dev/mib2q-carplay-rgi/issues/136)); the stock files have not been inspected here |

All five inspected receivers contain the AirPlay version string `210.81` and the same
receiver code. US, ER and JP share one binary layout; CN K1004 and CN P1404 each place the
functions at different addresses. The wireless integration depends on functions inside the
receiver, so the installer locates them in the unit's own library: exported functions by
name, internal ones by an instruction signature that must occur exactly once. It writes the
addresses to `/mnt/app/root/hooks/airplay210.profile` on every firmware, US/ER/JP included,
and the hook checks the same pinned bytes at those addresses again before it touches the
receiver. The hook carries no addresses of its own, so without a valid profile it leaves the
receiver alone. A library where any function
is missing, changed or ambiguous is skipped, and the log gives the reason and the library's
SHA-256. Detection confirms that the pinned functions are present and unchanged; it cannot
stand in for a drive, and CN audio uses receiver classes that differ from the US build.

The Smartphone Integrator differs between trains in the same way. Its connect listener keeps
the connect method in slot `+0x18` on US P5087 and in slot `+0x10` on CN K1004 and P1404
(P1002 is reported the same in [#143](https://github.com/luka-dev/mib2q-carplay-rgi/pull/143)),
and the job class has five virtual methods on US and six on CN. The adapter reads both numbers
from the unit's own Smartphone Integrator code and stays out when the code does not have the
expected shape. With a fixed `+0x18` the adapter never became ready on a CN unit: the iPhone
showed the CarPlay prompt and the connection did not complete
([#126](https://github.com/luka-dev/mib2q-carplay-rgi/issues/126)).

The QEMU [stock210 fixture](../../tests/carplay_lab/qnx/wireless_hook_fixture.py) boots either
CN receiver with `CARPLAY_LAB_AIRPLAY=<libairplay.so>`. With the installer's profile, both
complete the same pairing, encrypted control, screen, PCM and microphone sequence as the US
receiver; without it the hook stays out, on the US receiver too. The fixture runs the US `dio_manager` and emulated
audio and video sinks, so the CN `dio_manager` and real audio output remain car tests.
[Installer check](../../deploy/binpatch/wireless_install.py) · [Runtime compatibility check](../../hook/wireless/stock210_abi.c).

## 📋 Current status

The implementation keeps factory AirPlay **210.81** and makes the existing **SI the single CarPlay-child owner**. The Rust daemon handles iAP2/MFi/Wi-Fi bootstrap; the Bluetooth graft supplies RFCOMM, and the hook/receiver bridge provides pairing, media and semantic transport.

The installer patches the unit’s own Marvell Wi-Fi driver. SDIO and io-pkt retain their factory binaries. When wireless installation succeeds, the installer also configures the local access-point firewall. [Network patch catalog](../stock-patches/README.md)

The December 4 US P5087 vehicle capture records main-screen video frames, MainHigh AAC, a six-channel sink at 48 kHz and entertainment focus in the MMI. The photograph above shows the selected Wi-Fi connection. Physical call and microphone behavior, two-phone selection and USB takeover during wireless playback have separate acceptance checks. [Vehicle and laboratory results](../carplay-lab/WIRELESS_COMPLETION_PLAN.md#remaining-gates)

Use [production channels](WIRELESS_PRODUCTION_CHANNELS.md) for the current feature path, [SI integration](SI_STAGE2_OFFLINE.md) for ownership/admission, and the [laboratory](../carplay-lab/README.md) for reproducible tests.

<a id="components-and-ownership"></a>

## ⚙️ Architecture and ownership

```mermaid
flowchart TB
    accTitle: Stock210 wireless CarPlay architecture
    accDescr: Bluetooth bootstrap reaches the Rust daemon through the btstack graft, while Wi-Fi media reaches the C hook and original receiver. The existing smartphone_integrator owns the DIO lifetime; Rust handles bootstrap.
    phone["Phone Bluetooth and Wi-Fi"]
    btstack["btstack RFCOMM graft"]
    daemon["Rust iAP2 bootstrap daemon"]
    mfi["Existing MFi coprocessor"]
    bridge["DIO receiver bridge"]
    hook["C pairing and media hook"]
    receiver["Factory AirPlay 210.81"]
    owner["smartphone_integrator: single DIO owner"]
    phone -->|Bluetooth| btstack --> daemon
    daemon -->|Certificate and signature| mfi
    daemon -->|START and IDENTITY| bridge
    phone -->|Wi-Fi| hook --> receiver
    bridge --> receiver
    owner -->|DIO lifecycle| bridge
```

| Component | Responsibility | Implementation |
|---|---|---|
| [btstack graft](BTSTACK_GRAFT.md) | Discovery, RFCOMM and bounded byte bridge | [C graft](../../wireless/graft/graft.c) |
| [iAP2 daemon](IAP2_DAEMON.md) | MFi, Wi-Fi handover, CarPlay Control | [Rust daemon](../../wireless/daemon/src/) |
| [Receiver bridge](RECEIVER_BRIDGE.md) | Real stock manager, readiness and identity | [C bridge](../../wireless/receiver_bridge/bridge.c) |
| [Wireless hook](STOCK210_HTTP_PAIRING_ABI.md) | Pairing, encrypted transport and media | [C module](../../hook/wireless/) |
| [Owner integration](DIO_OWNERSHIP.md) | SI owns admission, child lifecycle and wired/wireless handover | [SI controller](../../wireless/si/si_controller.c) and [adapter](../../wireless/si/si_adapter.c) |

Bonjour, `/info`, signed PairSetup and iAP2 StartSession share one persistent
pairing identifier `pi`. It is separate from the Ed25519 public key. Pairing
keys, owner locks and the advisory generation marker use `/mnt/persist`;
`/tmp` is transient RAM. Pairing initialization and the media SETUP guard are
scoped to wireless owner mode. See [review corrections](../archive/internal-reference-2026-10-29/carplay-lab/IOS210_CODE_REVIEW.md#-corrections-and-regression-coverage) and
[receiver lifecycle](STOCK210_RECEIVER_LIFECYCLE.md#queue-and-owner-lifecycle).

## 📚 Reading paths

| Topic | Notes |
|---|---|
| October code review | [iOS and stock210 findings, reproductions and follow-up](../carplay-lab/IOS210_CODE_REVIEW.md) |
| First physical test | [October test kit, baseline checks and rollback](STOCK210_HU_TEST.md) |
| SI stage-1 HU proof | [Native queue, deletion, USB regression and manual rollback](SI_STAGE1_HU_TEST.md) |
| SI-owned wireless target | [MH2p-guided SI extension plan](SI_WIRELESS_EXTENSION_PLAN.md) · [Ownership decision](DIO_OWNERSHIP.md) |
| Current receiver | [Architecture](STOCK210_ARCHITECTURE.md) · [Startup](RECEIVER_START.md) · [Bridge](RECEIVER_BRIDGE.md) · [Readiness and restart](STOCK210_RECEIVER_LIFECYCLE.md) |
| Bluetooth transport | [Graft](BTSTACK_GRAFT.md) · [Channel layout](RFCOMM_CHANNEL_LAYOUT.md) · [Duplex ABI](RFCOMM_DUPLEX.md) · [Discovery](BLUETOOTH_DISCOVERY.md) |
| Graft construction | [Insertion plan](GRAFT_INSERTION_PLAN.md) · [Factory launcher experiments](GRAFT_LAUNCHER_LIFECYCLE.md) |
| Pairing and media | [HTTP ABI](STOCK210_HTTP_PAIRING_ABI.md) · [Media crypto ABI](STOCK210_MEDIA_CRYPTO_ABI.md) · [280 source recipe](AIRPLAY280_PAIRING_RECIPE.md) |
| Bootstrap and ownership | [iAP2 daemon](IAP2_DAEMON.md) · [Software MFi tests](TEST_SOFTWARE_MFI.md) · [Imported MFi identity](FILE_MFI.md) · [iOS VM laboratory](../carplay-lab/IOS_VM_LAB.md) · [DIO ownership](DIO_OWNERSHIP.md) · [Vendor provenance](IAP2_VENDOR_PROVENANCE.md) |
| Network and hardware | [Wi-Fi discovery](WIFI_AND_DISCOVERY.md) · [Final stock patches](../stock-patches/README.md) · [Firewall](FIREWALL.md) · [Hardware and donors](HARDWARE_AND_DONORS.md) |
| iOS and references | [Authentication selection](IOS_AUTH_SELECTION.md) · [Wireless session gates](IOS_WIRELESS_SESSION_GATES.md) · [Bootstrap comparison](BOOTSTRAP_COMPARISON.md) |
| Evidence and history | [Pairing/media milestones](STOCK210_VALIDATION.md) · [WCP0627 source handoff review](WCP0627_SOURCE_REVIEW.md) · [Historical experiments](history/README.md) · [Migration map](history/MIGRATION.md) |

The history section preserves the earlier feature-bit probe, replacement280
receiver, installer experiment and failure traces. These are evidence records,
not the current deployment recipe. In particular, the historical280 installer
must not install the stock210 hook candidate.

<a id="build-and-reproduce"></a>

## 📦 Build and reproduce

Run from the repository root. Prerequisites are the local
`qnx65-armv7-toolchain:latest` (or `:15`) C image and `:rust` (or `:latest`) Rust image
(see [toolchain reproduction](STOCK210_HU_TEST.md#-build-and-baseline)), pinned firmware inputs under
`Firmwares/HU` for the firmware review. The production pairing archive builds
from the pairing subset of `wireless/vendor/carplay/sdk/AccessorySDK/` and the project's QNX shim.
[Pairing archive build](../../hook/wireless/README.md)

```sh
python3 wireless/si/build_si_review.py --full-cycle
```

This builder assembles matched SI, daemon, graft, receiver and hook artifacts and runs the native integrated fault/stress profiles. Its manifest and reports identify the exact inputs. See [SI build sources](../../wireless/si/README.md) and [production-channel validation](WIRELESS_PRODUCTION_CHANNELS.md) for individual profiles. Generated binaries, logs and external firmware/SDK inputs remain outside Git.

<a id="verified-offline"></a>

## 🧪 Validation

The [media/HMI guide](../carplay-lab/WIRELESS_MEDIA_VALIDATION.md) documents codec, PCM and native Java profiles; [production channels](WIRELESS_PRODUCTION_CHANNELS.md) covers paired AltScreen and semantic transport. Each result identifies its inputs, models and build. Physical radio, OEM MFi and audible vehicle output need their corresponding hardware checks.

<a id="next-steps-and-constraints"></a>

## 🎯 Remaining work

Use the [wireless completion ledger](../carplay-lab/WIRELESS_COMPLETION_PLAN.md) as the current acceptance checklist.

The ledger links the production control and connection-policy implementations to their tests. Its dated receipts identify which runs used a physical head unit, a native HMI or a peripheral model.

Original offsets, byte layouts, hashes and negative results remain in the
technical notes. [The migration map](history/MIGRATION.md) accounts for every document
moved from `wireless/`; source-directory READMEs now point here.

The [MH2p SI comparison](SI_MH2P_COMPARATIVE_RE.md) preserves donor-specific device-registration and lifecycle RE used by the SI extension.
