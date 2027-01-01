/*
 * main.cpp
 * SwLink macOS 客户端:SDL2 + ImGui 界面,串流 / 文件 / NRO 推送 / 帮助 四页
 */
#include <atomic>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <chrono>
#include <dirent.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl2.h>
#include <imgui_impl_sdlrenderer2.h>

#include "link.hpp"
#include "usb_link.hpp"
#include "net_link.hpp"
#include "stream_client.hpp"
#include "video_decoder.hpp"
#include "audio_output.hpp"
#include "file_client.hpp"
#include "script.hpp"
#include "../../protocol/swlink_protocol.h"

/* ---------------- 配色 ---------------- */
#define COL_ACCENT      IM_COL32( 82,142,255,255)
#define COL_ACCENT_SOFT IM_COL32( 82,142,255, 38)
#define COL_OK          IM_COL32( 61,205,150,255)
#define COL_ERR         IM_COL32(255,107,107,255)
#define COL_TEXT        IM_COL32(230,234,240,255)
#define COL_TEXT_DIM    IM_COL32(150,158,172,255)
#define COL_TEXT_FAINT  IM_COL32(105,112,126,255)
#define COL_TOPBAR      IM_COL32( 20, 23, 29,255)
#define COL_SIDEBAR     IM_COL32( 17, 20, 25,255)
#define COL_PANEL       IM_COL32( 26, 30, 38,255)
#define COL_VIDEO_BG    IM_COL32(  9, 10, 13,255)
#define COL_ROW_SEL     IM_COL32( 82,142,255, 30)

/* 注入操作在后台线程跑:FileClient::request 是同步阻塞的,而 key/touch
   内部要睡 250ms 等应用完成一次 padUpdate。放 UI 线程会卡住整个 ImGui */
static std::atomic<bool> g_injectBusy{false};
static std::mutex g_injectMutex;      /* key/touch 与文件传输共用 ioMutex,别并发挤 */

/* 按键名 -> SwlinkKey 意图位掩码,与 mac/src/cli.cpp 的 parseKey 同一套。
   位定义见 protocol/swlink_protocol.h:bit0-15 实体键、bit16-23 摇杆方向
   (只写模拟量)、bit24/25 系统键 */
struct KeyBtn { const char* label; uint64_t mask; };

/* ---------------- 全局状态 ---------------- */
static UsbLink g_usbLink;
static NetLink g_netLink;
static Link* g_link = &g_usbLink;
static bool g_useWifi = false;
static StreamClient* g_stream = nullptr;
static VideoDecoder g_decoder;
static AudioOutput g_audio;
static FileClient* g_files = nullptr;

static ImFont* g_fontTitle = nullptr;
static float g_pixelScale = 1.0f;

static std::atomic<bool> g_connected{false};
static std::string g_status = "未连接";

/* 错误信息可能由后台线程写入,加锁保护 */
static std::mutex g_errMutex;
static std::string g_errorText;

/* Wi-Fi 连接面板 */
static char g_wifiIp[64] = "";
static int g_wifiPort = SWLINK_TCP_PORT;
static int g_wifiFilePort = SWLINK_FT_TCP_PORT;
static bool g_wifiPopup = false;
static std::vector<NetDevice> g_wifiDevices;
static std::mutex g_wifiDevMutex;
static std::atomic<bool> g_wifiScanning{false};

/* NRO 推送:本地 .nro 经 USB 文件通道写入 Switch 的 SD 卡 */
static char g_nxNroPath[512] = "";
static char g_nxSdPath[256] = "switch/";
static std::atomic<bool> g_nxBusy{false};
static std::atomic<int> g_nxPercent{0};
static std::mutex g_nxStatusMutex;
static std::string g_nxStatus;
static std::string g_nxLog;

static void setNxStatus(const std::string& s)
{
    std::lock_guard<std::mutex> lk(g_nxStatusMutex);
    g_nxStatus = s;
}

static std::string nxStatus()
{
    std::lock_guard<std::mutex> lk(g_nxStatusMutex);
    return g_nxStatus;
}

static void appendNxLog(const std::string& s)
{
    std::lock_guard<std::mutex> lk(g_nxStatusMutex);
    if (!g_nxLog.empty()) g_nxLog += '\n';
    g_nxLog += s;
}

static std::string nxLog()
{
    std::lock_guard<std::mutex> lk(g_nxStatusMutex);
    return g_nxLog;
}

static SDL_Window* g_window = nullptr;
/* 独立串流窗口(可拖到副屏/单独放大) */
static SDL_Window* g_vwin = nullptr;
static SDL_Renderer* g_vrend = nullptr;
static SDL_Texture* g_vtex = nullptr;
static uint64_t g_vframe = 0;
static int g_vtexW = 0, g_vtexH = 0;
static int g_page = 0;          /* 0 = 串流, 1 = 文件, 2 = NRO 推送, 3 = 帮助 */
static bool g_muted = false;
static float g_fps = 0.0f;

/* 实际接收码率采样(每 0.5s 更新一次) */
static Uint64 g_rxTick = 0;
static uint64_t g_rxLast = 0;
static double g_rxMBs = 0.0;
static std::atomic<int> g_videoPkts{0};   /* 收到的视频包计数 */
static double g_pktRate = 0.0;

static void setError(const std::string& s)
{
    std::lock_guard<std::mutex> lk(g_errMutex);
    g_errorText = s;
}

static std::string errorText()
{
    std::lock_guard<std::mutex> lk(g_errMutex);
    return g_errorText;
}

static void clearError()
{
    std::lock_guard<std::mutex> lk(g_errMutex);
    g_errorText.clear();
}

/* ---------------- 字体与主题 ---------------- */

/* 加载中文体。ImGui 内置字体只有 ASCII,不换字体中文全是乱码 */
/* UI 用到的全部汉字:ImGui 的"常用字"范围并不覆盖所有字形(如"屏"),
   缺字会渲染成方块,因此把界面实际出现的汉字补进字形范围 */
static const char kUiCjk[] =
    "一上下不与两个中串为主乱了交产人以件任优会传位住体余作使侧便保信停先免入全共关内再写出击分切列创初删到制刷前剩功加务动助包化匹区协单卡即压原双取口只可台右同名后否含启命和响器固图在地址型塞填声处备复多大失头夹始字存安完定客容小尚局层屏屑展属工左已带帧帮常并序底度延建开归当录影径待忽态总息慎戏成或截户手才打执找把折护拖持指按换据排接提搜操支改数文断新无旧时是有未本机材束条板染查标栏样根检次正此每气没法流浏消渲游滤灯点版状率现理生用由画界留略的目直码硬确示秒称程稍空窗立端等管类系索级纸线终结绘给统编置能自致色节若菜行表装要视览角解计认让议设误请读调谨象败质跨路载输边过运进远连迟选递通速避部配采里重量钮锁错锚键长间阻除集需静面音页顶项顺顿预频题首独闭显回"
    "域网搜索中填再使没鉴权络抖丢来花睡眠"
    "无线连接同一正在局域网设备未发现可手动填写端口重新取消暂请确认格式无效"
    "模式支持"
    /* 串流页按键区:摇杆/肩键/动作键等按钮标签用字 */
    "摇杆肩扳机方向系统截图面键动作择";

static void loadFonts()
{
    ImGuiIO& io = ImGui::GetIO();

    static const char* const kCandidates[] = {
        "/System/Library/Fonts/PingFang.ttc",
        "/System/Library/Fonts/Hiragino Sans GB.ttc",
        "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
        "/Library/Fonts/Arial Unicode.ttf",
    };

    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.PixelSnapH = true;

    /* 范围表要活得比字体久,存成静态 */
    static ImVector<ImWchar> ranges;
    ImFontGlyphRangesBuilder builder;
    builder.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
    builder.AddText(kUiCjk);
    /* 中文范围表与 kUiCjk 都不含这些符号字形,缺字时 ImGui 一律渲染成 '?'。
       踩过两次,都是加了按钮才发现字变成问号:
         · 方向键 ←↑→↓ (U+2190..U+2193)
         · 系统键 − ⌂ ▣ (U+2212 / U+2302 / U+25A3)
       新加按钮带符号时,先确认它在 ranges 里 */
    {
        const ImWchar arrows[] = { 0x2190, 0x2193, 0 };
        builder.AddRanges(arrows);
        /* AddRanges 要成对的 [min, max, 0],而这三个字符各自孤立 ——
           逐个 AddChar 更直白 */
        builder.AddChar(0x2212);   /* −  减号 */
        builder.AddChar(0x2302);   /* ⌂  Home */
        builder.AddChar(0x25A3);   /* ▣  截图 */
    }
    builder.BuildRanges(&ranges);

    for (const char* path : kCandidates) {
        FILE* fp = fopen(path, "rb");
        if (!fp) continue;
        fclose(fp);
        ImFont* body = io.Fonts->AddFontFromFileTTF(path, 17.0f, &cfg, ranges.Data);
        if (body) {
            g_fontTitle = io.Fonts->AddFontFromFileTTF(path, 22.0f, &cfg, ranges.Data);
            if (!g_fontTitle) g_fontTitle = body;
            return;
        }
    }

    ImFont* def = io.Fonts->AddFontDefault();
    g_fontTitle = def;
}

static void applyTheme()
{
    ImGuiStyle& s = ImGui::GetStyle();
    ImGui::StyleColorsDark();

    s.WindowPadding     = ImVec2(0, 0);
    s.WindowBorderSize  = 0;
    s.WindowRounding    = 0;
    s.ChildRounding     = 10;
    s.ChildBorderSize   = 1;
    s.PopupRounding     = 10;
    s.PopupBorderSize   = 1;
    s.FrameRounding     = 8;
    s.FrameBorderSize   = 0;
    s.GrabRounding      = 8;
    s.TabRounding       = 8;
    s.ScrollbarRounding = 8;
    s.ItemSpacing       = ImVec2(10, 10);
    s.ItemInnerSpacing  = ImVec2(8, 6);
    s.FramePadding      = ImVec2(12, 7);
    s.ScrollbarSize     = 12;
    s.SeparatorTextBorderSize = 0;

    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg]        = ImVec4(0.055f, 0.063f, 0.078f, 1.00f);
    c[ImGuiCol_ChildBg]         = ImVec4(0.075f, 0.086f, 0.106f, 1.00f);
    c[ImGuiCol_PopupBg]         = ImVec4(0.10f, 0.11f, 0.14f, 0.98f);
    c[ImGuiCol_Border]          = ImVec4(1.00f, 1.00f, 1.00f, 0.08f);
    c[ImGuiCol_Text]            = ImVec4(0.90f, 0.92f, 0.94f, 1.00f);
    c[ImGuiCol_TextDisabled]    = ImVec4(0.44f, 0.47f, 0.53f, 1.00f);
    c[ImGuiCol_FrameBg]         = ImVec4(0.13f, 0.15f, 0.18f, 1.00f);
    c[ImGuiCol_FrameBgHovered]  = ImVec4(0.17f, 0.19f, 0.23f, 1.00f);
    c[ImGuiCol_FrameBgActive]   = ImVec4(0.20f, 0.23f, 0.28f, 1.00f);
    c[ImGuiCol_Button]          = ImVec4(0.16f, 0.18f, 0.22f, 1.00f);
    c[ImGuiCol_ButtonHovered]   = ImVec4(0.21f, 0.24f, 0.30f, 1.00f);
    c[ImGuiCol_ButtonActive]    = ImVec4(0.25f, 0.29f, 0.36f, 1.00f);
    c[ImGuiCol_Header]          = ImVec4(0.16f, 0.20f, 0.27f, 1.00f);
    c[ImGuiCol_HeaderHovered]   = ImVec4(0.18f, 0.22f, 0.30f, 1.00f);
    c[ImGuiCol_HeaderActive]    = ImVec4(0.20f, 0.25f, 0.34f, 1.00f);
    c[ImGuiCol_TableHeaderBg]   = ImVec4(0.10f, 0.12f, 0.15f, 1.00f);
    c[ImGuiCol_TableRowBg]      = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    c[ImGuiCol_TableRowBgAlt]   = ImVec4(1.00f, 1.00f, 1.00f, 0.03f);
    c[ImGuiCol_TableBorderLight] = ImVec4(1.00f, 1.00f, 1.00f, 0.05f);
    c[ImGuiCol_ScrollbarBg]     = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    c[ImGuiCol_ScrollbarGrab]   = ImVec4(0.24f, 0.27f, 0.33f, 1.00f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.32f, 0.36f, 0.43f, 1.00f);
    c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.38f, 0.43f, 0.52f, 1.00f);
    c[ImGuiCol_Separator]       = ImVec4(1.00f, 1.00f, 1.00f, 0.08f);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.02f, 0.03f, 0.04f, 0.70f);
    c[ImGuiCol_NavHighlight]    = ImVec4(0.32f, 0.55f, 1.00f, 1.00f);
}

/* ---------------- 通用控件 ---------------- */

static bool accentButton(const char* label, const ImVec2& size = ImVec2(0, 0))
{
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.25f, 0.45f, 0.90f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.32f, 0.52f, 0.98f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.22f, 0.40f, 0.80f, 1.0f));
    const bool r = ImGui::Button(label, size);
    ImGui::PopStyleColor(3);
    return r;
}

static bool ghostButton(const char* label, const ImVec2& size = ImVec2(0, 0))
{
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.16f, 0.20f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.20f, 0.23f, 0.29f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.24f, 0.28f, 0.35f, 1.0f));
    const bool r = ImGui::Button(label, size);
    ImGui::PopStyleColor(3);
    return r;
}

static bool dangerButton(const char* label, const ImVec2& size = ImVec2(0, 0))
{
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.30f, 0.16f, 0.18f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.45f, 0.20f, 0.22f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.50f, 0.22f, 0.24f, 1.0f));
    const bool r = ImGui::Button(label, size);
    ImGui::PopStyleColor(3);
    return r;
}

/* 圆角小标签:显示通道 / 能力,不占交互 */
static void chip(const char* text, ImU32 color)
{
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 ts = ImGui::CalcTextSize(text);
    const float h = ts.y + 9.0f;
    const float w = ts.x + 20.0f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), (color & 0x00FFFFFFu) | 0x24000000u, h * 0.5f);
    dl->AddText(ImVec2(p.x + 10, p.y + 4), color, text);
    ImGui::Dummy(ImVec2(w, h));
}

/* ---------------- 文件页状态 ---------------- */

static char g_path[768] = "/";
static std::vector<FtEntry> g_entries;
static int g_selected = -1;              /* 主选中行 */
static std::vector<int> g_multi;         /* 多选行(Ctrl/Cmd 或 Shift 连选) */
static int g_anchor = -1;                /* Shift 连选锚点 */
static char g_filter[128] = {0};         /* 名称过滤 */
static std::vector<int> g_view;          /* 过滤后的条目下标 */
static std::string g_ftStatus;
static std::mutex g_ftMutex;
static std::atomic<bool> g_ftBusy{false};
static std::atomic<bool> g_ftCancel{false};
static std::atomic<bool> g_refreshRequest{false};
static std::atomic<uint64_t> g_ftDone{0};     /* 已传输字节 */
static std::atomic<uint64_t> g_ftTotal{0};    /* 本次任务总字节(未统计完时为 0) */
static std::atomic<uint64_t> g_sdTotal{0};    /* SD 总容量 */
static std::atomic<uint64_t> g_sdFree{0};     /* SD 剩余容量 */
static bool g_filesLoaded = false;       /* 首次进入文件页时自动列目录 */
static int g_ctxIndex = -1;              /* 右键菜单当前条目 */

