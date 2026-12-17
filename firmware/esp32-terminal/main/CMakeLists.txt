# app_params.h 由 Esp32Studio 生成且不入库，缺失时回落到默认值，保证空仓库可编译
if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/app_params.h")
    configure_file(
        "${CMAKE_CURRENT_LIST_DIR}/app_params_default.h"
        "${CMAKE_CURRENT_LIST_DIR}/app_params.h"
        COPYONLY)
endif()

# device_display.h 同理：Esp32Studio 生成的设备清单，缺失时用工厂默认值兜底
if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/device_display.h")
    configure_file(
        "${CMAKE_CURRENT_LIST_DIR}/device_display_default.h"
        "${CMAKE_CURRENT_LIST_DIR}/device_display.h"
        COPYONLY)
endif()

idf_component_register(SRCS "main.c" "app_ui.c" "ui_page_overview.c" "ui_page_monitor.c"
                            "ui_page_settings.c" "app_settings.c" "settings_store.c" "log_ring.c"
                            "ui_page_placeholder.c" "ui_screensaver.c" "wall_sd.c" "background.c"
                            "eth_link.c" "device_registry.c" "device_metrics.c" "device_status.c"
                            "device_ingest.c" "time_sync.c" "device_auth.c" "http_ingest.c"
                            "device_store.c" "device_pending.c"
                            "api_logs.c" "log_file.c"
                            "ota_runtime.c" "ota_upload.c" "http_server.c" "agent_serve.c"
                            "fonts/lv_font_cjk_16.c" "fonts/lv_font_cjk_20.c" "fonts/lv_font_cjk_28.c"
                       INCLUDE_DIRS "." "fonts"
                       REQUIRES esp32_p4_function_ev_board esp_lvgl_port esp_eth esp_netif esp_event json
                                esp_http_server app_update esp_app_format mbedtls
                                esp_driver_jpeg fatfs
                                nvs_flash esp_driver_usb_serial_jtag
                       PRIV_REQUIRES spi_flash esp_timer esp_psram esp_hw_support lwip
                       # /agent/ 分发的安装资产（M2b B2a）：由 tools/pack_agent_assets.sh
                       # 从仓库 agents/ 生成。改 agent 源码后必须重跑脚本 + 重新烧录。
                       EMBED_FILES "agent_assets/install-linux.sh"
                                   "agent_assets/linux-agent.tar.gz")

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    TERMINAL_BASE_VERSION="${TERMINAL_BASE_VERSION}"
    TERMINAL_FULL_VERSION="${TERMINAL_FULL_VERSION}"
    TERMINAL_BUILD_UTC="${TERMINAL_BUILD_UTC}"
    TERMINAL_GIT_COMMIT="${TERMINAL_GIT_COMMIT}")
