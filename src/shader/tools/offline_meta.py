# Development helper: prints the records of an offline pipeline's stage metadata (tags 0x41 used resource, 0x42
# descriptor kind, 0x43 hash; README.md section 2a). python -I tools/offline_meta.py <file.meta>...
import struct, sys
def dump(path):
    d=open(path,'rb').read()
    print(path, len(d), 'header', d[:0x18].hex(' ', 4))
    o=0x18
    while o+4<=len(d):
        tag=struct.unpack_from('<I',d,o)[0]
        if tag==0x43:
            print('  tag 43', d[o+4:o+20].hex()); o+=24; break
        r=d[o:o+32]
        f=struct.unpack_from('<I4B3I4BII',r)
        print('  tag %02x | %3d %3d %3d %3d | %8x %8x %8x | %3d %3d %3d %3d | %8x %x' % f)
        o+=32
    if o<len(d): print('  rest', d[o:].hex(' ',4))
for p in sys.argv[1:]: dump(p)
