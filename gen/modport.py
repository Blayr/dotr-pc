"""Native code modules for the port generator (called by gen/porter.py).

The decomp's 762 code modules (src/mod/<m>.c; snapshot gen/decomp/src_mod/) become PC C files gen/out/src/mod_<m>.c,
compiled into dotr.dll with the game code. A module's bytes still load at 0x01E00000 and its data stays there, at its
PS2 addresses; on each overlay switch recomp/rc_port.c writes a jump over every function start: to the native
function (the module's table here, listed in zz_modtab.c) or, for a function still in assembly, to lane R's entry
stub that runs its translation.

Per module file:
  - the `#ifdef NON_MATCHING` equivalent C of a function still in assembly is dropped: its translation runs;
  - <m>_<ADDR> (the module's linker name of one of its own functions) becomes func_<ADDR>_<m> where that function
    is C. A function still in assembly keeps the name: an absolute symbol at its PS2 address, whose jump leads to
    its entry stub. Declared as an object (`extern u8 b082_01E01A50[];`) it is that address too;
  - every file-scope type definition moves to the top (with the object-like macros they use), followed by a
    prototype of every C function, so a call may come before its callee's definition; local declarations of the
    module's own functions and of main-program functions are dropped and each call follows the definition
    (gen/remap.py: the EE ABI's view of the arguments);
  - module data (D_<ADDR>_<m>), other D_<ADDR> names and the own-function addresses become absolute symbols
    (syms.s); a block-scope declaration gets its own name per function, like the game C;
  - then the passes of the game C: long and bit-fields (abi), hardware registers (mmio), fall-through returns,
    loop poll points, stack slack;
  - a table of the module's C functions by PS2 address at the end.
Module names are unique per module (the decomp suffixes every function, label and type), and every function is
static, so the modules share dotr.dll without clashes.
"""
import os, re
import remap, abi, loops, stackslack, mmio, passthrough

MOD_RE = re.compile(r'^[bcm]\d{3}$')
ADDR_NAME = re.compile(r'^D_([0-9A-F]{5,8})(?:_[bcm]\d{3})?$')


def drop_nonmatching(t):
    """`#ifdef NON_MATCHING` C `#else` asm `#endif` -> the #else part (line count kept)."""
    lines = t.split('\n')
    out, i = [], 0
    while i < len(lines):
        if not re.match(r'^\s*#\s*ifdef\s+NON_MATCHING\b', lines[i]):
            out.append(lines[i]); i += 1; continue
        depth, j, else_at = 0, i + 1, None
        while j < len(lines):
            s = lines[j].strip()
            if re.match(r'^#\s*if', s): depth += 1
            elif re.match(r'^#\s*endif\b', s):
                if depth == 0: break
                depth -= 1
            elif re.match(r'^#\s*else\b', s) and depth == 0: else_at = j
            j += 1
        keep = else_at + 1 if else_at is not None else j
        out += [''] * (keep - i) + lines[keep:j] + ['']
        i = j + 1
    return '\n'.join(out)


def load(decomp, strip_comments, renamer=None):
    """{module: stripped text} from the snapshot's src_mod/ (empty without it)."""
    d = os.path.join(decomp, 'src_mod')
    mods = {}
    if not os.path.isdir(d): return mods
    only = set(os.environ.get('PORTER_MODS', '').split(',')) - {''}     # PORTER_MODS=b005,b046: a quick partial run
    for f in sorted(os.listdir(d)):
        if not f.endswith('.c') or not MOD_RE.match(f[:-2]): continue
        if only and f[:-2] not in only: continue
        t = strip_comments(open(os.path.join(d, f), encoding='utf-8', errors='replace').read())
        t = drop_nonmatching(t)
        # `s32 ot __attribute__((aligned(8)))` on a parameter only fixed a spill slot for the matching build; its
        # nested parentheses would hide the function from the header parser (member and local alignment stays)
        t = re.sub(r'\s*__attribute__\s*\(\(\s*aligned\s*\(\s*\d+\s*\)\s*\)\)(?=\s*[,)])', '', t)
        if renamer: t = renamer(t)
        mods[f[:-2]] = t
    return mods


def _skip_string(t, i):
    q = t[i]; i += 1
    while i < len(t) and t[i] != q:
        if t[i] == '\\': i += 1
        i += 1
    return i + 1


