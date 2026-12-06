# Wireless implementation and acceptance ledger

_Current implementation with dated laboratory and vehicle results. Each receipt applies to the build and peripherals named in that run._

[Laboratory overview](README.md) · [Wireless overview](../wireless-carplay/README.md) · [SI implementation](../wireless-carplay/SI_STAGE2_OFFLINE.md)

This is the shared status reference for lab and wireless guides. A passing codec test, native SI startup and a vehicle session establish different things. Implementation status comes from source; a test result applies only to its recorded artifacts and substituted peripherals. This documentation review did not run a new vehicle or full-system acceptance test.

## Test profiles

| Profile | Real components exercised | Explicit boundary |
| --- | --- | --- |
| Host unit/contract tests | Compiled parser, state, queue, codec and policy code | Synthetic inputs and substituted platform services |
| Native ARM/QNX fixtures | Stock SI/DIO/210 receiver and candidate native modules, depending on fixture | Synthetic phone, coding/FEC or peripheral providers must be listed in the receipt |
| Native vphone/QNX media | iOS sender, real bootstrap/receiver paths, captured video and codec PCM | VM Ethernet association, software-MFi fixtures and modeled QSA/OMX/HMI boundaries; inspect the selected profile |
| Real SI and J9 startup | Native SI, real Java HMI, controller queue and NOOP dispatch | Startup does not establish wireless media admission or a Java audio-focus grant |
| Physical HU | Actual radio, OEM authentication hardware, amplifier, microphone and display | Evidence applies to the installed/read-back kit; an earlier build does not accept the current candidate |

Synthetic HMI acknowledgements must be named as models. Receive-only MainHigh control is a codec-isolation model. Software-MFi success is not proof of authentication with an unmodified physical iPhone.

## Implemented baseline

- Existing SI owns the CarPlay child and admission. Rust owns bootstrap/recovery; the standalone DIO supervisor is an earlier integration path.
- SIW2 requests and CPRX operations bind work to SI/daemon/link/session generations. Native terminal state and child exit govern cleanup and re-admission.
- Paired stock210 control, main/AltScreen media and semantic channels have dedicated native fixtures. AAC receive and Opus transmit have independent execution paths; buffered APAC follows the existing type-103 path.
- Same-link recovery can restart media within a retained authenticated RFCOMM generation. It does not implement reopening a lost RFCOMM connection.
- The MMI shows separate USB and Wi-Fi entries. Java handles the connection menu and USB handover. SI applies wireless admission policy and records consent, refusals and the last-used phone.

Sources: [SI ownership](../wireless-carplay/DIO_OWNERSHIP.md), [media contracts](WIRELESS_MEDIA_VALIDATION.md), [recovery.rs](../../wireless/daemon/src/recovery.rs), [TransportDevicePolicy.java](../../java_patch/com/luka/carplay/core/TransportDevicePolicy.java).

<a id="remaining-gates"></a>

## Implementation and validation

### MainHigh control

Production type-102 audio opens its own control socket, records the RTP/NTP clock anchor, requests missing packets within a bounded retry window and authenticates retransmissions before returning audio to the jitter queue. The host tests exercise clock sync, sequence gaps and retransmission handling. The earlier receive-only laboratory peripheral isolated the codec and measures a different path. [Control engine](../../hook/wireless/mainhigh_control.c) · [Media integration](../../hook/wireless/media.c) · [Control tests](../../tests/mainhigh_control_test.c)

### Connection policy and lifecycle

The Connection menu exposes USB CarPlay, Wireless CarPlay and internet sharing. The menu sends auto-connect enabled to the daemon. SI checks the wireless and auto-connect settings before automatic admission, honors refusal records, and can defer to the last-used phone. Java handles a USB device arriving during wireless playback and applies charge-only policy when USB CarPlay is disabled. The two transports keep distinct native device identities. [SI controller](../../wireless/si/si_controller.c) · [Persistent policy](../../wireless/si/si_policy.c) · [Java transport policy](../../java_patch/com/luka/carplay/core/TransportDevicePolicy.java) · [Handover tests](../../tests/TransportDevicePolicyTest.java)

The [October specification](../archive/internal-reference-2026-10-29/carplay-lab/WIRELESS_COMPLETION_PLAN.md) lists the original scenarios. To diagnose a particular cable insertion, correlate native USB discovery, the MMI selection, SI admission and the final active transport in the same session.

### Native HMI and audio focus

The December 4 P5087 capture records TerminalMode acquiring entertainment focus and the Java HMI reporting the CarPlay source in focus. In the same capture the wireless hook negotiated MainHigh AAC and the audio sink opened six channels at 48 kHz. The October fixture exercised startup and a modeled ACK. Neither observation measures speaker output during a call, refusal, timeout or interrupted handover.

