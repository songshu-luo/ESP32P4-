/*
 * 设备持久化（M1）
 *
 * 读写 NVS `dev` 命名空间，语义与对外契约见 device_store.h。
 *
 * 失败处理沿用项目既有风格（settings_store.c）：nvs 初始化 / 打开 / 写入
 * 失败只打 WARN 并返回错误，不擦分区、不 abort，由调用方决定回滚。
 * 唯一例外是「命名空间/键不存在」——那是首次开机或空表的正常情况。
 */

#include "device_store.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "nvs.h"
#include "nvs_flash.h"

#include "device_capacity.h"

static const char *TAG = "dev_store";

#define DEV_NAMESPACE   "dev"
#define DEV_KEY_INITED  "inited"

/* 键名最长 "id3"/"nm3"/"ty3"/"mc3"，8 字节足够 */
#define DEV_KEY_LEN     (8)

/* ty 是 u8，值域 0..3；读回越界按 unknown 处理，不让坏数据污染显示 */
#define DEV_TYPE_MAX    (3)

/* 一次 save_all / load 会连续访问 NVS 十几个键，用一把锁串行化，
 * 避免两个 HTTP 请求同时改表时把半张表写进 flash。 */
static SemaphoreHandle_t s_lock;

static bool lock_take(TickType_t ticks)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return false;
        }
    }
    return xSemaphoreTake(s_lock, ticks) == pdTRUE;
}

static void lock_give(void)
{
    xSemaphoreGive(s_lock);
}

/** 惰性初始化 NVS（幂等）；device_auth_init() 之后调用时直接返回 ESP_OK */
static bool ensure_nvs(void)
{
    const esp_err_t err = nvs_flash_init();
    if (err == ESP_OK) {
        return true;
    }
    /* NO_FREE_PAGES / NEW_VERSION_FOUND 的擦除策略属于 device_auth，
     * 这里只退化成本次读写失败，绝不替它擦分区（会连 token 一起丢掉）。 */
    ESP_LOGW(TAG, "nvs init failed: %s", esp_err_to_name(err));
    return false;
}

static void slot_key(char *buf, size_t len, const char *prefix, int slot)
{
    snprintf(buf, len, "%s%d", prefix, slot);
}

bool device_store_is_inited(void)
{
    if (!ensure_nvs()) {
        return false;
    }

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(DEV_NAMESPACE, NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        /* 命名空间还没建过 = 首次开机，正常情况，不用告警 */
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "open '" DEV_NAMESPACE "' failed: %s", esp_err_to_name(err));
        }
        return false;
    }

    uint8_t inited = 0;
    err = nvs_get_u8(nvs, DEV_KEY_INITED, &inited);
    nvs_close(nvs);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return false;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "read inited failed: %s", esp_err_to_name(err));
        return false;
    }
    return inited == 1;
}

