#!/usr/bin/env python3
"""Compare translator 81 and 88 declarations against archived descriptor observations."""

import argparse
from collections import Counter, defaultdict
import csv
from pathlib import Path
import re


def formats(enum_header, classifier):
    values = {name: int(value) for name, value in re.findall(
        r"(DXGI_FORMAT_\w+)\s*=\s*(\d+)", enum_header.read_text(encoding="utf-8-sig")
    )}
    text = classifier.read_text(encoding="utf-8")
    floats, rest = text.split("return 1;", 1)
    uints = rest.split("return 0;", 1)[0]
    result = {}
    for label, cases in (("float", floats), ("uint", uints)):
        for name in re.findall(r"case host::(DXGI_FORMAT_\w+):", cases):
            result[values[name]] = label
    return result, {value for name, value in values.items() if name.endswith("_SINT")}


def declarations(path):
    rows = defaultdict(set)
    with path.open(newline="", encoding="utf-8") as source:
        for row in csv.DictReader(source, delimiter="\t"):
            key = (row["key"][:16], row["stage"].lower(), int(row["root"]), int(row["slot"]), int(row["class"]))
            rows[key].add((row["declaration"], int(row["kind"]), int(row["root_type"]),
                           int(row["written"]), int(row["checked"]), row["model"]))
    return rows


def observations(paths):
    dred = re.compile(r"DRED channel mismatch ([0-9a-f]{16}) frame \d+ root (\d+) slot (\d+) "
                      r"class (\d+) kind \d+ float \d+ view format (\d+)")
    hot = re.compile(r"hot4 capture ([0-9a-f]{4}) frame \d+ (\d+):(\d+) kind ([12]) format (\d+)")
    for path in paths:
        with path.open(encoding="utf-8", errors="replace") as source:
            for line in source:
                if match := dred.search(line):
                    key, root, slot, cls, fmt = match.groups()
                    yield key, int(root), int(slot), int(cls), int(fmt)
                elif match := hot.search(line):
                    key, root, slot, kind, fmt = match.groups()
                    yield key, int(root), int(slot), int(kind) - 1, int(fmt)


def verdict(binding, cls, actual, previous, version):
    decl, kind, root_type, written, checked, _ = binding
    if version == 81:
        if decl == "twin":
            decl = "float" if previous == "float" else "uint"
        if checked and decl == "float" and previous != "float":
            return decl, "refused"
        if actual == decl:
            return decl, "served"
        if decl == "uint" and previous == "float" and ((cls == 0 and kind == 2) or (cls == 1 and kind == 4 and written)):
            return decl, "refused"
        return decl, "unguarded"
    if root_type != 3 or actual in ("signed", "unknown"):
        return decl, "refused"
    return decl, "served" if decl in ("twin", actual) else "refused"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", type=Path, required=True)
    parser.add_argument("--after", type=Path, required=True)
    parser.add_argument("--dxgi-header", type=Path, required=True)
    parser.add_argument("--before-formats", type=Path, required=True)
    parser.add_argument("--after-formats", type=Path, default=Path("src/d3d12_xs/xs_format_support.h"))
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("logs", nargs="+", type=Path)
    args = parser.parse_args()
    old, _ = formats(args.dxgi_header, args.before_formats)
    new, signed = formats(args.dxgi_header, args.after_formats)
    before, after = declarations(args.before), declarations(args.after)
    # Each archived item is a unique observed program, table slot and view
    # format. Historical logs are sampled and must not be weighted as dispatches.
    known = defaultdict(list)
    for key in before.keys() | after.keys():
        if key[1] == "cs":
            known[key[0][:4]].append(key)
    totals = Counter()
    seen = set()
    with args.out.open("w", encoding="utf-8", newline="") as output:
        writer = csv.writer(output, delimiter="\t", lineterminator="\n")
        writer.writerow(("key", "root", "slot", "class", "format", "format_class",
                         "v81_declaration", "v81_outcome", "v88_declaration", "v88_outcome", "v88_model"))
        for program, root, slot, cls, fmt in sorted(set(observations(args.logs))):
            keys = [key for key in known[program[:4]]
                    if key[0].startswith(program) and key[2:] == (root, slot, cls)]
            if len(keys) != 1:
                totals["unmatched archive", len(keys) != 0] += 1
                continue
            key = keys[0]
            if (key, fmt) in seen:
                continue
            seen.add((key, fmt))
            prior, current = before.get(key, set()), after.get(key, set())
            if len(prior) > 1 or len(current) > 1:
                totals["multiple declarations", True] += 1
                continue
            actual = "signed" if fmt in signed else new.get(fmt, "unknown")
            prior = next(iter(prior), None)
            current = next(iter(current), None)
            a = verdict(prior, cls, actual, old.get(fmt), 81) if prior else ("-", "unavailable")
            b = verdict(current, cls, actual, old.get(fmt), 88) if current else ("-", "unavailable")
            use = "UAV" if cls else "SRV"
            for version, (decl, outcome) in ((81, a), (88, b)):
                totals[f"v{version} {use} {decl} on {actual}", outcome] += 1
            writer.writerow((key[0], root, slot, use, fmt, actual, *a, *b, current[-1] if current else "-"))
    for (label, outcome), count in sorted(totals.items()):
        print(f"{label}\t{outcome}\t{count}")
    for version, rows in ((81, before), (88, after)):
        print(f"v{version} typed declaration inventory")
        inventory = Counter((key[1], "UAV" if key[4] else "SRV", b[0], "table" if b[2] == 3 else "outside table")
                            for key, bindings in rows.items() for b in bindings)
        for fields, count in sorted(inventory.items()):
            print("\t".join((*fields, str(count))))


if __name__ == "__main__":
    main()
