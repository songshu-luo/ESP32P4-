/*
 * HTTP 数据接入（批次 B）
 *
 * 复用 http_server.c 里那一个 httpd 实例（D01），在它注册完页面与状态 URI 之后
 * 由 http_api_register() 再注册 5 条（M1 新增 POST /api/v1/devices 与
 * DELETE /api/v1/devices/{id}）。handler 都跑在 httpd 自己的任务里，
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

#include "freertos/FreeRTOS.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "cJSON.h"

#include "api_logs.h"
#include "device_auth.h"
#include "device_config.h"
#include "device_ingest.h"
#include "device_metrics.h"
#include "device_pending.h"
#include "device_registry.h"
#include "device_status.h"

static const char *TAG = "http_api";

/* 本批 /api/v1/ingest 的 body 上限（D02 / §3.1） */
#define INGEST_BODY_MAX         (8192)

/* M2c：云服务器由常驻 agent 代发，固定占用 cloud-main 槽位 */
#define CLOUD_DEVICE_ID         "cloud-main"

/* 单次 httpd_req_recv 的上限，以及整包读取的总超时 */
#define INGEST_CHUNK_MAX        (4096)
#define INGEST_RECV_TIMEOUT_US  (10LL * 1000000LL)

/* R1：全局限流 16 req/s；D11：单设备 2 req/s，1 秒滑动窗口 */
#define RATE_GLOBAL_PER_SEC     (16)
#define RATE_DEVICE_PER_SEC     (2)
#define RATE_WINDOW_US          (1000000LL)

#define DEVICES_PREFIX          "/api/v1/devices/"

/* POST /api/v1/devices 的 name 上限：与槽位表字段一致（23 字节 + NUL） */
#define DEVICE_NAME_MAX         (DEVICE_REGISTRY_NAME_LEN - 1)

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

static portMUX_TYPE s_stats_lock = portMUX_INITIALIZER_UNLOCKED;
static http_ingest_stats_t s_stats;
static int64_t s_stats_last_frame_us;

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

static void stats_note_result(const char *device_id, size_t bytes, int rc)
{
    taskENTER_CRITICAL(&s_stats_lock);
    s_stats.total++;
    if (rc == INGEST_RC_OK || rc == INGEST_RC_DEDUP) {
        s_stats.accepted++;
        if (rc == INGEST_RC_DEDUP) {
            s_stats.duplicates++;
        }
        snprintf(s_stats.last_device, sizeof(s_stats.last_device), "%s",
                 device_id != NULL ? device_id : "");
        s_stats.last_bytes = (uint32_t)bytes;
        s_stats_last_frame_us = esp_timer_get_time();
    } else {
        s_stats.rejected++;
    }
    taskEXIT_CRITICAL(&s_stats_lock);
}

void http_ingest_get_stats(http_ingest_stats_t *out)
{
    if (out == NULL) {
        return;
    }
    taskENTER_CRITICAL(&s_stats_lock);
    *out = s_stats;
    out->last_age_ms = (s_stats_last_frame_us > 0)
        ? (uint32_t)((esp_timer_get_time() - s_stats_last_frame_us) / 1000)
        : UINT32_MAX;
    taskEXIT_CRITICAL(&s_stats_lock);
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
    /* 例外：有 pending 在等屏确认时不能在这里 503——那台设备此时**本来**
     * 就还没有 token，直接 503 no_token 会让验收第 2 条拿不到 403 pending。
     * 放行只是继续往下走，pending 槽位仍会被下面的 D09 分支挡成 403，
     * 其它没有 token 的槽位照样 503，不存在 fail-open。 */
    if (!any_device_token && !device_pending_active()) {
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

    /* M1 D09：槽位命中但仍在等屏确认 → 403 pending。
     * 必须在 token 校验之前：pending 槽位还没有 token，先走 503 no_token
     * 会让设备端以为是配置问题，而不是「等人点允许」。 */
    device_registry_entry_t entry;
    device_registry_get(slot, &entry);
    if (entry.reg_state == DEVICE_REG_STATE_PENDING) {
        cJSON_Delete(root);
        return send_error(req, "403 Forbidden", "pending");
    }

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
    stats_note_result(device_id, (size_t)got, rc);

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
    case INGEST_RC_PENDING:
        cJSON_Delete(resp);
        return send_error(req, "403 Forbidden", "pending");
    case INGEST_RC_NOT_READY:
        cJSON_Delete(resp);
        return send_error(req, "503 Service Unavailable", "not_ready");
    case INGEST_RC_INTERNAL:
    default:
        cJSON_Delete(resp);
        return send_error(req, "500 Internal Server Error", "internal");
    }
}

