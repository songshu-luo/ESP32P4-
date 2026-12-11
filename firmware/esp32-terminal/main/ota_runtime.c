/*
 * OTA runtime for the HTTP-only M3A baseline.
 *
 * A new image starts in PENDING_VERIFY. Four local checks must pass within
 * 120 seconds: settings snapshot, UI frame progress, Ethernet netif presence,
 * and the local HTTP server listening. Otherwise the previous slot is restored.
 */

#include "ota_runtime.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "app_settings.h"
#include "app_ui.h"
#include "http_server.h"

#ifndef TERMINAL_BASE_VERSION
#define TERMINAL_BASE_VERSION "0.0.0"
#endif

#ifndef TERMINAL_FULL_VERSION
#define TERMINAL_FULL_VERSION TERMINAL_BASE_VERSION
#endif

static const char *TAG = "ota_runtime";

#define OTA_ROLLBACK_TIMEOUT_US      (120000000LL)
#define OTA_SELFCHECK_PERIOD_MS      (2000)
#define OTA_SELFCHECK_MIN_SAMPLES    (2)
#define OTA_SELFCHECK_TASK_STACK     (4096)
#define OTA_SELFCHECK_TASK_PRIO      (5)

#define OTA_CFG_BRIGHTNESS_MIN       (0)
#define OTA_CFG_BRIGHTNESS_MAX       (255)
#define OTA_CFG_DIM_TIMEOUT_MAX_MS   (86400000u)

static SemaphoreHandle_t s_lock;
static ota_runtime_status_t s_status;
static bool s_initialized;
static bool s_pending_verify;
static bool s_config_sane;
static esp_timer_handle_t s_rollback_timer;

static void copy_string(char *dst, size_t cap, const char *src)
{
    if (dst != NULL && cap > 0) {
        snprintf(dst, cap, "%s", src != NULL ? src : "");
    }
}

static void status_update(ota_runtime_state_t state, const char *message,
                          const char *error)
{
    if (s_lock == NULL ||
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    s_status.state = state;
    copy_string(s_status.message, sizeof(s_status.message), message);
    if (error != NULL) {
        copy_string(s_status.last_error, sizeof(s_status.last_error), error);
    }
    xSemaphoreGive(s_lock);
}

const char *ota_runtime_state_name(ota_runtime_state_t state)
{
    switch (state) {
    case OTA_RUNTIME_IDLE:           return "idle";
    case OTA_RUNTIME_PENDING_VERIFY: return "pending_verify";
    case OTA_RUNTIME_VERIFIED:       return "verified";
    case OTA_RUNTIME_FAILED:         return "failed";
    default:                         return "unknown";
    }
}

void ota_runtime_get_status(ota_runtime_status_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (s_lock == NULL ||
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    *out = s_status;
    xSemaphoreGive(s_lock);
}

static bool settings_snapshot_is_sane(void)
{
    const int brightness = app_settings_get_brightness();
    const uint32_t dim_ms = app_settings_get_dim_timeout();

    if (brightness < OTA_CFG_BRIGHTNESS_MIN ||
        brightness > OTA_CFG_BRIGHTNESS_MAX) {
        ESP_LOGW(TAG, "selfcheck: brightness %d outside %d..%d",
                 brightness, OTA_CFG_BRIGHTNESS_MIN, OTA_CFG_BRIGHTNESS_MAX);
        return false;
    }
    if (dim_ms > OTA_CFG_DIM_TIMEOUT_MAX_MS) {
        ESP_LOGW(TAG, "selfcheck: dim timeout %u ms exceeds 24 h",
                 (unsigned)dim_ms);
        return false;
    }
    return true;
}

static bool netif_created(void)
{
    return esp_netif_get_handle_from_ifkey("ETH_DEF") != NULL;
}

static bool selfcheck_all_pass(bool config_ok, int samples,
                               uint32_t first_frames, uint32_t last_frames)
{
    const uint32_t delta = last_frames - first_frames;
    const bool frames_ok =
        (samples >= OTA_SELFCHECK_MIN_SAMPLES) && (delta != 0);
    const bool netif_ok = netif_created();
    const bool httpd_ok = http_server_ready();

    if (!config_ok || !frames_ok || !netif_ok || !httpd_ok) {
        ESP_LOGI(TAG,
                 "selfcheck pending: config=%d frame_growth=%d "
                 "(samples=%d delta=%u) netif=%d httpd=%d",
                 config_ok, frames_ok, samples, (unsigned)delta,
                 netif_ok, httpd_ok);
        return false;
    }
    return true;
}

static bool confirm_valid_if_pending(void)
{
    if (s_lock == NULL ||
        xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        return false;
    }
    if (!s_pending_verify) {
        xSemaphoreGive(s_lock);
        return false;
    }

    const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        /* Keep rollback protection armed until otadata is actually valid. */
        s_pending_verify = false;
        s_status.pending_verify = false;
        if (s_rollback_timer != NULL) {
            esp_timer_stop(s_rollback_timer);
        }
    }
    xSemaphoreGive(s_lock);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "selfcheck passed; image marked valid");
        status_update(OTA_RUNTIME_VERIFIED, "firmware verified", NULL);
        return true;
    }

    ESP_LOGE(TAG, "mark app valid failed: %s", esp_err_to_name(err));
    status_update(OTA_RUNTIME_FAILED, "firmware verification failed",
                  esp_err_to_name(err));
    const esp_err_t rollback_err =
        esp_ota_mark_app_invalid_rollback_and_reboot();
    ESP_LOGE(TAG, "rollback failed: %s", esp_err_to_name(rollback_err));
    esp_restart();
    return false;
}

