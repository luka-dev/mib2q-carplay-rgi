# SI wireless graft: stages 1 and 2

_MHI2Q MU1316/P5087. The stage-1 vehicle test covered publication, native NOOP dispatch and deletion, and wired USB connection, disconnection and reconnection. On October 21, 2026, the stage-2 QEMU fixture passed native startup, queue and discovery tests, UTF-8 checks, refusal on coding grounds, and an SI-owned DIO receiver lifecycle with a test RCC FEC peer. The full kit was activated on the HU that day. A physical iPhone displayed wireless video. Input, audio, AltScreen and metadata did not pass that run._

[Stage-2 implementation and exact evidence limits](../../docs/wireless-carplay/SI_STAGE2_OFFLINE.md). The ABI 1 contracts below describe stage 1. Use `--stage2` explicitly for ABI 2, five hooks (including connect and WLAN transport admission) and wireless control.

Current local extension: [production wireless channels](../../docs/wireless-carplay/WIRELESS_PRODUCTION_CHANNELS.md) documents paired AltScreen, semantic iAP2, native GPS and SIA3 v2 ownership. The new `features` full-cycle profile exercises real AltAV forwarding, RGI/lanes, artwork and vehicle data; old-child state/watchdog/flush/teardown/restart are rejected in the native fixture. Use fresh matched receipts, not the historical counts below. For later HU results, see the [wireless acceptance ledger](../../docs/carplay-lab/WIRELESS_COMPLETION_PLAN.md).

