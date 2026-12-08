# SI wireless graft: stages 1 and 2

_MHI2Q MU1316/P5087. The stage-1 vehicle test covered publication, native NOOP dispatch and deletion, and wired USB connection, disconnection and reconnection. On October 21, 2026, the stage-2 QEMU fixture passed native startup, queue and discovery tests, UTF-8 checks, refusal on coding grounds, and an SI-owned DIO receiver lifecycle with a test RCC FEC peer. The full kit was activated on the HU that day. A physical iPhone displayed wireless video. Input, audio, AltScreen and metadata did not pass that run._

[Stage-2 implementation and exact evidence limits](../../docs/wireless-carplay/SI_STAGE2_OFFLINE.md). The ABI 1 contracts below describe stage 1. The current `--stage2` adapter uses ABI 3, five hooks (including connect and WLAN transport admission) and wireless control. The earlier stage-2 vehicle results refer to ABI 2.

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
| [test_si_readiness_arm.py](test_si_readiness_arm.py) | Tests startup and an SIW2 HELLO through the ARM worker and patched job trampoline on P5087 and optionally P1404. |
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

The guard reads `/proc/<pid>/as` with `pread`, without SIGSEGV probes, `siglongjmp` or changes to process-wide signal handlers. The ABI 3 worker checks the ELF segments, the unique SIHX page, the header CRC32, the resolved address ranges and the unclaimed root. It repeats the image and controller checks before publishing the slot table.

### CN layout detection

For Audi MHI2Q CN trains, the installer selects `si/libsi_adapter.cn.so` and passes `--cn` to the SI preflight and patch steps. Other regions keep `si/libsi_adapter.so`, the original ABI 3 image and the 30-second startup budget. Both variants install as `/mnt/app/root/si-wireless/libsi_adapter.so`. The firmware warning, Bluetooth and AirPlay checks still apply.

[The patcher](../../deploy/binpatch/si_wireless_patcher.py) reads the unit's stock `smartphone_integrator`, preferring the adjacent `.carplay-stock` backup on reinstall. It checks the six A32 instructions around the native virtual call in `FakeConnectJob::execute` and decodes the byte offset from `ldr r3, [r3, #imm]`. Exactly one listener table in the controller's vtable group must have offset-to-top `-0xDC` and resolve that slot to the independently identified connect thunk. The job vtable symbol supplies the number of native methods (3–6), excluding the two ABI prefix words. An unsupported or ambiguous layout skips the wireless install before replacing the live BT or SI executables.

The CN patcher puts a 24-byte `SCN1` record at SIHX + `0x84`, in the unused space before the first trampoline at `0x100`. The six little-endian words are magic, SIHX header CRC, listener vtable, dispatch byte offset, job slot count and CRC32 of the preceding five words. The CN worker checks this record, the native call and the live listener before publication. It repeats the image check after waiting up to 90 seconds. An unexpected layout leaves the hook table unpublished.

All CN trains, including P1404, use the same checks. The [installer](../../install_MoreIncredibleBash/mod/custom.sh) regenerates the patched SI from the stock backup before replacing the adapter. To upgrade an older installation without `SCN1`, run the full installer. Replacing the adapter alone leaves wireless CarPlay disabled. The installer still verifies the package manifest.

Both adapters still require `controller+0xCC4` for the DSI implementation, `Impl+0x90==0` for completed startup and the AO 1 listener at `controller+0xD8`. Its vtable pointer is at `listener+4`. The original adapter uses offset `0x18`.

| Firmware | Native load | Listener vtable | Expected thunk |
|---|---|---|---|
| CN P1404 | `0x12ADB0` | `0x1BF420 + 0x10` | `0x164600` |
| US P5087 | `0x128DE4` | `0x1C1220 + 0x18` | `0x1653C0` |

The P1404 vehicle log showed `0x166684` at `0x1BF438` for 90 seconds. That address belongs to a different method at offset `0x18`. The correct slot is at `0x1BF430`.

On 2026-12-08 the owner confirmed wireless CarPlay on P1404 with automatic SI layout detection. K1004 ([#126](https://github.com/luka-dev/mib2q-carplay-rgi/issues/126)) and P1002 ([#143](https://github.com/luka-dev/mib2q-carplay-rgi/pull/143)) still need vehicle validation.

In `/tmp/carplay_si_startup.log`, look for `SI layout CN dispatch=+0x10` on P1404 followed by `status socket /tmp/carplay_si_control.sock`. The socket confirms SI readiness. Reconnect the phone to verify the whole session.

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

For the ABI 3 readiness test, install Unicorn and pyelftools, then run

```sh
bash wireless/si/build_si_adapter.sh --stage2
bash wireless/si/build_si_adapter.sh --stage2 --cn
python3 wireless/si/test_si_readiness_arm.py
```

The test accepts the unstripped original adapter as its first argument and the shared CN build via `--cn-adapter`. The default test uses the public P5087 fixture to model P1404 and exercise a five-slot layout, including corrupt records and inconsistent calls. Pass `--cn-stock /path/to/smartphone_integrator.carplay-stock` to exercise the captured P1404 layout. The CN adapter must reject an image without the layout record and accept the newly patched image. The QNX kernel, native job scheduling and device state are simulated. A real iPhone session still requires a vehicle test.

Historical stage-1 checks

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
