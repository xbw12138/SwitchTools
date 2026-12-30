---
name: swlink-cli
description: 通过 USB 或局域网读写 Switch SD 卡的命令行工具 swlink-cli 的使用教程，含设备端安装（商店一键装或手动装 sysmodule）、上传下载、目录递归传输、NRO 推送、按键注入自动化、NRO 自动启动、Wi-Fi 串流与 USB 排障。当需要命令行批量操作 Switch SD 卡文件、推送 NRO、脚本驱动 Switch 界面（按键注入/自动启动）、安装 SwLink sysmodule 或排查 16C0:27DA 连接问题时使用。
---

# swlink-cli 使用教程

`swlink-cli` 与 SwLink.app 共用同一套字节协议，默认通过 USB 读写 Switch 的 SD 卡，也可以加 `--host <IP>` 走局域网文件通道（TCP 12347），无需进入 hbmenu。

除了文件传输，1.5.0 起还能**注入按键**与**启动 NRO**，这两项是 Switch 应用自动化测试的基础。

配套资源（与本文件同目录；仓库内位于 `skills/swlink-cli/`）：

- `scripts/smoke-test.sh` — 一键冒烟测试
- `scripts/keys-test.sh` — 27 项按键注入验证（24 位 + home/capture/shot 撞位别名）
- `references/protocol.md` — USB 文件协议与固件实现约束
- `references/troubleshooting.md` — 完整排障手册
- `references/automation.md` — 按键注入与系统键的能力边界

## 前置条件

1. 设备端已部署 SwLink sysmodule（title id `00FF0000A53B5A57`，`/atmosphere/contents/00FF0000A53B5A57/exefs.nsp`），且主机已开机
   - 最省事：Switch 上打开 NXMiniApp 容器 → 应用商店 → **SwLink** → 安装 → 重启主机；之后可一键升级
   - 手动装：解压 `dist/swlink-sysmodule-sd.zip` 到 SD 卡根目录（含 `exefs.nsp`、`toolbox.json`、`flags/boot2.flag`）
   - 当前版本 **1.5.0**：新增 `key` 按键注入（hiddbg 虚拟手柄挂载）与 `launch` NRO 启动；1.2.0 起支持局域网文件通道；1.1.0 修复 HOS 23.0.1 下 NPDM 被拒加载与休眠唤醒后监听线程空转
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
| `key <按键>[,<按键>…]` | 注入按键到前台应用，逗号可组合（如 `key down,a`） |
| `touch <x> <y>` | 注入坐标点击（默认屏幕物理像素；`--norm` 当 0-1 归一化值；`--save <路径>` 点击后拉回截图） |
| `launch <本地.nro> [参数]` | 推送 NRO 并请求设备加载。**实测 `envSetNextLoad` 返回 `0x1159`**，推送有效但启动仍需进 hbmenu —— 详见 `references/automation.md` |

### 按键名

| 类别 | 按键名 |
|---|---|
| 面键 | `a` `b` `x` `y` |
| 摇杆按压 | `stickl` `stickr` |
| 肩键扳机 | `l` `r` `zl` `zr` |
| 系统键 | `plus` `minus` |
| **Home 主菜单** | `home`（= `stickl-right`，同一个位 bit18） |
| **截图** | `capture` `shot`（= `stickl-down`，同一个位 bit19） |
| 方向键 | `left` `up` `right` `down` |
| 左摇杆伪键 | `stickl-left` `stickl-up` |
| 右摇杆伪键 | `stickr-left` `stickr-up` `stickr-right` `stickr-down`（**当前无效**，见下） |

### bit18/19：hiddbg 层把这两位复用成 Home / Capture

`hiddbg.h` 的 `HiddbgNpadButton` 只有两位，注释写着「For the remaining buttons,
see `HidNpadButton`」—— 它是**补充**枚举，把 bit18/19 **复用**成 Home/Capture，
而不是与 `HidNpadButton` 各说各话。系统配置层的编号更是 20/21：

```c
HidcfgDigitalButtonAssignment_HomeButton    = 20,   /* hidsys.h */
HidcfgDigitalButtonAssignment_CaptureButton = 21,
```

两组名字都能用，写哪个纯看意图：

| 位 | 名字 | 真机行为 |
|---|---|---|
| bit18 | `home` / `stickl-right` | **只**触发 Home 主菜单 |
| bit19 | `capture` `shot` / `stickl-down` | **同时**触发截图**和**摇杆下推 |

`stickl-down` 会两件事一起做，这是补上模拟量通道之后的实测结果：`buttons`
那一位被 `HiddbgNpadButton_Capture` 认作截图，`analog_stick_l.y` 那一路又被
`padGetStickPos()` 认作摇杆下推，两条通道各自生效。所以：

- 只想截图 → 用 `key capture`（语义更准，行为与 `stickl-down` 相同）
- 只想下推 → **暂时没有干净的写法**，见下方限制 3

