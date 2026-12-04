# Sunshine-Console

English | [中文](README_CN.md)

**Sunshine-Console** is a fork of [Sunshine](https://github.com/LizardByte/Sunshine) designed for **console game streaming** on a headless Linux host. It streams video and audio from an HDMI capture card to [Moonlight](https://moonlight-stream.org/) clients while forwarding controller input back to a paired PS5 over Remote Play via [chiaki-ng](https://github.com/chiaki-ng/chiaki-ng).

## Major Features

- [x] **Headless Console Capture**: Stream HDMI capture card video (V4L2) and USB/ALSA audio without a monitor or desktop session
- [x] **Remote Play Controller Forwarding**: Send Moonlight controller input back to PlayStation over LAN Remote Play via `chiaki-ng`
- [x] **Stream Profiles**: Save video source (Capture card or Remote Play), audio input, capture format/resolution/frame rate, and PlayStation target together
- [x] **Hardware Encoding**: Supports NVIDIA NVENC, Intel/AMD VAAPI, and software encoding
- [x] **Web UI Management**: Pair Moonlight clients, register/wake consoles, and switch stream profiles live from your browser

> [!NOTE]
> HDMI capture works with any console (PS5, PS4, etc.). Remote Play controller forwarding and Remote Play streaming via `chiaki-ng` currently support **PS5**; PS4 controller forwarding is not yet implemented in this fork.

## Configuration & Architecture

The **Console** page is split into two main areas:

1. **Remote Play Hosts (`chiaki-ng`)** — Manages PlayStation pairing, device status, wake-up, and Remote Play connections:
   - Pair your PlayStation by following the [chiaki-ng PSN Account ID Guide](https://chiaki-ng.com/psn-account-id-guide/), or **recommended**: open **Remote Play settings** and import an existing paired `chiaki-ng` `.ini` config file directly.
   - Check live console status, wake consoles from Rest Mode, and connect or disconnect sessions.
2. **Stream Profiles** — Manages video, audio, and controller routing presets:
   - Select which **PlayStation connection** receives controller input over Remote Play.
   - Choose the **Video source**: HDMI **Capture card** (recommended) or **Remote Play** relay (not recommended unless no capture card is available).
   - Choose the **Audio source**: typically the HDMI capture card's USB/ALSA audio device.

![The Console page showing a PS5 host and separate HDMI and Remote Play profiles](docs/images/consoles.png)

![Profile editor with capture format, resolution, frame rate, audio device, and PS5 controller settings](docs/images/console-profile.png)

### Launching & Live Tuning

- Connect to **Desktop** from Moonlight and select a Profile using your controller, or pre-create entries in **Applications** to launch directly into a specific Profile.
- Profile input settings (pixel format, resolution, frame rate, etc.) can be edited **while streaming** and take effect immediately, making it easy to test and find the best capture card settings for lowest latency and image quality.

## Deployment (Linux AMD64)

Published container image:

```text
ghcr.io/samnyan/sunshine-console:console
```

### Option 1: Repository Docker Compose

From the repository root, start the published image with Docker Compose:

```sh
docker compose -f docker/nas/compose.yaml up -d
```

For NVIDIA NVENC, use [docker/nas/nvidia/compose.yaml](docker/nas/nvidia/compose.yaml) with the NVIDIA Container Toolkit:

```sh
docker compose -f docker/nas/nvidia/compose.yaml up -d
```

### Option 2: Standalone `compose.yaml`

You can deploy directly without cloning the repository using `ghcr.io/samnyan/sunshine-console:console`:

```yaml
services:
  sunshine-console:
    image: ghcr.io/samnyan/sunshine-console:console
    container_name: sunshine-console
    network_mode: host
    restart: unless-stopped
    command: ["capture=console"]
    cap_drop: [ALL]
    cap_add: [SETUID, SETGID, SETPCAP]
    security_opt:
      - no-new-privileges:true
    device_cgroup_rules:
      - 'c 81:* rw'   # V4L2 capture cards
      - 'c 116:* rw'  # ALSA audio devices
      - 'c 226:* rw'  # DRM render nodes (VAAPI)
    volumes:
      - sunshine-config:/home/lizard/.config/sunshine
      - /dev:/dev/console-host:ro
      - /etc/group:/run/console-host-group:ro

volumes:
  sunshine-config:
```

> [!TIP]
> For NVIDIA GPUs in a standalone Compose file, set `gpus: all` (or `runtime: nvidia`), `NVIDIA_VISIBLE_DEVICES=all`, `NVIDIA_DRIVER_CAPABILITIES=compute,video,utility`, and `command: ["capture=console", "encoder=nvenc"]`.

## Quick Start

1. Start the container and open `https://<host-ip>:47990`.
2. Finish the Web UI setup and pair your Moonlight client on the **PIN** page.
3. Open the **Console** page to register your PlayStation and create a stream profile (capture card, audio input, and PlayStation connection).
4. Start streaming from Moonlight.

## References & License

- [Upstream Sunshine Documentation](https://docs.lizardbyte.dev/projects/sunshine/latest/)
- [chiaki-ng](https://github.com/chiaki-ng/chiaki-ng)
- [GPLv3 License](LICENSE)
