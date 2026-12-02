"""vu1clip.py - the game's VU1 clipper, per triangle (micro pairs 0x382-0x575), as straight C (used by gen_vu1x.py).

gfx/vu1hle.h runs the clipper's packet loop itself and, for each culled triangle, used to hand pairs 0x382..0x575 to
the translation (timed, generic). This emits that code as one C function, clip_tri_x(): one statement per
instruction on local registers. What makes it exact without timing (docs/NATIVE_GFX.md): every FCAND/FCOR there is
at least 4 pairs after the last CLIP/FCSET, every Q read 7 or more after its DIV or behind a WAITQ, and no
instruction reads MAC or status flags; within a pair both units read before either writes, branches run their delay
slot, a lower write to the register the upper one writes is dropped, as vu1.c's pair_step does. The arithmetic is
SSE under the run's round-toward-zero / flush-to-zero mode with an overflow mark (any value at or beyond FLT_MAX, an
odd MAX/MINI operand, a DIV by zero); a triangle that sets it is put back (stores undone, kicks not made) and the
caller clips it with the translation. Returns 1 when done (registers, memory and kicks committed), 0 when put back.
"""
import struct

LO_PC, HI_PC = 0x382, 0x576        # the range; reaching HI_PC ends the triangle


def imm11(w):
    v = w & 0x7FF
    return v - 0x800 if v & 0x400 else v


def imm5(w):
    v = (w >> 6) & 31
    return v - 32 if v & 16 else v


def lanes(dest):
    """dest (x=8 y=4 z=2 w=1) -> movemask lane bits (x=1 y=2 z=4 w=8)"""
    return ((dest >> 3) & 1) | (((dest >> 2) & 1) << 1) | (((dest >> 1) & 1) << 2) | ((dest & 1) << 3)


def upper(hi):
    """C statements computing the upper instruction into its pending result, and the commit statements."""
    op = hi & 63
    dest = (hi >> 21) & 15
    ft, fs, fd = (hi >> 16) & 31, (hi >> 11) & 31, (hi >> 6) & 31
    L = lanes(dest)
    if op >= 0x3C:
        code = ((hi >> 6) & 31) << 2 | (op & 3)
        if code == 0x2F:
            return [], []
        if code < 0x10 or 0x18 <= code < 0x1C:
            kind = {0: 'add', 1: 'sub', 2: 'madd', 3: 'msub', 6: 'mul'}[code >> 2]
            return fmac(kind, dest, 'f[%d]' % fs, 'BC(f[%d], %d)' % (ft, code & 3), 'acc')
        if 0x10 <= code <= 0x13:   # ITOF0/4/12/15
            sc = [1.0, 1.0 / 16, 1.0 / 4096, 1.0 / 32768][code & 3]
            if ft == 0:
                return [], []
            return (['tu = _mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(f[%d])), _mm_set1_ps(%.10gf));' % (fs, sc)],
                    ['f[%d] = BLEND(f[%d], tu, %d);' % (ft, ft, dest)])
        if 0x14 <= code <= 0x17:   # FTOI0/4/12/15
            sc = [1.0, 16.0, 4096.0, 32768.0][code & 3]
            if ft == 0:
                return [], []
            return (['tu = cl_ftoi(f[%d], %.1ff);' % (fs, sc)], ['f[%d] = BLEND(f[%d], tu, %d);' % (ft, ft, dest)])
        if code == 0x1F:           # CLIPw fs.xyz, ft.w
            return (['tclip = cl_clip(clip, f[%d], f[%d]);' % (fs, ft)], ['clip = tclip;'])
        if code == 0x1C:
            return fmac('mul', dest, 'f[%d]' % fs, 'QV', 'acc')
        if code == 0x1E:
            return fmac('mul', dest, 'f[%d]' % fs, 'IV', 'acc')
        if code in (0x28, 0x29, 0x2A, 0x2C, 0x2D):
            kind = {0x28: 'add', 0x29: 'madd', 0x2A: 'mul', 0x2C: 'sub', 0x2D: 'msub'}[code]
            return fmac(kind, dest, 'f[%d]' % fs, 'f[%d]' % ft, 'acc')
        if code in (0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27):
            kind = ['add', 'madd', 'add', 'madd', 'sub', 'msub', 'sub', 'msub'][code - 0x20]
            return fmac(kind, dest, 'f[%d]' % fs, 'QV' if code in (0x20, 0x21, 0x24, 0x25) else 'IV', 'acc')
        raise ValueError('vu1clip: upper special %03x at not handled' % code)
    tgt = 'f[%d]' % fd
    if op < 0x1C:
        kind = ['add', 'sub', 'madd', 'msub', 'max', 'mini', 'mul'][op >> 2]
        return fmac(kind, dest, 'f[%d]' % fs, 'BC(f[%d], %d)' % (ft, op & 3), tgt, fd)
    table = {0x1C: ('mul', 'QV'), 0x1D: ('max', 'IV'), 0x1E: ('mul', 'IV'), 0x1F: ('mini', 'IV'), 0x20: ('add', 'QV'),
             0x21: ('madd', 'QV'), 0x22: ('add', 'IV'), 0x23: ('madd', 'IV'), 0x24: ('sub', 'QV'), 0x25: ('msub', 'QV'),
             0x26: ('sub', 'IV'), 0x27: ('msub', 'IV'), 0x28: ('add', None), 0x29: ('madd', None), 0x2A: ('mul', None),
             0x2B: ('max', None), 0x2C: ('sub', None), 0x2D: ('msub', None), 0x2F: ('mini', None)}
    if op not in table:
        raise ValueError('vu1clip: upper op %02x not handled' % op)
    kind, t = table[op]
    return fmac(kind, dest, 'f[%d]' % fs, t or 'f[%d]' % ft, tgt, fd)


