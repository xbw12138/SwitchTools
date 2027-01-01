/*
 * cli.cpp
 * SwLink 命令行工具:通过 USB 或局域网操作 Switch SD 卡(列目录/上传/下载/NRO 推送)
 *
 * 用法见 usage()。路径以 / 开头表示 SD 卡根;本地目录上传/远端目录下载均递归。
 */
#include "usb_link.hpp"
#include "net_link.hpp"
#include "file_client.hpp"
#include "script.hpp"
#include "serve.hpp"
#include "stream_client.hpp"
#include "h264_decoder.hpp"
#include "jpeg_encoder.hpp"
#include "../../protocol/swlink_protocol.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <cerrno>

static void usage()
{
    printf(
        "用法: swlink-cli [全局选项] <命令> [参数]\n"
        "\n"
        "全局选项(放在命令前):\n"
        "  --host <IP>                  通过局域网连接(不填则走 USB)\n"
        "  --port <端口>                文件通道端口,默认 12347\n"
        "\n"
        "  ls    [路径]                 列出 SD 卡目录(默认 /)\n"
        "  get   <远端> <本地>          下载文件;远端为目录时递归下载到本地目录\n"
        "  put   <本地> [远端目录或路径] 上传文件或目录(递归);目标是已存在目录则拼文件名,否则作为完整路径\n"
        "  nro   <本地.nro> [远端路径]  写入 NRO,默认 switch/<文件名>\n"
        "  launch <本地.nro> [参数]     推送 NRO 并请求设备加载(实测需进 hbmenu 启动)\n"
        "  mkdir <远端目录>\n"
        "  rm    <远端> [--dir]         删除文件或目录(递归)\n"
        "  mv    <远端旧> <远端新>\n"
        "  df                            显示 SD 卡容量\n"
        "  key   <按键>                 注入按键到前台应用(见下表,可逗号组合)\n"
        "        keydown <按键>          持续按住(打游戏移动/开火需要)\n"
        "        keyup   <按键>          释放\n"
        "  auto  <按键脚本>              循环下发脚本,直到 --for 秒数或 Ctrl-C\n"
        "        --for <秒>              auto 跑多久;不填则一直跑到 Ctrl-C\n"
        "  act   <按键脚本>              按顺序走一遍脚本就退出(不循环)\n"
        "        (以上均只走文件通道,不开串流 —— 按键与画面完全解耦)\n"
        "  stick <lx> <ly> [rx] [ry]    摇杆模拟量(-32767..32767)\n"
        "                               方向键写死满量程,轻推慢走要走这个\n"
        "  state <按键串|none> [lx ly [rx ry]]\n"
        "                               原子控制器状态:一次请求同时写按键掩码与\n"
        "                               双摇杆(绝对快照,不是增量)。按键串用加号\n"
        "                               组合(a+b),none 表示不按;全 0 即全部释放。\n"
        "                               例:state a 16000 0  /  state none 0 0\n"
        "  touch <x> <y>                注入坐标点击(屏幕像素坐标)\n"
        "        --save <路径>          点击后存一张截图到该路径\n"
        "        --norm                 把 x/y 当 0-1 归一化值(乘 1280x720)\n"
        "  serve [--idle 秒]             常驻服务(Unix socket):注入命令自动走它,\n"
        "                               省掉每条命令起进程的开销;--stop 停止,\n"
        "                               默认空闲 300s 自动退;没起服务时自动回落直连\n"
        "  who                          枚举系统认到的手柄:每个的 buttons、\n"
        "                               两个摇杆、deviceType 与 interfaceType。\n"
        "                               查「注入成功但应用无反应」用 ——\n"
        "                               iface=2(Rail) 才与现有手柄合并\n"
        "  watch [--raw] [--fps N] [--quality N] [--audio 路径] [--once] [--out 路径]\n"
        "                               接收串流视频,Ctrl-C 停止。默认解码为 JPEG:\n"
        "                                 --out 文件  每帧原子覆盖该文件(Agent 读最新帧)\n"
        "                                 无 --out    写 stdout:连续模式为\n"
        "                                             [u32 小端长度][JPEG] 帧;\n"
        "                                             --once 为单张 JPEG 原字节\n"
        "                                 --fps N     最高出帧率,默认 10(有新帧才输出)\n"
        "                                 --quality N JPEG 质量 1-100,默认 80\n"
        "                                 --audio 路径 同时写入 PCM 音频(s16le/48kHz/立体声,\n"
        "                                             首帧画面输出后开始写,便于对齐视频)\n"
        "                                 --once      拿到第一帧就退出\n"
        "                                 --raw       不编码,输出 H.264 Annex-B 原始流\n"
        "                               只走视频通道(12345),可与 serve 同时使用;\n"
        "                               此时 SwLink.app 不能再连串流(单客户端)\n"
        "\n"
        "按键名:key  a b x y l r zl zr plus minus left up right down\n"
        "        stickl stickr                   摇杆按压\n"
        "        stickl-{left,up,right,down}     左摇杆方向(写模拟量)\n"
        "        stickr-{left,up,right,down}     右摇杆方向(写模拟量)\n"
        "        home capture(= shot)            系统键\n"
        "        加号 = 同时按  key l+r          一次按下 L 和 R\n"
        "        逗号 = 分步按  key down,a       先下移再确认\n"
        "\n"
        "注意:注入对 AnyCloud 与系统主菜单均已验证生效。掌机模式下\n"
        "        borealis 把方向键映射为 None,导航请用 stickl-*。\n"
        "        摇杆方向只写 analog_stick_l/r,由 HID 合成 padGetButtons() 的\n"
        "        伪方向键;buttons 里的 bit18/19 是 Home/Capture,故不再撞键。\n"
        "\n"
        "示例:\n"
        "  swlink-cli ls /switch\n"
        "  swlink-cli nro ./hbmenu.nro\n"
        "  swlink-cli put ./payload /switch\n"
        "  swlink-cli get /switch/logs ./logs\n"
        "  swlink-cli --host 192.168.31.164 ls /switch\n"
        "  swlink-cli key down\n"
        "  swlink-cli key down,a\n"
        "  swlink-cli key l+r\n"
        "  swlink-cli keydown stickl-right\n"
        "  swlink-cli stick 16000 0          # 轻推右走\n"
        "  swlink-cli stick 32767 0          # 推满冲刺\n"
        "  swlink-cli auto \"hold:stickl-right, a, wait:300\" --for 10\n"
        "  swlink-cli act \"down,a,stickl-right\"\n"
        "  swlink-cli touch 640 360\n"
        "  swlink-cli launch ./cloud.nro\n");
}