static void refreshList();
static bool rowSelected(int idx);
static void clearSelection();
static void handleRowClick(int idx);
static void beginDownloadSelected();
static void beginUploadPaths(const std::vector<std::string>& locals);

static void setFtStatus(const std::string& s)
{
    std::lock_guard<std::mutex> lk(g_ftMutex);
    g_ftStatus = s;
}

static std::string ftStatus()
{
    std::lock_guard<std::mutex> lk(g_ftMutex);
    return g_ftStatus;
}

/* ---------------- 连接管理 ---------------- */

static void startWifiScan()
{
    if (g_wifiScanning.exchange(true))
        return;

    std::thread([]() {
        std::vector<NetDevice> found = netDiscover(1500);
        {
            std::lock_guard<std::mutex> lk(g_wifiDevMutex);
            g_wifiDevices = std::move(found);
        }
        g_wifiScanning = false;
    }).detach();
}

static bool connectDevice(bool wifi = false)
{
    clearError();

    if (wifi) {
        g_netLink.setEndpoint(g_wifiIp, (uint16_t)(g_wifiPort > 0 ? g_wifiPort : SWLINK_TCP_PORT));
        g_netLink.setFilePort((uint16_t)(g_wifiFilePort > 0 ? g_wifiFilePort : SWLINK_FT_TCP_PORT));
        g_link = &g_netLink;
    } else {
        g_link = &g_usbLink;
    }

    if (!g_link->open()) { setError(g_link->lastError()); return false; }
    if (!g_link->handshake(true, true, 3)) {
        setError(g_link->lastError());
        g_link->close();
        return false;
    }
    g_useWifi = wifi;

    if (!g_decoder.init()) { setError("解码器初始化失败"); g_link->close(); return false; }
    if (!g_audio.init())   { /* 音频失败不致命 */ }
    g_audio.setMuted(g_muted);

    g_files = g_link->supportsFileTransfer() ? new FileClient(*g_link) : nullptr;
    if (g_files)
        g_files->setCancelFlag(&g_ftCancel);
    g_ftCancel = false;
    g_connected = true;
    g_status = wifi ? "已连接,无线串流中" : "已连接,串流中";
    g_filesLoaded = false;   /* 首次进文件页时自动列根目录 */

    g_stream = new StreamClient(*g_link);
    g_stream->start(
        [](const uint8_t* d, uint32_t l, uint8_t) {
            g_videoPkts++;
            g_decoder.feed(d, l);
        },
        [](const uint8_t* d, uint32_t l) { g_audio.queue(d, l); },
        []() { g_connected = false; g_status = "连接已断开"; });
    return true;
}

static void disconnectDevice()
{
    if (g_stream) {
        g_stream->stop();
        delete g_stream;
        g_stream = nullptr;
    }
    g_audio.shutdown();
    g_decoder.shutdown();
    delete g_files; g_files = nullptr;
    g_link->close();
    g_connected = false;
    g_useWifi = false;
    g_status = "未连接";
    g_entries.clear();
    g_view.clear();
    clearSelection();
    g_filesLoaded = false;
    snprintf(g_path, sizeof(g_path), "/");
}

/* ---------------- 文件页 ---------------- */

static void refreshList()
{
    if (!g_files) return;
    g_entries.clear();
    clearSelection();
    if (!g_files->list(g_path, g_entries)) {
        setError(g_files->lastError());
        return;
    }
    clearError();

    /* 目录在前,同类按名称不区分大小写排序 */
    std::stable_sort(g_entries.begin(), g_entries.end(),
        [](const FtEntry& a, const FtEntry& b) {
            if (a.type != b.type) return a.type == 1;
            const size_t n = std::min(a.name.size(), b.name.size());
            for (size_t i = 0; i < n; i++) {
                const unsigned char ca = (unsigned char)std::tolower(a.name[i]);
                const unsigned char cb = (unsigned char)std::tolower(b.name[i]);
                if (ca != cb) return ca < cb;
            }
            return a.name.size() < b.name.size();
        });

    /* 顺便刷新 SD 剩余空间(失败不影响列表) */
    uint64_t total = 0, freeSpace = 0;
    if (g_files->statFs("/", total, freeSpace)) {
        g_sdTotal = total;
        g_sdFree = freeSpace;
    } else {
        g_files->lastError();   /* 旧固件不支持 STATFS,忽略 */
    }
}

/* 过滤 + 生成当前视图 */
static void buildView()
{
    g_view.clear();
    for (int i = 0; i < (int)g_entries.size(); i++) {
        if (!g_filter[0]) { g_view.push_back(i); continue; }
        std::string name = g_entries[i].name;
        std::string needle = g_filter;
        for (char& c : name) c = (char)std::tolower((unsigned char)c);
        for (char& c : needle) c = (char)std::tolower((unsigned char)c);
        if (name.find(needle) != std::string::npos) g_view.push_back(i);
    }
}

static bool rowSelected(int idx)
{
    if (idx == g_selected) return true;
    for (int v : g_multi)
        if (v == idx) return true;
    return false;
}

static void clearSelection()
{
    g_selected = -1;
    g_multi.clear();
    g_anchor = -1;
}

static void handleRowClick(int idx)
{
    ImGuiIO& io = ImGui::GetIO();
    const bool mod = io.KeyCtrl || io.KeySuper;

    if (io.KeyShift && g_anchor >= 0) {
        int a = -1, b = -1;
        for (int k = 0; k < (int)g_view.size(); k++) {
            if (g_view[k] == g_anchor) a = k;
            if (g_view[k] == idx) b = k;
        }
        if (a >= 0 && b >= 0) {
            if (a > b) std::swap(a, b);
            g_multi.clear();
            for (int k = a; k <= b; k++) g_multi.push_back(g_view[k]);
            g_selected = idx;
        }
        return;
    }

    if (mod) {
        if (rowSelected(idx)) {
            if (g_selected == idx) g_selected = -1;
            g_multi.erase(std::remove(g_multi.begin(), g_multi.end(), idx), g_multi.end());
        } else {
            if (g_selected >= 0) g_multi.push_back(g_selected);
            g_selected = idx;
        }
        g_anchor = idx;
        return;
    }

    g_multi.clear();
    g_selected = idx;
    g_anchor = idx;
}

/* 选中的全部条目下标(含主选中) */
static std::vector<int> selectedIndices()
{
    std::vector<int> out;
    if (g_selected >= 0 && g_selected < (int)g_entries.size()) out.push_back(g_selected);
    for (int v : g_multi)
        if (v >= 0 && v < (int)g_entries.size() &&
            std::find(out.begin(), out.end(), v) == out.end())
            out.push_back(v);
    return out;
}

static std::string joinPath(const std::string& dir, const std::string& name)
{
    std::string d = dir;
    if (d.empty()) d = "/";
    if (d.back() != '/') d += '/';
    return d + name;
}

static std::string humanSize(uint64_t bytes)
{
    char buf[64];
    if (bytes >= (uint64_t)1 << 30)
        snprintf(buf, sizeof(buf), "%.2f GB", (double)bytes / (double)((uint64_t)1 << 30));
    else if (bytes >= (uint64_t)1 << 20)
        snprintf(buf, sizeof(buf), "%.2f MB", (double)bytes / (double)((uint64_t)1 << 20));
    else if (bytes >= 1024)
        snprintf(buf, sizeof(buf), "%.1f KB", (double)bytes / 1024.0);
    else
        snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)bytes);
    return buf;
}

/* 剩余时间:秒 -> 人类可读 */
static std::string humanTime(double sec)
{
    char buf[32];
    if (sec <= 0 || sec > 86400.0)
        return "-";
    if (sec < 60)
        snprintf(buf, sizeof(buf), "%ds", (int)sec);
    else if (sec < 3600)
        snprintf(buf, sizeof(buf), "%dm%ds", (int)(sec / 60), (int)sec % 60);
    else
        snprintf(buf, sizeof(buf), "%dh%dm", (int)(sec / 3600), ((int)sec / 60) % 60);
    return buf;
}

/* 下载目录:优先 ~/Downloads */
static std::string downloadDir()
{
    const char* home = getenv("HOME");
    if (!home) return ".";
    std::string d = std::string(home) + "/Downloads";
    struct stat st;
    if (stat(d.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return d;
    return ".";
}

/* 展开 ~ 开头路径 */
static std::string expandHome(const std::string& p)
{
    if (p.empty() || p[0] != '~') return p;
    const char* home = getenv("HOME");
    if (!home) return p;
    return std::string(home) + p.substr(1);
}

/* ---------------- 无线连接面板 ---------------- */

static void drawWifiPopup()
{
    if (!g_wifiPopup)
        return;

    /* 允许从串流页的空状态按钮触发:外部只置标志,这里统一打开弹窗 */
    if (!ImGui::IsPopupOpen("无线连接###wifi_popup")) {
        ImGui::OpenPopup("无线连接###wifi_popup");
        startWifiScan();
    }

    ImGui::SetNextWindowSize(ImVec2(520, 0), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal("无线连接###wifi_popup", &g_wifiPopup,
                                ImGuiWindowFlags_AlwaysAutoResize)) {
        g_wifiPopup = false;
        return;
    }

    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT_DIM),
                       "Switch 与 Mac 需要连接同一个 Wi-Fi(建议 5GHz)");
    ImGui::Spacing();

    std::vector<NetDevice> devs;
    {
        std::lock_guard<std::mutex> lk(g_wifiDevMutex);
        devs = g_wifiDevices;
    }

    if (g_wifiIp[0] == 0 && !devs.empty()) {
        snprintf(g_wifiIp, sizeof(g_wifiIp), "%s", devs[0].ip.c_str());
        g_wifiPort = devs[0].port;
        if (devs[0].filePort)
            g_wifiFilePort = devs[0].filePort;
    }

    /* 设备列表:每台一行卡片,显示串流/文件端口 */
    ImGui::BeginChild("##devlist", ImVec2(0, devs.empty() ? 56.0f : 118.0f), true);
    if (g_wifiScanning.load()) {
        ImGui::TextDisabled("正在搜索局域网设备…");
    } else if (devs.empty()) {
        ImGui::TextDisabled("未自动发现设备,请在下方手动填写 IP");
    } else {
        ImGui::TextDisabled("发现 %d 台设备,点击选择:", (int)devs.size());
        for (const auto& d : devs) {
            char label[128];
            if (d.filePort)
                snprintf(label, sizeof(label), "%s   串流 %u · 文件 %u",
                         d.ip.c_str(), (unsigned)d.port, (unsigned)d.filePort);
            else
                snprintf(label, sizeof(label), "%s   串流 %u · 无文件通道",
                         d.ip.c_str(), (unsigned)d.port);

            ImGui::PushStyleColor(ImGuiCol_Header, IM_COL32(255, 255, 255, 10));
            const bool selected = (strcmp(g_wifiIp, d.ip.c_str()) == 0);
            if (ImGui::Selectable(label, selected, 0, ImVec2(0, 28))) {
                snprintf(g_wifiIp, sizeof(g_wifiIp), "%s", d.ip.c_str());
                g_wifiPort = d.port;
                g_wifiFilePort = d.filePort ? d.filePort : SWLINK_FT_TCP_PORT;
            }
            ImGui::PopStyleColor();
        }
    }
    ImGui::EndChild();

    ImGui::Spacing();
    ImGui::TextDisabled("串流端口");
    ImGui::SameLine(72);
    ImGui::SetNextItemWidth(96);
    ImGui::InputInt("##wifiport", &g_wifiPort, 0, 0);
    ImGui::SameLine(0, 16);
    ImGui::TextDisabled("文件端口");
    ImGui::SameLine(0, 8);
    ImGui::SetNextItemWidth(96);
    ImGui::InputInt("##wififtport", &g_wifiFilePort, 0, 0);

    ImGui::Spacing();
    ImGui::TextDisabled("地址");
    ImGui::SameLine(72);
    ImGui::SetNextItemWidth(260);
    ImGui::InputTextWithHint("##wifiip", "如 192.168.1.20", g_wifiIp, sizeof(g_wifiIp));

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::BeginDisabled(g_wifiScanning.load());
    if (ghostButton(g_wifiScanning.load() ? "搜索中…" : "重新搜索", ImVec2(112, 34)))
        startWifiScan();
    ImGui::EndDisabled();

    ImGui::SameLine(0, 10);
    ImGui::BeginDisabled(g_wifiIp[0] == 0);
    if (accentButton("连接", ImVec2(112, 34))) {
        g_wifiPopup = false;
        ImGui::CloseCurrentPopup();
        connectDevice(true);
    }
    ImGui::EndDisabled();

    ImGui::SameLine(0, 10);
    if (ghostButton("取消", ImVec2(112, 34))) {
        g_wifiPopup = false;
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();
}

/* ---------------- 顶部栏 ---------------- */

static void drawTopBar()
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    const float h = 70.0f;

    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), COL_TOPBAR);
    dl->AddLine(ImVec2(p.x, p.y + h - 1), ImVec2(p.x + w, p.y + h - 1),
                IM_COL32(255, 255, 255, 14));

    /* 左侧品牌区 */
    const float logoX = p.x + 22;
    dl->AddRectFilled(ImVec2(logoX, p.y + 20), ImVec2(logoX + 30, p.y + 50), COL_ACCENT, 8.0f);
    dl->AddText(ImVec2(logoX + 9, p.y + 27), IM_COL32(255, 255, 255, 255), "S");

    dl->AddText(g_fontTitle, g_fontTitle->FontSize, ImVec2(logoX + 44, p.y + 19),
                COL_TEXT, "SwLink");
    ImGui::PushFont(g_fontTitle);
    const float titleW = ImGui::CalcTextSize("SwLink").x;
    ImGui::PopFont();
    dl->AddText(ImVec2(logoX + 44 + titleW + 14, p.y + 30), COL_TEXT_FAINT,
                "Switch 串流 / 文件传输");

    /* 右侧:状态灯 + 状态文字 + 连接按钮 */
    const float btnW = 104.0f, btnH = 36.0f, btnGap = 8.0f;
    const float btnGroupW = btnW * 2 + btnGap;
    const ImVec2 btnPos(p.x + w - 24 - btnGroupW, p.y + (h - btnH) * 0.5f);

    const std::string err = errorText();
    const std::string st = g_connected
        ? (g_useWifi ? "已连接 · Wi-Fi" : "已连接 · USB")
        : (err.empty() ? "未连接" : "连接失败");
    const ImVec2 ts = ImGui::CalcTextSize(st.c_str());
    const float pillH = 28.0f;
    const float pillW = ts.x + 42.0f;
    const ImVec2 pill0(btnPos.x - 16 - pillW, p.y + (h - pillH) * 0.5f);
    const ImU32 pillBg = g_connected ? IM_COL32(61, 205, 150, 26)
                                     : (err.empty() ? IM_COL32(255, 255, 255, 10)
                                                    : IM_COL32(255, 107, 107, 26));
    dl->AddRectFilled(pill0, ImVec2(pill0.x + pillW, pill0.y + pillH), pillBg, pillH * 0.5f);
    dl->AddCircleFilled(ImVec2(pill0.x + 16, pill0.y + pillH * 0.5f), 4.5f,
                        g_connected ? COL_OK : (err.empty() ? COL_TEXT_FAINT : COL_ERR));
    dl->AddText(ImVec2(pill0.x + 28, pill0.y + (pillH - ts.y) * 0.5f),
                g_connected ? COL_TEXT : COL_TEXT_DIM, st.c_str());

    ImGui::BeginDisabled(g_ftBusy || g_nxBusy.load());
    ImGui::SetCursorScreenPos(btnPos);
    if (g_connected) {
        if (ghostButton("断开", ImVec2(btnGroupW, btnH)))
            disconnectDevice();
    } else {
        if (accentButton("USB 连接", ImVec2(btnW, btnH)))
            connectDevice(false);

        ImGui::SameLine(0, btnGap);

        if (ghostButton("无线连接", ImVec2(btnW, btnH))) {
            g_wifiPopup = true;
            ImGui::OpenPopup("无线连接###wifi_popup");
            startWifiScan();
        }
    }
    ImGui::EndDisabled();

    drawWifiPopup();

    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h));
}

