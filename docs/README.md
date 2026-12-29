# MHI2Q CarPlay documentation

Technical documentation for the current implementation. For compatibility, installation and everyday settings, start with the [project README](../README.md). Browse all topics in the [visual map](#visual-map).

## 🧭 Start here

| Area | Read this for |
| --- | --- |
| [Compatibility and common questions](build-and-deploy/COMPATIBILITY_FAQ.md) | Supported cars, older firmware, adapters and navigation apps |
| [Architecture](reference/ARCHITECTURE.md) | Processes, modules and ownership |
| [Audio](audio/README.md) | SCENE UpMix, discrete 5.1, codecs and amplifier routing |
| [Cluster and RGI](cluster-and-rgi/README.md) | Route guidance, maneuver graphics, HUD and telephony |
| [AltScreen and video](altscreen-and-video/README.md) | Cluster video, rendering, input and frame pacing |
| [Connect and USB](connect-and-usb/README.md) | Wired startup, reconnect and diagnostics |
| [Stock patches](stock-patches/README.md) | Exact binary changes, fingerprints and supported inputs |
| [Build and deploy](build-and-deploy/README.md) | Toolchain, packaging, installation and recovery |
| [CarPlay laboratory](carplay-lab/README.md) | Native iOS/QNX fixtures and validation procedures |
| [Wireless implementation](wireless-carplay/README.md) | Firmware compatibility, wireless sessions and test coverage |
| [Engineering constraints](LANDMINES.md) | Requirements to preserve when changing the implementation |

## Visual map

The branches show the main subjects in each documentation area. Browse the [topic index](#notes-by-topic) below for individual guides.

<!-- BEGIN generated:visual-map -->
```mermaid
---
config:
  theme: base
  mindmap:
    padding: 8
    maxNodeWidth: 150
  themeVariables:
    git0: "#354961"
    gitBranchLabel0: "#ffffff"
    cScale0: "#354961"
    cScaleLabel0: "#ffffff"
    cScale1: "#396276"
    cScaleLabel1: "#ffffff"
    cScale2: "#306c63"
    cScaleLabel2: "#ffffff"
    cScale3: "#465c86"
    cScaleLabel3: "#ffffff"
    cScale4: "#4c5e8a"
    cScaleLabel4: "#ffffff"
    cScale5: "#316b78"
    cScaleLabel5: "#ffffff"
    cScale6: "#326e70"
    cScaleLabel6: "#ffffff"
    cScale7: "#46677c"
    cScaleLabel7: "#ffffff"
    cScale8: "#835d45"
    cScaleLabel8: "#ffffff"
    cScale9: "#635983"
    cScaleLabel9: "#ffffff"
    cScale10: "#745e43"
    cScaleLabel10: "#ffffff"
    cScale11: "#765771"
    cScaleLabel11: "#ffffff"
---
mindmap
  root((MHI2Q CarPlay))
    Wireless CarPlay
      Pairing
      Wi-Fi audio
    Audio
      Spatial Audio
      SCENE UpMix
    Virtual Cockpit
      HUD
      Lane guidance
    AltScreen
      Cluster maps
      Video pacing
    USB
      Wired sessions
      Reconnect
    MMI controls
      Touch cursor
      Console keys
    Factory firmware
      AirPlay
      Audio driver
    CarPlay lab
      QNX emulator
      Media tests
    Build & install
      M.I.B. package
      Recovery
    Releases
      Release notes
    Research
      Virtual Cabin
      Dolby Atmos
    Source records
      Vehicle logs
      Audio captures
```
<!-- END generated:visual-map -->

<a id="notes-by-topic"></a>

## 📚 Current technical references

<!-- BEGIN generated:notes-by-topic -->
**🔧 Stock component patches** · [overview](stock-patches/README.md)

- Libraries: [devnp-mrvl_wlan-sdiorm.so](stock-patches/devnp-mrvl_wlan-sdiorm.so.md) · [libairplay.so](stock-patches/libairplay.so.md) · [deva-ctrl-qc.so](stock-patches/deva-ctrl-qc.so.md)
- Executables and configuration: [smartphone_integrator](stock-patches/smartphone_integrator.md) · [MCD](stock-patches/mcd.md) · [Configuration and project libraries](stock-patches/CONFIGURATION_AND_HOOKS.md)
- Evidence and decisions: [Wi-Fi throughput and latency with stock and modified SDIO](stock-patches/PERFORMANCE.md) · [Rejected Concepts and Intermediate Version Errors](stock-patches/REJECTED_CONCEPTS.md)

**🔊 Audio** · [overview](audio/README.md)

- Upmix runtime: [Stereo to 5.1 Upmix](audio/STEREO_TO_5_1_UPMIX.md) · [SCENE stereo-to-surround algorithm](audio/UPMIX_SCENE_ALGORITHM_2026-10-08.md) · [SCENE compute budget](audio/UPMIX_COMPUTE_BUDGET.md)
- Research references: [Upmix Datasets and Teachers](audio/UPMIX_DATASETS_AND_TEACHERS.md) · [Upmix Literature](audio/UPMIX_LITERATURE.md) · [UpMix vocal experiment checkpoint](audio/UPMIX_VOCAL_EXPERIMENT.md)
- Amplifier and DSP: [Virtual Cabin and Amp RE](audio/VIRTUAL_CABIN_AND_AMP_RE.md) · [Audi B&O J525 — ODIS-E ODX & V850 Firmware Mapping](audio/ODIS_AMP_MAPPING.md) · [J525 Wiring and Speakers](audio/J525_WIRING_AND_SPEAKERS.md) · [Speaker Reference](audio/SPEAKER_REFERENCE.md) · [How the J525 produces the front height channels](audio/FRONT_HEIGHT_RECONSTRUCTION.md) · [Height isolation experiment](audio/HEIGHT_LAB_COMPARISON.md) · [SHARC B Processors](audio/SHARC_B_PROCESSORS.md) · [SHARC DSP Blocks](audio/SHARC_DSP_BLOCKS.md) · [Internal Amp Path](audio/INTERNAL_AMP_PATH.md)
- Codecs and routing: [APAC Codec](audio/APAC_CODEC.md) · [Cinemo AAC Decoder](audio/CINEMO_AAC_DECODER.md) · [Dolby Atmos](audio/DOLBY_ATMOS.md) · [Discrete 5.1 and 5.1.2 Routing](audio/DISCRETE_5_1_ROUTING.md) · [Buffered Audio Path](audio/BUFFERED_AUDIO_PATH.md) · [Buffered Playback Lifecycle](audio/BUFFERED_PLAYBACK_LIFECYCLE.md) · [Call and Siri Routing](audio/CALL_AND_SIRI_ROUTING.md) · [QNX Audio Topology](audio/QNX_AUDIO_TOPOLOGY.md)

**📊 Cluster and RGI** · [overview](cluster-and-rgi/README.md)

- Contexts and layout: [Cluster Contexts](cluster-and-rgi/CLUSTER_CONTEXTS.md) · [KDK Geometry and Animation](cluster-and-rgi/KDK_GEOMETRY_AND_ANIMATION.md) · [VC Layout and Fonts](cluster-and-rgi/VC_LAYOUT_AND_FONTS.md) · [VC FPK State Machine](cluster-and-rgi/VC_FPK_STATE_MACHINE.md) · [PDC Small Stage](cluster-and-rgi/PDC_SMALL_STAGE.md) · [Navigation initializing screen](cluster-and-rgi/NAV_INITIALIZING_SCREEN.md) · [Stock Navigation Readiness](cluster-and-rgi/STOCK_NAV_READINESS.md)
- Route guidance: [RGI and BAP Bridge](cluster-and-rgi/RGI_AND_BAP_BRIDGE.md) · [iAP2 Route Guidance TLVs](cluster-and-rgi/IAP2_ROUTE_GUIDANCE_TLVS.md) · [Maneuver Mapping](cluster-and-rgi/MANEUVER_MAPPING.md) · [Lane Guidance](cluster-and-rgi/LANE_GUIDANCE.md) · [Distance Bargraph](cluster-and-rgi/DISTANCE_BARGRAPH.md) · [HUD Renderer](cluster-and-rgi/HUD_RENDERER.md) · [NavSD FctID Matrix](cluster-and-rgi/NAVSD_FCTID_MATRIX.md) · [Third-party Nav Apps](cluster-and-rgi/THIRD_PARTY_NAV_APPS.md) · [Apple Maps Destination Sharing to MMI Navigation](cluster-and-rgi/DESTINATION_SHARING.md) · [Android Auto Guidance](cluster-and-rgi/ANDROID_AUTO_GUIDANCE.md)
- Phone and telephony: [CarPlay Telephony](cluster-and-rgi/CARPLAY_TELEPHONY.md) · [iAP2 Communications](cluster-and-rgi/IAP2_COMMUNICATIONS.md) · [VC Telephone Tab](cluster-and-rgi/VC_TELEPHONE_TAB.md) · [Smartphone Tab and Kombi DSI](cluster-and-rgi/SMARTPHONE_TAB_AND_KOMBI_DSI.md)
- Open research: [CarPlay speed-limit investigation](cluster-and-rgi/CARPLAY_SPEED_LIMIT.md) · [iAP2 StartRoadObjectDetection and Type research](cluster-and-rgi/IAP2_ROAD_OBJECT_DETECTION.md)

**🖥️ AltScreen and Video** · [overview](altscreen-and-video/README.md)

- Cluster video: [AltScreen Cluster Video](altscreen-and-video/ALTSCREEN_CLUSTER_VIDEO.md) · [Video Pipeline](altscreen-and-video/VIDEO_PIPELINE.md) · [Cluster Loader](altscreen-and-video/CLUSTER_LOADER.md) · [Cluster Video Encoder](altscreen-and-video/CLUSTER_VIDEO_ENCODER.md) · [Reconnect and Lifecycle](altscreen-and-video/RECONNECT_AND_LIFECYCLE.md)
- Pacing and input: [AltScreen Frame Rate](altscreen-and-video/ALTSCREEN_FRAME_RATE.md) · [AltScreen Pacing Validation](altscreen-and-video/ALTSCREEN_PACING_VALIDATION.md) · [AltScreen Input Commands](altscreen-and-video/ALTSCREEN_INPUT_COMMANDS.md) · [Wired AltScreen 30 fps investigation](altscreen-and-video/WIRED_30FPS_INVESTIGATION.md) · [Maps frame-rate vehicle profile mechanism](altscreen-and-video/MAPS_FRAME_RATE_PROFILE_MECHANISM.md) · [Maps 30 FPS profile in the HU hook](altscreen-and-video/MAPS_30FPS_PROFILE.md) · [CarPlay PPID profiles and capability settings](altscreen-and-video/PPID_PROFILE_COMPARISON.md) · [Stock decoder queue patch](altscreen-and-video/DECODER_QUEUE_PATCH.md) · [Wired AltScreen performance](altscreen-and-video/WIRED_PERFORMANCE_2026-10-21.md)
- Features: [Cover Art Pipeline](altscreen-and-video/COVER_ART_PIPELINE.md) · [Enhanced Siri Contract](altscreen-and-video/ENHANCED_SIRI_CONTRACT.md) · [CarPlay Video Playback](altscreen-and-video/CARPLAY_VIDEO_PLAYBACK.md) · [CarPlay Feature Survey](altscreen-and-video/CARPLAY_FEATURE_SURVEY.md) · [Partial 360 Camera Preflight](altscreen-and-video/PARTIAL_360_CAMERA_PREFLIGHT.md)

**🔌 Connect and USB** · [overview](connect-and-usb/README.md)

- USB session: [USB and NCM Connect](connect-and-usb/USB_AND_NCM_CONNECT.md) · [Session Lifecycle](connect-and-usb/SESSION_LIFECYCLE.md) · [HMI Startup and Identity](connect-and-usb/HMI_STARTUP_AND_IDENTITY.md)
- Replug recovery: [USB Replug Recovery](connect-and-usb/USB_REPLUG_RECOVERY.md) · [SI Stack and Replug Race](connect-and-usb/SI_STACK_AND_REPLUG_RACE.md)
- Network and phone data: [PF Firewall](connect-and-usb/PF_FIREWALL.md) · [Vehicle Data To Phone](connect-and-usb/VEHICLE_DATA_TO_PHONE.md) · [Now Playing Cold Start](connect-and-usb/NOW_PLAYING_COLD_START.md)

**📶 Wireless CarPlay** · [overview](wireless-carplay/README.md)

- Receiver and ownership: [Wireless CarPlay with MU1316 stock AirPlay 210.81](wireless-carplay/STOCK210_ARCHITECTURE.md) · [Stock210 receiver lifecycle](wireless-carplay/STOCK210_RECEIVER_LIFECYCLE.md) · [Stock210 first physical wireless test](wireless-carplay/STOCK210_HU_TEST.md) · [Wireless receiver startup on MU1316](wireless-carplay/RECEIVER_START.md) · [dio receiver bridge](wireless-carplay/RECEIVER_BRIDGE.md) · [Smartphone Integrator ownership for wireless startup](wireless-carplay/DIO_OWNERSHIP.md) · [SI wireless design references](wireless-carplay/SI_WIRELESS_EXTENSION_PLAN.md) · [Smartphone Integrator on MH2p and MHI2Q](wireless-carplay/SI_MH2P_COMPARATIVE_RE.md) · [SI stage 1 head-unit test](wireless-carplay/SI_STAGE1_HU_TEST.md) · [SI-owned wireless implementation](wireless-carplay/SI_STAGE2_OFFLINE.md)
- Bluetooth graft: [MHI2Q RFCOMM graft](wireless-carplay/BTSTACK_GRAFT.md) · [Offline insertion survey for the MHI2Q btstack](wireless-carplay/GRAFT_INSERTION_PLAN.md) · [MU1316 btstack launcher path](wireless-carplay/GRAFT_LAUNCHER_LIFECYCLE.md) · [RFCOMM server channel for iAP2](wireless-carplay/RFCOMM_CHANNEL_LAYOUT.md) · [RFCOMM connection, transmit, and credit ABI](wireless-carplay/RFCOMM_DUPLEX.md) · [CarPlay Bluetooth discovery](wireless-carplay/BLUETOOTH_DISCOVERY.md)
- iAP2 and MFi bootstrap: [Wireless iAP2 bootstrap daemon](wireless-carplay/IAP2_DAEMON.md) · [Imported MFi identity for hub-less units](wireless-carplay/FILE_MFI.md) · [Vendored iAP2 and JSON crates](wireless-carplay/IAP2_VENDOR_PROVENANCE.md) · [Software MFi for offline tests](wireless-carplay/TEST_SOFTWARE_MFI.md) · [P5092 bootstrap reference versus the MU1316/P5087 wireless mod](wireless-carplay/BOOTSTRAP_COMPARISON.md)
- Pairing and media: [Stock 210.81 HTTP boundary for hook/wireless](wireless-carplay/STOCK210_HTTP_PAIRING_ABI.md) · [Stock 210.81 paired media adapters](wireless-carplay/STOCK210_MEDIA_CRYPTO_ABI.md) · [AirPlay 280.33.8 pairing](wireless-carplay/AIRPLAY280_PAIRING_RECIPE.md) · [Wireless AltScreen, iAP2 and ASI ownership](wireless-carplay/WIRELESS_PRODUCTION_CHANNELS.md)
- iOS, radio and hardware: [iOS 26/27 selection of stock AirPlay 210 MFi-SAP](wireless-carplay/IOS_AUTH_SELECTION.md) · [iOS wireless CarPlay gates](wireless-carplay/IOS_WIRELESS_SESSION_GATES.md) · [Wireless CarPlay and Wi-Fi](wireless-carplay/WIFI_AND_DISCOVERY.md) · [Wireless CarPlay on the Head Unit](wireless-carplay/HARDWARE_AND_DONORS.md) · [Wireless CarPlay PF profiles, offline](wireless-carplay/FIREWALL.md)
- Evidence: [Stock210 validation profiles and evidence](wireless-carplay/STOCK210_VALIDATION.md) · [WCP0627 developer source review](wireless-carplay/WCP0627_SOURCE_REVIEW.md) · [Wireless CarPlay investigation history](wireless-carplay/history/README.md) · [Wireless documentation migration](wireless-carplay/history/MIGRATION.md)

**🧪 CarPlay Laboratory** · [overview](carplay-lab/README.md)

- vphone sender: [vphone CarPlay laboratory](carplay-lab/VPHONE_LAB.md) · [vphone and QNX timing measurements](carplay-lab/VPHONE_TIMING.md) · [Native wireless CarPlay with the QNX Rust daemon](carplay-lab/NATIVE_WIRELESS_QNX.md) · [Native CarPlay screen test](carplay-lab/NATIVE_SCREEN_TEST.md) · [Concurrent media transport stress](carplay-lab/MEDIA_STRESS_TEST.md) · [Wireless media and native HMI validation](carplay-lab/WIRELESS_MEDIA_VALIDATION.md) · [Wireless implementation and acceptance ledger](carplay-lab/WIRELESS_COMPLETION_PLAN.md)
- Laboratory references: [Historical Inferno / iOS 14 laboratory](carplay-lab/IOS_VM_LAB.md) · [Historical iOS / stock210 interoperability review](carplay-lab/IOS210_CODE_REVIEW.md)

**📦 Build and Deploy** · [overview](build-and-deploy/README.md)

- Before installing: [Compatibility and Common Questions](build-and-deploy/COMPATIBILITY_FAQ.md)
- Build and release: [Repository workflow](build-and-deploy/REPOSITORY_WORKFLOW.md) · [Build System](build-and-deploy/BUILD_SYSTEM.md) · [Deploy and Release](build-and-deploy/DEPLOY_AND_RELEASE.md) · [Scene Backend Deploy](build-and-deploy/SCENE_BACKEND_DEPLOY.md)
- Research artifacts: [RE Artifacts](build-and-deploy/RE_ARTIFACTS.md)

**📚 Reference**

- MMI touchpad and console buttons: [MMI touch cursor for CarPlay](reference/MMI_TOUCH_CURSOR.md)
- System: [Architecture](reference/ARCHITECTURE.md) · [Hook to Java Bus](reference/HOOK_TO_JAVA_BUS.md) · [Record Replay Tooling](reference/RECORD_REPLAY_TOOLING.md)
- Formats and ports: [iOS CarPlay Spatial Wireformat](reference/IOS_CARPLAY_SPATIAL_WIREFORMAT.md) · [MHI2 MU1439 Port](reference/MHI2_MU1439_PORT.md) · [AirPlay / CarPlay status codes](reference/CARPLAY_STATUS_CODES.md)

**🏷️ Release notes**

- Development: [Development release notes](releases/NEXT_RELEASE.md)
- Published builds: [MHI2Q-2026-11-11](releases/RELEASE_MHI2Q-2026-11-11.md) · [MHI2Q-2026-11-04](releases/RELEASE_MHI2Q-2026-11-04.md) · [November 4 changelog audit against the implementation](releases/CHANGELOG_CODE_AUDIT_2026-11-04.md)

**🔬 Research papers**

- Amplifier and codec research: [Virtual Cabin — reverse-engineering the Audi B&O J525 amp and feeding it CarPlay 5.1](research/VIRTUAL_CABIN.md) · [Dolby Atmos — a teardown, and what we took from it](research/DOLBY_ATMOS_TEARDOWN.md)
- Earlier UpMix designs: [UPMIX — the whole stereo→5.1 pipeline, end to end](research/UPMIX.md) · [HSSR — the stereo→5.1 upmix model, end to end](research/HSSR_UPMIX_MODEL.md)

**📂 Source records**

- Hardware and recovery: [MIBRoot — CarPlay media routing on internal-amplifier cars](sources/INTERNAL_AMP_MIBROOT_ROUTING.md) · [Complete runbook for fixing the CarPlay hang after a USB replug](sources/USB_REPLUG_RECOVERY_RUNBOOK.md)
- Audio captures: [APAC 5.1 live corpus](sources/captures/APAC_5_1_LIVE_20260831.md) · [APAC format76 10-channel corpus](sources/captures/APAC_FORMAT76_10CH_20260930.md)
- UpMix test protocols: [Frozen release acceptance protocol v2](sources/UPMIX_RELEASE_ACCEPTANCE_V2.md) · [Audi Virtual Cabin release execution](sources/UPMIX_RELEASE_EXECUTION.md) · [Continuous execution toward a vehicle candidate](sources/UPMIX_TO_VEHICLE_EXECUTION.md)

[Known pitfalls](LANDMINES.md) · [Historical guides and snapshots](archive/README.md)
<!-- END generated:notes-by-topic -->

## 🗃️ Historical material

[The archive](archive/README.md) contains retired implementations, closed investigations, earlier deployment records and research journals. Current guides describe the resulting behavior; the archive retains how it was established. Firmware tables, captures and model inputs remain under `sources/`, linked from the technical reference that uses them. External RE assets are described in [RE Artifacts](build-and-deploy/RE_ARTIFACTS.md).

## 🛠️ Maintain the documentation

Describe current behavior, configuration, code contracts and reproducible checks. Keep a resolved bug's lasting constraint where it matters; put its chronology, old hashes and superseded commands in the archive. Reserve open issues for limitations that still apply to the current implementation.

After adding or moving a topic, update `scripts/gen_docs_map.py` and run:

```sh
python3 scripts/gen_docs_map.py
python3 scripts/gen_docs_map.py --check
python3 scripts/check_docs.py
```

The checker covers local targets and anchors, including the archive. Public export uses tracked files, so review and add new documentation before exporting.
