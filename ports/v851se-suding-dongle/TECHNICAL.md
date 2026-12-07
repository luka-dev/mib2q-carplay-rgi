# Reverse-engineering notes (this firmware)

All addresses below are **Ghidra image addresses** (image base `0x10000`;
`file offset = Ghidra address - 0x10000`). They were read from the `mtd3`
backup of this unit and match `carplay_bins/` exactly.

| Binary | md5 |
|---|---|
| `libSdCarplay.so` stock | `9db6ab705e00a82cdbf07ae852458795` |
| `libSdCarplay.so` patched | `8474cc18822c04e1786d6c8131d6dde5` |
| `libAirPlay.so` | `4bc95030491db2e5d193fccf9b413ef8` |
| `libCoreUtils.so` | `794cca486bc41c911c592af68144a10d` |

## 1. The display filter (patch)

`libSdCarplay.so` `airPlayGetPropertyFromNativeHU` @ `0x5b88c` (vaddr
`0x4b88c`). It loads `/tmp/nativeDict.plist` (`getDictionaryFromFile`) and, when
the iPhone asks for `displays`, iterates the array and removes every element
with index != 0 and four keys from each display dict.

```
0x5bb28  cmp r6, #0
0x5bb2c  beq 0x5bb3c          ; bytes 02 00 00 0a
0x5bb30  ... CFArrayRemoveValueAtIndex
0x5bb3c  add r6, r6, #1
```

Patch file offset `0x4bb2f`: `0x0a` → `0xea` (`beq` → `b`). The element removal
is skipped; the per-display key removals still run. Verified byte-for-byte
against the real file.

## 2. `/info` build and `extendedFeatures`

`libAirPlay.so` `AirPlayCopyServerInfo` real @ `0x1c258` (exported thunk
@ `0x1755c`). The `/info` HTTP handler calls it through the PLT at vaddr
`0xd260`. It builds a mutable CFDictionary, asks
`AirPlayReceiverServerPlatformCopyProperty` for several keys (including the
`extendedFeatures` key at file `0x2b12b`), and returns the dict. The platform
callback is `libSdCarplay`'s `airPlayGetPropertyFromNativeHU`, which passes the
car's saved `/info` through.

The hook wraps the exported thunk and appends `altScreen`/`viewAreas` to the
returned dict's `extendedFeatures` array. PLT call confirmed:
`bl 0x755c <AirPlayCopyServerInfo@plt>` at vaddr `0xd260`.

## 3. SETUP and the 111 response

`libAirPlay.so` `AirPlayReceiverSessionSetup` real @ `0x2a95c` (exported thunk
@ `0x16908`). The only internal caller is the HTTP dispatcher at vaddr
`0xf43c` via the PLT. The function:

* creates the response dictionary at `0x2a?` and returns it via `*resp`
  (`*param_3 = iVar2` at approximately decompiled line 1488),
* reads the request `streams` array with the CFL key `"streams"`,
* switches on each stream `type`: 100/101 audio, 110 screen
  (`case 0x6e`), no case for 111,
* for 110, creates an entry dict, sets `type` and `dataPort`, then calls
  `FUN_000257c8(resp, entry)` — this is **`_AddResponseStream`**:
  `CFArrayEnsureCreatedAndAppend(&array, entry)` + `CFDictionarySetValue(resp,
  "streams", array)` (decompiled at `0x257c8`).

The hook reproduces `_AddResponseStream` directly: it copies the 110 entry with
`CFDictionaryCreateMutableCopy`, overrides `type`/`dataPort`, and appends it to
the response `streams` array (or creates the array with
`CFArrayEnsureCreatedAndAppend`).

Session offsets, used by the receiver and confirmed in the 110 path:

| Offset | Meaning |
|---|---|
| `+0x08c` | sockaddr family (`*(unsigned short *)`) |
| `+0x200` | 16-byte session AES key material |
| `+0x3ec` | pair-verify session pointer; non-NULL → ChaCha20-Poly1305 |

## 4. Phone 111 crypto

`AirPlayReceiverSessionScreen_ProcessFrames` @ `0x3173c` contains the exact
reference implementation:

* AES: `AES_CTR_Update(screen+0xb8, body, len, body)` (opcode 0 only).
* ChaCha: `chacha20_poly1305_init_64x64(ctx, screen+0x2c4,
  screen+0x2e4)`, `add_aad(ctx, header, 128)`, `decrypt(ctx, body, len-16,
  body)`, `verify(ctx, body+n, body+len-16, &err)`.
