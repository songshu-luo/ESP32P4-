/*
 * 设备在线状态（S2-c 单设备版 → S2-e 多设备 → 批次 B 五态）
 *
 * 解析 hub/v1/devices/{device_id}/status，并实现协议 §3 的在线判定：
 *
 *   1. Hub 不可达（MQTT 断线）  → 未知        ← 这一条由 UI 结合 mqtt_link 判断
 *   2. 收到 LWT 的 state=offline → 离线
 *   3. state=online 且在有效期内 → 在线
 *   4. state=online 但已超时     → 未知（本模块置 expired，UI 可区分显示）
 *   5. 从没收到过                → 未知
 *
 * 为什么状态灯不能只看 status 主题：broker 一挂，最后一条 retained 的
 * "online" 还躺在那里，只看数据的话屏幕会一直绿着。所以「Hub 不可达」
 * 必须由订阅方覆盖成未知——这是协议里唯一一条关于「不要相信缓存」的硬性要求。
 *
 * 新鲜度同样用「到达时刻 + valid_for_seconds」，理由见 device_metrics.h。
 *
 * 批次 B：新增五态 link_state + 防抖计数，状态机只在 250ms 采样线程里推进：
 *   age 用 esp_timer_get_time() - 最近到达时刻（任何一帧都算），阈值
 *   5s 新鲜 / 15s 离线；恢复要连续 2 个有效帧，显式 offline 帧连续 3 次
 *   才判离线。旧 state / expired / age_ms 的语义不变，由 device_status_get()
 *   做兼容映射，所以 UI 文件零改动。
 */

#include "device_status.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_timer.h"

#include "cJSON.h"

#include "device_registry.h"

static const char *TAG = "dev_status";

/* 只认 hub/v1/devices/{device_id}/status；device_id 的解析交给 device_registry */
#define TOPIC_SUFFIX        "status"

/* status 帧很小，1 KB 足够；超了直接丢弃不解析 */
#define MAX_PAYLOAD         (1024)

/* 协议 §4.1：status 每 5 s 一条、valid_for_seconds = 15。缺失时按同样的值兜底。 */
#define DEFAULT_VALID_FOR   (15)

/* 五态时间阈值（D08，硬性） */
#define LINK_STALE_MS       (5000)
#define LINK_OFFLINE_MS     (15000)

/* 恢复 / 显式离线判定所需连续帧数（D08） */
#define LINK_RECOVER_FRAMES (2)
#define LINK_FAIL_FRAMES    (3)

/* 采样线程：250ms 周期、优先级 4、栈 3072 字、内部 RAM（D09） */
#define SAMPLER_PERIOD_MS   (250)
#define SAMPLER_STACK       (3072)
#define SAMPLER_PRIO        (4)

static SemaphoreHandle_t s_lock;
static device_status_t   s_snapshot[DEVICE_REGISTRY_MAX_DEVICES];
static int64_t           s_last_arrival_us[DEVICE_REGISTRY_MAX_DEVICES];  /* 0 = 从未收到 */
static bool              s_initialized;
static bool              s_sampler_started;

/* ------------------------------------------------------------ 小工具 */

static bool get_number(const cJSON *obj, const char *key, double *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    *out = item->valuedouble;
    return true;
}

/* ------------------------------------------------------------ 解析 */

