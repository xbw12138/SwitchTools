/*
 * file_client.hpp
 * 文件传输客户端:同步请求/响应,支持分块读写与进度回调
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

class Link;

struct FtEntry {
    uint8_t type;        /* 1=目录 2=文件 */
    uint64_t size;
    std::string name;
};

class FileClient {
public:
    using ProgressCb = std::function<void(uint64_t done, uint64_t total)>;

    explicit FileClient(Link& link) : link_(link) {}

    bool ping();
    bool list(const std::string& path, std::vector<FtEntry>& out);
    bool stat(const std::string& path, uint8_t& type, uint64_t& size);
    bool statFs(const std::string& path, uint64_t& total, uint64_t& free);
    bool readFile(const std::string& remote, const std::string& local, ProgressCb cb = nullptr);
    bool writeFile(const std::string& local, const std::string& remote, ProgressCb cb = nullptr);
    bool mkdir(const std::string& path);
    bool remove(const std::string& path, bool isDir);
    bool rename(const std::string& oldPath, const std::string& newPath);

    /* 注入一次按键到前台应用(buttons = SWLINK_KEY_* 位掩码) */
    bool key(uint64_t buttons);
    /* 持续按住(KeyDown),直到 keyUp 才释放。打游戏移动/开火需要持续输入 */
    bool keyDown(uint64_t buttons);
    /* 释放之前 keyDown 的按键 */
    bool keyUp(uint64_t buttons);
    /* 注入一次坐标点击:x/y 为屏幕像素坐标,走 hiddbg 的 TouchScreen AutoPilot */
    bool touch(int x, int y);
    /* 摇杆模拟量:四个分量各 -32767..32767,mode 同 key/keyDown/keyUp。
       八方向名(stickl-right)只会写满量程,轻推慢走要走这个 */
    bool stick(int lx, int ly, int rx, int ry, int mode = 0);
    /* 原子控制器状态:一次请求写入按键掩码 + 双摇杆(绝对快照)。
       keys=0 且四轴为 0 即全部释放;按键与摇杆同时生效不撕裂 */
    bool state(uint64_t keys, int lx, int ly, int rx, int ry);

    /* 系统认到的一个手柄的输入状态 */
    struct PadSlot {
        uint64_t buttons;
        struct { int32_t x, y; } analog_stick_l, analog_stick_r;
        uint8_t deviceType;         ///< HidDeviceType:虚拟手柄应为 FullKey3(20)
        uint8_t npadInterfaceType;  ///< 1=Bluetooth 2=Rail 3=USB;只有 Rail 与现有手柄合并
    };
    /* 诊断:枚举系统认到的手柄。
       查「注入后真手柄失效」用 —— 关键不是身份而是「有几个」:
       虚拟手柄挂上去后如果多出一个,说明它是独立手柄,会占玩家位 */
    bool who(std::vector<PadSlot>& out);
    /* 启动 nro:envSetNextLoad 写「下一次加载」提示,由 loader 消费 */
    bool launch(const std::string& remotePath, const std::string& args);

    /* 取消标志:置 true 后分块循环会在下一个块检查时退出 */
    void setCancelFlag(std::atomic<bool>* flag) { cancel_ = flag; }
    bool cancelled() const { return cancel_ && cancel_->load(); }

    const std::string& lastError() const { return err_; }

private:
    /* 发请求并收完整响应;成功时 respPayload 为响应负载 */
    bool request(uint32_t cmd, uint64_t offset, uint64_t size,
                 const std::vector<uint8_t>& payload,
                 std::vector<uint8_t>& respPayload,
                 uint64_t* respOffset = nullptr, uint64_t* respSize = nullptr);

    static std::vector<uint8_t> packPath(const std::string& path);

    Link& link_;
    uint32_t seq_ = 0;
    std::string err_;
    std::atomic<bool>* cancel_ = nullptr;
    /* 请求-响应必须串行:传输线程与 UI 线程可能同时访问文件接口 */
    std::mutex ioMutex_;
};
