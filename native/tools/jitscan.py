#!/usr/bin/env python3
"""jitscan: where JIT'd guest code spends host time, by kind of host instruction.

Inputs (from ios-user built with native/cpu/dynarmic-blockmap.patch):
  pass 1: IOSUSER_JIT_BLOCKMAP=<map>  + macOS `sample <pid> <s> 1 -file <sample.txt>` while the workload runs
  pass 2: IOSUSER_JIT_DUMPPC=<pcs>    stderr saved to <dump.log> (same workload; `jitscan.py pcs` prints the list)

  jitscan.py pcs  <map> <sample.txt> [N]          hottest N guest block PCs (comma list for IOSUSER_JIT_DUMPPC)
  jitscan.py scan <map> <sample.txt> <dump.log>   report: categories overall, per process, per block; host leafs

Categories are a heuristic on the dumped host code (dynarmic arm64 backend register conventions: x28 = JIT state,
x24 = page table, x16/x17 = scratch). A sampled address is attributed to the instruction at that offset in the
dumped copy of the same block (same guest descriptor and host size), so emission must be deterministic.
"""
import bisect, collections, re, subprocess, sys

LLVM_MC = '/opt/homebrew/opt/llvm/bin/llvm-mc'
# leaf frames of a blocked thread (sample counts them like running ones)
WAITS = r'^(__psynch_cvwait|__psynch_mutexwait|__workq_kernreturn|__semwait_signal|kevent\w*|poll|select\w*|mach_msg2?_trap|mach_msg_overwrite|__ulock_wait2?|semaphore_\w*wait\w*|__sigsuspend|read|__read_nocancel|__select|__wait4|nanosleep|__pthread_kill|swtch_pri|thread_switch)\s'


def load_map(path):
    bm = {}
    for l in open(path):
        p = l.split()
        if len(p) >= 4:
            bm[int(p[0], 16)] = (int(p[1], 16), int(p[2], 16), int(p[3]))
    starts = sorted(bm)
    return bm, starts


def lookup(bm, starts, a):
    i = bisect.bisect_right(starts, a) - 1
    if i < 0:
        return None
    s = starts[i]
    sz, desc, n = bm[s]
    return (s, desc, n, sz) if a < s + sz else None


def proc_of(thread):
    t = re.sub(r'^\d+\.', '', thread)
    return re.sub(r'\.\d+$', '', t)


def parse_sample(path):
    """Yield (thread, leaf_frame_text, count) for leaf frames of a macOS `sample` report."""
    lines = open(path, errors='replace').read().split('\n')
    end = next((k for k, l in enumerate(lines) if l.startswith('Total number in stack')), len(lines))
    thr = None
    parsed = []
    for l in lines[:end]:
        m = re.match(r'^\s*(\d+) Thread_\d+(.*)$', l)
        if m:
            thr = m.group(2).strip(' :')[:60]
            parsed.append(('T', thr))
            continue
        m = re.match(r'^([ +!:|]*)(\d+) (.*)$', l)
        if m and thr is not None:
            parsed.append((len(m.group(1)), int(m.group(2)), m.group(3), thr))
    for i, p in enumerate(parsed):
        if p[0] == 'T':
            continue
        d, n, name, t = p
        nxt = parsed[i + 1] if i + 1 < len(parsed) else ('T',)
        if nxt[0] == 'T' or nxt[0] <= d:
            yield t, name, n


def jit_hits(bm, starts, sample):
    hits = collections.Counter()   # (proc, desc, size, offset) -> samples
    host = collections.Counter()   # (proc, symbol) for non-JIT leafs
    unk = 0
    for t, name, n in parse_sample(sample):
        proc = proc_of(t)
        m = re.search(r'\(in <unknown binary>\)\s+\[0x([0-9a-f]+)\]', name) or re.match(r'\?\?\?\s+\[0x([0-9a-f]+)\]', name)
        if m:
            b = lookup(bm, starts, int(m.group(1), 16))
            if b:
                hits[(proc, b[1], b[3], int(m.group(1), 16) - b[0])] += n
            else:
                unk += n
            continue
        if re.match(WAITS, name):
            continue   # blocked, not running
        sym = re.sub(r'\s+\(in ([^)]*)\).*', r'  [\1]', name)
        sym = re.sub(r'\s+\+ \d+.*', '', sym)
        host[(proc, sym[:90])] += n
    return hits, host, unk


