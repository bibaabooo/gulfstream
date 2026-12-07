"""Development helper: publishes zlib test streams for xcrdapi_test.exe in a new scratch folder (default
C:\\gulfstream-work\\xl-scratch\\dstorage\\vectors). All data is generated here (random, patterns, text-like);
nothing comes from the game. Each case is <name>.z (the stream) and <name>.raw (what it must inflate to); broken
streams are <name>.bad with the expected error in the first line of <name>.err."""
import os
import random
import sys
import tempfile
import zlib

target = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else r"C:\gulfstream-work\xl-scratch\dstorage\vectors")
if os.path.lexists(target):
    sys.exit("Vector directory already exists. Choose a new path: " + target)
parent = os.path.dirname(target)
os.makedirs(parent, exist_ok=True)
stage = tempfile.TemporaryDirectory(prefix=".dstorage-vectors-", dir=parent)
out = stage.name
rng = random.Random(1950)


def text(n):
    words = [b"the", b"stream", b"of", b"pages", b"zlib", b"deflate", b"queue", b"request", b"status", b"\n",
             b"fence", b"memory", b"texture", b"0123456789", b"window", b"distance", b"length", b"literal"]
    parts, size = [], 0
    while size < n:
        w = rng.choice(words) + b" "
        parts.append(w)
        size += len(w)
    return b"".join(parts)[:n]


def periodic(n, period):
    pat = bytes(rng.randrange(256) for _ in range(period))
    return (pat * (n // period + 1))[:n]


def mixed(n):
    parts, size = [], 0
    while size < n:
        kind = rng.randrange(4)
        k = rng.randrange(1, 5000)
        if kind == 0:
            parts.append(os.urandom(k))
        elif kind == 1:
            parts.append(bytes([rng.randrange(256)]) * k)
        elif kind == 2:
            parts.append(text(k))
        else:
            parts.append(periodic(k, rng.randrange(1, 40)))
        size += k
    return b"".join(parts)[:n]


def write(name, raw, stream):
    with open(os.path.join(out, name + ".z"), "wb") as f:
        f.write(stream)
    with open(os.path.join(out, name + ".raw"), "wb") as f:
        f.write(raw)


cases = 0
datasets = {
    "empty": b"",
    "one": b"x",
    "text4k": text(4096),
    "text64k": text(65536),
    "random64k": os.urandom(65536),
    "zeros64k": bytes(65536),
    "mixed64k": mixed(65536),
    "mixed1m": mixed(1 << 20),
    "text1m": text(1 << 20),
}
for p in (1, 2, 3, 4, 5, 6, 7, 8, 9, 15, 16, 17, 31, 255, 258, 4096, 32768):
    datasets["period%d" % p] = periodic(70000, p)

for name, raw in datasets.items():
    for level in (0, 1, 6, 9):
        for strategy, sname in ((zlib.Z_DEFAULT_STRATEGY, "def"), (zlib.Z_FILTERED, "filt"), (zlib.Z_HUFFMAN_ONLY, "huff"),
                                (zlib.Z_RLE, "rle"), (zlib.Z_FIXED, "fixed")):
            if level == 0 and strategy != zlib.Z_DEFAULT_STRATEGY:
                continue
            c = zlib.compressobj(level, zlib.DEFLATED, 15, 9, strategy)
            write("%s_l%d_%s" % (name, level, sname), raw, c.compress(raw) + c.flush())
            cases += 1
    for wbits in (9, 10, 12):
        c = zlib.compressobj(6, zlib.DEFLATED, wbits, 1)
        write("%s_w%d" % (name, wbits), raw, c.compress(raw) + c.flush())
        cases += 1
    # many small blocks: flush every few KiB (Z_FULL_FLUSH puts stored empty blocks between)
    c = zlib.compressobj(6)
    pieces = [c.compress(raw[i:i + 3000]) + c.flush(zlib.Z_FULL_FLUSH if (i // 3000) % 2 else zlib.Z_SYNC_FLUSH)
              for i in range(0, len(raw), 3000)]
    write("%s_flushes" % name, raw, b"".join(pieces) + c.flush())
    cases += 1

# The title's common case: 64 KiB pages of mixed content, level 9.
for i in range(32):
    raw = mixed(65536)
    write("page%02d" % i, raw, zlib.compress(raw, 9))
    cases += 1

# A large one (32 MiB, the API's destination limit).
big = mixed(32 << 20)
write("big32m", big, zlib.compress(big, 6))
cases += 1

# Broken streams.
good = zlib.compress(mixed(65536), 6)
bad = {
    "badheader_method": (bytes([0x79]) + good[1:], "BadHeader"),
    "badheader_check": (bytes([good[0], good[1] ^ 1]) + good[2:], "BadHeader"),
    "badheader_dict": (bytes([0x78, 0xbb]) + good[2:], "BadHeader"),
    "badadler": (good[:-1] + bytes([good[-1] ^ 0x55]), "Parity"),
    "truncated_half": (good[:len(good) // 2], "Truncated"),
    "truncated_adler": (good[:-2], "Truncated"),
    "badblocktype": (bytes([0x78, 0x9c, 0x07]) + bytes(16), "BadData"),
    "storedlen": (bytes([0x78, 0x01, 0x01, 0x05, 0x00, 0x00, 0x00]) + bytes(8), "BadData"),
}
for name, (stream, err) in bad.items():
    with open(os.path.join(out, name + ".bad"), "wb") as f:
        f.write(stream)
    with open(os.path.join(out, name + ".err"), "w") as f:
        f.write(err + "\n")
# Flipped bytes: any error is fine, but no crash and no false success.
for i in range(200):
    s = bytearray(good)
    for _ in range(rng.randrange(1, 4)):
        s[rng.randrange(2, len(s) - 4)] ^= 1 << rng.randrange(8)
    with open(os.path.join(out, "flip%03d.bad" % i), "wb") as f:
        f.write(bytes(s))
    with open(os.path.join(out, "flip%03d.err" % i), "w") as f:
        f.write("Any\n")
# On Windows, rename fails if another generator has already published this target.
os.rename(out, target)
stage.cleanup()
print("%d streams, %d broken ones in %s" % (cases, len(bad) + 200, target))
