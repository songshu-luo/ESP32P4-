/*
 * 设置持久化：NVS `set` 命名空间下的 bright / dim_to 两个键。
 *
 * 只做读写，不校验取值范围、不做防抖：调用方（app_settings.c）已经保证
 * 值合法且不会以毫秒级频率调用 save。
 *
 * 失败处理：nvs 初始化/打开/写入失败都只打 WARN 并返回 false，由调用方
 * 决定是否在下一拍重试；这里不 abort、不擦除分区。
 */

#include "settings_store.h"

#include "esp_log.h"

#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "settings_store";

#define SETTINGS_NAMESPACE  "set"
#define SETTINGS_KEY_BRIGHT "bright"
#define SETTINGS_KEY_DIM_TO "dim_to"

/* 只告警一次，避免 NVS 持续故障时每 500 ms 刷屏；成功一次后重新布防 */
static bool s_warned;

static void warn_once(const char *what, esp_err_t err)
{
    if (!s_warned) {
        ESP_LOGW(TAG, "%s failed: %s", what, esp_err_to_name(err));
        s_warned = true;
    }
}

/*
 * 惰性初始化 NVS（幂等）。
 *
 * app_settings_init() 早于 device_auth_init() 执行，那时分区管理器可能还
 * 没起来；不在这里补一次 nvs_flash_init()，首次开机就会读不到也写不进。
 * 返回 ESP_OK 不代表是我们初始化的：device_auth 之后再调也是 ESP_OK。
 */
static bool ensure_nvs(void)
{
    const esp_err_t err = nvs_flash_init();
    if (err == ESP_OK) {
        return true;
    }

    /* NO_FREE_PAGES / NEW_VERSION_FOUND 需要擦除分区，但那是 device_auth
     * 的恢复策略（会丢 token）；本模块不能替它做决定。这里只退化：
     * 本次开机不持久化，下一次读/写会再次尝试初始化。 */
    warn_once("nvs init", err);
    return false;
}

bool settings_store_load(int *bright, uint32_t *dim_to)
{
    if (bright == NULL || dim_to == NULL) {
        return false;
    }
    if (!ensure_nvs()) {
        return false;
    }

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        /* 命名空间还没建过属于首次开机的正常情况，不用告警 */
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            warn_once("nvs open", err);
        }
        return false;
    }

    int32_t  stored_bright = 0;
    uint32_t stored_dim    = 0;

    err = nvs_get_i32(nvs, SETTINGS_KEY_BRIGHT, &stored_bright);
    if (err == ESP_OK) {
        err = nvs_get_u32(nvs, SETTINGS_KEY_DIM_TO, &stored_dim);
    }
    nvs_close(nvs);

    if (err != ESP_OK) {
        /* 键缺失/类型不符都按「没存过」处理，由调用方回落到默认值 */
        if (err != ESP_ERR_NVS_NOT_FOUND && err != ESP_ERR_NVS_TYPE_MISMATCH) {
            warn_once("nvs read", err);
        }
        return false;
    }

    *bright = (int)stored_bright;
    *dim_to = stored_dim;
    return true;
}

bool settings_store_save(int bright, uint32_t dim_to)
{
    if (!ensure_nvs()) {
        return false;
    }

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        warn_once("nvs open", err);
        return false;
    }

    err = nvs_set_i32(nvs, SETTINGS_KEY_BRIGHT, (int32_t)bright);
    if (err == ESP_OK) {
        err = nvs_set_u32(nvs, SETTINGS_KEY_DIM_TO, dim_to);
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);

    if (err != ESP_OK) {
        warn_once("nvs write", err);
        return false;
    }

    s_warned = false;
    return true;
}