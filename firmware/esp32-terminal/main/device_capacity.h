/*
 * 设备容量单一来源（V0.1 统一宏）
 *
 * 以前 device_registry / UI 槽位数组 / device_display 三处各自写死 4，
 * 加一台设备要同时改三个文件，漏一个就只在运行时打一句警告。
 * 现在统一到这里，其余三处都只是别名。
 * 一致性由 device_registry.c / app_ui.c 里的 _Static_assert 在编译期强制。
 */
#pragma once

#define TERMINAL_MAX_DEVICES (4)
