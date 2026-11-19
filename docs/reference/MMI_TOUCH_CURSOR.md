# MMI touch cursor for MU1316

This experimental wired build targets MHI2Q_US_AUG22_P5087_MU1316 with the 1024 × 480 main screen and 1024-unit MMI touch wheel. Build the matching Java and QNX components with the commands below. Both write to `build/touch-cursor/`. The default build still uses the existing pad-to-focus controller.

```sh
bash scripts/build_java.sh --touch-cursor
bash scripts/build_hook.sh --touch-cursor
bash scripts/test_touch_cursor.sh
```

The native build uses the audio sources in the checkout. The November 18 evaluation binaries use the November 17 wired audio sources from `76fb4829`. Before adding the cursor, a control build from that revision matched the wired vocal-attack ZIP's native `.text` and `.rodata` byte for byte.

### Input and rendering

A build-time edit of three MU1316 VirtualButton call sites preserves the HMI TouchEvent before the virtual button model drops finger count, palm state and finger separation. Other models and terminals forward to their original listeners. The candidate advertises a high-fidelity touchscreen when the wheel and display match. It draws the ring on the TerminalMode screen's EAL root. The central knob still sends stock rotary and select events.

One finger moves the ring. A short tap sends a touchscreen press and release at its displayed coordinates. With the two-contact device ready, Java sends both positions as soon as the panel reports their separation. It reconstructs the points from the centre, distance and angle using the MU1316 diagnostic geometry, and keeps their HID slots continuous across angle wrap. The cursor ring hides during the gesture. The iPhone app interprets the entire two-contact stream. If the device is unavailable at touch-down, dragging uses the single-contact DSI path for that gesture. The hardware tap event and raw pad release produce one click, with touch-up scheduled 45 ms after touch-down. Cursor redraws use the latest position and are limited to one movement update per 16 ms. The cursor fades after release and grows when fresh speed telemetry exceeds approximately 3 km/h. Dock attraction uses provisional left- or right-side app positions in this viewport.

MU1316 dio_manager sends single-contact touchscreen reports. For pinch the candidate registers another virtual HID with the stock touchscreen's displayUUID before the phone reads the display information. The descriptor comes from the firmware's HIDMultiTouchScreenCreateDescriptor. Two fixed slots each carry a contact flag and little-endian X/Y. Java sends pinch state over the existing CarPlay bus, scoped by the native device token. Teardown and input expiry release active contacts.

### Validation

Set `MU1316_AIRPLAY` to the stock `extracted/app/eso/lib/libairplay.so` when running the test script to also execute the firmware's descriptor and report builders under Unicorn. The other checks cover the gesture state machine, the native report path, the existing focus controller and Java linkage against MU1316.

Physical acceptance remains open. On the parked car, compare the ring centre and a tap near each corner, the dock and a CarPlay banner. In Apple Maps try panning and pinching at the same location. Verify the knob takes over, an Audi parking popup cancels input, and reconnecting starts without a held contact. Record the iOS version and whether the native registration log appears. The host tests do not measure visible latency, physical alignment or iOS gesture recognition.
