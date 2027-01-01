/*
 * script.hpp
 * 按键脚本:CLI 与 App 共用同一套语法
 *
 * 语法(逗号分隔):
 *   <键>            脉冲按一下(设备端 250ms 自动放)
 *   hold:<键>       持续按住
 *   rel:<键>        释放
 *   wait:<毫秒>     纯等待
 *   stick:lx×ly     摇杆模拟量(可套在 hold:/rel: 上)
 */
#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct AutoStep {
    /* 动作:0=脉冲 1=按下 2=释放 3=等待 */
    int kind;
    /* 目标:0=按键(用 buttons) 1=摇杆(用 lx/ly/rx/ry)。
       与 kind 分开两个字段,是因为 hold:stick:… 要同时表达
       「持续按住」与「推摇杆」,一个字段装不下两维 */
    bool stick;
    uint64_t buttons;
    int ms;
    int32_t lx, ly, rx, ry;
};

/* 解析成功返回 true 且 out 非空;语法错误返回 false */
bool parseAutoScript(const std::string& spec, std::vector<AutoStep>& out);

/* 单个按键表达式 -> 位掩码。逗号分步(整串 OR),加号同时按。
   需要区分分步的调用方应自己按逗号拆,再对每段调 parseKeyCombo */
bool parseKeyCombo(const std::string& spec, uint64_t& out);

/* 单段(不含逗号) -> 位掩码。加号 = 同时按(l+r) */
bool parseCombo(const std::string& token, uint64_t& out);

/* 去首尾空白。fgets 会带回换行,所以 \r\n 也要去掉,
   否则 "help\n" != "help",命令永远匹配不上 */
std::string trimSpaces(const std::string& s);