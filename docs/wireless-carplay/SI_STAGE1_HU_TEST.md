# SI stage 1 head-unit test

_MHI2Q MU1316/P5087, 2026-10-20. Production adapter, native SI and USB-regression on car._

---

[Sources](../../wireless/si/README.md) · [Extension Plan](SI_WIRELESS_EXTENSION_PLAN.md) · [Comparative RE](SI_MH2P_COMPARATIVE_RE.md)

Update 2026-10-21: a new native launcher was installed on the HU and tested after two manual reboots by the owner. SI/adapter guard, fresh NOOP/deletion, and first USB connection passed. The second USB connection in this session failed: `io-otg-cinemo` did not wait for the iAP interface to start, then SI registered `TIMEOUT_STARTUP` DIO. After the second reboot, the first connection worked again. That run ended with the reconnect failure unresolved and the test SI still installed. See the [USB reconnect guide](../connect-and-usb/USB_REPLUG_RECOVERY.md) for subsequent work. Details in the last section.

## ✅ Confirmed Result

The candidate SI was launched by the default servicemgr. The adapter passed the runtime guard, published the table, and processed NOOP through the native queue. The owner confirmed regular USB CarPlay, cable disconnection, and reconnection. Throughout this cycle, SI maintained PID `15487021`.

| Check | Observation |
|---|---|
| Original SI | Copy from HU matched pinned re-arm SHA-256 |
| Delivery | Candidate, production `.so` and manual rollback were read back and compared byte-by-byte |
| Lifecycle binding | Worker started from the default service-management call |
| Publication | `slot table published`; `published=1` |
| Native NOOP | `ENQOK`, `job_noop=5` at the end of the cycle |
| Native deletion | `job_deleted=5`, returned original deleting destructor |
| USB connection | `prepare=1`, one DIO, `carplay0` UP; confirmed by the owner |
| USB disconnection | `cleanup=1`, DIO completed; CarPlay closed |
| Repeated USB | `prepare=2`, new single DIO; CarPlay works again |
| Per-child mode | On wired starts, `injected=0` |

Final STATUS: `published=1 spawn=3 injected=0 usb_scripts=0 mediacon=1 pps_usb=3 job_noop=5 job_pass=0 prepare=2 cleanup=1 job_deleted=5`. The third spawn relates to the cleanup shell. Media connector/PPS openings are expected in the default USB path; these counters do not indicate full trace of all USB operations.

<a id="si-activation-audit"></a>

## 🔎 Clarification of SI Activation, 2026-10-21

The owner reported that SI currently restarts only with the vehicle. This requires verification during the next HU session: simply replacing the executable or `.so` file on the disk does not update the running process; a USB disconnect/reconnect checks the generations of DIO while SI is alive.

Saved stage 1 evidence allows determining that the candidate was running at that time:

| Evidence | What is Established |
|---|---|
| `baseline.txt` | Original SI: PID `983129`, `-sm-restart 0` |
| `activation-first.log` | Path to candidate, PID `13656109`, `-sm-restart 1`, adapter table publication |
| `activation-observed.log` | Path to candidate, PID `15487021`, `-sm-restart 2`, new PID-socket adapter |
| `final-live-state.log` | For PID `15487021`, root is non-zero, `immutable_candidate=1` |
| `native-delete-asserted.log` | Fresh ENQ increases NOOP and deleting-destructor counters |
| `wired-connected.log`, `wired-disconnected.log`, `wired-reconnected.log` | The same SI serves the USB cycle; `prepare/cleanup` and NOOP/deletion counters change during verification |

`immutable_candidate=1` means a match of memory guard ranges with the candidate, not a SHA-256 of the entire process. Together with a new PID, the executable and the running adapter's responses confirm the attribution of the stage-1 USB cycle. The logs do not establish a universal hot restart method and do not prove activation after a cold boot. Later builds or file changes do not inherit this check.

For the next installation, we will separately record: SHA-256 of files after delivery; then after agreed HU restart — current SI PID/arguments, memory guard, published table, and adapter response from this process. Only after a fresh NOOP with both counters increasing do we start USB/wireless checks. One new PID without code verification is insufficient. Rolling back to the original file requires the same check on the running SI after a restart.

## 🔬 What Live Verification Fixed

