---
name: swlink-cli
description: 通过 USB 或局域网读写 Switch SD 卡的命令行工具 swlink-cli 的使用教程，含设备端安装（商店一键装或手动装 sysmodule）、上传下载、目录递归传输、NRO 推送、按键/摇杆/原子状态注入自动化、串流取帧 watch（JPEG/原始流）、NRO 自动启动、Wi-Fi 串流与 USB 排障。当需要命令行批量操作 Switch SD 卡文件、推送 NRO、脚本或 AI 驱动 Switch 界面（按键注入/取画面/自动启动）、安装 SwLink sysmodule 或排查 16C0:27DA 连接问题时使用。
---

# swlink-cli 使用教程

`swlink-cli` 与 SwLink.app 共用同一套字节协议，默认通过 USB 读写 Switch 的 SD 卡，也可以加 `--host <IP>` 走局域网文件通道（TCP 12347），无需进入 hbmenu。

除了文件传输，1.5.0 起还能**注入按键**与**启动 NRO**，1.6.0 起支持**坐标点击**，
1.7.0 修复了**摇杆方向与 Home/截图撞位**，1.8.0 补齐**长按、组合键、分步、摇杆模拟量
与脚本**，并新增 **`who` 诊断**，1.9.0 新增**常驻服务 `serve`**（注入类命令自动走
Unix socket，省掉每条命令起进程的开销，并有配套的网页手柄 `scripts/pad-cli.py`），
1.10.0 新增**串流取帧 `watch`**（JPEG 最新帧 / H.264 原始流）、**原子状态 `state`**
（一次请求同时写按键掩码与双摇杆）与设备端 **5 秒无输入看门狗**（客户端崩溃自动归零）。
按键注入与坐标点击是 Switch 应用自动化测试的基础。

配套资源（与本文件同目录；仓库内位于 `skills/swlink-cli/`）：

- `scripts/smoke-test.sh` — 一键冒烟测试
- `scripts/keys-test.sh` — 27 项按键注入验证（24 个按键 + home/capture/shot 系统键名）
- `references/protocol.md` — USB 文件协议与固件实现约束
- `references/troubleshooting.md` — 完整排障手册
- `references/automation.md` — 按键/触摸实现机制与能力边界

## 前置条件

1. 设备端已部署 SwLink sysmodule（title id `00FF0000A53B5A57`，`/atmosphere/contents/00FF0000A53B5A57/exefs.nsp`），且主机已开机
   - 最省事：Switch 上打开 NXMiniApp 容器 → 应用商店 → **SwLink** → 安装 → 重启主机；之后可一键升级
   - 手动装：解压 `dist/swlink-sysmodule-sd.zip` 到 SD 卡根目录（含 `exefs.nsp`、`toolbox.json`、`flags/boot2.flag`）
   - 当前版本 **1.10.0**：新增原子 `state` 命令、key/stick 状态合并与 5 秒看门狗；1.9.0 新增常驻服务 `serve`；1.8.0 新增长按/脚本/`who`；1.7.0 摇杆八方向改走模拟量、不再与 Home/截图撞位；1.6.0 新增 `touch`；1.5.0 新增 `key`/`launch`；1.2.0 起支持局域网文件通道
   - **1.10.0 的 `state` 与看门狗在 sysmodule 里，需重新安装并重启主机才生效**；旧版 sysmodule 收到 `state` 会返回 `设备错误 2`（BAD_REQUEST）
   - **1.7.0 起 CLI 与 sysmodule 必须一起升级**：协议里的 `home`/`capture` 改用独立高位（bit24/25），旧版 CLI 的 `capture` 发给新版 sysmodule 会被当成摇杆下推
2. USB-C **数据线**直插 Mac 机身口，不经过 hub / 扩展坞 / 显示器
3. Switch 屏幕亮着、未休眠
4. **SwLink.app 必须已退出**——USB 接口独占，App 在运行会报 `claim_interface: Access denied`

连接自检：