def cmd_pcs(argv):
    bm, starts = load_map(argv[0])
    hits, _, _ = jit_hits(bm, starts, argv[1])
    n = int(argv[2]) if len(argv) > 2 else 150
    per = collections.Counter()
    for (proc, desc, sz, off), v in hits.items():
        per[desc & 0xffffffff] += v
    print(','.join('%x' % pc for pc, _ in per.most_common(n)))


def parse_dumps(path):
    """desc -> list of (words) per dumped emission."""
    out = collections.defaultdict(list)
    cur = None
    for l in open(path, errors='replace'):
        m = re.match(r'\[jitdump\] block (\w+) \(desc (\w+)\)', l)
        if m:
            cur = []
            out[int(m.group(2), 16)].append(cur)
            continue
        m = re.match(r'\[jitdump\] ([0-9a-f]{8}) ', l)
        if m and cur is not None:
            cur.append(m.group(1))
    return out


def disasm(words):
    b = ' '.join('0x%02x' % x for w in words for x in bytes.fromhex(w)[::-1])
    out = subprocess.run([LLVM_MC, '--disassemble', '-triple=aarch64', '-mattr=+v8.5a'], input=b,
                         capture_output=True, text=True).stdout
    ins = [l.strip().split('//')[0].strip() for l in out.split('\n') if l.strip() and not l.strip().startswith('.')]
    ins = [re.sub(r'\s+', ' ', i) for i in ins]
    return ins if len(ins) == len(words) else None


def classify(ins):
    """Category per instruction index."""
    n = len(ins)
    cat = ['other'] * n
    op = [i.split(' ')[0] for i in ins]
    for k, i in enumerate(ins):
        o = op[k]
        if ('FPCR' in i or 'FPSR' in i) and o in ('msr', 'mrs'):
            cat[k] = 'fpcr/fpsr'
            # FPSR spill: ldr w16,[x28,#off]; mrs x17,FPSR; orr; str
            if 'FPSR' in i and o == 'mrs':
                for j in (k - 1, k + 1, k + 2):
                    if 0 <= j < n and cat[j] == 'other':
                        cat[j] = 'fpcr/fpsr'
            # mov w16,#imm before msr FPCR
            if o == 'msr' and k > 0 and op[k - 1] == 'mov' and 'w16' in ins[k - 1]:
                cat[k - 1] = 'fpcr/fpsr'
        elif o in ('mrs', 'msr') and 'NZCV' in i:
            cat[k] = 'nzcv'
    for k, i in enumerate(ins):
        if cat[k] != 'other':
            continue
        o = op[k]
        if o == 'ubfx' and 'x16' in i and k + 1 < n and '[x24' in ins[k + 1]:
            # page-table walk: [and x16,a,#0xfff; cmp; b.hi]; ubfx; ldr [x24..]; and mask; cbz; and x17,a,#0xfff
            for j in range(max(0, k - 3), min(n, k + 6)):
                oj = op[j]
                if cat[j] == 'other' and (oj in ('ubfx', 'cbz', 'b.hi', 'tbz') or ('x16' in ins[j] and oj in ('and', 'cmp', 'ldr', 'lsr', 'tst', 'b.ne')) or (oj == 'and' and 'x17' in ins[j] and '#0xfff' in ins[j])):
                    if oj == 'ldr' and '[x16, x17' in ins[j]:
                        continue
                    cat[j] = 'pagetable'
    for k, i in enumerate(ins):
        if cat[k] != 'other':
            continue
        o = op[k]
        if re.match(r'^(ldr|str|ldp|stp|ldur|stur|ldrb|strb|ldrh|strh)$', o) and '[x28' in i:
            cat[k] = 'state ld/st'
        elif re.match(r'^(ldr|str|ldp|stp|ldur|stur)$', o) and '[sp' in i:
            cat[k] = 'stack spill'
        elif re.match(r'^(ldr|str|ldrb|strb|ldrh|strh|ldp|stp|ldar|stlr|ldarb|stlrb|ldarh|stlrh|ldaxr|stlxr|ldxr|stxr)', o):
            cat[k] = 'guest mem'
        elif o in ('mov', 'fmov', 'orr') and re.match(r'^(mov|fmov) [xwvdsq]\d+(\.\w+)?, [xwvdsq]\d+(\.\w+)?$', i):
            cat[k] = 'reg move'
        elif o in ('mov', 'movk', 'movz', 'movn') and '#' in i:
            cat[k] = 'const'
        elif o in ('b', 'br', 'blr', 'bl', 'ret', 'cbz', 'cbnz', 'tbz', 'tbnz') or o.startswith('b.'):
            cat[k] = 'branch'
        elif o in ('nop', 'brk', 'hint', 'yield'):
            cat[k] = 'nop'
        elif o.startswith('f') or o in ('dup', 'ins', 'umov', 'ext', 'zip1', 'zip2', 'uzp1', 'uzp2', 'trn1', 'trn2', 'rev64', 'tbl', 'xtn', 'sxtl', 'uxtl', 'shl', 'ushr', 'sshr', 'mla', 'mul', 'sqadd', 'uqadd') or re.search(r'\bv\d+\.', i):
            cat[k] = 'fp/simd'
        elif o in ('cset', 'csinc', 'csel', 'cinc', 'ccmp', 'ccmn', 'csetm', 'cneg'):
            cat[k] = 'flags/select'
        elif o in ('cmp', 'cmn', 'tst', 'adds', 'subs', 'ands', 'adcs', 'sbcs'):
            cat[k] = 'compare'
        else:
            cat[k] = 'int alu'
    return cat


