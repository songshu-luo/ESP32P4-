/*
 * HTTP 数据接入（批次 B）
 *
 * 复用 ota_web.c 里那一个 httpd 实例（D01），在它注册完自带 4 条 URI 之后
 * 由 http_api_register() 再注册 3 条。三个 handler 都跑在 httpd 自己的任务里，
 * 所以本文件里的限流计数用普通 static 即可（不加锁）。
 *
 * POST /api/v1/ingest 的执行顺序（R1，不可交换）：
 *   1. 全局限流（16 req/s）→ 429，不读 body、不校验 token、不计失败次数；
 *   2. Authorization 头格式（必须 "Bearer " 前缀）→ 401，不计失败次数；
 *   3. content_len：0 → 400 empty_body；> 8192 → 413 payload_too_large（在读之前判）；
 *   4. 读满 body → 取 device_id → registry：-1 → 403 unknown_device（不计失败次数）；
 *   5. device_auth_check_device(slot, token) → 401（这一步才计失败次数）；
 *   6. 设备级限流（2 req/s）→ 429（已鉴权，不计失败次数）；
 *   7. device_ingest_accept_http()。
 *
 * 读取缓冲 8 KiB 在 http_ingest_init() 一次性分配（PSRAM 优先），
 * handler 热路径上没有 malloc（D20）。
 */

#include "http_ingest.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "cJSON.h"

#include "api_logs.h"
#include "device_auth.h"
#include "device_config.h"
#include "device_ingest.h"
#include "device_metrics.h"
#include "device_registry.h"
#include "device_status.h"

static const char *TAG = "http_api";

/* 本批 /api/v1/ingest 的 body 上限（D02 / §3.1） */
#define INGEST_BODY_MAX         (8192)

/* 单次 httpd_req_recv 的上限，以及整包读取的总超时 */
#define INGEST_CHUNK_MAX        (4096)
#define INGEST_RECV_TIMEOUT_US  (10LL * 1000000LL)

/* R1：全局限流 16 req/s；D11：单设备 2 req/s，1 秒滑动窗口 */
#define RATE_GLOBAL_PER_SEC     (16)
#define RATE_DEVICE_PER_SEC     (2)
#define RATE_WINDOW_US          (1000000LL)

#define DEVICES_PREFIX          "/api/v1/devices/"

/* 数据源：本期恒 AGENT（RELAY 也按 agent 输出），DIRECT 输出 direct。
 * 允许编译期覆盖，但默认值即本期行为。 */
#ifndef DEVICE_SOURCE_CONFIG
#define DEVICE_SOURCE_CONFIG    DEVICE_SOURCE_AGENT
#endif

typedef struct {
    uint16_t counter;
    int64_t  window_start_us;
} rate_slot_t;

static uint8_t  *s_body;                 /* 8 KiB 接收缓冲（PSRAM 优先） */
static bool      s_ready;                /* 缓冲 + 队列都就绪 */

/* 全局限流（R1：static，不进头文件） */
static rate_slot_t s_global_rate;

/* 设备级限流（D11） */
static rate_slot_t s_device_rate[DEVICE_REGISTRY_MAX_DEVICES];

/* ------------------------------------------------------------ 小工具 */

/** 1 秒滑动窗口计数：返回 true 表示允许，并把计数 +1 */
static bool rate_allow(rate_slot_t *slot, uint16_t limit, int64_t now_us)
{
    if (slot->window_start_us == 0 ||
        now_us - slot->window_start_us >= RATE_WINDOW_US) {
        slot->window_start_us = now_us;
        slot->counter = 0;
    }
    if (slot->counter >= limit) {
        return false;
    }
    slot->counter++;
    return true;
}

/** 统一 JSON 回包：application/json + Cache-Control: no-store */
static esp_err_t send_json(httpd_req_t *req, const char *status, cJSON *root)
{
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json failed");
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_send(req, json, strlen(json));
    cJSON_free(json);
    return err;
}

/** 固定字符串错误回包：{"ok":false,"error":"..."} */
static esp_err_t send_error(httpd_req_t *req, const char *status, const char *error)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", error);
    return send_json(req, status, root);
}

/**
 * 取 Authorization 头里的 token。
 *
 * 只做格式判断（"Bearer " 前缀 + 非空），不校验内容：内容校验要等
 * device_id 解析出槽位之后才做（R1 第 5 步）。
 *
 * @return 成功时把 token 指针写进 out（指向 header 缓冲内部，无需释放）
 */