```sh
system_profiler SPUSBDataType | grep -A6 SwLink
```

应看到 `SwLink Switch`、`Vendor ID: 0x16c0`、`Product ID: 0x27da`、`Serial Number: swlink-01`。

## Wi-Fi 与 USB 的分工

- **Wi-Fi 串流**：SwLink.app 里点「无线连接」，走 TCP `12345`（UDP `12346` 自动发现），
  Switch 与 Mac 需在同一局域网，推荐 5GHz
- **Wi-Fi 文件**：1.2.0 起设备端多监听一个 TCP `12347`，App 的文件页会按需另开连接，
  与串流互不干扰；大文件仍建议插 USB
- **CLI 支持两种传输**：默认走 USB；加 `--host <IP>` 走局域网文件通道（TCP `12347`），
  例如 `swlink-cli --host 192.168.31.164 ls /switch`；文件端口可用 `--port` 覆盖
- 串流会话与文件接口互不阻塞，但同一个 USB 设备不能被 App 和 CLI 同时占用

## 构建

```sh
cd mac
cmake -S . -B build
cmake --build build -j4          # 产物: mac/build/swlink-cli
```

只编 CLI 可加 `--target swlink-cli`。项目已内置 imgui 源码，构建不需要联网。

sysmodule 侧改动后需要重新构建并**重启主机**：

```sh
cd switch && make                # 产物: switch/swlink.nsp
```

## 文件命令

```sh
./mac/build/swlink-cli [--host <IP>] [--port <文件端口>] <命令> [参数]
```

| 命令 | 说明 |
|---|---|
| `ls [路径]` | 列出目录，默认 `/` |
| `get <远端> <本地>` | 下载文件；远端是目录时递归下载到本地目录 |
| `put <本地> [远端目录或路径]` | 上传文件或目录（递归）。目标是**已存在目录**才拼本地文件名，否则当作完整目标路径 |
| `nro <本地.nro> [远端路径]` | 写入 NRO，默认 `switch/<文件名>` |
| `mkdir <远端目录>` | 建目录，已存在视为成功 |
| `rm <远端> [--dir]` | 删除文件；`--dir` 递归删除目录 |
| `mv <远端旧> <远端新>` | 重命名/移动 |
| `df` | 显示 SD 卡总容量与可用空间 |

退出码 `0` 成功，`1` 失败；进度条输出到 stderr，结果输出到 stdout。

## 自动化命令

| 命令 | 说明 |
|---|---|
| `key <按键>[,<按键>…]` | 注入按键到前台应用。加号 = 同时按（`key l+r`），逗号 = 分步按（`key down,a`） |
| `keydown <按键>` / `keyup <按键>` | 持续按住 / 释放。打游戏要移动或开火时用，`key` 的脉冲放不住 |
| `stick <lx> <ly> [rx] [ry]` | 摇杆模拟量，各分量 `-32767..32767`。八方向名写死满量程，**轻推慢走要走这个** |
| `state <按键串\|none> [lx ly [rx ry]]` | 原子控制器状态：一次请求写入按键掩码 + 双摇杆（绝对快照）。`none 0 0` 即全部释放，详见下文 |
| `watch [--raw] [--fps N] [--quality N] [--once] [--out 路径]` | 接收串流视频：默认输出 JPEG 最新帧，`--raw` 输出 H.264 原始流，详见下文 |
| `act <按键脚本>` | 按顺序走一遍脚本就退出（不循环） |
| `auto <按键脚本>` | 循环下发脚本，直到 `--for <秒>` 或 Ctrl-C |
| `touch <x> <y>` | 注入坐标点击（默认屏幕物理像素；`--norm` 当 0-1 归一化值；`--save <路径>` 点击后拉回截图） |
| `who` | 枚举系统认到的手柄：每个的 `buttons`、两个摇杆、`deviceType` 与 `interfaceType` |
| `launch <本地.nro> [参数]` | 推送 NRO 并请求设备加载。**实测 `envSetNextLoad` 返回 `0x1159`**，推送有效但启动仍需进 hbmenu —— 详见 `references/automation.md` |

