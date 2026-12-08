/*
 * 设备鉴权（批次 B）
 *
 * 三件事：
 *   1. NVS 初始化 + 从 `auth` 命名空间装载 token（admin / d0..d3）；
 *   2. 常量时间比较 + 按类（admin / device）独立计数的连续失败锁定；
 *   3. 用 USB Serial/JTAG（COM5，就是烧录那一路）写 token 的串口任务。
 *
 * 安全约定：
 *   - token 只存 32 个十六进制字符的原文，比较时逐字节累加差异、不提前退出；
 *   - token 永不回显、永不进日志（日志里只有 admin=set / dev0=unset 这种状态）；
 *   - NVS 未初始化或未配置 token 时，调用方必须返回 503 no_token，不允许 fail-open。
 *
 * 计次规则（D14）：
 *   - admin 一类、device 一类，**不按 slot 分**，避免被逐台试探绕过；
 *   - 连续 10 次失败锁 60 秒，锁定期内即使 token 正确也拒绝；
 *   - 校验成功才清零该类的失败计数。
 *
 * 串口命令（USB Serial/JTAG，一行一条，CR/LF 结束，大小写不敏感）：
 *   AUTH ADMIN <32hex>
 *   AUTH DEV <0-3> <32hex>
 *   AUTH SHOW
 */

#include "device_auth.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_timer.h"

#include "nvs.h"
#include "nvs_flash.h"

#include "driver/usb_serial_jtag.h"

#include "device_capacity.h"

static const char *TAG = "dev_auth";

#define AUTH_NAMESPACE      "auth"
#define AUTH_KEY_ADMIN      "admin"
#define AUTH_TOKEN_LEN      (32)                  /*!< 固定 32 个十六进制字符 */
#define AUTH_PIN_LEN        (6)
#define AUTH_PIN_MOD        (1000000u)
#define AUTH_SLOTS          (TERMINAL_MAX_DEVICES) /*!< d0..d3，对应白名单槽位 0-3 */

#define AUTH_MAX_FAILURES   (10)                  /*!< 连续失败次数上限 */
#define AUTH_LOCK_US        (60LL * 1000000LL)    /*!< 锁定 60 秒 */

#define AUTH_LINE_MAX       (96)                  /*!< 超长整行丢弃 */
#define AUTH_POLL_MS        (20)
#define AUTH_TASK_STACK     (3072)
#define AUTH_TASK_PRIO      (2)

typedef struct {
    uint8_t  failures;
    int64_t  lock_until_us;
} auth_class_t;

static SemaphoreHandle_t s_lock;
static bool              s_nvs_ok;
static bool              s_serial_started;

static char s_admin[AUTH_TOKEN_LEN + 1];
static char s_device[AUTH_SLOTS][AUTH_TOKEN_LEN + 1];

/* admin 与 device 各自独立计数（device 不按 slot 分，避免逐台试探绕过） */
static auth_class_t s_admin_class;
static auth_class_t s_device_class;

/* ------------------------------------------------------------ 小工具 */

static bool hex_char_ok(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/** 32 个十六进制字符才合法；不足 / 超长 / 含非 hex 一律拒绝 */
static bool token_format_ok(const char *token)
{
    if (token == NULL || strlen(token) != AUTH_TOKEN_LEN) {
        return false;
    }
    for (int i = 0; i < AUTH_TOKEN_LEN; i++) {
        if (!hex_char_ok(token[i])) {
            return false;
        }
    }
    return true;
}

static char lower_hex(char c)
{
    return (c >= 'A' && c <= 'F') ? (char)(c - 'A' + 'a') : c;
}

/**
 * 常量时间比较：长度先判（长度本身不是秘密），内容逐字节异或累加，
 * 循环里没有 early-return，比较耗时与第几个字节不同无关。
 * 大小写不敏感（统一按小写比较），避免手输大写被误判。
 */
static bool token_equal_const_time(const char *stored, const char *given)
{
    if (stored == NULL || given == NULL) {
        return false;
    }
    if (strlen(stored) != AUTH_TOKEN_LEN || strlen(given) != AUTH_TOKEN_LEN) {
        return false;
    }
    uint8_t diff = 0;
    for (int i = 0; i < AUTH_TOKEN_LEN; i++) {
        diff |= (uint8_t)(lower_hex(stored[i]) ^ lower_hex(given[i]));
    }
    return diff == 0;
}

/* Stable 6-digit PIN derived from the 32 lowercase hex chars of s_admin. */
static uint32_t admin_pin_value(void)
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < AUTH_TOKEN_LEN; i++) {
        h ^= (uint8_t)lower_hex(s_admin[i]);
        h *= 16777619u;
    }
    return h % AUTH_PIN_MOD;
}

