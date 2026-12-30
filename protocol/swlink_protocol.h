/*
 * swlink_protocol.h
 * SwLink USB 通信协议 —— Switch sysmodule 与 macOS 客户端共享
 *
 * 物理通道:一个 USB 设备,两个 vendor-specific 接口
 *   接口 0 (流):   EP OUT 握手 / EP IN  视频+音频复用包流
 *   接口 1 (文件): EP OUT 请求 / EP IN  响应
 * 两端均为小端 (Switch ARM64 / macOS x86_64|ARM64)
 */
#pragma once

#include <stdint.h>

#pragma pack(push, 1)

#ifdef __cplusplus
extern "C" {
#endif

#define SWLINK_PROTO_VERSION "01"

/* USB 设备标识 (社区通用 VID 0x16C0,自定义 PID) */
#define SWLINK_USB_VID 0x16C0
#define SWLINK_USB_PID 0x27DA

/* ---------------- 串流握手 ---------------- */

/* 主机插入后,console 主动往流接口 IN EP 写的字符串 (含 NUL,共 10 字节) */
#define SWLINK_HELLO "SwLink|" SWLINK_PROTO_VERSION

#define SWLINK_HANDSHAKE_MAGIC 0xAAAA1234u

/* host -> console,16 字节 */
typedef struct {
    uint32_t magic;          /* SWLINK_HANDSHAKE_MAGIC */
    uint16_t proto_ver;      /* '0','1' 两个 ASCII 字节 */
    uint8_t  want_video;
    uint8_t  want_audio;
    uint8_t  audio_batching; /* 0..SWLINK_AUDIO_MAX_BATCH,默认 3 */
    uint8_t  reserved[7];
} SwlinkHandshakeRequest;

#define SWLINK_HANDSHAKE_REQUEST_SIZE 16

enum {
    SWLINK_HANDSHAKE_OK          = 0,
    SWLINK_HANDSHAKE_BAD_MAGIC   = 1,
    SWLINK_HANDSHAKE_BAD_VERSION = 2,
    SWLINK_HANDSHAKE_BAD_SIZE    = 3,
    SWLINK_HANDSHAKE_BAD_REQUEST = 4,
};

/* console -> host,8 字节 */
typedef struct {
    uint32_t code;     /* 0 = OK */
    uint32_t reserved;
} SwlinkHandshakeResponse;

/* ---------------- 串流数据包 ---------------- */

#define SWLINK_PKT_MAGIC 0x534C5753u /* "SWLS" */

/* 无线心跳:客户端每 2s 发 1 字节,设备端只用于判断对端是否还活着 */
#define SWLINK_NET_PING 0xA5

typedef enum {
    SwlinkStream_Video = 1,
    SwlinkStream_Audio = 2,
} SwlinkStreamType;

/* 18 字节包头,后接 data_size 字节负载 */
typedef struct {
    uint32_t magic;      /* SWLINK_PKT_MAGIC */
    uint32_t data_size;
    uint64_t timestamp;  /* grc 时间戳,单位 us */
    uint8_t  type;       /* SwlinkStreamType */
    uint8_t  flags;      /* bit0: 负载以 SPS/PPS 开头 (视频)
                            bit1: 错误包,负载为 u32 Result */
} SwlinkStreamHeader;

#define SWLINK_STREAM_FLAG_SPSPPS 0x01
#define SWLINK_STREAM_FLAG_ERROR  0x02

/* 视频:Annex-B H.264 NAL(720p30,grc 默认),单包一个 NAL(或 SPSPPS+NAL)
   音频:PCM s16le 48kHz 立体声,0x1000 字节整数倍 */
#define SWLINK_VIDEO_BUF_SIZE   0x54000
#define SWLINK_AUDIO_CHUNK      0x1000
#define SWLINK_AUDIO_MAX_BATCH  5
#define SWLINK_AUDIO_BUF_SIZE   (SWLINK_AUDIO_CHUNK * (1 + SWLINK_AUDIO_MAX_BATCH))

/* ---------------- 无线(局域网 TCP) ----------------
 * 串流包与握手报文和 USB 完全一致,仅把「端点读写」换成 TCP 字节流。
 * 设备在 SWLINK_TCP_PORT 上监听,B 端先连接再按 USB 相同的顺序握手。
 */
#define SWLINK_TCP_PORT       12345
#define SWLINK_DISCOVER_PORT  12346
/* 局域网 SD 卡文件通道:与串流分开监听,连上即为裸的 FT 请求/响应流 */
#define SWLINK_FT_TCP_PORT    12347

/* UDP 发现:主机向广播地址发 16 字节请求,设备回同样大小的响应。
 * 响应源 IP 即设备地址,不必在负载里再带一遍。 */
#define SWLINK_DISCOVER_REQ   "SWLINK-DISCOVER"  /* 15 字符 + NUL */
#define SWLINK_DISCOVER_RESP  "SWLINK-HERE"      /* 11 字符 + NUL */

typedef struct {
    char     magic[16];   /* SWLINK_DISCOVER_REQ / SWLINK_DISCOVER_RESP */
    uint16_t tcp_port;    /* 响应:串流端口(小端) */
    uint16_t proto_ver;   /* '0','1' 两个 ASCII 字节 */
    uint16_t ft_port;     /* 响应:文件端口(小端),0 = 不支持 */
    uint16_t reserved;
} SwlinkDiscoveryMsg;

/* ---------------- 文件传输 ---------------- */

#define SWLINK_FT_MAGIC 0x464C5753u /* "SWLF" */

typedef enum {
    SwlinkFt_Ping   = 0, /* 响应 payload = 协议版本字符串 */
    SwlinkFt_List   = 1, /* 请求 payload: 路径;  响应 payload: 条目序列 */
    SwlinkFt_Stat   = 2, /* 请求 payload: 路径;  响应 payload: [u8 type][u64 size] */
    SwlinkFt_Read   = 3, /* offset/size 在 header;响应 payload: 文件数据 */
    SwlinkFt_Write  = 4, /* offset/size 在 header;请求 payload: 文件数据 */
    SwlinkFt_Mkdir  = 5,
    SwlinkFt_Delete = 6, /* offset 低 1 位: 1 = 递归删除目录 */
    SwlinkFt_Rename = 7, /* payload: [u16 len][旧路径][u16 len][新路径] */
    SwlinkFt_StatFs = 8, /* 请求 payload: 路径;响应 payload: [u64 total][u64 free] */
    SwlinkFt_Key    = 9, /* 注入按键:offset = SwlinkKey 位掩码,payload 为空 */
    SwlinkFt_Exit   = 10,/* 系统键:offset = SwlinkSystemKey,payload 为空 */
    SwlinkFt_Launch = 11,/* 启动 nro:请求 payload = [u16 len][路径][u16 len][args] */
    SwlinkFt_Touch  = 12,/* 坐标触摸:offset = x,size = y,payload 为空 */
} SwlinkFtCmd;

/* SwlinkFt_Key 的按键位掩码,设备端原样透传给 hiddbg,不做位映射,故顺序不可改动。

   位定义有两套,这是真机踩出来的:
   · HidNpadButton(hid.h) 把 bit16-23 当作四个摇杆的左/上/右/下伪键;
   · HiddbgNpadButton(hiddbg.h) 才是 hiddbgApplyHdlsStateList 真正读的位。
     它只有两位(bit18=Home、bit19=Capture),注释写明"For the remaining
     buttons, see HidNpadButton" —— 是补充枚举,把这两位复用成系统键,
     其余位沿用 HidNpadButton。系统配置层(hidsys.h 的
     HidcfgDigitalButtonAssignment)编号更是 20/21。
   所以注入 0x40000 得到 Home 而非"左摇杆右"、0x80000 得到截图而非
   "左摇杆下" —— 不是两套语义打架,是同一层里的位复用。

   另外 hiddbg 对 buttons 做 0xfffffffff00fffff 掩码(9.0.0+),bit20-31 被清零,
   故 stickr-* 四个伪键目前送不进去;方向键 left/up/right/down 则被掌机模式的
   borealis 映射为 None(见 switch_input.cpp 的 SWITCH_BUTTONS_HALF_MAPPING),
   导航要靠 stickl-*。 */
enum {
    SWLINK_KEY_A            = 1ULL << 0,
    SWLINK_KEY_B            = 1ULL << 1,
    SWLINK_KEY_X            = 1ULL << 2,
    SWLINK_KEY_Y            = 1ULL << 3,
    SWLINK_KEY_STICK_L      = 1ULL << 4,
    SWLINK_KEY_STICK_R      = 1ULL << 5,
    SWLINK_KEY_L            = 1ULL << 6,
    SWLINK_KEY_R            = 1ULL << 7,
    SWLINK_KEY_ZL           = 1ULL << 8,
    SWLINK_KEY_ZR           = 1ULL << 9,
    SWLINK_KEY_PLUS         = 1ULL << 10,
    SWLINK_KEY_MINUS        = 1ULL << 11,
    SWLINK_KEY_DPAD_LEFT    = 1ULL << 12,
    SWLINK_KEY_DPAD_UP      = 1ULL << 13,
    SWLINK_KEY_DPAD_RIGHT   = 1ULL << 14,
    SWLINK_KEY_DPAD_DOWN    = 1ULL << 15,
    SWLINK_KEY_STICK_L_LEFT = 1ULL << 16,
    SWLINK_KEY_STICK_L_UP   = 1ULL << 17,
    /* 与 HiddbgNpadButton_Home 同位:注入这一位系统按 Home 处理 */
    SWLINK_KEY_STICK_L_RIGHT= 1ULL << 18,
    SWLINK_KEY_HOME         = 1ULL << 18,
    /* 与 HiddbgNpadButton_Capture 同位:注入这一位系统按截图处理 */
    SWLINK_KEY_STICK_L_DOWN = 1ULL << 19,
    SWLINK_KEY_CAPTURE      = 1ULL << 19,
    /* 以下四位的 buttons 落在 0xfffffffff00fffff 掩码的空洞里,button 侧无效;
       但 analog_stick_r 模拟量不经该掩码,故 stickForButtons 仍会写 */
    SWLINK_KEY_STICK_R_LEFT = 1ULL << 20,
    SWLINK_KEY_STICK_R_UP   = 1ULL << 21,
    SWLINK_KEY_STICK_R_RIGHT= 1ULL << 22,
    SWLINK_KEY_STICK_R_DOWN = 1ULL << 23,
};

/* SwlinkFt_Exit 系统键:五种 sysmodule 实现全部无效(applet 会话缺失、
   手柄高位被忽略、hidsys 无人消费、SleepButton 无效句柄、pmshell 卡死),
   保留命令位以免协议回退,设备端当前直接回 OK 不做动作。
   退出改由应用侧读控制文件实现。 */
enum {
    SWLINK_SYSKEY_HOME_SHORT = 1,
    SWLINK_SYSKEY_HOME_LONG  = 2,
    SWLINK_SYSKEY_POWER_SHORT= 3,
    SWLINK_SYSKEY_POWER_LONG = 4,
    SWLINK_SYSKEY_SHUTDOWN   = 5,
    SWLINK_SYSKEY_CAPTURE    = 6,
};

/* 40 字节,请求与响应共用;响应中 status 非 0 即失败 */
typedef struct {
    uint32_t magic;       /* SWLINK_FT_MAGIC */
    uint32_t cmd;         /* SwlinkFtCmd */
    uint32_t seq;         /* 请求方递增,响应回显 */
    uint32_t status;      /* 响应:0 成功,否则为错误码 */
    uint64_t offset;      /* READ/WRITE 文件偏移;DELETE 作 is_dir 标志 */
    uint64_t size;        /* READ/WRITE 字节数 */
    uint32_t payload_len;
    uint32_t reserved;
} SwlinkFtHeader;

#define SWLINK_FT_CHUNK       0x80000u /* 单次 READ/WRITE 最大 512KB */
#define SWLINK_FT_PATH_MAX    768
#define SWLINK_FT_LIST_BATCH  64       /* 单个 LIST 响应最多条目数 */

/* 路径 payload 格式:[u16 len][path bytes]
   LIST 响应条目格式:[u8 type(1=dir,2=file)][u64 size][u16 name_len][name bytes] */

enum {
    SWLINK_FT_OK              = 0,
    SWLINK_FT_ERR_IO          = 1,
    SWLINK_FT_ERR_BAD_REQUEST = 2,
    SWLINK_FT_ERR_NOT_FOUND   = 3,
    SWLINK_FT_ERR_PATH_TOO_LONG = 4,
    SWLINK_FT_ERR_UNSUPPORTED = 5, /* 设备端未初始化对应服务(sysmodule 无 applet 会话等) */
};

#ifdef __cplusplus
}
#endif

#pragma pack(pop)

/* 编译期尺寸断言(两端编译器均支持 C11/C++11) */
#ifdef __cplusplus
static_assert(sizeof(SwlinkHandshakeRequest) == 16, "handshake request size");
static_assert(sizeof(SwlinkHandshakeResponse) == 8, "handshake response size");
static_assert(sizeof(SwlinkStreamHeader) == 18, "stream header size");
static_assert(sizeof(SwlinkFtHeader) == 40, "ft header size");
static_assert(sizeof(SwlinkDiscoveryMsg) == 24, "discovery msg size");
#else
_Static_assert(sizeof(SwlinkHandshakeRequest) == 16, "handshake request size");
_Static_assert(sizeof(SwlinkHandshakeResponse) == 8, "handshake response size");
_Static_assert(sizeof(SwlinkStreamHeader) == 18, "stream header size");
_Static_assert(sizeof(SwlinkFtHeader) == 40, "ft header size");
_Static_assert(sizeof(SwlinkDiscoveryMsg) == 24, "discovery msg size");
#endif
