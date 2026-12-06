# Connect and USB — archived documentation

> Historical snapshot before the current-state documentation restructure. Commands, status and measurements below belong to their recorded revisions.

*Map of content for how an iPhone gets from a USB plug to a live CarPlay session on MHI2Q — enumeration, role swap, NCM, iAP2, dio, and every way that path wedges.*

---

## 📋 What this section covers

CarPlay on this head unit rides a soldered `0x0424:0x2530` USB hub. The phone plugs in as a host-mode Apple device, the head unit performs a USB role swap so the phone enumerates *us*, then a gadget descriptor brings up an NCM network interface (`carplay0`) over which iAP2 and the CarPlay session run. Every note below covers one segment of that chain or one failure mode of it.

Start with [USB and NCM Connect](../../../connect-and-usb/USB_AND_NCM_CONNECT.md) for the healthy path and its timing. [USB Replug Recovery](../../../connect-and-usb/USB_REPLUG_RECOVERY.md) is the big one — how a single fast replug wedged the whole stack until reboot, and what the shipping build does about it. [PF Firewall](../../../connect-and-usb/PF_FIREWALL.md) and [iOS Version Gate](../../../connect-and-usb/archive/IOS_VERSION_GATE.md) cover two traps that block a connect for reasons that look nothing like USB. [Wireless CarPlay and Wi-Fi](../../../wireless-carplay/WIFI_AND_DISCOVERY.md) answers the recurring "why not wireless" question and retires the 5 GHz myth; [Wireless CarPlay on the Head Unit](../../../wireless-carplay/HARDWARE_AND_DONORS.md) then prices a native port against the factory implementation in a sibling firmware. The complete mod, ABI notes and validation now live in [Wireless CarPlay](../../../wireless-carplay/README.md). For the hub note and the full trap list see [Home](../../../README.md) and [Landmines](../../../LANDMINES.md).

## 📊 The connect path

```mermaid
flowchart TB
  accTitle: iPhone USB to live CarPlay session
  accDescr: Physical USB through the soldered hub, role swap to device mode, NCM interface carplay0, iAP2, dio_manager, and the CarPlay session, with the PF firewall gating the session ports.
  phone["iPhone on USB cable"]
  hub["soldered hub 0x0424:0x2530"]
  host["host mode: phone enumerated"]
  swap["USB role swap"]
  dcd["io-usb-dcd device stack"]
  ncm["startncm mounts carplay0"]
  iap2["iAP2 identify and auth"]
  dio["dio_manager session"]
  pf["PF permits 6030:6032"]
  session["live CarPlay session"]
  phone --> hub --> host --> swap --> dcd --> ncm --> iap2 --> dio --> session
  pf --> session
  classDef primary fill:#dbeafe,stroke:#2563eb,stroke-width:2px,color:#1e3a5f
  classDef success fill:#dcfce7,stroke:#16a34a,stroke-width:2px,color:#14532d
  classDef warning fill:#fef9c3,stroke:#ca8a04,stroke-width:2px,color:#713f12
  class phone,session primary
  class swap,dcd,ncm success
  class pf warning
```

## 🔗 The notes

| Note | What it covers |
|---|---|
| [USB and NCM Connect](../../../connect-and-usb/USB_AND_NCM_CONNECT.md) | The healthy stock connect path, the IPv6 DAD ~1 s hypothesis (lever not implemented), and the levers proven harmless (`-w 10000`, en-dashes, `connect_poll`). |
| [USB Replug Recovery](../../../connect-and-usb/USB_REPLUG_RECOVERY.md) | The replug-wedge: one fast replug kills `io-usb-dcd`, `carplay0` loses carrier, `TIMEOUT_STARTUP` loops. The old startup self-heal was **removed**; the installer patches SI in place and includes the guarded NCM fence and OTG cleanup. |
| [PF Firewall](../../../connect-and-usb/PF_FIREWALL.md) | Why patching `pf.conf` alone does nothing — the live ruleset is per-interface (`pf.ecm0.conf` on LTE). The installer widens all four in place; verify with `pfctl -sr`. |
| [iOS Version Gate](../../../connect-and-usb/archive/IOS_VERSION_GATE.md) | Historical iOS 26/27 BonjourHost regression and binary differences; not a blanket current compatibility restriction. |
| [SI Stack and Replug Race](../../../connect-and-usb/SI_STACK_AND_REPLUG_RACE.md) | Stock `smartphone_integrator` RE: the stack-restart rule and the two race windows behind `start_stack::none`. |
| [Session Lifecycle](../../../connect-and-usb/SESSION_LIFECYCLE.md) | One session from control SETUP to teardown: healthy timeline, the −6030 port collision, generation rules. |
| [HMI Startup and Identity](../../../connect-and-usb/HMI_STARTUP_AND_IDENTITY.md) | Context 78 / displayable 59 start chains and the "Apple CarPlay" main-menu identity. |
| [Vehicle Data To Phone](../../../connect-and-usb/VEHICLE_DATA_TO_PHONE.md) | Wheel speed (PASCD) and vehicle status (range, outside temperature, low-range warning) to the iPhone, the iPhone battery on the cluster phone tab, Siri on a short voice-key press (2026-10-10, not yet in the car). |
| [Now Playing Cold Start](../../../connect-and-usb/NOW_PLAYING_COLD_START.md) | The three start-up rails and the bounded cold-connect path for silent-and-blank connects. |
| [Wireless CarPlay and Wi-Fi](../../../wireless-carplay/WIFI_AND_DISCOVERY.md) | Why iOS has no 5 GHz gate, what the Apple vendor IE actually requires, the phone-side eligibility reason strings, and the 2.4 GHz hardware limit and the current wireless implementation boundary. |
| [Wireless CarPlay on the Head Unit](../../../wireless-carplay/HARDWARE_AND_DONORS.md) | Factory MH2p behavior, same-chip MU1439 donor, and the Bluetooth plus pairing/media gaps filled by the offline mod. |

## 💡 Truth levels

Claims are tagged **[car]** confirmed on the unit, **[decompile]** from reverse engineering, **[code]** read from the current repo, **[open]** hypothesis.

- The replug-wedge cause is **[car]**.
- Code state **[code]**: the normal startup wrapper does not perform physical USB recovery. `custom.sh` patches SI in place, installs the fingerprint-gated NCM fence and repoints OTG cleanup; `scripts/prepare_install.sh` stages those components. Their directory name `experimental` is not their current release status.
- The owner confirmed connection and reconnection stability as closed on 2026-09-17 ([September vehicle report](https://github.com/luka-dev/mib2q-carplay-rgi/blob/5e9fbc49092b78e577d401ad456388c35ebd8196/TODO.md#L5-L10)) — an acceptance report, not a recorded A/B of each recovery component.
- The IPv6 DAD cost is a strong **[open]** hypothesis, never measured HU-side.

Provenance lives in `docs/sources/USB_REPLUG_RECOVERY_RUNBOOK.md`, `docs/connect-and-usb/USB_REPLUG_RECOVERY.md`, and `docs/connect-and-usb/USB_AND_NCM_CONNECT.md`.
