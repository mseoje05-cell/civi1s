#!/usr/bin/env python3
"""Build the hardware video decoder (package/ZijinVideo): the Iris2 driver and the host half of VideoToolbox's paravirtualized decoder."""
import argparse
import importlib.util
import json
from pathlib import Path

SOURCES = ("VideoHw.c", "IrisSession.c", "VideoDevice.cpp", "IrisMedia.cpp", "VtHost.cpp", "VtParavirt.cpp")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, required=True)
    parser.add_argument("--sources", type=Path, help="ZijinVideo elsewhere than in the tree, for a check")
    parser.add_argument("--output", type=Path, help="likewise the objects")
    parser.add_argument("--builder", type=Path, default=Path(__file__).with_name("build-touch.py"))
    args = parser.parse_args()
    tree = args.tree.resolve()
    package = args.sources.resolve() if args.sources else tree / "kits/zijin/ZijinVideo"
    output = args.output.resolve() if args.output else tree / "build/zijin-video"
    output.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location("touch_build", args.builder)
    builder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(builder)
    recipes = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    records = {suffix: json.loads((recipes / recipe).read_text().strip().rstrip(","))
               for suffix, recipe in ((".cpp", "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"), (".c", "bsd/DEVELOPMENT/bsd_init.o.json"))}
    objects = []
    for name in SOURCES:
        objects.append(output / (Path(name).stem + ".o"))
        builder.compile_source(records[Path(name).suffix], tree, package / name, objects[-1], output, False,
                               [package, tree / "kits/zijin/ZijinWifi"])
    archive = output / "libZijinVideo.a"
    archive.unlink(missing_ok=True)
    builder.run(["xcrun", "ar", "rcs", archive, *objects], output, "archive")
    print(archive)


if __name__ == "__main__":
    main()
