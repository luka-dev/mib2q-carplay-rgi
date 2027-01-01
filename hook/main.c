/* CarPlay Hook Library - the module table.
 *
 * This is the whole wiring of the hook.  The framework never names a module;
 * it registers whatever stands here, in this order, at the first real Cinemo
 * boundary, and tears it down in reverse from its destructor.  What each
 * module wants from Identify, iAP2 messages, the raw transport, AirPlay SETUP,
 * /info and TearDown is declared in its own hook_module_def_t, next to the
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 * code that implements it. */

#include "framework/hook_framework.h"
#ifdef HOOK_TOUCH_CURSOR
#include "touch_cursor/pinch.h"
#include "touch_cursor/cursor_overlay.h"
#endif

#include "routeguidance/rgd_hook.h"
#include "coverart/coverart_hook.h"
#include "applinks/applinks_hook.h"
#include "altscreen/altscreen_hook.h"
#include "telephony/tel_hook.h"
#include "vehicle/vehicle_hook.h"
#include "destination/dest_hook.h"
#include "media/media_nav_hook.h"
#include "media/seek_hook.h"
#include "media/music_app_hook.h"
#include "decoder_optimize/decoder_optimize_hook.h"
#include "wireless/wireless_hook.h"
#include "audio/audio_hook.h"

const hook_module_def_t* const hook_module_table[] = {
    &wireless_module_def,
    &rgd_module_def,
    &coverart_module_def,
    &applinks_module_def,
    &altscreen_module_def,
    &tel_module_def,
    &vehicle_module_def,
    &dest_module_def,
    &media_nav_module_def,
    &seek_module_def,
    &music_app_module_def,
#ifdef HOOK_TOUCH_CURSOR
    &cursor_pinch_module,
    &cursor_overlay_module,
#endif
    &decoder_optimize_module_def,
    &audio_module_def,
    &upmix_level_module_def,
};

const size_t hook_module_table_count =
    sizeof(hook_module_table) / sizeof(hook_module_table[0]);
