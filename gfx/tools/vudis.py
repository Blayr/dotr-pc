#!/usr/bin/env python3
"""vudis.py - disassemble the game's VU1 micro memory (rebuilt from your disc by gfx/vu1x/vu1_image.py).

    python3 gfx/tools/vudis.py <game.iso> [from-pair [to-pair]]     e.g. 0x30 0xe8 (the unlit draw method)

One line per instruction pair: pair index, the upper instruction (FMAC) and the lower one (or the I immediate),
with the E/M/D/T bits. A reading aid for docs/NATIVE_GFX.md; the translator (gfx/vu1x) does not use it.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'vu1x'))
import vu1_image  # noqa: E402

BC = 'xyzw'


def dest(w):
    d = (w >> 21) & 15
    return ''.join(c for c, b in zip('xyzw', (8, 4, 2, 1)) if d & b)


def f(n):
    return 'vf%02d' % n


def upper(w):
    op = w & 63
    ft, fs, fd = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
    d = dest(w)
    if op < 0x3C:
        names = {0x1C: 'mulq', 0x1D: 'maxi', 0x1E: 'muli', 0x1F: 'minii', 0x20: 'addq', 0x21: 'maddq', 0x22: 'addi',
                 0x23: 'maddi', 0x24: 'subq', 0x25: 'msubq', 0x26: 'subi', 0x27: 'msubi', 0x28: 'add', 0x29: 'madd',
                 0x2A: 'mul', 0x2B: 'max', 0x2C: 'sub', 0x2D: 'msub', 0x2E: 'opmsub', 0x2F: 'mini'}
        if op < 0x1C:
            base = ['add', 'sub', 'madd', 'msub', 'max', 'mini', 'mul'][op >> 2]
            return '%s%s.%s %s, %s, %s%s' % (base, BC[op & 3], d, f(fd), f(fs), f(ft), BC[op & 3])
        n = names.get(op, 'u%02x' % op)
        if n.endswith('q') or n.endswith('i') and n not in ('mini',):
            return '%s.%s %s, %s, %s' % (n, d, f(fd), f(fs), 'Q' if n.endswith('q') else 'I')
        return '%s.%s %s, %s, %s' % (n, d, f(fd), f(fs), f(ft))
    code = ((w >> 6) & 31) << 2 | (op & 3)
    if code < 0x10 or 0x18 <= code < 0x1C:
        base = {0: 'adda', 1: 'suba', 2: 'madda', 3: 'msuba', 6: 'mula'}[code >> 2]
        return '%s%s.%s ACC, %s, %s%s' % (base, BC[code & 3], d, f(fs), f(ft), BC[code & 3])
    names = {0x10: 'itof0', 0x11: 'itof4', 0x12: 'itof12', 0x13: 'itof15', 0x14: 'ftoi0', 0x15: 'ftoi4',
             0x16: 'ftoi12', 0x17: 'ftoi15', 0x1C: 'mulaq', 0x1D: 'abs', 0x1E: 'mulai', 0x1F: 'clipw', 0x20: 'addaq',
             0x21: 'maddaq', 0x22: 'addai', 0x23: 'maddai', 0x24: 'subaq', 0x25: 'msubaq', 0x26: 'subai',
             0x27: 'msubai', 0x28: 'adda', 0x29: 'madda', 0x2A: 'mula', 0x2C: 'suba', 0x2D: 'msuba', 0x2E: 'opmula',
             0x2F: 'nop'}
    n = names.get(code, 'us%03x' % code)
    if n == 'nop':
        return 'nop'
    if n.startswith('itof') or n.startswith('ftoi') or n == 'abs':
        return '%s.%s %s, %s' % (n, d, f(ft), f(fs))
    if n == 'clipw':
        return 'clipw.xyz %s, %s.w' % (f(fs), f(ft))
    if n.endswith('q') or n.endswith('ai'):
        return '%s.%s ACC, %s, %s' % (n, d, f(fs), 'Q' if n.endswith('q') else 'I')
    return '%s.%s ACC, %s, %s' % (n, d, f(fs), f(ft))


def simm(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def lower(w, pc):
    it, is_, id_ = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
    i11 = simm(w & 0x7FF, 11)
    d = dest(w)
    top = w >> 25
    if top == 0x40:
        op = w & 63
        if op < 0x3C:
            n = {0x30: 'iadd', 0x31: 'isub', 0x32: 'iaddi', 0x34: 'iand', 0x35: 'ior'}.get(op, 'l%02x' % op)
            if n == 'iaddi':
                return 'iaddi vi%02d, vi%02d, %d' % (it, is_, simm((w >> 6) & 31, 5))
            return '%s vi%02d, vi%02d, vi%02d' % (n, id_, is_, it)
        code = ((w >> 6) & 31) << 2 | (op & 3)
        fsf, ftf = BC[(w >> 21) & 3], BC[(w >> 23) & 3]
        n = {0x30: 'move', 0x31: 'mr32', 0x34: 'lqi', 0x35: 'sqi', 0x36: 'lqd', 0x37: 'sqd', 0x38: 'div', 0x39: 'sqrt',
             0x3A: 'rsqrt', 0x3B: 'waitq', 0x3C: 'mtir', 0x3D: 'mfir', 0x3E: 'ilwr', 0x3F: 'iswr', 0x40: 'rnext',
             0x41: 'rget', 0x42: 'rinit', 0x43: 'rxor', 0x64: 'mfp', 0x68: 'xtop', 0x69: 'xitop', 0x6C: 'xgkick',
             0x70: 'esadd', 0x71: 'ersadd', 0x72: 'eleng', 0x73: 'erleng', 0x74: 'eatanxy', 0x75: 'eatanxz',
             0x76: 'esum', 0x78: 'esqrt', 0x79: 'ersqrt', 0x7A: 'ercpr', 0x7B: 'waitp', 0x7C: 'esin', 0x7D: 'eatan',
             0x7E: 'eexp'}.get(code, 'ls%03x' % code)
        if n in ('move', 'mr32'):
            return '%s.%s vf%02d, vf%02d' % (n, d, it, is_)
        if n == 'lqi':
            return 'lqi.%s vf%02d, (vi%02d++)' % (d, it, is_)
        if n == 'sqi':
            return 'sqi.%s vf%02d, (vi%02d++)' % (d, is_, it)
        if n == 'lqd':
            return 'lqd.%s vf%02d, (--vi%02d)' % (d, it, is_)
        if n == 'sqd':
            return 'sqd.%s vf%02d, (--vi%02d)' % (d, is_, it)
        if n == 'div':
            return 'div Q, vf%02d%s, vf%02d%s' % (is_, fsf, it, ftf)
        if n in ('sqrt', 'rsqrt'):
            return '%s Q, %svf%02d%s' % (n, ('vf%02d%s, ' % (is_, fsf)) if n == 'rsqrt' else '', it, ftf)
        if n == 'mtir':
            return 'mtir vi%02d, vf%02d%s' % (it, is_, fsf)
        if n == 'mfir':
            return 'mfir.%s vf%02d, vi%02d' % (d, it, is_)
        if n in ('ilwr', 'iswr'):
            return '%s.%s vi%02d, (vi%02d)' % (n, d, it, is_)
        if n in ('xtop', 'xitop'):
            return '%s vi%02d' % (n, it)
        if n == 'xgkick':
            return 'xgkick vi%02d' % is_
        if n == 'mfp':
            return 'mfp.%s vf%02d, P' % (d, it)
        if n in ('waitq', 'waitp'):
            return n
        if n.startswith('e'):
            return '%s P, vf%02d%s' % (n, is_, fsf if n in ('esin', 'eatan', 'eexp', 'esqrt', 'ersqrt', 'ercpr') else '')
        return n
    n = {0x00: 'lq', 0x01: 'sq', 0x04: 'ilw', 0x05: 'isw', 0x08: 'iaddiu', 0x09: 'isubiu', 0x10: 'fceq', 0x11: 'fcset',
         0x12: 'fcand', 0x13: 'fcor', 0x14: 'fseq', 0x15: 'fsset', 0x16: 'fsand', 0x17: 'fsor', 0x18: 'fmeq',
         0x1A: 'fmand', 0x1B: 'fmor', 0x1C: 'fcget', 0x20: 'b', 0x21: 'bal', 0x24: 'jr', 0x25: 'jalr', 0x28: 'ibeq',
         0x29: 'ibne', 0x2C: 'ibltz', 0x2D: 'ibgtz', 0x2E: 'iblez', 0x2F: 'ibgez'}.get(top, 'op%02x' % top)
    tgt = (pc + 1 + i11) & 0x7FF
    if n == 'lq':
        return 'lq.%s vf%02d, %d(vi%02d)' % (d, it, i11, is_)
    if n == 'sq':
        return 'sq.%s vf%02d, %d(vi%02d)' % (d, is_, i11, it)
    if n in ('ilw', 'isw'):
        return '%s.%s vi%02d, %d(vi%02d)' % (n, d, it, i11, is_)
    if n in ('iaddiu', 'isubiu'):
        return '%s vi%02d, vi%02d, 0x%x' % (n, it, is_, ((w >> 21) & 15) << 11 | (w & 0x7FF))
    if n in ('fcset', 'fceq', 'fcand', 'fcor'):
        return '%s 0x%06x' % (n, w & 0xFFFFFF)
    if n in ('fcget',):
        return 'fcget vi%02d' % it
    if n in ('fseq', 'fsset', 'fsand', 'fsor'):
        return '%s vi%02d, 0x%03x' % (n, it, ((w >> 21) & 1) << 11 | (w & 0x7FF))
    if n in ('fmeq', 'fmand', 'fmor'):
        return '%s vi%02d, vi%02d' % (n, it, is_)
    if n in ('b', 'bal'):
        return ('b 0x%03x' % tgt) if n == 'b' else 'bal vi%02d, 0x%03x' % (it, tgt)
    if n in ('jr', 'jalr'):
        return 'jr vi%02d' % is_ if n == 'jr' else 'jalr vi%02d, vi%02d' % (it, is_)
    if n in ('ibeq', 'ibne'):
        return '%s vi%02d, vi%02d, 0x%03x' % (n, it, is_, tgt)
    if n.startswith('ib'):
        return '%s vi%02d, 0x%03x' % (n, is_, tgt)
    return '%s ?%08x' % (n, w)


def main():
    img = bytes(vu1_image.build(sys.argv[1]))
    a = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0
    b = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x7FF
    for pc in range(a, b + 1):
        lo, hi = struct.unpack_from('<II', img, pc * 8)
        flags = ''.join(c for c, bit in zip('EMDT', (30, 29, 28, 27)) if hi >> bit & 1)
        low = ('loi %g' % struct.unpack('<f', struct.pack('<I', lo))[0]) if hi >> 31 & 1 else lower(lo, pc)
        print('%03x %-4s %-38s %s' % (pc, flags, upper(hi), low))


if __name__ == '__main__':
    main()
