#!/usr/bin/env python3
"""Development helper: compares `xshader disasm` with the console compiler's own listing, line by line.

    python -I tools/refdiff.py <xshader.exe> <folder of containers> <folder of reference listings>

A reference listing is what the console SDK's compiler prints for a container
(`dxc.exe -dumpbin <container> -Fc <listing>`, the Scarlett build of dxc). Both are game- or SDK-derived
data and stay outside this tree. Compared per instruction: offset, encoding words and the text with runs of
blanks collapsed.
"""
import collections, os, re, subprocess, sys

line = re.compile(r'^(?:;\s+)?\s*(\S.*?)\s*// ([0-9A-F]{12}):((?: [0-9A-F]{8})+)\s*$')

def programs(text, ref):
    out, cur = [], None
    for l in text.splitlines():
        s = l.strip('; \t')
        if re.match(r'shader (main$|[A-Z][A-Z] ")', s):
            cur = []
            out.append(cur)
        elif cur is not None:
            m = line.match(l)
            if m:
                t = re.sub(r'\s+', ' ', m.group(1))
                if ref and t == 's_code_end':
                    continue
                cur.append((m.group(2), m.group(3).strip(), t))
    return out

exe, samples, refs = sys.argv[1:4]
files = same = diff = 0
progs = missing = 0
kinds = collections.Counter()
examples = {}
for name in sorted(os.listdir(samples)):
    base = name.split('.')[0]
    refpath = os.path.join(refs, base + '.txt')
    if not os.path.exists(refpath):
        refpath = os.path.join(refs, os.path.splitext(name)[0] + '.txt')
    if not os.path.exists(refpath):
        continue
    files += 1
    mine = programs(subprocess.run([exe, 'disasm', os.path.join(samples, name)], capture_output=True, text=True).stdout, False)
    ref = programs(open(refpath, encoding='utf-8', errors='replace').read(), True)
    progs += len(ref)
    missing += max(0, len(ref) - len(mine))
    for a, b in zip(mine, ref):
        bd = {o: (w, t) for o, w, t in b}
        for o, w, t in a:
            if o not in bd:
                kinds['offset not in reference (length of an earlier instruction wrong)'] += 1
                diff += 1
                examples.setdefault('offset', (name, o, t, ''))
            elif bd[o] == (w, t):
                same += 1
            else:
                diff += 1
                k = t.split(' ')[0]
                kinds[k] += 1
                examples.setdefault(k, (name, o, t, bd[o][1]))
        if len(a) != len(b):
            kinds['instruction count differs'] += 1
print(f'{files} containers, {progs} reference programs ({missing} not found by our reader), '
      f'{same} instructions identical, {diff} different')
for k, n in kinds.most_common():
    print(f'  {n:6d}  {k}')
    if k in examples:
        f, o, t, r = examples[k]
        print(f'          {f} +{o}\n            ours: {t}\n            ref:  {r}')