def file_statements(t, bodies):
    """';'-terminated statements at file scope outside function bodies: [(start, end)]."""
    out = []
    pos = 0
    for b0, b1 in sorted(bodies) + [(len(t), len(t))]:
        i, depth, start = pos, 0, None
        while i < b0:
            c = t[i]
            if c in '"\'':
                if start is None: start = i
                i = _skip_string(t, i); continue
            if c == '#' and depth == 0 and (i == 0 or t[i - 1] == '\n'):
                j = t.find('\n', i)
                while j > 0 and t[j - 1] == '\\': j = t.find('\n', j + 1)
                i = b0 if j < 0 else j
                continue
            if start is None and not c.isspace(): start = i
            if c in '{(': depth += 1
            elif c in '})': depth -= 1
            elif c == ';' and depth == 0:
                if start is not None: out.append((start, i + 1))
                start = None
            i += 1
        pos = b1
    return out


TYPE_START = re.compile(r'^(typedef\b|(struct|union|enum)\b[^;(=]*\{|(struct|union|enum)\s+\w+\s*;)')


def hoist_types(t, functions, protos):
    """Move every file-scope type definition to the top (after the #include lines), then the prototypes."""
    bodies = [(b0, b1) for n, h, b0, b1, st in functions]
    types = [(s, e) for s, e in file_statements(t, bodies) if TYPE_START.match(t[s:e])]
    if not types and not protos: return t
    texts = [t[s:e] for s, e in types]
    # object-like macros the types use (an array size): copied up too
    defines = {}
    for m in re.finditer(r'(?m)^[ \t]*#[ \t]*define[ \t]+(\w+)(?!\()[^\n]*$', t):
        defines.setdefault(m.group(1), m.group(0).strip())
    used = []
    for tx in texts:
        for w in re.findall(r'\b[A-Za-z_]\w*\b', tx):
            if w in defines and defines[w] not in used: used.append(defines[w])
    for s, e in reversed(types):
        t = t[:s] + '\n' * t[s:e].count('\n') + t[e:]
    inc = 0
    for m in re.finditer(r'(?m)^[ \t]*#[ \t]*include\b[^\n]*\n', t): inc = m.end()
    # (no apostrophes in inserted comments: the scanners of the stripped text would take them for quotes)
    block = ('/* port (gen/modport.py): the types of the module, then a prototype of each of its C functions */\n'
             + ''.join(d + '\n' for d in used) + '\n'.join(texts) + '\n' + ''.join(p + '\n' for p in protos))
    return t[:inc] + block + t[inc:]


INLINE_EXTERN = re.compile(r'\bextern\b')


def all_decls(t, iter_decls):
    """Function declarations: gen/porter.py's (each at a line start) plus block-scope `extern` ones that share a line
    with code (`{ extern void f(void *); f(p); }`): (start, end, name, return type, parameters), by position."""
    found = {s0: (s0, e1, raw, rt, ps) for s0, e1, raw, rt, ps in iter_decls(t)}
    covered = [(v[0], v[1]) for v in found.values()]
    for m in INLINE_EXTERN.finditer(t):
        s0 = m.start()
        if any(a <= s0 < b for a, b in covered): continue
        e = t.find(';', s0)
        op = t.find('(', s0)
        if e < 0 or op < 0 or op > e or '{' in t[s0:op] or '=' in t[s0:op]: continue
        pre = t[s0:op]
        toks = pre.replace('*', ' * ').split()
        words = [x for x in toks if x != '*']
        if len(words) < 3 or not all(re.match(r'^\w+$', x) for x in words): continue    # extern <type> <name>
        ce = remap.find_call_end(t, op)
        if ce < 0 or t[ce:].lstrip()[:1] != ';': continue
        e1 = t.index(';', ce) + 1
        rt = ' '.join(x for x in toks[:-1] if x not in ('extern', 'static')).replace(' *', '*').strip()
        found[s0] = (s0, e1, words[-1], rt, t[op + 1:ce - 1])
        covered.append((s0, e1))
    return [found[k] for k in sorted(found)]


def clean_params(pl):
    """A main-program parameter list as gen/remap.py reads it, without MW_ALIGN(16) in the types."""
    if pl is None: return None
    return [(k, remap.param_type(re.sub(r'\s*MW_ALIGN\s*\(\s*\d+\s*\)', '', t)) if 'MW_ALIGN' in t else t)
            for k, t in pl]


