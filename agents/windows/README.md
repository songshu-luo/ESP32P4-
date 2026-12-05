# Windows 指标 Agent（纯 HTTP + device token）

把本机（Windows 11）的 CPU / 内存 / 磁盘 / 运行时长，直接 `POST` 到
ESP32 终端的 `/api/v1/ingest`，不需要 Hub、不需要 MQTT、不需要装 Python。

| 项目 | 值 |
| --- | --- |
| 传输 | HTTP `POST {BOARD_URL}/api/v1/ingest` |
| 鉴权 | `Authorization: Bearer <TOKEN>`（32 位 hex 设备 token） |
| status | 5 s 一帧，`valid_for_seconds=15`，`payload.state=online` |
| metrics | 2 s 一帧，`valid_for_seconds=8` |
| 限流 | 板子单设备 2 req/s；连续收到 2 帧才算 online |
| 离线 | 正常退出补发 `state=offline`；异常退出靠 `valid_for_seconds` 过期 |
| 日志 | `C:\ProgramData\SmartTerminal\logs\agent.log`（5 MB × 3 轮转，UTF-8） |

帧内容与采集节奏和 `protocol/topics-v1.md` 保持一致，只是把 MQTT 发布换成了
HTTP POST。`common/sender.py` 负责组外层信封、限流间隔、失败退避（1→2→4→8→16→30 s）、
429/403/401 处理与单槽保最新帧。

## 一条命令安装

把 `install-windows.ps1` 和单文件 exe（`SmartTerminalAgent.exe`）放在同一个目录，
用**管理员** PowerShell 执行：

```powershell
.\install-windows.ps1 -Board http://192.168.0.100 -Id windows-a1b2c3 -Token 0123456789abcdef0123456789abcdef
```

脚本会：

1. 把 exe 拷到 `C:\ProgramData\SmartTerminal\`；
2. 生成 `C:\ProgramData\SmartTerminal\agent.env`（UTF-8 无 BOM、LF，三行 `KEY=VALUE`）；
3. 用 `icacls` 只给 `SYSTEM` 和 `Administrators` 完全控制，去掉继承的用户权限；
4. 注册**开机计划任务** `SmartTerminalAgent`（`/SC ONSTART /RU SYSTEM`），
   先 `/Delete /F` 再 `/Create /F`，可反复执行；
5. `schtasks /Run` 立即启动，并打印 `/Query /V /FO LIST` 与 `LastTaskResult`。

结束后应看到「已启动，约 2 秒后板子上应出现该设备」。

> **注意：这是任务计划程序里的计划任务，不是 Windows 服务。**
> `services.msc` 里看不到它。查看/操作请用：
>
> ```powershell
> schtasks /Query /TN SmartTerminalAgent /V /FO LIST
> schtasks /Run   /TN SmartTerminalAgent
> schtasks /End   /TN SmartTerminalAgent
> ```

手工排障（不装任务，前台跑一帧）：

```powershell
C:\ProgramData\SmartTerminal\SmartTerminalAgent.exe `
    --config C:\ProgramData\SmartTerminal\agent.env --selftest
```

`--selftest` 只发一帧 status 和一帧 metrics，打印 HTTP 状态码与响应体前 200 字符。
两帧都 2xx 退出 0，否则退出 3。注意：`403 {"error":"pending"}` 表示板子已收到、
但设备还没激活（连续 2 帧 online 后才生效），首装时看到它属于正常；退出码会是 3。
`409 slots_full` / `429` 稍等重试即可。

## 配置

正式文件：`C:\ProgramData\SmartTerminal\agent.env`

```ini
BOARD_URL=http://192.168.0.100
DEVICE_ID=windows-a1b2c3
TOKEN=0123456789abcdef0123456789abcdef
```

三项都必填，缺任一项进程以退出码 2 结束，并在 stderr / 日志里写明缺哪个键、
应写进哪个文件。查找顺序（后者覆盖前者）：

1. 脚本同目录 `agent.env`（开发调试）
2. 旧路径 `%ProgramData%\taishan-hub\windows-agent.env`（兼容旧部署）
3. `%ProgramData%\SmartTerminal\agent.env`（正式）
4. 环境变量 `SMART_TERMINAL_BOARD` / `SMART_TERMINAL_ID` / `SMART_TERMINAL_TOKEN`
   （旧名 `PUSH_TARGET` / `WINDOWS_DEVICE_ID` / `DEVICE_TOKEN` 也认）
5. 命令行 `--board` / `--id` / `--token`（优先级最高）

