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

#include "esp_log.h"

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

    ESP_LOGI(TAG, "agent assets ready: sh %u B, tgz %u B",
             (unsigned)(install_sh_end - install_sh_start),
             (unsigned)(agent_tgz_end - agent_tgz_start));
    return ESP_OK;
}
