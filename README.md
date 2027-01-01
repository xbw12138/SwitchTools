# SwLink

USB 线或同一 Wi-Fi 连接 Switch(大气层 Atmosphere)与 macOS,实现 **游戏画面+音频串流** 和 **SD 卡文件传输**。

全自研两端,不依赖 SysDVR:

```
┌─────────────── Switch (sysmodule) ───────────────┐        ┌──── macOS ────┐
│ grc:d ──> capture.c ──> stream_server.c ─┐       │  USB   │  swlink 客户端 │
│  H.264 720p / PCM 48kHz                  ├─usb:ds├◄══════►│  SDL2+FFmpeg   │
│ SD 卡 <── fs IPC ── file_server.c ───────┘ 2 接口 │        │  +ImGui       │
│                                          └─TCP───┼◄─Wi-Fi─►│  (net_link)   │
└─────────────────────────────────────────────────┘        └───────────────┘
```

- **接口 0(串流)**:OUT 握手 / IN 复用视频+音频包流(18B 头 + payload)
- **接口 1(文件)**:40B 请求/响应头 + payload,**16 条命令** —— 文件类 9 条
  (PING/LIST/STAT/READ/WRITE/STATFS/MKDIR/DELETE/RENAME) + 自动化/诊断类 7 条
  (KEY 按键注入 / TOUCH 坐标点击 / STICK 摇杆模拟量 / STATE 原子按键+双摇杆 /
  WHO 手柄诊断 / LAUNCH 启动 NRO / EXIT 保留位)
- **无线**:TCP `12345` 复用同一套握手与包格式;UDP `12346` 负责局域网发现;TCP `12347` 是独立的 SD 卡文件通道
- 协议契约见 [protocol/swlink_protocol.h](protocol/swlink_protocol.h),USB VID:PID = `16C0:27DA`

> 只想用、不想看代码?直接看 **[分步使用教程](docs/使用教程.md)**(含"一次成功"检查清单和按现象排错表)。

## 一、Switch 端(sysmodule)构建与安装

需要 devkitPro + libnx:

```sh
# macOS 安装 devkitPro
curl -L https://github.com/devkitPro/pacman/releases/latest/download/devkitpro-pacman-installer.pkg -o dkp.pkg
sudo installer -pkg dkp.pkg -target /
export DEVKITPRO=/opt/devkitpro
sudo dkp-pacman -S switch-dev   # libnx 等

# 构建(输出 swlink.nsp)
cd switch && make
```

安装到 SD 卡:

```
/atmosphere/contents/00FF0000A53B5A57/exefs.nsp      <- 由 swlink.nsp 改名
/atmosphere/contents/00FF0000A53B5A57/flags/boot2.flag  <- 空文件,开机自启
/atmosphere/contents/00FF0000A53B5A57/toolbox.json   <- 复制 switch/toolbox.json
```

**不想编译 sysmodule**:直接下载现成的 SD 包,解压到 SD 卡根目录即可,目录结构已建好:

```sh
curl -LO https://raw.githubusercontent.com/xbw12138/SwitchTools/main/dist/swlink-sysmodule-sd.zip
unzip swlink-sysmodule-sd.zip -d /Volumes/SWITCH    # 换成你的 SD 卡挂载点
```

包里含 `atmosphere/contents/00FF0000A53B5A57/{exefs.nsp,toolbox.json,flags/boot2.flag}`。

**更省事的方式**:Switch 上打开 NXMiniApp 容器 → 应用商店 → **SwLink** → 安装,重启主机即可。
之后商店里出现新版本时,在「更新」页一键升级,不用再拔 SD 卡。

重启主机,或在 Tesla 菜单的 Sysmodules 里启用。

## 二、macOS 客户端构建

```sh
cd mac && ./setup.sh     # 装 brew 依赖(cmake/sdl2/libusb/pkg-config) + 编译内置精简 ffmpeg
open build/SwLink.app    # 双击 App 即可运行,无需命令行
```

> 构建产物是自包含的 `mac/build/SwLink.app`(依赖库与图标已打进包内,已做本地临时签名)。
> 首次打开若被系统拦截,右键 → 打开即可。

**不想编译**:直接下载预编译的 App(macOS arm64 / Apple Silicon,已内置 SDL2 / libusb / ffmpeg):