def cmd_scan(argv):
    bm, starts = load_map(argv[0])
    hits, host, unk = jit_hits(bm, starts, argv[1])
    dumps = parse_dumps(argv[2])
    cache = {}

    def code_for(desc, sz):
        if (desc, sz) in cache:
            return cache[(desc, sz)]
        r = None
        for words in dumps.get(desc, []):
            if len(words) * 4 == sz:
                ins = disasm(words)
                if ins:
                    r = (ins, classify(ins))
                    break
        cache[(desc, sz)] = r
        return r

    tot = sum(hits.values())
    covered = 0
    cats = collections.Counter()
    pcats = collections.defaultdict(collections.Counter)
    bcats = collections.defaultdict(collections.Counter)
    binfo = {}
    hotins = collections.Counter()
    for (proc, desc, sz, off), v in hits.items():
        c = code_for(desc, sz)
        if not c or off // 4 >= len(c[0]):
            continue
        covered += v
        k = c[1][off // 4]
        cats[k] += v
        pcats[proc][k] += v
        bcats[(proc, desc)][k] += v
        binfo[(proc, desc)] = (sz, len(c[0]))
        if k in ('fpcr/fpsr', 'nzcv', 'pagetable', 'state ld/st', 'stack spill', 'reg move'):
            hotins[(k, re.sub(r'#-?\d+|0x[0-9a-f]+', '#', c[0][off // 4]))] += v
    print(f'JIT leaf samples {tot}, attributed to dumped code {covered} ({100 * covered / max(tot, 1):.0f}%), outside known blocks {unk}')
    print('\n== categories (share of attributed JIT samples)')
    for k, v in cats.most_common():
        print(f'  {100 * v / covered:5.1f}%  {k}')
    print('\n== per process')
    for p, c in sorted(pcats.items(), key=lambda kv: -sum(kv[1].values()))[:8]:
        s = sum(c.values())
        print(f'  {p:16s} {s:6d}  ' + '  '.join(f'{k} {100 * v / s:.0f}%' for k, v in c.most_common(6)))
    print('\n== overhead instructions (most sampled)')
    for (k, i), v in hotins.most_common(25):
        print(f'  {100 * v / covered:5.2f}%  {k:12s} {i}')
    print('\n== hottest blocks')
    for (p, d), c in sorted(bcats.items(), key=lambda kv: -sum(kv[1].values()))[:25]:
        s = sum(c.values())
        sz, ni = binfo[(p, d)]
        print(f'  {100 * s / covered:5.1f}%  {p:14s} {d:x} host {ni} insns  ' + '  '.join(f'{k} {100 * v / s:.0f}%' for k, v in c.most_common(5)))
    print('\n== host (non-JIT) leaf functions')
    ht = sum(host.values())
    for (p, s), v in host.most_common(30):
        print(f'  {v:6d} {p:14s} {s}')
    print(f'  host leaf total {ht} vs JIT {tot}')


if __name__ == '__main__':
    if len(sys.argv) < 2 or sys.argv[1] not in ('pcs', 'scan'):
        print(__doc__)
        sys.exit(2)
    {'pcs': cmd_pcs, 'scan': cmd_scan}[sys.argv[1]](sys.argv[2:])
