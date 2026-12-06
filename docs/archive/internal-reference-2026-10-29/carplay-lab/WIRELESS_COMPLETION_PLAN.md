# Wireless completion: audio, HMI and full cycle

> Historical snapshot, preserved on 2026-10-29. Commands, status and implementation claims below describe earlier revisions. Use the [current guide](../../../carplay-lab/WIRELESS_COMPLETION_PLAN.md) for maintained instructions.

_2026-10-23 UTC · MHI2Q MU1316/P5087 · plan implementation and code/inventory of saved results._

[Lab](../../../carplay-lab/README.md) · [Validated Results](../../../carplay-lab/WIRELESS_MEDIA_VALIDATION.md) · [Physical Tests](../../../wireless-carplay/WIRELESS_PRODUCTION_CHANNELS.md)

---

## 📊 Inventory as of 2026-10-23

Current sources and saved reports with hash comparison have been verified. This is an inventory, not a full runtime test. No major phase of this plan is fully closed; individual components and optimizations are implemented and have local acceptance testing.

| Phase | Status | What Exists | What is Missing for Closure |
| --- | --- | --- | --- |
| 0. Contracts and Baseline | Partial | Codecs, 102 alias, native DSI/ACK chain, and initial reports investigated; latest receiver hashes match | Full MainHigh control/clock contract, native policy/A2DP/HFP contract, confirmed USB↔WLAN connection, and fresh review-kit |
| 1. MainHigh RTCP | Production engine not implemented | AAC/Opus data path; receive-only UDP endpoint in test peripheral | Real control exchanges, clock/retransmission/loss/drift acceptance without this model |
| 2A. Menu and Policy | Partial | Two records/prefixes, actual name, default Yes/No and default remember; SI single-owner and same-RFCOMM recovery | Three USB/Wireless/Auto settings, general persistence/policy, boot/existing-BT and lost RFCOMM, repeat trip protection, dual phone policy |
| 2B. HMI-Audio Focus | Integration not completed | Native SI and actual J9/HMI loaded, NOOP queue works; DSI callbacks exist | Wireless admission → SI-owned DIO → actual Java audio grant/ACK in one profile; A2DP/HFP handover and car-audio acceptance |
| 3. Joint Bench | Partial | Separate native codec/lifecycle tests, vphone AAC/APAC PCM, host transport stress | Simultaneous actual vphone 110/111 + AAC/APAC + mic + native HMI, long PCM/drift, full recovery/dual phones/failures |
| 4. HU | Only historical partial acceptance | On the previous build, the owner confirmed wireless main/input/AltScreen | Fresh kit, sound/microphone/Siri/calls, auto-connect on boot, policies, two phones, loss/recovery, and fast zoom; latest HU state is wired recovery |

### Locally Implemented and Verified

- AAC/Opus encode/decode, AU reorder, RTP wrap/duplicate handling, and 102→native100 alias. Buffered 103 uses the same wired AAC/APAC path.
- The vphone was sending APAC 5.1 and real-time AAC to independent PCM verification before the build. This build included explicit HMI/QSA/receive-only-control models; it was not a full production audio session.
- Reducing AU payload movement, separating video 110 from the audio registry, and independent RX/TX at the media/codec levels.
- Generations protect data and late free/reset/teardown/forget; selective teardown preserves a new stream within the same session; short send does not reuse nonce.
- Native ARM/QNX confirms the current AAC PCM during held Opus transmission. Host ASan/UBSan/TSan, six negative controls, and two wireless builds have successful reports.
- Wired/Wireless names/prefixes, retained stock consent, and same-link recovery have code and their local checks. They are not equivalent to the full Stage 2A policy.

### User Functions: Exact Border

