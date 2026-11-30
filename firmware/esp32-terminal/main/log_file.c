/*
 * 运行日志落盘（批次 E）
 *
 * 把 log_ring 里的新日志追加写到 /sdcard/logs/term.log，按 512 KB
 * 轮转到 term1.log；重启后继续追加，不覆盖已有文件。
 *
 * 线程模型：
 *   - 只有一个低优先级任务（1 s / 4096 B / prio 2）做文件 IO，文件句柄
 *     只在该任务里打开、写入、关闭，绝不跨线程；
 *   - 每拍用 log_ring_snapshot_since() 只取增量，不整环拷贝；
 *   - 统计字段由临界区保护，HTTP 线程读到的值最多旧一拍。
 *
 * 容错（D04 / D08）：
 *   - 卡不在位 / 挂载失败 / fopen 或 fwrite 失败只静默重试；
 *   - 首次失败和之后每 60 s 各打一条 WARN，其余降到 DEBUG，绝不刷屏；
 *   - 目录最多每 30 s 尝试创建一次；
 *   - 本模块的 ESP_LOGI 只有三类：启动、首次写成功、首次轮转。
 */

#include "log_file.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "log_ring.h"

static const char *TAG = "log_file";

#define LOG_FILE_DIR            "/sdcard/logs"
#define LOG_FILE_PATH           LOG_FILE_DIR "/term.log"
#define LOG_FILE_ROTATED_PATH   LOG_FILE_DIR "/term1.log"

/* 512 KB 轮转；单拍最多写入 64 行，远小于这个阈值 */
#define LOG_FILE_MAX_BYTES      (512 * 1024)

#define LOG_FILE_PERIOD_MS      (1000)
#define LOG_FILE_TASK_STACK     (4096)
#define LOG_FILE_TASK_PRIO      (2)

/* 目录创建重试间隔；失败 WARN 节流间隔；空转时探卡间隔 */
#define LOG_FILE_MKDIR_RETRY_US (30LL * 1000000LL)
#define LOG_FILE_WARN_PERIOD_US (60LL * 1000000LL)
#define LOG_FILE_PROBE_US       (5LL * 1000000LL)

/* 一次最多取 64 行：64 × (200+1) + NUL，正好覆盖所有行（含分隔符） */
static char s_buf[LOG_RING_LINES * (LOG_RING_LINE_LEN + 1) + 1];

/* 只由任务线程读写 */
static uint32_t s_seq;                  /* 已消费到的 log_ring 序号 */
static bool     s_started;
static bool     s_dir_ok;
static int64_t  s_last_mkdir_us;
static int64_t  s_last_probe_us;
static int64_t  s_last_warn_dir_us;
static int64_t  s_last_warn_open_us;
static int64_t  s_last_warn_write_us;
static int64_t  s_last_warn_rotate_us;
static bool     s_logged_open;
static bool     s_logged_rotate;

/* 由 s_stats_mux 保护：任务写，接口线程读（允许旧一拍） */
static portMUX_TYPE s_stats_mux = portMUX_INITIALIZER_UNLOCKED;
static bool     s_mounted;
static uint64_t s_bytes;
static uint32_t s_lines_written;
static uint32_t s_dropped;

typedef struct {
    bool     mounted;
    uint64_t bytes;
    uint32_t lines_written;
    uint32_t dropped;
} log_stats_t;

/* ------------------------------------------------------------ 统计 */

static log_stats_t stats_load(void)
{
    log_stats_t st;

    taskENTER_CRITICAL(&s_stats_mux);
    st.mounted = s_mounted;
    st.bytes = s_bytes;
    st.lines_written = s_lines_written;
    st.dropped = s_dropped;
    taskEXIT_CRITICAL(&s_stats_mux);
    return st;
}

static void stats_store(const log_stats_t *st)
{
    taskENTER_CRITICAL(&s_stats_mux);
    s_mounted = st->mounted;
    s_bytes = st->bytes;
    s_lines_written = st->lines_written;
    s_dropped = st->dropped;
    taskEXIT_CRITICAL(&s_stats_mux);
}

/* ------------------------------------------------------------ 节流 */

/** 同一类 WARN 首次立即放行，之后 60 s 内最多一条 */
static bool warn_allowed(int64_t *last_us)
{
    const int64_t now = esp_timer_get_time();
    if (*last_us == 0 || now - *last_us >= LOG_FILE_WARN_PERIOD_US) {
        *last_us = now;
        return true;
    }
    return false;
}

