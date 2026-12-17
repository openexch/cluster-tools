"""Exercise package.py stage and manifest entirely on local fixtures."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).with_name("package.py")
SHA = "a" * 40
FEATURE = "market-catalog-v1"


class CatalogPackageTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def package(self, *args, sha=SHA, error=None):
        run = subprocess.run([sys.executable, "-I", SCRIPT, *args], cwd=self.root, capture_output=True, text=True,
                             env=dict(os.environ, SOURCE_SHA=sha))
        if error:
            self.assertNotEqual(0, run.returncode)
            self.assertIn(error, run.stderr)
        else:
            self.assertEqual(0, run.returncode, run.stderr)

    def manifest(self, error=None):
        self.package("manifest", "--pkg", "pkg", "--repo", "cluster-tools", "--sha", SHA, "--short-sha", SHA[:8],
                     "--ref", "refs/heads/main", "--channel", "edge", "--built-at", "2026-01-01T00:00:00Z",
                     "--run-id", "1", "--money-version", "12", "--money-sha256", "f" * 64,
                     "--arch", "amd64", "--arch", "arm64", error=error)
        path = self.root / "pkg/files/manifest.json"
        if error:
            self.assertFalse(path.exists())
        else:
            return json.loads(path.read_text()).get("features", [])

    def test_both_architectures_support_catalog(self):
        self.stage("amd64")
        self.stage("arm64")
        self.assertIn(FEATURE, self.manifest())

    def test_dispatch_building_older_revision(self):
        self.stage("amd64", catalog=False)
        self.stage("arm64", catalog=False)
        self.assertNotIn(FEATURE, self.manifest())

    def test_mixed_architectures(self):
        self.stage("amd64")
        self.stage("arm64", catalog=False)
        self.manifest(error="same build on every architecture")

    def stage(self, arch, catalog=True, forwarder=True, sha=SHA, selected=None, error=None):
        # A tiny ELF64 fixture with one empty section. No binaries run.
        header = bytearray(128)
        header[:6] = b"\x7fELF\x02\x01"
        header[18] = 0x3E if arch == "amd64" else 0xB7
        header[40], header[58], header[60] = 64, 64, 1
        for binary in ("ct-genesis", "ct-forwarder"):
            payload = header
            if catalog and (binary == "ct-genesis" or forwarder):
                payload = header + f"oe-feature:{FEATURE}:{binary}:{sha}\0".encode()
            (self.root / binary).write_bytes(payload)
        self.package("stage", "--dist", ".", "--out", "pkg", "--files", "ct-genesis ct-forwarder",
                     "--goarch", arch, sha=selected or sha, error=error)

    def test_forwarder_missing_marker(self):
        self.stage("amd64")
        self.stage("arm64", forwarder=False)
        self.manifest(error="same build on every architecture")

    def test_wrong_source_at_staging(self):
        self.stage("amd64", selected="b" * 40, error="does not match SOURCE_SHA")

    def test_mixed_revisions(self):
        self.stage("amd64")
        self.stage("arm64", sha="b" * 40)
        self.manifest(error="catalog build does not match")

    def test_malformed_marker(self):
        self.stage("amd64", sha="unknown", error="invalid or repeated")


if __name__ == "__main__":
    unittest.main()
