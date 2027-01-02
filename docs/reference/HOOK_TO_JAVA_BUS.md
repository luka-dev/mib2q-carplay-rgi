# Hook to Java Bus

*How the C hook, the Java HMI and the two renderers talk: a full-duplex TCP bus on 127.0.0.1:19810 plus three loopback renderer channels. PPS is gone.*

---

## 📋 What this is

The C hook (inside dio_manager) and the Java patch (inside j9/lsd) exchange route-guidance state, cluster commands and cover-art over **TCP loopback**, not PPS. The two renderer processes use their own TCP channels for pixels and control. This note is the wire map; for the semantics it carries see [RGI and BAP Bridge](../cluster-and-rgi/RGI_AND_BAP_BRIDGE.md) (route guidance / BAP) and [AltScreen Cluster Video](../altscreen-and-video/ALTSCREEN_CLUSTER_VIDEO.md) (video). For the traps around TCP framing see [Landmines](../LANDMINES.md).

Provenance: `hook/framework/bus_protocol.h`, `hook/framework/bus.c`, `java_patch/com/luka/carplay/bus/CarplayBus.java`, `hook/routeguidance/rgd_hook.c`, `altscreen_render/protocol.h`, `maneuver_render/protocol.h`, `MEMORY.md` §"Hook→Java bus". Truth tags: **[code]** read in the current tree, **[car]** confirmed live, **[open]** unverified.

---

## 🌐 Topology

*Loopback TCP fabric: Java is the long-lived server on the control bus and on both renderer side-channels; altscreen_render is the server only for the video data the hook pushes to it.*

```mermaid
flowchart LR
  accTitle: Loopback TCP topology between hook, Java and renderers
  accDescr: The hook connects to Java on 19810 and to altscreen_render on 19831; altscreen_render connects to Java on 19832 and maneuver_render connects to Java on 19800.
  hook["C hook (in dio_manager)"]
  java["Java HMI (j9/lsd)"]
  man["maneuver_render"]
  alt["altscreen_render"]
  hook -->|"19810 bus, full-duplex"| java
  hook -->|"19831 H.264 AUs"| alt
  alt -.->|"19831 opt-in status"| hook
  alt -->|"19832 ctl, 4-byte packets"| java
  man -->|"19800 cmds, 48-byte packets"| java
  classDef primary fill:#dbeafe,stroke:#2563eb,stroke-width:2px,color:#1e3a5f
  classDef success fill:#dcfce7,stroke:#16a34a,stroke-width:2px,color:#14532d
  classDef neutral fill:#f3f4f6,stroke:#6b7280,stroke-width:2px,color:#1f2937
  class hook primary
  class java success
  class man,alt neutral
```

Arrows point from the connecting client to the listening server; traffic on every channel flows both ways unless noted.