/* ------------------------------------------------------------ M2c 云数据代发 */

/**
 * POST /api/v1/cloud/ingest
 *
 * 云服务器由 Windows 常驻 agent 每 5 秒拉取后转发。这里用 admin token 鉴权，
 * 只接受 device_id=cloud-main 的标准 metrics 帧；鉴权通过后复用现有 ingest 层，
 * 因此五态、限流、去重、快照逻辑与普通设备完全一致。
 */
static esp_err_t cloud_ingest_handler(httpd_req_t *req)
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

    if (req->content_len == 0) {
        return send_error(req, "400 Bad Request", "empty_body");
    }
    if (req->content_len > INGEST_BODY_MAX) {
        return send_error(req, "413 Content Too Large", "payload_too_large");
    }
    if (!rate_allow(&s_global_rate, RATE_GLOBAL_PER_SEC, esp_timer_get_time())) {
        return send_error(req, "429 Too Many Requests", "rate_limited");
    }

    const int got = recv_body(req, (char *)s_body, req->content_len);
    if (got < 0 || (size_t)got != req->content_len) {
        return send_error(req, "400 Bad Request", "body_incomplete");
    }

    cJSON *root = cJSON_ParseWithLength((const char *)s_body, (size_t)got);
    if (root == NULL) {
        return send_error(req, "400 Bad Request", "invalid_json");
    }
    const cJSON *id_item = cJSON_GetObjectItemCaseSensitive(root, "device_id");
    const bool id_ok = cJSON_IsString(id_item) && id_item->valuestring != NULL &&
                       strcmp(id_item->valuestring, CLOUD_DEVICE_ID) == 0;
    cJSON_Delete(root);
    if (!id_ok) {
        return send_error(req, "403 Forbidden", "unknown_device");
    }

    const int slot = device_registry_slot(CLOUD_DEVICE_ID,
                                          (int)strlen(CLOUD_DEVICE_ID));
    if (slot < 0) {
        return send_error(req, "403 Forbidden", "unknown_device");
    }

    const int rc = device_ingest_accept_http((const char *)s_body, (size_t)got);
    stats_note_result(CLOUD_DEVICE_ID, (size_t)got, rc);
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }

    switch (rc) {
    case INGEST_RC_OK:
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddBoolToObject(resp, "accepted", true);
        cJSON_AddStringToObject(resp, "device", CLOUD_DEVICE_ID);
        cJSON_AddBoolToObject(resp, "dedup", false);
        return send_json(req, "200 OK", resp);
    case INGEST_RC_DEDUP:
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddBoolToObject(resp, "accepted", false);
        cJSON_AddStringToObject(resp, "device", CLOUD_DEVICE_ID);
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
    case INGEST_RC_PENDING:
        cJSON_Delete(resp);
        return send_error(req, "403 Forbidden", "pending");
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

    const bool pending = (entry.reg_state == DEVICE_REG_STATE_PENDING);

    cJSON_AddStringToObject(dev, "id", entry.id);
    cJSON_AddStringToObject(dev, "name", entry.name);
    /* B4b：老记录没有 MAC 时给空串（不是 null），APP 侧判断简单 */
    cJSON_AddStringToObject(dev, "mac", entry.mac);
    cJSON_AddBoolToObject(dev, "enabled",
                          device_registry_is_enabled(slot));
    cJSON_AddStringToObject(dev, "source", source_name());

    /* D08：pending 设备还没有帧，state 直接给 pending；active 仍按五态输出，
     * 语义一个字节都不改。 */
    cJSON_AddStringToObject(dev, "state",
                            pending ? "pending" : link_state_name(st.link_state));
    cJSON_AddStringToObject(dev, "freshness", freshness_name(&st));

    /* D08 新增字段：类型 + 注册状态 */
    cJSON_AddStringToObject(dev, "type",
                            device_registry_type_name(entry.type));
    cJSON_AddStringToObject(dev, "reg_state",
                            pending ? "pending" : "active");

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

    /* 按槽位顺序输出；M1 的 DELETE 会在表中间留洞，空槽不输出。 */
    for (int slot = 0; slot < DEVICE_REGISTRY_MAX_DEVICES; slot++) {
        device_registry_entry_t entry;
        device_registry_get(slot, &entry);
        if (entry.id[0] == '\0') {
            continue;
        }
        add_device(devices, slot);
    }

    return send_json(req, "200 OK", root);
}

