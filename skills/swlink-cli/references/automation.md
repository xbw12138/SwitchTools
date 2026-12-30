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

24 个位，设备端原样透传、不做位映射，所以 `swlink_protocol.h` 里的枚举顺序
不可改动：

| 类别 | 按键 | 掩码 | 真机行为 |
|---|---|---|---|
| 面键 | a b x y | bit0-3 | 正常 |
| 摇杆按压 | stickl stickr | bit4-5 | 正常 |
| 肩键扳机 | l r zl zr | bit6-9 | 正常 |
| 系统键 | plus minus | bit10-11 | 正常 |
| 方向键 | left up right down | bit12-15 | 掌机模式无效，见下 |
| 左摇杆伪键 | stickl-left / stickl-up | bit16-17 | 正常 |
| **bit18** | `home` = `stickl-right` | 0x40000 | 触发 **Home 主菜单** |
| **bit19** | `capture`/`shot` = `stickl-down` | 0x80000 | **截图 + 摇杆下推**（两条通道都生效） |
| 右摇杆伪键 | stickr-{left,up,right,down} | bit20-23 | button 侧被掩码挡掉；**模拟量照常写入** |

真机验证：27 项注入全通过，且在 **AnyCloud 内部与系统主菜单均生效** —— 注入是
全局系统级的，不局限于某个应用。

### 摇杆是两条通道：buttons 与 analog_stick

**「摇杆不好使」的根因不是映射错，是漏写了一个字段。** 应用侧读摇杆走的是
`padGetStickPos()`，它取 `state.analog_stick_l/r`；而读按键走 `padGetButtons()`，
取 `state.buttons`。**两条独立通道**：

```cpp
/* borealis switch_input.cpp: updateControllerStateInner() */
uint64_t keysDown = padGetButtons(pad);              /* <- state.buttons */
HidAnalogStickState analog_stick_l = padGetStickPos(pad, 0);  /* <- analog_stick_l */
HidAnalogStickState analog_stick_r = padGetStickPos(pad, 1);  /* <- analog_stick_r */
```

第一版只写 `state.buttons`，`analog_stick_l/r` 全留 0，所以依赖**模拟量**的应用
（列表滚动、摇杆视角）扫不到输入。修法是在 `handleKey` 里按位连带写满偏模拟量：

```c
#define SWLINK_STICK_FULL 0x7FFF

static void stickForButtons(u64 buttons, HidAnalogStickState* l, HidAnalogStickState* r)
{
    l->x = l->y = r->x = r->y = 0;
    if (buttons & SWLINK_KEY_STICK_L_LEFT)  l->x = -SWLINK_STICK_FULL;
    if (buttons & SWLINK_KEY_STICK_L_RIGHT) l->x =  SWLINK_STICK_FULL;
    if (buttons & SWLINK_KEY_STICK_L_UP)    l->y =  SWLINK_STICK_FULL;   /* 注意是正 */
    if (buttons & SWLINK_KEY_STICK_L_DOWN)  l->y = -SWLINK_STICK_FULL;
    /* R 侧同理 */
}
```

**副作用：`stickl-down` 会同时截图和下推。** 补上模拟量后实测，同一个位
触发两件事 —— `buttons` 那一位被 `HiddbgNpadButton_Capture` 认作截图，
`analog_stick_l.y` 又被 `padGetStickPos()` 认作摇杆下推，两条通道各自生效。
`stickl-right`（bit18）没有这个现象，因为 `HiddbgNpadButton_Home` 只有
button 语义，没有对应的摇杆消费方。

要分开只能靠应用侧区分，CLI 层无解。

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

### bit18/19：hiddbg 层把这两位复用成 Home / Capture

`stickl-right` 触发 Home、`stickl-down` 触发截图，都不是 bug，根因在头文件里：

```c
/* hiddbg.h —— hiddbgApplyHdlsStateList 真正读的这一套 */
typedef enum {
    HiddbgNpadButton_Home    = BIT(18),   ///< HOME button
    HiddbgNpadButton_Capture = BIT(19),   ///< Capture button
} HiddbgNpadButton;
```

而 `hid.h` 的 `HidNpadButton` 把同两位读作左摇杆伪键：

```c
HidNpadButton_StickLRight = BITL(18),     ///< Left Stick ... moved Right
HidNpadButton_StickLDown  = BITL(19),     ///< Left Stick ... moved Down
```