def port(mods, ctx):
    """Write gen/out/src/mod_<m>.c for every module. ctx: what gen/porter.py knows (see the keys used below).
    Returns (files, data_names, data_alias, stats, tables)."""
    O, iter_decls, top_level_functions = ctx['out'], ctx['iter_decls'], ctx['top_level_functions']
    params_of, ret_and_name, is_void = ctx['params_of'], ctx['ret_and_name'], ctx['is_void']
    main_params, main_rets, old_alias = ctx['callee_params'], ctx['callee_rets'], ctx['old_alias']
    declared, main_data, rules = ctx['declared'], ctx['data_names'], ctx['rules']
    ret_of, hdr_aggs, agg_re = ctx['ret_of'], ctx['hdr_aggs'], ctx['agg_typedef']
    asm_mod = ctx['asm_mod']
    files, data_names, data_alias, tables = [], {}, {}, {}
    stats = {'modules': 0, 'functions': 0, 'asm_functions_called_by_address': 0, 'declarations_dropped': 0,
             'calls_remapped': 0, 'fall_through_returns': 0, 'loop_poll_points': 0, 'stack_slack_locals': 0}
    CALL = re.compile(r'(?<![\w.>])(\w+)\s*\(')

    def addr_of_name(n):
        if n in main_data: return main_data[n]
        m = ADDR_NAME.match(n)
        if m: return int(m.group(1), 16)
        m = re.match(r'^(?:[bcm]\d{3})_(01E[0-9A-F]{5})(?:__\w+)?$', n)
        if m: return int(m.group(1), 16)
        # a "function" still in assembly that the C uses as a data word (b296: extern s32 func_01E02900_b296;)
        m = re.match(r'^func_(01E[0-9A-F]{5})_[bcm]\d{3}$', n)
        if m and n not in cur_cdefs: return int(m.group(1), 16)
        return None
    cur_cdefs = set()

    for mod, t in sorted(mods.items()):
        f = 'mod_%s.c' % mod
        for pt in rules.get('source_patches', []):
            if pt['file'] == f:
                if pt['old'] not in t: raise SystemExit('rules.json source patch no longer applies: %s (%s)' % (f, pt['why']))
                t = t.replace(pt['old'], pt['new'])
        fns = list(top_level_functions(t))
        own = {}   # address -> C function name
        for n, h, b0, b1, st in fns:
            m = re.match(r'^func_(01E[0-9A-F]{5})_%s$' % mod, n)
            if m: own[m.group(1)] = n
        # <m>_<ADDR> declared as an object: its PS2 address, per scope (before the function names change)
        objdecl = re.compile(r'(?m)^[ \t]*extern\b[^;(]*?\b(%s_01E[0-9A-F]{5})\s*(?:\[[^\]]*\])*\s*;' % mod)
        for n, h, b0, b1, st in reversed(fns):
            body = t[b0:b1]
            for nm in set(m.group(1) for m in objdecl.finditer(body)):
                body = re.sub(r'\b%s\b' % nm, nm + '__obj', body)
            t = t[:b0] + body + t[b1:]
        fs = set(m.group(1) for m in objdecl.finditer(t))
        for nm in fs: t = re.sub(r'\b%s\b' % nm, nm + '__obj', t)
        # own functions by their linker name
        def own_name(m):
            return own.get(m.group(1), m.group(0))
        t = re.sub(r'\b%s_(01E[0-9A-F]{5})\b(?!__)' % mod, own_name, t)
        fns = list(top_level_functions(t))
        cdefs = {n: (h, st) for n, h, b0, b1, st in fns if n in own.values()}
        cur_cdefs.clear(); cur_cdefs.update(cdefs)
        mparams = {n: remap.param_list(params_of(h)) for n, (h, st) in cdefs.items()}
        mrets = {n: ' '.join(x for x in ret_and_name(h)[0].replace('*', ' * ').split()
                             if x not in ('static', 'inline', '__inline__', 'extern')).replace(' *', '*')
                 for n, (h, st) in cdefs.items()}
        # declarations: record each scope's view, drop those of functions with a definition or a prototype
        ranges = [(b0, b1, n) for n, h, b0, b1, st in fns]
        def scope_at(pos):
            for b0, b1, nm in ranges:
                if b0 <= pos < b1: return nm
            return None
        views, view_rets, cuts = {}, {}, []
        for s0, e1, raw, rt_, ps_ in all_decls(t, iter_decls):
            name = old_alias.get(raw, raw)
            if name in cdefs or name in declared:
                views[(scope_at(s0), name)] = remap.param_list(ps_)
                view_rets[(scope_at(s0), name)] = rt_
                cuts.append((s0, e1))
        for s0, e1 in reversed(cuts):
            t = t[:s0] + '\n' * t[s0:e1].count('\n') + t[e1:]
        stats['declarations_dropped'] += len(cuts)
        # the remaining function declarations of own names: functions still in assembly, by address
        for s0, e1, raw, rt_, ps_ in all_decls(t, iter_decls):
            if re.match(r'^%s_01E[0-9A-F]{5}$' % mod, raw):
                data_names.setdefault(raw, int(raw[-8:], 16))
                stats['asm_functions_called_by_address'] += 1
        # calls follow the definitions (EE-ABI argument remap)
        macros = set(re.findall(r'(?m)^[ \t]*#[ \t]*define[ \t]+(\w+)\(', t))
        def callee_of(name):
            if name in mparams: return mparams[name], mrets.get(name)
            if name in main_params: return clean_params(main_params[name]), main_rets.get(name)
            return None, None
        def remap_text(body, fname):
            out, pos = [], 0
            for m in CALL.finditer(body):
                if m.start() < pos: continue
                raw = m.group(1)
                name = old_alias.get(raw, raw)
                callee, cr = callee_of(name)
                if raw in macros or (callee is None and name not in mparams and name not in main_params): continue
                op = m.end() - 1
                ce = remap.find_call_end(body, op)
                if ce < 0: continue
                if any(re.search(r'\b%s\s*\(' % re.escape(mc), body[op:ce]) for mc in macros): continue
                args = [remap_text(a, fname) for a in remap.split_top(body[op + 1:ce - 1])]
                if len(args) == 1 and args[0].strip() == '': args = []
                view = views.get((fname, name), views.get((None, name)))
                vr = view_rets.get((fname, name), view_rets.get((None, name)))
                # a struct returned by value (the view) from a void definition taking the destination first: Metrowerks
                # returns structs through a hidden pointer before the arguments (OBJ_GsRGB_RGB_IN2(dst, src) seen as
                # Rgbaq f(src)), so the call gets a temporary and passes its address first
                hidden = (vr and cr == 'void' and vr != 'void' and not vr.endswith('*') and not remap.SCALAR.match(vr)
                          and callee and callee[0][0] == 'I' and callee[0][1].endswith('*'))
                if hidden:
                    callee = callee[1:]
                new = None
                if not (view == callee and len(args) == len(callee or [])):
                    new = remap.remap_args(args, view, callee)
                if new is not None: stats['calls_remapped'] += 1
                final = list(new if new is not None else args)
                # a struct parameter by value: Metrowerks passes a pointer to a copy, so a caller's view may pass
                # `&x` or a struct of another type laid out the same (Vec4f for Vec_b193_01E009B0)
                for k_, (kind, pt) in enumerate(callee or []):
                    if k_ >= len(final) or kind != 'I' or not pt or pt in ('...', 'void') or '(' in pt: continue
                    vt = view[k_][1] if view and k_ < len(view) else ''
                    if pt.endswith('*') and vt and not vt.endswith('*') and not remap.SCALAR.match(vt) \
                            and vt not in ('...', 'void') and re.match(r'^[\w.\[\]>-]+$', final[k_].strip()):
                        final[k_] = '(%s)&(%s)' % (pt, final[k_].strip())   # the view passed it by value: a pointer
                        continue
                    if pt.endswith('*') or remap.SCALAR.match(pt): continue
                    a = final[k_].strip()
                    if a.startswith('&'):
                        final[k_] = '*(%s *)(%s)' % (pt, a)
                    elif re.match(r'^[\w.\[\]>-]+$', a) and not re.match(r'^\d', a):
                        final[k_] = '*(%s *)&(%s)' % (pt, a)
                call = body[m.start():op + 1] + ', '.join(final) + ')'
                if hidden:
                    stats['struct_returns'] = stats.get('struct_returns', 0) + 1
                    call = '({ %s rv_; %s(&rv_%s); rv_; })' % (vr, body[m.start():op].rstrip(),
                                                              ''.join(', ' + a for a in final))
                elif vr and cr and vr != cr and vr.endswith('*') and (cr.endswith('*') or remap.SCALAR.match(cr)):
                    call = '((%s)%s)' % (vr, call)        # a pointer where the definition returns an integer: v0
                elif vr and cr and vr != cr and cr.endswith('*') and remap.SCALAR.match(vr):
                    call = '((%s)%s)' % (vr, call)
                elif vr and cr and vr != cr and 'void' not in (vr, cr) and not vr.endswith('*') and not remap.SCALAR.match(vr) \
                        and remap.SCALAR.match(cr):
                    # the caller takes a small struct by value (a GS colour) where the definition returns an
                    # integer: on the EE the same bits in v0
                    call = '({ union { %s c_; %s v_; } u_ = { .c_ = %s }; u_.v_; })' % (cr, vr, call)
                out.append(body[pos:m.start()]); out.append(call)
                pos = ce
            out.append(body[pos:])
            return ''.join(out)
        for n, h, b0, b1, st in reversed(list(top_level_functions(t))):
            t = t[:b0] + remap_text(t[b0:b1], n) + t[b1:]
        # data: block-scope declarations get their own name per function (MWCC took different types for one
        # object); file-scope ones from the second differing declaration on
        EXT = r'(?m)^[ \t]+extern\b(?:\s*struct\s*\w*\s*\{[^}]*\})?[^;(]*?\b([A-Za-z_]\w*)\s*(?:\[[^\]]*\])*\s*;'
        for n, h, b0, b1, st in reversed(list(top_level_functions(t))):
            body = t[b0:b1]
            for sym in set(m.group(1) for m in re.finditer(EXT, body)):
                a = addr_of_name(sym)
                if a is None: continue
                alias = '%s__%s' % (sym, n)
                body = re.sub(r'\b%s\b' % re.escape(sym), alias, body)
                data_alias[alias] = a
            t = t[:b0] + body + t[b1:]
        FS = r'(?m)^extern\b[^;(]*?\b(%s)\s*(?:\[[^\]]*\])*\s*;'
        for sym in sorted(set(m.group(1) for m in re.finditer(FS % r'[A-Za-z_]\w*', t))):
            a = addr_of_name(sym)
            if a is None: continue
            lst = [(m.start(), ' '.join(m.group(0).split())) for m in re.finditer(FS % re.escape(sym), t)]
            data_names.setdefault(sym, a)
            if len(set(x[1] for x in lst)) < 2: continue
            for k in range(len(lst) - 1, 0, -1):
                a0, a1 = lst[k][0], (lst[k + 1][0] if k + 1 < len(lst) else len(t))
                alias = '%s__fs%d' % (sym, k)
                t = t[:a0] + re.sub(r'\b%s\b' % re.escape(sym), alias, t[a0:a1]) + t[a1:]
                data_alias[alias] = a
        # extern arrays of a struct type never defined (MWCC allowed it; only the address is used)
        def incomplete(m):
            tag = m.group(1)
            if re.search(r'\bstruct\s+%s\s*\{' % tag, t) or tag in ctx['header_structs']: return m.group(0)
            return m.group(0).replace('struct ' + tag, 'u8 /* port: struct %s never defined */' % tag, 1)
        t = re.sub(r'\bextern\s+struct\s+(\w+)\s+\w+\s*\[[^\]]*\]\s*;', incomplete, t)
        # types first, then a prototype of every C function
        fns = list(top_level_functions(t))
        protos = []
        for n, h, b0, b1, st in fns:
            if n in cdefs: protos.append((h if h.startswith('static') else 'static ' + h) + ';')
        t = hoist_types(t, fns, protos)
        for pt in rules.get('patches', []):
            if pt['file'] == f:
                if pt['old'] not in t: raise SystemExit('rules.json patch no longer applies: %s (%s)' % (f, pt['why']))
                t = t.replace(pt['old'], pt['new'])
        t, nbf = abi.fix_bitfields(abi.fix_long(t), *ctx['bitfield_sets'])
        t, nmm = mmio.rewrite(t, ctx['ee_reg_names'])
        t = re.sub(r'\b__int128(\s*\*)', r'dk_int128_ua\1', t)
        fns = list(top_level_functions(t))
        def returns_value(c):
            if c in mrets: return mrets[c] != 'void'
            return c in ret_of and not is_void(ret_of[c])
        t, nfr = loops.fall_through_returns(
            t, [(n, None if is_void(h) else re.sub(r'\b(static|inline|__inline__|extern)\b', '', ret_and_name(h)[0]).strip(),
                 b0, b1) for n, h, b0, b1, st in fns],
            returns_value, lambda n: passthrough.v0_from_last_call(asm_mod, n) if asm_mod else None)
        stats['fall_through_returns'] += nfr
        t, npl = loops.poll(t, [(b0, b1) for n, h, b0, b1, st in top_level_functions(t)])
        t = t.replace('RT_POLL()', 'RT_MPOLL()')     # port.h: module polls can be left off the field clock
        stats['loop_poll_points'] += npl
        # a local's __attribute__((aligned(N))) placed it in the EE frame for the matching build; the stack-slack
        # wrap below gives what needs it 16-byte alignment and slack (packets whose address goes to a callee)
        for n, h, b0, b1, st in reversed(list(top_level_functions(t))):
            t = t[:b0] + re.sub(r'\s*__attribute__\s*\(\(\s*aligned\s*\(\s*\d+\s*\)\s*\)\)(?=\s*[=;])', '', t[b0:b1]) + t[b1:]
        file_aggs = hdr_aggs | {m.group(1) or m.group(2) for m in agg_re.finditer(t)}
        t, nsl = stackslack.wrap(t, list(top_level_functions(t)),
                                 lambda ty: ty.split()[-1] in file_aggs or bool(re.match(r'^(const\s+)?(struct|union)\b', ty)))
        stats['stack_slack_locals'] += nsl
        # the module's C functions by PS2 address (recomp/rc_port.c writes the jumps to them)
        rows = sorted((int(a, 16), n) for a, n in own.items() if n in cdefs)
        t += ('\n/* port (gen/modport.py): the C functions of the module by PS2 address */\n'
              'typedef struct RcNativeFunc_%s { unsigned int addr; void *fn; } RcNativeFunc_%s;\n'
              'const RcNativeFunc_%s rcn_%s[] = {\n' % (mod, mod, mod, mod)
              + ''.join('    { 0x%08Xu, (void *)%s },\n' % (a, n) for a, n in rows)
              + '    { 0, 0 }\n};\n')
        tables[mod] = len(rows)
        # an own function still in assembly referred to by its func_ name (a call, or its address): its PS2 address
        for nm in set(re.findall(r'\bfunc_01E[0-9A-F]{5}_%s\b' % mod, t)):
            if nm not in cdefs:
                data_names.setdefault(nm, int(nm[5:13], 16))
                stats['asm_functions_called_by_address'] += 1
        # remaining address names used in the module (D_<ADDR>, D_<ADDR>_<m>): absolute symbols
        for nm in set(re.findall(r'\bD_[0-9A-F]{5,8}(?:_[bcm]\d{3})?\b', t)):
            a = addr_of_name(nm)
            if a is not None and nm not in data_alias: data_names.setdefault(nm, a)
        open(os.path.join(O, 'src', f), 'w', encoding='utf-8', newline='\n').write(t)
        files.append(f)
        stats['modules'] += 1
        stats['functions'] += len(rows)
    return files, data_names, data_alias, stats, tables


def write_table(O, tables):
    """zz_modtab.c: every native module's function table (rc_native_modules), for recomp/rc_port.c."""
    with open(os.path.join(O, 'src', 'zz_modtab.c'), 'w', newline='\n') as w:
        w.write('/* generated by gen/modport.py: the native code modules (recomp/rc_port.c) */\n'
                'typedef struct RcNativeFunc { unsigned int addr; void *fn; } RcNativeFunc;\n'
                'typedef struct RcNativeModule { const char *name; const RcNativeFunc *funcs; unsigned int n; } RcNativeModule;\n')
        for m in sorted(tables): w.write('extern const RcNativeFunc rcn_%s[];\n' % m)
        w.write('const RcNativeModule rc_native_modules[] = {\n')
        for m in sorted(tables): w.write('    { "%s", rcn_%s, %d },\n' % (m, m, tables[m]))
        w.write('    { 0, 0, 0 }\n};\nconst unsigned int rc_native_nmodules = %d;\n' % len(tables))
