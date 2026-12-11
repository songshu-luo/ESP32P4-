/*
 * 网络地址集中配置（Phase 0：硬编码 IP 收敛）
 * 产品网络的目标网关为 192.168.50.1；实际 NTP 可用性由现场路由器确认。
 */
#pragma once

/* NTP 服务器（产品网络网关） */
#define NET_CFG_NTP_SERVER          "192.168.50.1"
