/*
 * 数据汇入层（批次 B）
 *
 * 两条链路 → 同一份快照：
 *   - MQTT：在 esp-mqtt 任务里直接解析 + commit（QoS0，不排队、不去重）；
 *   - HTTP：由 http_ingest.c 的 handler 读满 body 后调用 accept_http()，
 *     这里做 JSON 解析 / 必填校验 / seq 去重 / metrics+status 解析，成功后
 *     把整帧拷进 8 槽队列（PSRAM 优先），worker 任务负责 commit。
 *
 * 为什么 HTTP 要排队、MQTT 不排：
 *   - HTTP 的 body 缓冲是 handler 复用的（8 KiB，PSRAM），入队必须拷贝；
 *   - MQTT 的 data 指针只在回调期间有效，但回调本身已经在独立任务里，
 *     再拷 2 KB 进队列没有任何收益，直接在同一任务里 commit 更省内存。
 *
 * 双路「最后到达为准」（D06）：每台设备只有一份快照，后到的覆盖；
 * 额外记录 last_channel（http / mqtt / none）供 /api/v1/devices 展示。
 *
 * 去重只对 HTTP 帧生效（D05）：HTTP 信封带 boot_id + seq，MQTT 协议里没有 seq。
 * 去重规则：boot_id 相同且 seq <= 上次 -> dedup（不解析、不 commit、不改快照）；
 * boot_id 变化（非首次）-> source_reset = true，last_seq 归零后重新接受。
 *
 * 显式 offline 帧与恢复计数互斥（R2）：status 子对象存在且 payload.state ==
 * "offline" 只调 note_offline_signal()，其它一律只调 note_frame()。
 */

#include "device_ingest.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_timer.h"

#include "cJSON.h"

#include "device_registry.h"

static const char *TAG = "ingest";

/* D10：8 槽、worker 优先级 3、栈 4096 字 */
#define INGEST_QUEUE_LEN        (8)
#define INGEST_WORKER_STACK     (4096)
#define INGEST_WORKER_PRIO      (3)

/* 单帧 JSON 上限（与 /api/v1/ingest 的 8192 对齐） */
#define INGEST_MAX_BODY         (8192)

/* boot_id 上限 15 字符 + NUL；ingest_meta_t.boot_id 是 16 字节 */
#define INGEST_BOOT_ID_LEN      (16)

/* boot_id 变化后 source_reset 保持的帧数 */
#define INGEST_RESET_FRAMES     (2)

typedef struct {
    int             slot;
    bool            has_metrics;
    bool            has_status;
    bool            offline_signal;   /*!< status 子对象 state == "offline"（R2） */
    device_metrics_t metrics;
    device_status_t  status;
    int64_t         recv_us;
} ingest_frame_t;

/** 每槽位的链路元信息（HTTP 专有字段，MQTT 只更新 has_frame / channel / 计数） */
typedef struct {
    uint32_t seq;
    char     boot_id[INGEST_BOOT_ID_LEN];
    uint32_t accepted_frames;
    uint32_t dropped_duplicates;
    uint8_t  reset_frames_left;
    bool     has_frame;
    bool     source_reset;
    ingest_channel_t last_channel;
    int64_t  last_frame_us;
} ingest_slot_meta_t;

static QueueHandle_t     s_queue;
static SemaphoreHandle_t s_meta_lock;
static SemaphoreHandle_t s_stage_lock;   /* 串行化 HTTP 帧的临时缓冲 */
static ingest_slot_meta_t s_meta[DEVICE_REGISTRY_MAX_DEVICES];
static ingest_frame_t    s_stage;        /* init 前是零值，D20：热路径不 malloc */
static ingest_frame_t    s_discard;      /* 队列满时接收最旧帧的落点（由 s_stage_lock 保护） */
static bool              s_ready;

/* ------------------------------------------------------------ 小工具 */

