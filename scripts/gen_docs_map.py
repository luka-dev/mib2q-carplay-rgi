"""Regenerate the README mindmaps and linked documentation index.

Run from anywhere: python3 scripts/gen_docs_map.py
Fails if a note in a mapped folder is not placed in MAP, so a new note must be filed here first.
"""
import argparse, os, re
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--check", action="store_true", help="fail if generated blocks are stale; do not write")
args = parser.parse_args()

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(os.path.join(REPO, "docs"))

# domain folder -> (title, emoji, [(group, [files])])
MAP = [
 ("stock-patches", "Stock component patches", "🔧", [
   ("Libraries", ["devnp-mrvl_wlan-sdiorm.so", "libairplay.so", "deva-ctrl-qc.so"]),
   ("Executables and configuration", ["smartphone_integrator", "mcd", "CONFIGURATION_AND_HOOKS"]),
   ("Evidence and decisions", ["PERFORMANCE", "REJECTED_CONCEPTS"]),
 ]),
 ("audio", "Audio", "🔊", [
   ("Upmix runtime", ["STEREO_TO_5_1_UPMIX", "UPMIX_SCENE_ALGORITHM_2026-10-08", "UPMIX_COMPUTE_BUDGET"]),
   ("Research references", ["UPMIX_DATASETS_AND_TEACHERS", "UPMIX_LITERATURE", "UPMIX_VOCAL_EXPERIMENT"]),
   ("Listening and release", []),
   ("Amplifier and DSP", ["VIRTUAL_CABIN_AND_AMP_RE", "ODIS_AMP_MAPPING", "J525_WIRING_AND_SPEAKERS", "SPEAKER_REFERENCE", "FRONT_HEIGHT_RECONSTRUCTION", "HEIGHT_LAB_COMPARISON", "SHARC_B_PROCESSORS", "SHARC_DSP_BLOCKS", "INTERNAL_AMP_PATH"]),
   ("Codecs and routing", ["APAC_CODEC", "CINEMO_AAC_DECODER", "DOLBY_ATMOS", "DISCRETE_5_1_ROUTING", "BUFFERED_AUDIO_PATH", "BUFFERED_PLAYBACK_LIFECYCLE", "CALL_AND_SIRI_ROUTING", "QNX_AUDIO_TOPOLOGY"]),
 ]),
 ("cluster-and-rgi", "Cluster and RGI", "📊", [
   ("Contexts and layout", ["CLUSTER_CONTEXTS", "KDK_GEOMETRY_AND_ANIMATION", "VC_LAYOUT_AND_FONTS", "VC_FPK_STATE_MACHINE", "PDC_SMALL_STAGE", "NAV_INITIALIZING_SCREEN", "STOCK_NAV_READINESS"]),
   ("Route guidance", ["RGI_AND_BAP_BRIDGE", "IAP2_ROUTE_GUIDANCE_TLVS", "MANEUVER_MAPPING", "LANE_GUIDANCE", "DISTANCE_BARGRAPH", "HUD_RENDERER", "NAVSD_FCTID_MATRIX", "THIRD_PARTY_NAV_APPS", "DESTINATION_SHARING"]),
   ("Phone and telephony", ["CARPLAY_TELEPHONY", "IAP2_COMMUNICATIONS", "VC_TELEPHONE_TAB", "SMARTPHONE_TAB_AND_KOMBI_DSI"]),
   ("Open research", ["CARPLAY_SPEED_LIMIT", "IAP2_ROAD_OBJECT_DETECTION"]),
 ]),
 ("altscreen-and-video", "AltScreen and Video", "🖥️", [
   ("Cluster video", ["ALTSCREEN_CLUSTER_VIDEO", "VIDEO_PIPELINE", "CLUSTER_LOADER", "CLUSTER_VIDEO_ENCODER", "RECONNECT_AND_LIFECYCLE"]),
   ("Pacing and input", ["ALTSCREEN_FRAME_RATE", "ALTSCREEN_PACING_VALIDATION", "ALTSCREEN_INPUT_COMMANDS", "WIRED_30FPS_INVESTIGATION", "MAPS_FRAME_RATE_PROFILE_MECHANISM", "MAPS_30FPS_PROFILE", "PPID_PROFILE_COMPARISON", "DECODER_QUEUE_PATCH", "WIRED_PERFORMANCE_2026-10-21"]),
   ("Features", ["COVER_ART_PIPELINE", "ENHANCED_SIRI_CONTRACT", "CARPLAY_VIDEO_PLAYBACK", "CARPLAY_FEATURE_SURVEY", "PARTIAL_360_CAMERA_PREFLIGHT"]),
   ("History", []),
 ]),
 ("connect-and-usb", "Connect and USB", "🔌", [
   ("USB session", ["USB_AND_NCM_CONNECT", "SESSION_LIFECYCLE", "HMI_STARTUP_AND_IDENTITY"]),
   ("Replug recovery", ["USB_REPLUG_RECOVERY", "SI_STACK_AND_REPLUG_RACE"]),
   ("Network and phone data", ["PF_FIREWALL", "VEHICLE_DATA_TO_PHONE", "NOW_PLAYING_COLD_START"]),
 ]),
 ("wireless-carplay", "Wireless CarPlay", "📶", [
   ("Receiver and ownership", ["STOCK210_ARCHITECTURE", "STOCK210_RECEIVER_LIFECYCLE", "STOCK210_HU_TEST", "RECEIVER_START", "RECEIVER_BRIDGE", "DIO_OWNERSHIP", "SI_WIRELESS_EXTENSION_PLAN", "SI_MH2P_COMPARATIVE_RE", "SI_STAGE1_HU_TEST", "SI_STAGE2_OFFLINE"]),
   ("Bluetooth graft", ["BTSTACK_GRAFT", "GRAFT_INSERTION_PLAN", "GRAFT_LAUNCHER_LIFECYCLE", "RFCOMM_CHANNEL_LAYOUT", "RFCOMM_DUPLEX", "BLUETOOTH_DISCOVERY"]),
   ("iAP2 and MFi bootstrap", ["IAP2_DAEMON", "FILE_MFI", "IAP2_VENDOR_PROVENANCE", "TEST_SOFTWARE_MFI", "BOOTSTRAP_COMPARISON"]),
   ("Pairing and media", ["STOCK210_HTTP_PAIRING_ABI", "STOCK210_MEDIA_CRYPTO_ABI", "AIRPLAY280_PAIRING_RECIPE", "WIRELESS_PRODUCTION_CHANNELS"]),
   ("iOS, radio and hardware", ["IOS_AUTH_SELECTION", "IOS_WIRELESS_SESSION_GATES", "WIFI_AND_DISCOVERY", "HARDWARE_AND_DONORS", "FIREWALL"]),
   ("Evidence", ["STOCK210_VALIDATION", "WCP0627_SOURCE_REVIEW", "history/README", "history/MIGRATION"]),
 ]),
 ("carplay-lab", "CarPlay Laboratory", "🧪", [
   ("vphone sender", ["VPHONE_LAB", "VPHONE_TIMING", "NATIVE_WIRELESS_QNX", "NATIVE_SCREEN_TEST", "MEDIA_STRESS_TEST", "WIRELESS_MEDIA_VALIDATION", "WIRELESS_COMPLETION_PLAN"]),
   ("Laboratory references", ["IOS_VM_LAB", "IOS210_CODE_REVIEW"]),
 ]),
 ("build-and-deploy", "Build and Deploy", "📦", [
   ("Build and release", ["REPOSITORY_WORKFLOW", "BUILD_SYSTEM", "DEPLOY_AND_RELEASE", "SCENE_BACKEND_DEPLOY",
                           ]),
   ("Research artifacts", ["RE_ARTIFACTS"]),
 ]),
 ("reference", "Reference", "📚", [
   ("MMI touchpad and console buttons", ["MMI_TOUCH_CURSOR"]),
   ("System", ["ARCHITECTURE", "HOOK_TO_JAVA_BUS", "RECORD_REPLAY_TOOLING"]),
   ("Formats and ports", ["IOS_CARPLAY_SPATIAL_WIREFORMAT", "MHI2_MU1439_PORT", "CARPLAY_STATUS_CODES"]),
   ("History", []),
 ]),
 ("releases", "Release notes", "🏷️", [
   ("Development", ["NEXT_RELEASE"]),
   ("Published builds", ["RELEASE_MHI2Q-2026-11-11", "RELEASE_MHI2Q-2026-11-04", "CHANGELOG_CODE_AUDIT_2026-11-04"]),
 ]),
 ("research", "Research papers", "🔬", [
   ("Amplifier and codec research", ["VIRTUAL_CABIN", "DOLBY_ATMOS_TEARDOWN"]),
   ("Earlier UpMix designs", ["UPMIX", "HSSR_UPMIX_MODEL"]),
 ]),
 ("sources", "Source records", "📂", [
   ("Hardware and recovery", ["INTERNAL_AMP_MIBROOT_ROUTING", "USB_REPLUG_RECOVERY_RUNBOOK"]),
   ("Audio captures", ["captures/APAC_5_1_LIVE_20260831", "captures/APAC_FORMAT76_10CH_20260930"]),
   ("UpMix test protocols", ["UPMIX_RELEASE_ACCEPTANCE_V2", "UPMIX_RELEASE_EXECUTION", "UPMIX_TO_VEHICLE_EXECUTION"]),
 ]),
]

