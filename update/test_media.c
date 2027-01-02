/* Host-only tests. The .zip names contain inert text, never an installer. */
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#else
#define _POSIX_C_SOURCE 200809L
#endif
#include "media.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct volume card;
static char root[1024];

static void make(const char *name)
{
    int fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0);
    assert(write(fd, "abcd", 4) == 4 && !close(fd));
}

static int entries(void)
{
    int n = 0;
    DIR *dir = opendir(".");
    struct dirent *entry;
    assert(dir);
    while ((entry = readdir(dir)) != NULL)
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) ++n;
    assert(!closedir(dir));
    return n;
}

static void markers(void)
{
    const char *names[] = { "Autorun", "MetaInfo2.TXT", "metainfo2.iso",
                            "MIB_MMX_ULTIMATE_CHALLENGE.txt", "dbinfo.txt", "DB",
                            "Swdlautorun.txt", "SwDlAuToRun.TXT" };
    size_t i;
    for (i = 0; i < sizeof(names)/sizeof(names[0]); ++i) {
        struct volume other;
        int clean = 1;
        assert(!volume_pin(&card, root, 1));
        if (i == 5) assert(!mkdir(names[i], 0700));
        else if (i > 5) assert(!close(open(names[i], O_CREAT | O_EXCL | O_WRONLY, 0600)));
        else make(names[i]);
        assert(!volume_valid(&card));
        assert(volume_scan(&card) < 0 && !card.count);
        assert(volume_spool(&card, 1, &clean) < 0 && clean && entries() == 1);
        assert(volume_pin(&other, root, 1) < 0);
        volume_close(&card);
        if (i == 5) assert(!rmdir(names[i]));
        else assert(!unlink(names[i]));
    }
}

