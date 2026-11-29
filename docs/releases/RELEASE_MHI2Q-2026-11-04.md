- **Improved altscreen startup animation.**
- **Cleaner cluster map reconnects and disconnects.** Added session-specific renderer readiness checks to prevent premature display of the previous map frame on reconnect. Prevented the loader from being restarted during teardown before returning to the factory map.
- **Better map placement on the Virtual Cockpit.** Refined the visible map area in full, Sport compact and Classic compact views so cards and labels stay clear of the gauges and cluster bars. Compact views now request centered maneuver and arrival cards, with placement refreshed when changing View.
- **Clearer maneuver graphics.** Roundabouts fit better in the small frame, with smoother joins and clearer separation of closely spaced exits. Refined U-turn elevation and contact shadows, and reduced repeated rendering work during transitions.
- **Faster cluster renderer startup.** Reduced connection retry and control-channel delays, and improved H.264 frame scanning.
- **Tracks start without losing their opening.** The audio route now opens while playback is buffering, addressing the first part of a track being cut off. Improved pause, resume and seeking; a paused buffered stream no longer replaces realtime audio with silence.
- **Sound Check and UpMix improvements.** Refined how Sound Check gain reaches the final output-level guard. Improved handling of larger audio blocks and added a fallback if the background scene-analysis worker cannot start.
- **Smoother return to music after calls and Siri.** Audio-focus release is delayed during calls and voice interactions, then ownership is checked again before releasing it, protecting the return to CarPlay music.
- **YouTube Music track skips no longer immediately release audio focus.** A 1.5-second grace period bridges the brief audio-stream shutdown between tracks, reducing source switching and Now Playing blinking. Playback resuming cancels the release; switching the audio source from the MMI remains immediate.
- **Improved calling from Virtual Cockpit Favorites and recent calls.** Formatted phone numbers are handled correctly, and entries supplied with only a contact name are resolved to a number when available.
- **“Surround” is now “Sound processing” (`Sound → Sound effects`).** The switch also controls the separate 3D effect on supported amplifiers, including Bose and B&O Advanced. Surround Level and 3D controls grey out while processing is off, and the previous 3D setting is restored when it is turned back on.
- **CarPlay audio settings keep their saved state during amplifier detection.** Spatial Audio and UpMix stay visible but greyed out until a supported external amplifier is detected. Unsupported configurations keep the controls disabled.
- **Cleaner parking sensor overlay over CarPlay.** Removed the bottom background shadow from the standalone PDC/OPS popup. The factory background returns outside the CarPlay overlay. Thanks to [chefranov](https://github.com/chefranov) for the background swap.
- **USB startup improvements.** Reduced unnecessary cleanup during a clean USB network startup while retaining recovery for stale interfaces. Added connection diagnostics to distinguish an interface that exists from one with an active carrier.

### How to update

No uninstall needed, just install again over the old version:

1. Copy the contents of `install_MoreIncredibleBash/` from the new `install_*.zip` onto the M.I.B. SD card, replacing the old `mod/` folder.
2. Disconnect CarPlay, insert the card and run **GEM → M.I.B. → Advanced Settings → Run Custom Script**.
3. When it prints `DONE`, reboot the head unit.

[All changes since 10-29](https://github.com/luka-dev/mib2q-carplay-rgi/compare/MHI2Q-2026-10-29...MHI2Q-2026-11-04)
