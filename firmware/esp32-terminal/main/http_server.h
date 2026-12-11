#pragma once

#include <stdbool.h>

#include "esp_err.h"

esp_err_t http_server_start_async(void);

bool http_server_ready(void);