/* ------------------------------------------------------------ PATCH 启停 / 补 MAC */

/* parse_mac 定义在本文件后半段，这里先声明（B4b 起 PATCH 也要用它） */
static bool parse_mac(const char *text, uint8_t out[6]);

/** 6 字节 → 小写冒号分隔规范串（B4b-D01）；out 至少 18 字节 */
static void format_mac(const uint8_t in[6], char out[DEVICE_REGISTRY_MAC_LEN])
{
    snprintf(out, DEVICE_REGISTRY_MAC_LEN, "%02x:%02x:%02x:%02x:%02x:%02x",
             in[0], in[1], in[2], in[3], in[4], in[5]);
}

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
    /* 长度先卡死：device_registry_slot() 自己也会判，这里提前回 404，
     * 避免超长 id 传到下层白做一次查找。 */
    if (id_len <= 0 || id_len >= DEVICE_REGISTRY_ID_LEN) {
        return send_error(req, "404 Not Found", "unknown_device");
    }
    const int slot = device_registry_slot(id, id_len);
    if (slot < 0) {
        return send_error(req, "404 Not Found", "unknown_device");
    }

    /* M1：待确认的槽位不允许启停。它还没有 token，改 enabled 没有意义，
     * 也会让「60 s 超时作废」的语义变含糊。 */
    {
        device_registry_entry_t entry;
        device_registry_get(slot, &entry);
        if (entry.reg_state == DEVICE_REG_STATE_PENDING) {
            return send_error(req, "403 Forbidden", "pending");
        }
    }

    /* body 只认 enabled / mac；出现别的字段即 400 bad_body（沿用 M1 的严格语义）。
     * B4b-D12：**先解析+校验全部字段，全部通过后再改内存**。
     * 任一字段不合法就立刻返回，registry 一个字节都不动。 */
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

    bool has_enabled = false;
    bool enabled = false;
    bool has_mac = false;
    char mac_str[DEVICE_REGISTRY_MAC_LEN];
    mac_str[0] = '\0';

    bool bad_body = !cJSON_IsObject(root);
    bool bad_mac = false;
    if (!bad_body) {
        for (const cJSON *item = root->child; item != NULL; item = item->next) {
            if (item->string == NULL) {
                bad_body = true;
                break;
            }
            if (strcmp(item->string, "enabled") == 0) {
                if (!cJSON_IsBool(item)) {
                    bad_body = true;
                    break;
                }
                enabled = cJSON_IsTrue(item);
                has_enabled = true;
            } else if (strcmp(item->string, "mac") == 0) {
                uint8_t bytes[6];
                if (!cJSON_IsString(item) || item->valuestring == NULL) {
                    bad_mac = true;
                    break;
                }
                /* 空串 = 主动清掉已录的 MAC（录错了能改回来） */
                if (item->valuestring[0] == '\0') {
                    mac_str[0] = '\0';
                    has_mac = true;
                    continue;
                }
                if (!parse_mac(item->valuestring, bytes)) {
                    bad_mac = true;
                    break;
                }
                format_mac(bytes, mac_str);
                has_mac = true;
            } else {
                bad_body = true;
                break;
            }
        }
    }
    cJSON_Delete(root);

    if (bad_mac) {
        return send_error(req, "400 Bad Request", "bad_mac");
    }
    if (bad_body || (!has_enabled && !has_mac)) {
        return send_error(req, "400 Bad Request", "bad_body");
    }

    /* mac 查重：已被**别的**槽位占用就 409，此时内存仍然没动（D12）。
     * 空串是「清除」，不参与查重。 */
    if (has_mac && mac_str[0] != '\0') {
        const int owner = device_registry_slot_by_mac(mac_str);
        if (owner >= 0 && owner != slot) {
            return send_error(req, "409 Conflict", "mac_in_use");
        }
    }

    /* ---- 校验全部通过，开始写入 ---- */
    device_registry_entry_t before;
    device_registry_get(slot, &before);

    if (has_mac) {
        if (device_registry_set_mac(slot, mac_str) != ESP_OK) {
            return send_error(req, "500 Internal Server Error", "internal");
        }
    }
    if (has_enabled) {
        if (device_registry_set_enabled(slot, enabled) != ESP_OK) {
            /* 回滚刚写的 mac，别留半套 */
            if (has_mac) {
                (void)device_registry_set_mac(slot, before.mac);
            }
            return send_error(req, "404 Not Found", "unknown_device");
        }
        device_status_on_disable(slot, !enabled);
    }

    /* mac 要落 NVS（enabled 不落，D13）。落盘失败回滚内存并 500，
     * 避免「界面显示已补录、重启就没了」。 */
    if (has_mac) {
        const esp_err_t err = device_pending_persist_active_table();
        if (err != ESP_OK) {
            (void)device_registry_set_mac(slot, before.mac);
            ESP_LOGW(TAG, "PATCH mac persist failed: %s", esp_err_to_name(err));
            return send_error(req, "500 Internal Server Error", "persist_failed");
        }
    }

    device_registry_entry_t entry;
    device_registry_get(slot, &entry);

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "id", entry.id);
    if (has_enabled) {
        cJSON_AddBoolToObject(resp, "enabled", enabled);
    }
    if (has_mac) {
        cJSON_AddStringToObject(resp, "mac", entry.mac);
    }
    return send_json(req, "200 OK", resp);
}

