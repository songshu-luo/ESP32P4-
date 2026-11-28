/*
 * 设备索引（S2-e）
 *
 * 只负责 device_id → 槽位号的映射，不存任何指标数据。
 * 指标和状态各有一份按槽位排布的数组，两边用同一个下标即代表同一台设备。
 *
 * 为什么不直接把 device_id 当键在 UI 里查：
 *   1. UI 每 500 ms 轮询一次，字符串比较 × 设备数 × 页面数没必要；
 *   2. 卡片布局需要「稳定顺序」，槽位一旦分配就不再变；
 *   3. 监控页上下翻页本质上就是在遍历这个槽位表。
 *
 * 设备清单来自编译期文件 device_display.h（APP 生成、工厂默认值兜底），
 * 它同时决定三件事：白名单、中文显示名、槽位顺序。
 */

#include "device_registry.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_log.h"

#include "device_display.h"

/* 清单条数必须装得进槽位表：超出时编译期直接报错，不再只是运行时警告 */
_Static_assert(DEVICE_DISPLAY_COUNT <= DEVICE_REGISTRY_MAX_DEVICES,
               "device_display.h 条数超过 TERMINAL_MAX_DEVICES");

static const char *TAG = "dev_reg";

static SemaphoreHandle_t s_lock;
static device_registry_entry_t s_slots[DEVICE_REGISTRY_MAX_DEVICES];
static int  s_count;
static bool s_initialized;

/* ------------------------------------------------------------ 校验 */

