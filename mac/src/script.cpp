/*
 * script.cpp
 * 按键脚本解析:CLI 与 App 共用
 */
#include "script.hpp"

#include "../../protocol/swlink_protocol.h"

#include <cstdio>
#include <cstdlib>
#include <string>

/* 去首尾空白。fgets 会带回换行,所以 \r\n 也要去掉 */
std::string trimSpaces(const std::string& s)
{
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

/* 按键名 -> 位掩码。加号 = 合成一步同时按下 */
static bool parseOneKey(const std::string& token, uint64_t& out)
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
        { "stickl-right", SWLINK_KEY_STICK_L_RIGHT },
        { "stickl-down", SWLINK_KEY_STICK_L_DOWN },
        { "home", SWLINK_KEY_HOME },
        { "capture", SWLINK_KEY_CAPTURE },
        { "shot", SWLINK_KEY_CAPTURE },
        { "stickr-left", SWLINK_KEY_STICK_R_LEFT },
        { "stickr-up", SWLINK_KEY_STICK_R_UP },
        { "stickr-right", SWLINK_KEY_STICK_R_RIGHT },
        { "stickr-down", SWLINK_KEY_STICK_R_DOWN },
    };

    for (const auto& m : kMap) {
        if (token == m.name) { out |= m.mask; return true; }
    }
    fprintf(stderr, "未知按键: %s\n", token.c_str());
    return false;
}

bool parseCombo(const std::string& token, uint64_t& out)
{
    size_t pos = 0;
    bool any = false;
    while (pos <= token.size()) {
        size_t plus = token.find('+', pos);
        std::string part = token.substr(pos, plus == std::string::npos ? std::string::npos : plus - pos);
        part = trimSpaces(part);

        if (!part.empty()) {
            if (!parseOneKey(part, out)) return false;
            any = true;
        }
        if (plus == std::string::npos) break;
        pos = plus + 1;
    }
    return any;
}

bool parseKeyCombo(const std::string& spec, uint64_t& out)
{
    size_t pos = 0;
    bool any = false;
    while (pos <= spec.size()) {
        size_t comma = spec.find(',', pos);
        std::string token = spec.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        token = trimSpaces(token);

        if (!token.empty()) any = parseCombo(token, out);

        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return any;
}

bool parseAutoScript(const std::string& spec, std::vector<AutoStep>& out)
{
    out.clear();
    size_t pos = 0;
    while (pos <= spec.size()) {
        size_t comma = spec.find(',', pos);
        std::string token = spec.substr(pos, comma == std::string::npos
                                                  ? std::string::npos : comma - pos);
        if (comma == std::string::npos) pos = spec.size() + 1;
        else pos = comma + 1;

        token = trimSpaces(token);
        if (token.empty()) continue;

        AutoStep st = { 0, false, 0, 0, 0, 0, 0, 0 };
        std::string body = token;

        /* hold:/rel: 可以套在摇杆项上(hold:stick:16000x0 = 一直轻推),
           故先剥掉这层前缀,再判断剩下的是摇杆还是按键 */
        if (body.compare(0, 5, "hold:") == 0) { st.kind = 1; body = body.substr(5); }
        else if (body.compare(0, 4, "rel:") == 0) { st.kind = 2; body = body.substr(4); }

        if (body.compare(0, 6, "stick:") == 0) {
            /* 分量之间用 x 分隔(stick:16000x0),不能用逗号 —— 逗号是脚本项
               的分隔符,会被外层先拆掉。可只写左摇杆两项,也可写四项 */
            st.stick = true;
            const std::string rest = trimSpaces(body.substr(6));
            int v[4] = { 0, 0, 0, 0 };
            int n = 0;
            size_t p = 0;
            while (n < 4) {
                size_t xx = rest.find('x', p);
                std::string part = xx == std::string::npos
                    ? rest.substr(p) : rest.substr(p, xx - p);
                part = trimSpaces(part);
                if (!part.empty()) v[n++] = atoi(part.c_str());
                if (xx == std::string::npos) break;
                p = xx + 1;
            }
            if (n == 0) return false;
            st.lx = v[0]; st.ly = v[1]; st.rx = v[2]; st.ry = v[3];
        } else if (body.compare(0, 5, "wait:") == 0) {
            st.kind = 3;
            st.ms = atoi(body.substr(5).c_str());
            if (st.ms <= 0) st.ms = 1;
        } else {
            /* 按键名。kind 已由 hold:/rel: 设好,否则是脉冲 */
            if (!parseCombo(body, st.buttons)) return false;
        }
        out.push_back(st);
    }
    return !out.empty();
}