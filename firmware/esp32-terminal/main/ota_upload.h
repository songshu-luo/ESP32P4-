#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

/**
 * Register the admin-protected app upload API:
 *   POST /api/v1/ota/upload
 *   GET  /api/v1/ota/status
 *   POST /api/v1/ota/apply
 *   POST /api/v1/ota/cancel
 */
esp_err_t ota_upload_register(httpd_handle_t server);