/* Ctrl-C 停止标志。循环靠它及时退出 —— 没有的话要等下一个按键发完
   才看得到信号,人会觉得「按了没反应」 */
static volatile sig_atomic_t g_stop = 0;
static void onSigInt(int) { g_stop = 1; }
static bool stopRequested() { return g_stop != 0; }

static uint64_t nowMsMono()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

/* 下发一步。auto 与 act 共用,故抽出来 —— 两边的差别只在「循环还是一次性」,
   发法完全相同。返回 false 表示这一步失败 */
static bool sendStep(FileClient& files, const AutoStep& st, bool quiet)
{
    /* 两个维度分开:mode 来自 hold:/rel: 前缀(没前缀就是脉冲),
       目标由 stick 决定。故 hold:stick:… 能表达「一直轻推」 */
    const int mode = st.kind == 1 ? 1 : (st.kind == 2 ? 2 : 0);

    bool ok;
    if (st.stick) {
        ok = files.stick(st.lx, st.ly, st.rx, st.ry, mode);
        if (!ok && !quiet)
            fprintf(stderr, "摇杆 L(%d,%d) R(%d,%d) 失败: %s\n",
                    st.lx, st.ly, st.rx, st.ry, files.lastError().c_str());
    } else {
        const char* tag = mode == 1 ? "按下" : (mode == 2 ? "松开" : "脉冲");
        ok = mode == 1 ? files.keyDown(st.buttons)
           : mode == 2 ? files.keyUp(st.buttons)
                       : files.key(st.buttons);
        if (!ok && !quiet)
            fprintf(stderr, "%s 0x%llx 失败: %s\n", tag,
                    (unsigned long long)st.buttons, files.lastError().c_str());
    }
    return ok;
}

/* 循环下发脚本,直到 forSeconds 秒后或 Ctrl-C。
   步与步之间留 40ms:不留的话整个脚本在几十毫秒内跑完一圈,设备端
   hiddbg 每次都要一次 IPC,高频下发实测会把 sysmodule 打崩
   (2168-0008 / 0x10a8 assert) */
static bool runAuto(FileClient& files, const std::vector<AutoStep>& steps, int forSeconds)
{
    char hint[32] = "";
    if (forSeconds > 0) snprintf(hint, sizeof(hint), " %d 秒", forSeconds);
    printf("开始循环 %zu 步%s,Ctrl-C 停止\n", steps.size(), hint);

    const uint64_t startMs = nowMsMono();
    size_t idx = 0;
    uint64_t nextAt = 0;
    int n = 0;
    /* 同样的错误只说一次:每步 40ms,成功也打会瞬间刷满屏 */
    const char* lastErr = nullptr;

    while (!stopRequested()) {
        if (forSeconds > 0 && (double)(nowMsMono() - startMs) / 1000.0 > forSeconds)
            break;
        if (nowMsMono() < nextAt) { usleep(20 * 1000); continue; }

        const AutoStep& st = steps[idx];
        if (st.kind == 3) {
            nextAt = nowMsMono() + (uint64_t)st.ms;
        } else {
            /* quiet = true:每步 40ms,失败也打会瞬间刷满屏。
               同样的错误只说一次,恢复后再说下一次 */
            const bool ok = sendStep(files, st, true);
            const char* e = ok ? nullptr : files.lastError().c_str();
            if (e && (!lastErr || strcmp(lastErr, e) != 0)) {
                lastErr = e;
                fprintf(stderr, "%s\n", e);
            } else if (ok) {
                lastErr = nullptr;
            }
            nextAt = nowMsMono() + 40;
        }
        idx = (idx + 1) % steps.size();
        n++;
    }
    printf("共下发 %d 步\n", n);
    return true;
}

struct WatchOptions {
    bool raw = false;
    int fps = 10;
    int quality = 80;
    bool once = false;
    std::string outPath;   /* 空或 "-" 表示 stdout */
    std::string audioPath; /* 非空则同时录制 PCM 音频 */
};

/* 音频落盘:不经过 stdio 缓冲,进程被 kill 时已写数据也不会丢。
   gate 在首帧视频真正输出后打开,保证音画起点对齐。 */
struct WatchAudioWriter {
    int fd = -1;
    std::atomic<bool> gate{false};
    std::atomic<uint64_t> bytes{0};

    bool openPath(const std::string& path)
    {
        fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        return fd >= 0;
    }

    void writeBytes(const uint8_t* data, uint32_t len)
    {
        if (fd < 0 || !gate.load(std::memory_order_acquire)) return;
        size_t off = 0;
        while (off < len) {
            ssize_t n = write(fd, data + off, len - off);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (n == 0) break;
            off += (size_t)n;
        }
        bytes.fetch_add(off, std::memory_order_relaxed);
    }

    void closeFile()
    {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
    }

    ~WatchAudioWriter() { closeFile(); }
};

/* 原子覆盖写:先写 .tmp 再 rename,读方不会看到半张 JPEG */
static bool writeFileAtomic(const std::string& path, const uint8_t* data, size_t len)
{
    const std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, len, f) == len;
    if (fclose(f) != 0) ok = false;
    if (!ok) { remove(tmp.c_str()); return false; }
    if (rename(tmp.c_str(), path.c_str()) != 0) { remove(tmp.c_str()); return false; }
    return true;
}

