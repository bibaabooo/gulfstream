"""Exercise the admitted paired shape with own-code compute programs. Run under the suite's GPU slot."""
from pathlib import Path
import os
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
RUN = HERE.parents[2] / "run"
DXC = os.environ.get("HOST_DXC", r"C:\gulfstream-work\sdk\dxc\bin\x64\dxc.exe")
XDXC = os.environ.get("GDKX_DXC", r"C:\gulfstream-work\gdkx-ref\sdk\devpctools\xdxc.exe")


def execute(*cmd, expect=0):
    result = subprocess.run(list(map(str, cmd)), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    print(result.stdout, end="", flush=True)
    if result.returncode != expect:
        raise RuntimeError(f"{cmd[0]} returned {result.returncode}, expected {expect}")
    return result.stdout


def source_check(path):
    execute(sys.executable, "-I", HERE / "hybridcheck.py", path)


def dxil_check(path):
    execute(sys.executable, "-I", HERE / "dxbreakcheck.py", "--dxc", DXC, path)


def compile_host(source, dest, profile="cs_6_6"):
    execute(DXC, "-nologo", "-T", profile, "-E", "main", "-Gis", "-HV", "2021", "-DXL_HOST", source, "-Fo", dest)


def compare(shader, reference, packed=False, mismatch=False):
    report = execute(RUN / "xshader_gputest.exe", shader, reference, "--dispatch", 1, 1, 1,
                     "--require-single-wave-target", *(("--typed-uav", 0, 12) if packed else ()), expect=int(mismatch))
    if mismatch and not re.search(r"gputest: u1: .* [1-9][0-9]* differ", report):
        raise RuntimeError("the width-30 consumer did not observe stale data")


def delayed_visibility(source):
    # A permitted UAV visibility schedule: each writer holds its store until the next
    # all-memory barrier, or until dispatch completion. Preserve both halves' addresses
    # and values at the actual translated store. The original consumer is unmodified.
    # Translator 104 declares the typed buffer both ways (channel-class twins, a float4 view
    # and its uint4 twin `<name>_i`); the bench binds an R16G16B16A16_UINT view, so the
    # held store goes to the uint4 twin with the raw words, as the selected arm does.
    decl = re.search(r"^RWBuffer<uint4> (\w+)\s*:", source, re.M)
    if not decl:
        raise ValueError("expected the packed uint4 UAV")
    uav = decl[1]
    flush = " ".join(f"if (pending{h}) {{ {uav}[address{h}] = value{h}; pending{h} = false; }}" for h in (0, 1))
    source, count = re.subn(r"(void main\([^\n]+\)\s*\{)", r"\1\n    bool pending0 = false, pending1 = false; "
                            "uint address0 = 0, address1 = 0; uint4 value0 = 0, value1 = 0;", source)
    assert count == 1
    for h in (0, 1):
        if uav.endswith("_i"):
            base = uav[:-2]
            source, count = re.subn(
                rf"if \(xl_e\) \{{ \{{ uint4 xl_tw = (uint4\([^;]+\)); \[branch\] if \(\(xl_channel_class & \d+u\) != 0u\) "
                rf"{base}\[(\w+_{h})\] = asfloat\(xl_tw\); else {uav}\[\w+_{h}\] = xl_tw; \}} \}}",
                rf"if (xl_e) {{ address{h} = \2; value{h} = \1; pending{h} = true; }}", source)
        else:
            source, count = re.subn(rf"if \(xl_e\) \{{ {uav}\[(\w+_{h})\] = (uint4\([^;]+\)); \}}",
                                    rf"if (xl_e) {{ address{h} = \1; value{h} = \2; pending{h} = true; }}", source)
        assert count == 1
    macro = "#define XL_SYNC AllMemoryBarrierWithGroupSync();"
    assert source.count(macro) == 1
    source = source.replace(macro, "#define XL_SYNC { " + flush + " AllMemoryBarrierWithGroupSync(); }")
    body, close = source.rsplit("}", 1)
    assert not close.strip()
    return body + "    AllMemoryBarrierWithGroupSync(); " + flush + "\n}\n"


def quad_compare(work, binary, mismatch=False):
    log = execute(RUN / "xshader_gputest.exe", binary, work / "implicit_quad.host.dxil",
                  "--dispatch", 32, 1, 1, "--sample-t1", "--sampler-source", work / "implicit_quad.paired.hlsl",
                  expect=int(mismatch))
    if not re.search(r"u0: 4096 elements, 4096 written by either shader, " +
                     (r"[1-9]\d*" if mismatch else "0") + " differ", log):
        raise ValueError("implicit-derivative comparison did not cover both halves of every group")


def positive(work):
    fixture = HERE / "hybrid/implicit_quad.hlsl"
    compiled = work / "implicit_quad.cdxil"
    path = work / "implicit_quad.paired.hlsl"
    execute(XDXC, "-T", "cs_6_6", "-E", "main", fixture, "-Fo", compiled)
    compile_host(fixture, work / "implicit_quad.host.dxil")
    execute(RUN / "xshader.exe", "offline", "--accc", compiled, "--model", "paired",
            "-o", path, "--dxil", path.with_suffix(".dxil"))
    quad_compare(work, path.with_suffix(".dxil"))

    half_tile = HERE / "hybrid/half_tile.hlsl"
    options = ("-T", "cs_6_2", "-E", "main", "-enable-16bit-types")
    execute(XDXC, *options, half_tile, "-Fo", work / "half_tile.cdxil")
    execute(DXC, *options, "-DXL_HOST", half_tile, "-Fo", work / "half_tile.host.dxil")
    for mode, cmd in (("native", ["translate"]), ("offline", ["offline", "--accc"])):
        path = work / f"half_tile_{mode}.hlsl"
        log = execute(RUN / "xshader.exe", *cmd, work / "half_tile.cdxil", "--target-rtx5080-62114",
                      "--test-single-wave-loops", "-o", path, "--dxil", path.with_suffix(".dxil"))
        assert "model paired, native wave64" in log and "ds_write_b16" in log
        source_check(path)
        dxil_check(path.with_suffix(".dxil"))
        compare(path.with_suffix(".dxil"), work / "half_tile.host.dxil")

    for mode in ("native", "offline"):
        path = work / ("hot3_lds_" + mode + ".hlsl")
        cmd = ["translate"] if mode == "native" else ["offline", "--accc"]
        log = execute(RUN / "xshader.exe", *cmd, work / "hy_order64.cdxil", "--target-rtx5080-62114",
                      "--test-single-wave-loops", "-o", path, "--dxil", path.with_suffix(".dxil"))
        assert "model paired, native wave64" in log and re.search(r"0 g-loops, [1-9]\d* loops containing barriers", log)
        source_check(path)
        dxil_check(path.with_suffix(".dxil"))
        compare(path.with_suffix(".dxil"), work / "hy_order64.host.dxil")

    fixture = HERE / "hybrid/packed_width30.hlsl"
    original = work / "packed_width30.cdxil"
    ref = work / "packed_width30.host.dxil"
    path = work / "packed_width30.hlsl"
    execute(XDXC, "-T", "cs_6_0", "-E", "main", fixture, "-Fo", original)
    compile_host(fixture, ref, "cs_6_0")
    execute(RUN / "xshader.exe", "translate", original, "--target-rtx5080-62114", "--test-single-wave-loops",
            "--model", "paired", "-o", path, "--dxil", path.with_suffix(".dxil"))
    source_check(path)
    dxil_check(path.with_suffix(".dxil"))
    compare(path.with_suffix(".dxil"), ref, packed=True)
    delayed = work / "packed_width30_delayed.fx"   # (not .hlsl: hybridcheck reads every *.hlsl; gputest reads .fx too)
    delayed.write_text(delayed_visibility(path.read_text()))
    compile_host(delayed, delayed.with_suffix(".dxil"))
    compare(delayed.with_suffix(".dxil"), ref, packed=True)


def negative(work, out):
    # Remove the vertical gradient only at the unclamped LOD query, preserving
    # every store address. Both halves must disagree with the 8x8 reference.
    src = (work / "implicit_quad.paired.hlsl").read_text()
    src, count = re.subn(r"(CalculateLevelOfDetailUnclamped\(\w+, float2\(asfloat\(\w+\), )asfloat\(\w+\)", r"\g<1>0.0", src)
    assert count == 2
    path = out / "implicit_quad_no_y.hlsl"
    path.write_text(src)
    compile_host(path, path.with_suffix(".dxil"))
    print("--- implicit_quad_no_y", flush=True)
    quad_compare(work, path.with_suffix(".dxil"), mismatch=True)

    source = (work / "half_tile_native.hlsl").read_text()
    shift = "uint shift = (address & 3u) * 8u;"
    assert source.count(shift) == 1
    path = out / "half_tile_swapped.hlsl"
    path.write_text(source.replace(shift, "uint shift = ((address ^ 2u) & 3u) * 8u;"))
    compile_host(path, path.with_suffix(".dxil"))
    print("--- half_tile_swapped", flush=True)
    report = execute(RUN / "xshader_gputest.exe", path.with_suffix(".dxil"), work / "half_tile.host.dxil",
                     "--dispatch", 1, 1, 1, "--require-single-wave-target", expect=1)
    assert re.search(r"gputest: u0: .* [1-9][0-9]* differ", report)

    # Never compile or submit either non-uniform loop mutant.
    source = (work / "hot3_lds_native.hlsl").read_text()
    for name, old, new, reason in (
            ("second-wave", "[numthreads(32, 1, 1)]", "[numthreads(64, 1, 1)]", "G1: XL_SYNC under"),
            ("divergent-exit", "} while (next >= 0x80000000u &&", "} while (xl_l0 != 0u &&", "scalar PC tag")):
        assert old in source
        path = out / (name + ".hlsl")
        path.write_text(source.replace(old, new, 1))
        message = execute(sys.executable, "-I", HERE / "hybridcheck.py", path, expect=1)
        assert reason in message
    src = (work / "packed_width30_delayed.fx").read_text()
    src, count = re.subn(r"(?m)^\s*XL_SYNC\s*$", "", src)
    assert count == 1
    path = out / "packed_width30_no_site.hlsl"
    path.write_text(src)
    compile_host(path, path.with_suffix(".dxil"))
    print("--- packed_width30_no_site", flush=True)
    compare(path.with_suffix(".dxil"), work / "packed_width30.host.dxil", packed=True, mismatch=True)


if __name__ == "__main__":
    if sys.argv[1] == "positive":
        positive(Path(sys.argv[2]))
    elif sys.argv[1] == "negative":
        negative(Path(sys.argv[2]), Path(sys.argv[3]))
    else:
        sys.exit("expected positive or negative")