/* ---------------- 侧边栏 ---------------- */

/* 侧边栏图标:全部用基础图元绘制,不依赖图标字体 */
static void navIcon(ImDrawList* dl, ImVec2 p, int page, ImU32 col)
{
    const float th = 1.6f;
    if (page == 0) {
        dl->AddRect(ImVec2(p.x, p.y + 1), ImVec2(p.x + 16, p.y + 11), col, 2.0f, 0, th);
        dl->AddLine(ImVec2(p.x + 8, p.y + 11), ImVec2(p.x + 8, p.y + 15), col, th);
        dl->AddLine(ImVec2(p.x + 4.5f, p.y + 15), ImVec2(p.x + 11.5f, p.y + 15), col, th);
    } else if (page == 1) {
        dl->AddRectFilled(ImVec2(p.x, p.y + 4), ImVec2(p.x + 16, p.y + 15), col, 2.0f);
        dl->AddRectFilled(ImVec2(p.x, p.y + 1.5f), ImVec2(p.x + 7, p.y + 6), col, 1.5f);
    } else if (page == 2) {
        dl->AddLine(ImVec2(p.x + 8, p.y + 1), ImVec2(p.x + 8, p.y + 10), col, th);
        dl->AddLine(ImVec2(p.x + 5, p.y + 7), ImVec2(p.x + 8, p.y + 10), col, th);
        dl->AddLine(ImVec2(p.x + 11, p.y + 7), ImVec2(p.x + 8, p.y + 10), col, th);
        dl->AddLine(ImVec2(p.x + 2, p.y + 13), ImVec2(p.x + 14, p.y + 13), col, th);
    } else {
        dl->AddCircle(ImVec2(p.x + 8, p.y + 8), 7.0f, col, 0, th);
        dl->AddText(ImVec2(p.x + 5.2f, p.y + 0.5f), col, "?");
    }
}

static void navItem(const char* label, int page, float width)
{
    const bool selected = (g_page == page);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = 40.0f;

    ImGui::InvisibleButton(label, ImVec2(width, h));
    const bool hovered = ImGui::IsItemHovered();
    if (ImGui::IsItemClicked())
        g_page = page;

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (selected || hovered) {
        dl->AddRectFilled(p, ImVec2(p.x + width, p.y + h),
                          selected ? COL_ACCENT_SOFT : IM_COL32(255, 255, 255, 14), 8.0f);
    }
    if (selected)
        dl->AddRectFilled(ImVec2(p.x, p.y + 10), ImVec2(p.x + 3, p.y + h - 10), COL_ACCENT, 2.0f);

    navIcon(dl, ImVec2(p.x + 14, p.y + (h - 16) * 0.5f), page,
            selected ? COL_ACCENT : COL_TEXT_DIM);
    dl->AddText(ImVec2(p.x + 40, p.y + (h - ImGui::GetTextLineHeight()) * 0.5f),
                selected ? COL_TEXT : COL_TEXT_DIM, label);
}

static void drawSidebar()
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    const float h = ImGui::GetContentRegionAvail().y;

    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), COL_SIDEBAR);
    dl->AddLine(ImVec2(p.x + w - 1, p.y), ImVec2(p.x + w - 1, p.y + h),
                IM_COL32(255, 255, 255, 12));

    dl->AddText(ImVec2(p.x + 24, p.y + 26), COL_TEXT_FAINT, "功能");

    ImGui::SetCursorScreenPos(ImVec2(p.x + 12, p.y + 50));
    ImGui::BeginGroup();
    const float itemW = w - 24.0f;
    navItem("串流画面", 0, itemW);
    navItem("SD 卡文件", 1, itemW);
    navItem("NRO 推送", 2, itemW);
    navItem("使用帮助", 3, itemW);
    ImGui::EndGroup();

    /* 底部:连接状态 + 版本 */
    dl->AddCircleFilled(ImVec2(p.x + 24, p.y + h - 60), 4.0f,
                        g_connected ? COL_OK : COL_ERR);
    dl->AddText(ImVec2(p.x + 36, p.y + h - 67),
                g_connected ? COL_TEXT_DIM : COL_TEXT_FAINT,
                g_connected ? "已连接" : "未连接");

    dl->AddText(ImVec2(p.x + 24, p.y + h - 40), COL_TEXT_FAINT,
                "v0.3  ·  USB / Wi-Fi");
    dl->AddText(ImVec2(p.x + 24, p.y + h - 24), COL_TEXT_FAINT,
                "H.264 720p30");
}

/* ---------------- 串流页 ---------------- */

/* 注入一次按键或一次坐标点击。放后台线程:FileClient::request 是同步阻塞的,
   key/touch 内部还要睡 250ms 等应用完成一次 padUpdate,留在 UI 线程会卡住
   整个 ImGui。g_injectMutex 避免两次注入抢同一条文件通道。
   先 clearError() 再排队:注入成功也要清掉上一条错误,否则报错会一直挂着 */
static void sendKey(uint64_t mask)
{
    FileClient* files = g_files;
    if (!files) { setError("请先连接 Switch"); return; }
    clearError();
    g_injectBusy = true;

    std::thread([files, mask]() {
        std::lock_guard<std::mutex> lk(g_injectMutex);
        if (!files->key(mask))
            setError(std::string("注入失败: ") + files->lastError());
        g_injectBusy = false;
    }).detach();
}

static void sendTouch(int x, int y)
{
    FileClient* files = g_files;
    if (!files) { setError("请先连接 Switch"); return; }
    clearError();
    g_injectBusy = true;

    std::thread([files, x, y]() {
        std::lock_guard<std::mutex> lk(g_injectMutex);
        if (!files->touch(x, y))
            setError(std::string("点击失败: ") + files->lastError());
        g_injectBusy = false;
    }).detach();
}

/* 持续按住 / 释放。与 sendKey 同构,只是走 keyDown/keyUp ——
   key 是 250ms 脉冲,打游戏移动/开火需要一直持有 */
static void sendHold(uint64_t mask, bool down)
{
    FileClient* files = g_files;
    if (!files) { setError("请先连接 Switch"); return; }
    clearError();
    g_injectBusy = true;

    std::thread([files, mask, down]() {
        std::lock_guard<std::mutex> lk(g_injectMutex);
        const bool ok = down ? files->keyDown(mask) : files->keyUp(mask);
        if (!ok)
            setError(std::string(down ? "按下失败: " : "松开失败: ") + files->lastError());
        g_injectBusy = false;
    }).detach();
}

/* 摇杆模拟量。四个分量各 -32767..32767;y 轴向下为正(Switch 原始约定) */
static void sendStick(int lx, int ly, int rx, int ry)
{
    FileClient* files = g_files;
    if (!files) { setError("请先连接 Switch"); return; }
    clearError();
    g_injectBusy = true;

    std::thread([files, lx, ly, rx, ry]() {
        std::lock_guard<std::mutex> lk(g_injectMutex);
        if (!files->stick(lx, ly, rx, ry))
            setError(std::string("摇杆失败: ") + files->lastError());
        g_injectBusy = false;
    }).detach();
}

/* ---------------- 脚本执行 ----------------
   语法与 CLI 的 act/auto 相同,由 script.cpp 的 parseAutoScript 解析。
   执行放在后台线程:每步都要一次同步 IPC,留在 UI 线程会卡住 ImGui */

static std::mutex g_scriptMutex;
static bool g_autoRunning = false;
static bool g_stopAuto = false;

static uint64_t nowMsMono()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

static void runSteps(FileClient* files, const std::vector<AutoStep>& steps, bool loop)
{
    std::lock_guard<std::mutex> lk(g_scriptMutex);
    if (loop) { g_autoRunning = true; g_stopAuto = false; }

    size_t idx = 0;
    uint64_t nextAt = 0;
    for (;;) {
        if (loop) {
            if (g_stopAuto) break;
            if (nowMsMono() < nextAt) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); continue; }
        } else if (idx >= steps.size()) {
            break;
        }

        const AutoStep& st = steps[idx % steps.size()];
        {
            std::lock_guard<std::mutex> inj(g_injectMutex);
            if (st.kind == 3) {
                nextAt = nowMsMono() + (uint64_t)st.ms;
            } else if (st.stick) {
                if (!files->stick(st.lx, st.ly, st.rx, st.ry, st.kind))
                    setError("摇杆失败: " + files->lastError());
            } else {
                const bool ok = st.kind == 1 ? files->keyDown(st.buttons)
                                : st.kind == 2 ? files->keyUp(st.buttons)
                                               : files->key(st.buttons);
                if (!ok) setError("注入失败: " + files->lastError());
            }
        }
        if (!loop) nextAt = 0;
        else nextAt = nowMsMono() + 40;
        idx++;
        if (!loop && idx >= steps.size()) break;
    }

    if (loop) { g_autoRunning = false; g_stopAuto = false; }
}

static void runScript(const char* spec)
{
    FileClient* files = g_files;
    if (!files) { setError("请先连接 Switch"); return; }
    clearError();

    std::vector<AutoStep> steps;
    if (!parseAutoScript(spec, steps)) {
        setError("脚本语法错误(项: 键 / hold:键 / rel:键 / wait:毫秒 / stick:lx×ly)");
        return;
    }
    std::thread([files, steps]() { runSteps(files, steps, false); }).detach();
}

static void startAutoLoop(const char* spec)
{
    FileClient* files = g_files;
    if (!files) { setError("请先连接 Switch"); return; }
    if (g_autoRunning) return;
    clearError();

    std::vector<AutoStep> steps;
    if (!parseAutoScript(spec, steps)) {
        setError("脚本语法错误(项: 键 / hold:键 / rel:键 / wait:毫秒 / stick:lx×ly)");
        return;
    }
    std::thread([files, steps]() { runSteps(files, steps, true); }).detach();
}

/* 画面上的鼠标坐标 -> Switch 屏幕像素。
   相册截图与掌机屏同为 1280x720、borealis 的 windowScale 也是 1,所以这里
   按「画面实际绘制的矩形」归一化后乘 1280x720,不依赖 child 尺寸 */
static bool touchFromMouse(const ImVec2& o, const ImVec2& size, int* x, int* y)
{
    const ImVec2 m = ImGui::GetIO().MousePos;
    if (m.x < o.x || m.y < o.y || m.x >= o.x + size.x || m.y >= o.y + size.y)
        return false;
    const float fx = (m.x - o.x) / size.x;
    const float fy = (m.y - o.y) / size.y;
    *x = (int)(fx * 1280.0f + 0.5f);
    *y = (int)(fy * 720.0f + 0.5f);
    return true;
}

/* 按键按钮组。掌机模式下方向键被 borealis 映射为 None,导航实际靠摇杆方向,
   所以左/右摇杆四个方向一并给出(走模拟量通道) */

/* 摇杆方向 -> (lx,ly,rx,ry)。八方向只写满量程,轻推要走下面的模拟量档 */
struct StickVec { int lx, ly, rx, ry; };

static void drawStickRow();
static void drawScriptRow();

/* ---------------- 手柄 UI ---------------- */

/* 手柄上的一个圆形按钮。用 InvisibleButton 占位 + 自绘外观,不用
   ImGui::Button —— 后者是方角矩形,摆不出 ABXY 的菱形与方向键的十字 */
struct PadBtn {
    const char* label;
    uint64_t mask;
    bool held;
};

/* 摇杆满量程。与设备端 file_server.c 的 STICK_FULL 同值 ——
   那边写 analog_stick 用的是同一个上限 */
#define STICK_FULL 32767

/* 三态底色:按住转强调色、悬停微亮、平时最暗 */
static ImU32 padFill(bool held, bool hovered)
{
    return held ? COL_ACCENT
                : (hovered ? IM_COL32(58, 65, 78, 255) : IM_COL32(40, 45, 55, 255));
}

/* 画一个圆钮:center 为圆心,r 为半径。held 可写 —— 点一下要就地翻转按住状态。
   tint 非 0 时用指定色作底色(Switch 的 ABXY 各有键色)。
   InvisibleButton 必须紧跟在游标定位之后:命中区从游标起算 */
static void drawRoundKey(ImDrawList* dl, PadBtn& b, ImVec2 center, float r,
                         ImU32 tint = 0)
{
    ImGui::SetCursorScreenPos(ImVec2(center.x - r, center.y - r));
    ImGui::InvisibleButton(b.label, ImVec2(r * 2, r * 2));

    const bool hovered = ImGui::IsItemHovered();
    const bool pressed = ImGui::IsItemClicked();

    /* 按住时一律转强调色,盖过键色 —— 「正在按着」比「这是哪个键」更要紧 */
    const ImU32 base = b.held ? COL_ACCENT
                              : (tint ? tint
                                      : (hovered ? IM_COL32(58, 65, 78, 255)
                                                 : IM_COL32(40, 45, 55, 255)));
    dl->AddCircleFilled(center, r, base, 24);
    dl->AddCircle(center, r, IM_COL32(255, 255, 255, b.held ? 90 : 26), 24, 1.0f);

    /* 彩色底上用深色字:白字压在黄底上几乎看不见 */
    const ImVec2 ts = ImGui::CalcTextSize(b.label);
    dl->AddText(ImVec2(center.x - ts.x * 0.5f, center.y - ts.y * 0.5f),
                b.held ? IM_COL32(255, 255, 255, 255)
                       : (tint ? IM_COL32(20, 23, 29, 255) : COL_TEXT),
                b.label);

    if (pressed) {
        /* Shift+点 = 切换按住。不用 IsMouseDown 判松手:那要求鼠标一直按在
           按钮上,而人手会移开,移开就等于意外松开 */
        if (ImGui::GetIO().KeyShift) {
            sendHold(b.mask, !b.held);
            b.held = !b.held;
        } else {
            sendKey(b.mask);
        }
    }
}