int device_store_load(device_store_entry_t *out, int max)
{
    if (out == NULL || max <= 0) {
        return 0;
    }
    if (!ensure_nvs()) {
        return -1;
    }
    if (!lock_take(pdMS_TO_TICKS(200))) {
        return -1;
    }

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(DEV_NAMESPACE, NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        lock_give();
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "open '" DEV_NAMESPACE "' failed: %s", esp_err_to_name(err));
            return -1;
        }
        return 0;   /* 命名空间不存在 = 空表 */
    }

    int count = 0;
    for (int slot = 0; slot < TERMINAL_MAX_DEVICES && count < max; slot++) {
        char key[DEV_KEY_LEN];
        char id[DEVICE_REGISTRY_ID_LEN];
        size_t id_len = sizeof(id);

        slot_key(key, sizeof(key), "id", slot);
        id[0] = '\0';
        err = nvs_get_str(nvs, key, id, &id_len);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            continue;   /* 这个槽位没有 active 设备 */
        }
        if (err != ESP_OK) {
            /* 类型不符 / 超长：跳过该槽，但不把整张表判成读失败 */
            ESP_LOGW(TAG, "slot %d id read failed: %s", slot, esp_err_to_name(err));
            continue;
        }
        if (id[0] == '\0') {
            continue;
        }

        device_store_entry_t *dst = &out[count];
        memset(dst, 0, sizeof(*dst));
        dst->slot = slot;
        snprintf(dst->id, sizeof(dst->id), "%s", id);

        slot_key(key, sizeof(key), "nm", slot);
        size_t nm_len = sizeof(dst->name);
        if (nvs_get_str(nvs, key, dst->name, &nm_len) != ESP_OK) {
            dst->name[0] = '\0';   /* 名字缺失不算错误，UI 回落到 id */
        }

        slot_key(key, sizeof(key), "ty", slot);
        uint8_t type = DEV_TYPE_MAX;
        if (nvs_get_u8(nvs, key, &type) != ESP_OK || type > DEV_TYPE_MAX) {
            type = DEV_TYPE_MAX;
        }
        dst->type = type;

        /* B4b：mc 是新增键，老记录读不到属正常情况，清空不告警 */
        slot_key(key, sizeof(key), "mc", slot);
        size_t mac_len = sizeof(dst->mac);
        if (nvs_get_str(nvs, key, dst->mac, &mac_len) != ESP_OK) {
            dst->mac[0] = '\0';
        }

        ESP_LOGI(TAG, "loaded slot %d = '%s' (%s, type %u, mac=%s)", slot,
                 dst->id, dst->name[0] ? dst->name : "未命名", (unsigned)dst->type,
                 dst->mac[0] ? dst->mac : "-");
        count++;
    }

    nvs_close(nvs);
    lock_give();
    return count;
}

esp_err_t device_store_save_all(const device_store_entry_t *entries, int count)
{
    if (entries == NULL && count > 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!ensure_nvs()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!lock_take(pdMS_TO_TICKS(500))) {
        return ESP_ERR_TIMEOUT;
    }

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(DEV_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        lock_give();
        ESP_LOGW(TAG, "open '" DEV_NAMESPACE "' for write failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    /* 整表覆盖：先写本次存在的槽位，再把不在表里的槽位键擦掉。
     * 不擦的话 DELETE 之后重启会把旧设备读回来（M1 验收第 4 条）。 */
    for (int slot = 0; slot < TERMINAL_MAX_DEVICES; slot++) {
        const device_store_entry_t *e = NULL;
        for (int i = 0; i < count; i++) {
            if (entries[i].slot == slot) {
                e = &entries[i];
                break;
            }
        }

        char key[DEV_KEY_LEN];
        if (e == NULL) {
            slot_key(key, sizeof(key), "id", slot);
            (void)nvs_erase_key(nvs, key);
            slot_key(key, sizeof(key), "nm", slot);
            (void)nvs_erase_key(nvs, key);
            slot_key(key, sizeof(key), "ty", slot);
            (void)nvs_erase_key(nvs, key);
            slot_key(key, sizeof(key), "mc", slot);
            (void)nvs_erase_key(nvs, key);
            continue;
        }

        slot_key(key, sizeof(key), "id", slot);
        err = nvs_set_str(nvs, key, e->id);
        if (err == ESP_OK) {
            slot_key(key, sizeof(key), "nm", slot);
            err = nvs_set_str(nvs, key, e->name);
        }
        if (err == ESP_OK) {
            slot_key(key, sizeof(key), "ty", slot);
            err = nvs_set_u8(nvs, key, e->type);
        }
        if (err == ESP_OK && e->mac[0] != '\0') {
            slot_key(key, sizeof(key), "mc", slot);
            err = nvs_set_str(nvs, key, e->mac);
        } else if (err == ESP_OK) {
            /* 没 MAC 就确保旧值不残留（补录前后语义一致） */
            slot_key(key, sizeof(key), "mc", slot);
            (void)nvs_erase_key(nvs, key);
        }
        if (err != ESP_OK) {
            /* 半张表不提交；已写入的键在下次成功 save 时会被覆盖 */
            ESP_LOGW(TAG, "slot %d write failed: %s", slot, esp_err_to_name(err));
            nvs_close(nvs);
            lock_give();
            return err;
        }
    }

    err = nvs_set_u8(nvs, DEV_KEY_INITED, 1);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    lock_give();

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "save failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "saved %d active slot(s) to '" DEV_NAMESPACE "'", count);
    return ESP_OK;
}