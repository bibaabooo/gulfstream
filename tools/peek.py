"""Shows what lies at an address of a PE32+ image file: a string (ASCII and UTF-16), or bytes, or pointers.
Development helper; own code.   peek.py <exe> <address as in the file> [--bytes n | --qwords n | --find <text>]"""
import struct
import sys

sys.stdout.reconfigure(errors='backslashreplace')


def load(path):
    f = open(path, 'rb')
    head = f.read(0x1000)
    pe = struct.unpack_from('<I', head, 0x3c)[0]
    nsec = struct.unpack_from('<H', head, pe + 6)[0]
    optsize = struct.unpack_from('<H', head, pe + 20)[0]
    base = struct.unpack_from('<Q', head, pe + 24 + 24)[0]
    at = pe + 24 + optsize
    if at + 40 * nsec > len(head):
        f.seek(0)
        head = f.read(at + 40 * nsec)
    sections = []
    for i in range(nsec):
        name, vsize, va, rsize, raw = struct.unpack_from('<8sIIII', head, at + 40 * i)
        sections.append((name.rstrip(b'\0').decode('latin1'), va, vsize, raw, rsize))
    return f, base, sections


def read(f, base, sections, address, n):
    rva = address - base
    for _, va, vsize, raw, rsize in sections:
        if va <= rva < va + rsize:
            f.seek(raw + rva - va)
            return f.read(min(n, va + rsize - rva))
    return b''


def main():
    f, base, sections = load(sys.argv[1])
    if sys.argv[2] == '--find':
        needle = sys.argv[3].encode('latin1')
        wide = sys.argv[3].encode('utf-16-le')
        for name, va, vsize, raw, rsize in sections:
            if name in ('.text',):
                continue
            f.seek(raw)
            data = f.read(rsize)
            for what, pattern in (('a', needle), ('w', wide)):
                at = data.find(pattern)
                shown = 0
                while at >= 0 and shown < 40:
                    start = at
                    if what == 'a':
                        while start > 0 and 32 <= data[start - 1] < 127:
                            start -= 1
                        text = data[start:start + 200].split(b'\0', 1)[0].decode('latin1')
                    else:
                        while start > 1 and 32 <= data[start - 2] < 127 and data[start - 1] == 0:
                            start -= 2
                        text = data[start:start + 400].decode('utf-16-le', 'replace').split('\0', 1)[0]
                    print(f'{base + va + start:#x} {name} {what}: {text}')
                    shown += 1
                    at = data.find(pattern, at + len(pattern))
        return
    address = int(sys.argv[2], 16)
    mode = sys.argv[3] if len(sys.argv) > 3 else '--string'
    count = int(sys.argv[4]) if len(sys.argv) > 4 else 16
    if mode == '--bytes':
        data = read(f, base, sections, address, count)
        for i in range(0, len(data), 16):
            print(f'{address + i:#x}: ' + ' '.join(f'{b:02x}' for b in data[i:i + 16]))
    elif mode == '--qwords':
        data = read(f, base, sections, address, 8 * count)
        for i in range(0, len(data) - 7, 8):
            print(f'{address + i:#x}: {struct.unpack_from("<Q", data, i)[0]:#018x}')
    else:
        data = read(f, base, sections, address, 512)
        print('ascii :', data.split(b'\0', 1)[0].decode('latin1'))
        print('utf-16:', data.decode('utf-16-le', 'replace').split('\0', 1)[0][:120])


main()
