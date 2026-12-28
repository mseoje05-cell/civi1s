"""Compile the display page walker against the existing Adreno host fixture."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
BOARD = ROOT / "UniXNU-zijin"


class DisplayPagesTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("c++"), "needs a C++17 compiler")
    def test_scanout_pages(self):
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "display-pages"
            subprocess.run([
                "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2",
                "-I", BOARD / "package/ZijinDisplay",
                "-isystem", BOARD / "drivers/Adreno6xx/tests",
                ROOT / "tests/DpuSurfacePagesTest.cpp", "-o", binary,
            ], check=True)
            subprocess.run([binary], check=True)
