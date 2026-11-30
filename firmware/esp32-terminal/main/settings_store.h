/*
 * 设置持久化（亮度 / 息屏超时）
 *
 * 职责只有一件：把两个数值读写到 NVS 的 `set` 命名空间。
 *   - bright：int32，亮度百分比
 *   - dim_to：uint32，息屏超时（毫秒，0 = 常亮）
 *
 * 本模块不做合法性校验、不做防抖、不碰内存状态；这些都在 app_settings.c。
 * 读接口要求两个键都成功读到才返回 true，任一缺失/类型不符都返回 false，
 * 由调用方决定回落到编译期默认值。
 *
 * 注意：app_settings_init() 在 main.c 里早于 device_auth_init()（后者才调用
 * nvs_flash_init），而 NVS 未初始化时 nvs_open() 会直接返回
 * ESP_ERR_NVS_NOT_INITIALIZED。因此本模块在每次读/写前做一次惰性、幂等的
 * nvs_flash_init()；初始化失败只告警并退化成本次开机不持久化，绝不擦除分区
 * （NO_FREE_PAGES / NEW_VERSION_FOUND 的擦除由 device_auth 负责）。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

/**
 * @brief 从 NVS 读取亮度与息屏超时
 *
 * 两个键都必须存在且类型正确才返回 true，任一缺失或类型不符返回 false，
 * 此时不保证写出参数（调用方应使用默认值）。
 *
 * @param bright  输出：亮度百分比
 * @param dim_to  输出：息屏超时（毫秒）
 */
bool settings_store_load(int *bright, uint32_t *dim_to);

/**
 * @brief 把亮度与息屏超时写入 NVS 并 commit
 *
 * @param bright  亮度百分比
 * @param dim_to  息屏超时（毫秒）
 * @return true 表示两个键都写入并 commit 成功
 */
bool settings_store_save(int bright, uint32_t dim_to);