#ifndef CARPLAY_CURSOR_PINCH_H
#define CARPLAY_CURSOR_PINCH_H
#include "../framework/hook_framework.h"
#include <stddef.h>

extern const hook_module_def_t cursor_pinch_module;
void cursor_pinch_prepare(void *session);
void cursor_pinch_tick(void);

typedef int (*cursor_pinch_hid_post_fn)(void *, const void *, size_t);
int cursor_pinch_intercept_post(void *hid_device, const void *report, size_t report_len,
                                cursor_pinch_hid_post_fn real_post);
#endif
