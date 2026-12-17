# Linux 被控端 Agent（HTTP-only，当前固件 0.3.12）

把一台 Linux 机器的 CPU / 内存 / 磁盘 / 温度 / 网络，通过 **纯 HTTP** 上报给 Smart Terminal 板子。

- **纯 HTTP**：只向板子的 `/api/v1/ingest` 上报，不依赖额外消息中间件。
- **纯标准库**：只用 `python3` 自带模块，不装 pip 包，不用 psutil。
- **复用发送层**：`agents/common/sender.py` 负责 `seq`、0.5 s 限流、401/403 退避、8 KB 上限，本目录不重复实现。

`0.3.8` 起额外支持两件和设备型号强相关的采集：

- 有线和无线各选一张实际连接的网卡。选择依据是默认出口、是否取得 IPv4、`operstate` 和载波状态，不再按名字排序取第一张。因此同一无线芯片给出空的 `wlan0` 和已连接的 `wlan1` 时，会选 `wlan1`。
- 瑞芯微 Mali GPU 从 `devfreq` 和 GPU 温区读取型号、利用率、温度；显存通常不可得，显示 `--`。NPU 尚未接入，不把 NPU 数据冒充 GPU。

## 安装（一条命令，自包含下载）

在 APP 的接入向导里登记设备并屏上按「允许」，向导会直接给出这条命令；也可以照下面手写：

```bash
curl -fsSL http://192.168.5.5/agent/install-linux.sh \
  | sudo sh -s -- --id linux-3f2a91 --token <32位hex> --board http://192.168.5.5
```

示例用当前现场地址；其他环境以板子屏幕显示的实际 IP 为准。已有安装换网时先备份配置，只更新 `BOARD_URL` 并重启 `smart-terminal-agent.service`，不重新登记。

脚本自己从板子 `GET /agent/linux-agent.tar.gz` 取 agent，做四件事：

1. 检查 `python3`（3.7+）、`curl`/`wget`，并先探一次 `/api/status`，连不上直接给排查方向；
2. 解包装到 `/opt/smart-terminal-agent`；
3. 写 `/etc/smart-terminal-agent/agent.env`（600，含 token）；
4. **先 `--once` 推一帧**（token 错 / 还是 pending 立刻就能看出来），再挂 systemd；
   没有 systemd 的机器自动降级 `nohup`（日志 `/var/log/smart-terminal-agent.log`，重启不自启）。

> 脚本是 POSIX sh 兼容的（板子文档里那条命令是 `| sudo sh -s --`，Ubuntu 的 sh 是 dash），
> 别往里加 `BASH_SOURCE`、数组、`pipefail` 这类 bash 专有语法。

可选参数：`--force` 覆盖已存在且 token 不同的配置；`--no-systemd` 强制 nohup；
`--dir PATH` 指定临时下载目录（默认自动建、装完删）。

装完自检查：

```bash
systemctl status smart-terminal-agent --no-pager     # 有 systemd
journalctl -u smart-terminal-agent -f
tail -f /var/log/smart-terminal-agent.log           # nohup 形态
```

> 板子上还没按「允许」时，日志会出现 `403 pending`——这是流程要求，不是故障。
> 装完瞬间可能看到一条 `429 被固件限流`，那是首帧与常驻进程撞窗口，`Sender` 会自动退避重试。

## 卸载

```bash
sudo bash uninstall-linux.sh           # 保留配置
sudo bash uninstall-linux.sh --purge   # 连 token 一起删
```

板子上的设备记录不会自己消失，需要在设备列表里手动删除，token 才会被吊销。

## 配置项（`/etc/smart-terminal-agent/agent.env`，权限 600）

| 键 | 必填 | 说明 |
|---|---|---|
| `DEVICE_ID` | 是 | 板子分配的 id，形如 `linux-3f2a91` |
| `DEVICE_TOKEN` | 是 | 屏确认后生效的 32 位 hex |
| `BOARD_URL` | 是 | 例 `http://192.168.5.5`，使用实机地址 |
| `METRICS_INTERVAL` | 否 | 默认 2 秒 |
| `STATUS_INTERVAL` | 否 | 默认 5 秒 |
| `LOG_LEVEL` | 否 | `DEBUG`/`INFO`/`WARNING` |

环境变量优先于文件。改完配置后 `systemctl restart smart-terminal-agent`。

## 排错

先不联网，只打印将要发送的两帧：

```bash
env DEVICE_ID=linux-test DEVICE_TOKEN=dummy BOARD_URL=http://127.0.0.1 \
  python3 linux_agent.py --once --dry-run
```

| 现象 | 原因 / 处理 |
|---|---|
| `403 pending` | 板子上还没按「允许」 |
| `401` | token 不对，或设备已被删除（重装需重新注册） |
| `403 unknown_device` | 设备记录已被删除，需重新注册 |
| `429` | 发得太快（<0.5 s 间隔），`Sender` 一般会自动退避；持续出现请查系统时间是否跳变 |
| 温度显示 `--` | 该机器没有可读的 `thermal_zone`，属正常（协议要求缺数据给 null，不给 0） |
| 服务起不来 | `journalctl -u smart-terminal-agent -n 50 --no-pager` |

## 采集口径

`metrics_linux.py` 的键与 `agents/windows/metrics.py` 的 `snapshot()` 完全对齐：
`cpu{usage_percent,load1,load5,load15,cores,physical_cores}`、`memory`、`temperature`、
`disk`、`disks`、`network`、`processes`、`process_count`、`gpu`、`services`、`uptime_seconds`。

- 读不到就 `None`（屏幕显示 `--`），**不用 0 冒充**；
- `disks` 最多 4 条；`network.interfaces` 最多两条，分别代表有线和无线，每条 `ip` 为该网卡自动获取的 IPv4；
- `processes` 只给摘要/计数（帧必须 < 8192 B）；
- `services` 本期为空对象，安全服务巡查留到后续批次。

## 自测

```bash
python3 -m py_compile linux_agent.py metrics_linux.py config.py
bash -n install-linux.sh && bash -n uninstall-linux.sh
```
