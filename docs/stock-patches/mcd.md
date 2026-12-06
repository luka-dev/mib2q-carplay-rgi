# MCD: limiting repeated media scans

## 📦 Selected Patch

File: `/mnt/app/armle/usr/sbin/mcd`. PATHSPACE-notifications could awaken directory watchers and lead to repeated scans by all 13 detectors. In the corresponding loop, `sigwaitinfo` waiting is replaced with `delay(200)`: the check frequency for each such thread is limited to approximately 5 Hz.

| Parameter P5087/MU1316 | Value |
| --- | --- |
| Changeable file range | `0x7730`, 12 bytes of instructions, 5 differing bytes |
| Was | `860f8de20010a0e373ebffeb` |
| Became | `c800a0e30010a0e3f7ebffeb` |
| Size | 47039 bytes |
| SHA stock | `f11d13ffec1322aefcfb431966180cff46c314320eeef7ed12470bfc441dd593` |
| SHA patched | `e18f3055f633c99b3f10022c1f0a9c61a9e597d8b9a95831e5578a2e5c5387ee` |

## 🔧 Configuration and Trade-off

For `/mnt/system/etc/mcd.conf`, active `Priority=11,10` is changed to `Priority=11,3`. Comments and the list of devices, including CD, are preserved. The scan limit may add one polling interval plus scheduler delay to the detection of a change; this is not a strict upper bound on the system's reaction time.

The `mcd` mode in [binpatch.py](../../deploy/binpatch/binpatch.py), functions `patch_mcd` and `patch_mcd_conf` in the installer, retain stock copies. Known MCD firmware signatures are byte-identical; unknown signatures cannot be patched blindly. After replacement, a new MCD launch is required.

## 🧪 Testing

`bash scripts/test_binpatch.sh` verifies the exact binary and configuration changes. [mcd.custom](../../mcd/mcd.custom) matches the patch. Historical CPU values depend on load: this document does not attribute MCD with fixed CPU reduction compared to an identical control run.