MAP = [(folder, name, emoji, [(g, files) for g, files in groups if files])
       for folder, name, emoji, groups in MAP]

def title(path):
    with open(path) as f:
        return f.readline().lstrip("# ").strip()

def label(path):
    """Short mindmap label: H1 title without dates, parentheses or a subtitle after a colon."""
    if path == "releases/NEXT_RELEASE.md":
        return "Development release notes"
    if Path(path).name.startswith("RELEASE_MHI2Q-"):
        return Path(path).stem.removeprefix("RELEASE_")
    t = title(path)
    t = re.sub(r"\s*\([^)]*\)", "", t)
    t = t.split(":")[0]
    t = re.sub(r"(?:\s+[—–-])?\s*\b\d{4}-\d{2}-\d{2}\b", "", t)
    return t.replace('"', "'").strip()

# completeness check: every note in a mapped folder must be placed exactly once
placed = []
for folder, _, _, groups in MAP:
    for _, files in groups:
        placed += [f"{folder}/{f}.md" for f in files]
missing_file = [p for p in placed if not os.path.isfile(p)]
assert not missing_file, missing_file
assert len(placed) == len(set(placed)), "duplicate placement"
# Archived notes and wireless history are reached through their collection indexes.
expected = {
    path.as_posix() for path in Path(".").rglob("*.md")
    if path.name not in {"README.md", "LANDMINES.md"} and not path.name.startswith("._")
    and not {"archive", "history", ".obsidian"}.intersection(path.parts)
}
unplaced = expected - set(placed)
assert not unplaced, sorted(unplaced)

