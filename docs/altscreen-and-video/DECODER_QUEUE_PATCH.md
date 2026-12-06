# Stock decoder queue patch

## 🔍 Physical HU diagnosis

On 2026-10-21, a standalone diagnostic on the physical QNX 6.5 HU reproduced
both reasons why the previous decoder optimization did not activate:

| Check | Observed result | Correction |
|---|---|---|
| Three anchors through `dlsym(RTLD_DEFAULT, ...)` | All returned NULL | Open `/mnt/app/eso/lib/libairplay.so` and resolve through its handle |
| Same anchors through the library handle | Correct offsets and deltas | Retain delta, ELF identity and signature gates |
| `mprotect` shared text to RWX | `EACCES` (13) | Patch the unit's library file before the next DIO process starts |
| `mprotect` shared text to RW | `EACCES` (13) | Removing execute permission does not solve this target's restriction |

The diagnostic ran in its own process and wrote no code bytes. Raw evidence
is retained in the integration checkout at `build/decoder_anchor_probe.log`.
These are observations on this HU, not claims about every QNX mapping.

## 🔧 Installed behavior

`deploy/binpatch/binpatch.py airplay_decoder` finds both instructions by unique
surrounding code and changes exactly two immediate bytes in the unit's own file:

| Factory library | Present queue (`MOV R0`) | Decode feed queue (`MOV R3`) | Depth of each queue |
|---|---|---|---|
| US P5087, ER P5092, JP P1017 | `0x8c694` | `0x8c6f4` | 4 → 2 |
| CN K1004 | `0x8c0ac` | `0x8c10c` | 16 → 2 |
| CN P1404 | `0x8c094` | `0x8c0f4` | 16 → 2 |

These file offsets identify the instructions in the inspected factory images.
The installer searches the current library for a matching pair of signatures on every eligible train.
One rule covers all rows. It checks that both sites belong to `dio::OmxVideoImpl::initialize`
and resolves the ARM calls through the ELF procedure linkage table. This verifies the render
and decoder callees even when the linker changes their relative displacements.
Missing, ambiguous, corrupt or partly patched signatures produce no output.
An entirely patched file returns the existing patcher's status 3.

The M.I.B. installer uses MicroPython with an 8 MB heap, saves
`libairplay.so.carplay-stock` once, then activates a same-directory temporary
file by rename. Uninstall restores that backup. Reinstall keeps the original
backup. Existing processes retain their old mapping; a new CarPlay/DIO process
must load the replacement library.

On the US/ER/JP layout the runtime module validates both complete depth-2 signatures and reports
`queue depth 2 already installed` without attempting `mprotect`. Mixed depths
or corrupt instructions are refused. Runtime patching remains a fallback for
compatible mappings that permit writes; it is not the deployment mechanism
on this physical HU. CN receives the on-disk patch when the installer runs and uses
the new depths the next time the library loads. The CN changes have been verified on factory files.

```mermaid
flowchart LR
    accTitle: Decoder Queue Patch Activation
    accDescr: The installer validates and patches the unit library on disk. The next DIO process maps it and the hook verifies both queue depths without changing page protections.
    unit_library[Unit library] --> signature_gate{Both signatures unique?}
    signature_gate -->|No| unchanged[Leave file unchanged]
    signature_gate -->|Yes| backup[Keep original backup]
    backup --> replace_file[Replace two immediate bytes]
    replace_file --> new_dio[Next DIO loads library]
    new_dio --> verify_depth[Hook verifies depth 2]
```

## 🧪 Validation and limits

`tests/decoder_optimize_hook_test.c` covers explicit library scope, unreadable
memory, foreign ELF images, corrupt code, both mixed-depth directions,
protection failures and idempotent verification with protection writes denied.
It runs with logging disabled and with the production logger enabled.
`scripts/test_binpatch.sh` checks CPython and MicroPython on real US/EU/CN
firmware, exact two-byte changes, duplicates, corruption and partial patches.
`scripts/test_install_e2e.sh` checks install, reinstall and original restoration.

This reduces buffering in the stock main-screen decoder. AltScreen uses its
own decoder/render path. The patch does not command the iPhone encoder to
send 30 FPS and does not prove that the phone selected the Maps-30 profile.
A subsequent physical session confirmed activation and measured AltScreen
arrival near 30 FPS; see [wired performance measurements](WIRED_PERFORMANCE_2026-10-21.md).
The sessions had different workloads, so causal attribution and long-term
stability still need controlled validation.
