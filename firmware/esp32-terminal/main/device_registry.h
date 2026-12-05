/*
 * 设备索引（S2-e / M1）
 *
 * 多设备后，屏幕要能同时显示泰山派、Windows 主机、云端的多份数据。
 * 这层只做一件事：把 device_id 映射成一个固定的槽位号，让指标快照
 * （device_metrics）和在线状态（device_status）能用同一个下标配对。
 *
 * 槽位顺序仍然稳定：
 *   - 总览页的卡片不会因为数据到达顺序变化而跳动；
 *   - 监控页翻页用的是同一个下标，指标和状态永远指向同一台设备。
 *
 * M1 起槽位表的来源分两种（device_registry_init）：
 *   1. NVS `dev` 的 inited=1 → 以 NVS 为准（权威，空表就是空表，不回填清单）；
 *   2. 否则 → 按 main/device_display.h 清单预填（向后兼容现网 3 台）。
 * 管理员可以通过 device_registry_add()/remove() 增删槽位，增删后的整表由
 * device_store 落盘（见 device_pending.c 的确认流程与 http_ingest.c 的 DELETE）。
 *
 * 槽位有两种状态（reg_state）：
 *   - active ：已确认，token 有效，可以收帧；
 *   - pending：已占槽但等待屏幕确认，token 尚未落盘，收帧返回 403。
 *
 * 容量见 device_capacity.h 的 TERMINAL_MAX_DEVICES（当前 4）；槽位表是纯静态
 * 内存（4 × 约 64 B），不涉及堆分配。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "device_capacity.h"

#define DEVICE_REGISTRY_MAX_DEVICES (TERMINAL_MAX_DEVICES)
#define DEVICE_REGISTRY_ID_LEN      (32)   /*!< 协议：device_id ≤ 32 字节 */
#define DEVICE_REGISTRY_NAME_LEN    (24)
#define DEVICE_REGISTRY_MAC_LEN     (18)   /*!< "aa:bb:cc:dd:ee:ff" + NUL（17+1） */

/* 设备类型编码：与 NVS `dev` 的 ty{i} 一一对应，改动需同步 device_store.c */
#define DEVICE_REG_TYPE_WIN         (0)
#define DEVICE_REG_TYPE_LINUX       (1)
#define DEVICE_REG_TYPE_CLOUD       (2)
#define DEVICE_REG_TYPE_UNKNOWN     (3)

/* 槽位状态：与 NVS 无关，pending 不落盘 */
#define DEVICE_REG_STATE_EMPTY      (0)
#define DEVICE_REG_STATE_ACTIVE     (1)
#define DEVICE_REG_STATE_PENDING    (2)

typedef struct {
    char id[DEVICE_REGISTRY_ID_LEN];     /*!< 协议键，来自主题 */
    char name[DEVICE_REGISTRY_NAME_LEN]; /*!< 中文显示名；空串表示未知设备，UI 直接显示 id */
    char mac[DEVICE_REGISTRY_MAC_LEN];   /*!< B4b：小写冒号分隔；空串 = 老记录还没补录 */
    bool enabled;                        /*!< 运行时启用状态（PATCH 只改这里，不写 NVS） */
    bool enabled_default;                /*!< 上电默认值，来自 device_display.h 的 enabled */
    uint8_t type;                        /*!< DEVICE_REG_TYPE_*，NVS ty{i} */
    uint8_t reg_state;                   /*!< DEVICE_REG_STATE_*，pending 为易失态 */
} device_registry_entry_t;

/**
 * @brief 初始化槽位表与互斥锁
 *
 * NVS `dev` 已 inited → 从 NVS 装载；否则按 device_display.h 预填。
 * 必须在 device_metrics_init() / device_status_init() / device_pending_init() 之前调用。
 */
esp_err_t device_registry_init(void);

