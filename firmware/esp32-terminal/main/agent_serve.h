/*
 * /agent/ 静态分发（M2b B2a）
 *
 * 板子自带被控端安装资产，让客户「一条命令」就能装：
 *
 *   GET /agent/install-linux.sh      一键安装脚本
 *   GET /agent/linux-agent.tar.gz    agent 负载（py + env 示例）
 *
 * 两个文件都以 EMBED_FILES 编进固件（见 main/CMakeLists.txt），
 * 由 tools/pack_agent_assets.sh 从仓库 agents/ 目录生成，
 * **改 agent 源码后必须重跑该脚本 + 重新编译烧录**，否则板子发的还是旧脚本。
 *
 * 鉴权：两个 URI 都**不校验 token**，与 /（OTA 网页）同级。
 * 理由：安装脚本本身不含任何密钥，token 由 APP 生成后通过参数传给目标机；
 * 加鉴权反而让「curl 一条命令」变成两步。
 */
#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

/**
 * @brief 在已有 httpd 实例上注册 2 条 /agent/ URI
 *
 * 必须在 httpd_start() 之后调用；任一注册失败返回错误，
 * 由调用方（ota_web.c）决定停掉 httpd。
 */
esp_err_t agent_serve_register(httpd_handle_t server);
