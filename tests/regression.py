"""Windows 离线回归。测试包只用于读取 PE 版本，不会运行里面的程序。"""
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[1]
BIN = ROOT / "bin"
MANAGER = BIN / "NCMPortableManager.exe"
VERSION = re.search(r'NCMP_VER_STR\s+"([\d.]+)"', (ROOT / "res/version_common.h").read_text()).group(1)
FIRST, SECOND = "3.1.2.3", "3.2.3.4"


class ManagerTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(dir=BIN, prefix="qa-")
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.root = self.work / "中文 便携"
        self.config = self.root / "portable.json"
        self.versions = self.root / "versions"
        self.first = self.versions / FIRST
        self.package = self.work / "fixture.zip"
        self.pack()

    def pack(self, version=FIRST, incomplete=False, bad=False):
        exe = (BIN / "NCMPortable.exe").read_bytes()
        # 只在内存副本中替换等宽的版本资源，保留其他 PE 结构。
        old = VERSION.encode("utf-16le")
        self.assertIn(old, exe)
        exe = exe.replace(old, version.encode("utf-16le").ljust(len(old), b"\0"))
        with zipfile.ZipFile(self.package, "w") as z:
            z.writestr("redist_packages/cloudmusic.exe", b"bad" if bad else exe)
            if not incomplete:
                z.writestr("redist_packages/cloudmusic.dll", b"fixture")
                z.writestr("package/orpheus.ntpk", b"fixture")
                z.writestr("locales/zh-CN.pak", b"fixture")
                z.writestr("resource/test", b"resource")

    def cli(self, *args, code=0, root=None):
        result = subprocess.run([MANAGER, "--dir", root or self.root, *args],
                                capture_output=True, timeout=30, cwd=self.work)
        out = result.stdout.decode("utf8")
        self.assertEqual(result.returncode, code, (out, result.stderr))
        self.assertTrue(out)
        return out

    def install(self, code=0):
        return self.cli("--install-local", self.package.name, "--no-bncm", code=code)

    def test_install_switch_and_resources(self):
        self.install()
        self.assertEqual(json.loads(self.config.read_bytes())["cdpPort"], 0)
        self.assertTrue((self.first / "resource/test").exists())
        for name in ("NCMPortable.exe", "NCMPortableHook.dll"):
            self.assertEqual((BIN / name).read_bytes(), (self.root / name).read_bytes())
        self.assertEqual((self.root / "tools/7z/License.txt").read_bytes(),
                         (ROOT / "7zip-License.txt").read_bytes())
        self.pack(SECOND)
        self.install()
        self.assertIn(SECOND + " [ACTIVE]", self.cli("--list"))
        self.cli("--switch", FIRST)
        self.assertIn(FIRST + " [ACTIVE]", self.cli("--list"))
        self.cli("--switch", "3.0.0.0", code=2)
        self.cli("--switch", "..", code=2)
        self.cli("--switch", FIRST, "--list", code=2)
        self.cli("--switch", FIRST, "--dir", code=2)

    def test_rollback(self):
        self.install()
        marker = self.first / "keep"
        marker.write_text("old")
        before = self.config.read_bytes()
        with (self.first / "cloudmusic.exe").open("rb"):
            self.install(1)
        self.assertTrue(marker.exists())
        self.config.chmod(stat.S_IREAD)
        try:
            self.cli("--switch", FIRST, code=1)
            self.install(1)
        finally:
            self.config.chmod(stat.S_IWRITE)
        self.assertEqual(before, self.config.read_bytes())
        self.assertTrue(marker.exists())
        self.assertEqual(list(self.versions.iterdir()), [self.first])
        self.install()
        self.assertFalse(marker.exists())

    def test_bad_packages(self):
        self.pack(incomplete=True)
        self.install(1)
        self.pack(bad=True)
        self.install(1)
        self.pack()
        mislabeled = self.work / (SECOND + ".7z")
        shutil.copyfile(self.package, mislabeled)
        self.cli("--install-local", mislabeled, "--no-bncm", code=1)
        self.package.write_bytes(b"bad")
        self.install(1)
        self.assertFalse(self.config.exists())
        self.assertFalse(list(self.versions.iterdir()))

    def test_boundaries(self):
        self.install()
        self.cli("--switch", FIRST, root=self.root.anchor, code=2)
        lock = self.root / ".ncmp.lock"
        lock.touch()
        self.install(1)
        lock.unlink()
        target = self.work / "outside"
        target.mkdir()
        marker = target / "keep"
        marker.touch()
        junction = self.first / "link"
        subprocess.run(["cmd.exe", "/d", "/c", "mklink", "/J", junction, target],
                       check=True, capture_output=True)
        try:
            self.install(1)
            self.assertTrue(marker.exists())
        finally:
            os.rmdir(junction)

    def test_invalid_core_and_repeat(self):
        self.install()
        core = self.root / "BetterNCM/BetterNCMII.dll"
        core.write_bytes(b"invalid")
        self.assertIn("BetterNCM", self.cli("--install-local", self.package, code=1))
        self.assertEqual(core.read_bytes(), b"invalid")
        for _ in range(10):
            self.assertIn(FIRST, self.cli("--list"))


if __name__ == "__main__":
    unittest.main(verbosity=2)
