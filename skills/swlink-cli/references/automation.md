# 自动化能力与边界

SwLink 1.5.0 引入两项自动化能力：按键注入（`key`）与 NRO 启动（`launch`）。
本文记录它们的实现机制、真机验证结论，以及**为什么某些系统键做不到** —— 后面
的失败案例值得先看，能省掉重走一遍的时间。

## 按键注入（key）

### 机制

sysmodule 通过 `hiddbg` 服务挂一个**虚拟手柄**，把按键状态写进去，前台应用的
`padUpdate` 就能像读真实手柄一样读到它。

```c
/* 1. 申请 HDLS 工作缓冲(ApplyHdlsStateList 的前置条件) */
hiddbgAttachHdlsWorkBuffer(&g_hdlsSession, workBuffer, sizeof(workBuffer));

/* 2. 挂一个完整手柄设备 */
HiddbgHdlsDeviceInfo info = { 0 };
info.deviceType = HidDeviceType_FullKey3;
info.npadInterfaceType = HidNpadInterfaceType_Bluetooth;
hiddbgAttachHdlsVirtualDevice(&g_hdlsHandle, &info);

/* 3. 写按键 -> 睡一拍 -> 清位 */
list.entries[0].state.buttons = buttons;
hiddbgApplyHdlsStateList(g_hdlsSession, &list);
svcSleepThread(250000000ULL);            /* 250ms */
list.entries[0].state.buttons = 0;
hiddbgApplyHdlsStateList(g_hdlsSession, &list);
```

两个必须遵守的细节：

1. **必须显式挂载**。`hiddbgSetAutoPilotVirtualPadState` 那套只覆盖「已有手柄」
   的状态，系统不会为它新建输入源。没插手柄时注入返回成功但界面无反应 —— 这是
   第一版踩的坑
2. **注入后必须清位**。不清的话 `padUpdate` 只会看到「一直按着」，拿不到
   `padGetButtonsDown` 的边沿，应用只会响应第一次

### 覆盖的按键

24 个位，与 libnx `HidNpadButton` **逐位吻合**（设备端原样透传，不做位映射，
所以 `swlink_protocol.h` 里的枚举顺序不可改动）：

| 类别 | 按键 | 掩码 |
|---|---|---|
| 面键 | a b x y | bit0-3 |
| 摇杆按压 | stickl stickr | bit4-5 |
| 肩键扳机 | l r zl zr | bit6-9 |
| 系统键 | plus minus | bit10-11 |
| 方向键 | left up right down | bit12-15 |
| 左摇杆伪键 | stickl-{left,up,right,down} | bit16-19 |
| 右摇杆伪键 | stickr-{left,up,right,down} | bit20-23 |

真机验证：24/24 通过，且在 **AnyCloud 内部与系统主菜单均生效** —— 注入是全局
系统级的，不局限于某个应用。

### 截图键：capture / shot

`key capture`（别名 `key shot`）触发截图，真机验证在 AnyCloud 与系统主菜单都生效。

它复用 **bit19**（`SWLINK_KEY_STICK_L_DOWN`），也就是 `stickl-down` 的语义别名。
原因是 `HidNpadButton` 枚举里**没有 Capture 位** —— Capture 属于独立的
`HidCaptureButtonState` 共享内存通道（`hid.h` 的 HidCaptureButton 段），而系统 UI
读的是组合掩码：

```c
HidNpadButton_AnyDown = HidNpadButton_Down | HidNpadButton_StickLDown | HidNpadButton_StickRDown
```

只置 bit19 时被系统认作「有向下输入」，进而触发截图动作。所以这不是巧合，
而是**组合掩码的位运算结果**：`0x80000 & AnyDown != 0`。

逐个单测排除了其他键：其余 23 个键单独发送均不截图，只有 bit19 稳定触发。

### 截图存放位置

截图落在 **emuMMC 相册**，不是 SD 卡根：

```
/emuMMC/SD00/Nintendo/Album/<年>/<月>/<日>/<时间戳>-<hash>.jpg
```

`/Nintendo/Album` 通常为空目录。AnyCloud 内部的 `albumRoots()` 同时扫两个路径，
所以应用里能看到，但 CLI 必须写完整路径：

```sh
swlink-cli --host <IP> key capture
swlink-cli --host <IP> ls /emuMMC/SD00/Nintendo/Album/2026/12/31
swlink-cli --host <IP> get /emuMMC/SD00/Nintendo/Album/2026/12/31/<文件名>.jpg ./shot.jpg
```

这条链让「按 Capture → 拉回比对」在自动化测试里成立，不需要人碰 Switch。

### 掌机模式的陷阱

AnyCloud 用 borealis，它在掌机模式下把方向键映射成 `None`：

```cpp
/* SWITCH_BUTTONS_HALF_MAPPING (掌机/手柄模式) */
HidNpadButton_None, // BUTTON_UP
HidNpadButton_None, // BUTTON_RIGHT
HidNpadButton_None, // BUTTON_DOWN
HidNpadButton_None, // BUTTON_LEFT
```

