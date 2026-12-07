"""Offline graphics soundness and stage-cache checks using fixtures from bench.cmd."""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

run, bench, work, dxc = map(Path, sys.argv[1:5])
work = work / "wave-cube"
work.mkdir(parents=True, exist_ok=True)
shader = run / "xshader.exe"
env = dict(os.environ, XS_WHERE="1")
open32, close32 = 0xBE8D3DC1, 0xBEFE030D
open64, close64 = 0xBE8C25C1, 0xBEFE040C
read31 = [0xD760000C, 0x00013F04]  # s12 = v4[31]
swap = 0x7E0ACA00 | 260  # v_swap_b32 v5, v4
nop, end = 0xBF800000, 0xBF810000


def mov(v, source):
    return 0x7E000200 | (v << 17) | source


def blob(prefix, suffix):
    return Path(str(prefix) + "." + suffix)


def command(args, label, rc=0):
    result = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    blob(work / label, "log").write_bytes(result.stdout)
    log = result.stdout.decode(errors="replace")
    if result.returncode != rc:
        raise AssertionError(f"{label}: expected exit {rc}, got {result.returncode}\\n{log}")
    return log


def from_fixture(name, source):
    prefix = work / name
    for suffix in ("meta", "packet", "vs.meta", "vs.gpu", "ps.meta", "ps.gpu", "fs.gpu"):
        shutil.copyfile(blob(bench / (source + ".ofl"), suffix), blob(prefix, suffix))
    return prefix


def program(name, words, wave64=False, ieee=False, denorm_mode=0, dx10=False):
    prefix = from_fixture(name, "wavequad_t" if wave64 else "w32_wavequad_t")
    packet = bytearray(blob(prefix, "packet").read_bytes())
    rsrc1, = struct.unpack_from("<I", packet, 0x4c)
    rsrc1 &= ~((1 << 23) | (1 << 21) | (3 << 16))
    struct.pack_into("<I", packet, 0x4c, rsrc1 | (int(ieee) << 23) | (denorm_mode << 16) | (int(dx10) << 21))
    blob(prefix, "packet").write_bytes(packet)
    # Each synthetic pixel stage exports v4 to both unsigned targets and zero to the float target.
    tail = [mov(0, 128), 0xF800000F, 0x04040404, 0xF800001F, 0x04040404,
            0xF800182F, 0, end, 0xBF9F0000]
    data = words + tail
    blob(prefix, "ps.gpu").write_bytes(struct.pack("<" + "I" * len(data), *data))
    return prefix


def rejected_at(prefix, offset, reason):
    name = prefix.name
    log = command([shader, "offline-gfx", prefix, "-o", prefix], name, 3)
    where = f"[at +{offset:#x}]" if offset else "[at +0]"
    if not any("xshader: ps:" in line and where in line and reason in line for line in log.splitlines()):
        raise AssertionError(f"{name}: expected {reason} {where}\\n{log}")
    print(f"{name}: refused at {offset:#x} ({reason})", flush=True)


def reject(name, words, offset, reason, **modes):
    rejected_at(program(name, words, **modes), offset, reason)


def draw(name, words, expected, **modes):
    prefix = program(name, words, **modes)
    command([shader, "offline-gfx", prefix, "-o", prefix], name)
    ref = work / (name + ".ref.hlsl")
    ref.write_text("struct O { uint4 a:SV_Target0; uint4 b:SV_Target1; float4 c:SV_Target2; };"
                   f"O main() {{ O o; o.a = {expected}u; o.b = o.a; o.c = 0; return o; }}")
    dxil = blob(prefix, "ref.dxil")
    command([dxc, "-nologo", "-T", "ps_6_6", "-E", "main", ref, "-Fo", dxil], name + "-dxc")
    args = [run / "xshader_gfxtest.exe", blob(prefix, "vs.dxil"), blob(prefix, "ps.dxil"),
            bench / "w32_wavequad_t.vs.host.dxil", dxil, "--targets", "u,u,f", "--srv", "2d",
            "--samplers", "lin", "--ulps", "0"]
    layout = blob(prefix, "layout").read_text().strip()
    if layout:
        args.extend(["--layout0", layout])
    log = command(args, name + "-gpu")
    targets = [line for line in log.splitlines() if line.startswith("gfxtest: target")]
    if len(targets) != 3 or any(", 0 channel values differ" not in line or ", 0 written" in line for line in targets):
        raise AssertionError(f"{name}: incomplete GPU comparison\\n{log}")
    print(f"{name}: all targets bit-exact ({expected:#x})", flush=True)
    return prefix


