/*
 * 设备数据源配置（本期只预留接口，不改变任何现有行为）
 *
 * 数据来源分三种：
 *   - AGENT  由上位机 Agent 通过 HTTP 上报（当前唯一实现的路径）；
 *   - DIRECT 终端直接探测设备（预留，本期未实现）；
 *   - RELAY  经过跨网 Relay 转发（预留，本期未实现）。
 *
 * 本期约定：配置写成 DIRECT 时，UI 显示「未启用探测」；
 * 配置写成 RELAY 时，按 AGENT 同一条路径处理。三种取值都不会
 * 改变现有 AGENT 链路的解析与显示逻辑。
 */

#pragma once

typedef enum {
    DEVICE_SOURCE_AGENT = 0,   /*!< Agent 上报（唯一实现） */
    DEVICE_SOURCE_DIRECT = 1,  /*!< 直接探测（预留；UI 显示「未启用探测」） */
    DEVICE_SOURCE_RELAY = 2,   /*!< 跨网 Relay（预留；按 AGENT 同路径处理） */
} device_source_t;
