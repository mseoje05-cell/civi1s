#!/usr/bin/env python3
"""system/sensors/files/sensors.pack: what the audio DSP's sensors domain reads (package/ZijinSensors/SensorsRpc.c), from the two
archives of the phone's own Android. usage: python3 -I make-sensors.py vendor-etc-sensors.tar persist-sensors.tar OUT
"ZJSNS001", u32 count, then for each: u32 bytes of the path (NUL and padding to 4 included), u32 size (~0: a directory), u32 mtime,
the path, the bytes padded to 4. The hub compares the mtimes with those in its registry, so they are Android's."""
import json
import struct
import sys
import tarfile

# /sys/devices/soc0: not read from the phone. 475 is the SM7325's number, MONA the one platform every file of the configuration names.
SOC = {"hw_platform": "MONA", "platform_subtype": "Unknown", "platform_subtype_id": "0", "platform_version": "65536", "soc_id": "475", "revision": "1.0"}


def main():
    vendor, persist, out = sys.argv[1:4]
    nodes = {}
    for archive, base in ((vendor, "vendor/etc/"), (persist, "mnt/vendor/persist/")):
        with tarfile.open(archive) as tar:
            for m in tar:
                name = base + m.name.rstrip("/")
                assert m.name.split("/")[0] == "sensors" and ".." not in name and len(name) < 120, m.name
                if m.isfile():
                    nodes[name] = (tar.extractfile(m).read(), int(m.mtime))
                elif m.isdir():
                    nodes[name] = (None, int(m.mtime))
    for name, value in SOC.items():
        nodes["sys/devices/soc0/" + name] = (value.encode() + b"\n", 0)
    for name in list(nodes):
        parts = name.split("/")
        for n in range(1, len(parts)):
            nodes.setdefault("/".join(parts[:n]), (None, 0))
    said = json.loads(nodes["mnt/vendor/persist/sensors/registry/registry/sns_reg_config"][0])["sns_reg_config"]
    for name, item in said.items():
        node = nodes.get(name.lstrip("/"))
        if node and node[1] != int(item["data"]):
            print("the registry has another time for", name, item["data"], node[1])
    blob = b"ZJSNS001" + struct.pack("<I", len(nodes))
    for name in sorted(nodes):
        data, mtime = nodes[name]
        path = name.encode() + b"\0"
        path += bytes(-len(path) % 4)
        body = data or b""
        blob += struct.pack("<3I", len(path), 0xffffffff if data is None else len(data), mtime) + path + body + bytes(-len(body) % 4)
    with open(out, "wb") as f:
        f.write(blob)
    print(out, len(nodes), "nodes,", len(blob), "bytes")


main()
