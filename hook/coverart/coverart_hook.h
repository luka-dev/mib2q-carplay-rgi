/*
 * CarPlay Cover Art Hook Module
 *
 * Reassembles artwork from the stock Cinemo NmeTransport::Recv stream,
 * decodes JPEG/PNG off the iAP2 receive thread, resizes to 256x256, and
 * notifies Java over the bus.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#ifndef COVERART_HOOK_H
#define COVERART_HOOK_H

#include "../framework/hook_framework.h"

/* Registered by the framework from hook_module_table (hook/main.c).  Neither
 * lifecycle entry is an LD_PRELOAD constructor: the receive tap goes live only
 * after the first real Cinemo call enters hook_framework_init(). */
extern const hook_module_def_t coverart_module_def;
void coverart_wireless_file(const uint8_t *,size_t);

typedef void (*coverart_typed_file_cb_t)(uint8_t file_id, uint16_t setup_type,
                                         const uint8_t *meta, size_t meta_len,
                                         const uint8_t *data, size_t len,
                                         void *ctx);
void coverart_set_typed_file_cb(coverart_typed_file_cb_t cb, void *ctx);

#endif /* COVERART_HOOK_H */