def fmac(kind, dest, a, t, tgt, fd=None):
    if fd == 0:
        return [], []
    L = lanes(dest)
    c = []
    if kind in ('add', 'sub', 'mul'):
        c.append('tu = _mm_%s_ps(%s, %s);' % (kind, a, t))
        c.append('bad |= MM(BIG(tu)) & %d;' % L)
    elif kind in ('madd', 'msub'):
        c.append('tp = _mm_mul_ps(%s, %s);' % (a, t))
        c.append('tu = _mm_%s_ps(acc, tp);' % ('add' if kind == 'madd' else 'sub'))
        c.append('bad |= (MM(BIG(tp)) | MM(BIG(tu))) & %d;' % L)
    else:   # max, mini on ordinary values (an odd operand: put back)
        c.append('bad |= (MM(ODD(%s)) | MM(ODD(%s))) & %d;' % (a, t, L))
        c.append('tu = cl_%s(%s, %s);' % ('max' if kind == 'max' else 'min', a, t))
    return c, ['%s = BLEND(%s, tu, %d);' % (tgt, tgt, dest)]


def lower(lo, hi, pc):
    """(statements before the commits, commits, branch: None | (cond C expression, target))"""
    if hi & 0x80000000:      # I bit: the lower word is I
        return [], ['ib = 0x%08Xu;' % lo], None
    it, is_, id_ = (lo >> 16) & 31, (lo >> 11) & 31, (lo >> 6) & 31
    dest = (lo >> 21) & 15
    top = lo >> 25
    i11 = imm11(lo)
    pre, com, br = [], [], None
    if top == 0x40:
        op = lo & 63
        if op < 0x3C:
            if op == 0x32:
                if it:
                    pre.append('tvi = (u16)(vi[%d] + (%d));' % (is_, imm5(lo)))
                    com.append('vi[%d] = tvi;' % it)
                return pre, com, None
            e = {0x30: '+', 0x31: '-', 0x34: '&', 0x35: '|'}[op]
            if id_:
                pre.append('tvi = (u16)(vi[%d] %s vi[%d]);' % (is_, e, it))
                com.append('vi[%d] = tvi;' % id_)
            return pre, com, None
        code = ((lo >> 6) & 31) << 2 | (op & 3)
        fsf, ftf = (lo >> 21) & 3, (lo >> 23) & 3
        if code == 0x30:      # MOVE
            if it:
                pre.append('tl = f[%d];' % is_)
                com.append('LWRITE(%d, %d);' % (it, dest))
            return pre, com, None
        if code == 0x31:      # MR32
            if it:
                pre.append('tl = _mm_shuffle_ps(f[%d], f[%d], _MM_SHUFFLE(0, 3, 2, 1));' % (is_, is_))
                com.append('LWRITE(%d, %d);' % (it, dest))
            return pre, com, None
        if code == 0x34:      # LQI ft, (is++)
            pre.append('tl = LD(vi[%d]);' % is_)
            com.append('LWRITE(%d, %d);' % (it, dest) if it else '')
            pre.append('tvi2 = (u16)(vi[%d] + 1);' % is_)
            com.append('vi[%d] = tvi2;' % is_ if is_ else '')
            return pre, com, None
        if code == 0x35:      # SQI fs, (it++)
            pre.append('if (!ST(vi[%d], f[%d], %d)) goto fail;' % (it, is_, dest))
            if it:
                pre.append('tvi2 = (u16)(vi[%d] + 1);' % it)
                com.append('vi[%d] = tvi2;' % it)
            return pre, com, None
        if code == 0x38:      # DIV Q, fs.fsf, ft.ftf
            pre.append('if (!cl_div(&tq, LANEU(f[%d], %d), LANEU(f[%d], %d))) goto fail;' % (is_, fsf, it, ftf))
            com.append('qb = tq;')
            return pre, com, None
        if code == 0x3B:      # WAITQ
            return [], [], None
        if code == 0x3D:      # MFIR
            if it:
                pre.append('tl = _mm_castsi128_ps(_mm_set1_epi32((s16)vi[%d]));' % is_)
                com.append('LWRITE(%d, %d);' % (it, dest))
            return pre, com, None
        if code == 0x3C:      # MTIR
            if it:
                pre.append('tvi = (u16)LANEU(f[%d], %d);' % (is_, fsf))
                com.append('vi[%d] = tvi;' % it)
            return pre, com, None
        if code == 0x6C:      # XGKICK: made when the triangle is committed
            pre.append('if (nk >= 8) goto fail; kick[nk++] = (u32)vi[%d] * 16u;' % is_)
            return pre, com, None
        raise ValueError('vu1clip: lower special %03x at %03x not handled' % (code, pc))
    if top == 0x00:          # LQ
        if it:
            pre.append('tl = LD((u16)(vi[%d] + (%d)));' % (is_, i11))
            com.append('LWRITE(%d, %d);' % (it, dest))
        return pre, com, None
    if top == 0x01:          # SQ
        pre.append('if (!ST((u16)(vi[%d] + (%d)), f[%d], %d)) goto fail;' % (it, i11, is_, dest))
        return pre, com, None
    if top == 0x04:          # ILW (the first lane dest names)
        lane = [k for k in range(4) if (dest >> (3 - k)) & 1][0]
        if it:
            pre.append('tvi = (u16)(MEMU((u16)(vi[%d] + (%d)), %d) & 0xFFFF);' % (is_, i11, lane))
            com.append('vi[%d] = tvi;' % it)
        return pre, com, None
    if top == 0x05:          # ISW
        pre.append('if (!STW((u16)(vi[%d] + (%d)), (u32)vi[%d], %d)) goto fail;' % (is_, i11, it, dest))
        return pre, com, None
    if top in (0x08, 0x09):  # IADDIU / ISUBIU
        imm = ((lo >> 21) & 15) << 11 | (lo & 0x7FF)
        if it:
            pre.append('tvi = (u16)(vi[%d] %s 0x%X);' % (is_, '+' if top == 0x08 else '-', imm))
            com.append('vi[%d] = tvi;' % it)
        return pre, com, None
    if top in (0x11, 0x12, 0x13):   # FCSET, FCAND, FCOR on the clip flags (immediate here, see above)
        imm = lo & 0xFFFFFF
        if top == 0x11:
            pre.append('tclip = 0x%06Xu;' % imm)
            com.append('clip = tclip;')
        elif top == 0x12:
            pre.append('tvi1 = (u16)((clip & 0x%06Xu) != 0);' % imm)
            com.append('vi[1] = tvi1;')
        else:
            pre.append('tvi1 = (u16)(((clip | 0x%06Xu) & 0xFFFFFFu) == 0xFFFFFFu);' % imm)
            com.append('vi[1] = tvi1;')
        return pre, com, None
    tgt = (pc + 1 + i11) & 0x7FF
    if top == 0x20:
        return pre, com, ('1', tgt)
    conds = {0x28: 'vi[%d] == vi[%d]' % (it, is_), 0x29: 'vi[%d] != vi[%d]' % (it, is_),
             0x2C: '(s16)vi[%d] < 0' % is_, 0x2D: '(s16)vi[%d] > 0' % is_, 0x2E: '(s16)vi[%d] <= 0' % is_,
             0x2F: '(s16)vi[%d] >= 0' % is_}
    if top in conds:
        return pre, com, (conds[top], tgt)
    raise ValueError('vu1clip: lower op %02x at %03x not handled' % (top, pc))


