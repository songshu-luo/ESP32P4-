/*
 * Local HTTP service for the M3A HTTP-only firmware.
 *
 * Owns one httpd instance and registers the management page, read-only
 * status endpoint, existing /api/v1 device APIs, diagnostics and /agent assets.
 */

#include "http_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"

#include "agent_serve.h"
#include "eth_link.h"
#include "http_ingest.h"
#include "ota_runtime.h"
#include "ota_upload.h"

static const char *TAG = "http_server";

static httpd_handle_t s_server;
static bool s_started;
static volatile bool s_ready;

static const char INDEX_HTML[] =
"<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>Smart Terminal</title>"
"<style>"
"body{font-family:system-ui,-apple-system,'Segoe UI',sans-serif;margin:0;padding:24px;background:#10141c;color:#e8edf5}"
"h1{font-size:22px;margin:0 0 18px}.card{background:#1b2230;border:1px solid #2b3547;"
"border-radius:8px;padding:18px;max-width:640px}.row{display:flex;justify-content:space-between;"
"gap:16px;padding:8px 0;border-bottom:1px solid #263041}.row:last-child{border-bottom:0}"
".label{color:#93a1b8}.value{font-weight:600;text-align:right;word-break:break-all}"
".note{color:#b9c6d8;font-size:13px;margin:10px 0 0;line-height:1.6}.links{display:flex;"
"flex-wrap:wrap;gap:10px;margin-top:12px}.links a{color:#0b0f16;background:#7fb2ff;"
"text-decoration:none;padding:10px 14px;border-radius:8px;font-weight:600}"
".links a.alt{background:#2b3547;color:#e8edf5}"
"</style></head><body><div class='card'><h1>获取软件</h1>"
"<div class='row'><span class='label'>固件版本</span><span class='value' id='ver'>-</span></div>"
"<div class='row'><span class='label'>运行槽</span><span class='value' id='slot'>-</span></div>"
"<p class='note'>第一次使用先下载 Windows 管理端，再按被控端系统下载对应安装文件。</p>"
"<div class='links'><a href='/app/studio.exe'>下载管理端（Windows）</a>"
"<a class='alt' href='/agent/sta.exe'>Windows agent</a>"
"<a class='alt' href='/agent/inst.ps1'>Windows 安装脚本</a>"
"<a class='alt' href='/agent/linux-agent.tar.gz'>Linux agent</a>"
"<a class='alt' href='/agent/install-linux.sh'>Linux 安装脚本</a>"
"<a class='alt' href='/app/ver.txt'>版本与哈希</a>"
"<a class='alt' href='/app/net.txt'>出厂网络参数</a></div></div>"
"<script>"
"fetch('/api/status',{cache:'no-store'}).then(r=>r.json()).then(j=>{"
"document.getElementById('ver').textContent=j.current_version||'-';"
"document.getElementById('slot').textContent=j.running_slot||'-'"
"}).catch(()=>{document.getElementById('ver').textContent='无法读取状态'})"
"</script></body></html>";

static esp_err_t index_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, INDEX_HTML, strlen(INDEX_HTML));
}

static esp_err_t status_handler(httpd_req_t *req)
{
    ota_runtime_status_t runtime;
    ota_runtime_get_status(&runtime);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "no memory");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "product", "SmartTerminal");
    cJSON_AddStringToObject(root, "hardware_id", "esp32-p4-16mb");
    cJSON_AddNumberToObject(root, "protocol_version", 1);
    cJSON_AddStringToObject(root, "version", runtime.base_version);
    cJSON_AddStringToObject(root, "current_version", runtime.current_version);
    cJSON_AddStringToObject(root, "state",
                            ota_runtime_state_name(runtime.state));
    cJSON_AddBoolToObject(root, "pending_verify", runtime.pending_verify);
    cJSON_AddStringToObject(root, "running_slot", runtime.running_slot);
    cJSON_AddStringToObject(root, "next_update_slot",
                            runtime.next_update_slot);
    cJSON_AddStringToObject(root, "message", runtime.message);
    cJSON_AddStringToObject(root, "last_error", runtime.last_error);
    cJSON_AddNumberToObject(root, "http_port", 80);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "json failed");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_send(req, json, strlen(json));
    free(json);
    return err;
}

static void stop_failed_server(void)
{
    if (s_server != NULL) {
        httpd_stop(s_server);
        s_server = NULL;
    }
    s_started = false;
    s_ready = false;
}

static void http_server_task(void *arg)
{
    (void)arg;

    for (int waited_ms = 0; waited_ms < 30000; waited_ms += 200) {
        if (esp_netif_get_handle_from_ifkey("ETH_DEF") != NULL) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 28;
    config.stack_size = 5120;
    config.uri_match_fn = httpd_uri_match_wildcard;

    if (httpd_start(&s_server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        stop_failed_server();
        vTaskDelete(NULL);
        return;
    }

    const httpd_uri_t index_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = index_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t status_uri = {
        .uri = "/api/status",
        .method = HTTP_GET,
        .handler = status_handler,
        .user_ctx = NULL,
    };

    if (httpd_register_uri_handler(s_server, &index_uri) != ESP_OK ||
        httpd_register_uri_handler(s_server, &status_uri) != ESP_OK ||
        http_api_register(s_server) != ESP_OK ||
        ota_upload_register(s_server) != ESP_OK ||
        agent_serve_register(s_server) != ESP_OK) {
        ESP_LOGE(TAG, "URI registration failed; stopping server");
        stop_failed_server();
        vTaskDelete(NULL);
        return;
    }

    s_ready = true;
    ESP_LOGI(TAG, "HTTP service ready");

    char ip[16] = {0};
    for (;;) {
        eth_link_status_t st;
        eth_link_get_status(&st);
        if (st.ip[0] != '\0') {
            snprintf(ip, sizeof(ip), "%s", st.ip);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    ESP_LOGI(TAG, "management page: http://%s/", ip);
    vTaskDelete(NULL);
}

bool http_server_ready(void)
{
    return s_ready;
}

esp_err_t http_server_start_async(void)
{
    if (s_started) {
        return ESP_OK;
    }
    s_started = true;
    s_ready = false;
    if (xTaskCreate(http_server_task, "http_server", 4096, NULL, 4, NULL) != pdPASS) {
        s_started = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
