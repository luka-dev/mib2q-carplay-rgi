# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

A mod for the Audi MHI2Q head unit (QNX 6.5, ARMv7; reference firmware MU1316/MU1329): wireless CarPlay, CarPlay maps and turn-by-turn guidance on the Virtual Cockpit and HUD, 5.1 / 5.1.2 Dolby Atmos audio with UpMix, and MMI touchpad/console-key integration. It does not replace the stock CarPlay stack. It adds to stock binaries through an `LD_PRELOAD` hook, a Java patch jar, two external renderers and installer-applied binary patches.

`docs/` is the source of truth and is large. Start with `docs/reference/ARCHITECTURE.md` and `docs/LANDMINES.md`, then read the subsystem guide (`docs/<area>/README.md`) before changing a contract.

## Commands

Everything for the unit cross-compiles in the Docker image `qnx65-armv7-toolchain` (from github.com/luka-dev/qnx65-armv7-toolchain). The build stops and prints the build command if the image is missing. The `QNX_TOOLCHAIN_VARIANT` setting (`8.5` | `4.9` | `latest`) picks the C toolchain. The Rust daemon uses `QNX_RUST_IMAGE` (default `:8.5-rust`). Resolver: `scripts/qnx_toolchain.sh`.

The root `Makefile` wraps the scripts (`make help` lists the targets):

```bash
make build      # scripts/prepare_install.sh: full rebuild -> build/{install,uninstall,logging}_<stamp>.zip (staged in build/release/)
make pack       # prepare_install.sh --no-build: re-verify and repack existing outputs
make hook       # scripts/build_hook.sh: unified wired+wireless+audio hook -> build/wireless/libcarplay_hook.so (+ libcarplay_apac.so)
make wireless   # scripts/build_wireless.sh: wireless daemon, SI adapter, helpers + unified hook
make java       # scripts/build_java.sh: build/carplay_hook.jar (US/EU) + carplay_hook_cn.jar (CN)
make renderers  # scripts/build_renderers.sh: build/maneuver_render, build/altscreen_render
./scripts/build_release_macos.sh   # one-step release on Apple Silicon (checks host tools, builds images, runs prepare_install.sh)
```

Dev hook flags (`0`/`1`, validated in `scripts/build_hook_common.sh`): `HOOK_WIRELESS` (`0` gives a wired-only build in `build/unprotected/`), `HOOK_AUDIO`, `AUDIO_STATE_TRACE`, `ALTSCREEN_PACE_TRACE`, `LOG_RGD_PACKET_RAW`. There is one production log level. `LOG=0` is rejected. Verbose logging is a runtime marker file (`/tmp/carplay_verbose`).

Tests:

```bash
./scripts/test_all.sh [--fast] [group ...]   # whole host suite; groups: checks amp hook renderers java wireless installer (make test / test-fast)
./scripts/run_linux_tests.sh                 # default: test_install_eu.sh + run_tests.sh in Debian (mksh /bin/sh, gawk, clang)
./scripts/run_linux_tests.sh scripts/X.sh    # run named test scripts in that container
sh scripts/run_tests.sh                      # core hook/audio/installer suite (the "hook" group), set -e
make -C apac_decoder check                   # APAC decoder suite
python3 -m unittest discover -s tests -p test_<name>.py   # one Python test
bash scripts/test_<area>.sh                  # one area, e.g. test_lane_guidance_e2e.sh, test_route_info.sh
```

