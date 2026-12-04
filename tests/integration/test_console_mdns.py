"""Exercise Console Moonlight discovery from another container on a private bridge."""

import argparse
import ipaddress
import json
from pathlib import Path
import queue
import re
import secrets
import socket
import struct
import subprocess
import sys
import threading
import time


MULTICAST = ("224.0.0.251", 5353)
SERVICE = "_nvstream._tcp.local."
A, PTR, SRV = 1, 12, 33


def dns_name(packet, offset):
    """Decode a DNS name, including compressed labels."""
    labels = []
    end = None
    seen = set()
    while offset < len(packet) and offset not in seen:
        seen.add(offset)
        length = packet[offset]
        offset += 1
        if not length:
            return ".".join(labels).lower() + ".", end if end is not None else offset
        if length & 0xC0 == 0xC0:
            pointer = ((length & 0x3F) << 8) | packet[offset]
            end = offset + 1 if end is None else end
            offset = pointer
        elif length < 64 and offset + length <= len(packet):
            labels.append(packet[offset:offset + length].decode())
            offset += length
        else:
            break
    raise ValueError("Invalid DNS name")


def dns_records(packet):
    """Yield IN answers and additional records from an actual DNS response."""
    _, flags, questions, answers, authority, additional = struct.unpack_from("!6H", packet)
    if flags & 0x800F != 0x8000:
        return
    offset = 12
    for _ in range(questions):
        _, offset = dns_name(packet, offset)
        offset += 4
    for index in range(answers + authority + additional):
        name, offset = dns_name(packet, offset)
        kind, record_class, ttl, size = struct.unpack_from("!HHIH", packet, offset)
        start = offset + 10
        offset = start + size
        if offset > len(packet):
            raise ValueError("Truncated DNS record")
        if answers <= index < answers + authority or record_class & 0x7FFF != 1:
            continue
        if kind == A and size == 4:
            value = socket.inet_ntoa(packet[start:offset])
        elif kind == PTR or kind == SRV and size >= 7:
            target, end = dns_name(packet, start + (6 if kind == SRV else 0))
            if end != offset:
                raise ValueError("Invalid DNS resource data")
            value = (struct.unpack_from("!H", packet, start + 4)[0], target) if kind == SRV else target
        else:
            continue
        yield name, kind, ttl, value


def dns_question(name, kind):
    """Encode one multicast DNS question for the given name and record type."""
    labels = (label.encode() for label in name.rstrip(".").split("."))
    return struct.pack("!6H", 0, 0, 1, 0, 0, 0) + b"".join(bytes([len(label)]) + label for label in labels) + b"\0" + struct.pack("!HH", kind, 1)


class Browser:
    """Browse with a real IPv4 mDNS socket on the test container's bridge interface."""

    def __init__(self):
        interface = socket.inet_aton(socket.gethostbyname(socket.gethostname()))
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
        self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.socket.bind(("", MULTICAST[1]))
        self.socket.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(MULTICAST[0]) + interface)
        self.socket.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, interface)
        self.socket.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 255)

    def receive(self, ip, timeout):
        self.socket.settimeout(timeout)
        try:
            packet, peer = self.socket.recvfrom(65535)
            if peer == (ip, MULTICAST[1]):
                return list(dns_records(packet))
        except (TimeoutError, ValueError, IndexError, struct.error):
            pass
        return []

    def discover(self, ip, port, label, timeout):
        """Require a PTR, matching SRV port, and a target A record from the same peer."""
        self.socket.setblocking(False)
        try:
            while True:
                self.socket.recvfrom(65535)
        except BlockingIOError:
            pass
        records = set()
        deadline = time.monotonic() + timeout
        next_query = 0
        while (now := time.monotonic()) < deadline:
            instances = {value for name, kind, value in records if name == SERVICE and kind == PTR}
            services = {(name, value) for name, kind, value in records if kind == SRV and name in instances}
            for instance, (published_port, target) in services:
                if published_port == port and re.fullmatch(label, instance.removesuffix("." + SERVICE)) and (target, A, ip) in records:
                    return {"instance": instance, "target": target, "port": published_port, "address": ip}
            if now >= next_query:
                questions = {(SERVICE, PTR)}
                questions.update((instance, SRV) for instance in instances)
                questions.update((target, A) for _, (_, target) in services)
                for name, kind in sorted(questions):
                    self.socket.sendto(dns_question(name, kind), MULTICAST)
                next_query = now + 1
            for name, kind, ttl, value in self.receive(ip, min(0.25, deadline - now)):
                record = (name, kind, value)
                if ttl:
                    records.add(record)
                else:
                    records.discard(record)
        raise RuntimeError(f"Missing DNS-SD records from {ip}:{port}: {sorted(records, key=repr)}")

    def goodbye(self, ip, instance, timeout):
        """Wait for withdrawal of the discovered service by its original sender."""
        deadline = time.monotonic() + timeout
        while (now := time.monotonic()) < deadline:
            for name, kind, ttl, value in self.receive(ip, min(0.25, deadline - now)):
                if not ttl and (name, kind, value) == (SERVICE, PTR, instance):
                    return {"withdrawn": instance, "address": ip}
        raise RuntimeError(f"No TTL-zero PTR for {instance} from {ip}")