/* Write the 6 digits, preserving leading zeroes. Return false if not configured. */
static bool admin_pin_text(char out[AUTH_PIN_LEN + 1])
{
    if (strlen(s_admin) != AUTH_TOKEN_LEN) {
        return false;
    }
    snprintf(out, AUTH_PIN_LEN + 1, "%06u", (unsigned)admin_pin_value());
    return true;
}

static bool admin_token_matches(const char *token)
{
    if (token == NULL) {
        return false;
    }
    const size_t n = strlen(token);
    if (n == AUTH_TOKEN_LEN) {
        return token_equal_const_time(s_admin, token);   /* 旧 32hex 继续可用 */
    }
    if (n == AUTH_PIN_LEN) {
        char expected[AUTH_PIN_LEN + 1];
        if (!admin_pin_text(expected)) {
            return false;
        }
        uint8_t diff = 0;
        for (int i = 0; i < AUTH_PIN_LEN; i++) {
            diff |= (uint8_t)((uint8_t)expected[i] ^ (uint8_t)token[i]);
        }
        return diff == 0;
    }
    return false;
}

/** 该类别当前是否处于锁定期（调用方持有 s_lock） */
static bool class_locked(const auth_class_t *cls, int64_t now_us)
{
    return cls->lock_until_us > now_us;
}

/** 记一次失败；连续 10 次就锁 60 秒（调用方持有 s_lock） */
static void class_note_failure(auth_class_t *cls, int64_t now_us)
{
    if (cls->failures < UINT8_MAX) {
        cls->failures++;
    }
    if (cls->failures >= AUTH_MAX_FAILURES) {
        cls->lock_until_us = now_us + AUTH_LOCK_US;
        cls->failures = 0;
        ESP_LOGW(TAG, "too many failures, locked for %lld s",
                 (long long)(AUTH_LOCK_US / 1000000LL));
    }
}

/* ------------------------------------------------------------ NVS */

static esp_err_t nvs_open_auth(nvs_handle_t *out)
{
    return nvs_open(AUTH_NAMESPACE, NVS_READWRITE, out);
}

/** 读一个 token 键；不存在 / 格式不对都按「未配置」处理 */
static void load_token(nvs_handle_t nvs, const char *key, char *dst, size_t dst_len)
{
    char buf[AUTH_TOKEN_LEN + 8];
    size_t len = sizeof(buf);
    dst[0] = '\0';
    const esp_err_t err = nvs_get_str(nvs, key, buf, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s read failed: %s", key, esp_err_to_name(err));
        return;
    }
    if (!token_format_ok(buf)) {
        ESP_LOGW(TAG, "%s ignored: not 32 hex chars", key);
        return;
    }
    /* 长度已由 token_format_ok() 限定为 32，目标缓冲固定 33 字节，直接拷满 */
    if (dst_len < AUTH_TOKEN_LEN + 1) {
        return;
    }
    memcpy(dst, buf, AUTH_TOKEN_LEN);
    dst[AUTH_TOKEN_LEN] = '\0';
}

