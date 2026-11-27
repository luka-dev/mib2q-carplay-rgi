/* Host unit test for wireless/receiver_bridge/dio_symbols.h.
 *
 * Loads real MHI2Q dio_manager ELF32 images (passed on argv as
 * <label>=<path>) and verifies that mhi2q_dio_symbols_resolve_from()
 * resolves all 29 symbols/addresses uniquely and fails closed on
 * corrupted signatures, missing .dynsym entries, or truncated segments.
 */
#define _POSIX_C_SOURCE 200809L
#define CARPLAY_DIO_SYMBOLS_IMPL
#include "dio_symbols.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct elf_image {
    uint8_t *buf;
    size_t len;
    uint32_t rx_va, rx_off, rx_sz;
    uint32_t rw_va, rw_off, rw_sz;
    uint32_t dynsym_off, dynsym_sz, dynsym_entsz;
    uint32_t dynstr_off, dynstr_sz;
};

static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static int load_elf(const char *path, struct elf_image *img)
{
    FILE *f = fopen(path, "rb");
    uint32_t phoff, shoff;
    uint16_t phent, phnum, shent, shnum, i;
    if (!f) return 0;
    memset(img, 0, sizeof(*img));
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 64) { fclose(f); return 0; }
    fseek(f, 0, SEEK_SET);
    img->buf = malloc((size_t)sz);
    if (!img->buf || fread(img->buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(img->buf); fclose(f); return 0;
    }
    fclose(f);
    img->len = (size_t)sz;
    phoff = rd32(img->buf + 28);
    shoff = rd32(img->buf + 32);
    phent = rd16(img->buf + 42);
    phnum = rd16(img->buf + 44);
    shent = rd16(img->buf + 46);
    shnum = rd16(img->buf + 48);
    for (i = 0; i < phnum; ++i) {
        const uint8_t *ph = img->buf + phoff + (size_t)i * phent;
        uint32_t ptype = rd32(ph + 0), poff = rd32(ph + 4), pva = rd32(ph + 8);
        uint32_t pfsz = rd32(ph + 16), pfl = rd32(ph + 24);
        if (ptype != 1 || !pfsz) continue;
        if ((pfl & 1u) && !img->rx_sz) { img->rx_va = pva; img->rx_off = poff; img->rx_sz = pfsz; }
        else if ((pfl & 2u) && !img->rw_sz) { img->rw_va = pva; img->rw_off = poff; img->rw_sz = pfsz; }
    }
    for (i = 0; i < shnum; ++i) {
        const uint8_t *sh = img->buf + shoff + (size_t)i * shent;
        uint32_t shtype = rd32(sh + 4);
        if (shtype == 11u) { /* SHT_DYNSYM */
            uint32_t link = rd32(sh + 24);
            const uint8_t *str = img->buf + shoff + (size_t)link * shent;
            img->dynsym_off = rd32(sh + 16);
            img->dynsym_sz = rd32(sh + 20);
            img->dynsym_entsz = rd32(sh + 36);
            img->dynstr_off = rd32(str + 16);
            img->dynstr_sz = rd32(str + 20);
            break;
        }
    }
    return img->rx_sz && img->rw_sz && img->dynsym_sz && img->dynsym_entsz >= 16;
}

static uint32_t elf_dynsym_lookup(const char *name, void *ctx)
{
    const struct elf_image *img = ctx;
    uint32_t off;
    for (off = 0; off + img->dynsym_entsz <= img->dynsym_sz; off += img->dynsym_entsz) {
        const uint8_t *ent = img->buf + img->dynsym_off + off;
        uint32_t st_name = rd32(ent + 0);
        uint32_t st_value = rd32(ent + 4);
        if (st_name < img->dynstr_sz && st_value != 0) {
            const char *sname = (const char *)(img->buf + img->dynstr_off + st_name);
            if (strcmp(sname, name) == 0) return st_value;
        }
    }
    return 0;
}

static uint32_t fail_lookup(const char *name, void *ctx)
{
    (void)name; (void)ctx;
    return 0;
}