def emit(result):
    """Flush one JSON response on the probe's control channel."""
    print(json.dumps(result), flush=True)


def probe():
    """Listen inside the client container; the host supplies discovery and shutdown checks."""
    browser = Browser()
    emit({"ready": True})
    for line in sys.stdin:
        try:
            step = json.loads(line)
            if step["action"] == "goodbye":
                emit({"watching": True})
                emit(browser.goodbye(step["ip"], step["instance"], step["timeout"]))
            else:
                emit(browser.discover(step["ip"], step["port"], step["label"], step["timeout"]))
        except (KeyError, ValueError, OSError, RuntimeError) as error:
            emit({"error": str(error)})


def docker(*args, check=True):
    """Run one bounded Docker operation and capture its output."""
    return subprocess.run(["docker", *args], check=check, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=45)


class Client:
    """Drive the independent DNS-SD client over Docker's stdin and stdout."""

    def __init__(self, network, name, image):
        source = Path(__file__).resolve().as_posix()
        self.process = subprocess.Popen(
            ["docker", "run", "--rm", "-i", "--network", network, "--name", name, "--cap-drop", "ALL", "--read-only",
             "--mount", f"type=bind,source={source},target=/probe.py,readonly", "--entrypoint", "python3", image, "-B", "/probe.py", "--probe"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
        )
        self.output = queue.Queue()

        def drain():
            for line in self.process.stdout:
                self.output.put(line)
            self.output.put(None)

        threading.Thread(target=drain, daemon=True).start()

    def send(self, action, timeout, **params):
        """Start a check with an explicit deadline in the probe."""
        self.process.stdin.write(json.dumps({"action": action, "timeout": timeout, **params}) + "\n")
        self.process.stdin.flush()

    def read(self, timeout):
        """Return the next probe result or fail with the reported diagnostic."""
        try:
            line = self.output.get(timeout=timeout)
        except queue.Empty as error:
            raise RuntimeError("The Docker DNS-SD client stopped responding") from error
        if line is None:
            raise RuntimeError("The Docker DNS-SD client exited early")
        try:
            result = json.loads(line)
        except ValueError as error:
            raise RuntimeError(f"The Docker DNS-SD client failed: {line.rstrip()}") from error
        if "error" in result:
            raise RuntimeError(result["error"])
        return result


def require(condition, message):
    """Keep all runtime assertions active independently of Python optimisation."""
    if not condition:
        raise RuntimeError(message)


def live(image, probe_image):
    """Start two DBus-free Sunshine publishers and verify discovery, collision, and withdrawal."""
    token = secrets.token_hex(4)
    network = f"sunshine-mdns-{token}"
    secondary_network = f"{network}-secondary"
    client_name, first_name, second_name = (f"{network}-{side}" for side in ("client", "first", "second"))
    secondary_name = f"{network}-secondary-client"
    label = f"console-discovery-{token}"
    configured_name = label.replace("-", " ")
    first_port, second_port = 48991, 49003
    clients = []
    docker("image", "inspect", image)
    if docker("image", "inspect", probe_image, check=False).returncode:
        docker("pull", probe_image)

    def address_on(name, bridge):
        template = f'{{{{(index .NetworkSettings.Networks "{bridge}").IPAddress}}}}'
        address = docker("inspect", "--format", template, name).stdout.strip()
        return str(ipaddress.IPv4Address(address))

    def start(name, port):
        args = ["run", "--detach", "--name", name, "--network", network, "--no-healthcheck", "--tmpfs",
                "/home/lizard/.config/sunshine:rw,nosuid,nodev,uid=1001,gid=1001,mode=0700"]
        docker(*args, image, "capture=console", "encoder=software", "address_family=ipv4", "upnp=disabled",
               "system_tray=disabled", f"port={port}", f"sunshine_name={configured_name}")
        docker("exec", name, "sh", "-ec", "test ! -S /run/dbus/system_bus_socket && test ! -S /run/avahi-daemon/socket")
        return address_on(name, network)

    def start_client(bridge, name):
        browser = Client(bridge, name, probe_image)
        clients.append(browser)
        require(browser.read(12).get("ready") is True, "DNS-SD client did not start")
        return browser

    try:
        # Docker's internal bridge can filter multicast outside the bridge subnet.
        for bridge in (network, secondary_network):
            docker("network", "create", "--driver", "bridge", "--opt", "com.docker.network.bridge.enable_ip_masquerade=false", bridge)
        client = start_client(network, client_name)
        secondary_client = start_client(secondary_network, secondary_name)
        first_ip = start(first_name, first_port)
        docker("network", "connect", secondary_network, first_name)
        secondary_ip = address_on(first_name, secondary_network)
        client.send("discover", 20, ip=first_ip, port=first_port, label=label)
        first = client.read(25)
        require(first["target"] == f"{label}.local.", "The first published hostname differs from sunshine_name")
        emit({"stage": "discovered", **first})

        secondary_client.send("discover", 20, ip=secondary_ip, port=first_port, label=label)
        secondary = secondary_client.read(25)
        require(secondary == {**first, "address": secondary_ip}, "The second interface did not publish the same service with its own A record")
        emit({"stage": "discovered_on_second_interface", **secondary})

        second_ip = start(second_name, second_port)
        client.send("discover", 20, ip=second_ip, port=second_port, label=rf"{label}-[0-9]+")
        second = client.read(25)
        require(second["target"] == second["instance"].removesuffix("." + SERVICE) + ".local.", "Collision did not update the SRV target")
        emit({"stage": "collision_resolved", **second})

        client.send("goodbye", 15, ip=second_ip, instance=second["instance"])
        require(client.read(4).get("watching") is True, "DNS-SD client did not arm the goodbye listener")
        docker("stop", "--time", "8", second_name)
        stopped = client.read(18)
        require(stopped.get("withdrawn") == second["instance"], "The stopped name was not withdrawn")
        emit({"stage": "service_withdrawn", **stopped})

        client.send("discover", 10, ip=first_ip, port=first_port, label=label)
        require(client.read(15) == first, "Stopping the duplicate affected the original service")
        emit({"stage": "original_still_discoverable", **first})
    except Exception:
        for server in (first_name, second_name):
            logs = docker("logs", "--tail", "35", server, check=False)
            if logs.returncode == 0:
                print(logs.stdout + logs.stderr, file=sys.stderr, end="")
        raise
    finally:
        docker("rm", "--force", client_name, secondary_name, first_name, second_name, check=False)
        for client in clients:
            client.process.stdin.close()
            client.process.wait(timeout=10)
        docker("network", "rm", network, secondary_network, check=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", default="sunshine-console:ci")
    parser.add_argument("--probe-image", default="public.ecr.aws/docker/library/python:3.12-alpine")
    parser.add_argument("--probe", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.probe:
        probe()
    else:
        live(args.image, args.probe_image)


if __name__ == "__main__":
    main()
