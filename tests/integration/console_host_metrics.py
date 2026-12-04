#!/usr/bin/env python3
"""Sample a Sunshine Console host during a Moonlight hardware test. Emit JSON Lines."""

import argparse
import base64
import csv
from datetime import datetime, timezone
import getpass
import http.client
import json
from pathlib import Path
import ssl
import subprocess
import sys
import time


def video_status(host, port, certificate, authorization):
    """@brief Read the authenticated capture status after checking the server's exact public certificate."""
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    # Sunshine generates its own certificate. Match the DER from the deployment before sending credentials.
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    connection = http.client.HTTPSConnection(host, port, context=context, timeout=5)
    try:
        connection.connect()
        if connection.sock.getpeercert(binary_form=True) != certificate:
            raise ValueError("WebUI certificate differs from the supplied PEM file")
        connection.request("GET", "/api/console/media/status", headers={"Authorization": authorization})
        response = connection.getresponse()
        if response.status != 200:
            raise ValueError(f"WebUI returned HTTP {response.status}")
        status = json.load(response)
        if not isinstance(status, dict) or not {"state", "actual", "delivered_fps"} <= status.keys():
            raise ValueError("WebUI response lacks Console capture status")
        return status
    finally:
        connection.close()


def command_output(command):
    """@brief Read one bounded sample from the host's monitoring tool."""
    result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
    if result.returncode:
        raise ValueError(result.stderr.strip() or f"{command[0]} exited with {result.returncode}")
    return result.stdout.strip()


def container_stats(container):
    """@brief Sample CPU and memory as reported by the Docker daemon."""
    stats = json.loads(command_output(["docker", "stats", "--no-stream", "--format", "{{json .}}", "--", container]))
    return {"cpu": stats["CPUPerc"], "memory": stats["MemUsage"]}


def nvidia_stats(device):
    """@brief Read device-wide GPU and encoder utilization. Unsupported counters retain their driver label."""
    fields = ["utilization.gpu", "utilization.encoder", "memory.used"]
    output = command_output([
        "nvidia-smi", f"--id={device}", "--query-gpu=" + ",".join(fields), "--format=csv,noheader,nounits",
    ])
    rows = list(csv.reader(output.splitlines(), skipinitialspace=True))
    if len(rows) != 1 or len(rows[0]) != len(fields):
        raise ValueError("Expected counters for exactly one NVIDIA GPU")
    return dict(zip(("gpu_percent", "encoder_percent", "memory_mib"), rows[0]))


def record(probes, duration, interval, output):
    """@brief Write each observation immediately. Report missing readings and retain later recovery samples."""
    start = time.monotonic()
    complete = True
    while True:
        now = time.monotonic() - start
        row = {"utc": datetime.now(timezone.utc).isoformat(), "elapsed_s": round(now, 3)}
        for name, probe in probes.items():
            try:
                row[name] = probe()
            except (OSError, http.client.HTTPException, ValueError, KeyError, subprocess.TimeoutExpired) as error:
                row[name] = None
                row.setdefault("errors", {})[name] = str(error)
                complete = False
        print(json.dumps(row), file=output, flush=True)
        if now >= duration:
            return complete
        elapsed = time.monotonic() - start
        # Skip deadlines spent inside probes and take a final sample at the end of the run.
        target = min(duration, (int(elapsed // interval) + 1) * interval)
        time.sleep(max(0, start + target - time.monotonic()))


def main():
    """@brief Record a bounded test on the Docker host using its published WebUI and local Docker CLI."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("container", help="Sunshine container name or ID")
    parser.add_argument("--cert", type=Path, required=True, help="public credentials/cacert.pem copied from Sunshine")
    parser.add_argument("--user", required=True, help="WebUI username (password is prompted)")
    parser.add_argument("--host", default="127.0.0.1", help="WebUI host (default: loopback)")
    parser.add_argument("--port", type=int, default=47990)
    parser.add_argument("--duration", type=int, default=3600, help="elapsed seconds (default: 3600)")
    parser.add_argument("--interval", type=int, default=10, help="seconds between samples (default: 10)")
    parser.add_argument("--nvidia-gpu", help="also sample this host NVIDIA GPU index or UUID")
    args = parser.parse_args()
    if args.duration < 0 or args.interval <= 0 or not 1 <= args.port <= 65535:
        parser.error("duration must be nonnegative, interval positive and port in 1..65535")
    try:
        certificate = ssl.PEM_cert_to_DER_cert(args.cert.read_text(encoding="ascii").strip())
        password = getpass.getpass("Sunshine WebUI password: ")
        basic = base64.b64encode(f"{args.user}:{password}".encode()).decode("ascii")
        probes = {
            "capture": lambda: video_status(args.host, args.port, certificate, "Basic " + basic),
            "container": lambda: container_stats(args.container),
        }
        if args.nvidia_gpu is not None:
            probes["nvidia"] = lambda: nvidia_stats(args.nvidia_gpu)
        # Catch configuration and credential errors before starting an hour-long recording.
        for probe in probes.values():
            probe()
        return 0 if record(probes, args.duration, args.interval, sys.stdout) else 1
    except (EOFError, OSError, ValueError, KeyError, http.client.HTTPException, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"Sampling failed: {error}\n")


if __name__ == "__main__":
    sys.exit(main())