static void selfcheck_task(void *arg)
{
    (void)arg;

    uint32_t first_frames = app_ui_frame_count();
    uint32_t last_frames = first_frames;
    int samples = 1;
    const int64_t deadline_us = esp_timer_get_time() + OTA_ROLLBACK_TIMEOUT_US;

    while (esp_timer_get_time() < deadline_us) {
        vTaskDelay(pdMS_TO_TICKS(OTA_SELFCHECK_PERIOD_MS));
        last_frames = app_ui_frame_count();
        samples++;

        if (selfcheck_all_pass(s_config_sane, samples, first_frames,
                               last_frames)) {
            (void)confirm_valid_if_pending();
            vTaskDelete(NULL);
            return;
        }
    }

    ESP_LOGW(TAG, "120 s selfcheck window elapsed; rollback timer decides");
    vTaskDelete(NULL);
}

static void rollback_timer_cb(void *arg)
{
    (void)arg;
    bool pending = false;

    if (s_lock != NULL &&
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        pending = s_pending_verify;
        if (pending) {
            s_pending_verify = false;
        }
        xSemaphoreGive(s_lock);
    }
    if (!pending) {
        return;
    }

    ESP_LOGE(TAG, "selfcheck did not pass in 120 s; rolling back");
    const esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();
    ESP_LOGE(TAG, "rollback failed: %s", esp_err_to_name(err));
    esp_restart();
}

esp_err_t ota_runtime_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    memset(&s_status, 0, sizeof(s_status));
    copy_string(s_status.base_version, sizeof(s_status.base_version),
                TERMINAL_BASE_VERSION);
    copy_string(s_status.current_version, sizeof(s_status.current_version),
                TERMINAL_FULL_VERSION);

    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    copy_string(s_status.running_slot, sizeof(s_status.running_slot),
                running != NULL ? running->label : "unknown");
    copy_string(s_status.next_update_slot, sizeof(s_status.next_update_slot),
                next != NULL ? next->label : "none");

    s_config_sane = settings_snapshot_is_sane();
    if (!s_config_sane) {
        ESP_LOGW(TAG, "settings snapshot is not healthy");
    }

    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
    if (running != NULL &&
        esp_ota_get_state_partition(running, &ota_state) == ESP_OK &&
        ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
        s_pending_verify = true;
        s_status.pending_verify = true;
        s_status.state = OTA_RUNTIME_PENDING_VERIFY;
        copy_string(s_status.message, sizeof(s_status.message),
                    "local health check in progress");

        const esp_timer_create_args_t timer_args = {
            .callback = rollback_timer_cb,
            .arg = NULL,
            .name = "ota_rollback",
        };
        if (esp_timer_create(&timer_args, &s_rollback_timer) == ESP_OK) {
            esp_timer_start_once(s_rollback_timer, OTA_ROLLBACK_TIMEOUT_US);
        } else {
            copy_string(s_status.last_error, sizeof(s_status.last_error),
                        "rollback timer create failed");
            ESP_LOGE(TAG, "rollback timer create failed");
        }

        if (xTaskCreate(selfcheck_task, "ota_selfcheck",
                        OTA_SELFCHECK_TASK_STACK, NULL,
                        OTA_SELFCHECK_TASK_PRIO, NULL) != pdPASS) {
            ESP_LOGE(TAG, "selfcheck task create failed");
        }
    } else {
        s_status.state = OTA_RUNTIME_IDLE;
        copy_string(s_status.message, sizeof(s_status.message),
                    "no pending verification");
    }

    s_initialized = true;
    ESP_LOGI(TAG, "runtime ready: version=%s slot=%s next=%s pending=%d",
             s_status.current_version, s_status.running_slot,
             s_status.next_update_slot, s_status.pending_verify);
    return ESP_OK;
}
