# ESP32-P4 智能终端

ESP32-P4 + 7 寸屏的独立设备状态终端。Windows、Linux 和云中转 Agent 通过局域网 HTTP 把设备状态与指标直接上报给板子，屏幕一屏展示多台设备，不依赖电脑主机常驻。

当前活动分支是 M3A 唯一 HTTP 固件基线：

- 基础版本：`0.3.12`
- 当前实机：`0.3.12+20261217-9282c67`，`state=idle`（启动自检已通过）、`running_slot=ota_1`、`pending_verify=false`
- 固件传输：仅 HTTP
- OTA 分区：`ota_0` / `ota_1`，各 4 MB
- APP 中转 OTA：本地固件库校验后，通过 admin 鉴权 HTTP 接口上传到非活动分区
- 健康确认：`PENDING_VERIFY` 本地四项自检，120 秒失败回滚
- 升级显示：上传开始后背光锁定 `0%`；失败/取消恢复当前亮度，成功后保持暗屏到重启
- 启动亮度：读取 NVS 中上次保存的用户亮度，不再固定恢复 `80%`
- 管理页：`http://<board-ip>/`
- 状态接口：`GET /api/status`
- 数据接口：`POST /api/v1/ingest`

`0.3.8` 起，Linux Agent 会分别选择实际在用的有线、无线网卡并自动读取各自 IPv4；不再按网卡名排序取第一张。泰山派同时有 `wlan0` / `wlan1` 时，连接路由器的 `wlan1` 会被选中。Mali GPU 从 sysfs/devfreq 读取利用率；NPU 尚未接入。

## 目录

```text
Smart terminal/
├── README.md
├── firmware/esp32-terminal/        ESP-IDF 固件工程
├── agents/windows/                 Windows 指标 Agent
├── agents/linux/                   Linux 指标 Agent
├── agents/common/                  HTTP 发送队列
├── protocol/http-ingest-v1.md      HTTP 接入协议
├── tools/
│   ├── build_release.sh            唯一构建入口
│   └── pack_agent_assets.sh        重生成板内 Linux Agent 资产
├── docs/HTTP架构与部署.md
├── docs/构建与发布.md
├── docs/烧录与回滚.md
└── docs/HTTP排障.md
```

## 环境

| 项目 | 值 |
|---|---|
| 编译 | WSL2 Ubuntu 24.04，ESP-IDF v5.4.x |
| 工程 | `~/esp32_workspace/Smart terminal/firmware/esp32-terminal` |
| 板卡 | ESP32-P4-Function-EV-Board V1.5.2 |
| Flash | 16 MB |
| 屏幕 | 1024 x 600，EK79007 + GT911 |
| 当前实机地址（2026-12-15） | `192.168.5.5`，网关 `192.168.5.1` |
| 旧验收地址（2026-12-11） | `192.168.0.100` |
| 出厂标准地址（2026-12-17 起） | `192.168.5.5`，网关 `192.168.5.1` |

新路由器上的 Windows、泰山派和云中转已恢复 HTTP 上报。2026-12-17 起出厂标准与现场统一为 `192.168.5.0/24`（路由器 `192.168.5.1`、板子 `192.168.5.5`），并已验收 DHCP 保留、重启、断 WAN；对时改用 Windows 校时（`0.3.7`），不再使用 NTP。其他环境用板子屏幕显示的实际地址。

## 构建与发布

```bash
cd ~/esp32_workspace/"Smart terminal"
bash tools/build_release.sh
```

脚本从 `firmware/esp32-terminal/version.txt` 读取唯一基础版本，重建 `sdkconfig`，加载 ESP-IDF，完成编译并生成：

```text
firmware/esp32-terminal/dist/SmartTerminal-0.3.12/
  fw.bin
  release.json

firmware/esp32-terminal/dist/SmartTerminal-0.3.12.zip
```

`release.json` 使用 schema 1，包含产品、硬件、基础版本、渠道、大小、SHA256、协议版本、构建时间、提交号和备注。同一基础版本不允许出现不同 SHA256；需要重新发布时递增 PATCH。

修改 `main/` 下中文文案后先运行：

```bash
cd firmware/esp32-terminal
bash tools/gen_cjk_font.sh
```

修改 `agents/linux` 或 `agents/common` 后先运行：

```bash
cd ~/esp32_workspace/"Smart terminal"
bash tools/pack_agent_assets.sh
```

## Agent 安装

### Windows

把 `install-windows.ps1` 与 `SmartTerminalAgent.exe` 放在同一目录，用管理员 PowerShell 执行：

```powershell
.\install-windows.ps1 `
  -Board http://192.168.5.5 `
  -Id windows-a1b2c3 `
  -Token 0123456789abcdef0123456789abcdef
```

正式配置与日志在 `C:\ProgramData\SmartTerminal\`，计划任务名称是 `SmartTerminalAgent`。

### Linux

板子接入向导会给出带设备 ID 与 token 的安装命令。手写形式：

```bash
curl -fsSL http://<board-ip>/agent/install-linux.sh \
  | sudo sh -s -- --id linux-3f2a91 --token <32-hex-token> --board http://<board-ip>
```

正式配置在 `/etc/smart-terminal-agent/agent.env`，程序在 `/opt/smart-terminal-agent`。

## HTTP 接口

| Method | Path | 说明 |
|---|---|---|
| `GET` | `/` | 管理页与软件下载 |
| `GET` | `/api/status` | 版本、运行槽、健康状态 |
| `POST` | `/api/v1/ingest` | 设备上报 |
| `POST` | `/api/v1/cloud/ingest` | 云中转上报 |
| `GET` | `/api/v1/devices` | 设备清单 |
| `POST` | `/api/v1/devices` | 注册设备 |
| `PATCH` | `/api/v1/devices/{id}` | 启停或补录 MAC |
| `DELETE` | `/api/v1/devices/{id}` | 删除设备 |
| `POST` | `/api/v1/ota/upload` | APP 上传原始 `fw.bin`，admin 鉴权 |
| `GET` | `/api/v1/ota/status` | 查询上传、校验、应用状态 |
| `POST` | `/api/v1/ota/apply` | 切换启动分区并重启 |
| `POST` | `/api/v1/ota/cancel` | 取消待应用上传 |
| `GET` | `/agent/*` | Agent 安装资产 |
| `GET` | `/app/*` | 管理端与版本文件 |

字段、鉴权、去重和错误码见 `protocol/http-ingest-v1.md`。

## USB 烧录与回滚

首次迁移、改分区表、救砖或现场恢复使用四件套：

```text
bootloader.bin
partition-table.bin
ota_data_initial.bin
esp32_terminal.bin
```

详细地址与命令见 `docs/烧录与回滚.md`。已知 M2c 过渡镜像保留在：

```text
board/镜像/20261209-140100
```

不要删除该目录。它是活动和代码验收失败时的 USB 恢复路径。

当前已验证的应用层 OTA 由 Windows APP 发起：APP 先校验 ZIP、`release.json`、大小和 SHA256，再把 `fw.bin` 上传到备用分区。上传与校验失败不切槽；新固件启动自检失败时自动回滚。`v0.3.12-m3a-20261217` 标签与分支已推送，与远端同步。

## 安全边界

- `sdkconfig.secrets`、真实 token 与目标机 env 不入库、不打日志、不进发布包。
- 发布 ZIP 只能包含 `fw.bin` 和 `release.json`。
- 构建脚本只使用 `sdkconfig.defaults`，不读取 secrets 文件。
- 管理端源码目录 `studio/` 与固件版本分别管理。

部署、构建、烧录与排障分别见 `docs/` 下的四份当前文档。