以上**只走文件通道，不开串流** —— 按键与画面完全解耦，可以在画面没连的时候注入。

### 常驻服务：`serve`（1.9.0）

每条 CLI 命令都要起一个进程（动态链接 + 初始化约 20ms）。交互式使用（拖摇杆、
连点按键）时这个开销会让手感发黏。`serve` 把这些命令交给一个常驻进程：

```sh
# 终端 A:起常驻服务。--idle 秒数后无请求自动退出;--idle 0 表示不限时
$CLI serve --idle 0

# 终端 B:之后所有命令写法完全不变
$CLI key a            # 输出与直连一模一样,只是不再起进程
$CLI stick 16000 0
$CLI who

$CLI serve --stop     # 停止
```

工作原理与稳定性要点：

- **注入类命令自动路由**：`key` / `keydown` / `keyup` / `stick` / `state` / `touch` / `who`
  启动时先探测 `/tmp/swlink-<uid>-<目标>.sock`（目标是 `usb` 或 `host[:port]`），
  连得上就走常驻服务，连不上就**自动回落直连**——没起服务也能用，只是慢约 20ms
- **不常驻设备连接**：设备端文件服务一次只服务一个客户端（`net_server.c` 顺序
  `accept`），常驻握着会把 App 和其它 CLI 命令全挡住。所以 `serve` 每条请求自己
  开一次设备 link、用完立刻关——对外独占时长和一条普通 CLI 命令相同
- 服务内用一把互斥锁串行执行（设备本来也只能一次服务一个请求）
- 空闲超时（默认 300s）自动退出；`serve --stop` 主动停；已有实例时再启动会拒绝
  而不会抢；死 socket 自动清理重建
- **退出前自动归零**：`serve` 被 Ctrl-C / `--stop` / 空闲退出前会尽力发一次
  `state none 0 0 0 0`，即使正按着键或推着摇杆也会松开（设备端 5 秒看门狗再兜一层底）
- `serve` 本身只是本机进程，不要求改设备端；但 `state` 与看门狗属于 **1.10.0
  sysmodule**，旧 sysmodule 仍只能用 `key/keydown/keyup/stick/touch/who`

### 网页手柄：`scripts/pad-cli.py`

仓库里带一个演示用网页手柄（[scripts/pad-cli.py](../scripts/pad-cli.py)，纯标准库）：

```sh
swlink-cli --host 192.168.31.164 serve --idle 0     # 先起常驻服务(推荐)
python3 scripts/pad-cli.py --host 192.168.31.164    # 浏览器自动打开 127.0.0.1:8765
```

每个交互都发给 `swlink-cli serve`：摇杆帽本地立刻跟手、按钮按下立刻亮，
服务端队列**只保留最新一个摇杆值**（旧值丢弃）再用 `stick` 发出。右上角显示
`serve/直连 · 队列 N · 上次 xx ms`。它说明了为什么 App 手感丝滑：本地立刻反馈 +
后台发送 + 值变了才发 + 旧值丢弃。没起 `serve` 时它会回落到「每次起一个 CLI 进程」。

### 串流取帧：`watch`（1.10.0）

`watch` 走串流通道（TCP `12345` / USB 串流接口），把画面交出来给脚本或 AI 用：

```sh
# 单张截图：拿到第一帧就退出（真机实测约 200ms 出 1280x720 JPEG）
$CLI watch --once --out /tmp/frame.jpg

# 连续最新帧：原子覆盖同一个文件（先写 .tmp 再 rename，读方不会看到半张图）
$CLI watch --fps 10 --quality 80 --out /tmp/live.jpg

# 写到 stdout：连续模式为 [u32 小端长度][JPEG] 帧；--once 为单张 JPEG 原字节
$CLI watch --fps 10 > /tmp/frames.bin

# 原始流：不解码，直接输出 H.264 Annex-B，可接 ffmpeg 等外部解码
$CLI watch --raw --out /tmp/raw.h264
```