| Contract Error | Fix and Proof |
|---|---|
| Mediator registration array `0x1C5118` was verified | Job lookup `0x128994` through GOT resolves `CControllerInternalJobListener::s_listenerArray`, VA `0x1C3C90` |
| Considered ready `Impl+0x90==2` | `2` means startup pending; completion callback `0x180724` writes `0`. Both the stock and candidate SI have state `0` |
| Native enqueue was interpreted as 0=success | `0x13F2C8` sets accepted=1, `0x13F32C` returns boolean. The adapter translates it to its 0=success |
| The new RW-data guard calculates the file offset as VA-base. | The fingerprint vtable is obtained through the corresponding PT_LOAD: VA `0x1BF248` → file offset `0xBE248` |

On the original SI, controller=`0x281020`, Impl=`0x2839C0`, listener=`0x2810F8` (`controller+0xD8`), listener vtable=`0x1C1220`, dispatch=`0x1653C0`. Before the fix, the guard gave `ready=0`; after the fix, it gave `ready=1`. The candidate guard on the original SI normally rejects modified hook/PHDR bytes. The read-only helper does not stop the SI or write its memory. |

## 🔁 Verified NOOP Path

```mermaid
sequenceDiagram
    accTitle: Native SI NOOP lifecycle
    accDescr: The adapter allocates a native SI job, submits it to the controller queue, consumes its NOOP opcode, and observes the native deleting destructor returning.
    participant client as QNX test client
    participant adapter as SI adapter
    participant queue as Native SI queue
    participant controller as Controller thread
    participant destructor as Native deleting destructor
    client->>adapter: ENQ 1 1000
    adapter->>queue: Native allocation and enqueue
    adapter-->>client: ENQOK
    queue->>controller: Execute native job
    controller->>adapter: Dispatcher trampoline, NOOP
    adapter-->>controller: Consumed, original SP and LR restored
    queue->>adapter: Private NOOP destructor observer
    adapter->>destructor: Restore native vptr, call 0x129050
    destructor-->>adapter: Native deletion returned
    adapter-->>client: job_noop and job_deleted advanced
```

`MHI2Q_SI_HOOK_TRACK_JOBS=1` enables observation only for NOOPs created by the adapter. Each such object has a temporary private vtable with a single replaced deleting-destructor slot. Before the original `0x129050` native vptr is restored, the object is not read. Regular SI jobs are not changed. This is an instrumented native path for deletion, not an independent trace of an unmodified object. |

The client with an explicit PID socket and `--require-delete` checks the growth of both counters relative to the original STATUS with limited waiting. The checks are performed before USB, during the session, after disconnect, and after reconnect. |

## 📦 Installed Artifacts

| Artifact | SHA-256 |
|---|---|
| Original re-arm SI | `606236a81c7c4dafda6fdd08fe6eb27c43252796784da25d9760a7d552ee2af3` |
| Candidate SI | `94355c2573745d4ae699fde8e3fa34d9f7958a57e4464b9ea0837cf41a0801cc` |
| Production adapter | `5a078582a686b28c6bfa3f1c084220fa1c70925be5ddbf8d2a4ed755e9558113` |

A wrapper is temporarily installed in `/mnt/app/eso/bin/apps/smartphone_integrator` that passes the original arguments and inherited environment to the candidate in `/mnt/app/root/si-stage1-20261020/`. There are also `.so` files, the original SI, and `rollback.sh` in the same directory. Wireless child-env injection is disabled. The production `.so` does not export the BSP `slogf` shim and does not set a SIGSEGV handler. |

Manual return to the original re-arm SI, if needed:

```sh
sh /mnt/app/root/si-stage1-20261020/rollback.sh
```

The script restores the original executable atomically by renaming, returns `/mnt/app` to read-only, and sends SIGKILL only to the identified test SI. A repeat start of the original SI through servicemgr was a hypothesis: **the script in this session was not run**, and the rollback procedure has not been tested for execution. Given the owner's message, we cannot expect an immediate restart; file restoration and execution of the original code are checked separately, and a coordinated restart of the HU may be required. Per the owner's instruction, no automatic rollback timers are set. The build is left on the HU after a successful USB reconnect. |

## 📋 Artifacts and Check Boundaries

