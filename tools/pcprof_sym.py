#!/usr/bin/env python3
"""pcprof_sym.py: name the guest functions in a pcprof.txt (native/cpu/pcprof.cpp).

  tools/pcprof_sym.py <pcprof.txt> --root <rootfs> [--exe <Mach-O or dir>]... [--top 15] [--threads 3]

Reads the "raw" lines (every sampled guest block: entry PC, samples, image, load address) and maps each block entry
to the nearest symbol at or below it: shared-cache code from the rootfs dyld_shared_cache_<arch> (each image's
symtab plus the cache's local-symbols region), task code from the image's own Mach-O (found by name under the
rootfs, or given with --exe). Prints the bucket summary from pcprof.txt, then the top guest functions over all
threads and for the busiest threads, then the dispatcher targets by function.

The cache slide is taken from A32 shared blocks whose image and load address pcprof knows (it prints them);
A64 lines carry no image, so A64 code is looked up unslid (Purplish maps the cache at its own address).
A block entry is not always a function start: blocks that start mid-function count toward the function they are in.
"""
import argparse
import bisect
import os
import re
import struct
import sys
from collections import defaultdict

N_STAB, N_TYPE, N_SECT = 0xe0, 0x0e, 0x0e


class Image:
    """__TEXT range + sorted symbols of one Mach-O image (inside a cache or a file)."""

    def __init__(self, name, text_lo, text_hi):
        self.name, self.lo, self.hi = name, text_lo, text_hi
        self.syms = []  # (addr, name)

    def finish(self):
        d = {}
        for a, n in self.syms:
            if self.lo <= a < self.hi and (a not in d or n.startswith('_') and not d[a].startswith('_')):
                d[a] = n
        self.addrs = sorted(d)
        self.names = [d[a] for a in self.addrs]

    def lookup(self, pc):
        i = bisect.bisect_right(self.addrs, pc) - 1
        if i < 0:
            return None, 0
        n = self.names[i]
        if n == '<redacted>':  # iOS 7+ IPSW caches: local symbol names stripped; keep the function start apart
            n = f'<redacted@{self.addrs[i]:#x}>'
        return n, pc - self.addrs[i]


def cstr(data, off):
    e = data.index(b'\0', off)
    return data[off:e].decode('utf-8', 'replace')


def parse_macho(data, h, name, is_cache):
    """Mach-O header at file offset h of `data`. Symtab offsets are file offsets of `data` (cache: shared LINKEDIT)."""
    magic = struct.unpack_from('<I', data, h)[0]
    if magic == 0xfeedface:
        b64, hs, nl = False, 28, 12
    elif magic == 0xfeedfacf:
        b64, hs, nl = True, 32, 16
    else:
        return None, None
    ncmds = struct.unpack_from('<I', data, h + 16)[0]
    p = h + hs
    lo = hi = 0
    symtab = None
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<II', data, p)
        if cmd in (1, 0x19):
            seg = data[p + 8:p + 24].split(b'\0')[0]
            if cmd == 1:
                vm, vs = struct.unpack_from('<II', data, p + 24)
            else:
                vm, vs = struct.unpack_from('<QQ', data, p + 24)
            if seg == b'__TEXT':
                lo, hi = vm, vm + vs
        elif cmd == 2:
            symtab = struct.unpack_from('<IIII', data, p + 8)
        p += sz
    img = Image(name, lo, hi)
    if symtab:
        symoff, nsyms, stroff, _ = symtab
        add_nlists(img, data, symoff, nsyms, stroff, b64)
    return img, b64


def add_nlists(img, data, off, n, stroff, b64):
    fmt, sz = ('<IBBHQ', 16) if b64 else ('<IBBhI', 12)
    for i in range(n):
        strx, typ, sect, desc, val = struct.unpack_from(fmt, data, off + i * sz)
        if typ & N_STAB or (typ & N_TYPE) != N_SECT or not strx:
            continue
        try:
            img.syms.append((val & ~1, cstr(data, stroff + strx)))
        except ValueError:
            pass


