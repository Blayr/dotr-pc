"""Float divisions without the trap (port generator, last step).

The EE FPU has no infinity: x / 0 gives +-FLT_MAX. On the PC the game thread arms the SSE divide-by-zero trap and
runtime/eefloat.c writes the EE's result into the faulting instruction's destination. That is exact, but each trap
is a Windows exception (microseconds): an effect that divides by a zero depth for every vertex took 48,000 of them a
second (the Metal Dragon attack, battle module b408: 15-20 fps).

This pass asks clang which divisions in the generated sources are float divisions (the JSON AST of each file,
compiled with the build's own options) and rewrites `a / b` to `ee_fdiv(a, b)` (gen/out/include/port.h): the same
result as the trap handler (a zero divisor gives FLT_MAX with the sign of the operands' signs; a denormal divisor
counts as zero under the game thread's DAZ, as the hardware's did), and a plain division otherwise, whose rare
overflow or invalid cases still trap as before. `x /= y` becomes `x = ee_fdiv(x, y)` when x is a variable, a member
of one, an element indexed by a variable or a constant, or *p (evaluated twice, without side effects). Divisions in
headers or macros, of other types, and any whose text does not read back exactly as `lhs / rhs` are left alone and
counted.

A product can overflow too, which the EE clamps to +-FLT_MAX and the PC traps for: a product with a division, or
with a call in FMAX_CALLS, as an operand becomes `ee_fmul(a, b)` (the product in double, exact for two floats,
clamped; ShFx_GetDrawSize at a depth of 0 gave Temple of Skulls' attack 143,000 traps).

A float converted to a 32-bit unsigned integer, by a cast or implicitly, becomes `ee_f2u(x)` (see U32 below).

In the functions in SAT_FUNCS every float product, sum and difference (and `*=`, `+=`, `-=` of a plain float) becomes
ee_fmul / ee_fadd / ee_fsub: there the +-FLT_MAX comes through memory (a normalized zero vector, a table filled
earlier), which the rules above cannot follow.

    py gen/fdiv.py [gen/out]     (porter.py runs it on its output)
"""
import json, os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def clang_cl():
    for vs in (os.environ.get('DOTR_VS'), r'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools',
               r'C:\Program Files\Microsoft Visual Studio\2022\Community'):
        if vs:
            p = os.path.join(vs, r'VC\Tools\Llvm\bin\clang-cl.exe')
            if os.path.exists(p):
                return p
    import shutil   # Linux (and a Windows PATH): clang-cl as installed by the distribution or LLVM
    for name in ('clang-cl', 'clang-cl.exe'):
        p = shutil.which(name)
        if p:
            return p
    sys.exit('fdiv.py: clang-cl not found (set DOTR_VS, or put clang-cl on PATH)')


def ast(cl, out, src):
    inc = os.path.join(out, 'include')
    args = [cl, '--target=i686-pc-windows-msvc', '/FIport.h', '/W0', '/clang:-fwrapv', '/clang:-fno-strict-aliasing',
            '/clang:-fno-builtin', '/clang:-ftrivial-auto-var-init=zero', '-Wno-everything', '/I' + inc,
            '/I' + os.path.join(ROOT, 'runtime'), '/I' + os.path.join(ROOT, 'hw'), '/Zs', '-Xclang', '-ast-dump=json', '--', src]
    r = subprocess.run(args, capture_output=True, text=True, encoding='utf-8', errors='replace')
    if not r.stdout.strip():
        raise RuntimeError('clang gave no AST for %s: %s' % (src, r.stderr[:300]))
    return json.loads(r.stdout)


def tag_files(t):
    """Give every location object its file (clang writes 'file' only when it changes, in document order)."""
    cur = [None]

    def loc(d):
        if 'spellingLoc' in d or 'expansionLoc' in d:
            for k in ('spellingLoc', 'expansionLoc'):
                if k in d: loc(d[k])
            d['_macro'] = True
            return
        if 'file' in d: cur[0] = d['file']
        d['_file'] = cur[0]

    def walk(o):
        if isinstance(o, dict):
            for k, v in o.items():
                if k in ('loc',) and isinstance(v, dict):
                    loc(v)
                elif k == 'range' and isinstance(v, dict):
                    for e in ('begin', 'end'):
                        if e in v: loc(v[e])
                else:
                    walk(v)
        elif isinstance(o, list):
            for v in o: walk(v)
    walk(t)


def ftype(n):
    t = n.get('type', {})
    return t.get('desugaredQualType', t.get('qualType'))


