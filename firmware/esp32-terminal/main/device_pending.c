/*
 * 待确认的新设备（M1）
 *
 * 语义与对外契约见 device_pending.h。这里只放实现，几个关键点：
 *
 *   1. token 用 esp_random() 生成 16 字节 → 32 小写 hex。esp_random() 在
 *      射频关闭时仍可用（P4 的硬件 RNG），够用于一次性接入凭据。
 *   2. 落盘顺序：registry.mark_active → auth.set_token → store.save_all。
 *      任一步失败就整条回滚成 reject，绝不留「表里有、token 没有」的半套。
 *   3. save_all 写的是**当前整张 active 表**（含现网默认 3 台），这样第一次
 *      确认或删除之后，NVS 就是完整清单，重启不会丢老设备（M1 风险 R1）。
 *   4. 锁只保护内存态；NVS 写入放到锁外，避免 HTTP handler 与 LVGL 回调
 *      在 flash 操作上互相等待几十毫秒。
 */

#include "device_pending.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"

#include "nvs.h"

#include "device_auth.h"
#include "device_registry.h"
#include "device_store.h"

static const char *TAG = "dev_pending";

#define PENDING_NAMESPACE   "set"
#define PENDING_KEY_CONFIRM "confirm"

#define PENDING_TOKEN_LEN   (32)   /* 32 个十六进制字符 */

typedef struct {
    bool    active;
    int     slot;
    char    id[DEVICE_REGISTRY_ID_LEN];
    char    name[DEVICE_REGISTRY_NAME_LEN];
    uint8_t type;
    char    token[PENDING_TOKEN_LEN + 1];
    int64_t deadline_ms;
} pending_t;

static SemaphoreHandle_t s_lock;
static pending_t         s_pending;

/* 确认流程进行中：防止「屏幕点允许」与「POST 自动接入」同时落盘。
 * 只保护 confirm 这一段，不保护 begin/reject。 */
static bool              s_confirming;

/* confirm 开关的内存缓存：-1 = 还没读过 NVS */
static int s_require_confirm = -1;

/* ------------------------------------------------------------ 小工具 */

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static bool lock_take(TickType_t ticks)
{
    if (s_lock == NULL) {
        return false;
    }
    return xSemaphoreTake(s_lock, ticks) == pdTRUE;
}

static void lock_give(void)
{
    xSemaphoreGive(s_lock);
}

/** 16 字节随机数 → 32 个小写 hex，NUL 结尾 */
static void random_token_hex(char out[PENDING_TOKEN_LEN + 1])
{
    static const char HEX[] = "0123456789abcdef";
    uint8_t raw[PENDING_TOKEN_LEN / 2];
    esp_fill_random(raw, sizeof(raw));
    for (int i = 0; i < (int)sizeof(raw); i++) {
        out[i * 2]     = HEX[raw[i] >> 4];
        out[i * 2 + 1] = HEX[raw[i] & 0x0f];
    }
    out[PENDING_TOKEN_LEN] = '\0';
}

static void pending_clear_locked(void)
{
    memset(&s_pending, 0, sizeof(s_pending));
    s_pending.slot = -1;
}

/**
 * 把整张 active 表抄成 device_store_entry_t[] 并落盘。
 *
 * 只收 reg_state==active 且 id 非空的槽位：pending 不落盘（M1 D01）。
 * active 计数为 0 时也会写（inited=1 + 擦掉所有键），这是「删空」的正确语义。
 */
static esp_err_t persist_active_table(void)
{
    device_store_entry_t entries[DEVICE_REGISTRY_MAX_DEVICES];
    memset(entries, 0, sizeof(entries));   /* B4b：结构体加了 mac，必须先清零再挑字段 */
    int count = 0;

    for (int slot = 0; slot < DEVICE_REGISTRY_MAX_DEVICES; slot++) {
        device_registry_entry_t e;
        device_registry_get(slot, &e);
        if (e.id[0] == '\0' || e.reg_state != DEVICE_REG_STATE_ACTIVE) {
            continue;
        }
        entries[count].slot = slot;
        snprintf(entries[count].id, sizeof(entries[count].id), "%s", e.id);
        snprintf(entries[count].name, sizeof(entries[count].name), "%s", e.name);
        snprintf(entries[count].mac, sizeof(entries[count].mac), "%s", e.mac);
        entries[count].type = e.type;
        count++;
    }

    const esp_err_t err = device_store_save_all(entries, count);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "persist %d active slot(s) failed: %s", count,
                 esp_err_to_name(err));
    }
    return err;
}

