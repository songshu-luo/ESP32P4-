#include "time_sync.h"

#include <stdio.h>
#include <string.h>

#include <sys/time.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"

static const char *TAG = "time_sync";

/* 时间源固定为管理电脑这一路；其它设备时间不参与（按方案决策，不做兜底）。 */
#define TIME_SYNC_SOURCE_ID  "windows-main"

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static bool    s_valid;
static time_t  s_ts_epoch;   /* 最近一帧 windows-main 的 UTC epoch（整秒） */
static int64_t s_arr_us;     /* 该帧到达时的 esp_timer 时刻（微秒） */

/* days_from_civil（Howard Hinnant）：公历日期 -> 自 1970-01-01 的天数。
 * 手写实现，避免依赖 newlib 是否提供 timegm。 */
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= (m <= 2);
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);              /* [0, 399] */
    const unsigned mp  = (m > 2) ? (m - 3u) : (m + 9u);
    const unsigned doy = (153u * mp + 2u) / 5u + d - 1u;         /* [0, 365] */
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

/* 解析 "YYYY-MM-DDTHH:MM:SSZ"（UTC 整秒）为 epoch；格式不符或越界返回 false。 */
static bool parse_iso8601_utc(const char *s, time_t *out)
{
    int Y, Mo, D, H, Mi, S;
    if (s == NULL) {
        return false;
    }
    if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2dZ", &Y, &Mo, &D, &H, &Mi, &S) != 6) {
        return false;
    }
    if (Y < 2020 || Mo < 1 || Mo > 12 || D < 1 || D > 31 ||
        H < 0 || H > 23 || Mi < 0 || Mi > 59 || S < 0 || S > 60) {
        return false;
    }
    const int64_t days  = days_from_civil(Y, (unsigned)Mo, (unsigned)D);
    const int64_t epoch = days * 86400 + (int64_t)H * 3600 + (int64_t)Mi * 60 +
                          (int64_t)(S == 60 ? 59 : S);
    if (epoch <= 0) {
        return false;
    }
    *out = (time_t)epoch;
    return true;
}

bool time_sync_apply(void)
{
    const int64_t now_us = esp_timer_get_time();
    time_t  ts  = 0;
    int64_t arr = 0;
    bool    ok  = false;

    taskENTER_CRITICAL(&s_lock);
    if (s_valid) {
        ts  = s_ts_epoch;
        arr = s_arr_us;
        ok  = true;
    }
    taskEXIT_CRITICAL(&s_lock);

    if (!ok) {
        ESP_LOGW(TAG, "no time source (%s) yet", TIME_SYNC_SOURCE_ID);
        return false;
    }

    int64_t elapsed_s = (now_us - arr) / 1000000;
    if (elapsed_s < 0) {
        elapsed_s = 0;
    }

    struct timeval tv;
    tv.tv_sec  = (time_t)((int64_t)ts + elapsed_s);
    tv.tv_usec = 0;
    if (settimeofday(&tv, NULL) != 0) {
        ESP_LOGW(TAG, "settimeofday failed");
        return false;
    }
    ESP_LOGI(TAG, "clock set from %s: epoch=%lld", TIME_SYNC_SOURCE_ID,
             (long long)tv.tv_sec);
    return true;
}

void time_sync_note(const char *device_id, const char *timestamp_utc, int64_t recv_us)
{
    if (device_id == NULL || strcmp(device_id, TIME_SYNC_SOURCE_ID) != 0) {
        return;
    }
    time_t epoch = 0;
    if (!parse_iso8601_utc(timestamp_utc, &epoch)) {
        return;
    }

    bool first = false;
    taskENTER_CRITICAL(&s_lock);
    s_ts_epoch = epoch;
    s_arr_us   = recv_us;
    if (!s_valid) {
        s_valid = true;
        first   = true;
    }
    taskEXIT_CRITICAL(&s_lock);

    if (first) {
        /* 上电后第一次拿到时间源：自动对齐一次。 */
        (void)time_sync_apply();
    }
}

bool time_sync_has_source(void)
{
    bool v;
    taskENTER_CRITICAL(&s_lock);
    v = s_valid;
    taskEXIT_CRITICAL(&s_lock);
    return v;
}
