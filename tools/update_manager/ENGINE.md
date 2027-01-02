# Local update executor

This host exercise replaces one text banner in a private directory. It has no M.I.B. script,
QNX writer, mount operation, network client or machine restart command. The existing installer
and release layout stay unchanged. Current release ZIPs are ineligible.

## Run the checks

From the repository root, with Python 3.11+ and OpenSSL 3 available locally, run

```sh
cd tools/update_manager
python3 -B -m unittest -v test_engine
```

The tests use temporary directories, synthetic data and a subprocess that exits immediately
before or after a rename. They also interrupt the update, restart check and rollback after
each synchronization point. Reopening the engine requires no input package. The tests cover
invalid signatures and ZIP structures, stale confirmation, a lost guard, insufficient space,
silent rename failure, corrupt data and journal entries, and cleanup failure.

## Package contract

The two supported transitions are `demo-1` → `demo-2` and `demo-2` → `demo-3`, for the
`host-fixture-v1` profile. The exact transition description comes from the executor's own
allowlist. [demo_package.py](demo_package.py) includes the public key and two offline
Ed25519 signatures. There is no signing key in the tool. A different set of fixtures requires
its own public key and corresponding offline signatures.

| ZIP member, in order | Content |
| --- | --- |
| `mod/update/manifest.json` | Exact ASCII JSON, sorted keys, compact separators, up to 2 KiB. Includes type, format, minimum engine, key ID, profile, source build and digest, target build, allowed action and complete payload inventory. |
| `mod/update/manifest.sig` | Raw 64-byte Ed25519 signature over the manifest bytes. |
| `mod/demo/banner.txt` | Known inert bytes, at most 256 bytes. This is the only resource. |

The pilot's input cap is 8 KiB regardless of the transport limit. The bounded ZIP must match
the deterministic, uncompressed encoding byte for byte. Repacking or adding metadata changes
it. No entry is extracted. OpenSSL checks the signature via anonymous file descriptors and
a pinned public key. The verifier searches only the absolute paths listed in `OPENSSL`.
It then compares the signed bytes and resource against the expected transition. An old build,
another profile, a changed source, an extra action or an unexpected file blocks the update.

## Transaction and restart

The caller serializes access and owns the private state directory (mode 0700). An empty
directory initializes the baseline. All writes are relative to its pinned descriptor. An
unrelated local writer with the same account is outside the trust model. The two journal
checksums detect corruption. They do not authenticate the local machine.

1. `verify` binds source, target, generation and the archive SHA-256 to a single plan.
   The caller may supply a regular file or a descriptor to an unlinked, private snapshot.
   [executor.py](executor.py) rechecks the approved plan in the child. `install` consumes
   the plan once, repeats verification and checks the guard before preparation.
2. Keep the existing rollback copy while preparing the next one. Write the new banner
   beside the active file. Check free space at inspection, preparation and switching.
   Persist intent before activation. Recheck the guard, journal, source, backup and staged
   bytes. A same-directory rename switches the banner. Reopen it and verify the result.
3. Alternate two checksummed journal generations. Each publication uses a new file, file
   sync, rename, directory sync and readback. On macOS the engine also requests
   `F_FULLFSYNC`. A restart with the old bytes records an interrupted attempt. Target bytes
   after intent lead to `reboot`. Missing evidence or unexpected data leads to `recovery`
   with writes blocked. No pending operation is automatically reinstalled.
4. Only explicit `boot()` confirms the simulated start by opening the resource again.
   Persist the final state in both slots before pruning obsolete backups. Cleanup failure
   blocks further actions until recovery. The journal keeps four short ASCII results.
   A manual rollback consumes one verified previous build, uses the same checks and
   requires its own restart confirmation.

These checks exercise process interruption on the host. Physical power loss, QNX filesystem
durability, early startup ordering, the actual vehicle signals and running CarPlay components
require independent bench validation. A multi-file transition would need its own recovery
protocol before any consumer could run.