esp_err_t device_pending_persist_active_table(void)
{
    return persist_active_table();
}

/* ------------------------------------------------------------ 生命周期 */

esp_err_t device_pending_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (lock_take(pdMS_TO_TICKS(100))) {
        pending_clear_locked();
        lock_give();
    }
    ESP_LOGI(TAG, "pending ready (require_confirm=%d, default 1)",
             (int)device_pending_require_confirm());
    return ESP_OK;
}

esp_err_t device_pending_begin(int slot, const char *id, const char *name,
                               uint8_t type)
{
    if (s_lock == NULL || id == NULL || id[0] == '\0' ||
        slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES) {
        return ESP_ERR_INVALID_ARG;
    }
    if (lock_take(pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    /* 同一个槽位 + 同一个 id 已经在 pending：复用原 token，只续期 */
    const bool same = s_pending.active && s_pending.slot == slot &&
                      strcmp(s_pending.id, id) == 0;
    if (s_pending.active && !same) {
        lock_give();
        ESP_LOGW(TAG, "another pending in progress (slot %d '%s')",
                 s_pending.slot, s_pending.id);
        return ESP_ERR_INVALID_STATE;
    }

    if (!same) {
        pending_clear_locked();
        s_pending.active = true;
        s_pending.slot = slot;
        snprintf(s_pending.id, sizeof(s_pending.id), "%s", id);
        snprintf(s_pending.name, sizeof(s_pending.name), "%s",
                 name != NULL ? name : "");
        s_pending.type = type;
        random_token_hex(s_pending.token);
    } else {
        /* 名字 / 类型允许随重试更新，token 保持不变 */
        snprintf(s_pending.name, sizeof(s_pending.name), "%s",
                 name != NULL ? name : "");
        s_pending.type = type;
    }
    s_pending.deadline_ms = now_ms() + DEVICE_PENDING_TTL_MS;

    lock_give();

    ESP_LOGI(TAG, "pending slot %d '%s' (%s), ttl %d s%s", slot, id,
             device_registry_type_name(type), DEVICE_PENDING_TTL_MS / 1000,
             same ? " (refreshed)" : "");
    return ESP_OK;
}

void device_pending_token(char out[33])
{
    if (out == NULL) {
        return;
    }
    out[0] = '\0';
    if (s_lock == NULL || lock_take(pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    if (s_pending.active) {
        memcpy(out, s_pending.token, PENDING_TOKEN_LEN + 1);
    }
    lock_give();
}

bool device_pending_get(char *id, size_t id_len,
                        char *type_str, size_t type_len)
{
    if (id == NULL || type_str == NULL || id_len == 0 || type_len == 0) {
        return false;
    }
    id[0] = '\0';
    type_str[0] = '\0';
    if (s_lock == NULL || lock_take(pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    const bool active = s_pending.active;
    if (active) {
        snprintf(id, id_len, "%s", s_pending.id);
        snprintf(type_str, type_len, "%s",
                 device_registry_type_name(s_pending.type));
    }
    lock_give();
    return active;
}

bool device_pending_active(void)
{
    if (s_lock == NULL || lock_take(pdMS_TO_TICKS(50)) != pdTRUE) {
        return false;
    }
    const bool active = s_pending.active;
    lock_give();
    return active;
}

int device_pending_slot(void)
{
    if (s_lock == NULL || lock_take(pdMS_TO_TICKS(50)) != pdTRUE) {
        return -1;
    }
    const int slot = s_pending.active ? s_pending.slot : -1;
    lock_give();
    return slot;
}

/**
 * 释放 pending。**NVS 清理与 registry.remove 都在锁外做**：两者都可能
 * 耗时（flash 写、mutex 等待），持锁调用容易和 HTTP handler 形成长等待。
 * 先把内存态摘出来，清空 s_pending，再执行副作用。
 */
void device_pending_reject(void)
{
    if (s_lock == NULL) {
        return;
    }

    int  slot = -1;
    char id[DEVICE_REGISTRY_ID_LEN];
    id[0] = '\0';

    if (lock_take(pdMS_TO_TICKS(200)) != pdTRUE) {
        return;
    }
    if (!s_pending.active) {
        lock_give();
        return;
    }
    slot = s_pending.slot;
    snprintf(id, sizeof(id), "%s", s_pending.id);
    pending_clear_locked();
    s_confirming = false;
    lock_give();

    if (slot >= 0) {
        (void)device_registry_remove(slot);
        (void)device_auth_clear_device_token(slot);
    }
    ESP_LOGW(TAG, "pending '%s' (slot %d) rejected", id, slot);
}

esp_err_t device_pending_confirm(void)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (lock_take(pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (!s_pending.active || s_confirming) {
        lock_give();
        return ESP_ERR_INVALID_STATE;
    }
    s_confirming = true;
    const int   slot = s_pending.slot;
    const uint8_t type = s_pending.type;
    char id[DEVICE_REGISTRY_ID_LEN];
    char token[PENDING_TOKEN_LEN + 1];
    snprintf(id, sizeof(id), "%s", s_pending.id);
    memcpy(token, s_pending.token, sizeof(token));
    lock_give();

    /* 1) 槽位转 active */
    esp_err_t err = device_registry_mark_active(slot);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "confirm '%s': mark_active failed: %s", id,
                 esp_err_to_name(err));
        device_pending_reject();
        return err;
    }

    /* 2) token 落 `auth` */
    err = device_auth_set_device_token(slot, token);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "confirm '%s': set token failed: %s", id,
                 esp_err_to_name(err));
        device_pending_reject();
        return err;
    }

    /* 3) 整表落 `dev`（含现网默认设备，R1） */
    err = persist_active_table();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "confirm '%s': persist failed: %s", id,
                 esp_err_to_name(err));
        /* 回滚：token 与槽位一起作废，避免「重启后设备消失但 token 还在」的
         * 半套状态。save_all 失败本身不改内存表，这里只需清掉刚写的两项。 */
        device_pending_reject();
        return err;
    }

    /* 收尾必须成功：s_confirming / active 留一半会让后续 POST 永远 409。
     * 锁持有者只做内存拷贝（NVS 全部在锁外），这里等满也不会有明显延迟。 */
    if (lock_take(portMAX_DELAY) == pdTRUE) {
        /* 三步期间可能有新的 pending 进来（例如又 POST 了同一台），
         * 只清掉「仍然是我们这一条」的 pending，别误伤后来者。 */
        if (s_pending.active && strcmp(s_pending.token, token) == 0) {
            pending_clear_locked();
        }
        s_confirming = false;
        lock_give();
    }

    ESP_LOGI(TAG, "pending '%s' (slot %d, type %u) confirmed, token stored",
             id, slot, (unsigned)type);
    return ESP_OK;
}

bool device_pending_tick(int64_t now)
{
    if (s_lock == NULL || lock_take(pdMS_TO_TICKS(50)) != pdTRUE) {
        return false;
    }
    /* 确认流程进行中不判超时：confirm 会短暂释放锁去写 NVS / flash，
     * 这期间若被判超时并 reject，会把正在落盘的槽位拆掉。 */
    const bool expired = s_pending.active && !s_confirming &&
                         now >= s_pending.deadline_ms;
    lock_give();

    if (!expired) {
        return false;
    }
    device_pending_reject();
    ESP_LOGW(TAG, "pending timed out after %d s, slot released",
             DEVICE_PENDING_TTL_MS / 1000);
    return true;
}

/* ------------------------------------------------------------ 屏确认开关 */

bool device_pending_require_confirm(void)
{
    if (s_require_confirm >= 0) {
        return s_require_confirm != 0;
    }

    int value = 1;   /* 默认开：读不到就按「需确认」处理，安全侧不 fail-open */
    nvs_handle_t nvs;
    if (nvs_open(PENDING_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t stored = 1;
        if (nvs_get_u8(nvs, PENDING_KEY_CONFIRM, &stored) == ESP_OK) {
            value = (stored != 0) ? 1 : 0;
        }
        nvs_close(nvs);
    }

    s_require_confirm = value;
    return value != 0;
}

esp_err_t device_pending_set_require_confirm(bool require)
{
    /* 内存值先生效：设置页点一下就要能看到效果，不能等 NVS 写完 */
    s_require_confirm = require ? 1 : 0;

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(PENDING_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open '" PENDING_NAMESPACE "' failed: %s",
                 esp_err_to_name(err));
        return err;
    }
    err = nvs_set_u8(nvs, PENDING_KEY_CONFIRM, require ? 1 : 0);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "save confirm=%d failed: %s", (int)require,
                 esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "confirm=%d saved", (int)require);
    return ESP_OK;
}