导航只认 `HidNpadButton_Any*`（= D-pad | 两个摇杆伪键）。所以：

| 场景 | 该用哪个 |
|---|---|
| AnyCloud（borealis）掌机模式 | `stickl-down` 等 `stickl-*` |
| AnyCloud 主机模式 | `down` 等方向键也可 |
| 系统主菜单 / hbmenu | 两者都行 |

## NRO 启动（launch）

`launch` = 推送 NRO + 调 `envSetNextLoad(path, argv)`，语义对齐 nxlink
（推送后直接加载，免进 hbmenu）。

**实测返回 `0x1159` = `LibnxError_NotFound`**：`EntryType_NextLoadPath` 这个条目
由 loader 写、由被加载的进程读，而 sysmodule 是被 Atmosphere 直接拉起的，不经过
loader 的 next-load 流程，环境块里没有这个条目。

所以当前状态是：**推送有效，启动需走 hbmenu**。

## 六种系统键实现全部失败

Home / 锁屏这两个键，试了六种写法：

| # | 做法 | 结果 | 原因 |
|---|---|---|---|
| 1 | `appletPerformSystemButtonPressingIfInFocus` | `0x1159` NotFound | sysmodule 是 `AppletType_None`，无 applet 焦点会话 |
| 2 | FullKey 手柄 `buttons` 写 bit24/25 | `rc=0` 但无反应 | Home/Capture 不在 `HidNpadButton` 枚举里，高位被系统忽略 |
| 3 | `hidsysActivateHome/Sleep/CaptureButton` | `rc=0` 但无反应 | 激活了共享内存，消费者是 AM-sysmodule，它不看 sysmodule 的激活 |
| 4 | `hiddbgSetSleepButtonAutoPilotState` | `0xe401` InvalidHandle | SleepButton 会话句柄无效 |
| 5 | `pmshellTerminateProcess` | **卡死文件线程** | 连后续 `ls` 都无响应；去掉 `serviceClose` 仍卡，卡点在 IPC 调用本身 |
| 6 | `envSetNextLoad` | `0x1159` NotFound | 同 #1，环境块缺 NextLoadPath 条目 |

### 根因

这些 API 都要求「**前台 applet 上下文**」或「**有效会话句柄**」，而 sysmodule 是
`AppletType_None`（`switch/source/main.c` 第 31 行），拿不到。

而 `key` 之所以能成，正因为 `AttachHdlsVirtualDevice` 属于**显式挂载**，不依赖
会话归属。这是唯一在 sysmodule 里跑通的机制类型。

### 推论

以后想加新的系统级能力，先问一句：**它需要会话上下文吗？**

- 需要（applet / hiddbg Autopilot / pmshell / env）→ 大概率失败
- 不需要（显式挂载 / 声明式，如 HDLS 设备、`grc:d` 采集）→ 有戏

已验证可见的服务：`grc:d`（采集）、`hiddbg`（显式挂载路径）、`smGetService` 全家。

### SleepButton 是电平不是边沿

```c
/// State for overriding SleepButtonState.
typedef struct { u64 buttons; } HiddbgSleepButtonAutoPilotState;
```

`bpc.h` 里同一个键被读成 `Held` / `Released` 两态，即**按住=锁屏、松开=解锁**。
所以真要做的话需要两次调用（置位→等待→清位），与 `handleKey` 同构。但当前被
`0xe401 InvalidHandle` 挡住。

## 截帧（尚未实现）

Mac 侧已有完整视频链路：`grc:d` → `capture.c` → `stream_server.c` → USB/TCP →
`VideoDecoder`（ffmpeg H.264，4 线程切片解码）→ `SDL_Texture` → ImGui 上屏。

缺的是「存 PNG」：`VideoDecoder` 不暴露 `AVFrame`/RGB，只有 `uploadIfDirty()`
直接进 GPU；mac 端也没有 PNG 写出能力（AnyCloud 那份 `stb_image_write.h` 在另一棵
树里，不在 SwLink 的 include 路径）。

建议实现路径：给 `VideoDecoder` 加 `bool savePng(const char* path)`，内部对已有的
`yuv_` 做 YUV→RGB 后写出；vendored 一份 `stb_image_write.h` 进 `mac/third_party/`；
在 `drawVideoWindow` 与 `drawStreamPage` 各挂一个 ImGui 按钮。

这条链路对自动化测试的价值是**视觉断言**：布局错乱、文字溢出、图标未加载、
崩溃黑屏、播放器出画面 —— 这些只有图像能验。

## 相关源码

- `switch/source/file_server.c`：`handleKey` / `handleExit` / `handleLaunch`
- `mac/src/file_client.cpp`：`key()` / `launch()` 客户端封装
- `mac/src/cli.cpp`：按键名映射 `parseKey()` 与命令分发
- `protocol/swlink_protocol.h`：命令号与按键位掩码定义