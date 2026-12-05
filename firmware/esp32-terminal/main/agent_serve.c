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
#define SD_CHUNK_SIZE   (8192)
#define SD_AGENT_EXE    "sta.exe"
#define SD_AGENT_INST   "inst.ps1"
#define SD_AGENT_UNINST "uninst.ps1"

/**
 * 把卡上的一个文件流式发出去。
 *
 * 为什么不一次性 fread 整个文件：安装包 ~15 MB，内部 RAM 装不下，PSRAM 也没必要
 * 占着；而且长读会把 httpd 任务和日志写盘（log_file）一起卡住。
 * 每次 8 KB + 块间 vTaskDelay(1)，让出 CPU 给 ingest / LVGL（B4b-D16）。
 * 注意缓冲区走堆不走栈：httpd 任务栈只有几 KB。
 */
static esp_err_t sd_send_file(httpd_req_t *req, const char *name,
                              const char *ctype, const char *filename)
{
    char path[64];
    snprintf(path, sizeof(path), "%s/%s", SD_AGENT_DIR, name);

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

    char disp[80];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", filename);

    httpd_resp_set_type(req, ctype);
    httpd_resp_set_hdr(req, "Cache-Control", AGENT_NO_CACHE);
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    /* 不发 Content-Length：分块发送时 IDF 自己写 Transfer-Encoding: chunked，
     * 两个头同时出现是非法的 HTTP。客户端按分块收完即为完整文件，
     * 校验用下载后的字节数 + SHA1 与本地比（见验收 W16）。 */

    uint8_t *buf = malloc(SD_CHUNK_SIZE);
    if (buf == NULL) {
        fclose(fp);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }

    long sent = 0;
    esp_err_t err = ESP_OK;
    while (sent < size) {
        const size_t want = (size_t)((size - sent) < SD_CHUNK_SIZE
                                     ? (size - sent) : SD_CHUNK_SIZE);
        const size_t got = fread(buf, 1, want, fp);
        if (got == 0) {
            break;   /* 读到一半失败：靠 Content-Length 让客户端自己判残缺 */
        }
        err = httpd_resp_send_chunk(req, (const char *)buf, (ssize_t)got);
        if (err != ESP_OK) {
            break;   /* 客户端断了，正常情况，不用刷错误日志 */
        }
        sent += (long)got;
        vTaskDelay(1);   /* 让出 CPU：别把 HTTP 服务和日志写盘一起饿死 */
    }

    free(buf);
    fclose(fp);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s aborted after %ld/%ld B", name, sent, size);
        return err;
    }
    /* 结束分块传输；即便是固定 Content-Length 也调用一次，语义上收尾 */
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t agent_exe_get(httpd_req_t *req)
{
    return sd_send_file(req, SD_AGENT_EXE, "application/octet-stream",
                        "sta.exe");
}

static esp_err_t agent_inst_get(httpd_req_t *req)
{
    return sd_send_file(req, SD_AGENT_INST, "text/plain; charset=utf-8",
                        "inst.ps1");
}

static esp_err_t agent_uninst_get(httpd_req_t *req)
{
    return sd_send_file(req, SD_AGENT_UNINST, "text/plain; charset=utf-8",
                        "uninst.ps1");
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

    ESP_LOGI(TAG, "agent assets ready: sh %u B, tgz %u B, sd routes /agent/{sta.exe,inst.ps1,uninst.ps1}",
             (unsigned)(install_sh_end - install_sh_start),
             (unsigned)(agent_tgz_end - agent_tgz_start));
    return ESP_OK;
}