- Run the installer tests and `run_tests.sh` through `run_linux_tests.sh`. The unit's scripts depend on GNU awk with multi-line `-v` values and a Korn `/bin/sh`, and macOS awk/sh break them. Debian has no JDK 8, so in the container `run_tests.sh` stops at `java_variants_link_test`. Run the rest natively on macOS with JDK 8: `build_java.sh` + `audit_java_variants.sh`, `test_binpatch.sh`, `test_airplay_*`, `test_network_patcher.py`, `test_install_e2e.sh`, `test_install_network_policy.sh`, `test_logging_mib.sh`, `test_clusterdump_mib.sh` and `test_supervisor_lifecycle.sh`.
- To run a single C test, copy its `cc …` line from `scripts/run_tests.sh`. Each test is compiled directly against the `hook/` sources it covers, with `-Wall -Wextra -Werror`.
- The `tests/*.java` files are run by the `scripts/test_*.sh` that names them. `scripts/java_env.sh` locates JDK 8 (`JAVA8_HOME`) and an optional `jxe2jar` checkout (`JXE2JAR`). Tests that need real stock HMI classes print SKIP without it.
- Installer tests need firmware unpacked by `scripts/unpack_firmware.sh <update.7z|dir> MHI2Q_ER_AUG22_P5092_MU1329` into `$CARPLAY_UNPACKED_ROOT` (default `../../Tools/mhi2q-qemu/out/unpacked`). `scripts/test_install_eu.sh` covers install, re-run idempotence and byte-exact uninstall against that EU firmware.
- Altscreen pacing/fuzz suite: `FUZZ_SECONDS=15 bash scripts/test_altscreen_pacing.sh --tsan --linux --qnx --regression`.

When you change documentation, run `python3 scripts/gen_docs_map.py --check` and `python3 scripts/check_docs.py`. The README and `docs/README.md` contain generated blocks (`<!-- BEGIN generated:… -->`). Regenerate them with `python3 scripts/gen_docs_map.py`. Don't hand-edit them.

## Architecture

Runtime chain: `smartphone_integrator` → `deploy/smartphone_integrator/carplay_startup.sh` forks `carplay_monitor.sh` and execs stock `dio_manager` (+ stock `libairplay.so` 210.81) with `libcarplay_hook.so` preloaded. The monitor supervises the two persistent renderers. Java runs inside the stock j9/lsd HMI. Local TCP ports (frame formats in `docs/reference/HOOK_TO_JAVA_BUS.md`):

- hook ↔ Java bus: 19810
- hook → `altscreen_render`, H.264 for the cluster (stream 111): 19831
- `altscreen_render` ↔ Java control: 19832
- `maneuver_render` ↔ Java commands: 19800

**Native hook (`hook/`).** `hook/main.c` registers a module table: `wireless`, `rgd`/routeguidance, `coverart`, `applinks`, `altscreen`, `telephony`, `vehicle`, `media_nav`, cursor, `decoder_optimize`, plus `audio` and `upmix_level` when `HOOK_AUDIO=1`. Each module declares a `hook_module_def_t` (`hook/framework/hook_framework.h`) and subscribes to seams: iAP2 Identify/messages, transport send/recv, AirPlay setup/info/teardown/control, HTTP and file transfer. The framework never names a module. Initialization is lazy, through one `pthread_once` at the first Cinemo boundary. There is no ELF constructor, and the build enforces that. AirPlay entry points that several modules need are interposed once, in `hook/framework/airplay_seams.c`, and fan out by priority. Injected iAP2 frames go through one worker that drops frames whose `(link_session, generation)` became stale.

**Java (`java_patch/`).** This is the only Java tree. It holds replacement stock classes (`de/audi/...`) and new code (`com/luka/carplay/...`). `CarPlayApp` keeps the bus alive and runs an ordered module chain (`AltScreenModule`, then `RgdModule`) on a lifecycle worker. The CN jar is the same tree with `java_patch_cn/*.patch` applied with `patch -F0`. Stock reference jars live in `java_stock/`.

**Renderers.** `maneuver_render/` draws the 3D maneuver/lane scene (C top level, C++11 scene engine built `-fno-exceptions -fno-rtti`) on Screen plane 98. `altscreen_render/` decodes H.264 through OMX and draws it to plane 99 with EGL/GLES. Both link against generated import stubs for the BSP libraries (`libscreen`, `libEGL`, `libGLESv2`, `libOmxCore`), which exist only on the unit. Code shared by both lives in `common/`.

