"""What the title and the DLLs it ships need from modules this PC does not have.
census.py <game dir> [--json out.json]
A module counts as the host's if Windows can load it by name (system DLLs, API sets); as the title's
if a file of that name lies in the game folder; everything else is the console's and has to be ours."""
import ctypes
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pe  # noqa: E402


def host_has(module):
    kernel32 = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel32.LoadLibraryExW.restype = ctypes.c_void_p
    kernel32.LoadLibraryExW.argtypes = [ctypes.c_wchar_p, ctypes.c_void_p, ctypes.c_uint32]
    # LOAD_LIBRARY_SEARCH_SYSTEM32: only the system's own; no code of the module runs that would not anyway.
    return bool(kernel32.LoadLibraryExW(module, None, 0x800))


def main():
    game = sys.argv[1]
    out = sys.argv[3] if len(sys.argv) > 3 and sys.argv[2] == '--json' else None
    files = {f.lower(): os.path.join(game, f) for f in os.listdir(game) if f.lower().endswith(('.exe', '.dll'))}
    need = {}      # console module -> {function: [who imports it]}
    host = {}
    for name, path in sorted(files.items()):
        try:
            _, modules = pe.imports(path)
        except Exception as e:  # not an image we read
            print(f'{name}: {e}')
            continue
        for module, fns in modules.items():
            if module in files:
                continue
            if module not in host:
                host[module] = host_has(module)
            if host[module]:
                continue
            for fn in fns:
                need.setdefault(module, {}).setdefault(fn, []).append(name)
    print(f'{len(files)} images in the game folder; {sum(host.values())} imported modules are the host\'s, {len(need)} are the console\'s:')
    for module, fns in sorted(need.items(), key=lambda kv: -len(kv[1])):
        users = sorted({u for us in fns.values() for u in us})
        print(f'  {len(fns):4d}  {module:44s} used by {", ".join(users)}')
    if out:
        json.dump({m: sorted(f) for m, f in need.items()}, open(out, 'w'), indent=1)
        print('written', out)


main()
