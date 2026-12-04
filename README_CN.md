# Sunshine-Console

[English](README.md) | 中文

**Sunshine-Console** 是基于 [Sunshine](https://github.com/LizardByte/Sunshine) 的分支版本，专为无显示器（Headless）Linux 主机上的**游戏主机串流**而设计。它通过 HDMI 采集卡将游戏主机画面与音频串流到 [Moonlight](https://moonlight-stream.org/) 客户端，同时通过 [chiaki-ng](https://github.com/chiaki-ng/chiaki-ng) 以 Remote Play 协议将手柄输入回传给 已配对的 PS5。

## 主要特性

- [x] **无头主机采集串流**：无需显示器或桌面环境，直接采集 HDMI 采集卡视频（V4L2）与 USB/ALSA 音频
- [x] **Remote Play 手柄回传**：通过 `chiaki-ng` 将 Moonlight 客户端的手柄操作回传给局域网内的 PlayStation 主机
- [x] **串流配置方案（Stream Profiles）**：统一保存视频源（采集卡或 Remote Play）、音频输入、采集格式/分辨率/帧率以及关联的 PlayStation 主机
- [x] **硬件编码支持**：支持 NVIDIA NVENC、Intel/AMD VAAPI 硬件编码以及软件编码
- [x] **Web UI 管理**：在浏览器中完成 Moonlight 配对、主机扫描/唤醒以及配置方案的实时切换

> [!NOTE]
> HDMI 采集卡模式兼容各类游戏主机（PS5、PS4 等）。通过 `chiaki-ng` 实现的 Remote Play 手柄回传与 Remote Play 音视频流目前支持 **PS5**；PS4 手柄回传暂未在此分支中实现。

## 架构与配置说明

**Console** 页面分为上下两个核心区域：

1. **Remote Play Hosts (`chiaki-ng`)（主机配对区）**：负责 PlayStation 主机的配对、状态查看、唤醒以及 Remote Play 连接管理。
   - 可参考 [chiaki-ng PSN Account ID 获取指南](https://chiaki-ng.com/psn-account-id-guide/) 进行主机配对；**推荐**直接点击右上角 **Remote Play settings**，导入已经在 `chiaki-ng` 中配对好的 `.ini` 配置文件。
   - 支持查看主机当前在线/待机状态，并直接执行唤醒与连接操作。
2. **Stream Profiles（串流配置区）**：负责管理具体的音视频与手柄控制组合方案。
   - 在配置方案中选择用于手柄控制回传的 **PlayStation connection**（Remote Play 主机）。
   - 选择 **Video source（视频来源）**：优先使用 HDMI **Capture card（采集卡）**，也可选择 **Remote Play** 中继画面（不建议中继，延迟和画质不如采集卡直采）。
   - 选择 **Audio source（音频来源）**：通常选择采集卡对应的 HDMI/USB 音频输入设备。

![Console 页面展示 PS5 主机以及独立的 HDMI 与 Remote Play 配置方案](docs/images/consoles.png)

![配置编辑器展示采集格式、分辨率、帧率、音频设备及 PS5 手柄设置](docs/images/console-profile.png)

### 使用与实时调优

- 通过 Moonlight 连接进入 **Desktop** 后，可使用手柄直接选择要启动的 Profile；也可以提前在 **Applications** 中配置好对应入口，一键打开指定 Profile 的串流。
- 串流运行过程中可直接编辑 Profile 的采集输入参数（像素格式、分辨率、帧率等）并**实时生效**，方便直接测试并找出采集卡延迟最低、画质最佳的参数组合。

## 部署说明（Linux AMD64）

预构建容器镜像地址：

```text
ghcr.io/samnyan/sunshine-console:console
```

### 方式一：使用仓库内 Docker Compose

在仓库根目录下直接通过 Docker Compose 启动已发布的镜像：

```sh
docker compose -f docker/nas/compose.yaml up -d
```

如需使用 NVIDIA NVENC 硬件编码（需先安装 NVIDIA Container Toolkit），请使用 [docker/nas/nvidia/compose.yaml](docker/nas/nvidia/compose.yaml)：

```sh
docker compose -f docker/nas/nvidia/compose.yaml up -d
```

### 方式二：独立 `compose.yaml` 部署

如果不克隆仓库，也可以直接使用镜像 `ghcr.io/samnyan/sunshine-console:console` 创建 `compose.yaml` 部署：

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
      - 'c 81:* rw'   # V4L2 采集卡设备
      - 'c 116:* rw'  # ALSA 音频设备
      - 'c 226:* rw'  # DRM 渲染节点 (VAAPI)
    volumes:
      - sunshine-config:/home/lizard/.config/sunshine
      - /dev:/dev/console-host:ro
      - /etc/group:/run/console-host-group:ro

volumes:
  sunshine-config:
```

> [!TIP]
> 在独立 Compose 配置中使用 NVIDIA GPU 时，可添加 `gpus: all`（或 `runtime: nvidia`）、环境变量 `NVIDIA_VISIBLE_DEVICES=all` 与 `NVIDIA_DRIVER_CAPABILITIES=compute,video,utility`，并将启动命令设为 `command: ["capture=console", "encoder=nvenc"]`。

## 快速开始

1. 启动容器后，在浏览器中访问 `https://<host-ip>:47990`。
2. 完成 Web UI 初始设置，并在 **PIN** 页面配对你的 Moonlight 客户端。
3. 进入 **Console** 页面扫描或手动添加 PlayStation 主机，然后创建串流配置方案（选择采集卡、音频输入以及要回传手柄的 PlayStation 主机）。
4. 在 Moonlight 中启动串流即可开始游玩。

## 相关文档与开源协议

- [上游 Sunshine 文档](https://docs.lizardbyte.dev/projects/sunshine/latest/)
- [chiaki-ng](https://github.com/chiaki-ng/chiaki-ng)
- [GPLv3 开源协议](LICENSE)
