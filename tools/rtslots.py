"""Which interface and which method slot of the game runtime each runtime function of the SDK uses.
Input: the text `dumpbin /disasm:nobytes` prints for the SDK's xgameruntime.lib (kept outside this tree).
Output, one line per function:  <interface guid> <slot> <function>      (slot = vtable offset / 8)
Development helper; own code. The output is derived from the SDK and stays outside the tree as well.
   rtslots.py <disasm.txt> [> slots.txt]"""
import re
import sys

label = re.compile(r'^(\S+):$')
guid = re.compile(r'lea\s+(rcx|rdx),\[_GUID_([0-9a-f_]+)\]')
load = re.compile(r'mov\s+rax,qword ptr \[rax\+([0-9A-F]+)h\]')
load0 = re.compile(r'mov\s+rax,qword ptr \[rax\]')


def main():
    name = None
    provider = interface = None
    queried = False
    slot = None
    seen = set()
    for line in open(sys.argv[1], encoding='latin1'):
        m = label.match(line)
        if m:
            name, provider, interface, queried, slot = m.group(1), None, None, False, None
            continue
        if not name:
            continue
        m = guid.search(line)
        if m and not queried:
            g = m.group(2).replace('_', '-')
            if m.group(1) == 'rcx':
                provider = g
            else:
                interface = g
            continue
        if 'call' in line and 'QueryApiImpl' in line:
            queried = True
            continue
        if queried and slot is None:
            m = load.search(line)
            if m:
                slot = int(m.group(1), 16) // 8
            continue
        if queried and slot is not None and 'call' in line and 'guard' in line:
            if slot != 2 and (name, interface) not in seen:  # 2 is Release
                seen.add((name, interface))
                print(f'{interface} {slot:3d} {name}   (provider {provider})')
            provider = interface = None
            queried = False
            slot = None


main()
