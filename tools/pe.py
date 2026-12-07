"""Reads a PE32+ image's headers and import tables. Own code, no third-party module."""
import struct


def imports(path):
    """-> (info dict, {module_lower: [function names or '#ordinal']})"""
    with open(path, 'rb') as f:
        head = f.read(0x1000)
        pe = struct.unpack_from('<I', head, 0x3c)[0]
        if head[pe:pe + 4] != b'PE\0\0':
            raise ValueError('not a PE file')
        machine, nsec, _, _, _, optsize, chars = struct.unpack_from('<HHIIIHH', head, pe + 4)
        opt = pe + 24
        if struct.unpack_from('<H', head, opt)[0] != 0x20b:
            raise ValueError('not PE32+')
        info = {
            'machine': machine,
            'image_base': struct.unpack_from('<Q', head, opt + 24)[0],
            'entry': struct.unpack_from('<I', head, opt + 16)[0],
            'size_of_image': struct.unpack_from('<I', head, opt + 56)[0],
            'subsystem': struct.unpack_from('<H', head, opt + 68)[0],
            'characteristics': chars,
        }
        ndirs = struct.unpack_from('<I', head, opt + 108)[0]
        dirs = [struct.unpack_from('<II', head, opt + 112 + 8 * i) for i in range(ndirs)]
        sec_at = opt + optsize
        if sec_at + 40 * nsec > len(head):
            f.seek(0); head = f.read(sec_at + 40 * nsec)
        sections = []
        for i in range(nsec):
            name, vsize, va, rsize, raw = struct.unpack_from('<8sIIII', head, sec_at + 40 * i)
            sections.append((name.rstrip(b'\0').decode('latin1'), va, vsize, raw, rsize))
        info['sections'] = sections
        info['dirs'] = dirs

        def read(rva, n):
            for _, va, vsize, raw, rsize in sections:
                if va <= rva < va + max(vsize, rsize):
                    f.seek(raw + (rva - va))
                    return f.read(n)
            return b''

        def cstr(rva):
            return read(rva, 512).split(b'\0', 1)[0].decode('latin1')

        modules = {}
        imp_rva = dirs[1][0] if len(dirs) > 1 else 0
        i = 0
        while imp_rva:
            d = read(imp_rva + 20 * i, 20)
            if len(d) < 20:
                break
            ilt, _, _, name_rva, iat = struct.unpack('<IIIII', d)
            if not name_rva and not iat:
                break
            module = cstr(name_rva).lower()
            thunks = ilt or iat
            k = 0
            while True:
                t = read(thunks + 8 * k, 8)
                if len(t) < 8:
                    break
                v = struct.unpack('<Q', t)[0]
                if v == 0:
                    break
                modules.setdefault(module, []).append(f'#{v & 0xffff}' if v >> 63 else cstr((v & 0x7fffffff) + 2))
                k += 1
            i += 1
        return info, modules