### 三个已知限制

1. **掌机模式下方向键无效。** borealis 在掌机模式把 `HidNpadButton_Up/Down/
   Left/Right` 映射为 `None`，只认 `Any*` 系列（含摇杆伪键）。导航要用
   `stickl-left` / `stickl-up`。见
   `AnyCloud/library/borealis/library/lib/platforms/switch/switch_input.cpp`
   的 `SWITCH_BUTTONS_HALF_MAPPING`。
2. **`stickr-*` 四位当前无效。** hiddbg 对 `buttons` 做掩码
   `0xfffffffff00fffff`（9.0.0+），bit20-31 被清零，右摇杆伪键的 **button 侧**
   落在洞里。但 `analog_stick_r` 不经该掩码，所以模拟量照常写入 ——
   依赖 axes 的应用可能反而能用。
3. **`stickl-down` 无法只下推不截图。** bit19 一位两义，注入时两条通道都写。
   要分开得靠应用侧区分，CLI 层无解。

### 摇杆为什么要同时写模拟量

应用侧读摇杆走 `padGetStickPos()`（取 `state.analog_stick_l/r`），读按键走
`padGetButtons()`（取 `state.buttons`）—— **两条独立通道**。只写 `buttons` 时
依赖模拟量的应用（列表滚动、摇杆视角）扫不到输入。所以 `stick*` 八位会连带
写满偏模拟量（`0x7FFF`，borealis 用它做归一化分母），清位时四个轴分量一并归零。
详见 `references/automation.md`。

### 两个已知限制

1. **掌机模式下方向键无效。** borealis 在掌机模式把 `HidNpadButton_Up/Down/
   Left/Right` 映射为 `None`，只认 `Any*` 系列（含摇杆伪键）。导航要用
   `stickl-left` / `stickl-up`。见
   `AnyCloud/library/borealis/library/lib/platforms/switch/switch_input.cpp`
   的 `SWITCH_BUTTONS_HALF_MAPPING`。
2. **`stickr-*` 四位当前无效。** hiddbg 对 `buttons` 做掩码
   `0xfffffffff00fffff`（9.0.0+），bit20-31 被清零，右摇杆伪键整段落在洞里。
   注入返回 OK 但界面无反应。

### 截图

```sh
$CLI key capture                      # 或 key shot / key stickl-down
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

# 界面导航:下移两项后确认(注意 stickl-down 是截图,导航别用它)
$CLI key stickl-up
$CLI key stickl-left
$CLI key a

# 截图并拉回比对
$CLI key capture
$CLI ls /emuMMC/SD00/Nintendo/Album/2026/12/31

# 组合写法(一次注入多个位)
$CLI key stickl-left,a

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
| `未找到 Switch 设备 16C0:27DA` | 数据线/端口/sysmodule 未就绪，先 `system_profiler` 自检；必要时换机身口或重启主机 |
| `claim_interface: Access denied`、`0xe00002d8` | SwLink.app 仍占用，退出后重试 |
| `设备错误 3` | 多为远端父路径不存在（文件路径被当目录拼接）；用完整目标路径 |
| `设备错误 2` | 路径不存在 |
| `注入失败: 接收响应时连接断开` | 文件线程被卡死（见 automation.md 的 pmshell 案例）；重启主机恢复 |
| `key` 成功但界面无反应 | 掌机模式方向键被映射为 None，改用 `stickl-*`；或前台应用不是 borealis 系 |
| 下载得到 0 字节 | 旧固件 `Stat` 对齐填充导致解析错位，升级设备端 nsp |
| 传输后所有命令都不通 | 端点被打废，拔插 USB 线或重启主机 |
| 锁屏唤醒后设备消失/连不上 | 唤醒后监听 socket 会失效，设备端 200ms 后自动重建；等 1~2 秒重试，日志出现 `TCP accept 异常 errno` 后跟 `TCP 监听` 即正常 |
| 开机后 SD 卡上没有 `SwLink.log` | sysmodule 未加载（多因 NPDM 能力声明被固件拒绝）；换 1.1.0 及以后的包 |

细节与逐步排查见 `references/troubleshooting.md`。

## 注意

- 设备端文件接口与串流会话独立，CLI **不握手**；握手会把设备标记为"已连接"，客户端退出后设备无从感知，下次可能收不到 HELLO
- 不要在传输过程中切换页面/退出 App/拔线，半截请求会让端点停滞数秒
- 删改远端文件前先 `ls` 确认；`rm --dir` 递归删除不可恢复
- 单块写入上限与 4KB 对齐等固件侧约束见 `references/protocol.md`
- sysmodule 改动必须**重启主机**才生效，回主菜单不够
- sysmodule 内**禁堆**，日志不要用 `%llu`（会拉进 newlib 的 malloc 路径并卡死文件线程），pid 一律手写十六进制