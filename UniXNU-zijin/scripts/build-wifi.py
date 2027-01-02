#!/usr/bin/env python3
"""Build the WCN6750 Wi-Fi: hakiOS's driver (package/ZijinWifi) and ath11k, one object with interfaces of its own (its kernel/lx/build.sh)."""
import argparse
import hashlib
import importlib.util
import json
import struct
from pathlib import Path

SOURCES = ("ZijinWifiGlue.c", "wifi.c", "wlfw.c", "lx.c", "net.c", "sta.c", "apple80211.c", "qmi.c", "BoardWLAN.cpp",
           "adsp.c", "battery.c", "sound.c", "speaker.c", "mic.c", "guard.c", "BoardBattery.cpp", "BoardAudio.cpp")

RADIO = "126b9977fc9aa0bc0a8fc29f7f3dd2188aefd6bbae85d9a6971f38d97bc25ca8"


def visible(source, target, names=("_the_radio", "_ath11k_mac_op_bss_info_changed")):
    """A copy of the object with symbols of its own made visible outside (N_EXT): hakios_lx_doze() in lx.c calls them."""
    data = bytearray(source.read_bytes())
    if hashlib.sha256(data).hexdigest() != RADIO:
        raise SystemExit("ath11k.o is another one: check the places in hakios_lx_doze()")
    at, found = 32, set()
    for _ in range(struct.unpack_from("<I", data, 16)[0]):
        command, size = struct.unpack_from("<II", data, at)
        if command == 2:                        # LC_SYMTAB
            symbols, count, strings, _ = struct.unpack_from("<4I", data, at + 8)
            for n in range(symbols, symbols + 16 * count, 16):
                start = strings + struct.unpack_from("<I", data, n)[0]
                name = data[start:data.index(0, start)].decode()
                if name in names and data[n + 4] & 0x0e == 0x0e:
                    data[n + 4] |= 1
                    found.add(name)
        at += size
    if found != set(names):
        raise SystemExit("ath11k.o lacks %s" % (set(names) - found))
    target.write_bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, required=True)
    tree = parser.parse_args().tree.resolve()
    output = tree / "build/zijin-wifi"
    output.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location("touch_build", Path(__file__).with_name("build-touch.py"))
    builder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(builder)
    recipes = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    records = {suffix: json.loads((recipes / recipe).read_text().strip().rstrip(","))
               for suffix, recipe in ((".cpp", "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"), (".c", "bsd/DEVELOPMENT/bsd_init.o.json"))}
    package = tree / "kits/zijin/ZijinWifi"
    objects = []
    for name in SOURCES:
        objects.append(output / (Path(name).stem + ".o"))
        # their own warnings are hakiOS's business
        extra = ["-Wno-everything"] + (["-include", package / "ZijinWifi.h"] if name.endswith(".c") else [])
        builder.compile_source(records[Path(name).suffix], tree, package / name, objects[-1], output, False, [package], extra)
    archive = output / "libZijinWifi.a"
    archive.unlink(missing_ok=True)
    radio = output / "ath11k.o"
    visible(tree / ".cache/firmware/wifi/ath11k.o", radio)
    builder.run(["xcrun", "ar", "rcs", archive, *objects, radio], output, "archive")
    print(archive)


if __name__ == "__main__":
    main()