A2DP/HFP handover also needs acceptance: keep bootstrap connectivity, coordinate media focus through the native stack and avoid background switching during a call. Siri/call preemption must follow the [existing audio routing contract](../audio/CALL_AND_SIRI_ROUTING.md). Physical microphone/speaker and cellular-call behavior require the HU.

### Combined laboratory session

Individual video, AAC/APAC PCM, mic and lifecycle tests do not establish their simultaneous operation with real HMI. Planned acceptance scope:

| Scenario | Required evidence; these are targets, not completed results |
| --- | --- |
| AAC + moving 110/111 + mic | 30 minutes, independent PCM comparison, Opus uplink, bounded queues, latency and drift |
| Buffered APAC 5.1 | 15 minutes, six-channel routing, pause/seek, codec transitions and UpMix changes |
| Combined load | 60 minutes with map motion, rapid zoom, music, mic and native HMI |
| Network faults | Loss/reorder/delay/duplicate/outage with protocol exchanges and explicit recovery budgets |
| Same-BT Wi-Fi recovery | 20 cycles, native cleanup, no extra consent when already permitted |
| Lifecycle and policy | Boot, SI/daemon/DIO restarts, two phones, USB priority, all permission combinations and refusals |
| Semantics | Now Playing, media keys, cover art, route/lanes and location together with media |

Record source/received/decoded/presented cadence separately, queue age, PCM gaps, clock offsets and generation cleanup. A bounded short PCM tap does not prove a long dropout-free run. Use corrected clock mapping; do not count repeated pictures as unique 30 fps output. Set numerical fault/recovery budgets before acceptance, and retain the actual manifest and models with every result.

### Physical HU

The October rollback concluded the stage test. The [Connection manager photograph](../wireless-carplay/README.md) shows Wi-Fi CarPlay selected on the MMI. The December P5087 logs below also record video, MainHigh audio and native focus during wireless playback. For a new end-to-end acceptance run, use a matched kit with read-back hashes and the running SI image/generation established after restart. Check wired connect/disconnect/reconnect, wireless from an existing BT pair, OEM authentication, actual 2.4 GHz radio, amplifier audio, microphone/Siri/calls, A2DP/HFP handover, rapid zoom, boot, two phones, refusals and Wi-Fi recovery. Emulator success cannot establish MOST/acoustics or physical OMX presentation.

## Evidence index

These are dated records, not a claim that the current working tree passed again. Generated results are local/ignored and may be absent from a fresh checkout.

| Recorded profile | Evidence location | Scope |
| --- | --- | --- |
| Receiver audio, 2026-10-23 | `build/wireless-validation-20261023/receiver-audio/result.json` | Six input hashes matched at review; codec/data-path PASS |
| Stock stream concurrency, 2026-10-23 | Media guide's stock-stream receipt | Five hashes matched; AAC RX continued while Opus TX was blocked |
| Native AAC/APAC, 2026-10-22 run 8 | [Audio/PCM guide](WIRELESS_MEDIA_VALIDATION.md) | PCM passed with named models; production/physical/RTCP flags remain false |
| Native SI + J9, run 8 | [HMI profile](WIRELESS_MEDIA_VALIDATION.md#real-hmi-profile) | Startup and SI NOOP passed; no media-focus acceptance |
| Transport stress | [Media stress](MEDIA_STRESS_TEST.md) | Five hashes matched at review; transport model, not Wi-Fi hardware |
| SI integrated features | [Archived SI receipts](../archive/internal-reference-2026-10-29/wireless-carplay/SI_STAGE2_OFFLINE.md) | Prior review found 297 matching inputs and 16 changed; not current-kit acceptance |
| P5087 physical HU, December 4 | Local capture `build/hu_logs_2026-12-04_1005/001/` (`e2p_train.txt`, `tmp/carplay_hook.log`, `tmp/carplay_java.log`) | Wireless screen-110 frame counters, type-102 AAC SETUP, six-channel audio sink and native entertainment focus. MainHigh reported zero retransmissions in the sampled interval. |
| October physical runs | [HU record](../wireless-carplay/STOCK210_HU_TEST.md), [SI boot record](../wireless-carplay/SI_STAGE1_HU_TEST.md) | Historical installed-kit observations |

For a new acceptance run, assemble one matched kit with `python3 wireless/si/build_si_review.py --full-cycle`, retain its manifest, then run the applicable native and physical profiles. Do not upgrade a dated PASS to current acceptance solely because a command still builds.
