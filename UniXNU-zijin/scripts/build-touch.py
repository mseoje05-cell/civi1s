#!/usr/bin/env python3
"""Build the zijin touch screen, buttons and processor clocks; the HID devices are bound over the original 21H461 IOHIDDevice methods.

From the SM-T733 board's build-touch-input.py: relocations of the compiled subclass associate each inherited method with
its slot of the original dispatch table; the archive binds them at the configured prelink slide.
"""

import argparse
import json
from pathlib import Path
import re
import struct
import subprocess
import sys


def run(command, output, name, cwd=None):
    command = list(map(str, command))
    (output / (name + ".command.json")).write_text(json.dumps(command, indent=2) + "\n")
    log = output / (name + ".log")
    with log.open("w") as stream:
        result = subprocess.run(command, cwd=cwd, stdout=stream, stderr=subprocess.STDOUT)
    if result.returncode:
        raise SystemExit(log.read_text()[-8000:])


def symbols(np, data):
    image = np.macho(data)
    table = next(offset for command, offset, _ in image["commands"] if command == 2)
    start, count, strings, _ = struct.unpack_from("<4I", data, table + 8)
    result = []
    for index in range(count):
        name, kind, _, _, address = struct.unpack_from("<IBBHQ", data, start + index * 16)
        end = data.index(b"\0", strings + name)
        result.append((data[strings + name:end].decode(), address, kind))
    return image, result


