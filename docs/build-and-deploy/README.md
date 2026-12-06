# Build and Deploy

Start with the [repository workflow](REPOSITORY_WORKFLOW.md) for the canonical source, branches and build boundaries.

*Map of content for turning source into shipped binaries, assembling an installation package, and getting it onto the head unit without bricking anything.*

---

## 📋 What this section covers

Run `bash scripts/prepare_install.sh` from the repository root to build the standard M.I.B. package. It compiles the Java patches, renderers and wireless stack, then packages the unified hook, audio decoder, SCENE model and installation tools. The installer checks the firmware and amplifier on the head unit. [Package layout and installation](DEPLOY_AND_RELEASE.md)

The separate [wireless stock210 review builder](../wireless-carplay/README.md#build-and-reproduce) assembles an offline review archive, not a shipping installer; its source remains under `wireless/`.

This page is the entry point for the domain. Start with [Build System](BUILD_SYSTEM.md) for how the Docker QNX toolchain produces the `.so` / renderers / jar, then [Deploy and Release](DEPLOY_AND_RELEASE.md) for package assembly and installation, and [RE Artifacts](RE_ARTIFACTS.md) for where the reverse-engineering assets live. For the hub note and the trap list see [Home](../README.md) and [Landmines](../LANDMINES.md).

## 📊 Source to unit at a glance

```mermaid
flowchart TB
  accTitle: Source through the toolchain to the head unit
  accDescr: The build compiles native and Java components, assembles the M.I.B. card package and installs compatible components on the head unit.
  src["hook, renderers, Rust daemon, Java patches"]
  docker["QNX toolchain and Java compiler"]
  build["Compiled artifacts"]
  models["models/ scene mask net c"]
  deploy["deploy/ scripts, firmware, PF"]
  assemble["prepare_install.sh release tree"]
  card["M.I.B. card package"]
  unit["custom.sh onto unit root"]
  src --> docker --> build
  build --> assemble
  models --> assemble
  deploy --> assemble
  assemble --> card --> unit
  class src,docker primary
  class build,assemble success
  class card,unit,models,deploy neutral
  classDef primary fill:#dbeafe,stroke:#2563eb,stroke-width:2px,color:#1e3a5f
  classDef success fill:#dcfce7,stroke:#16a34a,stroke-width:2px,color:#14532d
  classDef neutral fill:#f3f4f6,stroke:#6b7280,stroke-width:2px,color:#1f2937
```

## 🔗 The notes

| Note | What it covers |
|---|---|
| [Build System](BUILD_SYSTEM.md) | Toolchain selection, `build_hook.sh` and the shared compile+verify core; the ABI-safety asserts (emutls, export allowlist, `.init_array`, no libstdc++, QSA/HID export counts); Java, renderers, host tests, and the single-source APAC flags. |
| [Deploy and Release](DEPLOY_AND_RELEASE.md) | Package contents, firmware and amplifier checks, M.I.B. installation, clean restart, rollback and log collection. |
| [RE Artifacts](RE_ARTIFACTS.md) | Where the reverse-engineering assets now live: `assets/soundamp` (SHARC/amp RE) and `assets/vc-fonts` (VC font extraction) — what each is and its provenance. |
| [Scene Backend Deploy](SCENE_BACKEND_DEPLOY.md) | Current SCENE packaging, fixed calibration versus live MMI controls, verification and rollback; dated October 9–10 hashes and measurements remain in the linked archive. |

## 💡 The one thing to remember

For a supervised bench install, set `CARPLAY_AUTO_REBOOT=0` when the operator will choose the restart time. The normal M.I.B. installer requests a clean IOC reboot on success. A staged Java archive takes effect on the next JVM start. [Deploy and Release](DEPLOY_AND_RELEASE.md)

Provenance lives in `docs/build-and-deploy/DEPLOY_AND_RELEASE.md`,  the `scripts/build_*.sh` set, and `install_MoreIncredibleBash/mod/custom.sh`.

Earlier investigations and review records are in [the archive](../archive/README.md).
