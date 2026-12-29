#ifndef UPDATE_PACKAGE_H
#define UPDATE_PACKAGE_H

#include "transaction.h"

struct plan {
    char target[65], hash[65], archive[65];
    off_t offset;
};

int package_check(int fd, size_t bytes, const unsigned char public_key[32],
                  const char profile[65], const struct tx_state *base, struct plan *plan);

#endif