| Channel | Port | Client → server | Payload | Evidence |
|---|---|---|---|---|
| Control bus | `127.0.0.1:19810` | hook → Java | RGI state, cover-art, cluster commands (full-duplex) | `bus_protocol.h:7,59`; `CarplayBus.java:34` **[code]** |
| AltScreen data/status | `127.0.0.1:19831` | hook → renderer AUs; renderer → hook negotiated status | Annex-B H.264 with v2 metadata or legacy length framing; HELLO capability 3 + explicit ACK opts into STATUS readiness | [alt_video_wire.h](../../common/alt_video_wire.h); [Video Pipeline](../altscreen-and-video/VIDEO_PIPELINE.md#negotiation-and-presentation-readiness) **[code]** |
| AltScreen ctl | `127.0.0.1:19832` | altscreen_render → Java | Fixed 4-byte packets: `VIDEO_ON`/`VIDEO_OFF` up, `VIEW_AREA` down | `altscreen_render/protocol.h:30-43`; `AltscreenControlServer.java:32` **[code]** |
| Maneuver renderer | `127.0.0.1:19800` | maneuver_render → Java | Fixed 48-byte command packets; renderer heartbeat up | `maneuver_render/protocol.h:4,15`; `RendererServer.java:2,44` **[code]** |

Correction to the earlier version of this note: the hook does **not** talk to `maneuver_render`, and it is not an endpoint of 19832 — the renderers are clients of Java on 19800 and 19832. Renderers are persistent services started by the supervisor (`deploy/smartphone_integrator/carplay_monitor.sh:85-95`); Java only listens, it never spawns or kills them (see [Landmines](../LANDMINES.md)).

---

## ⚙️ Wire format and sticky state

Every control-bus message is one frame with a 16-byte big-endian header (`hook/framework/bus_protocol.h:9-19,59-62`) **[code]**:

*Control-bus frame header, 16 bytes, followed by 0..128 KB of payload.*

```mermaid
packet-beta
  0-31: "magic 'CPHB' (0x43504842)"
  32-63: "seq (u32, per side)"
  64-79: "type (u16)"
  80-87: "flags (u8)"
  88-95: "rsvd (u8, 0)"
  96-127: "len (u32 payload bytes)"
```

Payload defaults to text `key:type:value\n` lines; `BUS_FLAG_BINARY` (0x02) marks a packed struct. Event types (hook → Java) sit in `0x0000–0x00FF` — e.g. `EVT_COVERART 0x0010`, `EVT_RGD_UPDATE 0x0020`; commands (Java → hook) in `0x0100–0x01FF` — `CMD_SYNC_REQ 0x0100`, `CMD_PING 0x0101`, the altScreen set from `0x0110` (`bus_protocol.h:71-110`) **[code]**.

**Sticky replay is the reconnect mechanism.** A frame sent with `BUS_FLAG_STICKY` (0x01) is cached by the hook, one slot per type (`hook/framework/bus.c:374`). On connect the hook sends HELLO + the sticky snapshot; Java can also send `CMD_SYNC_REQ` after registering its listeners, and the hook replays every cached frame between `EVT_SYNC_BEGIN`/`EVT_SYNC_END` with `BUS_FLAG_REPLAY` set (`bus.c:12-14,406-441,574-582`) **[code]**. The protocol header still says "server caches"; in the current topology the caching side is the hook, which is the TCP client (`bus.c:6-10`).

**Keep `write_bus_snapshot_from_cache`.** It builds one `EVT_RGD_UPDATE` carrying route state, the maneuver list and slot data, sent sticky, so Java sees a coherent full state atomically rather than a delta history (`hook/routeguidance/rgd_hook.c:146,464-483,1179`) **[code]**. The old PPS delta-drop problem doesn't exist on TCP; the snapshot exists for coherence and reconnect, not packet loss.

**Cluster commands ride the same bus.** `CMD_ALT_ZOOM` is live at `0x0110` (`bus_protocol.h:92`, `CarplayBus.java:54`, handler `zoom_on_cmd` in `hook/altscreen/altscreen_hook.c`); `CMD_ALT_ZONE 0x0111`, `CMD_ALT_ZONE_ACK 0x0112`, `CMD_ALT_APPEARANCE 0x0114`, `CMD_ALT_UICTX 0x0115`, `CMD_ALT_RGI 0x0116` follow. `CMD_ALT_HID` / `CMD_KNOB` do not exist (the old stale `CMD_KNOB` comment in `bus.c` is gone too) — the cluster has no HID path; all cluster commands are BAP/semantic. The July 2026 plan had put `CMD_ALT_HID` at 0x0110; that slot is now `CMD_ALT_ZOOM`. `EVT_DEVICE_STATE 0x0030` is reserved and unused. **[code]**

The hook paces bounded zoom intent and replaces only pending idempotent cluster
states. A replaced view-area request receives a cancellation status; successful
ACKs still come from SDK completion. The bus payloads and BAP status reply are
unchanged. Selected zoom keeps an immutable input timestamp; final validation
follows retained-session acquisition. CF construction errors do not replace a
valid queued state. See [Input commands](../altscreen-and-video/ALTSCREEN_INPUT_COMMANDS.md).

**Telephony rides it too.** `EVT_TEL_LISTS 0x0040` is a sticky text frame with CarPlay recents (`r.n`, `r.<i>.a|b|type|ts|occ`) and favorites (`f.n`, `f.<i>.a|b`) from iAP2 ListUpdate; `EVT_TEL_COMM 0x0041` is a sticky text frame with `signal`, `registration`, `airplane` and `carrier` read from the stock CommunicationsUpdate, plus `battery` (0–100) and `charging` (0/1/2) from PowerUpdate 0xAE01 (−1 = not reported); `CMD_TEL 0x0117` is `[u8 action][u8 on]`: `1` = mic mute (iAP2 0x4160), `2` = hold (0x415F), `3` = accept (AcceptCall 0x415B), `4` = end (EndCall 0x415C), `5` = swap (SwapCalls 0x415D) (`hook/telephony/tel_hook.c`, `GatedPhoneService`). See [CarPlay Telephony](../cluster-and-rgi/CARPLAY_TELEPHONY.md). **[code]**

**Vehicle data goes the other way.** `CMD_VEHICLE 0x0118` (Java → hook, binary, little-endian, 14 bytes) is `[u8 version 1][u8 valid bits: speed, gear, range, temperature, warning][u16 speed cm/s][u8 gear 0 unknown / 1 D / 2 R / 3 N / 4 P][u16 range km][i16 outside temperature 0.1 °C][u8 range warning][u32 Java ms]`, sent every 200 ms by `VehicleDataModule`; `hook/vehicle` turns it into `$PASCD` and VehicleStatusUpdate. Conversely, `EVT_VEHICLE_STATUS_SUB 0x0046` (hook → Java, sticky binary `[u8 want_mask]`) reports when the phone's `StartVehicleStatusUpdates` (`0xA100`) subscribes to `RangeWarning` (`VEH_WANT_WARNING = 0x04`) so `CarPlayFuelSearch` can suppress the native low-fuel popup while CarPlay guides. See [Vehicle Data To Phone](../connect-and-usb/VEHICLE_DATA_TO_PHONE.md). **[code]**

**AppLinks and live audio format ride the same bus.** `EVT_APPLINKS_CATALOG 0x0047` (sticky text) delivers the connected iPhone's CarPlay app list (`state`, `count`, `p.<name>`, `a.<i>=cat|hash|bundle|path|name`) discovered via iAP2 `0xAD00..0xAD02`; `EVT_APPLINKS_ICON 0x0048` delivers cached app icon paths (`bundle`, `hash`, `path`) fetched via `0xAD03..0xAD04` + FileTransfer `setup_type=8`; Java requests a catalog refresh or on-demand icon download via `CMD_APPLINKS_REFRESH 0x011F` (`[u8 mode=1]` or ASCII bundle ID). `EVT_AUDIO_FORMAT 0x0049` (sticky binary `[u8 fmt]`: `0=none`, `1=2.0`, `2=5.1`, `3=5.1.2`) reports the live decoded audio stream format so `SoundProcessingProfiles` switches the active profile and the Now Playing drawer updates its monochrome format badge (`2.0` / `5.1` / Dolby Double-D icon).

`CMD_AUDIO_CFG 0x011E` carries 11 sticky bytes from Java to the hook. The layout is `[u8 h20 h51 hbm512][s8 c20 r20 c51 r51 c512 r512][u8 cm51 cm512]`. Height synthesis, height bass management and the two Centre management switches use 0 for Off and 1 for On. Centre and rear trims use signed dB. Java sends both centre switches as 0 outside the upgraded amp profile. The hook accepts legacy two-byte height updates and nine-byte configurations. The latter default both centre switches to On for the clean eight-channel route. **[code]**

**Destination sharing rides it too.** `EVT_DESTINATION 0x004A` (hook → Java, non-sticky text: `uid`, `name`, `lat`, `lon`) forwards Apple Maps destinations received via iAP2 `DestinationInformation` (`0x10DB`) to `DestinationSharingModule`, which presents the native MMI confirmation popup (`3300001`) before invoking `NaviADBService.setDestination()`. See [Destination Sharing](../cluster-and-rgi/DESTINATION_SHARING.md). **[code]**

**A playback position rides it too.** `CMD_SEEK_TO 0x0121` (Java → hook, `[u32 BE ms]`) becomes iAP2 `0x5003` `SetNowPlayingInformation` with ElapsedTime. `EVT_SEEK_READY 0x004B` (hook → Java, sticky, `[u8]`) says whether the phone takes it: the Identification lists `0x5003` (wireless daemon only; it asks again without it if a phone rejects the list) and `0x5001` attribute 13 `SetElapsedTimeAvailable` is set. `SeekHold` uses it for a held PREV or NEXT in the last 110 s of a track, between a pause and a play: once the iPhone has sent the rest of the track it takes the next one for the current one, and seeks and jumps show that instead (car log, build of 2026-12-29: 5 of 5 such holds failed, holds before that point scrubbed). `[code]`; the pause is not verified in a car yet.

**The playback app rides it too.** `EVT_PLAYBACK_APP 0x004C` (hook → Java, sticky, `[u8 kind][u8 can start Music][bundle ID]`) is the app that a Play button would start (`0x5001` PlaybackAppBundleID); kind 0 = none, 1 = CarPlay audio app, 2 = messages or memos, 3 = other. `CMD_MUSIC_START 0x0122` (Java → hook, empty) asks for the media libraries (`0x4C00`) and sends `0x4C06` PlayMediaLibraryCurrentSelection with the phone's own one. The wireless daemon declares these on the tunnel only and asks again without them if a phone rejects the list. `CarPlayMusicApp` decides for "Auto-Play Music", so that it never starts a voice message. `[code]`; `0x4C06` over CarPlay is not verified in a car yet.

**CarPlay settings and Sound processing profiles are persisted by Java.** `CarPlaySettingsUi` and `SoundProcessingProfiles` share `IStorageAccess`, namespace `1009` (registered in `FlushValuesDict`). `CarPlaySettingsUi` also writes `/tmp/carplay_settings` at HMI start and after changes, and pushes live snapshots to the wireless daemon on `127.0.0.1:19811` (`CarPlaySettingsServer`).

| Key | Persisted field | Values / delivery |
| --- | --- | --- |
| 1000 | `upmix` | 0 Off, 1 Normal, 2 Intense; `CMD_UPMIX 0x0119`, one byte |
| 1001 | `spatial` | 0 Off, 1 On (5.1 or 5.1.2 on `external_512`); `CMD_SPATIAL 0x011A`, one byte |
| 1002 | `altscreen` | 0 Off, 1 On; first byte of `CMD_ALT_CFG` |
| 1003 | `alt_url` | 0 Hide cards when guiding, 1 Always show; second byte |
| 1004 | `alt_layout` | 0 Left, 1 Center, 2 Right; third byte |
| 1005 | `rgi` | 0 Off, 1 On; Java route-guidance policy |
| 1006 | `rgi_far` | 0 Always next turn, 1 Straight arrow when far, 2 Hidden until the turn is near; Java route-guidance policy |
| 1008 | `sound_processing` | 0 Off, 1 On; General profile **Sound processing** toggle (`SoundProcessingProfiles`) |
| 1010–1011, 1015 | `wireless_carplay`, `usb_carplay`, `wifi_internet` | 0 Off, 1 On; connection settings |
| 1014, 1016 | `touchpad_mode`, `cursor_speed` | Touchpad Cursor/D-pad mode and speed preset (`0..3`) |
| 1019–1025 | `key_action[0..5]`, `key_hold` | Console button assignments (`MENU`, `NAV`, `MEDIA`, `TEL`, `RADIO`) and **Hold Key for Car Function** |
| 1026 | `rgi_far_timing` | 0 Early (1500/3000 m), 1 Medium (750/2000 m), 2 Late (350/1600 m); Java route-guidance policy |
| 1028–1034, 1036–1042 | `SoundProcessingProfiles` | Per-source Sound processing profiles (`1028` General surround, `1029` General 3D, `1030` CP 2.0 surround, `1031` CP 2.0 height/3D, `1032` CP 5.1 surround, `1033` CP 5.1 height/3D, `1034` retired CP 5.1.2 height, `1036` CP 5.1.2 height bass management, `1037`–`1042` Centre/Rear trims for 2.0/5.1/5.1.2; `1027` reserved) |
| 1035 | `dest_sharing` | 0 Switch to Audi Nav, 1 Stay in CarPlay; Java `DestinationSharingModule` post-confirm screen behavior |
| 1043 | `alt_map_view` | 0 Complementary (`showsInstruments`), 1 Synchronized; fourth byte of `CMD_ALT_CFG` |
| 1044 | `alt_scale` | 0 Standard (`1440×542`), 1 Medium (`1792×672`), 2 Compact (`1920×720`); fifth byte of `CMD_ALT_CFG` |
| 1045–1046 | `SoundProcessingProfiles` | Centre management for CarPlay 5.1 and 5.1.2 respectively. Stored 1 Off, 2 On, absent defaults to On. |

`CMD_ALT_CFG 0x011B` is **five bytes**: `[enable, url_mode, layout, map_view, scale]`; the native handler rejects payloads shorter than five bytes. RGI policy also invokes Java module callbacks; do not invent a separate native command for it. `spa_settings_reload()` restores audio boot values, while AltScreen reads its own fields. See [current audio controls](../audio/STEREO_TO_5_1_UPMIX.md#mmi-level), [CarPlaySettingsUi.java](../../java_patch/com/luka/carplay/connectivity/CarPlaySettingsUi.java), [SoundProcessingProfiles.java](../../java_patch/com/luka/carplay/tone/SoundProcessingProfiles.java) and `cfg_on_cmd` in [altscreen_hook.c](../../hook/altscreen/altscreen_hook.c). **[code]**

---

## ⚙️ Hook side: threads, queue and failure handling

`hook/framework/bus.c` runs three threads under one mutex (`bus.c:12-22`) **[code]**:

| Thread | Job |
|---|---|
| connector | `connect()` to Java with backoff 100 ms doubling to a 2 s cap; shutdown interrupts the wait (`wait_or_stop`); on success sends HELLO + the sticky snapshot, then waits for a writer-side disconnect and reconnects |
| writer | drains the send queue to the current fd; on a write error it drops the fd and waits for the next connect |
| timer | optional 1 Hz local tick for module debounce; sends no heartbeat to Java |

- **Queue.** A fixed ring of 256 heap frames (`SEND_QUEUE_CAPACITY`). When full, `bus_send` drops the **newest** frame, logs `send queue full, dropped type=…`, and marks any updated sticky slot (`overflow_dropped`) so `writer_main` flushes the newest cached state once the ring drains. Types index a direct table of `MAX_TYPES 0x0128` slots, so different types can never collide in the sticky cache.
- **Per-type send policy is vestigial.** `bus.h` still defines `RELIABLE` / `LOSSY` / `DROP_OLD` and `bus_set_policy()` stores it, but nothing calls it and `bus_send` never reads it. The archive's claim that LOSSY and DROP_OLD are live is superseded. **[code]**
- **Sticky cache safety.** If allocating the new sticky copy fails, the previous valid entry is kept and the send fails with `HOOK_ERR_MEMORY` (`bus_send`); earlier code could leave `has_last` set with a NULL payload and crash replay in `memcpy`. Replay deep-copies the cache under the state lock, then sends without that lock, with fresh sequence numbers so `SYNC_BEGIN < replay < SYNC_END` (`send_sync_snapshot`); a failed send stops the replay at the first error instead of splicing headers into a half-written frame.
- **Sticky order.** Java must never see an older value of a sticky type after a newer one. `send_sync_snapshot` holds the socket write lock from the cache copy to `SYNC_END`, so the writer thread cannot slip a newer value in front of the older copy. Whole-state (sticky) frames already queued with a monotonic publication id older than the replayed one are then skipped; frames sent without `BUS_FLAG_STICKY` (such as the parts of a multi-part catalog) and `EVT_RGD_UPDATE` (which carries one-shot lane clears omitted from later frames) are always delivered, and if a full ring dropped the latest sticky update, `writer_main` flushes the cached newest value once the ring drains. `bus_send()` takes only the state lock, so hooked stock threads never wait for the network. Tested by `tests/bus_transport_test.c`. **[code]**
- **fd ownership.** Every write re-checks the pair (fd, connection generation). Only the connector closes the fd, after the reader finishes, and `shutdown()` wakes a blocked `recv`; so a reused fd number can never reach a new connection or a file (`disconnect_current_nolock`, `release_connection`).
- **Signals.** `send()` flags must be 0: QNX 6.5 io-pkt defines `MSG_NOSIGNAL` but returns `ENOSYS` for it, which once silently killed the whole bus (`write_all`). Instead the bus installs a **reversible** SIGPIPE policy with `sigaction`, saving dio_manager's previous dispositions and restoring them on clean shutdown or partial-init failure; fatal-signal diagnostics are async-signal-safe and re-raise into the predecessor (`bus_install_signal_policy`). The save/restore bookkeeping lives in `hook/framework/signal_guard.c` (`spa_signal_guard_install` / `_chain` / `_restore`), tested by `tests/signal_guard_test.c`. **[code]**
- **Scope.** The bus only starts inside dio_manager (`hook_framework.c:540-545`).

## 📦 Java side

`java_patch/com/luka/carplay/bus/CarplayBus.java` is the long-lived `ServerSocket` on 19810 (`:34`), sets `TCP_NODELAY` on accept (`:393`), rejects payloads over 128 KiB (`:37`, `:442`) and types outside `0..0x011F` (`:38`, `:465`). Listeners are a per-type array. Text frames parse into `CarplayBus.Data` with a **1024-key** capacity and an explicit `text frame truncated` warning on overflow (`:253-260`, `:334`); the original 512-key parser silently dropped the tail of a full RGI snapshot (16 maneuvers plus 32 lane slots). A failed bind closes its `ServerSocket` instead of leaking one FD per retry. After registering its RGD listener, Java sends `CMD_SYNC_REQ` so a cold-boot snapshot published before Java was ready is replayed. **[code]**

**A late listener still gets the sticky frame it missed.** The hook replays its sticky state once per connection, and a listener can register after that (`GatedPhoneService` wraps the stock phone service long after the bus is up). `dispatch()` keeps the last `FLAG_STICKY` frame of a type that has no listener (`unheard[type]`); `on()` only registers and hands that frame to a short `carplay-bus-late-<type>` thread, which delivers it under `dispatchLock`. A live frame of the same type clears the held one first, so an older frame never overwrites a newer one, and closing the connection drops every held frame, so a module never gets the previous session's route or artwork. `on()` itself never waits for `dispatchLock`: callers such as `CoverArt.start()` hold their own monitor, which a listener on the reader thread may need. Tests in `tests/CarplayBusTransportTest.java` cover delivery, no survival across a connection, and a non-blocking `on()`. **[code]**

```mermaid
sequenceDiagram
  accTitle: Late listener hand-over on the Java bus
  accDescr: The hook replays a sticky frame before any listener exists, so CarplayBus holds it. When the listener registers later, on returns at once and a short thread delivers the held frame under the dispatch lock, unless a newer live frame already replaced it.

  participant hook as Hook bus client
  participant reader as CarplayBus reader
  participant bus as CarplayBus on()
  participant late as Late delivery thread
  participant module as GatedPhoneService

  hook->>reader: sticky EVT_TEL_LISTS (replay on connect)
  reader->>reader: no listener, keep in unheard
  module->>bus: on(EVT_TEL_LISTS)
  bus-->>module: returns at once
  bus->>late: start with the held frame
  late->>module: onFrame under dispatchLock
  Note over reader,late: a newer live frame clears the held one, a closed connection drops it
```

## 🔄 History: PPS to TCP

Until early 2026 the hook wrote QNX PPS objects and Java subscribed in delta mode: `/ramdisk/pps/iap2/routeguidance` became `EVT_RGD_UPDATE`, `/ramdisk/pps/iap2/coverart_notify` became `EVT_COVERART`, and `PPS.java` plus the PPS writer were deleted. The text payload deliberately kept the PPS `key:type:value\n` format so consumers barely changed. The first TCP version had the **hook as server**; it was inverted to hook = client because Java lives from boot while dio_manager is spawned per phone connect, which removed the retry and sleep hacks the other direction needed (`bus.c:6-10`). See [Archive and History](archive/ARCHIVE_AND_HISTORY.md).

---

## ⚠️ Framing landmine

**Keep `TCP_NODELAY` on every loopback socket, above all hook → altscreen_render.** Historical separate header/AU writes exposed Nagle/delayed-ACK rubber-banding; those measurements belong to the earlier build. The current hook batches header + AU with partial-write-safe `writev`, retains `TCP_NODELAY` and negotiates v2 metadata/status within its greeting deadline. It rejects STATUS without opt-in. The remaining bus and renderer sockets also retain NODELAY. Current framing and historical measurements are separated in [Video Pipeline](../altscreen-and-video/VIDEO_PIPELINE.md); exact review contracts are in [Pacing Validation](../altscreen-and-video/ALTSCREEN_PACING_VALIDATION.md). **[code]** / historical **[car]**.

---

## 🔗 See also

- [RGI and BAP Bridge](../cluster-and-rgi/RGI_AND_BAP_BRIDGE.md) — what the route-guidance messages mean once Java has them.
- [AltScreen Cluster Video](../altscreen-and-video/ALTSCREEN_CLUSTER_VIDEO.md) — the renderer channels and the video pipeline.
- [HUD Renderer](../cluster-and-rgi/HUD_RENDERER.md) — the maneuver renderer on :19800.
- [Architecture](ARCHITECTURE.md) — where the bus sits among the processes.
- [iAP2 Route Guidance TLVs](../cluster-and-rgi/IAP2_ROUTE_GUIDANCE_TLVS.md) — the `route_generation` / `source_name` keys and the RGI wire fields the bus carries.
- [Cover Art Pipeline](../altscreen-and-video/COVER_ART_PIPELINE.md) — the cover-art messages on the same bus.
- [Home](../README.md) · [Landmines](../LANDMINES.md).

---

## 📚 Sources

Merged originals were removed from the tree after this note absorbed them; they remain in git history (commit 23972aa).

- `MEMORY (archive)`: the original bus design notes (wire format, sticky replay, send policies, replaced PPS paths).
- `ARCHITECTURE`: the port table.
- `CATPLAY_REVIEW_FIXES`: the sticky-cache, replay and fd-generation fixes.
- `HOOK_RELEASE_SAFETY_AUDIT`: the reversible signal policy.
- `JAVA_PATCH_STOCK_AUDIT`: the 512-key truncation and cold-boot sync findings.
