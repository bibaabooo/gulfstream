"""Check or mutate the DB_SHADER_CONTROL word of a synthetic vertex-pipeline packet."""

import argparse
from pathlib import Path
import struct
import subprocess


DB_SHADER_CONTROL = 0x68


def read_packet(path, expected):
    packet = bytearray(path.read_bytes())
    header, kind = struct.unpack_from("<II", packet)
    if header & 0xFFFFFFE0 != 0x4005D800 or kind != 4:
        raise SystemExit(f"{path}: expected a vertex-pipeline packet")
    word, = struct.unpack_from("<I", packet, DB_SHADER_CONTROL)
    if word != expected:
        raise SystemExit(f"{path}: DB_SHADER_CONTROL {word:#06x}, expected {expected:#06x}")
    return packet


def refuse(exe, source, out, name, word, reason):
    print(f"--- {name} (must be refused)", flush=True)
    packet = read_packet(source.with_suffix(".ofl.packet"), 0x1450)
    struct.pack_into("<I", packet, DB_SHADER_CONTROL, word)
    prefix = out / name
    for blob in source.parent.glob(source.name + ".*"):
        suffix = blob.name[len(source.name):]
        if suffix.endswith((".gpu", ".meta")):
            prefix.with_suffix(suffix).write_bytes(blob.read_bytes())
    prefix.with_suffix(".packet").write_bytes(packet)
    result = subprocess.run([str(exe), "offline-gfx", str(prefix), "-o", str(prefix)],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    prefix.with_suffix(".log").write_text(result.stdout, encoding="utf-8")
    for line in result.stdout.splitlines():
        if line.startswith("xshader: ps: ") and reason in line and result.returncode == 3:
            print(line)
            return
    raise SystemExit(f"{name}: expected PS refusal {reason!r}, got exit {result.returncode}\n{result.stdout}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    check = commands.add_parser("check")
    check.add_argument("packet", type=Path)
    check.add_argument("word", type=lambda s: int(s, 16))
    negative = commands.add_parser("negative")
    negative.add_argument("exe", type=Path)
    negative.add_argument("bench", type=Path)
    negative.add_argument("out", type=Path)
    args = parser.parse_args()
    if args.command == "check":
        read_packet(args.packet, args.word)
        return

    source = args.bench / "depth_early_write.ofl"
    for name, word in (("early", 0x1050), ("late", 0x0050)):
        refuse(args.exe, source, args.out, f"depth_no_exec_on_noop_{name}", word,
               "pixel program with memory stores without EXEC_ON_NOOP")
    for bit in range(32):
        if (1 << bit) & 0x7777:
            continue
        refuse(args.exe, source, args.out, f"depth_unknown_control_bit_{bit}", 0x1450 | (1 << bit),
               "DB_SHADER_CONTROL bit not modelled")


if __name__ == "__main__":
    main()
