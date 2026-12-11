/*
 * OTA runtime: boot partition reporting, health confirmation and rollback.
 *
 * Firmware upload is intentionally outside M3A. This module only owns the
 * local PENDING_VERIFY lifecycle after a bootloader-selected image starts.
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"

typedef enum {
    OTA_RUNTIME_IDLE = 0,
    OTA_RUNTIME_PENDING_VERIFY,
    OTA_RUNTIME_VERIFIED,
    OTA_RUNTIME_FAILED,
} ota_runtime_state_t;

typedef struct {
    ota_runtime_state_t state;
    char base_version[16];
    char current_version[64];
    char running_slot[24];
    char next_update_slot[24];
    bool pending_verify;
    char message[128];
    char last_error[128];
} ota_runtime_status_t;

esp_err_t ota_runtime_init(void);

void ota_runtime_get_status(ota_runtime_status_t *out);

const char *ota_runtime_state_name(ota_runtime_state_t state);
