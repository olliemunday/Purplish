#!/usr/bin/env python3
"""Adds up an LX_PROF file (native/plat/win/lx_prof.cpp): win-prof.py <file> <exe> [<llvm-symbolizer>]"""
import bisect, collections, subprocess, sys
lines = [l.split()[1:] for l in open(sys.argv[1]) if len(l.split()) > 1]
own = sorted({a for l in lines for a in l if a != 'jit' and '!' not in a})
tool = sys.argv[3] if len(sys.argv) > 3 else 'llvm-symbolizer'
out = subprocess.run([tool, '--obj=' + sys.argv[2], '--no-inlines', '--output-style=GNU'],
                     input='\n'.join('0x' + a for a in own), capture_output=True, text=True).stdout.split('\n')
name = {a: out[i * 2][:110] for i, a in enumerate(own) if i * 2 < len(out)}
exports = {}
def export(a):   # the nearest export of a system module
    mod, off = a.split('!')
    if mod not in exports:
        t = subprocess.run([tool.replace('llvm-symbolizer', 'llvm-readobj'), '--coff-exports', r'C:\Windows\System32' + '\\' + mod],
                           capture_output=True, text=True).stdout
        e, last = [], ''
        for l in t.split('\n'):
            l = l.strip()
            if l.startswith('Name:'): last = l[5:].strip()
            elif l.startswith('RVA:'): e.append((int(l[4:].strip(), 16), last))
        exports[mod] = sorted(e)
    e = exports[mod]
    i = bisect.bisect_right(e, (int(off, 16), chr(0x10ffff))) - 1
    return f'{mod}!{e[i][1]}+{int(off, 16) - e[i][0]:x}' if i >= 0 else a
cache = {}
def nm(a):
    if a not in cache: cache[a] = name.get(a) or (export(a) if '!' in a else a)
    return cache[a]
self_, incl, first = collections.Counter(), collections.Counter(), collections.Counter()
for l in lines:
    self_[nm(l[0])] += 1
    for f in {nm(a) for a in l}: incl[f] += 1
    o = [nm(a) for a in l if '!' not in a]
    first[' < '.join(o[:4])] += 1
n = len(lines)
print(n, 'samples')
for title, c, k in (('self', self_, 25), ('inclusive', incl, 55), ('innermost own frames', first, 40)):
    print('---', title)
    for f, v in c.most_common(k): print(f'{100 * v / n:5.1f}% {f}')