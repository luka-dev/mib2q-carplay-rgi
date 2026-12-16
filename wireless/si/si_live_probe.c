/* Read-only probe. Does not stop the target or change its memory. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "si_probe_cave.h"
#include "si_runtime_guard.h"

struct elf_view {
    int fd;
    unsigned count;
    struct { uint32_t offset, vaddr, filesz, memsz, flags; } seg[16];
};

static int load_elf_view(const char *path, struct elf_view *ev) {
    memset(ev, 0, sizeof(*ev));
    ev->fd = open(path, O_RDONLY);
    if (ev->fd < 0) return 0;
    unsigned char ehdr[52];
    if (!si_probe_pread_all(ev->fd, 0, ehdr, sizeof(ehdr)) ||
        ehdr[0] != 0x7fu || ehdr[1] != 'E' || ehdr[2] != 'L' || ehdr[3] != 'F' ||
        ehdr[4] != 1u || ehdr[5] != 1u) {
        close(ev->fd);
        return 0;
    }
    uint32_t phoff = si_probe_rd32(ehdr + 28);
    uint16_t phentsize = si_probe_rd16(ehdr + 42);
    uint16_t phnum = si_probe_rd16(ehdr + 44);
    if (phentsize != 32u || phnum < 3u || phnum > 16u || phoff > 0x4000u) {
        close(ev->fd);
        return 0;
    }
    for (uint16_t i = 0; i < phnum; ++i) {
        unsigned char ph[32];
        if (!si_probe_pread_all(ev->fd, (off_t)(phoff + (uint32_t)i * 32u), ph, sizeof(ph))) {
            close(ev->fd);
            return 0;
        }
        if (si_probe_rd32(ph + 0) != 1u) continue;
        ev->seg[ev->count].offset = si_probe_rd32(ph + 4);
        ev->seg[ev->count].vaddr = si_probe_rd32(ph + 8);
        ev->seg[ev->count].filesz = si_probe_rd32(ph + 16);
        ev->seg[ev->count].memsz = si_probe_rd32(ph + 20);
        ev->seg[ev->count].flags = si_probe_rd32(ph + 24);
        ev->count++;
    }
    return ev->count > 0;
}

static int read_elf_va(void *ctx, uint32_t va, void *out, size_t size) {
    struct elf_view *ev = (struct elf_view *)ctx;
    unsigned char *dst = (unsigned char *)out;
    for (unsigned i = 0; i < ev->count; ++i) {
        uint32_t lo = ev->seg[i].vaddr;
        uint32_t mem = ev->seg[i].memsz;
        if (va < lo || size > mem || va - lo > mem - size) continue;
        uint32_t rel = va - lo;
        uint32_t fsz = ev->seg[i].filesz;
        size_t from_file = rel < fsz ? (size_t)(fsz - rel) : 0;
        if (from_file > size) from_file = size;
        if (from_file && !si_probe_pread_all(ev->fd, (off_t)(ev->seg[i].offset + rel), dst, from_file))
            return 0;
        if (from_file < size) memset(dst + from_file, 0, size - from_file);
        return 1;
    }
    return 0;
}

static int read_proc(void *ctx, uint32_t va, void *out, size_t size) {
    return si_probe_pread_all(*(int *)ctx, (off_t)va, out, size);
}

static uint32_t word(int fd, uint32_t va, const char *name) {
    uint32_t v = 0;
    int ok = si_probe_pread_all(fd, (off_t)va, &v, sizeof(v));
    printf("LIVE: %s va=%#x read=%d value=%#x\n", name, va, ok, v);
    return ok ? v : 0;
}

int main(int argc, char **argv) {
    char path[64], *end;
    long pid;
    if (argc < 2 || argc > 3) return 2;
    pid = strtol(argv[1], &end, 10);
    if (*end || pid <= 1) return 2;
    const char *elf_path = argc == 3 ? argv[2] : "/ramdisk/smartphone_integrator";
    struct elf_view ev;
    if (!load_elf_view(elf_path, &ev)) {
        perror(elf_path);
        return 1;
    }
    int candidate_ok = si_guard_candidate(read_elf_va, &ev);
    printf("LIVE: candidate_guard=%d\n", candidate_ok);
    const struct si_cave_header *hdr = si_guard_header();
    if (!candidate_ok || !hdr) {
        close(ev.fd);
        return 1;
    }
    snprintf(path, sizeof(path), "/proc/%ld/as", pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror(path);
        close(ev.fd);
        return 1;
    }
    struct si_ready_snapshot snapshot;
    printf("LIVE: pid=%ld ready=%d\n", pid, si_guard_ready(read_proc, &fd, &snapshot));
    uint32_t c = word(fd, hdr->controller_ptr, "controller");
    if (c >= 0x10000 && c < 0xffff0000) {
        uint32_t impl = word(fd, c + SI_CONTROLLER_IMPL_OFF, "impl");
        if (impl >= 0x10000 && impl < 0xffff0000)
            word(fd, impl + SI_IMPL_STATE_OFF, "state");
    }
    uint32_t l = word(fd, hdr->registration_array + 4u * SI_VA_CTRL_AO_ID, "listener");
    if (l >= 0x10000 && l < 0xffff0000) {
        uint32_t vt = word(fd, l + 4u, "listener_vtable");
        uint32_t doff = si_guard_dispatch_offset();
        if (vt >= 0x10000 && vt < 0xffff0000 && doff) word(fd, vt + doff, "dispatch");
    }
    word(fd, hdr->root_va, "root");
    unsigned char mem_buf[4096], file_buf[4096];
    int matches = 1;
    for (unsigned i = 0; i < ev.count && matches; ++i) {
        if (!(ev.seg[i].flags & 1u) || (ev.seg[i].flags & 2u)) continue; /* R+X only */
        for (uint32_t off = 0; off < ev.seg[i].filesz; off += sizeof(mem_buf)) {
            size_t chunk = ev.seg[i].filesz - off;
            if (chunk > sizeof(mem_buf)) chunk = sizeof(mem_buf);
            if (!si_probe_pread_all(ev.fd, (off_t)(ev.seg[i].offset + off), file_buf, chunk) ||
                !si_probe_pread_all(fd, (off_t)(ev.seg[i].vaddr + off), mem_buf, chunk) ||
                memcmp(file_buf, mem_buf, chunk) != 0) {
                printf("LIVE: candidate mismatch va=%#x\n", (unsigned)(ev.seg[i].vaddr + off));
                matches = 0;
                break;
            }
        }
    }
    printf("LIVE: immutable_candidate=%d\n", matches);
    close(fd);
    close(ev.fd);
    return 0;
}
