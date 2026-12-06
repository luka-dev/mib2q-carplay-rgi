# devnp-mrvl_wlan-sdiorm.so: full Wi-Fi patch

## 📦 Selected Result

The installer builds the patched `/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so` from the installed driver and matching io-pkt symbols. The table identifies the P5087 reference used in the October measurements.

| Property | Value |
| --- | --- |
| Reference firmware | `MHI2Q_US_AUG22_P5087` / MU1316 |
| Stock | 418361 bytes; `d7fbf49b297665cbb8c6ba71b41ac892ccd062e0dcbd8339f3286555db1f394a` |
| Full | 484052 bytes; `47a370bc30ca1b038fa5baee1c3eb6f3ef567788a70f57aed3957e98a35a1f05` |
| Artifacts | [driver.so, stock.so, manifest and receipt](../../deploy/wifi/runtime/) |

## 🔧 What Changed

| Mechanism | Purpose |
| --- | --- |
| RX expiry/window | Correct arithmetic for 12-bit sequence numbers modulo 4096 and reorder window boundaries |
| RX timer hardening | Protection of the corresponding timer path |
| RX empty/lazy timers | Do not wake the timer for empty windows; service accumulated frames considering age |
| RX age | Eligibility cap of 6 ticks at 119 GHz, approximately 50.4 ms; actual execution depends on the scheduler |
| RX lifecycle | States, generations, and cookies for create/delete/flush; limited pools and safe fallback |
| TX early wake | Combine wake-up requests instead of independent callbacks for each completion |
| TX lock ordering | `pthread_mutex_trylock` in gate/request; a locked by another thread lock switches to the stock path |
| TX exhaustion | Disable managed gate and revert to stock behavior when resource exhaustion occurs |
| Runtime lifetime | Binding state to the runtime lifecycle, retaining the module via `RTLD_NODELETE` |

12 points of change: expiry `0x47368`, window `0x46d64`, harden `0x46ed8`, RX `0x473a8`, create `0x47d10`, delete `0x46e8c`, flush `0x472fc`, attach `0x15034`, detach `0x15a38`, RX tail `0x47748`, TX gate `0xf188`, TX request `0xf1a8`. The exact original/new bytes and ELF descriptions are in [receipt](../../deploy/wifi/runtime/build-receipt.json).

Payload adds an executable segment and separate state, preserving the original LOAD, imports, and correcting relocations. W+X absence and ELF correctness are checked separately; successful model loading does not prove radio performance.

## 🧪 Testing and Reproduction

Builder: [build_patched_so.py](../../wireless/driver_re/build_patched_so.py); payload and policies are adjacent. ARM toolchain, Python dependencies for models, and stock source files, which the user gets from their firmware, are required.

```sh
python3 -m wireless.driver_re.build_patched_so STOCK_DRIVER.so /tmp/wifi-full.so   --io-pkt STOCK_ANALYSIS_IO_PKT --build-dir /tmp/wifi-full-build
```

Analytical `io-pkt` for building: `baf6e5df318ba3ea22cf669017b04185a4da8abb77adb4cd6e40629a8e80dae7`. Runtime `2f8b1ae6a80a0d0b925996c16288375c76628a470992ed350742dfc06adbf890` was also tested on the head unit. These are different valid file roles, not a patched io-pkt. The obtained SHA should be compared with the selected full; the deployment receipt records the corresponding result.

Saved native/Unicorn/QNX harness: `full_tx_runtime_probe.py`, `full_rx_runtime_probe.py`, `qnx_full_driver_loader.py`, and policy tests. The latest functional results are: TX 28 cases, RX 12. Models test instructions, lock/lifecycle, and edge cases; physical SDIO, RF, and end-to-end latency are not modeled in them. [Vehicle measurements](PERFORMANCE.md) is an additional level of proof.

## 📦 Installation and Rollback

The [Wi-Fi patcher](../../deploy/binpatch/wifi_runtime.py) checks the payload hashes, resolves symbols in the resident Wi-Fi driver and io-pkt, and verifies the instruction guards before staging the output. It keeps a verified stock backup and reads the replacement back before activation. A train name alone cannot establish compatibility.

After a new io-pkt/reboot by the owner, the loaded module is verified, not just the file SHA on disk. Rollback is to stock, then a new reboot. Previous full candidates are not rollback options: `ff67efd8` contains ABBA-deadlock, other intermediate versions are described in [concept history](REJECTED_CONCEPTS.md).