/** 解析一帧 status。返回 false 表示信封或必填字段不合格，调用方不采纳。 */
bool device_status_parse(const cJSON *root, device_status_t *dst)
{
    const cJSON *ver = cJSON_GetObjectItemCaseSensitive(root, "schema_version");
    if (!cJSON_IsNumber(ver)) {
        ESP_LOGW(TAG, "missing schema_version, frame dropped");
        return false;
    }
    /* v2 只在 metrics 里加了 gpu，status 的字段一个都没动；
     * v5/v6 也只动了 metrics（checks / 分网卡），status 结构同样没变，
     * 所以 1~6 都收，再高就不认识了，直接丢。metrics 的同一处判断见 device_metrics.c。 */
    const int schema = (int)ver->valuedouble;
    if (schema < 1 || schema > 6) {
        ESP_LOGW(TAG, "unsupported schema_version %d, frame dropped", schema);
        return false;
    }

    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
    if (!cJSON_IsObject(payload)) {
        ESP_LOGW(TAG, "missing payload object, frame dropped");
        return false;
    }

    double valid_for = 0;
    dst->valid_for_seconds =
        (get_number(root, "valid_for_seconds", &valid_for) && valid_for > 0)
            ? (uint32_t)valid_for : DEFAULT_VALID_FOR;

    /* state 是必填字段：看不懂就整帧丢弃，不要猜成 online */
    const cJSON *state = cJSON_GetObjectItemCaseSensitive(payload, "state");
    if (!cJSON_IsString(state) || state->valuestring == NULL) {
        ESP_LOGW(TAG, "missing payload.state, frame dropped");
        return false;
    }
    if (strcmp(state->valuestring, "offline") == 0) {
        dst->state = DEVICE_STATUS_OFFLINE;
    } else if (strcmp(state->valuestring, "online") == 0) {
        dst->state = DEVICE_STATUS_ONLINE;
    } else {
        /* 协议未来可能加别的状态，未知就显示未知 */
        ESP_LOGW(TAG, "unknown state '%s', treated as unknown", state->valuestring);
        dst->state = DEVICE_STATUS_UNKNOWN;
    }

    const cJSON *host = cJSON_GetObjectItemCaseSensitive(payload, "hostname");
    if (cJSON_IsString(host) && host->valuestring != NULL) {
        snprintf(dst->hostname, sizeof(dst->hostname), "%s", host->valuestring);
    }

    /* ips 是数组，取第一个当展示地址 */
    const cJSON *ips = cJSON_GetObjectItemCaseSensitive(payload, "ips");
    if (cJSON_IsArray(ips)) {
        const cJSON *first = cJSON_GetArrayItem(ips, 0);
        if (cJSON_IsString(first) && first->valuestring != NULL) {
            snprintf(dst->ip, sizeof(dst->ip), "%s", first->valuestring);
        }
    }

    const cJSON *clk = cJSON_GetObjectItemCaseSensitive(payload, "clock_synced");
    if (cJSON_IsBool(clk)) {
        dst->has_clock_flag = true;
        dst->clock_synced = cJSON_IsTrue(clk);
    }

    double up = 0;
    dst->has_uptime = get_number(payload, "uptime_seconds", &up);
    if (dst->has_uptime) {
        dst->uptime_seconds = (uint32_t)up;
    }

    return true;
}

/* ------------------------------------------------------------ 对外接口 */

void device_status_commit(int slot, const device_status_t *next)
{
    if (!s_initialized || next == NULL ||
        slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES) {
        return;
    }

    device_status_t stored = *next;

    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        /* 五态字段由采样线程独占维护，commit 只换协议字段 */
        stored.link_state         = s_snapshot[slot].link_state;
        stored.link_state_since_ms = s_snapshot[slot].link_state_since_ms;
        stored.fail_streak        = s_snapshot[slot].fail_streak;
        stored.recover_streak     = s_snapshot[slot].recover_streak;

        stored.frame_count = s_snapshot[slot].frame_count + 1;
        s_snapshot[slot] = stored;
        xSemaphoreGive(s_lock);
    }

    /* LWT 和每次状态变化都值得打一行；正常心跳只每 60 帧（约 5 分钟）打一次 */
    if (stored.state != DEVICE_STATUS_ONLINE || stored.frame_count == 1 ||
        stored.frame_count % 60 == 0) {
        ESP_LOGI(TAG, "device %d frame #%u  state=%s  host=%s  ip=%s  clock_synced=%d",
                 slot, (unsigned)stored.frame_count,
                 stored.state == DEVICE_STATUS_ONLINE ? "online" :
                 stored.state == DEVICE_STATUS_OFFLINE ? "offline" : "unknown",
                 stored.hostname[0] ? stored.hostname : "-",
                 stored.ip[0] ? stored.ip : "-",
                 (int)stored.clock_synced);
    }
}

void device_status_note_frame(int slot)
{
    if (!s_initialized || slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES ||
        s_lock == NULL) {
        return;
    }
    const int64_t now_us = esp_timer_get_time();
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    s_last_arrival_us[slot] = now_us;
    device_status_t *s = &s_snapshot[slot];
    s->fail_streak = 0;
    if (s->recover_streak < UINT8_MAX) {
        s->recover_streak++;
    }
    xSemaphoreGive(s_lock);
}

void device_status_note_offline_signal(int slot)
{
    if (!s_initialized || slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES ||
        s_lock == NULL) {
        return;
    }
    const int64_t now_us = esp_timer_get_time();
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    /* 显式 offline 帧同样算「最近到达」：否则 LWT 之后 age 还停在上一帧，
     * 采样线程会误判成 STALE 而不是按离线计数走。 */
    s_last_arrival_us[slot] = now_us;
    device_status_t *s = &s_snapshot[slot];
    if (s->fail_streak < UINT8_MAX) {
        s->fail_streak++;
    }
    xSemaphoreGive(s_lock);
}

