# Wi-Fi throughput and latency with stock and modified SDIO

## 📶 Head-unit comparison with the same Wi-Fi driver

The October 23, 2026 test used Wi-Fi driver `47a370bc` on channel 1. Each phase ran twice without experimental PF QoS. Run A used the SDIO patch. Run B used stock SDIO after a reboot. Both used the same patched Wi-Fi driver.

| Metric | A: SDIO patched | B: SDIO stock, selected |
| --- | --- | --- |
| TCP Mac → Head unit, Mbps | 27.1–31.1 | 44.7–46.6 |
| TCP Head unit → Mac, Mbps | 23.4–26.0 | 34.9–35.6 |
| UDP target 30, received Mbps | 28.9 / 29.3 | 29.5 / 29.4 |
| UDP target 30, losses | 28 / 157376 | 0 / 159332 |
| Ping p95 with UDP30, ms | 62.277 / 98.624 | 17.864 / 20.384 |
| UDP target 45, received Mbps | 38.5 / 41.6 | 43.8 / 43.8 |
| UDP target 45, losses | 81 / 145317 | 0 / 158547 |
| Ping p95 with UDP45, ms | 137.748 / 185.383 | 37.156 / 32.128 |
| Ping p95 idle, ms | 51.028 / 49.728 | 8.735 / 7.036 |

In A, the sender actually offered around 39.2/42.2 Mbps instead of 45 and received 4049/1799 local ENOBUFS. In B, the actual offer was around 44.4 Mbps, ENOBUFS = 0. In B, a total of **0 losses out of 317,879 UDP packets**, but the maximum RTT of one UDP45 phase reached 130.874 ms: p95 is not the maximum.

The SDIO and io-pkt PID in B remained unchanged between phases; BT was active, AP was active, and four PF profiles did not change. After the test, temporary receivers/listeners were removed. These checks do not replace a long moving test with competing clients.

## 🧪 Causality and CPU

Reboots, background, and radio environment were not fully equalized; A2 was not performed at the owner's request. Therefore, the correct conclusion is that the selected configuration showed the best practical result in these runs, not a proven causal improvement from one change. The SDIO-patch had 0 suppressed events; the mechanism of its alleged regression is not established.

In B, the SDIO CPU during UDP45 was 32.8–34.4%, io-pkt 37.8–40.2%; idle was approximately 1.2% and 3.0%. These are **percentages of one core**, with a four-core sum limit of 400%. CPU was not uniformly lower than A, so a general CPU reduction cannot be claimed.

The previously saved CarPlay load included AltScreen with a target frequency of 30 FPS in motion, main screen in motion, and 5.1 playback: DIO 39.4%, AltScreen 11.4%, Maneuver 8.5%, MCD 10.0%, and video encoder 13.7% on the same single-core scale. This is a historical snapshot from a discussion; it lacks a comparable stock control or new raw measurements. It cannot be used as evidence of the percentage acceleration from the current package.

## 📚 Previous Peak and Sources

On 2026-10-22 with stock SDIO and old Wi-Fi `ff67efd8`, TCP achieved 45.7–46.1 Mbps and UDP 43.5–44.0 Mbps without losses (0/250398). This driver was later rejected due to ABBA-deadlock. A peak around 45 Mbps was achievable earlier; it is not worth using an unsafe old build just for it.

[Summary of Evidence](evidence/measurements.json) contains source paths, SHA of local reports, and actual values. Full local captures in the ignored `build/` directory are not needed for reading this table; the summary is stored with the documentation. Models and QNX tests verify functional correctness, not physical maximum speed.
