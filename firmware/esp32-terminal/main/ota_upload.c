/*
 * Admin-protected local OTA upload.
 *
 * The app image is streamed directly into the inactive OTA slot.  A slot is
 * made bootable only after the complete byte count and SHA256 match the values
 * supplied by Esp32Studio.  Boot verification and rollback remain owned by
 * ota_runtime.c.
 */

#include "ota_upload.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "mbedtls/sha256.h"

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "app_settings.h"
#include "device_auth.h"
#include "ota_runtime.h"

static const char *TAG = "ota_upload";

#define OTA_UPLOAD_CHUNK_BYTES       (4096)
#define OTA_UPLOAD_RECV_TIMEOUT_US   (180LL * 1000000LL)
#define OTA_UPLOAD_REBOOT_DELAY_MS   (1500)
#define OTA_UPLOAD_VERSION_MAX       (32)

typedef enum {
    OTA_UPLOAD_IDLE = 0,
    OTA_UPLOAD_WRITING,
    OTA_UPLOAD_READY,
    OTA_UPLOAD_APPLYING,
    OTA_UPLOAD_CANCELLED,
    OTA_UPLOAD_FAILED,
} ota_upload_state_t;

typedef struct {
    ota_upload_state_t state;
    char version[OTA_UPLOAD_VERSION_MAX];
    char expected_sha256[65];
    char actual_sha256[65];
    char target_slot[24];
    char error[128];
    uint32_t size;
    uint32_t received;
    uint8_t percent;
} ota_upload_status_t;

static SemaphoreHandle_t s_lock;
static ota_upload_status_t s_status;

static const char *state_name(ota_upload_state_t state)
{
    switch (state) {
    case OTA_UPLOAD_IDLE:      return "idle";
    case OTA_UPLOAD_WRITING:   return "writing";
    case OTA_UPLOAD_READY:     return "ready";
    case OTA_UPLOAD_APPLYING:  return "applying";
    case OTA_UPLOAD_CANCELLED: return "cancelled";
    case OTA_UPLOAD_FAILED:    return "failed";
    default:                   return "unknown";
    }
}

static void set_status(ota_upload_state_t state, const char *error)
{
    if (s_lock == NULL || xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    s_status.state = state;
    if (error != NULL) {
        snprintf(s_status.error, sizeof(s_status.error), "%s", error);
    } else if (state != OTA_UPLOAD_FAILED) {
        s_status.error[0] = '\0';
    }
    xSemaphoreGive(s_lock);
}

static void update_progress(uint32_t received)
{
    if (s_lock == NULL || xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    s_status.received = received;
    s_status.percent = s_status.size == 0
        ? 0
        : (uint8_t)(((uint64_t)received * 100u) / s_status.size);
    if (s_status.percent > 100) {
        s_status.percent = 100;
    }
    xSemaphoreGive(s_lock);
}

static esp_err_t send_json(httpd_req_t *req, const char *status, cJSON *root)
{
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "json failed");
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_send(req, json, strlen(json));
    cJSON_free(json);
    return err;
}

static esp_err_t send_error(httpd_req_t *req, const char *status,
                            const char *error)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "no memory");
    }
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", error);
    return send_json(req, status, root);
}

static bool get_bearer_token(httpd_req_t *req, char *buf, size_t buf_len,
                             char **out)
{
    static const char prefix[] = "Bearer ";
    const size_t prefix_len = sizeof(prefix) - 1;
    const size_t len = httpd_req_get_hdr_value_len(req, "Authorization");
    if (len <= prefix_len || len > buf_len - 1 ||
        httpd_req_get_hdr_value_str(req, "Authorization", buf, buf_len) != ESP_OK ||
        strncmp(buf, prefix, prefix_len) != 0) {
        return false;
    }
    *out = buf + prefix_len;
    return (*out)[0] != '\0';
}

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

static bool valid_version(const char *value)
{
    if (value == NULL) {
        return false;
    }
    const size_t len = strlen(value);
    if (len == 0 || len >= OTA_UPLOAD_VERSION_MAX) {
        return false;
    }
    int dots = 0;
    int digits = 0;
    for (size_t i = 0; i < len; i++) {
        if (value[i] == '.') {
            if (digits == 0) {
                return false;
            }
            dots++;
            digits = 0;
        } else if (isdigit((unsigned char)value[i])) {
            digits++;
        } else {
            return false;
        }
    }
    return dots == 2 && digits > 0;
}