# Saved-register clobber, expansion as a move or through an alias, and partial-width restoration.
reject("saved_name", [open32, 0xBE97030D, 0xBE8D070D, mov(4, 137),
                       0xD5010004, (13 << 18) | (260 << 9) | 135, 0xBE8D0317, close32, *read31, mov(4, 12)], 0, "packing independence")
reject("exec_before", [0xBE97037E, 0xBEFE03C1, open32, close32], 4, "s_mov_b32 whole-wave")
reject("alias_export", [0xBE9703C1, 0xBE8D3D17, 0xF800000F, 0, close32], 4, "s_or_saveexec_b32 whole-wave")
reject("half_clobber", [0xBE8C047E, 0xBE8D03C1, close64], 8, "s_mov_b64 whole-wave", wave64=True)
reject("join_alias", [0xBE9703C1, 0xBF880001, 0xBE97037E, 0xBEFE0317], 12, "s_mov_b32 whole-wave")
reject("width", [open64, mov(4, 135), close64, 0xBE8C3DC1, mov(4, 137), close64,
                 0xD760000C, 0x00017F04, mov(4, 12)], 12, "mixed EXEC width", wave64=True)
reject("wqm_mixed_width", [0xbe96097e], 0, "s_wqm_b32 on a partial", wave64=True)
reject("mask_scc", [open32, 0xBE97070D, 0x85178789, mov(4, 23), close32, *read31, mov(4, 12)], 0, "packing independence")
reject("mask_scc_after", [0xBE8D037E, 0xBE97070D, 0x85178789, mov(4, 23)], 8, "SCC")
reject("wqm_scc", [0xbe8d037e, 0xbe97070d, 0xbe960917, 0x85178789, mov(4, 23)], 12, "SCC")
reject("spill", [open32, mov(4, 135), close32, 0xD7610004, (159 << 9) | 137,
                 mov(4, 128), *read31], 24, "lane")
reject("spill_minus_one", [0xbe8d037e, 0xd7610006, 13 | (146 << 9), 0xd7610006, 193 | (146 << 9),
                           0xd760000d, 262 | (146 << 9), close32], 28, "s_mov_b32 whole-wave")
reject("snan_unknown", [open32, mov(4, 255), 0x7f800001, 0x1e080904, close32, *read31], 0, "packing independence")
# Some quads can lose every active lane at CMPX. A remote quad can make the native wave
# enter the constant section even when this quad branches around it.
reject("conditional_section", [0x7c000000 | (0xd2 << 17) | 128, 0xbf880003, open32,
                                mov(4, 135), close32, *read31], 8, "packing independence")
reject("light_reduction", [open32, 0xD5010004, (13 << 18) | (260 << 9) | 135,
                           close32, *read31], 0, "packing independence")

