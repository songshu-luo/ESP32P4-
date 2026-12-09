/*
 * /agent/ 静态分发实现（M2b B2a）
 *
 * EMBED_FILES 生成的外部符号命名规则（IDF）：路径里非字母数字一律换成下划线，
 * 再加 _binary_ 前缀与 _start / _end 后缀。所以
 *   agent_assets/install-linux.sh    → _binary_agent_assets_install_linux_sh_start
 *   agent_assets/linux-agent.tar.gz  → _binary_agent_assets_linux_agent_tar_gz_start
 * 改文件名必须同步改这里，否则链接期报 undefined reference。
 */

#include "agent_serve.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "agent_serve";

/* EMBED_FILES 的符号名只用**文件名**（不含目录），'.' 与 '-' 都换成 '_'。
 * 实测：agent_assets/install-linux.sh → _binary_install_linux_sh_start。
 * 改文件名必须同步改这里，否则链接期报 undefined reference。 */
extern const uint8_t install_sh_start[] asm("_binary_install_linux_sh_start");
extern const uint8_t install_sh_end[]   asm("_binary_install_linux_sh_end");
extern const uint8_t agent_tgz_start[]  asm("_binary_linux_agent_tar_gz_start");
extern const uint8_t agent_tgz_end[]    asm("_binary_linux_agent_tar_gz_end");

/* 不让浏览器/CDN 缓存旧脚本，避免客户拿到上一版安装脚本 */
#define AGENT_NO_CACHE  "no-store"

static esp_err_t install_sh_get(httpd_req_t *req)
{
    const size_t len = (size_t)(install_sh_end - install_sh_start);
    httpd_resp_set_type(req, "text/x-shellscript; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", AGENT_NO_CACHE);
    return httpd_resp_send(req, (const char *)install_sh_start, (ssize_t)len);
}

static esp_err_t agent_tgz_get(httpd_req_t *req)
{
    const size_t len = (size_t)(agent_tgz_end - agent_tgz_start);
    httpd_resp_set_type(req, "application/gzip");
    httpd_resp_set_hdr(req, "Cache-Control", AGENT_NO_CACHE);
    /* 给了 Content-Disposition，curl -O / 浏览器另存都能拿到正确文件名 */
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"linux-agent.tar.gz\"");
    return httpd_resp_send(req, (const char *)agent_tgz_start, (ssize_t)len);
}

/* ------------------------------------------------------------ SD 托管（B4b） */

/* FATFS 没开长文件名（CONFIG_FATFS_LFN_NONE=y），卡上只能用 8.3 短名，
 * 所以 Windows 安装包叫 sta.exe，不叫 SmartTerminalAgent.exe。 */
#define SD_AGENT_DIR    "/sdcard/agent"
#define SD_APP_DIR      "/sdcard/app"
#define SD_CHUNK_SIZE   (8192)
#define SD_AGENT_EXE    "sta.exe"
#define SD_AGENT_INST   "inst.ps1"
#define SD_AGENT_UNINST "uninst.ps1"
#define SD_APP_EXE      "studio.exe"
#define SD_APP_VER      "ver.txt"
#define SD_APP_NET      "net.txt"

/* B4b-patch：同一时刻只允许一路下载。httpd 是单 worker，检查与置位都在
 * handler 里串行发生，volatile 足够；任务收尾时清位。 */
static volatile bool s_sd_busy = false;

/**
 * 一次下载任务的上下文。
 *
 * req 是 httpd_req_async_handler_begin() 给出的副本，任务结束后必须交给
 * httpd_req_async_handler_complete() 释放。buf 在 handler 侧分配：这样
 * malloc 失败还能回退同步发送（进任务后再分配就没有退路了）。
 */
typedef struct {
    httpd_req_t *req;      /* async 副本 */
    char name[16];         /* sta.exe / inst.ps1 / uninst.ps1，只用于日志 */
    long size;
    FILE *fp;
    uint8_t *buf;          /* handler 预分配的 SD_CHUNK_SIZE 缓冲区 */
} sd_job_t;

