#ifndef CARPLAY_CURSOR_PINCH_H
#define CARPLAY_CURSOR_PINCH_H
#include "../framework/hook_framework.h"

extern const hook_module_def_t cursor_pinch_module;
void cursor_pinch_prepare(void *session);
void cursor_pinch_tick(void);
#endif
