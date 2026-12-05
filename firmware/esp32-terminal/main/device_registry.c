/*
 * 设备索引（S2-e / M1）
 *
 * 只负责 device_id → 槽位号的映射，不存任何指标数据。
 * 指标和状态各有一份按槽位排布的数组，两边用同一个下标即代表同一台设备。
 *
 * 为什么不直接把 device_id 当键在 UI 里查：
 *   1. UI 每 500 ms 轮询一次，字符串比较 × 设备数 × 页面数没必要；
 *   2. 卡片布局需要「稳定顺序」，槽位一旦分配就不再变；
 *   3. 监控页上下翻页本质上就是在遍历这个槽位表。
 *
 * 清单来源：NVS `dev`（inited=1 时权威）或编译期文件 device_display.h
 * （首次开机 / 老固件升级上来的兜底）。两者都决定三件事：白名单、显示名、槽位顺序。
 */

#include "device_registry.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_log.h"

#include "device_display.h"
#include "device_store.h"

/* 清单条数必须装得进槽位表：超出时编译期直接报错，不再只是运行时警告 */
_Static_assert(DEVICE_DISPLAY_COUNT <= DEVICE_REGISTRY_MAX_DEVICES,
               "device_display.h 条数超过 TERMINAL_MAX_DEVICES");
_Static_assert(DEVICE_REG_TYPE_UNKNOWN <= UINT8_MAX,
               "type 编码必须是 u8");
_Static_assert(DEVICE_REG_STATE_PENDING <= UINT8_MAX,
               "reg_state 编码必须是 u8");
/* NVS `dev` 的 ty 只能存 u8；类型枚举超过 255 时编译期直接报错 */
_Static_assert(TERMINAL_MAX_DEVICES <= 10, "NVS 键 id{i} 的 8 字节缓冲按个位数槽位设计");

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

/** 把槽位当成「未使用」：id 清空即空槽，enabled 回到 true 便于复用 */
static void slot_clear(device_registry_entry_t *e)
{
    memset(e, 0, sizeof(*e));
    e->enabled = true;
    e->enabled_default = true;
    e->reg_state = DEVICE_REG_STATE_EMPTY;
    e->type = DEVICE_REG_TYPE_UNKNOWN;
}

/** 收缩表尾：remove 掉的槽位若在尾部，count 要跟着减，否则 UI 会画出空卡 */
static void count_shrink(void)
{
    while (s_count > 0 && s_slots[s_count - 1].id[0] == '\0') {
        s_count--;
    }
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
            /* 槽位表即白名单：M1 之后新设备必须先经 POST /api/v1/devices
             * 占槽，未登记的 id 一律拒，也不占槽位。 */
            xSemaphoreGive(s_lock);
            ESP_LOGD(TAG, "device '%.*s' rejected: not in registry", id_len, id);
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
        slot_clear(&s_slots[slot]);
        memcpy(s_slots[slot].id, id, (size_t)id_len);
        s_slots[slot].id[id_len] = '\0';
        s_slots[slot].name[0] = '\0';   /* 空 = 未登记，UI 显示 id */
        /* 运行时动态分配的槽位没有清单默认值，按启用处理 */
        s_slots[slot].enabled = true;
        s_slots[slot].enabled_default = true;
        s_slots[slot].reg_state = DEVICE_REG_STATE_ACTIVE;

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
    if (slot < s_count && s_slots[slot].id[0] != '\0') {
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
    const bool enabled = (slot < s_count) && (s_slots[slot].id[0] != '\0') &&
                         s_slots[slot].enabled;
    xSemaphoreGive(s_lock);
    return enabled;
}

/* ------------------------------------------------------------ M1 管理接口 */

int device_registry_slot_free(void)
{
    if (!s_initialized || s_lock == NULL ||
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return -1;
    }

    int free_slot = -1;
    /* 先找表内的洞（remove 过），再找表尾，保证槽位复用从低到高 */
    for (int i = 0; i < s_count; i++) {
        if (s_slots[i].id[0] == '\0') {
            free_slot = i;
            break;
        }
    }
    if (free_slot < 0 && s_count < DEVICE_REGISTRY_MAX_DEVICES) {
        free_slot = s_count;
    }

    xSemaphoreGive(s_lock);
    return free_slot;
}

esp_err_t device_registry_add(int slot, const char *id, const char *name,
                              const char *mac, uint8_t type, uint8_t state)
{
    if (!s_initialized || id == NULL || s_lock == NULL ||
        slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!id_is_valid(id, (int)strlen(id))) {
        return ESP_ERR_INVALID_ARG;
    }
    if (state != DEVICE_REG_STATE_ACTIVE && state != DEVICE_REG_STATE_PENDING) {
        return ESP_ERR_INVALID_ARG;
    }
    /* mac 只接受「空」或「17 字符规范串」，避免把半截值写进 NVS */
    if (mac != NULL && mac[0] != '\0' &&
        strlen(mac) != DEVICE_REGISTRY_MAC_LEN - 1) {
        return ESP_ERR_INVALID_ARG;
    }
    if (type > DEVICE_REG_TYPE_UNKNOWN) {
        type = DEVICE_REG_TYPE_UNKNOWN;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    /* 槽位已被**另一台**设备占用：不能覆盖，交给调用方换个槽 */
    if (slot < s_count && s_slots[slot].id[0] != '\0' &&
        strcmp(s_slots[slot].id, id) != 0) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }

    /* 同一 id 不能同时出现在两个槽位（避免 ingest 命中的是旧槽） */
    for (int i = 0; i < s_count; i++) {
        if (i != slot && strcmp(s_slots[i].id, id) == 0) {
            xSemaphoreGive(s_lock);
            return ESP_ERR_INVALID_STATE;
        }
    }

    slot_clear(&s_slots[slot]);
    snprintf(s_slots[slot].id, sizeof(s_slots[slot].id), "%s", id);
    snprintf(s_slots[slot].name, sizeof(s_slots[slot].name), "%s",
             name != NULL ? name : "");
    snprintf(s_slots[slot].mac, sizeof(s_slots[slot].mac), "%s",
             mac != NULL ? mac : "");
    s_slots[slot].type = type;
    s_slots[slot].reg_state = state;
    s_slots[slot].enabled = true;
    s_slots[slot].enabled_default = true;
    if (slot >= s_count) {
        s_count = slot + 1;
    }

    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "slot %d add '%s' (%s, type %u, state %u, mac=%s)", slot, id,
             name != NULL && name[0] ? name : "未命名", (unsigned)type,
             (unsigned)state,
             mac != NULL && mac[0] ? mac : "-");
    return ESP_OK;
}

