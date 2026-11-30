/*
 * GET /api/v1/logs（批次 E）
 *
 * 远程取回最近 N 条 ESP_LOG。鉴权与 http_ingest.c 完全同款：
 *   1. admin token 未配置 → 503 no_token；
 *   2. Authorization 缺失 / 非 "Bearer " → 401（不计失败次数）；
 *   3. token 内容错 → 401（device_auth_check_admin 内部计次）。
 *
 * 查询参数 n 默认 50，范围 1..64；非数字回默认值，越界收敛到边界，
 * 不返回 400（联调时少一次来回）。
 *
 * 回包用 cJSON 生成，lines 的转义（引号、反斜杠、换行、制表符、\r 以及
 * 其它 <0x20 的控制字符）由 cJSON 负责，不手拼字符串。
 */

#include "api_logs.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_log.h"

#include "cJSON.h"

#include "device_auth.h"
#include "log_file.h"
#include "log_ring.h"

static const char *TAG = "api_logs";

#define LOGS_DEFAULT_N      (50)
#define LOGS_MIN_N          (1)
#define LOGS_MAX_N          (LOG_RING_LINES)

/* snapshot 输出缓冲：64 行 × 200 字节 + 行间 '\n' + 结尾 NUL。
 * 只在 httpd 任务里使用（httpd 是单任务），不需要额外加锁。 */
static char s_snapshot[LOG_RING_LINES * (LOG_RING_LINE_LEN + 1)];

/* ------------------------------------------------------------ 小工具 */

/** 取 Authorization 头里的 token（与 http_ingest.c 同款，只判格式） */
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

/**
 * 解析 ?n=，缺省 / 非数字回默认值，越界收敛到 [1, 64]。
 *
 * 直接在 req->uri 上找 "n="，不经过 httpd_query_key_value()：
 * 那个接口在值超长时只给截断结果，看不出后面是否还有非数字字符。
 * URI 最长 512 字节且以 '\0' 结尾，逐段扫描不需要额外拷贝。
 */
static int parse_n(httpd_req_t *req)
{
    const char *query = strchr(req->uri, '?');
    if (query == NULL) {
        return LOGS_DEFAULT_N;
    }
    query++;

    while (*query != '\0') {
        const char *amp = strchr(query, '&');
        const size_t seg_len = (amp != NULL) ? (size_t)(amp - query) : strlen(query);

        if (seg_len > 2 && query[0] == 'n' && query[1] == '=') {
            const char *value = query + 2;
            const size_t value_len = seg_len - 2;

            /* 只接受纯十进制数字；"?n=abc" / "?n=" / "?n=1x" 都按默认值 */
            bool digits = (value_len > 0);
            for (size_t i = 0; i < value_len && digits; i++) {
                if (value[i] < '0' || value[i] > '9') {
                    digits = false;
                }
            }
            if (!digits) {
                return LOGS_DEFAULT_N;
            }

            /* 超过 6 位必然 > 64，直接夹到上限，避免溢出 */
            if (value_len > 6) {
                return LOGS_MAX_N;
            }
            long parsed = 0;
            for (size_t i = 0; i < value_len; i++) {
                parsed = parsed * 10 + (value[i] - '0');
            }
            if (parsed < LOGS_MIN_N) {
                return LOGS_MIN_N;
            }
            if (parsed > LOGS_MAX_N) {
                return LOGS_MAX_N;
            }
            return (int)parsed;
        }

        if (amp == NULL) {
            break;
        }
        query = amp + 1;
    }
    return LOGS_DEFAULT_N;
}

/**
 * 把 snapshot 的 '\n' 分隔文本拆成 JSON 数组。
 *
 * 直接在 s_snapshot 上把 '\n' 改成 '\0'，再用 cJSON_CreateStringReference
 * 引用各行：既保证转义交给 cJSON，又不用为每行单独 malloc（缓冲活到
 * httpd_resp_send 之后才被下一次请求覆盖）。
 */
static bool add_lines_array(cJSON *root, char *text)
{
    cJSON *lines = cJSON_AddArrayToObject(root, "lines");
    if (lines == NULL) {
        return false;
    }

    char *p = text;
    while (*p != '\0') {
        char *end = strchr(p, '\n');
        if (end != NULL) {
            *end = '\0';
        }

        cJSON *item = cJSON_CreateStringReference(p);
        if (item == NULL) {
            return false;
        }
        cJSON_AddItemToArray(lines, item);

        if (end == NULL) {
            break;
        }
        p = end + 1;
    }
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

/* ------------------------------------------------------------ handler */

static esp_err_t logs_handler(httpd_req_t *req)
{
    /* D13：未配置 admin token 时一律 503，不允许 fail-open（与 devices 一致） */
    if (!device_auth_admin_ready()) {
        return send_error(req, "503 Service Unavailable", "no_token");
    }

    char auth_buf[80];
    char *token = NULL;
    if (!get_bearer_token(req, auth_buf, sizeof(auth_buf), &token) ||
        !device_auth_check_admin(token)) {
        return send_error(req, "401 Unauthorized", "invalid_token");
    }

    const int n = parse_n(req);
    const size_t lines = log_ring_snapshot(s_snapshot, sizeof(s_snapshot), n);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    cJSON_AddNumberToObject(root, "count", (double)lines);
    if (!add_lines_array(root, s_snapshot)) {
        cJSON_Delete(root);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }

    bool mounted = false;
    uint64_t bytes = 0;
    uint32_t lines_written = 0;
    uint32_t dropped = 0;
    (void)log_file_get_stats(&mounted, &bytes, &lines_written, &dropped);

    cJSON *sd = cJSON_AddObjectToObject(root, "sd");
    if (sd == NULL) {
        cJSON_Delete(root);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    cJSON_AddBoolToObject(sd, "mounted", mounted);
    cJSON_AddNumberToObject(sd, "bytes", (double)bytes);
    cJSON_AddNumberToObject(sd, "lines_written", (double)lines_written);
    cJSON_AddNumberToObject(sd, "dropped", (double)dropped);

    return send_json(req, "200 OK", root);
}

/* ------------------------------------------------------------ 注册 */

void api_logs_register(httpd_handle_t server)
{
    if (server == NULL) {
        return;
    }

    const httpd_uri_t logs_uri = {
        .uri = "/api/v1/logs",
        .method = HTTP_GET,
        .handler = logs_handler,
        .user_ctx = NULL,
    };

    const esp_err_t err = httpd_register_uri_handler(server, &logs_uri);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "register /api/v1/logs failed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "registered /api/v1/logs");
}