static bool valid_sha256(const char *value)
{
    if (value == NULL || strlen(value) != 64) {
        return false;
    }
    for (size_t i = 0; i < 64; i++) {
        if (!isxdigit((unsigned char)value[i])) {
            return false;
        }
    }
    return true;
}

static void normalize_sha256(const char *source, char out[65])
{
    for (size_t i = 0; i < 64; i++) {
        out[i] = (char)tolower((unsigned char)source[i]);
    }
    out[64] = '\0';
}

static void digest_to_hex(const unsigned char digest[32], char out[65])
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out[64] = '\0';
}

static bool header_string(httpd_req_t *req, const char *name, char *out,
                          size_t out_len)
{
    const size_t len = httpd_req_get_hdr_value_len(req, name);
    if (len == 0 || len >= out_len) {
        return false;
    }
    return httpd_req_get_hdr_value_str(req, name, out, out_len) == ESP_OK;
}

static void reboot_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(OTA_UPLOAD_REBOOT_DELAY_MS));
    esp_restart();
}

static void reset_upload(const char *version, const char *sha256,
                         uint32_t size, const char *target_slot)
{
    if (s_lock == NULL || xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    memset(&s_status, 0, sizeof(s_status));
    s_status.state = OTA_UPLOAD_WRITING;
    s_status.size = size;
    snprintf(s_status.version, sizeof(s_status.version), "%s", version);
    snprintf(s_status.expected_sha256, sizeof(s_status.expected_sha256),
             "%s", sha256);
    snprintf(s_status.target_slot, sizeof(s_status.target_slot), "%s",
             target_slot);
    xSemaphoreGive(s_lock);
}

static esp_err_t upload_handler(httpd_req_t *req)
{
    if (require_admin(req) != ESP_OK) {
        return ESP_OK;
    }

    ota_runtime_status_t runtime;
    ota_runtime_get_status(&runtime);
    if (runtime.pending_verify) {
        return send_error(req, "409 Conflict", "pending_verify");
    }

    char version[OTA_UPLOAD_VERSION_MAX];
    char expected_sha[65];
    if (!header_string(req, "X-Firmware-Version", version, sizeof(version)) ||
        !valid_version(version) ||
        !header_string(req, "X-Firmware-SHA256", expected_sha,
                       sizeof(expected_sha)) ||
        !valid_sha256(expected_sha)) {
        return send_error(req, "400 Bad Request", "bad_firmware_headers");
    }
    normalize_sha256(expected_sha, expected_sha);

    if (req->content_len == 0) {
        return send_error(req, "400 Bad Request", "empty_body");
    }

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (target == NULL) {
        return send_error(req, "503 Service Unavailable", "no_update_slot");
    }
    if (req->content_len > target->size) {
        return send_error(req, "413 Content Too Large", "image_too_large");
    }

    if (s_lock == NULL || xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return send_error(req, "503 Service Unavailable", "busy");
    }
    const ota_upload_state_t current = s_status.state;
    xSemaphoreGive(s_lock);
    if (current == OTA_UPLOAD_WRITING || current == OTA_UPLOAD_APPLYING) {
        return send_error(req, "409 Conflict", "upload_busy");
    }
    if (current == OTA_UPLOAD_READY) {
        return send_error(req, "409 Conflict", "upload_ready");
    }

    reset_upload(version, expected_sha, req->content_len, target->label);

    /* 从第一笔 flash 写入前就关掉背光，并一直保持到重启。用户保存的
     * 亮度不会被修改，失败/取消时再恢复。 */
    app_settings_set_ota_dim(true);

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(target, req->content_len, &handle);
    if (err != ESP_OK) {
        app_settings_set_ota_dim(false);
        set_status(OTA_UPLOAD_FAILED, esp_err_to_name(err));
        return send_error(req, "500 Internal Server Error", "ota_begin_failed");
    }

    uint8_t *chunk = (uint8_t *)malloc(OTA_UPLOAD_CHUNK_BYTES);
    if (chunk == NULL) {
        (void)esp_ota_abort(handle);
        app_settings_set_ota_dim(false);
        set_status(OTA_UPLOAD_FAILED, "no memory");
        return send_error(req, "500 Internal Server Error", "no_memory");
    }

    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    if (mbedtls_sha256_starts(&sha, 0) != 0) {
        free(chunk);
        (void)esp_ota_abort(handle);
        app_settings_set_ota_dim(false);
        set_status(OTA_UPLOAD_FAILED, "sha256 init failed");
        return send_error(req, "500 Internal Server Error", "hash_failed");
    }

    uint32_t received = 0;
    const int64_t deadline = esp_timer_get_time() + OTA_UPLOAD_RECV_TIMEOUT_US;
    esp_err_t failure = ESP_OK;
    const char *failure_code = NULL;

    while (received < req->content_len) {
        const size_t remaining = req->content_len - received;
        const size_t request = remaining > OTA_UPLOAD_CHUNK_BYTES
            ? OTA_UPLOAD_CHUNK_BYTES
            : remaining;
        const int got = httpd_req_recv(req, (char *)chunk, request);
        if (got == HTTPD_SOCK_ERR_TIMEOUT && esp_timer_get_time() < deadline) {
            continue;
        }
        if (got <= 0) {
            failure = ESP_ERR_TIMEOUT;
            failure_code = "body_incomplete";
            break;
        }

        if (mbedtls_sha256_update(&sha, chunk, (size_t)got) != 0) {
            failure = ESP_FAIL;
            failure_code = "hash_failed";
            break;
        }
        err = esp_ota_write(handle, chunk, (size_t)got);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            failure = err;
            failure_code = "write_failed";
            break;
        }
        received += (uint32_t)got;
        update_progress(received);
    }

    free(chunk);
    if (failure != ESP_OK || received != req->content_len) {
        mbedtls_sha256_free(&sha);
        (void)esp_ota_abort(handle);
        app_settings_set_ota_dim(false);
        set_status(OTA_UPLOAD_FAILED, failure_code != NULL
            ? failure_code
            : "body_incomplete");
        return send_error(req, "400 Bad Request",
                          failure_code != NULL ? failure_code : "body_incomplete");
    }

    unsigned char digest[32];
    char actual_sha[65];
    if (mbedtls_sha256_finish(&sha, digest) != 0) {
        mbedtls_sha256_free(&sha);
        (void)esp_ota_abort(handle);
        app_settings_set_ota_dim(false);
        set_status(OTA_UPLOAD_FAILED, "hash_failed");
        return send_error(req, "500 Internal Server Error", "hash_failed");
    }
    mbedtls_sha256_free(&sha);
    digest_to_hex(digest, actual_sha);
    if (memcmp(actual_sha, expected_sha, 64) != 0) {
        (void)esp_ota_abort(handle);
        app_settings_set_ota_dim(false);
        set_status(OTA_UPLOAD_FAILED, "sha256_mismatch");
        return send_error(req, "422 Unprocessable Entity", "sha256_mismatch");
    }

    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        app_settings_set_ota_dim(false);
        set_status(OTA_UPLOAD_FAILED, "image_verify_failed");
        return send_error(req, "422 Unprocessable Entity",
                          "image_verify_failed");
    }

    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_status.received = received;
        s_status.percent = 100;
        s_status.state = OTA_UPLOAD_READY;
        snprintf(s_status.actual_sha256, sizeof(s_status.actual_sha256),
                 "%s", actual_sha);
        s_status.error[0] = '\0';
        xSemaphoreGive(s_lock);
    }

    ESP_LOGI(TAG, "upload ready: version=%s slot=%s size=%u",
             version, target->label, (unsigned)received);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "no memory");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "state", "ready");
    cJSON_AddStringToObject(root, "version", version);
    cJSON_AddStringToObject(root, "sha256", actual_sha);
    cJSON_AddNumberToObject(root, "size", received);
    cJSON_AddStringToObject(root, "target_slot", target->label);
    return send_json(req, "200 OK", root);
}

