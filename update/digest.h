#ifndef UPDATE_DIGEST_H
#define UPDATE_DIGEST_H

#include <sys/types.h>
#include <stddef.h>

void digest_bytes(const void *p, size_t n, char out[65]);
int digest_fd(int fd, off_t offset, size_t n, char out[65]);

#endif