| Function | Current Readiness |
| --- | --- |
| Only Wired / Only Wireless / both off | New UI settings and their enforcement are not yet implemented |
| Separate Auto Switch | Not implemented; remember-checkbox does not replace it |
| Unified phone policy for two transport streams | Not implemented; reliable USB/WLAN integration is not established |
| Already-connected BT on startup | Not accepted; existing recovery applies to authenticated RFCOMM, not all BT states |
| Automatic Wi-Fi recovery | Implemented/locally verified for same-link; HU and recovery of missing RFCOMM are not accepted |
| No without remember → silence until the end of the trip | New trip-scoped suppression is not yet implemented |
| No with remember | Stock selection saving exists; promising no repeated popup for all native errors/restarts is not yet possible |
| Manual retry after random No | Stock connect/consent mechanisms exist; full new wireless UX is not yet accepted |
| Two phones | Single-owner/BUSY protection exists; preferred/last-used selection, full handover, and call protection are not closed |
| Simultaneous BT audio and CarPlay | Stock routing/focus mechanisms exist; required wireless A2DP/HFP coordination is not accepted |

### Confirming Reports

| Report | Evidence confirmed in this inventory |
| --- | --- |
| `build/wireless-validation-20261023/receiver-audio/result.json` | PASS; all six current source hashes matched, including two adapters, header, and tests |
| `receiver-audio/stock-stream-result.json` in the same directory | PASS; all five source hashes matched; `native_aac_rx_during_blocked_opus_tx=true` |
| `build/wireless-validation-20261022/native-spatial/run8-apac-aac-pass/acceptance.json` | Historical vphone PCM PASS; `production_ready=false`, `physical_audio_verified=false`, `rtcp_clock_retransmission_verified=false` |
| `build/wireless-validation-20261022/hmi-si/acceptance.json` | Eight startup/NOOP/render/process checks PASS; wireless media is not yet connected to this HMI profile |
| `build/wireless-validation-20261022/media-stress/result.json` | Transport model PASS; all five code hashes matched; physical Wi-Fi/presented FPS not accepted |
| `build/si-wireless-stage2/integrated-features/integrated-receipt.json` | Historical PASS with test phone/peripherals; 297 source hashes matched, 16 changed. This is not the acceptance of the current common bundle |

In the last comparison, the SI adapter, Rust control/probe, capture probe, exports map, HTTP/audio/wireless modules, build/test/doc-map scripts, and OMX sink changed. Recompiling only the receiver does not update this common matrix. Machine-readable inventory: `build/wireless-validation-20261023/inventory/result.json`.

Practical order of continuation: finish stage 0 contracts; implement production MainHigh endpoint; develop menu/policy 2A; connect actual HMI audio grant; then the vphone/QNX profile and new HU acceptance. A pass on an open port or separate codec does not fully complete the corresponding goal.

## 🎯 Result and Work Order

Goal — daily wireless CarPlay: predictable connection from the menu and automatically, stock audio/microphone, both screens, clear phone selection, and recovery after loss of connection. Wired, buffered 103 and APAC 5.1 support remains part of the goal.

**HMI — a separate mandatory stage**, including user menu and audio resource delivery. Menu/policy can be developed simultaneously with RTCP; full audio focus is verified after transport readiness. Joint stress testing begins after these components are connected.

```mermaid
flowchart LR
    accTitle: Wireless completion acceptance sequence
    accDescr: Contracts establish audio and user policy. Transport and menus can progress independently; real HMI focus joins them before full-cycle stress and physical vehicle acceptance.
    contracts[0. Contracts and initial build] --> transport[1. MainHigh RTCP]
    contracts --> menu[2A. Menu and policy SI]
    transport --> focus[2B. Stock audio focus]
    menu --> focus
    focus --> combined[3. Joint Bench]
    combined --> vehicle[4. Testing on HU]
```

| The foundation is in place | What remains to be completed |
| --- | --- |
| vphone → QNX: real AAC and APAC 5.1 with PCM check | Real MainHigh control engine instead of bench-only receive-only endpoint |
| Stock SI, DIO, and Java HMI are brought up; SI queue is verified | Integrate wireless admission, custom menu, DSI, and audio focus in one profile |
| Phone names, separate wired/wireless records, stock Yes/No memory | Full transport policy, auto-pairing, rejections, and dual phone support |
| Recovery with saved RFCOMM is implemented and locally verified | Bluetooth-enabled boot, RFCOMM recovery, real phone, no reconnection prompts |
| Independent RX/TX and data/cleanup checks are verified | Long-term joint sessions and physical acceptance |

