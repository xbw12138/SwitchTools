/*
 * cli.cpp
 * SwLink 命令行工具:通过 USB 或局域网操作 Switch SD 卡(列目录/上传/下载/NRO 推送)
 *
 * 用法见 usage()。路径以 / 开头表示 SD 卡根;本地目录上传/远端目录下载均递归。
 */
#include "usb_link.hpp"
#include "net_link.hpp"
#include "file_client.hpp"
#include "../../protocol/swlink_protocol.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>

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
        "  touch <x> <y>                注入坐标点击(屏幕像素坐标)\n"
        "        --save <路径>          点击后存一张截图到该路径\n"
        "        --norm                 把 x/y 当 0-1 归一化值(乘 1280x720)\n"
        "\n"
        "按键名:key  a b x y l r zl zr plus minus left up right down\n"
        "        stickl stickr stickl-{left,up} home capture(= shot = stickl-down)\n"
        "        stickr-{left,up,right,down}  右摇杆四位被 hiddbg 掩码挡掉,暂无效\n"
        "        组合示例 key down,a = 先下移再确认\n"
        "\n"
        "注意:注入对 AnyCloud 与系统主菜单均已验证生效。掌机模式下\n"
        "        borealis 把方向键映射为 None,导航请用 stickl-left/up。\n"
        "        bit18/19 有两重语义:HiddbgNpadButton 读作 Home/Capture,\n"
        "        HidNpadButton 读作左摇杆右/下。stickl-right 触发 Home 主菜单;\n"
        "        stickl-down 会同时截图和下推(buttons 与模拟量两条通道各自生效)。\n"
        "\n"
        "示例:\n"
        "  swlink-cli ls /switch\n"
        "  swlink-cli nro ./hbmenu.nro\n"
        "  swlink-cli put ./payload /switch\n"
        "  swlink-cli get /switch/logs ./logs\n"
        "  swlink-cli --host 192.168.31.164 ls /switch\n"
        "  swlink-cli key down\n"
        "  swlink-cli key down,a\n"
        "  swlink-cli touch 640 360\n"
        "  swlink-cli launch ./cloud.nro\n");
}

/* 按键名 -> HidNpadButton 位掩码。可逗号组合一次按多个键 */
static bool parseKey(const std::string& spec, uint64_t& out)
{
    static const struct { const char* name; uint64_t mask; } kMap[] = {
        { "a", SWLINK_KEY_A },           { "b", SWLINK_KEY_B },
        { "x", SWLINK_KEY_X },           { "y", SWLINK_KEY_Y },
        { "l", SWLINK_KEY_L },           { "r", SWLINK_KEY_R },
        { "zl", SWLINK_KEY_ZL },         { "zr", SWLINK_KEY_ZR },
        { "plus", SWLINK_KEY_PLUS },     { "minus", SWLINK_KEY_MINUS },
        { "left", SWLINK_KEY_DPAD_LEFT },{ "up", SWLINK_KEY_DPAD_UP },
        { "right", SWLINK_KEY_DPAD_RIGHT }, { "down", SWLINK_KEY_DPAD_DOWN },
        { "stickl", SWLINK_KEY_STICK_L },{ "stickr", SWLINK_KEY_STICK_R },
        { "stickl-left", SWLINK_KEY_STICK_L_LEFT },
        { "stickl-up", SWLINK_KEY_STICK_L_UP },
        /* bit18/19 各占两个名字:hiddbg 把这两位读作 Home/Capture,
           HidNpadButton 把它们读作左摇杆的右/下。真机确认系统按前者响应。 */
        { "stickl-right", SWLINK_KEY_STICK_L_RIGHT },
        { "home", SWLINK_KEY_HOME },
        { "stickl-down", SWLINK_KEY_STICK_L_DOWN },
        { "capture", SWLINK_KEY_CAPTURE },
        { "shot", SWLINK_KEY_CAPTURE },
        { "stickr-left", SWLINK_KEY_STICK_R_LEFT },
        { "stickr-up", SWLINK_KEY_STICK_R_UP },
        { "stickr-right", SWLINK_KEY_STICK_R_RIGHT },
        { "stickr-down", SWLINK_KEY_STICK_R_DOWN },
    };

    size_t pos = 0;
    bool any = false;
    while (pos <= spec.size()) {
        size_t comma = spec.find(',', pos);
        std::string token = spec.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        /* 去空白 */
        size_t b = token.find_first_not_of(" \t");
        size_t e = token.find_last_not_of(" \t");
        if (b != std::string::npos) token = token.substr(b, e - b + 1);

        if (!token.empty()) {
            bool matched = false;
            for (const auto& m : kMap) {
                if (token == m.name) { out |= m.mask; matched = true; any = true; break; }
            }
            if (!matched) {
                fprintf(stderr, "未知按键: %s\n", token.c_str());
                return false;
            }
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return any;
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
        } else {
            args.push_back(argv[i]);
        }
    }
    argc = (int)args.size();
    argv = args.data();

    if (argc < 2) {
        usage();
        return 1;
    }

    const std::string cmd = argv[1];
    if (cmd == "-h" || cmd == "--help" || cmd == "help") {
        usage();
        return 0;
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
            uint64_t buttons = 0;
            if (!parseKey(argv[2], buttons)) {
                ok = false;
            } else {
                printf("注入按键 0x%llx\n", (unsigned long long)buttons);
                ok = files.key(buttons);
                if (!ok) fprintf(stderr, "注入失败: %s\n", files.lastError().c_str());
                else printf("完成\n");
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