```sh
curl -LO https://raw.githubusercontent.com/xbw12138/SwitchTools/main/dist/swlink-app-macos.zip
unzip swlink-app-macos.zip
xattr -dr com.apple.quarantine SwLink.app
open SwLink.app
```

> ffmpeg 不通过 Homebrew 安装:旧版 macOS(如 12)上 brew 没有预编译包,源码编译还会
> 连带 Python 等重型依赖。`setup.sh` 会自行下载 ffmpeg 7.1 并只编译 h264 解码器,
> 安装到 `mac/third_party/ffmpeg`(不入库)。依赖装好后日常只需
> `cmake --build build -j`。

## 三、使用

1. Switch 开机(确保 SwLink sysmodule 已启动)
2. 连接方式二选一:
   - **USB**:USB 线连 Mac,点 **USB 连接**
   - **Wi-Fi**:Switch 与 Mac 连同一个 Wi-Fi,点 **无线连接**,选自动发现的设备(或手填 IP)后连接;
     全程无需插线,建议 5GHz
3. 进游戏即出画面和声音;「独立窗口」可把纯画面弹到单独窗口(可缩放到副屏/外接屏),
   打开后主窗口停止渲染画面
4. 「SD 卡文件」页可浏览 SD 卡、多选/递归下载、上传(支持整目录拖入)、新建/重命名/批量删除;
   点表头排序,传输中显示速度、剩余时间并可取消,底部显示 SD 剩余容量。
   **USB 与 Wi-Fi 都支持文件传输**:无线模式会按需另开一条 TCP `12347` 连接,不占串流带宽
5. 把本地文件或文件夹直接拖进窗口,即可上传到当前目录
6. 「NRO 推送」页把本地 `.nro` 经 USB 写入 SD 卡(默认 `switch/`),之后在 Switch 上
   按住 R 启动 hbmenu,进 `switch` 目录点选即可运行

### 命令行(swlink-cli)

图形界面之外还提供一个命令行工具,共用同一套 USB 协议,适合脚本/批量操作:

**免编译直接用**(macOS arm64 / Apple Silicon,已内置 libusb 与 FFmpeg 依赖库,Gatekeeper 首次运行需放行):

```sh
curl -LO https://raw.githubusercontent.com/xbw12138/SwitchTools/main/dist/swlink-cli-macos-universal.zip
unzip swlink-cli-macos-universal.zip -d swlink-cli
xattr -dr com.apple.quarantine swlink-cli
./swlink-cli/cli/swlink-cli ls /switch
```

`swlink-cli` 与 `dist/cli` 内全部 `.dylib` 必须放在同一目录(二进制通过 `@loader_path` 找依赖)。

**从源码构建**:

```sh
cd mac && cmake --build build -j        # 产物:mac/build/swlink-cli
./build/swlink-cli --help
```

全局选项放命令**前**:`--host <IP>` 走局域网(不填则走 USB),`--port <端口>` 改文件通道端口(默认 12347)。

**文件操作**(8 条):

```sh
./build/swlink-cli ls /switch                  # 列目录
./build/swlink-cli get /switch/logs ./logs     # 下载文件;目录则递归下载
./build/swlink-cli put ./payload /switch       # 上传文件或整个目录(递归)
./build/swlink-cli nro ./hbmenu.nro            # 推送到 /switch/hbmenu.nro
./build/swlink-cli launch ./cloud.nro          # 推送并请求设备加载
./build/swlink-cli mkdir /switch/new
./build/swlink-cli rm /switch/old --dir
./build/swlink-cli mv /switch/a /switch/b
./build/swlink-cli df                          # SD 卡容量
```

**自动化操作**(让脚本代替手点 Switch):

```sh
# 常驻服务:注入类命令(key/keydown/keyup/stick/state/touch/who)自动走 Unix socket,
# 省掉每条命令起进程的 ~20ms;没起服务时自动回落直连,写法完全不变
./build/swlink-cli serve --idle 0          # --idle 秒后自动退出,0 不限时
./build/swlink-cli serve --stop            # 停止(退出前自动发一次全部归零)
```

