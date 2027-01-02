#ifndef MOD_UPDATE_MEDIA_H
#define MOD_UPDATE_MEDIA_H

#include <sys/types.h>
#include <sys/stat.h>
#include <stddef.h>

struct volume_item {
    char name[101];
    size_t size;
    struct stat identity;
};

struct volume {
    int fd, is_sd, count;
    char path[1024];
    struct stat identity;
    unsigned long fsid;
    struct volume_item items[24];
};

/* Call pin on a new or closed object. Root paths are trusted local configuration.
 * Pin and scan return zero on success, valid and same return one on success.
 * The caller owns descriptors returned by select and spool. */
int volume_pin(struct volume *v, const char *absdir, int is_sd);
int volume_scan(struct volume *v);
int volume_valid(struct volume *v);
int volume_select(struct volume *v, int idx);
int volume_same(struct volume *v, int idx, int fd);
size_t volume_space(struct volume *v);
int volume_spool(struct volume *v, size_t bytes, int *cleanup);
void volume_close(struct volume *v);

#endif
