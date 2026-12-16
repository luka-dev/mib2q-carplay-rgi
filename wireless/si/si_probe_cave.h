#ifndef CARPLAY_SI_PROBE_CAVE_H
#define CARPLAY_SI_PROBE_CAVE_H

#include "si_protocol.h"
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

/* Locate and read the ABI-3 'SIHX' cave header from a live SI process's
 * /proc/<pid>/as descriptor (QNX QEMU/read-only probe helper only). */
static inline int si_probe_pread_all(int fd, off_t off, void *out, size_t size) {
    size_t done = 0;
    while (done < size) {
        ssize_t n = pread(fd, (char *)out + done, size - done, off + (off_t)done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        done += (size_t)n;
    }
    return 1;
}

static inline uint32_t si_probe_rd32(const unsigned char *b) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static inline uint16_t si_probe_rd16(const unsigned char *b) {
    return (uint16_t)b[0] | ((uint16_t)b[1] << 8);
}

static inline int si_probe_read_cave(int proc_fd, struct si_cave_header *out) {
    const uint32_t base = 0x00100000u;
    unsigned char ehdr[52];
    if (!out || !si_probe_pread_all(proc_fd, (off_t)base, ehdr, sizeof(ehdr))) return 0;
    if (ehdr[0] != 0x7fu || ehdr[1] != 'E' || ehdr[2] != 'L' || ehdr[3] != 'F' ||
        ehdr[4] != 1u || ehdr[5] != 1u) return 0;
    uint32_t phoff = si_probe_rd32(ehdr + 28);
    uint16_t phentsize = si_probe_rd16(ehdr + 42);
    uint16_t phnum = si_probe_rd16(ehdr + 44);
    if (phentsize != 32u || phnum < 3u || phnum > 16u || phoff > 0x4000u) return 0;
    for (uint16_t i = 0; i < phnum; ++i) {
        unsigned char ph[32];
        if (!si_probe_pread_all(proc_fd, (off_t)(base + phoff + (uint32_t)i * 32u), ph, sizeof(ph)))
            return 0;
        uint32_t p_type = si_probe_rd32(ph + 0);
        uint32_t p_vaddr = si_probe_rd32(ph + 8);
        uint32_t p_filesz = si_probe_rd32(ph + 16);
        uint32_t p_memsz = si_probe_rd32(ph + 20);
        uint32_t p_flags = si_probe_rd32(ph + 24);
        if (p_type != 1u || !(p_flags & 1u) || p_filesz != 4096u || p_memsz != 4096u) continue;
        struct si_cave_header hdr;
        if (!si_probe_pread_all(proc_fd, (off_t)p_vaddr, &hdr, sizeof(hdr))) continue;
        if (hdr.magic == SI_HOOK_MAGIC_SIG && hdr.abi_version == 3u &&
            hdr.header_size == (uint32_t)sizeof(hdr) && hdr.cave_va == p_vaddr) {
            *out = hdr;
            return 1;
        }
    }
    return 0;
}

#endif /* CARPLAY_SI_PROBE_CAVE_H */
