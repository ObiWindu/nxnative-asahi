#!/usr/bin/env python3
"""Report a NX_PROF_SAMPLE profile (src/graphics/nvn/nx_sampler.c).

    NX_PROF_SAMPLE=/path/prof.bin:1000 <run the game with a -g -fno-omit-frame-pointer host>
    python3 dm/tools/prof_report.py /path/prof.bin [--thread N] [--top 40] [--lines]

Prints, per sampled thread, the functions with the most self samples and the
most inclusive samples (a function anywhere in the recorded frame chain). Code
in the host executable is symbolized with addr2line (with inlined frames);
code in shared libraries is shown by the containing symbol when the library's
symbol table records its size, else as library+offset (stripped and static code
must not be attributed to the nearest exported symbol).
"""
import argparse, bisect, collections, struct, subprocess, sys
from pathlib import Path

DEPTH = 10
REC = struct.Struct('<' + 'Q' * (1 + DEPTH))


def load_maps(path):
    maps = []
    for ln in Path(path).read_text().splitlines():
        p = ln.split(None, 5)
        if len(p) < 6 or 'x' not in p[1]: continue
        lo, hi = (int(x, 16) for x in p[0].split('-'))
        maps.append((lo, hi, int(p[2], 16), p[5].strip()))
    return maps


def find(maps, a):
    for lo, hi, off, name in maps:
        if lo <= a < hi: return lo, off, name
    return None


def dyn_symbols(lib, cache={}):
    if lib in cache: return cache[lib]
    syms = []
    for flags in (['-S', '-n'], ['-D', '-S', '-n']):
        try:
            out = subprocess.run(['nm'] + flags + ['--defined-only', lib], capture_output=True, text=True).stdout
        except OSError:
            continue
        for ln in out.splitlines():
            p = ln.split()
            # "address size type name"; a zero size means the symbol does not
            # say where it ends, so it cannot label an interior address.
            if len(p) != 4: continue
            try: addr, size = int(p[0], 16), int(p[1], 16)
            except ValueError: continue
            syms.append((addr, size, p[3]))
        if syms: break
    cache[lib] = (syms, [s[0] for s in syms])
    return cache[lib]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('prof'); ap.add_argument('--thread', type=int); ap.add_argument('--top', type=int, default=40)
    ap.add_argument('--lines', action='store_true', help='report source lines, not functions')
    ap.add_argument('--exe', help='the host executable (default: the first mapping of the profile)')
    a = ap.parse_args()
    maps = load_maps(a.prof + '.maps')
    exe = a.exe or maps[0][3]
    data = Path(a.prof).read_bytes()
    n = len(data) // REC.size
    recs = [REC.unpack_from(data, i * REC.size) for i in range(n)]
    threads = {}
    tf = Path(a.prof + '.threads')
    if tf.exists():
        for ln in tf.read_text().splitlines():
            i, _, name = ln.partition('\t'); threads[int(i)] = name
    byt = collections.Counter(r[0] for r in recs)
    print('samples per thread:', {threads.get(k, k): v for k, v in sorted(byt.items())})
    sel = [r for r in recs if a.thread is None or r[0] == a.thread]
    # symbolize every distinct address of the executable in one addr2line call
    addrs = sorted({x for r in sel for x in r[1:] if x})
    exe_addrs = [x for x in addrs if (m := find(maps, x)) and m[2] == exe]
    sym = {}
    if exe_addrs:
        out = subprocess.run(['addr2line', '-f', '-i', '-C', '-e', exe] + [hex(x) for x in exe_addrs], capture_output=True, text=True).stdout.splitlines()
        # with -i each address yields one or more (function, file:line) pairs; the first pair is the innermost inlined frame, and a "??" pair ends nothing, so
        # query one address at a time when the counts do not line up
        i = 0
        for x in exe_addrs:
            r = subprocess.run(['addr2line', '-f', '-i', '-C', '-e', exe, hex(x)], capture_output=True, text=True).stdout.splitlines()
            sym[x] = [(r[j], r[j + 1].rsplit('/', 1)[-1]) for j in range(0, len(r) - 1, 2)]
    for x in addrs:
        if x in sym: continue
        m = find(maps, x)
        if not m: sym[x] = [('?', '?')]; continue
        lo, off, name = m
        syms, keys = dyn_symbols(name)
        rel = x - lo + off
        k = bisect.bisect_right(keys, rel) - 1
        f = None
        if k >= 0:
            saddr, ssize, sname = syms[k]
            if ssize and rel - saddr < ssize: f = sname
        if f: sym[x] = [(f, Path(name).name)]
        else: sym[x] = [(f'{Path(name).name}+0x{rel:x}', '')]
    def label(x, outer=False):
        fr = sym[x]
        f, loc = fr[0]
        return f'{f} ({loc})' if a.lines and loc else f
    for tid in sorted({r[0] for r in sel}):
        rs = [r for r in sel if r[0] == tid]
        selfc, incl = collections.Counter(), collections.Counter()
        for r in rs:
            selfc[label(r[1])] += 1
            seen = set()
            for x in r[1:]:
                if not x: break
                for f, loc in sym[x]:
                    k = f'{f} ({loc})' if a.lines else f
                    if k not in seen: seen.add(k); incl[k] += 1
        print(f'\n=== thread {threads.get(tid, tid)}: {len(rs)} samples')
        print('-- self')
        for k, v in selfc.most_common(a.top): print(f'{100 * v / len(rs):6.2f}%  {k}')
        print('-- inclusive')
        for k, v in incl.most_common(a.top): print(f'{100 * v / len(rs):6.2f}%  {k}')


if __name__ == '__main__':
    main()
