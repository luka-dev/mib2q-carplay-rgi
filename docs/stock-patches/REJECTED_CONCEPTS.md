# Rejected Concepts and Intermediate Version Errors

Mechanisms and reasons for decisions are preserved. Executable implementations of excluded experiments and dated duplicates have been deleted. This is not a queue of future tasks: SDIO and PF QoS were excluded by the owner's decision.

## 📶 Intermediate Wi-Fi Candidates

| Variant | Observation | Solution |
| --- | --- | --- |
| Three local RX fixes `ca529b2b` | Reorder expiry, window, and timer hardening | These fixes are retained within full; no separate installation of the old variant is needed |
| Full `ff67efd8` | Real ABBA: native `ra_list` → `wl_lock`, callback `wl_lock` → native `ra_list`; client disconnection from AP could hang the entire io-pkt | Do not use; gates/requests are translated to trylock |
| `189a6315` | Trylock eliminated foreign lock waits; cookie exhaustion would lose fast wakeups | Do not use; normal TX continued through the default callout |
| `662c24da` | Native fallback preserved TX, but managed gate could give callbacks/allocations on each completion | Do not use; final degradation returns the default gate as well |
| Fairness/WMM `f1e54d8b` | Model expected asynchronous IRQ, but the real card worker worked synchronously; no hardware benefit shown | Excluded |
| Aggressive reorder timeout reduction | Less wait, but reordering can more frequently lose useful frames; modeled time is not equal to RF | Not chosen as a universal regulator |

Timer UAF was also captured in stock; it cannot be claimed as a new regression or that all stock risks are eliminated. Indirect ops-calls to mlan limit the completeness of static lock-graph traversal.

## 🔌 io-sdiorm-mib2-qc

SDIO is the transport between SoC and Wi-Fi/BT chip: servicing requests/interrupts, reading/writing the card, and delivering events. It does not define the iPhone's frame rate. The patch coalesced repeated Wi-Fi function notifications while preserving lifecycle/read/write boundaries; Bluetooth function 2 remained default. One read of 64 bytes at address 0 was insufficient to prove security: other lengths, errors, and firmware loading remain.

| Variant | Result |
| --- | --- |
| Stock `ec30174b`, 65256 bytes | Chosen |
| Patch `57e7464c`, 71744 bytes | QEMU accepted the ELF, but the real head unit returned ENOEXEC before main: PT_INTERP was moved to a new RX segment |
| Fixed `ee6ddf52`, 71744 bytes | Moving PT_INTERP to the original RX padding allowed the loader to run; this confirmed the loader failure cause |
| Working patch under load | Counter suppressed = 0: event savings not demonstrated; subsequent tests with stock yielded significantly better throughput/RTT |

In the sequential comparison A → B, there was a reboot and changes in conditions. The result supports the choice of stock, but does not prove the exact cause of the slowdown in the patch. A2 repeat was cancelled by the owner; this is not an unfinished obligation. [Measurement table ](PERFORMANCE.md) preserves the magnitude of the difference.]

On the tested head unit (`/mnt/app/armle/sbin/io-sdiorm-mib2-qc`), the executable is located; the earlier statement "only in IFS, cannot be replaced with /mnt/app" was incorrect. The path should be determined based on `/proc/PID/exefile`. The presence of a factory copy does not mean that the candidate is active in memory.

## 🌐 io-pkt, PF, and Priorities

`io-pkt-v6-hc` remains stock. The use of its native callback/callout API Wi-Fi patch is not an io-pkt patch. Callback ordering, queues, and PF/HFSC were investigated, but the selected new io-pkt binary does not exist.

PF-concept: CarPlay/control/ACK as a separate class, limit the second client background with HFSC, update the address during an active session from the receiver. Generators and queue trees passed local checks, but no hardware benefits have been established. The owner's concept was canceled; mandatory ports are preserved.

Increasing thread priority and expanding socket buffers is not considered a general fix. A larger buffer can increase the queue and latency; a high priority for one worker may degrade service for others. The priority of the temporary receiver is not a production patch.

## 🧪 Why "fewer callbacks" is not the same as "faster"

In one model test, 128 completions provided stock 10168 instructions / 8 callbacks, patched 37283 / 4. Additional policy consumes CPU even when reducing callbacks. For SDIO, the typical path grew from around 119 to 349 model instructions. These are properties of the specific harness, not a measurement of ARM CPU or useful throughput. QEMU does not emulate real radio environments and does not replace load testing machines.
