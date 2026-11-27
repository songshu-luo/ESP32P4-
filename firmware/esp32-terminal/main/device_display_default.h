/*
 * 设备清单默认值（进 git，工厂默认）
 *
 * 实际生效的清单在 main/device_display.h —— 由 Esp32Studio 生成并加入 .gitignore。
 * 缺失时 CMake 会从本文件复制一份，保证空仓库可直接编译。
 *
 * 清单顺序 = 总览页卡片顺序 = 监控页翻页顺序。
 * enabled = 0 的设备会被完全忽略（不分配槽位、不上屏）。
 * ALLOW_UNKNOWN = 1 时，清单之外的设备仍可动态占位（调试用，默认关闭）。
 */
#pragma once

#include "device_capacity.h"

#define DEVICE_DISPLAY_ALLOW_UNKNOWN (0)
#define DEVICE_DISPLAY_MAX           (TERMINAL_MAX_DEVICES)

typedef struct {
    const char *id;
    const char *name;
    int         enabled;
} device_display_entry_t;

#define DEVICE_DISPLAY_COUNT (3)

static const device_display_entry_t DEVICE_DISPLAY[] = {
    { "taishan-3m",   "泰山派 3M",   1 },
    { "windows-main", "Windows 主机", 1 },
    { "cloud-main",   "云服务器",     1 },
};