- `--fps N`：最高出帧率（默认 10），**有新解码帧才输出**，不重复发旧帧
- `--quality N`：JPEG 质量 1-100（默认 80）
- `--out 路径`：JPEG 模式下原子覆盖该文件；不给或 `-` 则写 stdout
- `--once`：拿到第一帧就退出，适合做单次视觉断言
- `--raw`：只复用 `StreamClient` 收 H.264 NAL，不做解码

**单客户端限制**：设备端 Wi-Fi 串流同一时刻只允许一个客户端，所以 `watch` 运行时
**SwLink.app 必须先退出**；反过来 App 开着时 `watch` 和 CLI 文件命令都会在握手阶段
`连接断开`。`serve`/文件通道是另一条 TCP `12347`，与 `watch` 可以同时用。
（实际现象与排查：`watch` 报 `等待 HELLO 时连接断开` 先 `pgrep -fl SwLink.app`。）

### 原子状态 `state` 与 5 秒看门狗（1.10.0）

分开发 `key` / `stick` 是两条请求，中间会有几十毫秒错位；而且 1.10.0 之前设备端
`handleStick` 会清掉 buttons、`handleKey` 会重算摇杆，两者互相覆盖。`state` 一次
请求写入完整快照：

```sh
$CLI state a 16000 0          # 按着 A + 左摇杆半推右（同一帧生效）
$CLI state a+b 32767 0 0 0    # A+B + 左摇杆推满
$CLI state none 0 0           # 全部释放（release-all）
```

- 按键串用 `+` 组合，`none` / `-` / `0` 表示不按键；摇杆分量可省略（0 个或 2 个或 4 个）
- `keys=0` 且四轴全 0 就是全部释放；请求会清掉未决的 250ms 脉冲，以最新快照为准
- **1.10.0 起 `key` / `stick` 也保留另一半状态**：`keydown a` 后再 `stick 16000 0`
  不会把 A 清掉；`keyup a` 也不会把摇杆归零
- **看门狗**：设备端 5 秒内没收到任何注入命令（`key/keydown/keyup/stick/state`），
  自动把按键与摇杆全部归零并写日志 `看门狗: 5 秒无输入,已归零`。客户端被
  `kill -9`、断网、崩溃都不会让角色一直跑下去
- 因此持续超过 5 秒的 `keydown` / `state` 需要定时重发（例如 1-2 秒刷一次）维持；
  `serve` 停止时也会主动发一次 `state none 0 0 0 0` 归零

### 按键脚本语法

`act` 与 `auto` 共用一套语法，逗号分隔：

| 写法 | 含义 |
|---|---|
| `<键>` | 脉冲按一下（设备端 250ms 自动放） |
| `hold:<键>` | 持续按住 |
| `rel:<键>` | 释放 |
| `wait:<毫秒>` | 纯等待 |
| `stick:lx×ly` | 摇杆模拟量。分量用 `x` 分隔——逗号已是脚本项分隔符 |

`hold:stick:` 可以叠加，同时表达「持续按住」与「推摇杆」：

```sh
$CLI act "hold:stick:16000x0, a, wait:400"    # 轻推右走 + 确认
$CLI auto "hold:stickl-right, wait:800" --for 10
```

CLI 与 App 共用同一份解析（`mac/src/script.cpp`），语法不会分叉。

### who：注入成功但应用没反应时先查它

```sh
$CLI who
系统认到 3 个手柄:
  [0] buttons=0x0 L(0,0) R(0,0) deviceType=2 iface=2   # JoyLeft2 + Rail  = 真手柄
  [1] buttons=0x0 L(0,0) R(0,0) deviceType=1 iface=2   # JoyRight1 + Rail = 真手柄
  [2] buttons=0x400000 L(32767,0) deviceType=3 iface=1 # FullKey3 + Bluetooth = 虚拟手柄
```

