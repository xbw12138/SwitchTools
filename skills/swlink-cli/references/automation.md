# 自动化能力与边界

SwLink 1.5.0 引入两项自动化能力：按键注入（`key`）与 NRO 启动（`launch`）；
1.6.0 新增坐标触摸（`touch`）；1.7.0 修正摇杆注入的位域错误（改走模拟量通道）。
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

/* 3. 写按键 -> 睡一拍 -> 清位
      buttons 是 DigitalButton 布局(见后文);摇杆方向只写 analog_stick_*,
      不进 buttons */
list.entries[0].state.buttons = hdlsButtonsFor(keys);   /* bit0-15 + Home/Capture */
stickForButtons(keys, &list.entries[0].state.analog_stick_l,
                      &list.entries[0].state.analog_stick_r);
hiddbgApplyHdlsStateList(g_hdlsSession, &list);
svcSleepThread(250000000ULL);            /* 250ms */
list.entries[0].state.buttons = 0;
/* analog_stick_l/r 四个分量同步归零后二次下发 */
hiddbgApplyHdlsStateList(g_hdlsSession, &list);
```

两个必须遵守的细节：

1. **必须显式挂载**。`hiddbgSetAutoPilotVirtualPadState` 那套只覆盖「已有手柄」
   的状态，系统不会为它新建输入源。没插手柄时注入返回成功但界面无反应 —— 这是
   第一版踩的坑
2. **注入后必须清位**。不清的话 `padUpdate` 只会看到「一直按着」，拿不到
   `padGetButtonsDown` 的边沿，应用只会响应第一次

### 覆盖的按键

24 个按键位 + 2 个系统键位（`home` / `capture`，`shot` 是 `capture` 的别名）。
**1.7.0 起这些是「意图位」**，设备端不再原样透传：实体键写 `buttons` 同位，
摇杆方向只写模拟量，Home/Capture 由设备端映射到 HDLS `buttons` 的 bit18/19。
因此 `swlink_protocol.h` 里 0-23 的顺序仍不可改动，但 24/25 是 1.7.0 新加的
系统键位（旧协议里它们和 18/19 共用）：

| 类别 | 按键 | 意图位 | 真机行为 |
|---|---|---|---|
| 面键 | a b x y | bit0-3 | 正常 |
| 摇杆按压 | stickl stickr | bit4-5 | 正常 |
| 肩键扳机 | l r zl zr | bit6-9 | 正常 |
| 系统键 | plus minus | bit10-11 | 正常 |
| 方向键 | left up right down | bit12-15 | 掌机模式无效，见下 |
| 左摇杆方向 | stickl-{left,up,right,down} | bit16-19 | 写 `analog_stick_l`，正常 |
| 右摇杆方向 | stickr-{left,up,right,down} | bit20-23 | 写 `analog_stick_r`，正常 |
| **Home 主菜单** | `home` | bit24（0x1000000） | 映射到 HDLS buttons bit18 |
| **截图** | `capture` / `shot` | bit25（0x2000000） | 映射到 HDLS buttons bit19 |

真机验证：27 项注入全通过；八个摇杆方向（含右摇杆）在 AnyCloud / 系统主菜单
均可推动且**不再触发 Home / 截图**。

> **升级注意**：1.7.0 改了 `home` / `capture` 的协议位。CLI 与 sysmodule 必须
> 一起升级，否则 `capture` 会失效或 `stickl-right/down` 重新触发 Home/截图。

### 摇杆是两条通道：analog_stick 与 buttons

应用侧读摇杆走 `padGetStickPos()`（取 `state.analog_stick_l/r`），读按键走
`padGetButtons()`（取 `state.buttons`）—— **两条独立通道**：

```cpp
/* borealis switch_input.cpp: updateControllerStateInner() */
uint64_t keysDown = padGetButtons(pad);              /* <- state.buttons */
HidAnalogStickState analog_stick_l = padGetStickPos(pad, 0);  /* <- analog_stick_l */
HidAnalogStickState analog_stick_r = padGetStickPos(pad, 1);  /* <- analog_stick_r */
```

第一版只写 `state.buttons`，`analog_stick_l/r` 全留 0，所以依赖**模拟量**的应用
（列表滚动、摇杆视角）扫不到输入。1.7.0 起把八个摇杆方向**只写模拟量**：

```c
#define SWLINK_STICK_FULL 0x7FFF

static void stickForButtons(u64 keys, HidAnalogStickState* l, HidAnalogStickState* r)
{
    l->x = l->y = r->x = r->y = 0;
    if (keys & SWLINK_KEY_STICK_L_LEFT)  l->x = -SWLINK_STICK_FULL;
    if (keys & SWLINK_KEY_STICK_L_RIGHT) l->x =  SWLINK_STICK_FULL;
    if (keys & SWLINK_KEY_STICK_L_UP)    l->y =  SWLINK_STICK_FULL;   /* 注意是正 */
    if (keys & SWLINK_KEY_STICK_L_DOWN)  l->y = -SWLINK_STICK_FULL;
    /* R 侧同理 */
}
```

**应用侧 `padGetButtons()` 里的 `StickL*` / `StickR*` 伪方向键从哪来？**
由 HID 自己从模拟量合成，不需要（也不能）由我们写入 `buttons`。这正是
borealis `Any*` 导航与 `padGetStickPos()` 同时生效的原因。

**y 轴符号是正的还是负的，第一版写反了。** 依据在 borealis 自己：

```cpp
/* switch_input.cpp: updateControllerStateInner() */
state->axes[LEFT_Y] = (float)analog_stick_l.y / (float)0x7FFF * -1.0f;
                                        /* ^^^^ 它自己取负 */
