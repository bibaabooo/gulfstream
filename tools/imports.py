"""Lists what a console title's executable imports: module, number of functions, and the names.
Own code; reads only the PE headers and the import tables.   imports.py <exe> [--names <module>]"""
import struct
import sys


def main():
    path = sys.argv[1]
    names_of = sys.argv[3].lower() if len(sys.argv) > 3 and sys.argv[2] == '--names' else None
    with open(path, 'rb') as f:
        head = f.read(0x1000)
        pe = struct.unpack_from('<I', head, 0x3c)[0]
        if head[pe:pe + 4] != b'PE\0\0':
            sys.exit('not a PE file')
        machine, nsec, _, _, _, optsize, chars = struct.unpack_from('<HHIIIHH', head, pe + 4)
        opt = pe + 24
        magic = struct.unpack_from('<H', head, opt)[0]
        if magic != 0x20b:
            sys.exit('not PE32+')
        image_base = struct.unpack_from('<Q', head, opt + 24)[0]
        size_of_image = struct.unpack_from('<I', head, opt + 56)[0]
        subsystem = struct.unpack_from('<H', head, opt + 68)[0]
        ndirs = struct.unpack_from('<I', head, opt + 108)[0]
        dirs = [struct.unpack_from('<II', head, opt + 112 + 8 * i) for i in range(ndirs)]
        sec_at = opt + optsize
        need = sec_at + 40 * nsec
        if need > len(head):
            f.seek(0); head = f.read(need)
        sections = []
        for i in range(nsec):
            name, vsize, va, rsize, raw = struct.unpack_from('<8sIIII', head, sec_at + 40 * i)
            sections.append((name.rstrip(b'\0').decode('latin1'), va, vsize, raw, rsize))

        def off(rva):
            for _, va, vsize, raw, rsize in sections:
                if va <= rva < va + max(vsize, rsize):
                    return raw + (rva - va)
            return None

        def read(rva, n):
            o = off(rva)
            if o is None:
                return b''
            f.seek(o)
            return f.read(n)

        def cstr(rva):
            b = read(rva, 256)
            return b.split(b'\0', 1)[0].decode('latin1')

        print(f'machine {machine:#x}, image base {image_base:#x}, size of image {size_of_image / 2**20:.1f} MiB, subsystem {subsystem}, characteristics {chars:#x}')
        print('sections: ' + ', '.join(f'{n} {vs / 2**20:.1f} MiB' for n, _, vs, _, _ in sections))
        modules = {}
        imp_rva, imp_size = dirs[1]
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
            fns = []
            k = 0
            while True:
                t = read(thunks + 8 * k, 8)
                if len(t) < 8:
                    break
                v = struct.unpack('<Q', t)[0]
                if v == 0:
                    break
                fns.append(f'#{v & 0xffff}' if v >> 63 else cstr((v & 0x7fffffff) + 2))
                k += 1
            modules.setdefault(module, []).extend(fns)
            i += 1
        delay = {}
        if len(dirs) > 13 and dirs[13][0]:
            i = 0
            while True:
                d = read(dirs[13][0] + 32 * i, 32)
                if len(d) < 32:
                    break
                attrs, name_rva, _, iat, int_rva = struct.unpack_from('<IIIII', d)
                if not name_rva:
                    break
                module = cstr(name_rva).lower()
                fns = []
                k = 0
                while int_rva:
                    t = read(int_rva + 8 * k, 8)
                    if len(t) < 8:
                        break
                    v = struct.unpack('<Q', t)[0]
                    if v == 0:
                        break
                    fns.append(f'#{v & 0xffff}' if v >> 63 else cstr((v & 0x7fffffff) + 2))
                    k += 1
                delay.setdefault(module, []).extend(fns)
                i += 1
        total = sum(len(v) for v in modules.values())
        print(f'imports: {len(modules)} modules, {total} functions; delay-loaded: {len(delay)} modules, {sum(len(v) for v in delay.values())} functions')
        for module, fns in sorted(modules.items(), key=lambda kv: -len(kv[1])):
            print(f'  {len(fns):5d}  {module}')
            if names_of and names_of in module:
                for fn in sorted(fns):
                    print('           ' + fn)
        for module, fns in sorted(delay.items(), key=lambda kv: -len(kv[1])):
            print(f'  {len(fns):5d}  {module} (delay)')
        tls = dirs[9] if len(dirs) > 9 else (0, 0)
        print(f'TLS directory: {"yes" if tls[0] else "no"}; exception directory {dirs[3][1] / 2**20:.1f} MiB; relocations {dirs[5][1] / 2**20:.1f} MiB')


main()
