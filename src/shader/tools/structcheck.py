#!/usr/bin/env python3
"""Development helper: checks the STRUCTURE of a translation against the console compiler's own listing.

    python -I tools/structcheck.py <translated.hlsl> <reference listing> [program number, default 1]

For programs whose inputs we cannot construct (the title's own), this is the check we have besides "the host
compiler accepts it": the translation carries one comment per machine instruction (`// +0x<offset>  text`).
Compared with the listing (`dxc.exe -dumpbin <container> -Fc <listing>`, Scarlett build of dxc):
- every instruction of the listing appears exactly once in the translation, with the same text, in the same
  order (none skipped, none doubled, none decoded differently),
- every branch target of the listing starts a block of the translation.
Both files are game- or SDK-derived and stay outside this tree.
"""
import re, sys

hlsl = open(sys.argv[1], encoding='utf-8', errors='replace').read()
ref = open(sys.argv[2], encoding='utf-8', errors='replace').read()
which = int(sys.argv[3]) if len(sys.argv) > 3 else 1

line = re.compile(r'^;\s+(\S.*?)\s*// ([0-9A-F]{12}):')
progs, cur, labels = [], None, None
for l in ref.splitlines():
    s = l.strip('; \t')
    if s == 'shader main':
        cur, labels = [], set()
        progs.append((cur, labels))
    elif cur is not None:
        m = line.match(l)
        if m:
            t = re.sub(r'\s+', ' ', m.group(1))
            if t != 's_code_end':
                cur.append((int(m.group(2), 16), t))
        m = re.match(r'^; label_([0-9A-F]+):', l)
        if m:
            labels.add(int(m.group(1), 16))
want, labels = progs[which - 1]

got = [(int(m.group(1), 16), re.sub(r'\s+', ' ', m.group(2)).strip())
       for m in re.finditer(r'^\s*// \+0x([0-9a-f]+)  (.*)$', hlsl, re.M)]
blocks = {int(m.group(1), 16) for m in re.finditer(r'// (?:block|loop) \+0x([0-9a-f]+)', hlsl)}

missing = [w for w in want if w not in set(got)]
# alignment padding behind an unconditional branch is never reached and is not translated
padding = [w for w in missing if w[1].startswith('s_nop')]
missing = [w for w in missing if not w[1].startswith('s_nop')]
extra = [x for x in got if x not in set(want)]
dup = len(got) - len(set(got))
order = [o for o, _ in got] == sorted(o for o, _ in got)
nolabel = sorted(l for l in labels if l not in blocks)
ok = not missing and not extra and not dup and order and not nolabel
print(f'{sys.argv[1]}: {len(want)} instructions in the listing, {len(got)} in the translation; '
      f'{len(padding)} unreached padding, {len(missing)} missing, {len(extra)} not in the listing, {dup} doubled, order {"kept" if order else "BROKEN"}; '
      f'{len(labels)} branch targets, {len(nolabel)} without a block: {"OK" if ok else "FAIL"}')
for w in missing[:5]:
    print('  missing +0x%x %s' % w)
for x in extra[:5]:
    print('  extra   +0x%x %s' % x)
sys.exit(0 if ok else 1)
