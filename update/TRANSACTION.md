# Single-atlas transaction

[transaction.c](transaction.c) manages one existing `flag_atlas.rgba` and its own
fixed `.atlas.*` files in a private directory. No path, script, command or executable
comes from the archive. [The renderer](../maneuver_render/main.c) requests fourteen
128 × 128 RGBA frames. [Its loader](../maneuver_render/render.c) reads 917,504
bytes once, uploads them to a texture and frees the buffer. A reader holding an
old descriptor or texture can continue using it. The live rename alone cannot
confirm a change on the display. The relative lookup takes precedence over the
production fallback, so the launch directory matters too.

## Caller responsibilities

- Provision one trusted directory under a trusted, stable parent. It must be
  owned by the executor's effective user, mode 0700. Reserve the exact names
  below. Existing files must be regular single-link files on that volume, owned
  by that user with the directory's group. The live atlas may have mode 0600
  or 0644. The transaction preserves that mode. Support for ACLs, extended
  attributes and alternative ownership schemes has not been established.
- Serialize calls, including callbacks, within the executor. A nonblocking
  POSIX record lock on `.atlas.lock` excludes another cooperating process.
  QNX 6.5 lacks descriptor-relative opens. The code checks directory identity,
  uses exclusive creation, rejects aliases, and compares device and inode
  across lstat, open and fstat. Trust in the parent and exclusive ownership
  are essential. This cannot defend against a racing writer with equal rights.
- The trusted installer calls `tx_init` only with an independently verified
  source version and lowercase SHA-256. It never writes the live file. If
  initialization stops before the first journal appears, repeat enrollment
  only after verifying the baseline again. Never enroll on a failed open.
- `tx_open` returns the current snapshot and reconciles interrupted work.
  Authenticate the package, validate compatibility and obtain explicit one-use
  consent for this snapshot at the controller. Pass it unchanged to
  `tx_install` or `tx_rollback`. Supply a borrowed regular descriptor and
  the offset of the signed atlas for installation. The executor reads the
  range with pread. A caller must keep the descriptor valid until return.
- The guard returns exactly 1 before preparation and at the final fence.
  Maintain exclusion and safe conditions throughout the switch. Treat each
  request as consumed on any outcome. Reopen after every mutation, including
  errors. A failure can occur after the live rename.
- `TX_RESTART` means verified bytes awaiting trusted startup evidence. Only
  the trusted startup path should call `tx_boot` with that exact snapshot
  after independently observing a fresh successful start. This API cannot
  detect startup, restart the unit, reload textures or validate application
  health. `TX_DONE` records the acknowledgement. `TX_IDLE` also covers a
  pre-switch interruption. Four short local history entries retain outcomes.
  Any ambiguous open returns an error and `TX_RECOVERY`. Block further use
  until storage and evidence are restored.

## Storage protocol

1. A forward install and a manual rollback share the same protocol. The
   journal records source, target, previous build, SHA-256 values, permissions,
   backup slot, phase, direction and generation. Two alternating checksummed
   records `.atlas.journal.0` and `.atlas.journal.1` use a bounded byte layout.
   Publish each via exclusive `.atlas.writing`, sync, rename, directory sync
   and readback. macOS additionally requests F_FULLFSYNC. Checksums detect
   damage. They confer no trust in the local machine.
2. Before preparation require room for two additional block-rounded atlases,
   eight block-rounded 4 KiB allocations and 64 KiB headroom. Recheck the
   remaining reserve before switching. The estimate excludes the caller's
   spool and requires validation on the actual volume.
3. Persist preparation, retain the previous rollback copy and write the
   current atlas into the other of `.atlas.backup.0` and `.atlas.backup.1`.
   Copy the target to `.atlas.next`. Sync and read back both. Persist intent
   in both journal slots. After the final guard recheck the journal, source,
   rollback material, staged bytes and remaining space. Rename the staged
   file over the live file once, sync the directory and verify the result.
4. On recovery an unchanged source means interruption. Matching target
   bytes after intent mean restart pending. Never automatically retry a
   switch. One damaged journal can be replaced when the other generation
   explains all required files. Unknown live data, unsafe paths, a missing
   required backup or conflicting generations block recovery.
5. On explicit startup acknowledgement commit both terminal generations
   before pruning old backups. Forward updates retain one verified previous
   build. A confirmed rollback consumes it. Cleanup is idempotent and only
   visits reserved names. A cleanup error blocks a successful open until
   it can be resolved.

## Host checks

From the repository root with Homebrew OpenSSL 3 installed on Apple Silicon:

```sh
out=$(mktemp -d)
cc -std=c99 -D_QNX_SOURCE -DTX_TEST -Wall -Wextra -Werror \
  -I/opt/homebrew/opt/openssl@3/include -L/opt/homebrew/opt/openssl@3/lib \
  update/test_transaction.c update/transaction.c update/digest.c -lcrypto -o "$out/check"
"$out/check"
```

The test creates synthetic files in a fresh temporary directory. It exits
a child after each instrumented creation, write, mode change, sync, rename
and unlink. Recovery runs without the input package. It also checks stale
approvals, loss of a guard, lock contention, directory replacement, bad
lengths and hashes, damaged records and backups, insufficient space, lost
renames, sync failures and cleanup errors. TX_TEST is for this host test only.

The checks establish process-interruption behavior on the host. A real volume
needs independent verification of rename, durable file and directory sync,
locking, space, power-loss behavior and recovery before consumers start.
Existing installer and uninstaller interactions also require separate testing.
This module supplies neither a production enrollment nor a boot integration.