/**
 * 同步把文件流式发完（回退路径 / 无异步能力时）。
 *
 * 为什么不一次性 fread 整个文件：安装包 ~15 MB，内部 RAM 装不下，PSRAM 也没必要
 * 占着；而且长读会把 httpd 任务和日志写盘（log_file）一起卡住。
 * 每次 8 KB + 块间 vTaskDelay(1)，让出 CPU 给 ingest / LVGL（B4b-D16）。
 * 注意缓冲区走堆不走栈：httpd 任务栈只有几 KB。
 */
static esp_err_t sd_send_stream(httpd_req_t *req, FILE *fp, long size,
                                const char *name)
{
    uint8_t *buf = malloc(SD_CHUNK_SIZE);
    if (buf == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }

    long sent = 0;
    esp_err_t err = ESP_OK;
    while (sent < size) {
        const size_t want = (size_t)((size - sent) < SD_CHUNK_SIZE
                                     ? (size - sent) : SD_CHUNK_SIZE);
        const size_t got = fread(buf, 1, want, fp);
        if (got == 0) {
            ESP_LOGW(TAG, "%s read error 中断于 %ld/%ld B", name, sent, size);
            err = ESP_FAIL;
            break;
        }
        err = httpd_resp_send_chunk(req, (const char *)buf, (ssize_t)got);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "%s 中断于 %ld/%ld B", name, sent, size);
            break;
        }
        sent += (long)got;
        vTaskDelay(1);   /* 让出 CPU：别把 HTTP 服务和日志写盘一起饿死 */
    }

    free(buf);

    if (err != ESP_OK) {
        return err;
    }
    /* 结束分块传输；即便是固定 Content-Length 也调用一次，语义上收尾 */
    return httpd_resp_send_chunk(req, NULL, 0);
}

/**
 * 异步发送任务：handler 已把响应头和文件准备好，这里只负责搬字节。
 * 不在 httpd worker 里，所以不必每块让路；每 8 块（64 KB）让一次，
 * 纯粹防 FATFS / WiFi 任务被饿死。
 */
static void sd_send_task(void *arg)
{
    sd_job_t *job = (sd_job_t *)arg;
    const TickType_t t0 = xTaskGetTickCount();
    long sent = 0;
    unsigned chunks = 0;
    bool read_error = false;
    esp_err_t err = ESP_OK;

    while (sent < job->size) {
        const size_t want = (size_t)((job->size - sent) < SD_CHUNK_SIZE
                                     ? (job->size - sent) : SD_CHUNK_SIZE);
        const size_t got = fread(job->buf, 1, want, job->fp);
        if (got == 0) {
            read_error = true;
            break;
        }
        err = httpd_resp_send_chunk(job->req, (const char *)job->buf, (ssize_t)got);
        if (err != ESP_OK) {
            break;   /* 客户端断了，正常情况，不用刷错误日志 */
        }
        sent += (long)got;
        if ((++chunks % 8u) == 0u) {
            vTaskDelay(1);
        }
    }

    if (err == ESP_OK && !read_error) {
        /* 结束分块传输；失败/读错时链路已经不可用，不再补收尾块 */
        (void)httpd_resp_send_chunk(job->req, NULL, 0);
    }

    if (read_error) {
        ESP_LOGW(TAG, "%s read error 中断于 %ld/%ld B", job->name, sent, job->size);
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s 中断于 %ld/%ld B", job->name, sent, job->size);
    } else {
        const unsigned elapsed_ms =
            (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS);
        ESP_LOGI(TAG, "%s 发送完成 %ld B / %u ms", job->name, job->size, elapsed_ms);
    }

    httpd_req_async_handler_complete(job->req);
    fclose(job->fp);
    free(job->buf);
    free(job);
    s_sd_busy = false;
    vTaskDelete(NULL);
}

