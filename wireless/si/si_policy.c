#include "si_policy.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int valid_key_str(const char *s) {
    if (!s || !s[0]) return 0;
    size_t n = 0;
    while (s[n]) {
        unsigned char c = (unsigned char)s[n];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == ':' || c == '-' || c == '_')) return 0;
        if (++n >= SI_PHONE_KEY_SIZE) return 0;
    }
    return 1;
}

static void copy_key(char dst[SI_PHONE_KEY_SIZE], const char *src) {
    size_t n = strlen(src);
    if (n >= SI_PHONE_KEY_SIZE) n = SI_PHONE_KEY_SIZE - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static struct si_policy_phone *find_or_alloc_phone(struct si_policy *p, const char *key, int create) {
    if (!valid_key_str(key)) return NULL;
    for (unsigned i = 0; i < SI_POLICY_MAX_PHONES; ++i) {
        if (p->phones[i].key[0] && strcmp(p->phones[i].key, key) == 0)
            return &p->phones[i];
    }
    if (!create) return NULL;
    for (unsigned i = 0; i < SI_POLICY_MAX_PHONES; ++i) {
        if (!p->phones[i].key[0]) {
            copy_key(p->phones[i].key, key);
            return &p->phones[i];
        }
    }
    /* Evict first non-denied, non-known slot if full, then non-denied non-last_used, else slot 0 */
    for (unsigned i = 0; i < SI_POLICY_MAX_PHONES; ++i) {
        if (!p->phones[i].denied && !p->phones[i].known) {
            memset(&p->phones[i], 0, sizeof(p->phones[i]));
            copy_key(p->phones[i].key, key);
            return &p->phones[i];
        }
    }
    for (unsigned i = 0; i < SI_POLICY_MAX_PHONES; ++i) {
        if (!p->phones[i].denied && strcmp(p->phones[i].key, p->last_used_key) != 0) {
            memset(&p->phones[i], 0, sizeof(p->phones[i]));
            copy_key(p->phones[i].key, key);
            return &p->phones[i];
        }
    }
    memset(&p->phones[0], 0, sizeof(p->phones[0]));
    copy_key(p->phones[0].key, key);
    return &p->phones[0];
}

void si_policy_init(struct si_policy *p) {
    memset(p, 0, sizeof(*p));
    p->wireless_enabled = 1;
    p->usb_enabled = 1;
    p->auto_connect = 1;
    p->bt_guard = 1;
    const char *env_store = getenv("CARPLAY_SI_POLICY_PATH");
    snprintf(p->store_path, sizeof(p->store_path), "%s",
             (env_store && env_store[0]) ? env_store : "/mnt/persist/carplay/wireless_policy.conf");
    const char *env_settings = getenv("CARPLAY_SI_SETTINGS_PATH");
    snprintf(p->settings_path, sizeof(p->settings_path), "%s",
             (env_settings && env_settings[0]) ? env_settings : "/tmp/carplay_settings");
    const char *env_hfp = getenv("CARPLAY_SI_HFP_PATH");
    snprintf(p->hfp_path, sizeof(p->hfp_path), "%s",
             (env_hfp && env_hfp[0]) ? env_hfp : "/tmp/carplay_hfp_active");
}

static void trim_eol(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ')) s[--n] = '\0';
}

void si_policy_load(struct si_policy *p) {
    if (!p->store_path[0]) return;
    FILE *f = fopen(p->store_path, "r");
    if (!f) return;
    char line[160];
    while (fgets(line, sizeof(line), f)) {
        trim_eol(line);
        if (strncmp(line, "wireless=", 9) == 0) p->wireless_enabled = (line[9] != '0');
        else if (strncmp(line, "usb=", 4) == 0) p->usb_enabled = (line[4] != '0');
        else if (strncmp(line, "auto=", 5) == 0) p->auto_connect = (line[5] != '0');
        else if (strncmp(line, "bt_guard=", 9) == 0) p->bt_guard = (line[9] != '0');
        else if (strncmp(line, "last_used=", 10) == 0 && valid_key_str(line + 10)) {
            copy_key(p->last_used_key, line + 10);
            struct si_policy_phone *ph = find_or_alloc_phone(p, line + 10, 1);
            if (ph) ph->known = 1;
        } else if (strncmp(line, "known=", 6) == 0 && valid_key_str(line + 6)) {
            struct si_policy_phone *ph = find_or_alloc_phone(p, line + 6, 1);
            if (ph) ph->known = 1;
        } else if (strncmp(line, "denied=", 7) == 0 && valid_key_str(line + 7)) {
            struct si_policy_phone *ph = find_or_alloc_phone(p, line + 7, 1);
            if (ph) ph->denied = 1;
        }
    }
    fclose(f);
}

int si_policy_save(const struct si_policy *p) {
    if (!p->store_path[0]) return 0;
    char tmp[180];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", p->store_path) >= (int)sizeof(tmp)) return 0;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return 0;
    char buf[2048];
    int len = snprintf(buf, sizeof(buf),
                       "version=1\nwireless=%d\nusb=%d\nauto=%d\nbt_guard=%d\n",
                       p->wireless_enabled ? 1 : 0,
                       p->usb_enabled ? 1 : 0,
                       p->auto_connect ? 1 : 0,
                       p->bt_guard ? 1 : 0);
    if (len < 0 || (size_t)len >= sizeof(buf)) { close(fd); unlink(tmp); return 0; }
    if (p->last_used_key[0]) {
        int n = snprintf(buf + len, sizeof(buf) - (size_t)len, "last_used=%s\n", p->last_used_key);
        if (n > 0 && (size_t)(len + n) < sizeof(buf)) len += n;
    }
    for (unsigned i = 0; i < SI_POLICY_MAX_PHONES; ++i) {
        if (p->phones[i].key[0] && p->phones[i].known) {
            int n = snprintf(buf + len, sizeof(buf) - (size_t)len, "known=%s\n", p->phones[i].key);
            if (n > 0 && (size_t)(len + n) < sizeof(buf)) len += n;
        }
    }
    for (unsigned i = 0; i < SI_POLICY_MAX_PHONES; ++i) {
        if (p->phones[i].key[0] && p->phones[i].denied) {
            int n = snprintf(buf + len, sizeof(buf) - (size_t)len, "denied=%s\n", p->phones[i].key);
            if (n > 0 && (size_t)(len + n) < sizeof(buf)) len += n;
        }
    }
    ssize_t wr = write(fd, buf, (size_t)len);
    int ok = (wr == (ssize_t)len) && (fsync(fd) == 0);
    if (close(fd) != 0) ok = 0;
    if (!ok || rename(tmp, p->store_path) != 0) {
        unlink(tmp);
        return 0;
    }
    return 1;
}

void si_policy_sync_settings_file(struct si_policy *p) {
    struct stat st;
    if (p->hfp_path[0]) {
        if (stat(p->hfp_path, &st) != 0) {
            p->hfp_call_active = 0;
            p->hfp_loaded = 0;
        } else {
            /* Always re-read this 2-byte /tmp RAMFS flag: integer-second st_mtime
             * misses same-second 1->0 HFP transitions (leaving wireless blocked). */
            FILE *hf = fopen(p->hfp_path, "r");
            if (hf) {
                char hb[16] = {0};
                if (fgets(hb, sizeof(hb), hf)) p->hfp_call_active = (hb[0] == '1');
                else p->hfp_call_active = 0;
                fclose(hf);
                p->hfp_mtime = (uint64_t)st.st_mtime;
                p->hfp_loaded = 1;
            }
        }
    }
    if (!p->settings_path[0]) return;
    if (stat(p->settings_path, &st) != 0) return;
    /* Always re-read this <200-byte /tmp RAMFS settings file so same-second UI toggles
     * (constant length 0<->1) are never missed by 1-second st_mtime granularity. */
    FILE *f = fopen(p->settings_path, "r");
    if (!f) return;
    int changed = 0;
    char line[160];
    while (fgets(line, sizeof(line), f)) {
        trim_eol(line);
        if (strncmp(line, "wireless_carplay=", 17) == 0) {
            int v = (line[17] != '0');
            if (p->wireless_enabled != v) { p->wireless_enabled = v; changed = 1; }
        } else if (strncmp(line, "usb_carplay=", 12) == 0) {
            int v = (line[12] != '0');
            if (p->usb_enabled != v) { p->usb_enabled = v; changed = 1; }
        } else if (strncmp(line, "auto_connect=", 13) == 0) {
            int v = (line[13] != '0');
            if (p->auto_connect != v) { p->auto_connect = v; changed = 1; }
        } else if (strncmp(line, "bt_carplay_guard=", 17) == 0) {
            int v = (line[17] != '0');
            if (p->bt_guard != v) { p->bt_guard = v; changed = 1; }
        }
    }
    fclose(f);
    p->settings_mtime = (uint64_t)st.st_mtime;
    p->settings_loaded = 1;
    if (changed) (void)si_policy_save(p);
}

void si_policy_set_flags(struct si_policy *p, uint8_t pol_flags) {
    int w = (pol_flags & SI_POL_WIRELESS) != 0;
    int u = (pol_flags & SI_POL_USB) != 0;
    int a = (pol_flags & SI_POL_AUTO) != 0;
    if (p->wireless_enabled != w || p->usb_enabled != u || p->auto_connect != a) {
        p->wireless_enabled = w;
        p->usb_enabled = u;
        p->auto_connect = a;
        (void)si_policy_save(p);
    }
}

void si_policy_set_last_used(struct si_policy *p, const char *key) {
    if (!valid_key_str(key)) return;
    int changed = 0;
    if (strcmp(p->last_used_key, key) != 0) {
        copy_key(p->last_used_key, key);
        changed = 1;
    }
    struct si_policy_phone *ph = find_or_alloc_phone(p, key, 1);
    if (ph && !ph->known) {
        ph->known = 1;
        changed = 1;
    }
    if (changed) (void)si_policy_save(p);
}

void si_policy_record_refusal(struct si_policy *p, const char *key, int permanent) {
    struct si_policy_phone *ph = find_or_alloc_phone(p, key, 1);
    if (!ph) return;
    ph->trip_suppressed = 1;
    if (permanent && !ph->denied) {
        ph->denied = 1;
        (void)si_policy_save(p);
    }
}

void si_policy_clear_refusal(struct si_policy *p, const char *key) {
    struct si_policy_phone *ph = find_or_alloc_phone(p, key, 0);
    if (!ph) return;
    int was_denied = ph->denied;
    ph->trip_suppressed = 0;
    ph->denied = 0;
    if (was_denied) (void)si_policy_save(p);
}

int si_policy_is_refused(const struct si_policy *p, const char *key) {
    if (!valid_key_str(key)) return 0;
    for (unsigned i = 0; i < SI_POLICY_MAX_PHONES; ++i) {
        if (p->phones[i].key[0] && strcmp(p->phones[i].key, key) == 0) {
            return p->phones[i].denied || p->phones[i].trip_suppressed;
        }
    }
    return 0;
}

int si_policy_should_defer_for_last_used(const struct si_policy *p, const char *key,
                                         uint64_t first_seen_ms, uint64_t now_ms,
                                         int had_any_session) {
    if (had_any_session || !p->last_used_key[0] || !key || !key[0]) return 0;
    if (strcmp(p->last_used_key, key) == 0) return 0;
    if (si_policy_is_refused(p, p->last_used_key)) return 0;
    if (first_seen_ms == 0 || now_ms < first_seen_ms) return 0;
    return (now_ms - first_seen_ms) < SI_LAST_USED_GRACE_MS;
}
