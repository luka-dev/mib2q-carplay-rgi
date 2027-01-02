/* Decouple SD browsing and temporary storage. The parent supplies trusted
 * mount points and owns the slot generation. QNX 6.5 lacks *at, so check
 * the held directory and path again across each operation. */
#if !defined(_POSIX_C_SOURCE) && !defined(_QNX_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "media.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/statvfs.h>
#include <unistd.h>

#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif

enum { MAX_BYTES = 16 * 1024 * 1024, RESERVE = 1024 * 1024, ROOT_LIMIT = 512 };

static int same_id(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static int same_file(const struct stat *a, const struct stat *b)
{
    if (!same_id(a, b) || !S_ISREG(b->st_mode) || b->st_nlink != 1 ||
        a->st_size != b->st_size || a->st_mtime != b->st_mtime ||
        a->st_ctime != b->st_ctime) return 0;
#if defined(__APPLE__) && defined(st_mtime)
    return a->st_mtimespec.tv_nsec == b->st_mtimespec.tv_nsec &&
           a->st_ctimespec.tv_nsec == b->st_ctimespec.tv_nsec;
#elif defined(__APPLE__)
    return a->st_mtimensec == b->st_mtimensec && a->st_ctimensec == b->st_ctimensec;
#elif defined(__QNXNTO__)
    return 1; /* This ABI has second precision. Verify actual bytes separately. */
#else
    return a->st_mtim.tv_nsec == b->st_mtim.tv_nsec && a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
#endif
}

static int root_ok(const struct volume *v, const struct stat *st)
{
    return S_ISDIR(st->st_mode) && (v->is_sd ||
           (st->st_uid == geteuid() && (st->st_mode & 07777) == 0700));
}

static int pinned(struct volume *v)
{
    struct stat pinned, path;
    struct statvfs held, current;
    return v && v->fd >= 0 && v->path[0] &&
           !fstat(v->fd, &pinned) && same_id(&v->identity, &pinned) && root_ok(v, &pinned) &&
           !lstat(v->path, &path) && same_id(&pinned, &path) && root_ok(v, &path) &&
           !fstatvfs(v->fd, &held) && held.f_fsid == v->fsid &&
           !statvfs(v->path, &current) && current.f_fsid == v->fsid;
}

void volume_close(struct volume *v)
{
    if (!v) return;
    if (v->fd >= 0 && v->path[0]) close(v->fd);
    v->fd = -1;
    v->path[0] = '\0';
    v->count = 0;
}

/* Follow the root markers in mcd/mcd.conf.custom. Avoid descending into db. */
static int protected_name(const char *name)
{
    static const char *const markers[] = {
        "autorun", "metainfo2.txt", "metainfo2.iso", "mib_mmx_ultimate_challenge.txt",
        "dbinfo.txt", "db", "swdlautorun.txt"
    };
    size_t i;
    for (i = 0; i < sizeof(markers)/sizeof(markers[0]); ++i)
        if (!strcasecmp(name, markers[i])) return 1;
    return 0;
}

static int install_name(const char *name)
{
    static const char chars[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";
    size_t n = strlen(name);
    return n > 12 && n <= 100 && !strncasecmp(name, "install_", 8) &&
           !strcasecmp(name + n - 4, ".zip") && strspn(name, chars) == n;
}

static int add_item(struct volume *v, const char *name)
{
    char path[1152];
    struct stat st;
    struct volume_item *item;
    if (!install_name(name)) return 0;
    snprintf(path, sizeof(path), "%s/%s", v->path, name);
    if (lstat(path, &st)) return -1;
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_dev != v->identity.st_dev ||
        st.st_size <= 0 || st.st_size > MAX_BYTES) return 0;
    if ((size_t)v->count >= sizeof(v->items)/sizeof(v->items[0])) return -1;
    item = &v->items[v->count++];
    strcpy(item->name, name);
    item->size = (size_t)st.st_size;
    item->identity = st;
    return 0;
}

static int inspect_root(struct volume *v, int collect)
{
    int entries = 0, ok = 0;
    DIR *dir;
    if (!pinned(v)) return -1;
    if (!v->is_sd) return collect ? -1 : 0;
    dir = opendir(v->path);
    if (!dir) return -1;
    for (;;) {
        struct dirent *entry;
        const char *name;
        errno = 0;
        entry = readdir(dir);
        if (!entry) {
            ok = errno == 0;
            break;
        }
        name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        if (++entries > ROOT_LIMIT || protected_name(name) ||
            (collect && add_item(v, name))) break;
    }
    return !closedir(dir) && ok && pinned(v) ? 0 : -1;
}

int volume_valid(struct volume *v)
{
    return !inspect_root(v, 0);
}

int volume_pin(struct volume *v, const char *absdir, int is_sd)
{
    struct stat before;
    struct statvfs fs;
    size_t len;
    if (!v) return -1;
    memset(v, 0, sizeof(*v));
    v->fd = -1;
    if (!absdir || *absdir != '/' || (is_sd != 0 && is_sd != 1)) return -1;
    len = strlen(absdir);
    if (len >= sizeof(v->path) || absdir[len-1] == '/' || strstr(absdir, "//") ||
        strstr(absdir, "/./") || strstr(absdir, "/../") ||
        !strcmp(strrchr(absdir, '/'), "/.") || !strcmp(strrchr(absdir, '/'), "/..")) return -1;
    strcpy(v->path, absdir);
    v->is_sd = is_sd;
    if (lstat(v->path, &before) || !root_ok(v, &before)) return -1;
#ifdef __QNXNTO__
    if (is_sd) {
        char parent[1024];
        struct stat st;
        strcpy(parent, absdir);
        *strrchr(parent, '/') = '\0';
        if (stat(*parent ? parent : "/", &st) || st.st_dev == before.st_dev) return -1;
    }
#endif
    v->fd = open(v->path, O_RDONLY | O_NONBLOCK | O_DIRECTORY | O_NOFOLLOW);
    if (v->fd < 0 || fcntl(v->fd, F_SETFD, FD_CLOEXEC) ||
        fstat(v->fd, &v->identity) || !same_id(&before, &v->identity) ||
        fstatvfs(v->fd, &fs)) goto fail;
    v->fsid = fs.f_fsid;
    if (inspect_root(v, 0)) goto fail;
    return 0;
fail:
    volume_close(v);
    return -1;
}

static int by_name(const void *a, const void *b)
{
    return strcmp(((const struct volume_item *)a)->name, ((const struct volume_item *)b)->name);
}

int volume_scan(struct volume *v)
{
    v->count = 0;
    if (inspect_root(v, 1)) {
        v->count = 0;
        return -1;
    }
    qsort(v->items, (size_t)v->count, sizeof(v->items[0]), by_name);
    return 0;
}

/* Recheck both the selected directory entry and the open descriptor.
 * Never reopen a user-supplied path, even if the spelling matches. */
static int current_item(struct volume *v, int idx, char *path)
{
    const struct volume_item *item;
    struct stat st;
    if (idx < 0 || idx >= v->count || inspect_root(v, 0)) return 0;
    item = &v->items[idx];
    snprintf(path, 1152, "%s/%s", v->path, item->name);
    return !lstat(path, &st) && same_file(&item->identity, &st);
}

int volume_same(struct volume *v, int idx, int fd)
{
    char path[1152];
    struct stat st;
    return fd >= 0 && current_item(v, idx, path) && !fstat(fd, &st) &&
           same_file(&v->items[idx].identity, &st) && pinned(v);
}

int volume_select(struct volume *v, int idx)
{
    char path[1152];
    int fd;
    if (!current_item(v, idx, path)) return -1;
    fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return -1;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) || !volume_same(v, idx, fd)) {
        close(fd);
        return -1;
    }
    return fd;
}

