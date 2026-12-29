#!/usr/bin/env python3
"""Make first-boot and normal K154 images for one phone from a local UniXNU build."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import secrets
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parents[1]
PROFILE = Path("zijin/ipados-17.7.11-21H461/zijin16k")
KERNEL = "6beedaad33544123564747e97db00cda0fb043f96851dce68b6f6b13f4a7af3f"


def sha(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("workspace", type=Path, help="local unixnu-civi build with the K175 kernel")
    parser.add_argument("phone", type=Path, help="private directory of this phone's two sensor tar files")
    args = parser.parse_args()
    root, phone = args.workspace.resolve(), args.phone.resolve()
    os.umask(0o077)
    uefi = root / "uefi-zijin"
    gpu = root / "system/gpu"
    kernel = root / "UniXNU/out" / PROFILE / "kernel/kernel.macho"
    data = root / "system/data/data-awake.dbr"
    fd = uefi / "Build/zijinPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd"
    dtb = uefi / "Resources/DTBs/zijin.dtb"
    for path, digest in [
        (kernel, KERNEL),
        (data, "8c2dd7cc98acbd43a20aa459b36df653b1398c14ebe2d8b263cf415f613c177e"),
        (fd, "cce3e902b09769dc9a4395fcddc93fc3fe6f55fe7d019559c614bf73020d0955"),
        (dtb, "ec38d2734383d775bd44f0665a0695cbc3363c3788f92b1ba1f714e1e5fc00f8"),
        (gpu / "trust.bundle", "792ede227ea7e4656913c7529576b40ad03088e26296512dd933355195453466"),
        (root / "UniXNU-zijin/board.toml", sha(HERE / "UniXNU-zijin/board.toml")),
    ]:
        if not path.is_file() or sha(path) != digest:
            raise SystemExit(f"Missing or mismatched K175 build input: {path}")

    seed = phone / ".chip-seed"
    if not seed.exists():
        seed.write_text(f"{secrets.randbelow(0xffffffff) + 1:08x}\n")
    mac = phone / "mac"
    if not mac.exists():
        mac.write_text("02:" + ":".join(f"{b:02x}" for b in secrets.token_bytes(5)) + "\n")
    addr = mac.read_text().strip()
    if not re.fullmatch(r"[\da-fA-F]{2}(:[\da-fA-F]{2}){5}", addr) or int(addr[:2], 16) & 1:
        raise SystemExit("Invalid unicast MAC")
    env = dict(os.environ, UNIXNU_UNIQUE_CHIP_ID=seed.read_text().strip())
    # Keep the working checkout, its seed and all its normal build outputs intact.
    with tempfile.TemporaryDirectory(dir=phone) as folder:
        tmp = Path(folder)
        sensors = tmp / "sensors.pack"
        subprocess.run([sys.executable, "-I", HERE / "tools/make-sensors.py",
                        phone / "vendor-etc-sensors.tar", phone / "persist-sensors.tar", sensors], check=True)
        addon = runpy.run_path(str(root / "UniXNU/scripts/addon-add-dir.py"))
        files = addon["read"](gpu / "gpu.addon")
        replacements = {"firmware/wifi/mac": (addr + "\n").encode(),
                        "firmware/adsp/sensors.pack": sensors.read_bytes()}
        new = [(name, mode, replacements.get(name, value)) for name, mode, value in files]
        for name in replacements:
            if not any(item[0] == name for item in new):
                new.append((name, 0o644, replacements[name]))
        blob = tmp / "gpu.addon"
        addon["write"](blob, new)

        def run(*cmd):
            subprocess.run([root / "host-tools/unixnu.sh", *cmd, "--out", tmp / "out"],
                           cwd=root, check=True, env=env)

        run("defconfig", "zijin16k_defconfig")
        for install, filename in [(True, "boot-install.img"), (False, "boot-k154.img")]:
            options = ["sound=4", "sound_rate=96000", "sound_slots=4", "sound_below=120",
                       "speaker_board=k9e", "gpu-addon=1", "native-adreno-a6xx=2"]
            if install:
                options.append("data-reset=1")
            run("payload", "--kernel", kernel, "--data-ramdisk", data, "--owner-trust-cache",
                gpu / "trust.bundle", "--gpu-addon", blob,
                *[arg for item in options for arg in ("--kernel-arg", item)])
            report = json.loads((tmp / "out" / PROFILE / "payload/payload.json").read_text())
            if report["kernel_sha256"] != KERNEL or ("data-reset=1" in report["kernel_args"].split()) != install:
                raise SystemExit("Unexpected kernel or Data reset mode")
            run("bootimg", "--fd", fd, "--dtb", dtb, "--output", tmp / filename)
        for filename in ["boot-install.img", "boot-k154.img"]:
            (tmp / filename).replace(phone / filename)
            print(sha(phone / filename), filename)
        (phone / "boot-k154.sha256").write_text(sha(phone / "boot-k154.img") + "  boot-k154.img\n")


if __name__ == "__main__":
    main()