`--config PATH` 可只读指定文件。`PUSH_MODE` 默认 `http`，只有老部署需要
`mqtt` / `both` 时才写；`MOSQUITTO_HOST` / `WINDOWS_AGENT_USER` /
`WINDOWS_AGENT_PASS` 现在都是可选项，纯 HTTP 部署不用配。

## 卸载

```powershell
.\uninstall-windows.ps1            # 停任务、删程序与日志，保留 agent.env（含 token）
.\uninstall-windows.ps1 -PurgeToken  # 连 agent.env / 设备 token 一起删
```

脚本先 `schtasks /End` 再 `/Delete /F`（任务不存在也继续），然后清理
`C:\ProgramData\SmartTerminal\`。

## SD 卡分发（8.3 短名）

板子的 FATFS **没开长文件名**，卡上的文件名必须是 8.3 短名：

| 卡上文件 | 来源 | 说明 |
| --- | --- | --- |
| `<盘>:\agent\sta.exe` | `dist\agent\SmartTerminalAgent.exe` | 单文件 exe |
| `<盘>:\agent\inst.ps1` | `install-windows.ps1` | 安装 |
| `<盘>:\agent\uninst.ps1` | `uninstall-windows.ps1` | 卸载 |

```powershell
.\push-agent-to-sd.ps1 -Drive E:
```

脚本会逐个打印字节数（用来和 `GET /agent/sta.exe` 的 `Content-Length` 对账），
并对每个文件名做 8.3 校验。到了目标机，进入卡上的 `agent` 目录执行：

```powershell
.\inst.ps1 -Board http://192.168.0.100 -Id windows-a1b2c3 -Token <32hex>
```

## 文件

| 文件 | 作用 |
| --- | --- |
| `windows_agent.py` | 主循环、信封构造、日志、`--selftest` |
| `metrics.py` | ctypes 采集（`GetSystemTimes` / `GlobalMemoryStatusEx` / `GetDiskFreeSpaceExW`） |
| `config.py` | 三要素配置加载（含旧键名兼容） |
| `../common/sender.py` | HTTP 组帧与发送 worker（协议已验收，不改） |
| `windows-agent.env.example` | 配置示例 |
| `install-windows.ps1` | 一条命令安装（拷贝 exe、写 env、ACL、建计划任务） |
| `uninstall-windows.ps1` | 卸载 |
| `push-agent-to-sd.ps1` | 推 exe 与脚本到 SD 卡，8.3 短名 |

运行时**不需要 Python**：交付物是单文件 exe。源码运行才需要 Python 3.11；
`paho-mqtt` 是可选的（只影响是否同时走 MQTT，纯 HTTP 不装也能跑）。

## 字段约定（哪些是 null）

| 字段 | 本机取值 | 原因 |
| --- | --- | --- |
| `cpu.usage_percent` | 数值 | `GetSystemTimes` 两次采样差值；刚启动第一帧为 `null` |
| `cpu.load1/5/15` | **`null`** | Windows 没有 loadavg，不拿 CPU 使用率冒充 |
| `memory.swap_used_percent` | **`null`** | Windows 的 pagefile 混着物理内存，算出来是错的 |
| `temperature.*` | **`null`** | 普通权限读不到 CPU 传感器，不编数字 |
| `services` | 由 `WINDOWS_SERVICES` 决定 | 查不到的服务不出现在结果里 |

屏幕侧规则：字段为 `null` 显示 `--`，绝不显示 `0`。

## 时间同步的判断

`status.payload.clock_synced` 读注册表
`HKLM\SYSTEM\CurrentControlSet\Services\W32Time\Config\LastKnownGoodTime`
（REG_QWORD，FILETIME），超过 7 天没同步则给 `false`。

**不用 `w32tm /query /status`**：它的输出随系统语言变化，中文系统上是
本地化文本，解析必错（本项目踩过）。

## 日志里怎么看

```
启动：device=windows-a1b2c3 board=http://192.168.0.100 mode=http paho=no python=3.11.9
HTTP 双发已启用：mode=http target=http://192.168.0.100 platform=windows boot_id=a1b2c3d4e5f6
HTTP 汇总：ok=120 fail=0 drop_local=3 drop_big=0 当前退避=1.0s     ← 每 60 s 一行
HTTP 401：DEVICE_TOKEN 无效，保留最新帧，30 s 后重试
HTTP 403：设备未登记或已禁用，保留最新帧，30 s 后重试
HTTP 429：被固件限流，N s 后重试
HTTP 已恢复（status 帧送达）
```

`drop_local` 涨说明 HTTP 发得比采集慢（正常只在断网时出现）；`drop_big` 涨说明
单帧超过固件的 8 KiB 上限，那是采集端字段膨胀，需要减字段而不是调超时。