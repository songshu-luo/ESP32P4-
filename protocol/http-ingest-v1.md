# Smart Terminal HTTP Ingest v1

本文定义 Agent、云中转与 ESP32-P4 终端之间的唯一数据接入协议。固件、Windows Agent、Linux Agent 和 APP 对字段的解释以本文为准。

## 1. Transport

| 项目 | 约定 |
|---|---|
| Method | `POST` |
| Path | `/api/v1/ingest`；云中转使用 `/api/v1/cloud/ingest` |
| Content-Type | `application/json` |
| Body | 单个 UTF-8 JSON 对象，最大 8192 bytes |
| Auth | `Authorization: Bearer <32 位 hex 设备 token>` |
| Response | JSON；2xx 表示接收或重复，4xx/5xx 表示拒绝或暂时不可用 |

普通设备必须使用板子上已确认的 `device_id` 与 token。尚未完成屏幕确认的设备返回 `403 pending`。被删除、未登记或被禁用的设备不会写入快照。

## 2. HTTP Envelope

每个请求在业务信封外再包一层传输信封：

```json
{
  "device_id": "windows-main",
  "boot_id": "2f4a9c71d8e0",
  "seq": 42,
  "platform": "windows",
  "status": {
    "schema_version": 6,
    "device_id": "windows-main",
    "timestamp_utc": "2026-12-11T02:30:00Z",
    "message_id": "windows-main-42",
    "valid_for_seconds": 15,
    "payload": {
      "state": "online"
    }
  }
}
```

顶层字段：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `device_id` | string | 是 | `[a-z0-9-]`，长度 1 到 31 |
| `boot_id` | string | 是 | 每次 Agent 进程启动生成一次，建议 12 位十六进制 |
| `seq` | int | 是 | 同一 `boot_id` 内严格递增，从 1 开始 |
| `platform` | string | 是 | `windows`、`linux` 或 `cloud` |
| `metrics` | object | 二选一 | metrics 业务信封 |
| `status` | object | 二选一 | status 业务信封 |

每帧只能有一个 `metrics` 或 `status`。两者的业务信封字段相同。

## 3. Business Envelope

