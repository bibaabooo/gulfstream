"""Apply checked, same-size instruction patches to an SDK cook of a test shader."""

import struct
import sys
import zlib
from pathlib import Path


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def patch(code, specification):
    for entry in specification.split(","):
        offset, before, after = (int(value, 16) for value in entry.split(":"))
        actual = u32(code, offset)
        if actual != before:
            raise ValueError(f"offset {offset:#x}: expected {before:08x}, found {actual:08x}")
        struct.pack_into("<I", code, offset, after)


def patch_native(part, specification):
    if part[0x18:0x1c] != b"XDAT":
        raise ValueError("expected a console DXIL part")
    for index in range(u32(part, 0x1c)):
        entry = 0x24 + index * 12
        kind, offset, size = struct.unpack_from("<III", part, entry)
        if kind == 0x0d:
            if part[offset:offset + 4] != b"XBCH":
                raise ValueError("expected the compressed native program")
            native = bytearray(zlib.decompress(part[offset + 24:offset + size]))
        elif kind == 0x0c:
            native = bytearray(part[offset:offset + size])
        else:
            continue
        record = 0x10 + struct.unpack_from("<Q", native, 0x70)[0]
        start, length = struct.unpack_from("<QQ", native, record)
        patch(memoryview(native)[0x10 + start:0x10 + start + length], specification)
        # Put the patched program in a raw entry to preserve all other XDAT offsets.
        part.extend(b"\0" * (-len(part) % 4))
        struct.pack_into("<III", part, entry, 0x0c, len(part), len(native))
        part.extend(native)
        return
    raise ValueError("native program missing")


def patch_offline(part, specification):
    if part[:4] != b"FSPX":
        raise ValueError("expected an XPSF directory")
    for index in range(u32(part, 8)):
        kind, offset, size = struct.unpack_from("<III", part, 16 + index * 16)
        if kind == 6:
            patch(memoryview(part)[offset:offset + size], specification)
            return
    raise ValueError("offline program missing")


def main(path, native, offline):
    original = path.read_bytes()
    if original[:4] != b"DXBC":
        raise ValueError("expected a DXBC container")
    count = u32(original, 28)
    updated = bytearray(original[:32 + count * 4])
    for index in range(count):
        slot = 32 + index * 4
        offset = u32(original, slot)
        kind, size = struct.unpack_from("<4sI", original, offset)
        data = bytearray(original[offset + 8:offset + 8 + size])
        if kind == b"DXIL" and native != "-":
            patch_native(data, native)
            native = "-"
        if kind == b"ACCC" and offline != "-":
            patch_offline(data, offline)
            offline = "-"
        updated.extend(b"\0" * (-len(updated) % 4))
        struct.pack_into("<I", updated, slot, len(updated))
        updated.extend(struct.pack("<4sI", kind, len(data)))
        updated.extend(data)
    if native != "-" or offline != "-":
        raise ValueError("missing DXIL or ACCC part")
    struct.pack_into("<I", updated, 24, len(updated))
    path.write_bytes(updated)


if __name__ == "__main__":
    main(Path(sys.argv[1]), sys.argv[2], sys.argv[3])
