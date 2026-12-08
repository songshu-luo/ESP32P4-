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
#include <stddef.h>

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
 * 接受旧 32 位十六进制 admin token，或由它稳定派生的 6 位数字 PIN。
 * token 为 NULL 或长度不是 32 / 6 直接按失败处理（并计入失败次数）。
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

/* ------------------------------------------------------------ M1 管理接口 */

/**
 * @brief 写入某槽位的 device token（M1：屏幕确认后由 device_pending 调用）
 *
 * 规范化：转小写、必须是 32 个十六进制字符。写入 `d{slot}` 并 commit，
 * 成功后同步更新内存里的 s_device[slot]。
 *
 * @return slot 越界 / 格式非法返回 ESP_ERR_INVALID_ARG；NVS 未就绪返回
 *         ESP_ERR_INVALID_STATE；其余返回 NVS 的错误码
 *
 * token 永不打印：日志只有 "auth dev{n}=set"。
 */
esp_err_t device_auth_set_device_token(int slot, const char *token_hex32);

/**
 * @brief 清除某槽位的 device token（M1：拒绝 / 超时 / DELETE 时调用）
 *
 * erase `d{slot}` 并 commit，内存同步清零。槽位本来就没有 token 也算成功。
 */
esp_err_t device_auth_clear_device_token(int slot);

/* ------------------------------------------------------- M2b：屏幕显示接入码 */

/**
 * @brief 复制 admin token 明文（**仅供板子屏幕「设备接入码」显示**）
 *
 * 本函数是「token 永不回显」约定的唯一例外，调用方只允许是设置页 UI。
 * 严禁用于日志、HTTP 响应或任何对外通道；展示完调用方必须立即清零缓冲。
 *
 * @param out     输出缓冲，成功时写入 32 个十六进制字符 + '\0'
 * @param out_len 缓冲长度，必须 ≥ 33
 *
 * @return ESP_OK 成功；未配置或 NVS 未就绪返回 ESP_ERR_NOT_FOUND；
 *         参数非法返回 ESP_ERR_INVALID_ARG（此时 out 不做任何写入）
 */
esp_err_t device_auth_copy_admin_token(char *out, size_t out_len);

/**
 * @brief 复制 admin 接入码的 6 位数字 PIN（由 admin token 派生，仅供屏幕显示）
 *
 * @param out     输出缓冲，成功时写入 6 位数字 + '\0'
 * @param out_len 缓冲长度，必须 ≥ 7
 *
 * @return ESP_OK 成功；未配置/NVS 未就绪返回 ESP_ERR_NOT_FOUND；
 *         参数非法返回 ESP_ERR_INVALID_ARG
 */
esp_err_t device_auth_copy_admin_pin(char *out, size_t out_len);