`deviceType` 是 `HidDeviceType`，`iface` 是 `HidNpadInterfaceType`
（1=Bluetooth 2=Rail 3=USB）。**只有 `Rail` 才与现有手柄合并**，其余都是独立手柄，
会独占一个玩家位——这就是「CLI 报成功、前台应用毫无反应」的常见成因。

实现上有两条弯路记在 `handleWho` 的注释里：`hidGetNpadStyleSet` 恒返回 0
（sysmodule 是 `AppletType_None`，没有 applet 会话），
`hiddbgGetAbstractedPadHandles` 返 `0x4b59`（头文件标 5.0.0-8.1.0，当前固件已不实现）。
最终用 `hiddbgDumpHdlsStates`（7.0.0+，回传含虚拟手柄在内的全部状态）。

### 按键名

| 类别 | 按键名 |
|---|---|
| 面键 | `a` `b` `x` `y` |
| 摇杆按压 | `stickl` `stickr` |
| 肩键扳机 | `l` `r` `zl` `zr` |
| 系统键 | `plus` `minus` `home` `capture`（`shot` 同义） |
| 方向键 | `left` `up` `right` `down` |
| 左摇杆方向 | `stickl-left` `stickl-up` `stickl-right` `stickl-down` |
| 右摇杆方向 | `stickr-left` `stickr-up` `stickr-right` `stickr-down` |

- `home` 与 `stickl-right`、`capture` 与 `stickl-down` **不再是同一组位**：前者是系统键，
  后者是纯摇杆方向，互不干扰。
- 组合示例：`key stickl-down,a`、`key stickl-left,stickl-up`（斜向推动，两个模拟量分量同时写）。

### 摇杆走模拟量，不走 buttons

`hiddbg` 的 `HdlsState.buttons` 用的是 HID 内部 `nn::hidtypes::DigitalButton` 布局，
**不是**应用侧 `HidNpadButton` 布局：

| 位 | DigitalButton（HDLS 写入侧） | HidNpadButton（应用读取侧） |
|---|---|---|
| 16 / 17 | SL / SR | StickLLeft / StickLUp |
| 18 / 19 | **Home / Shot(Capture)** | StickLRight / StickLDown |
| 20-27 | 摇杆 8 个伪方向键（9.0.0+ 掩码 `0xfffffffff00fffff` 清零） | StickR 四向 + SL/SR |

伪方向键不允许外部直接写，由 HID 自己从 `analog_stick_l/r` 合成。所以协议按意图分发：

- bit0-15 实体键 → 写 HDLS `buttons` 同位
- bit16-23 摇杆八个方向 → **只写 `analog_stick_l/r`**，不写 `buttons`
- bit24 / 25（`home` / `capture`）→ 设备端映射到 HDLS `buttons` 的 bit18 / 19

效果：

- `key stickl-down` **只下推，不截图**；`key stickl-right` **只右移，不出 Home**
- `key capture` 只截图，`key home` 只出主菜单
- `stickr-*` 四个方向同样可用（不再受 buttons 掩码影响）
- 应用侧 `padGetButtons()` 里的 `StickL*` / `StickR*` 伪方向键由 HID 从模拟量合成，
  borealis 的 `Any*` 导航照常生效

### 摇杆量程与 y 轴符号

模拟量满偏写 `0x7FFF`（borealis 用它做归一化分母），清位时四个轴分量一并归零。

y 轴符号取自 Switch 原始约定：**向下为正**。borealis 自己会取负
（`analog_stick_l.y / 0x7FFF * -1.0f`），所以注入时 `up` 写 `+0x7FFF`、`down` 写
`-0x7FFF`。写成相反的话整体上推摇杆会往下走（1.6.0 曾踩过这个坑）。

### 已知限制

1. **掌机模式下方向键无效。** borealis 在掌机模式把 `HidNpadButton_Up/Down/
   Left/Right` 映射为 `None`，只认 `Any*` 系列（含摇杆伪键）。导航要用
   `stickl-*`。见 `AnyCloud/library/borealis/library/lib/platforms/switch/switch_input.cpp`
   的 `SWITCH_BUTTONS_HALF_MAPPING`。
