#!/usr/bin/env python3
"""Make first-boot and normal iOS 17.7 (21H16) images for one phone from a local UniXNU build."""
import argparse
import hashlib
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
KERNEL = "403d88c4215b25102da9844a82080fc7d92fc6e886f56cf1a6ae007cf918b9ed"
DATA_SEED = "a3e31b1f4a6a637cb96d863e68d2472d79bd4a27f6a693700875bd715cda8700"
UEFI_FD = "cce3e902b09769dc9a4395fcddc93fc3fe6f55fe7d019559c614bf73020d0955"
UEFI_DTB = "ec38d2734383d775bd44f0665a0695cbc3363c3788f92b1ba1f714e1e5fc00f8"
TRUST_BUNDLE = "0f40d438be0e6dc60ff323b3c11147b34cd64c5e3acadd3684890525d1488b80"
ARM64E_CODE = "f94094f77ae1bb165db0e7a5f14417fddebac54dc586854d354520e020d7827c"


def sha(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(8 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("workspace", type=Path, help="local unixnu-civi build with the iOS 17.7 kernel and artifacts")
    parser.add_argument("phone", type=Path, help="private directory of this phone's two sensor tar files")
    parser.add_argument("--canvas", default="1170x2532", help="logical canvas WxH (default: 1170x2532)")
    parser.add_argument("--no-baseband", action="store_true", help="disable experimental cellular baseband (--baseband)")
    args = parser.parse_args()
    if not re.fullmatch(r"\d{3,4}x\d{3,4}", args.canvas):
        raise SystemExit(f"Invalid --canvas value: {args.canvas}")

    root, phone = args.workspace.resolve(), args.phone.resolve()
    os.umask(0o077)
    uefi = root / "uefi-zijin"
    gpu = root / "system/gpu"
    ios = root / "ios17"
    kernel = root / "UniXNU/out" / PROFILE / "kernel/kernel.macho"
    data = ios / "system/data.dbr"
    trust = ios / "system/trust/gpu.bundle"
    arm64e_code = ios / "arm64e-code.bin"
    fd = uefi / "Build/zijinPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd"
    dtb = uefi / "Resources/DTBs/zijin.dtb"

    for path, digest in [
        (kernel, KERNEL),
        (data, DATA_SEED),
        (fd, UEFI_FD),
        (dtb, UEFI_DTB),
        (trust, TRUST_BUNDLE),
        (arm64e_code, ARM64E_CODE),
        (root / "UniXNU-zijin/board.toml", sha(HERE / "UniXNU-zijin/board.toml")),
        (ios / "text-fixups.txt", sha(HERE / "ios17/text-fixups.txt")),
    ]:
        if not path.is_file() or sha(path) != digest:
            raise SystemExit(f"Missing or mismatched iOS 17.7 build input: {path}")
    if not (gpu / "gpu.addon").is_file():
        raise SystemExit(f"Missing GPU addon: {gpu / 'gpu.addon'}")

    seed = phone / ".chip-seed"
    if not seed.exists():
        seed.write_text(f"{secrets.randbelow(0xffffffff) + 1:08x}\n")
    mac = phone / "mac"
    if not mac.exists():
        mac.write_text("02:" + ":".join(f"{b:02x}" for b in secrets.token_bytes(5)) + "\n")
    addr = mac.read_text().strip()
    if not re.fullmatch(r"[\da-fA-F]{2}(:[\da-fA-F]{2}){5}", addr) or int(addr[:2], 16) & 1:
        raise SystemExit("Invalid unicast MAC")
    env = dict(
        os.environ,
        UNIXNU_WORK=str(root),
        UNIXNU_UNIQUE_CHIP_ID=seed.read_text().strip(),
    )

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

        subprocess.run([root / "host-tools/unixnu.sh", "defconfig", "zijin16k_defconfig", "--out", tmp / "out"],
                       cwd=root, check=True, env=env)
        for install, filename in [(True, "boot-install.img"), (False, "boot-ios17.img")]:
            payload_img = tmp / f"payload-{'install' if install else 'daily'}.img"
            cmd = [
                sys.executable, str(HERE / "ios17/tools/payload.py"), str(payload_img),
                "--gpu", str(blob), str(trust),
            ]
            if not args.no_baseband:
                cmd.append("--baseband")
            cmd.append(f"canvas={args.canvas}")
            if install:
                cmd.append("data-reset=1")
            subprocess.run(cmd, cwd=root, check=True, env=env)
            subprocess.run(
                [root / "host-tools/unixnu.sh", "bootimg", "--ramdisk", str(payload_img),
                 "--fd", str(fd), "--dtb", str(dtb), "-o", str(tmp / filename), "--out", str(tmp / "out")],
                cwd=root, check=True, env=env,
            )
        for filename in ["boot-install.img", "boot-ios17.img"]:
            (tmp / filename).replace(phone / filename)
            print(sha(phone / filename), filename)
        (phone / "boot-ios17.sha256").write_text(sha(phone / "boot-ios17.img") + "  boot-ios17.img\n")


if __name__ == "__main__":
    main()
