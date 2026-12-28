"""Exercise the image builder with small synthetic inputs and no device."""
import hashlib
import plistlib
import struct
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

from tools import darwin


def sha(data):
    return hashlib.sha256(data).digest()


def reference_image(windows, size, contents):
    """Encode complete windows independently of the builder's streaming boundaries."""
    image = bytearray(size)
    struct.pack_into("<8sIIQ", image, 0, b"SHNGROOT", 2, 4, size)
    for i, ((name, _, offset, length, table_at), data) in enumerate(zip(windows, contents)):
        data = data[:length]
        table = b"".join(sha(data[p:p + 4096]) for p in range(0, length, 4096))
        image[offset:offset + length] = data
        image[table_at:table_at + len(table)] = table
        struct.pack_into("<32sQQII32s", image, 24 + i * 128, name.encode(),
                         offset, length, 512, 1, sha(data))
        struct.pack_into("<32sQQII32s", image, 24 + (i + 2) * 128, (name + ".vroot").encode(),
                         table_at, len(table), 4096, 3, sha(table))
    image[4064:4096] = sha(image[:4064])
    return bytes(image)


def dmg_payload(raw, compressed):
    """Raw and zero runs each span nine sectors, followed by a mock LZFSE sector."""
    table = bytearray(204)
    struct.pack_into(">I", table, 200, 3)
    table += struct.pack(">IIQQQQ", 1, 0, 0, 9, 0, len(raw))
    table += struct.pack(">IIQQQQ", 2, 0, 9, 9, 0, 0)
    table += struct.pack(">IIQQQQ", 0x80000007, 0, 18, 1, len(raw), len(compressed))
    meta = plistlib.dumps({"resource-fork": {"blkx": [{"Data": bytes(table)}]}})
    trailer = bytearray(512)
    struct.pack_into(">QQ", trailer, 216, len(raw) + len(compressed), len(meta))
    return raw + compressed + meta + trailer


class DarwinBuildTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.ipsw = Path(tmp.name) / "test.ipsw"
        self.output = Path(tmp.name) / "darwin.img"
        # Two blocks and a 1536-byte final block, matching K154's partial block.
        self.os = bytes(range(256)) * 18 + bytes(4608) + b"T" * 512
        self.system = b"S" * 4096
        self.windows = [("OS", "os.dmg", 4096, len(self.os), 20480),
                        ("SystemOS", "sys.dmg", 16384, len(self.system), 24576)]
        self.size = 28672
        self.expected = reference_image(self.windows, self.size, (self.os, self.system))
        self.enterContext(patch.object(darwin, "WINDOWS", self.windows))
        self.enterContext(patch.object(darwin, "SIZE", self.size))
        self.archive(self.system)
        # Use the real whole-file checks with the fixture's two expected digests.
        check = darwin.check

        def check_fixture(path, expected=sha(self.expected).hex()):
            check(path, expected)

        self.enterContext(patch.object(darwin, "check", check_fixture))

    def archive(self, system):
        with zipfile.ZipFile(self.ipsw, "w") as archive:
            archive.writestr("os.dmg", dmg_payload(self.os[:4608], b"mock"))
            archive.writestr("sys.dmg", system)
        self.enterContext(patch.object(darwin, "IPSW", sha(self.ipsw.read_bytes()).hex()))

    def build(self, runs):
        with patch.object(darwin, "unpack_os", return_value=iter(runs)):
            darwin.build(self.ipsw, self.output)

    def test_build_cli_with_split_raw_zero_and_compressed_runs(self):
        def decode(buf, size, packed, *_):
            self.assertEqual(packed, b"mock")
            buf.raw = self.os[-512:]
            return size

        # Reduce an 8 MiB read to 4096 bytes to exercise splitting on a tiny DMG.
        with patch.object(darwin, "MIB", 512), patch.object(darwin.ctypes, "CDLL") as library:
            library.return_value.compression_decode_buffer.side_effect = decode
            darwin.main(["build", str(self.ipsw), str(self.output)])
        self.assertEqual(self.output.read_bytes(), self.expected)
        darwin.main(["check", str(self.output)])

    def test_failed_decompression_cleans_up_partial_image(self):
        with patch.object(darwin.ctypes, "CDLL") as library:
            library.return_value.compression_decode_buffer.return_value = 0
            with self.assertRaisesRegex(SystemExit, "Failed to decompress OS block at 9216"):
                darwin.build(self.ipsw, self.output)
        self.assertEqual(list(self.output.parent.iterdir()), [self.ipsw])

    def test_image_matches_reference_across_sector_boundaries(self):
        # The last extent includes bytes beyond the OS window. They must not be hashed or written.
        self.build([(0, self.os[:512]), (512, self.os[512:1536]), (1536, self.os[1536:8704]),
                    (8704, self.os[8704:] + b"P" * 512)])
        self.assertEqual(self.output.read_bytes(), self.expected)

    def test_os_is_not_staged_on_disk(self):
        def runs():
            yield 0, self.os
            self.assertFalse(list(self.output.parent.rglob("OS.raw")))

        self.build(runs())
        self.assertEqual(self.output.read_bytes(), self.expected)

    def test_rejects_gaps_overlaps_and_short_input(self):
        for runs, error in [
            ([(0, self.os[:512]), (1024, self.os[1024:])], "Missing OS data before 1024"),
            ([(0, self.os[:1024]), (512, self.os[512:])], "Missing OS data before 512"),
            ([(0, self.os), (len(self.os) + 512, b"padding")], "Missing OS data"),
            ([(0, self.os[:-512])], "Short read in OS"),
        ]:
            with self.subTest(error=error), self.assertRaisesRegex(SystemExit, error):
                self.build(runs)
            self.assertEqual(list(self.output.parent.iterdir()), [self.ipsw])

    def test_short_system_os(self):
        self.archive(self.system[:-512])
        with self.assertRaisesRegex(SystemExit, "Short read in SystemOS"):
            self.build([(0, self.os)])
        self.assertFalse(self.output.exists())

    def test_bad_input_digest_stops_before_unpacking(self):
        self.ipsw.write_bytes(b"wrong input")
        with patch.object(darwin, "unpack_os") as unpack:
            with self.assertRaisesRegex(SystemExit, "Unexpected SHA-256"):
                darwin.build(self.ipsw, self.output)
            unpack.assert_not_called()
        self.assertEqual(list(self.output.parent.iterdir()), [self.ipsw])

    def test_bad_output_digest_does_not_publish_image(self):
        with self.assertRaisesRegex(SystemExit, "Unexpected SHA-256"):
            self.build([(0, b"X" * len(self.os))])
        self.assertEqual(list(self.output.parent.iterdir()), [self.ipsw])