Local build: `build/si-wireless-stage1/hu-20261020/`. Main files: `live-original-ready-fixed.log`, `native-delete-asserted.log`, `wired-connected.log`, `wired-disconnected.log`, `wired-reconnected.log`, `host-tests.log`, `production-build.log`, `active-receipt.json`. Full runtime environment snapshots and firmware copies remain in the build directory, outside the source code.

The host suite passed, including 192 ARM trampoline executions, 35 same-C guard checks, and 10000 deterministic env mutations. The physical test establishes the functionality of the stage-1 loop and the described USB cycle. It does not check cold boot, watchdog/error cleanup, audio/Siri/AltScreen individually, or SI-owned wireless.

Update 2026-10-21: [native QEMU stage 2](SI_STAGE2_OFFLINE.md) checks startup, queue/deletion, present/stored registration, native DSI publication, and coding failure; a separate profile with explicitly tested RCC grants checks the SI-owned DIO receiver lifecycle. The old `libcomm.so+0x9DDC4` was called due to missing mandatory `-sm-*` arguments on the bench; the default broker and Service Manager were tested, with ELF delivered via compressed QNX4 data. Stage 2 was not installed on the HU. On the machine, the post-boot wired failure must be resolved first, then wireless media/HMI can be tested. Experiments with mkifs do not contradict byte-accurate SSH delivery, confirmed by the physical test above.

## 🛠️ Launch Fix and Open Post-Boot Regression

During the HU-test, the factory executable was replaced with a shell-wrapper that exported `LD_PRELOAD` for the production SI adapter and executed `exec` candidate with original arguments. Verbose/NOOP-deletion counters were enabled, and wireless injection was disabled. After checking the wrapper, it remained installed. Leaving this launch unverified until the next HU load was insufficient to confirm boot integration.

The exact saved wrapper (`b927faf3…`), candidate (`94355c25…`), and adapter (`5a078582…`) were verified via native QNX Service Manager in a separate VM. Normal start, publication, NOOP/deletion, and runtime guard passed. Therefore, the machine failure cannot be attributed to the shell launch or loading of these ELF files.

Found a reproducible defect in the wrapper: redirection `>> /tmp/si-stage1.log` is performed before `exec`. Error opening the log file prevents SI from starting. In QNX, negative control only replaces the log path with a missing one `/missing/si-stage1.log`; Service Manager repeats failed starts. This is a clear fault injection, **not observation of `/tmp` state on the HU**.

The [new exec-launcher](../../wireless/si/si_startup.c) opens diagnostic files as optional, clears the inherited `MHI2Q_SI_HOOK` namespace, preserves the stock environment and arguments, then executes `execve` with the same candidate. The PID is saved. There is no rollback, retries, USB restarts, or fallback SI start. The SI and adapter images in stage-1 repair payload remain unchanged.

| QNX-Profile | Result and Boundary |
|---|---|
|Stock HU wrapper, normal boot | Native stage-1 acceptance PASS; USB hardware not modeled |
|Stock wrapper, log path unavailable | Expected SI start failure reproduced |
|Native launcher, normal boot | Stage-1 startup/queue/deletion/runtime image PASS |
|Native launcher, log/PID paths unavailable | Same SI loaded, native queue/deletion and guard PASS; config fault injection marked in receipt |
|Native launcher, stage 2 | Native startup, NOOP/deletion, SIW2 discovery and Coding PASS; this is not a physical wired test |

Build review payload without installation:

```sh
python3 wireless/si/build_si_startup.py \
  --directory /mnt/app/root/si-stage1-20261020
python3 wireless/si/qemu_si_boot.py \
  --payload-dir build/si-boot-fix \
  --workdir build/si-boot-audit/native-normal
python3 wireless/si/qemu_si_boot.py \
  --payload-dir build/si-boot-fix \
  --workdir build/si-boot-audit/native-unavailable --missing-diagnostics
```

In `build/si-boot-fix/manifest.json`, the launcher for the stock entry point and candidate executable are explicitly separated into a separate directory. This is a review payload; there is no installer. Tests and receipts are in `build/si-boot-audit/`; original HU logs remain unchanged. The old stage-2 review archive does not include this launch fix.

