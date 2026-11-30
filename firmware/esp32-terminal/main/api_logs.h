/*
 * GET /api/v1/logs（批次 E）
 *
 * 在 ota_web 的 httpd 实例上注册一条只读日志接口，返回最近 N 条
 * ESP_LOG（admin token），并附带 SD 落盘统计。
 */

#pragma once

#include "esp_http_server.h"

/**
 * @brief 在已有 httpd 实例上注册 GET /api/v1/logs
 *
 * 注册失败只记 WARN，不影响已经注册成功的 /api/v1 接口。
 */
void api_logs_register(httpd_handle_t server);