static esp_err_t sd_send_file(httpd_req_t *req, const char *dir, const char *name,
                              const char *ctype, const char *filename)
{
    /* 单飞：第二路下载直接 503，别和第一路抢 FATFS / WiFi 带宽 */
    if (s_sd_busy) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", AGENT_NO_CACHE);
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"busy\"}");
    }

    char path[64];
    snprintf(path, sizeof(path), "%s/%s", dir, name);

    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        /* 分清「卡没插」和「卡里没这个文件」：前者 503，后者 404 */
        struct stat st;
        const bool mounted = (stat("/sdcard", &st) == 0);
        httpd_resp_set_status(req, mounted ? "404 Not Found"
                                           : "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", AGENT_NO_CACHE);
        return httpd_resp_sendstr(req, mounted
                                  ? "{\"ok\":false,\"error\":\"no_asset\"}"
                                  : "{\"ok\":false,\"error\":\"no_storage\"}");
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "seek failed");
    }
    const long size = ftell(fp);
    rewind(fp);
    if (size <= 0) {
        fclose(fp);
        httpd_resp_set_status(req, "404 Not Found");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"no_asset\"}");
    }

    /* httpd_resp_set_hdr() 只存指针、不拷贝字符串，而异步任务是在 handler
     * 返回之后才真正把响应头写出去的。所以这里不能用栈上的数组，否则任务
     * 读到的是已经回收的栈。单飞保证同时只有一个下载在改这块静态缓冲。 */
    static char s_disp[64];
    snprintf(s_disp, sizeof(s_disp), "attachment; filename=\"%s\"", filename);

    /* 响应头必须在 handler 侧设完：任务里再设，分块响应头可能已经发出去了 */
    httpd_resp_set_type(req, ctype);
    httpd_resp_set_hdr(req, "Cache-Control", AGENT_NO_CACHE);
    httpd_resp_set_hdr(req, "Content-Disposition", s_disp);
    /* 不发 Content-Length：分块发送时 IDF 自己写 Transfer-Encoding: chunked，
     * 两个头同时出现是非法的 HTTP。客户端按分块收完即为完整文件，
     * 校验用下载后的字节数 + SHA1 与本地比（见验收 W16）。 */

    /* 先尝试把请求交给一次性任务，worker 好去服务别的接口。
     * 任一步失败都回退同步发送：安装包是装机必经路径，宁可卡住也不能装不上。 */
    httpd_req_t *copy = NULL;
    esp_err_t aerr = httpd_req_async_handler_begin(req, &copy);
    if (aerr == ESP_OK) {
        sd_job_t *job = calloc(1, sizeof(*job));
        uint8_t *buf = malloc(SD_CHUNK_SIZE);
        if (job != NULL && buf != NULL) {
            job->req = copy;
            job->size = size;
            job->fp = fp;
            job->buf = buf;
            snprintf(job->name, sizeof(job->name), "%s", name);

            s_sd_busy = true;
            if (xTaskCreate(sd_send_task, "sd_send", 4096, job,
                            tskIDLE_PRIORITY + 3, NULL) == pdPASS) {
                return ESP_OK;   /* 数据交给任务发，handler 立刻返回 */
            }
            s_sd_busy = false;
            ESP_LOGW(TAG, "%s 建发送任务失败，回退同步发送", name);
        } else {
            ESP_LOGW(TAG, "%s 异步上下文内存不足，回退同步发送", name);
        }
        free(buf);
        free(job);
        /* begin 成功过，无论后面哪步失败都得收尾，不能泄漏 */
        httpd_req_async_handler_complete(copy);
    } else {
        ESP_LOGW(TAG, "%s async begin 失败(%s)，回退同步发送", name,
                 esp_err_to_name(aerr));
    }

    s_sd_busy = true;
    const esp_err_t err = sd_send_stream(req, fp, size, name);
    s_sd_busy = false;
    fclose(fp);
    return err;
}

static esp_err_t agent_exe_get(httpd_req_t *req)
{
    return sd_send_file(req, SD_AGENT_DIR, SD_AGENT_EXE, "application/octet-stream",
                        "sta.exe");
}

static esp_err_t agent_inst_get(httpd_req_t *req)
{
    return sd_send_file(req, SD_AGENT_DIR, SD_AGENT_INST, "text/plain; charset=utf-8",
                        "inst.ps1");
}