The follow-up used a [read-only diagnostic script](../../wireless/si/si_hu_diagnose.sh) to collect post-boot state. The October 21 results below distinguish the verified launcher fix from the USB timeout observed on the second connection.

## 🚗 Install native launcher and repeat HU test

In the session of 2026-10-21 before the changes, the candidate, production adapter, stock re-arm SI, and installed wrapper were read back. Their SHA-256 hashes matched the previous physical check. After loading, the old wrapper worked: SI PID `991320`, `-sm-restart 0`, adapter published; the owner confirmed USB CarPlay. Therefore, the failure to open the log was not the cause of this specific load.

The native launcher with SHA-256 `e8eaac94495478d72d9238b20c63e93d6c940be0463e13e829a408bf7aca1df9` and size 8712 bytes was atomically installed at `/mnt/app/eso/bin/apps/smartphone_integrator`. The installed entry point was read back byte-by-byte; `/mnt/app` was returned to read-only. The candidate `94355c25…` and adapter `5a078582…` were not replaced. The previous wrapper was saved in `/mnt/app/root/si-boot-fix-20261021/entry-before.sh`; a read-only diagnostic script was installed there as well. The agent did not perform an automatic rollback, stop SI/DIO, or reboot command; both restarts were done by the owner.

| Step | Verified Result |
|---|---|
| Before reboot | SI `991320`, fresh NOOP/deletion, USB works; new entry point only on disk |
| First manual reboot | SI `979026`, `-sm-restart 0`, new entry `si-startup: pid=979026 abi=1`, adapter published, memory guard and NOOP/deletion PASS |
| First USB connection | DIO `4690054`, `carplay0` RUNNING, `prepare=1`, `injected=0`; owner sees CarPlay |
| Disconnection | DIO terminated, `cleanup=1`, SI retains PID and handles NOOP/deletion |
| Second connection | Owner sees AltScreen preloader; DIO `6881414` and retry `7925894` receive `TIMEOUT_STARTUP`; USB cycle FAIL |
| After errors | SI `979026` remains ready and matches the candidate guard; fresh NOOP/deletion PASS. Native app context after termination: appId=-1, state=0, deviceId=0. On a new physical attempt, the owner reports only charging |
| Second manual reboot | SI `983131`, `-sm-restart 0`, new launcher entry; guard and NOOP/deletion PASS. DIO `4399240`, first USB connection and CarPlay confirmed by the owner |

Before an unsuccessful start, the first registered failure of DIO is `io-otg-cinemo ERROR: The interface was not enabled in time` after 8 seconds of waiting. A successful start after the second reboot contains `AttachToPipes succeeded` and `g_otg.hostConfigured = true`. In the stock crash archives, the reason is `TIMEOUT_STARTUP`. The presence of `.core` files alone does not prove an independent SIGSEGV: the main/controller threads in the snapshot are in wait state, `why=0`, `what=0`. The immediate cause of the absence of the USB interface-enable event has not yet been determined. The found defect of mandatory log redirection has been fixed, but it does not explain this reconnect.

Exact HU DIO (`e9862680…`), hook (`1d1fb166…`), and archives `smartphone_integrator_error_546/547.tar.gz` with core/PPS/pidin/slog are saved. The local directory is `build/si-boot-fix/hu-20261021/`; main records are `deploy-receipt.json`, `live-after-reboot.log`, `wired-after-reboot.log`, `live-wired-disconnected.log`, `reconnect-failure.log`, `crash-inputs.json`, `second-reboot.log`, `second-boot-wired-success.log`, `live-second-boot-connected.log`. Full dumps with phone/machine identifiers remain outside the sources.

Physically confirmed the launch of a new entry point after a manual HU reboot and first connection; **full USB reconnect acceptance was not passed**. Full power-off of the machine/deep-sleep cycle was not separately tested. At the time of this wired cycle, Stage 2/wireless was not yet installed. Later, upon the owner's request, a full set was installed for separate wireless testing; after a manual reboot, Stage 2 was activated and wireless-video was confirmed, with other functions requiring further development. [The exact composition and boundary of the test](../archive/internal-reference-2026-10-29/wireless-carplay/SI_STAGE2_OFFLINE.md#hu-installation-2026-10-21). The reason for the loss of iAP interface-enable upon re-USB connection remains an open issue.
