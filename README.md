<div align="center">

# SwLink

**一条命令连上 Switch：SD 卡读写 · 按键注入 · 截屏取帧 · 720p 串流**

![switch](https://img.shields.io/badge/Switch-Atmosphere-3b82f6?style=flat-square)
![macos](https://img.shields.io/badge/macOS-swlink--cli%20%2B%20SwLink.app-22d3ee?style=flat-square)
![protocol](https://img.shields.io/badge/protocol-v01-a78bfa?style=flat-square)
![version](https://img.shields.io/badge/swlink--cli-1.10.0-34d399?style=flat-square)

</div>

USB 线或同一 Wi-Fi，连接 Switch（大气层 Atmosphere）与 macOS。sysmodule、CLI、图形客户端**全自研**，不依赖 SysDVR。
核心能力全部收在 **`swlink-cli`** 一条命令里 —— 文件、按键、摇杆、触摸、取帧，适合脚本与 Agent 驱动 Switch。

![架构总览](docs/images/architecture.png)

## 快速开始

**1. 装设备端** —— 最省事：Switch 上打开 NXMiniApp 容器 → 应用商店 → **SwLink** → 安装 → 重启主机（以后商店一键升级）。
手动装：下载 [sysmodule SD 包](https://raw.githubusercontent.com/xbw12138/SwitchTools/main/dist/swlink-sysmodule-sd.zip)，解压到 SD 卡根目录即可（含 `exefs.nsp` / `toolbox.json` / `flags/boot2.flag`，title id `00FF0000A53B5A57`）。

**2. 拿 CLI**（macOS arm64，已内置 FFmpeg / libusb，无需编译）：

```sh
curl -LO https://raw.githubusercontent.com/xbw12138/SwitchTools/main/dist/swlink-cli-macos-universal.zip
unzip swlink-cli-macos-universal.zip -d swlink-cli
xattr -dr com.apple.quarantine swlink-cli
./swlink-cli/cli/swlink-cli ls /switch
```

**3. 连接** —— 默认走 USB；加 `--host <IP>` 走局域网（全局选项放**命令前**）。`dist/cli` 里全部 `.dylib` 必须与 `swlink-cli` 同目录。

> 想一步步来、或遇到连不上？看 **[分步使用教程](docs/使用教程.md)**（含「一次成功」检查清单与按现象排错表）。

## 通道一览

| 通道 | 传输 | 用途 |
| --- | --- | --- |
| 串流 | USB 接口 0 · Wi-Fi TCP `12345` | 720p30 H.264 + PCM 48k，18B 头 + 负载 |
| 文件 | USB 接口 1 · Wi-Fi TCP `12347` | 9 条文件命令，独立通道不占串流带宽 |
| 自动化 | 同 USB 接口 1 / TCP `12347` | key · state · touch · who + 5s 看门狗 |
| 发现 | UDP `12346` | 局域网自动发现设备（USB VID:PID `16C0:27DA`） |

协议契约见 [protocol/swlink_protocol.h](protocol/swlink_protocol.h)。

## CLI 命令

### 文件 / NRO

```sh
swlink-cli ls /switch
swlink-cli get /switch/logs ./logs     # 目录则递归下载
swlink-cli put ./payload /switch       # 文件或整个目录递归上传
swlink-cli nro ./hbmenu.nro            # 推送到 /switch/hbmenu.nro
swlink-cli launch ./cloud.nro          # 推送并请求设备加载（进 hbmenu 启动）
swlink-cli mkdir /switch/new
swlink-cli rm /switch/old --dir
swlink-cli mv /switch/a /switch/b
swlink-cli df                          # SD 卡容量
```

### 自动化注入

```sh
swlink-cli serve --idle 0 &            # 常驻服务（Unix socket）：注入命令自动走它，省掉每条命令起进程

swlink-cli key stickl-down             # 单个按键；逗号=分步  key down,a；加号=同时  key l+r
swlink-cli keydown stickl-right        # 长按（配 keyup 释放）
swlink-cli state a 16000 0             # 原子状态：按键掩码 + 双摇杆，绝对快照
swlink-cli state none 0 0              # 全部释放
swlink-cli stick 16000 0               # 摇杆模拟量 −32767..32767
swlink-cli touch 640 360               # 坐标点击（--save 顺便拉回截图；--norm 用 0-1）
swlink-cli act "down,a,stickl-right"   # 脚本顺序执行
swlink-cli auto "hold:stickl-right, a, wait:300" --for 10
swlink-cli who                         # 手柄诊断：注入成功但应用无反应时查它
```

### 取帧 watch

```sh
swlink-cli watch --once --out /tmp/frame.jpg               # 抓一帧 JPEG
swlink-cli watch --fps 10 --quality 80 --out /tmp/live.jpg # 按帧率原子覆盖最新帧
swlink-cli watch --raw --out /tmp/raw.h264                 # H.264 Annex-B 原始流
```

![watch 管线](docs/images/watch-pipeline.png)

### 组合用法：watch + serve 的自动化闭环

> 取帧（`watch`）与注入（`serve` / `key` / `state` / `touch`）是 SwLink 的两端；中间「决策」由你的脚本 / LLM 完成，不属于项目本身。

![组合用法](docs/images/automation-loop.png)

```sh
# 网页手柄演示（浏览器操作，交互全部走 serve，纯标准库）
swlink-cli --host 192.168.31.164 serve --idle 0 &
python3 scripts/pad-cli.py --host 192.168.31.164     # 自动打开 127.0.0.1:8765
```

**几个必须知道的点**（完整按键表与机制见 [skills/swlink-cli](skills/swlink-cli/SKILL.md)）：

- **掌机模式方向键无效**：borealis 把方向键映射为 None，导航用 `stickl-*`
- **`watch` 与 SwLink.app 二选一**：串流 `12345` 单客户端；文件通道 `12347` 与 `serve` 不受影响
- **CLI 与 sysmodule 要一起升级**：1.7.0 起 `home`/`capture` 用新协议位；1.10.0 的 `state` 与看门狗在 sysmodule 里（需重装并重启主机）
- **5 秒看门狗**：超过 5 秒没有任何注入命令，设备自动把按键/摇杆归零
- 自动化能力**只有 CLI 入口**，SwLink.app 没有对应按钮

## SwLink.app（macOS 图形客户端）

同一个 sysmodule、同一套协议，图形界面专做两件事：

- **串流**：USB / Wi-Fi，720p30 画面 + 音频；「独立窗口」可把纯画面弹到副屏/外接屏
- **SD 卡文件**：浏览 / 拖拽上传 / 多选递归下载 / 排序 / 取消传输 / 容量；另有 **NRO 推送**页

```sh
curl -LO https://raw.githubusercontent.com/xbw12138/SwitchTools/main/dist/swlink-app-macos.zip
unzip swlink-app-macos.zip && xattr -dr com.apple.quarantine SwLink.app && open SwLink.app
```

> swlink-cli 与 SwLink.app **不能同时占用设备**（USB 接口独占；Wi-Fi 串流单客户端）。

## 限制与注意

- **只有支持系统录屏（长按截图键）的游戏才能采集**；主菜单与不支持录屏的游戏无画面（属正常）。装 [dvr-patches](https://github.com/exelix11/dvr-patches) 可解锁全部游戏；hbmenu 需按住 R 以 title takeover 进、且被覆盖的游戏本身支持录屏
- **不要与 SysDVR 同时运行**：两者都独占 `usb:ds`
- 帧率上限 30fps（画面来自 `grc:d` 720p30 硬编，与传输方式无关）；无线串流 5GHz 稳定（4–10 Mbps）
- 锁屏/休眠安全：采集服务延迟到首次连接才打开；唤醒后监听自愈，无需重启主机
- 系统 5.0+（仅实现 `usb:ds` 新接口）；已验证固件 18.1.0 / 23.0.1，换固件需同版本 libnx 重编（见[教程 2.3 节](docs/使用教程.md)）

<details>
<summary><b>从源码构建 & 目录结构</b></summary>

**sysmodule**（devkitPro + libnx）：

```sh
curl -L https://github.com/devkitPro/pacman/releases/latest/download/devkitpro-pacman-installer.pkg -o dkp.pkg
sudo installer -pkg dkp.pkg -target / && export DEVKITPRO=/opt/devkitpro
sudo dkp-pacman -S switch-dev
cd switch && make        # 输出 swlink.nsp → 改名 exefs.nsp 放进 /atmosphere/contents/00FF0000A53B5A57/
```

**macOS 客户端 / CLI**：

```sh
cd mac && ./setup.sh     # brew 依赖 + 编译内置精简 ffmpeg（仅 h264 解码）
open build/SwLink.app    # 或 cmake --build build -j 后跑 build/swlink-cli
```

**目录结构**：

```
protocol/swlink_protocol.h   两端唯一协议契约（16 条命令 + 按键位掩码）
switch/                      sysmodule：usb_link / capture / stream_server / net_server / file_server
mac/src/                     mac 客户端与 CLI：link（usb/net）/ stream_client / h264_decoder /
                             jpeg_encoder / audio_output / file_client / cli.cpp / serve.cpp / main.cpp
skills/swlink-cli/           Agent skill：命令表、按键表、机制与排错（含验证脚本）
docs/                        分步使用教程、架构图源文件与配图
scripts/pad-cli.py           网页手柄演示
dist/                        预编译发行包（sysmodule / App / CLI）
```

</details>