/* 画一个胶囊形长条键(肩键 L/R 与扳机 ZL/ZR 用手柄上就是长条形) */
static void drawBarKey(ImDrawList* dl, PadBtn& b, ImVec2 center, ImVec2 size)
{
    const ImVec2 tl(center.x - size.x * 0.5f, center.y - size.y * 0.5f);
    const ImVec2 br(center.x + size.x * 0.5f, center.y + size.y * 0.5f);
    ImGui::SetCursorScreenPos(tl);
    ImGui::InvisibleButton(b.label, size);

    const bool hovered = ImGui::IsItemHovered();
    const bool pressed = ImGui::IsItemClicked();

    const float rad = size.y * 0.5f;
    dl->AddRectFilled(tl, br, padFill(b.held, hovered), rad);
    dl->AddRect(tl, br, IM_COL32(255, 255, 255, b.held ? 90 : 26), rad, 0, 1.0f);

    const ImVec2 ts = ImGui::CalcTextSize(b.label);
    dl->AddText(ImVec2(center.x - ts.x * 0.5f, center.y - ts.y * 0.5f),
                b.held ? IM_COL32(255, 255, 255, 255) : COL_TEXT, b.label);

    if (pressed) {
        if (ImGui::GetIO().KeyShift) {
            sendHold(b.mask, !b.held);
            b.held = !b.held;
        } else {
            sendKey(b.mask);
        }
    }
}

/* 摇杆:外圈 + 中心轴 + 可拖动的实心点。
   拖动时把鼠标位置反算成 -1..1 的模拟量喂给 stick —— 这才是「摇杆」该有的
   交互:推多少走多少,而不是八个方向各一个按钮。
   items 是四个方向键(摇杆按下 StickL/StickR 也算键),这里只取标签画中心字 */
static void drawStickPad(ImDrawList* dl, const char* caption, PadBtn* items,
                         ImVec2 center, float r, bool right)
{
    dl->AddText(ImVec2(center.x - r, center.y - r - 17), COL_TEXT_FAINT, caption);

    /* 盘体:比卡片更深一档,让摇杆在视觉上沉下去 */
    dl->AddCircleFilled(center, r, IM_COL32(15, 17, 22, 255), 32);
    dl->AddCircle(center, r, IM_COL32(255, 255, 255, 22), 32, 1.0f);
    /* 中心轴与十字准线:给出「归中在哪」的参照,拖动时才知道推到了哪 */
    dl->AddLine(ImVec2(center.x - r * 0.7f, center.y),
                ImVec2(center.x + r * 0.7f, center.y), IM_COL32(255, 255, 255, 16), 1.0f);
    dl->AddLine(ImVec2(center.x, center.y - r * 0.7f),
                ImVec2(center.x, center.y + r * 0.7f), IM_COL32(255, 255, 255, 16), 1.0f);

    /* InvisibleButton 覆盖整个圆盘,命中区即拖动判定范围 */
    ImGui::SetCursorScreenPos(ImVec2(center.x - r, center.y - r));
    ImGui::InvisibleButton(caption, ImVec2(r * 2, r * 2));

    /* 偏移量跨帧保持。按住中才跟随鼠标;松手立即归零 */
    static float knob[2][2] = { { 0, 0 }, { 0, 0 } };
    const int slot = right ? 1 : 0;

    if (ImGui::IsItemActive()) {
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        /* 行程取 r 的 62%:实心点半径 11,推到边时点不会露出盘外 */
        float nx = (mouse.x - center.x) / (r * 0.62f);
        float ny = (mouse.y - center.y) / (r * 0.62f);
        /* 夹到单位圆内:不夹的话斜着推会超出满量程,应用收到的值超过 1.0 */
        const float len = sqrtf(nx * nx + ny * ny);
        if (len > 1.0f) { nx /= len; ny /= len; }
        knob[slot][0] = nx;
        /* y 取负:Switch 原始约定向下为正,而鼠标与画布都是向下为正 */
        knob[slot][1] = -ny;
    } else if (knob[slot][0] != 0.0f || knob[slot][1] != 0.0f) {
        knob[slot][0] = knob[slot][1] = 0.0f;
    }

    /* 摇杆帽:设计稿里它是凸起的立体件,不是一个扁平的点。
       画三层 —— 底部投影(偏下、更暗)造出悬空感,帽体本身,顶部高光造出弧面。
       少任何一层都会看着像贴在盘上的圆点。

       尺寸一律按 r 的比例算:盘会随窗口缩,写死 14px 的帽在窄窗口下会比盘
       还大,直接露到盘外 */
    const ImVec2 cap(center.x + knob[slot][0] * r * 0.62f,
                     center.y - knob[slot][1] * r * 0.62f);
    const float capR = r * 0.37f;
    dl->AddCircleFilled(ImVec2(cap.x, cap.y + capR * 0.21f), capR * 1.11f,
                        IM_COL32(0, 0, 0, 70), 24);
    dl->AddCircleFilled(cap, capR, IM_COL32(38, 45, 57, 255), 24);
    dl->AddCircleFilled(ImVec2(cap.x, cap.y - capR * 0.14f), capR * 0.71f,
                        IM_COL32(66, 78, 96, 255), 24);
    dl->AddCircleFilled(ImVec2(cap.x - capR * 0.21f, cap.y - capR * 0.36f),
                        capR * 0.29f, IM_COL32(255, 255, 255, 54), 16);

    /* 方向名画在盘外四角,不压在盘上 —— 早先画在 r-13 处,摇杆帽一推到边
       就把字盖住了,而它俩是同一个圆盘上仅有的两层文字 */
    static const ImVec2 kEdge[4] = {
        ImVec2(0, -1), ImVec2(-1, 0), ImVec2(1, 0), ImVec2(0, 1)
    };
    for (int i = 0; i < 4; i++) {
        const ImVec2 ts = ImGui::CalcTextSize(items[i].label);
        /* 贴着盘缘外侧:上下沿 y 偏出 r+3,左右沿 x 偏出 r+3 */
        dl->AddText(ImVec2(center.x + kEdge[i].x * (r + 3) - ts.x * 0.5f,
                           center.y + kEdge[i].y * (r + 3) - ts.y * 0.5f),
                    COL_TEXT_FAINT, items[i].label);
    }

    /* 映射到 stick 命令:左摇杆写 LX/LY,右摇杆写 RX/RY。
       只在值真的变了才发 —— sendStick 是阻塞的且内部要睡一拍,
       每帧都发会把文件通道灌满,拖动会一顿一顿的 */
    const int v = (int)(0.5f + knob[slot][0] * STICK_FULL);
    const int u = (int)(0.5f + knob[slot][1] * STICK_FULL);
    static int lastSent[2][2] = { { 0, 0 }, { 0, 0 } };
    if (v != lastSent[slot][0] || u != lastSent[slot][1]) {
        lastSent[slot][0] = v;
        lastSent[slot][1] = u;
        if (right) sendStick(0, 0, v, u);
        else       sendStick(v, u, 0, 0);
    }
}

/* 摆一簇圆形按钮。anchor 为簇的锚点(标题左上角),layout 决定各钮的相对位置。
   返回该簇占用到哪儿(y 坐标),外层据此把下一簇摆到它下面 */
/* 手柄 UI 的高度。
   早先是定值 300:高度稳定,但窗口一大手柄就显小 —— 设计稿按 1280x720 画,
   300/720 恒为 0.42,整套控件缩到 42% 没法用。
   现按窗口可用高度的比例给,并夹在 [280, 460]:
     · 下限 280 是摇杆盘 + 十字键 + 系统键三排的实际所需,再矮就裁掉摇杆
     · 上限 460 免得手柄吃掉画面太多
   画面吃掉其余全部高度 */
static float padAreaHeight(float availY)
{
    const float h = availY * 0.42f;
    return h < 280.0f ? 280.0f : (h > 460.0f ? 460.0f : h);
}

/* 四向簇的偏移表:上、左、右、下。ABXY 菱形与方向键十字共用 */
static const ImVec2 kQuadOff[4] = {
    ImVec2(0, -1), ImVec2(-1, 0), ImVec2(1, 0), ImVec2(0, 1)
};

/* 画整个手柄。o 为卡片左上角,sz 为卡片尺寸 —— 所有摆位相对它算,
   不写死屏幕绝对值,否则 child 一滚动/偏移就全错位 */
static void drawGamepad(ImDrawList* dl, ImVec2 o, ImVec2 sz)
{
    /* 手柄本体:中间收窄、两侧圆润凸起的机身轮廓 —— 跟设计稿一致。
       这个 ImGui 版本没有 PathBezierCurveTo,故自己按三次贝塞尔采样成折线,
       再 PathFillConvex 填充。16 段足够让弧看起来是弧 */
    const float cx = o.x + sz.x * 0.5f;   /* 手柄中轴 */

    const float bodyTop = o.y + 6;
    const float bodyBot = o.y + sz.y - 6;
    /* 中段收窄量:机身腰部比端部窄多少。取 34px,太大就成沙漏了 */
    const float waist = 34.0f;

    /* 往当前路径追加一段三次贝塞尔(p0 -> p3,经 c1/c2 两个控制点)。
       起点取路径的当前末点 —— _Path 是 ImVector,不是 ImVec2 */
    auto bezier = [&](ImVec2 c1, ImVec2 c2, ImVec2 p3) {
        if (dl->_Path.Size == 0) return;
        const ImVec2 p0 = dl->_Path.Data[dl->_Path.Size - 1];
        for (int s = 1; s <= 16; s++) {
            const float t = s / 16.0f, u = 1.0f - t;
            const ImVec2 pt(
                u * u * u * p0.x + 3 * u * u * t * c1.x + 3 * u * t * t * c2.x + t * t * t * p3.x,
                u * u * u * p0.y + 3 * u * u * t * c1.y + 3 * u * t * t * c2.y + t * t * t * p3.y);
            dl->PathLineTo(pt);
        }
    };

    dl->PathClear();
    dl->PathLineTo(ImVec2(o.x + 26, bodyTop));
    /* 上缘:左上 -> 中段下沉 -> 右上 */
    bezier(ImVec2(cx - sz.x * 0.18f, bodyTop + waist),
           ImVec2(cx + sz.x * 0.06f, bodyTop + waist * 0.5f),
           ImVec2(cx + sz.x * 0.18f, bodyTop + waist * 0.3f));
    bezier(ImVec2(cx + sz.x * 0.30f, bodyTop + waist * 0.1f),
           ImVec2(o.x + sz.x - 90,   bodyTop),
           ImVec2(o.x + sz.x - 26,   bodyTop));
    /* 右端:绕过右摇杆的大圆弧 */
    bezier(ImVec2(o.x + sz.x + 10, bodyTop + sz.y * 0.32f),
           ImVec2(o.x + sz.x + 10, bodyBot - sz.y * 0.32f),
           ImVec2(o.x + sz.x - 26, bodyBot));
    /* 下缘:镜像回左侧 */
    bezier(ImVec2(cx + sz.x * 0.30f, bodyBot - waist * 0.1f),
           ImVec2(cx + sz.x * 0.06f, bodyBot - waist * 0.5f),
           ImVec2(cx - sz.x * 0.18f, bodyBot - waist * 0.3f));
    bezier(ImVec2(cx - sz.x * 0.18f, bodyBot - waist),
           ImVec2(o.x + 90, bodyBot - waist * 0.2f),
           ImVec2(o.x + 26, bodyBot));
    /* 左端闭合 */
    bezier(ImVec2(o.x - 10, bodyBot - sz.y * 0.32f),
           ImVec2(o.x - 10, bodyTop + sz.y * 0.32f),
           ImVec2(o.x + 26, bodyTop));

    dl->PathFillConvex(IM_COL32(20, 23, 29, 255));
    dl->PathStroke(IM_COL32(255, 255, 255, 18), false, 1.0f);

    /* ---- 布局表 ----
       控件的键位与左右关系取自设计稿的 zones(画布 1280x720 绝对像素),
       横向按 sx 映射;纵向不映射,改为按控件实际尺寸堆叠(见 rowSysY)。

       三条弯路,都是先写错才搞明白的:

       1. 只缩坐标、尺寸写死 -> 窗口一窄控件就重叠。
       2. 取 s = min(sx, sy) 统一缩 -> 高度固定 300 时 sy 恒为 0.42,
          整套缩到 42%,小得没法用。
       3. 把窗口开到 1440x900 也没用 —— 诊断打出「pad 1180x300」,
          纵向从来就没够过:stickL(466) 与 dpad(621) 之间只剩 65px,
          而摇杆盘直径就有 126。加宽治不了它。 */
    const float sx = sz.x / 1280.0f;
    auto px = [&](float specX) { return o.x + specX * sx; };

    /* ---- 纵向布局:从卡片底部往上堆,不映射设计稿的 720 ----
       早先 py(specY) = o.y + specY * (sz.y/720),而 keysH 实测只有 300,
       sy 恒为 0.42 —— stickL(466) 与 dpad(621) 之间只剩 65px,而摇杆盘
       直径就有 126,必然叠。改窗口宽度治不了它:纵向从来就没够过。
       故纵向改用「按控件实际尺寸累加」:每排的高度就是它自己的尺寸加间距,
       与卡片高度无关。窗口再矮也只是排与排更挤,不会叠在同一个点上 */
    const float barH = 32.0f;      /* 肩键条高 */
    const float barW = 88.0f;      /* 肩键条宽 */
    const float stickR = 46.0f;    /* 摇杆盘半径 */
    const float faceR  = 19.0f;    /* ABXY 圆钮半径 */
    const float dpadArm = 24.0f;   /* 十字键臂长(中心到方向钮) */
    const float sysR   = 15.0f;    /* 系统键半径 */

    /* 三排的 y:系统键贴底,中排在其上,肩键在最上。
       间距取「上一个控件的半径 + 下一个的半径 + 8px 余量」,保证不叠 */
    const float rowSysY = o.y + sz.y - 10 - sysR;
    const float rowMidY = rowSysY - sysR - 12 - stickR;
    const float rowBarY = o.y + 10 + barH * 0.5f;

    /* ---- 肩键:ZL/L 靠左、R/ZR 靠右 ----
       与真手柄一致(每侧两个,不是四个连排)。横向仍按 sx 映射 */
    static PadBtn kZL = { "ZL", SWLINK_KEY_ZL, false };
    static PadBtn kL  = { "L",  SWLINK_KEY_L,  false };
    static PadBtn kR  = { "R",  SWLINK_KEY_R,  false };
    static PadBtn kZR = { "ZR", SWLINK_KEY_ZR, false };

    drawBarKey(dl, kZL, ImVec2(px(26)   + barW * 0.5f, rowBarY), ImVec2(barW, barH));
    drawBarKey(dl, kL,  ImVec2(px(124)  + barW * 0.5f, rowBarY), ImVec2(barW, barH));
    drawBarKey(dl, kR,  ImVec2(px(1064) + barW * 0.5f, rowBarY), ImVec2(barW, barH));
    drawBarKey(dl, kZR, ImVec2(px(1162) + barW * 0.5f, rowBarY), ImVec2(barW, barH));

    static PadBtn kStickL[4] = {
        { "↑", SWLINK_KEY_STICK_L_UP,    false }, { "←", SWLINK_KEY_STICK_L_LEFT,  false },
        { "→", SWLINK_KEY_STICK_L_RIGHT, false }, { "↓", SWLINK_KEY_STICK_L_DOWN,  false } };
    static PadBtn kDpad[4] = {
        { "↑", SWLINK_KEY_DPAD_UP,    false }, { "←", SWLINK_KEY_DPAD_LEFT,  false },
        { "→", SWLINK_KEY_DPAD_RIGHT, false }, { "↓", SWLINK_KEY_DPAD_DOWN,  false } };
    static PadBtn kFaces[4] = {
        { "Y", SWLINK_KEY_Y, false }, { "X", SWLINK_KEY_X, false },
        { "B", SWLINK_KEY_B, false }, { "A", SWLINK_KEY_A, false } };
    static PadBtn kStickR[4] = {
        { "↑", SWLINK_KEY_STICK_R_UP,    false }, { "←", SWLINK_KEY_STICK_R_LEFT,  false },
        { "→", SWLINK_KEY_STICK_R_RIGHT, false }, { "↓", SWLINK_KEY_STICK_R_DOWN,  false } };

    /* ---- 左簇:摇杆在上、十字键在下 ----
       摇杆画在 rowMidY 偏左;十字键挪到它的右下方,靠 x 错开而非 y 堆叠 ——
       纵向只有 300,两排摇杆 + 十字键塞不进同一列 */
    drawStickPad(dl, "左摇杆", kStickL, ImVec2(px(99), rowMidY), stickR, false);

    /* 十字键:底座 + 四个方向键。HUB 不响应点击,故只画底座不画钮 */
    const ImVec2 dpadC(px(250), rowMidY);
    dl->AddRectFilled(ImVec2(dpadC.x - dpadArm, dpadC.y - dpadArm * 1.55f),
                      ImVec2(dpadC.x + dpadArm, dpadC.y + dpadArm * 1.55f),
                      IM_COL32(32, 37, 46, 255), 12.0f);
    dl->AddRectFilled(ImVec2(dpadC.x - dpadArm * 1.55f, dpadC.y - dpadArm),
                      ImVec2(dpadC.x + dpadArm * 1.55f, dpadC.y + dpadArm),
                      IM_COL32(32, 37, 46, 255), 12.0f);
    for (int i = 0; i < 4; i++)
        drawRoundKey(dl, kDpad[i],
                     ImVec2(dpadC.x + kQuadOff[i].x * dpadArm,
                            dpadC.y + kQuadOff[i].y * dpadArm), faceR);

    /* ---- 右簇:ABXY 菱形 ----
       Y上/X左/B下/A右,与 Switch 物理布局一致。
       右摇杆放在 ABXY 下方偏右,与左摇杆同高 */
    static const ImU32 kFaceColor[4] = {
        IM_COL32(245, 197,  66, 255),   /* Y 黄 */
        IM_COL32( 74, 144, 226, 255),   /* X 蓝 */
        IM_COL32(235,  87,  87, 255),   /* B 红 */
        IM_COL32( 80, 200, 120, 255),   /* A 绿 */
    };
    const ImVec2 faceC(px(940), rowMidY);
    for (int i = 0; i < 4; i++)
        drawRoundKey(dl, kFaces[i],
                     ImVec2(faceC.x + kQuadOff[i].x * 30.0f,
                            faceC.y + kQuadOff[i].y * 30.0f), faceR, kFaceColor[i]);

    drawStickPad(dl, "右摇杆", kStickR, ImVec2(px(1130), rowMidY), stickR, true);

    /* ---- 系统键:− ⌂ ▣ + 居中横排 ----
       图标一律自绘几何图形,不用文字字形。−/⌂/▣ 这三个符号 PingFang 里
       没有,AddChar 只是让 ImGui 去请求,请求不到照样渲染成 '?'。
       加进字形范围表也没救回来 —— 字体本身就不含这些码位。
       画图形比赌字体覆盖可靠,也与真手柄上的符号一致 */
    static PadBtn kSystem[4] = {
        { "", SWLINK_KEY_MINUS,   false },
        { "", SWLINK_KEY_HOME,    false },
        { "", SWLINK_KEY_CAPTURE, false },
        { "+", SWLINK_KEY_PLUS,   false } };
    /* 每个键的图标画法:0=横线 1=房子 2=方框 3=加号 */
    static const int kSysIcon[4] = { 0, 1, 2, 3 };
    for (int i = 0; i < 4; i++) {
        const ImVec2 c(cx - 66 + i * 44, rowSysY);
        const bool hovered = ImGui::IsItemHovered();
        drawRoundKey(dl, kSystem[i], c, sysR);

        /* 图标画在钮中心。尺寸取半径的一半多些,保证在圆内看得清 */
        const ImU32 ic = kSystem[i].held ? IM_COL32(255, 255, 255, 255)
                                         : (hovered ? COL_TEXT : COL_TEXT_DIM);
        const float a = sysR * 0.46f;
        switch (kSysIcon[i]) {
        case 0:   /* − */
            dl->AddLine(ImVec2(c.x - a, c.y), ImVec2(c.x + a, c.y), ic, 2.0f);
            break;
        case 1: { /* ⌂ 房子:三角屋顶 + 方身 */
            const ImVec2 roofT(c.x, c.y - a);
            dl->AddLine(roofT, ImVec2(c.x - a, c.y + a * 0.15f), ic, 1.6f);
            dl->AddLine(roofT, ImVec2(c.x + a, c.y + a * 0.15f), ic, 1.6f);
            dl->AddRect(ImVec2(c.x - a * 0.62f, c.y + a * 0.15f),
                        ImVec2(c.x + a * 0.62f, c.y + a), ic, 0, 0, 1.6f);
            break;
        }
        case 2:   /* ▣ 方框:外框 + 内点 */
            dl->AddRect(ImVec2(c.x - a, c.y - a), ImVec2(c.x + a, c.y + a), ic, 2.0f, 0, 1.6f);
            dl->AddCircleFilled(c, sysR * 0.17f, ic, 12);
            break;
        default:  /* + */
            dl->AddLine(ImVec2(c.x - a, c.y), ImVec2(c.x + a, c.y), ic, 2.0f);
            dl->AddLine(ImVec2(c.x, c.y - a), ImVec2(c.x, c.y + a), ic, 2.0f);
            break;
        }
    }

    /* 撑出实际占位,免得后续内容压在自绘控件上 */
    ImGui::Dummy(sz);
}

