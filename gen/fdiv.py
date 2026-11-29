"""Float divisions without the trap (port generator, last step).

The EE FPU has no infinity: x / 0 gives +-FLT_MAX. On the PC the game thread arms the SSE divide-by-zero trap and
runtime/eefloat.c writes the EE's result into the faulting instruction's destination. That is exact, but each trap
is a Windows exception (microseconds): an effect that divides by a zero depth for every vertex took 48,000 of them a
second (the Metal Dragon attack, battle module b408: 15-20 fps).

This pass asks clang which divisions in the generated sources are float divisions (the JSON AST of each file,
compiled with the build's own options) and rewrites `a / b` to `ee_fdiv(a, b)` (gen/out/include/port.h): the same
result as the trap handler (a zero divisor gives FLT_MAX with the sign of the operands' signs; a denormal divisor
counts as zero under the game thread's DAZ, as the hardware's did), and a plain division otherwise, whose rare
overflow or invalid cases still trap as before. `x /= y` becomes `x = ee_fdiv(x, y)` when x is a variable or a member
of one (evaluated twice, without side effects). Divisions in headers or macros, of other types, and any whose text
does not read back exactly as `lhs / rhs` are left alone and counted.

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
    sys.exit('fdiv.py: clang-cl not found (set DOTR_VS)')


def ast(cl, out, src):
    inc = os.path.join(out, 'include')
    args = [cl, '--target=i686-pc-windows-msvc', '/FIport.h', '/W0', '/clang:-fwrapv', '/clang:-fno-strict-aliasing',
            '/clang:-fno-builtin', '/clang:-ftrivial-auto-var-init=zero', '-Wno-everything', '/I' + inc,
            '/I' + os.path.join(ROOT, 'runtime'), '/I' + os.path.join(ROOT, 'hw'), '/Zs', '-Xclang', '-ast-dump=json', src]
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
    """A variable, or a member of one (through . and ->): naming it twice has no side effect."""
    while n.get('kind') in ('ImplicitCastExpr', 'ParenExpr'):
        n = n['inner'][0]
    if n.get('kind') == 'DeclRefExpr':
        return True
    if n.get('kind') == 'MemberExpr':
        return plain(n['inner'][0])
    return False


def edits_of(t, main, data):
    """[(start, end, lhs_start, lhs_end, rhs_start, rhs_end, compound)] with byte offsets; and skip counts"""
    found, skipped = [], {'header_or_macro': 0, 'text': 0, 'compound_not_plain': 0}

    def span(r):
        b, e = r.get('begin', {}), r.get('end', {})
        if b.get('_macro') or e.get('_macro') or 'offset' not in b or 'offset' not in e: return None
        if not ('/' + (b.get('_file') or '').replace('\\', '/')).endswith('/' + main): return None
        return b['offset'], e['offset'] + e.get('tokLen', 0)

    def walk(o):
        if isinstance(o, dict):
            if o.get('kind') in ('BinaryOperator', 'CompoundAssignOperator') and o.get('opcode') in ('/', '/=') \
                    and ftype(o) == 'float' and len(o.get('inner', [])) == 2:
                s, l, r = span(o['range']), span(o['inner'][0]['range']), span(o['inner'][1]['range'])
                if not (s and l and r):
                    skipped['header_or_macro'] += 1
                elif l[0] != s[0] or r[1] != s[1] or data[l[1]:r[0]].strip() != o['opcode'].encode():
                    skipped['text'] += 1
                elif o['opcode'] == '/=' and not plain(o['inner'][0]):
                    skipped['compound_not_plain'] += 1
                else:
                    found.append([s[0], s[1], l[0], l[1], r[0], r[1], o['opcode'] == '/='])
            for v in o.values(): walk(v)
        elif isinstance(o, list):
            for v in o: walk(v)
    walk(t)
    return found, skipped


def apply(data, edits):
    """Rewrite innermost first; every other edit's offsets move with each replacement."""
    edits = sorted(edits, key=lambda e: e[1] - e[0])
    for i, (s, e, ls, le, rs, re_, comp) in enumerate(edits):
        lhs, rhs = data[ls:le], data[rs:re_]
        new = (lhs + b' = ee_fdiv(' + lhs + b', ' + rhs + b')') if comp else (b'ee_fdiv(' + lhs + b', ' + rhs + b')')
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
    return len(edits), skipped


def rewrite(out):
    cl = clang_cl()
    srcs = sorted(os.path.join(out, 'src', f) for f in os.listdir(os.path.join(out, 'src')) if f.endswith('.c'))
    total, skipped = 0, {}
    with ThreadPoolExecutor(max_workers=max(2, (os.cpu_count() or 4) - 1)) as ex:
        for n, sk in ex.map(lambda s: one(cl, out, s), srcs):
            total += n
            for k, v in sk.items(): skipped[k] = skipped.get(k, 0) + v
    return {'float_divisions_without_trap': total, 'float_divisions_left': skipped}


if __name__ == '__main__':
    print(json.dumps(rewrite(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'gen', 'out'))))
