J525 factory stock 0420 rollback SWUP package for:
  - AMP16bAPN (8W0 035 465 / PA00003, B9 A4/A5/S4/S5/RS5, HW H10/H11)
  - AMP16qAPN (80A 035 223 A / AD602, Q5/SQ5, HW H02..H06)

Generated and BB'06-signed by tools/patch_amp_512_swup.py from the factory 0420 images.
Per-device scriptPost removes /HBpersistence/SWDL/amp_512 on RCC when AMP16bAPN or AMP16qAPN is flashed.

Install via Red Engineering Menu (Update -> SD1 -> Standard, letting the MMI decide which
modules need updating — or User-Defined SWDL -> AMP Application if Standard skips matching
version 0420), then re-run the CarPlay M.I.B. installer to restore 6ch deva-ctrl-qc.so and
stock Speaker_cal.acdb.

calibration_backup/ contains stock AD301A07 and AD301B01 calibration dumps (excluded from SWUP).
To verify local copies, run: shasum -a 256 -c SHA256SUMS
