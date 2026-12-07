"""Draw each recorded selector in the production pixel translator and check its trace.

python -I packed.py <run> <dump> <bench fixture directory> <scratch>
"""
import importlib.util
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

source = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("replay", source / "replay.py")
replay = importlib.util.module_from_spec(spec)
sys.dont_write_bytecode = True
spec.loader.exec_module(replay)
run, dump, bench, work = (Path(arg).resolve() for arg in sys.argv[1:5])
work.mkdir(parents=True, exist_ok=True)
dxc = Path("C:/gulfstream-work/sdk/dxc/bin/x64/dxc.exe")


def call(label, args, expected=0, **settings):
    result = subprocess.run(args, capture_output=True, text=True,
                            env=dict(os.environ, XS_WHERE="1") | settings)
    log = result.stdout + result.stderr
    (work / (label + ".log")).write_text(log)
    if result.returncode != expected:
        raise RuntimeError(f"{label}: exit {result.returncode}, expected {expected}\n{log}")
    return log


cases = [(mode, native, False) for mode, native in replay.recordings(dump)]
cases += [(mode, native, True) for mode, native, _ in cases if mode == "ranged64"]
for mode, native, mesh in cases:
    name = "mesh-" + mode if mesh else mode
    fixture = "wavequad_t" if mode == "ranged64" else "w32_wavequad_t"
    producer = ("vs.gpu", "vs.meta", "fs.gpu")
    if mesh:
        fixture = "mesh_basic"
        producer = ("gs.gpu", "gs.meta")
    stem = work / name
    suffixes = (*producer, "ps.meta", "meta", "packet")
    for suffix in suffixes:
        shutil.copyfile(bench / (fixture + ".ofl." + suffix), stem.with_suffix("." + suffix))
    packet = bytearray(stem.with_suffix(".packet").read_bytes())
    struct.pack_into("<I", packet, 0xac if mesh else 0x58, 1 << 15)  # POS_FIXED_PT alone, in v0
    stem.with_suffix(".packet").write_bytes(packet)
    tail = replay.words(0x7e000280, 0xf800000f, 0x06060606, 0xf800001f,
                        0x06060606, 0xf800182f, 0, 0xbf810000, 0xbf9f0000)
    if mesh:
        tail = replay.words(0x7e0c0d06, 0xf800180f, 0x06060606, 0xbf810000, 0xbf9f0000)
    translate = [run / "xshader.exe", "offline-gfx", stem, "-o", stem, "--cache", work / "stage-cache"]
    for mutation in (["omit-row", "vacant-max"] if mode == "ranged" else
                     ["omit-half", "vacant-max"] if mode == "ranged64" else []):
        stem.with_suffix(".ps.gpu").write_bytes(replay.replay(native, mode, mutation, True) + tail)
        assert "whole-wave section" in call(name + "-" + mutation, translate, 3)
    stem.with_suffix(".ps.gpu").write_bytes(replay.replay(native, mode, "exact", True) + tail)
    cached = translate[:3] + translate[5:]
    call(name + "-seed", cached)
    log = call(name, translate)
    count = 1 if mode == "or" else 3
    assert f"{count} packed light sections" in log, log
    assert "whole-wave section" in call(name + "-disabled", cached, 3, XS_LIGHT_PACKING="0")
    assert f"{count} packed light sections" in call(name + "-warm", cached)
    if sys.argv[5:] == ["--translate-only"]:
        continue
    controls = ["packed"]
    if mode != "or":
        controls.append("solo")
    controls.append("drop-gate")
    for control in controls:
        solo = control == "solo"
        mismatch = control != "packed"
        label = name + "-" + control
        built = stem
        if control == "drop-gate":
            built = work / label
            for suffix in suffixes:
                shutil.copyfile(stem.with_suffix("." + suffix), built.with_suffix("." + suffix))
            built.with_suffix(".ps.gpu").write_bytes(replay.replay(native, mode, control, True) + tail)
            call(label + "-translate", [run / "xshader.exe", "offline-gfx", built, "-o", built])
        ref = work / (label + ".ref.dxil")
        flags = ["-DSOLO=1"] if solo else []
        if mesh:
            flags.append("-DMESH=1")
        if mode == "or":
            flags.append("-DOR_ONLY=1")
        call(label + "-dxc", [dxc, "-T", "ps_6_7", "-E", "main", *flags, source / "packed.hlsl", "-Fo", ref])
        args = [run / "xshader_gfxtest.exe", built.with_suffix(".vs.dxil"), built.with_suffix(".ps.dxil"),
                bench / (fixture + ".vs.host.dxil"), ref, "--targets", "u,u,f", "--srv", "2d",
                "--samplers", "lin", "--ulps", "0"]
        if mesh:
            args = args[:3] + [bench / "mesh_basic.ms.host.dxil", ref, "--mesh", "1", "--targets", "f", "--ulps", "0"]
        layout = "" if mesh else stem.with_suffix(".layout").read_text().strip()
        if layout:
            args.extend(["--layout0", layout])
        log = call(label, args, int(mismatch))
        differences = list(map(int, re.findall(r", (\d+) channel values differ", log)))
        assert len(differences) == (1 if mesh else 3) and (any(differences) == mismatch) and ", 0 written" not in log, log
        print(label, differences, flush=True)
