"""The game-art program icon, made from the owner's own disc: one of the two house crests (the Lancastrian red rose
shield or the Yorkist white rose medallion) from the crest panels in DATA/TEXSYS.MRG, cut out of its frame and striped
background and scaled to fill the icon. The result is game art, so it is written outside the repository, by default to
../DotR-PC-private/dotr.ico, which the loader build picks up on its own (see loader/CMakeLists.txt). Never commit it.
Needs Pillow.
    py loader/game_icon.py <disc.iso> [lancaster|york] [out.ico | out.png]
    py loader/game_icon.py <disc.iso> sheet out.png       (the whole crest picture, for checking)

How the picture is read: a TEXSYS picture ("RH2") is a DMA chain of VIF DIRECT packets carrying GS image uploads
(BITBLTBUF/TRXPOS/TRXREG/TRXDIR, then IMAGE data), plus the TEX0 the game draws it with. We replay the uploads into a
model of GS memory and read the texture back through TEX0 and its CLUT, as the GS would. The address layouts are
gfx/gs_mem.c's."""
import os, struct, sys
from PIL import Image

PICTURE = 5          # TEXSYS picture holding the two crest panels (256x128: Lancaster left, York right)

# ---- ISO9660 (as tools/iso_get.py) ----


def iso_file(iso_path, want):
    f = open(iso_path, 'rb')
    read = lambda lba, n: (f.seek(lba * 2048), f.read(n))[1]
    pvd = read(16, 2048)
    assert pvd[1:6] == b'CD001', 'not an ISO9660 image'
    lba, size = struct.unpack_from('<I', pvd, 158)[0], struct.unpack_from('<I', pvd, 166)[0]
    for part in want.split('/'):
        data, i, found = read(lba, size), 0, None
        while i < len(data):
            n = data[i]
            if n == 0:
                i = (i // 2048 + 1) * 2048
                continue
            if data[i + 33:i + 33 + data[i + 32]].decode('ascii', 'replace').split(';')[0].upper() == part:
                found = (struct.unpack_from('<I', data, i + 2)[0], struct.unpack_from('<I', data, i + 10)[0])
                break
            i += n
        if not found:
            sys.exit('%s not on the disc' % want)
        lba, size = found
    return read(lba, size)

# ---- GS memory (layouts from gfx/gs_mem.c) ----


BLK32 = [[0, 1, 4, 5, 16, 17, 20, 21], [2, 3, 6, 7, 18, 19, 22, 23], [8, 9, 12, 13, 24, 25, 28, 29],
         [10, 11, 14, 15, 26, 27, 30, 31]]
BLK16 = [[0, 2, 8, 10], [1, 3, 9, 11], [4, 6, 12, 14], [5, 7, 13, 15], [16, 18, 24, 26], [17, 19, 25, 27],
         [20, 22, 28, 30], [21, 23, 29, 31]]
COL32 = [[0, 1, 4, 5, 8, 9, 12, 13], [2, 3, 6, 7, 10, 11, 14, 15], [16, 17, 20, 21, 24, 25, 28, 29],
         [18, 19, 22, 23, 26, 27, 30, 31], [32, 33, 36, 37, 40, 41, 44, 45], [34, 35, 38, 39, 42, 43, 46, 47],
         [48, 49, 52, 53, 56, 57, 60, 61], [50, 51, 54, 55, 58, 59, 62, 63]]
COL8_EVEN = [[0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54],
             [8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62],
             [33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23],
             [41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31]]
COL8_ODD = [[32, 36, 48, 52, 0, 4, 16, 20, 34, 38, 50, 54, 2, 6, 18, 22],
            [40, 44, 56, 60, 8, 12, 24, 28, 42, 46, 58, 62, 10, 14, 26, 30],
            [1, 5, 17, 21, 33, 37, 49, 53, 3, 7, 19, 23, 35, 39, 51, 55],
            [9, 13, 25, 29, 41, 45, 57, 61, 11, 15, 27, 31, 43, 47, 59, 63]]
COL4_EVEN = [[0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106, 4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110],
             [16, 24, 48, 56, 80, 88, 112, 120, 18, 26, 50, 58, 82, 90, 114, 122, 20, 28, 52, 60, 84, 92, 116, 124, 22, 30, 54, 62, 86, 94, 118, 126],
             [65, 73, 97, 105, 1, 9, 33, 41, 67, 75, 99, 107, 3, 11, 35, 43, 69, 77, 101, 109, 5, 13, 37, 45, 71, 79, 103, 111, 7, 15, 39, 47],
             [81, 89, 113, 121, 17, 25, 49, 57, 83, 91, 115, 123, 19, 27, 51, 59, 85, 93, 117, 125, 21, 29, 53, 61, 87, 95, 119, 127, 23, 31, 55, 63]]
COL4_ODD = [[64, 72, 96, 104, 0, 8, 32, 40, 66, 74, 98, 106, 2, 10, 34, 42, 68, 76, 100, 108, 4, 12, 36, 44, 70, 78, 102, 110, 6, 14, 38, 46],
            [80, 88, 112, 120, 16, 24, 48, 56, 82, 90, 114, 122, 18, 26, 50, 58, 84, 92, 116, 124, 20, 28, 52, 60, 86, 94, 118, 126, 22, 30, 54, 62],
            [1, 9, 33, 41, 65, 73, 97, 105, 3, 11, 35, 43, 67, 75, 99, 107, 5, 13, 37, 45, 69, 77, 101, 109, 7, 15, 39, 47, 71, 79, 103, 111],
            [17, 25, 49, 57, 81, 89, 113, 121, 19, 27, 51, 59, 83, 91, 115, 123, 21, 29, 53, 61, 85, 93, 117, 125, 23, 31, 55, 63, 87, 95, 119, 127]]
COL16 = [[0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27], [4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31],
         [32, 34, 40, 42, 48, 50, 56, 58, 33, 35, 41, 43, 49, 51, 57, 59], [36, 38, 44, 46, 52, 54, 60, 62, 37, 39, 45, 47, 53, 55, 61, 63],
         [64, 66, 72, 74, 80, 82, 88, 90, 65, 67, 73, 75, 81, 83, 89, 91], [68, 70, 76, 78, 84, 86, 92, 94, 69, 71, 77, 79, 85, 87, 93, 95],
         [96, 98, 104, 106, 112, 114, 120, 122, 97, 99, 105, 107, 113, 115, 121, 123],
         [100, 102, 108, 110, 116, 118, 124, 126, 101, 103, 109, 111, 117, 119, 125, 127]]
PSMCT32, PSMCT16, PSMT8, PSMT4 = 0x00, 0x02, 0x13, 0x14


def block(bp, page, b):
    return (bp + page * 32 + b) & 0x3FFF


def addr32(bp, bw, x, y):      # word address
    return block(bp, (y >> 5) * bw + (x >> 6), BLK32[(y >> 3) & 3][(x >> 3) & 7]) * 64 + COL32[y & 7][x & 7]


def addr16(bp, bw, x, y):      # halfword address
    return block(bp, (y >> 6) * bw + (x >> 6), BLK16[(y >> 3) & 7][(x >> 4) & 3]) * 128 + COL16[y & 7][x & 15]


def addr8(bp, bw, x, y):       # byte address
    c = (y >> 2) & 3
    o = (COL8_ODD if c & 1 else COL8_EVEN)[y & 3][x & 15]
    return block(bp, (y >> 6) * (bw >> 1) + (x >> 7), BLK32[(y >> 4) & 3][(x >> 4) & 7]) * 256 + c * 64 + o


def addr4(bp, bw, x, y):       # nibble address
    c = (y >> 2) & 3
    o = (COL4_ODD if c & 1 else COL4_EVEN)[y & 3][x & 31]
    return block(bp, (y >> 7) * (bw >> 1) + (x >> 7), BLK16[(y >> 4) & 7][(x >> 5) & 3]) * 512 + c * 128 + o


CLUT_BP = 0x3000      # where we put the palette: any block clear of the picture


class GS:
    """Just enough GS for host-to-local image transfers. The picture's uploads all say GS address 0 and so does its
    TEX0: the game picks the addresses when it loads it. We place them as the TEX0 expects: the palette upload (the
    CLUT's format, at most 16x16) at CLUT_BP, and the picture's uploads one after another from block 0, each filling
    whole pages."""
    def __init__(self, clut_psm):
        self.mem = bytearray(4 << 20)
        self.clut_psm, self.next_bp = clut_psm, 0
        self.bitbltbuf = self.trxpos = self.trxreg = 0
        self.pending = None                       # (psm, bp, bw, x0, y0, w, h, next pixel index)

    def reg(self, r, v):
        if r == 0x50: self.bitbltbuf = v
        elif r == 0x51: self.trxpos = v
        elif r == 0x52: self.trxreg = v
        elif r == 0x53 and (v & 3) == 0:          # host -> local
            b = self.bitbltbuf
            psm, bp, bw = (b >> 56) & 63, (b >> 32) & 0x3FFF, (b >> 48) & 63
            x0, y0 = (self.trxpos >> 32) & 0x7FF, (self.trxpos >> 48) & 0x7FF
            w, h = self.trxreg & 0xFFF, (self.trxreg >> 32) & 0xFFF
            assert bp == 0 and x0 == 0 and y0 == 0, 'expected an unplaced upload'
            if psm == self.clut_psm and w <= 16 and h <= 16:
                bp = CLUT_BP
            else:
                assert psm == PSMCT32 and w == 64 * bw and h % 32 == 0, 'expected whole 32-bit pages'
                bp, self.next_bp = self.next_bp, self.next_bp + (h // 32) * bw * 32
            self.pending = [psm, bp, bw, x0, y0, w, h, 0]

    def image(self, data):
        if not self.pending: return
        psm, bp, bw, x0, y0, w, h, i = self.pending
        if psm == PSMCT32:
            vals = struct.unpack_from('<%dI' % (len(data) // 4), data)
            for v in vals:
                if i >= w * h: break
                struct.pack_into('<I', self.mem, addr32(bp, bw, x0 + i % w, y0 + i // w) * 4, v); i += 1
        elif psm == PSMCT16:
            for v in struct.unpack_from('<%dH' % (len(data) // 2), data):
                if i >= w * h: break
                struct.pack_into('<H', self.mem, addr16(bp, bw, x0 + i % w, y0 + i // w) * 2, v); i += 1
        elif psm == PSMT8:
            for v in data:
                if i >= w * h: break
                self.mem[addr8(bp, bw, x0 + i % w, y0 + i // w)] = v; i += 1
        elif psm == PSMT4:
            for byte in data:
                for v in (byte & 15, byte >> 4):
                    if i >= w * h: break
                    a = addr4(bp, bw, x0 + i % w, y0 + i // w)
                    self.mem[a >> 1] = (self.mem[a >> 1] & (0xF0 >> (a & 1) * 4)) | (v << (a & 1) * 4); i += 1
        else:
            sys.exit('upload format 0x%02x not handled' % psm)
        self.pending[7] = i

    def gif(self, d):
        p = 0
        while p + 16 <= len(d):
            lo, hi = struct.unpack_from('<QQ', d, p); p += 16
            nloop, flg, nreg = lo & 0x7FFF, (lo >> 58) & 3, (lo >> 60) & 15 or 16
            if flg == 0:                          # PACKED; only A+D is used here
                for _ in range(nloop * nreg):
                    v, r = struct.unpack_from('<QQ', d, p); p += 16
                    self.reg(r & 0xFF, v)
            elif flg == 2:                        # IMAGE
                self.image(d[p:p + nloop * 16]); p += nloop * 16
            else:
                sys.exit('GIF REGLIST not handled')

    def vif(self, d):
        p = 0
        while p + 4 <= len(d):
            code = struct.unpack_from('<I', d, p)[0]; p += 4
            cmd = (code >> 24) & 0x7F
            if cmd in (0x50, 0x51):               # DIRECT / DIRECTHL: imm quadwords of GIF data
                n = (code & 0xFFFF or 0x10000) * 16
                self.gif(d[p:p + n]); p += n
            elif cmd not in (0x00, 0x10, 0x11, 0x13):   # NOP, FLUSHE, FLUSH, FLUSHA
                sys.exit('VIF code 0x%08x not handled' % code)

    def dma(self, d, start):
        """A DMA source chain (addresses relative to the picture), its tags' upper halves going to the VIF."""
        p, stack, vif = start, [], bytearray()
        for _ in range(100000):
            lo, = struct.unpack_from('<Q', d, p)
            qwc, tid, a = lo & 0xFFFF, (lo >> 28) & 7, (lo >> 32) & 0x7FFFFFF0
            vif += d[p + 8:p + 16]
            if tid == 3:      vif += d[a:a + qwc * 16]; p += 16                       # ref
            elif tid == 1:    vif += d[p + 16:p + 16 + qwc * 16]; p += 16 + qwc * 16  # cnt
            elif tid == 2:    vif += d[p + 16:p + 16 + qwc * 16]; p = a               # next
            elif tid == 5:    vif += d[p + 16:p + 16 + qwc * 16]; stack.append(p + 16 + qwc * 16); p = a  # call
            elif tid == 6:                                                            # ret
                if not stack: break          # the chain's last call returns into the palette block's ret: done
                vif += d[p + 16:p + 16 + qwc * 16]
                p = stack.pop()
            elif tid == 7:    vif += d[p + 16:p + 16 + qwc * 16]; break               # end
            else: sys.exit('DMA tag id %d not handled' % tid)
        self.vif(bytes(vif))


def picture(mrg, index):
    """Picture `index` of a TEXSYS-style archive as an RGBA image."""
    offs, p = [], mrg.find(b'RH2\0')
    while p >= 0:
        offs.append(p); p = mrg.find(b'RH2\0', p + 4)
    d = mrg[offs[index]:]
    tex0, = struct.unpack_from('<Q', d, 0x30)
    w, h = struct.unpack_from('<HH', d, 0x54)
    tbp, tbw, psm = tex0 & 0x3FFF, (tex0 >> 14) & 63, (tex0 >> 20) & 63
    cpsm, csm, csa = (tex0 >> 51) & 15, (tex0 >> 55) & 1, (tex0 >> 56) & 31
    assert cpsm in (PSMCT32, PSMCT16) and csm == 0, 'only CSM1 palettes handled'
    gs = GS(cpsm)
    gs.dma(d, struct.unpack_from('<I', d, 0x10)[0])
    cbp = CLUT_BP

    def clut(i):          # CSM1: a 16x16 (8-bit) or 8x2 (4-bit) block of entries, rows 8-15 and 16-23 swapped
        i += csa * 16
        x, y = (i & 7) | ((i & 0x10) >> 1), ((i >> 5) << 1) | ((i >> 3) & 1)
        if cpsm == PSMCT16:   # A1B5G5R5; the top bit picks opaque or see-through
            v, = struct.unpack_from('<H', gs.mem, addr16(cbp, 1, x, y) * 2)
            return (v & 31) * 255 // 31, (v >> 5 & 31) * 255 // 31, (v >> 10 & 31) * 255 // 31, 255 if v & 0x8000 else 0
        r, g, b, a = gs.mem[addr32(cbp, 1, x, y) * 4:addr32(cbp, 1, x, y) * 4 + 4]
        return r, g, b, min(255, a * 2)    # GS alpha 0x80 = opaque
    pal = [clut(i) for i in range(256 if psm == PSMT8 else 16)]
    im = Image.new('RGBA', (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            if psm == PSMT8:
                v = gs.mem[addr8(tbp, tbw, x, y)]
            elif psm == PSMT4:
                a = addr4(tbp, tbw, x, y); v = (gs.mem[a >> 1] >> (a & 1) * 4) & 15
            else:
                sys.exit('texture format 0x%02x not handled' % psm)
            px[x, y] = pal[v]
    return im

# ---- the crest out of its panel ----


def crest(panel, ring=False):
    """The crest of a 128x128 panel, without the gilded frame or the striped background behind it. The background is
    1-pixel stripes with see-through gaps between them; a stripe pixel is one with see-through pixels left and right."""
    W, H = panel.size
    px = panel.load()
    op = [[px[x, y][3] > 0 for x in range(W)] for y in range(H)]
    keep = [[op[y][x] and not (0 < x < W - 1 and not op[y][x - 1] and not op[y][x + 1]) for x in range(W)]
            for y in range(H)]
    # stripes run every 5th column; their dark pixels left on the crest's outline are peeled off
    phase = max(range(5), key=lambda k: sum(op[y][x] and not keep[y][x] for y in range(H) for x in range(k, W, 5)))
    for _ in range(3):
        for y in range(H):
            for x in range(phase, W - 1, 5):
                if x and keep[y][x] and (not keep[y][x - 1] or not keep[y][x + 1]):
                    r, g, b, a = px[x, y]
                    if max(r, g, b) - min(r, g, b) < 24 and max(r, g, b) < 120:
                        keep[y][x] = False
    # connected pieces: keep those that do not touch the panel's edge (the frame) and are not specks
    seen, out = set(), Image.new('RGBA', (W, H))
    o = out.load()
    for y0 in range(H):
        for x0 in range(W):
            if not keep[y0][x0] or (x0, y0) in seen: continue
            st, comp = [(x0, y0)], []
            seen.add((x0, y0))
            while st:
                x, y = st.pop(); comp.append((x, y))
                for q in ((x + 1, y), (x - 1, y), (x, y + 1), (x, y - 1)):
                    if 0 <= q[0] < W and 0 <= q[1] < H and keep[q[1]][q[0]] and q not in seen:
                        seen.add(q); st.append(q)
            if len(comp) >= 8 and not any(x in (0, W - 1) or y in (0, H - 1) for x, y in comp):
                for p in comp: o[p] = px[p]
    # a round crest (ring=True): light specks left just outside its dark outline
    for _ in range(3 if ring else 0):
        kill = [(x, y) for y in range(H) for x in range(W)
                if o[x, y][3] and max(o[x, y][:3]) > 110 and o[x, y][2] <= o[x, y][0] + 20
                and any(not (0 <= x + dx < W and 0 <= y + dy < H) or o[x + dx, y + dy][3] == 0
                        for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1)))]
        for p in kill: o[p] = (0, 0, 0, 0)
    return out.crop(out.getbbox())


def icon(im, out):
    """`im` scaled so its longer side fills the icon, centred, at the sizes Windows asks for."""
    S = 1024
    k = S / max(im.size)
    im = im.resize((round(im.width * k), round(im.height * k)), Image.LANCZOS)
    big = Image.new('RGBA', (S, S))
    big.alpha_composite(im, ((S - im.width) // 2, (S - im.height) // 2))
    sizes = [256, 128, 64, 48, 40, 32, 24, 20, 16]
    imgs = [big.resize((s, s), Image.LANCZOS) for s in sizes]
    imgs[0].save(out, sizes=[(s, s) for s in sizes], append_images=imgs[1:])


if __name__ == '__main__':
    if len(sys.argv) < 2: sys.exit(__doc__)
    which = sys.argv[2] if len(sys.argv) > 2 else 'lancaster'
    out = sys.argv[3] if len(sys.argv) > 3 else os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..',
                                                           'DotR-PC-private', 'dotr.ico')
    assert which in ('lancaster', 'york', 'sheet'), 'crest: lancaster or york (or sheet: the whole picture, as .png)'
    sheet = picture(iso_file(sys.argv[1], 'DATA/TEXSYS.MRG'), PICTURE)
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    if which == 'sheet':
        sheet.save(out)
    else:
        x0 = 0 if which == 'lancaster' else 128
        im = crest(sheet.crop((x0, 0, x0 + 128, 128)), ring=which == 'york')
        im.save(out) if out.lower().endswith('.png') else icon(im, out)
    print('%s -> %s' % (which, os.path.abspath(out)))
