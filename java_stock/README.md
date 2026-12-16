# Stock HMI classes per firmware

Each jar is the firmware's `lsd.jxe` (`ifs_hmi` image) run through `jxe2jar`: `src/jxe2jar.py` convert, `tools/combine.sh --appimg` with that same release's own app partition (`eso/bundles`, `eso/bundles_prod`, `eso/hmi/lsd/jars`), no un-inlining (the uninlined `*-final.jar` in `Tools/jxe2jar/out/` is only for decompiling). They are for compiling and for checking `carplay_hook.jar`, which replaces whole stock classes, against other trains (`tests/JavaStockLinkageAudit.java`).

| Jar | Firmware | `/ifs/lsd.jxe` size |
|---|---|---:|
| `US_MU1316_lsd.jar` | MHI2Q_US_AUG22_P5087 (MU1316) | 60604861 |
| `EU_MU1329_lsd.jar` | MHI2Q_ER_AUG22_P5092 (MU1329) | 60608471 |
| `CN_MU1003_lsd.jar` | MHI2Q_CN_AUG22_K1004 (MU1003) | 60285367 |
| `CN_MU1301_lsd.jar` | MHI2Q_CN_AUG22_P1301 (MU1301) | 60284923 |
| `CN_MU1404_lsd.jar` | MHI2Q_CN_AUG22_P1404 (MU1404) | 60291829 |

MU1301 was converted from the owner's `/ifs/lsd.jxe` (SHA-256
`326d5bcda0751a857d22eda6975dfa25d449304644b8627b10d62fa51a678505`) via
`src/jxe2jar.py` without any app-partition archives (30,348 classes; all
replaced stock classes live in `lsd.jxe`). No other firmware's app archives
were used.

MU1404 was converted from the owner's `MU1404-lsd.jxe` and combined with the 72
Java archives in that backup's `MMX2/app/70/default/app.img`. It contains 34,297
classes. No other firmware's app archives were used. The shared CN patch is
checked against all three CN corpora by `scripts/audit_java_variants.sh`.
