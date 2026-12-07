"""Replay recorded light-list gates in patched wave32 and wave64 compute cooks.

python -I replay.py <xshader run directory> <pipeline dump> <scratch directory>
Run under the project's GPU lock at Idle priority. All generated code stays in scratch.
"""
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import sys


def words(*values):
    return struct.pack("<" + "I" * len(values), *values)


def cook_parts(container):
    def u32(offset):
        return struct.unpack_from("<I", container, offset)[0]

    for i in range(u32(28)):
        offset = u32(32 + 4 * i)
        if container[offset:offset + 4] == b"ACCC":
            base = offset + 8
            if container[base:base + 4] != b"FSPX":
                raise ValueError("unexpected ACCC header")
            parts = {}
            for j in range(u32(base + 8)):
                kind, off, size = struct.unpack_from("<III", container, base + 16 + j * 16)
                parts[kind] = container[base + off:base + off + size]
            return parts[0], parts[6], parts[7]
    raise ValueError("missing SDK compute cook")


class Slice:
    """Keep native-relative branch labels across removed loads and the probe body."""

    def __init__(self, native):
        self.native = native
        self.code = bytearray()
        self.labels = {}
        self.branches = []

    def emit(self, *values):
        self.code.extend(words(*values))

    def mark(self, offset):
        self.labels[offset] = len(self.code)

    def copy(self, first, end, branches=()):
        for offset in range(first, end, 4):
            self.mark(offset)
            if offset in branches:
                delta, = struct.unpack_from("<h", self.native, offset)
                self.branches.append((len(self.code), offset + 4 + 4 * delta))
            self.code.extend(self.native[offset:offset + 4])

    def finish(self):
        for pos, target in self.branches:
            struct.pack_into("<h", self.code, pos, (self.labels[target] - pos - 4) // 4)
        return self.code


def bfe(dest, first, width):
    # Extract a field of the fixture input v6 into a vector register.
    return (0xd5480000 | dest, ((128 + width) << 18) | ((128 + first) << 9) | 262)


def observe(s, bit_register):
    # Append the accepted FF1 index + 1 as a hex digit. At most eight digits.
    # This detects both membership and processing order without rounding.
    s.emit(0x80000000 | (79 << 16) | (129 << 8) | bit_register)  # s79 = bit + 1
    s.emit(0xd7460069, (79 << 18) | (132 << 9) | 361)  # v105 = (v105 << 4) + s79


def replay(native, mode, mutation, raster=False):
    s = Slice(native)
    wide = mode == "ranged64"
    boundary = mutation in ("word-boundary", "strict-interval")
    if raster:
        # The packet puts POS_FIXED_PT in v0. Alternate endpoints by 2x2 quad,
        # vary bit 5 of the private word by pixel column, and retain real
        # raster coverage in s80 before opening WQM for the simulated helpers.
        movs = 0xbe800400 if wide else 0xbe800300
        wqm = 0xbefe0a7e if wide else 0xbefe097e
        s.emit(movs | (80 << 16) | 126, wqm, movs | (82 << 16) | 126)
        s.emit(0x7e0c0300, *bfe(101, 1, 1), *bfe(102, 17, 1))
        s.emit(0x3a000000 | (106 << 17) | (102 << 9) | 357)
        s.emit(0xd4850048, 0x0002d480)  # s72 = v106 != 0
        lo, hi = (34, 35) if wide else (4, 5)
        s.emit(0xd5010000 | lo, (72 << 18) | (133 << 9) | 130)
        s.emit(0x7e000300 | (hi << 17) | lo)
        s.emit(*bfe(106, 0, 1), 0xd4850048, 0x0002d480)
        s.emit(0xd5010068, (72 << 18) | (164 << 9) | 132)  # x odd: 0x24, even: 4
        s.emit(0x7e000281 | ((51 if wide else 19) << 17))
    else:
        s.emit(*bfe(104, 6, 8), *bfe(51 if wide else 19, 16, 1))
        s.emit(*bfe(34 if wide else 4, 0, 3), *bfe(35 if wide else 5, 3, 3))
        if boundary:
            s.emit(0x7e08029f, 0x7e0a02a1)     # v4 = 31, v5 = 33
            s.emit(0xd7460013, (275 << 18) | (129 << 9) | 275)  # presence = 3 * v19
        s.emit(*bfe(106, 15, 1), 0xd4850050, 0x0002d480)  # s80 = covered (v106 != 0)
        s.emit(*bfe(106, 14, 1), 0xd4850052, 0x0002d480)  # s82 = entered
    contributors = 82 if mutation == "helpers" else 80
    s.emit((0xbe8c0400 if wide else 0xbe920300) | contributors)
    s.emit(0x7ed20280, 0xbefe0452 if wide else 0xbefe0352)  # visits v105 = 0, EXEC = entered
    if wide:
        s.copy(0x26f0, 0x27d4, (0x27cc,))  # MIN/MAX, including both reads across 32-lane halves
        s.copy(0x27dc, 0x27e0)             # total length
        s.copy(0x27f4, 0x2808, (0x2804,))  # presence test
        s.emit(0x7e460368)                 # loaded mask word v35 = v104
        s.copy(0x2818, 0x28dc, (0x28b0, 0x28b4, 0x28d8))
        observe(s, 20)
        s.copy(0x4ea0, 0x4eac, (0x4ea8,))
        s.mark(0x4eac)
        s.mark(0x4eb4)
        if mutation == "omit-half":
            struct.pack_into("<I", s.code, s.labels[0x279c], 0xbf800000)
    elif mode == "ranged":
        s.copy(0xd98, 0xe60, (0xe5c,))   # extrema, saved EXEC, nonempty word range
        s.copy(0xe68, 0xe6c)             # 1 - first
        s.copy(0xea8, 0xeac)             # + last
        if boundary:
            s.copy(0xeb8, 0xec0, (0xeb8,))  # initial entry skips the word increment
        s.copy(0xec0, 0xed4, (0xed0,))   # presence test
        if boundary:
            s.emit(0xbf008042, 0x854e87ff, 0x80000000, 0x7e18024e)
            # s66 == 0 ? 0x80000000 : 7, the two fixture mask words
        else:
            s.emit(0x7e180368)           # loaded mask word v12 = v104
        s.copy(0xee4, 0xf74, (0xf70,))   # OR network and scalar BFM clipping
        s.copy(0xf74, 0xf9c, (0xf74, 0xf98))  # FF1, local bit test, EXEC gate
        observe(s, 32)
        s.copy(0x23a0, 0x23ac, (0x23a8,))  # original restore and back edge
        if boundary:
            s.copy(0x23ac, 0x23b4, (0x23b0,))  # native word-loop back edge
        else:
            s.mark(0x23ac)
        s.mark(0x23b4)
        if mutation == "omit-row":
            struct.pack_into("<I", s.code, s.labels[0xe2c], 0xbf800000)  # skip last MAX combine
    else:
        s.emit(0xd4850045, 0x00022680)   # s69 = presence (v19 != 0)
        s.emit(0xd5010006, (69 << 18) | (360 << 9) | 128)  # v6 = present ? v104 : 0
        s.copy(0x3268, 0x32c4, (0x32c0,))  # OR network
        s.emit(0xbe8d0380)               # word zero base
        s.copy(0x32c8, 0x32f0, (0x32cc, 0x32ec))
        observe(s, 25)
        s.copy(0x54bc, 0x54c8, (0x54c4,))
        s.mark(0x54c8)
    if mutation == "drop-gate":
        offset = {"ranged": 0xf94, "ranged64": 0x28d4, "or": 0x32e8}[mode]
        struct.pack_into("<I", s.code, s.labels[offset], 0xbf800000)
    if mutation == "vacant-max":
        # Remove the MAX identity select. Vacant lanes still hold the poison
        # endpoint initialized before EXEC narrowed. Helpers were masked earlier.
        offset, dest, src = (0x275c, 126, 35) if wide else (0xdf8, 62, 5)
        struct.pack_into("<II", s.code, s.labels[offset],
                         0x7e000300 | (dest << 17) | src, 0xbf800000)
    if raster:
        s.emit(0xbefe0450 if wide else 0xbefe0350)  # restore the original raster coverage
    else:
        s.emit(0xbefe04c1 if wide else 0xbefe03c1)  # export zero for nonpixels
    observed = 82 if mutation.startswith("helper-trace") else 80
    s.emit(0xd5010006, (observed << 18) | (361 << 9) | 128)
    return s.finish()


def recordings(dump):
    for mode, blob, digest in (
        ("ranged", "fa961672e1754007", "3a06065a24060b509a24ea987412875297dfb572a5a08f37b6fa2a09d6ce83a1"),
        ("ranged64", "29ad80e1b0ca54df", "482782e45def5637c40a5eb4cd22df5edcf76bda06888f70b6fca53380b61f4a"),
        ("or", "5fd10f37f73e0650", "8a837c9031208a96f5ca96f1777458a374e3025f71605aa3ea992e9777d00efb"),
    ):
        native = (dump / (blob + ".ps.gpu")).read_bytes()
        if hashlib.sha256(native).hexdigest() != digest:
            raise ValueError("unexpected pixel shader bytes for " + blob)
        yield mode, native


def main(run, dump, work):
    work.mkdir(parents=True, exist_ok=True)
    source = Path(__file__).with_name("replay.hlsl")
    sdk = Path("C:/gulfstream-work/gdkx-ref/sdk/devpctools/xdxc.exe")
    dxc = Path("C:/gulfstream-work/sdk/dxc/bin/x64/dxc.exe")
    for mode, native in recordings(dump):
        lanes = 64 if mode == "ranged64" else 32
        console_options = ["-D__XBOX_ENABLE_WAVE32=1"] if lanes == 32 else []
        container = work / f"shell{lanes}.cdxil"
        subprocess.run([sdk, "-T", "cs_6_0", "-E", "main", *console_options, f"-DLANES={lanes}",
                        source, "-Fo", container], check=True)
        packet, code, meta = cook_parts(container.read_bytes())
        # Only v0 (address) and s8:11 (output descriptor) are live past the marker.
        marker = words(0x3a0c0cff, 0x4c495445, 0xe0701000, 0x80020600, 0xbf810000)
        if code.count(marker) != 1:
            raise ValueError("SDK cook changed the probe register or store. Check the listing.")
        offset = code.index(marker)
        (work / "cs.packet").write_bytes(packet)
        ranged = mode != "or"
        combine = "omit-row" if lanes == 32 else "omit-half"
        mutations = (["exact", "solo", "superset", "helpers", "vacant-max", combine, "drop-gate"]
                     if ranged else ["exact", "solo", "drop-gate", "helper-trace", "helper-trace-solo"])
        if mode == "ranged":
            mutations.extend(["word-boundary", "strict-interval"])
        for mutation in mutations:
            name = mode + "-" + mutation
            patched = replay(native, mode, mutation)
            program = code[:offset] + patched + marker[8:]
            (work / "cs.gpu").write_bytes(program)
            updated_meta = bytearray(meta)
            struct.pack_into("<I", updated_meta, 8, len(program) // 4)
            (work / "cs.meta").write_bytes(updated_meta)
            args = [run / "xshader.exe", "offline", work / "cs.gpu", work / "cs.meta",
                    work / "cs.packet", "--model", "wave", "--dxil", work / (name + ".dxil")]
            subprocess.run(args, check=True)
            flags = [] if ranged else ["-DOR_ONLY=1"]
            if mutation in ("solo", "superset"):
                flags.append("-D" + mutation.upper() + "=1")
            if mutation in ("word-boundary", "strict-interval"):
                flags.append("-DWORD_BOUNDARY=1")
                if mutation == "strict-interval":
                    flags.append("-DSTRICT_INTERVAL=1")
            if mutation.startswith("helper-trace"):
                flags.append("-DOBSERVE_HELPERS=1")
                if mutation.endswith("-solo"):
                    flags.append("-DSOLO=1")
            ref = work / (name + ".ref.dxil")
            subprocess.run([dxc, "-T", "cs_6_0", "-E", "main", "-DXL_HOST", f"-DLANES={lanes}", *flags,
                            source, "-Fo", ref], check=True)
            subprocess.run([r"C:\Program Files\Git\bin\bash.exe", "-c",
                            "source C:/gulfstream-work/xl-scratch/shader8/gpuwait.sh && gpuwait"],
                           check=True)
            result = subprocess.run([run / "xshader_gputest.exe", work / (name + ".dxil"),
                                     ref, "--dispatch", str(4096 // lanes), "1", "1"], capture_output=True, text=True)
            log = result.stdout + result.stderr
            print(name, log, flush=True)
            (work / (name + ".log")).write_text(log)
            match = re.search(r"u0: 4096 elements, 4096 written by either shader, (\d+) differ", log)
            mismatch = mutation not in ("exact", "word-boundary") and (ranged or mutation not in ("solo", "helper-trace"))
            if (not match or (int(match[1]) != 0) != mismatch or result.returncode != int(mismatch)
                    or ("gputest: FAIL" if mismatch else "gputest: PASS") not in log):
                raise RuntimeError("unexpected GPU result for " + name)
            if ranged and mutation in ("solo", "superset"):
                # Lane zero of groups 0 and 1 has identical input. Only the
                # second group's distant quad votes. Require its exact bit trace.
                witness = (f"first at {lanes}: 0x36 vs 0x3;" if mutation == "solo"
                           else "first at 0: 0x3 vs 0x36;")
                if witness not in log:
                    raise RuntimeError(f"{name} did not reproduce {witness}")


if __name__ == "__main__":
    main(*(Path(arg).resolve() for arg in sys.argv[1:]))