/* ------------------------------------------------------------ 新增设备（M1） */

/**
 * 管理员鉴权：与 devices_handler / PATCH 完全一致的两步。
 *
 * @return ESP_OK 通过；否则已经写好回包，handler 直接 return 它的返回值
 */
static esp_err_t require_admin(httpd_req_t *req)
{
    if (!device_auth_admin_ready()) {
        (void)send_error(req, "503 Service Unavailable", "no_token");
        return ESP_ERR_INVALID_STATE;
    }
    char auth_buf[80];
    char *token = NULL;
    if (!get_bearer_token(req, auth_buf, sizeof(auth_buf), &token) ||
        !device_auth_check_admin(token)) {
        (void)send_error(req, "401 Unauthorized", "invalid_token");
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

/**
 * 解析 MAC：6 段、':' 或 '-' 分隔、大小写不敏感。
 *
 * @param out  成功时写入 6 字节
 * @return 格式非法返回 false
 *
 * 只接受两种固定写法（"aa:bb:cc:dd:ee:ff" / "aa-bb-..."），不做单段简写：
 * APP 侧格式是确定的，放宽只会让「看起来合法但取不到后 3 字节」的输入溜进来。
 */
static bool parse_mac(const char *text, uint8_t out[6])
{
    if (text == NULL) {
        return false;
    }
    const size_t len = strlen(text);
    if (len != 17) {
        return false;
    }
    const char sep = text[2];
    if (sep != ':' && sep != '-') {
        return false;
    }

    for (int i = 0; i < 6; i++) {
        const char hi = text[i * 3];
        const char lo = text[i * 3 + 1];
        if (i < 5 && text[i * 3 + 2] != sep) {
            return false;
        }
        uint8_t v = 0;
        for (int k = 0; k < 2; k++) {
            const char c = (k == 0) ? hi : lo;
            uint8_t nibble;
            if (c >= '0' && c <= '9') {
                nibble = (uint8_t)(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                nibble = (uint8_t)(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                nibble = (uint8_t)(c - 'A' + 10);
            } else {
                return false;
            }
            v = (uint8_t)((v << 4) | nibble);
        }
        out[i] = v;
    }
    return true;
}

/** 类型字符串 → 编码与 id 前缀；只收 windows / linux（D06 锁定） */
static bool parse_type(const char *text, uint8_t *type, const char **prefix)
{
    if (text == NULL) {
        return false;
    }
    if (strcmp(text, "windows") == 0) {
        *type = DEVICE_REG_TYPE_WIN;
        *prefix = "win";
        return true;
    }
    if (strcmp(text, "linux") == 0) {
        *type = DEVICE_REG_TYPE_LINUX;
        *prefix = "linux";
        return true;
    }
    return false;
}

/**
 * POST /api/v1/devices
 *
 * body：{"mac":"aa:bb:cc:dd:ee:ff","name":"工位机-1","type":"windows"}
 *
 * 分支见 M1 D06：
 *   - id 存在且 active  → 200，不回 token
 *   - id 存在且 pending → 续期，回原 token
 *   - id 不存在且有槽   → 占槽 + pending；关闭屏确认时直接落盘
 *   - 无空槽            → 409 slots_full
 */
static esp_err_t devices_create_handler(httpd_req_t *req)
{
    if (require_admin(req) != ESP_OK) {
        return ESP_OK;   /* require_admin 已经发过错误回包，这里只回报「已处理」 */
    }

    if (req->content_len == 0 || req->content_len > INGEST_BODY_MAX) {
        return send_error(req, "400 Bad Request", "bad_body");
    }
    const int got = recv_body(req, (char *)s_body, req->content_len);
    if (got < 0 || (size_t)got != req->content_len) {
        return send_error(req, "400 Bad Request", "bad_body");
    }

    cJSON *root = cJSON_ParseWithLength((const char *)s_body, (size_t)got);
    if (root == NULL) {
        return send_error(req, "400 Bad Request", "bad_body");
    }

    /* mac：必填、6 段 */
    const cJSON *mac_item = cJSON_GetObjectItemCaseSensitive(root, "mac");
    uint8_t mac[6];
    if (!cJSON_IsString(mac_item) || !parse_mac(mac_item->valuestring, mac)) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "bad_mac");
    }
    /* B4b：顺手留一份规范串，登记时一起存进 registry / NVS */
    char mac_str[DEVICE_REGISTRY_MAC_LEN];
    format_mac(mac, mac_str);

    /* type：必填、只收 windows / linux */
    const cJSON *type_item = cJSON_GetObjectItemCaseSensitive(root, "type");
    uint8_t type = DEVICE_REG_TYPE_UNKNOWN;
    const char *prefix = NULL;
    if (!cJSON_IsString(type_item) ||
        !parse_type(type_item->valuestring, &type, &prefix)) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "bad_type");
    }

    /* name：选填，≤23 字节；超长直接 400，不静默截断（截断会变成两台同名设备） */
    const cJSON *name_item = cJSON_GetObjectItemCaseSensitive(root, "name");
    char name[DEVICE_REGISTRY_NAME_LEN];
    name[0] = '\0';
    if (name_item != NULL) {
        if (!cJSON_IsString(name_item) || name_item->valuestring == NULL) {
            cJSON_Delete(root);
            return send_error(req, "400 Bad Request", "bad_body");
        }
        if (strlen(name_item->valuestring) > DEVICE_NAME_MAX) {
            cJSON_Delete(root);
            return send_error(req, "400 Bad Request", "bad_body");
        }
        snprintf(name, sizeof(name), "%s", name_item->valuestring);
    }

    /* device_id：前缀 + "-" + MAC **后 3 字节**（锁定；前 3 字节是厂商 OUI） */
    char device_id[DEVICE_REGISTRY_ID_LEN];
    snprintf(device_id, sizeof(device_id), "%s-%02x%02x%02x",
             prefix, mac[3], mac[4], mac[5]);

    /* name 为空时用派生 id 当显示名，APP 列表里不至于是一片空白。
     * 派生 id 最长 11 字节（"windows-xxxxxx"），但仍显式截到 23 字节：
     * 以后改前缀长度为更长的类型时不会在这里溢出。 */
    if (name[0] == '\0') {
        snprintf(name, sizeof(name), "%.*s", DEVICE_NAME_MAX, device_id);
    }

    cJSON_Delete(root);

    /* ---- 分支 1/2：id 已在表里 ---- */
    const int existing = device_registry_slot(device_id, (int)strlen(device_id));
    if (existing >= 0) {
        device_registry_entry_t e;
        device_registry_get(existing, &e);

        /* 已确认设备：绝不回 token（D06） */
        if (e.reg_state == DEVICE_REG_STATE_ACTIVE) {
            cJSON *resp = cJSON_CreateObject();
            if (resp == NULL) {
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                           "no memory");
            }
            cJSON_AddBoolToObject(resp, "ok", true);
            cJSON_AddStringToObject(resp, "id", e.id);
            cJSON_AddNumberToObject(resp, "slot", existing);
            cJSON_AddStringToObject(resp, "state", "active");
            return send_json(req, "200 OK", resp);
        }

        /* 已在等确认：续期并回原 token（APP 重试必须拿到同一凭据） */
        if (e.reg_state == DEVICE_REG_STATE_PENDING) {
            const esp_err_t begin_err =
                device_pending_begin(existing, e.id, name, type);
            if (begin_err != ESP_OK) {
                /* 另一个槽位已经有 pending：一次只允许一台（D04）。
                 * 这里不能用 slots_full——APP 会误判成「槽位已满」。 */
                return send_error(req, "409 Conflict", "pending_busy");
            }
            /* 重试可能带了新名字 / 新类型：同步回槽位，确认后 GET 才是最新的 */
            (void)device_registry_add(existing, e.id, name, mac_str, type,
                                      DEVICE_REG_STATE_PENDING);

            char token[33];
            device_pending_token(token);

            cJSON *resp = cJSON_CreateObject();
            if (resp == NULL) {
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                           "no memory");
            }
            cJSON_AddBoolToObject(resp, "ok", true);
            cJSON_AddStringToObject(resp, "id", e.id);
            cJSON_AddNumberToObject(resp, "slot", existing);
            cJSON_AddStringToObject(resp, "token", token);
            cJSON_AddStringToObject(resp, "state", "pending");
            cJSON_AddNumberToObject(resp, "ttl_s",
                                    DEVICE_PENDING_TTL_MS / 1000);
            return send_json(req, "200 OK", resp);
        }
    }

    /* ---- 分支 3：新设备，找空槽 ---- */
    const int slot = device_registry_slot_free();
    if (slot < 0) {
        return send_error(req, "409 Conflict", "slots_full");
    }

    /* 设置页关掉了「需屏确认」：仍然走同一套 pending 生成 + 确认落盘，
     * 只是不弹窗、立即确认。复用一套代码是为了 token / NVS / 回滚语义一致。 */
    const bool need_confirm = device_pending_require_confirm();

    esp_err_t err = device_registry_add(slot, device_id, name, mac_str, type,
                                        DEVICE_REG_STATE_PENDING);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "add '%s' to slot %d failed: %s", device_id, slot,
                 esp_err_to_name(err));
        return send_error(req, "500 Internal Server Error", "internal");
    }

    /* 已有别的 pending：一次只允许一台（D04）。先 begin，失败再撤槽，
     * 避免先查后用的竞态把屏幕上的 pending 覆盖掉。 */
    err = device_pending_begin(slot, device_id, name, type);
    if (err != ESP_OK) {
        (void)device_registry_remove(slot);
        return send_error(req, "409 Conflict", "pending_busy");
    }

    char token[33];
    device_pending_token(token);

    if (!need_confirm) {
        /* 自动接入：直接确认落盘（整表 NVS 也在这里写）。
         * confirm 失败内部已回滚成 reject（槽位/ token 都不留）。 */
        err = device_pending_confirm();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "auto-confirm '%s' failed: %s", device_id,
                     esp_err_to_name(err));
            return send_error(req, "500 Internal Server Error", "internal");
        }
        ESP_LOGI(TAG, "device '%s' auto-confirmed in slot %d", device_id, slot);
    }

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "id", device_id);
    cJSON_AddNumberToObject(resp, "slot", slot);
    /* 锁定：自动接入也回 token，便于排障 */
    cJSON_AddStringToObject(resp, "token", token);
    cJSON_AddStringToObject(resp, "state", need_confirm ? "pending" : "active");
    if (need_confirm) {
        cJSON_AddNumberToObject(resp, "ttl_s", DEVICE_PENDING_TTL_MS / 1000);
    }
    return send_json(req, "200 OK", resp);
}

