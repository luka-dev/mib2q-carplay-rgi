# Compatibility and Common Questions

*Is my car supported, what to do when it is not on the list, and answers to the questions that come back most often in the issues. The list of supported firmware is in the [README](../../README.md#requirements).*

---

## 🚗 Is my car compatible?

The firmware train decides, not the model or the year. Early cars of a supported model can have a different MMI. Read the train under **Version information** in the MMI or in the Red Engineering Menu, for example `MHI2Q_ER_AUG22_P5092`.

| Your train or equipment | Supported? | What to do |
| --- | --- | --- |
| `MHI2Q_…`, listed in the [README](../../README.md#requirements) | Yes | [Install](../../README.md#install-with-mib) |
| `MHI2Q_…`, not listed | Not as it is | [Update the MMI first](#older-firmware) |
| `MHI2_…`, without the **Q** | No, different hardware and CarPlay software | See the separate community projects [mhi2-au37x-carplay](https://github.com/chefranov/mhi2-au37x-carplay) and [mib2high-carplay-rgi](https://github.com/edzenis/mib2high-carplay-rgi). They are not tested or maintained here |
| `MH2P_…`, `MHI3_…` | No, different hardware | MH2P is not planned for now ([#28](https://github.com/luka-dev/mib2q-carplay-rgi/issues/28)) |
| Volkswagen, Škoda, SEAT, Porsche, Bentley | No | The mod patches the Audi MMI and the installer checks for an Audi MHI2Q ID |

Reports in the issues come mostly from the A4 and A5 (B9), Q5 (FY) and Q7 (4M) families.

### Do I need the Virtual Cockpit?

For the map and the turn arrows behind the wheel, yes. This project is developed and tested on cars with a Virtual Cockpit.

Cars with analogue dials are not a tested configuration. One owner reports an install on such a car ([#150](https://github.com/luka-dev/mib2q-carplay-rgi/issues/150)), and a [separate fork](https://github.com/waterfalldev/mib2q-carplay-enhanced-nonfpk) targets them. Support in this repository is discussed in [#12](https://github.com/luka-dev/mib2q-carplay-rgi/issues/12).

### Do I need to update the Virtual Cockpit?

There is no known minimum version for the turn arrows. They work on an older cluster software (build 1290) in [#118](https://github.com/luka-dev/mib2q-carplay-rgi/issues/118).

### Do I need the factory CarPlay option or a CarPlay USB port?

Audi Smartphone Interface must be enabled on the MMI. The USB port can be charge-only, which gives wireless CarPlay without the cable. See [Charge-only USB](../../README.md#charge-only-usb).

<a id="older-firmware"></a>

## ⬆️ My firmware is older than the listed ones

Update the MMI to a listed train of the same region, then install. The Java patch is built for the listed trains. On an older one the MMI can stay on the Audi logo, as happened on `P4246` in [#50](https://github.com/luka-dev/mib2q-carplay-rgi/issues/50) and on `P4212` in [#64](https://github.com/luka-dev/mib2q-carplay-rgi/issues/64).

| From | To | Owner's report |
| --- | --- | --- |
| `MHI2Q_US_AUG22_P4246` (MU1320) | `MHI2Q_US_AUG22_P5087` (MU1316) | [#102](https://github.com/luka-dev/mib2q-carplay-rgi/issues/102), 2018 A5 Sportback |
| `MHI2Q_US_AUG22_P3639` | `MHI2Q_US_AUG22_P5087` (MU1316) | [#60](https://github.com/luka-dev/mib2q-carplay-rgi/issues/60), 2018 S5 |
| `MHI2Q_ER_AUG22_P4212` (MU1177) | `MHI2Q_ER_AUG22_P5092` (MU1329) | [#118](https://github.com/luka-dev/mib2q-carplay-rgi/issues/118), 2018 A4 |

These are reports from owners, not a procedure tested by the project. A firmware update can fail, so keep a stable power supply connected and make an M.I.B. backup first. If this mod is already installed, [uninstall it](../../README.md#uninstall) before the update.

**"Downgrades detected that are not selected for downloading".** In #102 this appears when going from P4246 to P5087. Two parts of the RCC (the second processor of the MMI) have a higher number in P4246 than in P5087, while the main software is an upgrade. The owner pressed **Resume** and the update finished with the RCC marked `NOK`. The MMI, the map, the arrows and the media worked afterwards.

## 🧹 "Another CarPlay mod is installed"

The installer stops before installing payload files when it finds files of MIBSI, CarPlay-AltScreen or mibr, because two mods cannot share the cluster and the CarPlay configuration.

1. Remove the other mod with its own uninstaller, then run this installer again. That was enough in [#53](https://github.com/luka-dev/mib2q-carplay-rgi/issues/53).
2. If the message is still there, the uninstaller left files behind. The maintainer recommends reinstalling the stock firmware ([#83](https://github.com/luka-dev/mib2q-carplay-rgi/issues/83), [#80](https://github.com/luka-dev/mib2q-carplay-rgi/issues/80)). It can also remove M.I.B. and its patches; if so, install M.I.B. again before this mod.

Running the installer a second time during the same boot proceeds despite the warning because a RAM marker was set. Do not use that to get around leftovers: in [#191](https://github.com/luka-dev/mib2q-carplay-rgi/issues/191) wireless CarPlay, the sound through an adapter and the cluster map then all failed.

## 🔌 Wireless adapters (dongles)

The mod has its own [wireless CarPlay](../../README.md#wireless-carplay), so an adapter is not needed. The MMI sees an adapter as an iPhone and cannot correct what it does. Known effects:

| With an adapter | What helps |
| --- | --- |
| Music plays on the iPhone instead of the car | Update to the 12-06 release or later and turn off **CarPlay settings → Audio → Spatial Audio**, then reconnect |
| The map is cut off, off-centre or cannot be zoomed in the small view | Test with the cable. If the cable works, the adapter is the cause ([#59](https://github.com/luka-dev/mib2q-carplay-rgi/issues/59), [#116](https://github.com/luka-dev/mib2q-carplay-rgi/issues/116)) |

**Why Spatial Audio matters.** With it on, the mod offers the phone a separate buffered music stream that several adapters cannot relay. In the 11-04 release the menu switch did not remove that stream, and only `AUDIO_SPATIAL=0` in the startup files brought the sound back ([#43](https://github.com/luka-dev/mib2q-carplay-rgi/issues/43#issuecomment-7196247081), [#100](https://github.com/luka-dev/mib2q-carplay-rgi/issues/100), [#120](https://github.com/luka-dev/mib2q-carplay-rgi/issues/120)). Since 12-06, turning off **Spatial Audio** in the menu disables that stream (and leaves **UpMix** separately configurable). If you override it manually in `/mnt/app/root/hooks/carplay.env` instead of the menu, place `export AUDIO_SPATIAL=0` and `export AUDIO_SPATIAL_ATMOS=0` **after** the `AUDIO_AMP_MODE` profile block (on `external_512` both flags enable the buffered stream), and note that every install replaces `carplay.env`.

Before reporting a problem, unplug the adapter and try again with the built-in wireless connection or the cable.

## 🗺️ Navigation

**Which apps work behind the wheel?** The map and the turn arrows are two separate feeds, and each app decides what it sends.

| App | Turn arrows in the cluster and HUD |
| --- | --- |
| Apple Maps, Google Maps | Yes |
| AMap (Gaode) | Yes, with guidance enabled in the app |
| Baidu Maps, Yandex Maps | Yes, since the 12-06 release ([#92](https://github.com/luka-dev/mib2q-carplay-rgi/issues/92)). At roundabouts, owners of test builds still saw a straight arrow, and nobody has confirmed the final fix |
| Waze | No. The versions tested do not send turn data, and ignore the zoom roller |

An app that does not offer a map for the instrument cluster cannot be shown there, and the mod cannot add it. Details are in [Third-party Nav Apps](../cluster-and-rgi/THIRD_PARTY_NAV_APPS.md).

**Can the cluster show the speed limit of the phone's app?** Not as a value the car can use: no numeric speed limit was found in the data that iOS sends. See [CarPlay Speed Limit](../cluster-and-rgi/CARPLAY_SPEED_LIMIT.md).

**Audi navigation shows no arrows while the iPhone is connected.** Up to the 12-19 release, with **Route Guidance** on, the car's own guidance is held back for as long as CarPlay is connected, even when the phone has no route. Turn off **CarPlay settings → Cluster & Navigation → Route Guidance** to give the arrows back to Audi navigation. Later builds hold it back only while the phone has a route ([#115](https://github.com/luka-dev/mib2q-carplay-rgi/issues/115)): the cluster then shows Audi's map and arrows until Audi's guidance ends or the phone starts a route.

**The arrival time goes away by itself.** After **OK** on the left roller, the arrival time stays for 20 seconds, then the road information comes back. This is intended. A setting for it is requested in [#186](https://github.com/luka-dev/mib2q-carplay-rgi/issues/186).

## 🤖 Android Auto

This project covers CarPlay. The current releases add nothing to Android Auto.
