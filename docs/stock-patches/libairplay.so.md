# libairplay.so: video decoder queues

## 📦 Selected Patch

In `/mnt/app/eso/lib/libairplay.so`, the patch sets the queue depth to 2 for both the video feed and the main screen output for CarPlay. The factory depth for US P5087, ER P5092, and JP P1017 is 4, while for CN K1004 and P1404 it is 16.

| P5087/MU1316 | Value |
| --- | --- |
| Size | 763420 bytes, unchanged |
| File offsets | `0x8c694`, `0x8c6f4` |
| Change | At each point `04` → `02` |
| SHA stock | `01c116b1674215daa0602d556a6d9b2eb48c2113ca294ea1f5d58787e3f656f2` |
| SHA patched | `a527b77800f690a33a8856e79e7f9d5a89143bfdd7108903837a444976be25b6` |

## 🔧 Mechanism and Installation

One rule locates the two queue-depth instructions inside `dio::OmxVideoImpl::initialize` and verifies their ARM call targets through the ELF procedure linkage table. It accepts the matched factory pair or an already-patched pair. On the two CN builds, both immediates change from `10` to `02`. [Patcher](../../deploy/binpatch/binpatch.py) · [Verified library offsets](../altscreen-and-video/DECODER_QUEUE_PATCH.md#-installed-behavior)

The `patch_airplay_decoder` installer saves `.carplay-stock`, writes a temporary file, and replaces the path via rename. An already patched file returns code 3 without a new result; a partial patch, duplicate signature, and unknown binary return failure. For application, a new library load by the process is required: the current mapping of the old inode does not change.

## 🧪 Testing and Limits

`bash scripts/test_binpatch.sh` checks signatures, duplicates, partially modified files, and exact changes. [P5087 byte-level reference](evidence/binary-patches.json) records the results. [decoder_optimize](../../hook/decoder_optimize/decoder_optimize_hook.c) contains guarded runtime attempts of the same two modifications. QNX may refuse `mprotect` on shared text, so a disk patch is chosen. This is one effect; it cannot be counted as an independent acceleration twice.

The observed AltScreen rate of 15-27 FPS could have been due to the Maps policy on iPhone even when the frame was processed faster than frame time. [Maps 30 FPS profile](../altscreen-and-video/MAPS_30FPS_PROFILE.md) addresses this policy separately. A queue size of 2 by itself does not guarantee 30 FPS.
