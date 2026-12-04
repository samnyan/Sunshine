"""Check the release source ZIP against Git objects rather than the packaging worktree."""

from pathlib import Path
import json
import subprocess
import sys
import tempfile
import unittest
from zipfile import ZipFile


class SourceArchiveTest(unittest.TestCase):
    """@brief Exercise source selection and a pinned submodule in isolated repositories."""

    def test_committed_parent_and_submodule_only(self):
        script = Path(__file__).resolve().parents[2] / "scripts" / "package_console_source.py"
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp)
            source, dep = base / "project", base / "dependency"

            def git(repo, *args):
                return subprocess.check_output(["git", "-C", str(repo), "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid", "-c", "protocol.file.allow=always", *args], stderr=subprocess.DEVNULL)

            for repo in (source, dep):
                repo.mkdir()
                git(repo, "init", "-q")
                (repo / "main").write_bytes(b"committed\n")
                git(repo, "add", "main")
                git(repo, "commit", "-qm", "source")
            git(source, "submodule", "add", str(dep), "lib")
            git(source, "commit", "-qam", "pin")
            (source / "main").write_bytes(b"local draft")
            (source / "lib" / "main").write_bytes(b"local draft")
            (source / "credentials.json").write_text("private fixture")
            archive = base / "source.zip"
            subprocess.run([sys.executable, str(script), "--root", str(source), str(archive)], check=True, capture_output=True)
            with ZipFile(archive) as artifact:
                self.assertEqual(artifact.read("main"), b"committed\n")
                self.assertEqual(artifact.read("lib/main"), b"committed\n")
                self.assertNotIn("credentials.json", artifact.namelist())
                lock = json.loads(artifact.read("CONSOLE-SOURCE.json"))
                self.assertEqual(lock["revision"], git(source, "rev-parse", "HEAD").decode().strip())
                self.assertTrue(lock["submodules"]["lib"]["embedded"])
                self.assertEqual(lock["submodules"]["lib"]["revision"], git(dep, "rev-parse", "HEAD").decode().strip())