static esp_err_t status_handler(httpd_req_t *req)
{
    if (require_admin(req) != ESP_OK) {
        return ESP_OK;
    }

    ota_upload_status_t status;
    memset(&status, 0, sizeof(status));
    if (s_lock == NULL ||
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return send_error(req, "503 Service Unavailable", "busy");
    }
    status = s_status;
    xSemaphoreGive(s_lock);

    ota_runtime_status_t runtime;
    ota_runtime_get_status(&runtime);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "no memory");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "state", state_name(status.state));
    cJSON_AddStringToObject(root, "version", status.version);
    cJSON_AddStringToObject(root, "sha256", status.actual_sha256);
    cJSON_AddNumberToObject(root, "size", status.size);
    cJSON_AddNumberToObject(root, "received", status.received);
    cJSON_AddNumberToObject(root, "percent", status.percent);
    cJSON_AddStringToObject(root, "target_slot", status.target_slot);
    cJSON_AddStringToObject(root, "error", status.error);
    cJSON_AddStringToObject(root, "current_version",
                            runtime.current_version);
    cJSON_AddStringToObject(root, "running_slot", runtime.running_slot);
    return send_json(req, "200 OK", root);
}

static esp_err_t apply_handler(httpd_req_t *req)
{
    if (require_admin(req) != ESP_OK) {
        return ESP_OK;
    }

    ota_upload_status_t status;
    memset(&status, 0, sizeof(status));
    if (s_lock == NULL ||
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return send_error(req, "503 Service Unavailable", "busy");
    }
    status = s_status;
    if (status.state != OTA_UPLOAD_READY) {
        xSemaphoreGive(s_lock);
        return send_error(req, "409 Conflict", "no_ready_upload");
    }
    s_status.state = OTA_UPLOAD_APPLYING;
    s_status.error[0] = '\0';
    xSemaphoreGive(s_lock);

    /* 上传已完整校验，保持暗屏等待 apply；apply/cancel 或任何失败路径
     * 都会解除临时暗屏。 */
    app_settings_set_ota_dim(true);

    const esp_partition_t *target = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY,
        status.target_slot);
    if (target == NULL) {
        app_settings_set_ota_dim(false);
        set_status(OTA_UPLOAD_FAILED, "target_partition_missing");
        return send_error(req, "500 Internal Server Error",
                          "target_partition_missing");
    }
    const esp_err_t err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set boot partition failed: %s", esp_err_to_name(err));
        app_settings_set_ota_dim(false);
        set_status(OTA_UPLOAD_FAILED, esp_err_to_name(err));
        return send_error(req, "500 Internal Server Error",
                          "set_boot_partition_failed");
    }

    if (xTaskCreate(reboot_task, "ota_reboot", 2048, NULL, 5, NULL) != pdPASS) {
        app_settings_set_ota_dim(false);
        set_status(OTA_UPLOAD_FAILED, "reboot_task_failed");
        return send_error(req, "500 Internal Server Error",
                          "reboot_task_failed");
    }

    ESP_LOGI(TAG, "boot partition set to %s; rebooting in %d ms",
             target->label, OTA_UPLOAD_REBOOT_DELAY_MS);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "no memory");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "state", "applying");
    cJSON_AddStringToObject(root, "version", status.version);
    cJSON_AddStringToObject(root, "target_slot", status.target_slot);
    cJSON_AddNumberToObject(root, "reboot_in_ms",
                            OTA_UPLOAD_REBOOT_DELAY_MS);
    return send_json(req, "200 OK", root);
}