```sh
# 按键注入:注入到前台应用,逗号可组合
./build/swlink-cli key stickl-down              # 左摇杆下推(不截图,导航/推动类界面)
./build/swlink-cli key stickl-left              # 左摇杆左
./build/swlink-cli key down                     # 方向键下(掌机模式无效,见下)
./build/swlink-cli key home                     # Home 主菜单
./build/swlink-cli key capture                  # 截图(同 shot)
./build/swlink-cli key stickl-down,a            # 组合:下推后确认

# 原子状态:一次请求同时写按键掩码 + 双摇杆(绝对快照,不会撕裂)
./build/swlink-cli state a 16000 0          # A + 左摇杆半推右
./build/swlink-cli state a+b 32767 0 0 0    # A+B + 左摇杆推满
./build/swlink-cli state none 0 0           # 全部释放(release-all)

# 串流取帧(先退出 SwLink.app,单客户端限制):默认 JPEG,可按帧率覆盖最新文件
./build/swlink-cli watch --once --out /tmp/frame.jpg
./build/swlink-cli watch --fps 10 --quality 80 --out /tmp/live.jpg
./build/swlink-cli watch --raw --out /tmp/raw.h264   # 原始 H.264 Annex-B

# 坐标点击:x/y 为屏幕物理像素(与截图 1:1)
./build/swlink-cli touch 640 360                # 点屏幕正中
./build/swlink-cli touch 0.5 0.5 --norm         # 归一化写法(乘 1280x720)
./build/swlink-cli touch 640 360 --save ./after.jpg   # 点击后拉回最新截图

# 截图拉回(相册在 emuMMC,不在 SD 卡根)
./build/swlink-cli ls /emuMMC/SD00/Nintendo/Album/2026/12/31
./build/swlink-cli get /emuMMC/SD00/Nintendo/Album/2026/12/31/<名>.jpg ./s.jpg
```

**几个必须知道的点**(详见 [skill 说明](skills/swlink-cli/SKILL.md)):

- **掌机模式下方向键无效**:borealis 把 `HidNpadButton_Up/Down/Left/Right` 映射为
  `None`,导航要用 `stickl-*`
- **摇杆走模拟量**:1.7.0 起 `stickl-*` / `stickr-*` 八个方向只写
  `analog_stick_l/r`,由 HID 自动合成应用侧伪方向键;不再碰 `buttons` 的
  Home/Capture 位,所以左右摇杆都能用且无副作用
- **CLI 与 sysmodule 必须一起升级**:1.7.0 起 `home`/`capture` 改用独立协议位
  (bit24/25),旧版 CLI 配新版 sysmodule 会让 `capture` 变成摇杆下推；1.10.0 的
  `state` 与设备端看门狗也需要同步更新 sysmodule 并重启主机
- **5 秒看门狗**:客户端超过 5 秒没有任何注入命令，设备自动把按键/摇杆归零，防止
  崩溃或断网后角色一直跑；长按要定时刷新
- **`watch` 与 SwLink.app 二选一**:Wi-Fi 串流单客户端，用 `watch` 前先退出 App；
  文件通道 `12347` 与 `serve` 不受影响

> 自动化能力**只有 CLI 入口**,SwLink.app 图形界面没有对应按钮。
> 完整按键表与验证脚本见 [skills/swlink-cli/](skills/swlink-cli/)。

**网页手柄**(演示用,交互全部走 `swlink-cli serve`,纯标准库):

```sh
./build/swlink-cli --host 192.168.31.164 serve --idle 0 &
python3 scripts/pad-cli.py --host 192.168.31.164     # 浏览器自动打开 127.0.0.1:8765
```

摇杆帽本地立刻跟手、按钮按下立刻亮,服务端队列只保留最新一个摇杆值再下发;右上角
显示 `serve/直连 · 队列 N · 上次 xx ms`。它复刻了 App 的丝滑来源:本地立刻反馈 +
后台发送 + 值变了才发 + 旧值丢弃。

> swlink-cli 与 SwLink.app **不能同时占用设备**,使用前先退出 App(USB 接口独占;
> Wi-Fi 下串流 12345 与文件 12347 也都是单客户端)。`dist/cli` 里已自带 CLI 需要的
> FFmpeg 等 dylib,必须与 `swlink-cli` 同目录。

## 四、限制与注意事项

