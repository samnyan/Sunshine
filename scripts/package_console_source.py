#!/usr/bin/env python3
"""Package the committed Sunshine tree, available pinned submodules and the remaining source references."""

import argparse
import configparser
from copy import copy
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
from urllib.parse import urljoin
from zipfile import ZIP_DEFLATED, ZipFile


def git(repo, *args):
    """@brief Run a read-only Git command in a source checkout."""
    return subprocess.check_output(["git", "-c", "core.autocrlf=false", "-C", str(repo), *args])


def add_tree(archive, repo, revision, prefix, origin, lock, temporary):
    """@brief Export tracked files at the specified revision, preserving executable and symlink modes."""
    part = temporary / "tree.zip"
    git(repo, "archive", "--format=zip", "-0", f"--prefix={prefix}", "-o", str(part), revision)
    with ZipFile(part) as tree:
        for entry in tree.infolist():
            if entry.is_dir():
                continue
            with tree.open(entry) as source:
                # The output ZipInfo is consumed by ZipFile.open; preserve the input metadata separately.
                target = copy(entry)
                target.compress_type = ZIP_DEFLATED
                with archive.open(target, "w") as dest:
                    shutil.copyfileobj(source, dest)
    items = git(repo, "ls-tree", "-r", "-z", revision).split(b"\0")
    modules = [item.split(b"\t", 1) for item in items if item.startswith(b"160000 ")]
    if not modules:
        return
    settings = configparser.ConfigParser(interpolation=None)
    settings.read_string(git(repo, "show", revision + ":.gitmodules").decode())
    urls = {settings[s]["path"]: settings[s]["url"] for s in settings.sections()}
    for fields, raw in modules:
        name = raw.decode()
        sha = fields.split()[-1].decode()
        url = urljoin(origin.rstrip("/") + "/", urls[name])
        child = repo / name
        embedded = (child / ".git").exists()
        lock[prefix + name] = {"revision": sha, "url": url, "embedded": embedded}
        if embedded:
            add_tree(archive, child, sha, prefix + name + "/", url, lock, temporary)


def restore(root):
    """@brief Fetch optional sources omitted from the packaging checkout, at their recorded gitlinks."""
    lock = json.loads((root / "CONSOLE-SOURCE.json").read_text(encoding="utf-8"))
    for name, module in lock["submodules"].items():
        if module["embedded"]:
            continue
        child = (root / name).resolve()
        if root not in child.parents or not module["url"].startswith("https://"):
            raise ValueError("Invalid submodule path or URL in source manifest")
        child.mkdir(parents=True, exist_ok=True)
        if not (child / ".git").is_dir():
            if any(child.iterdir()):
                raise ValueError(f"Expected an empty directory for {name}")
            subprocess.run(["git", "init", str(child)], check=True)
            subprocess.run(["git", "-C", str(child), "remote", "add", "origin", module["url"]], check=True)
        subprocess.run(["git", "-C", str(child), "fetch", "--depth=1", "origin", module["revision"]], check=True)
        subprocess.run(["git", "-C", str(child), "checkout", "--detach", module["revision"]], check=True)
        subprocess.run(["git", "-C", str(child), "submodule", "update", "--init", "--recursive", "--depth=1"], check=True)


def main():
    """@brief Create a source offer from Git objects, or populate missing sources after extracting it."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--restore-missing", action="store_true", help="run after extraction to fetch omitted submodules")
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--revision", default="HEAD")
    parser.add_argument("output", nargs="?", type=Path)
    args = parser.parse_args()
    root = args.root.resolve()
    if args.restore_missing:
        restore(root)
        return
    if not args.output:
        parser.error("an output ZIP is required")
    revision = git(root, "rev-parse", "--verify", args.revision + "^{commit}").decode().strip()
    modules = {}
    with tempfile.TemporaryDirectory(dir=args.output.resolve().parent) as temp:
        temporary = Path(temp)
        out = temporary / "source.zip"
        with ZipFile(out, "w", compression=ZIP_DEFLATED, compresslevel=1) as archive:
            add_tree(archive, root, revision, "", "https://github.com/samnyan/Sunshine-console.git", modules, temporary)
            manifest = {"revision": revision, "submodules": modules}
            build_deps = modules.get("third-party/build-deps", {})
            if build_deps.get("embedded"):
                tags = git(root / "third-party/build-deps", "tag", "--points-at", build_deps["revision"]).decode().splitlines()
                release = next((tag for tag in tags if tag.startswith("v") and tag[1:].replace(".", "").isdigit()), None)
                if release:
                    manifest["ffmpeg_release"] = release
            archive.writestr("CONSOLE-SOURCE.json", json.dumps(manifest, indent=2))
        out.replace(args.output)
    print(f"Packaged {revision} with {sum(m['embedded'] for m in modules.values())} embedded submodules")


if __name__ == "__main__":
    main()
