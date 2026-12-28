#!/usr/bin/env python3
"""Rebuild and check the Civi 1S K154 darwin image. Only the flash command writes a device."""
import argparse
import ctypes
import plistlib
import hashlib
import re
import shutil
import struct
import subprocess
import tempfile
import zipfile
from pathlib import Path

MIB = 1 << 20
BLOCK = 4096
PART_BYTES = 85899325440
SIZE = 9457106944
DIGEST = "f7c29dc9ce667c4f9d4199fbf322028e41686edaf0075869d3fdc2b22689775d"
IPSW = "c84ad24b6981a859eec499b1802be9ac593acfd3dc0a185a76d06e4d767a1451"
# Window name, original IPSW member, raw offset, raw length and VerifiedRoot hash table offset.
WINDOWS = [
    ("OS", "044-76040-038.dmg", 1048576, 6077580800, 9382658048),
    ("SystemOS", "044-76034-038.dmg", 6079643648, 3303014400, 9430892544),
]


def check(path, expected=DIGEST):
    print(f"Checking {path} ...", flush=True)
    with path.open("rb") as stream:
        value = hashlib.file_digest(stream, "sha256").hexdigest()
    if value != expected:
        raise SystemExit(f"Unexpected SHA-256: {value} (expected {expected})")
    print(f"SHA-256 OK  {value}", flush=True)


def chunk_sizes(size):
    while size:
        count = min(size, 8 * MIB)
        yield count
        size -= count


def read_chunks(stream, size, name):
    for count in chunk_sizes(size):
        data = stream.read(count)
        if len(data) != count:
            raise SystemExit(f"Short read in {name}")
        yield data


def unpack_os(path):
    """Decode the three UDIF block types used in this pinned IPSW without attaching a disk."""
    decode = ctypes.CDLL("/usr/lib/libcompression.dylib").compression_decode_buffer
    decode.restype = ctypes.c_size_t
    decode.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t,
                       ctypes.c_void_p, ctypes.c_int]
    with path.open("rb") as source:
        source.seek(-512, 2)
        trailer = source.read(512)
        base, = struct.unpack_from(">Q", trailer, 24)
        meta, length = struct.unpack_from(">QQ", trailer, 216)
        source.seek(meta)
        tables = plistlib.loads(source.read(length))["resource-fork"]["blkx"]
        chunks = []
        for entry in tables:
            table = entry["Data"]
            first, _, start = struct.unpack_from(">QQQ", table, 8)
            count, = struct.unpack_from(">I", table, 200)
            for i in range(count):
                kind, _, sector, sectors, offset, packed = struct.unpack_from(">IIQQQQ", table, 204 + 40*i)
                if kind not in (0x7ffffffe, 0xffffffff):
                    chunks.append(((first + sector)*512, sectors*512, kind, base+start+offset, packed))
        for dest, size, kind, offset, packed in sorted(chunks):
            source.seek(offset)
            if kind == 2:
                parts = (bytes(n) for n in chunk_sizes(size))
            elif kind == 1:
                parts = read_chunks(source, packed, "OS")
            elif kind == 0x80000007:
                buf = ctypes.create_string_buffer(size)
                if decode(buf, size, source.read(packed), packed, None, 0x801) != size:  # LZFSE
                    raise SystemExit(f"Failed to decompress OS block at {dest}")
                parts = (memoryview(buf).cast("B"),)
            else:
                raise SystemExit(f"Unsupported OS block {kind:#x}")
            for data in parts:
                yield dest, data
                dest += len(data)


def os_chunks(dmg, size):
    """Join sector-aligned UDIF runs into whole VerifiedRoot blocks, except at EOF."""
    pos = 0
    tail = b""
    for dest, data in unpack_os(dmg):
        if dest != pos:
            raise SystemExit(f"Missing OS data before {dest}")
        pos += len(data)
        # Keep checking the layout past the OS window, but exclude any padding.
        if dest >= size:
            continue
        data = memoryview(data)[:size - dest]
        if tail:
            need = BLOCK - len(tail)
            tail += data[:need]
            if len(tail) < BLOCK:
                continue
            yield tail
            data = data[need:]
        end = len(data) // BLOCK * BLOCK
        if end:
            yield data[:end]
        tail = bytes(data[end:])
    if tail:
        yield tail


def write_window(image, chunks, name, offset, size, table_at):
    """Write chunks aligned to BLOCK except for the final chunk of the window."""
    print(f"{name}: {size} bytes", flush=True)
    digest = hashlib.sha256()
    table = bytearray()
    image.seek(offset)
    left = size
    for chunk in chunks:
        data = memoryview(chunk)
        if len(data) > left:
            raise SystemExit(f"Excess data in {name}")
        image.write(data)
        digest.update(data)
        for pos in range(0, len(data), BLOCK):
            table.extend(hashlib.sha256(data[pos:pos + BLOCK]).digest())
        left -= len(data)
    if left:
        raise SystemExit(f"Short read in {name}")
    image.seek(table_at)
    image.write(table)
    return ((name, offset, size, 512, 1, digest.digest()),
            (name + ".vroot", table_at, len(table), BLOCK, 3, hashlib.sha256(table).digest()))