static esp_err_t agent_uninst_get(httpd_req_t *req)
{
    return sd_send_file(req, SD_AGENT_DIR, SD_AGENT_UNINST, "text/plain; charset=utf-8",
                        "uninst.ps1");
}

static esp_err_t app_exe_get(httpd_req_t *req)
{
    return sd_send_file(req, SD_APP_DIR, SD_APP_EXE, "application/octet-stream",
                        "studio.exe");
}

static esp_err_t app_ver_get(httpd_req_t *req)
{
    return sd_send_file(req, SD_APP_DIR, SD_APP_VER, "text/plain; charset=utf-8",
                        "ver.txt");
}

static esp_err_t app_net_get(httpd_req_t *req)
{
    return sd_send_file(req, SD_APP_DIR, SD_APP_NET, "text/plain; charset=utf-8",
                        "net.txt");
}

esp_err_t agent_serve_register(httpd_handle_t server)
{
    if (server == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    httpd_uri_t sh_uri = {
        .uri = "/agent/install-linux.sh",
        .method = HTTP_GET,
        .handler = install_sh_get,
        .user_ctx = NULL,
    };
    httpd_uri_t tgz_uri = {
        .uri = "/agent/linux-agent.tar.gz",
        .method = HTTP_GET,
        .handler = agent_tgz_get,
        .user_ctx = NULL,
    };

    esp_err_t err = httpd_register_uri_handler(server, &sh_uri);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register install-linux.sh failed: %s", esp_err_to_name(err));
        return err;
    }
    err = httpd_register_uri_handler(server, &tgz_uri);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register linux-agent.tar.gz failed: %s", esp_err_to_name(err));
        return err;
    }

    /* B4b：Windows 三件套从 SD 卡托管（8.3 短名，见 SD_AGENT_* 宏） */
    httpd_uri_t sta_uri = {
        .uri = "/agent/sta.exe",
        .method = HTTP_GET,
        .handler = agent_exe_get,
        .user_ctx = NULL,
    };
    httpd_uri_t inst_uri = {
        .uri = "/agent/inst.ps1",
        .method = HTTP_GET,
        .handler = agent_inst_get,
        .user_ctx = NULL,
    };
    httpd_uri_t uninst_uri = {
        .uri = "/agent/uninst.ps1",
        .method = HTTP_GET,
        .handler = agent_uninst_get,
        .user_ctx = NULL,
    };
    const httpd_uri_t *sd_uris[] = { &sta_uri, &inst_uri, &uninst_uri };
    for (size_t i = 0; i < sizeof(sd_uris) / sizeof(sd_uris[0]); i++) {
        err = httpd_register_uri_handler(server, sd_uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", sd_uris[i]->uri,
                     esp_err_to_name(err));
            return err;
        }
    }

    /* B4c-2b：管理端与出厂资料也从 SD 托管，浏览器可先拿 APP 再接入 */
    httpd_uri_t app_exe_uri = {
        .uri = "/app/studio.exe",
        .method = HTTP_GET,
        .handler = app_exe_get,
        .user_ctx = NULL,
    };
    httpd_uri_t app_ver_uri = {
        .uri = "/app/ver.txt",
        .method = HTTP_GET,
        .handler = app_ver_get,
        .user_ctx = NULL,
    };
    httpd_uri_t app_net_uri = {
        .uri = "/app/net.txt",
        .method = HTTP_GET,
        .handler = app_net_get,
        .user_ctx = NULL,
    };
    const httpd_uri_t *app_uris[] = { &app_exe_uri, &app_ver_uri, &app_net_uri };
    for (size_t i = 0; i < sizeof(app_uris) / sizeof(app_uris[0]); i++) {
        err = httpd_register_uri_handler(server, app_uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", app_uris[i]->uri,
                     esp_err_to_name(err));
            return err;
        }
    }

    ESP_LOGI(TAG, "agent assets ready: sh %u B, tgz %u B; sd routes /agent/{sta.exe,inst.ps1,uninst.ps1} /app/{studio.exe,ver.txt,net.txt}",
             (unsigned)(install_sh_end - install_sh_start),
             (unsigned)(agent_tgz_end - agent_tgz_start));
    return ESP_OK;
}
