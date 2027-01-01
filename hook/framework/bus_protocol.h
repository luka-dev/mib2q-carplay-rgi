/*
 * CarPlay Hook Bus - Wire Protocol Specification
 *
 * Full-duplex TCP bus between libcarplay_hook.so (inside dio_manager) and the
 * Java side (lsd process, carplay_hook.jar).  Single persistent connection.
 *
 * Transport: TCP 127.0.0.1:19810 (hook = client, Java = server).
 *
 * Frame layout (big-endian wire order):
 *
 *   offset  size   field
 *    0       4     magic = 'CPHB' (0x43504842)
 *    4       4     seq   (u32, monotonically increasing per side)
 *    8       2     type  (u16, see EVT_* / CMD_*)
 *   10       1     flags (u8, BUS_FLAG_*)
 *   11       1     rsvd  (u8, must be 0)
 *   12       4     len   (u32, payload size in bytes, 0..BUS_MAX_PAYLOAD)
 *   16     <len>   payload (text or binary, type-dependent)
 *
 * Header is 16 bytes.  Maximum payload is 128 KB.
 *
 * Payload convention:
 *   - Default: text in "key:type:value\n" repeated format.
 *     Compatible with the existing text Data parser so migration of
 *     RouteGuidance consumers is mechanical.  No chunking needed - TCP
 *     delivers the whole frame atomically.
 *   - With BUS_FLAG_BINARY: type-specific packed struct.  Used by binary commands
 *     and any future low-latency binary channel.
 *
 * Sticky state:
 *   - Types marked BUS_FLAG_STICKY on send are cached on the server side
 *     (one last-value slot per type).  When a new client connects and
 *     issues CMD_SYNC_REQ, the server replays every cached frame wrapped
 *     between EVT_SYNC_BEGIN and EVT_SYNC_END before resuming live traffic.
 *   - Replayed frames carry BUS_FLAG_REPLAY so the client can tell them
 *     apart from live events if needed.  Original type/flags/payload are
 *     preserved; seq is re-assigned from the server's current counter.
 *   - Non-sticky frames are fire-and-forget: new clients only see new ones.
 *   - **No publish yet = empty replay**: if the hook never emitted a given
 *     sticky type during its lifetime, new clients see the SYNC_BEGIN/END
 *     frames with no entry for that type.  Consumers must treat this as
 *     "no state yet" and not as a clear/reset.  Publishers that need a
 *     known baseline at connect-time should emit an initial frame at
 *     their module init (see rgd_lazy_init → rgd_clear_state("init") for
 *     the pattern).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#ifndef CARPLAY_BUS_PROTOCOL_H
#define CARPLAY_BUS_PROTOCOL_H

#include <stdint.h>

/* ============================================================
 * Transport
 * ============================================================ */
#define BUS_TCP_HOST            "127.0.0.1"
#define BUS_TCP_PORT            19810
#define BUS_MAGIC               0x43504842u  /* 'CPHB' */
#define BUS_HEADER_SIZE         16
#define BUS_MAX_PAYLOAD         (128 * 1024)

/* ============================================================
 * Flags
 * ============================================================ */
#define BUS_FLAG_STICKY         0x01  /* server caches, replays on sync     */
#define BUS_FLAG_BINARY         0x02  /* payload is binary, not text k:t:v  */
#define BUS_FLAG_REPLAY         0x04  /* set by server during snapshot replay */

/* ============================================================
 * Event types (Hook -> Java)   range 0x0000 .. 0x00FF
 * ============================================================ */
#define EVT_HELLO               0x0001  /* server greet on connect, payload: text version info */
#define EVT_SYNC_BEGIN          0x0002  /* snapshot replay starts            */
#define EVT_SYNC_END            0x0003  /* snapshot replay finished          */
#define EVT_PONG                0x0004  /* reply to CMD_PING                 */

#define EVT_COVERART            0x0010  /* text: crc:n:<u32> path:s:<path>   */
#define EVT_RGD_UPDATE          0x0020  /* text: route_state + all fields    */
#define EVT_DEVICE_STATE        0x0030  /* reserved                          */
#define EVT_TEL_LISTS           0x0040  /* sticky text: r.n / r.<i>.a|b|type|ts|occ, */
                                        /* f.n / f.<i>.a|b (iAP2 ListUpdate)  */
#define EVT_TEL_COMM            0x0041  /* sticky text: signal, registration,  */
                                        /* airplane, carrier (iAP2 0x4158);   */
                                        /* battery (0-100, -1 unknown) and    */
                                        /* charging (0 off/1 charging/2 full, */
                                        /* -1 unknown) from PowerUpdate 0xAE01 */
#define EVT_PINCH_READY         0x0042  /* sticky binary [u32 BE token]        */
#define EVT_CURSOR_READY        0x0043  /* sticky binary [u8 0=off 1=ready]    */
/* 0x0044 reserved (formerly EVT_CURSOR_TARGETS).                              */
#define EVT_TEL_CALLS           0x0045  /* sticky text: c.n / c.<i>.id|num|    */
                                        /* name|st|dir (iAP2 0x4155 calls)     */
#define EVT_VEHICLE_STATUS_SUB  0x0046  /* sticky binary [u8 want_mask]        */
                                        /* (VEH_WANT_* bits from Start/Stop)   */
#define EVT_APPLINKS_CATALOG    0x0047  /* sticky text: state, count,          */
                                        /* p.<name>, a.<i>=cat|hash|bundle|    */
                                        /* path|name                           */
