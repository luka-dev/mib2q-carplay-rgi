# Smartphone Integrator on MH2p and MHI2Q

_October 18, 2026 firmware comparison, supplemented by the October 20 [stage-1 head-unit test](SI_STAGE1_HU_TEST.md). The proposed stages and open questions below refer to those builds. For the current implementation, see [SI integration](SI_STAGE2_OFFLINE.md)._

---

[Wireless overview](README.md) · [SI wireless extension plan](SI_WIRELESS_EXTENSION_PLAN.md) · [Ownership decision](DIO_OWNERSHIP.md) · [SI stack and replug race](../connect-and-usb/SI_STACK_AND_REPLUG_RACE.md)

## 🎯 Recommendation: Option A (Expand Our MHI2Q SI)

**Transfer the donor's behavior, not its code, but its semantics.** The solution is based on four facts recovered up to the decompilation level:

1. **The stock MHI2Q SI already has almost the entire wireless path dictionary.** The `connectionType` enum with `2=WLAN` exists in two string mappers of the stock binary (`0x173148`, `0x1805CC`, base `0x100000`); the `AppState` enum `0x172D5C` contains **0-20 inclusive, identical to the donor**, including `17=PREPARED`, `19=CLEANUP_DONE`, `20=START_RETRY` — those exact states through which the donor conducts wireless connection; the DSI-payload `updateDiscoveredDevices` has a `connectionType` field and is formed by the function `0x183678`. In MHI2Q, the missing elements are not types, but **FSM branches**: prepare-WLAN without MediaConnector, inserting WLAN entries into the discovered list, and USB teardown bypass.
2. **Wireless in the donor is a fine branch over the same architecture, not a separate subsystem.** The only difference between wired and wireless is the predicate `sub_9CCA8` (connectionType == USB), followed by MediaConnector/OTG calls. The `prepareWiFiDevice` branch (`0xBCFD4`) does not touch USB at all: it sets a flag, publishes `PREPARED(17)`, and goes to the usual `startActiveApp` → `CProcessHandling::launch` (ProcessTNG). Reproducing this branch in MHI2Q is a task for a guarded graft of 4-6 patches, not a subsystem porting.
3. **Variant B is blocked by runtime, not adapters.** Donor requires `libcpp-ne.so.5` (only `.so.4` on MU1316; 19 C++ symbols from the donor are not covered: `std::UUID`, `std::ErrorStorage/Output/GlobalErrorHandler`, `locale::_Init`, etc.), compiled as **PIE (ET_DYN, base 0)** among **271 executable files with PIE processes** (all ET_EXEC@0x100000), and has ~12 signature mismatches (`std::string/vector` vs `ipl::basic_string/vector`: `ProcessTNG::setExecutable`, `tracing::Channel`, `servmngt::startApp`, `dsi::ServiceProviderBase::isNotified`, etc.). Additionally, the donor needs **platform services missing on MHI2Q**: ASI client `asi.media.smartphonebluetooth` (provider `SBluetoothDevice` — on MH2p this is the `bluetooth` process), `CWiFiAPInfoProvider` (WLAN service), and another donor binary `iap2connectionmanager` with the same runtime issues. "SI + small adapter" won't work: it results in "two firmware components 6.6 + two new ASI services + ELF rebasing".
4. **In MHI2Q, there is already a channel in the controller-queue equivalent to DSI `connectDevice`:** the trace command `si_connectDevice` (case 4 dispatcher `0x18D13C`, registered in ctor `0x18C6FC` via `tracing::client_helper`) places a `FakeConnectDevice`-job (`0x1286C8`) in the same queue. For ACTIVATE, this can be used without a single new seam.

Recommendation limitation: B remains **a one-time QNX experiment** only if stage A.2 shows that the discovered storage on MHI2Q is harder than expected (see hypotheses). The check is minor (running the donor in disposable QNX will fail on the loader due to `libcpp-ne.so.5` — this almost closes the question).

### Open questions at the October 19 design review