static bool get_bearer_token(httpd_req_t *req, char *buf, size_t buf_len, char **out)
{
    static const char PREFIX[] = "Bearer ";
    const size_t prefix_len = sizeof(PREFIX) - 1;

    const size_t len = httpd_req_get_hdr_value_len(req, "Authorization");
    if (len == 0 || len > buf_len - 1) {
        return false;
    }
    if (httpd_req_get_hdr_value_str(req, "Authorization", buf, buf_len) != ESP_OK) {
        return false;
    }
    if (strncmp(buf, PREFIX, prefix_len) != 0) {
        return false;
    }
    char *token = buf + prefix_len;
    if (*token == '\0') {
        return false;
    }
    *out = token;
    return true;
}

/** 读满 content_len；返回实际读到的字节数（< 0 表示 httpd 错误） */
static int recv_body(httpd_req_t *req, char *buf, size_t content_len)
{
    size_t received = 0;
    const int64_t deadline = esp_timer_get_time() + INGEST_RECV_TIMEOUT_US;

    while (received < content_len) {
        const size_t remain = content_len - received;
        const size_t chunk = remain > INGEST_CHUNK_MAX ? INGEST_CHUNK_MAX : remain;
        const int n = httpd_req_recv(req, buf + received, chunk);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (esp_timer_get_time() >= deadline) {
                ESP_LOGW(TAG, "body recv timeout after %u/%u bytes",
                         (unsigned)received, (unsigned)content_len);
                return -1;
            }
            continue;   /* 还有时间就继续等 */
        }
        if (n <= 0) {
            return -1;
        }
        received += (size_t)n;
        if (esp_timer_get_time() >= deadline) {
            break;
        }
    }
    return (int)received;
}

/** 五态 → /api/v1/devices 的 state 字符串 */
static const char *link_state_name(device_link_state_t s)
{
    switch (s) {
    case DEV_LINK_ONLINE:   return "online";
    case DEV_LINK_STALE:    return "stale";
    case DEV_LINK_OFFLINE:  return "offline";
    case DEV_LINK_DISABLED: return "disabled";
    case DEV_LINK_UNKNOWN:
    default:                return "unknown";
    }
}

/** 健康度 → freshness 字符串；DISABLED 归 disabled */
static const char *freshness_name(const device_status_t *st)
{
    if (st->link_state == DEV_LINK_DISABLED) {
        return "disabled";
    }
    switch (st->health.fresh) {
    case FRESH_OK:    return "ok";
    case FRESH_STALE: return "stale";
    case FRESH_LOST:  return "lost";
    case FRESH_UNKNOWN:
    default:          return "unknown";
    }
}

static const char *channel_name(ingest_channel_t ch)
{
    switch (ch) {
    case INGEST_CHANNEL_HTTP: return "http";
    case INGEST_CHANNEL_MQTT: return "mqtt";
    case INGEST_CHANNEL_NONE:
    default:                  return "none";
    }
}

/** device_config.h 的枚举 → 输出字符串（RELAY 与 AGENT 同为 agent） */
static const char *source_name(void)
{
    return (DEVICE_SOURCE_CONFIG == DEVICE_SOURCE_DIRECT) ? "direct" : "agent";
}

/* ------------------------------------------------------------ ingest */