#define EVT_APPLINKS_ICON       0x0048  /* text: bundle, hash, path            */
#define EVT_AUDIO_FORMAT        0x0049  /* sticky binary [u8 fmt]: 0=none,     */
                                        /* 1=2.0, 2=5.1, 3=5.1.2               */
#define EVT_DESTINATION         0x004A  /* non-sticky text: uid, name, lat,    */
                                        /* lon (iAP2 0x10DB DestinationInfo)   */
#define EVT_SEEK_READY          0x004B  /* sticky binary [u8 1=the phone takes */
                                        /* CMD_SEEK_TO]                        */
#define EVT_PLAYBACK_APP        0x004C  /* sticky binary [u8 kind, see         */
                                        /* media_nav_hook.h][u8 1=the phone    */
                                        /* takes CMD_MUSIC_START][bundle ID]   */

/* ============================================================
 * Command types (Java -> Hook)
 *   0x0100 .. 0x01FF : meta / control
 *   0x0200 ..        : reserved
 * ============================================================ */
#define CMD_SYNC_REQ            0x0100  /* request sticky-state snapshot     */
#define CMD_PING                0x0101  /* echo test                         */

/* AltScreen commands — Java→hook (bidirectional bus).  BINARY payloads.       */
#define CMD_ALT_ZOOM            0x0110  /* binary [int8 signed MapScale step]  */
                                        /* hook emits UUID-addressed           */
                                        /* changeMapZoomLevel (0=in, 1=out)    */
#define CMD_ALT_ZONE            0x0111  /* [u8 0=full/1=sport/2=classic][u16 LE durationMs] */
                                        /* hook maps each mode to the matching */
                                        /* primary+adjacent viewAreas          */
#define CMD_ALT_ZONE_ACK        0x0112  /* hook→Java confirmation for a switch */
                                        /* binary [u8 mode][i32 LE status]     */
                                        /* status 0 = phone applied it, else   */
                                        /* OSStatus/send error                 */
/* 0x0113..0x0115 remain reserved (zoom uses the deployed 0x0110 ABI). */
#define CMD_ALT_RGI             0x0116  /* binary [u8 0=off 1=on] — Java's     */
                                        /* confirmed RGI presentation; hook    */
                                        /* picks the Maps cluster URL (showUI) */
#define CMD_TEL                 0x0117  /* binary [u8 action][u8 on]: 1 = mute */
                                        /* (0x4160), 2 = hold (0x415F)         */
#define CMD_VEHICLE             0x0118  /* binary, Java->hook, little-endian:  */
                                        /* [u8 version=1][u8 valid bits: b0    */
                                        /* speed, b1 gear, b2 range, b3 outside */
                                        /* temp, b4 range warning][u16 speed   */
                                        /* cm/s][u8 gear 0 unknown 1 D 2 R 3 N */
                                        /* 4 P][u16 range km][i16 outside temp */
                                        /* 0.1 C][u8 range warning 0/1][u32    */
                                        /* Java monotonic ms] = 14 bytes.      */
                                        /* Speed at most 10 Hz, slow fields on */
                                        /* change. Hook: $PASCD (0xFFFB) and   */
                                        /* VehicleStatusUpdate (0xA101).       */
#define CMD_UPMIX               0x0119  /* binary [u8 level 0 off 1 normal     */
                                        /* 2 intense], the MMI "UpMix" row     */
                                        /* (replayed on CarplayBus connect)    */
#define CMD_SPATIAL             0x011A  /* binary [u8 enable]: 0=off (2.0),    */
                                        /* 1=on (5.1 or 5.1.2 on amp_512)      */
                                        /* (replayed on CarplayBus connect)    */
#define CMD_ALT_CFG             0x011B  /* binary [u8 altscreen 0/1][u8 url_mode 0/1][u8 layout 0=left 1=center 2=right][u8 map_view 0/1][u8 scale 0..2] */
#define CMD_PINCH_INPUT         0x011C  /* binary [u32 BE tok][u8 op][4*u16 LE] */
#define CMD_CURSOR_STATE        0x011D  /* binary [u8 flags][u16 LE x][u16 LE y] */
                                        /* [u8 alpha][4B rsvd=0] = 10 B          */
#define CMD_AUDIO_CFG           0x011E  /* binary [u8 h20 0/1][u8 h51 0/1]     */
                                        /* optional ext (9 B): [u8 hbm512 0/1] */
                                        /* [s8 c20 r20 c51 r51 c512 r512 dB]   */
                                        /* 11 B adds [u8 cm51][u8 cm512] 0/1  */
#define CMD_APPLINKS_REFRESH    0x011F  /* [u8 mode=1] or ASCII bundleID icon  */
#define CMD_AUDIO_TYPE_ACK      0x0120  /* binary [u8 dsiAudioType]: Java      */
                                        /* responseUpdateMainAudioType ACK     */
#define CMD_SEEK_TO             0x0121  /* binary [u32 BE ms]: play the track  */
                                        /* from there (iAP2 0x5003)            */
#define CMD_MUSIC_START         0x0122  /* the Music app plays on, whatever    */
                                        /* played last (iAP2 0x4C06)           */
/* NOTE: dispatchable inbound types must be < MAX_TYPES in bus.c (grown to      */
/* cover this 0x11x..0x12x block).                                              */

/* ============================================================
 * Classification helpers (header range checks, optional)
 * ============================================================ */
#define BUS_TYPE_IS_EVENT(t)    (((t) & 0xFF00u) == 0x0000)
#define BUS_TYPE_IS_COMMAND(t)  (((t) & 0xF000u) == 0x0000 && ((t) & 0xFF00u) >= 0x0100)

#endif /* CARPLAY_BUS_PROTOCOL_H */
