# HTTP 架构与部署

## 1. 当前链路

```text
Windows / Linux / 云端 Agent
        |
        | POST + Bearer device token
        v
ESP32-P4 终端 HTTP 服务 :80
        |
        +-- /api/v1/ingest        普通设备上报
        +-- /api/v1/cloud/ingest  云中转上报
        +-- /api/v1/devices       设备清单与管理
        +-- /api/v1/ota/*         APP 中转 OTA
        +-- /api/status           版本、槽位、健康状态
        +-- /、/app/*、/agent/*   管理页与安装资产
        |
        v
同一份内存快照 -> 总览页 / 监控页 / 设置页
```

每台 Agent 直接连接板子的局域网地址。独显、CPU、内存、磁盘、网卡和服务状态都由被控机本地采集，板子只接收、去重、解析和展示。

## 2. 网络口径

| 场景 | 地址 |
|---|---|
| 当前现场（2026-12-15） | 网关 `192.168.5.1`，板子 `192.168.5.5` |
| 旧 M3A 实机改造验收（2026-12-11） | 板子 `192.168.0.100` |
| 出厂固定网络（2026-12-17 起） | 网关 `192.168.5.1`，板子 `192.168.5.5` |
| 对时（`0.3.7` 起） | Windows 校时（只认 `windows-main` 帧内 `timestamp_utc`），NTP 已停用 |

2026-12-15 在当前现场对三路 HTTP 上报连续采样通过；2026-12-17 又验收了 DHCP 保留、重启持久性、断 WAN 与恢复、Windows 校时，出厂网段定为 `192.168.5.0/24`。已有设备换网优先保留设备登记，只更新 `BOARD_URL`；Windows 云中转复用该字段，另依赖公网 `/metrics`。

板子上电后先建立以太网链路，再由 DHCP 获取地址。HTTP 服务在后台任务中等待 `ETH_DEF`，不阻塞屏幕启动。在线灯同时要求链路可用、IP 已取得，并参考各设备的新鲜度。

被控 Linux 机器的有线、无线地址不是写死的。`0.3.8` 起 Agent 会按实际连接质量分别选择一张有线网卡和一张无线网卡，再通过 `ip -4` 自动读取每张卡的 IPv4。泰山派同时存在空的 `wlan0` 和已连接的 `wlan1` 时，会选 `wlan1`。屏幕网络卡分别显示“有线 / 无线”；未接入的接口显示“未接入”，无法读取的字段显示 `--`。

## 3. HTTP 服务

| Method | Path | Auth | 用途 |
|---|---|---|---|
| `GET` | `/` | 无 | 设备管理页与软件下载入口 |
| `GET` | `/api/status` | 无 | 固件版本、运行槽、健康状态 |
| `POST` | `/api/v1/ingest` | device token | 普通 Agent 上报 |
| `POST` | `/api/v1/cloud/ingest` | cloud token | 云中转上报 |
| `GET` | `/api/v1/devices` | admin token | 设备清单 |
| `POST` | `/api/v1/devices` | admin token | 注册设备 |
| `PATCH` | `/api/v1/devices/{id}` | admin token | 启停或补录 MAC |
| `DELETE` | `/api/v1/devices/{id}` | admin token | 删除设备 |
| `POST` | `/api/v1/ota/upload` | admin token | 上传原始固件到非活动槽 |
| `GET` | `/api/v1/ota/status` | admin token | 查询 OTA 状态和进度 |
| `POST` | `/api/v1/ota/apply` | admin token | 切槽并重启 |
| `POST` | `/api/v1/ota/cancel` | admin token | 取消待应用上传 |
| `GET` | `/agent/*` | 无 | Agent 安装包与脚本 |
| `GET` | `/app/*` | 无 | 管理端与版本文件 |

旧的无鉴权服务器拉取升级入口和网页升级控制区不在活动服务中。当前 OTA 由 APP 本地固件库发起，所有 `/api/v1/ota/*` 接口都需要 admin token。上传阶段背光固定为 `0%`；失败或取消恢复用户当前亮度，成功后保持暗屏到重启。启动时系统读取 NVS 中上次保存的亮度并恢复。

## 4. 身份与权限

| 凭据 | 用途 | 保存位置 |
|---|---|---|
| device token | Agent 上报单台设备 | 目标机 `agent.env`；板子 NVS |
| admin token | 设备管理与本地 OTA 接口 | APP 本地配置 |
| cloud token | 云中转设备上报 | 云服务器本地 env |

设备注册后会在屏幕弹出确认。确认前设备状态为 `pending`，上报返回 `403 pending`；确认后 token 生效。设备被删除或禁用后，后续上报返回 `403 unknown_device` 或 `403 disabled`。

真实 token、密码和 `sdkconfig.secrets` 不得写入仓库、文档、日志或发布包。

## 5. Agent 部署

### Windows

安装目录是 `C:\ProgramData\SmartTerminal`，配置与日志同目录：

```text
C:\ProgramData\SmartTerminal\
  SmartTerminalAgent.exe
  agent.env
  logs\agent.log
```

计划任务名称是 `SmartTerminalAgent`。安装脚本会重建任务、限制配置文件 ACL，并立即启动一次。

### Linux

安装目录是 `/opt/smart-terminal-agent`，配置是 `/etc/smart-terminal-agent/agent.env`，systemd 单元是 `smart-terminal-agent.service`。

板子内嵌的 Linux 资产由以下命令重新生成：

```bash
cd ~/esp32_workspace/"Smart terminal"
bash tools/pack_agent_assets.sh
```

修改 `agents/linux` 或 `agents/common` 后必须重跑该脚本并重新构建固件。

## 6. 状态与新鲜度

- 普通设备 status 每 5 秒一帧，有效期 15 秒。
- metrics 每 2 秒一帧，有效期 8 秒。
- Linux 网卡每个类型最多上报一张代表网卡，并携带该网卡自动获取的 `ip`。
- GPU 缺失时显示 `--`；Mali GPU 已接入，NPU 尚未接入。
- 网络断开时，总览在线灯不得继续显示旧数据为绿色。
- 设备超过有效期后显示过期，不继续显示为在线。
- 显式 offline 帧用于正常退出；异常退出由有效期衰减兜底。

协议字段与错误码见 `protocol/http-ingest-v1.md`。
