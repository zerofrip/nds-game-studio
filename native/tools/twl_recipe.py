#!/usr/bin/env python3
"""Adds the DSi part of a DSi-enhanced game to its recipe (native/DSI.md, D1).

  python twl_recipe.py <recipe.json.gz> <decompilation config, e.g. config/b2_us/arm9> <decrypted ROM>

The DSi module of a TwlSDK game (arm9i, "ltd_autoload_0" in the decompilation) is encrypted in the ROM. The user decrypts
it with their own tools; the recipe then holds, under "twl", the SHA-1 of that decrypted ROM, the module's place and its
functions (addresses and names, as for the rest: no code, no key). A build with the original ROM ignores that part.
"""
import gzip
import json
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import recipe

SYM = re.compile(r"^(\S+) kind:function\((.*)\) addr:0x([0-9a-f]+)")
REL = re.compile(r"^from:0x([0-9a-f]+) kind:load to:0x([0-9a-f]+)")
MAGIC = struct.pack("<II", 0xDEC01463, 0x6314C0DE)  # end of the DSi module's parameters in the TwlSDK start code


def twl_info(rom_path):
    """Offset in the ARM9 module of the DSi module's parameters (table start and end, source, compressed end)."""
    with open(rom_path, "rb") as f:
        head = f.read(0x200)
        offset, _entry, _ram, _size = struct.unpack_from("<4I", head, 0x20)
        f.seek(offset)
        at = f.read(0x4000).find(MAGIC)
    if at < 0x10:
        sys.exit("no DSi module parameters in this ROM's start code")
    return at - 0x10


def main():
    path, cfg, rom = sys.argv[1], Path(sys.argv[2]), sys.argv[3]
    with gzip.open(path, "rt", encoding="utf8") as f:
        r = json.load(f)
    module = cfg / "ltd_autoload_0"
    functions = []
    for line in (module / "symbols.txt").read_text().splitlines():
        m = SYM.match(line)
        if m:
            addr = int(m.group(3), 16)
            size = re.search(r"size=0x([0-9a-f]+)", m.group(2))
            name = None if m.group(1) == recipe.default_name(addr) else m.group(1)
            functions.append([addr, int(size.group(1), 16) if size else 0, 1 if "thumb" in m.group(2) else 0, name])
    functions.sort()
    twl = {f[0] for f in functions}
    known = twl | {f[0] for f in r["functions"]}

    def loads(file, targets):
        found = (REL.match(line) for line in file.read_text().splitlines())
        return sorted([int(m.group(1), 16), int(m.group(2), 16) & ~1] for m in found if m and int(m.group(2), 16) & ~1 in targets)

    r["twl"] = {
        "sha1": recipe.rom_sha1(rom), "info": twl_info(rom), "functions": functions,
        "loads": loads(module / "relocs.txt", known) + loads(cfg / "relocs.txt", twl),
        "ov_loads": {str(int(d.name[2:])): found for d in sorted((cfg / "overlays").iterdir()) if (d / "relocs.txt").exists()
                     for found in [loads(d / "relocs.txt", twl)] if found},
    }
    images = recipe.twl_images(rom, r["twl"]["info"])  # checks that the module can be read
    for base, raw in images.values():
        print("DSi module %08x-%08x" % (base, base + len(raw)))
    print("%d functions, %d + %d function pointers" % (len(functions), len(r["twl"]["loads"]), sum(map(len, r["twl"]["ov_loads"].values()))))
    with open(path, "wb") as raw, gzip.GzipFile(filename="", fileobj=raw, mode="wb", compresslevel=9, mtime=0) as z:
        z.write(json.dumps(r, separators=(",", ":")).encode("utf8"))


if __name__ == "__main__":
    main()
