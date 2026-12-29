#ifndef UPDATE_MANAGER_H
#define UPDATE_MANAGER_H

#include "platform.h"

struct manager;
struct manager *manager_start(const struct settings *s);
void manager_tick(struct manager *m);
void manager_stop(struct manager *m);
int manager_request(struct manager *m, char *line, char *reply, size_t max);

#endif