static bool get_string_len(const cJSON *obj, const char *key,
                           const char **out, size_t *out_len)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsString(item) || item->valuestring == NULL) {
        return false;
    }
    *out = item->valuestring;
    *out_len = strlen(item->valuestring);
    return true;
}

/** seq：number 且是非负整数（协议里最大 2^32-1） */
static bool get_seq(const cJSON *root, uint32_t *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "seq");
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    const double v = item->valuedouble;
    if (v < 0 || v > 4294967295.0) {
        return false;
    }
    const uint32_t seq = (uint32_t)v;
    if ((double)seq != v) {
        return false;   /* 小数不是合法 seq */
    }
    *out = seq;
    return true;
}

/** 取 payload.state 是否为 "offline"（R2 的唯一判据） */
static bool status_is_offline(const cJSON *status_env)
{
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(status_env, "payload");
    if (!cJSON_IsObject(payload)) {
        return false;
    }
    const cJSON *state = cJSON_GetObjectItemCaseSensitive(payload, "state");
    return cJSON_IsString(state) && state->valuestring != NULL &&
           strcmp(state->valuestring, "offline") == 0;
}

/** 更新元信息（加锁）；MQTT 与 HTTP 共用 */
static void meta_note_frame(int slot, ingest_channel_t channel, int64_t frame_us)
{
    if (s_meta_lock == NULL ||
        xSemaphoreTake(s_meta_lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    ingest_slot_meta_t *m = &s_meta[slot];
    m->has_frame = true;
    m->last_channel = channel;
    m->last_frame_us = frame_us;
    m->accepted_frames++;
    xSemaphoreGive(s_meta_lock);
}

/* ------------------------------------------------------------ MQTT */

void device_ingest_on_mqtt(const char *topic, int topic_len,
                           const char *data, int data_len)
{
    if (!s_ready || topic == NULL || data == NULL || data_len <= 0) {
        return;
    }

    /* 主题过滤交给 registry：只有恰好四段的 hub/v1/devices/{id}/{metrics|status} 通过 */
    const int m_slot = device_registry_slot_from_topic(topic, topic_len, "metrics");
    const int s_slot = (m_slot >= 0) ? -1
                                     : device_registry_slot_from_topic(topic, topic_len, "status");
    const bool is_metrics = (m_slot >= 0);
    const bool is_status = (s_slot >= 0);
    if (!is_metrics && !is_status) {
        return;
    }
    const int slot = is_metrics ? m_slot : s_slot;

    if (!device_registry_is_enabled(slot)) {
        ESP_LOGD(TAG, "slot %d disabled, mqtt frame dropped", slot);
        return;
    }

    /* M1：pending 槽位还没确认，帧一律丢弃（与 HTTP 的 403 pending 同语义），
     * 否则设备不点[允许]就能通过 MQTT 直接上线。 */
    device_registry_entry_t entry;
    device_registry_get(slot, &entry);
    if (entry.reg_state == DEVICE_REG_STATE_PENDING) {
        ESP_LOGD(TAG, "slot %d pending, mqtt frame dropped", slot);
        return;
    }

    if (data_len > INGEST_MAX_BODY) {
        ESP_LOGW(TAG, "mqtt payload %d > %d, dropped", data_len, INGEST_MAX_BODY);
        return;
    }

    cJSON *root = cJSON_ParseWithLength(data, (size_t)data_len);
    if (root == NULL) {
        ESP_LOGW(TAG, "mqtt JSON parse failed (%d bytes), frame dropped", data_len);
        return;
    }

    bool ok = false;
    bool offline = false;

    if (is_metrics) {
        device_metrics_t next;
        memset(&next, 0, sizeof(next));
        ok = device_metrics_parse(root, &next);
        if (ok) {
            device_metrics_commit(slot, &next);
        }
    } else {
        device_status_t next;
        memset(&next, 0, sizeof(next));
        ok = device_status_parse(root, &next);
        if (ok) {
            offline = (next.state == DEVICE_STATUS_OFFLINE);
            device_status_commit(slot, &next);
        }
    }
    cJSON_Delete(root);

    if (!ok) {
        return;
    }

    /* R2：显式 offline 帧与恢复计数互斥，同一帧只能调一个 */
    if (offline) {
        device_status_note_offline_signal(slot);
    } else {
        device_status_note_frame(slot);
    }

    /* MQTT 帧与 seq 无关：不碰 seq / boot_id / dedup 计数（D05） */
    meta_note_frame(slot, INGEST_CHANNEL_MQTT, esp_timer_get_time());
}

/* ------------------------------------------------------------ worker */

static ingest_frame_t s_worker_frame;   /* worker 独占，避免 2.3 KB 帧落在 4096 字节栈上 */

static void ingest_worker_task(void *arg)
{
    (void)arg;
    ingest_frame_t *frame = &s_worker_frame;

    for (;;) {
        if (xQueueReceive(s_queue, frame, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        /* 入队到执行之间可能被 PATCH 禁用：禁用后不再写快照（D16） */
        if (!device_registry_is_enabled(frame->slot)) {
            ESP_LOGD(TAG, "slot %d disabled before commit, frame dropped", frame->slot);
            continue;
        }

        if (frame->has_metrics) {
            device_metrics_commit(frame->slot, &frame->metrics);
        }
        if (frame->has_status) {
            device_status_commit(frame->slot, &frame->status);
        }

        /* R2：二选一，禁止同帧两个都调 */
        if (frame->offline_signal) {
            device_status_note_offline_signal(frame->slot);
        } else {
            device_status_note_frame(frame->slot);
        }

        meta_note_frame(frame->slot, INGEST_CHANNEL_HTTP, frame->recv_us);

        if (s_meta_lock != NULL &&
            xSemaphoreTake(s_meta_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
            ingest_slot_meta_t *m = &s_meta[frame->slot];
            /* source_reset 保持 2 帧后自动清 */
            if (m->source_reset) {
                if (m->reset_frames_left > 0) {
                    m->reset_frames_left--;
                }
                if (m->reset_frames_left == 0) {
                    m->source_reset = false;
                }
            }
            xSemaphoreGive(s_meta_lock);
        }
    }
}

/* ------------------------------------------------------------ HTTP */

int device_ingest_accept_http(const char *json, size_t len)
{
    if (!s_ready || s_queue == NULL || s_stage_lock == NULL) {
        return INGEST_RC_NOT_READY;
    }
    if (json == NULL || len == 0 || len > INGEST_MAX_BODY) {
        return INGEST_RC_INVALID_JSON;
    }

    cJSON *root = cJSON_ParseWithLength(json, len);
    if (root == NULL) {
        ESP_LOGW(TAG, "http JSON parse failed (%u bytes)", (unsigned)len);
        return INGEST_RC_INVALID_JSON;
    }

    int rc = INGEST_RC_INTERNAL;

    const char *device_id = NULL;
    size_t device_id_len = 0;
    if (!get_string_len(root, "device_id", &device_id, &device_id_len)) {
        rc = INGEST_RC_MISSING_DEVICE;
        goto done;
    }
    const int slot = device_registry_slot(device_id, (int)device_id_len);
    if (slot < 0) {
        rc = INGEST_RC_UNKNOWN_DEVICE;
        goto done;
    }
    if (!device_registry_is_enabled(slot)) {
        rc = INGEST_RC_DISABLED;
        goto done;
    }
    /* M1：handler 已经拦过 pending，这里再判一次，覆盖「解析 body 期间
     * 刚好被确认/删除」的竞态。 */
    {
        device_registry_entry_t entry;
        device_registry_get(slot, &entry);
        if (entry.reg_state == DEVICE_REG_STATE_PENDING) {
            rc = INGEST_RC_PENDING;
            goto done;
        }
    }

    const char *boot_id = NULL;
    size_t boot_id_len = 0;
    if (!get_string_len(root, "boot_id", &boot_id, &boot_id_len) ||
        boot_id_len == 0 || boot_id_len >= INGEST_BOOT_ID_LEN) {
        rc = INGEST_RC_MISSING_BOOT;
        goto done;
    }

    uint32_t seq = 0;
    if (!get_seq(root, &seq)) {
        rc = INGEST_RC_MISSING_SEQ;
        goto done;
    }

    /* 串行化「去重判定 → 解析 → 入队 → 记 seq」整段：
     * httpd 任务可能同时处理多个连接，不串行化会让同 seq 的两个请求都判成新帧。 */
    if (xSemaphoreTake(s_stage_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
        rc = INGEST_RC_INTERNAL;
        goto done;
    }

    /* ---- 去重：同一 boot_id 且 seq <= 已接受的最大 seq ---- */
    if (s_meta_lock != NULL && xSemaphoreTake(s_meta_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        ingest_slot_meta_t *m = &s_meta[slot];
        const bool same_boot = (m->boot_id[0] != '\0') &&
                               (strncmp(m->boot_id, boot_id, INGEST_BOOT_ID_LEN) == 0);
        if (same_boot && seq <= m->seq) {
            m->dropped_duplicates++;
            m->has_frame = true;      /* 去重不代表没收到过帧 */
            m->last_channel = INGEST_CHANNEL_HTTP;
            m->last_frame_us = esp_timer_get_time();
            xSemaphoreGive(s_meta_lock);
            xSemaphoreGive(s_stage_lock);
            rc = INGEST_RC_DEDUP;
            goto done;
        }
        /* boot_id 变化（非首次）→ source_reset，last_seq 归零后重新接受 */
        if (!same_boot && m->boot_id[0] != '\0') {
            m->source_reset = true;
            m->reset_frames_left = INGEST_RESET_FRAMES;
            m->seq = 0;
        }
        snprintf(m->boot_id, sizeof(m->boot_id), "%s", boot_id);
        xSemaphoreGive(s_meta_lock);
    }

    /* ---- 子对象解析：存在才解析，两个都成功才入队 commit ---- */
    const cJSON *metrics_env = cJSON_GetObjectItemCaseSensitive(root, "metrics");
    const cJSON *status_env = cJSON_GetObjectItemCaseSensitive(root, "status");
    const bool has_metrics = cJSON_IsObject(metrics_env);
    const bool has_status = cJSON_IsObject(status_env);

    if (!has_metrics && !has_status) {
        /* 两个子对象都没有：空帧没有意义，按 bad_metrics 拒绝 */
        xSemaphoreGive(s_stage_lock);
        rc = INGEST_RC_BAD_METRICS;
        goto done;
    }

    /* 临时帧是 init 前就存在的静态缓冲，热路径没有 malloc（D20） */
    memset(&s_stage, 0, sizeof(s_stage));
    s_stage.slot = slot;
    s_stage.recv_us = esp_timer_get_time();

    if (has_metrics) {
        if (!device_metrics_parse(metrics_env, &s_stage.metrics)) {
            xSemaphoreGive(s_stage_lock);
            rc = INGEST_RC_BAD_METRICS;
            goto done;
        }
        s_stage.has_metrics = true;
    }
    if (has_status) {
        if (!device_status_parse(status_env, &s_stage.status)) {
            xSemaphoreGive(s_stage_lock);
            rc = INGEST_RC_BAD_STATUS;
            goto done;
        }
        s_stage.has_status = true;
        s_stage.offline_signal = status_is_offline(status_env);
    }

    bool queued = (xQueueSend(s_queue, &s_stage, pdMS_TO_TICKS(200)) == pdTRUE);
    if (!queued) {
        /* D10 原口径：队列满时覆盖最旧的一帧，只保最新帧。
         * s_discard 是静态缓冲，避免在 httpd 的 5 KB 栈上再放一个 2.3 KB 的帧；
         * 此处 s_stage_lock 已被本函数持有，独占 s_discard 是安全的。 */
        (void)xQueueReceive(s_queue, &s_discard, 0);
        queued = (xQueueSend(s_queue, &s_stage, 0) == pdTRUE);
        ESP_LOGW(TAG, "ingest queue full, oldest frame dropped (slot %d)", slot);
    }
    if (!queued) {
        xSemaphoreGive(s_stage_lock);
        ESP_LOGW(TAG, "ingest queue send failed after evict (slot %d)", slot);
        rc = INGEST_RC_INTERNAL;
        goto done;
    }

    /* 入队成功即确认 seq：同 seq 的重复请求在 worker commit 之前也判 dedup */
    if (s_meta_lock != NULL && xSemaphoreTake(s_meta_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_meta[slot].seq = seq;
        xSemaphoreGive(s_meta_lock);
    }
    xSemaphoreGive(s_stage_lock);
    rc = INGEST_RC_OK;

done:
    cJSON_Delete(root);
    return rc;
}

void device_ingest_get_meta(int slot, ingest_meta_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (s_meta_lock == NULL || slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES) {
        return;
    }
    if (xSemaphoreTake(s_meta_lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    const ingest_slot_meta_t *m = &s_meta[slot];
    out->seq = m->seq;
    snprintf(out->boot_id, sizeof(out->boot_id), "%s", m->boot_id);
    out->has_frame = m->has_frame;
    out->source_reset = m->source_reset;
    out->last_channel = m->last_channel;
    out->accepted_frames = m->accepted_frames;
    out->dropped_duplicates = m->dropped_duplicates;
    out->last_frame_age_ms = (m->last_frame_us > 0)
        ? (uint32_t)((esp_timer_get_time() - m->last_frame_us) / 1000)
        : 2147483647u;
    xSemaphoreGive(s_meta_lock);
}

void device_ingest_clear_meta(int slot)
{
    if (s_meta_lock == NULL || slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES) {
        return;
    }
    if (xSemaphoreTake(s_meta_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    memset(&s_meta[slot], 0, sizeof(s_meta[slot]));
    xSemaphoreGive(s_meta_lock);
}

/* ------------------------------------------------------------ 初始化 */

esp_err_t device_ingest_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    if (s_meta_lock == NULL) {
        s_meta_lock = xSemaphoreCreateMutex();
        if (s_meta_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_stage_lock == NULL) {
        s_stage_lock = xSemaphoreCreateMutex();
        if (s_stage_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    /* D10：队列优先放 PSRAM；PSRAM 不可用时回落内部 RAM */
    s_queue = xQueueCreateWithCaps(INGEST_QUEUE_LEN, sizeof(ingest_frame_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_queue == NULL) {
        ESP_LOGW(TAG, "queue alloc in PSRAM failed, falling back to internal RAM");
        s_queue = xQueueCreateWithCaps(INGEST_QUEUE_LEN, sizeof(ingest_frame_t),
                                       MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (s_queue == NULL) {
        ESP_LOGE(TAG, "ingest queue alloc failed (%d x %u B)",
                 INGEST_QUEUE_LEN, (unsigned)sizeof(ingest_frame_t));
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(ingest_worker_task, "ingest", INGEST_WORKER_STACK,
                    NULL, INGEST_WORKER_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "ingest worker create failed");
        vQueueDeleteWithCaps(s_queue);
        s_queue = NULL;
        return ESP_ERR_NO_MEM;
    }

    memset(s_meta, 0, sizeof(s_meta));
    s_ready = true;
    ESP_LOGI(TAG, "ingest ready: queue %d x %u B, worker prio %d",
             INGEST_QUEUE_LEN, (unsigned)sizeof(ingest_frame_t), INGEST_WORKER_PRIO);
    return ESP_OK;
}

esp_err_t ingest_from_probe(const char *device_id, const probe_result_t *r)
{
    (void)device_id;
    (void)r;
    return ESP_ERR_NOT_SUPPORTED;
}