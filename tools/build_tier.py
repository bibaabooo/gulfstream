"""build.cmd tiers (CONTRIBUTING.md "Fast loop"). Writes a .cmd file of `set` lines that build.cmd calls.

  python tools\\build_tier.py [--full] <out.cmd>     before the compile phase
  python tools\\build_tier.py --stamp                after a compile phase that succeeded

Compile groups (XL_C_<G>): in the quick tier a group is compiled when the CONTENT of its inputs (its source folders,
src\\common, build.cmd and the group's own scripts; folders recursively) differs from what the group was last compiled
from in this tree (build\\obj\\tier-stamps.json), when one of its outputs is missing, or when a group it links against is
compiled. Content, not file times: a checkout, a copy or a merge that changes nothing compiles nothing, and binaries
copied in from elsewhere cannot pass for current ones (no stamp says they were built here from these bytes).
The hashes are taken BEFORE the compile (build\\obj\\tier-pending.json) and recorded by --stamp after it, so an edit
during a build is compiled next time.

A group's inputs also include every file outside them that its sources include by a relative path (`#include
"../d3d12_xs/xs_immediate.h"` in src/shader; transitively, derived from the sources each run, audit F2), and a
change to such a file selects the group's tests as if the group's own folder had changed.

Test groups (XL_T_<G>): in the quick tier the test executables of the modules whose files differ from the base ref
XL_BUILD_BASE (default main; committed changes since the merge base plus uncommitted and untracked files), and of the
modules that link them; XL_BUILD_MODULES=<group,group,...> names the groups instead. XL_TESTS_GPU says whether a selected
group needs the GPU (else the test phase runs without a GPU slot). The full tier (default) sets every flag to 1.
"""
import hashlib
import json
import os
import re
import subprocess
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
SOURCE_EXT = {".cpp", ".h", ".hpp", ".inc", ".hlsl", ".hlsli", ".def", ".cmd", ".py", ".txt"}

# group: (input folders/files, groups it links against or includes, outputs that must exist)
COMPILE = {
    "LAUNCH": (["src/launch"], [], ["build/obj/xlaunch.exe", "build/obj/gpurun.exe", "run/xlaunch.exe", "run/gpurun.exe",
                                  "run/xlaunch_test.exe", "run/memguard_test.exe", "run/threadtop.exe"]),
    "RUNTIME": (["src/runtime"], [], ["run/xlrt.dll", "run/xgameruntime.dll", "run/xlrt_test.exe", "run/sound_test.exe",
                                      "run/rt_test.exe", "run/winwatch.exe"]),
    "XMEM": (["src/xmem"], [], ["run/xmem.dll", "run/xmem_test.exe"]),
    "XCRDAPI": (["src/xcrdapi"], ["RUNTIME", "XMEM"], ["run/xcrdapi.dll", "run/xcrdapi_test.exe", "run/dstor_lab.exe"]),
    "INPUT": (["src/input"], [], ["run/gameinput.dll", "run/input_test.exe"]),
    "AUDIO": (["src/acphal", "src/xapu", "src/chad"], ["RUNTIME"], ["run/acphal.dll", "run/acphal_test.exe", "run/xapu.dll",
                                                                   "run/xapu_test.exe", "run/chad.dll", "run/chad_test.exe"]),
    "STUBS": (["src/stubs"], [], ["run/xl_sdk_null.dll"]),
    "SHADER": (["src/shader"], [], ["build/obj/xshader.lib", "run/xshader.exe", "run/xshader_test.exe",
                                    "run/xshader_gputest.exe", "run/xshader_gfxtest.exe", "run/xshader_f16test.exe",
                                    "run/xshader_cook.exe", "run/dpp_f16_timing.exe"]),
    "D3D": (["src/d3d12_xs", "tools/xs_slots.py"], ["SHADER", "XMEM"],
            ["run/d3d12_xs.dll", "run/xstest.exe", "run/xstest_mw.dll", "run/xmem_vram_test.exe", "run/detile_test.exe",
             "run/pcache_test.exe", "run/xswarm.exe", "run/pcache_probe.exe", "run/f16store_test.exe", "run/unormstore_test.exe",
             "run/dword_probe_test.exe"]),
}
COMMON_INPUTS = ["src/common", "build.cmd"]

