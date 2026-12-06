# smartphone_integrator: correction of USB rearm

## 📦 Selected Patch

Head unit file: `/mnt/app/eso/bin/apps/smartphone_integrator`. The error handling is corrected by changing the direction of rearm: `MOV R3,#0` is replaced with `AND R3,R9,LR,LSR#6`. This preserves the correct direction instead of an unconditional zero.

| P5087/MU1316 | Value |
| --- | --- |
| File offset | `0x7fdb4` |
| Before → After | `0030a0e3` → `2e3309e0` |
| Size | 802798 bytes |
| SHA stock | `a25dc981e5591cb3c6b09f00fd95de23803dd3daa0f562e7e8d60b6d0e1b0d02` |
| SHA patched | `606236a81c7c4dafda6fdd08fe6eb27c43252796784da25d9760a7d552ee2af3` |

## 🔧 Reproduction and Verification

The `smartphone_integrator` mode in [binpatch.py](../../deploy/binpatch/binpatch.py) uses a unique signature rather than a fixed offset. Known P5087, P5092, and K1004 are tested by the `bash scripts/test_binpatch.sh` script. The `patch_si` installer saves the stock file and atomically replaces the result; unknown files are left unchanged.

Offsets and SHA relate to P5087. Active changes to SI for wireless protocols are described [separately](../wireless-carplay/SI_WIRELESS_EXTENSION_PLAN.md): they do not include the specified four bytes and are not confirmed by this test. The SI process loads the patched executable at its next start.