def compile_source(record, tree, source, destination, output, late, includes=(), extra=()):
    """late: the registration code runs the static constructor itself, so export it and drop its mod_init_func entry
    (on assembly: older llvm-objcopy cannot globalize Mach-O symbols)."""
    text_file = destination.with_suffix(".s")
    command = []
    arguments = record["arguments"]
    index = 0
    while index < len(arguments):
        value = arguments[index]
        if value == record["file"]:
            command.append(source)
        elif value == "-o":
            command.extend(["-o", text_file])
            index += 1
        elif value == "-c":
            command.append("-S")
        elif value in ("-MF", "-MJ"):
            index += 1
        elif value == "-Xclang" and arguments[index + 1].startswith("-W"):
            index += 1
        elif value not in ("-MD", "-MP") and not value.startswith("-W"):
            command.append(value)
        index += 1

    command.extend([
        "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-c99-designator", "-Wno-missing-include-dirs",
        "-I", output, "-I", tree / ".cache/xnu-work/osfmk",
        "-I", tree / "kits/zijin/ZijinTouch", "-I", tree / "kits/zijin/ZijinPower",
    ])
    for directory in includes:
        command.extend(["-I", directory])
    command.extend(extra)
    if source.suffix == ".cpp":
        command.extend(["-Wno-reorder-init-list", "-Wno-deprecated-enum-enum-conversion", "-Wno-unnecessary-virtual-specifier"])
    run(command, output, source.stem, record["directory"])
    text = text_file.read_text()
    if late:
        constructor = "__GLOBAL__sub_I_" + source.name
        text, removed = re.subn(r"\t\.section\t__DATA,__mod_init_func.*?(?=\n\t\.section|\n\.zerofill|\n\.subsections|\Z)",
                                "", text, flags=re.S)
        if removed != 1 or constructor + ":" not in text:
            raise SystemExit("unexpected static constructor layout in " + source.name)
        text_file.write_text(".globl " + constructor + "\n" + text)
    run(["xcrun", "clang", "-target", "arm64-apple-ios17.0", "-c", text_file, "-o", destination],
        output, source.stem + "-assemble")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, required=True)
    parser.add_argument("--sources", type=Path, help="Override the assembled tree's source modules")
    parser.add_argument("--kernelcache", type=Path, required=True)
    parser.add_argument("--layout", type=Path, required=True)
    args = parser.parse_args()
    tree = args.tree.resolve()
    package = tree / "kits/zijin"
    sources = args.sources.resolve() if args.sources else tree
    output = tree / "build/zijin-touch"
    output.mkdir(parents=True, exist_ok=True)
    sys.path.insert(0, str(sources / "kits/XnuPrelink"))
    import native_prelink as np

    original = args.kernelcache.read_bytes()
    image = np.macho(original)
    slide = json.loads(args.layout.read_text())["slide"]

    def read(address, length):
        offset = np.backed_offset(image["segments"], address, length, len(original))
        return original[offset:offset + length]

    # IOHIDDevice C2 stores the address computed by this ADRP/ADD pair in self.
    constructor = 0xfffffff005ad94f8
    pc = constructor + 12
    adrp, add, store = struct.unpack("<3I", read(pc, 12))
    if adrp & 0x9f00001f != 0x90000008 or add & 0xffc003ff != 0x91000108 or store != 0xf9000008:
        raise ValueError("The supplied kernelcache has a different IOHIDDevice constructor")
    immediate = ((adrp >> 5) & 0x7ffff) * 4 + ((adrp >> 29) & 3)
    if immediate & (1 << 20):
        immediate -= 1 << 21
    vptr = (pc & ~4095) + (immediate << 12) + ((add >> 10) & 4095)
    methods = struct.unpack("<207Q", read(vptr, 207 * 8))

    recipes = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    records = {suffix: json.loads((recipes / recipe).read_text().strip().rstrip(","))
               for suffix, recipe in ((".cpp", "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"), (".c", "bsd/DEVELOPMENT/bsd_init.o.json"))}
    objects = []
    for name in ("ZijinTouch/ZijinTouch.c", "ZijinTouch/ZijinTouchHid.cpp", "ZijinTouch/ZijinKeys.c", "ZijinTouch/ZijinKeysHid.cpp", "ZijinTouch/ZijinDebug.c",
                 "ZijinPower/ZijinCpuPower.cpp", "ZijinPower/ZijinCpuPowerStartup.c", "ZijinPower/ZijinRest.c", "ZijinPower/ZijinCpu0Idle.c", "ZijinPower/ZijinThermal.cpp",
                 "ZijinPower/NativeQcomTsens.cpp"):
        source = package / name
        obj = output / (source.stem + ".o")
        compile_source(records[source.suffix], tree, source, obj, output, source.stem.endswith("Hid"))
        objects.append(obj)

    raw = (output / "ZijinTouchHid.o").read_bytes()
    compiled, names = symbols(np, raw)
    vtable = next(address for name, address, _ in names if name == "__ZTV13ZijinTouchHid")
    imported = {}
    for segment in compiled["segments"]:
        for section in segment["sections"]:
            if not section["va"] <= vtable < section["va"] + section["size"]:
                continue
            relocations, count = struct.unpack_from("<2I", raw, section["command_offset"] + 56)
            for index in range(count):
                offset, bits = struct.unpack_from("<2I", raw, relocations + index * 8)
                if bits >> 27 & 1 and bits >> 28 == 0 and bits >> 25 & 3 == 3:
                    imported[section["va"] + offset] = names[bits & 0xffffff][0]

    bindings = {
        "__ZN11IOHIDDeviceC2EPK11OSMetaClass": constructor + slide,
        "__ZN11IOHIDDeviceD2Ev": 0xfffffff005ad9518 + slide,
        "__ZN11IOHIDDevice10gMetaClassE": 0xfffffff007ae6fa0 + slide,
        "__ZTV11IOHIDDevice": vptr - 16 + slide,
    }
    for slot in range(207):
        name = imported.get(vtable + 16 + slot * 8)
        if name is None:
            raise ValueError(f"Missing compiled IOHIDDevice dispatch entry {slot}")
        if "11IOHIDDevice" in name:
            bindings[name] = methods[slot] + slide
    assembly = output / "original-bindings.S"
    assembly.write_text("".join(f".globl {name}\n.set {name}, {address:#x}\n"
                                for name, address in sorted(bindings.items())))
    binding = output / "original-bindings.o"
    run(["xcrun", "clang", "-target", "arm64-apple-ios17.0", "-c", assembly, "-o", binding], output, "bindings")
    archive = output / "libZijinTouch.a"
    archive.unlink(missing_ok=True)
    run(["xcrun", "ar", "rcs", archive, *objects, binding], output, "archive")
    print(archive)


if __name__ == "__main__":
    main()