# test groups; which need a GPU slot
TESTS = ["SHADER", "RUNTIME", "INPUT", "AUDIO", "D3D", "XCRDAPI", "XMEM", "LAUNCH", "RT"]
GPU_TESTS = {"D3D", "XCRDAPI", "XMEM", "LAUNCH", "RT"}
# changed path prefix -> test groups (a module's own tests and the tests of what links or includes it)
AFFECTS = [
    ("src/common/", TESTS),
    ("build.cmd", TESTS),
    ("src/shader/", ["SHADER", "D3D"]),
    ("src/d3d12_xs/", ["D3D"]),
    ("tools/xs_slots.py", ["D3D"]),
    ("src/xmem/", ["XMEM", "D3D", "XCRDAPI"]),
    ("src/runtime/", ["RUNTIME", "AUDIO", "XCRDAPI"]),
    ("src/input/", ["INPUT"]),
    ("src/acphal/", ["AUDIO"]),
    ("src/xapu/", ["AUDIO"]),
    ("src/chad/", ["AUDIO"]),
    ("src/xcrdapi/", ["XCRDAPI"]),
    ("src/launch/", ["LAUNCH"]),
    ("src/rt/", ["RT"]),
    ("tools/build_tier.py", TESTS),
]
INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"([^"]+)"', re.M)


def files_of(rel):
    path = os.path.join(ROOT, rel)
    if os.path.isfile(path):
        return [path]
    out = []
    for base, dirs, names in os.walk(path):
        dirs[:] = sorted(d for d in dirs if d not in ("__pycache__",))
        for n in sorted(names):
            if os.path.splitext(n)[1].lower() in SOURCE_EXT:
                out.append(os.path.join(base, n))
    return out


def content_hash(rels):
    h = hashlib.sha256()
    for rel in rels:
        for f in files_of(rel):
            h.update(os.path.relpath(f, ROOT).replace("\\", "/").encode())
            h.update(b"\0")
            with open(f, "rb") as fh:
                h.update(hashlib.sha256(fh.read()).digest())
    return h.hexdigest()


def rel_of(path):
    return os.path.relpath(path, ROOT).replace("\\", "/")


def inside(rel, prefixes):
    return any(rel == p or rel.startswith(p.rstrip("/") + "/") for p in prefixes)


def external_includes(g):
    """Files outside the group's inputs (and src/common, build.cmd) that its sources include by a path relative to the
    including file, transitively. Sorted repo-relative paths."""
    own = COMPILE[g][0] + COMMON_INPUTS
    todo = [f for rel in COMPILE[g][0] for f in files_of(rel)]
    seen, found = set(todo), set()
    while todo:
        f = todo.pop()
        try:
            with open(f, "r", encoding="utf-8", errors="replace") as fh:
                text = fh.read()
        except OSError:
            continue
        for name in INCLUDE.findall(text):
            target = os.path.normpath(os.path.join(os.path.dirname(f), name))
            if target in seen or not os.path.isfile(target):
                continue
            seen.add(target)
            rel = rel_of(target)
            if rel.startswith(".."):
                continue  # outside the tree (an SDK): not stamped (CONTRIBUTING.md "Fast loop")
            if not inside(rel, own):
                found.add(rel)
            todo.append(target)
    return sorted(found)


def compile_hashes(externals):
    out = {}
    for g, (inputs, _, _) in COMPILE.items():
        extra = ["src/d3d12_xs/build_d3d12_xs.cmd"] if g == "D3D" else []
        out[g] = content_hash(inputs + COMMON_INPUTS + extra + externals[g])
    return out


def affects():
    """AFFECTS plus one row per external include: it selects the tests its including group's folders select."""
    rows = list(AFFECTS)
    for g, (inputs, _, _) in COMPILE.items():
        groups = set()
        for prefix, affected in AFFECTS:
            if any(inside(i, [prefix]) or i.rstrip("/") + "/" == prefix for i in inputs):
                groups.update(affected)
        if g in TESTS:
            groups.add(g)
        for rel in external_includes(g):
            rows.append((rel, sorted(groups)))
    return rows


