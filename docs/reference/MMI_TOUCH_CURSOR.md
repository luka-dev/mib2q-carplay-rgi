# MMI touch cursor for CarPlay

The Audi B9 MMI Navigation Plus controller has a touchpad on top of the rotary knob.
In **Cursor** mode, a finger on that surface moves a ring across the central CarPlay
display. The open ring leaves the target visible, a coloured highlight follows
movement, and the ring contracts when you press the knob. [Watch the keyboard demo (MP4)](../../assets/gallery/mmi_touch_cursor_keyboard.mp4).

## Using the controller

| Action | What happens on screen |
| --- | --- |
| Slide one finger | The ring appears and follows your finger. At a given speed setting, the same finger travel moves the pointer the same distance. |
| Press the knob with the ring visible | Clicks the item under the ring. |
| Place two fingers on the pad and slide them together | Drags from the cursor position. Use this to pan a map, scroll a list or move between pages. Lift your fingers to finish. |
| Pinch two fingers together or spread them apart | Zooms out or in around the cursor in apps that support pinch gestures. This uses the receiver’s two-contact input. |
| Turn the knob | Hides the ring and returns control to CarPlay’s rotary selection. Sliding a finger brings the pointer back. |

The ring also fades after inactivity. A light touch on the knob leaves a hidden
cursor asleep, so you can rest your finger there and press to select the item
already highlighted by CarPlay.

Under **Controls** in **CarPlay settings**, **Touchpad Mode** defaults to **Cursor**.
Choose **D-pad** for directional swipes between items. **Cursor Speed** offers
**Very Slow**, **Slow**, **Normal** (default) and **Fast**. Both settings apply immediately.
[How to open CarPlay settings](../../README.md#mmi-settings) · [NAV/MAP, MEDIA, TEL and RADIO shortcuts](../../README.md#navmap-media-tel-and-radio).

## Hardware and implementation

The reference unit is `MHI2Q_US_AUG22_P5087_MU1316` with the Audi B9 circular
touchwheel (`8W0 919 614`). At startup the controller checks for a touchpad with
1024 × 1024 logical coordinates, a 1024 × 480 central display, a non-touchscreen
configuration and a non-G24 cluster. [Controller startup and input routing](../../java_patch/com/luka/carplay/input/CursorPad.java).

The Java gesture code maps finger travel to pointer movement, holds the click position
steady as the knob is pressed, and distinguishes a two-finger swipe from a change in
finger spacing. Single-contact actions use the CarPlay DSI input. Pinch uses the
native HID transport when it reports ready. [Gesture recognition](../../java_patch/com/luka/carplay/input/PadGestures.java) · [Multitouch transport](../../hook/touch_cursor/pinch.c).

The native QNX Screen overlay draws the ring on the head unit. DisplayManager places it
between the CarPlay video and the Audi HMI so system pop-ups appear above it. Cursor
input requires the overlay to be ready. [Cursor renderer](../../hook/touch_cursor/cursor_overlay.c) · [Display composition](../../java_patch/de/audi/tghu/fwhmi/DisplayManagerMIB2High.java).

## Build and verification

The standard Java and native builds include the touch cursor. For MU1316 the
Java patch is `build/carplay_hook.jar` and the native hook is
`build/wireless/libcarplay_hook.so`. To check the cursor separately with the wired development hook, run the following commands.

```sh
bash scripts/build_java.sh
QNX_TOOLCHAIN_VARIANT=8.5 bash scripts/build_hook.sh
bash scripts/test_touch_cursor.sh
```

The test script covers gesture recognition, knob presses and drags, D-pad navigation,
the cursor renderer, the multitouch reports and linkage against the MU1316 stock
classes. Set `MU1316_AIRPLAY` to the firmware library to include its HID ABI check.
[Cursor test script](../../scripts/test_touch_cursor.sh).

For interactive testing, run `bash tests/carplay_lab/mhi2q/lab.sh live` and use
the circular B9 touchwheel in the viewer to try pointer movement, knob clicks and
two-finger gestures. [Lab viewer](../../tests/carplay_lab/mhi2q/live_viewer.py).