static esp_err_t cancel_handler(httpd_req_t *req)
{
    if (require_admin(req) != ESP_OK) {
        return ESP_OK;
    }

    if (s_lock == NULL ||
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return send_error(req, "503 Service Unavailable", "busy");
    }
    if (s_status.state != OTA_UPLOAD_READY) {
        xSemaphoreGive(s_lock);
        return send_error(req, "409 Conflict", "no_ready_upload");
    }
    s_status.state = OTA_UPLOAD_CANCELLED;
    s_status.error[0] = '\0';
    xSemaphoreGive(s_lock);

    app_settings_set_ota_dim(false);
    ESP_LOGI(TAG, "upload cancelled");
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "no memory");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "state", "cancelled");
    return send_json(req, "200 OK", root);
}

esp_err_t ota_upload_register(httpd_handle_t server)
{
    if (server == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
        memset(&s_status, 0, sizeof(s_status));
    }

    const httpd_uri_t upload_uri = {
        .uri = "/api/v1/ota/upload",
        .method = HTTP_POST,
        .handler = upload_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t status_uri = {
        .uri = "/api/v1/ota/status",
        .method = HTTP_GET,
        .handler = status_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t apply_uri = {
        .uri = "/api/v1/ota/apply",
        .method = HTTP_POST,
        .handler = apply_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t cancel_uri = {
        .uri = "/api/v1/ota/cancel",
        .method = HTTP_POST,
        .handler = cancel_handler,
        .user_ctx = NULL,
    };

    if (httpd_register_uri_handler(server, &upload_uri) != ESP_OK ||
        httpd_register_uri_handler(server, &status_uri) != ESP_OK ||
        httpd_register_uri_handler(server, &apply_uri) != ESP_OK ||
        httpd_register_uri_handler(server, &cancel_uri) != ESP_OK) {
        ESP_LOGE(TAG, "register OTA upload API failed");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "registered /api/v1/ota/{upload,status,apply,cancel}");
    return ESP_OK;
}