- the exact address/mechanism for inserting the record into the discovered-list MHI2Q (`CDSISmartphoneIntegrationImpl`, list `+440/+448`; IDB-hole analysis `0x182F00–0x183100`, where DSI `connectDevice 0x183020` resides);
- spawn point for child in MHI2Q FSM (analogous to donor's `startActiveApp`/`CProcessHandling::launch`), who calls ProcessTNG and where to implement per-child mode;
- live check that Java/HMI MHI2Q displays the device with `connectionType=2` (the design review identified the DSI type, and the later [Connection manager photograph](README.md) shows the selected Wi-Fi entry).

---

## 📏 Boundaries of Proof

| Binary | Role | SHA-256 | Check |
|---|---|---|---|
| `deploy/smartphone_integrator/smartphone_integrator` | our SI (USB re-arm) | `606236a8…2af3` | matched |
| `deploy/experimental/usb_replug_recovery/bundle_mu1316_p5087/stock/…` | stock MHI2Q | `a25dc981…0d02` | matched |
| `Firmwares/HU/MH2p_US_LB636_P2712/…/apps/smartphone_integrator` | **primary donor** | `e7d9480f…cdc7` | matched |
| `Firmwares/HU/MH2p_US_AUG35_P2873/…` | cross-check | `1d3c35d1…56c72` | matched |
| `Firmwares/HU/MH2p_ER_PO416_P9830_EUROPE/…` | cross-check | `65fb1507…19f30b2` | matched |

Re-arm confirmed by offset **file offset `0x7FDB4` / VA `0x17FDB4`** (`00 30 A0 E3` → `2E 33 09 E0`), matches `patch_si_rearm.py`; previous report at `0x7FD34` was an error, does not reproduce here.

Addressing: **donor** — IDB `Firmwares/HU/MH2p_US_LB636_P2712/…/smartphone_integrator.i64`, Thumb/PIE, imagebase 0 (VA = address in IDB). **MHI2Q** — IDB `Firmwares/HU/MHI2Q_US_AUG22_P5087_MU1316/…/smartphone_integrator.i64`, ARM, base `0x100000` (VA in IDB includes base). Levels of evidence: **[code]** (decompilation/disassembly, verified), **[execution]** (requires live observation), **[hypothesis]** (inference, requires verification).

Changed IDA databases (saved `idb_save`, only function names, bytes unchanged): both listed above `.i64`. Raw artifacts: `build/si-mh2p-re-20261018/` — `donor_p2712_core_findings.md`, `donor_p2712_fsm.md`, `donor_p2712_teardown.md`, `mhi2q_extension_points.md`, `compat_verdict.md` + original rabin2-JSON from `build/si-integration-plan-20261018/`.

Donor feature: PIE + `LDR/ADD PC`-getters for event names — part of xref-network (vtable-slots) in IDB are zeroed by relocations; where the slot is not read, it is marked. All key claims below are based on direct decompilations of functions, not on strings.

---

## 🏗 Donor MH2p (P2712) Architecture

SI — a set of ActiveObject's, messages routed **by string names** of jobs/events through `CMediaActiveObjectMediator` (logs `enqueueJob/enqueueEvent broadcast`, `0xE2A60–0xE2F5C`) **[code]**. Direct lineage with MHI2Q: same mediator, same classes, same `AppState`-dictionary.

```mermaid
flowchart TB
  accTitle: Wireless CarPlay in donor MH2p
  accDescr: SI consumes BT-events from the platform's Bluetooth process via ASI, maintains an mDNS browser, launches iAP2 in a separate child process, and distinguishes USB/WLAN with a single predicate in FSM.
  bt["Bluetooth platform process\nDiscovery, RFCOMM, OOBT-pairing"]
  srv["asi.media.smartphonebluetooth.ISmartPhoneBluetooth\nSI = SERVER (CSmartphoneBluetoothWrapper)"]
  wlan["Platform WLAN service\nCWiFiAPInfoProvider → onEvent_wifiChanged"]
  dns["CDNSServiceDiscoveryService (inside SI)\nDNSServiceBrowse/Resolve/GetAddrInfo"]
  iap2["iap2connectionmanager\nSEPARATE child SI"]
  det["CDeviceDetection\nonEvent_bluetoothDeviceInserted/Removed"]
  dp["CSmartphoneIntegratorDataProxy\ndevice records, identity, wireless flag"]
  fsm["CSIStateRunning FSM\nonJob_connect / onEvent_appState"]
  mc["MediaConnectorHandler / OTG\nONLY if connectionType==USB"]
  spawn["startActiveApp → CProcessHandling::launch\n(ProcessTNG) → dio/child"]
  dsi["DSI smartphoneintegration\nupdateDiscoveredDevices / appState"]
  bt --> srv --> det --> dp --> fsm
  wlan --> dp
  dns --> det
  iap2 --> dp
  fsm -->|"USB"| mc
  fsm -->|"WLAN: prepare without MediaConnector"| spawn
  mc --> spawn
  fsm --> dsi
```

Key points **[code]** (decompiled in this session):

| Topic | Function (VA donor) | What is set |
|---|---|---|
| BT-insertion | `0xB0EC0` `CDeviceDetection::onEvent_bluetoothDeviceInserted` | Full flow: search/create record, auto-enable wireless, wait for `connectDevice()` |
| BT-removal | `0xB07A0` `…onEvent_bluetoothDeviceRemoved` | Remove presence only if no active SmartphoneApp |
| wireless-update | `0x97D38` `DataProxy::iap2WirelessCarPlayUpdate` | 5GHz gating, BT prerequisite, state `+272` (1=disabled/2=enabled) |
| 5GHz | `0x8DBBC` `Controller::onEvent_wifiChanged` | Config flag 134 (`enable5GHzCountryAdaption`); ignored if off for Wireless CarPlay |
| dedup identity | `0x97684` `DataProxy::mergeDevices` | Canonicalization by unique-info, second ID is transferred |
| FSM connect | `0xBEC4C` `StateRunning::onJob_connect` | Gates: present → powerState → coding → FEC → method → type |
| wireless prepare | `0xBCFD4` `prepareWiFiDevice` | Flag 512, `PREPARED(17)`, without MediaConnector |
| spawn | `0xBC2E0` → `0xC2C94` | `startActiveApp` → `CProcessHandling::launch` (ProcessTNG) |
| FSM appState | `0xBF828` `onEvent_appState` | 20 cases; retry/timeout/cleanup-machine |
| wifi-teardown | `0x8F288` `Controller::onJob_carPlayWifiDeviceDisconnected` | Dispatch to state slot `vtable+32` with force=1 |
| DSI publication | `0xBD690` `Controller::updateDiscoveredDevices` | Build list `sub_9704C`, proxy `s_pInstance+3644` |

### Identity and Registration (Question 1)

**Structure of `SBluetoothDevice`** (ASI event from platform BT) **[code]** (`0xB0EC0`):

| Offset | Field |
|---|---|
| +144 (u64) | `macAddress` |
| +152 | `friendlyName` (UnicodeString8) |
| +192 | `rfcommDeviceName` |
| +272 (enum) | `deviceType`: 0=UNKNOWN, 1=AVRCP, 2=IAP2 (`0x4A108`) |
| +280 (u64) | `deviceFlags` |

**Registration Stream [code]**: `sub_9124C(proxy, btdev)` searches for an existing deviceID → if not found, `sub_99B08(proxy, kind=2, info)` allocates a new one → `sub_96E9C` (create) or `sub_94FA0` (update) presents the record → notifies the controller (`s_pInstance+3864`, `sub_AC590/AC93C`). Then, it switches based on the record state (`sub_9CDCC`): "fresh" case → state=1 and notifies (`s_pInstance+4856`); "IAP2 session in progress" case → "Waiting for required IAP2 information"; "active" case → "Waiting for (dis)connectDevice() to decide whether the device shall be used for media playback or CarPlay" — i.e., **the wireless device does not connect automatically after insertion: it waits for DSI `connectDevice`** (from the user/HMI) or auto-enable wireless.

**Stable Key**: identity-tuple log `0xED648` — `connectionType, macAddress, rfcommDeviceName, usbDeviceNumber, productID, vendorID, serialNumber`; `CSmartphoneAppWrapper` writes `usbSerialNumber=%s, bluetoothMacAddress=%s` (`0xF14AC`) — **one record carries both transports**, and `mergeDevices` (`0x97684`) on re-detection finds a record with the same unique-info and canonicalizes the ID (*"deviceID=%i is now known as deviceID=%i"*). Persistence: `prepareUniqueIDsPersistentMap` (line `0xEE874`, consumer `0x96D00`).

**Record Predicates [code]**:

| Function | Condition | Meaning |
|---|---|---|
| `sub_9D970` | `*(u16*)(rec+52)==0x05AC ‖ rec+168==2` | Apple device (VID) or BT type |
| `sub_9D9B0` | `(rec+408 & 2) && rec+168≠0` | BT identity and capability bit present |
| `sub_9DA90` | `9D970 && 9D9B0 && rec+272==2` | full wireless CarPlay enabled |
| `sub_9D0B0` | `sub_9CE94(rec,{2},{2})` | wireless feature in enabled state |
| `sub_9F7CC` / `sub_9D010` | — | enable / disable wireless on record |

**stored vs present**: two DataProxy containers — `present` `[104]/[105]` and the second list `[236]/[237]` (active applications); record `{deviceID, …, info@+8}`; merge skip flags — mask `0x10000` (`sub_90BA8`).

**Connection with iAP2**: The phone identity enters through `iap2DeviceUUIDUpdate` (`0xDD010`) and a bit mask "required IAP2 information" (`sub_9CDD0` received vs `sub_9D8A4(rec+232)` required); only then does mergeDevices start from `0x97D38` when the mask is full — *"Received all required IAP2 information for UUID=%s"*. **HU deviceID and phone identity do not merge**: deviceID is an internal SI counter, while UUID/mac are fields in the record.

### Boot of receiver and FSM (questions 2, 3)

**Who starts CarPlay-child [code]**: in the donor, the child (including wireless) starts **the SI itself** — `startActiveApp` (`0xBC2E0`) → `CProcessHandling::launch` (`0xC2C94`: `ProcessTNG::setExecutable 0xC35A0`, `start 0xC3618`, pid → `s_sPidPath 0x10E580`). No component outside DIO starts it. `iap2connectionmanager` is also a child SI (config `CHILDREN_IAP2CONNECTIONMANAGER_*`).

**Wireless connect order [code]**:

```mermaid
sequenceDiagram
    accTitle: Donor MH2p — wireless CarPlay connect
    accDescr: BT insertion creates a record, iAP2 information and 5GHz availability enable wireless, DSI/user connect starts the WLAN branch without MediaConnector, spawn does the SI itself.
    participant bt as bluetooth-platform
    participant si as SI FSM
    participant ip as iPhone
    participant dio as CarPlay child
    bt->>si: SBluetoothDevice (BT-insertion, ASI)
    si->>si: record {mac, name, type=IAP2} — auto-enable wireless if Apple+BT+5GHz
    ip->>si: iAP2 UUID/info (via iap2connectionmanager child)
    si->>si: required-IAP2-info mask full → mergeDevices
    Note over si: DSI connectDevice(deviceID, method) — user/HMI decision
    si->>si: onJob_connect: coding/FEC/method-gates
    si->>si: sub_9CCA8=false (WLAN) → prepareWiFiDevice: flag 512, PREPARED(17)
    si->>dio: startActiveApp → ProcessTNG launch
    si-->>si: child appState STARTING→STARTED→INITIALIZING→INITIALIZED
    ip->>dio: mDNS-announcement of the phone → SI-browse resolves
    dio-->>si: appState/media
    si-->>bt: DSI connectionStateChanged to the outside (to HMI)
```

Cold connection **works without a pre-started DIO** — DIO starts the SI at `startActiveApp`; there is no cycle "phone waits for receiver, SI waits for phone" in the donor because the receiver's mDNS browser lives **within the SI itself** (`CDNSServiceDiscoveryService`, imports `DNSServiceBrowse/Resolve/GetAddrInfo/ProcessResult`) and operates on the list `m_presentCarPlayDNSServices` **[code imports and static objects `0x10E788`/`0x10E820`; live order of browse↔spawn — [hypothesis], confirmed in stage 3]**.

**Wired-vs-wireless condition [code]**: `sub_9CCA8(ctx){ return *(int*)(ctx+8)==1; }` — `EConnectionType` (mapper `sub_9DEE8`): **0=UNKNOWN, 1=USB, 2=WLAN**. Calls to MediaConnector handlers (`0xB4554` Prepare, `0xB5238` Cleanup, restart-stack `sub_5CAEC`, USB stack `sub_AFE10`, `SI_VerifyPortResetForAppState 0xBCEE8`) stand **only** after this predicate in `0xBEEA/0xC0130/0xC0176/0xC04B6`.

### Errors and teardown (question 4)

| Trigger | Donor behavior | Does USB affect it? |
|---|---|---|
| Failure before spawn (gates `0xBEC4C`) | Failure in connect, retry-queue `+1662..1667`, auth-chip queue (`"Queuing connect request… Authentication chip in use"`) | No |
| Startup timeout | AppState 14 → case 9 (`0xBF828`): WLAN → `cleanupWiFiDevice 0xBD1B0`; USB → `Cleanup+portReset` | WLAN: No; USB: Yes |
| ERROR_RUNTIME + retry | `prepareWiFiDevice`: if there is MAC (`record+120`) → **IAP2-reset** ("wake up device from Low Power Mode", `sub_9CBE8`, `BLUETOOTH_IAP2RESETTIMEOUT`), otherwise `START_RETRY(20)` | none |
| Exceeded retries | `downTime`-queue (`+1920`, restart-delay `s_pInstance+2432`) | WLAN: No |
| Wi-Fi loss | DNS-removal → `CControllerInternalJob_CarPlayWifiDeviceDisconnected` → `0x8F288` → state slot `vtable+32` with force=1 → teardown session | No |
| BT-disconnection while media active | `0xB07A0`: if active SmartphoneApp — **presence preserved** (*"Device not removed… active SmartphoneApp"*, `removedFlag`: 0=NONE/1=ACTIVE/2=IGNORE) | No |
| iAP2-error/reject | `Iap2ConnectionError/IdentificationRejected` broadcast (`0x58C30`) + iAP2-reset by timeout | No |

Key donor principle: **three independent channels of loss** (BT-bootstrap / Wi-Fi-DNS / iAP2-protocol) are handled separately; USB-recovery is never called in any wireless path **[code]**.

### 5 GHz (question 8)

Condition for the string `"5GHz access point is not available…"` — `sub_97D38`: enable request (`a4=1`) when `DataProxy+1520 == 0` → failure (`grant=0`). Flag `+1520` sets `onEvent_wifiChanged` (`0x8DBBC`), which **is completely disabled by config** `CHILDREN_CARPLAY_WIRELESS_ENABLE5GHZCOUNTRYADAPTION` (check `sub_63184(134)`; disabled → *"Ignored for Wireless CarPlay. 5GHz country adaption is disabled."*). Event source is the platform `CWiFiAPInfoProvider` (`WLANDeviceUpdated`, AP structure `ssid/bssid/channel/crypto/password`, AP string `"Audi_MMI_2121 5GHz"`). There is a debug-job `FakeWifi5GHzOnOff`.

Type breakdown: this is **platform policy MH2p** (5GHz-AP availability from WLAN service + country adaptation), not a CarPlay protocol requirement: in the donor, this is an admission condition SI, not iAP2/MFi limitation. Configurable. For our 2.4 GHz test: **SI adaptation is not needed if the gate is not to be moved to a port** (availability flag is constantly true in our graft). Physical iPhone compatibility with 2.4 GHz-AP does not prove it — hardware testing (vphone protocol already showed this, radio did not).

---

## 🔍 Target MHI2Q: What Exists and What Does Not (Questions 1, 5, 10)

| Mechanism | MHI2Q today | Donor | Proof |
|---|---|---|---|
| connectionType enum {0,1=USB,2=WLAN} | **exists** (2 mappers) | identical | MHI2Q `0x173148`, `0x1805CC`; donor `sub_9DEE8` |
| connectionMethod-mask | **exists**: `0x01=MIRRORLINK, 0x02=CARPLAY, 0x04=GAL, 0x08=CARLIFE` (`0x180EDC`); DSI-mask→internal `0x170C68`: `1→2, 2→0, 4→0, 8→1, 32→3` | {CARPLAY=2, GAL=4, MIRRORLINK=1, CARLIFE=8, ALIBOX=0x20} | both [code]; live check slots GAL/CARLIFE in `0x170C68` |
| AppState enum 0–20 (PREPARED/START_RETRY…) | **exists, identical to donor** | identical | MHI2Q `0x172D5C` — full switch 0..20 |
| Device records | discovered-list in `CDSISmartphoneIntegrationImpl` (embedded in `CSIStateRunning+232`): count `+440`, array `+448`; record: `+0` deviceID, `+16` u16 vendorID (gate `0x16925C` case3 compares **0x05AC**), `+28` connectionType, `+32` bit-mask methods (`0x168F8C`: internal 2→bit0, 0→bit1, 1→bit2, 3→bit3), `+44` deviceFlags (`0x168D4C` set / `0x168DFC` clear), `+200` state | same model | agent RE, [code] |
| Source of records | **only QNX usbd**: `CUSBConnection::usbConnect 0x15EDCC` → callbacks `0x15D76C/0x15D758/0x15D780` → `sendEvent 0x15D660` → `CDeviceDetectionEvent_DeviceInserted/Removed/UpdateConnectionState` (vtables `0x1BEB10/0x1BEB30/0x1BEAF0`) | + BT + DNS sources | [code]; BT/DNS versions strings and code in MHI2Q **not present** |
| DSI | `connectDevice(deviceID, method)`, slot `0x1C15FC→0x183020`. `updateDiscoveredDevices 0x183678` has a 0x24-byte payload `{deviceID, deviceName, connectionType, deviceAddress, connectionMethod}`, a state filter {0,2} and requestType 1/2. | Same schema, confirmed in ems_table | [code] and ems_table.json |
| ASI appState | SI — **client** `asi.media.smartphoneapp.ISmartPhoneApp` (proxy ctor `0x1679DC`, ikey `CD4FD849-…`, reply-reg `C2B7AEDC-…`); `OnEventAppState 0x186B00` (`+1240` appId, `+1244` oldState, `+1256` deviceID → gate `0x168F28`, `+1260/1264` retries, `+1376` portReset, `+1378` teardownIndication, `+1380` restartMe) | same chain DIO→ASI→SI | [code] |
| Controller-queue channel | **exists**: `CTraceCallback` (ctor `0x18C6FC`, dispatcher `0x18D13C`): `si_connectDevice` case4 → enqueue `FakeConnectDevice 0x1286C8`; also `si_disconnectDevice`, `si_factorySettings`, `si_fakeSWDL*`, `si_flush`, `si_stopApplication` | similar through mediator | [code]; channel requires existing record |
| Wireless subsystem | **completely absent**: 0 lines/import `dns_sd`, BT-services, 5GHz; `WIRELESS*` line — USB class-code enum, not CarPlay | full | grep + imports [code] |
| USB re-arm | our patch `0x17FDB4` (AND R3,R9,LR,LSR #6) — keep | donor equivalent not required | [code] |

**Consequences for registration [output, code]**: to have "phone appear in stock SI list", insert a record in the discovered list with `connectionType=2`, vendorID=0x05AC, appropriate method mask, and valid `state` (∉{0,2} for publication), and trigger `updateDiscoveredDevices 0x183678`. Neither action requires new objects: the list and function already exist. Direct Java model 4239/4552 write is not needed and not considered.

**appState-correlation (question 5)**: MHI2Q `0x186B00` correlates appState with the device via `+1256 deviceID` and `+1240 appId`; sender/instance identity in payload is absent — the plan already requires a barrier/drain between child generations; RE confirms this: a delayed event from an old DIO with the same deviceID is indistinguishable without an external barrier. What stops the startup timer and what does STARTED mean: in the donor HMI report, it is delayed until `INITIALIZED` (case 5, field `+1928`, `HmiReportDelayExpired`); the timer is armed upon spawn (exact function not found in donor or MHI2Q — [hypothesis]: monitor-thread `CProcessHandling`; for the port, it is important that the budget `startupTimeout 10000` in `carplay_child.json` is already measured by our loads).

---

## 🗺 Table of correspondences MH2p → MHI2Q (question 12 compressed to portable entities)

| Donor P2712 (VA) | Role | MHI2Q-equivalent | Adaptation method (variant A) |
|---|---|---|---|
| `SBluetoothDevice` ASI-event (`0xB0EC0`) | identity source | **none** — Rust daemon | graft: `UPSERT_PHONE` → insert record in list `+440/+448` (fields `+0/+16=0x05AC/+28=2/+32/+44/+116/+36`), then call `0x183678` |
| `sub_9124C/99B08/96E9C/94FA0` | search/creation | accessor-family `0x168F28/0x168D4C/0x168DFC`; exact insertion not pinned | stage 1: pin insertion address (candidate cluster `0x16EEF4`); trampoline reuses accessors |
| `iap2WirelessCarPlayUpdate` (`0x97D38`), flags `+272/+408/+1520` | wireless state record | none | side-table next to record (do not change layout) OR bits in `+44` deviceFlags (free constants DEVICE_FLAG_*) |
| `mergeDevices` (`0x97684`) | deduplication of two transports | none | graft: match by mac/serial on UPSERT (we have authoritative identity from Rust — dedup simplifies to "find by key") |
| `onJob_connect` gates (`0xBEC4C`) + `sub_9CCA8` | USB/WLAN Split | MHI2Q `0x188070` → `0x1800B0` always USB | **main show**: trampoline in the prepare branch: if record `+28==2` → wireless-prepare (flag, `PREPARED(17)`) instead of `MediaConnectorHandler_prepare 0x1800B0` |
| `prepareWiFiDevice` (`0xBCFD4`) / `cleanupWiFiDevice` (`0xBD1B0`) | WLAN prepare/teardown | none | port logic in graft-code (dozens of lines, not a subsystem) |
| `startActiveApp`/`CProcessHandling::launch` (`0xBC2E0/0xC2C94`) | spawn child | there is (ProcessTNG in libosal; call point not pinned) | stage 1: find spawn point; per-child mode — spawn specification parameter/environment |
| retry/timeout case 9 (`0xBF828`) | errors | `0x186B00` (same structure, documented in SI_STACK) | for WLAN recordings, route in soft-cleanup (not `SwitchPort/RestartDeviceStack/stopncm`) |
| `onJob_carPlayWifiDeviceDisconnected` (`0x8F288`) | wifi-loss teardown | none | graft: our event source (Rust/mDNS) → the same `vtable+32` state slot (or directly to the cleanup function) |
| `CWiFiAPInfoProvider` + flag 5GHz `+1520` | admission | none | do not transfer; set constant available=true in graft |
| `CDNSServiceDiscoveryService` (in SI) | mDNS Browser of the Phone | **No; mDNS today in Rust/bridge** | Do not transfer ownership of mDNS to SI (Rust-infrastructure retains ownership of mDNS); SI does not become a second browser |
| `iap2connectionmanager` (child) | iAP2 stack | Implemented in Rust on MHI2Q | Leave the donor bootstrap disabled (see below). |
| `CSmartphoneBluetoothWrapper` (ASI BT server) | reception of BT events | none | do not transfer; events flow from Rust through our controlled input (trace-channel/local endpoint) |
| DSI `connectDevice(method)` / `si_connectDevice` case4 | ACTIVATE | Both are present. | use as is: ACTIVATE = `FakeConnectDevice` enqueue (`0x1286C8`) or DSI |
| DSI appState/updateDiscoveredDevices payload | Output to the HMI | Identical | No adaptation required |

**Bootstrap Ownership Boundaries (Question 7)**: the donor iAP2/MFi/SDP bootstrap fully resides in `iap2connectionmanager` + the platform's BT process. In variant A, the donor bootstrap **is not activated at all** — there is no code or service in MHI2Q; Rust remains the sole owner of RFCOMM/iAP2/MFi. The minimal event set that SI expects from the "transport" is replaced in the port with two of our inputs: UPSERT_PHONE (identity) and ACTIVATE (trace-case 4). There is no dual ownership of the iAP2 transport **[code: SI has no iAP2 stack in MHI2Q]**.

---

## 📊 Summary enums and structures (proofs)

### EAppState (identical in both; MHI2Q `0x172D5C`, donor `sub_9DC9C`) [code]

`0 UNKNOWN, 1 STARTING, 2 STARTED, 3 SERVICE_STARTED, 4 INITIALIZING, 5 INITIALIZED, 6 DEINITIALIZING, 7 DEINITIALIZED, 8 STOPPING, 9 STOPPED, 10 SERVICE_STOPPED, 11 ERROR_SETUP, 12 ERROR_RUNTIME, 13 TIMEOUT_WATCHDOG, 14 TIMEOUT_STARTUP, 15 TIMEOUT_SHUTDOWN, 16 PREPARING, 17 PREPARED, 18 CLEANUP_RUNNING, 19 CLEANUP_DONE, 20 START_RETRY`

### EConnectionType [code] (MHI2Q `0x173148`; donor `sub_9DEE8`)

`0=UNKNOWN, 1=USB, 2=WLAN`

### EConnectionMethod-mask [code] (MHI2Q `0x180EDC`; donor `dword_EE93C`)

`0x01=MIRRORLINK, 0x02=CARPLAY, 0x04=GAL, 0x08=CARLIFE` (donor additionally `0x20=ALIBOX`). DSI `connectDevice(deviceID, method)` on MHI2Q waits for this mask; CarPlay = `0x02`.

### Record MHI2Q discovered-list [code]

`+0` deviceID · `+8/+12` search key · `+16` vendorID u16 · `+28` connectionType · `+32` supported types mask · `+36` deviceAddress · `+44` deviceFlags · `+116` deviceName · `+200` state. Container: count `+440`, vector `+448` (fallback `+232/+240`). Flag constants in symbols.json: `CARPLAY_VERIFIED 0x1B2F74`, `CARPLAY_TEMPORARY_BLOCKED 0x1B2724`, `IAP1_LAUNCHED 0x1B2F90`, `DEACTIVATED 0x1B2F60`.

### Donor recording (wireless fields) [code]

`+52` vendorID u16 · `+120` MAC (retry path) · `+162` vendorID (activeApp context, `sub_9CD48`) · `+168` connectionType/identity · `+176` capability bits (check `&4`) · `+232` required-IAP2-info mask · `+272` wireless state (1/2) · `+408` capability flags (bit1 = BT-identity).

---

## ⚙️ Minimal intervention points (question 10, option A)

All seams are in **re-arm SI** (`606236a8…`), guarded graft following existing practice (4-byte re-arm + `LD_PRELOAD` hooks). Nothing in this touches the wired path when the feature is disabled.

| # | Seam | Mechanism | Content |
|---|---|---|---|
| 1 | Insert WLAN record | guarded call from adapter after SI initialization (not in loader-constructor) | create record (reuse accessors `0x168D4C/0x168DFC` + found in stage 1 insertion), fields from "MHI2Q record", `connectionType=2`; trigger `0x183678` |
| 2 | ACTIVATE | **no seam**: trace channel `si_connectDevice` (case 4, `0x18D358` → `0x1286C8`) or DSI `connectDevice` | passed through existing mechanism; requires existing record (seam 1) |
| 3 | Wireless prepare | trampoline **at `0x1800B0` entry** (all 3 call sites covered by one slot, see Q4) | if record `+28==2`: wireless flag, push `PREPARED(17)` equivalent, do not call MediaConnector; otherwise original |
| 4 | Spawn mode | **interposer `spawn` (libc) in si_adapter.so** — no SI bytes: envv for path carplay_startup.sh (Q1) | per-child `MHI2Q_DIO_OWNER_MODE=wireless` in envv of specific spawn; do not touch global SI environment |
| 5 | Wireless-cleanup | trampoline **at `0x17FC48`** (12 calls in 6 FSM functions covered by one slot, see Q4) | for WLAN recordings: minimal cleanup (child stop/reap + record release) **without** `SwitchPort/RestartDeviceStack/stopncm/otg`; reads until context reset; invariants Q5 |
| 6 | Wifi-loss entry | local endpoint adapter → task in controller-queue | consumer = donor semantics `0x8F288` (state slot with force=1); socket worker only queues tasks |
| 7 | appState barrier | outside SI (stage 4 plan) | drain ASI queue between generations; RE confirmed absence of sender-identity in payload |

Anti-patterns (from plan and Landmines, confirmed by RE): do not change layout of native objects (side-table instead of fields), do not initialize graft in `.init_array`, do not call FSM from socket thread (only queue), do not touch SI global environment, preserve bytes `0x7FDB4`.

For variant B, the minimal set would be (for the protocol, not the plan): provide `libcpp-ne.so.5` or staticize 19 symbols, relink PIE→ET_EXEC, 6 signature shims, 2 missing libcomm methods, 4 minor symbols, and write **two new ASI services** (BT provider `SBluetoothDevice` and WLAN-info) + move `iap2connectionmanager`. This is the numerical justification for choosing A.

---

## 🧪 Plan for first disposable checks (disposable QNX, without HU)

1. **Native discovery without USB** (stage 2 plan): candidate SI with slots 1–2; send UPSERT via local endpoint → observe in slog `updateDiscoveredDevices`-payload (string `\n\tdeviceID=%i, deviceName=%s, connectionType=%s…` at `0x1B56D4`) with `connectionType=WLAN`; negative: duplicate, rename, remove, state-filter.
2. **SI-owned child**: slots 3–4; ACTIVATE via `si_connectDevice` → in FSM logs, path should be prepare-without-MediaConnector and spawn wrapper with `MHI2Q_DIO_OWNER_MODE=wireless`; counters for forbidden operations (SwitchPort/`start_stack::`/`stopncm`) must remain zero — fixture must **fail** the test if they appear (not "stable success").
3. **Wireless timeout without USB recovery**: non-responding vphone → `TIMEOUT_STARTUP` → cleanup via slot 5; assert: `carplay0` unchanged, `usb_ctrl1` without `start_stack` records, retry goes to downtime queue.
4. **Reconnect**: repeated UPSERT+ACTIVATE with the same key → same deviceID (dedup), one new child.
5. **USB priority**: plugging in a USB recording (via fixture MediaConnector) during an active wireless session → proper teardown of the WLAN branch and a regular wired path; return to policy.
6. Only then — Rust/vphone (the donor's order "BT→identify→wifi→DNS→spawn→receiver→StartSession" is transferred to an asynchronous gate daemon, which already waits for the receiver pi).

Each step records: candidate SHA, diff manifest of patches, slog lines with addresses, counters of forbidden operations.

---

## ⚠️ Hypotheses, Risks, Unknowns

| # | Assertion | Level | How to Verify |
|---|---|---|---|
| 1 | Java/HMI MHI2Q correctly displays `connectionType=2` | hypothesis (type exists in DSI/mappers) | disposable QNX: fake DSI-client publishes WLAN device → observe j9/HMI logs |
| 2 | Insertion point in discovered list = cluster `0x16EEF4` | hypothesis (IDB-hole `0x182F00–0x183100`) | define functions in IDB; host-fixture on original instructions |
| 3 | Slots `0x170C68` for GAL(4)→0 and CARLIFE(8)→1 | questionable (CARPLAY 2→0 is agreed) | live run of `si_connectDevice` with different methods |
| 4 | Startup timer arm'ed in spawn mechanism | hypothesis | tracing on disposable QNX upon finding the spawn point |
| 5 | Browser donor starts before spawn (otherwise cold-start cycle) | hypothesis (order browse↔spawn) | stage 3 vphone: cold attempt without pre-launched DIO |
| 6 | Physical iPhone agrees to 2.4 GHz AP | out of statics | hardware test (stage 7 plan); vphone protocol already passed |
| 7 | State filter `∈{0,2}` will not hide our recording | code, but values of state to be chosen upon insertion | step 1 of the verification plan |
| 8 | Late appState from old DIO | known risk of the plan | barrier stage 4; RE confirmed absence of sender-identity |
| 9 | PIE/libcpp-blockers are not eliminable with "small blood" | code-fact | if desired — disposable QNX launch of the donor (will crash on the loader) |
| 10 | CarPlay media does not require SI-browser (our Rust-mDNS equivalent to the donor's) | architecturally justified | vphone stage 6 already partially proved independence of discovery |

---

## 🔌 Hybrid Scheme: Open Questions, Closed by Verification (2026-10-19, addition)

The hybrid "small SI expansion + si_adapter.so with changeable logic" is accepted as the main one. The number of trampolines **is not finalized** — it is fixed after the checks below. Questions 1–4 and 7 are closed by static analysis at the decompilation level; 5–6 are covered by build_candidate.py contracts.

### Q1. Per-child environment — closed [code]

`ProcessTNG::start` (libosal `0x5244C`) only blocks, checks for "no live child", and calls `startChild`. The mechanics are in **`ProcessTNG::startChild` (libosal `0x518A8`, file `osal/qnx/ProcessTNG.cxx`)**:

- `argv` is built from `this+24` (executable, set with `setExecutable`) and a vector of arguments;
- **`envv` is built from the ProcessTNG's own vector** (`this+40` counter, `this+44` array, step 24 bytes, concatenation `name=value` + `strdup`) — these are the `envs` from `carplay_child.json`;
- fd-map 0/1/2 (stdin/stdout/stderr, with `/dev/null` substitution), `inheritance_t` with priority and signal mask;
- final: **`spawn(path, 3, fd_map, inherit, argv, envv)`** — QNX-native spawn, environment is **an explicit argument**, `environ` from the parent is not used, `putenv` does not affect child processes.

Consequence: per-child injection — **interposer `spawn` from libc** (the call to libosal goes through the GOT in libosal; preload is bound earlier; DT_SYMBOLIC does not interfere — `spawn` in libosal is not defined). The interposer sees the entire tuple `(path, fd_count, fd_map, inherit, argv, envv)`, and for a matching path (carplay_startup.sh), it adds or replaces envv entries and calls the real `spawn`. No bytes SI, no environment leakage to gal/mirrorlink/carlife (each spawn gets its own envv). `setExecutable`/`start` remain passive interposers (key and log).

### Q2. Adapter start point — solved without a new seam [code]

- Thread start: the first call to any interposer from the lifecycle-whitelist — in SI, this is guaranteed to be `servmngt::Application::reportAppRunMode` (PLT `0x1151FC`, call `0x154BBC`), `reportSystemRunMode` (`0x1156A0`, call `0x154BF4`), `setWatchdogPeriod` (`0x1151CC`, call `0x154DA4`) — all from `CServiceManagementApp` (region `0x154B60–0x154E00`, IDB analysis hole, code readable). The constructor remains inert (Landmine `.init_array`).
- Readiness — not the order of initialization, but a **checked predicate**: `Impl+144 == 2` (set by `startClass 0x180944` upon successful "Startup triggered") **and** a valid controller instance. Until the predicate is satisfied, the adapter does not publish slots or accept work; changing run-mode repeats lifecycle-calls — start is idempotent.
- The single worker of the adapter handles polling; it also owns the SI socket and queue.

### Q3. Entry into SI queue — mechanism secured [code]

- Job: a fresh heap object **0x28 bytes**: `operator new(0x28)` + ctor `0x129394` (helper `0x1293D8`); fields `+0` vtable, `+8` AO-id of the target, `+28` deviceID, `+32` method.
- Enqueue: `Mediator_enqueueJob 0x13F4F4(job, oob)` — validates AO-id (1..5), logs `[CMediaActiveObjectMediator] enqueueJob`, and queues it to `sub_13F22C`. Producer wrapper `FakeConnect_enqueue 0x1286C8(listener, deviceID, &method)` (calls: trace case 4 `0x18D358`, teardown case 19 `0x1871D4`).
- Dispatcher: `Job_dispatch_toListener 0x128DBC` resolves the listener by AO-id (`0x128978`) and calls the **virtual slot of the listener `vtable+24(listener+4, job[7]=deviceID, job+32=&method)`**. The behavior belongs to the listener of the controller, not the job.
- Ownership: the job is allocated for each request and passed to the mediator via a pointer; deletion occurs on the SI side (deletion takes place in the dispatch AO cycle; pin this in stage 1).

Adapter queue contract: adapter jobs have a **standard 40-byte layout**, allocated via SI helper; discriminator is a reserved value `method` (adapter opcode); a **trampoline to the listener dispatcher** (path `0x1653C0`/`0x165390`) directs the adapter opcode to the adapter handler, while everything else goes to the original. This ensures all SI mutations are performed on the controller thread, sequentially with `onJob_connect`/appState, and are fully SI-owned. The "safe job transfer" test = runs a no-op job through this pipeline before any mutations.

### Q4. Cleanup/Prepare — inventory/cleanup of [code] calls

| Function | Physical call locations | Output |
|---|---|---|
| `MediaConnectorHandler_prepare 0x1800B0` | 3: `0x1877DC`, `0x187800` (both in `0x186B00`), `0x18830C` (in `0x188070` onJob_connect) | patching call-sites is meaningless |
| `MediaConnectorHandler_cleanup 0x17FC48` | **12 in 6 functions**: `0x18641C`(×2), `0x186B00`(×3: `0x187430/0x187484/0x187554`), `0x187DD0`, `0x188BE4`(×2), `0x189888`(×2), `0x18A3F8`(×2) | only input to central function |

⇒ logical patch = **physical patch on input** `0x1800B0` and `0x17FC48` (one slot each): covers timeout, retry, crash, watchdog, final cleanup, and all FSM states in one place each. The final number of trampolines fixes stage 1 (expected ~4: prepare-entry, cleanup-entry, record insertion, dispatcher-opcode; no startup-patch in Q2).

### Q5. Adapter Failure Contract and Zero Slot

- **Routing decides not by the adapter but by the trampoline**: it reads the type of the record from the native context (`connectionType`) known before the slot call. For USB recording, the slot may not be called at all (the trampoline goes directly to the original). For wireless recording, **fall-through to the original USB path is forbidden by the trampoline's construction** regardless of the adapter's response — the adapter only chooses between wireless processing options.
- The response "slot == 0" (no adapter) is safe only in the stock world: wireless recording cannot exist without the adapter that created it, so "no adapter" implies no wireless session, and a zero slot is equivalent to stock. The invariant check is in the fixture.
- A live adapter that stops responding: a bounded timeout on the slot response; on timeout, "adapter degraded": new wireless activations are prohibited (adapter flag + slot stub), the current session ends **only** via the wireless path (cleanup seam), never redirected to USB. The degradation counter is in the adapter status for Rust.

### Q6. Versioned Slot Contract

```c
/* one published table; trampolines know only the root address */
struct si_adapter_table {
    uint32_t magic;        /* 'SIAx' */
    uint32_t abi_version;  /* incompatible change => SI is not linked */
    uint32_t table_size;   /* sizeof at the SI-patch build time */
    /* slots by indices known trampolines */
    int32_t  (*prepare)(void *app_ctx, int retry, int *verdict);
    int32_t  (*cleanup)(void *app_ctx, int error, int port_reset, int *verdict);
    int32_t  (*job_opcode)(uint32_t device_id, uint32_t opcode);
    /* ... the final set fixes the 1 stage ... */
};
```

- Publication: the adapter prepares a table in its memory, then **one atomic pointer write** to the reserved SI word (root slot) with a memory barrier; trampolines read the root on each call (caching is impossible — no stale pointers are created).
- No unload: the updated `.so` on disk is applied **on SI restart**; the working adapter is not unloaded, and slots are not re-bound on the fly.
- Memory for the table is allocated by the adapter; the mutable word is in SI (one pointer), its placement is covered by the SI byte revision.

### Q7. DSI Observation — Where the Code

`updateDiscoveredDevices 0x183678` builds the payload from records and sends it through `(*(sink_vtable + 24))(payload, requestType)` — a virtual call to the SI object's sink; serialization and IPC proceed with the **already serialized** bytes. The result: the structural payload at the PLT boundary is not accessible; intercepting "ready payload" would add another byte seam for observation — we do not do this. Observation channels: (a) slog string `\n\tdeviceID=%i, deviceName=%s, connectionType=%s…` (`0x1B56D4`) — full payload as text; (b) adapter-specific inserts (we know what we added); (c) if needed, observation at the comm level later. For acceptance testing, (a) is sufficient.

---

## 📍 Next Implementation Milestone (revision after hybrid checks)

**1 Step — prove the adapter loop without wireless logic.** (1) si_adapter.so: inert constructor, start worker from the first lifecycle interceptor, check the readiness predicate (`Impl+144==2` + controller), publish the slot table, local endpoint; (2) `spawn` lifecycle interceptor with per-child env injection for path carplay_startup.sh; (3) minimal SI-patch for slots: dispatcher opcode + inputs `0x1800B0`/`0x17FC48` as pass-through, slot for record insertion — after the IDB hole is defined `0x182F00–0x183100`. Exit criterion: the disposable QNX adapter loads and publishes the slot table; no-op job passes `enqueue → dispatch → adapter handler on the controller thread → correct deletion`; the next wired-connect receives a per-child variable only from the carplay-child (gal/mirrorlink — no changes); bytes `0x7FDB4` remain untouched; without the adapter, the factory behavior is maintained.

**Step 2 — Native discovery and wireless prepare/cleanup.** Insert slot for WLAN record (reuse accessors `0x168D4C/0x168DFC` + fixed insertion), call `0x183678`, wireless branches on prepare/cleanup inputs with Q5 invariants. Then, the order follows the plan from the "First Executable Checks" section above.

### Step 1 Status (2026-10-19): built; 31/31 host tests; QEMU run completed

Code in `wireless/si/` ([README](../../wireless/si/README.md)); artifacts — `build/si-wireless-stage1/` (`STAGE1_RESULTS.md`, manifest). Candidate — **inplace variant** `bb07fcdf…`: phdr table remains in place (only entry 0 PT_QNX is replaced with a hook-PT_LOAD R+X), rwx on `0x1C6000`, root word at the end of the .bss section `0x1C5E00` (mprotect not needed).

QEMU (disposable QNX 6.5, isolated IFS): **loader accepts the candidate** — SI reaches an init-abort identical to the original in the same environment (abort is ecological: no service environment; A/B confirmed). Working: adapter interposers, fail-safe guard cava, **end-to-end per-child envv injection** (`MHI2Q_DIO_OWNER_MODE=wireless` reaches the child only on matched path), stripping `MHI2Q_SI_HOOK*` from children's envv.

Platform facts, closed by the run: appended PT_LOAD → **ENOEXEC** with any placement/flags; **mkifs normalizes e_phoff** (IFS test validated only through a copy in /tmp); **mprotect-on-text = EACCES** (runtime patching of .text is impossible — static inplace graph required); .bss section tail is writable.

Not completed in QEMU: SI publish + ENQ NOOP (SI aborts before AO mediator initialization — requires a service environment: HU fixture or extended emulation). The October 20 vehicle run below supplied the missing queue evidence.

- **Candidate SI** `5a2bcb2a…` (811 008 bytes) from re-arm input `606236a8…`: three ARM trampolines (`0x1800B0`, `0x17FC48`, `0x128DBC` → kava) + RWX page `0x1C6000` (sig/ver/**root**@`0x1C6008`) + 7×32 phdr table at the end of the file. Content did not shift: diff = 36 bytes of hooks + `e_phoff`/`e_phnum`. Trampolines verified instruction-by-instruction with capstone.
- **si_adapter.so** `a6de3784…`: exports exactly `spawn/system/open/open64`, `.init_array`=4 (no constructors — cfg via `pthread_once` in interceptors), emutls=0; `spawn` interceptor does per-child envv injection only for `carplay_startup.sh` and defensively removes `MHI2Q_SI_HOOK*` from all children; worker publishes slot table in root after signature check; status socket returns counters and accepts `ENQ` (run job through SI queue: alloc `0x1293D8` → fields → enqueue `0x13F4F4`).
- **Tests** `test_si_stage1.py`: 31/31 PASS (build, self-verify, reject invalid hash, limit diff, disassembly contract for trampolines, ELF/cave contract, native envv set).

The October 19 fixture left the following checks for a system with native services: live loading of candidate ldqnx.2; `STATUS→published=1`; `ENQ NOOP` → adapter handler on controller thread and correct job SI deletion; confirmed `controller_ao_id`; per-child variable only for carplay-child; USB counters on wired baseline.


## ✅ Physical check of Stage 1 (2026-10-20)

[HU Test Protocol](SI_STAGE1_HU_TEST.md): original re-arm SHA matched; candidate launched by servicemgr, adapter published table, native queue processed and deleted NOOP. Owner confirmed USB CarPlay, disconnect, and reconnect; SI retained PID. This updates the historical status of previous sections. Stage 1 covered wired operation. The subsequent [SI-owned wireless implementation](SI_STAGE2_OFFLINE.md) documents registration, admission and cleanup.

## 🔧 Fixes after Stage 1 review (2026-10-19)

Root `0x1C5E00` now explicitly included in zero-filled BSS extension with RW `p_memsz` to `root+4`; undefined page tail accessibility is no longer a basis for writing. Original file-backed data and addresses are not shifted.

Current implementation status is detailed in the [source README](../../wireless/si/README.md). Previous QEMU runs and hashes above refer to historical builds; they do not confirm the fixed candidate. This cycle's QEMU/vphone/HU were not run or changed.

| Error | Fix | Verification |
|---|---|---|
| Consumed-job: PUSH 6 registers, POP 5 | Full register restoration, then `r0=0` | ARM: SP/LR/registers and native prolog as oracle |
| Root literal does not involve reading the table | The literal contains VA root, with a separate LDR to dereference it | Each handler is actually called and its arguments are checked |
| A zero writable-word was considered a candidate signature | The generated guard checks ELF/PHDR, re-arm, entries, critical native bytes, the entire RX hook page | The same C guard with modified bytes and read failures |
| Process-wide SIGSEGV/siglongjmp for probing | Safe `pread` through `/proc/<pid>/as`, without signal handlers | Reading errors return disabled |
| Publishing before SI readiness | Controller singleton + DSI Impl startup state + registered listener; re-check before publish/ENQ | Positive/negative C readiness snapshots |
| Environment namespace and duplicates | Removal of `MHI2Q_SI_HOOK`/`MHI2Q_SI_HOOK_*`, replacing all key duplicates, exact path/basename | Native environment set, 10000 mutations, ASan/UBSan |

The worker start is now implemented through three lifecycle PLT-interceptors; generic open/spawn/getenv do not create threads. The production and diagnostic .so files are separated: only diagnostic contains the BSP `slogf` shim. Both builds require compiler-only `.init_array=4`, with no emutls and an exact set of exports. The default environment injection is empty: assigning wireless to all CarPlay-child instances by name is not allowed; for the stage-1 fixture, the value is explicitly set.

Readiness: controller `s_pInstance` at VA `0x1C5928`, Impl pointer `controller+0xCC4` (store `0x16637C`), startup complete `Impl+0x90==0` (callback `0x180724`), job-listener registry `0x1C3C90[AO=1]`, listener thunk `0x1653C0`. Fixed and confirmed on HU 2026-10-20: previously, pending state `2` and another mediator table `0x1C5118` were mistakenly used. `addUniqueID` refers to the stored identity; the mere presence of this primitive does not close present/discovered registration.

Host set: **192 ARM executions**, **30 C guard scenarios**, native environment tests with **10000 mutations seed=47426351**. New guards check only pinned runtime ranges, and the full SHA-256 of the candidate/adapter and sources are recorded in the manifest/build receipts. Prepare/cleanup ABI stage 1 is notify-only: wireless routing is not implemented, requiring a separate contract with native context.

The October 19 review required actual SI publication, native NOOP dispatch and job deletion. The October 20 vehicle run recorded all three. The old identical early abort for original/candidate does not prove the correctness of unexecuted seams. The cause of the last io-pkt crash is not determined; high host load alone does not prove environmental flake.
