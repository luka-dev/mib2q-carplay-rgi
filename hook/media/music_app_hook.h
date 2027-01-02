/*
 * Music app - which app the iPhone's Play button would start, and a way to start
 * the Music app whatever that is.
 *
 * Play goes to the Now Playing app, and that may be a voice message the driver has
 * just recorded or heard.  Java gets the app and its kind (EVT_PLAYBACK_APP) and
 * decides.  CMD_MUSIC_START asks the Music app to play on: iAP2 0x4C06
 * PlayMediaLibraryCurrentSelection.  It names a media library, so the first use asks
 * for the list (0x4C00) and the answer (0x4C01) sends it.  Usable only when the
 * accepted Identification declares 0x4C06 (the wireless daemon's does, on the Wi-Fi
 * link).  Nothing is sent unless Java asks.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#ifndef CARPLAY_MUSIC_APP_HOOK_H
#define CARPLAY_MUSIC_APP_HOOK_H

#include "../framework/hook_framework.h"

extern const hook_module_def_t music_app_module_def;

#endif /* CARPLAY_MUSIC_APP_HOOK_H */