/* 串流接收:复用 App 的 StreamClient(拆 18B 包头、丢错误包)。
   --raw: 把 H.264(Annex-B)原始字节写到 stdout/文件;
   默认:  解码为 JPEG,按 --fps 只输出有新帧的最新画面。
   注意:串流必须 handshake(wantVideo=true) 才会推视频;只开文件通道的
   普通命令不能握手,这里只对 watch 做。 */
static int runWatch(const std::string& host, const WatchOptions& opt)
{
    std::unique_ptr<Link> holder;
    if (!host.empty()) {
        auto net = std::make_unique<NetLink>();
        net->setEndpoint(host, 12345);
        if (!net->open()) {
            fprintf(stderr, "连接 %s:12345 失败: %s\n",
                    host.c_str(), net->lastError());
            return 1;
        }
        holder = std::move(net);
    } else {
        auto usb = std::make_unique<UsbLink>();
        if (!usb->open()) {
            fprintf(stderr, "连接 Switch 失败: %s\n", usb->lastError());
            return 1;
        }
        holder = std::move(usb);
    }
    Link& link = *holder;

    WatchAudioWriter audio;
    const bool wantAudio = !opt.audioPath.empty();
    if (wantAudio && !audio.openPath(opt.audioPath)) {
        fprintf(stderr, "打开音频输出文件失败: %s\n", opt.audioPath.c_str());
        link.close();
        return 1;
    }
    if (!link.handshake(true, wantAudio, wantAudio ? 3 : 0)) {
        fprintf(stderr, "串流握手失败: %s\n", link.lastError());
        link.close();
        return 1;
    }

    const bool toFile = !opt.outPath.empty() && opt.outPath != "-";
    const uint64_t t0 = nowMsMono();

    /* 管道对端关闭时别被 SIGPIPE 直接杀进程,自己看 fwrite 返回值 */
    signal(SIGPIPE, SIG_IGN);

    if (opt.raw) {
        FILE* out = stdout;
        if (toFile) {
            out = fopen(opt.outPath.c_str(), "wb");
            if (!out) {
                fprintf(stderr, "打开输出文件失败: %s\n", opt.outPath.c_str());
                link.close();
                return 1;
            }
        }

        std::atomic<uint64_t> packets{0}, bytes{0};
        std::atomic<bool> writeErr{false};
        std::atomic<bool> firstSeen{false};

        StreamClient stream(link);
        stream.start(
            [&](const uint8_t* d, uint32_t l, uint8_t) {
                if (!firstSeen.exchange(true)) {
                    fprintf(stderr, "收到首个视频包 %u 字节(耗时 %llu ms)\n",
                            l, (unsigned long long)(nowMsMono() - t0));
                }
                audio.gate.store(true, std::memory_order_release);
                if (fwrite(d, 1, l, out) != l) {
                    writeErr = true;
                    g_stop = 1;
                    return;
                }
                packets++;
                bytes += l;
            },
            [&](const uint8_t* d, uint32_t l) { audio.writeBytes(d, l); },
            []() {});

        fprintf(stderr, "串流已连接(Ctrl-C 停止)\n");
        while (!g_stop && stream.running())
            usleep(50 * 1000);

        /* 先记下是否异常断线,再 stop() 会把 running_ 置 false */
        const bool dropped = !g_stop && !stream.running();
        stream.stop();
        if (out == stdout) fflush(out);
        else fclose(out);
        link.close();

        const double secs = (double)(nowMsMono() - t0) / 1000.0;
        fprintf(stderr, "共收到 %llu 包 / %llu 字节,用时 %.2f 秒\n",
                (unsigned long long)packets.load(),
                (unsigned long long)bytes.load(), secs);
        if (wantAudio) {
            fprintf(stderr, "共写出音频 %llu 字节\n",
                    (unsigned long long)audio.bytes.load());
            audio.closeFile();
        }
        if (writeErr) {
            fprintf(stderr, "写出错(输出被关闭?)\n");
            return 1;
        }
        if (dropped) {
            fprintf(stderr, "串流连接已断开\n");
            return 1;
        }
        return 0;
    }

    /* ---- JPEG 模式 ---- */
    H264Decoder dec;
    if (!dec.init()) {
        fprintf(stderr, "H.264 解码器初始化失败\n");
        link.close();
        return 1;
    }

    std::atomic<bool> firstPkt{false};
    StreamClient stream(link);
    stream.start(
        [&](const uint8_t* d, uint32_t l, uint8_t) {
            if (!firstPkt.exchange(true)) {
                fprintf(stderr, "收到首个视频包 %u 字节(耗时 %llu ms)\n",
                        l, (unsigned long long)(nowMsMono() - t0));
            }
            dec.feed(d, l);
        },
        [&](const uint8_t* d, uint32_t l) { audio.writeBytes(d, l); },
        []() {});

    fprintf(stderr, "串流已连接(Ctrl-C 停止)\n");

    JpegEncoder enc;
    std::vector<uint8_t> yuv, jpg;
    uint64_t lastSeq = 0;
    uint64_t emitted = 0, outBytes = 0;
    bool writeErr = false;
    bool firstFrameLogged = false;
    const uint64_t intervalMs = (uint64_t)(1000 / opt.fps);
    uint64_t nextAt = 0;

    while (!g_stop && stream.running()) {
        if (!opt.once && intervalMs && nowMsMono() < nextAt) {
            usleep(2000);
            continue;
        }
        const uint64_t curSeq = dec.framesDecoded();
        if (curSeq == 0 || curSeq == lastSeq) {
            usleep(5000);
            continue;
        }

        int w = 0, h = 0;
        uint64_t gotSeq = 0;
        if (!dec.copyLatestYUV(yuv, w, h, &gotSeq) || gotSeq == lastSeq) {
            usleep(5000);
            continue;
        }
        lastSeq = gotSeq;

        if (!enc.encode(yuv.data(), w, h, opt.quality, jpg)) {
            fprintf(stderr, "JPEG 编码失败\n");
            writeErr = true;
            break;
        }
        if (!firstFrameLogged) {
            firstFrameLogged = true;
            fprintf(stderr, "首个解码帧 %dx%d(耗时 %llu ms)\n",
                    w, h, (unsigned long long)(nowMsMono() - t0));
        }

        if (toFile) {
            if (!writeFileAtomic(opt.outPath, jpg.data(), jpg.size())) {
                fprintf(stderr, "写出错: %s\n", opt.outPath.c_str());
                writeErr = true;
                break;
            }
        } else if (opt.once) {
            if (fwrite(jpg.data(), 1, jpg.size(), stdout) != jpg.size()) {
                writeErr = true;
                break;
            }
            fflush(stdout);
        } else {
            const uint32_t n = (uint32_t)jpg.size();
            const uint8_t hdr[4] = { (uint8_t)(n & 0xff), (uint8_t)((n >> 8) & 0xff),
                                     (uint8_t)((n >> 16) & 0xff), (uint8_t)((n >> 24) & 0xff) };
            if (fwrite(hdr, 1, 4, stdout) != 4 ||
                fwrite(jpg.data(), 1, jpg.size(), stdout) != jpg.size()) {
                writeErr = true;
                break;
            }
            fflush(stdout);
        }

        if (wantAudio && !audio.gate.load(std::memory_order_acquire)) {
            /* 首帧视频写入后再放行音频，避免音画起点错位。 */
            audio.gate.store(true, std::memory_order_release);
        }
        emitted++;
        outBytes += jpg.size();
        if (opt.once) break;
        nextAt = nowMsMono() + intervalMs;
    }

    const bool dropped = !g_stop && !writeErr && !stream.running();
    stream.stop();
    dec.shutdown();
    link.close();

    const double secs = (double)(nowMsMono() - t0) / 1000.0;
    fprintf(stderr, "共输出 %llu 帧 / %llu 字节,用时 %.2f 秒\n",
            (unsigned long long)emitted, (unsigned long long)outBytes, secs);
    if (wantAudio) {
        fprintf(stderr, "共写出音频 %llu 字节\n",
                (unsigned long long)audio.bytes.load());
        audio.closeFile();
    }
    if (writeErr) return 1;
    if (dropped) {
        fprintf(stderr, "串流连接已断开\n");
        return 1;
    }
    if (opt.once && emitted == 0) {
        fprintf(stderr, "未收到可解码帧\n");
        return 1;
    }
    return 0;
}