Foundation: [current matrix](../../../carplay-lab/WIRELESS_MEDIA_VALIDATION.md), [recovery and consent](../../../wireless-carplay/SI_STAGE2_OFFLINE.md#-automatic-media-recovery-with-unchanged-bluetooth), [TransportDevicePolicy.java](../../../../java_patch/com/luka/carplay/core/TransportDevicePolicy.java). The last class currently handles the representation and initial remember-checkbox, not the entire connection policy.

## 🔎 Step 0 — Fix Contracts

1. Save the original build, hashes of SI/adapter/demon/hook/Java, configurations, and latest results. New acceptance testing should be tied to a single agreed-upon version of all components.
2. For MainHigh 102, restore the exact control protocol using saved vphone packages, iOS code, and available native implementations: packet types/lengths/directions, addresses/ports, keys/auth, sequence/timestamp, synchronization, retransmissions, and session end. The RTCP name does not imply full compatibility with any RFC parser.
3. Determine which part of stock210 can be used without replacing the receiver and what needs to be added to the wireless adapter. Distinguish MainHigh control, separate session timing, and buffered management.
4. Restore stock SI/Java fields for consent, auto-activation, method prohibition, and leading phone selection. Fix exact DSI events for audio focus and supported A2DP/HFP commands.
5. Identify which confirmed USB and WLAN recordings belong to the same phone. Names and matches/presumed equality of BT/Wi-Fi MAC addresses do not suffice.

**Completion Criterion:** protocol log table with sources, resource lifecycle table, and user solutions table. Unknown operations are explicitly listed; numerical budgets for synchronization/recovery are recorded before acceptance testing.

Current reproducible boundary: iOS requires `controlPort` for 102; stock100 does not return it. [Bench endpoint](../../../../tests/carplay_lab/qnx/vphone_audio_peripheral.c) only accepts control UDP packets. Its presence does not confirm synchronization or retransmission.

## 🔧 Step 1 — Real MainHigh Control Engine

### Implementation

- Raise the control endpoint for a specific allowed stream until a successful SETUP is published; rollback only the resources of this attempt on error. Return the actual port, not a fake value.
- Bind the endpoint to an authenticated peer, stream, and SI/DIO generation. Verify the format and binding of incoming packets according to the restored contract.
- Add handling for synchronization and request/response retransmission, which are genuinely needed for this profile. Limit the window, memory, number of retries, and time to wait; do not retransmit late or duplicate AU to the predictive decoder.
- Match the RTP sample clock and monotonic playback time considering the chosen frequency, AAC priming, wrap, pauses, drops, and rebuffering. Check the existing AU queue behavior upon emptiness against this contract. Do not substitute the source with synthetic speed or blindly reduce the buffer.
- Integrate the endpoint into the existing lifecycle: cancel/shutdown → finish worker → release. Old callbacks/packets should not enter the next session; RX/TX and registry should not again experience a common long lock.
- Keep APAP/103 on its current path; check compatibility with 102 and voice streams, not moving MainHigh framing to it.

### Checks and End of Step

Host: packet tables, malformed/truncated inputs, wrap, duplicates, late retransmits, window exhaustion, socket/bind/send errors, timeouts, old generation; sanitizers and fuzz parser. QNX: real endpoint and native codec path. vphone: 102 SETUP without a fake `controlPort`, long AAC, and independent PCM comparison.

In a separate test channel, reproduce loss, reorder, delay, duplicate, and outage. Verify actual control exchanges, bounded recovery, and absence of old audio accumulation, not just an open port and a successful player. Save sources and timing results; do not apply network impacts to other VMs or interfaces.

**Completion Criterion:** The current vphone passes SETUP and playback with a production endpoint, control and synchronization confirmed by packets/PCM, fault scenarios pass, and the receive-only model is excluded. The `rtcp_clock_retransmission_verified` flag remains false until this acceptance testing. Physical QSA/dynamics are not yet accepted.

## 📱 Stage 2A — Menu and Connection Policy

### Visible Settings

Save two entries: `Wired - <phone name>` and `Wireless - <phone name>`. Show real connection and availability of the transport; a saved USB phone without a cable does not become an available device.

In the phone settings under Smartphone Integration, offer **three independent options**. Check if checkboxes can be placed in the existing menu on real models/controllers/templates; if the form is different, preserve the meaning of the settings.

| Setting | Action |
| --- | --- |
| USB CarPlay | Enables activation of wired CarPlay |
| Wireless CarPlay | Enables activation of wireless CarPlay |
| Auto-Connect | Enables background activation after previously given consent; disabling does not prevent manual "Connect" |

USB=true/Wireless=false means Only Wired; the reverse means Only Wireless; both true means both are allowed; both false means CarPlay for this phone is disabled. These are CarPlay settings: charging, standard BT pair, and its available built-in functions maintain their lifecycle. Changing the active transport setting applies on the next connection; immediate termination requires a separate "Disconnect" command to avoid breaking the current call.

Do not use remember-checkbox `3200034` as transport permission or as a universal auto-connect. Native phone/user consent and auto-launch preference are different states. Existing initial "remember" selection must be checked together with saved rejections.

Permission settings, consent, and temporary suppression differentiate the phone and transport: rejecting wireless does not revoke previously allowed wired CarPlay. Restrictions imposed by the iPhone itself remain in force and are not overridden by HU policy.

### Source of Truth and Consensus

Java displays settings/status and sends user commands. Activation authority is native SI/controller: authorized transport, consent, current owner, policy version, and command origin are verified before admission and re-verified during job execution. The daemon performs bootstrap/recovery within this solution. UI changes should not trigger DIO bypassing SI.

Preferences are stored through appropriate stock persistence SI; if its fields are insufficient, define one versioned policy-store and migration. Java and Rust receive one policy snapshot without independently stored copies. Settings are bound to the confirmed phone identity; prefix, renaming, and new links do not change them. Independent records preserve independent settings until proven USB↔WLAN connection.

### Already Connected BT and BT-Audio Conflict

After startup, read the actual snapshot of connected devices and SI, not waiting only for a new BT-connected event. With stored consent, allowed Wireless, Auto=true, free owner, and available bootstrap, automatically continue iAP2/CarPlay. If RFCOMM is absent in a live conventional BT pair, it is a separate procedure for its recovery; existing same-link recovery is not considered proof.

BT connection and CarPlay can coexist as connections; simultaneously playing through A2DP and CarPlay one media stream should not occur. During transition, use stock source/focus management: request CarPlay resource, mutually pause A2DP from the same phone, wait for native confirmation. HFP/phone ownership is coordinated through the stock phone stack. Do not break the entire BT link for A2DP termination: bootstrap may be running on it.

At CarPlay completion, restore stock availability of previous sources, considering user-paused state. Do not promise auto-play of previously stopped music. Independently check active HFP call: platform behavior on entering CarPlay may terminate HFP call; background switching in such state is deferred.

### Two Phones

Saved/available phones may be multiple; the number of simultaneously active BT profiles is determined by stock HU capabilities and is checked separately.

- Maximum one active CarPlay and one DIO owner. The second phone is visible/accessable but does not displace the first upon BT/Wi-Fi appearance.
- During a cold start, select the available permitted phone according to the user's explicit preference, then the last successfully used one. If the selection is ambiguous, leave the choice to the menu and do not show two competing popups.
- Manual selection of another phone initiates serial handover: stop the old → native terminal state/resource release → launch the new. New generations are mandatory; there are no two active DIO and back-and-forth switching.
- The allowed USB connection maintains priority over wireless. The disabled wired method should not interrupt wireless connectivity just because of a charging cable. Connecting a second phone via USB and switching during a call have separate tests; active calls should not be interrupted by background auto-connect.

### Failure and random activation

| User event | Required policy |
| --- | --- |
| First Connection | One factory consent request; iPhone consent remains mandatory |
| Yes with memory retention | Save native consent; subsequent auto-connect/recovery allowed without re-entering MMI Yes |
| No without saving / "Not now" | Do not activate; suppress the repeat request until the end of the current trip or an explicit manual "Connect" |
| No with memory retention | Save failure; no automatic requests after rediscovery, new link, or restart |
| Manual Disconnect | Suppress automatic reconnect for that phone for the rest of the trip. |
| Loss of Wi-Fi | Perform bounded recovery with the saved resolution; transport error is not equal to user failure. |
| Incorrect No / User changed their mind | In the phone recording, you can access "Connect" and Auto/Transport settings; explicit action removes the temporary restriction, while a saved refusal changes through a new factory consent request. |

Temporarily suppress binding until a confirmed trip/crank epoch is reached and maintain this suppression upon restart of the demon/SI/HU within the same trip. If a reliable trip boundary is not available, suppress until manual action, rather than repeating the popup on a timer. Availability, discovery, and reconnect events do not automatically clear the failure. An unknown error at launch does not automatically become a user No; retries are limited and do not open a new popup for each attempt.

**Completion Criterion 2A:** real J9 menus control SI and retained policy; reboots do not lose settings; both recordings, two phones, both No types, manual repeat, manual disconnect, and BT load are verified. Prefix/remember tests alone do not meet this criterion.

## 🔊 Stage 2B — Stock Audio Focus

1. Connect the current bench [hmi_si.py](../../../../tests/carplay_lab/qnx/hmi_si.py) to the real wireless admission and SI-owned DIO. A boot/NOOP with live Java is insufficient.
2. Trace the chain `AudioStreamPrepare → native audioType callback → DSI updateMainAudioType → Java audio resource → responseUpdateMainAudioType → native ACK → QSA Prepare/Start`. The [Java lifecycle controller](../../../../java_patch/de/audi/app/terminalmode/dsi/carplay/CarplayDSILifecycleController.java) already has an update and response; check the binding to the current DIO and generation.
3. Remove the dummy HMI ACK from this profile. Absence or failure of the audio resource should yield a real result, not a successful screen with sound on iPhone.
4. Conform A2DP/HFP and CarPlay sources to the rules of stage 2A. Verify release, re-grant, radio/media interruption, mute/volume, and explicit pause.
5. Maintain the stock priority of call/Siri over 103 and return music after call end. Use the [existing audio routing contract](../../../audio/CALL_AND_SIRI_ROUTING.md), do not add a second independent FSM for audio resources.

QSA-periphery in the emulator may remain an explicit model of absent hardware, but replacing ACK is not counted. Real speakers/microphone are accepted on the HU. A cellular call is not considered emulated just because Opus or telephony mode was tested: unavailable vphone speech/call scenarios remain a separate physical check.

**Completion criterion:** Java/HMI actually sets and removes focus on the current SI-owned DIO, native ACK arises from the stock chain, PCM and states match, failure/timeout/old ACK do not activate the next phone call. The interface does not simultaneously show two active media routes for one phone.

## 🧪 Stage 3 — Joint Bench and Long-term Operation

Below is the proposed acceptance test volume, not the already achieved results. Before running the test, fix the source cadence of both screens, clocks, and time budgets from stage 0. Average bandwidth, APAC-reserve model, and a single frame do not replace this profile.

| Profile | Minimum run and verification |
| --- | --- |
| AAC + 110/111 + microphone | 30 minutes of real vphone/QNX: both screens in motion, real AAC, actual Opus uplink; PCM, sequence, drift, latency, and queues |
| Buffered 103/APAC 5.1 | 15 minutes, six channels; pause/play/seek, transitions AAC↔APAC↔realtime, upmix on/off, no change in voice path |
| Total Load | 60 minutes of driving scenarios, quick zoom, music, and microphone; native HMI and factory transmission paths |
| Delays/Losses | Clean channel and fixed fault profiles; no damaged frames/PCM, limited recovery and queues |
| Wi-Fi on/off when BT is paired | 20 cycles: native completion → correct menu → restore without new MMI Yes when Auto is enabled |
| Bootstrap | Loading with BT already connected, loss only of RFCOMM, SI/demon/DIO restarts, duplicate events, and outdated callbacks |
| User failures | No on/off remember, manual disconnect, restart within the same trip, random failure → manual retry; zero unsolicited repeat popups |
| Two phones | Both are available at the start, the second appeared during a media/call, manual handover, active exit, or one failure; exactly one CarPlay owner |
| USB and Policy | Only Wired / Only Wireless / Both / Both Off, USB during wireless, second phone via USB, cable disconnection |
| HMI and Semantics | Now Playing, play/pause/next, cover art, route/lane, GPS/speed together with media; menu state corresponds to the actual owner |

Record application goodput with windows of 10/100/1000 ms, separately track source/received/decoded/posted cadence, queue/waiting for codecs/focus, stop/start latency, RTCP exchanges, duplicates, unprocessed losses, PCM gaps, and clock offset. For a synchronized source of 30 fps, check unique moving frames; if the phone sent fewer frames, the receiver does not add duplicates for the count.

Long-term/repeatable PCM windows are needed: the previous tap 64 KiB does not prove 30 minutes without dropout/drift. A unified time synchronization between the source and receiver is required, considering different monotonic clocks. In the report, separately list the hardware models, unavailable functions, and unverified checks.

**Completion Criterion:** one agreed-upon set of hashes and reports; no crashes/UAF/deadlocks, no two owners, no stale ACKs/cleanups, no generation leaks, no repeat requests after a No, and no unbounded backlog. In a clean channel, there are no unexplained PCM drops/损坏; during a fault, the recovery/latency budgets are met as predefined. Model-dependent tests do not automatically become physical PASS.

## 🚗 4 Stage — Check on the Vehicle

After the bench, assemble a new review-kit with all changes, including physical Identify fix and fresh Java/SI/hook/daemon. Do not declare the old archive as corresponding to the current code. Prepare the test setup, readback hashes, and saved files for manual recovery.

On the HU, perform a real restart of SI through device reboot and verify the running image. Execute wired connect/disconnect/reconnect, wireless from an existing BT pair, audio through an amplifier, real speech/Siri/call, quick AltScreen zoom, A2DP/HFP handover, both phones, all policies/failures, and Wi-Fi recovery. Also check cold boot with two available phones.

The HU retains the restored wired configuration up to this stage. Software and emulator success do not close the 2.4 GHz radio channel, MOST/amplifier, microphone audio, or physical OMX presentation.

**Final criterion:** all mandatory local and physical scenarios passed; no release-blockers hidden by the model, automatic Yes/ACK, or manual BT reconnection. Only after this can production ready be marked.

## 📚 Implementation Points and First Step

| Area | Starting Point |
| --- | --- |
| MainHigh admission and network | [media.c](../../../../hook/wireless/media.c), [advertisement.c](../../../../hook/wireless/advertisement.c) |
| Codecs and lifetime | [audio_stream.c](../../../../hook/wireless/audio_stream.c), [audio_queue.c](../../../../hook/wireless/audio_queue.c) |
| SI policy/controller | [si_controller.c](../../../../wireless/si/si_controller.c), [si_adapter.c](../../../../wireless/si/si_adapter.c) |
| Bootstrap/recovery | [recovery.rs](../../../../wireless/daemon/src/recovery.rs), [si_control.rs](../../../../wireless/daemon/src/si_control.rs) |
| Menu and consent | [TransportDevicePolicy.java](../../../../java_patch/com/luka/carplay/core/TransportDevicePolicy.java), stock TMDeviceControl/NewDeviceHMIHandler |
| Audio focus | [CarplayDSILifecycleController.java](../../../../java_patch/de/audi/app/terminalmode/dsi/carplay/CarplayDSILifecycleController.java), [routing](../../../audio/CALL_AND_SIRI_ROUTING.md) |
| Real phone/PCM | [wireless_audio_lab.py](../../../../tests/carplay_lab/vphone/wireless_audio_lab.py), [audio_playback.py](../../../../tests/carplay_lab/vphone/audio_playback.py) |

First executable task: save the baseline, dissect MainHigh control-packets from existing vphone recordings and list mandatory messages/clock-contract; simultaneously restore native consent/auto-connect/menu fields. The result should be a testable contract allowing endpoint and policy-link writing without fake confirmations.
