# Imported MFi identity for hub-less units

_Units without the USB hub have no MFi coprocessor; the daemon and hook can
use the owner's certificate and key files instead._

---

[Wireless overview](README.md) · [iAP2 daemon](IAP2_DAEMON.md)

## 📋 When this applies

The production daemon reads the accessory certificate and signs iAP2
challenges through the MFi coprocessor on `/dev/i2c8`, and stock AirPlay
answers `/auth-setup` through the same chip. Cars without the USB hub have
neither. Setting both variables below selects an imported identity for the
two authentication paths; the I2C bus is never opened. Units with a hub
leave both unset and keep the chip path byte for byte.

| Variable | Content |
|---|---|
| `CP_MFI_CERT_FILE` | DER accessory certificate: X.509 or PKCS#7 (`.p7b`) |
| `CP_MFI_KEY_FILE` | DER PKCS#8 private key (`.pk8`), unencrypted, RSA-1024 or EC P-256 |

The pair must match: the private key must be the certificate's key. The
CarLink/DiPlay offline pair (`certificate.p7b` plus `identity.pk8`, EC
P-256) is this shape, as are dumps from official RSA or P-256 chips.

## 📥 Import

Copy the two files into an `mfi` directory next to the installer on the SD
card, keeping these exact names:

```text
/mod/mfi/certificate.p7b
/mod/mfi/identity.pk8
```

The wireless installer copies them to `/mnt/persist/carplay/mfi/` (directory
mode `0700`, files `0600`) and pins the two variables in
`wireless_carplay.env`. `wireless_autoconf` preserves the pins across
refreshes. Reinstalling without the `mfi` directory leaves a previous
import untouched; uninstalling removes `/mnt/persist/carplay` wholesale.

Manual setup over SSH is equivalent: place the files, set both variables in
the env file, and restart the daemon. One variable without the other is a
startup error, never a silent fallback.

## 🔐 Behavior

- The daemon loads and cross-checks the pair at startup
  (`--check-config` does the same check). RSA answers 20-byte challenges
  with PKCS#1 v1.5/SHA-1; P-256 answers 32-byte challenges with raw ECDSA
  `r || s`. Any other challenge size is rejected.
- The hook serves the file certificate from
  `APSMFiPlatform_CopyCertificate` and signs `/auth-setup` digests: RSA
  directly, P-256 through the SHA-1/SHA-256 SAP remap proven by the lab
  adapter. Non-SAP digests still fall through to stock.
- Signing runs against factory `libcrypto.so.2` through `qnx_filemfi.c`;
  no key material is logged. The daemon logs only the key type and sizes
  (`[mfi] file identity selected`, `[file-mfi] loaded ec-p256 identity`).
  The hook logs `file identity active` at WARN in `/tmp/carplay_hook.log`.
- RSA keys other than 1024-bit are rejected at load.

## 🧪 Validation status

Host suites execute the production C shim and the hook adapter against the
pinned fixture plus generated RSA material (`run_tests.sh`
`file_mfi_shim_test`/`file_mfi_hook_test`, `cargo test --test file_mfi`).
Chip cars are unaffected: without the variables every new branch forwards
to stock. A hub-less ER P5152 unit completed iAP2 authentication and a
wireless session with an imported P-256 identity.

Hub-less cars may also lack the CarPlay FEC. Authentication then succeeds,
but stock SI refuses the session: the daemon logs `SI policy denied` and
SI logs `appFecInfo=FecState: [... carplay=DENIED ...]`. Enable the FEC
(M.I.B. AIO patch) before debugging the identity.

## 🔗 Implementation

| Component | Source |
|---|---|
| Shared crypto shim (dlopened libcrypto) | [qnx_filemfi.c](../../wireless/daemon/src/qnx_filemfi.c) · [qnx_filemfi.h](../../wireless/daemon/src/qnx_filemfi.h) |
| Daemon provider and host test backend | [file_mfi.rs](../../wireless/daemon/src/file_mfi.rs) |
| Daemon chip/file selection | [main.rs](../../wireless/daemon/src/main.rs) (`QnxAuth`) |
| Hook SAP adapter | [mfi_file.c](../../hook/wireless/mfi_file.c) |
| Env pin preservation | [wireless_autoconf.c](../../wireless/integration/wireless_autoconf.c) |
| Card import | [custom.sh](../../install_MoreIncredibleBash/mod/custom.sh) (`patch_wireless`) |