**Audio.** Stereo goes through the SCENE upmix with mask-net c (`hook/audio/scene_*`, `stereo_upmix.c`). Discrete APAC 5.1/5.1.2 goes through the reorder/passthrough path. `apac_decoder/` is a C++ APAC port built as `libcarplay_apac.so`. The hook only `dlopen`s it, never as a `DT_NEEDED` entry. The installer writes `AUDIO_AMP_MODE` (`stock` | `internal` | `external` | `external_512`) into `carplay.env`. `amp_upgrade_SWUP/` and `amp_rollback_SWUP/` are amplifier firmware update packages. `tools/soundamp-*` and `assets/soundamp/` hold the reverse-engineering evidence for them.

**Wireless (`wireless/`).** `daemon/` is the Rust daemon, `si/` the smartphone-integrator adapter, `receiver_bridge/`, `graft/` the btstack graft linked on the host with `ld.lld`, and `vendor/`. The docs are in `docs/wireless-carplay/`. The iOS/QNX emulator stand is `tests/carplay_lab/`.

**Install and deploy.** `deploy/` holds the on-unit scripts and config, binary patches (`binpatch/`), PF rules and HMI/lang patches. The `*_MoreIncredibleBash/` directories are M.I.B. SD-card entry points (install, uninstall, logging, rescue, clusterdump). Release builds run `command.sh` and `main` runs `custom.sh`. The installer keeps a byte-exact `.carplay-stock` backup of every stock file it touches and checks the firmware train against a verified list.

## Constraints that break the unit if violated

The full list is in `docs/LANDMINES.md`. These are the ones most often hit while editing code:

- **Hook `.so` ABI.** `build_hook_common.sh` rejects a hook that has any of the following:
  - `__thread` (emulated TLS crashes host threads)
  - C++ runtime, STL, exceptions or RTTI symbols
  - `libstdc++` or `libcarplay_apac` in `DT_NEEDED`
  - an `.init_array` that is not size `000004`, or `*_module_init`/`_fini` constructors
  - an export set that differs from `hook/carplay_hook.exports.map`

  Don't widen the export allowlist.
- **Java targets IBM J9 Foundation Profile 1.1 (about J2SE 1.4, class version 48).** No generics, enums, enhanced for-loops, autoboxing or `StringBuilder`. `-target 1.4` against JDK 8 still lets 1.5 APIs compile, and they then throw `NoSuchMethodError` on the unit. `scripts/audit_java_stock.sh` / `audit_java_variants.sh` catch this. Never delete a replaced stock class.
- **New interposers.** An exported symbol is not necessarily interposable. Check that each caller goes through PLT/GOT before adding a hook target.
- **Logging.** The live threshold is WARN, so add instrumentation you need to read from a normal drive with `LOG_WARN`. Env gates must check the value (`env_on()`), not `getenv() != NULL`. The unit's `printf` handles one conversion per argument.
- **Floats.** Host-side DSP/float tools build with `-ffp-contract=off`, because the ARMv7 target has no FMA. With GCC 8.5 QNX, use `::fminf`/`::fmaxf`, not `std::fmin`/`std::fmax`.
- **Shared constants.** Java and C wire constants must match. `scripts/check_local_protocols.py` checks them.
- **Deploying.** Ship matched halves together: hook with jar, and jar with `maneuver_render`. Deploying the jar requires a full unit reboot. Restarting the unit or j9 interrupts the vehicle UI and needs explicit authorization.

## Conventions

- Commit subjects use a lowercase area prefix: `rgd:`, `audio,tone:`, `deploy:`, `tools:`, `build:`, `lab:` and so on.
- Generated binaries and reports go in ignored output directories (`build/`, `output/`). A directory under `build/` is not a source branch.
- Docs tag claims by evidence: **[code]**, **[decompile]** and **[car]**. Keep what was verified offline separate from what was observed on a car.