def plain(n):
    """A variable, a member of one (through . and ->), an element of one indexed by a variable or a constant, or
    what a variable points to: naming it twice has no side effect."""
    while n.get('kind') in ('ImplicitCastExpr', 'ParenExpr'):
        n = n['inner'][0]
    k = n.get('kind')
    if k in ('DeclRefExpr', 'IntegerLiteral'):
        return True
    if k == 'MemberExpr':
        return plain(n['inner'][0])
    if k == 'ArraySubscriptExpr':
        return all(plain(i) for i in n['inner'])
    if k == 'UnaryOperator' and n.get('opcode') == '*':
        return plain(n['inner'][0])
    if k == 'BinaryOperator' and n.get('opcode') in ('+', '-', '*'):   # an index n - 2
        return all(plain(i) for i in n['inner'])
    return False


# Calls whose float result can be +-FLT_MAX (a zero divisor inside): ShFx_GetDrawSize(size, depth) at a depth of 0.
# A product of one, or of a division, can overflow, which the EE clamps to +-FLT_MAX and the PC traps for.
FMAX_CALLS = {'func_001018E0', 'ShFx_GetDrawSize', 'ee_fdiv', 'ee_fdiv_sat'}   # ee_fdiv: a second run over its own output


def strip(n):
    while n.get('kind') in ('ImplicitCastExpr', 'ParenExpr'):
        n = n['inner'][0]
    return n


def may_be_fmax(n, fvars=frozenset()):
    """n can be +-FLT_MAX: a float division, a sum with one, a call in FMAX_CALLS, or a variable in fvars"""
    n = strip(n)
    k = n.get('kind')
    if k == 'BinaryOperator' and n.get('opcode') == '/' and ftype(n) == 'float':
        return True
    if k == 'BinaryOperator' and n.get('opcode') in ('+', '-') and ftype(n) == 'float':
        return any(may_be_fmax(i, fvars) for i in n.get('inner', []))   # ShFx_Spline's sample: h can be 0
    if k == 'CallExpr' and n.get('inner'):
        c = strip(n['inner'][0])
        return c.get('kind') == 'DeclRefExpr' and c.get('referencedDecl', {}).get('name') in FMAX_CALLS
    if k == 'DeclRefExpr':
        return n.get('referencedDecl', {}).get('id') in fvars
    return False


def fmax_vars(fn):
    """The float variables a function assigns something that can be +-FLT_MAX (r = size / (depth / 256) in Warrior of
    Tradition: then 2.4f * r overflowed, 12,800 traps an attack)."""
    fvars, nodes = set(), []

    def collect(o):
        if isinstance(o, dict):
            if o.get('kind') in ('BinaryOperator', 'CompoundAssignOperator', 'VarDecl'): nodes.append(o)
            for v in o.values(): collect(v)
        elif isinstance(o, list):
            for v in o: collect(v)
    collect(fn)
    for _ in range(4):
        n0 = len(fvars)
        for o in nodes:
            if o['kind'] == 'VarDecl':
                if o.get('init') and o.get('inner') and ftype(o) == 'float' and may_be_fmax(o['inner'][0], fvars):
                    fvars.add(o['id'])
            elif ftype(o) == 'float' and len(o.get('inner', [])) == 2 and o.get('opcode') in ('=', '/='):
                lhs = strip(o['inner'][0])
                if lhs.get('kind') == 'DeclRefExpr' and (o['opcode'] == '/=' or may_be_fmax(o['inner'][1], fvars)):
                    fvars.add(lhs.get('referencedDecl', {}).get('id'))
        if len(fvars) == n0: break
    return fvars


# float -> unsigned 32-bit: clang converts with two cvttss2si, one of x and one of x - 2^31, and picks one; the other
# traps whenever x is negative or 2^31 or more (Kaminari Attack, Thunder Nyan Nyan: 14,000-18,000 traps an attack).
# With runtime/eefloat.c saturating both, the result was the saturating int conversion of x, which ee_f2u gives.
U32 = ('unsigned int', 'unsigned long')