2. **`key` 是满量程的一拍。** 它是「置位 → 250ms → 清位」的脉冲。要中间量（半推、
   轻推慢走）用 `stick <lx> <ly>` 或 `state`；要持续按住用 `keydown` / `keyup` /
   `state`。八方向名（`stickl-right` 等）一律写满量程，**没有轻推语义**。
3. **超过 5 秒无命令会被看门狗归零。** `keydown` 或 `state` 按住不放后如果长时间
   不再发任何注入命令，第 5 秒设备会自动归零；需要长按请每隔几秒重发一次，或改用
   `auto` / 自己的控制循环。这是防客户端崩溃卡键的安全兜底，不是缺陷。

### 截图

```sh
$CLI key capture                      # 或 key shot
$CLI ls /emuMMC/SD00/Nintendo/Album/2026/12/31
$CLI get /emuMMC/SD00/Nintendo/Album/2026/12/31/<文件名>.jpg ./shot.jpg
```

截图落在 **emuMMC 相册**而非 SD 卡根（`/Nintendo/Album` 通常为空）。详见
`references/automation.md`。

### 坐标怎么定

相册截图实测 **1280×720**，与 Switch 掌机屏物理分辨率一致；而 borealis 的
`ORIGINAL_WINDOW_WIDTH/HEIGHT` 也是 1280×720，即 `windowScale == 1`。所以
**截图像素坐标可直接喂给 `touch`，不需要换算**：

```sh
$CLI touch 640 360                    # 屏幕正中(像素)
$CLI touch 0.5 0.5 --norm             # 同一位置(归一化 0-1)
$CLI touch 640 360 --save ./after.jpg # 点击后把最新截图拉到本地
```

`--save` 自动取当前日期相册目录下**文件名最大**的 jpg —— 相册名以时间戳开头
（`2026123102404900-<hash>.jpg`），字典序即时间序，无需 mtime。

### 暂不支持

- **鼠标 / 键盘注入** —— 通道齐备（`hiddbgSetMouseAutoPilotState` /
  `hiddbgSetKeyboardAutoPilotState`），但尚未实现。详见 `references/automation.md`
- **锁屏/解锁** —— sysmodule 是 `AppletType_None`，这些系统键在 IPC 层拿不到
  有效会话。详见 `references/automation.md`

## 路径规则

- 远端路径一律以 `/` 开头（`/` 即 SD 卡根），禁止相对路径
- 不以 `/` 开头时 CLI 会自动补上，末尾多余的 `/` 会被去掉
- `put` 目标判定依赖设备端 `stat`：目录存在 → `/dir/<本地名>`；否则整个字符串就是目标路径
  - `put /tmp/a.txt /switch` → `/switch/a.txt`
  - `put /tmp/a.txt /switch/renamed.txt` → `/switch/renamed.txt`
- `get` 本地参数若是已存在目录，自动拼远端文件名；否则按完整本地路径写

## 典型用法

```sh
# 看容量和目录
./mac/build/swlink-cli df
./mac/build/swlink-cli ls /switch

# 局域网操作(不插线,设备需已部署 1.2.0+ sysmodule)
./mac/build/swlink-cli --host 192.168.31.164 df
./mac/build/swlink-cli --host 192.168.31.164 ls /switch

# 推送一个 NRO(之后在 Switch 上打开 hbmenu 即可看到)
./mac/build/swlink-cli nro ./hbmenu.nro

# 上传整个目录到新目录,再递归拉回来核对
./mac/build/swlink-cli put ./payload /switch/payload
./mac/build/swlink-cli get /switch/payload ./downloaded

# 清理
./mac/build/swlink-cli rm /switch/payload --dir
```

### 自动化：驱动界面

