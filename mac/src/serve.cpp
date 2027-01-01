/*
 * serve.cpp
 * swlink-cli 常驻服务实现(详见 serve.hpp 的设计说明)
 */
#include "serve.hpp"
#include "link.hpp"
#include "net_link.hpp"
#include "usb_link.hpp"
#include "file_client.hpp"
#include "script.hpp"
#include "../../protocol/swlink_protocol.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static std::atomic<bool> g_stop{false};
static std::atomic<int> g_active{0};        /* 正在服务的连接数 */
static std::atomic<long long> g_lastMs{0};  /* 最后一次活动时刻 */
static std::mutex g_execMutex;              /* 设备一次只服务一个请求 */

static long long nowMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

static void onSig(int) { g_stop = true; }

std::string serveSocketPath(const std::string& host, uint16_t filePort)
{
    std::string s = "/tmp/swlink-" + std::to_string((long)getuid()) + "-";
    if (host.empty()) {
        s += "usb";
    } else {
        s += host;
        if (filePort) s += ":" + std::to_string((unsigned)filePort);
    }
    s += ".sock";
    return s;
}

/* ---------------- 帧读写:4 字节小端长度 + 负载 ---------------- */

static bool writeAllFd(int fd, const void* data, size_t n)
{
    const char* p = (const char*)data;
    while (n > 0) {
        ssize_t k = ::send(fd, p, n, 0);
        if (k > 0) { p += k; n -= (size_t)k; continue; }
        if (k < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

static bool readExactFd(int fd, void* data, size_t n)
{
    char* p = (char*)data;
    while (n > 0) {
        ssize_t k = ::recv(fd, p, n, 0);
        if (k > 0) { p += k; n -= (size_t)k; continue; }
        if (k < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

static bool sendFramed(int fd, const std::string& s)
{
    uint32_t len = (uint32_t)s.size();
    unsigned char h[4] = {
        (unsigned char)(len & 0xff), (unsigned char)((len >> 8) & 0xff),
        (unsigned char)((len >> 16) & 0xff), (unsigned char)((len >> 24) & 0xff)
    };
    return writeAllFd(fd, h, 4) && (len == 0 || writeAllFd(fd, s.data(), s.size()));
}

static bool recvFramed(int fd, std::string& s)
{
    unsigned char h[4];
    if (!readExactFd(fd, h, 4)) return false;
    uint32_t len = (uint32_t)h[0] | ((uint32_t)h[1] << 8) |
                   ((uint32_t)h[2] << 16) | ((uint32_t)h[3] << 24);
    if (len > (1u << 20)) return false;   /* 协议上限 1MB,异常帧直接断 */
    s.assign(len, '\0');
    if (len && !readExactFd(fd, &s[0], len)) return false;
    return true;
}

/* ---------------- 命令执行 ----------------
   只处理注入类命令。每条自己开一次 link、用完 close —— 不常驻设备连接,
   原因见 serve.hpp 顶部。返回 true 成功(out 填输出),false 失败(out 填原因) */
static bool execLine(const std::string& line, const std::string& host, uint16_t filePort,
                     std::string& out)
{
    char cmdBuf[32] = "";
    const char* sp = line.c_str();
    size_t cmdLen = 0;
    while (sp[cmdLen] && sp[cmdLen] != ' ' && sp[cmdLen] != '\t') cmdLen++;
    if (cmdLen == 0 || cmdLen >= sizeof(cmdBuf)) { out = "空命令"; return false; }
    memcpy(cmdBuf, line.c_str(), cmdLen);
    size_t restPos = cmdLen;
    while (restPos < line.size() && (line[restPos] == ' ' || line[restPos] == '\t')) restPos++;
    const std::string rest = restPos < line.size() ? line.substr(restPos) : std::string();
    const std::string cmd = cmdBuf;

    std::unique_ptr<Link> link;
    if (host.empty()) {
        auto usb = std::make_unique<UsbLink>();
        if (!usb->open()) { out = usb->lastError(); return false; }
        link = std::move(usb);
    } else {
        auto net = std::make_unique<NetLink>();
        net->setEndpoint(host, 12345);
        if (filePort) net->setFilePort(filePort);
        link = std::move(net);
    }
    FileClient files(*link);
    bool ok = true;

    if (cmd == "key") {
        std::string spec = rest;
        size_t pos = 0;
        while (pos <= spec.size()) {
            size_t comma = spec.find(',', pos);
            std::string token = spec.substr(pos, comma == std::string::npos
                                                   ? std::string::npos : comma - pos);
            if (comma == std::string::npos) pos = spec.size() + 1;
            else pos = comma + 1;
            token = trimSpaces(token);
            if (token.empty()) continue;
            uint64_t buttons = 0;
            if (!parseCombo(token, buttons)) { out = "未知按键: " + token; ok = false; break; }
            char buf[48];
            snprintf(buf, sizeof(buf), "注入按键 0x%llx\n", (unsigned long long)buttons);
            out += buf;
            if (!files.key(buttons)) { out += files.lastError(); ok = false; break; }
        }
        if (ok) out += "完成";
    } else if (cmd == "keydown" || cmd == "keyup") {
        uint64_t buttons = 0;
        if (!parseKeyCombo(rest, buttons)) { out = "按键解析失败"; ok = false; }
        else {
            const bool down = (cmd == "keydown");
            if (!(down ? files.keyDown(buttons) : files.keyUp(buttons))) {
                out = files.lastError(); ok = false;
            } else {
                char buf[64];
                snprintf(buf, sizeof(buf), "%s 0x%llx,完成",
                         down ? "按下" : "松开", (unsigned long long)buttons);
                out = buf;
            }
        }
    } else if (cmd == "stick") {
        int lx = 0, ly = 0, rx = 0, ry = 0;
        int n = sscanf(rest.c_str(), "%d %d %d %d", &lx, &ly, &rx, &ry);
        if (n < 2) { out = "stick 需要 lx ly [rx ry]"; ok = false; }
        else {
            char buf[80];
            snprintf(buf, sizeof(buf), "注入摇杆 L(%d,%d) R(%d,%d)\n", lx, ly, rx, ry);
            out = buf;
            if (!files.stick(lx, ly, rx, ry)) { out = files.lastError(); ok = false; }
            else out += "完成";
        }
    } else if (cmd == "state") {
        std::istringstream iss(rest);
        std::string spec;
        std::vector<int> nums;
        int v = 0;
        if (!(iss >> spec)) { out = "state 需要 <按键串|none> [lx ly [rx ry]]"; ok = false; }
        else {
            while (iss >> v) nums.push_back(v);
            if (!iss.eof()) { out = "state 参数格式错误"; ok = false; }
            else if (!nums.empty() && nums.size() != 2 && nums.size() != 4) {
                out = "state 摇杆分量需为 0、2 或 4 个"; ok = false;
            }
        }
        if (ok) {
            uint64_t keys = 0;
            if (!(spec == "none" || spec == "-" || spec == "0")) {
                if (!parseKeyCombo(spec, keys)) { out = "按键解析失败"; ok = false; }
            }
            int lx = 0, ly = 0, rx = 0, ry = 0;
            if (ok && nums.size() >= 2) {
                lx = nums[0]; ly = nums[1];
                if (nums.size() == 4) { rx = nums[2]; ry = nums[3]; }
                auto inRange = [](int x) { return x >= -32767 && x <= 32767; };
                if (!inRange(lx) || !inRange(ly) || !inRange(rx) || !inRange(ry)) {
                    out = "摇杆分量必须在 -32767..32767"; ok = false;
                }
            }
            if (ok) {
                if (!files.state(keys, lx, ly, rx, ry)) { out = files.lastError(); ok = false; }
                else {
                    char buf[96];
                    snprintf(buf, sizeof(buf),
                             "注入状态 keys=0x%llx L(%d,%d) R(%d,%d),完成",
                             (unsigned long long)keys, lx, ly, rx, ry);
                    out = buf;
                }
            }
        }
    } else if (cmd == "touch") {
        int x = 0, y = 0;
        if (sscanf(rest.c_str(), "%d %d", &x, &y) < 2) {
            out = "touch 需要 x y"; ok = false;
        } else {
            char buf[64];
            snprintf(buf, sizeof(buf), "注入触摸 (%d, %d)\n", x, y);
            out = buf;
            if (!files.touch(x, y)) { out = files.lastError(); ok = false; }
            else out += "完成";
        }
    } else if (cmd == "who") {
        std::vector<FileClient::PadSlot> pads;
        if (!files.who(pads)) { out = files.lastError(); ok = false; }
        else {
            char buf[160];
            snprintf(buf, sizeof(buf), "系统认到 %zu 个手柄:\n", pads.size());
            out = buf;
            for (size_t i = 0; i < pads.size(); i++) {
                const FileClient::PadSlot& p = pads[i];
                snprintf(buf, sizeof(buf),
                         "  [%zu] buttons=0x%llx L(%d,%d) R(%d,%d) deviceType=%u iface=%u\n",
                         i, (unsigned long long)p.buttons,
                         p.analog_stick_l.x, p.analog_stick_l.y,
                         p.analog_stick_r.x, p.analog_stick_r.y,
                         (unsigned)p.deviceType, (unsigned)p.npadInterfaceType);
                out += buf;
            }
        }
    } else {
        out = "常驻服务不支持的直连命令: " + cmd;
        ok = false;
    }

    link->close();
    return ok;
}

/* ---------------- 连接处理:同一连接可连续发多条请求 ---------------- */

/* 服务目标(host/port)由 serveMain 设置;用文件级静态省得每层传参 */
static std::string g_host;
static uint16_t g_filePort = 0;

static void handleConnFd(int fd)
{
    timeval tv = { 30, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    for (;;) {
        std::string req;
        if (!recvFramed(fd, req)) break;
        g_lastMs = nowMs();

        if (req == "shutdown") {
            sendFramed(fd, "0已停止");
            g_stop = true;
            break;
        }
        std::string res;
        bool ok;
        {
            std::lock_guard<std::mutex> lk(g_execMutex);
            ok = execLine(req, g_host, g_filePort, res);
        }
        sendFramed(fd, (ok ? "0" : "1") + res);
    }
    ::close(fd);
    g_active--;
}

int serveMain(const std::string& host, uint16_t filePort, int idleSec)
{
    g_host = host;
    g_filePort = filePort;
    const std::string path = serveSocketPath(host, filePort);

    /* 已有实例在跑就不抢:先探一下 */
    {
        int probe = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (probe >= 0) {
            sockaddr_un sa = {};
            sa.sun_family = AF_UNIX;
            strncpy(sa.sun_path, path.c_str(), sizeof(sa.sun_path) - 1);
            if (::connect(probe, (sockaddr*)&sa, sizeof(sa)) == 0) {
                ::close(probe);
                fprintf(stderr, "已有 serve 在运行(%s),先 serve --stop 或换 --host\n",
                        path.c_str());
                return 1;
            }
            ::close(probe);
            ::unlink(path.c_str());   /* 死 socket,清掉重建 */
        }
    }

    int lfd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket"); return 1; }
    sockaddr_un sa = {};
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, path.c_str(), sizeof(sa.sun_path) - 1);
    if (::bind(lfd, (sockaddr*)&sa, sizeof(sa)) != 0) {
        perror("bind");
        ::close(lfd);
        return 1;
    }
    chmod(path.c_str(), 0600);
    if (::listen(lfd, 8) != 0) { perror("listen"); ::close(lfd); ::unlink(path.c_str()); return 1; }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, onSig);
    signal(SIGTERM, onSig);
    g_lastMs = nowMs();

    printf("serve 已就绪 socket=%s  目标=%s%s (空闲 %ds 自动退出, Ctrl-C 停止)\n",
           path.c_str(), host.empty() ? "USB" : host.c_str(),
           (host.empty() || !filePort) ? "" : (":" + std::to_string((unsigned)filePort)).c_str(),
           idleSec);

    while (!g_stop) {
        pollfd p = { lfd, POLLIN, 0 };
        int pr = ::poll(&p, 1, 500);
        if (pr > 0 && (p.revents & POLLIN)) {
            int cfd = ::accept(lfd, nullptr, nullptr);
            if (cfd >= 0) {
                g_active++;
                g_lastMs = nowMs();
                std::thread(handleConnFd, cfd).detach();
            }
        }
        if (idleSec > 0 && g_active.load() == 0 &&
            nowMs() - g_lastMs.load() > (long long)idleSec * 1000) {
            printf("空闲 %ds,退出\n", idleSec);
            break;
        }
    }

    /* 退出前把输入归零一次(设备端 5s 看门狗也会兜底)。
       避免 serve 被 Ctrl-C / --stop 时摇杆或按键还卡在按下状态 */
    {
        std::lock_guard<std::mutex> lk(g_execMutex);
        std::string rel;
        execLine("state none 0 0 0 0", g_host, g_filePort, rel);
    }

    ::close(lfd);
    ::unlink(path.c_str());
    return 0;
}

/* ---------------- 客户端 ---------------- */

int serveClientRequest(const std::string& host, uint16_t filePort,
                       const std::string& commandLine, std::string& response)
{
    const std::string path = serveSocketPath(host, filePort);
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_un sa = {};
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, path.c_str(), sizeof(sa.sun_path) - 1);
    if (::connect(fd, (sockaddr*)&sa, sizeof(sa)) != 0) {
        ::close(fd);
        return -1;
    }

    timeval tv = { 60, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (!sendFramed(fd, commandLine)) { ::close(fd); return -1; }
    std::string resp;
    if (!recvFramed(fd, resp)) { ::close(fd); return -1; }
    ::close(fd);
    if (resp.empty()) return -1;

    const char flag = resp[0];
    response = resp.substr(1);
    return flag == '0' ? 0 : 1;
}

bool serveStop(const std::string& host, uint16_t filePort)
{
    std::string resp;
    int rc = serveClientRequest(host, filePort, "shutdown", resp);
    return rc >= 0;
}
