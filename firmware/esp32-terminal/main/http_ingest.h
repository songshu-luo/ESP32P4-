/*
 * HTTP 数据接入（批次 B）
 *
 * 复用 ota_web.c 里那一个 httpd 实例（D01），由 ota_web_task 在注册完
 * 自带 4 条 URI 之后调用 http_api_register(s_server)，本模块再注册 3 条：
 *
 *   POST   /api/v1/ingest        设备上报（device token）
 *   GET    /api/v1/devices       设备清单（admin token）
 *   PATCH  /api/v1/devices/{id}  运行时启停（admin token）
 *
 * 接收缓冲 8 KiB 在 init 阶段一次性分配（PSRAM 优先），热路径不 malloc（D20）。
 * 限流都是本文件内的 static 状态，不进任何头文件（R1）。
 */

#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

/**
 * @brief 预分配 8 KiB 接收缓冲（PSRAM 优先，失败回落内部 RAM）
 *
 * 必须在 httpd 起来之前调用；失败时 /api/v1/ingest 返回 503 not_ready。
 */
esp_err_t http_ingest_init(void);

/**
 * @brief 在已有 httpd 实例上注册 3 条 URI
 *
 * 任一注册失败都返回错误，由 ota_web_task 停掉 httpd（D01 的行为约定）。
 */
esp_err_t http_api_register(httpd_handle_t server);