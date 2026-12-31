/*
 * usb_upmix_start.c -- decides, as media starts, whether the upmix may run.
 *
 * medialauncher ignores media_app's "executable" and "path" in its JSON: it has
 * /mnt/app/eso/bin/apps/media built in.  It does use the "envs", so the installer
 * adds LD_PRELOAD there (patch_medialauncher) and the decision is made in here,
 * before main().  Only file calls: ldqnx still holds its lock, so no dlsym().
 *
 * media is vital to the unit (USB, SD, CD, Bluetooth audio), so every doubt ends
 * in the stock start: media is executed again, same pid, without this library.
 * See usb_upmix_state.h for the crash rule.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "usb_upmix_state.h"

#ifndef MEDIA_BIN
#define MEDIA_BIN "/mnt/app/eso/bin/apps/media"
#endif

int usb_upmix_stock;                  /* 1 = pass everything through */

static const char *why;
static int why_errno;

static int stock(const char *reason, int error)
{
    why = reason;
    why_errno = error;
    return 0;
}

static void strike(void)
{
    int fd = open(USB_UPMIX_STRIKE_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);

    if (fd < 0) return;
    (void)!write(fd, "x", 1);
    close(fd);
}

/* 1 = the upmix may run; the state file then already says so. */
static int upmix_wanted(void)
{
    struct stat st;
    char text[16];
    char phase = 'i';
    int launches = 0, fd, n;

    if (stat(USB_UPMIX_STRIKE_FILE, &st) == 0) {
        if (st.st_size >= USB_UPMIX_MAX_STRIKES) return stock("off after repeated crashes", 0);
    } else if (errno != ENOENT && errno != ENOTDIR) {
        return stock("strike file", errno);
    }

    fd = open(USB_UPMIX_STATE_FILE, O_RDONLY);
    if (fd >= 0) {
        n = (int)read(fd, text, sizeof(text) - 1);
        close(fd);
        text[n > 0 ? n : 0] = 0;
        if (sscanf(text, "%c %d", &phase, &launches) != 2) return stock("state unreadable", 0);
        if (phase == 'x') return stock("off for this drive", 0);
        if (phase != 'i') {
            strike();
            phase = 'x';                /* stock for the rest of this boot */
            (void)stock("media died with the upmix active", 0);
        } else if (launches >= USB_UPMIX_MAX_LAUNCHES) {
            phase = 'x';
            (void)stock("media keeps restarting", 0);
        }
    } else if (errno != ENOENT) {
        return stock("state file, read", errno);
    }

    /* No crash record, no upmix. */
    fd = open(USB_UPMIX_STATE_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return stock("state file, create", errno);
    n = snprintf(text, sizeof(text), "%c %d\n", phase == 'x' ? 'x' : 's', launches + 1);
    if (write(fd, text, (size_t)n) != n) {
        n = errno;
        close(fd);
        return stock("state file, write", n);
    }
    close(fd);
    return phase != 'x';
}

static void note(const char *path, int flags, const char *text, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | flags, 0644);

    if (fd < 0) return;
    (void)!write(fd, text, len);
    close(fd);
}

static void __attribute__((constructor)) usb_upmix_start(void)
{
    static char name[] = MEDIA_BIN;
    char *const argv[] = { name, NULL };      /* what medialauncher passes */
    char line[128];
    int n;

    (void)unsetenv("LD_PRELOAD");     /* not for the next exec, nor programs media starts */
    if (upmix_wanted()) {
        static const char ok[] = "loaded into media\n";

        note(USB_UPMIX_LOG_FILE, O_APPEND, ok, sizeof(ok) - 1);
        return;
    }
    usb_upmix_stock = 1;
    n = snprintf(line, sizeof(line), "stock start: %s, errno %d\n", why, why_errno);
    if (n > (int)sizeof(line) - 1) n = (int)sizeof(line) - 1;
    note(USB_UPMIX_LOG_FILE, O_APPEND, line, (size_t)n);
    note(USB_UPMIX_WHY_FILE, O_TRUNC, line, (size_t)n);     /* survives the drive */
    execv(MEDIA_BIN, argv);
}
