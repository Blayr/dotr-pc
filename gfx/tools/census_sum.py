#!/usr/bin/env python3
"""census_sum.py <DotR-PC.log> name:from-to ... : summarise DOTR_GS_CENSUS lines per screen (field ranges).
Per screen: primitives per field by kind, the distinct drawing modes (compact), texture uploads, feedback, VU1 share."""
import re, sys, collections

PRIM = {0: 'point', 1: 'line', 2: 'linestrip', 3: 'tri', 4: 'tristrip', 5: 'trifan', 6: 'sprite'}
PSM = {0x00: 'CT32', 0x01: 'CT24', 0x02: 'CT16', 0x0a: 'CT16S', 0x13: 'T8', 0x14: 'T4', 0x1b: 'T8H', 0x24: 'T4HL',
       0x2c: 'T4HH', 0x30: 'Z32', 0x31: 'Z24', 0x32: 'Z16', 0x3a: 'Z16S'}


def parse(path):
    rows = []
    for line in open(path, errors='replace'):
        m = re.search(r'census (\d+):\s+(\d+) x (.*)', line)
        if m:
            rows.append((int(m.group(1)), int(m.group(2)), m.group(3)))
    return rows


def compact(key):
    if key.startswith('trx'):
        return None
    g = lambda pat: re.search(pat, key).group(1)
    f = {'prim': g(r'prim (\d+)'), 'iip': g(r'iip (\d)'), 'tme': g(r'tme (\d)'), 'fge': g(r'fge (\d)'),
         'abe': g(r'abe (\d)'), 'aa1': g(r'aa1 (\d)'), 'psm': g(r'tex psm (\w+)'), 'cpsm': g(r'cpsm (\w+)'),
         'tfx': g(r'tfx (\d)'), 'mmag': g(r'mmag (\d)')}
    tme = f.get('tme') == '1'
    parts = [PRIM.get(int(f['prim']), f['prim'])]
    if tme:
        psm = PSM.get(int(f['psm'], 16), f['psm'])
        parts.append('tex ' + psm + ('/' + PSM.get(int(f['cpsm'], 16), f['cpsm']) if psm.startswith('T') else '') +
                     (' bilinear' if f.get('mmag') == '1' else '') + ' tfx%s' % f['tfx'])
    else:
        parts.append('flat' if f['iip'] == '0' else 'gouraud')
    if f['abe'] == '1':
        a = re.search(r'alpha (\d{4}) fix (\d+)', key)
        parts.append('blend ' + a.group(1) + (' fix%s' % a.group(2) if a.group(1)[2] == '2' else ''))
    t = re.search(r'test ate (\d) atst (\d) afail (\d) date (\d)/(\d) zte (\d) ztst (\d)', key).groups()
    if t[0] == '1':
        parts.append('atest%s/%s' % (t[1], t[2]))
    if t[3] == '1':
        parts.append('datest')
    if t[6] in ('2', '3'):
        parts.append('ztest%s' % t[6])
    if 'zmsk 0' in key and t[6] in ('2', '3'):
        parts.append('zwrite')
    if f.get('fge') == '1':
        parts.append('fog')
    if f.get('aa1') == '1':
        parts.append('aa')
    fb = re.search(r'texfb (\w+)', key)
    if fb and fb.group(1) != 'no':
        parts.append('FROM-FRAMEBUFFER(%s)' % fb.group(1))
    if 'scissor part' in key:
        parts.append('scissored')
    parts.append('[' + re.search(r'src (\w+)', key).group(1) + ']')
    return ' '.join(parts)


def main():
    rows = parse(sys.argv[1])
    for spec in sys.argv[2:]:
        name, rng = spec.split(':')
        a, b = map(int, rng.split('-'))
        sel = [r for r in rows if a <= r[0] <= b]
        if not sel:
            print('== %s: no census lines' % name)
            continue
        fields = max(1, len({r[0] for r in sel}) * 60)
        modes, trx, kinds = collections.Counter(), collections.Counter(), collections.Counter()
        src = collections.Counter()
        for _, n, k in sel:
            c = compact(k)
            if c is None:
                m = re.match(r'trx dir (\d) spsm (\w+) dpsm (\w+) (\d+)x(\d+)', k)
                trx['%s %s %sx%s' % ({'0': 'upload', '1': 'readback', '2': 'vram-copy'}.get(m.group(1), m.group(1)),
                                     PSM.get(int(m.group(3), 16), m.group(3)), m.group(4), m.group(5))] += n
                continue
            modes[c] += n
            kinds[c.split()[0]] += n
            src[re.search(r'src (\w+)', k).group(1)] += n
        print('== %s (fields %d-%d): %.0f primitives/field (%s); from VU1: %.0f%%' % (
            name, a, b, sum(kinds.values()) / fields,
            ', '.join('%s %.0f' % (k, v / fields) for k, v in kinds.most_common()),
            100.0 * src['vu1'] / max(1, sum(src.values()))))
        for c, n in modes.most_common(14):
            print('   %7.1f/field  %s' % (n / fields, c))
        if len(modes) > 14:
            print('   ... %d more modes' % (len(modes) - 14))
        for t, n in trx.most_common(6):
            print('   upload %6.2f/field  %s' % (n / fields, t))


if __name__ == '__main__':
    main()