/** 协议 §1：device_id 只允许 [a-z0-9-]，长度 1..31 */
static bool id_is_valid(const char *id, int len)
{
    if (len <= 0 || len >= DEVICE_REGISTRY_ID_LEN) {
        return false;
    }
    for (int i = 0; i < len; i++) {
        const char c = id[i];
        const bool ok = (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------ 对外接口 */

int device_registry_slot(const char *id, int id_len)
{
    if (!s_initialized || id == NULL || !id_is_valid(id, id_len)) {
        return -1;
    }
    if (s_lock == NULL || xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return -1;
    }

    int slot = -1;
    for (int i = 0; i < s_count; i++) {
        if ((int)strlen(s_slots[i].id) == id_len &&
            memcmp(s_slots[i].id, id, (size_t)id_len) == 0) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        if (DEVICE_DISPLAY_ALLOW_UNKNOWN == 0) {
            /* 清单即白名单：没登记的设备不上屏，也不占槽位。 */
            xSemaphoreGive(s_lock);
            ESP_LOGD(TAG, "device '%.*s' rejected by display list", id_len, id);
            return -1;
        }

        if (s_count >= DEVICE_REGISTRY_MAX_DEVICES) {
            xSemaphoreGive(s_lock);
            /* 槽位满了只告警不崩溃：多出来的设备不上屏，已有设备照常刷新。
             * 真要接第 5 台，改 DEVICE_REGISTRY_MAX_DEVICES 并重排总览页布局。 */
            ESP_LOGW(TAG, "registry full (%d), device '%.*s' ignored",
                     DEVICE_REGISTRY_MAX_DEVICES, id_len, id);
            return -1;
        }
        slot = s_count++;
        memcpy(s_slots[slot].id, id, (size_t)id_len);
        s_slots[slot].id[id_len] = '\0';
        s_slots[slot].name[0] = '\0';   /* 空 = 未登记，UI 显示 id */
        /* 运行时动态分配的槽位没有清单默认值，按启用处理 */
        s_slots[slot].enabled = true;
        s_slots[slot].enabled_default = true;

        ESP_LOGI(TAG, "slot %d = '%s' (%s)", slot, s_slots[slot].id,
                 s_slots[slot].name[0] ? s_slots[slot].name : "未登记");
    }

    xSemaphoreGive(s_lock);
    return slot;
}

int device_registry_slot_from_topic(const char *topic, int topic_len,
                                    const char *suffix)
{
    static const char PREFIX[] = "hub/v1/devices/";
    const int prefix_len = (int)sizeof(PREFIX) - 1;

    if (topic == NULL || suffix == NULL || topic_len <= 0) {
        return -1;
    }
    if (topic_len < prefix_len ||
        memcmp(topic, PREFIX, (size_t)prefix_len) != 0) {
        return -1;
    }

    const int suffix_len = (int)strlen(suffix);
    const int id_len = topic_len - prefix_len - 1 - suffix_len;   /* -1 = 中间的 '/' */
    if (id_len <= 0 || topic[prefix_len + id_len] != '/' ||
        memcmp(topic + prefix_len + id_len + 1, suffix, (size_t)suffix_len) != 0) {
        return -1;
    }
    return device_registry_slot(topic + prefix_len, id_len);
}

int device_registry_count(void)
{
    if (s_lock == NULL || xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return 0;
    }
    const int n = s_count;
    xSemaphoreGive(s_lock);
    return n;
}

void device_registry_get(int slot, device_registry_entry_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (slot < 0 || s_lock == NULL ||
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    if (slot < s_count) {
        *out = s_slots[slot];
    }
    xSemaphoreGive(s_lock);
}

esp_err_t device_registry_set_enabled(int slot, bool enabled)
{
    if (!s_initialized || s_lock == NULL ||
        slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    /* 只改内存，绝不写 NVS：D17 要求运行时启停不落 flash。 */
    if (slot < s_count) {
        s_slots[slot].enabled = enabled;
    } else {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

bool device_registry_is_enabled(int slot)
{
    if (!s_initialized || s_lock == NULL ||
        slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES) {
        return false;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return false;
    }
    const bool enabled = (slot < s_count) && s_slots[slot].enabled;
    xSemaphoreGive(s_lock);
    return enabled;
}

esp_err_t device_registry_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        memset(s_slots, 0, sizeof(s_slots));
        s_count = 0;

        int enabled_count = 0;
        for (int i = 0; i < DEVICE_DISPLAY_COUNT; i++) {
            if (DEVICE_DISPLAY[i].enabled != 0 && DEVICE_DISPLAY[i].id != NULL) {
                enabled_count++;
            }
        }
        if (enabled_count > DEVICE_REGISTRY_MAX_DEVICES) {
            ESP_LOGW(TAG, "display list has %d enabled entries, only first %d used",
                     enabled_count, DEVICE_REGISTRY_MAX_DEVICES);
        }

        /* 按清单顺序预填槽位：即使一台设备都没上线也保留空位，
         * 总览页会画出「未接入设备」的空卡，监控页翻页也能翻到它。 */
        for (int i = 0; i < DEVICE_DISPLAY_COUNT && s_count < DEVICE_REGISTRY_MAX_DEVICES; i++) {
            const device_display_entry_t *entry = &DEVICE_DISPLAY[i];
            if (entry->enabled == 0 || entry->id == NULL) {
                continue;
            }
            snprintf(s_slots[s_count].id, sizeof(s_slots[s_count].id),
                     "%s", entry->id);
            snprintf(s_slots[s_count].name, sizeof(s_slots[s_count].name),
                     "%s", entry->name ? entry->name : "");
            /* 运行时启用标志：上电时与清单一致，PATCH 只改 enabled，不写 NVS，
             * 所以重新上电一定回到清单默认值。 */
            s_slots[s_count].enabled = (entry->enabled != 0);
            s_slots[s_count].enabled_default = s_slots[s_count].enabled;
            ESP_LOGI(TAG, "slot %d = '%s' (%s)", s_count, s_slots[s_count].id,
                     s_slots[s_count].name[0] ? s_slots[s_count].name : "未登记");
            s_count++;
        }

        xSemaphoreGive(s_lock);
    }
    s_initialized = true;
    return ESP_OK;
}