/* 脚本输入区紧跟手柄下方。摇杆幅度那一行删掉了 —— 轻推/半推/组合 10 个
   按钮已被可拖圆盘取代:连续量比三档按钮表达得更准,还少占一行 */
static void drawKeyButtons()
{
    drawGamepad(ImGui::GetWindowDrawList(),
                ImGui::GetCursorScreenPos(), ImGui::GetContentRegionAvail());
    drawScriptRow();
}

/* 脚本输入区:手打一条脚本,点「执行」跑一遍。
   语法与 CLI 的 act 完全相同(同一份 parseAutoScript):
     <键>          脉冲
     hold:<键>     持续按住
     rel:<键>      释放
     wait:<毫秒>   等待
     stick:lx×ly   摇杆模拟量(可套在 hold:/rel: 上)
   auto(循环)不在这里做 —— 它要一直跑,放 UI 里得占一个线程与停止按钮,
   而 CLI 一行就能做到。App 只给「跑一遍」这种看得见的操作 */
static char g_scriptBuf[256] = "hold:stick:16000x0, a, wait:400";

static void drawScriptRow()
{
    ImGui::Spacing();
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT_FAINT), "脚本");
    ImGui::SameLine(0, 12);
    ImGui::SetNextItemWidth(430);
    ImGui::InputTextWithHint("##script",
        "如 hold:stick:16000x0, a, wait:400  或  down,a",
        g_scriptBuf, sizeof(g_scriptBuf));
    ImGui::SameLine(0, 8);
    if (ImGui::Button("执行", ImVec2(62, 30)) && g_scriptBuf[0])
        runScript(g_scriptBuf);

    ImGui::SameLine(0, 8);
    if (ImGui::Button("循环", ImVec2(62, 30)) && g_scriptBuf[0])
        startAutoLoop(g_scriptBuf);
    ImGui::SameLine(0, 8);
    if (ImGui::Button(g_autoRunning ? "停止" : "—", ImVec2(62, 30)))
        g_stopAuto = true;
}

/* ---------------- 独立串流窗口 ---------------- */

static void closeVideoWindow()
{
    if (g_vtex)  { SDL_DestroyTexture(g_vtex);  g_vtex = nullptr; }
    if (g_vrend) { SDL_DestroyRenderer(g_vrend); g_vrend = nullptr; }
    if (g_vwin)  { SDL_DestroyWindow(g_vwin);   g_vwin = nullptr; }
    g_vtexW = g_vtexH = 0;
    g_vframe = 0;
}

static bool openVideoWindow()
{
    if (g_vwin) return true;

    const int w = g_decoder.width()  > 0 ? g_decoder.width()  : 1280;
    const int h = g_decoder.height() > 0 ? g_decoder.height() : 720;

    g_vwin = SDL_CreateWindow("SwLink 串流画面",
                              SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                              w, h, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!g_vwin) return false;

    g_vrend = SDL_CreateRenderer(g_vwin, -1,
                                 SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!g_vrend) {
        closeVideoWindow();
        return false;
    }
    return true;
}

/* 每帧调用:纹理跟随分辨率变化,有新帧才上传,按比例居中显示 */
static void drawVideoWindow()
{
    if (!g_vwin || !g_vrend) return;

    const int dw = g_decoder.width();
    const int dh = g_decoder.height();
    if (dw > 0 && dh > 0 && (!g_vtex || dw != g_vtexW || dh != g_vtexH)) {
        if (g_vtex) SDL_DestroyTexture(g_vtex);
        g_vtex = SDL_CreateTexture(g_vrend, SDL_PIXELFORMAT_IYUV,
                                   SDL_TEXTUREACCESS_STREAMING, dw, dh);
        if (g_vtex) SDL_SetTextureScaleMode(g_vtex, SDL_ScaleModeLinear);
        g_vtexW = dw;
        g_vtexH = dh;
    }

    const uint64_t frames = g_decoder.framesDecoded();
    if (g_vtex && frames != g_vframe) {
        g_vframe = frames;
        g_decoder.uploadInto(g_vtex);
    }

    SDL_SetRenderDrawColor(g_vrend, 9, 10, 13, 255);
    SDL_RenderClear(g_vrend);

    if (g_vtex && g_vtexW > 0 && g_vtexH > 0) {
        /* 用渲染器输出尺寸而不是窗口尺寸:Retina 下二者差一个缩放倍数 */
        int ww = 0, wh = 0;
        SDL_GetRendererOutputSize(g_vrend, &ww, &wh);
        const float aspect = (float)g_vtexW / (float)g_vtexH;
        float dwp = (float)ww, dhp = (float)wh;
        if (dwp / dhp > aspect) dwp = dhp * aspect;
        else                    dhp = dwp / aspect;

        SDL_Rect dst = { (int)((ww - dwp) * 0.5f), (int)((wh - dhp) * 0.5f),
                         (int)dwp, (int)dhp };
        SDL_RenderCopy(g_vrend, g_vtex, nullptr, &dst);
    }

    SDL_RenderPresent(g_vrend);
}

static void drawStreamPage(SDL_Renderer* renderer)
{
    /* 标题行 */
    ImGui::PushFont(g_fontTitle);
    ImGui::TextUnformatted("串流画面");
    ImGui::PopFont();

    ImGui::SameLine(0, 18);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4);
    if (g_connected) {
        /* 实际接收码率:Wi-Fi 卡顿时先看这里,区分「设备没发」与「解码不动」 */
        if (g_stream) {
            const Uint64 now = SDL_GetTicks();
            const uint64_t total = g_stream->bytesReceived();
            if (g_rxTick == 0) {
                g_rxTick = now;
                g_rxLast = total;
            } else if (now - g_rxTick >= 500) {
                g_rxMBs = (double)(total - g_rxLast) * 1000.0 /
                          (double)(now - g_rxTick) / (1024.0 * 1024.0);
                g_pktRate = (double)g_videoPkts.exchange(0) * 1000.0 /
                            (double)(now - g_rxTick);
                g_rxTick = now;
                g_rxLast = total;
            }
        }

        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(COL_TEXT_DIM));
        ImGui::Text("%dx%d  ·  %.1f fps  ·  %llu 帧  ·  %.1f MB/s  ·  收包 %.0f/s",
                    g_decoder.width(), g_decoder.height(), g_fps,
                    (unsigned long long)g_decoder.framesDecoded(), g_rxMBs, g_pktRate);
        ImGui::PopStyleColor();
    } else {
        g_rxTick = 0;
        g_rxMBs = 0.0;
        g_videoPkts = 0;
        g_pktRate = 0.0;
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(COL_TEXT_FAINT));
        ImGui::TextUnformatted("未连接");
        ImGui::PopStyleColor();
    }

    /* 右侧操作:独立窗口 / 全屏 / 静音 */
    {
        const float wV = 100.0f, wF = 78.0f, wM = 78.0f;
        const float total = wV + wF + wM + 16.0f;
        const float rightX = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - total;
        ImGui::SetCursorPosX(rightX);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 6);

        if (ImGui::Button(g_vwin ? "关闭窗口" : "独立窗口", ImVec2(wV, 30))) {
            if (g_vwin) closeVideoWindow();
            else        openVideoWindow();
        }
        ImGui::SameLine(0, 8);
        if (ImGui::Button("全屏", ImVec2(wF, 30))) {
            if (g_window) {
                const Uint32 flags = SDL_GetWindowFlags(g_window);
                SDL_SetWindowFullscreen(g_window,
                    (flags & SDL_WINDOW_FULLSCREEN_DESKTOP) ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
            }
        }
        ImGui::SameLine(0, 8);
        if (ImGui::Button(g_muted ? "取消静音" : "静音", ImVec2(wM, 30))) {
            g_muted = !g_muted;
            g_audio.setMuted(g_muted);
        }
    }

    ImGui::Spacing();

    /* 画面面板:有错误时在底部预留一行给错误提示 */
    const std::string err = errorText();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float errH = err.empty() ? 0.0f : 34.0f;

    /* 按键区:画面下方一条完整手柄。高度按窗口比例算,不写死 ——
       定值 300 时 sy 恒为 0.42,控件缩到 42% 没法用 */
    const float keysH = g_connected ? padAreaHeight(avail.y) : 0.0f;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##video", ImVec2(0, avail.y - errH - keysH), true,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 ip = ImGui::GetCursorScreenPos();
    const ImVec2 inner = ImGui::GetContentRegionAvail();

    dl->AddRectFilled(ip, ImVec2(ip.x + inner.x, ip.y + inner.y), COL_VIDEO_BG, 10.0f);

    /* 独立窗口开着时主窗口不再上传/绘制视频,省一路重复拷贝 */
    const bool ownWindow = (g_vwin != nullptr);
    SDL_Texture* tex = (g_connected && !ownWindow) ? g_decoder.uploadIfDirty(renderer) : nullptr;

    if (ownWindow) {
        const char* msg  = "画面已在独立窗口显示";
        const char* hint = "点「关闭窗口」可回到这里显示";
        const float hintW = ImGui::CalcTextSize(hint).x;
        const float cy = ip.y + inner.y * 0.42f;
        ImGui::PushFont(g_fontTitle);
        const float msgW = ImGui::CalcTextSize(msg).x;
        dl->AddText(g_fontTitle, g_fontTitle->FontSize,
                    ImVec2(ip.x + (inner.x - msgW) * 0.5f, cy), COL_TEXT_FAINT, msg);
        ImGui::PopFont();
        dl->AddText(ImVec2(ip.x + (inner.x - hintW) * 0.5f, cy + 36), COL_TEXT_FAINT, hint);
    } else if (tex && g_decoder.width() > 0 && g_decoder.height() > 0) {
        const float ar = (float)g_decoder.width() / (float)g_decoder.height();
        float w = inner.x, h = w / ar;
        if (h > inner.y) { h = inner.y; w = h * ar; }
        const ImVec2 o(ip.x + (inner.x - w) * 0.5f, ip.y + (inner.y - h) * 0.5f);
        dl->AddImage((ImTextureID)tex, o, ImVec2(o.x + w, o.y + h));

        /* 画面即触屏:左键点在画面矩形内 -> 按 1280x720 反算 -> touch。
           AddImage 不是交互项,所以直接用「鼠标在画面内 + 左键刚按下」判定。
           点击只在画面 child 内才有效(ImGui 会把鼠标事件派给最上层的 item),
           按键区在另一个 child 里,点按钮不会顺带触发 touch */
        int tx = 0, ty = 0;
        if (touchFromMouse(o, ImVec2(w, h), &tx, &ty) && ImGui::IsMouseClicked(0))
            sendTouch(tx, ty);
    } else {
        const char* msg  = g_connected ? "等待画面…" : "还没有连接 Switch";
        const char* hint = g_connected
            ? "请进入游戏并停留在游戏画面(主菜单不产生录制输出)"
            : "插上 USB 线,或让 Switch 与 Mac 连同一个 Wi-Fi";

        const float cy = ip.y + inner.y * 0.40f;

        /* 空状态图标:一台显示器 */
        {
            const ImU32 ic = IM_COL32(82, 142, 255, 150);
            const ImVec2 q(ip.x + inner.x * 0.5f - 17, cy - 54);
            dl->AddRect(q, ImVec2(q.x + 34, q.y + 25), ic, 6.0f, 0, 1.8f);
            dl->AddLine(ImVec2(q.x + 17, q.y + 25), ImVec2(q.x + 17, q.y + 31), ic, 1.8f);
            dl->AddLine(ImVec2(q.x + 10, q.y + 31), ImVec2(q.x + 24, q.y + 31), ic, 1.8f);
        }

        ImGui::PushFont(g_fontTitle);
        const float tw = ImGui::CalcTextSize(msg).x;
        dl->AddText(g_fontTitle, g_fontTitle->FontSize,
                    ImVec2(ip.x + (inner.x - tw) * 0.5f, cy),
                    g_connected ? COL_TEXT_FAINT : COL_TEXT_DIM, msg);
        ImGui::PopFont();

        const float hw = ImGui::CalcTextSize(hint).x;
        dl->AddText(ImVec2(ip.x + (inner.x - hw) * 0.5f, cy + 40), COL_TEXT_FAINT, hint);

        if (!g_connected) {
            const float bw = 132.0f, bh = 36.0f, gap = 14.0f;
            const float bx = ip.x + (inner.x - (bw * 2 + gap)) * 0.5f;
            const float by = cy + 78;
            ImGui::SetCursorScreenPos(ImVec2(bx, by));
            if (accentButton("USB 连接", ImVec2(bw, bh)))
                connectDevice(false);
            ImGui::SameLine(0, gap);
            if (ghostButton("无线连接", ImVec2(bw, bh)))
                g_wifiPopup = true;
        }
    }

    ImGui::EndChild();
    ImGui::PopStyleVar();

    /* 按键区:手柄样式的按钮与可拖摇杆。
       给 10px 留白,让手柄卡片与画面之间有条缝 —— 贴着画会让两块糊成一片 */
    if (g_connected) {
        ImGui::Spacing();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 6);
        ImGui::BeginChild("##keys", ImVec2(0, keysH), true,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        /* 诊断:内容区的真实尺寸。布局是按 1280x720 设计的,遮挡到底是
           宽度不够还是高度不够,看这两个数就知道 —— 猜了三轮都没猜中 */
        const ImVec2 box = ImGui::GetContentRegionAvail();
        ImGui::Text("pad %dx%d  (需 >=1280x720)  win %dx%d",
                    (int)box.x, (int)box.y,
                    (int)ImGui::GetIO().DisplaySize.x, (int)ImGui::GetIO().DisplaySize.y);
        drawKeyButtons();
        ImGui::EndChild();
    }

    if (!err.empty()) {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(COL_ERR));
        ImGui::TextWrapped("%s", err.c_str());
        ImGui::PopStyleColor();
    }
}