static esp_err_t ingest_handler(httpd_req_t *req)
{
    /* 1. 全局限流：最先执行，超限不读 body、不校验 token、不计失败次数 */
    if (!rate_allow(&s_global_rate, RATE_GLOBAL_PER_SEC, esp_timer_get_time())) {
        ESP_LOGW(TAG, "global rate limited");
        return send_error(req, "429 Too Many Requests", "rate_limited");
    }

    if (!s_ready) {
        return send_error(req, "503 Service Unavailable", "not_ready");
    }

    /* D13：一个 device token 都没配置时 /api/v1 下所有接口一律 503，不允许 fail-open。
     * 具体槽位的 token 是否存在要等 device_id 解析出来才能判断。 */
    bool any_device_token = false;
    for (int i = 0; i < DEVICE_REGISTRY_MAX_DEVICES; i++) {
        if (device_auth_device_ready(i)) {
            any_device_token = true;
            break;
        }
    }
    if (!any_device_token) {
        return send_error(req, "503 Service Unavailable", "no_token");
    }

    /* 2. Authorization 头格式：缺失 / 非 Bearer / 空 token → 401（只判格式，不计次） */
    char auth_buf[80];
    char *token = NULL;
    if (!get_bearer_token(req, auth_buf, sizeof(auth_buf), &token)) {
        return send_error(req, "401 Unauthorized", "invalid_token");
    }

    /* 3. content_len 检查必须在 httpd_req_recv 之前 */
    if (req->content_len == 0) {
        return send_error(req, "400 Bad Request", "empty_body");
    }
    if (req->content_len > INGEST_BODY_MAX) {
        ESP_LOGW(TAG, "content_len %u > %d, rejected before recv",
                 (unsigned)req->content_len, INGEST_BODY_MAX);
        return send_error(req, "413 Content Too Large", "payload_too_large");
    }

    /* 4. 读满 body，再取 device_id 查白名单 */
    const int got = recv_body(req, (char *)s_body, req->content_len);
    if (got < 0 || (size_t)got != req->content_len) {
        return send_error(req, "400 Bad Request", "body_incomplete");
    }

    cJSON *root = cJSON_ParseWithLength((const char *)s_body, (size_t)got);
    if (root == NULL) {
        return send_error(req, "400 Bad Request", "invalid_json");
    }

    const cJSON *id_item = cJSON_GetObjectItemCaseSensitive(root, "device_id");
    if (!cJSON_IsString(id_item) || id_item->valuestring == NULL) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "missing_device_id");
    }
    const int id_len = (int)strlen(id_item->valuestring);
    const int slot = device_registry_slot(id_item->valuestring, id_len);
    if (slot < 0) {
        cJSON_Delete(root);
        /* 白名单外：不消耗 device token 的失败计数（R1 第 4 步） */
        return send_error(req, "403 Forbidden", "unknown_device");
    }
    /* cJSON_Delete(root) 之后 id_item 就失效了：回包要用的 device_id 必须先拷出来。
     * 31 字节上限 + NUL，正好放栈上。 */
    char device_id[DEVICE_REGISTRY_ID_LEN];
    snprintf(device_id, sizeof(device_id), "%s", id_item->valuestring);

    /* 5. 设备 token 校验（这一步才计失败次数） */
    if (!device_auth_device_ready(slot)) {
        cJSON_Delete(root);
        return send_error(req, "503 Service Unavailable", "no_token");
    }
    if (!device_auth_check_device(slot, token)) {
        cJSON_Delete(root);
        return send_error(req, "401 Unauthorized", "invalid_token");
    }

    /* 6. 设备级限流：已鉴权，超限不消耗失败计数 */
    if (!rate_allow(&s_device_rate[slot], RATE_DEVICE_PER_SEC, esp_timer_get_time())) {
        ESP_LOGW(TAG, "device %d rate limited", slot);
        cJSON_Delete(root);
        return send_error(req, "429 Too Many Requests", "rate_limited");
    }

    /* 7. 交给数据层。accept_http 会重新解析；这里再传一次原始 body，
     *    避免把 cJSON 树跨模块暴露。 */
    cJSON_Delete(root);
    const int rc = device_ingest_accept_http((const char *)s_body, (size_t)got);

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }

    switch (rc) {
    case INGEST_RC_OK:
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddBoolToObject(resp, "accepted", true);
        cJSON_AddStringToObject(resp, "device", device_id);
        cJSON_AddBoolToObject(resp, "dedup", false);
        return send_json(req, "200 OK", resp);

    case INGEST_RC_DEDUP:
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddBoolToObject(resp, "accepted", false);
        cJSON_AddStringToObject(resp, "device", device_id);
        cJSON_AddBoolToObject(resp, "dedup", true);
        return send_json(req, "200 OK", resp);

    case INGEST_RC_MISSING_DEVICE:
        cJSON_Delete(resp);
        return send_error(req, "400 Bad Request", "missing_device_id");
    case INGEST_RC_MISSING_BOOT:
        cJSON_Delete(resp);
        return send_error(req, "400 Bad Request", "missing_boot_id");
    case INGEST_RC_MISSING_SEQ:
        cJSON_Delete(resp);
        return send_error(req, "400 Bad Request", "missing_seq");
    case INGEST_RC_INVALID_JSON:
        cJSON_Delete(resp);
        return send_error(req, "400 Bad Request", "invalid_json");
    case INGEST_RC_BAD_METRICS:
        cJSON_Delete(resp);
        return send_error(req, "400 Bad Request", "bad_metrics");
    case INGEST_RC_BAD_STATUS:
        cJSON_Delete(resp);
        return send_error(req, "400 Bad Request", "bad_status");
    case INGEST_RC_UNKNOWN_DEVICE:
        cJSON_Delete(resp);
        return send_error(req, "403 Forbidden", "unknown_device");
    case INGEST_RC_DISABLED:
        cJSON_Delete(resp);
        return send_error(req, "403 Forbidden", "disabled");
    case INGEST_RC_NOT_READY:
        cJSON_Delete(resp);
        return send_error(req, "503 Service Unavailable", "not_ready");
    case INGEST_RC_INTERNAL:
    default:
        cJSON_Delete(resp);
        return send_error(req, "500 Internal Server Error", "internal");
    }
}