/** 目录不在时按 >=30 s 的间隔尝试创建（D04） */
static bool ensure_dir(void)
{
    if (s_dir_ok) {
        return true;
    }

    const int64_t now = esp_timer_get_time();
    if (s_last_mkdir_us != 0 && now - s_last_mkdir_us < LOG_FILE_MKDIR_RETRY_US) {
        return false;
    }
    s_last_mkdir_us = now;

    if (mkdir(LOG_FILE_DIR, 0777) == 0 || errno == EEXIST) {
        s_dir_ok = true;
        return true;
    }

    if (warn_allowed(&s_last_warn_dir_us)) {
        ESP_LOGW(TAG, "mkdir(%s) failed: %s, retry every 30 s",
                 LOG_FILE_DIR, strerror(errno));
    } else {
        ESP_LOGD(TAG, "mkdir(%s) failed: %s", LOG_FILE_DIR, strerror(errno));
    }
    return false;
}

/* ------------------------------------------------------------ 文件操作 */

/** 打开日志文件（追加模式）并返回当前大小；失败返回 NULL */
static FILE *open_log(uint64_t *size_out)
{
    FILE *fp = fopen(LOG_FILE_PATH, "a");
    if (fp == NULL) {
        if (warn_allowed(&s_last_warn_open_us)) {
            ESP_LOGW(TAG, "fopen(%s) failed: %s, retry every %d ms",
                     LOG_FILE_PATH, strerror(errno), LOG_FILE_PERIOD_MS);
        } else {
            ESP_LOGD(TAG, "fopen(%s) failed: %s", LOG_FILE_PATH, strerror(errno));
        }
        /* 可能换了卡或目录被删：下次重新走 mkdir 流程 */
        s_dir_ok = false;
        return NULL;
    }

    long size = 0;
    if (fseek(fp, 0, SEEK_END) == 0) {
        size = ftell(fp);
    }
    if (size < 0) {
        size = 0;
    }
    *size_out = (uint64_t)size;
    return fp;
}

/**
 * 删除旧备份 → 把当前日志改名成 .1 → 由下一次 open_log() 新建文件。
 *
 * 512 KB 已到就轮转；调用方保证此时 fp 已关闭。
 */
static bool rotate_log(void)
{
    if (remove(LOG_FILE_ROTATED_PATH) != 0 && errno != ENOENT) {
        if (warn_allowed(&s_last_warn_rotate_us)) {
            ESP_LOGW(TAG, "remove(%s) failed: %s", LOG_FILE_ROTATED_PATH, strerror(errno));
        } else {
            ESP_LOGD(TAG, "remove(%s) failed: %s", LOG_FILE_ROTATED_PATH, strerror(errno));
        }
        return false;
    }
    if (rename(LOG_FILE_PATH, LOG_FILE_ROTATED_PATH) != 0) {
        if (warn_allowed(&s_last_warn_rotate_us)) {
            ESP_LOGW(TAG, "rename(%s -> %s) failed: %s",
                     LOG_FILE_PATH, LOG_FILE_ROTATED_PATH, strerror(errno));
        } else {
            ESP_LOGD(TAG, "rename(%s -> %s) failed: %s",
                     LOG_FILE_PATH, LOG_FILE_ROTATED_PATH, strerror(errno));
        }
        return false;
    }

    if (!s_logged_rotate) {
        s_logged_rotate = true;
        ESP_LOGI(TAG, "rotated log file at %d KB", LOG_FILE_MAX_BYTES / 1024);
    } else {
        ESP_LOGD(TAG, "rotated log file at %d KB", LOG_FILE_MAX_BYTES / 1024);
    }
    return true;
}

/**
 * 把 buf（'\n' 分隔、无结尾换行）追加进日志文件，并按需轮转。
 *
 * @param size_out 成功时写回文件的新大小；失败时保持不变
 * @return true 表示整批写成功
 */
static bool append_lines(const char *buf, size_t len, uint64_t *size_out)
{
    if (len == 0) {
        return true;
    }
    if (!ensure_dir()) {
        return false;
    }

    uint64_t size = 0;
    FILE *fp = open_log(&size);
    if (fp == NULL) {
        return false;
    }

    /* 写完这一批会超过 512 KB 就先轮转，避免新文件一上来就超限 */
    if (size >= LOG_FILE_MAX_BYTES ||
        (size > 0 && size + len + 1 > LOG_FILE_MAX_BYTES)) {
        fclose(fp);
        fp = NULL;
        if (!rotate_log()) {
            return false;
        }
        size = 0;
        fp = open_log(&size);
        if (fp == NULL) {
            return false;
        }
    }

    bool ok = (fwrite(buf, 1, len, fp) == len) && (fputc('\n', fp) != EOF);
    long new_size = -1;
    if (ok) {
        new_size = ftell(fp);
    }
    if (fclose(fp) != 0) {
        ok = false;
    }

    if (!ok) {
        if (warn_allowed(&s_last_warn_write_us)) {
            ESP_LOGW(TAG, "write %s failed: %s", LOG_FILE_PATH, strerror(errno));
        } else {
            ESP_LOGD(TAG, "write %s failed: %s", LOG_FILE_PATH, strerror(errno));
        }
        /* 卡可能被拔掉：下一拍重新确认目录和文件 */
        s_dir_ok = false;
        return false;
    }

    if (!s_logged_open) {
        s_logged_open = true;
        ESP_LOGI(TAG, "writing logs to %s", LOG_FILE_PATH);
    } else {
        ESP_LOGD(TAG, "appended %u B to %s", (unsigned)len, LOG_FILE_PATH);
    }

    *size_out = (new_size >= 0) ? (uint64_t)new_size : size + len + 1;
    return true;
}