/* ---------------- 文件页 ---------------- */

static bool crumbButton(const char* label, bool current)
{
    ImGui::PushStyleColor(ImGuiCol_Button,
                          current ? IM_COL32(255, 255, 255, 16) : IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(255, 255, 255, 24));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(255, 255, 255, 32));
    ImGui::PushStyleColor(ImGuiCol_Text,
                          current ? ImGui::ColorConvertU32ToFloat4(COL_TEXT)
                                  : ImGui::ColorConvertU32ToFloat4(COL_TEXT_DIM));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10, 5));
    const bool clicked = ImGui::Button(label);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(4);
    return clicked;
}

static void drawBreadcrumb()
{
    if (crumbButton("SD 根目录", strcmp(g_path, "/") == 0)) {
        snprintf(g_path, sizeof(g_path), "/");
        refreshList();
    }

    std::string rest = g_path;
    if (!rest.empty() && rest[0] == '/') rest.erase(0, 1);

    std::string acc = "/";
    while (!rest.empty()) {
        const size_t pos = rest.find('/');
        const std::string seg = (pos == std::string::npos) ? rest : rest.substr(0, pos);
        rest = (pos == std::string::npos) ? std::string() : rest.substr(pos + 1);
        if (seg.empty()) continue;

        ImGui::SameLine(0, 2);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT_FAINT), "/");
        ImGui::SameLine(0, 2);

        const std::string target = acc + seg;
        if (crumbButton(seg.c_str(), rest.empty())) {
            snprintf(g_path, sizeof(g_path), "%s", target.c_str());
            refreshList();
        }
        acc = target + "/";
    }
}

/* 新建目录 / 重命名 / 上传 / 删除确认 */
static int g_modal = 0;                 /* 1=新建目录 2=重命名 3=上传 4=删除 */
static char g_modalInput1[512] = {0};
static char g_modalInput2[256] = {0};
static std::string g_modalTarget;
static std::vector<std::pair<std::string, bool>> g_modalTargets;   /* (路径, 是否目录) */
static bool g_modalIsDir = false;

/* 列表里的条目图标(目录=文件夹,文件=带折角的纸) */
static void drawEntryIcon(ImDrawList* dl, ImVec2 p, bool isDir, ImU32 col)
{
    if (isDir) {
        dl->AddRectFilled(ImVec2(p.x, p.y + 4), ImVec2(p.x + 16, p.y + 15), col, 2.0f);
        dl->AddRectFilled(ImVec2(p.x, p.y + 2), ImVec2(p.x + 7, p.y + 6), col, 1.5f);
    } else {
        dl->AddRect(ImVec2(p.x + 2, p.y + 2), ImVec2(p.x + 14, p.y + 16), col, 2.0f, 0, 1.2f);
        dl->AddLine(ImVec2(p.x + 9, p.y + 2), ImVec2(p.x + 14, p.y + 7), col, 1.2f);
        dl->AddLine(ImVec2(p.x + 9, p.y + 2), ImVec2(p.x + 9, p.y + 7), col, 1.2f);
        dl->AddLine(ImVec2(p.x + 9, p.y + 7), ImVec2(p.x + 14, p.y + 7), col, 1.2f);
    }
}

/* ---------------- 递归传输 ---------------- */

struct TransferJob {
    std::string remote;
    std::string local;
    uint64_t size = 0;
    bool isDir = false;
};

static std::string baseName(const std::string& p)
{
    const size_t slash = p.find_last_of('/');
    return (slash == std::string::npos) ? p : p.substr(slash + 1);
}

/* 递归展开远端目录(先压入目录任务,再压入文件任务) */
static bool collectRemote(const std::string& remote, const std::string& local,
                          std::vector<TransferJob>& jobs)
{
    std::vector<FtEntry> entries;
    if (!g_files->list(remote, entries)) return false;

    for (const FtEntry& e : entries) {
        if (g_ftCancel.load()) return true;

        TransferJob job;
        job.remote = joinPath(remote, e.name);
        job.local = local + "/" + e.name;
        if (e.type == 1) {
            job.isDir = true;
            jobs.push_back(job);
            if (!collectRemote(job.remote, job.local, jobs)) return false;
        } else {
            job.size = e.size;
            jobs.push_back(job);
        }
    }
    return true;
}

/* 递归展开本地目录 */
static bool collectLocal(const std::string& local, const std::string& remote,
                         std::vector<TransferJob>& jobs)
{
    struct stat st;
    if (stat(local.c_str(), &st) != 0) return false;

    if (S_ISDIR(st.st_mode)) {
        TransferJob job;
        job.remote = remote;
        job.local = local;
        job.isDir = true;
        jobs.push_back(job);

        DIR* d = opendir(local.c_str());
        if (!d) return false;
        struct dirent* ent;
        while ((ent = readdir(d)) != nullptr) {
            if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
            if (g_ftCancel.load()) { closedir(d); return true; }
            if (!collectLocal(local + "/" + ent->d_name,
                              joinPath(remote, ent->d_name), jobs)) {
                closedir(d);
                return false;
            }
        }
        closedir(d);
    } else if (S_ISREG(st.st_mode)) {
        TransferJob job;
        job.remote = remote;
        job.local = local;
        job.size = (uint64_t)st.st_size;
        jobs.push_back(job);
    }
    return true;
}

/* 在工作线程执行任务列表(上传或下载),结束时复位状态 */
static void runTransfer(std::vector<TransferJob> jobs, bool upload)
{
    uint64_t total = 0;
    int fileCount = 0;
    for (const auto& j : jobs)
        if (!j.isDir) { total += j.size; fileCount++; }

    g_ftTotal = total;
    g_ftDone = 0;

    uint64_t done = 0;
    int okCount = 0, failCount = 0;
    std::string firstErr;

    for (const TransferJob& j : jobs) {
        if (g_ftCancel.load()) break;

        if (j.isDir) {
            if (upload) g_files->mkdir(j.remote);
            else mkdir(j.local.c_str(), 0755);
            continue;
        }

        setFtStatus(std::string(upload ? "正在上传 " : "正在下载 ") + baseName(j.remote) +
                    "  (" + std::to_string(okCount + failCount + 1) + "/" +
                    std::to_string(fileCount) + ")");

        const bool ok = upload
            ? g_files->writeFile(j.local, j.remote,
                [&done](uint64_t d, uint64_t) { g_ftDone = done + d; })
            : g_files->readFile(j.remote, j.local,
                [&done](uint64_t d, uint64_t) { g_ftDone = done + d; });

        done += j.size;
        g_ftDone = done;

        if (ok) {
            okCount++;
        } else {
            failCount++;
            if (firstErr.empty()) firstErr = g_files->lastError();
        }
    }

    if (g_ftCancel.load())
        setFtStatus(upload ? "上传已取消" : "下载已取消");
    else if (failCount == 0)
        setFtStatus((upload ? "已上传 " : "已下载 ") + std::to_string(okCount) + " 个文件" +
                    (upload ? "" : " 到 " + downloadDir()));
    else {
        setFtStatus(std::to_string(failCount) + " 项失败: " + firstErr);
        setError(firstErr);
    }

    g_ftDone = 0;
    g_ftTotal = 0;
    g_ftCancel = false;
    g_ftBusy = false;
    g_refreshRequest = true;
}

/* 下载选中项(目录递归打包下载到 ~/Downloads) */
static void beginDownloadSelected()
{
    if (!g_files || g_ftBusy) return;

    struct Root { std::string remote; bool isDir; };
    std::vector<Root> roots;
    for (int idx : selectedIndices())
        roots.push_back({joinPath(g_path, g_entries[idx].name),
                         g_entries[idx].type == 1});
    if (roots.empty()) return;

    clearError();
    g_ftBusy = true;
    g_ftCancel = false;
    std::thread([roots]() {
        std::vector<TransferJob> jobs;
        for (const Root& r : roots) {
            TransferJob job;
            job.remote = r.remote;
            job.local = downloadDir() + "/" + baseName(r.remote);

            if (r.isDir) {
                job.isDir = true;
                jobs.push_back(job);
                if (!collectRemote(job.remote, job.local, jobs)) {
                    setFtStatus("展开目录失败: " + g_files->lastError());
                    g_ftBusy = false;
                    return;
                }
            } else {
                uint8_t type = 0;
                uint64_t size = 0;
                if (!g_files->stat(r.remote, type, size)) {
                    setFtStatus("读取文件信息失败: " + g_files->lastError());
                    g_ftBusy = false;
                    return;
                }
                job.size = size;
                jobs.push_back(job);
            }
        }
        runTransfer(std::move(jobs), false);
    }).detach();
}

/* 上传本地文件/目录(目录会在远端同名创建) */
static void beginUploadPaths(const std::vector<std::string>& locals)
{
    if (!g_files || g_ftBusy || locals.empty()) return;
    const std::string dir = g_path;

    clearError();
    g_ftBusy = true;
    g_ftCancel = false;
    std::thread([locals, dir]() {
        std::vector<TransferJob> jobs;
        for (const auto& local : locals) {
            if (!collectLocal(local, joinPath(dir, baseName(local)), jobs)) {
                setFtStatus("无法读取本地路径: " + local);
                setError("无法读取本地路径: " + local);
                g_ftBusy = false;
                return;
            }
        }
        runTransfer(std::move(jobs), true);
    }).detach();
}