# Functions whose float arithmetic all gets the EE's overflow clamp without the trap: each takes +-FLT_MAX (0/0 of a
# zero-length vector normalized, through memory) and multiplies or adds it. Traps an attack before (animation sweep):
SAT_FUNCS = {
    'func_01E003A0_b617',          # Warrior of Tradition: x + 1.2f * r, r = size / 0       12,800
    'ShFx_Spline',                 # the slope table m[] holds +-FLT_MAX (h = 0): sample_00102550, inlined into
    'sample_00102550',             #   ShFx_Spline, uses it                                 Tomozaurus 2,478, 5 more
    'ShFx_Spline_MakeTable',       #   (fills it)
    'func_01E00410_b581',          # Dark Witch: a zero vector normalized, then *= -len      1,142
    'RhGeom_GetVectorScalor',      # x*x + y*y + z*z of such a vector                       up to 120, ~25 animations
    'RhGeom_GetRotVectorMatrix',   # a zero axis normalized, then its products              up to 48
    'RhGeom_InvertMatrix',         # a matrix holding +-FLT_MAX: the determinant's products  3,900 a second (Hourglass of Life)
    'func_01E00080_b023',          # Skull Servant: sums                                    79
    'RhGeom_NormalizeVector',      # squares of a vector that is already +-FLT_MAX          up to 60
    'ShFx_Vec2Rot',                # the same                                               Candle of Fate 24
}
SAT_OPS = {'*': 'ee_fmul', '+': 'ee_fadd', '-': 'ee_fsub'}


def edits_of(t, main, data):
    """[(start, end, lhs_start, lhs_end, rhs_start, rhs_end, kind)] with byte offsets (kind: '/', '/=' or '*');
    and skip counts"""
    found, skipped = [], {'header_or_macro': 0, 'text': 0, 'compound_not_plain': 0}

    def span(r, macro_name_first=False):
        b, e = r.get('begin', {}), r.get('end', {})
        if macro_name_first and b.get('_macro') and not e.get('_macro'):
            # a call through an object-like macro written in this file (#define func_001018E0 ShFx_GetDrawSize):
            # its text starts where the macro name is
            x = b.get('expansionLoc', {})
            if 'offset' in x and not x.get('isMacroArgExpansion'): b = x
        if b.get('_macro') or e.get('_macro') or 'offset' not in b or 'offset' not in e: return None
        if not ('/' + (b.get('_file') or '').replace('\\', '/')).endswith('/' + main): return None
        return b['offset'], e['offset'] + e.get('tokLen', 0)

    fvars, sat = [frozenset()], [False]

    def walk(o):
        if isinstance(o, dict):
            if o.get('kind') == 'FunctionDecl' and o.get('inner'):
                fvars[0] = frozenset(fmax_vars(o))
                sat[0] = o.get('name') in SAT_FUNCS
            if sat[0] and o.get('kind') == 'BinaryOperator' and o.get('opcode') in SAT_OPS and ftype(o) == 'float' \
                    and len(o.get('inner', [])) == 2:
                s, l, r = (span(o['range'], True), span(o['inner'][0]['range'], True),
                           span(o['inner'][1]['range'], True))
                if s and l and r and l[0] == s[0] and r[1] == s[1] and data[l[1]:r[0]].strip() == o['opcode'].encode():
                    found.append([s[0], s[1], l[0], l[1], r[0], r[1], o['opcode']])
                else:
                    skipped['sat_text'] = skipped.get('sat_text', 0) + 1
            elif sat[0] and o.get('kind') == 'CompoundAssignOperator' and o.get('opcode') in ('*=', '+=', '-=') \
                    and ftype(o) == 'float' and len(o.get('inner', [])) == 2 \
                    and ftype({'type': o.get('computeLHSType', {})}) == 'float' \
                    and ftype({'type': o.get('computeResultType', {})}) == 'float':
                s, l, r = span(o['range']), span(o['inner'][0]['range']), span(o['inner'][1]['range'])
                if s and l and r and l[0] == s[0] and r[1] == s[1] and plain(o['inner'][0]) \
                        and data[l[1]:r[0]].strip() == o['opcode'].encode():
                    found.append([s[0], s[1], l[0], l[1], r[0], r[1], o['opcode']])
                else:
                    skipped['sat_text'] = skipped.get('sat_text', 0) + 1
            elif o.get('kind') in ('BinaryOperator', 'CompoundAssignOperator') and o.get('opcode') in ('/', '/=') \
                    and ftype(o) == 'float' and len(o.get('inner', [])) == 2:
                s, l, r = span(o['range']), span(o['inner'][0]['range']), span(o['inner'][1]['range'])
                if not (s and l and r):
                    skipped['header_or_macro'] += 1
                elif l[0] != s[0] or r[1] != s[1] or data[l[1]:r[0]].strip() != o['opcode'].encode():
                    skipped['text'] += 1
                elif o['opcode'] == '/=' and not plain(o['inner'][0]):
                    skipped['compound_not_plain'] += 1
                else:   # in SAT_FUNCS: ee_fdiv_sat, a quotient that overflows clamped too
                    found.append([s[0], s[1], l[0], l[1], r[0], r[1], o['opcode'] + ('s' if sat[0] else '')])
            elif o.get('kind') == 'BinaryOperator' and o.get('opcode') == '*' and ftype(o) == 'float' \
                    and len(o.get('inner', [])) == 2 and any(may_be_fmax(i, fvars[0]) for i in o['inner']):
                s, l, r = (span(o['range'], True), span(o['inner'][0]['range'], True),
                           span(o['inner'][1]['range'], True))
                if s and l and r and l[0] == s[0] and r[1] == s[1] and data[l[1]:r[0]].strip() == b'*':
                    found.append([s[0], s[1], l[0], l[1], r[0], r[1], '*'])
            elif o.get('kind') in ('CStyleCastExpr', 'ImplicitCastExpr') and o.get('castKind') == 'FloatingToIntegral' \
                    and ftype(o) in U32 and len(o.get('inner', [])) == 1 and ftype(o['inner'][0]) == 'float':
                s, x = span(o['range'], True), span(o['inner'][0]['range'], True)
                if s and x and x[1] == s[1] and (o['kind'] == 'CStyleCastExpr' or x[0] == s[0]):
                    found.append([s[0], s[1], x[0], x[1], x[0], x[1], 'u32'])
            for v in o.values(): walk(v)
        elif isinstance(o, list):
            for v in o: walk(v)
    walk(t)
    return found, skipped