size_t volume_space(struct volume *v)
{
    struct statvfs fs;
    uint64_t bytes;
    if (!pinned(v) || fstatvfs(v->fd, &fs) || (fs.f_flag & ST_RDONLY) ||
        !fs.f_frsize || !fs.f_bavail || fs.f_bavail > fs.f_blocks ||
        fs.f_bavail > UINT64_MAX / fs.f_frsize) return 0;
    bytes = (uint64_t)fs.f_bavail * fs.f_frsize;
    if (bytes <= RESERVE) return 0;
    bytes -= RESERVE;
    return bytes > SIZE_MAX ? SIZE_MAX : (size_t)bytes;
}

int volume_spool(struct volume *v, size_t bytes, int *cleanup)
{
    char path[1152];
    struct stat created, named, after;
    int fd;
    if (!cleanup || !*cleanup || !bytes || bytes > MAX_BYTES ||
        inspect_root(v, 0) || volume_space(v) < bytes) return -1;
    snprintf(path, sizeof(path), "%s/.carplay-XXXXXX", v->path);
    fd = mkstemp(path);
    if (fd < 0) return -1;
    /* No payload may be written until unlink-while-open has been proved.
     * If the card changed, never try to remove a name on its replacement. */
    if (fstat(fd, &created) || !S_ISREG(created.st_mode) || created.st_nlink != 1 ||
        created.st_dev != v->identity.st_dev || !pinned(v) ||
        lstat(path, &named) || !same_id(&created, &named) ||
        unlink(path) || fstat(fd, &after) || after.st_nlink ||
        !same_id(&created, &after) || !lstat(path, &named) || errno != ENOENT) {
        *cleanup = 0;
        close(fd);
        return -1;
    }
    if (after.st_size || fcntl(fd, F_SETFD, FD_CLOEXEC) ||
        inspect_root(v, 0) || volume_space(v) < bytes) {
        if (close(fd)) *cleanup = 0;
        return -1;
    }
    return fd;
}
