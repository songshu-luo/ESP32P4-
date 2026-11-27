/*
 * 探测结果汇入接口（预留空桩）
 *
 * 本期不做任何事：不解析、不写快照、不注册调用者，只为后续接入
 * 主动探测 / 跨网 Relay 留出稳定的函数签名。
 */

#include "device_ingest.h"

esp_err_t ingest_from_probe(const char *device_id, const probe_result_t *r)
{
    (void)device_id;
    (void)r;
    return ESP_ERR_NOT_SUPPORTED;
}