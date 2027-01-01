/*
 * file_server.c
 * SD 卡文件传输服务:USB 文件接口与局域网 TCP 共用同一套请求处理
 * (原生 fs IPC,不经过 fsdev,无堆分配)
 */
#include <string.h>
#include <stdarg.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>

#include "file_server.h"
#include "usb_link.h"
#include "../../protocol/swlink_protocol.h"

extern void sdLog(const char* text);
extern void sdLogRc(const char* tag, Result rc);

#define FT_TIMEOUT 3E+9
/* 读请求时每 0.5s 醒一次,给退出标志和断线检测留出机会 */
#define FT_SLICE   5E+8
/* 单次 USB 传输上限:一次投递几百 KB 会被 usb:ds 拒绝,必须切片 */
#define FT_IO_SLICE 0x8000

static void ftLog(const char* fmt, ...)
{
    char line[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    sdLog(line);
}

typedef struct {
    u8* buf;              /* sizeof(SwlinkFtHeader) + SWLINK_FT_CHUNK */
    FsFileSystem* sd;
    int fd;               /* -1 = USB 文件接口, >=0 = 局域网 TCP 连接 */
} FileSession;

static alignas(0x1000) u8 g_buf[sizeof(SwlinkFtHeader) + SWLINK_FT_CHUNK + SWLINK_FT_PATH_MAX + 2];
static FsFileSystem g_sd;

/* USB 线程与 TCP 会话共用 g_buf / g_payload,一次只允许一个请求在跑 */
static Mutex g_ioMutex;

void fileServerInit(FsFileSystem* sd)
{
    memcpy(&g_sd, sd, sizeof(FsFileSystem));
    mutexInit(&g_ioMutex);
}

static u32 mapError(Result rc)
{
    if (R_SUCCEEDED(rc)) return SWLINK_FT_OK;
    if (rc == 0x202) return SWLINK_FT_ERR_NOT_FOUND;
    return SWLINK_FT_ERR_IO;
}

/* 从 payload 解析 [u16 len][bytes] 路径,转换为 NUL 结尾 */
static u32 parsePath(const u8* payload, u32 payload_len, char* out, u32 out_size, u32* consumed)
{
    u16 len;
    if (payload_len < sizeof(u16)) return SWLINK_FT_ERR_BAD_REQUEST;
    memcpy(&len, payload, sizeof(u16));
    if (len == 0 || len >= out_size || sizeof(u16) + len > payload_len)
        return SWLINK_FT_ERR_BAD_REQUEST;
    if (len > SWLINK_FT_PATH_MAX) return SWLINK_FT_ERR_PATH_TOO_LONG;

    memcpy(out, payload + sizeof(u16), len);
    out[len] = '\0';

    /* 必须以 '/' 开头,限制在 SD 根内 */
    if (out[0] != '/') return SWLINK_FT_ERR_BAD_REQUEST;

    if (consumed) *consumed = sizeof(u16) + len;
    return SWLINK_FT_OK;
}

static size_t writeAll(FileSession* s, const void* data, size_t size)
{
    const u8* p = (const u8*)data;
    size_t sent = 0;
    int stalls = 0;   /* 连续 EAGAIN 次数,见下方注释 */

    while (sent < size) {
        if (s->fd >= 0) {
            /* TCP: 发送超时由 SO_SNDTIMEO 控制(3s),超时即视为连接断开 */
            ssize_t n = send(s->fd, p + sent, size - sent, 0);
            if (n > 0) {
                sent += (size_t)n;
                continue;
            }
            if (n < 0 && errno == EINTR) {
                if (!g_fileRunning) return 0;
                continue;
            }
            /* EAGAIN/EWOULDBLOCK:发送缓冲满。原实现直接 continue 重试,
               而缓冲不会因为立刻重试就腾空 —— 于是死转,响应永远发不出去,
               客户端干等 30s 报「接收响应头超时」。表现是按键、ls、get
               全线超时,但设备端日志里明明写了「注入按键」。
               睡一拍再试,并限死重试次数:对端真的不收了(客户端已放弃或
               连接半死)就返回 0 让上层关掉这条连接,而不是永远转下去 */
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (!g_fileRunning) return 0;
                if (++stalls > 25) return 0;   /* 最多等 500ms */
                svcSleepThread(2E+7L);         /* 20ms */
                continue;
            }
            if (n > 0) stalls = 0;             /* 又发出去了,重置计数 */
        }

        u32 want = (u32)(size - sent);
        if (want > FT_IO_SLICE) want = FT_IO_SLICE;

        size_t n = swlinkUsbWrite(USB_INTF_FILE, p + sent, want, FT_TIMEOUT);
        if (n == 0) return 0;
        sent += n;
    }
    return sent;
}

static size_t respond(FileSession* s, SwlinkFtHeader* resp, const void* payload, u32 payload_len)
{
    size_t total = sizeof(SwlinkFtHeader) + payload_len;
    resp->payload_len = payload_len;
    memcpy(s->buf, resp, sizeof(SwlinkFtHeader));
    /* 处理函数可能已直接在 buf payload 区构建数据,避免同地址拷贝 */
    if (payload_len && (const u8*)payload != s->buf + sizeof(SwlinkFtHeader))
        memcpy(s->buf + sizeof(SwlinkFtHeader), payload, payload_len);
    return writeAll(s, s->buf, total) == total ? total : 0;
}

/* 收满 size 字节;false = 断开或已停止运行 */
static bool readFull(FileSession* s, void* dst, u32 size)
{
    u8* p = (u8*)dst;
    u32 got = 0;
    int idleSlices = 0;

    while (got < size) {
        if (!g_fileRunning)
            return false;

        u32 want = size - got;

        if (s->fd >= 0) {
            /* TCP: recv 超时(SO_RCVTIMEO)返回 EAGAIN,按切片累计 */
            ssize_t n = recv(s->fd, p + got, want, 0);
            if (n == 0) {
                ftLog("FT 局域网连接关闭 got=%u/%u", got, size);
                return false;
            }
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                    if (got > 0 && ++idleSlices >= 6) {
                        ftLog("FT 局域网读中断 got=%u/%u", got, size);
                        return false;
                    }
                    continue;
                }
                return false;
            }
            idleSlices = 0;
            got += (u32)n;
            continue;
        }

        if (want > FT_IO_SLICE) want = FT_IO_SLICE;

        size_t n = swlinkUsbRead(USB_INTF_FILE, p + got, want, FT_SLICE);
        if (n == 0) {
            /* 半截请求停滞 3 秒(USB 拔插):丢弃并重新同步 */
            if (got > 0 && ++idleSlices >= 6) {
                ftLog("FT 读负载中断 got=%u/%u", got, size);
                return false;
            }
            continue;
        }
        idleSlices = 0;
        got += (u32)n;
    }
    return true;
}