esp_err_t device_registry_set_mac(int slot, const char *mac)
{
    if (!s_initialized || s_lock == NULL ||
        slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES) {
        return ESP_ERR_INVALID_ARG;
    }
    if (mac != NULL && mac[0] != '\0' &&
        strlen(mac) != DEVICE_REGISTRY_MAC_LEN - 1) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (slot >= s_count || s_slots[slot].id[0] == '\0') {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(s_slots[slot].mac, sizeof(s_slots[slot].mac), "%s",
             mac != NULL ? mac : "");
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

int device_registry_slot_by_mac(const char *mac)
{
    if (!s_initialized || s_lock == NULL || mac == NULL || mac[0] == '\0' ||
        strlen(mac) != DEVICE_REGISTRY_MAC_LEN - 1) {
        return -1;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return -1;
    }
    int slot = -1;
    for (int i = 0; i < s_count; i++) {
        if (s_slots[i].id[0] != '\0' && s_slots[i].mac[0] != '\0' &&
            strcmp(s_slots[i].mac, mac) == 0) {
            slot = i;
            break;
        }
    }
    xSemaphoreGive(s_lock);
    return slot;
}

esp_err_t device_registry_remove(int slot)
{
    if (!s_initialized || s_lock == NULL ||
        slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (slot >= s_count || s_slots[slot].id[0] == '\0') {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }

    char id[DEVICE_REGISTRY_ID_LEN];
    snprintf(id, sizeof(id), "%s", s_slots[slot].id);
    slot_clear(&s_slots[slot]);
    count_shrink();

    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "slot %d remove '%s'", slot, id);
    return ESP_OK;
}

esp_err_t device_registry_mark_active(int slot)
{
    if (!s_initialized || s_lock == NULL ||
        slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (slot >= s_count || s_slots[slot].id[0] == '\0') {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
    s_slots[slot].reg_state = DEVICE_REG_STATE_ACTIVE;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

const char *device_registry_type_name(uint8_t type)
{
    switch (type) {
    case DEVICE_REG_TYPE_WIN:   return "windows";
    case DEVICE_REG_TYPE_LINUX: return "linux";
    case DEVICE_REG_TYPE_CLOUD: return "cloud";
    default:                    return "unknown";
    }
}

/* ------------------------------------------------------------ 初始化 */

/**
 * 把编译期清单填进槽位表。
 *
 * type 映射是锁定的（M1 D02）：windows-main=win / taishan-3m=linux /
 * cloud-main=cloud / 其它=unknown。这里按 id 前缀判断，避免为一个字段
 * 去改 Esp32Studio 生成的 device_display.h。
 */
static uint8_t default_type_for_id(const char *id)
{
    if (id == NULL) {
        return DEVICE_REG_TYPE_UNKNOWN;
    }
    if (strcmp(id, "windows-main") == 0) {
        return DEVICE_REG_TYPE_WIN;
    }
    if (strcmp(id, "taishan-3m") == 0) {
        return DEVICE_REG_TYPE_LINUX;
    }
    if (strcmp(id, "cloud-main") == 0) {
        return DEVICE_REG_TYPE_CLOUD;
    }
    return DEVICE_REG_TYPE_UNKNOWN;
}

static void load_from_display_list(void)
{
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
        slot_clear(&s_slots[s_count]);
        snprintf(s_slots[s_count].id, sizeof(s_slots[s_count].id),
                 "%s", entry->id);
        snprintf(s_slots[s_count].name, sizeof(s_slots[s_count].name),
                 "%s", entry->name ? entry->name : "");
        /* 运行时启用标志：上电时与清单一致，PATCH 只改 enabled，不写 NVS，
         * 所以重新上电一定回到清单默认值。 */
        s_slots[s_count].enabled = (entry->enabled != 0);
        s_slots[s_count].enabled_default = s_slots[s_count].enabled;
        s_slots[s_count].type = default_type_for_id(entry->id);
        s_slots[s_count].reg_state = DEVICE_REG_STATE_ACTIVE;
        ESP_LOGI(TAG, "slot %d = '%s' (%s, type %u, from display list)",
                 s_count, s_slots[s_count].id,
                 s_slots[s_count].name[0] ? s_slots[s_count].name : "未登记",
                 (unsigned)s_slots[s_count].type);
        s_count++;
    }
}

/** 从 NVS `dev` 装载；NVS 为准，即使 0 台也不回退清单（M1 D02） */
static void load_from_nvs(void)
{
    device_store_entry_t entries[DEVICE_REGISTRY_MAX_DEVICES];
    const int n = device_store_load(entries, DEVICE_REGISTRY_MAX_DEVICES);
    if (n < 0) {
        /* inited=1 时 NVS 是权威清单，读失败也**绝不**回填编译期清单：
         * 回填会让已经 DELETE 掉的设备复活，还会在这次开机后的第一次
         * save_all 里把老清单写回 NVS（覆盖掉真实数据）。这里保持空表，
         * 只用 ERROR 告诉现场「持久化层坏了」。 */
        ESP_LOGE(TAG, "device store is authoritative but load failed; "
                      "registry left empty (no display-list fallback)");
        return;
    }

    for (int i = 0; i < n; i++) {
        const int slot = entries[i].slot;
        if (slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES) {
            continue;
        }
        if (!id_is_valid(entries[i].id, (int)strlen(entries[i].id))) {
            ESP_LOGW(TAG, "slot %d stored id is invalid, skipped", slot);
            continue;
        }
        slot_clear(&s_slots[slot]);
        snprintf(s_slots[slot].id, sizeof(s_slots[slot].id), "%s", entries[i].id);
        snprintf(s_slots[slot].name, sizeof(s_slots[slot].name), "%s",
                 entries[i].name);
        snprintf(s_slots[slot].mac, sizeof(s_slots[slot].mac), "%s",
                 entries[i].mac);
        s_slots[slot].type = entries[i].type;
        s_slots[slot].reg_state = DEVICE_REG_STATE_ACTIVE;
        s_slots[slot].enabled = true;
        s_slots[slot].enabled_default = true;
        if (slot >= s_count) {
            s_count = slot + 1;
        }
        ESP_LOGI(TAG, "slot %d = '%s' (%s, type %u, mac=%s, from nvs)", slot,
                 s_slots[slot].id,
                 s_slots[slot].name[0] ? s_slots[slot].name : "未登记",
                 (unsigned)s_slots[slot].type,
                 s_slots[slot].mac[0] ? s_slots[slot].mac : "-");
    }
}

esp_err_t device_registry_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    /* 先判迁移哨兵再拿锁：NVS 读会花几百微秒到几毫秒，不需要占着槽位锁。 */
    const bool from_nvs = device_store_is_inited();

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        memset(s_slots, 0, sizeof(s_slots));
        s_count = 0;

        if (from_nvs) {
            /* inited=1：NVS 是权威清单。哪怕 0 台也以它为准，
             * 绝不回填编译期清单（否则 DELETE 掉的设备重启会复活）。 */
            load_from_nvs();
            ESP_LOGI(TAG, "registry source: nvs (%d slot(s))", s_count);
        } else {
            load_from_display_list();
            ESP_LOGI(TAG, "registry source: display list (%d slot(s))", s_count);
        }

        xSemaphoreGive(s_lock);
    }
    s_initialized = true;
    return ESP_OK;
}