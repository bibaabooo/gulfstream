"""Static check of the group-uniform skeleton in translations of the per-lane forms (src\\shader\\README.md 11.4, 11.14).

  python -I hybridcheck.py <file.hlsl | folder> ...

Checks every paired or hybrid translation (the header line names the form) against G1-G4, by the shape of the text
alone, so that a translation that could leave a group waiting at a barrier is found before it runs:
  G1  an XL_SYNC stands outside conditionals and plain loops. In the single-wave
      paired form (11.19), scalar PC gates and tagged loops are group-uniform too;
  G2  a g-loop `[loop] for (;;) {  // g-loop` has exactly one exit, `if (xl_xa[(xl_g - 1u) & 1u] != xl_g - 1u) break;`,
      directly after an XL_SYNC of its own level, and no other break, continue or return at its level;
  G3  main never returns;
  G4  xl_g changes only in XL_SYNC; xl_xa is written only on the line before an XL_SYNC (and in the prologue) and read
      only on the line after one;
  G5  paired form: no loop of main but a g-loop holds a `break` or a `continue` (11.16, 11.18: a plain loop is
      `do { ... } while (<its tag>);`; with `break` the host compiler can keep a "dx.break" edge on the loop's exit,
      the shape that hung the host inside a g-loop (f08d0079ef441f30) and in two nested loops without any barrier
      (a6ddaf8cac41724f)). A translation made with XS_PER_LANE_BREAK_LOOPS=1, the control, fails this rule: it is
      not for the GPU;
  and every exchange slot is written with generation xl_g and read with xl_g - 1u.
Exit 0 when every checked file passes; each violation is printed with its line.
"""
import os
import re
import sys

BARRIER = re.compile(r'\b(GroupMemoryBarrierWithGroupSync|AllMemoryBarrierWithGroupSync|DeviceMemoryBarrierWithGroupSync)\b')
EXIT = 'if (xl_xa[(xl_g - 1u) & 1u] != xl_g - 1u) break;'


def strip_comment(line):
    i = line.find('//')
    return line if i < 0 else line[:i]


