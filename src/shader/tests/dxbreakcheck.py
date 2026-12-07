"""Static check of compiled per-lane translations for the shape that hung the host (src\\shader\\README.md 11.16, 11.18).

  python -I dxbreakcheck.py [--dxc <dxc.exe>] [--barrier-only] <file.dxil | file.ll | folder> ...

DXC keeps, for a loop with a `break` whose exit a wave intrinsic depends on, a second backward edge on that exit: the
exit branch tests a load of the constant `@dx.break.cond` and its other target is the loop's latch ("dx.break").
Loops left through such a branch did not end on the RTX 5080 (driver 32.0.16.2114): inside a loop that holds a group
barrier (the paired form of f08d0079ef441f30, 11.16) and in two nested loops without any barrier (the paired form of
a6ddaf8cac41724f, 11.18, where the same program with the same inputs ran once its loops had no `break`). This check
finds a dx.break branch that is an exit of a natural loop; with --barrier-only (the rule before translator 63) only
one inside a loop that also holds a `dx.op.barrier` call. A .dxil file is disassembled with `dxc -dumpbin` (DXC from
--dxc, the XL_DXC_EXE variable, or C:\\gulfstream-work\\sdk\\dxc\\bin\\x64\\dxc.exe).
Prints one line per file with dx.break branches; exit 1 when a file has the shape.
"""
import os
import re
import subprocess
import sys


def blocks_of(text):
    """Blocks of @main: name -> (lines, successors)."""
    blocks, order, cur, inside = {}, [], None, False
    for line in text.split('\n'):
        if line.startswith('define void @main'):
            inside, cur = True, '0'
            blocks[cur] = []
            order.append(cur)
            continue
        if not inside:
            continue
        if line.startswith('}'):
            break
        m = re.match(r'^; <label>:(\d+)', line)
        if m:
            cur = m.group(1)
            blocks[cur] = []
            order.append(cur)
        elif line.strip():
            blocks[cur].append(line)
    succ = {}
    for b in order:
        last = blocks[b][-1].strip() if blocks[b] else ''
        succ[b] = re.findall(r'label %(\d+)', last) if last.startswith(('br ', 'switch ')) else []
    return blocks, order, succ


def dominators(order, succ):
    pred = {b: [] for b in order}
    for b in order:
        for s in succ[b]:
            pred[s].append(b)
    seen, post, stack = {'0'}, [], [('0', iter(succ['0']))]
    while stack:
        n, it = stack[-1]
        for s in it:
            if s not in seen:
                seen.add(s)
                stack.append((s, iter(succ[s])))
                break
        else:
            post.append(n)
            stack.pop()
    rpo = post[::-1]
    idx = {b: i for i, b in enumerate(rpo)}
    idom = {'0': '0'}

    def inter(a, b):
        while a != b:
            while idx[a] > idx[b]:
                a = idom[a]
            while idx[b] > idx[a]:
                b = idom[b]
        return a
    changed = True
    while changed:
        changed = False
        for b in rpo[1:]:
            ps = [p for p in pred[b] if p in idom]
            n = ps[0]
            for p in ps[1:]:
                n = inter(p, n)
            if idom.get(b) != n:
                idom[b] = n
                changed = True
    return idom, rpo, idx, pred


def check(text, barrier_only=False):
    """(dx.break branches, those that are an exit of a natural loop (with barrier_only: of one that holds a barrier))."""
    if '@dx.break.cond' not in text:
        return 0, []
    blocks, order, succ = blocks_of(text)
    if not order:
        return 0, []
    # the values that test the constant: %c = icmp eq i32 %l, 0 with %l = load ... @dx.break.cond
    loads, conds = set(), set()
    for b in order:
        for line in blocks[b]:
            m = re.match(r'\s*(%\d+) = load i32, i32\* getelementptr inbounds \(\[1 x i32\], \[1 x i32\]\* @dx\.break\.cond', line)
            if m:
                loads.add(m.group(1))
            m = re.match(r'\s*(%\d+) = icmp eq i32 (%\d+), 0', line)
            if m and m.group(2) in loads:
                conds.add(m.group(1))
    breaks = [b for b in order if blocks[b] and re.match(r'\s*br i1 (%\d+),', blocks[b][-1]) and
              re.match(r'\s*br i1 (%\d+),', blocks[b][-1]).group(1) in conds]
    if not breaks:
        return 0, []
    idom, rpo, idx, pred = dominators(order, succ)

    def dominates(a, b):
        while True:
            if a == b:
                return True
            if b == idom[b]:
                return False
            b = idom[b]
    loops = {}
    for b in rpo:
        for s in succ[b]:
            if s in idx and idx[s] <= idx[b] and dominates(s, b):
                body = loops.setdefault(s, {s})
                work = [b]
                while work:
                    n = work.pop()
                    if n not in body:
                        body.add(n)
                        work.extend(pred[n])
    barrier = {b for b in rpo if any('call void @dx.op.barrier' in line for line in blocks[b])}
    if barrier_only:
        bad = [b for b in breaks if any(b in body and body & barrier for body in loops.values())]
    else:
        bad = [b for b in breaks if any(b in body and any(s not in body for s in succ[b]) for body in loops.values())]
    return len(breaks), bad


def read(path, dxc):
    if path.endswith('.ll'):
        return open(path, encoding='utf-8', errors='replace').read()
    return subprocess.run([dxc, '-nologo', '-dumpbin', path], capture_output=True, text=True, errors='replace').stdout


def main(argv):
    dxc = os.environ.get('XL_DXC_EXE', r'C:\gulfstream-work\sdk\dxc\bin\x64\dxc.exe')
    files = []
    barrier_only = False
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == '--barrier-only':
            barrier_only = True
        elif a == '--dxc' and i + 1 < len(argv):
            dxc = argv[i + 1]
            i += 1
        elif os.path.isdir(a):
            for root, _, names in os.walk(a):
                files += [os.path.join(root, x) for x in names if x.endswith(('.dxil', '.ll'))]
        else:
            files.append(a)
        i += 1
    checked = bad = 0
    for f in sorted(files):
        n, hit = check(read(f, dxc), barrier_only)
        checked += 1
        if hit:
            bad += 1
        if n:
            print('%s: %d dx.break branches, %d %s%s' % (
                os.path.basename(f), n, len(hit), 'inside a loop that holds a group barrier' if barrier_only else 'exits of a loop', (' (blocks ' + ', '.join('%' + b for b in hit[:6]) + ')') if hit else ''))
    print('dxbreakcheck: %d files checked, %d with a dx.break exit %s' % (checked, bad, 'inside a barrier loop' if barrier_only else 'of a loop'))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