* After a successful verify the 8-byte nonce at `screen+0x2e4` is incremented
  little-endian (byte 0 first, carry up), exactly as the hook does.
* Key derivation: `FUN_000259a8` (`_GetStreamSecurityKeys`) uses
  `DataStream-Salt<connID>` / `DataStream-Output-Encryption-Key` with
  `PairingSessionDeriveKey`. The libSdCarplay wrapper
  `simGetStreamSecurityKeys` has the same strings and is used by the hook
  (`(pvs, 0x20, lo, hi, NULL, 0, 0x20, key32)`).
* AES key derivation: `AirPlay_DeriveAESKeySHA512ForScreen` @ `0x33b18` builds
  `AirPlayStreamKey%llu` / `AirPlayStreamIV%llu` and hashes with the 16-byte
  session key; 16-byte key and IV outputs.

## 5. Car-side sender

`libSdCarplay.so` `AirplayClientSendCmdSetupScreen` real @ `0x3fee8`
(exported thunk @ `0x11fbc`, only its first ~0x2c bytes differ from the
Ghidra decompile). It is the canonical "SETUP a screen stream towards the car"
implementation:

* `HTTPMessageCreate`, `HTTPHeader_InitRequest(hdr,"SETUP","/NoUse","RTSP/1.0")`,
  `HTTPHeader_AddFieldF(hdr,"CSeq",…)`,
* request plist: `streams` array with `{streamConnectionID, type:0x6e,
  uuid, latencyMs:25}`,
* `CFBinaryPlistV0Create` → `HTTPMessageSetBodyPtr(..., "application/x-apple-binary-plist")`,
* response callback at `msg+0x904`, context `msg+0x8fc`,
  body at `msg+0x49c`, length at `msg+0x4a0`,
* `HTTPClientSendMessage(gAirPlayClient, msg)`, wait on the semaphore at
  `param_1[0xc]`,
* copy `gPeerAddr`, `SockAddrSetPort(dataPort)`, `connect` (21 × 100 ms),
  `SocketSetQoS(fd,0xc)`,
* derive the car stream key with `simAirPlayDeriveAESKeySHA512(sessionAesKey,
  0x10, ks, is, out)`, then `AES_CTR_Init`.

The hook implements the same flow with `type=111`, the cluster UUID and a fresh
`streamConnectionID`; the AES-CTR context is private to the hook.

Globals (all exported, so `dlsym`):

| Symbol | Address | Size |
|---|---|---|
| `sessionAesKey` | `0x7268c` | 16 |
| `gPeerAddr` | `0x7314c` | 0x1c |
| `gAirPlayClient` | `0x733d0` | 4 |
| `pairVerifySessionHomeKit` | `0x72670` | 4 |
| `g_http_cseq` | `0x72674` | 4 |

CF dictionary callbacks are exported from `libCoreUtils.so`:
`kCFLDictionaryKeyCallBacksCFLTypes` @ `0xb40d8`,
`kCFLDictionaryValueCallBacksCFLTypes` @ `0xb40c4`,
`kCFLArrayCallBacksCFLTypes` @ `0xb40f0`. Their `equal` slot is `CFLEqual`
(content equality), so runtime `CFStringCreateWithCString` keys match the
firmware's CFL constant keys.

## 6. Interposition

`libAirPlay.so` has no `DT_SYMBOLIC`; the internal calls to the two exported
functions go through the PLT:

```
vaddr 0x0f43c  bl 0x6908 <AirPlayReceiverSessionSetup@plt>
vaddr 0x0d260  bl 0x755c <AirPlayCopyServerInfo@plt>
```

Defining those symbols in an `LD_PRELOAD` `.so` and calling the real ones with
`dlsym(RTLD_NEXT, …)` is therefore sufficient. The earlier experiment already
observed two SETUP interceptions in a live session.

## 7. Cluster constants (Audi MIB2Q, luka)

```
CLUSTER_UUID = C1057E12-A0D1-4E20-B0C0-1057E12A0D10
width  = 1440
height = 542
type   = 111
maxFPS = 30
codec  = H.264/AVC
```

`_APEndpointStreamScreenCreate` compares each display `uuid` with display 0:
same → 110, different → 111; the `type` field in the display dictionary is
ignored. The phone also requires >= 2 raw `displays` entries when altScreen is
active. The 1-byte patch keeps both entries.