static esp_err_t nvs_store_token(const char *key, const char *token)
{
    if (!s_nvs_ok) {
        return ESP_ERR_INVALID_STATE;
    }
    nvs_handle_t nvs;
    esp_err_t err = nvs_open_auth(&nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(nvs, key, token);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

static esp_err_t nvs_erase_token(const char *key)
{
    if (!s_nvs_ok) {
        return ESP_ERR_INVALID_STATE;
    }
    nvs_handle_t nvs;
    esp_err_t err = nvs_open_auth(&nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_key(nvs, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        /* 本来就没有这个 token：语义上已经达成「清空」，仍要 commit 一次
         * 让 erase 之前的其它未提交改动落盘。 */
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

/* ------------------------------------------------------------ M1 管理接口 */

esp_err_t device_auth_set_device_token(int slot, const char *token_hex32)
{
    if (slot < 0 || slot >= AUTH_SLOTS) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!token_format_ok(token_hex32)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_nvs_ok) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 统一按小写存，比较时也按小写，和串口写 token 的规范化保持一致 */
    char normalized[AUTH_TOKEN_LEN + 1];
    for (int i = 0; i < AUTH_TOKEN_LEN; i++) {
        normalized[i] = lower_hex(token_hex32[i]);
    }
    normalized[AUTH_TOKEN_LEN] = '\0';

    char key[8];
    snprintf(key, sizeof(key), "d%d", slot);

    const esp_err_t err = nvs_store_token(key, normalized);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "store dev%d failed: %s", slot, esp_err_to_name(err));
        return err;
    }

    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        memcpy(s_device[slot], normalized, sizeof(s_device[slot]));
        xSemaphoreGive(s_lock);
    } else {
        /* 拿不到锁时也不能丢内存态：32 字节定长数组的写不会越界，
         * 只是与 check_device 并发时可能看到新旧交错的瞬间。 */
        memcpy(s_device[slot], normalized, sizeof(s_device[slot]));
    }
    memset(normalized, 0, sizeof(normalized));

    /* 只打状态，不打 token 任何片段 */
    ESP_LOGI(TAG, "auth dev%d=set", slot);
    return ESP_OK;
}

esp_err_t device_auth_clear_device_token(int slot)
{
    if (slot < 0 || slot >= AUTH_SLOTS) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_nvs_ok) {
        return ESP_ERR_INVALID_STATE;
    }

    char key[8];
    snprintf(key, sizeof(key), "d%d", slot);

    const esp_err_t err = nvs_erase_token(key);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "clear dev%d failed: %s", slot, esp_err_to_name(err));
        return err;
    }

    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        memset(s_device[slot], 0, sizeof(s_device[slot]));
        xSemaphoreGive(s_lock);
    } else {
        memset(s_device[slot], 0, sizeof(s_device[slot]));
    }

    ESP_LOGI(TAG, "auth dev%d=unset", slot);
    return ESP_OK;
}

/* ------------------------------------------------------------ 校验 */

bool device_auth_admin_ready(void)
{
    return s_nvs_ok && s_admin[0] != '\0';
}

bool device_auth_device_ready(int slot)
{
    return s_nvs_ok && slot >= 0 && slot < AUTH_SLOTS && s_device[slot][0] != '\0';
}

/* M2b：屏幕「设备接入码」显示用。这是全工程唯一把 token 明文交出去的地方，
 * 调用方只能是设置页 UI；日志、HTTP、串口一律不得调用。 */
esp_err_t device_auth_copy_admin_token(char *out, size_t out_len)
{
    if (out == NULL || out_len < (size_t)AUTH_TOKEN_LEN + 1) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_nvs_ok || s_admin[0] == '\0') {
        out[0] = '\0';
        return ESP_ERR_NOT_FOUND;
    }
    memcpy(out, s_admin, (size_t)AUTH_TOKEN_LEN);
    out[AUTH_TOKEN_LEN] = '\0';
    return ESP_OK;
}

