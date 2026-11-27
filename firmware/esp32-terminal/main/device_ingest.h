/*
 * 探测结果汇入接口（预留空桩）
 *
 * 为「主动探测 / 跨网 Relay」预留的统一入口：探测层拿到结果后从这里
 * 交给数据层，避免探测代码直接改设备快照。
 *
 * 本期只声明、不实现功能：ingest_from_probe() 固定返回
 * ESP_ERR_NOT_SUPPORTED，且不注册任何调用者，现有行为完全不变。
 */

#pragma once

#include "esp_err.h"

#include "device_metrics.h"

/**
 * @brief 汇入一次主动探测结果（本期空桩）
 *
 * @param device_id 目标设备 ID，不能为 NULL
 * @param r         探测结果，不能为 NULL
 *
 * @return 本期恒为 ESP_ERR_NOT_SUPPORTED
 */
esp_err_t ingest_from_probe(const char *device_id, const probe_result_t *r);