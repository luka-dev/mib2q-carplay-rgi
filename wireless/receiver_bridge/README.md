# dio receiver bridge: offline QNX build and QEMU verification

_Documentation entry point; implementation files remain in this directory._

---

The maintained documentation is in [Receiver Bridge](../../docs/wireless-carplay/RECEIVER_BRIDGE.md).

Production no longer ships `libdio_receiver_bridge.so`: `scripts/build_hook_wireless.sh`
compiles these sources into `libcarplay_hook.so` through `hook/wireless/dio_bridge_*.c`
(`MHI2Q_BRIDGE_UNIFIED_HOOK`, see `bridge_build.h`). `build_offline.py` remains for
standalone lab and QEMU objects only.
