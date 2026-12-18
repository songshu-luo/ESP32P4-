# HTTP 排障

## 1. 先确认板子

```bash
curl -fsS http://<board-ip>/api/status
curl -fsS http://<board-ip>/api/v1/devices \
  -H "Authorization: Bearer <admin-token>"
```

`/api/status` 应返回产品、硬件、版本、运行槽、健康状态和 80 端口。当前基线应看到 `0.3.12+20261217-9282c67`、`state=idle`（启动自检已通过）、`running_slot=ota_1`、`next_update_slot=ota_0`。若连接失败，先在屏幕网络卡确认链路和 IP，再检查网线、交换机、VLAN 与 DHCP。

## 2. 确认单设备 token

普通 Agent 上报：

```bash
curl -i http://<board-ip>/api/v1/ingest \
  -H "Content-Type: application/json" \
  -H "Authorization: Bearer <device-token>" \
  --data-binary @frame.json
```

常见返回：

| HTTP / error | 含义 |
|---|---|
| `200 dedup=false` | 新帧已接收 |
| `200 dedup=true` | 同一 boot_id 的旧 seq，终端已去重 |
| `400 invalid_json` | JSON 或信封格式错误 |
| `401 invalid_token` | token 不匹配 |
| `403 pending` | 等待屏幕确认 |
| `403 unknown_device` | 设备未登记或已删除 |
| `403 disabled` | 设备被禁用 |
| `413 payload_too_large` | Body 超过 8192 bytes |
| `429 rate_limited` | 超过 2 req/s，等待后重试 |
| `503 no_token` | 板子尚未建立 device token |
| `503 not_ready` | ingest 队列尚未就绪 |

## 3. Windows Agent

查看计划任务和日志：

```powershell
schtasks /Query /TN SmartTerminalAgent /V /FO LIST
Get-Content C:\ProgramData\SmartTerminal\logs\agent.log -Tail 40
```

前台自测：

```powershell
C:\ProgramData\SmartTerminal\SmartTerminalAgent.exe `
  --config C:\ProgramData\SmartTerminal\agent.env --selftest
```

配置必须包含 `BOARD_URL`、`DEVICE_ID`、`TOKEN`。日志中的 `HTTP 汇总` 每 60 秒输出一次：

- `ok` 持续增长表示发送正常。
- `fail` 增长时同时看 401、403、429 或 5xx 日志。
- `drop_local` 增长表示网络发送慢于采集，系统保留最新帧。
- `drop_big` 增长表示单帧超过固件上限，需要减少采集字段。

## 4. Linux Agent

```bash
systemctl status smart-terminal-agent --no-pager
journalctl -u smart-terminal-agent -n 80 --no-pager
```

无 systemd 时查看：

```bash
tail -n 80 /var/log/smart-terminal-agent.log
```

只打印不发网：

```bash
cd /opt/smart-terminal-agent
env DEVICE_ID=linux-test DEVICE_TOKEN=dummy BOARD_URL=http://127.0.0.1 \
  python3 linux_agent.py --once --dry-run
```

## 5. 数据看起来不新

- 检查 Agent 本机时间是否同步，status 里的 `clock_synced` 是否为真。
- 检查 status 是否每 5 秒发送，`valid_for_seconds` 是否为 15。
- 检查 metrics 是否每 2 秒发送，`valid_for_seconds` 是否为 8。
- Linux 机器应分别检查“有线 / 无线”两行；IP 由 Agent 从对应网卡自动读取，不是写死。空的 `wlan0` 不应遮挡已连接的 `wlan1`。
- GPU 利用率显示 `--` 时，先确认设备确实上报了 `gpu` 对象；Linux Mali GPU 已支持，NPU 不属于 `gpu` 字段。
- 网络断开后旧数据应显示过期，不应继续显示为绿色在线。
- 终端重启后设备快照需要等 Agent 下一帧到达，未缓存历史数据是正常行为。

## 6. APP 中转 OTA

所有 OTA 接口要求 `Authorization: Bearer <admin-token>`。上传请求还要求：

```text
X-Firmware-Version: <三段基础版本>
X-Firmware-SHA256: <64 位十六进制 SHA256>
Content-Length: <fw.bin 字节数>
```

常见返回：

| HTTP / error | 含义 |
|---|---|
| `400 bad_firmware_headers` | 版本或 SHA256 请求头缺失/格式错误 |
| `400 body_incomplete` | 上传中断，未收到完整文件 |
| `409 upload_busy` / `upload_ready` | 已有 OTA 正在上传或等待应用 |
| `413 image_too_large` | 镜像超过目标 OTA 分区容量 |
| `422 sha256_mismatch` | 实际文件与声明 SHA256 不一致 |
| `422 image_verify_failed` | ESP-IDF 镜像校验失败 |
| `503 no_update_slot` | 当前没有可写的备用分区 |

上传开始时背光会变为 `0%`。失败或取消后恢复用户当前亮度；应用成功后保持暗屏到重启，新固件启动时恢复 NVS 中上次保存的亮度。

## 7. 下载与接入

根页面、`/agent/*` 与 `/app/*` 用于软件下载。Agent 安装失败时先确认对应文件可访问：

```bash
curl -I http://<board-ip>/agent/linux-agent.tar.gz
curl -I http://<board-ip>/agent/install-linux.sh
```

内嵌的 Linux 资产只有在重新构建并烧录固件后才更新。