Local update (2026-10-21): the integrated production daemon → native SI/DIO fixture now delivers stereo playback, speech/microphone transport, exact rotary/SELECT reports over encrypted Events and iAP2 Now Playing through the native event queue. `full-metadata-12` verifies two cycles, Cyrillic track text, retained fields on partial updates, playback/app state and elapsed DSI publications. Hardware/HMI edges are simulated; the subsequent fixes have not been deployed. Use `python3 wireless/si/build_si_review.py --full-cycle` to rebuild and package matched integrated fault/stress evidence. See [native metadata and HID evidence](../../docs/wireless-carplay/SI_STAGE2_OFFLINE.md#native-now-playing-and-hid).

Full wireless kit update (2026-10-21): ABI-2 SI is active after the owner reboot; actual image guard and NOOP/deletion pass. Real physical MFi, identification, Wi-Fi bootstrap, SI-owned DIO and main wireless video are confirmed after recreating the old Bluetooth bond. Video size, input, audio, AltScreen and metadata are not accepted. Wi-Fi-off eventually closes the session and SI returns idle. One repeat attempt, complete logs/pcaps and exact source snapshot were saved for offline work. See [physical evidence and remaining checks](../../docs/archive/internal-reference-2026-10-29/wireless-carplay/SI_STAGE2_OFFLINE.md#hu-installation-2026-10-21).

Offline update after HU shutdown: transport readiness now precedes native HMI configuration and the first AirPlay start. Original ARM tests pass; native QEMU registers a 1024×480 Screen, knob and trackpad across two DIO generations (32/32 checks). Buffered audio now composes behind the verified wireless HTTP router. Decoder anchors resolve from the explicit library, but QNX refuses text writes, so depth 2 is not enabled there. These changes have not been deployed. [Exact evidence, commands and remaining gaps](../../docs/archive/internal-reference-2026-10-29/wireless-carplay/SI_STAGE2_OFFLINE.md#offline-fixes-after-hu-shutdown).

Earlier HU update (2026-10-21): the exec-only launcher is installed and verified after two owner-operated HU reboots. Actual SI image guard, fresh NOOP/deletion and first USB connection pass. Reconnect failed: the native iAP driver timed out waiting for interface enable, then SI recorded DIO TIMEOUT_STARTUP. After a second reboot the first connection works again. The SI patch remains installed; reconnect acceptance is open, and full vehicle power-off/deep sleep was not tested. [Boot audit, deployment and failure evidence](../../docs/wireless-carplay/SI_STAGE1_HU_TEST.md).

---

[Comparative reverse engineering](../../docs/wireless-carplay/SI_MH2P_COMPARATIVE_RE.md) · [Implementation plan](../../docs/wireless-carplay/SI_WIRELESS_EXTENSION_PLAN.md) · [Landmines](../../docs/LANDMINES.md)

## 📦 Components

| Files | Purpose |
|---|---|
| [build_candidate.py](build_candidate.py) | Builds the in-place candidate, manifest and runtime guard from the pinned re-arm SI. |
| [si_adapter.c](si_adapter.c) | Lifecycle/spawn/system/open interposers, worker, status/NOOP endpoint |
| [si_runtime_guard.c](si_runtime_guard.c) | Checks immutable bytes and native SI readiness through a memory-read callback. |
| [si_envv.c](si_envv.c) | Removes hook environment variables and replaces keys without leaving duplicates. |
| [si_protocol.h](si_protocol.h) | Defines the stage-1 contract, native addresses and NOOP. |
| [build_si_adapter.sh](build_si_adapter.sh) | Builds the QNX adapter, guards, separate diagnostic artifact and receipt. |
| [test_si_stage1.py](test_si_stage1.py) | Runs the combined host suite, including ARM and native C guard tests. |
| [test_si_trampolines.py](test_si_trampolines.py) | Runs 192 ARM cases covering null roots and slots, pass-through and consumed jobs. |
| [test_si_runtime_guard.py](test_si_runtime_guard.py) | Exercises the same C guard across 30 positive and negative scenarios. |
| [qemu_stage1.py](qemu_stage1.py) | Boots SI through the native broker and Service Manager in a separate VM, with ABI 1/2 support and receipts. |
| [qemu_vehicle_providers.py](qemu_vehicle_providers.py), [test_qemu_vehicle_providers.py](test_qemu_vehicle_providers.py) | Provides a separate diagnostic profile using native persistence, diagnosis and FEC with a copy of vehicle data. RCC adaptation and FEC were still missing from that profile. |
| [si_payload.c](si_payload.c), [test_si_payload.py](test_si_payload.py) | Transfers unmodified ELF files using zlib and QNX4, verifies readback and tests failure cases with ASan/UBSan. |
| [si_qemu_control_probe.c](si_qemu_control_probe.c) | Exercises SIW2 against the real queue and C++ records. Includes independent SI memory reads and a UTF-8 regression check. |
| [si_startup.c](si_startup.c), [build_si_startup.py](build_si_startup.py) | Exec-only QNX launcher that preserves the PID, arguments, candidate and adapter. Diagnostic files are optional. |
| [test_si_startup.py](test_si_startup.py), [qemu_si_boot.py](qemu_si_boot.py) | Tests host PID, environment and exec behavior, plus native Service Manager boot when diagnostic files are unavailable. |
| [si_hu_diagnose.sh](si_hu_diagnose.sh) | Collects a read-only post-boot snapshot of SI/DIO, USB, interface state and logs without restarting processes. |

## ⚙️ Stage-1 candidate contract

The default `inplace` candidate preserves `e_phoff=0x34`, all six program headers and the original section layout. The hook's read/execute PT_LOAD at VA `0x1C6000` replaces the PT_ARM_EXIDX entry. The root occupies separately reserved, zero-filled read/write BSS at `0x1C5E00`. The RW segment’s `p_memsz` extends to `root+4`. Its `p_filesz`, the virtual addresses of the other sections and the existing re-arm change at file offset `0x7FDB4` are preserved.

The three entry points are prepare (`0x1800B0`), cleanup (`0x17FC48`) and FakeConnect job dispatch (`0x128DBC`). The trampoline loads the root address from a literal, dereferences the root and reads the handler from its table. A null root or slot runs the original prologue. When the handler consumes a job, the trampoline restores all six saved registers, sets `r0=0` and returns through the original LR.

Stage 1 treats prepare and cleanup as notifications and ignores their verdicts. At that stage, wireless prepare and cleanup still required a separate ABI with native context and verified routing.

## 🔐 Image and readiness checks

The worker starts only after one of three imported `servmngt::Application` lifecycle methods returns: `reportAppRunMode`, `reportSystemRunMode` or `setWatchdogPeriod`. Startup uses no constructors or getenv interposer. Generic open and spawn calls do not start threads.

The guard reads `/proc/<pid>/as` with `pread`, without SIGSEGV probes, `siglongjmp` or changes to process-wide signal handlers. The generated `si_candidate_guard.h` checks the ELF and program headers, re-arm change, patched entries, native queue and readiness primitives, and the full immutable hook page. The runtime check covers pinned bytes. The manifest and receipt store the SHA-256 of the complete artifact.

Publication requires a free root, the controller singleton at `0x1C5928`, the DSI implementation at `controller+0xCC4` and completed startup (`Impl+0x90==0`). The listener in `CControllerInternalJobListener::s_listenerArray` (`0x1C3C90[AO=1]`) must match `controller+0xD8`, with thunk `0x1653C0` in the connect slot of the vtable at `listener+4`. The slot is `+0x18` on P5087 and `+0x10` on CN K1004 and P1404; the guard reads it from the `ldr r3,[r3,#slot]` of the native `FakeConnectJob::execute` call and counts the job's virtual slots (five on P5087, six on CN), see [test_si_guard_layout.py](test_si_guard_layout.py). State `2` means startup is pending (`0x1809E8`). The completion callback writes `0` (`0x180724`). The GOT lookup at `0x128994` resolves the job-listener array. The mediator registration array is at `0x1C5118`. These relationships were verified on running stock SI and on the candidate. The wait is bounded to 30 seconds, and the checks repeat before publication and ENQ.

## 🌐 Environment and local endpoint

| Setting | Default or requirement |
|---|---|
| `CARPLAY_SI_HOOK` | Off. Only the exact value `1` enables the hook. |
| `IPL_CONFIG_DIR_SMARTPHONE_INTEGRATOR` | Required for SI activation. |
| `CARPLAY_SI_HOOK_ROOT` | `0x1C5E00`. Any other value blocks publication. |
| `CARPLAY_SI_HOOK_CHILD` | Matches the exact basename `carplay_startup.sh` or the full path. |
| `CARPLAY_SI_HOOK_CHILD_ENVS` | Empty. Stage 1 does not assign wireless mode to every wired child. |
| `CARPLAY_SI_HOOK_STATUS` | `/tmp/mhi2q_si_adapter` with a PID suffix. |
| `CARPLAY_SI_HOOK_VERBOSE` | Off. Set to `1` to enable counters and diagnostics. |
| `CARPLAY_SI_HOOK_TRACK_JOBS` | Off. Set to `1` to observe native deleting-destructor calls for the adapter’s own NOOP objects. |

The controlled spawn fixture sets `CARPLAY_SI_HOOK_CHILD_ENVS=CARPLAY_DIO_OWNER_MODE=wireless` explicitly. Production transport selection is separate. A partial name match for GAL, MirrorLink or CarLife does not apply the child override. The adapter removes `CARPLAY_SI_HOOK` and `CARPLAY_SI_HOOK_*` from the child environment and replaces duplicate entries for an overridden key with a single value. An environment conversion error blocks spawn. The adapter does not log the environment contents.

`STATUS` returns counters. After publication and readiness checks, `ENQ <deviceID hex> 1000` accepts only NOOP. Accepted sockets have send and receive timeouts. The native queue and deletion of the adapter’s NOOP objects were verified on the HU. Native enqueue returns 1 for acceptance, which the adapter maps to its own success code of 0. For its own NOOP objects, the deletion observer temporarily replaces the deleting-destructor slot in the private vtable, restores the native vptr and calls the original at `0x129050`. It increments `job_deleted` after the call returns. Shutdown races and the full wireless IPC path were outside this check. USB/PPS open counters provide diagnostic evidence but cannot exclude every possible USB command.

## ✅ Build and checks

```sh
python3 wireless/si/test_si_stage1.py
bash wireless/si/build_si_adapter.sh
# BSP bench only: separate diagnostic build with the slogf shim
bash wireless/si/build_si_adapter.sh --diagnostic
```

The build refreshes the candidate and generated guard. It produces `libsi_adapter.so` for production and `libsi_adapter.diagnostic.so` for diagnostics. Both omit extra constructors and emutls. Only the diagnostic variant exports the slogf shim. The build checks the exact export set and writes artifacts and receipts to `build/si-wireless-stage1/`.

The ARM tests execute the generated instructions in Unicorn and compare pass-through behavior with the original native prologues. The tests call a handler that clobbers caller-saved registers and check the arguments, SP, LR, registers and active stack. The C guard runs as a host shared library against modeled memory, including read failures. Environment tests cover namespace handling, duplicates, invalid keys, overflow and exact path matching.

## 📍 Vehicle and fixture results

The [stage-1 HU record](../../docs/wireless-carplay/SI_STAGE1_HU_TEST.md) documents byte-for-byte SSH delivery, lifecycle binding, `published=1`, native NOOP dispatch and deletion, and a wired connect/disconnect/reconnect cycle with the same SI PID. The production shared library ran without the BSP slogf shim. At the end of this test the candidate remained installed with manual rollback and no rollback timer.

Stage 2 adds `si_wire`, `si_controller`, `si_native`, Rust `si_control`, CPRX v3 and the bootstrap runtime. The host test is `python3 wireless/si/test_si_stage2.py`. The native QEMU check is `python3 wireless/si/qemu_stage1.py --stage2 --workdir build/si-wireless-stage2/qemu-acceptance`. To package both checks, run `python3 wireless/si/build_si_review.py`. The tests exercised the native queue, records, stored IDs, DSI publication and UTF-8 in the real SI. Successful admission and media required configuration providers. Delayed ASI appState, orphan recovery and physical stage 2 were outside that fixture. [Earlier bench failures and test coverage](../../docs/archive/internal-reference-2026-10-29/wireless-carplay/SI_STAGE2_OFFLINE.md#native-qemu-bootstrap-and-discovered-utf-8-bug).

## Positive receiver fixture

```sh
python3 wireless/si/qemu_stage1.py --stage2 --vehicle-providers \
  --carplay-coded --rcc-fec-fixture \
  --workdir build/si-native-qemu/positive --timeout 210
```

Real SI → native prepare/spawn → stock DIO/SDK → native ASI → `/info` and CPRX v3,
then cancel and reconnect with a new child/session, retained pairing identity and
external mDNS. RCC grants and the reconstructed coding input are explicitly
simulated; C bootstrap and hardware backends are fixture inputs. No phone media
or HMI/AltScreen success is claimed. TCG child startup budget is 30 seconds;
production remains 10. See the linked implementation record for exact boundaries.

## Wireless Android Auto

A phone can also run Android Auto (native app 1, `gal`) over Wi-Fi. It is off unless the daemon sends `SI_POL_WIRELESS_AA` with `SI_SET_POLICY`, which this repository's daemon does not do yet.

| Step | What happens |
| --- | --- |
| `SI_UPSERT_PHONE` with `SI_FLAG_APP_GAL` and a key that starts with `aa:` | SI lists a WLAN phone whose method is GAL. A flag and a key that disagree are refused |
| `SI_ACTIVATE` | SI connects app 1. CarPlay and Android Auto phones share one owner, and a cable still takes over |
| SI starts `children.gal` | When it is `aa_startup.sh`, for a phone SI admitted, `AA_WIRELESS_MODE=1` is added to its environment |

Every other start of `gal`, a cable session first of all, goes through unchanged and is never refused. An older adapter answers `SI_BAD_REQUEST` to the new flag, so it never starts CarPlay for an Android phone.

`sh scripts/test_si_control.sh` runs the request ledger, the policy and the child environment on the host, without a stock binary.