def build(ipsw, output):
    if output.exists():
        raise SystemExit(f"Output exists: {output}. Use check or select another path.")
    check(ipsw, IPSW)
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as folder, zipfile.ZipFile(ipsw) as source:
        raw = Path(folder) / "darwin.img"
        dmg = Path(folder) / "os.dmg"
        # Only OS is compressed. SystemOS is a raw disk and can be streamed from the IPSW.
        with source.open(WINDOWS[0][1]) as incoming, dmg.open("wb") as out:
            shutil.copyfileobj(incoming, out, 8 * MIB)
        with raw.open("wb") as image:
            image.truncate(SIZE)
            os_data = os_chunks(dmg, WINDOWS[0][3])
            os_win, os_table = write_window(image, os_data, "OS", *WINDOWS[0][2:])
            dmg.unlink()
            with source.open(WINDOWS[1][1]) as stream:
                sys_data = read_chunks(stream, WINDOWS[1][3], "SystemOS")
                sys_win, sys_table = write_window(image, sys_data, "SystemOS", *WINDOWS[1][2:])
            head = bytearray(BLOCK)
            struct.pack_into("<8sIIQ", head, 0, b"SHNGROOT", 2, 4, SIZE)
            for i, (name, *entry) in enumerate((os_win, sys_win, os_table, sys_table)):
                struct.pack_into("<32sQQII32s", head, 24 + i * 128, name.encode(), *entry)
            head[-32:] = hashlib.sha256(head[:-32]).digest()
            image.seek(0)
            image.write(head)
        check(raw)
        raw.rename(output)
    print(f"Created {output}. No device was flashed.")


def fastboot(serial, *args):
    result = subprocess.run(["fastboot", "-s", serial, *args], stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    if result.returncode or "FAILED" in result.stdout:
        raise SystemExit(result.stdout)
    return result.stdout


def preflight(serial):
    def var(key):
        text = fastboot(serial, "getvar", key)
        m = re.search(r"^(?:\(bootloader\)\s*)?" + re.escape(key) + r":\s*(\S+)", text, re.M)
        if not m:
            raise SystemExit(f"Cannot read {key}: {text}")
        print(key, m[1])
        return m[1]

    if var("product") != "zijin" or var("unlocked") != "yes" or var("current-slot") != "b":
        raise SystemExit("Expected unlocked zijin with Android on slot b")
    if int(var("partition-size:darwin"), 0) != PART_BYTES:
        raise SystemExit("Wrong darwin partition size. Stop and check GPT in recovery.")
    limit = int(var("max-download-size"), 0)
    if limit < 2 * MIB:
        raise SystemExit("Invalid download limit")
    return min(512 * MIB, (limit - MIB) // MIB * MIB)


def sparse_piece(out, data, offset):
    # DONT_CARE skips the rest of the image. No chunks describe the persistent Data area.
    first, blocks, total = offset // BLOCK, len(data) // BLOCK, SIZE // BLOCK
    tail = total - first - blocks
    out.write(struct.pack("<IHHHHIIII", 0xed26ff3a, 1, 0, 28, 12, BLOCK, total,
                          1 + bool(first) + bool(tail), 0))
    if first:
        out.write(struct.pack("<HHII", 0xcac3, 0, first, 12))
    out.write(struct.pack("<HHII", 0xcac1, 0, blocks, 12 + len(data)))
    out.write(data)
    if tail:
        out.write(struct.pack("<HHII", 0xcac3, 0, tail, 12))


def flash(path, serial):
    check(path)
    piece = preflight(serial)
    with tempfile.TemporaryDirectory() as tmp, path.open("rb") as source:
        part = Path(tmp) / "part.img"
        for offset in range(0, SIZE, piece):
            data = source.read(min(piece, SIZE - offset))
            if len(data) != min(piece, SIZE - offset):
                raise SystemExit("Short read. Stop and recheck darwin.img.")
            with part.open("wb") as out:
                sparse_piece(out, data, offset)
            print(f"Writing darwin {offset // piece + 1}/{(SIZE + piece - 1) // piece}", flush=True)
            fastboot(serial, "flash", "darwin", str(part))
    print("fastboot reported success. No readback performed. No boot slot changed.")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_subparsers(dest="action", required=True)
    create = actions.add_parser("build")
    create.add_argument("ipsw", type=Path)
    create.add_argument("image", type=Path)
    actions.add_parser("check").add_argument("image", type=Path)
    actions.add_parser("probe").add_argument("serial")
    write = actions.add_parser("flash")
    write.add_argument("serial")
    write.add_argument("image", type=Path)
    write.add_argument("--overwrite-darwin", action="store_true", required=True)
    args = parser.parse_args(argv)
    if args.action == "build":
        build(args.ipsw, args.image)
    elif args.action == "check":
        check(args.image)
    elif args.action == "probe":
        preflight(args.serial)
    elif args.action == "flash":
        flash(args.image, args.serial)


if __name__ == "__main__":
    main()