static void selection(void)
{
    const char *first = "INSTALL_A.ZIP";
    const char *skip[] = { "install_.zip", "install_x.ZIP.exe", "install_a b.zip",
                           "._install_a.zip", "other", "install_\303\251.zip" };
    char long_name[102], input[4];
    int i, fd, other;
    size_t j;
    memset(long_name, 'a', 97);
    memcpy(long_name, "install_", 8);
    strcpy(long_name+97, ".zip");
    make(long_name);
    strcpy(long_name+96, ".zip");
    make(long_name);
    make(first);
    for (j = 0; j < sizeof(skip)/sizeof(skip[0]); ++j) make(skip[j]);
    assert(!link("other", "install_hard.zip"));
    assert(!symlink(first, "install_link.zip"));
    assert(!mkfifo("install_pipe.zip", 0600));
    assert(!mkdir("install_dir.zip", 0700));
    make("install_dir.zip/install_nested.zip");
    make("install_big.zip");
    assert(!truncate("install_big.zip", 16*1024*1024+1));
    make("install_empty.zip");
    assert(!truncate("install_empty.zip", 0));
    assert(!volume_pin(&card, root, 1));
    assert(!volume_scan(&card) && card.count == 2);
    assert(!strcmp(card.items[0].name, first) && card.items[0].size == 4);
    assert(strlen(card.items[1].name) == 100);
    assert(volume_select(&card, -1) < 0 && volume_select(&card, 2) < 0);
    fd = volume_select(&card, 0);
    assert(fd >= 0 && volume_same(&card, 0, fd));
    assert((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY);
    assert(read(fd, input, 4) == 4 && !memcmp(input, "abcd", 4));
    other = volume_select(&card, 1);
    assert(other >= 0 && !volume_same(&card, 0, other));
    assert(!close(other));
    assert(!rename(first, "saved"));
    make(first);
    assert(!volume_same(&card, 0, fd) && volume_select(&card, 0) < 0);
    assert(!close(fd));
    assert(!volume_scan(&card));
    fd = volume_select(&card, 0);
    assert(fd >= 0);
    {
        struct timespec past[2] = {{1000000000, 0}, {1000000000, 0}};
        int writer = open(first, O_WRONLY);
        assert(writer >= 0 && write(writer, "dcba", 4) == 4);
        assert(!futimens(writer, past) && !close(writer));
    }
    assert(!volume_same(&card, 0, fd) && volume_select(&card, 0) < 0);
    assert(!close(fd));
    assert(!volume_scan(&card));
    assert(!truncate(first, 3) && volume_select(&card, 0) < 0);
    assert(!unlink(first) && !symlink("saved", first));
    assert(volume_select(&card, 0) < 0);
    i = card.fd;
    volume_close(&card);
    assert(fcntl(i, F_GETFD) < 0 && errno == EBADF);
    assert(!unlink(first) && !unlink("saved"));
    assert(!unlink("install_hard.zip") && !unlink("install_link.zip"));
    assert(!unlink("install_pipe.zip") && !unlink("install_big.zip") && !unlink("install_empty.zip"));
    assert(!unlink("install_dir.zip/install_nested.zip") && !rmdir("install_dir.zip"));
    for (j = 0; j < sizeof(skip)/sizeof(skip[0]); ++j) assert(!unlink(skip[j]));
    assert(!unlink(long_name));
    long_name[96] = 'a';
    strcpy(long_name+97, ".zip");
    assert(!unlink(long_name));
}

static void limits(void)
{
    char name[64];
    int i;
    assert(!volume_pin(&card, root, 1));
    for (i = 0; i < 25; ++i) {
        snprintf(name, sizeof(name), "install_%d.zip", i);
        make(name);
        if (i == 23) assert(!volume_scan(&card) && card.count == 24);
    }
    assert(volume_scan(&card) < 0 && !card.count);
    assert(!unlink("install_24.zip"));
    for (i = 24; i <= 512; ++i) {
        snprintf(name, sizeof(name), "ignore_%d", i);
        make(name);
        if (i == 511) assert(!volume_scan(&card) && card.count == 24);
    }
    assert(volume_scan(&card) < 0 && !card.count);
    for (i = 0; i <= 512; ++i) {
        snprintf(name, sizeof(name), i < 24 ? "install_%d.zip" : "ignore_%d", i);
        assert(!unlink(name));
    }
    volume_close(&card);
}

static void spool(void)
{
    int sd, clean = 1;
    struct stat st;
    char alias[1100];
    assert(volume_pin(&card, ".", 1) < 0);
    snprintf(alias, sizeof(alias), "%s-alias", root);
    assert(!symlink(root, alias));
    assert(volume_pin(&card, alias, 1) < 0);
    assert(!unlink(alias));
    assert(!chmod(root, 0755));
    assert(volume_pin(&card, root, 0) < 0);
    assert(!chmod(root, 0700));
    for (sd = 0; sd < 2; ++sd) {
        int fd;
        assert(!volume_pin(&card, root, sd));
        assert(volume_space(&card) >= 16*1024*1024);
        assert(volume_spool(&card, 0, &clean) < 0);
        assert(volume_spool(&card, 16*1024*1024+1, &clean) < 0);
        fd = volume_spool(&card, 16*1024*1024, &clean);
        assert(fd >= 0 && !entries() && clean);
        assert(!fstat(fd, &st) && S_ISREG(st.st_mode) && !st.st_nlink && !st.st_size);
        assert(write(fd, "test", 4) == 4 && !fsync(fd));
        assert(!close(fd) && !entries() && volume_valid(&card));
        volume_close(&card);
    }
    make("install_test.zip");
    assert(!volume_pin(&card, root, 1) && !volume_scan(&card));
    {
        int fd = volume_select(&card, 0);
        assert(fd >= 0);
        assert(!rename(root, alias) && !mkdir(root, 0700));
        assert(!volume_valid(&card) && !volume_same(&card, 0, fd));
        assert(volume_select(&card, 0) < 0 && volume_spool(&card, 4, &clean) < 0);
        assert(!close(fd) && clean && !rmdir(root));
        assert(!rename(alias, root));
        volume_close(&card);
    }
    assert(!unlink("install_test.zip"));
}

int main(void)
{
    int cwd;
    const char *tmp = getenv("TMPDIR");
    snprintf(root, sizeof(root), "%s/media-test.XXXXXX", tmp ? tmp : "/tmp");
    cwd = open(".", O_RDONLY);
    assert(cwd >= 0 && mkdtemp(root) && !chdir(root));
    assert(getcwd(root, sizeof(root)));
    markers();
    selection();
    limits();
    spool();
    assert(!entries() && !fchdir(cwd) && !close(cwd) && !rmdir(root));
    puts("MEDIA PASS: protected roots, filters, replacement, limits, private spool and cleanup");
    return 0;
}
