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

## 📥 Automatic hardware detection & install

The release package bundles the public CarLink/DiPlay EC P-256 fallback pair
in `deploy/mfi/` (staged under `mod/carplay/wireless/mfi/` and SHA-256 verified
by `wireless/manifest.json`). During installation, `custom.sh` probes the
unit's hardware MFi coprocessor over `/dev/i2c8` (`wireless-daemon --probe-mfi`,
read-only certificate read):

- **Hardware MFi chip present (cars with a CarPlay USB hub):** file MFi is not
  needed. The installer skips both the bundled pair and any `/mod/mfi/` files,
  removes any leftover `/mnt/app/root/hooks/mfi/` or legacy
  `/mnt/persist/carplay/mfi/`, and keeps the genuine hardware coprocessor active.
- **No hardware MFi chip detected (hub-less units):** the installer validates
  the pair cryptographically (`wireless-daemon --check-mfi`, matching key/cert
  plus sign smoke test against factory `libcrypto.so.2`) and installs it
  atomically into `/mnt/app/root/hooks/mfi/` (directory mode `0700`, files
  `0600`) — keeping certificate material on `/mnt/app` (read-only at runtime)
  rather than `/mnt/persist`:
  1. Custom owner override `/mod/mfi/certificate.p7b` + `/mod/mfi/identity.pk8`
     on the SD card, if both files are supplied.
  2. Existing `/mnt/app/root/hooks/mfi/` pair (or migrated legacy
     `/mnt/persist/carplay/mfi/` pair), preserved across upgrades.
  3. Bundled fallback `mod/carplay/wireless/mfi/{certificate.p7b,identity.pk8}`,
     installed automatically with zero manual setup.

The shared `/mnt/app/root/hooks/carplay.env` automatically exports
`CP_MFI_CERT_FILE` and `CP_MFI_KEY_FILE` whenever files are present under
`/mnt/app/root/hooks/mfi/` (for both `wireless-daemon` and `dio_manager`), and
leaves both unset when absent. `reset-pairings` never touches
`/mnt/app/root/hooks/mfi/`; uninstalling removes `/mnt/app/root/hooks/mfi/`
completely.

Manual setup over SSH is equivalent: remount `/mnt/app` writable, place the two
files in `/mnt/app/root/hooks/mfi/` (`0700`/`0600`) — or export custom
`CP_MFI_CERT_FILE` and `CP_MFI_KEY_FILE` paths in `carplay.env` — and restart
the daemon. One variable without the other (or a missing half of the pair) is a
startup error, never a silent fallback.

## 🔐 Behavior

- The daemon loads and cross-checks the pair at startup
  (`--check-config` does the same check). RSA answers 20-byte challenges
  with PKCS#1 v1.5/SHA-1; P-256 answers 32-byte challenges with raw ECDSA
  `r || s`. Any other challenge size is rejected.
- The hook serves the file certificate from
  `APSMFiPlatform_CopyCertificate` and signs `/auth-setup` digests: RSA
  directly, P-256 through the SHA-1/SHA-256 SAP remap proven by the lab
  adapter (or directly if a 32-byte digest is supplied). Non-SAP digests still
  fall through to stock.
- Signing runs against factory `libcrypto.so.2` through `qnx_filemfi.c`;
  no key material is logged and private key buffers are zeroized on teardown.
  The daemon logs only the key type and certificate size
  (`[mfi] file identity active (ec-p256, cert 607B); I2C chip not used`).
  The hook logs `file identity active` at WARN in `/tmp/carplay_hook.log`.
- RSA keys other than 1024-bit are rejected at load.

## 🧪 Validation status

Host suites execute the production C shim and the hook adapter against the
pinned fixture plus generated RSA material (`run_tests.sh`
`file_mfi_shim_test`/`file_mfi_hook_test`, `cargo test --test file_mfi`) and
verify SD import, `carplay.env` wiring, legacy migration, and full uninstall in
`test_install_wireless_full.sh`. Chip cars are unaffected: without the files
under `/mnt/app/root/hooks/mfi/` neither variable is exported and every new
branch forwards to stock. A hub-less ER P5152 unit completed iAP2
authentication and a wireless session with an imported P-256 identity.

Hub-less cars may also lack the CarPlay FEC. Authentication then succeeds,
but stock SI refuses the session: the daemon logs `SI policy denied` and
SI logs `appFecInfo=FecState: [... carplay=DENIED ...]`. Enable the FEC
(M.I.B. AIO patch) before debugging the identity.

## 🔗 Implementation

| Component | Source |
|---|---|
| Shared crypto shim (dlopened libcrypto) | [qnx_filemfi.c](../../wireless/daemon/src/qnx_filemfi.c) · [qnx_filemfi.h](../../wireless/daemon/src/qnx_filemfi.h) |
| Daemon provider and host test backend | [file_mfi.rs](../../wireless/daemon/src/file_mfi.rs) |
| Daemon chip/file selection | [main.rs](../../wireless/daemon/src/main.rs) (`QnxAuthSource`, `QnxAuth`) |
| Hook SAP adapter | [mfi_file.c](../../hook/wireless/mfi_file.c) |
| Shared runtime environment | [carplay.env](../../deploy/smartphone_integrator/carplay.env) |
| Card import & migration | [custom.sh](../../install_MoreIncredibleBash/mod/custom.sh) (`install_mfi_identity`) |
