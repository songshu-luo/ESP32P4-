/*
 * 设备持久化（M1）
 *
 * 只做一件事：把「当前 active 的槽位表」整表读写到 NVS 的 `dev` 命名空间。
 *   - inited ：u8，迁移哨兵；为 1 表示 dev 就是权威清单，不再用编译期清单回填
 *   - id{i}  ：str，槽位 i 的 device_id
 *   - nm{i}  ：str，槽位 i 的中文显示名
 *   - ty{i}  ：u8，槽位 i 的 type（0=win,1=linux,2=cloud,3=unknown）
 *   - mc{i}  ：str，槽位 i 的 MAC（B4b，17 字符小写冒号分隔；老记录读不到就是空串）
 *
 * 兼容性（B4b）：
 *   - 新固件读老 NVS：`mc{i}` 不存在 → 按空串，不告警、不清表；
 *   - 老固件读新 NVS：多余的 `mc{i}` 被忽略，可双向回退；
 *   - `enabled` 从不入库（D13），`save_all` 也不会顺手把它写进去。
 *
 * 约定：
 *   - **只持久化 active 设备**；pending 是易失态，绝不落盘。
 *   - 本模块不做业务判断（不校验 id、不管槽位冲突），这些都在
 *     device_registry / device_pending 里。
 *   - 写失败只打 WARN 并返回错误，绝不改动调用方的内存态。
 *
 * 依赖方向：本文件只为取长度常量而 include device_registry.h；
 * device_registry.c 反向 include 本文件。两边都是纯头文件声明，没有循环。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "device_registry.h"

/** 单条持久化记录：slot 是它在槽位表里的下标（0..3） */
typedef struct {
    int     slot;
    char    id[DEVICE_REGISTRY_ID_LEN];
    char    name[DEVICE_REGISTRY_NAME_LEN];
    char    mac[DEVICE_REGISTRY_MAC_LEN];   /*!< 空串 = 没录过（老记录） */
    uint8_t type;
} device_store_entry_t;

/** `dev` 命名空间的迁移哨兵是否为 1（NVS 未初始化 / 命名空间不存在都为 false） */
bool device_store_is_inited(void);

/**
 * @brief 读出所有已有 `id{i}` 的槽位
 *
 * @param out  调用方提供的数组
 * @param max  数组容量（按槽位数给即可）
 * @return 读到的条数（0..max）；NVS 打开 / 读取硬错误返回 -1
 *
 * 单条记录读坏（类型不符、超长）只跳过该槽并告警，不算硬错误。
 */
int device_store_load(device_store_entry_t *out, int max);

/**
 * @brief 把整张 active 槽位表覆盖写入 `dev`，并置 `inited=1`
 *
 * 未出现在 entries 里的槽位会被 erase（id/nm/ty/mc），保证删除后重启不复活。
 * 空名字 / unknown 类型 / 空 MAC 照常写入，读回来语义一致。
 */
esp_err_t device_store_save_all(const device_store_entry_t *entries, int count);