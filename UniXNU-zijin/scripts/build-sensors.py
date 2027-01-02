#!/usr/bin/env python3
"""Build the orientation sensor (package/ZijinSensors): the sensor hub on the audio DSP, its files, and the HID service iPadOS listens to.
The inherited IOHIDDevice methods come from build-touch.py's archive."""
import argparse
import importlib.util
import json
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, required=True)
    parser.add_argument("--output", type=Path, help="instead of TREE/build/zijin-sensors")
    args = parser.parse_args()
    tree = args.tree.resolve()
    output = (args.output or tree / "build/zijin-sensors").resolve()
    output.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location("touch_build", Path(__file__).with_name("build-touch.py"))
    builder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(builder)
    recipes = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    records = {suffix: json.loads((recipes / recipe).read_text().strip().rstrip(","))
               for suffix, recipe in ((".cpp", "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"), (".c", "bsd/DEVELOPMENT/bsd_init.o.json"))}
    package = tree / "kits/zijin/ZijinSensors"
    objects = []
    for name in ("SensorsRpc.c", "SensorsHub.c", "ZijinOrientationHid.cpp"):
        objects.append(output / (Path(name).stem + ".o"))
        builder.compile_source(records[Path(name).suffix], tree, package / name, objects[-1], output, name.endswith("Hid.cpp"),
                               [package, tree / "kits/zijin/ZijinWifi"])
    archive = output / "libZijinSensors.a"
    archive.unlink(missing_ok=True)
    builder.run(["xcrun", "ar", "rcs", archive, *objects], output, "archive")
    print(archive)


if __name__ == "__main__":
    main()
