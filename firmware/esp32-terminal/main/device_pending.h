/*
 * 待确认的新设备（M1）
 *
 * 一条链路：APP POST /api/v1/devices → 占槽 + 进入 pending → 屏幕弹窗 →
 * [允许] 落 token + 落 NVS；[拒绝] 或 60 s 无操作 → 释放槽位。
 *
 * 约定：
 *   - **同一时刻只允许一个 pending**（方案一次加一台）。再来一台时，若屏上
 *     那个还没处理，POST 会拿到 409 slots_full / 或按 id 复用现有 pending。
 *   - pending **不落 NVS**：掉电即作废，重启后该设备需要重新注册。
 *   - 时间基准统一用 esp_timer_get_time()/1000，不用 lv_tick：OTA 或日志
 *     卡顿时 lv_tick 会被拖慢，60 s 超时会变成几分钟。
 *   - 超时判定由 UI 的 500 ms 轮询调用 device_pending_tick()，不起新任务。
 *
 * 互斥：内部一把锁；调用方（HTTP handler / LVGL 事件回调）可以并发进来。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/** 屏确认等待时长（毫秒） */
#define DEVICE_PENDING_TTL_MS   (60000)

/**
 * @brief 初始化互斥量并清空 pending（不读 NVS；pending 本来就是易失态）
 *
 * 必须在 device_registry_init() 之后、ota_web_start_async() 之前调用。
 */
esp_err_t device_pending_init(void);

/**
 * @brief 开始一个 pending
 *
 * 生成 16 字节随机数 → 32 个小写 hex 作为 token，deadline = now + 60 s。
 *
 * 同一个 slot + 同一个 id 已经在 pending 时：**保留原 token**，只刷新
 * deadline（D06 的「pending 复用」分支），便于 APP 重试时拿到同一凭据。
 *
 * @return slot 越界 / id 非法 / 已有另一个 pending 时返回 ESP_ERR_INVALID_STATE
 */
esp_err_t device_pending_begin(int slot, const char *id, const char *name,
                               uint8_t type);

/** 拷出当前 pending 的 token（33 字节，含 NUL）；无 pending 时 out 置空串 */
void device_pending_token(char out[33]);

/**
 * @brief 取当前 pending 的 id / 类型字符串（供 POST 回包与 UI 显示）
 *
 * @return 有 pending 且两个缓冲都够大时返回 true
 */
bool device_pending_get(char *id, size_t id_len,
                        char *type_str, size_t type_len);

/** 是否有 pending 在进行中 */
bool device_pending_active(void);

/** 当前 pending 的槽位；无 pending 返回 -1 */
int device_pending_slot(void);

/**
 * @brief 屏幕 [允许]：mark_active → 写 token → 整表落 NVS
 *
 * 任一步失败都回滚成 reject（不留下半套状态），并返回错误。
 */
esp_err_t device_pending_confirm(void);

/** 屏幕 [拒绝] / 超时 / 确认回滚：释放槽位 + 清 token，pending 置空 */
void device_pending_reject(void);

/** 超时判定：active 且 now >= deadline 时 reject 并返回 true */
bool device_pending_tick(int64_t now_ms);

/**
 * @brief 把当前整张 active 槽位表落 NVS `dev`（与确认流程同一套语义）
 *
 * DELETE /api/v1/devices/{id} 用它：删完默认设备后重启不能复活，
 * 同时现网其它设备必须原样保留（M1 风险 R1）。
 */
esp_err_t device_pending_persist_active_table(void);

/* ------------------------------------------------------------ 屏确认开关 */

/**
 * @brief 「新设备接入需屏幕确认」是否开启（默认开）
 *
 * 读 NVS `set` 命名空间的 confirm（u8，1=需确认 / 0=自动接入），带内存缓存；
 * 键缺失或读失败一律按「开」处理，安全侧不 fail-open。
 */
bool device_pending_require_confirm(void);

/** 写 confirm 到 NVS 并刷新缓存；写失败只告警，内存值仍立即生效 */
esp_err_t device_pending_set_require_confirm(bool require);