def git(*args):
    r = subprocess.run(["git", "-C", ROOT, *args], capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError("git %s: %s" % (" ".join(args), r.stderr.strip()))
    return [l.strip().replace("\\", "/") for l in r.stdout.splitlines() if l.strip()]


def changed_test_groups(base):
    merge_base = git("merge-base", base, "HEAD")[0]
    paths = set(git("diff", "--name-only", merge_base, "HEAD"))
    paths |= set(git("diff", "--name-only", "HEAD"))
    paths |= set(git("ls-files", "--others", "--exclude-standard"))
    groups = set()
    rows = affects()
    for p in paths:
        for prefix, affected in rows:
            if p == prefix or p.startswith(prefix):
                groups.update(affected)
    return groups, sorted(paths)


def stamps_path():
    return os.path.join(ROOT, "build", "obj", "tier-stamps.json")


def pending_path():
    return os.path.join(ROOT, "build", "obj", "tier-pending.json")


def main():
    args = sys.argv[1:]
    if args == ["--stamp"]:
        try:
            with open(pending_path()) as f:
                pending = json.load(f)
        except OSError:
            return 0
        try:
            with open(stamps_path()) as f:
                stamps = json.load(f)
        except (OSError, ValueError):
            stamps = {}
        for g in pending["compiled"]:
            stamps[g] = pending["hashes"][g]
        with open(stamps_path() + ".tmp", "w") as f:
            json.dump(stamps, f, indent=1, sort_keys=True)
        os.replace(stamps_path() + ".tmp", stamps_path())
        os.remove(pending_path())
        return 0
    full = args and args[0] == "--full"
    if full:
        args = args[1:]
    if len(args) != 1:
        print(__doc__)
        return 64
    hashes = compile_hashes({g: external_includes(g) for g in COMPILE})
    try:
        with open(stamps_path()) as f:
            stamps = json.load(f)
    except (OSError, ValueError):
        stamps = {}
    if full:
        compile_groups = set(COMPILE)
        test_groups = set(TESTS)
        why = "full tier"
    else:
        compile_groups = set()
        for g, (_, _, outputs) in COMPILE.items():
            missing = [o for o in outputs if not os.path.exists(os.path.join(ROOT, o))]
            if stamps.get(g) != hashes[g] or missing:
                compile_groups.add(g)
        grew = True
        while grew:   # what links or includes a recompiled group is recompiled
            grew = False
            for g, (_, deps, _) in COMPILE.items():
                if g not in compile_groups and any(d in compile_groups for d in deps):
                    compile_groups.add(g)
                    grew = True
        named = os.environ.get("XL_BUILD_MODULES", "").strip()
        if named:
            test_groups = {n.strip().upper() for n in named.split(",") if n.strip()}
            unknown = test_groups - set(TESTS)
            if unknown:
                print("build_tier: unknown test groups %s (known: %s)" % (", ".join(sorted(unknown)), ", ".join(TESTS)))
                return 64
            why = "named in XL_BUILD_MODULES"
        else:
            base = os.environ.get("XL_BUILD_BASE", "main")
            test_groups, paths = changed_test_groups(base)
            why = "%d files differ from %s" % (len(paths), base)
    os.makedirs(os.path.dirname(pending_path()), exist_ok=True)
    with open(pending_path(), "w") as f:
        json.dump({"hashes": hashes, "compiled": sorted(compile_groups)}, f)
    gpu = any(g in GPU_TESTS for g in test_groups)
    with open(args[0], "w") as f:
        f.write("@rem written by tools\\build_tier.py\n")
        for g in COMPILE:
            f.write("set XL_C_%s=%d\n" % (g, 1 if g in compile_groups else 0))
        for g in TESTS:
            f.write("set XL_T_%s=%d\n" % (g, 1 if g in test_groups else 0))
        f.write("set XL_TESTS_GPU=%d\n" % (1 if gpu else 0))
        # build.cmd's last line: a quick build must never read like a merge build (audit, XL_BUILD_TIER)
        f.write("set XL_TIER=%s\n" % ("full" if full else "quick"))
        f.write("set XL_TIER_TESTS=%s\n" % (" ".join(g.lower() for g in TESTS if g in test_groups) or "nothing"))
    print("build tier %s: compile %s; test %s (%s)%s" % (
        "full" if full else "quick", ", ".join(g.lower() for g in COMPILE if g in compile_groups) or "nothing",
        ", ".join(g.lower() for g in TESTS if g in test_groups) or "nothing", why,
        "" if gpu or not test_groups else "; no GPU test: no GPU slot"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