/**
 * DELETE /api/v1/devices/{id}
 *
 * 顺序：清 pending（如果删的正是屏上这台）→ 清槽位 → 清 token →
 * 清 metrics/status/ingest 快照（R4 槽位复用）→ 整表落 NVS。
 */
static esp_err_t devices_delete_handler(httpd_req_t *req)
{
    if (require_admin(req) != ESP_OK) {
        return ESP_OK;
    }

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

    device_registry_entry_t entry;
    device_registry_get(slot, &entry);

    /* 删的正是屏上待确认的那台：pending 必须先取消，否则它会继续弹窗/超时
     * 再去 remove 一个已经换主的槽位。reject() 内部已经 remove + 清 token，
     * 这里不能再删第二次（第二次会因槽位已空而失败）。 */
    bool slot_removed = false;
    if (device_pending_active() && device_pending_slot() == slot) {
        device_pending_reject();
        slot_removed = true;
    }

    if (!slot_removed) {
        const esp_err_t err = device_registry_remove(slot);
        if (err != ESP_OK) {
            return send_error(req, "500 Internal Server Error", "internal");
        }
    }
    (void)device_auth_clear_device_token(slot);
    device_metrics_clear(slot);
    device_status_clear(slot);
    device_ingest_clear_meta(slot);

    /* 整表落盘：删完默认设备后重启不能复活（D07 / R1） */
    esp_err_t err = device_pending_persist_active_table();
    if (err != ESP_OK) {
        /* 内存态已删；NVS 没写成功只告警——重启会复活，但当前这次删除
         * 对设备端仍然生效（旧 token 已清）。 */
        ESP_LOGW(TAG, "delete '%s': persist failed: %s", entry.id,
                 esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "device '%s' deleted from slot %d", entry.id, slot);

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "id", entry.id);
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
    const httpd_uri_t cloud_ingest_uri = {
        .uri = "/api/v1/cloud/ingest",
        .method = HTTP_POST,
        .handler = cloud_ingest_handler,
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
    /* M1 D13：新增设备 / 删除设备。两条都靠 uri_match_fn 通配匹配。 */
    const httpd_uri_t devices_create_uri = {
        .uri = "/api/v1/devices",
        .method = HTTP_POST,
        .handler = devices_create_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t devices_delete_uri = {
        .uri = "/api/v1/devices/*",
        .method = HTTP_DELETE,
        .handler = devices_delete_handler,
        .user_ctx = NULL,
    };

    if (httpd_register_uri_handler(server, &ingest_uri) != ESP_OK ||
        httpd_register_uri_handler(server, &cloud_ingest_uri) != ESP_OK ||
        httpd_register_uri_handler(server, &devices_uri) != ESP_OK ||
        httpd_register_uri_handler(server, &devices_patch_uri) != ESP_OK ||
        httpd_register_uri_handler(server, &devices_create_uri) != ESP_OK ||
        httpd_register_uri_handler(server, &devices_delete_uri) != ESP_OK) {
        ESP_LOGE(TAG, "register /api/v1/{id} failed");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "registered /api/v1/ingest, /api/v1/cloud/ingest, "
                  "/api/v1/devices (GET/POST), "
                  "/api/v1/devices/* (PATCH/DELETE)");

    /* 批次 E：日志接口由独立模块注册，失败只记 WARN（上面 3 条已经注册好了，
     * 不为一条诊断接口把整个 httpd 停掉）。 */
    api_logs_register(server);
    return ESP_OK;
}