/* LIST: 请求 offset 为起始条目索引;响应 offset 为下一索引(0 表示读完) */
static u32 handleList(FileSession* s, SwlinkFtHeader* resp, const char* path, u64 startIndex)
{
    FsDir dir;
    Result rc = fsFsOpenDirectory(s->sd, path, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &dir);
    if (R_FAILED(rc)) return mapError(rc);

    u8* out = s->buf + sizeof(SwlinkFtHeader);
    u8* w = out;
    u64 index = 0;
    u32 count = 0;
    bool more = false;

    while (count < SWLINK_FT_LIST_BATCH) {
        FsDirectoryEntry ent;
        s64 total = 0;
        rc = fsDirRead(&dir, &total, 1, &ent);
        if (R_FAILED(rc) || total == 0) break;

        if (index++ < startIndex) continue;

        /* 64 条最大名字 0x300 时总长约 50KB,远小于 CHUNK,无需检查容量 */
        u16 name_len = (u16)strlen(ent.name);
        u8 type = (ent.type == FsDirEntryType_Dir) ? 1 : 2;
        u64 size = (u64)ent.file_size;

        memcpy(w, &type, 1);      w += 1;
        memcpy(w, &size, 8);      w += 8;
        memcpy(w, &name_len, 2);  w += 2;
        memcpy(w, ent.name, name_len); w += name_len;
        count++;
    }

    /* 是否还有剩余条目 */
    if (!more) {
        FsDirectoryEntry ent;
        s64 total = 0;
        if (R_SUCCEEDED(fsDirRead(&dir, &total, 1, &ent)) && total > 0)
            more = true;
    }

    fsDirClose(&dir);

    resp->offset = more ? (startIndex + count) : 0;
    resp->size = count;

    return respond(s, resp, out, (u32)(w - out)) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

static u32 handleStat(FileSession* s, SwlinkFtHeader* resp, const char* path)
{
    FsDirEntryType type;
    Result rc = fsFsGetEntryType(s->sd, path, &type);
    if (R_FAILED(rc)) return mapError(rc);

    /*
     * 响应格式必须与 LIST 条目一致:[u8 type][u64 size] 紧凑 9 字节。
     * 不能直接用结构体:u64 要求 8 字节对齐,编译器会在 type 后面塞 7 字节
     * 填充,size 落到偏移 8;客户端按偏移 1 读 size 就会读到填充 + 最低字节
     * (1 字节文件变成 0x01<<56,4096 这类低字节为 0 的文件直接变 0)。
     */
    u8 st[9];
    st[0] = (type == FsDirEntryType_Dir) ? 1 : 2;

    u64 size = 0;
    if (st[0] == 2) {
        FsFile f;
        rc = fsFsOpenFile(s->sd, path, FsOpenMode_Read, &f);
        if (R_FAILED(rc)) return mapError(rc);
        s64 sz = 0;
        fsFileGetSize(&f, &sz);
        fsFileClose(&f);
        size = (u64)sz;
    }
    memcpy(st + 1, &size, sizeof(size));

    return respond(s, resp, st, sizeof(st)) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

static u32 handleRead(FileSession* s, SwlinkFtHeader* resp, const char* path, u64 offset, u64 size)
{
    if (size > SWLINK_FT_CHUNK) size = SWLINK_FT_CHUNK;

    FsFile f;
    Result rc = fsFsOpenFile(s->sd, path, FsOpenMode_Read, &f);
    if (R_FAILED(rc)) return mapError(rc);

    u8* out = s->buf + sizeof(SwlinkFtHeader);
    u64 done = 0;
    rc = fsFileRead(&f, offset, out, size, FsReadOption_None, &done);
    fsFileClose(&f);

    if (R_FAILED(rc)) return mapError(rc);

    resp->size = done;
    return respond(s, resp, out, (u32)done) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

/* WRITE: 每块 open(不存在则创建)+ SetSize(offset+len) + write + flush + close */
static u32 handleWrite(FileSession* s, SwlinkFtHeader* resp, const char* path, u64 offset, u64 size, const u8* data)
{
    if (size > SWLINK_FT_CHUNK) return SWLINK_FT_ERR_BAD_REQUEST;

    FsFile f;
    Result rc = fsFsOpenFile(s->sd, path, FsOpenMode_Write | FsOpenMode_Append, &f);
    if (R_FAILED(rc)) {
        /* 先建 0 字节文件, 再 SetSize 扩到目标长度(不做预分配) */
        rc = fsFsCreateFile(s->sd, path, 0, 0);
        if (R_FAILED(rc)) {
            s64 freeSpace = 0;
            Result rcFree = fsFsGetFreeSpace(s->sd, "/", &freeSpace);
            FsDirEntryType t;
            Result rcType = fsFsGetEntryType(s->sd, path, &t);
            ftLog("FT create rc=0x%08x free=%lld(%08x) type=%08x path=%s",
                  rc, (long long)freeSpace, rcFree, rcType, path);
            return mapError(rc);
        }
        rc = fsFsOpenFile(s->sd, path, FsOpenMode_Write, &f);
        if (R_FAILED(rc)) {
            ftLog("FT reopen rc=0x%08x", rc);
            return mapError(rc);
        }
    }

    rc = fsFileSetSize(&f, offset + size);
    if (R_FAILED(rc)) ftLog("FT write setsize rc=0x%08x", rc);
    if (R_SUCCEEDED(rc)) rc = fsFileWrite(&f, offset, data, size, FsWriteOption_Flush);
    if (R_FAILED(rc)) ftLog("FT write data rc=0x%08x", rc);
    if (R_SUCCEEDED(rc)) rc = fsFileFlush(&f);
    if (R_FAILED(rc)) ftLog("FT write flush rc=0x%08x", rc);
    fsFileClose(&f);

    if (R_FAILED(rc)) return mapError(rc);
    resp->size = size;
    return respond(s, resp, NULL, 0) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

static u32 handleStatFs(FileSession* s, SwlinkFtHeader* resp, const char* path)
{
    s64 total = 0, freeSpace = 0;
    Result rc = fsFsGetTotalSpace(s->sd, path, &total);
    if (R_FAILED(rc)) return mapError(rc);

    rc = fsFsGetFreeSpace(s->sd, path, &freeSpace);
    if (R_FAILED(rc)) return mapError(rc);

    struct { u64 total; u64 free; } st = { (u64)total, (u64)freeSpace };
    return respond(s, resp, &st, sizeof(st)) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

static u32 handleMkdir(FileSession* s, SwlinkFtHeader* resp, const char* path)
{
    Result rc = fsFsCreateDirectory(s->sd, path);
    /* 已存在视为成功,幂等 */
    if (R_FAILED(rc) && rc != 0x402)
        return mapError(rc);
    return respond(s, resp, NULL, 0) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

static u32 handleDelete(FileSession* s, SwlinkFtHeader* resp, const char* path, bool isDir)
{
    Result rc = isDir ? fsFsDeleteDirectoryRecursively(s->sd, path)
                      : fsFsDeleteFile(s->sd, path);
    if (R_FAILED(rc)) return mapError(rc);
    return respond(s, resp, NULL, 0) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

static u32 handleRename(FileSession* s, SwlinkFtHeader* resp, const u8* payload, u32 payload_len)
{
    char oldPath[SWLINK_FT_PATH_MAX + 1];
    char newPath[SWLINK_FT_PATH_MAX + 1];
    u32 consumed = 0;

    u32 err = parsePath(payload, payload_len, oldPath, sizeof(oldPath), &consumed);
    if (err != SWLINK_FT_OK) return err;

    if (consumed >= payload_len) return SWLINK_FT_ERR_BAD_REQUEST;
    err = parsePath(payload + consumed, payload_len - consumed, newPath, sizeof(newPath), NULL);
    if (err != SWLINK_FT_OK) return err;

    FsDirEntryType type;
    Result rc = fsFsGetEntryType(s->sd, oldPath, &type);
    if (R_FAILED(rc)) return mapError(rc);

    rc = (type == FsDirEntryType_Dir)
        ? fsFsRenameDirectory(s->sd, oldPath, newPath)
        : fsFsRenameFile(s->sd, oldPath, newPath);
    if (R_FAILED(rc)) return mapError(rc);

    return respond(s, resp, NULL, 0) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

/* ---------------- 按键注入 / 系统键 ---------------- */

/* 两个服务都按需初始化:sysmodule 常态不持有会话,避免影响休眠/锁屏 */
static Mutex g_injectMutex;
static bool g_injectMutexReady = false;
static bool g_hidReady = false;
static bool g_hdlsAttached = false;
static HiddbgHdlsHandle g_hdlsHandle = { 0 };
static HiddbgHdlsSessionId g_hdlsSession = { 0 };

static void injectLock(void)
{
    if (!g_injectMutexReady) {
        mutexInit(&g_injectMutex);
        g_injectMutexReady = true;
    }
    mutexLock(&g_injectMutex);
}

static void injectUnlock(void) { mutexUnlock(&g_injectMutex); }

static bool injectHiddbg(void)
{
    if (g_hidReady) return true;

    Result rc = hiddbgInitialize();
    g_hidReady = R_SUCCEEDED(rc);
    sdLogRc("hiddbgInitialize", rc);
    return g_hidReady;
}

/* AutoPilot 那套只覆盖「已有手柄」的状态,系统不会为它新建输入源,
   前台应用扫不到就完全没反应。改用显式挂载:申请 HDLS 工作缓冲 +
   挂一个完整手柄设备,再用 ApplyHdlsStateList 写按键状态。 */
static Result hdlsAttachFullKey(void)
{
    static alignas(0x1000) u8 workBuffer[0x1000];

    /* 重挂前必须先卸掉上一轮的设备和缓冲。两者是独立的资源:
       DetachHdlsVirtualDevice 只释放设备,不释放 AttachHdlsWorkBuffer
       拿到的工作缓冲。漏掉后者,每次重挂就少一块,几十个按键后
       耗尽资源,挂载返回 0xf59(ErrOutOfResource),按键全线失灵。
       只在已挂载时才释放 —— 首次进来 g_hdlsSession 还是 {0},
       拿它去 Release 是个无效会话 */
    if (g_hdlsAttached) {
        hiddbgDetachHdlsVirtualDevice(g_hdlsHandle);
        hiddbgReleaseHdlsWorkBuffer(g_hdlsSession);
        g_hdlsAttached = false;
    }

    Result rc = hiddbgAttachHdlsWorkBuffer(&g_hdlsSession, workBuffer, sizeof(workBuffer));
    if (R_FAILED(rc)) return rc;

    HiddbgHdlsDeviceInfo info = { 0 };
    info.deviceType = HidDeviceType_FullKey3;
    info.npadInterfaceType = HidNpadInterfaceType_Bluetooth;

    rc = hiddbgAttachHdlsVirtualDevice(&g_hdlsHandle, &info);
    if (R_FAILED(rc)) {
        hiddbgReleaseHdlsWorkBuffer(g_hdlsSession);
        return rc;
    }

    g_hdlsAttached = true;
    return 0;
}

/* 注入一次按键:置位 -> 睡一拍让应用 padUpdate 扫到 -> 清位。
   不清位的话应用只会看到「一直按着」,拿不到 keysDown 的边沿。

   HDLS 的 buttons 是 nn::hidtypes::DigitalButton 布局,不是应用侧的
   HidNpadButton 布局(详见 swlink_protocol.h 的说明):
     · 只把实体键 bit0-15 原样写入;
     · Home/Capture 映射到 DigitalButton 的 bit18/19(HiddbgNpadButton);
     · 摇杆八个方向只写 analog_stick_l/r,绝不进 buttons —— DigitalButton
       的 bit18/19 是 Home/Capture,写进去就会触发主菜单/截图;摇杆伪方向键
       (bit20-27)则被固件掩码清掉,由 HID 自己从模拟量合成,应用侧
       padGetButtons() 的 StickL / StickR 伪方向键位会照常出现。 */
#define SWLINK_STICK_FULL 0x7FFF

static u64 hdlsButtonsFor(u64 keys)
{
    u64 b = keys & 0xFFFFULL;                 /* bit0-15 实体键,两种布局一致 */
    if (keys & SWLINK_KEY_HOME)    b |= HiddbgNpadButton_Home;
    if (keys & SWLINK_KEY_CAPTURE) b |= HiddbgNpadButton_Capture;
    return b;
}

/* y 轴符号取自 Switch 原始约定:向下为正。borealis 读的时候会自己取负
   (switch_input.cpp 的 `analog_stick_l.y / 0x7FFF * -1.0f`),所以这里
   up 必须写正、down 写负,否则界面上推摇杆反而往下走 —— 真机实测过。

   八方向名(stickl-right 等)一律写满量程。要幅度就得走 handleStick:
   满量程等于永远在冲刺,轻推慢走做不到。

   现在显式模拟量存在 g_stick* 里,方向位只在其上覆盖对应轴;这样
   handleKey(按键) 与 handleStick(摇杆) 不再互相把对方的状态清零。 */
static volatile s32 g_stickLx = 0, g_stickLy = 0, g_stickRx = 0, g_stickRy = 0;
/* 按键掩码状态提前声明:handleStick 与 handleState 都要读写它 */
static volatile u64 g_heldMask = 0;    /* KeyDown / State 持续按住 */
static volatile u64 g_pulseMask = 0;   /* 脉冲键,约 250ms 后自动释放 */

/* 看门狗:最后一条注入命令的时刻。超过 5 秒无输入就把虚拟手柄归零,
   防止客户端崩溃/断网后按键或摇杆永久卡住 */
#define SWLINK_IDLE_RELEASE_NS 5000000000ULL
static u64 g_lastInjectTick = 0;

static Result applyHdlsState(u64 keys, const char* tag);

static void stickForKeys(u64 keys, s32 lx, s32 ly, s32 rx, s32 ry,
                         HidAnalogStickState* l, HidAnalogStickState* r)
{
    l->x = lx;  l->y = ly;
    r->x = rx;  r->y = ry;
    if (keys & SWLINK_KEY_STICK_L_LEFT)  l->x = -SWLINK_STICK_FULL;
    if (keys & SWLINK_KEY_STICK_L_RIGHT) l->x =  SWLINK_STICK_FULL;
    if (keys & SWLINK_KEY_STICK_L_UP)    l->y =  SWLINK_STICK_FULL;
    if (keys & SWLINK_KEY_STICK_L_DOWN)  l->y = -SWLINK_STICK_FULL;
    if (keys & SWLINK_KEY_STICK_R_LEFT)  r->x = -SWLINK_STICK_FULL;
    if (keys & SWLINK_KEY_STICK_R_RIGHT) r->x =  SWLINK_STICK_FULL;
    if (keys & SWLINK_KEY_STICK_R_UP)    r->y =  SWLINK_STICK_FULL;
    if (keys & SWLINK_KEY_STICK_R_DOWN)  r->y = -SWLINK_STICK_FULL;
}

static bool sticksValid(s32 lx, s32 ly, s32 rx, s32 ry)
{
    return lx >= -SWLINK_STICK_FULL && lx <= SWLINK_STICK_FULL &&
           ly >= -SWLINK_STICK_FULL && ly <= SWLINK_STICK_FULL &&
           rx >= -SWLINK_STICK_FULL && rx <= SWLINK_STICK_FULL &&
           ry >= -SWLINK_STICK_FULL && ry <= SWLINK_STICK_FULL;
}

/* 摇杆模拟量注入:payload = [s32 lx][s32 ly][s32 rx][s32 ry],四个都是
   -0x7FFF..0x7FFF。与 handleKey 共用挂载逻辑;因为状态合并,
   现在按键与摇杆可以同时保持,不再互相覆盖。 */
static u32 handleStick(FileSession* s, SwlinkFtHeader* resp, u32 mode,
                       s32 lx, s32 ly, s32 rx, s32 ry)
{
    (void)mode;
    if (!injectHiddbg()) return SWLINK_FT_ERR_UNSUPPORTED;
    if (!sticksValid(lx, ly, rx, ry)) return SWLINK_FT_ERR_BAD_REQUEST;

    injectLock();
    g_stickLx = lx; g_stickLy = ly; g_stickRx = rx; g_stickRy = ry;
    g_lastInjectTick = armGetSystemTick();

    if (!g_hdlsAttached) {
        Result a = hdlsAttachFullKey();
        if (R_FAILED(a)) {
            sdLogRc("挂载失败", a);
            injectUnlock();
            return mapError(a);
        }
    }

    Result rc = applyHdlsState(g_heldMask | g_pulseMask, "摇杆");
    if (R_FAILED(rc)) g_hdlsAttached = false;   /* 会话失效,下次重挂 */
    injectUnlock();

    if (R_FAILED(rc)) return mapError(rc);
    return respond(s, resp, NULL, 0) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

/* 清位线程:按下之后睡 250ms 再清位,这 250ms 不能占着文件线程 ——
   否则按键期间 ls/put 全部排队等待,主机侧看到的往返就是 250ms 起步。
   拆出来后 handleKey 只写一次共享内存就返回,清位由这里补。

   后来的键直接覆盖前一次未清位的值,不进队列:应用只关心按下/抬起的
   边沿,覆盖等于「前一键提前抬起 + 这一键按下」,语义正确。 */
static alignas(0x1000) u8 clearStack[0x4000];  /* 清位线程栈 16KB */
static Thread g_clearThread;
static bool g_clearRunning = false;
/* 触摸抬起同理:handleTouch 只送 Start 就返回,End 由这里补。
   TouchScreen 与 HDLS 是两套状态通道,故不能复用 g_pulseMask */
static volatile bool g_touchPending = false;
static u32 g_touchX = 0, g_touchY = 0;

/* 构造并应用一次 HDLS 状态。调用方必须已持 injectLock。
   返回 Result:失败时由调用方决定是否回错误码,而不是让断言炸掉整个
   sysmodule —— auto 循环会高频调到这里,hiddbg 偶发失败是可能的 */
static Result applyHdlsState(u64 keys, const char* tag)
{
    HiddbgHdlsStateList list = { 0 };
    list.total_entries = 1;
    list.entries[0].handle = g_hdlsHandle;
    list.entries[0].state.buttons = hdlsButtonsFor(keys);
    stickForKeys(keys, g_stickLx, g_stickLy, g_stickRx, g_stickRy,
                 &list.entries[0].state.analog_stick_l,
                 &list.entries[0].state.analog_stick_r);
    list.entries[0].state.flags = 1u;              /* IsPowered */
    list.entries[0].state.battery_level = 0x7FFFu;

    ftLog("%s 0x%llx 按钮 0x%llx L(%d,%d) R(%d,%d)", tag, (unsigned long long)keys,
          (unsigned long long)list.entries[0].state.buttons,
          list.entries[0].state.analog_stick_l.x, list.entries[0].state.analog_stick_l.y,
          list.entries[0].state.analog_stick_r.x, list.entries[0].state.analog_stick_r.y);

    Result rc = hiddbgApplyHdlsStateList(g_hdlsSession, &list);
    if (R_FAILED(rc))
        sdLogRc("ApplyHdlsStateList", rc);
    return rc;
}

/* 清位线程:等 250ms 让应用完成一次 padUpdate,然后写「只剩持续按住的部分」。
   必须在锁外睡 —— 持锁睡的话 handleKey 与所有文件操作都要排队等这把锁,
   auto 每 40ms 发一次键,锁几乎永不被释放,文件通道就被饿死。

   醒来后要重新取一次 g_hdlsAttached:睡眠期间 handleKey 可能已经因会话
   失效而 detach + 重新 attach,拿着旧句柄写状态会失败 */
static void clearHoldThread(void* arg)
{
    (void)arg;

    while (g_clearRunning) {
        /* 20ms 轮询:清位本身不急,但也不该让「按着」持续太久 ——
           应用侧 padUpdate 约 60Hz,超过几百毫秒就会被当成连按 */
        svcSleepThread(20000000ULL);

        if (g_touchPending) {
            g_touchPending = false;
            HidTouchState st = { 0 };
            st.finger_id  = 0;
            st.x          = g_touchX;
            st.y          = g_touchY;
            st.delta_time = 0;
            st.attributes = HidTouchAttribute_End;
            injectLock();
            hiddbgSetTouchScreenAutoPilotState(&st, 1);
            injectUnlock();
        }

        if (g_pulseMask) {
            injectLock();
            g_pulseMask = 0;
            injectUnlock();

            svcSleepThread(250000000ULL);

            injectLock();
            if (g_hdlsAttached) {
                Result arc = applyHdlsState(g_heldMask, "脉冲释放");
                if (R_FAILED(arc)) {
                    /* 会话失效,交回 handleKey 去重新挂载 */
                    sdLogRc("脉冲释放失败,待下次按键重挂", arc);
                    g_hdlsAttached = false;
                }
            }
            injectUnlock();
        }

        /* 看门狗:超过 5 秒没有任何注入命令 → 全部归零。
           即使客户端被 kill -9 / 断网,虚拟手柄也不会永远按着或推着摇杆 */
        injectLock();
        const bool active = (g_heldMask | g_pulseMask) != 0 ||
                            g_stickLx != 0 || g_stickLy != 0 ||
                            g_stickRx != 0 || g_stickRy != 0;
        if (active && g_lastInjectTick &&
            armTicksToNs(armGetSystemTick() - g_lastInjectTick) > SWLINK_IDLE_RELEASE_NS) {
            g_heldMask = 0;
            g_pulseMask = 0;
            g_stickLx = g_stickLy = g_stickRx = g_stickRy = 0;
            g_lastInjectTick = 0;
            ftLog("看门狗: 5 秒无输入,已归零");
            if (g_hdlsAttached) {
                Result arc = applyHdlsState(0, "看门狗释放");
                if (R_FAILED(arc)) g_hdlsAttached = false;
            }
        }
        injectUnlock();
    }
}

/* Key 命令的 size 字段作为「模式」:
   0 = 脉冲(默认,250ms 自动放);1 = 按下保持;2 = 抬起释放 */
enum { KEY_MODE_PULSE = 0, KEY_MODE_DOWN = 1, KEY_MODE_UP = 2 };

static u32 handleKey(FileSession* s, SwlinkFtHeader* resp, u64 keys, u32 mode)
{
    if (!keys) return SWLINK_FT_ERR_BAD_REQUEST;
    if (!injectHiddbg()) return SWLINK_FT_ERR_UNSUPPORTED;

    injectLock();
    Result arc;

    /* 只在没挂载时才挂载,常态复用会话。
       曾试过「每次按键都 detach + attach」,治好了会话静默失效,却引入
       一个新泄漏:hdlsAttachFullKey 每次都 AttachHdlsWorkBuffer,而
       hiddbgDetachHdlsVirtualDevice 只卸设备、不释放工作缓冲。几十个按键
       之后资源耗尽,后续挂载全部返回 0xf59(ErrOutOfResource),按键全线失灵。
       现在把「会话是否还有效」交给 applyHdlsStateList 的返回值判断:
       它失败才重挂,重挂前先释放旧工作缓冲 */
    if (!g_hdlsAttached) {
        Result a = hdlsAttachFullKey();
        if (R_FAILED(a)) {
            sdLogRc("挂载失败", a);
            injectUnlock();
            return mapError(a);
        }
    }

    if (mode == KEY_MODE_DOWN) {
        g_heldMask |= keys;
        arc = applyHdlsState(g_heldMask | g_pulseMask, "按下保持");
    } else if (mode == KEY_MODE_UP) {
        g_heldMask &= ~keys;
        arc = applyHdlsState(g_heldMask | g_pulseMask, "抬起释放");
    } else {
        /* 脉冲:OR 进待释放集合,而非覆盖 —— 组合键(l+r)与快速连按
           需要同时保持多个键,清位线程统一释放 */
        g_pulseMask |= keys;
        arc = applyHdlsState(g_heldMask | g_pulseMask, "注入按键");
    }
    g_lastInjectTick = armGetSystemTick();
    /* apply 失败说明会话已失效(被系统回收,或前台应用拿走了 HID 焦点)。
       清掉标记,下一次按键走重挂分支 —— 这就是「静默失效」的自愈路径 */
    if (R_FAILED(arc)) g_hdlsAttached = false;
    injectUnlock();

    if (R_FAILED(arc)) return mapError(arc);
    return respond(s, resp, NULL, 0) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

/* 原子控制器状态:一次写完整按键掩码 + 双摇杆。
   与 Key/Stick 的增量语义不同,State 是绝对快照:
   - keys=0 且四轴为 0 即全部释放(release-all)
   - 同一请求内按键与摇杆一起生效,不会出现几十毫秒的错位
   - 清除未决脉冲(g_pulseMask=0):以最新快照为准 */
static u32 handleState(FileSession* s, SwlinkFtHeader* resp,
                       u64 keys, s32 lx, s32 ly, s32 rx, s32 ry)
{
    if (!injectHiddbg()) return SWLINK_FT_ERR_UNSUPPORTED;
    if (!sticksValid(lx, ly, rx, ry)) return SWLINK_FT_ERR_BAD_REQUEST;

    injectLock();
    g_heldMask = keys;
    g_pulseMask = 0;
    g_stickLx = lx; g_stickLy = ly; g_stickRx = rx; g_stickRy = ry;
    g_lastInjectTick = armGetSystemTick();

    const bool neutral = keys == 0 && lx == 0 && ly == 0 && rx == 0 && ry == 0;
    if (neutral && !g_hdlsAttached) {
        /* 还没挂过虚拟手柄时,归零无需 attach */
        injectUnlock();
        return respond(s, resp, NULL, 0) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
    }

    if (!g_hdlsAttached) {
        Result a = hdlsAttachFullKey();
        if (R_FAILED(a)) {
            sdLogRc("挂载失败", a);
            injectUnlock();
            return mapError(a);
        }
    }

    Result rc = applyHdlsState(g_heldMask, "原子状态");
    if (R_FAILED(rc)) g_hdlsAttached = false;
    injectUnlock();

    if (R_FAILED(rc)) return mapError(rc);
    return respond(s, resp, NULL, 0) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

/* 系统键与 nro 启动:五种系统键实现 + nro 直启全部试过,记在这里免得后人重走 ——
   1. appletPerformSystemButtonPressingIfInFocus -> 0x1159 NotFound
      (sysmodule 是 AppletType_None,无 applet 焦点会话)
   2. FullKey 虚拟手柄写 bit24/25 -> rc=0 但界面无反应
      (Home/Capture 不在 HidNpadButton 枚举里,高位被系统忽略)
   3. hidsysActivateHome/Sleep/CaptureButton -> rc=0 但无反应
      (激活了共享内存,消费者是 AM-sysmodule,它不看 sysmodule 的激活)
   4. hiddbgSetSleepButtonAutoPilotState -> 0xe401 InvalidHandle
   5. pmshellTerminateProcess -> smGetService 之后卡死文件线程
      (连后续 ls 都无响应;去掉 serviceClose 仍卡,故卡点在 IPC 调用本身)
   6. nro 直启 -> libnx 无「按路径启动」API:pmshellLaunchProgram 要
      program_id 而非路径,ldr: 只有 shel/dmnt/pm/ro 四个查询服务,
      envSetNextLoad 是写「下一次加载」提示给 loader 消费的,不是 spawn

   根因一致:这些 API 都要求「前台 applet 上下文」或「有效会话句柄」,
   而 key 注入能成,是因为 AttachHdlsVirtualDevice 属于显式挂载,
   不依赖会话归属。故 exit 与 launch 均收口到应用侧:应用自己读控制文件。 */
static u32 handleExit(FileSession* s, SwlinkFtHeader* resp, u32 sysKey)
{
    if (sysKey == 0 || sysKey > SWLINK_SYSKEY_CAPTURE) return SWLINK_FT_ERR_BAD_REQUEST;
    return respond(s, resp, NULL, 0) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

/* 诊断:枚举系统当前认到的手柄,看虚拟手柄坐在哪一格。
   两条弯路记在这里,免得后人重走:
     · hid 的 hidGetNpadStyleSet -> 恒返回 0。sysmodule 是
       AppletType_None,没有 applet 会话,hid 这套看不见任何手柄
     · hiddbgGetAbstractedPadHandles -> 0x4b59。它标着
       Only available with [5.0.0-8.1.0],当前固件已不实现
   DumpHdlsStates 是 7.0.0+ 且回传「所有」手柄状态(含虚拟的),故用它 */
static u32 handleWho(FileSession* s, SwlinkFtHeader* resp, u32 limit)
{
    if (limit == 0 || limit > 16) limit = 8;
    if (!injectHiddbg()) return SWLINK_FT_ERR_UNSUPPORTED;

    /* DumpHdlsStates 要有效的 work session,而没人按键过时 g_hdlsSession
       还是 {0},直接调会得 0x1159(NotFound) —— 与
       appletPerformSystemButtonPressingIfInFocus 同一个错,都源于
       sysmodule 没有会话上下文。故先确保挂上虚拟手柄 */
    injectLock();
    if (!g_hdlsAttached) {
        Result a = hdlsAttachFullKey();
        if (R_FAILED(a)) {
            sdLogRc("who 挂载失败", a);
            injectUnlock();
            return mapError(a);
        }
    }

    HiddbgHdlsStateList list = { 0 };
    list.total_entries = (s32)limit;
    Result rc = hiddbgDumpHdlsStates(g_hdlsSession, &list);
    injectUnlock();
    if (R_FAILED(rc)) {
        sdLogRc("DumpHdlsStates", rc);
        return mapError(rc);
    }

    /* 响应直接写进共享缓冲的 payload 区,省一次拷贝。
       每个手柄回传 buttons + 两个摇杆 + deviceType + interfaceType:
       后两个是诊断的关键 —— 虚拟手柄挂的是 FullKey3 + Bluetooth,
       而 libnx 注释写明只有 Rail 才与现有手柄合并,其余都是独立手柄。
       独立手柄会占一个玩家位,可能坐在应用没扫到的那一格上,
       表现为「注入返回成功但前台应用毫无反应」 */
    u8* out = s->buf + sizeof(SwlinkFtHeader);

    /* 计数单独占第一个字节,数据从 out+1 起。
       别把计数压在 out[0] 之后的数据里:respond 有「payload 与 buf 同地址
       就不拷贝」的优化,而这里 payload 起点恰好就是 out,优化生效 —— 于是
       *out = count 直接覆盖第 0 个手柄 buttons 的最低字节,客户端整条解析
       跟着错一格(buttons 被读成摇杆、deviceType 读成 0)。真机实测过:
       错位时 who 打印出 R(0,0x2000000),那是 buttons 的 Capture 位
       串进了摇杆字段 */
    u8* w = out + 1;
    for (s32 i = 0; i < list.total_entries; i++) {
        const HiddbgHdlsState* st = &list.entries[i].state;
        memcpy(w, &st->buttons, sizeof(st->buttons));   w += sizeof(st->buttons);
        memcpy(w, &st->analog_stick_l, sizeof(st->analog_stick_l));
        w += sizeof(st->analog_stick_l);
        memcpy(w, &st->analog_stick_r, sizeof(st->analog_stick_r));
        w += sizeof(st->analog_stick_r);
        const HiddbgHdlsDeviceInfo* dev = &list.entries[i].device;
        *w++ = dev->deviceType;
        *w++ = dev->npadInterfaceType;
        *w++ = 0;
        *w++ = 0;
    }

    *out = (u8)list.total_entries;
    ftLog("who: %d 个手柄", (int)list.total_entries);
    return respond(s, resp, out, (u32)(w - out)) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

/* 坐标触摸:x/y 走 header 的 offset/size 字段(均为 u64,s32 范围够用)。
   hiddbg 的 TouchScreen AutoPilot 只写一次共享内存,不需要 HDLS 那套显式挂载,
   所以比 handleKey 简单得多。语义与按键同构:先送 Start,睡一拍让应用 padUpdate
   扫到,再送 End —— 否则应用只看到「手指一直按着」,拿不到按下/抬起的边沿。
   读侧由 borealis 的 updateTouchStates() 调 hidGetTouchScreenStates 消费。 */
static u32 handleTouch(FileSession* s, SwlinkFtHeader* resp, s32 x, s32 y)
{
    if (x < 0 || y < 0) return SWLINK_FT_ERR_BAD_REQUEST;
    if (!injectHiddbg()) return SWLINK_FT_ERR_UNSUPPORTED;

    HidTouchState st = { 0 };
    st.finger_id  = 0;              /* 单点场景够用 */
    st.x          = (u32)x;
    st.y          = (u32)y;
    st.delta_time = 0;

    injectLock();
    st.attributes = HidTouchAttribute_Start;
    Result rc = hiddbgSetTouchScreenAutoPilotState(&st, 1);
    injectUnlock();

    /* 抬起交给清位线程,与 handleKey 共用同一个 250ms 等待。
       触摸与按键不会同时注入(都是主机侧同步发一条),故复用 g_holdMask
       不会互相干扰 —— 但抬起用的是 TouchScreen 通道,与 HDLS 的
       buttons 是两套状态,所以这里另存一份 */
    if (R_SUCCEEDED(rc)) {
        g_touchPending = true;
        g_touchX = (u32)x;
        g_touchY = (u32)y;
    }

    ftLog("注入触摸 (%d, %d)", x, y);
    if (R_FAILED(rc)) {
        sdLogRc("SetTouchScreenAutoPilotState", rc);
        return mapError(rc);
    }
    return respond(s, resp, NULL, 0) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

/* 启动 nro:抄 nxlink 的方案 —— nxlink 是 Switch 侧 client 连回主机 28280
   端口,主机把 nro 推过去后 Switch 直接加载。sysmodule 这边没有等价的
   「按路径 spawn」IPC(pmshellLaunchProgram 只认 program_id,ldr: 只有四个
   查询服务),唯一接受字符串路径的是 envSetNextLoad,但它写的是「下一次
   加载」提示,要由 loader/hbmenu 消费。故此处:
     1. envSetNextLoad(path, argv) 写提示
     2. 若 envHasNextLoad 不支持,回 ERR_UNSUPPORTED,由主机侧提示走 hbmenu
   这样 launch 与 nxlink 行为对齐,且不引入新依赖。 */
static u32 handleLaunch(FileSession* s, SwlinkFtHeader* resp, const u8* payload, u32 payload_len)
{
    char path[SWLINK_FT_PATH_MAX + 1];
    u32 consumed = 0;

    u32 err = parsePath(payload, payload_len, path, sizeof(path), &consumed);
    if (err != SWLINK_FT_OK) {
        ftLog("launch parsePath 失败 err=%u plen=%u", err, payload_len);
        return err;
    }
    ftLog("launch path=%s consumed=%u plen=%u", path, consumed, payload_len);

    /* args 段可选:[u16 len][bytes],缺失即无参数 */
    char argv[256] = { 0 };
    if (consumed + sizeof(u16) <= payload_len) {
        u16 alen = 0;
        memcpy(&alen, payload + consumed, sizeof(alen));
        if (alen && sizeof(u16) + alen <= payload_len && alen < sizeof(argv)) {
            memcpy(argv, payload + consumed + sizeof(u16), alen);
            argv[alen] = '\0';
            ftLog("launch args=%s", argv);
        }
    }

    Result rc = envSetNextLoad(path, argv[0] ? argv : NULL);
    sdLogRc("envSetNextLoad", rc);

    if (R_FAILED(rc)) return mapError(rc);
    return respond(s, resp, NULL, 0) ? SWLINK_FT_OK : SWLINK_FT_ERR_IO;
}

/* 处理一次完整请求;false = 通道断开/停止 */
/*
 * 负载缓冲必须 4KB 对齐。usb_link 对非对齐缓冲会走 4KB 中转读写,
 * 主机若一次写入 32KB 而设备只投递了 4KB,多出的数据会被端点丢弃,
 * 之后该端点再也无法完成读请求(只能重启主机才能恢复)。
 */
static u8 g_payload[SWLINK_FT_CHUNK + SWLINK_FT_PATH_MAX + 2]
    __attribute__((aligned(0x1000)));

static bool handleOne(FileSession* s)
{
    SwlinkFtHeader req;

    /* 请求头读到栈上,不碰共享缓冲,因此等头期间不持锁:
       USB 主机空闲时读头会一直超时,持锁会把局域网文件通道饿死 */
    if (!readFull(s, &req, sizeof(req)))
        return false;

    mutexLock(&g_ioMutex);

    SwlinkFtHeader resp = req;          /* magic/cmd/seq 回显 */
    resp.status = SWLINK_FT_OK;
    resp.offset = 0;
    resp.size = 0;

    /* 负载可含路径前缀,故上限放宽到 CHUNK + 路径长度 */
    if (req.magic != SWLINK_FT_MAGIC ||
        req.payload_len > SWLINK_FT_CHUNK + SWLINK_FT_PATH_MAX + 2) {
        ftLog("FT 请求魔数/长度异常 magic=0x%x plen=%u", req.magic, req.payload_len);
        resp.status = SWLINK_FT_ERR_BAD_REQUEST;
        respond(s, &resp, NULL, 0);
        mutexUnlock(&g_ioMutex);
        return true;
    }
    if (req.payload_len >= 1024)
        ftLog("FT req cmd=0x%x off=%llu size=%u plen=%u", req.cmd,
              (unsigned long long)req.offset, req.size, req.payload_len);

    u8* payload = g_payload;
    if (req.payload_len && !readFull(s, payload, req.payload_len)) {
        mutexUnlock(&g_ioMutex);
        return false;
    }

    char path[SWLINK_FT_PATH_MAX + 1];
    u32 err = SWLINK_FT_OK;

    switch (req.cmd) {
    case SwlinkFt_Ping: {
        const char* ver = SWLINK_PROTO_VERSION;
        respond(s, &resp, ver, sizeof(SWLINK_PROTO_VERSION));
        break;
    }
    case SwlinkFt_List:
        err = parsePath(payload, req.payload_len, path, sizeof(path), NULL);
        if (err == SWLINK_FT_OK) err = handleList(s, &resp, path, req.offset);
        break;
    case SwlinkFt_Stat:
        err = parsePath(payload, req.payload_len, path, sizeof(path), NULL);
        if (err == SWLINK_FT_OK) err = handleStat(s, &resp, path);
        break;
    case SwlinkFt_Read:
        err = parsePath(payload, req.payload_len, path, sizeof(path), NULL);
        if (err == SWLINK_FT_OK) err = handleRead(s, &resp, path, req.offset, req.size);
        break;
    case SwlinkFt_Write: {
        /* payload = [u16 len][path][data...] */
        u32 consumed = 0;
        err = parsePath(payload, req.payload_len, path, sizeof(path), &consumed);
        if (err == SWLINK_FT_OK) {
            if (consumed + req.size > req.payload_len)
                err = SWLINK_FT_ERR_BAD_REQUEST;
            else
                err = handleWrite(s, &resp, path, req.offset, req.size, payload + consumed);
        }
        break;
    }
    case SwlinkFt_Mkdir:
        err = parsePath(payload, req.payload_len, path, sizeof(path), NULL);
        if (err == SWLINK_FT_OK) err = handleMkdir(s, &resp, path);
        break;
    case SwlinkFt_Delete:
        err = parsePath(payload, req.payload_len, path, sizeof(path), NULL);
        if (err == SWLINK_FT_OK) err = handleDelete(s, &resp, path, (req.offset & 1) != 0);
        break;
    case SwlinkFt_Rename:
        err = handleRename(s, &resp, payload, req.payload_len);
        break;
    case SwlinkFt_StatFs:
        err = parsePath(payload, req.payload_len, path, sizeof(path), NULL);
        if (err == SWLINK_FT_OK) err = handleStatFs(s, &resp, path);
        break;
    case SwlinkFt_Key:
        /* 按键走 header 的 offset 字段传递,size 作模式(脉冲/按下/抬起),无 payload */
        err = handleKey(s, &resp, (u64)req.offset, (u32)req.size);
        break;
    case SwlinkFt_Touch:
        /* x/y 走 header 的 offset/size,无 payload */
        err = handleTouch(s, &resp, (s32)req.offset, (s32)req.size);
        break;
    case SwlinkFt_Stick: {
        /* size 作模式(与 Key 同一套语义),payload 是四个 s32 */
        s32 v[4] = { 0, 0, 0, 0 };
        if (req.payload_len < sizeof(v)) {
            err = SWLINK_FT_ERR_BAD_REQUEST;
            break;
        }
        memcpy(v, payload, sizeof(v));
        err = handleStick(s, &resp, (u32)req.size, v[0], v[1], v[2], v[3]);
        break;
    }
    case SwlinkFt_Who:
        err = handleWho(s, &resp, (u32)req.offset);
        break;
    case SwlinkFt_State: {
        SwlinkFtStatePayload st;
        if (req.payload_len < sizeof(st)) {
            err = SWLINK_FT_ERR_BAD_REQUEST;
            break;
        }
        memcpy(&st, payload, sizeof(st));
        err = handleState(s, &resp, st.keys, st.lx, st.ly, st.rx, st.ry);
        break;
    }
    case SwlinkFt_Exit:
        err = handleExit(s, &resp, (u32)req.offset);
        break;
    case SwlinkFt_Launch:
        err = handleLaunch(s, &resp, payload, req.payload_len);
        break;
    default:
        err = SWLINK_FT_ERR_BAD_REQUEST;
        break;
    }

    /* 处理函数内部成功时已自行回响应;这里统一回错误 */
    if (err != SWLINK_FT_OK) {
        resp.status = err;
        respond(s, &resp, NULL, 0);
    }
    mutexUnlock(&g_ioMutex);
    return true;
}

void fileServerClearThreadStart(void)
{
    if (g_clearRunning) return;
    g_clearRunning = true;
    Result rc = threadCreate(&g_clearThread, clearHoldThread, NULL,
                             clearStack, sizeof(clearStack), 0x2C, 3);
    if (R_SUCCEEDED(rc)) rc = threadStart(&g_clearThread);
    sdLogRc("清位线程", rc);
    if (R_FAILED(rc)) g_clearRunning = false;
}

void fileServerClearThreadStop(void)
{
    if (!g_clearRunning) return;
    g_clearRunning = false;
    threadWaitForExit(&g_clearThread);
    threadClose(&g_clearThread);
}

void fileServerThread(void* arg)
{
    (void)arg;

    FileSession s = { .buf = g_buf, .sd = &g_sd, .fd = -1 };

    while (g_fileRunning) {
        /* USB 超时只会返回 0,readFull 会继续等;false 仅代表半截请求作废 */
        bool ok = handleOne(&s);

        if (!ok) {
            /* USB 通道本身不能退出,让出一点 CPU 后重新同步 */
            svcSleepThread(1E+6L);
        }
    }
}

/* 局域网文件会话:一个 TCP 连接独占,直到对端关闭或服务停止 */
void fileServerNetServe(int fd)
{
    FileSession s = { .buf = g_buf, .sd = &g_sd, .fd = fd };

    while (g_fileRunning) {
        if (!handleOne(&s))
            break;
    }
}