```sh
CLI="./mac/build/swlink-cli --host 192.168.31.164"

# 构建 → 推送(envSetNextLoad 当前返回 0x1159,启动仍需进 hbmenu)
$CLI launch ./cloud.nro

# 界面导航:摇杆方向直接可用(掌机模式下也有效)
$CLI key stickl-down
$CLI key stickl-up
$CLI key stickl-left
$CLI key stickl-right
$CLI key a

# 截图并拉回比对
$CLI key capture
$CLI ls /emuMMC/SD00/Nintendo/Album/2026/12/31

# 组合写法(一次注入多个位)
$CLI key stickl-left,a

# 分步:先下移再确认(两次下发,不是同时按)
$CLI key down,a

# 持续按住:打游戏移动/开火需要
$CLI keydown stickl-right
sleep 3
$CLI keyup   stickl-right

# 摇杆幅度:八方向名写死满量程,轻推慢走要走 stick
$CLI stick 16000 0        # 轻推右走
$CLI stick 32767 0        # 推满冲刺

# 脚本:走一遍 / 循环跑
$CLI act "hold:stick:16000x0, a, wait:400"
$CLI auto "hold:stickl-right, a, wait:300" --for 10

# 注入成功但应用没反应 -> 查手柄坐在哪一格
$CLI who

# 常驻服务:交互式连续注入更快(省掉每条命令起进程)
$CLI serve --idle 0 &
$CLI key a
$CLI stick 16000 0
$CLI serve --stop

# 原子状态:一次写按键 + 双摇杆,全 0 即释放
$CLI state a 16000 0
$CLI state none 0 0

# 串流取帧(注意先退出 SwLink.app)
$CLI watch --once --out /tmp/frame.jpg
$CLI watch --fps 10 --quality 80 --out /tmp/live.jpg
$CLI watch --raw --out /tmp/raw.h264

# 拉日志排查
$CLI get /SwLink.log /tmp/swlink.log
```

## 冒烟验证

改了客户端或固件后跑一次：

```sh
bash scripts/smoke-test.sh            # 默认用 ./mac/build/swlink-cli
bash scripts/smoke-test.sh <cli 路径>
```

脚本会依次验证：连接与容量 → 上传 1B/64KB/5MB → 远端尺寸 → 递归下载与校验和比对 → 重命名 → 清理，全部通过时打印 `PASS`。

按键注入验证：

```sh
bash scripts/keys-test.sh                     # 逐个注入 27 项并核对掩码
bash scripts/keys-test.sh --host 192.168.31.164
```

手工快速验证：

```sh
./mac/build/swlink-cli df
head -c 5242880 /dev/urandom > /tmp/t.bin
./mac/build/swlink-cli put /tmp/t.bin /switch/t.bin        # 应到 100%
./mac/build/swlink-cli ls /switch | grep t.bin             # 尺寸应为 5242880
./mac/build/swlink-cli get /switch/t.bin /tmp/t2.bin       # 应到 100%
md5 -q /tmp/t.bin /tmp/t2.bin                              # 两行必须相同
./mac/build/swlink-cli rm /switch/t.bin
```

## 常见问题速查