```

既然消费端要取负，说明 **Switch 原始坐标就是 y 向下为正**。所以注入时
`up` 写 `+0x7FFF`、`down` 写 `-0x7FFF`。写成相反的话，界面上推摇杆反而往下走
—— 真机实测过这个反直觉的点。

清位时**四个轴分量都要归零**，与 `buttons` 一起二次下发 —— 否则应用看到摇杆
一直停在满偏位置。

注意 `0x7FFF` 这个量程：borealis 用 `analog_stick_l.x / 0x7FFF` 归一化，
`HidNpadGcState` 的注释也写明触发器有效范围是 `0x0-0x7FFF`。

### 为什么摇杆不能写 buttons：DigitalButton 与 HidNpadButton 的布局差异

之前「`stickl-down` 同时截图 + 下推、`stickl-right` 出 Home」的根因，是**协议位域
用错了**：`hiddbg` 的 `HdlsState.buttons` 用的是 HID 内部
`nn::hidtypes::DigitalButton` 布局，不是应用侧的 `HidNpadButton` 布局。两者
从 bit16 起就分叉：

| 位 | DigitalButton（HDLS 写入侧） | HidNpadButton（应用读取侧） |
|---|---|---|
| 16 / 17 | SL / SR | StickLLeft / StickLUp |
| 18 / 19 | **Home / Shot(Capture)** | StickLRight / StickLDown |
| 20-27 | 摇杆 8 个伪方向键 | StickR 四向 + SL/SR |
| 28-31 | Palma / HandheldLeftB / Plus / Minus | Palma / Verification / HandheldLeftB / LeftC |

官方文档（switchbrew HID_services）的 `HdlsState` 表写得很明确：

- `Buttons. Bit18 = HOME and bit19 = Capture.`
- `[9.0.0+] Buttons, masked with 0xfffffffff00fffff.` —— 清掉的正是
  DigitalButton 的 bit20-27（八个摇杆伪方向键）。

也就是说**摇杆伪方向键根本不让外部直接写**，由 HID 从 `analog_stick_l/r`
合成。把摇杆方向写进 `buttons` 只会撞上 18/19 的 Home/Capture，而 bit20-27
会被掩码清零。1.6.0 及以前踩的坑正是：

- bit16/17 当 StickLLeft/Up 写 → 实际是 SL/SR，所以「左/上不好使」
- bit18/19 当 StickLRight/Down 写 → 实际是 Home/Capture，所以「右出 Home、下截图」
- bit20-23 当 StickR* 写 → 在掩码洞里，button 侧无反应（只靠模拟量才动）

**修法**：协议改成意图位，摇杆 8 方向只写模拟量，Home/Capture 用独立的
bit24/25 表达、设备端再映射到 HDLS `buttons` 的 bit18/19。这样：

- `stickl-down` 只下推、不截图；`stickl-right` 只右移、不出 Home
- `stickr-*` 四个方向同样可用（走模拟量，不经 buttons 掩码）
- `key home` / `key capture` 仍然分别触发主菜单 / 截图

顺带记录两条走过但无效的路，免得重试：

- `hidSetNpadCaptureButtonAssignment(NpadFullKey, 0)`：rc=0，但管的是 npad
  风格下「哪些键触发 Capture」的赋值表，改不了 HDLS 注入路径里
  DigitalButton bit19=Shot 直通系统 Capture 的事实（换 `System19` 设备类型同理）
- `HidDeviceType_System19` 与 `FullKey3` 走同一段 buttons 解析，表现一致

> 更早的文档曾把截图归因于 `AnyDown` 组合掩码巧合，又把撞位解释为「同一层位
> 复用」；两者都没看到 DigitalButton 布局差异这一层。逐个单测排除其他 23 个键
> 的过程仍然有效。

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
| AnyCloud（borealis）掌机模式 | `stickl-*`（四个方向都可；右摇杆 `stickr-*` 同样走模拟量） |
| AnyCloud 主机模式 | `down` 等方向键也可 |
| 系统主菜单 / hbmenu | 两者都行 |

1.7.0 起摇杆走模拟量，HID 会自动合成 `Any*` 里的摇杆伪键，所以掌机模式四个
方向都有键可用，不再有「下移无键可用」的缺口。

## NRO 启动（launch）

`launch` = 推送 NRO + 调 `envSetNextLoad(path, argv)`，语义对齐 nxlink
（推送后直接加载，免进 hbmenu）。

**实测返回 `0x1159` = `LibnxError_NotFound`**：`EntryType_NextLoadPath` 这个条目
由 loader 写、由被加载的进程读，而 sysmodule 是被 Atmosphere 直接拉起的，不经过
loader 的 next-load 流程，环境块里没有这个条目。

所以当前状态是：**推送有效，启动需走 hbmenu**。

## 系统键：Home 通了，锁屏没通

Home / Capture 最终靠 `key` 这条路做成了：协议意图位 bit24/25 由设备端映射到
HDLS `buttons` 的 bit18/19（`HiddbgNpadButton`，见上文 DigitalButton 一节）。
锁屏仍然不通，试过的写法：

| # | 做法 | 结果 | 原因 |
|---|---|---|---|
| 1 | `appletPerformSystemButtonPressingIfInFocus` | `0x1159` NotFound | sysmodule 是 `AppletType_None`，无 applet 焦点会话 |
| 2 | HDLS `buttons` 直接写 **bit24/25** | `rc=0` 但无反应 | 在 DigitalButton 布局里这两位是 SL/SR；真正生效的是 bit18/19（`HiddbgNpadButton`） |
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

## 坐标触摸（touch）

```sh
swlink-cli --host <IP> touch <x> <y>     # 屏幕像素坐标,如 touch 640 360
swlink-cli --host <IP> touch 0.5 0.5 --norm    # 归一化 0-1,乘 1280x720
swlink-cli --host <IP> touch 640 360 --save ./after.jpg
```

协议命令位 `SwlinkFt_Touch = 12`，x/y 复用 header 的 `offset`/`size` 两个 u64
字段（无需 payload）。

### 坐标从哪来：截图与屏幕 1:1

相册截图实测 **1280×720**（`sips -g pixelWidth`），与 Switch 掌机屏物理分辨率
一致；而 borealis 的 `ORIGINAL_WINDOW_WIDTH/HEIGHT` 也是 1280×720，故
`windowScale == 1`。**三个坐标系重合**，截图像素坐标可直接喂给 `touch`：

```
截图 (1280x720) == 屏幕物理像素 (1280x720) == 归一化值 x1280 / y720
```

这也是 `--norm` 能成立的原因 —— 归一化写法对截图与对 `touch` 都成立，不必区分。

`--save` 取当前日期相册目录下**文件名最大**的 jpg：相册名以时间戳开头
（`2026123102404900-<hash>.jpg`），字典序即时间序，协议没有 stat 时间戳也不影响。

比 `key` 简单得多 —— 触摸走 `hiddbg` 的 **AutoPilot 单点状态**，一次 IPC 写完，
不需要 `AttachHdlsWorkBuffer` + `AttachHdlsVirtualDevice` 那套显式挂载：

```c
HidTouchState st = { 0 };
st.finger_id  = 0;
st.x          = (u32)x;
st.y          = (u32)y;
st.delta_time = 0;

