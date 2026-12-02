/*
 * 数据汇入层（批次 B）
 *
 * 把两条链路（MQTT 订阅 / HTTP POST /api/v1/ingest）统一到同一份设备快照：
 *   - MQTT 帧在 esp-mqtt 任务里直接解析 + commit（QoS0，不排队）；
 *   - HTTP 帧由 http_ingest.c 的 handler 解析、校验、入队，worker 任务负责 commit。
 *
 * 双路「最后到达为准」（D06）：每台设备只有一份快照，后到的覆盖；
 * 额外记录 last_channel（http / mqtt / none）供 /api/v1/devices 展示。
 *
 * 去重只对 HTTP 帧生效（D05）：HTTP 信封带 boot_id + seq，MQTT 协议里没有 seq。
 *
 * 主动探测预留接口照旧保留：ingest_from_probe() 仍返回 NOT_SUPPORTED。
 *
 * 返回值约定（device_ingest_accept_http）：
 *   - 200  接受，已入队
 *   - 201  去重命中（调用方仍回 HTTP 200，但 body 里 dedup=true）
 *   - 4001 invalid_json / 4002 missing_device_id / 4003 missing_boot_id /
 *     4004 missing_seq / 4005 bad_metrics / 4006 bad_status
 *     —— 调用方统一回 HTTP 400 + 对应 error 字符串
 *   - 403   unknown_device / 4031 disabled
 *   - 500   internal
 *   - 503   not_ready
 * 400 系列细分码是为了在「不新增公开函数」的前提下把 §3.4 的错误名带回 handler。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "device_metrics.h"
#include "device_status.h"

typedef enum {
    INGEST_CHANNEL_NONE = 0,
    INGEST_CHANNEL_HTTP,
    INGEST_CHANNEL_MQTT,
} ingest_channel_t;

/** /api/v1/devices 用的链路元信息（对外最小集合） */
typedef struct {
    uint32_t          seq;
    char              boot_id[16];      /*!< 空串 = 未知 */
    bool              has_frame;        /*!< 收到过至少一帧 */
    bool              source_reset;     /*!< 最近一次 boot_id 变化置 true，2 帧后清 */
    ingest_channel_t  last_channel;
    uint32_t          last_frame_age_ms;
    uint32_t          accepted_frames;  /*!< 去重后真正写进快照的帧数 */
    uint32_t          dropped_duplicates;
} ingest_meta_t;

/** accept_http 返回码：400 系列内部细分（见文件头） */
#define INGEST_RC_OK              (200)
#define INGEST_RC_DEDUP           (201)
#define INGEST_RC_INVALID_JSON    (4001)
#define INGEST_RC_MISSING_DEVICE  (4002)
#define INGEST_RC_MISSING_BOOT    (4003)
#define INGEST_RC_MISSING_SEQ     (4004)
#define INGEST_RC_BAD_METRICS     (4005)
#define INGEST_RC_BAD_STATUS      (4006)
#define INGEST_RC_UNKNOWN_DEVICE  (403)
#define INGEST_RC_DISABLED        (4031)
#define INGEST_RC_PENDING         (4032)  /*!< 槽位待屏确认，token 尚未生效 */
#define INGEST_RC_INTERNAL        (500)
#define INGEST_RC_NOT_READY       (503)

/**
 * @brief 建 8 槽 ingest 队列（PSRAM 优先，失败回落内部 RAM）与 worker 任务
 *
 * 队列/worker 未就绪时 /api/v1/ingest 必须返回 503 not_ready。
 */
esp_err_t device_ingest_init(void);

/**
 * @brief MQTT 数据回调（唯一一个，D04）
 *
 * 内部自己按主题分辨 metrics / status，其余消息直接忽略。
 * 禁用的槽位 → 丢弃；不参与 seq 去重。
 */
void device_ingest_on_mqtt(const char *topic, int topic_len,
                           const char *data, int data_len);

/**
 * @brief 接收一帧已读满的 HTTP body（handler 已做鉴权 / 限流 / 白名单）
 *
 * 内部做 JSON 解析、必填字段校验、seq 去重、metrics/status 解析，成功后入队
 * 由 worker commit。
 *
 * @return 见文件头的返回码约定
 */
int device_ingest_accept_http(const char *json, size_t len);

/** 读一台设备的链路元信息（供 /api/v1/devices 使用） */
void device_ingest_get_meta(int slot, ingest_meta_t *out);

/**
 * @brief 清空某个槽位的链路元信息（M1 槽位复用，R4）
 *
 * DELETE /api/v1/devices/{id} 之后必须调用：否则新设备会继承旧设备的
 * boot_id / seq，首帧可能被去重逻辑当成重复帧丢掉。
 */
void device_ingest_clear_meta(int slot);

/**
 * @brief 汇入一次主动探测结果（本期空桩）
 *
 * @return 本期恒为 ESP_ERR_NOT_SUPPORTED
 */
esp_err_t ingest_from_probe(const char *device_id, const probe_result_t *r);