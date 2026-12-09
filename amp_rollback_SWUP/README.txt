J525 amplifier application rollback to factory version 0420 (8W0 035 465, H11)

This is a draft Red Menu installation package. Installation requires a metainfo2.txt issued for these components that the stock MU1316 SWDL accepts.

AMP16bAPN/AMP16bAPPL/11/default/ contains the original 0420 application and bootloader. The factory H10 entries reference H11. metainfo2.txt.in contains only the Alpine B9 AMP16bAPN entries. It is a template for a separate package. Renaming it is insufficient to produce a release manifest.

User Defined is a selection mode on the head unit. SWDL tells the HMI whether that mode is available and separately checks the compatibility of the selected update. The target version is 0420, as in the factory package. On a unit already running 0420, the operation is a reinstall. Whether the J525 permits a downgrade or reinstall remains unconfirmed.

calibration_backup/ contains the original AD301A07 and AD301B01 data from the dump. The installation component list excludes these backups. Restoring modified acoustic calibration requires a separately verified procedure.

Package source: /Users/luka/Desktop/AUDI_2/Firmwares/HU/MHI2Q_US_AUG22_P5087_MU1316/MHI2Q_US_AUG22_P5087_MU1316.zip
Calibration source: /Users/luka/Desktop/AUDI_2/Firmwares/SoundAmp/uPD70f3479_8W0035465_0420_H11/CodeFlash_24082026_172027.bin
To verify the local copies, run shasum -a 256 -c SHA256SUMS from this directory.
