/*
 * serve.hpp
 * swlink-cli 常驻服务:Unix socket 收注入命令,进程内直接调 FileClient
 *
 * 为什么要有它:CLI 每条命令都要起一个进程(动态链接 + 初始化 ~20ms),
 * 交互式拖摇杆时这个开销积少成多,手感发黏。常驻服务把它省掉。
 *
 * 稳定性设计:
 *   · 不常驻设备连接 —— 设备端文件服务一次只服务一个客户端(net_server.c
 *     顺序 accept),常驻握着会把 App 和其它 CLI 命令全挡住。
 *     每条请求自己开一次 link、用完关掉,和 CLI 直连完全一样。
 *   · 请求之间用一把互斥锁串行(设备本来也只能同时服务一个)。
 *   · 没有服务时客户端自动回落直连,命令照常成功。
 *   · 空闲超时自动退出(默认 300s)。
 */
#pragma once
#include <cstdint>
#include <string>

/* Unix socket 路径:按目标(usb / host[:port])区分,避免 --host 不同互相串 */
std::string serveSocketPath(const std::string& host, uint16_t filePort);

/* 常驻服务主循环。idleSec <= 0 表示不限时。返回退出码 */
int serveMain(const std::string& host, uint16_t filePort, int idleSec);

/* 请求常驻服务执行一条命令。
 * 返回 -1: 没有服务在跑(调用方应回落直连)
 *       0: 服务已执行成功,response 为输出文本
 *       1: 服务已执行但失败,response 为错误原因 */
int serveClientRequest(const std::string& host, uint16_t filePort,
                       const std::string& commandLine, std::string& response);

/* 让正在跑的常驻服务退出。返回 true 表示发到了 */
bool serveStop(const std::string& host, uint16_t filePort);
