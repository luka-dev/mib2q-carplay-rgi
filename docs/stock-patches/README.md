# Stock component patches

The installer modifies the firmware files already present on the head unit. The hashes below identify reference builds used for reproduction. Wireless CarPlay also checks the receiver, Bluetooth stack and SI independently. [Wireless compatibility](../wireless-carplay/README.md#firmware-compatibility)

| Component | Change | Reference |
| --- | --- | --- |
| Marvell Wi-Fi driver | RX reorder timers and TX wakeups | [Wi-Fi driver](devnp-mrvl_wlan-sdiorm.so.md) |
| AirPlay receiver | Set both main-screen decoder queues to depth 2 | [Decoder queues](libairplay.so.md) |
| Qualcomm audio driver | Six-channel media, 48 kHz navigation, 24 kHz voice and calls | [PCM, DMA and CSD](deva-ctrl-qc.so.md) |
| Smartphone Integrator | Preserve direction on USB rearm | [USB rearm](smartphone_integrator.md) |
| MCD | Limit directory rescans and lower scan priority | [Media scanning](mcd.md) |
| Display manager | Correct alpha blending for the cursor and translucent overlays | [MMI touch cursor](../reference/MMI_TOUCH_CURSOR.md) |
| SDIO and io-pkt | Use the stock transport and network stack | [Experiments and decisions](REJECTED_CONCEPTS.md) |
| PF | Widen the wired CarPlay port range and configure the local AP for wireless builds | [Configuration and hook libraries](CONFIGURATION_AND_HOOKS.md) |

```mermaid
flowchart TB
    accTitle: CarPlay installation components
    accDescr: The installer patches recognized stock components, updates firewall rules and adds the project libraries. The factory SDIO and io-pkt binaries remain in use.
    installer["Installer"] --> patches["Wi-Fi, AirPlay, audio driver, display manager, SI and MCD"]
    installer --> firewall["Wired and wireless firewall profiles"]
    installer --> libraries["CarPlay hook and APAC decoder"]
    patches --> network["Factory SDIO and io-pkt"]
```

## Vehicle measurements

With the reference Wi-Fi driver and stock SDIO, the October bench measured **44.7–46.6 Mbps from Mac to HU** and **34.9–35.6 Mbps from HU to Mac**. Four UDP phases at targets of 30 and 45 Mbps recorded zero losses in 317,879 packets. Both configurations in this comparison used the same Wi-Fi driver. CPU figures use one core as 100%. [Measurements and test conditions](PERFORMANCE.md)

## 🔧 Sources and Reproduction

| Task | Source |
| --- | --- |
| Exact bytes, SHA, and offsets of three small patches and deva | [Catalog](evidence/binary-patches.json) |
| Wi-Fi: full list of points, build, SHA | [Build receipt](../../deploy/wifi/runtime/build-receipt.json) |
| Wi-Fi code and data used by the installer | [Payload manifest](../../deploy/wifi/runtime/payload_manifest.json) |
| SI, AirPlay, MCD | [binpatch.py](../../deploy/binpatch/binpatch.py) |
| Installation and handling of legacy SDIO/PF packages | [Installer](../../install_MoreIncredibleBash/mod/custom.sh) |
| Historical network package verification | [Network patcher](../../scripts/network_patcher.py) |

The [rejected experiments](REJECTED_CONCEPTS.md) document why the project retained stock SDIO and discarded the intermediate Wi-Fi revisions.

## ✅ Post-Consolidation Verification

[Historical local verification](evidence/cleanup-validation.json) (the saved report refers to the previous artifacts, including the old deva `398e7213`, not the current `e2216037`): exact reproduction of Wi-Fi and deva, TX 28/28, RX 12/12, Wi-Fi installer 49 cases, network patcher 10 tests. Signature patches for CPython/MicroPython and references to new documents were verified; both Mermaid diagrams were successfully rendered. No additional head unit measurements were performed during this cleanup.

On October 29, running `deploy/deva-ctrl-qc/build_final.py` on `deva-ctrl-qc.so.stock` reproduced the reference file byte for byte (SHA-256 `e2216037dcecf00040e69aaf84d7c9e3e390ac583849ab7b62f308eed2432b99`).
