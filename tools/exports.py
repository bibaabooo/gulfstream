"""Lists the names a PE image exports.   exports.py <dll> [<dll> ...]"""
import struct
import sys


def exports(path):
    with open(path, 'rb') as f:
        data = f.read()
    pe = struct.unpack_from('<I', data, 0x3c)[0]
    nsec, optsize = struct.unpack_from('<H', data, pe + 6)[0], struct.unpack_from('<H', data, pe + 20)[0]
    opt = pe + 24
    exp_rva, exp_size = struct.unpack_from('<II', data, opt + 112)
    sections = [struct.unpack_from('<8sIIII', data, opt + optsize + 40 * i) for i in range(nsec)]

    def off(rva):
        for _, vsize, va, rsize, raw in sections:
            if va <= rva < va + max(vsize, rsize):
                return raw + rva - va
        raise ValueError(hex(rva))

    if not exp_rva:
        return []
    d = off(exp_rva)
    n_names, = struct.unpack_from('<I', data, d + 24)
    names_rva, = struct.unpack_from('<I', data, d + 32)
    out = []
    for i in range(n_names):
        rva, = struct.unpack_from('<I', data, off(names_rva) + 4 * i)
        o = off(rva)
        out.append(data[o:data.index(b'\0', o)].decode('latin1'))
    return out


for p in sys.argv[1:]:
    names = exports(p)
    print(f'{p}: {len(names)} exports')
    print('   ' + ' '.join(names)[:1500])
