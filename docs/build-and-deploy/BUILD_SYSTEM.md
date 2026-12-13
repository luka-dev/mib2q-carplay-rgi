# Build System

*How source becomes shipped binaries: one Docker QNX toolchain, a shared compile+verify core, and a set of ABI-safety asserts that reject a bad `.so` before it can reach a car.*

---

## 🔧 The toolchain

Everything cross-compiles inside one Docker image family, `qnx65-armv7-toolchain`, built from [luka-dev/qnx65-armv7-toolchain](https://github.com/luka-dev/qnx65-armv7-toolchain). No VM is needed. Build the image once; if it is missing, the build stops and prints the same command:

```bash
git clone https://github.com/luka-dev/qnx65-armv7-toolchain
cd qnx65-armv7-toolchain
./host-scripts/qnx-run.sh build        # :8.5-full, also tagged :latest
./host-scripts/qnx-run.sh build 4.9    # :4.9, only for QNX_TOOLCHAIN_VARIANT=4.9
```

The tag picks the compiler:

| Tag | Compiler | Used by |
|---|---|---|
| `latest` | GCC 8.5.0 (`:latest` is the `8.5-full` image) | fallback for the hook and renderers |
| `8.5` | GCC 8.5.0 + gas 2.38 | preferred local image for the hook and renderers |
| `4.9` | GCC 4.9.4 + stock gas 2.19 | the hook, as the legacy baseline |

The hook and renderers honor `QNX_TOOLCHAIN_VARIANT`. When it is unset, both prefer an installed `:8.5` image and fall back to `:latest`. The hook accepts `8.5`, `4.9` and `latest`. The wireless Rust daemon uses `QNX_RUST_IMAGE`, which defaults to `qnx65-armv7-toolchain:8.5-rust`. [Toolchain resolver](../../scripts/qnx_toolchain.sh)

The BSP client libraries (`libscreen`, `libEGL`, `libGLESv2`, `libOmxCore`) export their API **only on the unit**, because the generic SDP does not have them. The renderer build therefore generates **import stubs**: the right symbol names with empty bodies, under the right SONAME, so the link resolves. It also links with `--allow-shlib-undefined`, which leaves each BSP library's own dependencies to be resolved on the unit at runtime.

## 🍎 Building and testing on macOS

`scripts/build_release_macos.sh` is the one-step release build on an Apple Silicon Mac. It checks the host tools and names the missing ones. If an image is absent, it builds `:8.5` and `:8.5-rust` from `../qnx65-armv7-toolchain` (or `QNX_TOOLCHAIN_DIR`) and then runs `scripts/prepare_install.sh`. It then checks that the newest install, uninstall and logging zips open. Under amd64 emulation an image build sometimes drops with `error reading from server: EOF`; the script retries once.

| Host tool | Why | Install |
|---|---|---|
| `readelf` | release library checks in `prepare_install.sh` | `brew install binutils` (keg-only, the script adds it to `PATH`) |
| `ld.lld` | `wireless/graft/build_universal_blob.py` links the btstack graft on the host | `brew install lld` |
| JDK 8 | the Java patch compiles with `-source/-target 1.4` | `brew install --cask zulu@8`, or `JAVA8_HOME` |
| Python 3.10+ | `scripts/network_patcher.py` | `brew install python` |
| `7zz` | unpacking firmware updates | `brew install sevenzip` |

Installer tests run against real firmware. `scripts/unpack_firmware.sh <update.7z|folder> <NAME>` unpacks an update into `$CARPLAY_UNPACKED_ROOT/<NAME>/qnx6/MMX2QC/{app,efs-sys}/10/default/…`. The default root is `../../Tools/mhi2q-qemu/out/unpacked`. The script reads the QNX6 `app.img`/`system.img` with [`tools/qnx6_extract.py`](../../tools/qnx6_extract.py), whose filesystem starts at `0x2000`. Name the folder `<train>_<MU>`, for example `MHI2Q_ER_AUG22_P5092_MU1329`.

`scripts/test_install_eu.sh` builds a fake unit only from the EU `MHI2Q_ER_AUG22_P5092_MU1329` firmware. It then runs the staged installer, a re-run and the standalone uninstaller. It checks the verified-train gate and wired + wireless + Wi-Fi activation, that each stock file keeps a byte-exact `.carplay-stock`, that a re-run leaves the unit unchanged, and that uninstall returns the whole unit to stock byte for byte. The unit ships GNU awk, and `rc_local_manage.sh` passes it multi-line `-v` values. Because the macOS awk rejects these, the installer tests and `scripts/run_tests.sh` run in Debian through `scripts/run_linux_tests.sh`. Its container uses a Korn `/bin/sh` as the unit does. Debian has no JDK 8, so in the container `run_tests.sh` stops at `java_variants_link_test`. The tests from that one on (`build_java.sh` + `audit_java_variants.sh`, `test_binpatch.sh`, `test_airplay_*`, `test_network_patcher.py`, `test_install_e2e.sh`, `test_install_network_policy.sh`, `test_logging_mib.sh`, `test_supervisor_lifecycle.sh`) run natively on macOS with JDK 8.

```bash
./scripts/build_release_macos.sh
./scripts/unpack_firmware.sh ~/Firmwares/HU/<update>.7z MHI2Q_ER_AUG22_P5092_MU1329
./scripts/run_linux_tests.sh
```

## ⚙️ What each script builds

| Script | Input | Output | Notes |
|---|---|---|---|
| `Makefile` | — | — | Convenience entrypoint (`make build`, `make pack`, `make hook`, `make java`, `make renderers`, `make wireless`, `make test`, `make test-fast`). |
| `scripts/prepare_install.sh [--no-build]` | Java, renderers, wireless stack, audio and installer payloads | `build/install_<stamp>.zip`, `build/uninstall_<stamp>.zip`, `build/logging_<stamp>.zip` (staged under `build/release/`) | Unified release package (`mod/` directly at each ZIP root). Pass `--no-build` to re-verify and repack existing outputs. |
| `scripts/build_wireless.sh` | Wireless components and the shared hook | Wireless daemon, SI adapter, launcher, helpers and unified hook under their respective build directories | The unified hook and APAC library are written to `build/wireless/`. |
| `scripts/build_hook.sh` | `hook/`, `apac_decoder/`, `wireless/receiver_bridge/` | `build/wireless/libcarplay_hook.so` (+ `libcarplay_apac.so`) | Unified wired + wireless + audio hook build (`HOOK_WIRELESS=1` by default; `scripts/build_hook_wireless.sh` is an alias). Set `HOOK_WIRELESS=0` for a wired-only dev build in `build/unprotected/`. |
| `scripts/build_hook_common.sh` | — | — | The one shared compile+verify core, `carplay_build_hook()`, sourced by `scripts/build_hook.sh`. |
| `scripts/build_java.sh` | `java_patch/` (+ `java_patch_cn/*.patch`) + `java_resources/` | `build/carplay_hook.jar` (US/EU) + `build/carplay_hook_cn.jar` (CN), each with a `-build.json` receipt | Targets Foundation 1.1 with `-source 1.4 -target 1.4`. It takes no arguments. |
| `scripts/build_renderers.sh [grid]` | `maneuver_render/`, `altscreen_render/`, `common/` | `build/maneuver_render`, `build/altscreen_render` (+ `build/libmaneuver_scene.a`) | The `grid` argument adds `-DCR_DEBUG_GRID` to the maneuver build. |
| `scripts/apac_flags.sh` | — | — | The single source of the APAC compiler flags. The hook core and `apac_decoder/bench/build_qnx_bench.sh` both source it. |
| `scripts/test_all.sh [--fast] [group ...]` | Entire repository (`checks`, `amp`, `hook`, `renderers`, `java`, `wireless`, `installer`) | — | Single-entry host test runner across C/C++, Rust, Java, Python, amp contract and installer E2E suites. `--fast` skips the long libFuzzer runs. |
| `scripts/run_tests.sh` | `hook/`, `tests/` | — | Core hook & audio host tests (also invoked by `scripts/test_all.sh hook`). |

## 🔧 The hook build and its verify


The standard installer includes the APAC decoder as `libcarplay_apac.so`. The hook only `dlopen`s it for a buffered Spatial stream and has no `DT_NEEDED` entry for it. It is C++ behind a C interface and is linked with GCC rather than G++, so `libstdc++.so.6` never ends up in `DT_NEEDED`; the unit's image does not carry that library.

```mermaid
flowchart TB
  accTitle: Hook build and verify flow
  accDescr: Source the flags, compile the APAC and hook objects, and link both shared objects. Then run the hook asserts and, for audio builds, the APAC asserts. Any failure rejects the build; otherwise the binaries are written.

  subgraph compile_stage [Compile in Docker]
    flags["source apac_flags.sh"]
    apac["compile APAC objects"]
    hook["compile hook C sources"]
    link["link with version script"]
  end

  subgraph verify_stage [ABI-safety verify]
    hook_checks["hook asserts 1 to 6"]
    apac_checks["APAC asserts if HOOK_AUDIO=1"]
    markers["trace marker strings"]
  end

  reject["REJECTED: non-zero exit"]
  ship["write binaries to OUTDIR_REL"]

  flags --> apac --> link
  flags --> hook --> link
  link --> hook_checks --> apac_checks --> markers --> ship
  hook_checks -->|fail| reject
  apac_checks -->|fail| reject
  markers -->|fail| reject

  classDef primary fill:#dbeafe,stroke:#2563eb,stroke-width:2px,color:#1e3a5f
  classDef success fill:#dcfce7,stroke:#16a34a,stroke-width:2px,color:#14532d
  classDef danger fill:#fee2e2,stroke:#dc2626,stroke-width:2px,color:#7f1d1d
  classDef neutral fill:#f3f4f6,stroke:#6b7280,stroke-width:2px,color:#1f2937
  class flags,apac,hook,link primary
  class hook_checks,apac_checks,markers neutral
  class ship success
  class reject danger
```

### The ABI-safety asserts

Each assert is there because breaking it makes the `.so` crash or fail to load on the QNX 6.5 unit. Any failed check stops the build with `REJECTED:` (`build_hook_common.sh:158`).

| Assert (`build_hook_common.sh`) | Why it matters |
|---|---|
| `emutls = 0` | `__thread` on GCC/QNX 6.5 ARMv7 produces emulated TLS, and its resolver crashes host threads that were created before our `LD_PRELOAD`. See [Landmines](../LANDMINES.md). |
| No `__cxa_throw` / `__gxx_personality` / `_ZTI` / `_ZTS` / `_ZTV` | No exceptions or RTTI reached the link. |
| No undefined `_Znw` / `_Zna` / `_ZdlPv` / `_ZdaPv` / `__cxa_guard` / `_ZSt` / `_ZNSt` | Nothing from the C++ runtime or STL, and no static-init guards. |
| No `libstdc++` in `DT_NEEDED` | The unit's image does not carry it. |
| No `libcarplay_apac` in `DT_NEEDED` | The codec must stay `dlopen`-only, never a hard dependency. |
| QSA bridge exports: exactly 5 with audio, 0 without | `snd_pcm_{open_name,plugin_params,plugin_setup,plugin_write,close}` must match `HOOK_AUDIO`. |
| HID exports | Normal builds export `HIDDevicePostReport` for multitouch. State-trace builds also export `HIDRemotePlaybackFillReport`. |
| Exact export allowlist | The verifier filters the [export map](../../hook/carplay_hook.exports.map) for the selected audio, wireless and trace flags, then compares it with the symbols defined in the built library. A missing or extra export fails the build. |
| `.init_array` size `000004` and no `*_module_(init\|fini)` | Only the compiler's own entry is allowed. Eager module constructors used to call `pthread_create` while the QNX loader lock was held, so cold start depended on scheduler timing and could deadlock. |
| APAC: emutls, exceptions/RTTI, STL, `libstdc++` and `.init_array` checks repeated, plus exactly one `spa_apac_codec_get_api` export | Loading the codec with `dlopen` must not bring back the hazards removed from the hook. This is skipped for `HOOK_AUDIO=0`. |
| Marker strings | `AUDIO_STATE_TRACE=1` must contain `IAP_NOW_PLAYING_START`, and `ALTSCREEN_PACE_TRACE=1` must contain `111 pace gen=`. |

<details>
<summary>Development hook build flags</summary>

---

Direct hook builds accept the feature and trace flags below. The release packager always enables audio and wireless, uses normal logging and disables both traces, raw packet logging and laboratory modes.

All of these are validated as `0`/`1` in `build_hook_common.sh:54-66`, except the toolchain variant.

| Flag | Default | Effect |
|---|---|---|
| `HOOK_AUDIO` | `1` | `0` removes the type-103 audio path at compile time (`-DHOOK_AUDIO=0`): the `hook/audio/*` sources and the QSA/AirPlay audio interposers are left out, and `libcarplay_apac.so` is not built. A codec left in the output directory by an earlier audio build is removed. `AUDIO_SPATIAL=0` only disables type 103 at runtime; `HOOK_AUDIO=0` takes it out of the binary. |
| `AUDIO_STATE_TRACE` | `0` | `1` sets `-DENABLE_STATE_TRACE=1`, a compact lifecycle trace; like `ALTSCREEN_PACE_TRACE=1` it compiles the normal hook log out (`-DENABLE_LOGGING=0`). It adds the trace-only HID export and checks the trace markers after the build. |
| `ALTSCREEN_PACE_TRACE` | `0` | `1` sets `-DENABLE_ALTSCREEN_PACE_TRACE=1`, a stream-111 pacing trace. The markers are checked after the build. |
| `LOG_RGD_PACKET_RAW` | `0` | `1` sets `-DRGD_TRACE_RAW_FULL=1`, which logs raw RGD packets. Not with a trace build. |
| `QNX_TOOLCHAIN_VARIANT` | Installed `8.5`, otherwise `latest` | Overrides the C toolchain tag. |

<a id="logging-options"></a>

There is one production image; the old `LOG=0` variant was removed on 2026-09-24 and `LOG=0` now stops the build. A trace build (`AUDIO_STATE_TRACE=1` or `ALTSCREEN_PACE_TRACE=1`) compiles the normal hook log out on its own and writes only its compact ledger. Everything else is switched at runtime by one marker file, `/mnt/app/carplay_verbose` or `/tmp/carplay_verbose`:

| Part | Without the marker | With the marker | When the marker is read |
|---|---|---|---|
| Hook `/tmp/carplay_hook.log` | WARN and ERROR only | INFO as well | once per `dio_manager`, i.e. per phone connect (`log_verbose()`, `hook/framework/logging.c`) |
| Hook audio diagnostics | none | probe103 plists and control trace, APAP/RTCP, magic-cookie and elementary-stream captures in `/tmp/spatial_*` (`hook/audio/audio_hook.c`) | same |
| Hook stream-111 pace report | none (always on with `ALTSCREEN_PACE_TRACE=1`) | one summary per 300 access units (`hook/altscreen/altscreen_hook.c`) | same |
| `altscreen_render` | startup lines, first three frames per counter, errors | plus the 600-frame socket, decode, OMX buffer and swap statistics | at every report, so it follows the marker live (`log_verbose_marker()`, `common/log_stamp.h`) |
| Java `/tmp/carplay_java.log` | WARN and ERROR only | INFO as well | once at j9 start (`Log.resolveInitialLevel`) |
| `maneuver_render`, wrapper scripts | always written: events and lifecycle only | unchanged | — |

`SPA_TAP` keeps its own environment gate. Without the marker `LOG_INFO` never reaches the log, so instrumentation you want to read back from a normal drive must use `LOG_WARN`. `logging_MoreIncredibleBash` creates `/tmp/carplay_verbose` for you ([Deploy and Release](DEPLOY_AND_RELEASE.md#collecting-logs)).

</details>

---

## 🎛️ Input runtime knobs and offline checks

`ALTSCREEN_ZOOM_INTERVAL_MS`, `ALTSCREEN_ZOOM_TAIL_MS` and
`ALTSCREEN_ZOOM_INVERT` are hook-process runtime environment variables, not
compiler flags. Interval and tail are read once when the command worker starts;
inversion is read on input. Defaults/ranges and ownership rules are documented
in [Input commands](../altscreen-and-video/ALTSCREEN_INPUT_COMMANDS.md).

```sh
FUZZ_SECONDS=15 bash scripts/test_altscreen_pacing.sh --tsan --linux --qnx --regression
```

The runner writes an atomic source-hashed report and marks unrequested checks
`not_run`. `FUZZ_SECONDS` is a per-target budget across three fuzz targets, not
the whole script duration. The current result is 25 C sanitizer suites,
6 report-contract cases, 10 TSan suites and 8 Linux suites, plus Clang/API checks,
QNX builds and full regression. These commands perform local validation and
builds; they do not deploy or restart the head unit. Detailed logs and fixture
limits: [Pacing Validation](../altscreen-and-video/ALTSCREEN_PACING_VALIDATION.md).

## 📦 The Java build

`build_java.sh` builds two variants of `java_patch/`, the only Java tree: `carplay_hook.jar` against `java_stock/US_MU1316_lsd.jar` (US MU1316, EU MU1329 and JP MU1017 have byte-identical stock classes for everything we replace) and `carplay_hook_cn.jar`, the same tree with the CN stock delta from `java_patch_cn/` applied strictly (`patch -F0`), against `java_stock/CN_MU1003_lsd.jar`. `scripts/audit_java_variants.sh` (in `run_tests.sh`) requires 0 linkage errors for each jar on its firmwares. Both compile with two OSGi jars, using the bundled Zulu JDK 8 `javac` with `-source 1.4 -target 1.4` (`:17-23`, `:62`). It then copies `java_resources/` into the jar (`:70`). The unit runs IBM J9 **Foundation Profile 1.1** (about J2SE 1.4, `jclfoun11`), so the bytecode is major version 48 and the code cannot use generics, enums, enhanced for-loops or autoboxing. `-target 1.4` matters because it makes `"a"+b` compile to `StringBuffer`; the runtime has no `StringBuilder`.

Trap: targeting 1.4 against a JDK 8 `rt.jar` does **not** restrict which APIs you can call. A 1.5 method compiles fine and then throws `NoSuchMethodError` on the unit.

The build ID comes from `CARPLAY_BUILD_ID`, or failing that from `git describe --always --dirty` (`:52`). It is written into a generated copy of `CarPlayApp.java`, and the source tree is never edited (`:54-60`). The build also writes `build/carplay_hook-build.json`, which records the jar's size, SHA-256, build ID, commit, whether the source was dirty, and `deployed: false` (`:74-86`).

## 📊 The renderers

`build_renderers.sh` builds `maneuver_render` and `altscreen_render` with the shared QNX toolchain resolver.

- The maneuver scene engine (`maneuver_render/scene/*.cpp`) is C++11 compiled with `-fno-exceptions -fno-rtti` and archived into `build/libmaneuver_scene.a`. If it pulls in any C++ runtime symbol, the build fails (`:61-77`). The top-level binaries are C.
- `maneuver_render` links stubs for `libscreen`, `libEGL` and `libGLESv2` (`:57-74`).
- `altscreen_render` links stubs for `libscreen`, `libOmxCore`, `libEGL` and `libGLESv2` (`:82-92`). It uses EGL/GLES because its loader is a GLES2 shader (`loader/prism.c`, `screen_egl_present.c`).
- Both binaries are checked to be ARM ELF with `emutls = 0` (`:95-102`).

At runtime, `maneuver_render`'s EGL needs `GRAPHICS_ROOT=/proc/boot`. The generation monitor starts every renderer with that variable set and with `LD_PRELOAD` cleared (`deploy/smartphone_integrator/carplay_monitor.sh:93`). See [Landmines](../LANDMINES.md).

## ⚡ Determinism note

`apac_flags.sh` is the only definition of how the APAC decoder is compiled. The shipping build and the benchmark both source it, because a drifted copy would let the benchmark report headroom for a binary nobody ships. `-fno-threadsafe-statics` avoids `__cxa_guard_acquire`, which this libstdc++ configuration lacks. `-D_NO_CPP_INLINES` stops the QNX headers from pulling in C++ inline definitions (`apac_flags.sh:12-20`). The flags also include `-Wall -Wextra -Werror`. The host-side upmix bench compiles with `-ffp-contract=off` because the ARMv7 target has no FMA, and a host build that fused multiply-adds would not match the unit's arithmetic (`tools/stereo-upmix-render/bench/build_host.sh:9-11`).

Provenance: `scripts/build_hook.sh`, `scripts/build_hook_common.sh`, `scripts/build_java.sh`, `scripts/build_renderers.sh`, `scripts/apac_flags.sh`, `scripts/run_tests.sh`, [qnx65-armv7-toolchain README](https://github.com/luka-dev/qnx65-armv7-toolchain#readme).

## 🔍 Checking a build beyond the asserts

The asserts gate the hook `.so` only. The Java jar and the cross-process wire are checked by separate scripts, used by every production audit ([Production Audits](archive/PRODUCTION_AUDITS.md)):

- `scripts/audit_java_stock.sh` rebuilds the jar and checks every reference both ways against the real MU1316 J9 classes (`MU1316-final.jar`, `MU1316-combined.jar`, the firmware `jcl.jar`), never the JDK 8 `rt.jar`. This is what catches a 1.5 API that `-target 1.4` lets through.
- `scripts/check_local_protocols.py` checks that the Java and C wire constants match (39–41 of them across audits) and that every shipped class is version 48.0.
- After a Java build, `javap -verbose` on a class should show the real build ID; a literal `@BUILD_ID@` means the generated source was not used.

History: before the Docker image the hook was built by `compile_c.sh` over SSH on a QNX 6.5 SDP VM, and the jar was described as "Java 1.2" but compiled with `-source 8 -target 8`; both are superseded ([Archive and History](../reference/archive/ARCHIVE_AND_HISTORY.md)). The 2026-09-14 baseline audit removed an unused `-lm` from the altScreen link; the later PRISM loader needs libm again, so both renderer links carry `-lm` today (`scripts/build_renderers.sh:74`, `:92`). **[code]**

---

## 📚 Sources

Merged originals were removed from the tree after this note absorbed them; they remain in git history (commit 23972aa).

- `ARCHITECTURE`: the list of supported build outputs.
- `HOOK_RELEASE_SAFETY_AUDIT`: origin of the hidden-visibility export allowlist.
- `FRIDAY_BASELINE_AUDIT_2026_09_14`: the `-lm` removal.
- `oldREADME`: the pre-Docker build.

## 📚 Documentation checks

Run these from the repository root when changing documentation:

```sh
python3 scripts/gen_docs_map.py --check
python3 scripts/check_docs.py
python3 scripts/test_check_docs.py
```

If the generated map is stale, update its topic placement and run `python3 scripts/gen_docs_map.py`. The link checker covers the root README and all `docs/` Markdown, including historical sources. It ignores code examples and external websites. Public export also runs it and fails on broken targets/anchors; new documentation and the checker must be deliberately tracked before export, because the snapshot uses `git ls-files`.