# Feeding the face directly must preserve the distinction between -X and +Y at their shared edge.
# The same LZ opcode can receive an indexed heap descriptor or a sampler with face-local filtering.
# Translator 54: the point on -X's edge (-X loses the z, y, x tie order to +Y, so the host's cube unit cannot be given
# it on -X) stays refused; the same point given on +Y (which wins the tie) is translated: the host samples +Y there.
for name, u, v, face, refused in (("edge_nx", 1.5, 1., 1., True), ("edge_py", 1., 1.5, 2., False)):
    prefix = from_fixture(name, "cube")
    data = bytearray(blob(prefix, "ps.gpu").read_bytes())
    bits = struct.unpack("<III", struct.pack("<fff", u, v, face))
    assert struct.unpack_from("<I", data, 0x218)[0] == 0xf09c0f18
    struct.pack_into("<6I", data, 0x1fc, mov(19, 255), bits[0], mov(20, 255), bits[1], mov(21, 255), bits[2])
    blob(prefix, "ps.gpu").write_bytes(data)
    if refused:
        rejected_at(prefix, 0x218, "cube map")
    else:
        command([shader, "offline-gfx", prefix, "-o", prefix], name)
        print(f"{name}: translated", flush=True)

# Give the actual cube sample initialized immediate sampler words, including DISABLE_CUBE_WRAP.
prefix = from_fixture("wrap_off", "cube")
data = bytearray(blob(prefix, "ps.gpu").read_bytes())
op, args = struct.unpack_from("<II", data, 0x218)
assert op == 0xf09c0f18 and ((args >> 21) & 31) * 4 == 24
data[0x218:0x218] = struct.pack("<5I", 0xBE9803FF, 1 << 28, 0xBE990380, 0xBE9A0380, 0xBE9B0380)
blob(prefix, "ps.gpu").write_bytes(data)
rejected_at(prefix, 0x218 + 20, "cube map")

prefix = from_fixture("heap_slice", "heaptex")
data = bytearray(blob(prefix, "ps.gpu").read_bytes())
assert struct.unpack_from("<I", data, 0xd8)[0] == 0xf0800f28
struct.pack_into("<II", data, 0xcc, mov(6, 255), 0x41000000)
struct.pack_into("<I", data, 0xd8, 0xf09c0f18)
blob(prefix, "ps.gpu").write_bytes(data)
rejected_at(prefix, 0xd8, "cube map")

# Independent GPU reference is a constant, with integer targets preserving every result bit.
# Force a block boundary before the two static sections to exercise fixed-point retries.
prefix = draw("swap", [0xBF820000, open32, mov(4, 135), close32, open32, mov(4, 135),
                       mov(5, 137), swap, close32, *read31, mov(4, 12)], 9)
draw("swap_other_operand", [open32, mov(4, 135), mov(5, 137), swap, close32,
                            0xd760000c, 0x00013f05, mov(4, 12)], 7)
draw("spill_restore", [0xbe8c047e, 0xd7610006, 12 | (146 << 9), 0xd7610006, 13 | (147 << 9),
                       0xbe8c0480, 0xd760000c, 262 | (146 << 9), 0xd760000d, 262 | (147 << 9),
                       close64, mov(4, 137)], 9, wave64=True)
draw("high_lane", [open64, mov(4, 135), close64, 0xD760000C, 0x00017F04, mov(4, 12)], 7, wave64=True)
for opname, alu in (("min", 0x1e080904), ("max", 0x20080904)):
    for label, bits, result in (("snan", 0x7f800001, 0x7fc00001), ("denorm", 1, 0)):
        # Preserve both the real-lane ALU result and the scalar fixed-lane reading in separate draws.
        code = [open32, mov(4, 255), bits, alu, close32]
        draw(opname + "_" + label, code + read31 + [mov(4, 12)], result, ieee=True)
        draw(opname + "_" + label + "_real", code, result, ieee=True)
    reject(opname + "_negative_flush", [open32, mov(4, 255), 0x80000001, alu, close32, *read31],
           0, "packing independence", ieee=True)
draw("min_preserve_denorm", [open32, mov(4, 129), 0x1e080904, close32, *read31, mov(4, 12)],
     1, ieee=True, denorm_mode=3)
reject("snan_dx10", [open32, mov(4, 255), 0x7f800001, 0x1e080904, close32, *read31],
       0, "packing independence", ieee=True, dx10=True)

