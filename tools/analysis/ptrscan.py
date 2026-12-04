# SPDX-License-Identifier: GPL-2.0-or-later
"""Scan a DOL for pointers into a code range and report how many look like function starts.

Usage: python -I ptrscan.py <main.dol> <symbols.txt> [lo hi]
Default range is .text2 of SSPP52 (0x804CF8E0..0x805880C0).
"""
import re
import struct
import sys


def load_dol(path):
    d = open(path, 'rb').read()
    off = struct.unpack('>18I', d[0:72])
    addr = struct.unpack('>18I', d[72:144])
    size = struct.unpack('>18I', d[144:216])
    secs = [(addr[i], size[i], off[i], 'text' if i < 7 else 'data') for i in range(18) if size[i]]
    return d, secs


def main():
    dol, syms = sys.argv[1], sys.argv[2]
    lo = int(sys.argv[3], 16) if len(sys.argv) > 3 else 0x804CF8E0
    hi = int(sys.argv[4], 16) if len(sys.argv) > 4 else 0x805880C0
    d, secs = load_dol(dol)

    known = set()
    pat = re.compile(r':0x([0-9A-F]+);.*type:function')
    for line in open(syms):
        m = pat.search(line)
        if m:
            known.add(int(m[1], 16))

    def word(a):
        for sa, s, o, _ in secs:
            if sa <= a < sa + s:
                return struct.unpack_from('>I', d, o + a - sa)[0]
        return None

    ptrs = set()
    refs = {}
    for sa, s, o, kind in secs:
        words = struct.unpack_from('>%dI' % (s // 4), d, o)
        for v in words:
            if lo <= v < hi and not v & 3:
                ptrs.add(v)
                refs[kind] = refs.get(kind, 0) + 1

    looks = {p for p in ptrs
             if (word(p) or 0) >> 16 == 0x9421 or word(p - 4) in (0x4E800020, 0)}
    print(f'range 0x{lo:08X}-0x{hi:08X}')
    print('distinct pointers:', len(ptrs), 'refs by section kind:', refs)
    print('already known functions:', len(ptrs & known))
    print('look like function starts:', len(looks), ' new:', len(looks - known))

    # independent count: stwu r1,-N(r1) prologues in range
    prol = sum(1 for a in range(lo, hi, 4) if (word(a) or 0) >> 16 == 0x9421)
    print('stwu r1 prologues in range:', prol)


if __name__ == '__main__':
    main()
