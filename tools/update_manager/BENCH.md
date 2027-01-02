# Proposed on-unit checks for Luka

Start with the [native bench procedure](../../update/BENCH.md). The broader checklist
below applies before supporting active releases. No installation archive is produced. No device,
network access to a vehicle, simulated iOS result or hardware approval is assumed.
The first useful hardware experiment would be a **read-only measurement and transfer
of a harmless fixture** on an isolated bench. Stop before replacing any installed file.

## Integration prerequisites

1. Decide which supported stock train, region, installed mod build, target build and
   single reversible mod-owned resource can be independently identified. Reject
   mixtures and ambiguous builds. Record an exact baseline and the supported recovery
   procedure. Agree how the author will publish a signed inventory, transition and
   key ID inside the normal ZIP. Keep private keys offline and the verifier installed
   independently. Verify backwards compatibility with the SD installer. The lab key,
   fixture build IDs and text-only manifest have no production authority.
2. Qualify the standalone C receiver and private executor on MMX. The Python lab uses
   Python 3, OpenSSL 3, unlinked POSIX files, subprocess descriptors and Core Image.
   None of these dependencies can be presumed on QNX. Measure the actual memory,
   descriptors, free space and peak load per filesystem. Check filesystem support
   for durable writes and directory sync. Define a volume-specific reservation and
   cleanup strategy. If storage cannot preserve a verified rollback, stop.
3. Identify the existing trusted process, available permissions and narrow local
   IPC for the executor. Authenticate the local menu independently. Keep the receiver
   unprivileged with a bounded spool. No shell, arbitrary destinations, downloaded
   executable or generic reboot endpoint. Agree how startup can reconcile the
   journal before loading any dependent consumer. Confirm independent recovery on
   a spare unit before enabling any switch.
4. Implement a temporary, acknowledged SI maintenance operation. Block all incoming
   wireless, USB, handover, retry and pending launches, including children already
   spawning. Require fresh receiver and SI generations, observed exit of every owner
   and an independent exclusion mechanism. A normal stop reply, a free Bluetooth
   connection or an expired wired status cannot prove this. Preserve the existing
   policy and pairings. Reject a busy wired owner. Do not silently resume an operation
   after sleep or a process restart.

## First bench session

| Check | Evidence to collect | Stop condition |
| --- | --- | --- |
| Feature off and idle | Startup, sleep, wake, phone reconnect and card insertion with no new listener, requests, notifications or policy changes | Any background work |
| Native menu | Open, Back, disconnect, rotary control, focus restoration, repeated visits, language change, long translations, both display sizes | Stale commands, clipped confirmation or interference with existing controls |
| Safety observations | Compare DSI subscriptions, initial callback, data quality, timing, power transitions and park state with known bench inputs | Missing or stale evidence, power uncertainty or a moving vehicle |
| Phone path | Measure Safari access to the actual AP, local permissions, coexistence with wireless CarPlay, mobile internet, GitHub catalog and Files | Packet filter changes without review, exposed control surface, audio or navigation impact |
| Alternate network | Only with explicit consent, test whether the same AP survives a controlled CarPlay disconnect | AP lost or reconnection policy altered. Keep SD available |
| Isolation | Validate a protected channel, temporary pairing, invalid codes, a second phone, a stalled upload and listener closure including open peers | Replay, unauthorized observation or lingering port |
| SD source | Explicit read of both slot roots, identical names, protected cards, replacement, removal and remount generation | Uncertain slot identity, navigation or rescue card, any change to the original |
| Temporary storage | Transfer identical inert bytes to internal and removable storage. Compare length and digest and measure RAM, free blocks and descriptors before and after cancellation, sleep and errors | Leaked files, insufficient reserve or unverified cleanup |
| End of trial | Compare the three received samples, exit, reconnect and check saved settings | Any unexpected change to the installed system |

Record timings, sizes, anonymized error codes and a pass or fail per case. Exclude live
addresses, PINs, fragments, session tokens, VINs and phone identifiers from shared logs.

## Later, separately approved switch test

On a recoverable bench with stable external power, verify independent restoration first.
Confirm the exact signed transition, resource inventory and ordinary SD recovery with
the maintainer. The first installation of a trusted manager still requires the existing
installation method. Keep system firmware, activation, audio, amplifier, DSP, other
boot components, trusted keys and the updater itself outside the permitted targets.

Verify that cancellation remains available through preparation and cannot interrupt
the critical switch. Test power interruptions before and after each durable operation,
including finalization and rollback. Observe the actual running version from a fresh
process following one normal restart. A pending journal must not trigger automatic
installation or a reboot loop. Check the last result offline and through a fresh
read-only phone session. Verify wireless reconnection, USB policy, pairing list,
calls, music, stock controls, both displays and navigation with Apple Maps, Google Maps
and other supported apps. Any uncertain state must preserve independent recovery.