def check(path):
    text = open(path, encoding='utf-8', errors='replace').read()
    if 'Paired form' not in text[:600] and 'Hybrid form' not in text[:600]:
        return None
    errors = []
    lines = text.split('\n')
    g5 = 'Paired form' in text[:600]
    # One host wave owns the entire group. The emitter may nest a site in
    # a tagged loop whose entry and back edge both depend only on the scalar PC.
    single = g5 and '[WaveSize(32)]\n[numthreads(32, 1, 1)]' in text and \
        re.search(r'^#define XL_SYNC (?:Group|All)MemoryBarrierWithGroupSync\(\);$', text, re.M) is not None
    start = next((i for i, l in enumerate(lines) if l.startswith('void main(')), None)
    if start is None:
        return ['no main']
    stack = []  # kinds of the open braces inside main: func, gloop, loop, if, block
    exits = {}  # g-loop (line of its opening) -> exits at its level
    prev_code = ''
    prev_sync = False
    for n in range(start, len(lines)):
        raw = lines[n]
        code = strip_comment(raw).strip()
        where = '%s:%d: ' % (os.path.basename(path), n + 1)
        if not code:
            continue
        kinds = [k for k, _ in stack]
        own_gloop = stack[-1][1] if stack and stack[-1][0] == 'gloop' else None
        is_sync = code == 'XL_SYNC'
        if is_sync or BARRIER.search(code):
            if not is_sync:
                errors.append(where + 'a group barrier outside XL_SYNC: ' + code)
            allowed = ('func', 'pc_entry', 'pc_loop') if single else ('func', 'gloop')
            if any(k not in allowed for k in kinds):
                errors.append(where + 'G1: XL_SYNC under ' + '/'.join(kinds))
        if re.search(r'\bxl_g\s*(\+\+|\+=|-=|=(?!=))', code) and not code.startswith('uint xl_g = 0u;'):
            errors.append(where + 'G4: xl_g changed outside XL_SYNC: ' + code)
        if 'xl_xa[' in code:
            write = re.search(r'xl_xa\[[^\]]*\]\s*=(?!=)', code)
            if write and 'xl_xa[0] = 0u; xl_xa[1] = 0u;' not in code:
                nxt = strip_comment(lines[n + 1]).strip() if n + 1 < len(lines) else ''
                if nxt != 'XL_SYNC':
                    errors.append(where + 'G4: xl_xa written not right before an XL_SYNC')
            if not write and not prev_sync:
                errors.append(where + 'G4: xl_xa read not right after an XL_SYNC')
        for m in re.finditer(r'XL_[VM]\((xl_g(?: - 1u)?),', code):
            gen = m.group(1)
            after = code[m.end():]
            # a publish: an assignment to the slot or an InterlockedOr into it; a collect: anything else
            publish = re.match(r'[^)]*\)\s*=(?!=)', after) is not None or code[:m.start()].endswith('InterlockedOr(')
            if publish and gen != 'xl_g':
                errors.append(where + 'a slot written with generation ' + gen)
            if not publish and gen != 'xl_g - 1u':
                errors.append(where + 'a slot read with generation ' + gen)
        if re.search(r'\breturn\b', code):
            errors.append(where + 'G3: return in main')
        # the innermost loop around this line: a break or continue here leaves or restarts it
        inner_loop = next((k for k, _ in reversed(stack) if k in ('gloop', 'loop', 'pc_loop')), None)
        if single and stack and stack[-1][0] == 'pc_loop' and code.startswith('} while') and not re.fullmatch(
                r'\} while \(next >= 0x80000000u && \(next & 0x7fffffffu\) >= 0x[0-9a-f]+u && '
                r'\(next & 0x7fffffffu\) < 0x[0-9a-f]+u\);', code):
            errors.append(where + 'single-wave loop exit does not use the scalar PC tag')
        if code == EXIT:
            if own_gloop is None:
                errors.append(where + 'G2: an exit test outside a g-loop\'s own level')
            else:
                if not prev_sync:
                    errors.append(where + 'G2: the exit test does not follow an XL_SYNC')
                exits[own_gloop] = exits.get(own_gloop, 0) + 1
        elif inner_loop == 'gloop' and re.search(r'\b(break|continue)\b', code):
            errors.append(where + 'G2: break or continue of a g-loop: ' + code)
        elif g5 and inner_loop in ('loop', 'pc_loop') and re.search(r'\b(break|continue)\b', code) and \
                not (re.search(r'\b(do|for|while)\b', code) and code.count('{') == code.count('}')):
            # (a loop written on one line, e.g. a compare-exchange retry, is its own loop)
            errors.append(where + 'G5: break or continue of a plain loop: ' + code)
        # braces: the net change of the line (a one-line `if (...) { ... }` opens and closes on it)
        net = code.count('{') - code.count('}')
        if net < 0:
            for _ in range(-net):
                if stack:
                    stack.pop()
        elif net > 0:
            if not stack:
                kind = 'func'
            elif re.match(r'^\[loop\] for \(;;\) \{$', code) and 'g-loop' in raw:
                kind = 'gloop'
            elif single and re.fullmatch(r'if \(next <= 0x[0-9a-f]+u\) \{', code):
                kind = 'pc_entry'
            elif single and code == 'do {':
                kind = 'pc_loop'
            elif re.match(r'^(\[loop\] |\[unroll\] )?(while|for|do)\b', code):
                kind = 'loop'
            elif re.match(r'^(if|else)\b', code):
                kind = 'if'
            else:
                kind = 'block'
            for _ in range(net):
                stack.append((kind, n if kind == 'gloop' else None))
            if kind == 'gloop':
                exits.setdefault(n, 0)
        prev_sync = is_sync
        prev_code = code
        if not stack and n > start + 1:
            break
    for line, count in exits.items():
        if count != 1:
            errors.append('%s:%d: G2: a g-loop with %d exits' % (os.path.basename(path), line + 1, count))
    return errors


def main(argv):
    files = []
    for a in argv:
        if os.path.isdir(a):
            for root, _, names in os.walk(a):
                files += [os.path.join(root, x) for x in names if x.endswith('.hlsl')]
        else:
            files.append(a)
    checked = bad = 0
    for f in sorted(files):
        r = check(f)
        if r is None:
            continue
        checked += 1
        if r:
            bad += 1
            for e in r[:20]:
                print(e)
    print('hybridcheck: %d per-lane translations checked, %d with violations' % (checked, bad))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
