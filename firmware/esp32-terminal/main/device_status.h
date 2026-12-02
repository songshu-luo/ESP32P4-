/*
 * 设备在线状态（S2-c 单设备版 → S2-e 多设备 → 批次 B 五态）
 *
 * 解析 hub/v1/devices/{device_id}/status（含 LWT 的 offline 帧），按设备槽位
 * 提供互斥保护的只读快照。槽位由 device_registry 分配，和 device_metrics
 * 共用同一套下标。在线判定规则见 .c 文件头与 protocol/topics-v1.md §3。
 *
 * 批次 B 起新增五态 link_state（UNKNOWN / ONLINE / STALE / OFFLINE / DISABLED），
 * 状态机只在 250ms 采样线程里推进；旧字段 state / expired / age_ms 的语义
 * 保持一个字节都不改（由 device_status_get() 兼容映射），UI 文件零改动。
 *
 * state 字段仍然是「综合判定过」的旧三态结果：
 *   - ONLINE   在线（心跳新鲜）
 *   - OFFLINE  离线（收到 LWT 或显式 offline）
 *   - UNKNOWN  未知（从没收到 / 心跳过期 / 状态字符串不认识）
 *
 * 注意：UNKNOWN 不一定代表设备真的不可用——还可能只是数据过期。
 * UI 通过 expired 区分「过期」和「从未收到」两种文案。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "cJSON.h"

typedef enum {
    DEVICE_STATUS_UNKNOWN = 0,
    DEVICE_STATUS_ONLINE,
    DEVICE_STATUS_OFFLINE,
} device_status_state_t;

/* 批次 B 五态：只由采样线程推进，UI 只读快照。
 *
 *   UNKNOWN  未接入：从未收到过有效帧
 *   ONLINE   在线：最近 5s 内有帧
 *   STALE    延迟：5s < age ≤ 15s
 *   OFFLINE  离线：age > 15s，或连续 3 个显式 offline 帧（LWT）
 *   DISABLED 运行时禁用（PATCH /api/v1/devices/{id}）
 */
typedef enum {
    DEV_LINK_UNKNOWN = 0,
    DEV_LINK_ONLINE,
    DEV_LINK_STALE,
    DEV_LINK_OFFLINE,
    DEV_LINK_DISABLED,
} device_link_state_t;

/* 数据新鲜度：本期只由 device_status_get() 依据现有字段映射得出，
 * 不参与 state / expired / age_ms 的任何计算。 */
typedef enum {
    FRESH_UNKNOWN = 0,   /*!< 从未收到过数据 */
    FRESH_OK,            /*!< 在线且未过期 */
    FRESH_STALE,         /*!< 曾经收到过，但已过期 */
    FRESH_LOST,          /*!< 收到 LWT / 显式 offline */
} data_freshness_t;

/* 目标可达性：主动探测 / Relay 预留，本期恒为 REACH_UNKNOWN。 */
typedef enum {
    REACH_UNKNOWN = 0,
    REACH_UP,
    REACH_DOWN,
} target_reach_t;

typedef struct {
    data_freshness_t fresh;
    target_reach_t   reach;
} device_health_t;

typedef struct {
    device_status_state_t state;
    bool     ever_received;      /*!< 至少收到过一帧 */
    uint32_t frame_count;

    char     hostname[32];
    char     ip[16];
    bool     has_clock_flag;     /*!< 帧里是否带了 clock_synced */
    bool     clock_synced;       /*!< 设备自己报的时间是否已同步 */
    bool     has_uptime;
    uint32_t uptime_seconds;

    /* 新鲜度：由 device_status_get() 现算 */
    uint32_t valid_for_seconds;
    uint32_t age_ms;
    bool     expired;            /*!< 仅对「曾经 online 但超时」为 true */

    /* 健康度：由 device_status_get() 按上面的字段映射，只读快照的一部分 */
    device_health_t health;

    /* 批次 B 五态（新增字段，旧字段语义不动） */
    device_link_state_t link_state;
    uint32_t link_state_since_ms;   /*!< 进入当前 link_state 的时刻（板内单调 ms） */
    uint8_t  fail_streak;           /*!< 连续显式 offline 帧数 */
    uint8_t  recover_streak;        /*!< 连续有效帧数（上限 255） */
} device_status_t;

/**
 * @brief 初始化互斥锁与全部空快照
 *
 * 必须在 device_ingest_init() / MQTT 回调注册之前调用。
 */
esp_err_t device_status_init(void);

/**
 * @brief 建 250ms 采样线程（优先级 4、栈 3072）
 *
 * 五态状态机只在这个线程里推进；UI/HTTP 只读 device_status_get() 快照。
 * 必须在 device_status_init() 之后、device_registry_init() 之后调用。
 */
esp_err_t device_status_start_sampler(void);

/**
 * @brief 解析一帧 status 信封（schema_version + valid_for_seconds + payload）
 *
 * 只解析、不写快照：调用方（device_ingest）可以先把 metrics 与 status 都解析成功，
 * 再统一 commit，避免半帧落盘。
 *
 * @param root  cJSON 根对象（完整的 MQTT 信封，不是 payload）
 * @param dst   调用方清零后的目标结构
 * @return 信封 / 必填字段不合格时返回 false
 */
bool device_status_parse(const cJSON *root, device_status_t *dst);

/**
 * @brief 把一帧已解析成功的 status 写入槽位快照
 *
 * 帧数 +1 并整份替换协议字段；五态字段（link_state / *_streak / since）由
 * 采样线程独占维护，这里原样保留。日志节奏与旧实现一致。
 */
void device_status_commit(int slot, const device_status_t *next);

/**
 * @brief 收到有效帧（metrics 或 state=online 的 status）：recover_streak++，fail_streak=0
 *
 * 同时刷新「最近到达时刻」，采样线程据此计算 age。
 * 与 device_status_note_offline_signal() 互斥：同一帧只能调其中一个。
 */
void device_status_note_frame(int slot);

/**
 * @brief 收到显式 offline 帧（LWT）：fail_streak++
 *
 * 同时刷新「最近到达时刻」。与 device_status_note_frame() 互斥。
 */
void device_status_note_offline_signal(int slot);

/** 禁用 / 启用切换时重置防抖计数（并立即切到 DISABLED / UNKNOWN） */
void device_status_on_disable(int slot, bool disabled);

/**
 * @brief 取某个设备槽位的状态快照（已含 age_ms / expired 现算字段）
 *
 * @param slot  device_registry 分配的槽位号；越界时返回全零（UNKNOWN）
 */
void device_status_get(int slot, device_status_t *out);

/**
 * @brief 清空某个槽位的状态快照与到达时刻（M1 槽位复用，R4）
 *
 * DELETE /api/v1/devices/{id} 之后必须调用：否则新设备会继承旧设备的
 * link_state / 到达时刻，一注册就显示「在线」或「过期」。
 */
void device_status_clear(int slot);