- **只有支持系统录屏(长按截图键)的游戏才能采集**。不支持的游戏和主菜单 `grc:d` 会无限阻塞(无画面,属正常现象)。建议安装 [dvr-patches](https://github.com/exelix11/dvr-patches) 解锁全部游戏
- **不要与 SysDVR 同时运行**:usb:ds 为独占设备,两个 sysmodule 会冲突
- **无线串流**:720p30 码流约 4–10 Mbps,5GHz 稳定;2.4GHz 或信号差时可能掉帧/重连。
  主机会在链路中断后提示断开,重新点连接即可
- **帧率上限 30fps**:画面来自系统录制接口 `grc:d`(固定 720p30 H.264),与传输方式无关
- **无线文件**:SD 卡读写走独立的 TCP `12347`,与串流互不影响;大文件建议优先插线(USB 更快)
- **锁屏/休眠安全**:采集服务延迟到首次客户端连接时才打开,待机时不持有 `grc:d`;
  唤醒后若监听 socket 失效,设备端会自动退避重建(日志 `TCP accept 异常 errno` 后跟
  `TCP 监听` 即自愈),不需要重启主机
- 视频为 grc 硬编 720p H.264,延迟比 RTSP/网络方案略低但不等于零
- 文件传输走文件接口,与串流互不阻塞;大文件按 512KB 分块
- **换另一台 Switch**:固件同为 18.1.0 / 23.0.1 时直接复制 SD 卡上的 3 个文件即可;固件版本不同需按该版本同期 libnx 重编(否则模块静默不加载),详见[教程 2.3 节](docs/使用教程.md)
- 系统版本要求 5.0+(仅实现 usb:ds 新接口)

## 目录结构

```
protocol/swlink_protocol.h   两端唯一协议契约(16 条命令 + 按键位掩码)
switch/                      sysmodule(devkitPro 工程)
  source/usb_link.c          usb:ds 双接口初始化与端点读写
  source/capture.c           grc:d 采集(H.264+PCM,SPS/PPS 注入)
  source/stream_server.c     握手 + 流发送(视频 main 线程,音频独立线程,USB/TCP 共用)
  source/net_server.c        无线接入:TCP 串流监听 / TCP 文件监听 / UDP 设备发现
  source/file_server.c       SD 卡文件服务 + 按键/摇杆/state 注入与 5s 看门狗(hiddbg,原生 fs IPC)
  source/main.c              入口,2MB 静态堆,拉起各线程
  Makefile / swlink.json     构建配置(title id 00FF0000A53B5A57)
mac/                         macOS 客户端(CMake 工程)
  setup.sh                   装 brew 依赖 + 编译内置精简 ffmpeg
  CMakeLists.txt             两个 target:swlink(.app) 与 swlink-cli
  src/link.hpp               传输层抽象接口(StreamClient/FileClient 只依赖它)
  src/usb_link.cpp/.hpp      libusb 连接/握手/端点读写
  src/net_link.cpp/.hpp      Wi-Fi:TCP 连接、局域网发现,复用同一套包协议
  src/stream_client.cpp/.hpp 流拆包线程(USB/TCP 共用,watch 与 App 共用)
  src/h264_decoder.cpp/.hpp  纯 FFmpeg H.264 解码核心(无 SDL 依赖)
  src/video_decoder.cpp/.hpp App 用 SDL 纹理包装(基于 h264_decoder)
  src/jpeg_encoder.cpp/.hpp  CLI watch 用 YUV420P -> JPEG(swscale + MJPEG)
  src/audio_output.cpp/.hpp  SDL 音频队列(积压 0.5s 丢旧,支持静音)
  src/file_client.cpp/.hpp   文件传输协议客户端(含 key/stick/state/touch/launch 封装)
  src/cli.cpp                命令行工具:文件操作 + 注入 + watch 取帧 + NRO 启动
  src/serve.cpp/.hpp         常驻服务:Unix socket 收注入命令,进程内复用 FileClient
  src/main.cpp               ImGui 界面(串流/文件/NRO 推送/帮助 四页)
scripts/pad-cli.py           网页手柄演示:交互全部走 swlink-cli 常驻服务
  macos/Info.plist           App 包元信息
  macos/AppIcon.icns         应用图标
  scripts/bundle_app.sh      把依赖库打进 .app 并做本地签名
skills/swlink-cli/           Agent skill:完整使用教程与能力边界
  SKILL.md                   前置条件、命令表、按键表、已知限制、排错速查
  references/automation.md   按键/触摸实现机制、HDLS 位布局、系统键能力边界
  references/protocol.md     协议细节与关键约束
  references/troubleshooting.md
  scripts/keys-test.sh       27 项按键注入验证(真机跑通)
  scripts/smoke-test.sh      文件传输冒烟测试
dist/                        预编译发行包(sysmodule zip / macOS App / CLI)
```
