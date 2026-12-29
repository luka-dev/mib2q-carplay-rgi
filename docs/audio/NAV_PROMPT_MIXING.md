# Navigation Prompt Mixing

**CarPlay settings → Audio → Navigation Prompt Mixing** sets how far CarPlay music dips while a CarPlay navigation prompt speaks. Choose **Stock** (the default), **Gentle** or **Minimal**. The change takes effect at the next prompt. ([#233](https://github.com/luka-dev/mib2q-carplay-rgi/issues/233))

| Choice | What happens to CarPlay music under a prompt |
| --- | --- |
| **Stock** | Unchanged from the stock MMI: the car's fixed lowering, with its depth set by the car |
| **Gentle** | The hook lowers CarPlay music by about **8 dB** (gain 0.398) |
| **Minimal** | The hook lowers CarPlay music by about **4 dB** (gain 0.631) |

The prompt itself is untouched. It still plays on `ann3_dio_ann` with the existing gain described in [Call and Siri Routing](CALL_AND_SIRI_ROUTING.md).

---

## 🔗 Stock behaviour

iOS sends `duckAudio(duration, volume)` before a prompt and `unduckAudio(duration)` after it. The stock path is DSI `DSICarplayListenerImpl.duckAudio` → `CarPlayDSIManager` → `SmartphoneManager.duckAudio` → `new AudioLowering(ctx, true, duration)` → `RequestAudioConnectionWithDuration(TMAudioConnection.LOWERING)`. On unduck it calls `ReleaseAudioConnection(LOWERING)`. **[decompile]**

`SmartphoneManager.duckAudio` ignores `volume`, so the depth is whatever the car's mixer applies to the entertainment source for a LOWERING connection. The CarPlay connection IDs from `DIOAudioConnection` are `ANNOUNCEMENT = 154`, `LOWERING = 155` and `MEDIA = 162`. **[decompile]**

**The prompt is routed by ANNOUNCEMENT, not by LOWERING.** In all five stock jars (US MU1316, EU MU1329, CN MU1003/MU1301/MU1404) **[decompile]**:

- `TMDeviceControl$SM$BaseState$DiscoveredState$Busy$SubsystemActive$Active.enter()` requests `ANNOUNCEMENT` unconditionally when the device subsystem becomes active (`IAudioManager.createAudioConnectionRequest(ANNOUNCEMENT, false)`, which `AudioManager` turns into `RequestAudioConnectionWithoutSync`).
- `DeviceVariantsHandling.cleanupAfterDeviceDisconnected` releases `ANNOUNCEMENT` and `LOWERING` when the device goes away. Nothing releases `ANNOUNCEMENT` when navigation ownership moves back to the MU.
- `StateHandlerImpl$10` / `$11` ("Navi: MU → Device", "Nobody → Device") request `ANNOUNCEMENT` again. This mod's NAVI-ownership seam (`convertAppState` replaces incoming app state 2 with `CarPlayAppState(0,0,0)`) means these two never run here. The `Active.enter()` request does not depend on navigation ownership, so the seam does not affect it.
- `DIOAudioConnection.getAudioRoutes` returns the iOS announcement route (`IOS_ANNOUNCEMENT`, ATIP route 11/3) only for connection 154, and only while it is audible (`FADEDIN` or `STARTED`). Connection 155 returns no route at all.
- In MIBRoot both are announcement-class sources on the speakers: 154 → `eSRC_ANN_AMP_DIO_ANNOUNCEMENT` (0x473), 155 → `eSRC_ANN_AMP_DIO_LOWERING` (0x474) ([MIBRoot routing](../sources/INTERNAL_AMP_MIBROOT_ROUTING.md)). Which of them makes `ann3_dio_ann` reach the speakers is decided in the DMM audio manager, outside MIBRoot, and has not been traced. **[inferred]**

The Apple receiver SDK (`AirPlayReceiverPOSIX.c`) turns the duckAudio dB value into a linear volume (default 0.2, −14 dB) and a duration (default 500 ms) before it calls the platform delegate. **[SDK source]**

## ⚙️ Gentle and Minimal

With **Gentle** or **Minimal**, Java checks each `duckAudio`. It takes the duck itself only when every condition below holds. In all other cases the duck goes to stock unchanged.

| Condition | Source |
| --- | --- |
| The iOS main audio is media | `DSICarplayListenerImpl.lastForwardedAudioType == 2`. This value is kept across track gaps and cleared when the MMI takes main audio or the session resets. |
| CarPlay is the car's entertainment source | `SoundProcessingProfiles.isCarPlayEntertainmentSource()`, meaning CarPlay is connected and holds the AudioManager focus (TerminalMode appId 43/48). Radio, USB and Bluetooth stay on stock. |
| No call, Siri or ringtone is active | `appStatePhoneOrSpeech`, `mainAudioPhoneOrSpeech` or `GatedPhoneService.hasActiveCalls()` |
| Stock's ANNOUNCEMENT connection is audible | `IAudioManager.getAudioObservableForAudioConnection(ANNOUNCEMENT).get().isAudible()` (`FADEDIN` or `STARTED`). If it is not, skipping LOWERING could leave the prompt with no route, so stock keeps the duck. The worst case is "behaves like Stock". |
| Stock does not still hold LOWERING from an earlier duck | Java's own record (see below) |
| The hook is connected | `CarplayBus.isConnected()`, and the send succeeds |

When Java takes the duck, it does not forward it. LOWERING is not requested. Java sends `CMD_NAV_DUCK` with a target gain and a ramp instead. The hook lowers `mpl5_dio_ent`, and the matching `unduckAudio` ramps it back to unity.

```mermaid
flowchart LR
  accTitle: Navigation prompt duck decision
  accDescr: iOS duckAudio goes to stock AudioLowering unless the setting is Gentle or Minimal, CarPlay media is the entertainment source, no call or Siri is active, the ANNOUNCEMENT connection is audible and the hook is connected; then Java sends CMD_NAV_DUCK and the hook ramps CarPlay media down.
  duck[iOS duckAudio] --> setting{Gentle or Minimal?}
  setting -- no --> stock[AudioLowering → LOWERING 155]
  setting -- yes --> gate{CarPlay media, no call or Siri, ANNOUNCEMENT audible, hook up?}
  gate -- no --> stock
  gate -- yes --> hook[CMD_NAV_DUCK → hook ramps mpl5_dio_ent]
```

- **The depth comes from the setting, capped by iOS.** If iOS asks for a shallower duck than the setting, the shallower level wins. A `volume` between 0 and 1 is read as linear. A negative value down to −40 dB is read as dB. Anything else is ignored.
- **The ramp uses iOS's duration, clamped to 50–500 ms.** If iOS gives no duration, the ramp is 300 ms.
- **Each duck is released by whoever took it.** Java records two things separately: "the hook may be lowered" and "stock may hold LOWERING". The unduck goes to each one that is set, even when the setting or the source changed in between. A second duck while the hook holds one checks the conditions again (the setting excepted). If they still hold, it only retargets the hook; a switch to Stock in between keeps the old level. If radio or another source took over, a call or Siri started, ANNOUNCEMENT is no longer audible or the hook is not connected, stock takes the second duck so the new source still dips. The hook stays lowered from the first duck, and the unduck releases both: unity to the hook and the unduck to stock. A second duck while stock holds one stays with stock.
- **A failed send never strands a duck.** If the first send fails, stock takes the duck. If the send for a second, nested duck fails, stock takes that duck too, and the unduck then releases both: unity to the hook and the unduck to stock. A send that throws counts as a failed send. If anything throws before the decision (a DSI getter, the bus), the duck goes to stock and is recorded as stock's, so the unduck still releases LOWERING.
- **A session reset keeps the stock record.** `CarPlayApp.publishDeactivate` (also on a transient TMDevice INVALID → ACTIVE bounce) and the DSI listener reset (`resetPlaybackState`, also on a `startService` rebind) release a hook duck at once. They keep "stock may hold LOWERING", because stock did not necessarily release it. The next duck then stays with stock and its unduck reaches stock. A release without a hold is a stock no-op.
- **One lock orders every decision and its send.** `onDuck`, `onUnduck` and `onSessionEnd` decide and enqueue under the same lock. A session-end release on CarPlayApp's lifecycle thread therefore cannot be overtaken by a lowered duck from the DSI dispatcher.
- **The bus cannot drop the release.** Java's writer queue keeps at most one `CMD_NAV_DUCK` per connection (the latest target wins) and never evicts it when the 32-slot queue is full.
- **The hook returns to unity on its own** when the bus connection that sent the duck ends (a disconnect callback from `bus.c` `release_connection`, so a drop and reconnect faster than any poll is still seen), at the latest about 1 s after losing the bus (heartbeat poll), and after 60 s of media written while ducked (the watchdog).

## 🔊 Hook gain

`hook/audio/nav_duck.h` applies the gain on every write path of `mpl5_dio_ent`, after upmix and decoding:

| Path | Format |
| --- | --- |
| Expanded realtime bridge (`snd_pcm_plugin_write`) | S32, 2 / 6 / 8 channels |
| Detached buffered writer (type 103) | S32, 2 / 6 / 8 channels |
| Unexpanded stock sink (internal amplifier, `realtimePCM=0`) | S16 in stock geometry, staged copy |

- **The gain is bit-exact at unity.** With no duck and no ramp running, the buffer is not touched.
- **The ramp is click-free.** The gain is linear in amplitude and changes per frame. Every channel gets the same gain, and the ramp ends exactly on its target.
- **The gain never exceeds 1.0**, so no sample can overflow.
- **Control threads only publish a command word.** The ramp state belongs to the media writer and is updated under its I/O lock. The bus handler, the heartbeat poll and the disconnect callback all only publish.
- **Some unexpanded writes are passed through, with no duck at all.** The stock-sink path lowers only interleaved S16 of whole frames in the committed stock geometry. A write larger than the 16 KB staging buffer (8192 samples) is lowered and written in whole-frame pieces that carry one continuous ramp. It returns the total bytes written, and a short or failed piece ends it with the bytes written so far. A write in another format, of partial frames, or before `snd_pcm_plugin_params` has committed a geometry goes to QSA untouched. Because LOWERING was skipped, that prompt then gets no dip at all. The hook logs `nav duck: stock write … cannot be lowered; passing it through` once. The host fixture uses stock's 3072-byte fragments; the sizes stock writes in a car have not been logged.

## ⚠️ Known limits

- **Not yet heard in a car. Must verify: prompts are audible with Gentle and Minimal.** The stock code shows ANNOUNCEMENT (154) held for the whole session and carrying the iOS prompt route, with LOWERING carrying no route. Java also checks that 154 is audible before it skips LOWERING. The step from these connections to the DSP mixer (DMM audio manager) has not been traced, though. Until someone hears it in a car, it is still possible that LOWERING itself is what opens the prompt path on some cars.
- **The iOS units are inferred.** The DSI `volume` and `duration` units are not documented. The volume reading follows the Apple receiver SDK, and the duration is treated as milliseconds.
- **The dip is heard later than stock's.** The hook changes the gain on PCM as it is written. That PCM still passes through about 128–180 ms of QSA buffering, whereas stock LOWERING acts at once in the amplifier. The music therefore starts to dip about 130–180 ms after `duckAudio`, and it comes back the same time after `unduckAudio`. A prompt that starts right after `duckAudio` can begin over music that is not yet lowered.
- **The JAR and the hook must match.** A new JAR with a hook that predates `CMD_NAV_DUCK` sends a frame the old hook drops without a handler (0x0124 is below its `MAX_TYPES`). Java cannot tell and still skips LOWERING, so with Gentle or Minimal prompts play over music at full level. An old JAR with a new hook never sends the command, and behaves like Stock. The installer always ships both together.
- **Internal amplifiers are untested.** The S16 stock-path gain is covered by host tests only.
- **The duck survives a media stream restart.** A stream close does not reset it, because a prompt can span a restart. The unduck, the end of the bus connection, the session reset and the watchdog cover a stuck duck.

## 🔧 Tests

- `tests/nav_duck_test.c` (in `scripts/run_tests.sh`, ASan/UBSan) checks:
  - unity is bit-exact
  - the ramp is monotonic, the same on every channel and lands exactly on target
  - the release returns to bit-exact unity
  - ramp clamping and nested retargets
  - the watchdog and a repeated command re-arming it
  - the S16 path matches S32
- `tests/audio_interposer_test.c` (`scripts/test_audio_interposers.sh`) drives the real `audio_hook.c` and `upmix_level.c`:
  - the stock sink writes a scaled copy while ducked and stock's own buffer at unity
  - a 40 000-byte stock write is ducked in three pieces with one continuous ramp, returns the total, stops at a short or failed piece, and is one untouched write at unity
  - the expanded bridge applies the ramp
  - `CMD_NAV_DUCK` with a wrong length, version or a target above unity is rejected
  - the disconnect callback returns a lowered duck to unity, and so does the heartbeat poll while the bus is down (`bus_is_connected()` is a host stub here)
- `tests/bus_transport_test.c` (`scripts/run_tests.sh`) checks that `release_connection` runs a registered disconnect callback once per ended connection, also when the writer already retired the fd, and not after removal.
- `tests/CarplayBusTransportTest.java` checks that a duck and its release queued behind a full 32-slot writer queue leave exactly one `CMD_NAV_DUCK`, carrying the release, in its original slot.
- `tests/NavPromptMixingTest.java` (`scripts/test_java_transports.sh`) checks:
  - levels, the iOS ceiling and the payload
  - duck/unduck symmetry across setting and source changes, calls, Siri, the ANNOUNCEMENT gate, a hook that is not ready and send failures (first and nested)
  - a nested duck after radio takes over, a call or Siri starts or ANNOUNCEMENT goes silent goes to stock, and the unduck releases both
  - a session reset after a stock duck still forwards the next unduck to stock
  - a session end racing `onDuck` on another thread is always the last word to the hook
- `tests/CarPlaySettingsAvailabilityTest.java` checks that the row exists on every firmware and amplifier, and that the settings model bank covers every extra model index.

No test runs a real bus connection that drops in the middle of a duck. The pieces are covered separately: the Java queue, the hook's disconnect callback and the handler that it drives.

**Vehicle check.** Play CarPlay music, start Apple Maps guidance and wait for a prompt in each setting.

- With Gentle or Minimal, the log must show `NavPromptMixing: duck … -> hook` and `nav duck target_q15=…`, and **the prompt must be clearly audible**. If it is not, switch back to Stock and report it: this is the open question above.
- If the log shows `-> stock lowering (… announcement=false …)` while CarPlay music plays, the ANNOUNCEMENT gate is closed on that car, and the setting behaves like Stock there.
- With radio as the source, the log must show `-> stock lowering`.