# (0.5, 1, -0.5) selects +Y. Each component is nonzero so a mistaken x2 is observable.
for index, (component, expected) in enumerate((("id", 0x40000000), ("sc", 0x3f000000),
                                               ("tc", 0xbf000000), ("ma", 0x40000000))):
    alu = [0xd5440004 + (index << 16), (1 << 27) | (241 << 18) | (242 << 9) | 240]
    draw("cube_ieee_" + component, alu, expected, ieee=True)
    draw("cube_denorm_out_" + component, alu, expected, denorm_mode=2)
    if component == "id":
        draw("cube_active_id", alu, 0x40800000)
    else:
        reject("cube_active_" + component, alu, 0, "mode-dependent cube output modifier")

# Change the cache header in place under the *current* filename to force the reader, not just
# filename versioning, to reject both stale variants. The rebuilt record must equal the original.
with tempfile.TemporaryDirectory(dir=work) as directory:
    cache = Path(directory)
    command([shader, "offline-gfx", prefix, "--cache", cache], "cache-write")
    files = list(cache.glob("*_PS_*.xsc6"))
    assert len(files) == 1, files
    entry = files[0]
    clean = entry.read_bytes()
    assert clean[:4] == b"XSC6" and struct.unpack_from("<I", clean, 85)[0] == 2
    legacy = b"XSC5" + struct.pack("<I", 61) + clean[40:]
    for name, stale in (("prior-format", legacy),
                        ("prior-packed-count", b"XSC4" + legacy[4:57] + legacy[61:]),
                        ("prior-layout-no-count", b"XSC3" + legacy[4:53] + legacy[61:]),
                        ("prior-layout-short-count", b"XSC3" + legacy[4:55] + legacy[61:])):
        entry.write_bytes(stale)
        command([shader, "offline-gfx", prefix, "--cache", cache], name)
        assert entry.read_bytes() == clean, name
    # A legal stage and a refused stage can carry identical cooker metadata. A cached
    # success must not bypass the native program check or the packet FP mode check.
    bad = command([shader, "offline-gfx", work / "saved_name", "--cache", cache], "warm-saved-name", 3)
    assert "packing independence" in bad, bad
    command([shader, "offline-gfx", work / "cube_ieee_sc", "--cache", cache], "warm-ieee")
    bad = command([shader, "offline-gfx", work / "cube_active_sc", "--cache", cache], "warm-active", 3)
    assert "mode-dependent cube output modifier" in bad, bad
print("two static sections in reflection; previous cache layouts rebuilt", flush=True)

# Keep the pixel code and packet fixed while the mesh stage stops exporting a component it reads.
with tempfile.TemporaryDirectory(dir=work) as directory:
    cache = Path(directory)
    mesh = bench / "mesh_wide_exports.ofl"
    command([shader, "offline-gfx", mesh, "--cache", cache], "mesh-cache-seed")
    assert len(list(cache.glob("*_PS_*.xsc6"))) == 1

    narrowed = work / "mesh-missing-x"
    for suffix in ("meta", "packet", "gs.meta", "ps.meta", "ps.gpu"):
        shutil.copyfile(blob(mesh, suffix), blob(narrowed, suffix))
    code = bytearray(blob(mesh, "gs.gpu").read_bytes())
    export_xyz = struct.pack("<I", 0xF8000207)  # exp param0 with x, y and z enabled
    offsets = [offset for offset in range(0, len(code) - 3, 4) if code[offset:offset + 4] == export_xyz]
    assert len(offsets) == 1, offsets
    code[offsets[0]] &= ~1
    blob(narrowed, "gs.gpu").write_bytes(code)
    bad = command([shader, "offline-gfx", narrowed, "--cache", cache], "mesh-cache-missing-x", 3)
    assert "pixel input reads a component absent from the mesh export" in bad, bad
    assert len(list(cache.glob("*_PS_*.xsc6"))) == 2
    command([shader, "offline-gfx", mesh, "--cache", cache], "mesh-cache-seed-still-valid")
print("mesh export component change invalidates the linked pixel cache entry", flush=True)
