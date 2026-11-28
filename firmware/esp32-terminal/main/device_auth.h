/*
 * 设备鉴权（批次 B）
 *
 * 三件事：
 *   1. NVS 初始化 + 从 `auth` 命名空间装载 token（admin / d0..d3）；
 *   2. 常量时间比较 + 按类（admin / device）独立计数的连续失败锁定；
 *   3. 用 USB Serial/JTAG（COM5，就是烧录那一路）写 token 的串口任务。
 *
 * 安全约定：
 *   - token 只存 32 个十六进制字符的原文，比较时逐字节累加差异、不提前退出；
 *   - token 永不回显、永不进日志（日志里只有 admin=set / dev0=unset 这种状态）；
 *   - NVS 未初始化或未配置 token 时，调用方必须返回 503 no_token，不允许 fail-open。
 *
 * 计次规则（D14）：
 *   - admin 一类、device 一类，**不按 slot 分**，避免被逐台试探绕过；
 *   - 连续 10 次失败锁 60 秒，锁定期内即使 token 正确也拒绝；
 *   - 校验成功才清零该类的失败计数。
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"

/**
 * @brief 初始化 NVS、装载 token、启动串口任务
 *
 * NVS 打开失败（NO_FREE_PAGES / NEW_VERSION_FOUND）会 erase 后重试一次。
 * 串口驱动装不上只告警不阻塞启动（这种情况下串口写 token 不可用，
 * 但不影响 HTTP 鉴权）。
 */
esp_err_t device_auth_init(void);

/** admin token 是否已配置（false 时 /api/v1/{id} 必须返回 503 no_token） */
bool device_auth_admin_ready(void);

/** 槽位 slot 的 device token 是否已配置（slot 越界返回 false） */
bool device_auth_device_ready(int slot);

/**
 * @brief 校验 admin token
 *
 * token 为 NULL 或长度 ≠ 32 直接按失败处理（并计入失败次数）。
 * 锁定期内恒返回 false。成功时清零 admin 类失败计数。
 */
bool device_auth_check_admin(const char *token);

/**
 * @brief 校验某槽位的 device token
 *
 * slot 越界、token 未配置、token 为 NULL / 长度 ≠ 32 都按失败处理。
 * 锁定期内恒返回 false。成功时清零 device 类失败计数。
 */
bool device_auth_check_device(int slot, const char *token);

/** 单独启动串口任务（device_auth_init 内部会调用；重复调用是幂等的） */
esp_err_t device_auth_serial_start(void);