我们注入的是 `hiddbgApplyHdlsStateList`，走的是 `HiddbgNpadButton` 语义，所以
系统按 Home / Capture 响应。CLI 因此给每位留两个名字，写哪个纯看意图：
`home`|`stickl-right`、`capture`|`shot`|`stickl-down`。

**不是「两套语义打架」，而是同一套位的复用。** 系统内部还有第三套编号：

```c
/* hidsys.h: HidcfgDigitalButtonAssignment —— 系统配置层的按键编号 */
HidcfgDigitalButtonAssignment_HomeButton    = 20,   ///< HomeButton
HidcfgDigitalButtonAssignment_CaptureButton = 21,   ///< CaptureButton
```

Home/Capture 在系统层编号是 **20/21**，不是 18/19。而 `HiddbgNpadButton` 只有
两位，注释写着「**For the remaining buttons, see HidNpadButton**」—— 它是
**补充**枚举，不是平行枚举。所以 bit18/19 在 hiddbg 这一层被**复用**成
Home/Capture，而非与 `HidNpadButton` 各说各话。

这解释了一个此前没想通的现象：**`stickl-down` 会同时截图和下推，
`stickl-right` 却只出主菜单**。因为 `HiddbgNpadButton` 只影响 `buttons`
这一个字段的解释，而摇杆推动走的是 `analog_stick_l.y`（另一条通道）：

| 注入 | `buttons` 的解释 | 结果 |
|---|---|---|
| bit19 | Capture | 截图 **+** 摇杆下推（两条通道都写） |
| bit18 | Home | 只出主菜单 —— Home 没有对应的摇杆消费方 |

> 第一版文档把截图归因于 `AnyDown` 组合掩码的位运算（`0x80000 & AnyDown != 0`），
> 是错的 —— 那是巧合式的解释。真正原因是 `HiddbgNpadButton_Capture` 占的就是
> bit19。逐个单测排除其他 23 个键的过程仍然有效。

### stickr-* 为什么无效

hiddbg 对 `buttons` 字段做掩码（9.0.0+）：

```c
u64 buttons;   ///< See HiddbgNpadButton. [9.0.0+] Masked with 0xfffffffff00fffff.
```

`0xfffffffff00fffff` 放行的正是 bit0-19 与 bit32-63，**bit20-31 被清零**。
右摇杆伪键整段落在 bit20-23，全在洞里 —— 注入返回 OK 但界面无反应。要救它得
换 `HidDebugPadState`（`HidDeviceType_DebugPad`）那条通道，目前没做。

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
| AnyCloud（borealis）掌机模式 | `stickl-left` / `stickl-up`（bit18/19 被 Home/Capture 占走，别用） |
| AnyCloud 主机模式 | `down` 等方向键也可 |
| 系统主菜单 / hbmenu | 两者都行 |

注意这条与上面的撞位叠加后的实际后果：掌机模式导航**只剩 bit16/17 两个方向**
可用，右摇杆又全被掩码挡掉，所以下移目前无键可用。这是已知缺口，不是用法错误。

## NRO 启动（launch）

`launch` = 推送 NRO + 调 `envSetNextLoad(path, argv)`，语义对齐 nxlink
（推送后直接加载，免进 hbmenu）。

**实测返回 `0x1159` = `LibnxError_NotFound`**：`EntryType_NextLoadPath` 这个条目
由 loader 写、由被加载的进程读，而 sysmodule 是被 Atmosphere 直接拉起的，不经过
loader 的 next-load 流程，环境块里没有这个条目。

所以当前状态是：**推送有效，启动需走 hbmenu**。

## 系统键：Home 通了，锁屏没通

Home / Capture 最终靠 `key` 这条路做成了（bit18 / bit19，见上文撞位一节）。
锁屏仍然不通，试过的写法：

| # | 做法 | 结果 | 原因 |
|---|---|---|---|
| 1 | `appletPerformSystemButtonPressingIfInFocus` | `0x1159` NotFound | sysmodule 是 `AppletType_None`，无 applet 焦点会话 |
| 2 | FullKey 手柄 `buttons` 写 **bit24/25** | `rc=0` 但无反应 | 位置选错了 —— 该写的是 bit18/19（`HiddbgNpadButton`），bit24/25 是 SL/SR |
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