esp_err_t device_auth_copy_admin_pin(char *out, size_t out_len)
{
    if (out == NULL || out_len < (size_t)AUTH_PIN_LEN + 1) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_nvs_ok || s_admin[0] == '\0') {
        out[0] = '\0';
        return ESP_ERR_NOT_FOUND;
    }
    if (!admin_pin_text(out)) {
        out[0] = '\0';
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

bool device_auth_check_admin(const char *token)
{
    if (s_lock == NULL || !device_auth_admin_ready()) {
        return false;
    }
    const int64_t now_us = esp_timer_get_time();

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    /* 锁定期内即使 token 正确也拒绝（D14 / T8） */
    if (class_locked(&s_admin_class, now_us)) {
        xSemaphoreGive(s_lock);
        return false;
    }
    const bool ok = admin_token_matches(token);
    if (ok) {
        s_admin_class.failures = 0;
    } else {
        class_note_failure(&s_admin_class, now_us);
    }
    xSemaphoreGive(s_lock);

    if (!ok) {
        ESP_LOGW(TAG, "admin auth failed");
    }
    return ok;
}

bool device_auth_check_device(int slot, const char *token)
{
    if (s_lock == NULL || !device_auth_device_ready(slot)) {
        return false;
    }
    const int64_t now_us = esp_timer_get_time();

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    if (class_locked(&s_device_class, now_us)) {
        xSemaphoreGive(s_lock);
        return false;
    }
    const bool ok = token_equal_const_time(s_device[slot], token);
    if (ok) {
        s_device_class.failures = 0;
    } else {
        class_note_failure(&s_device_class, now_us);
    }
    xSemaphoreGive(s_lock);

    if (!ok) {
        ESP_LOGW(TAG, "device auth failed (slot %d)", slot);
    }
    return ok;
}

/* ------------------------------------------------------------ 串口写 token */

static void serial_reply(const char *text)
{
    if (text == NULL) {
        return;
    }
    (void)usb_serial_jtag_write_bytes(text, strlen(text), pdMS_TO_TICKS(100));
}

static void serial_show(void)
{
    /* 只回状态，不回任何 token 片段 */
    char line[AUTH_LINE_MAX];
    const char *admin = device_auth_admin_ready() ? "set" : "unset";
    const char *d0 = device_auth_device_ready(0) ? "set" : "unset";
    const char *d1 = device_auth_device_ready(1) ? "set" : "unset";
    const char *d2 = device_auth_device_ready(2) ? "set" : "unset";
    const char *d3 = device_auth_device_ready(3) ? "set" : "unset";
    snprintf(line, sizeof(line),
             "AUTH SHOW admin=%s dev0=%s dev1=%s dev2=%s dev3=%s\r\n",
             admin, d0, d1, d2, d3);
    serial_reply(line);
}

/** 保存一个 token（type: 0=admin, 1=device；slot 仅 device 用） */
static void serial_store(int type, int slot, const char *token)
{
    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        const auth_class_t *cls = (type == 0) ? &s_admin_class : &s_device_class;
        const bool locked = class_locked(cls, esp_timer_get_time());
        xSemaphoreGive(s_lock);
        if (locked) {
            serial_reply("AUTH ERR locked\r\n");
            return;
        }
    }

    if (!token_format_ok(token)) {
        serial_reply("AUTH ERR bad_token\r\n");
        return;
    }

    const char *key;
    char key_buf[8];
    if (type == 0) {
        key = AUTH_KEY_ADMIN;
    } else {
        if (slot < 0 || slot >= AUTH_SLOTS) {
            serial_reply("AUTH ERR bad_token\r\n");
            return;
        }
        snprintf(key_buf, sizeof(key_buf), "d%d", slot);
        key = key_buf;
    }

    /* 统一按小写存，比较时也按小写，手输大写不会变成两套凭据 */
    char normalized[AUTH_TOKEN_LEN + 1];
    for (int i = 0; i < AUTH_TOKEN_LEN; i++) {
        normalized[i] = lower_hex(token[i]);
    }
    normalized[AUTH_TOKEN_LEN] = '\0';

    if (nvs_store_token(key, normalized) != ESP_OK) {
        serial_reply("AUTH ERR nvs\r\n");
        return;
    }

    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (type == 0) {
            snprintf(s_admin, sizeof(s_admin), "%s", normalized);
        } else {
            snprintf(s_device[slot], sizeof(s_device[slot]), "%s", normalized);
        }
        xSemaphoreGive(s_lock);
    }

    if (type == 0) {
        serial_reply("AUTH OK admin set\r\n");
        ESP_LOGI(TAG, "auth admin=set");
    } else {
        char line[32];
        snprintf(line, sizeof(line), "AUTH OK dev%d set\r\n", slot);
        serial_reply(line);
        ESP_LOGI(TAG, "auth dev%d=set", slot);
    }
}

