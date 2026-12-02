#!/usr/bin/env python3
"""Stand-in for fxc when the Windows SDK's shader compiler is not there (Linux cross builds, the build container).

The GPU renderer's shaders, compiled by fxc, are kept in gfx/gpu/prebuilt/<name>.cso with the hash of the HLSL each
was compiled from (prebuilt/SOURCES). Called with fxc's arguments, this writes the same header fxc would (-Vn name,
-Fh out), from the .cso, after checking that the HLSL has not changed since.

    fxc_prebuilt.py [fxc arguments ...] <file.hlsl>      (what gfx/CMakeLists.txt runs when there is no fxc)
    fxc_prebuilt.py --update <dir with fxc's headers>    (after compiling with the real fxc: refresh prebuilt/)
"""
import hashlib
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PRE = os.path.join(HERE, 'prebuilt')
INCLUDES = ['gs_mem.hlsli']   # every shader includes it (the CMake rules depend on it too)


def source_hash(hlsl):
    h = hashlib.sha256()
    for p in [os.path.join(HERE, hlsl)] + [os.path.join(HERE, i) for i in INCLUDES]:
        with open(p, 'rb') as f:
            h.update(f.read().replace(b'\r\n', b'\n'))
    return h.hexdigest()


def read_sources():
    out = {}
    with open(os.path.join(PRE, 'SOURCES')) as f:
        for line in f:
            if line.strip() and not line.startswith('#'):
                name, hlsl, digest = line.split()
                out[name] = (hlsl, digest)
    return out


def header(name, data):
    rows = [', '.join(str(b) for b in data[i:i + 16]) for i in range(0, len(data), 16)]
    return ('// %s: prebuilt by fxc (gfx/gpu/prebuilt/%s.cso, written by gfx/gpu/fxc_prebuilt.py)\n'
            'const BYTE g_%s[] =\n{\n    %s\n};\n' % (name, name, name, ',\n    '.join(rows)))


def update(src_dir):
    """Take fxc's headers from a build and the HLSL each came from (its own // comments or the current SOURCES)."""
    known = read_sources() if os.path.exists(os.path.join(PRE, 'SOURCES')) else {}
    lines = ['# name, the HLSL it is compiled from, sha256 of that HLSL + gs_mem.hlsli (fxc_prebuilt.py --update)']
    for fn in sorted(os.listdir(src_dir)):
        if not fn.endswith('.h'):
            continue
        name = fn[:-2]
        text = open(os.path.join(src_dir, fn)).read()
        m = re.search(r'const BYTE g_%s\[\] =\s*\{([^}]*)\}' % re.escape(name), text)
        if not m:
            continue
        data = bytes(int(x) for x in m.group(1).split(',') if x.strip())
        hlsl = known.get(name, (None,))[0] or name.split('_')[0] + '.hlsl'
        if name.startswith('fast_'):
            hlsl = known.get(name, (None,))[0] or ('fast_draw.hlsl' if name in ('fast_vs', 'fast_ps') else 'fast_conv.hlsl')
        if name.startswith('nr_'):
            hlsl = '../../render/nr.hlsl'
        if name.startswith('readout'):
            hlsl = 'readout.hlsl'
        if not os.path.exists(os.path.join(HERE, hlsl)):
            sys.exit('fxc_prebuilt: which HLSL is %s from? add it to prebuilt/SOURCES' % name)
        with open(os.path.join(PRE, name + '.cso'), 'wb') as f:
            f.write(data)
        lines.append('%s %s %s' % (name, hlsl, source_hash(hlsl)))
    with open(os.path.join(PRE, 'SOURCES'), 'w', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')
    print('fxc_prebuilt: %d shaders in %s' % (len(lines) - 1, PRE))


def main(argv):
    if argv[:1] == ['--update']:
        return update(argv[1])
    name = out = None
    i = 0
    while i < len(argv):
        if argv[i] == '-Vn':
            name = argv[i + 1][2:] if argv[i + 1].startswith('g_') else argv[i + 1]
            i += 1
        elif argv[i] == '-Fh':
            out = argv[i + 1]
            i += 1
        i += 1
    if not name or not out:
        sys.exit('fxc_prebuilt: need -Vn and -Fh')
    sources = read_sources()
    if name not in sources:
        sys.exit('fxc_prebuilt: no prebuilt shader %s (compile it with fxc, then fxc_prebuilt.py --update)' % name)
    hlsl, digest = sources[name]
    if source_hash(hlsl) != digest:
        sys.exit('fxc_prebuilt: gfx/gpu/%s changed since %s was prebuilt: compile the shaders with fxc '
                 '(toolchain/build-shaders.sh or a Windows build), then run fxc_prebuilt.py --update <headers dir>'
                 % (hlsl, name))
    with open(os.path.join(PRE, name + '.cso'), 'rb') as f:
        data = f.read()
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    with open(out, 'w', newline='\n') as f:
        f.write(header(name, data))


if __name__ == '__main__':
    main(sys.argv[1:])