/**
 * @brief 查找 device_id 对应的槽位，不存在就分配一个新的
 *
 * @param id      主题里解析出来的 device_id（不要求 NUL 结尾）
 * @param id_len  字节长度
 * @return 槽位号（0..count-1）；id 非法或槽位已满时返回 -1
 *
 * 合法性按协议 §1 校验：只允许 [a-z0-9-]，长度 1..31。
 * 校验通过才分配，所以 hub/v1/devices/a/b/metrics 这种多级主题不会被误收。
 *
 * M1 后新增路径**只认槽位表**：已注册（active 或 pending）的 id 能命中，
 * 表里没有的 id 一律拒绝（DEVICE_DISPLAY_ALLOW_UNKNOWN=0 语义不变）。
 */
int device_registry_slot(const char *id, int id_len);

/**
 * @brief 解析 hub/v1/devices/{device_id}/{suffix} 并返回槽位
 *
 * @param suffix  尾部字面量，"metrics" 或 "status"（不含前导斜杠）
 * @return 槽位号；主题不匹配或 device_id 非法时返回 -1
 *
 * 主题必须**恰好**是这四段：多一段（hub/v1/devices/a/b/metrics）或多一个
 * 字符（…/metricsx）都不会被匹配，避免把结构不对的主题当成指标收下。
 */
int device_registry_slot_from_topic(const char *topic, int topic_len,
                                    const char *suffix);

/** 已分配的槽位数（0 表示还没收到过任何设备的消息） */
int device_registry_count(void);

/** 读一个槽位；下标越界时填零（id 为空串） */
void device_registry_get(int slot, device_registry_entry_t *out);

/**
 * @brief 运行时启用 / 禁用一台设备
 *
 * 只改内存里的 enabled 标志，**绝不写 NVS**：重新上电后回到
 * device_display.h 清单里的默认值。被禁用的槽位不再接收任何帧
 * （HTTP 返回 403 disabled，MQTT 帧直接丢弃），快照保留最后一帧。
 *
 * @return slot 越界或未初始化时返回 ESP_ERR_INVALID_ARG，否则 ESP_OK
 */
esp_err_t device_registry_set_enabled(int slot, bool enabled);

/** 槽位是否启用；越界或空槽返回 false */
bool device_registry_is_enabled(int slot);

/* ------------------------------------------------------------ M1 管理接口 */

/**
 * @brief 返回首个空槽，没有空槽返回 -1
 *
 * 空槽包括「表内被 remove 出来的洞」和「表尾尚未用到的下标」。
 */
int device_registry_slot_free(void);

/**
 * @brief 显式占用槽位（管理员路径，不受 ALLOW_UNKNOWN 门禁）
 *
 * 只做数据写入，不做 token / NVS / pending 判定。槽位已被另一台设备占用时
 * 返回 ESP_ERR_INVALID_STATE；重复写入同一 id 视为幂等更新（刷新名字/类型/状态）。
 *
 * @param mac    小写冒号分隔的 6 段 MAC，或 NULL/空串（老设备没有 MAC）
 * @param state  DEVICE_REG_STATE_ACTIVE 或 DEVICE_REG_STATE_PENDING
 */
esp_err_t device_registry_add(int slot, const char *id, const char *name,
                              const char *mac, uint8_t type, uint8_t state);

/**
 * @brief 补录/改写 MAC（B4b：只改内存，落盘由调用方负责）
 *
 * @param mac  小写冒号分隔的 6 段；传 NULL 或空串表示清空
 * @return 槽位为空 / 越界时 ESP_ERR_INVALID_ARG
 */
esp_err_t device_registry_set_mac(int slot, const char *mac);

/**
 * @brief 按 MAC 找槽位（忽略大小写与分隔符写法）
 *
 * @return 命中的槽位号；没命中 / 参数非法返回 -1
 *
 * 只比较 17 字符的规范串，调用方需先把 MAC 归一成 "aa:bb:..." 小写。
 */
int device_registry_slot_by_mac(const char *mac);

/** 清空该槽（id/name/type/reg_state 归零，enabled 回到 true），并收缩计数 */
esp_err_t device_registry_remove(int slot);

/** pending → active（只改状态，不写 NVS；落盘由调用方负责） */
esp_err_t device_registry_mark_active(int slot);

/** 类型编码 → 对外字符串（windows / linux / cloud / unknown） */
const char *device_registry_type_name(uint8_t type);