/** 大小写不敏感前缀比较 */
static bool starts_with_ci(const char *s, const char *prefix, size_t *out_len)
{
    const size_t n = strlen(prefix);
    for (size_t i = 0; i < n; i++) {
        char a = s[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        char b = prefix[i];
        if (b >= 'A' && b <= 'Z') {
            b = (char)(b - 'A' + 'a');
        }
        if (a == '\0' || a != b) {
            return false;
        }
    }
    if (out_len != NULL) {
        *out_len = n;
    }
    return true;
}

static void serial_process_line(const char *line, int len)
{
    if (len <= 0) {
        return;
    }
    if (!starts_with_ci(line, "AUTH ", NULL) && !starts_with_ci(line, "AUTH", NULL)) {
        return;   /* 只处理 AUTH 前缀，其余按键不回应 */
    }

    /* 拆词：最多 4 段。先把行复制一份，切掉 CR/LF 与多余空格 */
    char work[AUTH_LINE_MAX + 1];
    if (len > AUTH_LINE_MAX) {
        return;   /* 超长整行丢弃 */
    }
    memcpy(work, line, (size_t)len);
    work[len] = '\0';

    char *save = NULL;
    char *tok[4] = {0};
    int ntok = 0;
    for (char *p = strtok_r(work, " \t\r\n", &save);
         p != NULL && ntok < 4;
         p = strtok_r(NULL, " \t\r\n", &save)) {
        tok[ntok++] = p;
    }

    if (ntok < 1 || !starts_with_ci(tok[0], "auth", NULL)) {
        return;
    }

    if (ntok == 1) {
        serial_reply("AUTH ERR bad_token\r\n");
        return;
    }

    if (starts_with_ci(tok[1], "show", NULL)) {
        serial_show();
        return;
    }

    if (starts_with_ci(tok[1], "admin", NULL)) {
        if (ntok != 3) {
            serial_reply("AUTH ERR bad_token\r\n");
            return;
        }
        serial_store(0, -1, tok[2]);
        return;
    }

    if (starts_with_ci(tok[1], "dev", NULL)) {
        if (ntok != 4) {
            serial_reply("AUTH ERR bad_token\r\n");
            return;
        }
        const char *slot_str = tok[2];
        if (strlen(slot_str) != 1 || slot_str[0] < '0' ||
            slot_str[0] >= (char)('0' + AUTH_SLOTS)) {
            serial_reply("AUTH ERR bad_token\r\n");
            return;
        }
        serial_store(1, slot_str[0] - '0', tok[3]);
        return;
    }

    serial_reply("AUTH ERR bad_token\r\n");
}

static void auth_serial_task(void *arg)
{
    (void)arg;

    char line[AUTH_LINE_MAX + 1];
    int  len = 0;
    bool overflow = false;

    ESP_LOGI(TAG, "serial auth task ready (USB Serial/JTAG)");

    for (;;) {
        uint8_t buf[64];
        const int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), 0);
        for (int i = 0; i < n; i++) {
            const char c = (char)buf[i];
            if (c == '\n' || c == '\r') {
                if (!overflow) {
                    serial_process_line(line, len);
                }
                len = 0;
                overflow = false;
            } else if (len < AUTH_LINE_MAX) {
                line[len++] = c;
            } else {
                overflow = true;   /* 超长整行丢弃，等下一个换行 */
            }
        }
        vTaskDelay(pdMS_TO_TICKS(AUTH_POLL_MS));
    }
}

esp_err_t device_auth_serial_start(void)
{
    if (s_serial_started) {
        return ESP_OK;
    }

    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 512;
    cfg.tx_buffer_size = 512;

    const esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "usb_serial_jtag driver install failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    if (xTaskCreate(auth_serial_task, "dev_auth", AUTH_TASK_STACK, NULL,
                    AUTH_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGW(TAG, "serial auth task create failed");
        return ESP_ERR_NO_MEM;
    }
    s_serial_started = true;
    return ESP_OK;
}

/* ------------------------------------------------------------ 初始化 */

esp_err_t device_auth_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* 分区写满或版本不兼容：擦掉重来（token 会丢，需要重新写） */
        const esp_err_t erase_err = nvs_flash_erase();
        if (erase_err != ESP_OK) {
            ESP_LOGE(TAG, "nvs erase failed: %s", esp_err_to_name(erase_err));
        }
        err = nvs_flash_init();
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs init failed: %s (auth disabled -> 503 no_token)",
                 esp_err_to_name(err));
        s_nvs_ok = false;
    } else {
        s_nvs_ok = true;

        nvs_handle_t nvs;
        const esp_err_t open_err = nvs_open_auth(&nvs);
        if (open_err != ESP_OK) {
            ESP_LOGE(TAG, "nvs open '" AUTH_NAMESPACE "' failed: %s",
                     esp_err_to_name(open_err));
            s_nvs_ok = false;
        } else {
            memset(s_admin, 0, sizeof(s_admin));
            memset(s_device, 0, sizeof(s_device));
            load_token(nvs, AUTH_KEY_ADMIN, s_admin, sizeof(s_admin));
            for (int i = 0; i < AUTH_SLOTS; i++) {
                char key[8];
                snprintf(key, sizeof(key), "d%d", i);
                load_token(nvs, key, s_device[i], sizeof(s_device[i]));
            }
            nvs_close(nvs);
        }

        /* 只打状态，不打 token 任何片段 */
        ESP_LOGI(TAG, "auth loaded: admin=%s dev0=%s dev1=%s dev2=%s dev3=%s",
                 s_admin[0] ? "set" : "unset",
                 s_device[0][0] ? "set" : "unset",
                 s_device[1][0] ? "set" : "unset",
                 s_device[2][0] ? "set" : "unset",
                 s_device[3][0] ? "set" : "unset");
    }

    /* 串口装不上只告警：不阻塞启动，HTTP 鉴权照常工作 */
    (void)device_auth_serial_start();

    return err;
}