# notes by topic: the mindmap's order as links, each domain led by its overview
topics = []
for folder, name, emoji, groups in MAP:
    head = f"**{emoji} {name}**"
    if os.path.isfile(f"{folder}/README.md"):
        head += f" · [overview]({folder}/README.md)"
    topics += [head, ""]
    for g, files in groups:
        links = " · ".join(f"[{label(f'{folder}/{f}.md')}]({folder}/{f}.md)" for f in files)
        topics.append(f"- {g}: {links}")
    topics.append("")
topics.append("[Known pitfalls](LANDMINES.md) · [Historical guides and snapshots](archive/README.md)")

def splice(text, name, body):
    """Replace a generated block in memory, so --check never mutates files."""
    begin, end = f"<!-- BEGIN generated:{name} -->", f"<!-- END generated:{name} -->"
    i, j = text.index(begin) + len(begin), text.index(end)
    return text[:i] + "\n" + body + "\n" + text[j:]

# Keep the overview legible at README width. The topic index lists every note.
BRANCHES = {
    "wireless-carplay": ("Wireless CarPlay", "Pairing", "Wi-Fi audio"),
    "audio": ("Audio", "Spatial Audio", "SCENE UpMix"),
    "cluster-and-rgi": ("Virtual Cockpit", "HUD", "Lane guidance"),
    "altscreen-and-video": ("AltScreen", "Cluster maps", "Video pacing"),
    "connect-and-usb": ("USB", "Wired sessions", "Reconnect"),
    "reference": ("MMI controls", "Touch cursor", "Console keys"),
    "stock-patches": ("Factory firmware", "AirPlay", "Audio driver"),
    "carplay-lab": ("CarPlay lab", "QNX emulator", "Media tests"),
    "build-and-deploy": ("Build & install", "M.I.B. package", "Recovery"),
    "releases": ("Releases", "Release notes"),
    "research": ("Research", "Virtual Cabin", "Dolby Atmos"),
    "sources": ("Source records", "Vehicle logs", "Audio captures"),
}
assert BRANCHES.keys() == {folder for folder, *_ in MAP}, "update the visual map for changed domains"

palette = ["#354961", "#396276", "#306c63", "#465c86", "#4c5e8a", "#316b78",
           "#326e70", "#46677c", "#835d45", "#635983", "#745e43", "#765771"]
diagram = ["```mermaid", "---", "config:", "  theme: base", "  mindmap:",
           "    padding: 8", "    maxNodeWidth: 150", "  themeVariables:", '    git0: "#354961"',
           '    gitBranchLabel0: "#ffffff"']
for i, color in enumerate(palette):
    diagram.extend([f'    cScale{i}: "{color}"', f'    cScaleLabel{i}: "#ffffff"'])
diagram.extend(["---", "mindmap", "  root((MHI2Q CarPlay))"])
for name, *examples in BRANCHES.values():
    diagram.append(f"    {name}")
    diagram.extend(f"      {example}" for example in examples)
diagram.append("```")

outputs = {}
for path in [Path("../README.md"), Path("README.md")]:
    content = splice(path.read_text(), "visual-map", "\n".join(diagram))
    if path == Path("README.md"):
        content = splice(content, "notes-by-topic", "\n".join(topics))
    outputs[path] = content
for path, content in outputs.items():
    if path.exists() and path.read_text() == content:
        continue
    if args.check:
        raise SystemExit(f"{path.resolve().relative_to(REPO)} is stale; run python3 scripts/gen_docs_map.py")
    path.write_text(content)

print(len(placed), "notes placed in", len(MAP), "domains")