def apply(data, edits):
    """Rewrite innermost first; every other edit's offsets move with each replacement."""
    edits = sorted(edits, key=lambda e: (e[1] - e[0], e[6] == 'u32'))   # a conversion of a division: division first
    for i, (s, e, ls, le, rs, re_, kind) in enumerate(edits):
        lhs, rhs = data[ls:le], data[rs:re_]
        div = b'ee_fdiv_sat(' if kind.endswith('s') else b'ee_fdiv('
        if kind in ('/=', '/=s'): new = lhs + b' = ' + div + lhs + b', ' + rhs + b')'
        elif kind in ('*=', '+=', '-='): new = lhs + b' = ' + SAT_OPS[kind[0]].encode() + b'(' + lhs + b', ' + rhs + b')'
        elif kind in SAT_OPS: new = SAT_OPS[kind].encode() + b'(' + lhs + b', ' + rhs + b')'
        elif kind == 'u32': new = b'ee_f2u(' + lhs + b')'
        else: new = div + lhs + b', ' + rhs + b')'
        data = data[:s] + new + data[e:]
        delta = len(new) - (e - s)
        for o in edits[i + 1:]:
            for k in range(6):
                if o[k] >= e: o[k] += delta
                elif o[k] > s: raise RuntimeError('overlapping division edits')
    return data


def one(cl, out, src):
    main = os.path.relpath(src, ROOT).replace('\\', '/')
    t = ast(cl, out, src)
    tag_files(t)
    data = open(src, 'rb').read()
    edits, skipped = edits_of(t, 'src/' + os.path.basename(main), data)
    if edits:
        open(src, 'wb').write(apply(data, edits))
    return [sum(e[6] in ('/', '/=', '/s', '/=s') for e in edits), sum(e[6] == '*' for e in edits),
            sum(e[6] == 'u32' for e in edits), sum(e[6] in ('+', '-', '*=', '+=', '-=') for e in edits)], skipped


def rewrite(out):
    cl = clang_cl()
    srcs = sorted(os.path.join(out, 'src', f) for f in os.listdir(os.path.join(out, 'src')) if f.endswith('.c'))
    counts, skipped = [0, 0, 0, 0], {}
    with ThreadPoolExecutor(max_workers=max(2, (os.cpu_count() or 4) - 1)) as ex:
        for c, sk in ex.map(lambda s: one(cl, out, s), srcs):
            counts = [a + b for a, b in zip(counts, c)]
            for k, v in sk.items(): skipped[k] = skipped.get(k, 0) + v
    return {'float_divisions_without_trap': counts[0], 'float_products_without_trap': counts[1],
            'float_to_u32_without_trap': counts[2], 'float_sums_and_compounds_clamped': counts[3],
            'float_divisions_left': skipped}


if __name__ == '__main__':
    print(json.dumps(rewrite(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'gen', 'out'))))