/* Switch 掌机屏物理分辨率。相册截图与之 1:1(实测 1280x720),
   而 borealis 的 ORIGINAL_WINDOW_WIDTH/HEIGHT 也是 1280x720,
   即 windowScale == 1,故截图像素坐标可直接喂给 touch,无需换算。 */
#define SWLINK_SCREEN_W 1280
#define SWLINK_SCREEN_H 720

/* 统一成设备端要求的格式:以 / 开头,根目录为 "/" */
static std::string normRemote(const std::string& p)
{
    if (p.empty()) return "/";
    std::string s = p;
    if (s[0] != '/') s.insert(s.begin(), '/');
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

static std::string joinRemote(const std::string& dir, const std::string& name)
{
    if (dir == "/" || dir.empty()) return "/" + name;
    return dir + "/" + name;
}

static std::string baseName(const std::string& p)
{
    size_t pos = p.find_last_of('/');
    std::string s = (pos == std::string::npos) ? p : p.substr(pos + 1);
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

static std::string dirName(const std::string& p)
{
    size_t pos = p.find_last_of('/');
    if (pos == std::string::npos) return ".";
    if (pos == 0) return "/";
    return p.substr(0, pos);
}

static std::string joinLocal(const std::string& dir, const std::string& name)
{
    if (dir.empty()) return name;
    if (dir.back() == '/') return dir + name;
    return dir + "/" + name;
}

/* 取相册里最新一张 jpg。相册按 年/月/日 分层。
   截图落在 emuMMC 相册而非 SD 卡根(/Nintendo/Album 通常为空) */
static std::string latestAlbumJpeg(FileClient& files)
{
    char dir[64];
    time_t now = time(nullptr);
    struct tm* lt = localtime(&now);
    snprintf(dir, sizeof(dir), "/emuMMC/SD00/Nintendo/Album/%d/%02d/%02d",
             lt->tm_year + 1900, lt->tm_mon + 1, lt->tm_mday);

    std::vector<FtEntry> entries;
    if (!files.list(dir, entries)) return std::string();

    /* 相册文件名以时间戳开头(如 2026123102404900-<hash>.jpg),
       故字典序最大者即最新。不依赖 mtime —— 协议没有 stat 时间戳 */
    std::string best;
    for (const FtEntry& e : entries) {
        if (e.type != 2) continue;
        const size_t n = e.name.size();
        if (n < 4 || e.name.compare(n - 4, 4, ".jpg") != 0) continue;
        if (best.empty() || e.name > best) best = e.name;
    }
    return best.empty() ? std::string() : joinRemote(dir, best);
}

static bool localIsDir(const std::string& path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

/* 递归创建本地目录(类似 mkdir -p) */
static bool makeLocalDirs(const std::string& path)
{
    if (path.empty() || path == "/") return true;
    if (localIsDir(path)) return true;

    const std::string parent = dirName(path);
    if (parent != path && !makeLocalDirs(parent)) return false;
    return mkdir(path.c_str(), 0755) == 0 || localIsDir(path);
}

static void progress(const char* what, uint64_t done, uint64_t total)
{
    if (total == 0) return;
    fprintf(stderr, "\r%s %llu/%llu (%d%%)   ", what,
            (unsigned long long)done, (unsigned long long)total,
            (int)(done * 100 / total));
    if (done >= total) fputc('\n', stderr);
    fflush(stderr);
}

/* 远端建目录:已存在则视为成功 */
static bool makeRemoteDir(FileClient& files, const std::string& remote)
{
    uint8_t type = 0;
    uint64_t size = 0;
    if (files.stat(remote, type, size) && type == 1)
        return true;
    return files.mkdir(remote);
}

/* 上传单个文件 */
static bool uploadFile(FileClient& files, const std::string& local, const std::string& remote)
{
    const std::string name = baseName(local);
    return files.writeFile(local, remote, [&](uint64_t done, uint64_t total) {
        progress(name.c_str(), done, total);
    });
}

/* 递归上传:目录先建目录,再逐项处理 */
static bool uploadPath(FileClient& files, const std::string& local, const std::string& remote)
{
    if (!localIsDir(local)) {
        if (!uploadFile(files, local, remote)) {
            fprintf(stderr, "上传失败 %s: %s\n", local.c_str(), files.lastError().c_str());
            return false;
        }
        return true;
    }

    if (!makeRemoteDir(files, remote)) {
        fprintf(stderr, "创建目录失败 %s: %s\n", remote.c_str(), files.lastError().c_str());
        return false;
    }

    DIR* d = opendir(local.c_str());
    if (!d) {
        fprintf(stderr, "无法读取本地目录 %s\n", local.c_str());
        return false;
    }

    bool ok = true;
    while (struct dirent* ent = readdir(d)) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        const std::string l = joinLocal(local, ent->d_name);
        const std::string r = joinRemote(remote, ent->d_name);
        if (!uploadPath(files, l, r)) { ok = false; break; }
    }
    closedir(d);
    return ok;
}

/* 递归下载 */
static bool downloadPath(FileClient& files, const std::string& remote, const std::string& local)
{
    uint8_t type = 0;
    uint64_t size = 0;
    if (!files.stat(remote, type, size)) {
        fprintf(stderr, "读取 %s 失败: %s\n", remote.c_str(), files.lastError().c_str());
        return false;
    }

    if (type == 2) {
        /* 本地参数若已是目录,则把远端文件名拼进去 */
        std::string target = local;
        struct stat st;
        if (stat(local.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
            target = joinLocal(local, baseName(remote));
        if (!makeLocalDirs(dirName(target))) {
            fprintf(stderr, "无法创建本地目录 %s\n", dirName(target).c_str());
            return false;
        }
        const std::string name = baseName(remote);
        if (!files.readFile(remote, target, [&](uint64_t done, uint64_t total) {
                progress(name.c_str(), done, total);
            })) {
            fprintf(stderr, "下载失败 %s: %s\n", remote.c_str(), files.lastError().c_str());
            return false;
        }
        return true;
    }

    if (!makeLocalDirs(local)) {
        fprintf(stderr, "无法创建本地目录 %s\n", local.c_str());
        return false;
    }

    std::vector<FtEntry> entries;
    if (!files.list(remote, entries)) {
        fprintf(stderr, "列目录失败 %s: %s\n", remote.c_str(), files.lastError().c_str());
        return false;
    }

    bool ok = true;
    for (const FtEntry& e : entries) {
        const std::string r = joinRemote(remote, e.name);
        const std::string l = joinLocal(local, e.name);
        if (!downloadPath(files, r, l)) { ok = false; break; }
    }
    return ok;
}

int main(int argc, char** argv)
{
    std::string host;
    uint16_t filePort = 0;
    std::string saveShot;    /* --save:点击后把截图拉到本地 */
    bool normCoord = false;  /* --norm:把 x/y 当 0-1 归一化值 */
    int autoFor = 0;         /* --for:auto 循环多少秒后停,0 = 直到 Ctrl-C */
    std::vector<char*> args;
    args.push_back(argv[0]);
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--host" || a == "-H") {
            if (i + 1 >= argc) {
                fprintf(stderr, "--host 需要 IP 地址\n");
                return 1;
            }
            host = argv[++i];
        } else if (a.rfind("--host=", 0) == 0) {
            host = a.substr(7);
        } else if (a == "--port" || a == "-P") {
            if (i + 1 >= argc) {
                fprintf(stderr, "--port 需要端口号\n");
                return 1;
            }
            filePort = (uint16_t)atoi(argv[++i]);
        } else if (a.rfind("--port=", 0) == 0) {
            filePort = (uint16_t)atoi(a.c_str() + 7);
        } else if (a == "--save") {
            if (i + 1 >= argc) {
                fprintf(stderr, "--save 需要路径\n");
                return 1;
            }
            saveShot = argv[++i];
        } else if (a.rfind("--save=", 0) == 0) {
            saveShot = a.substr(7);
        } else if (a == "--norm") {
            normCoord = true;
        } else if (a == "--for") {
            if (i + 1 >= argc) {
                fprintf(stderr, "--for 需要秒数\n");
                return 1;
            }
            autoFor = atoi(argv[++i]);
        } else if (a.rfind("--for=", 0) == 0) {
            autoFor = atoi(a.c_str() + 6);
        } else {
            args.push_back(argv[i]);
        }
    }
    argc = (int)args.size();
    argv = args.data();

    /* Ctrl-C 要能被 auto 循环读到 —— 默认处置直接杀进程,
       还会留下没清理的连接 */
    signal(SIGINT, onSigInt);

    if (argc < 2) {
        usage();
        return 1;
    }

    const std::string cmd = argv[1];
    if (cmd == "-h" || cmd == "--help" || cmd == "help") {
        usage();
        return 0;
    }

    /* 常驻服务:注入命令自动走 Unix socket,省掉每条命令起进程的 ~20ms。
       没有服务时下面的 serveClientRequest 返回 -1,自动回落直连 */
    if (cmd == "serve") {
        bool stop = false;
        int idleSec = 300;
        for (int i = 2; i < argc; i++) {
            const std::string a = argv[i];
            if (a == "--stop") stop = true;
            else if (a == "--idle" && i + 1 < argc) idleSec = atoi(argv[++i]);
            else if (a.rfind("--idle=", 0) == 0) idleSec = atoi(a.c_str() + 7);
        }
        if (stop) {
            if (serveStop(host, filePort)) { printf("已停止\n"); return 0; }
            fprintf(stderr, "没有 serve 在运行\n");
            return 1;
        }
        return serveMain(host, filePort, idleSec);
    }

    if (cmd == "watch") {
        WatchOptions o;
        bool jpeg = false;
        for (int i = 2; i < argc; i++) {
            const std::string a = argv[i];
            if (a == "--raw") o.raw = true;
            else if (a == "--jpeg") jpeg = true;
            else if (a == "--once") o.once = true;
            else if (a == "--out" && i + 1 < argc) o.outPath = argv[++i];
            else if (a.rfind("--out=", 0) == 0) o.outPath = a.substr(6);
            else if (a == "--audio" && i + 1 < argc) o.audioPath = argv[++i];
            else if (a.rfind("--audio=", 0) == 0) o.audioPath = a.substr(8);
            else if (a == "--fps" && i + 1 < argc) o.fps = atoi(argv[++i]);
            else if (a.rfind("--fps=", 0) == 0) o.fps = atoi(a.c_str() + 6);
            else if (a == "--quality" && i + 1 < argc) o.quality = atoi(argv[++i]);
            else if (a.rfind("--quality=", 0) == 0) o.quality = atoi(a.c_str() + 10);
            else {
                fprintf(stderr, "未知的 watch 参数: %s\n", a.c_str());
                return 1;
            }
        }
        if (o.fps < 1 || o.fps > 60) {
            fprintf(stderr, "--fps 必须在 1..60\n");
            return 1;
        }
        if (o.quality < 1 || o.quality > 100) {
            fprintf(stderr, "--quality 必须在 1..100\n");
            return 1;
        }
        if (o.raw && (o.once || jpeg)) {
            fprintf(stderr, "--raw 不能与 --once/--jpeg 同用\n");
            return 1;
        }
        return runWatch(host, o);
    }

    /* 注入类命令优先交给常驻服务 */
    {
        static const char* kRouted[] = { "key", "keydown", "keyup", "stick", "state", "touch", "who" };
        bool routed = false;
        for (const char* r : kRouted)
            if (cmd == r) { routed = true; break; }
        if (routed) {
            std::string line = cmd;
            for (int i = 2; i < argc; i++) { line += ' '; line += argv[i]; }
            std::string resp;
            const int rc = serveClientRequest(host, filePort, line, resp);
            if (rc >= 0) {
                FILE* f = (rc == 0) ? stdout : stderr;
                if (!resp.empty()) {
                    fwrite(resp.data(), 1, resp.size(), f);
                    if (resp.back() != '\n') fputc('\n', f);
                }
                return rc;
            }
        }
    }

    std::unique_ptr<Link> linkHolder;
    if (!host.empty()) {
        auto net = std::make_unique<NetLink>();
        net->setEndpoint(host, 12345); /* 串流端口不参与文件操作,仅记录 IP */
        if (filePort) net->setFilePort(filePort);
        printf("通过局域网连接 %s 的文件通道(端口 %u)\n",
               host.c_str(), (unsigned)(filePort ? filePort : 12347));
        linkHolder = std::move(net);
    } else {
        auto usb = std::make_unique<UsbLink>();
        if (!usb->open()) {
            fprintf(stderr, "连接 Switch 失败: %s\n", usb->lastError());
            return 1;
        }
        linkHolder = std::move(usb);
    }
    Link& link = *linkHolder;
    /*
     * 不握手:文件接口由设备端独立线程服务,与串流会话无关。
     * 握手反而会把设备置为"已连接",客户端退出后设备无从感知(没有视频可写),
     * 下次就再也收不到 HELLO,只能重启主机。
     */

    FileClient files(link);
    bool ok = true;

    if (cmd == "ls") {
        const std::string remote = normRemote(argc > 2 ? argv[2] : "/");
        std::vector<FtEntry> entries;
        if (!files.list(remote, entries)) {
            fprintf(stderr, "列目录失败: %s\n", files.lastError().c_str());
            ok = false;
        } else {
            printf("%s:\n", remote.c_str());
            for (const FtEntry& e : entries) {
                if (e.type == 1)
                    printf("  [目录] %s\n", e.name.c_str());
                else
                    printf("  %12llu  %s\n", (unsigned long long)e.size, e.name.c_str());
            }
            printf("共 %zu 项\n", entries.size());
        }
    } else if (cmd == "get") {
        if (argc < 4) { usage(); ok = false; }
        else ok = downloadPath(files, normRemote(argv[2]), argv[3]);
    } else if (cmd == "put") {
        if (argc < 3) { usage(); ok = false; }
        else {
            const std::string local = argv[2];
            std::string remote;
            if (argc > 3) {
                const std::string arg = normRemote(argv[3]);
                uint8_t t = 0;
                uint64_t sz = 0;
                /* 目标若已是目录则拼文件名,否则视为完整目标路径 */
                remote = (files.stat(arg, t, sz) && t == 1)
                    ? joinRemote(arg, baseName(local)) : arg;
            } else {
                remote = joinRemote("/", baseName(local));
            }
            ok = uploadPath(files, local, remote);
        }
    } else if (cmd == "nro") {
        if (argc < 3) { usage(); ok = false; }
        else {
            const std::string local = argv[2];
            const std::string remote = normRemote(argc > 3 ? argv[3] : "switch/" + baseName(local));
            if (!makeRemoteDir(files, "/switch")) ok = false;
            else {
                printf("推送 %s -> %s\n", local.c_str(), remote.c_str());
                ok = uploadFile(files, local, remote);
                if (ok) printf("完成,在 Switch 的 hbmenu 中即可看到它\n");
            }
        }
    } else if (cmd == "launch") {
        /* 抄 nxlink:推送 nro 后直接让设备加载,不用进 hbmenu 手选。
           可选第二参数传 nro 启动参数(应用需自行解析 argv) */
        if (argc < 3) { usage(); ok = false; }
        else {
            const std::string local = argv[2];
            const std::string remote = normRemote("switch/" + baseName(local));
            const std::string args = argc > 3 ? argv[3] : std::string();
            if (!makeRemoteDir(files, "/switch")) ok = false;
            else if (!uploadFile(files, local, remote)) {
                fprintf(stderr, "推送失败: %s\n", files.lastError().c_str());
                ok = false;
            } else {
                printf("已推送 %s,启动中…\n", remote.c_str());
                ok = files.launch(remote, args);
                if (ok) printf("完成\n");
                else fprintf(stderr, "启动失败: %s\n", files.lastError().c_str());
            }
        }
    } else if (cmd == "mkdir") {
        if (argc < 3) { usage(); ok = false; }
        else if (!files.mkdir(normRemote(argv[2]))) {
            fprintf(stderr, "创建目录失败: %s\n", files.lastError().c_str());
            ok = false;
        }
    } else if (cmd == "rm") {
        if (argc < 3) { usage(); ok = false; }
        else {
            const bool dir = argc > 3 && strcmp(argv[3], "--dir") == 0;
            if (!files.remove(normRemote(argv[2]), dir)) {
                fprintf(stderr, "删除失败: %s\n", files.lastError().c_str());
                ok = false;
            }
        }
    } else if (cmd == "mv") {
        if (argc < 4) { usage(); ok = false; }
        else if (!files.rename(normRemote(argv[2]), normRemote(argv[3]))) {
            fprintf(stderr, "重命名失败: %s\n", files.lastError().c_str());
            ok = false;
        }
    } else if (cmd == "key") {
        if (argc < 3) { usage(); ok = false; }
        else {
            /* 逗号 = 分步:一个 token 发一次,前一次抬起后才按下后一次。
               整串 OR 成一个掩码会丢掉分步语义 —— down,a 本该是
               「先下移再确认」,OR 起来就成了同时按。
               parseKey 只做加号合成,这里自己按逗号拆 */
            const std::string spec = argv[2];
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
                if (!parseCombo(token, buttons)) { ok = false; break; }
                printf("注入按键 0x%llx\n", (unsigned long long)buttons);
                if (!files.key(buttons)) {
                    fprintf(stderr, "注入失败: %s\n", files.lastError().c_str());
                    ok = false;
                    break;
                }
            }
            if (ok) printf("完成\n");
        }
    } else if (cmd == "keydown" || cmd == "keyup") {
        /* key 是 250ms 脉冲,打游戏移动/开火需要持续输入:keydown 之后一直
           保持,keyup 才松开。两者与 key 一样只走文件通道,不开串流 */
        if (argc < 3) { usage(); ok = false; }
        else {
            uint64_t buttons = 0;
            if (!parseKeyCombo(argv[2], buttons)) ok = false;
            else {
                const bool down = cmd == "keydown";
                ok = down ? files.keyDown(buttons) : files.keyUp(buttons);
                if (!ok)
                    fprintf(stderr, "%s失败: %s\n", down ? "按下" : "松开",
                            files.lastError().c_str());
                else
                    printf("%s 0x%llx,完成\n", down ? "按下" : "松开",
                           (unsigned long long)buttons);
            }
        }
    } else if (cmd == "auto") {
        /* 循环下发脚本直到 --for 秒数或 Ctrl-C。参考 MiniSkydive 的
           「持续观察 + 快速动作」循环 —— 打游戏要的就是这个。
           同样只走文件通道,不碰串流 */
        std::vector<AutoStep> steps;
        if (argc < 3 || !parseAutoScript(argv[2], steps)) {
            fprintf(stderr, "用法: auto <按键脚本> [--for 秒]\n");
            fprintf(stderr, "  例: auto \"hold:stick:16000x0, a, wait:300\" --for 10\n");
            fprintf(stderr, "  项: 键=脉冲  hold:键=按住  rel:键=释放  wait:毫秒=等待\n");
            fprintf(stderr, "      stick:lx×ly(或 lx×ly×rx×ry)=摇杆模拟量\n");
            ok = false;
        } else if (runAuto(files, steps, autoFor)) {
            ok = true;
        } else {
            ok = false;
        }
    } else if (cmd == "act") {
        /* 与 auto 的区别:act 按顺序把脚本走完一遍就退出,不循环。
           适合「进菜单 → 确认 → 选人」这种确定的一次性序列 */
        std::vector<AutoStep> steps;
        if (argc < 3 || !parseAutoScript(argv[2], steps)) {
            fprintf(stderr, "用法: act <按键脚本>\n");
            fprintf(stderr, "  例: act \"down,a,stick:16000x0\"\n");
            fprintf(stderr, "  项: 键=脉冲  hold:键=按住  rel:键=释放  wait:毫秒=等待\n");
            fprintf(stderr, "      stick:lx×ly(或 lx×ly×rx×ry)=摇杆模拟量\n");
            ok = false;
        } else {
            ok = true;
            for (const AutoStep& st : steps) {
                if (stopRequested()) break;
                if (st.kind == 3) { usleep(st.ms * 1000); continue; }
                /* 一次性序列:每步都出声,好对上是哪一步没到位 */
                if (!sendStep(files, st, false)) { ok = false; break; }
                if (st.stick)
                    printf("摇杆 L(%d,%d) R(%d,%d)\n", st.lx, st.ly, st.rx, st.ry);
                else
                    printf("按键 0x%llx\n", (unsigned long long)st.buttons);
            }
        }
    } else if (cmd == "touch") {
        if (argc < 4) { usage(); ok = false; }
        else {
            /* 归一化写法用 atof(atoi 会把 "0.5" 截成 0);
               像素写法则两者等价,故统一用 atof */
            double dx = atof(argv[2]);
            double dy = atof(argv[3]);
            int x = normCoord ? (int)(dx * SWLINK_SCREEN_W) : (int)dx;
            int y = normCoord ? (int)(dy * SWLINK_SCREEN_H) : (int)dy;
            printf("注入触摸 (%d, %d)\n", x, y);
            ok = files.touch(x, y);
            if (!ok) fprintf(stderr, "注入失败: %s\n", files.lastError().c_str());
            else printf("完成\n");

            /* 点击后回存一张截图,供视觉断言与下一步坐标定位 */
            if (ok && !saveShot.empty()) {
                std::string remote = latestAlbumJpeg(files);
                if (remote.empty()) {
                    fprintf(stderr, "找不到相册截图,无法 --save\n");
                    ok = false;
                } else if (!downloadPath(files, remote, saveShot)) {
                    fprintf(stderr, "保存截图失败: %s\n", files.lastError().c_str());
                    ok = false;
                } else {
                    printf("截图 -> %s\n", saveShot.c_str());
                }
            }
        }
    } else if (cmd == "stick") {
        /* 摇杆模拟量。与八方向键名(stickl-right)的区别是幅度可控:
           方向键写死满量程,等于永远在冲刺,轻推慢走做不到。
             stick <lx> <ly>            只写左摇杆(右摇杆归零)
             stick <lx> <ly> <rx> <ry>  两个摇杆都写
           分量范围 -32767..32767;y 轴向下为正(Switch 原始约定) */
        if (argc < 4) { usage(); ok = false; }
        else {
            int lx = atoi(argv[2]), ly = atoi(argv[3]);
            int rx = argc > 4 ? atoi(argv[4]) : 0;
            int ry = argc > 5 ? atoi(argv[5]) : 0;
            printf("注入摇杆 L(%d,%d) R(%d,%d)\n", lx, ly, rx, ry);
            ok = files.stick(lx, ly, rx, ry);
            if (!ok) fprintf(stderr, "注入失败: %s\n", files.lastError().c_str());
            else printf("完成\n");
        }
    } else if (cmd == "state") {
        /* state <按键串|none> [lx ly [rx ry]]:一次写完整控制器状态 */
        if (argc < 3) { usage(); ok = false; }
        else {
            const std::string spec = argv[2];
            uint64_t keys = 0;
            if (!(spec == "none" || spec == "-" || spec == "0")) {
                if (!parseKeyCombo(spec, keys)) ok = false;
            }
            const int nargs = argc - 3;
            int lx = 0, ly = 0, rx = 0, ry = 0;
            if (ok && nargs != 0 && nargs != 2 && nargs != 4) {
                fprintf(stderr, "state 按键串后需 0、2 或 4 个摇杆分量\n");
                ok = false;
            }
            if (ok && nargs >= 2) {
                lx = atoi(argv[3]); ly = atoi(argv[4]);
                if (nargs == 4) { rx = atoi(argv[5]); ry = atoi(argv[6]); }
                const auto inRange = [](int v) { return v >= -32767 && v <= 32767; };
                if (!inRange(lx) || !inRange(ly) || !inRange(rx) || !inRange(ry)) {
                    fprintf(stderr, "摇杆分量必须在 -32767..32767\n");
                    ok = false;
                }
            }
            if (ok) {
                printf("注入状态 keys=0x%llx L(%d,%d) R(%d,%d)\n",
                       (unsigned long long)keys, lx, ly, rx, ry);
                ok = files.state(keys, lx, ly, rx, ry);
                if (!ok) fprintf(stderr, "注入失败: %s\n", files.lastError().c_str());
                else printf("完成\n");
            }
        }
    } else if (cmd == "who") {
        /* 诊断:每个玩家位上坐着什么手柄。
           查「注入后真手柄失效」—— 虚拟手柄挂的是 FullKey3 + Bluetooth,
           libnx 注释写明只有 Rail 才与现有手柄合并,其余都是独立手柄。
           独立手柄会占一个玩家位,可能把真手柄挤成 2P 而游戏只读 1P */
        std::vector<FileClient::PadSlot> pads;
        if (!files.who(pads)) {
            fprintf(stderr, "查询失败: %s\n", files.lastError().c_str());
            ok = false;
        } else {
            printf("系统认到 %zu 个手柄:\n", pads.size());
            for (size_t i = 0; i < pads.size(); i++) {
                const FileClient::PadSlot& p = pads[i];
                /* 接口类型只有 Rail 才与现有手柄合并;Bluetooth/USB 都是
                   独立手柄,会独占一个玩家位 —— 这正是「注入成功但应用
                   毫无反应」的常见成因 */
                printf("  [%zu] buttons=0x%llx L(%d,%d) R(%d,%d) deviceType=%u iface=%u\n",
                       i, (unsigned long long)p.buttons,
                       p.analog_stick_l.x, p.analog_stick_l.y,
                       p.analog_stick_r.x, p.analog_stick_r.y,
                       (unsigned)p.deviceType, (unsigned)p.npadInterfaceType);
            }
        }
    } else if (cmd == "df") {
        uint64_t total = 0, freeSpace = 0;
        if (!files.statFs("/", total, freeSpace)) {
            fprintf(stderr, "读取容量失败: %s\n", files.lastError().c_str());
            ok = false;
        } else {
            printf("总容量 %.2f GB,可用 %.2f GB\n",
                   (double)total / (1024.0 * 1024.0 * 1024.0),
                   (double)freeSpace / (1024.0 * 1024.0 * 1024.0));
        }
    } else {
        fprintf(stderr, "未知命令: %s\n\n", cmd.c_str());
        usage();
        ok = false;
    }

    link.close();
    return ok ? 0 : 1;
}
