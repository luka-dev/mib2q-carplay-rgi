# Manual update receiver for MMX bench work

The standalone C99 receiver serves the existing [phone page](../tools/update_manager/web/phone.html)
and talks to the opt-in Java menu. It does not depend on Python, MicroPython, curl,
an unzip utility or a permanent Internet connection on the unit. It makes no
outbound requests. No boot script, installer, firewall or receiver policy is changed.

| Program | Scope |
| --- | --- |
| `probe` | Read the reference JAR, renderer and current atlas. Receive, select and check a package. No transaction code is linked. Storage for phone uploads is temporary. |
| `shadow` | Run the same flow against a private copy of the atlas. Exercise manual installation, a persistent pending state, separate acknowledgement, history and one rollback. The renderer never reads this copy. |

**For an isolated bench only.** Neither program installs a release into the active
mod. No system firmware, executable, Java class, configuration, audio or boot file
is an allowed destination. The existing SD installer and recovery route are
unchanged. Use the [bench checklist](BENCH.md) before considering any unit trial.

## Build and test

Use a separate checkout of [Monocypher 4.0.2](https://github.com/LoupVaillant/Monocypher/tree/4.0.2)
at `0d85f98c9d9b0227e42cf795cb527dff372b40a4`. The build verifies four source
digests. Keep the upstream license notices with distributed binaries. The host
suite uses Apple Clang, Python 3.11+, OpenSSL 3 on PATH, macOS WebKit and the
project's JDK 8. Set `OPENSSL_DIR` if OpenSSL is outside /opt/homebrew/opt/openssl@3.
From the repository root with loopback available, run

```sh
export MONOCYPHER_DIR=/absolute/path/to/Monocypher
export JAVA8_HOME=/absolute/path/to/jdk8
out="$(mktemp -d)"
bash scripts/build_java.sh
bash update/build.sh host "$out"
"$out/test_http" tools/update_manager/web
"$out/test_media"
"$out/test_transaction"
python3 -B update/test_native.py "$out" --java --webkit
```

Omit the two optional arguments for a socket-only run. The Java test uses
127.0.0.1:19872 and synthetic stock media events. Stop any other lab using this
port first. The WebKit test sends a synthetic File through the actual phone UI.
Rebuild in another directory with `SANITIZE=address,undefined` or `SANITIZE=thread`
for instrumented host runs. The interruption suite kills child processes in its
own temporary tree. It does not reproduce physical power loss.

For the QNX target, use the local Docker image from the
[project toolchain](https://github.com/luka-dev/qnx65-armv7-toolchain).
The build runs offline and prints ELF headers and dependencies.

```sh
QNX_TOOLCHAIN_VARIANT=15 bash update/build.sh qnx "$out/arm"
```

The OpenSSL SHA-256 and zlib CRC primitives come from the target SDK's static
archives. Ed25519 verification uses the standard Ed25519 extension in Monocypher.
The normal project build does not enable, copy or start either executable.

## Scope of the signed package

The profile identifies exactly two build artifacts. Compute SHA-256 over the
concatenation of the lowercase SHA-256 hex strings of `carplay_hook.jar` and
`maneuver_render`, in that order. The source and target atlas have their own
digests. `atlas-1` is a local baseline revision, independent of the MMI train and
the mod release number. Each normal transition increments that revision by one.
A rollback consumes the retained predecessor. This is a compatibility check for
one data resource, insufficient to identify a complete release or firmware train.

[release.py](release.py) is an offline reference publisher. With an explicit
private Ed25519 key, trusted reference directory, source sequence, replacement
atlas and new output path it creates a standalone data package. It does not fetch
releases or provision trust. Only a public key provisioned independently is
read by the receiver. There is no default release key, key rotation or production
signing infrastructure.

[package.c](package.c) reconstructs the canonical manifest from trusted state
and measured bytes. The UTF-8 manifest uses sorted keys, compact JSON and one
trailing LF. The signature covers those exact bytes. Only three stored members in
a fixed order are accepted. Local and central headers, CRCs, timestamps, modes,
names, offsets and end record must match the publisher byte for byte. There is no
general extraction step. The only payload is the 917,504-byte RGBA data read at a
verified offset. A signed package for a different source or profile is rejected.
Existing GitHub release ZIPs, the Python demo and this format are distinct.
Files from the catalog may reach the receiver but cannot pass this verifier.

## Integration

- [main.c](main.c) serializes bounded local requests. [manager.c](manager.c)
  owns a single session. `STATE` is passive. Commands use a 32-hex one-use nonce.
  Only cancellation may use the previous nonce across an asynchronous phone
  transition. Each new visit gets its own operation ID. A five-minute deadline,
  a long clock gap, a changed interface or a changed volume ends the session.
- The [menu](../java_patch/com/luka/carplay/connectivity/ModUpdateMenu.java) is
  disabled unless `export CARPLAY_UPDATE_MANAGER=1` is present in the mod's
  environment file. On `native=1` its [media listener](../java_patch/com/luka/carplay/connectivity/ModUpdateMedia.java)
  associates a physical slot with a mount tag A or B. For example, `SD 1 B`
  browses slot 1 on /fs/sdb0. A new list invalidates outstanding card consent.
  Only regular filesystem cards qualify. A read-only slot is excluded for uploads.
- [media.c](media.c) pins a volume, rejects protected media markers, more than
  512 entries or over 24 candidates and never recurses. The root must contain
  a regular single-link `install_*.zip` of at most 16 MiB for offline selection.
  Names are limited to 100 ASCII letters, digits, dot, underscore and hyphen.
  The menu selects an opaque ID. Verification and switching reuse the descriptor.
  There is no copy of an offline archive into internal storage.
- [Temporary HTTP](HTTP.md) starts only for `OPEN` or `RESULT`. Manual approval
  on the local screen follows comparison of the PIN. The native menu shows
  address and PIN. Graphical QR rendering is currently available in the Mac lab.
  The receiver requires space for the declared length plus a 1 MiB reserve on
  the chosen filesystem. It unlinks a new empty file before accepting bytes.
  Unsupported semantics cause a refusal. A failed cleanup disables further
  transfers in the process. Never remove unknown files automatically.
- Neither receipt nor selection triggers inspection. `CHECK` records the measured
  archive digest in `sha256`. Review the transition before `INSTALL`.
  [Transaction and recovery](TRANSACTION.md) run only in the shadow build.
  A worker checks the package again and asks for two decisions. Cancellation
  is available until the final decision. `tx_status` rechecks the journal,
  active copy and required backup before reporting completion or sharing history.
  `RESULT` opens a new read-only phone session. There is no HTTP switch or restart.
- For host-only protocol experiments, prefix each command with the program,
  absolute private directory, absolute web directory and control port (0 selects
  an ephemeral port). The private directory contains public.key, carplay_hook.jar,
  maneuver_render, flag_atlas.rgba and sd1 and sd2 directories. QNX accepts none
  of these path or port overrides. See [platform.c](platform.c).

An absent safety observation never grants permission to replace a working file.
The shadow simulation flag refers only to the private copy. Plain HTTP and
loopback trust require an isolated network and trusted local processes.
No component here proves stable power, vehicle state, SI exclusion, post-boot
renderer health or an authenticated local menu.
