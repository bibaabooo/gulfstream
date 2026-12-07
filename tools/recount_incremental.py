#!/usr/bin/env python3
"""Run a CPU-only shader recount and compare it with a previous census."""

import argparse
import csv
import os
from collections import Counter
from pathlib import Path
import subprocess
import sys


def read_rows(path, key_columns, columns):
    result = {}
    # Some compiler diagnostics already end in CR before the Windows text writer adds CRLF.
    with path.open(encoding="utf-8", errors="surrogateescape", newline="\n") as source:
        for number, line in enumerate(source, 1):
            fields = tuple(line.rstrip("\r\n").split("\t", columns - 1))
            if len(fields) != columns or fields[:key_columns] in result:
                raise ValueError(f"{path}:{number}: invalid or duplicate census row")
            result[fields[:key_columns]] = fields[key_columns:]
    return result


def diffs(kind, previous, current):
    for key in sorted(previous.keys() | current.keys()):
        before = previous.get(key)
        after = current.get(key)
        if before == after:
            continue
        change = "added" if before is None else "lost" if after is None else "changed"
        yield (kind, key[0], key[1] if len(key) > 1 else "", change,
               " ".join(before or ()), " ".join(after or ()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dump", type=Path, required=True, help="directory containing pipelines.txt and stage blobs")
    parser.add_argument("--tree", type=Path, required=True, help="new tree with a built run/xshader.exe")
    parser.add_argument("--previous-cache", type=Path, required=True, help="previous versioned stage cache")
    parser.add_argument("--previous-list", type=Path, required=True, help="previous --list TSV")
    parser.add_argument("--previous-programs", type=Path, help="previous --programs TSV, defaults to <list stem>-programs.tsv")
    parser.add_argument("--previous-fingerprints", type=Path,
                        help="previous --fingerprints TSV, defaults to <list stem>-fingerprints.tsv")
    parser.add_argument("--dxil-cache", type=Path, help="shared content cache, overrides XL_DXIL_CACHE and sibling default")
    parser.add_argument("--out", type=Path, required=True, help="output directory for stage cache, TSVs and log")
    parser.add_argument("--jobs", type=int, choices=range(1, 9), default=8, metavar="1..8")
    parser.add_argument("--runtime-samplers", action="store_true", help="use the corresponding option from the baseline")
    parser.add_argument("--typed-views", action="store_true", help="export the new census's typed view declarations")
    parser.add_argument("--root-far", action="store_true",
                        help="export every root view of the translated stages with its translator 132 route or reason")
    parser.add_argument("--target-rtx5080-62114", action="store_true", help="compile for the paired-loop probe target")
    args = parser.parse_args()

    exe = args.tree.resolve() / "run" / "xshader.exe"
    if not exe.is_file() or not (args.dump / "pipelines.txt").is_file() or not args.previous_cache.is_dir():
        parser.error("the built xshader, dump index and previous stage cache must exist")
    base = args.previous_list
    previous_programs = args.previous_programs or base.with_name(f"{base.stem}-programs.tsv")
    previous_forms = args.previous_fingerprints or base.with_name(f"{base.stem}-fingerprints.tsv")
    env = os.environ.copy()
    cache = str(args.dxil_cache.resolve()) if args.dxil_cache else env.get("XL_DXIL_CACHE")
    env["XL_DXIL_CACHE"] = cache or str(args.previous_cache.resolve().parent / "dxil-content")

    # Read baselines before writing any outputs, including when repeating a recount in the same directory.
    previous = {"pipeline": read_rows(base, 1, 3)}
    for kind, path, explicitly_set, keys, columns in (
        ("program", previous_programs, args.previous_programs, 1, 2),
        ("stage form", previous_forms, args.previous_fingerprints, 2, 5),
    ):
        if path.is_file() or explicitly_set:
            previous[kind] = read_rows(path, keys, columns)
        else:
            print(f"No {kind} baseline at {path}. The diff omits this comparison.", file=sys.stderr)

    args.out.mkdir(parents=True, exist_ok=True)
    stage_cache = args.out / "stage"
    if stage_cache.resolve() == args.previous_cache.resolve():
        parser.error("the new stage cache must differ from the previous stage cache")
    stage_cache.mkdir(exist_ok=True)
    pipeline_path = args.out / "recount.tsv"
    program_path = args.out / "recount-programs.tsv"
    form_path = args.out / "recount-fingerprints.tsv"
    log_path = args.out / "recount.log"
    command = [str(exe), "pipelines", str(args.dump), "--jobs", str(args.jobs), "--cache", str(stage_cache),
               "--list", str(pipeline_path), "--programs", str(program_path), "--fingerprints", str(form_path)]
    if args.target_rtx5080_62114:
        command.append("--target-rtx5080-62114")
    if args.runtime_samplers:
        command.append("--runtime-samplers")
    if args.typed_views:
        command.extend(("--typed-views", str(args.out / "recount-typed-views.tsv")))
    if args.root_far:
        command.extend(("--root-far", str(args.out / "recount-root-far.tsv")))
    print(f"DXIL cache {env['XL_DXIL_CACHE']}, recount log {log_path}", flush=True)
    flags = subprocess.IDLE_PRIORITY_CLASS | subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
    with log_path.open("wb") as log:
        subprocess.run(command, env=env, stdout=log, stderr=subprocess.STDOUT, creationflags=flags, check=True)

    current = {
        "pipeline": read_rows(pipeline_path, 1, 3),
        "program": read_rows(program_path, 1, 2),
        "stage form": read_rows(form_path, 2, 5),
    }
    diff_path = args.out / "diff.tsv"
    counts = Counter()
    with diff_path.open("w", encoding="utf-8", errors="surrogateescape", newline="") as out:
        writer = csv.writer(out, delimiter="\t", lineterminator="\n")
        writer.writerow(("kind", "key", "stage blob", "change", "before", "after"))
        for kind, baseline in previous.items():
            for row in diffs(kind, baseline, current[kind]):
                writer.writerow(row)
                counts[kind, row[3]] += 1
    for kind in previous:
        print(f"{kind}: {counts[kind, 'added']} added, {counts[kind, 'lost']} lost, {counts[kind, 'changed']} changed")
    print(diff_path)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