int main(int argc, char **argv)
{
    int idx;
    assert(argc >= 2);
    for (idx = 1; idx < argc; ++idx) {
        char *eq = strchr(argv[idx], '=');
        const char *label = argv[idx];
        const char *path = eq ? eq + 1 : argv[idx];
        struct elf_image img;
        struct mhi2q_dio_symbols s;
        if (!load_elf(path, &img)) {
            fprintf(stderr, "FAIL load_elf(%s)\n", path);
            return 1;
        }
        int ok = mhi2q_dio_symbols_resolve_from(
            img.buf + img.rx_off, img.rx_va, img.rx_sz,
            img.buf + img.rw_off, img.rw_va, img.rw_sz,
            elf_dynsym_lookup, &img, &s);
        if (!ok || !s.valid) {
            fprintf(stderr, "FAIL resolve %.*s stage=%d\n",
                    eq ? (int)(eq - label) : (int)strlen(label), label, s.fail_stage);
            free(img.buf);
            return 1;
        }
        printf("PASS %-10.*s init=0x%06x kill=0x%06x iface=0x%06x/0x%06x del=0x%06x svc=0x%06x/%06x loc=0x%06x/%06x np=0x%06x/%06x\n",
               eq ? (int)(eq - label) : (int)strlen(label), label,
               s.init_fn, s.kill_caller, s.iface_caller, s.iface_prop,
               s.set_delegate_caller, s.si_svc_vtable, s.si_svc_notify_slot,
               s.si_loc_primary_slot, s.si_loc_secondary_slot,
               s.np_track, s.np_resolve_listener);

        /* Pin exact US_P5087 ground-truth values */
        if (eq && strncmp(label, "US_P5087", (size_t)(eq - label)) == 0) {
            assert(s.dio_manager_vptr == 0x1a4848u);
            assert(s.dio_manager_dtor == 0x15b314u);
            assert(s.init_fn == 0x171c10u);
            assert(s.manager_new_return == 0x171c48u);
            assert(s.next_new_return == 0x171c6cu);
            assert(s.kill_stop_call == 0x1472e8u);
            assert(s.kill_caller == 0x1472fcu);
            assert(s.iface_caller == 0x15c580u);
            assert(s.iface_prop == 0x195ef8u);
            assert(s.display_dims_fn == 0x1675a4u);
            assert(s.start_airplay_fn == 0x157460u);
            assert(s.stop_airplay_fn == 0x154ad8u);
            assert(s.delegate_slot3 == 0x158690u);
            assert(s.delegate_slot5 == 0x157a04u);
            assert(s.delegate_slot6 == 0x1549f0u);
            assert(s.set_delegate_caller == 0x15c6c8u);
            assert(s.prop_post_wait == 0x1586ecu);
            assert(s.prop_wait_wrapper == 0x157454u);
            assert(s.prop_wait_entry == 0x176488u);
            assert(s.prop_signal_entry == 0x17638cu);
            assert(s.prop_dtor_release == 0x15b498u);
            assert(s.si_svc_vtable == 0x1a4e18u);
            assert(s.si_svc_notify_slot == 0x1a4e80u);
            assert(s.si_svc_notify_fn == 0x1650dcu);
            assert(s.si_svc_notify_thunk == 0x1650d4u);
            assert(s.si_svc_state_fn == 0x164934u);
            assert(s.sharedptr_assign == 0x113178u);
            assert(s.si_loc_primary_slot == 0x1a5734u);
            assert(s.si_loc_secondary_slot == 0x1a578cu);
            assert(s.si_loc_primary_fn == 0x17b01cu);
            assert(s.si_loc_secondary_fn == 0x17b014u);
            assert(s.np_track == 0x129c00u);
            assert(s.np_playback == 0x129bacu);
            assert(s.np_elapsed == 0x129b7cu);
            assert(s.np_resolve_listener == 0x12a254u);
        }

        /* Negative tests on first image */
        if (idx == 1) {
            struct mhi2q_dio_symbols bad;
            /* 1) Missing dynsym -> fails closed */
            assert(!mhi2q_dio_symbols_resolve_from(
                img.buf + img.rx_off, img.rx_va, img.rx_sz,
                img.buf + img.rw_off, img.rw_va, img.rw_sz,
                fail_lookup, NULL, &bad) && !bad.valid);
            /* 2) Truncated RX -> fails closed */
            assert(!mhi2q_dio_symbols_resolve_from(
                img.buf + img.rx_off, img.rx_va, 0x1000u,
                img.buf + img.rw_off, img.rw_va, img.rw_sz,
                elf_dynsym_lookup, &img, &bad) && !bad.valid);
            /* 3) Corrupted init_fn byte -> fails closed at stage 2 */
            uint32_t off = img.rx_off + (s.init_fn - img.rx_va);
            img.buf[off] ^= 0xffu;
            assert(!mhi2q_dio_symbols_resolve_from(
                img.buf + img.rx_off, img.rx_va, img.rx_sz,
                img.buf + img.rw_off, img.rw_va, img.rw_sz,
                elf_dynsym_lookup, &img, &bad) && !bad.valid && bad.fail_stage == 2);
            img.buf[off] ^= 0xffu;
            /* 4) Corrupted CSIService notify thunk -> fails closed at stage 9 */
            off = img.rx_off + (s.si_svc_notify_thunk - img.rx_va);
            img.buf[off] ^= 0xffu;
            assert(!mhi2q_dio_symbols_resolve_from(
                img.buf + img.rx_off, img.rx_va, img.rx_sz,
                img.buf + img.rw_off, img.rw_va, img.rw_sz,
                elf_dynsym_lookup, &img, &bad) && !bad.valid && bad.fail_stage == 9);
            img.buf[off] ^= 0xffu;
        }
        free(img.buf);
    }
    printf("ALL DIO SYMBOL TESTS PASSED (%d firmwares + 4 negative guards)\n", argc - 1);
    return 0;
}
