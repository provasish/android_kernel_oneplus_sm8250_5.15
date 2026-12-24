#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check a packed RMX3371 zip before it goes near a phone.

Every module has to find its symbols, with the right version, in the kernel or
in a module loaded before it. A miss here means a phone that does not boot.
"""
import argparse
import struct
import sys
import zipfile

EARLY = "ramdisk/lib/modules/5.15/"
LATE = "ramdisk/eld/"
SHN_ABS = 0xFFF1


def cstr(data, start):
    return data[start:data.index(b"\0", start)].decode()


def read_module(data):
    """Return (imported versions, exported versions, undefined symbols)."""
    shoff = struct.unpack_from("<Q", data, 40)[0]
    count, strndx = struct.unpack_from("<HH", data, 60)
    heads = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + 64 * i) for i in range(count)]
    names = [cstr(data, heads[strndx][4] + h[0]) for h in heads]

    def body(i):
        return data[heads[i][4]:heads[i][4] + heads[i][5]]

    versions = {}
    if "__versions" in names:
        raw = body(names.index("__versions"))
        for i in range(0, len(raw), 64):
            versions[cstr(raw, i + 8)] = struct.unpack_from("<Q", raw, i)[0] & 0xFFFFFFFF
    symtab = names.index(".symtab")
    table, strings = body(symtab), body(heads[symtab][6])
    exports, undefined = {}, set()
    for i in range(0, len(table), 24):
        name_off, info, _, shndx, value, _ = struct.unpack_from("<IBBHQQ", table, i)
        name = cstr(strings, name_off)
        if name.startswith("__crc_") and shndx:
            if shndx == SHN_ABS:
                exports[name[6:]] = value & 0xFFFFFFFF
            else:
                exports[name[6:]] = struct.unpack_from("<I", data, heads[shndx][4] + value)[0]
        elif name.startswith("__ksymtab_"):
            exports.setdefault(name[10:], None)
        elif shndx == 0 and name and info >> 4 != 2:  # weak ones may stay open
            undefined.add(name)
    return versions, exports, undefined


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("zip")
    parser.add_argument("--symvers", required=True, help="vmlinux.symvers of the packed Image")
    parser.add_argument("--variant", choices=("ksu", "noksu"))
    args = parser.parse_args()

    core = {}
    with open(args.symvers) as lines:
        for line in lines:
            fields = line.split()
            if fields[2] == "vmlinux":
                core[fields[1]] = int(fields[0], 16)

    problems = []
    archive = zipfile.ZipFile(args.zip)

    def listed(name):
        rows = (line.split() for line in archive.read(name).decode().splitlines())
        return [row[0] for row in rows if row and not row[0].startswith("#")]

    early, late = listed(EARLY + "modules.load"), listed(LATE + "modules.list")
    modules = {}
    for folder, names in ((EARLY, early), (LATE, late)):
        for name in names:
            modules[name] = read_module(archive.read(folder + name))
    deps = {}
    for line in archive.read(EARLY + "modules.dep").decode().splitlines():
        name, _, needs = line.partition(":")
        deps[name] = needs.split()

    provider = {}
    for name, (_, exports, _) in modules.items():
        for symbol in exports:
            if symbol in core or symbol in provider:
                problems.append("%s: %s is already exported by %s" % (name, symbol, provider.get(symbol, "the kernel")))
            provider.setdefault(symbol, name)

    loaded = set()

    def load(name, follow):
        if name in loaded:
            return
        if follow:
            for need in reversed(deps.get(name, [])):
                load(need, follow)
        versions, _, undefined = modules[name]
        if versions.get("module_layout") != core.get("module_layout"):
            problems.append("%s: built for a different kernel" % name)
        for symbol in sorted(undefined):
            source = provider.get(symbol)
            if source is None and symbol not in core:
                problems.append("%s: nothing exports %s" % (name, symbol))
                continue
            wanted = core[symbol] if source is None else modules[source][1][symbol]
            if symbol not in versions:
                problems.append("%s: no version for %s" % (name, symbol))
            elif versions[symbol] != wanted:
                problems.append("%s: wrong version of %s (%s)" % (name, symbol, source or "kernel"))
            if source not in (None, name) and source not in loaded:
                problems.append("%s: needs %s, which loads later" % (name, source))
        loaded.add(name)

    for name in early:
        load(name, True)
    for name in late:
        load(name, False)

    image = archive.read("Image")
    if b"El-Diablo" not in image:
        problems.append("Image: the release does not contain El-Diablo")
    has_ksu = b"me.weishu.kernelsu" in image
    if args.variant and has_ksu != (args.variant == "ksu"):
        problems.append("Image: KernelSU is %s" % ("present" if has_ksu else "missing"))
    if args.variant and (("eld/noksu" in archive.namelist()) != (args.variant == "noksu")):
        problems.append("zip: wrong KernelSU marker")
    dtb = archive.read("dtb")
    trees, offset = 0, 0
    while offset + 8 <= len(dtb) and dtb[offset:offset + 4] == b"\xd0\x0d\xfe\xed":
        offset += struct.unpack_from(">I", dtb, offset + 4)[0]
        trees += 1
    if trees != 2 or offset != len(dtb):
        problems.append("dtb: expected exactly two device trees, found %d" % trees)

    for problem in problems[:40]:
        print("FAIL " + problem)
    print("checked: %d early + %d late modules, %d device trees, KernelSU %s, %d problems"
          % (len(early), len(late), trees, "yes" if has_ksu else "no", len(problems)))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