/* ------------------------------------------------------------ devices 列表 */

/** 按槽位顺序输出一台设备（顺序稳定，§3.2 要求） */
static void add_device(cJSON *devices, int slot)
{
    device_registry_entry_t entry;
    device_registry_get(slot, &entry);

    device_metrics_t m;
    device_metrics_get(slot, &m);

    device_status_t st;
    device_status_get(slot, &st);

    ingest_meta_t meta;
    device_ingest_get_meta(slot, &meta);

    cJSON *dev = cJSON_CreateObject();
    if (dev == NULL) {
        return;
    }

    cJSON_AddStringToObject(dev, "id", entry.id);
    cJSON_AddStringToObject(dev, "name", entry.name);
    cJSON_AddBoolToObject(dev, "enabled",
                          device_registry_is_enabled(slot));
    cJSON_AddStringToObject(dev, "source", source_name());
    cJSON_AddStringToObject(dev, "state", link_state_name(st.link_state));
    cJSON_AddStringToObject(dev, "freshness", freshness_name(&st));

    /* 未收到帧时 age 给 32 位有符号上限（不用 4294967295） */
    const int age_ms = st.ever_received ? (int)st.age_ms : 2147483647;
    cJSON_AddNumberToObject(dev, "age_ms", age_ms);

    cJSON_AddBoolToObject(dev, "valid", m.valid);
    cJSON_AddNumberToObject(dev, "frame_count", (double)m.frame_count);
    cJSON_AddStringToObject(dev, "boot_id", meta.boot_id);
    cJSON_AddNumberToObject(dev, "seq", (double)meta.seq);
    cJSON_AddBoolToObject(dev, "source_reset", meta.source_reset);
    cJSON_AddNumberToObject(dev, "dropped_duplicates", (double)meta.dropped_duplicates);
    cJSON_AddStringToObject(dev, "last_channel", channel_name(meta.last_channel));
    cJSON_AddItemToObject(dev, "probe", cJSON_CreateNull());

    cJSON_AddItemToArray(devices, dev);
}

static esp_err_t devices_handler(httpd_req_t *req)
{
    /* D13：NVS 未初始化 / 未配置 admin token 时一律 503，不允许 fail-open */
    if (!device_auth_admin_ready()) {
        return send_error(req, "503 Service Unavailable", "no_token");
    }

    char auth_buf[80];
    char *token = NULL;
    if (!get_bearer_token(req, auth_buf, sizeof(auth_buf), &token) ||
        !device_auth_check_admin(token)) {
        return send_error(req, "401 Unauthorized", "invalid_token");
    }

    /* cJSON 树 + 打印缓冲都在这里分配（handler 需要输出整份列表，
     * 大小随设备数增长，无法像 ingest 缓冲那样在 init 固定下来）。 */
    cJSON *root = cJSON_CreateObject();
    cJSON *devices = cJSON_CreateArray();
    if (root == NULL || devices == NULL) {
        cJSON_Delete(root);
        cJSON_Delete(devices);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    cJSON_AddNumberToObject(root, "schema_version", 1);
    cJSON_AddNumberToObject(root, "http_port", 80);
    cJSON_AddItemToObject(root, "devices", devices);

    const int count = device_registry_count();
    for (int slot = 0; slot < count && slot < DEVICE_REGISTRY_MAX_DEVICES; slot++) {
        add_device(devices, slot);
    }

    return send_json(req, "200 OK", root);
}

/* ------------------------------------------------------------ PATCH 启停 */

static esp_err_t devices_patch_handler(httpd_req_t *req)
{
    if (!device_auth_admin_ready()) {
        return send_error(req, "503 Service Unavailable", "no_token");
    }

    char auth_buf[80];
    char *token = NULL;
    if (!get_bearer_token(req, auth_buf, sizeof(auth_buf), &token) ||
        !device_auth_check_admin(token)) {
        return send_error(req, "401 Unauthorized", "invalid_token");
    }

    /* 从 req->uri 手工截 "/api/v1/devices/" 之后的部分（不用 query 解析） */
    static const char PREFIX[] = DEVICES_PREFIX;
    const size_t prefix_len = sizeof(PREFIX) - 1;
    const size_t uri_len = strlen(req->uri);
    if (uri_len <= prefix_len || strncmp(req->uri, PREFIX, prefix_len) != 0) {
        return send_error(req, "404 Not Found", "unknown_device");
    }
    const char *id = req->uri + prefix_len;
    const int id_len = (int)(uri_len - prefix_len);
    const int slot = device_registry_slot(id, id_len);
    if (slot < 0) {
        return send_error(req, "404 Not Found", "unknown_device");
    }

    /* body 只认 {"enabled": true|false}，其余字段出现即 400 bad_body */
    if (req->content_len == 0 || req->content_len > INGEST_BODY_MAX) {
        return send_error(req, "400 Bad Request", "bad_body");
    }
    const int got = recv_body(req, (char *)s_body, req->content_len);
    if (got < 0 || (size_t)got != req->content_len) {
        return send_error(req, "400 Bad Request", "body_incomplete");
    }

    cJSON *root = cJSON_ParseWithLength((const char *)s_body, (size_t)got);
    if (root == NULL) {
        return send_error(req, "400 Bad Request", "bad_body");
    }

    bool enabled = false;
    bool ok = false;
    const int n = cJSON_GetArraySize(root);
    if (cJSON_IsObject(root) && n == 1) {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "enabled");
        if (cJSON_IsBool(item)) {
            enabled = cJSON_IsTrue(item);
            ok = true;
        }
    }
    cJSON_Delete(root);

    if (!ok) {
        return send_error(req, "400 Bad Request", "bad_body");
    }

    /* 只改内存，绝不写 NVS（D17） */
    if (device_registry_set_enabled(slot, enabled) != ESP_OK) {
        return send_error(req, "404 Not Found", "unknown_device");
    }
    device_status_on_disable(slot, !enabled);

    device_registry_entry_t entry;
    device_registry_get(slot, &entry);

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "id", entry.id);
    cJSON_AddBoolToObject(resp, "enabled", enabled);
    return send_json(req, "200 OK", resp);
}

