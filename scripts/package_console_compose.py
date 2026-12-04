#!/usr/bin/env python3
"""Package a locally built Sunshine Console image for offline Docker Compose."""

import argparse
import gzip
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parent.parent
COMPOSE_FILES = (
    Path("compose.yaml"),
    Path("docker/compose.nvidia.yaml"),
    Path("docker/nvidia/compose.yaml"),
    Path("docker/nas/compose.yaml"),
)


def docker(*args):
    """Return the output of a Docker command, raising on failure."""
    return subprocess.check_output(["docker", *args], text=True).strip()


def quote_dockerfile(value):
    """Quote one Dockerfile environment or label value as a literal."""
    if "\n" in value or "\r" in value:
        raise ValueError("unexpected newline in image metadata")
    escaped = value.replace("\\", "\\\\").replace('"', '\\"').replace("$", "\\$")
    return f'"{escaped}"'


def write_dockerfile(path, config):
    """Restore the runtime configuration lost by exporting the image filesystem."""
    lines = [
        "FROM scratch AS sunshine-console",
        "ARG TAG",
        "ARG SUNSHINE_ENABLE_CONSOLE",
        'ADD ["rootfs.tar.gz", "/"]',
    ]
    for assignment in config.get("Env", []):
        name, value = assignment.split("=", 1)
        lines.append(f"ENV {name}={quote_dockerfile(value)}")
    for name, value in sorted(config["Labels"].items()):
        if name.startswith("org.opencontainers.image."):
            lines.append(f"LABEL {name}={quote_dockerfile(value)}")
    for port in sorted(config.get("ExposedPorts", {})):
        lines.append(f"EXPOSE {port}")
    lines.extend([
        f"USER {config['User']}",
        f"WORKDIR {config['WorkingDir']}",
        f"ENTRYPOINT {json.dumps(config['Entrypoint'])}",
        f"CMD {json.dumps(config['Cmd'])}",
    ])
    health = config["Healthcheck"]
    durations = {"Interval": "interval", "Timeout": "timeout", "StartPeriod": "start-period"}
    options = [f"--{flag}={health[key]}ns" for key, flag in durations.items() if health.get(key)]
    if health.get("Retries"):
        options.append(f"--retries={health['Retries']}")
    lines.append(f"HEALTHCHECK {' '.join(options)} CMD {health['Test'][1]}")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


def export_rootfs(image_id, path):
    """Stream a throwaway container's filesystem to a gzip archive."""
    container = docker("create", "--network", "none", image_id)
    try:
        with path.open("wb") as raw, gzip.GzipFile(fileobj=raw, mode="wb", compresslevel=1, mtime=0) as archive:
            with subprocess.Popen(["docker", "export", container], stdout=subprocess.PIPE) as process:
                try:
                    shutil.copyfileobj(process.stdout, archive, length=1024 * 1024)
                except BaseException:
                    process.kill()
                    raise
                if process.wait() != 0:
                    raise RuntimeError("docker export failed")
    finally:
        docker("rm", container)


def write_checksums(directory):
    """Write a sha256sum-compatible manifest of all deployment files."""
    manifest = directory / "SHA256SUMS"
    checksums = []
    for path in sorted(directory.rglob("*")):
        if path != manifest and path.is_file():
            with path.open("rb") as stream:
                digest = hashlib.file_digest(stream, "sha256").hexdigest()
            checksums.append(f"{digest}  {path.relative_to(directory).as_posix()}")
    manifest.write_text("\n".join(checksums) + "\n", encoding="utf-8", newline="\n")


def package(image, destination):
    """Assemble the package beside the destination and publish it when complete."""
    metadata, = json.loads(docker("image", "inspect", image))
    config = metadata["Config"]
    revision = (config.get("Labels") or {}).get("org.opencontainers.image.revision", "")
    if (metadata["Os"] != "linux" or metadata["Architecture"] != "amd64"
            or not re.fullmatch(r"[0-9a-f]{40}", revision)
            or config.get("Entrypoint") != ["/usr/local/bin/sunshine-console"]
            or config.get("User") != "root"
            or config.get("Healthcheck", {}).get("Test", [None])[0] != "CMD-SHELL"):
        raise ValueError("expected a revision-labeled Linux AMD64 sunshine-console image with its healthcheck")
    version = docker("run", "--rm", "--network", "none", "--user", "1001:1001", "--entrypoint",
                     "/usr/bin/sunshine", metadata["Id"], "--version")
    if revision not in version:
        raise ValueError("the Sunshine binary does not match the image revision label")
    if destination.exists():
        raise FileExistsError(f"destination already exists: {destination}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=f".{destination.name}-", dir=destination.parent) as temporary:
        staging = Path(temporary)
        for file in COMPOSE_FILES:
            (staging / file).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / file, staging / file)
        (staging / ".env").write_text(
            f"SUNSHINE_CONSOLE_IMAGE=sunshine-console:{revision[:8]}\n"
            "SUNSHINE_CONSOLE_DOCKERFILE=Dockerfile.offline\n",
            encoding="utf-8", newline="\n",
        )
        write_dockerfile(staging / "Dockerfile.offline", config)
        export_rootfs(metadata["Id"], staging / "rootfs.tar.gz")
        write_checksums(staging)
        staging.rename(destination)


def main():
    """Parse the local image reference and deployment directory."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", help="revision-labeled image built with target sunshine-console")
    parser.add_argument("output", type=Path, help="new directory for the deployment bundle")
    args = parser.parse_args()
    package(args.image, args.output.resolve())


if __name__ == "__main__":
    main()