| 现象 | 处理 |
|---|---|
| `未找到 Switch 设备 16C0:27DA` | 数据线/端口/sysmodule 未就绪，先 `system_profiler` 自检；必要时换机身口或重启主机。**或改用 `--host <IP>` 走局域网**，不必插线 |
| `接收响应头超时`（整整 30s） | 设备端 `writeAll` 的 TCP 分支在 `EAGAIN` 时死转，响应永远发不出去。1.8.0 已修（睡 20ms 再试 + 限死重试次数）。旧版只能重启主机 |
| `claim_interface: Access denied`、`0xe00002d8` | SwLink.app 仍占用，退出后重试 |
| `设备错误 3` | 多为远端父路径不存在（文件路径被当目录拼接）；用完整目标路径。**先 `mkdir` 再 `put` 会多套一层目录**——`put` 的语义是「目标是已存在目录才拼文件名」 |
| `设备错误 2` | 路径不存在 |
| `设备错误 1` | 文件被运行中的容器锁住（容器运行中无法覆盖自身 NRO），按 B 完全退出后再传 |
| `注入失败: 接收响应时连接断开` | 文件线程被卡死（见 automation.md 的 pmshell 案例）；重启主机恢复 |
| `key` 成功但界面无反应 | 先跑 `who`：虚拟手柄挂的是 `FullKey3 + Bluetooth`，**独占玩家位**，可能坐在应用没扫到的那一格。其次是掌机模式方向键被映射为 None，改用 `stickl-*` |
| `key down,a` 与 `key down+a` 结果相同 | 逗号的分步语义丢了，整串被 OR 成一次下发。1.8.0 已修 |
| `key stickl-right` 出 Home / `key stickl-down` 同时截图 | CLI 与 sysmodule 没同步升级到 1.7.0+（旧版把摇杆右/下和 Home/Capture 共用 18/19 位） |
| `key capture` 变成摇杆下推、没截图 | 旧版 CLI 配新版 sysmodule：协议位已改，需把 CLI 升级到 1.7.0+ |
| 下载得到 0 字节 | 旧固件 `Stat` 对齐填充导致解析错位，升级设备端 nsp |
| 传输后所有命令都不通 | 端点被打废，拔插 USB 线或重启主机 |
| 锁屏唤醒后设备消失/连不上 | 唤醒后监听 socket 会失效，设备端 200ms 后自动重建；等 1~2 秒重试，日志出现 `TCP accept 异常 errno` 后跟 `TCP 监听` 即正常 |
| 开机后 SD 卡上没有 `SwLink.log` | sysmodule 未加载（多因 NPDM 能力声明被固件拒绝）；换 1.1.0 及以后的包 |
| `已有 serve 在运行(...)` | 同一目标已有一个常驻服务。用现成的即可，或先 `$CLI serve --stop` |
| `watch` 报 `串流握手失败: 等待 HELLO 时连接断开` | 多半是 **SwLink.app 还开着**占住了 12345 串流（或 12347 文件）；先退出 App。设备休眠/未开机也会如此 |
| `watch` 跑不起来或文件命令也连不上 | 两者同时跑时别用 App；`ls`/`who` 失败也检查 App 是否占用文件通道 |
| `state` 报 `设备错误 2` | sysmodule 还是旧版（<1.10.0）；推新 `exefs.nsp` 并重启主机 |
| 按住超过 5 秒自己松开 | 设备端看门狗归零（客户端超过 5 秒没发任何注入命令）；长按需定时刷新 |
| `watch` 输出 JPEG 很大/很小 | 调 `--quality`（1-100）；默认 10fps，只有新帧才输出 |
| 命令变慢约 20ms | 常驻服务已退出（默认空闲 300s 自动退）→ 自动回落直连。需要时重新 `$CLI serve --idle 0` |
| 只有注入类命令走 serve | `ls/get/put/act/auto` 等仍直连（设计如此），不要指望它们经过服务 |

细节与逐步排查见 `references/troubleshooting.md`。

## 注意

- 设备端文件接口与串流会话独立，CLI **不握手**；握手会把设备标记为"已连接"，客户端退出后设备无从感知，下次可能收不到 HELLO
- 不要在传输过程中切换页面/退出 App/拔线，半截请求会让端点停滞数秒
- 删改远端文件前先 `ls` 确认；`rm --dir` 递归删除不可恢复
- 单块写入上限与 4KB 对齐等固件侧约束见 `references/protocol.md`
- sysmodule 改动必须**重启主机**才生效，回主菜单不够
- `serve` 只驻留在 Mac 本机，**不常驻设备连接**（设备端文件服务一次只服务一个客户端）；
  不要把它改成「一直握着设备」——那会挡住 App 和别的 CLI 命令
- sysmodule 内**禁堆**，日志不要用 `%llu`（会拉进 newlib 的 malloc 路径并卡死文件线程），pid 一律手写十六进制