/* ------------------------------------------------------------ 注册 */

esp_err_t http_ingest_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    /* 8 KiB 接收缓冲：PSRAM 优先，失败回落内部 RAM（D10 同策略） */
    s_body = (uint8_t *)heap_caps_malloc(INGEST_BODY_MAX,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_body == NULL) {
        ESP_LOGW(TAG, "rx buffer alloc in PSRAM failed, falling back to internal RAM");
        s_body = (uint8_t *)heap_caps_malloc(INGEST_BODY_MAX,
                                             MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (s_body == NULL) {
        ESP_LOGE(TAG, "rx buffer alloc failed (%d bytes)", INGEST_BODY_MAX);
        return ESP_ERR_NO_MEM;
    }

    memset(&s_global_rate, 0, sizeof(s_global_rate));
    memset(s_device_rate, 0, sizeof(s_device_rate));
    s_ready = true;
    ESP_LOGI(TAG, "http api ready: rx buffer %d B", INGEST_BODY_MAX);
    return ESP_OK;
}

esp_err_t http_api_register(httpd_handle_t server)
{
    if (server == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ready) {
        /* 缓冲按需在注册时一次性分配（仍在 httpd 开始接请求之前），
         * 这样 main.c 不必多一处初始化调用。 */
        const esp_err_t init_err = http_ingest_init();
        if (init_err != ESP_OK) {
            ESP_LOGE(TAG, "http_ingest_init failed: %s", esp_err_to_name(init_err));
            return init_err;
        }
    }

    const httpd_uri_t ingest_uri = {
        .uri = "/api/v1/ingest",
        .method = HTTP_POST,
        .handler = ingest_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t devices_uri = {
        .uri = "/api/v1/devices",
        .method = HTTP_GET,
        .handler = devices_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t devices_patch_uri = {
        .uri = "/api/v1/devices/*",
        .method = HTTP_PATCH,
        .handler = devices_patch_handler,
        .user_ctx = NULL,
    };

    if (httpd_register_uri_handler(server, &ingest_uri) != ESP_OK ||
        httpd_register_uri_handler(server, &devices_uri) != ESP_OK ||
        httpd_register_uri_handler(server, &devices_patch_uri) != ESP_OK) {
        ESP_LOGE(TAG, "register /api/v1/{id} failed");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "registered /api/v1/ingest, /api/v1/devices, /api/v1/devices/*");

    /* 批次 E：日志接口由独立模块注册，失败只记 WARN（上面 3 条已经注册好了，
     * 不为一条诊断接口把整个 httpd 停掉）。 */
    api_logs_register(server);
    return ESP_OK;
}