st.attributes = HidTouchAttribute_Start;              /* 按下 */
hiddbgSetTouchScreenAutoPilotState(&st, 1);
svcSleepThread(250000000ULL);                        /* 250ms,同 handleKey */
st.attributes = HidTouchAttribute_End;               /* 抬起 */
hiddbgSetTouchScreenAutoPilotState(&st, 1);
```

`HidTouchAttribute` 只有 `Start`(bit0) 与 `End`(bit1) 两位，语义与 `key` 的
「置位→睡一拍→清位」同构。**必须补 End** —— 否则应用只看到「手指一直按着」，
拿不到按下/抬起的边沿，跟第一版 `key` 不清位的坑一模一样。

最多支持 16 点（`HidTouchScreenState::touches[16]`），当前实现固定 count=1 单点。

### 读侧已被应用验证

AnyCloud 的 borealis 每帧都在读这条通道，所以注入端写进去就能被消费：

```cpp
/* switch_input.cpp: updateTouchStates() */
if (hidGetTouchScreenStates(&hidState, 1))
    for (int i = 0; i < hidState.count; i++) {
        state.position.x = hidState.touches[i].x / Application::windowScale;
        state.position.y = hidState.touches[i].y / Application::windowScale;
    }
```

注意读侧会除以 `windowScale`，所以 `touch` 传的是**物理屏幕像素**，不是逻辑坐标。

### 同通道还有两个现成 API（均未实现）

| 能力 | API | 状态结构 |
|---|---|---|
| 坐标点击 / 滑动 | `hiddbgSetTouchScreenAutoPilotState` | `HidTouchState` |
| 鼠标移动 / 滚轮 | `hiddbgSetMouseAutoPilotState` | `HiddbgMouseAutoPilotState`（x/y/delta/wheel/buttons） |
| 键盘输入 | `hiddbgSetKeyboardAutoPilotState` | `HiddbgKeyboardAutoPilotState`（modifiers + keys[4]） |

鼠标与键盘的读侧同样在 borealis 里（`upToDateMouseStates` / `handleKeyboard`），
补起来跟 touch 同构。

注意 `SleepButton` 那条 AutoPilot 当初返回 `0xe401 InvalidHandle` —— 说明
AutoPilot 并非全都通，得逐个实测。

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