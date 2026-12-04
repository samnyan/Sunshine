"""Check the offline Compose bundle's checksum manifest."""

import hashlib
from pathlib import Path
import tempfile
import unittest

from scripts.package_console_compose import write_checksums


class ComposeArchiveTest(unittest.TestCase):
    """@brief Exercise the manifest on a small deployment directory."""

    def test_regenerating_checksums_includes_only_payload_files(self):
        """@brief Regenerating a root manifest covers nested files and reflects edits."""
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "docker").mkdir()
            compose = root / "docker" / "compose.yaml"
            for payload in (b"first", b"updated", b"updated"):
                compose.write_bytes(payload)
                write_checksums(root)
                digest = hashlib.sha256(payload).hexdigest()
                self.assertEqual((root / "SHA256SUMS").read_bytes(), f"{digest}  docker/compose.yaml\n".encode())
