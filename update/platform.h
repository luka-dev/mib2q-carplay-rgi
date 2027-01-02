#ifndef UPDATE_PLATFORM_H
#define UPDATE_PLATFORM_H

#include <sys/types.h>
#include <stdint.h>
#include <stddef.h>

struct settings {
    const char *dir, *web, *jar, *renderer, *atlas, *key, *card[2];
    int port;
};

uint64_t clock_ms(void);
int random_hex(char *out, size_t n);
int random_pin(char pin[7]);
int endpoint(char ip[16], unsigned *index);
int identity(const struct settings *s, char profile[65], unsigned char key[32]);
int atlas_hash(const struct settings *s, char hash[65]);
int configure(struct settings *s, int argc, char **argv);
int serve(const struct settings *s);

#endif
