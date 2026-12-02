/*
 * 网络地址集中配置（Phase 0：硬编码 IP 收敛）
 * 开发环境默认指向泰山派 192.168.0.156；产品化换网段时只改本文件一处。
 * 说明：MQTT 回退 IP 仍由 Kconfig(TERMINAL_MQTT_HOST_FALLBACK_IP) 管理，
 *       产品版默认不启用 MQTT，故不纳入本文件（见《产品化设备接入方案》D15）。
 */
#pragma once

/* NTP 服务器（开发环境为泰山派 chrony/ntpd） */
#define NET_CFG_NTP_SERVER          "192.168.0.156"

/* OTA 清单地址（泰山派只读 HTTP 服务 /home/lckfb/esp32-ota） */
#define NET_CFG_OTA_MANIFEST_URL    "http://192.168.0.156:8080/version.json"