def load_cache(path):
    data = open(path, 'rb').read()
    mo, mc, io, ic = struct.unpack_from('<IIII', data, 16)
    maps = [struct.unpack_from('<QQQII', data, mo + 32 * i) for i in range(mc)]

    def off(addr):
        for a, sz, fo, _, _ in maps:
            if a <= addr < a + sz:
                return addr - a + fo
        return None

    images, by_hdr, b64 = [], {}, False
    for i in range(ic):
        addr, _, _, poff, _ = struct.unpack_from('<QQQII', data, io + 32 * i)
        h = off(addr)
        if h is None:
            continue
        img, b64 = parse_macho(data, h, os.path.basename(cstr(data, poff)), True)
        if img:
            images.append(img)
            by_hdr[h] = img
    # Local symbols (header 0x48: localSymbolsOffset, localSymbolsSize; present when mappingOffset >= 0x58)
    if mo >= 0x58:
        lso, lss = struct.unpack_from('<QQ', data, 0x48)
        if lso and lss and lso + 24 <= len(data):
            nlo, nlc, so, ss, eo, ec = struct.unpack_from('<IIIIII', data, lso)
            for i in range(ec):
                dyo, start, cnt = struct.unpack_from('<III', data, lso + eo + 12 * i)
                img = by_hdr.get(dyo)
                if img:
                    add_nlists(img, data, lso + nlo + start * (16 if b64 else 12), cnt, lso + so, b64)
    for img in images:
        img.finish()
    images.sort(key=lambda m: m.lo)
    return images


def load_file(path):
    data = open(path, 'rb').read()
    magic = struct.unpack_from('<I', data, 0)[0]
    h = 0
    if magic in (0xbebafeca, 0xcafebabe):  # fat: first slice
        h = struct.unpack_from('>I', data, 16)[0]
    img, _ = parse_macho(data, h, os.path.basename(path), False)
    if img:
        img.finish()
    return img


class Symbolizer:
    def __init__(self, root, exes):
        self.root, self.caches, self.files = root, {}, {}
        for e in exes:
            for p in ([os.path.join(e, f) for f in os.listdir(e)] if os.path.isdir(e) else [e]):
                if os.path.isfile(p):
                    try:
                        img = load_file(p)
                    except Exception:
                        img = None
                    if img:
                        self.files[img.name] = img
        self.slide = {'a32': 0, 'a64': 0}

    def cache(self, arch):
        if arch not in self.caches:
            d = os.path.join(self.root, 'System/Library/Caches/com.apple.dyld')
            names = ['dyld_shared_cache_arm64'] if arch == 'a64' else \
                ['dyld_shared_cache_armv7s', 'dyld_shared_cache_armv7', 'dyld_shared_cache_armv6']
            path = next((os.path.join(d, n) for n in names if os.path.exists(os.path.join(d, n))), None)
            self.caches[arch] = load_cache(path) if path else []
            self.cache_los = {}
            if path:
                print(f'# {arch} cache {path}: {len(self.caches[arch])} images, '
                      f'{sum(len(m.addrs) for m in self.caches[arch])} symbols', file=sys.stderr)
        return self.caches[arch]

    def cache_image(self, arch, pc):
        imgs = self.cache(arch)
        los = [m.lo for m in imgs]
        i = bisect.bisect_right(los, pc) - 1
        return imgs[i] if i >= 0 and pc < imgs[i].hi else None

    def find_file(self, name):
        if name in self.files:
            return self.files[name]
        found = None
        for sub in ('Applications', 'System/Library/CoreServices', 'usr/libexec', 'usr/bin', 'usr/sbin', 'usr/local/bin',
                    'System/Library/PrivateFrameworks', 'System/Library/Frameworks', 'sbin', 'bin'):
            top = os.path.join(self.root, sub)
            for dp, dn, fn in os.walk(top):
                if name in fn and os.path.basename(dp) in (name + '.app', name + '.framework') or \
                        name in fn and sub in ('usr/libexec', 'usr/bin', 'usr/sbin', 'usr/local/bin', 'sbin', 'bin'):
                    try:
                        found = load_file(os.path.join(dp, name))
                    except Exception:
                        found = None
                    if found:
                        break
            if found:
                break
        self.files[name] = found
        return found

    def name(self, arch, space, pc, img, base):
        """-> 'image!symbol' (or image+off / task:pc)"""
        if space == 's':
            m = self.cache_image(arch, pc - self.slide[arch])
            if m:
                s, d = m.lookup(pc - self.slide[arch])
                return f'{m.name}!{s}' if s else f'{m.name}+{pc - self.slide[arch] - m.lo:#x}'
        if img and img != '-':
            f = self.find_file(img)
            if f:
                upc = pc - base + f.lo
                s, d = f.lookup(upc)
                if s and s != '__mh_execute_header':  # stripped executables: only the header symbol
                    return f'{img}!{s}'
            return f'{img}+{pc - base:#x}'
        if arch == 'a64':
            m = self.cache_image(arch, pc)
            if m:
                s, d = m.lookup(pc)
                return f'{m.name}!{s}' if s else f'{m.name}+{pc - m.lo:#x}'
            for f in self.files.values():
                if f and f.lo <= pc < f.hi:
                    s, d = f.lookup(pc)
                    if s:
                        return f'{f.name}!{s}'
        return f'task:{pc:#x}'


