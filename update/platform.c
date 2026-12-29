#include "platform.h"
#include "digest.h"
#include "transaction.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __QNXNTO__
#include <sys/socket.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#endif

#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif

uint64_t clock_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) abort();
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int entropy(void *dst, size_t n)
{
    int fd = open("/dev/urandom", O_RDONLY | O_NONBLOCK);
    if (fd < 0) return -1;
    while (n) {
        ssize_t got = read(fd, dst, n);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) { close(fd); return -1; }
        dst = (unsigned char *)dst + got;
        n -= (size_t)got;
    }
    return close(fd);
}

int random_hex(char *out, size_t n)
{
    unsigned char buf[32];
    static const char digits[] = "0123456789abcdef";
    size_t i;
    if (n > sizeof(buf) || entropy(buf, n)) return -1;
    for (i = 0; i < n; ++i) {
        out[2*i] = digits[buf[i] >> 4];
        out[2*i+1] = digits[buf[i] & 15];
    }
    out[2*n] = 0;
    return 0;
}

int random_pin(char pin[7])
{
    uint32_t value;
    do {
        if (entropy(&value, sizeof(value))) return -1;
    } while (value >= 4294000000U);
    snprintf(pin, 7, "%06u", (unsigned)(value % 1000000));
    return 0;
}

int endpoint(char ip[16], unsigned *index)
{
#ifdef __QNXNTO__
    struct ifaddrs *list = NULL, *ia;
    int count = 0;
    *index = if_nametoindex("uap0");
    if (!*index || getifaddrs(&list) || !list) return -1;
    for (ia = list; ia; ia = ia->ifa_next) {
        const struct sockaddr_in *addr = (const struct sockaddr_in *)ia->ifa_addr;
        if (!ia->ifa_name || strcmp(ia->ifa_name, "uap0") ||
            !(ia->ifa_flags & IFF_UP) || !addr || addr->sin_family != AF_INET) continue;
        if (inet_ntop(AF_INET, &addr->sin_addr, ip, 16)) ++count;
    }
    freeifaddrs(list);
    return count == 1 ? 0 : -1;
#else
    *index = 1;
    strcpy(ip, "127.0.0.1");
    return 0;
#endif
}

/* The trusted provisioning directory is local, independent of removable media. */
static int inspect(const char *path, off_t exact, char *hash, unsigned char *key)
{
    int rc = -1, fd;
    struct stat expected, st;
    if (lstat(path, &expected) || !S_ISREG(expected.st_mode) ||
        expected.st_nlink != 1 || (expected.st_mode & 0022) || expected.st_size <= 0 ||
        expected.st_size > 32*1024*1024 || (exact && expected.st_size != exact)) return -1;
    fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return -1;
    if (!fstat(fd, &st) && st.st_dev == expected.st_dev && st.st_ino == expected.st_ino &&
        st.st_size == expected.st_size && S_ISREG(st.st_mode))
        rc = key ? (read(fd, key, 32) == 32 ? 0 : -1) : digest_fd(fd, 0, (size_t)st.st_size, hash);
    return close(fd) ? -1 : rc;
}

int identity(const struct settings *s, char profile[65], unsigned char key[32])
{
    char pair[129];
    if (inspect(s->key, 32, NULL, key) || inspect(s->jar, 0, pair, NULL) ||
        inspect(s->renderer, 0, pair+64, NULL)) return -1;
    digest_bytes(pair, 128, profile);
    return 0;
}

int atlas_hash(const struct settings *s, char hash[65])
{
    return inspect(s->atlas, TX_BYTES, hash, NULL);
}

#ifdef __QNXNTO__
/* There is no runtime selector for a system destination. Even the separate
 * shadow build can only switch a private copy outside the renderer tree. */
#define ROOT "/mnt/persist/carplay-update-bench"
int configure(struct settings *s, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    if (!getuid() || !geteuid() || !getgid() || !getegid() ||
        getuid() != geteuid() || getgid() != getegid()) return -1;
    s->dir = ROOT;
    s->web = ROOT "/web";
    s->key = ROOT "/public.key";
    s->jar = "/mnt/app/eso/hmi/lsd/jars/carplay_hook.jar";
    s->renderer = "/mnt/app/root/hooks/maneuver_render";
#ifdef UPDATE_PROBE
    s->atlas = "/mnt/app/root/hooks/flag_atlas.rgba";
#else
    s->atlas = ROOT "/flag_atlas.rgba";
#endif
    s->card[0] = "/fs/sda0";
    s->card[1] = "/fs/sdb0";
    s->port = 19872;
    return 0;
}
#else
int configure(struct settings *s, int argc, char **argv)
{
    static const char *names[] = {"carplay_hook.jar", "maneuver_render", "flag_atlas.rgba",
                                  "public.key", "sd1", "sd2"};
    static char paths[6][1024];
    int i;
    if (argc < 4 || argv[1][0] != '/' || argv[2][0] != '/' || !*argv[3] ||
        strlen(argv[3]) > 5 || strspn(argv[3], "0123456789") != strlen(argv[3])) return -1;
    s->dir = argv[1];
    s->web = argv[2];
    s->port = atoi(argv[3]);
    if (s->port > 65535) return -1;
    for (i = 0; i < 6; ++i) {
        int n = snprintf(paths[i], sizeof(paths[i]), "%s/%s", s->dir, names[i]);
        if (n < 0 || (size_t)n >= sizeof(paths[i])) return -1;
    }
    s->jar = paths[0];
    s->renderer = paths[1];
    s->atlas = paths[2];
    s->key = paths[3];
    s->card[0] = paths[4];
    s->card[1] = paths[5];
    return 3;
}
#endif
