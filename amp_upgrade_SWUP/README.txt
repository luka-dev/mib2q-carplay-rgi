J525 discrete 5.1.2 firmware upgrade SWUP package (version 0420) for:
  - AMP16bAPN (8W0 035 465 / PA00003, B9 A4/A5/S4/S5/RS5, HW H10/H11)
  - AMP16qAPN (80A 035 223 A / AD602, Q5/SQ5, HW H02..H06)

Built and BB'06-signed by tools/patch_amp_512_swup.py:
  - V850 SinkNr 0x32 MOST labels 0x13/0x14 -> 0x0D/0x0F (TFL/TFR)
  - V850 outer_api18_writer hook (Surround Level stock on pair_b[0..7]; Height pair_b[8..9]:
    true 3D Off = -100 dB, Linear/Low = 0 dB, Med = +3 dB, High = +6 dB in Bank 2)
  - V850 matrix hook (clean L/R/C/Rear/Effect without crosstalk; hardware Bus_LFE 33-66 Hz sub crossover kept stock;
    explicitly drives SHARC DM(0x0C0260) from active bank so Bank 0/1 Symphoria 3D and Bank 2 5.1.2 gate are dataset-independent)
  - V850 C4AB7 loudness flattened to 0.0 dB
  - V850 C4A54 input-delay hook + SHARC boot init (+1719 samples / 35.81 ms on ch6/ch7 TFL/TFR,
    aligning R276/R277 to within 0.2 ms of FL/FR and preserving stock R220/R221 phase alignment)
  - SHARC graph schedule [deint44, deint45, first_b] + parallel boot-mode bitmask DM[0x0C57E4]
    (0x55D55555 -> 0x5D555555 so first_b boots in bypass until V850 B01 upload completes),
    Symphoria LCNTR=3 isolation, and discrete height copy/zero hook @ SW 0x133410 (free Block 0 SRAM gap)
  - Per-device scriptPost installs /HBpersistence/SWDL/amp_512 on RCC only when
    AMP16bAPN or AMP16qAPN is actually flashed (no global FinalScript, so an N/A skip
    never writes a false marker). The CarPlay installer reads the marker from MMX at
    /net/rcc/mnt/efs-persist/SWDL/amp_512 and sets AUDIO_AMP_MODE=external_512 in
    /mnt/app/root/hooks/carplay.env.

Install via Red Engineering Menu (Update -> SD1 -> Standard) and let the MMI decide which
amplifier modules need updating (so an outdated AMP Bootloader is updated automatically if
needed; if already on 0420 and Standard shows N/A, use User-Defined SWDL -> AMP Application).
Then re-run the CarPlay M.I.B. installer so deva-ctrl-qc.so and mmx2_8064/Speaker_cal.acdb
switch to 8ch.