static void startUpload()
{
    if (!g_files) return;
    const std::string local = expandHome(g_modalInput1);
    if (local.empty()) return;

    /* 指定了目标文件名:单文件上传并改名 */
    const std::string name = g_modalInput2;
    if (name.empty()) {
        ImGui::CloseCurrentPopup();
        beginUploadPaths({ local });
        return;
    }

    struct stat st;
    if (stat(local.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        setError("本地文件不存在: " + local);
        return;
    }

    TransferJob job;
    job.remote = joinPath(g_path, name);
    job.local = local;
    job.size = (uint64_t)st.st_size;

    clearError();
    g_ftBusy = true;
    g_ftCancel = false;
    ImGui::CloseCurrentPopup();
    std::thread([job]() { runTransfer({ job }, true); }).detach();
}

static void drawModals()
{
    /* 新建目录 */
    if (ImGui::BeginPopupModal("新建目录", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT_DIM), "位置: %s", g_path);
        ImGui::SetNextItemWidth(360);
        ImGui::InputTextWithHint("##dirname", "目录名", g_modalInput1, sizeof(g_modalInput1));
        ImGui::Spacing();
        if (ImGui::Button("创建", ImVec2(110, 32)) && g_modalInput1[0]) {
            if (g_files && g_files->mkdir(joinPath(g_path, g_modalInput1))) {
                setFtStatus(std::string("已创建目录: ") + g_modalInput1);
                g_modalInput1[0] = 0;
                refreshList();
                ImGui::CloseCurrentPopup();
            } else {
                setError(g_files ? g_files->lastError() : "未连接");
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("取消", ImVec2(110, 32))) {
            g_modalInput1[0] = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    /* 重命名 */
    if (ImGui::BeginPopupModal("重命名", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT_DIM), "当前: %s", g_modalTarget.c_str());
        ImGui::SetNextItemWidth(360);
        ImGui::InputTextWithHint("##newname", "新名称", g_modalInput1, sizeof(g_modalInput1));
        ImGui::Spacing();
        if (ImGui::Button("确定", ImVec2(110, 32)) && g_modalInput1[0]) {
            if (g_files && g_files->rename(g_modalTarget, joinPath(g_path, g_modalInput1))) {
                setFtStatus("已重命名");
                g_modalInput1[0] = 0;
                refreshList();
                ImGui::CloseCurrentPopup();
            } else {
                setError(g_files ? g_files->lastError() : "未连接");
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("取消", ImVec2(110, 32))) {
            g_modalInput1[0] = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    /* 上传 */
    if (ImGui::BeginPopupModal("上传文件", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT_DIM), "目标目录: %s", g_path);
        ImGui::SetNextItemWidth(460);
        ImGui::InputTextWithHint("##localpath", "本地文件路径(可拖入或填 ~/Downloads/xxx)",
                                g_modalInput1, sizeof(g_modalInput1));
        ImGui::SetNextItemWidth(460);
        ImGui::InputTextWithHint("##remoteName", "上传后的文件名(留空=用原文件名)",
                                g_modalInput2, sizeof(g_modalInput2));
        ImGui::Spacing();
        ImGui::BeginDisabled(g_modalInput1[0] == 0);
        if (ImGui::Button("上传", ImVec2(110, 32))) startUpload();
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("取消", ImVec2(110, 32))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    /* 删除确认 */
    if (ImGui::BeginPopupModal("删除确认", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const int count = (int)g_modalTargets.size();
        if (count > 1) {
            ImGui::Text("确定删除以下 %d 项?", count);
            for (int i = 0; i < count && i < 6; i++)
                ImGui::BulletText("%s", g_modalTargets[i].first.c_str());
            if (count > 6)
                ImGui::BulletText("…共 %d 项", count);
        } else {
            ImGui::Text("确定删除%s?", g_modalIsDir ? "目录(含全部内容)" : "文件");
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_ERR), "%s",
                               g_modalTargets.empty() ? "" : g_modalTargets[0].first.c_str());
        }
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.22f, 0.22f, 1.0f));
        if (ImGui::Button("删除", ImVec2(110, 32))) {
            int okCount = 0;
            std::string firstErr;
            for (const auto& target : g_modalTargets) {
                if (g_files && g_files->remove(target.first, target.second))
                    okCount++;
                else if (firstErr.empty())
                    firstErr = g_files ? g_files->lastError() : "未连接";
            }
            setFtStatus(firstErr.empty()
                ? ("已删除 " + std::to_string(okCount) + " 项")
                : ("部分删除失败: " + firstErr));
            g_modalTargets.clear();
            refreshList();
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (ImGui::Button("取消", ImVec2(110, 32))) {
            g_modalTargets.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

static void drawFilePage()
{
    if (!g_connected || !g_files) {
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const char* msg = !g_connected ? "尚未连接,请先连接 Switch"
                                       : "当前连接不支持文件传输";
        const char* hint = !g_connected ? "USB 或 Wi-Fi 连接后即可浏览 SD 卡"
                                        : "请升级 Switch 端 SwLink 后重试";
        const float w = ImGui::CalcTextSize(msg).x;
        ImGui::SetCursorPos(ImVec2((avail.x - w) * 0.5f, avail.y * 0.42f));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT_DIM), "%s", msg);
        const float hw = ImGui::CalcTextSize(hint).x;
        ImGui::SetCursorPos(ImVec2((avail.x - hw) * 0.5f, avail.y * 0.42f + 26.0f));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT_FAINT), "%s", hint);
        const std::string err = errorText();
        if (!err.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(COL_ERR));
            ImGui::TextWrapped("%s", err.c_str());
            ImGui::PopStyleColor();
        }
        return;
    }

    /* 首次进入自动列根目录;上传完成后自动刷新 */
    if (!g_filesLoaded) {
        g_filesLoaded = true;
        refreshList();
    }
    if (g_refreshRequest.exchange(false))
        refreshList();

    buildView();

    /* 标题行:通道 + 目录统计 */
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(COL_TEXT));
    ImGui::TextUnformatted("SD 卡文件");
    ImGui::PopStyleColor();
    ImGui::SameLine(0, 12);
    chip(g_useWifi ? "Wi-Fi 文件通道" : "USB 文件通道", COL_ACCENT);
    ImGui::SameLine(0, 12);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT_FAINT), "%d 项",
                       (int)g_entries.size());

    ImGui::Spacing();

    /* 面包屑 */
    drawBreadcrumb();

    ImGui::Spacing();

    const std::vector<int> sel = selectedIndices();
    const bool hasSel = !sel.empty();
    bool selHasDir = false;
    for (int idx : sel) {
        if (g_entries[idx].type == 1) selHasDir = true;
    }

    /* 工具栏:左侧导航与写入,右侧对选中项操作 */
    const ImVec2 btnSize(0, 32);

    ImGui::BeginDisabled(g_ftBusy);
    if (ghostButton("刷新", btnSize))
        refreshList();
    ImGui::SameLine(0, 8);
    {
        const std::string up = g_path;
        ImGui::BeginDisabled(g_ftBusy || up == "/");
        if (ghostButton("上一级", btnSize)) {
            std::string p = up;
            while (p.size() > 1 && p.back() == '/') p.pop_back();
            const size_t pos = p.find_last_of('/');
            p = (pos == 0 || pos == std::string::npos) ? "/" : p.substr(0, pos);
            snprintf(g_path, sizeof(g_path), "%s", p.c_str());
            refreshList();
        }
        ImGui::EndDisabled();
    }
    ImGui::SameLine(0, 8);
    if (ghostButton("上传", btnSize)) {
        g_modalInput1[0] = 0;
        g_modalInput2[0] = 0;
        ImGui::OpenPopup("上传文件");
    }
    ImGui::SameLine(0, 8);
    if (ghostButton("新建目录", btnSize)) {
        g_modalInput1[0] = 0;
        ImGui::OpenPopup("新建目录");
    }
    ImGui::EndDisabled();

    /* 右侧:搜索框 + 主操作 */
    {
        const float groupW = 300.0f;
        const float x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - groupW;
        if (x > ImGui::GetCursorPosX())
            ImGui::SetCursorPosX(x);

        ImGui::SetNextItemWidth(150);
        if (ImGui::InputTextWithHint("##filter", "搜索名称", g_filter, sizeof(g_filter)))
            clearSelection();
        ImGui::SameLine(0, 8);

        ImGui::BeginDisabled(g_ftBusy || !hasSel);
        if (accentButton(sel.size() > 1 ? "下载选中" : "下载", ImVec2(0, 32)))
            beginDownloadSelected();
        ImGui::EndDisabled();
        ImGui::SameLine(0, 8);

        ImGui::BeginDisabled(g_ftBusy || sel.size() != 1);
        if (ghostButton("重命名", ImVec2(0, 32)) && sel.size() == 1) {
            snprintf(g_modalInput1, sizeof(g_modalInput1), "%s", g_entries[sel[0]].name.c_str());
            g_modalTarget = joinPath(g_path, g_entries[sel[0]].name);
            ImGui::OpenPopup("重命名");
        }
        ImGui::EndDisabled();
        ImGui::SameLine(0, 8);

        ImGui::BeginDisabled(g_ftBusy || !hasSel);
        if (dangerButton("删除", ImVec2(0, 32)) && hasSel) {
            g_modalTargets.clear();
            for (int idx : sel)
                g_modalTargets.emplace_back(joinPath(g_path, g_entries[idx].name),
                                            g_entries[idx].type == 1);
            g_modalIsDir = selHasDir;
            ImGui::OpenPopup("删除确认");
        }
        ImGui::EndDisabled();
    }

    ImGui::Spacing();

    /* 文件列表 */
    const std::string err = errorText();
    const float bottomH = (g_ftBusy.load() ? 36.0f : 70.0f) + (err.empty() ? 0.0f : 24.0f);
    const float listH = ImGui::GetContentRegionAvail().y - bottomH;
    const ImGuiTableFlags tf = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                               ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_PadOuterX;

    int enterIdx = -1;
    int ctxIdx = -1;

    if (ImGui::BeginTable("##files", 3, tf, ImVec2(0, listH > 60 ? listH : 60))) {
        ImGui::TableSetupColumn("类型", ImGuiTableColumnFlags_WidthFixed, 52.0f);
        ImGui::TableSetupColumn("名称", ImGuiTableColumnFlags_WidthStretch |
                                      ImGuiTableColumnFlags_DefaultSort, 0.0f, 1);
        ImGui::TableSetupColumn("大小", ImGuiTableColumnFlags_WidthFixed |
                                        ImGuiTableColumnFlags_PreferSortDescending, 110.0f, 2);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        /* 点击表头排序(目录始终排在前面) */
        if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs()) {
            if (specs->SpecsCount > 0 && specs->SpecsDirty) {
                const int col = specs->Specs[0].ColumnIndex;
                const bool asc =
                    specs->Specs[0].SortDirection == ImGuiSortDirection_Ascending;
                std::stable_sort(g_entries.begin(), g_entries.end(),
                    [col, asc](const FtEntry& a, const FtEntry& b) {
                        if (a.type != b.type) return a.type == 1;
                        if (col == 2) return asc ? a.size < b.size : a.size > b.size;
                        std::string la = a.name, lb = b.name;
                        for (char& c : la) c = (char)std::tolower((unsigned char)c);
                        for (char& c : lb) c = (char)std::tolower((unsigned char)c);
                        return asc ? la < lb : la > lb;
                    });
                specs->SpecsDirty = false;
                clearSelection();
                buildView();
            }
        }

        if (g_view.empty()) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Dummy(ImVec2(0, 3));
            ImGui::TableNextColumn();
            if (g_entries.empty()) {
                ImGui::TextDisabled("空目录");
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT_FAINT),
                                   "把文件或文件夹拖进窗口即可上传");
            } else {
                ImGui::TextDisabled("没有匹配“%s”的条目", g_filter);
            }
            ImGui::TableNextColumn();
        }

        for (int r = 0; r < (int)g_view.size(); r++) {
            const int i = g_view[r];
            const FtEntry& e = g_entries[i];

            ImGui::PushID(i);
            ImGui::TableNextRow();

            if (rowSelected(i))
                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, COL_ROW_SEL);

            /* 类型列:手绘图标 */
            ImGui::TableNextColumn();
            {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                drawEntryIcon(ImGui::GetWindowDrawList(),
                              ImVec2(p.x + 4, p.y + ImGui::GetTextLineHeight() * 0.5f - 9),
                              e.type == 1,
                              e.type == 1 ? COL_ACCENT : COL_TEXT_FAINT);
                ImGui::Dummy(ImVec2(20, ImGui::GetTextLineHeight()));
            }

            /* 名称列 */
            ImGui::TableNextColumn();
            if (ImGui::Selectable(e.name.c_str(), rowSelected(i),
                                  ImGuiSelectableFlags_AllowDoubleClick,
                                  ImVec2(0, 26))) {
                handleRowClick(i);
                if (ImGui::IsMouseDoubleClicked(0)) {
                    if (e.type == 1) {
                        enterIdx = i;
                    } else {
                        clearSelection();
                        g_selected = i;
                        beginDownloadSelected();
                    }
                }
            }
            if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                if (!rowSelected(i)) {
                    g_multi.clear();
                    g_selected = i;
                    g_anchor = i;
                }
                ctxIdx = i;
                ImGui::OpenPopup("###rowctx");
            }

            /* 大小列 */
            ImGui::TableNextColumn();
            if (e.type == 2) {
                const std::string sz = humanSize(e.size);
                const float tw = ImGui::CalcTextSize(sz.c_str()).x;
                const float availW = ImGui::GetContentRegionAvail().x;
                const float dx = (availW - tw - 8.0f) > 0.f ? (availW - tw - 8.0f) : 0.f;
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + dx);
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT_DIM), "%s", sz.c_str());
            } else {
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT_FAINT), "—");
            }

            ImGui::PopID();
        }

        ImGui::EndTable();
    }

    if (enterIdx >= 0) {
        const std::string target = joinPath(g_path, g_entries[enterIdx].name);
        snprintf(g_path, sizeof(g_path), "%s", target.c_str());
        refreshList();
    }

    if (ctxIdx >= 0 && ctxIdx < (int)g_entries.size())
        g_ctxIndex = ctxIdx;

    /* 右键菜单 */
    if (ImGui::BeginPopup("###rowctx")) {
        if (g_ctxIndex >= 0 && g_ctxIndex < (int)g_entries.size()) {
            const FtEntry& e = g_entries[g_ctxIndex];
            const std::string full = joinPath(g_path, e.name);

            ImGui::TextDisabled("%s", e.name.c_str());
            ImGui::Separator();

            if (ImGui::MenuItem(e.type == 1 ? "打开" : "下载")) {
                g_selected = g_ctxIndex;
                g_multi.clear();
                if (e.type == 1) {
                    snprintf(g_path, sizeof(g_path), "%s", full.c_str());
                    refreshList();
                } else {
                    beginDownloadSelected();
                }
            }
            if (ImGui::MenuItem("重命名")) {
                snprintf(g_modalInput1, sizeof(g_modalInput1), "%s", e.name.c_str());
                g_modalTarget = full;
                ImGui::CloseCurrentPopup();
                ImGui::OpenPopup("重命名");
            }
            if (ImGui::MenuItem("复制路径"))
                ImGui::SetClipboardText(full.c_str());
            ImGui::Separator();
            if (ImGui::MenuItem("删除")) {
                g_modalTargets.clear();
                g_modalTargets.emplace_back(full, e.type == 1);
                g_modalIsDir = (e.type == 1);
                ImGui::CloseCurrentPopup();
                ImGui::OpenPopup("删除确认");
            }
        }
        ImGui::EndPopup();
    }

    /* 键盘操作:仅在没有输入框/弹窗抢焦点时生效 */
    ImGuiIO& io = ImGui::GetIO();
    const bool canKey = !g_ftBusy.load() && !io.WantTextInput &&
                        ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows);
    if (canKey) {
        const bool mod = io.KeySuper || io.KeyCtrl;
        if (mod && ImGui::IsKeyPressed(ImGuiKey_A)) {
            g_multi.clear();
            g_selected = -1;
            for (int idx : g_view) g_multi.push_back(idx);
            if (!g_multi.empty()) {
                g_selected = g_multi.front();
                g_multi.erase(g_multi.begin());
            }
        }
        if (mod && ImGui::IsKeyPressed(ImGuiKey_R))
            refreshList();
        if (ImGui::IsKeyPressed(ImGuiKey_Backspace) && strcmp(g_path, "/") != 0) {
            std::string p = g_path;
            while (p.size() > 1 && p.back() == '/') p.pop_back();
            const size_t pos = p.find_last_of('/');
            p = (pos == 0 || pos == std::string::npos) ? "/" : p.substr(0, pos);
            snprintf(g_path, sizeof(g_path), "%s", p.c_str());
            refreshList();
        }
        if ((ImGui::IsKeyPressed(ImGuiKey_Delete)) && !selectedIndices().empty()) {
            g_modalTargets.clear();
            bool anyDir = false;
            for (int idx : selectedIndices()) {
                g_modalTargets.emplace_back(joinPath(g_path, g_entries[idx].name),
                                            g_entries[idx].type == 1);
                anyDir = anyDir || g_entries[idx].type == 1;
            }
            g_modalIsDir = anyDir;
            ImGui::OpenPopup("删除确认");
        }
        if ((ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)) &&
            g_selected >= 0 && g_selected < (int)g_entries.size()) {
            const FtEntry& e = g_entries[g_selected];
            if (e.type == 1) {
                const std::string target = joinPath(g_path, e.name);
                snprintf(g_path, sizeof(g_path), "%s", target.c_str());
                refreshList();
            } else {
                beginDownloadSelected();
            }
        }
        if ((ImGui::IsKeyPressed(ImGuiKey_DownArrow) || ImGui::IsKeyPressed(ImGuiKey_UpArrow)) &&
            !g_view.empty()) {
            int pos = -1;
            for (int k = 0; k < (int)g_view.size(); k++)
                if (g_view[k] == g_selected) pos = k;
            if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))
                pos = (pos < 0) ? 0 : std::min(pos + 1, (int)g_view.size() - 1);
            else
                pos = (pos <= 0) ? 0 : pos - 1;
            g_multi.clear();
            g_selected = g_view[pos];
            g_anchor = g_selected;
        }
    }

    /* 底部:进度 / 条目数 / 状态 / SD 空间 / 错误 */
    ImGui::Spacing();
    const bool busy = g_ftBusy.load();

    /* 速度/剩余时间的采样状态(跨帧保留) */
    static Uint64 s_lastTick = 0;
    static uint64_t s_lastDone = 0;
    static double s_speed = 0.0;

    if (busy) {
        const Uint64 now = SDL_GetTicks();
        const uint64_t done = g_ftDone.load();
        const uint64_t total = g_ftTotal.load();

        if (s_lastTick == 0) { s_lastTick = now; s_lastDone = done; }
        if (now - s_lastTick >= 300) {
            s_speed = (double)(done - s_lastDone) * 1000.0 / (double)(now - s_lastTick);
            s_lastTick = now;
            s_lastDone = done;
        }

        char label[160];
        float frac = -1.0f;
        if (total > 0) {
            frac = (float)((double)done / (double)total);
            const double remain = (double)(total - done);
            const double eta = s_speed > 0 ? remain / s_speed : 0.0;
            snprintf(label, sizeof(label), "%s / %s   ·   %.1f MB/s   ·   剩余 %s",
                     humanSize(done).c_str(), humanSize(total).c_str(),
                     s_speed / (1024.0 * 1024.0), humanTime(eta).c_str());
        } else {
            snprintf(label, sizeof(label), "正在统计文件…");
        }

        ImGui::ProgressBar(frac, ImVec2(ImGui::GetContentRegionAvail().x - 92, 18), label);
        ImGui::SameLine(0, 10);
        if (ImGui::Button("取消", ImVec2(82, 22)))
            g_ftCancel = true;
    } else {
        s_lastTick = 0;
        s_lastDone = 0;
        s_speed = 0.0;

        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(COL_TEXT_DIM));
        ImGui::Text("%d 个条目 · 已选 %d", (int)g_entries.size(),
                    (int)selectedIndices().size());
        const std::string status = ftStatus();
        if (!status.empty()) {
            ImGui::SameLine(0, 12);
            ImGui::TextDisabled("%s", status.c_str());
        }
        ImGui::PopStyleColor();

        if (g_sdTotal.load() > 0) {
            const uint64_t total = g_sdTotal.load();
            const uint64_t freeSpace = g_sdFree.load();
            const uint64_t used = total > freeSpace ? total - freeSpace : 0;
            const float frac = total > 0 ? (float)((double)used / (double)total) : 0.0f;

            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram,
                                  frac > 0.9f ? ImGui::ColorConvertU32ToFloat4(COL_ERR)
                                              : ImGui::ColorConvertU32ToFloat4(COL_ACCENT));
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(1, 1, 1, 0.06f));
            ImGui::ProgressBar(frac, ImVec2(180, 8), "");
            ImGui::PopStyleColor(2);
            ImGui::SameLine(0, 10);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT_FAINT),
                               "已用 %s / %s · 剩余 %s",
                               humanSize(used).c_str(), humanSize(total).c_str(),
                               humanSize(freeSpace).c_str());
        }

        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT_FAINT),
                           "双击进入/下载 · 右键更多操作 · ⌘A 全选 · Del 删除 · ⌘R 刷新 · 拖入即上传");
    }

    if (!err.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(COL_ERR));
        ImGui::TextWrapped("%s", err.c_str());
        ImGui::PopStyleColor();
    }

    drawModals();
}