void device_status_on_disable(int slot, bool disabled)
{
    if (!s_initialized || slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES ||
        s_lock == NULL) {
        return;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    device_status_t *s = &s_snapshot[slot];
    /* 清防抖计数（R3）；禁用时立即落 DISABLED，让 PATCH 后的 GET 立刻可见。
     * 采样线程仍是唯一推进 UNKNOWN/ONLINE/STALE/OFFLINE 的地方，且它的
     * !enabled 分支会保持 DISABLED，所以这里提前落态不会和状态机打架。 */
    s->fail_streak = 0;
    s->recover_streak = 0;
    if (disabled) {
        s->link_state = DEV_LINK_DISABLED;
        s->link_state_since_ms = (uint32_t)(esp_timer_get_time() / 1000);
    }
    xSemaphoreGive(s_lock);
}

void device_status_get(int slot, device_status_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES || s_lock == NULL) {
        return;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    *out = s_snapshot[slot];

    int64_t age_us = 0;
    if (s_last_arrival_us[slot] > 0) {
        out->ever_received = true;
        age_us = esp_timer_get_time() - s_last_arrival_us[slot];
        out->age_ms = (uint32_t)(age_us / 1000);
    }

    /* 批次 B 五态 → 旧三态兼容映射（D07：旧字段语义不动，UI 零改动） */
    switch (out->link_state) {
    case DEV_LINK_ONLINE:
        out->state = DEVICE_STATUS_ONLINE;
        break;
    case DEV_LINK_OFFLINE:
        out->state = DEVICE_STATUS_OFFLINE;
        break;
    case DEV_LINK_STALE:
    case DEV_LINK_UNKNOWN:
    case DEV_LINK_DISABLED:
    default:
        out->state = DEVICE_STATUS_UNKNOWN;
        break;
    }

    /* 旧逻辑保留：online 且超过 valid_for_seconds 仍要置 UNKNOWN。
     * （正常帧的 valid_for_seconds 是 8/15，远大于 5s 的新鲜阈值，
     *  这里主要覆盖协议里给了更短有效期的极端帧。） */
    if (out->state == DEVICE_STATUS_ONLINE &&
        age_us > (int64_t)out->valid_for_seconds * 1000000) {
        out->expired = true;
        out->state = DEVICE_STATUS_UNKNOWN;
    }

    /* STALE / OFFLINE 一律标记过期（D07），OFFLINE 同时映射成旧 OFFLINE */
    if (out->link_state == DEV_LINK_STALE || out->link_state == DEV_LINK_OFFLINE) {
        out->expired = true;
    }

    /* 健康度：只用上面已经算好的现有字段做映射，不反过来影响它们。
     * reach 本期不探测，恒为 REACH_UNKNOWN。 */
    if (!out->ever_received || out->link_state == DEV_LINK_DISABLED) {
        out->health.fresh = FRESH_UNKNOWN;
    } else if (out->link_state == DEV_LINK_OFFLINE) {
        out->health.fresh = FRESH_LOST;
    } else if (out->expired) {
        out->health.fresh = FRESH_STALE;
    } else if (out->link_state == DEV_LINK_ONLINE) {
        out->health.fresh = FRESH_OK;
    } else {
        out->health.fresh = FRESH_UNKNOWN;
    }
    out->health.reach = REACH_UNKNOWN;

    xSemaphoreGive(s_lock);
}

void device_status_clear(int slot)
{
    if (!s_initialized || slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES ||
        s_lock == NULL) {
        return;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    memset(&s_snapshot[slot], 0, sizeof(s_snapshot[slot]));
    s_last_arrival_us[slot] = 0;
    xSemaphoreGive(s_lock);
}

/* ------------------------------------------------------------ 五态采样 */

/* 进入某个 link_state 的瞬间清计数（R3，防抖不抖动）。
 * 进入 STALE 只清 recover（fail 保留），其余全部清零。 */
static void link_state_enter(int slot, device_link_state_t next, int64_t now_us)
{
    device_status_t *s = &s_snapshot[slot];
    s->link_state = next;
    s->link_state_since_ms = (uint32_t)(now_us / 1000);

    s->recover_streak = 0;
    if (next != DEV_LINK_STALE) {
        s->fail_streak = 0;
    }
}

/** 单槽推进一拍。调用方必须已持有 s_lock。 */
static void sampler_step(int slot, int64_t now_us, bool enabled)
{
    device_status_t *s = &s_snapshot[slot];
    const device_link_state_t cur = s->link_state;

    /* age：最近任何一帧（metrics / status / LWT 都会刷新到达时刻） */
    uint32_t age_ms = UINT32_MAX;
    if (s_last_arrival_us[slot] > 0) {
        const int64_t age_us = now_us - s_last_arrival_us[slot];
        age_ms = age_us > 0 ? (uint32_t)(age_us / 1000) : 0;
    }

    device_link_state_t next = cur;

    if (!enabled) {
        next = DEV_LINK_DISABLED;
    } else if (cur == DEV_LINK_DISABLED) {
        next = DEV_LINK_UNKNOWN;
    } else {
        switch (cur) {
        case DEV_LINK_UNKNOWN:
        case DEV_LINK_OFFLINE:
            if (s->recover_streak >= LINK_RECOVER_FRAMES) {
                next = DEV_LINK_ONLINE;
            } else if (s->fail_streak >= LINK_FAIL_FRAMES) {
                next = DEV_LINK_OFFLINE;
            }
            break;

        case DEV_LINK_ONLINE:
            if (age_ms > LINK_OFFLINE_MS) {
                next = DEV_LINK_OFFLINE;
            } else if (age_ms > LINK_STALE_MS) {
                next = DEV_LINK_STALE;
            }
            break;

        case DEV_LINK_STALE:
            if (s->recover_streak >= LINK_RECOVER_FRAMES) {
                next = DEV_LINK_ONLINE;
            } else if (age_ms > LINK_OFFLINE_MS) {
                next = DEV_LINK_OFFLINE;
            }
            break;

        case DEV_LINK_DISABLED:
        default:
            break;
        }
    }

    if (next != cur) {
        ESP_LOGI(TAG, "device %d link %d -> %d (age %ums)",
                 slot, (int)cur, (int)next, (unsigned)age_ms);
        link_state_enter(slot, next, now_us);
    }
}

static void status_sampler_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "link sampler started (%d ms, priority %d)",
             SAMPLER_PERIOD_MS, SAMPLER_PRIO);

    for (;;) {
        const int64_t now_us = esp_timer_get_time();
        /* 先取启用标志再拿状态锁：device_ingest 的加锁顺序是
         * registry → status，这里反过来会形成 ABBA 死锁。
         * M1：DELETE 会在表中间留洞，空槽不推进状态机。 */
        bool enabled[DEVICE_REGISTRY_MAX_DEVICES] = {0};
        bool present[DEVICE_REGISTRY_MAX_DEVICES] = {0};
        for (int slot = 0; slot < DEVICE_REGISTRY_MAX_DEVICES; slot++) {
            device_registry_entry_t entry;
            device_registry_get(slot, &entry);
            if (entry.id[0] == '\0') {
                continue;
            }
            present[slot] = true;
            enabled[slot] = device_registry_is_enabled(slot);
        }
        /* 持 status 锁期间**不能**再调 registry：加锁顺序是 registry → status，
         * 反过来会 ABBA 死锁。所以「这一槽有没有设备」也在锁外先取好。 */
        if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            for (int slot = 0; slot < DEVICE_REGISTRY_MAX_DEVICES; slot++) {
                if (!present[slot]) {
                    continue;
                }
                sampler_step(slot, now_us, enabled[slot]);
            }
            xSemaphoreGive(s_lock);
        }
        vTaskDelay(pdMS_TO_TICKS(SAMPLER_PERIOD_MS));
    }
}

esp_err_t device_status_start_sampler(void)
{
    if (s_sampler_started) {
        return ESP_OK;
    }
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    /* D09：优先级 4、栈 3072 字、内部 RAM（xTaskCreate 默认内部 RAM） */
    const BaseType_t ok = xTaskCreate(status_sampler_task, "dev_link",
                                      SAMPLER_STACK, NULL, SAMPLER_PRIO, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "sampler task create failed");
        return ESP_ERR_NO_MEM;
    }
    s_sampler_started = true;
    return ESP_OK;
}

esp_err_t device_status_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        memset(s_snapshot, 0, sizeof(s_snapshot));
        memset(s_last_arrival_us, 0, sizeof(s_last_arrival_us));
        xSemaphoreGive(s_lock);
    }
    s_initialized = true;
    return ESP_OK;
}