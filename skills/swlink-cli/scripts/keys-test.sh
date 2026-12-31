#!/usr/bin/env bash
# swlink-cli 按键注入验证:逐个注入 27 项按键并核对位掩码
# (24 个按键位 + home/capture/shot 三个系统键名)
#
# 用法: scripts/keys-test.sh [--host <IP>] [swlink-cli 路径]
# 例:   scripts/keys-test.sh --host 192.168.31.164
#       scripts/keys-test.sh ./mac/build/swlink-cli

set -uo pipefail

HOST=""
CLI=""
LAST_ARG=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --host)
            HOST="${2:-}"; shift 2 ;;
        --host=*)
            HOST="${1#--host=}"; shift ;;
        -*)
            shift ;;
        *)
            LAST_ARG="$1"; shift ;;
    esac
done
# 最后一个非选项参数视为 CLI 路径
if [[ -n "$LAST_ARG" ]]; then
    CLI="$LAST_ARG"
fi
CLI=${CLI:-./mac/build/swlink-cli}

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
    sed -n '2,6p' "$0" | sed 's/^# *//'
    exit 0
fi

if [[ ! -x "$CLI" ]]; then
    echo "找不到可执行文件: $CLI" >&2
    echo "先构建: cd mac && cmake -S . -B build && cmake --build build -j4" >&2
    exit 1
fi

# 期望的按键名与位掩码(protocol/swlink_protocol.h 的 SwlinkKey 意图位)
EXPECTED=(
    "a:0x1" "b:0x2" "x:0x4" "y:0x8"
    "stickl:0x10" "stickr:0x20"
    "l:0x40" "r:0x80" "zl:0x100" "zr:0x200"
    "plus:0x400" "minus:0x800"
    "left:0x1000" "up:0x2000" "right:0x4000" "down:0x8000"
    "stickl-left:0x10000" "stickl-up:0x20000"
    "stickl-right:0x40000" "stickl-down:0x80000"
    "stickr-left:0x100000" "stickr-up:0x200000"
    "stickr-right:0x400000" "stickr-down:0x800000"
    # 系统键独立高位,设备端映射到 HDLS buttons bit18/19
    "home:0x1000000"
    "capture:0x2000000" "shot:0x2000000"
)

HOST_ARGS=()
[[ -n "$HOST" ]] && HOST_ARGS=(--host "$HOST")

pass=0
fail=0
for entry in "${EXPECTED[@]}"; do
    key="${entry%%:*}"
    want="${entry##*:}"

    out=$("$CLI" "${HOST_ARGS[@]}" key "$key" 2>&1)
    got=$(echo "$out" | grep -o "注入按键 0x[0-9a-f]*" | head -1 | awk '{print $2}')
    ok=$(echo "$out" | grep -c "^完成$")

    if [[ "$ok" -ge 1 && "$got" == "$want" ]]; then
        printf '  ✅ %-14s %s\n' "$key" "$got"
        pass=$((pass + 1))
    else
        printf '  ❌ %-14s 期望 %s,实际 %s\n' "$key" "$want" "${got:-<无输出>}"
        fail=$((fail + 1))
    fi
done

echo "=============================="
echo "通过 $pass / 失败 $fail (27 项,含 home/capture/shot 三个系统键名)"

if [[ "$fail" -gt 0 ]]; then
    echo
    echo "排查提示:"
    echo "  · 全部失败且报「接收响应时连接断开」-> 文件线程被卡死,重启主机"
    echo "  · 注入成功但界面无反应 -> 掌机模式下方向键被 borealis 映射为 None,"
    echo "    AnyCloud 里请改用 stickl-*;stickr-* 同样走模拟量通道"
    exit 1
fi

echo
echo "PASS: 27 项按键注入全部正确(24 个按键 + home/capture/shot 三个系统键名)"
echo "注意:这只验证 CLI→协议→sysmodule 三段链路;界面是否响应取决于前台应用。"