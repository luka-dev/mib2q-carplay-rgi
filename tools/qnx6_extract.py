#!/usr/bin/env python3
"""Read-only QNX6 filesystem extractor (layout per Linux fs/qnx6).

usage: qnx6_extract.py IMAGE OUTDIR

MHI2Q app.img / system.img carry the filesystem 0x2000 into the image
(the MBR in front is a placeholder).  Files, directories and symlinks are
written with their mode and mtime; nothing else is supported.  Used by
scripts/unpack_firmware.sh.
"""
import os, stat, struct, sys

BOOT = 0x2000
SB_AREA = 0x1000
MAGIC = 0x68191122
NONE = 0xFFFFFFFF


class FS:
    def __init__(self, path):
        self.f = open(path, 'rb')
        sb1 = self.read_sb(BOOT)
        bs = sb1['bs']
        self.bs = bs
        self.blk0 = BOOT + SB_AREA
        sb2_off = self.blk0 + sb1['nblocks'] * bs
        try:
            sb2 = self.read_sb(sb2_off)
        except ValueError:
            sb2 = None
        self.sb = sb2 if sb2 and sb2['serial'] > sb1['serial'] else sb1
        self.ptrs_per_blk = bs // 4

    def read_sb(self, off):
        self.f.seek(off)
        d = self.f.read(512)
        if struct.unpack_from('<I', d, 0)[0] != MAGIC:
            raise ValueError('bad superblock at %#x' % off)
        def root(o):
            size = struct.unpack_from('<Q', d, o)[0]
            ptr = list(struct.unpack_from('<16I', d, o + 8))
            levels = d[o + 72]
            return size, ptr, levels
        return dict(serial=struct.unpack_from('<Q', d, 8)[0],
                    bs=struct.unpack_from('<I', d, 48)[0],
                    nblocks=struct.unpack_from('<I', d, 60)[0],
                    inodes=root(72), longfile=root(232))

    def block(self, n):
        self.f.seek(self.blk0 + n * self.bs)
        return self.f.read(self.bs)

    def blocks(self, ptrs, levels, count):
        """Yield the first `count` data block numbers of a tree."""
        out = []
        def walk(p, lvl):
            if len(out) >= count:
                return
            if p == NONE:
                return
            if lvl == 0:
                out.append(p)
                return
            sub = struct.unpack('<%dI' % self.ptrs_per_blk, self.block(p))
            for q in sub:
                if len(out) >= count:
                    return
                walk(q, lvl - 1)
        for p in ptrs:
            walk(p, levels)
            if len(out) >= count:
                break
        return out

    def read_tree(self, ptrs, levels, size):
        n = (size + self.bs - 1) // self.bs
        data = b''.join(self.block(b) for b in self.blocks(ptrs, levels, n))
        return data[:size]

    def iter_tree(self, ptrs, levels, size):
        n = (size + self.bs - 1) // self.bs
        left = size
        for b in self.blocks(ptrs, levels, n):
            chunk = self.block(b)[:min(self.bs, left)]
            left -= len(chunk)
            yield chunk

    def inode(self, ino):
        size, ptr, levels = self.sb['inodes']
        off = (ino - 1) * 128
        bi, bo = divmod(off, self.bs)
        b = self.blocks(ptr, levels, bi + 1)[bi]
        d = self.block(b)[bo:bo + 128]
        return dict(size=struct.unpack_from('<Q', d, 0)[0],
                    mtime=struct.unpack_from('<I', d, 20)[0],
                    mode=struct.unpack_from('<H', d, 32)[0],
                    ptr=list(struct.unpack_from('<16I', d, 36)),
                    levels=d[100])

    def longname(self, idx):
        size, ptr, levels = self.sb['longfile']
        b = self.blocks(ptr, levels, idx + 1)[idx]
        d = self.block(b)
        n = struct.unpack_from('<H', d, 0)[0]
        return d[2:2 + n]

    def listdir(self, ino):
        i = self.inode(ino)
        data = self.read_tree(i['ptr'], i['levels'], i['size'])
        for o in range(0, len(data), 32):
            e = data[o:o + 32]
            de_ino, de_size = struct.unpack_from('<IB', e, 0)
            if de_ino == 0:
                continue
            if de_size <= 27:
                name = e[5:5 + de_size]
            else:
                name = self.longname(struct.unpack_from('<I', e, 8)[0])
            name = name.decode('utf-8', 'surrogateescape')
            if name in ('.', '..'):
                continue
            yield name, de_ino

    def extract(self, ino, dest, counts):
        os.makedirs(dest, exist_ok=True)
        for name, child in self.listdir(ino):
            if '/' in name or name in ('', '.', '..'):
                continue
            p = os.path.join(dest, name)
            i = self.inode(child)
            m = i['mode']
            if stat.S_ISDIR(m):
                self.extract(child, p, counts)
                counts['dirs'] += 1
            elif stat.S_ISLNK(m):
                tgt = self.read_tree(i['ptr'], i['levels'], i['size'])
                if os.path.lexists(p):
                    os.unlink(p)
                os.symlink(tgt.decode('utf-8', 'surrogateescape'), p)
                counts['links'] += 1
            elif stat.S_ISREG(m):
                with open(p, 'wb') as out:
                    for chunk in self.iter_tree(i['ptr'], i['levels'], i['size']):
                        out.write(chunk)
                os.chmod(p, stat.S_IMODE(m) | 0o600)
                os.utime(p, (i['mtime'], i['mtime']))
                counts['files'] += 1
            else:
                counts['other'] += 1


def main():
    img, out = sys.argv[1], sys.argv[2]
    fs = FS(img)
    counts = dict(files=0, dirs=0, links=0, other=0)
    fs.extract(1, out, counts)
    print(img, '->', out, counts, 'bs=%d serial=%d' % (fs.bs, fs.sb['serial']))


if __name__ == '__main__':
    main()
