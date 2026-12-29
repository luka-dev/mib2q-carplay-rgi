# Android Auto Guidance

With an Android Auto phone, the turn, distance and lanes of the phone's navigation go through the same path as CarPlay route guidance: `RouteGuidance`, `BAPBridge`, the maneuver renderer and the HUD. The code is in `java_patch/com/luka/carplay/aa/`.

It is off by default. The head unit reads `/mnt/app/root/android_auto.on` once, at start. Without that file Android Auto stays stock.

## 🔀 Path

| Step | Where |
| --- | --- |
| A phone goes ACTIVATING or ACTIVE | `AaBridge` calls `CarPlayApp.onActivateAndroidAuto()` |
| The phone sends its next turn | stock DSI event → `AaBridge` → `AaRgState` |
| `AaRgState` writes the text frame an iPhone session produces | `CarplayBus.injectLocal(EVT_RGD_UPDATE)` → `RouteGuidance` |
| Lanes | `/tmp/aa_lanes`, when an Android Auto hook writes it. The stock event has none |
| The phone leaves | route end frame, then `CarPlayApp.onDeactivateAndroidAuto()` |

`gal` sends next-turn data only to a subscriber, and the stock HMI does not subscribe. `AaBridge.subscribeNavigation()` does it.

One phone owns the modules at a time. `CarPlayApp.isActive()` means a CarPlay session; an Android Auto session is `isAndroidAutoActive()`. Android Auto runs the altScreen and route guidance modules only. The others talk to the CarPlay hook.

The phone sends no map on this path. The cluster keeps the stock map and shows the maneuver on top of it (context 82, see [Cluster Contexts](CLUSTER_CONTEXTS.md)). Without a route it stays on context 74.

When Android Auto navigates, stock tells the Virtual Cockpit to leave its map view. `VcMapViewGate` holds that message back while one of our contexts is shown, and sends the stock value again when it is left.

## 📱 What Google Maps sends

| Event | Handling |
| --- | --- |
| `depart`, 0 m, at connect, without a route | Held until a distance above 0 or projected navigation focus |
| `depart toward X`, 0 m, half a second before the next turn | Held. The next turn replaces it |
| A turn before its first distance | Shown without a distance. The previous one is not replayed |
| A roundabout exit number without an angle | Angle estimated from the exit number and the driving side |
| `valid` = 2, or native navigation focus | Route end |
| Nothing for 15 minutes | Route end |

Current road, destination, remaining distance and arrival time are not in the Android Auto DSI, so those fields stay empty.

## 🧩 Stock classes

`tools/java/AndroidAutoPatch.java` adds one call at the end of two stock constructors, `AndroidAuto2ListenerDistributor` and `AndroidAuto2NavHandler`. It checks the SHA-256 of both classes first and stops the build on another one.

| Firmware | Both classes | Android Auto guidance |
| --- | --- | --- |
| US MU1316, EU MU1329 | patched | yes, with `android_auto.on` |
| CN MU1003 | same as US | no, the CN jar is shared with the two below |
| CN MU1301, MU1404 | different | no |

## 🧪 Tests

`scripts/test_java_transports.sh` runs `AaRouteStateTest`, `AaBridgeTest` on the five stock jars and the `android-auto` and `handover` scenarios of `CarPlayAppLifecycleTest`. `scripts/test_route_info.sh` follows Android Auto turns to the HUD output in `RgiDeliveryRecoveryTest`.