/* ------------------------------------------------------------ 任务 */

/**
 * 空转（没有新日志）时低频探一次文件，让 sd.mounted 在拔插卡后能跟上：
 * 拔卡 → 打开失败 → mounted=false；插回 → 打开成功 → mounted=true。
 * 最多 5 s 一次，失败除既有 WARN 节流外完全静默。
 */
static void probe_file(void)
{
    const int64_t now = esp_timer_get_time();
    if (s_last_probe_us != 0 && now - s_last_probe_us < LOG_FILE_PROBE_US) {
        return;
    }
    s_last_probe_us = now;

    uint64_t size = 0;
    FILE *fp = (ensure_dir() ? open_log(&size) : NULL);
    if (fp == NULL) {
        log_stats_t st = stats_load();
        if (st.mounted) {
            st.mounted = false;
            stats_store(&st);
        }
        return;
    }
    fclose(fp);

    log_stats_t st = stats_load();
    st.mounted = true;
    st.bytes = size;
    stats_store(&st);
}

static void log_file_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "log file task started: %s, rotate at %d KB",
             LOG_FILE_PATH, LOG_FILE_MAX_BYTES / 1024);

    for (;;) {
        const uint32_t seq_before = s_seq;

        const size_t lines = log_ring_snapshot_since(&s_seq, s_buf, sizeof(s_buf),
                                                     LOG_RING_LINES);
        if (lines == 0) {
            /* 没有新日志，或这一拍没拿到环锁（钩子正在写）：下一拍重试。
             * 拿不到锁不算丢弃，序号也没动。
             * 空转时每 5 s 探一次文件，让拔卡后的 sd.mounted 能及时变 false、
             * 插回后又能恢复（不能只在 mounted=false 时才探）。 */
            probe_file();
            vTaskDelay(pdMS_TO_TICKS(LOG_FILE_PERIOD_MS));
            continue;
        }

        /* 本拍消费掉的序号跨度 = 实际取到的行 + 被环形覆盖跳过的行。
         * 差值就是缺口，直接累加 dropped（D04）。 */
        const uint32_t consumed = s_seq - seq_before;
        const uint32_t gap = (consumed > (uint32_t)lines)
                                 ? (consumed - (uint32_t)lines)
                                 : 0;

        log_stats_t st = stats_load();
        uint64_t new_size = st.bytes;

        if (append_lines(s_buf, strlen(s_buf), &new_size)) {
            st.lines_written += (uint32_t)lines;
            st.bytes = new_size;
            st.mounted = true;
        } else {
            /* 卡不在位 / 写失败：接口里的 mounted 立刻反映出来。
             * 这批行确实没落盘，但那属于「卡不可用」，与环形覆盖不是
             * 一回事，dropped 只统计被覆盖的缺口（D04）。 */
            st.mounted = false;
        }
        st.dropped += gap;
        stats_store(&st);

        vTaskDelay(pdMS_TO_TICKS(LOG_FILE_PERIOD_MS));
    }
}

/* ------------------------------------------------------------ 对外接口 */

void log_file_init(void)
{
    if (s_started) {
        return;
    }
    s_started = true;

    s_seq = 0;
    s_dir_ok = false;
    s_last_mkdir_us = 0;
    s_last_probe_us = 0;
    s_last_warn_dir_us = 0;
    s_last_warn_open_us = 0;
    s_last_warn_write_us = 0;
    s_last_warn_rotate_us = 0;
    s_logged_open = false;
    s_logged_rotate = false;

    const log_stats_t st = { false, 0, 0, 0 };
    stats_store(&st);

    if (xTaskCreate(log_file_task, "log_file", LOG_FILE_TASK_STACK, NULL,
                    LOG_FILE_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "create log_file task failed");
    }
}

bool log_file_get_stats(bool *mounted, uint64_t *bytes,
                        uint32_t *lines_written, uint32_t *dropped)
{
    const bool started = s_started;
    const log_stats_t st = stats_load();

    if (mounted != NULL) {
        *mounted = st.mounted;
    }
    if (bytes != NULL) {
        *bytes = st.bytes;
    }
    if (lines_written != NULL) {
        *lines_written = st.lines_written;
    }
    if (dropped != NULL) {
        *dropped = st.dropped;
    }
    return started;
}