/* ---------------- 帮助页 ---------------- */

static void helpRow(const char* title, const char* body)
{
    ImGui::Spacing();
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(COL_TEXT), "%s", title);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(COL_TEXT_DIM));
    ImGui::TextWrapped("%s", body);
    ImGui::PopStyleColor();
}

/* ---------------- NRO 推送页 ---------------- */

static bool endsWithNro(const std::string& s)
{
    return s.size() > 4 && s.compare(s.size() - 4, 4, ".nro") == 0;
}

static void startNxlinkPush()
{
    if (g_nxBusy.load())
        return;

    if (!g_connected || !g_files) {
        setNxStatus("请先连接 Switch(USB)");
        return;
    }
    if (g_nxNroPath[0] == '\0') {
        setNxStatus("请先选择本地的 .nro 文件(也可直接拖进窗口)");
        return;
    }
    if (!endsWithNro(g_nxSdPath)) {
        setNxStatus("Switch 上的保存路径必须以 .nro 结尾");
        return;
    }

    const std::string nro = g_nxNroPath;
    /* 设备端要求远端路径以 / 开头 */
    std::string sd = g_nxSdPath;
    if (sd[0] != '/') sd.insert(sd.begin(), '/');

    g_nxBusy = true;
    g_nxPercent = 0;
    setNxStatus("正在上传...");
    appendNxLog("推送 " + nro + " -> SD:" + sd);

    std::thread([nro, sd]() {
        FileClient* files = g_files;
        if (!files) {
            g_nxBusy = false;
            return;
        }

        /* hbmenu 只列 switch 目录,目录不存在就先建一个 */
        if (sd.rfind("/switch/", 0) == 0)
            files->mkdir("/switch");

        const bool ok = files->writeFile(nro, sd, [](uint64_t done, uint64_t total) {
            if (total > 0)
                g_nxPercent = (int)(done * 100 / total);
        });

        if (ok) {
            setNxStatus("已写入 SD 卡");
            appendNxLog("完成:SD:" + sd);
            appendNxLog("在 Switch 上按住 R 启动 hbmenu,进入 switch 目录点选该文件即可运行");
        } else {
            const std::string err = files->lastError();
            setNxStatus("推送失败: " + err);
            appendNxLog("失败: " + err);
        }
        g_nxBusy = false;
    }).detach();
}

static void drawNxlinkPage()
{
    ImGui::PushFont(g_fontTitle);
    ImGui::TextUnformatted("NRO 推送(USB)");
    ImGui::PopFont();

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(COL_TEXT_DIM));
    ImGui::TextWrapped(
        "通过 USB 把本地 .nro 直接写入 Switch 的 SD 卡,不需要网络。"
        "写入后到 Switch 上启动 hbmenu(按住 R 键进入全内存模式),在 switch 目录里点选它即可运行。");
    ImGui::PopStyleColor();

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::BeginDisabled(g_nxBusy.load());

    ImGui::SetNextItemWidth(520);
    ImGui::InputTextWithHint("##nxnro", "本地 .nro 文件路径(可拖拽文件到窗口)",
                             g_nxNroPath, sizeof(g_nxNroPath));

    ImGui::SetNextItemWidth(520);
    ImGui::InputTextWithHint("##nxdest", "Switch SD 卡上的保存路径,如 switch/xxx.nro",
                             g_nxSdPath, sizeof(g_nxSdPath));

    ImGui::Spacing();
    if (ImGui::Button(g_nxBusy.load() ? "上传中..." : "推送到 SD 卡", ImVec2(140, 34)))
        startNxlinkPush();
    ImGui::SameLine();
    if (ImGui::Button("清空记录", ImVec2(96, 34))) {
        std::lock_guard<std::mutex> lk(g_nxStatusMutex);
        g_nxLog.clear();
    }

    ImGui::EndDisabled();

    ImGui::SameLine();
    const std::string status = nxStatus();
    if (g_nxBusy.load())
        ImGui::TextDisabled("%s %d%%", status.c_str(), g_nxPercent.load());
    else if (!status.empty())
        ImGui::TextDisabled("%s", status.c_str());

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    const ImVec2 avail = ImGui::GetContentRegionAvail();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 10));
    ImGui::BeginChild("##nxlog", ImVec2(0, avail.y > 40 ? avail.y : 40), true,
                      ImGuiWindowFlags_HorizontalScrollbar);

    const bool atBottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f;
    const std::string log = nxLog();
    if (log.empty())
        ImGui::TextDisabled("推送记录会显示在这里");
    else
        ImGui::TextUnformatted(log.c_str());
    if (atBottom)
        ImGui::SetScrollHereY(1.0f);

    ImGui::EndChild();
    ImGui::PopStyleVar();
}

static void drawHelpPage()
{
    ImGui::PushFont(g_fontTitle);
    ImGui::TextUnformatted("使用帮助");
    ImGui::PopFont();

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(COL_TEXT_DIM));
    ImGui::TextWrapped(
        "SwLink 通过 USB 连接 Switch(大气层)与 macOS:串流游戏画面+声音,"
        "并可浏览/上传/下载 SD 卡文件。Switch 端需要安装 SwLink sysmodule,"
        "USB 设备 ID 为 16C0:27DA。");
    ImGui::PopStyleColor();

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    helpRow("没有画面?",
            "只有支持系统录屏(长按截图键)的游戏才能采集。主菜单和不支持的游戏会让 grc:d 一直"
            "阻塞,属正常现象;可安装 dvr-patches 解锁全部游戏。连接后请进入游戏并停留在游戏画面。");

    helpRow("连接失败/找不到设备?",
            "先在 Switch 上确认 sysmodule 已启动(关机重开 或 Tesla 菜单里启用),"
            "再确认 USB 线是数据线。串流与文件传输共用同一 USB 连接,不要与 SysDVR 同时运行。");

    helpRow("文件页操作",
            "单击选中,按住 Cmd 或 Shift 可多选;双击目录进入,双击文件直接下载到 ~/Downloads。"
            "把本地文件拖进窗口即可上传到当前目录。删除目录会连同内容一并删除,请谨慎操作。");

    helpRow("画质与延迟",
            "视频由 Switch 系统硬件编码,固定 720p30、码率不可调;若出现卡顿,优先检查 USB 线材与接口。"
            "音频为 PCM 48kHz 立体声,可在串流页切换静音。");

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(COL_TEXT_FAINT));
    ImGui::Text("版本 v0.2  ·  协议版本 %s  ·  项目地址 github.com/xbw12138/SwitchTools",
                SWLINK_PROTO_VERSION);
    ImGui::PopStyleColor();
}

/* ---------------- main ---------------- */

int main(int, char**)
{
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }

    /* 1440x900:内容区要放得下 1280 宽的手柄布局再加一条串流画面。
       1320x860 时内容区横向只有 1090,sx = 0.85,控件按 0.85 间距摆而尺寸
       不低于 85% —— 两者一挤就重叠。宽度给足才不用缩 */
    SDL_Window* window = SDL_CreateWindow("SwLink",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1440, 900,
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    SDL_Renderer* renderer = SDL_CreateRenderer(window, -1,
        SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!window || !renderer) {
        fprintf(stderr, "SDL 窗口/渲染器创建失败\n");
        return 1;
    }
    g_window = window;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    applyTheme();
    ImGui_ImplSDL2_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer2_Init(renderer);
    loadFonts();

    bool running = true;
    std::vector<std::string> dropped;          /* 拖入的文件,下一帧上传 */
    Uint32 fpsTick = SDL_GetTicks();
    Uint64 fpsFrames = 0;

    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_DROPFILE && ev.drop.file) {
                dropped.emplace_back(ev.drop.file);
                SDL_free(ev.drop.file);
                continue;   /* 不交给 ImGui,避免重复处理 */
            }
            ImGui_ImplSDL2_ProcessEvent(&ev);
            if (ev.type == SDL_QUIT) running = false;
            if (ev.type == SDL_WINDOWEVENT &&
                ev.window.event == SDL_WINDOWEVENT_CLOSE &&
                ev.window.windowID == SDL_GetWindowID(window)) running = false;
            if (ev.type == SDL_WINDOWEVENT &&
                ev.window.event == SDL_WINDOWEVENT_CLOSE &&
                g_vwin && ev.window.windowID == SDL_GetWindowID(g_vwin))
                closeVideoWindow();
        }

        /* 每秒统计一次解码帧率 */
        {
            const Uint32 now = SDL_GetTicks();
            if (now - fpsTick >= 1000) {
                const Uint64 frames = g_decoder.framesDecoded();
                g_fps = (float)(frames - fpsFrames) * 1000.0f / (float)(now - fpsTick);
                fpsFrames = frames;
                fpsTick = now;
            }
        }

        ImGui_ImplSDLRenderer2_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();

        /* 拖入的文件:NRO 页作为待推送文件,其它页上传到文件页当前目录 */
        if (!dropped.empty()) {
            if (g_page == 2) {
                const std::string& p = dropped.front();
                snprintf(g_nxNroPath, sizeof(g_nxNroPath), "%s", p.c_str());
                if (endsWithNro(p) && strcmp(g_nxSdPath, "switch/") == 0) {
                    const char* base = strrchr(p.c_str(), '/');
                    base = base ? base + 1 : p.c_str();
                    snprintf(g_nxSdPath, sizeof(g_nxSdPath), "switch/%s", base);
                }
                setNxStatus("已选择文件,点\"推送到 SD 卡\"");
            } else if (!g_files) {
                setError("请先连接 Switch,再拖入文件上传");
            } else if (g_ftBusy) {
                setError("有传输任务进行中,请稍后再拖入文件");
            } else {
                beginUploadPaths(dropped);
                g_page = 1;
            }
            dropped.clear();
        }

        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::Begin("SwLink", nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
            ImGuiWindowFlags_NoSavedSettings);

        drawTopBar();

        /* 侧边栏 */
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##sidebar", ImVec2(196, 0), false,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        drawSidebar();
        ImGui::EndChild();
        ImGui::PopStyleVar();

        ImGui::SameLine();

        /* 内容区:做成一张圆角卡片,与侧边栏区分开 */
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22, 18));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.082f, 0.092f, 0.112f, 1.0f));
        ImGui::BeginChild("##content", ImVec2(0, 0), true);
        if (g_page == 0)
            drawStreamPage(renderer);
        else if (g_page == 1)
            drawFilePage();
        else if (g_page == 2)
            drawNxlinkPage();
        else
            drawHelpPage();
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);

        ImGui::End();

        ImGui::Render();
        g_pixelScale = ImGui::GetIO().DisplayFramebufferScale.x;
        SDL_RenderSetScale(renderer, g_pixelScale, g_pixelScale);
        SDL_SetRenderDrawColor(renderer, 14, 16, 20, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);

        /* 独立窗口每帧跟随更新 */
        drawVideoWindow();
    }

    disconnectDevice();

    closeVideoWindow();

    ImGui_ImplSDLRenderer2_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