def generate(img):
    lo = [struct.unpack_from("<I", img, i * 8)[0] for i in range(2048)]
    hi = [struct.unpack_from("<I", img, i * 8 + 4)[0] for i in range(2048)]
    out = ["", "/* ---- vu1clip.py: the clipper's per-triangle part (0x%03X-0x%03X) as C ---- */" % (LO_PC, HI_PC - 1),
           "#define VU1X_CLIP 1",
           "#define BC(v, i) _mm_shuffle_ps((v), (v), _MM_SHUFFLE((i), (i), (i), (i)))",
           "#define MM(m) _mm_movemask_ps(_mm_castsi128_ps(m))",
           "#define BIG(v) big4(v)",
           "#define BLEND(old, nw, d) _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(_mm_castps_si128(nw), dest_mask(d)), _mm_andnot_si128(dest_mask(d), _mm_castps_si128(old))))",
           "#define QV _mm_castsi128_ps(_mm_set1_epi32((int)qb))",
           "#define IV _mm_castsi128_ps(_mm_set1_epi32((int)ib))",
           "#define LD(a) _mm_loadu_ps((const float *)(vu1.mem + (((u32)(a) * 16u) & (VU1_MEM_BYTES - 1))))",
           "#define MEMU(a, k) (((const u32 *)(vu1.mem + (((u32)(a) * 16u) & (VU1_MEM_BYTES - 1))))[k])",
           "#define LANEU(v, k) ((u32)_mm_cvtsi128_si32(_mm_shuffle_epi32(_mm_castps_si128(v), _MM_SHUFFLE((k), (k), (k), (k)))))",
           "#define ST(a, v, d) cl_st(undo_a, undo_v, &nundo, (a), (v), (d))",
           "#define STW(a, w, d) cl_stw(undo_a, undo_v, &nundo, (a), (w), (d))",
           "#define LWRITE(r, d) do { if (!(uw == (r))) f[r] = BLEND(f[r], tl, d); } while (0)",
           "static __forceinline __m128i ODD(__m128 v) { __m128i e = _mm_and_si128(_mm_castps_si128(v), _mm_set1_epi32(0x7F800000)), m = _mm_and_si128(_mm_castps_si128(v), _mm_set1_epi32(0x7FFFFFFF)); return _mm_or_si128(_mm_cmpeq_epi32(e, _mm_set1_epi32(0x7F800000)), _mm_andnot_si128(_mm_cmpeq_epi32(m, _mm_setzero_si128()), _mm_cmpeq_epi32(e, _mm_setzero_si128()))); }",
           "static __forceinline __m128 cl_max(__m128 a, __m128 b) { __m128 m = _mm_cmpge_ps(a, b); return _mm_or_ps(_mm_and_ps(m, a), _mm_andnot_ps(m, b)); }",
           "static __forceinline __m128 cl_min(__m128 a, __m128 b) { __m128 m = _mm_cmple_ps(a, b); return _mm_or_ps(_mm_and_ps(m, a), _mm_andnot_ps(m, b)); }",
           "static __forceinline __m128 cl_ftoi(__m128 v, float sc) { __m128 x = _mm_mul_ps(vf_in4_exact(_mm_castps_si128(v)), _mm_set1_ps(sc)); __m128i r = _mm_cvttps_epi32(x), big = _mm_castps_si128(_mm_cmpge_ps(x, _mm_set1_ps(2147483648.0f))); return _mm_castsi128_ps(_mm_or_si128(_mm_andnot_si128(big, r), _mm_and_si128(big, _mm_set1_epi32(0x7FFFFFFF)))); }",
           "static __forceinline u32 cl_clip(u32 clip, __m128 s, __m128 t) { __m128 sv = vf_in4_exact(_mm_castps_si128(s)), wv = _mm_set1_ps(fabsf(vf_in((u32)_mm_cvtsi128_si32(_mm_shuffle_epi32(_mm_castps_si128(t), 0xFF))))); u32 g = (u32)_mm_movemask_ps(_mm_cmpgt_ps(sv, wv)), l = (u32)_mm_movemask_ps(_mm_cmplt_ps(sv, _mm_sub_ps(_mm_setzero_ps(), wv))); u32 c = (g & 1) | ((l & 1) << 1) | ((g & 2) << 1) | ((l & 2) << 2) | ((g & 4) << 2) | ((l & 4) << 3); return ((clip << 6) | c) & 0xFFFFFF; }",
           "static __forceinline int cl_div(u32 *q, u32 a, u32 b) { u32 dummy; float fa = vf_in(a), fb = vf_in(b), r; if (fb == 0) return 0; r = fa / fb; if (!(fabsf(r) < FLT_MAX)) return 0; *q = vf_out(r, &dummy); return 1; }",
           "static __forceinline int cl_st(u32 *ua, vu_vec *uv, int *n, u32 a, __m128 v, u32 d) { u32 o = (a * 16u) & (VU1_MEM_BYTES - 1); u32 *m = (u32 *)(vu1.mem + o); int k; if (*n >= 512) return 0; ua[*n] = o; memcpy(uv[*n].u, m, 16); (*n)++; for (k = 0; k < 4; k++) if ((d >> (3 - k)) & 1) m[k] = ((const u32 *)&v)[k]; return 1; }",
           "static __forceinline int cl_stw(u32 *ua, vu_vec *uv, int *n, u32 a, u32 w, u32 d) { u32 o = (a * 16u) & (VU1_MEM_BYTES - 1); u32 *m = (u32 *)(vu1.mem + o); int k; if (*n >= 512) return 0; ua[*n] = o; memcpy(uv[*n].u, m, 16); (*n)++; for (k = 0; k < 4; k++) if ((d >> (3 - k)) & 1) m[k] = w; return 1; }",
           "",
           "#pragma clang diagnostic push", "#pragma clang diagnostic ignored \"-Wunused-label\"",
           "static int clip_tri_x(void)",
           "{",
           "    __m128 f[32], acc, tu = _mm_setzero_ps(), tp, tl = _mm_setzero_ps();",
           "    u16 vi[16], tvi = 0, tvi1 = 0, tvi2 = 0;",
           "    u32 qb = vu1.q, ib = vu1.i, clip = clip_latest, tclip = 0, tq = 0, kick[8];",
           "    static u32 undo_a[512];",
           "    static vu_vec undo_v[512];",
           "    int bad = 0, nundo = 0, nk = 0, uw, guard = 0, k;"]
    branches = []
    body = []
    for pc in range(LO_PC, HI_PC):
        u_pre, u_com = upper(hi[pc])
        l_pre, l_com, br = lower(lo[pc], hi[pc], pc)
        # the register the upper unit writes (a lower write there is dropped, as pair_step does)
        uw = -1
        h = hi[pc]
        if u_com and u_com[0].startswith('f['):
            uw = int(u_com[0][2:u_com[0].index(']')])
        body.append("L_%03X:" % pc)
        body.append("    uw = %d;" % uw)
        body += ["    " + x for x in u_pre]
        body += ["    " + x for x in l_pre]
        if br:
            branches.append(pc)
            body.append("    br_%03X = (%s);" % (pc, br[0]))
        body += ["    " + x for x in u_com if x]
        body += ["    " + x for x in l_com if x]
        body.append("    if (bad) goto fail;")
        # after a delay slot: the branch of the pair before
        if pc - 1 in branches:
            tgt = lower(lo[pc - 1], hi[pc - 1], pc - 1)[2][1]
            lab = "L_end" if tgt == HI_PC else ("L_%03X" % tgt if LO_PC <= tgt < HI_PC else None)
            if lab is None:
                raise ValueError('vu1clip: branch at %03x leaves the range (%03x)' % (pc - 1, tgt))
            body.append("    if (br_%03X) { br_%03X = 0; if (++guard > 100000) goto fail; goto %s; }" % (pc - 1, pc - 1, lab))
    out.append("    int " + ", ".join("br_%03X = 0" % p for p in branches) + ";")
    out += ["    for (k = 0; k < 32; k++) f[k] = _mm_loadu_ps(vu1.vf[k].f);",
            "    acc = _mm_loadu_ps(vu1.acc.f);",
            "    memcpy(vi, vu1.vi, sizeof vi);",
            "    {   /* vf0 read through a volatile: the compiler must not know its 1.0, or it folds x * 1.0 (the",
            "         * program's register copy) into x, and a denormal (an address in STQ.w) is not flushed as the VU does */",
            "        static const volatile float vf0[4] = { 0.0f, 0.0f, 0.0f, 1.0f };",
            "        f[0] = _mm_set_ps(vf0[3], vf0[2], vf0[1], vf0[0]);",
            "    }",
            "    vi[0] = 0;",
            "    (void)tu; (void)tp; (void)tl; (void)tvi; (void)tvi1; (void)tvi2; (void)tclip; (void)tq; (void)uw;"]
    out += body
    out += ["    goto L_end;",
            "L_end:",
            "    for (k = 1; k < 32; k++) _mm_storeu_ps(vu1.vf[k].f, f[k]);",
            "    _mm_storeu_ps(vu1.acc.f, acc);",
            "    memcpy(vu1.vi + 1, vi + 1, sizeof vi - sizeof vi[0]);",
            "    vu1.q = qb; vu1.i = ib; vu1.clip = clip_latest = clip;",
            "    for (k = 0; k < nk; k++) xgkick_at(kick[k] & (VU1_MEM_BYTES - 1));",
            "    return 1;",
            "fail:",
            "    while (nundo > 0) { nundo--; memcpy(vu1.mem + undo_a[nundo], undo_v[nundo].u, 16); }",
            "    return 0;",
            "}",
            "#pragma clang diagnostic pop",
            "#undef BC", "#undef MM", "#undef BIG", "#undef BLEND", "#undef QV", "#undef IV", "#undef LD", "#undef MEMU",
            "#undef LANEU", "#undef ST", "#undef STW", "#undef LWRITE",
            ""]
    return "\n".join(out)
