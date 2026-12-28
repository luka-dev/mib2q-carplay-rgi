# smartphone_integrator: USB rearm and Cleanup re-arm fallback

## 📦 Selected Patch

Head unit file: `/mnt/app/eso/bin/apps/smartphone_integrator`.

1. **Error-cleanup re-arm (`MediaConnectorHandler_Cleanup`)**: replaces `MOV R3,#0` at `0x7fdb4` with `AND R3,R9,LR,LSR#6` so CarPlay error-final cleanup enqueues `direction=1` instead of stopping the device stack unconditionally, and replaces the constant-`0x40` GOT load at `0x7fd98..0x7fda0` with `MOVNE LR,#0x40 ; ORRNE LR,LR,R9,LSL#7 ; NOP` so Cleanup error re-arm carries bit 7 (`0xC0`) while normal `Prepare` (`0x40` CarPlay / `0x00` CarLife) keeps bit 7 clear.
2. **Cleanup-only `onJob_switchPort` failure fallback (#175)**: inside `CMediaConnectionService::onJob_switchPort` (`0x9461c`), preserves `r9` as raw flags (`UBFX R2,R9,#6,#1` for `activateCarPlay` and `start_otg_device_stack`) and routes early `direction=1` failures (`activateCarPlay`, `getActivateCarPlayStatus`, `switchPort(1)`) through a compact inline discriminator at `0x94744`:
   - If bit 7 (`0x80`, Cleanup error re-arm) is set: reloads `resetTime` into `r11`, jumps into the `direction=0` teardown sequence (`resetPort` → `switchPort(0)` → cleanup script → `start_stack::none`), and masks the status byte with `BIC R7,R0,R10` (`0x946fc`) so SI still observes failure (`0`).
   - If bit 7 is clear (normal `Prepare` for CarPlay or CarLife-iOS): keeps exact stock behavior (`MOV R7,#0 ; B tail`), adding no extra port resets or teardown to normal `Prepare` retries.

| P5087/MU1316 | Value |
| --- | --- |
| Changed bytes | 75 bytes across 12 sites (`0x7fd98`..`0x7fdb4` and `0x946fc`..`0x94923`) |
| Size | 802798 bytes |
| SHA stock | `a25dc981e5591cb3c6b09f00fd95de23803dd3daa0f562e7e8d60b6d0e1b0d02` |
| SHA patched | `48c03c456f2685df788278963dcba71ea32c61fa7e20124d57e2c09704b155fc` |
| Legacy 4-byte SHA (upgraded cleanly) | `606236a81c7c4dafda6fdd08fe6eb27c43252796784da25d9760a7d552ee2af3` |

## 🔧 Reproduction and Verification

The `smartphone_integrator` mode in [binpatch.py](../../deploy/binpatch/binpatch.py) (and [si_wireless_patcher.py](../../deploy/binpatch/si_wireless_patcher.py) for Wireless CarPlay) matches by unique masked signatures and callee/frame guards rather than fixed offsets. Known P5087, P5092, and K1004 trains are tested by `bash scripts/test_binpatch.sh` (plus P1404 and P1017 in `wireless/si/test_si_guard_layout.py`). The `patch_si` installer creates a verified stock backup (adopting `.usb-replug-stock` or reconstructing from a uniquely verified legacy 4-byte SI when `.carplay-stock` is absent) and atomically replaces the binary; unknown files are left unchanged.

Offsets and SHA relate to P5087. Wireless Stage-2 hook trampolines are described [separately](../wireless-carplay/SI_WIRELESS_EXTENSION_PLAN.md). The SI process loads the patched executable at its next start.
