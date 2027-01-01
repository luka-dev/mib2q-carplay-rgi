/*
 * Playback position - tells the iPhone where to play from (iAP2 0x5003
 * SetNowPlayingInformation, parameter 0 ElapsedTime in ms).
 *
 * Usable only when the accepted Identification declares 0x5003 (the wireless
 * daemon does, stock wired dio_manager does not) and the playing app allows it
 * (0x5001 PlaybackAttributes 13, SetElapsedTimeAvailable).  Java learns that
 * from the sticky EVT_SEEK_READY and sends CMD_SEEK_TO.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#ifndef CARPLAY_SEEK_HOOK_H
#define CARPLAY_SEEK_HOOK_H

#include "../framework/hook_framework.h"

extern const hook_module_def_t seek_module_def;

#endif /* CARPLAY_SEEK_HOOK_H */