def demangle(names):
    """image!symbol -> image!demangled (c++filt, one call)"""
    names = list(names)
    syms = [n.split('!', 1)[1] if '!' in n else '' for n in names]
    try:
        import subprocess
        out = subprocess.run(['c++filt'], input='\n'.join(syms), capture_output=True, text=True, timeout=60).stdout.split('\n')
    except Exception:
        out = syms
    res = {}
    for n, s, d in zip(names, syms, out + [''] * len(names)):
        res[n] = n.split('!', 1)[0] + '!' + d[:110] if s and d else n
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('pcprof')
    ap.add_argument('--root', required=True, help='guest rootfs (holds System/Library/Caches/com.apple.dyld)')
    ap.add_argument('--exe', action='append', default=[], help='extra Mach-O file or directory for task code')
    ap.add_argument('--top', type=int, default=15)
    ap.add_argument('--threads', type=int, default=3)
    a = ap.parse_args()
    lines = open(a.pcprof).read().splitlines()
    raws, rawd = [], []
    for ln in lines:
        t = ln.split()
        if t[:1] == ['raw'] and len(t) == 9:
            raws.append((t[1], t[2], t[3], int(t[4]), int(t[5], 16), int(t[6]), t[7], int(t[8], 16)))
        elif t[:1] == ['rawd'] and len(t) == 7:
            rawd.append((t[1], t[2], int(t[3], 16), int(t[4]), int(t[5]), int(t[6], 16)))
    sy = Symbolizer(a.root, a.exe)
    # Cache slide from A32 shared blocks with a known image + load address
    slides = defaultdict(int)
    for th, arch, sp, T, pc, n, img, base in raws:
        if arch == 'a32' and sp == 's' and img != '-' and base:
            m = next((m for m in sy.cache('a32') if m.name == img), None)
            if m:
                slides[base - m.lo] += n
    if slides:
        sy.slide['a32'] = max(slides, key=slides.get)
        print(f'# a32 cache slide {sy.slide["a32"]:#x} ({slides[sy.slide["a32"]]} of {sum(slides.values())} samples agree)',
              file=sys.stderr)
    # Summary from pcprof.txt
    out = []
    on = False
    for ln in lines:
        if ln.startswith('== buckets'):
            on = True
        elif on and ln.startswith('   host leaf symbols'):
            break
        if on:
            out.append(ln)
    print(lines[0])
    print('\n'.join(out))
    running = 0
    m = re.search(r': (\d+) running samples', out[0] if out else '')
    if m:
        running = int(m.group(1))
    # Guest functions
    fn_all, fn_th, th_tot = defaultdict(int), defaultdict(lambda: defaultdict(int)), defaultdict(int)
    cache = {}
    for th, arch, sp, T, pc, n, img, base in raws:
        k = (arch, sp, pc, img, base)
        if k not in cache:
            cache[k] = sy.name(arch, sp, pc, img, base)
        fn_all[cache[k]] += n
        fn_th[th][cache[k]] += n
        th_tot[th] += n
    blk = sum(fn_all.values())
    dm = demangle(fn_all)
    fn_all = {dm[k]: v for k, v in fn_all.items()}
    fn_th = {th: {dm[k]: v for k, v in m.items()} for th, m in fn_th.items()}
    print(f'\n== top {a.top} guest functions, all guest threads ({blk} block samples; % of {running} running samples)')
    for f, n in sorted(fn_all.items(), key=lambda x: -x[1])[:a.top]:
        print(f'   {n:6} {100.0 * n / max(running, 1):5.1f}%  {f}')
    for th in sorted(th_tot, key=lambda x: -th_tot[x])[:a.threads]:
        print(f'\n== {th}: top {a.top} guest functions ({th_tot[th]} block samples)')
        for f, n in sorted(fn_th[th].items(), key=lambda x: -x[1])[:a.top]:
            print(f'   {n:6} {100.0 * n / max(running, 1):5.1f}%  {f}')
    if rawd:
        dd = defaultdict(int)
        for th, arch, tgt, T, n, lr in rawd:
            dd[sy.name(arch, 's', tgt, None, 0)] += n
        print(f'\n== dispatcher targets by function (top {a.top}; listed targets only)')
        for f, n in sorted(dd.items(), key=lambda x: -x[1])[:a.top]:
            print(f'   {n:6}  {f}')


if __name__ == '__main__':
    main()