```json
{
  "schema_version": 6,
  "device_id": "windows-main",
  "timestamp_utc": "2026-12-11T02:30:00Z",
  "message_id": "windows-main-42",
  "valid_for_seconds": 15,
  "payload": {}
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| `schema_version` | int | 当前为 6；接收端接受 1 到 6 |
| `device_id` | string | 必须与 HTTP 顶层一致 |
| `timestamp_utc` | string | ISO-8601 UTC，秒级精度 |
| `message_id` | string | Agent 内可追踪的消息标识 |
| `valid_for_seconds` | int | 数据的有效期；超过该时间不得继续当作新鲜数据 |
| `payload` | object | status 或 metrics 内容 |

`timestamp_utc` 来自上报设备时钟。设备同时上报 `clock_synced=false` 时，终端应提示时间不可信。

## 4. Duplicate Handling

去重只使用 HTTP 顶层字段：

1. `boot_id` 相同且 `seq` 小于或等于上次接收值时，返回 HTTP 200，响应体 `dedup=true`，不解析、不提交快照。
2. `boot_id` 改变时视为 Agent 重启，`seq` 从新进程重新计算，源状态标记为重置。
3. 成功接收的新帧返回 HTTP 200，响应体 `dedup=false`。
4. Agent 发送队列按 `seq` 从小到大发送，避免后发帧先到导致前帧被去重。

## 5. Status Payload

```json
{
  "state": "online",
  "agent_version": "0.2.0",
  "hostname": "windows-main",
  "ips": ["192.168.0.21"],
  "uptime_seconds": 86123,
  "clock_synced": true
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| `state` | string | `online` 或 `offline` |
| `agent_version` | string | Agent 版本 |
| `hostname` | string | 主机名，最长 31 bytes |
| `ips` | string array | 本机在通往板子的网卡上的 IPv4 |
| `uptime_seconds` | int | 本机运行时长 |
| `clock_synced` | bool | 上报端是否认为系统时间可信 |

节奏：

- 正常运行时每 5 秒发送一帧，`valid_for_seconds=15`。
- 正常退出时补发一帧 `state=offline`。
- 异常退出没有 offline 帧，接收端依据有效期衰减为过期或离线。
- 不建议连续发送多帧 offline；有效期和状态机负责兜底。

状态判定优先级：

1. 板子本地网络不可用：显示未知。
2. 收到 `state=offline`：离线。
3. `state=online` 且在有效期内：在线。
4. `state=online` 但已超过有效期：过期，不得继续显示为在线。
5. 从未收到有效帧：未知。

在线状态和数据新鲜度是两个概念。设备可能在线，但某类指标已经过期。

## 6. Metrics Payload

```json
{
  "cpu": {
    "usage_percent": 12.4,
    "load1": 0.42,
    "load5": 0.35,
    "load15": 0.28,
    "cores": 8,
    "physical_cores": 4
  },
  "memory": {
    "total_bytes": 4089008128,
    "used_bytes": 1834567680,
    "used_percent": 44.9,
    "swap_used_percent": 0.0
  },
  "temperature": {
    "soc_celsius": 46.5,
    "max_celsius": 48.1,
    "zones": {
      "soc-thermal": 46.5
    }
  },
  "disk": {
    "path": "/",
    "total_bytes": 63000000000,
    "used_bytes": 12000000000,
    "used_percent": 19.0
  },
  "disks": [
    {
      "path": "C:\\",
      "total_bytes": 536873005056,
      "used_bytes": 243349258240,
      "used_percent": 45.3
    }
  ],
  "gpu": {
    "name": "NVIDIA GeForce RTX 4060 Laptop GPU",
    "usage_percent": 8.0,
    "temp_celsius": 43.0,
    "memory_used_bytes": 1288490188,
    "memory_total_bytes": 8585740288
  },
  "processes": [
    {
      "name": "browser",
      "cpu_percent": 12.4,
      "memory_bytes": 1932735283
    }
  ],
  "process_count": 214,
  "network": {
    "rx_bytes_per_sec": 8500,
    "tx_bytes_per_sec": 12300,
    "interfaces": [
      {
        "id": "ethernet",
        "name": "ethernet",
        "type": "wired",
        "status": "up",
        "link_mbps": 1000,
        "ip": "192.168.5.2",
        "rx_bytes_per_sec": 8500,
        "tx_bytes_per_sec": 12300
      }
    ],
    "active_id": "ethernet",
    "active_type": "wired"
  },
  "services": {
    "W32Time": "active"
  },
  "server_info": {
    "location": "Hong Kong, HK",
    "hostname": "cloud-srv-1",
    "os": "Ubuntu 22.04 LTS",
    "kernel": "5.15.0-185-generic",
    "cpu_model": "Intel(R) Xeon(R) CPU E5-2673 v4 @ 2.30GHz",
    "arch": "x86_64"
  },
  "uptime_seconds": 86123
}
```

单位：

- 百分比为 0 到 100 的浮点。
- 温度为摄氏浮点。
- 容量、显存与速率为字节或 bytes/s 整数。
- 负载为操作系统原始值。
- 字段读不到时使用 `null` 或不出现，不得用 0 冒充缺失数据。

常用子对象：

| 字段 | 说明 |
|---|---|
| `cpu.cores` | 逻辑处理器数 |
| `cpu.physical_cores` | 物理核数；读不到可为 `null` |
| `memory.swap_used_percent` | 平台没有独立 swap 时为 `null` |
| `temperature.zones` | 温区名到摄氏温度的映射，最多取 6 项 |
| `disk` | 主分区摘要 |
| `disks` | 固定分区列表，最多 4 项 |
| `gpu` | 显卡可选字段（含核显/SoC GPU）；没有 GPU 时可不出现 |
| `processes` | 进程摘要，最多 3 项 |
| `process_count` | 进程总数 |
| `network.interfaces` | 物理网卡列表，最多 2 项；每条含 `id`/`type`(wired\|wifi)/`status`/`link_mbps`/`ip` 与收发速率，`ip` 为该卡 IPv4（读不到为 null） |
| `network.active_id` | 当前默认出口对应的 `interfaces[].id` |
| `services` | 服务名到状态字符串的映射 |
| `checks` | 任务/健康状态数组，最多 5 项，每项含 `id`/`label`/`state`(ok\|warn\|down)/`detail`。云设备用它上报服务健康摘要 |
| `server_info` | 可选：云服务器基本身份信息（`location`/`hostname`/`os`/`kernel`/`cpu_model`/`arch`）。仅云设备上报，缺失时不显示。属于向后兼容的可选对象，旧接收端忽略即可，不单独 bump `schema_version` |

节奏：metrics 每 2 秒发送一帧，`valid_for_seconds=8`。较慢的采集项在 Agent 内缓存，不要求每个子字段都每 2 秒重新采样。

## 7. Responses and Errors

成功响应：

```json
{
  "ok": true,
  "accepted": true,
  "dedup": false
}
```

错误响应：

```json
{
  "ok": false,
  "error": "invalid_token"
}
```

| HTTP | `error` | 处理 |
|---|---|---|
| 400 | `empty_body` | 请求体为空 |
| 400 | `body_incomplete` | 请求体未读满 |
| 400 | `invalid_json` | JSON 无法解析 |
| 400 | `missing_device_id` | 信封缺 device_id |
| 400 | `missing_boot_id` | HTTP 外层缺 boot_id |
| 400 | `missing_seq` | HTTP 外层缺 seq |
| 400 | `bad_metrics` | metrics 业务信封不合格 |
| 400 | `bad_status` | status 业务信封不合格 |
| 401 | `invalid_token` | token 不匹配 |
| 403 | `unknown_device` | 设备未登记或已删除 |
| 403 | `pending` | 等待屏幕确认 |
| 403 | `disabled` | 设备已禁用 |
| 413 | `payload_too_large` | Body 超过 8192 bytes |
| 429 | `rate_limited` | 限流，退避后重试 |
| 500 | `internal` | 终端内部失败 |
| 503 | `no_token` | 终端尚未建立设备凭据 |
| 503 | `not_ready` | 数据层尚未就绪 |

Agent 对 400/413 丢弃当前帧；对 401/403/429/5xx 保留最新帧并退避重试。

## 8. Device List and Management API

设备列表与运行时管理仍使用板子 HTTP API：

| Method | Path | Auth | 说明 |
|---|---|---|---|
| `GET` | `/api/v1/devices` | admin token | 设备清单、状态与链路元信息 |
| `POST` | `/api/v1/devices` | admin token | 注册设备，可进入 pending |
| `PATCH` | `/api/v1/devices/{id}` | admin token | 启停设备或补录 MAC |
| `DELETE` | `/api/v1/devices/{id}` | admin token | 删除设备并清理快照 |
| `GET` | `/api/status` | 无 | 固件版本、运行槽、健康状态 |

`/api/v1/devices` 中的 `last_channel` 只允许 `http` 或 `none`。

## 9. OTA Upload API

APP 本地固件库校验 `SmartTerminal-<version>.zip` 后，把原始 `fw.bin` 流式上传到板子非活动 OTA 分区。全部接口使用 admin token：

| Method | Path | 说明 |
|---|---|---|
| `POST` | `/api/v1/ota/upload` | 上传原始镜像；请求头 `X-Firmware-Version`、`X-Firmware-SHA256`，大小由 `Content-Length` 给出 |
| `GET` | `/api/v1/ota/status` | 返回当前版本、槽位、状态、已接收字节、百分比、实际 SHA256 和错误 |
| `POST` | `/api/v1/ota/apply` | 仅允许应用已校验的 `ready` 镜像；切换启动分区并自动重启 |
| `POST` | `/api/v1/ota/cancel` | 丢弃 `ready` 状态的上传并恢复 OTA 临时暗屏 |

上传过程从第一笔 flash 写入前把物理背光锁定为 `0%`。失败、校验失败或取消时恢复用户当前亮度；成功调用 `apply` 后保持暗屏到重启。新固件启动时从 NVS 读取上次保存亮度并恢复，不固定使用 `80%`。

上传失败不切槽。新镜像启动后仍由本地四项自检和 120 秒失败回滚保护；旧槽保留到新固件通过自检。
