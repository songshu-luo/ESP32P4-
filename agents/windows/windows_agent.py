"""Windows 指标 Agent —— 纯 HTTP + 设备 token。

每 2 s 发一帧 metrics、每 5 s 发一帧 status，POST 到板子的
{board}/api/v1/ingest，头 Authorization: Bearer <device token>。
帧格式与采集节奏沿用 protocol/topics-v1.md，HTTP 外层由 common/sender.py 组。

paho-mqtt 是可选的：老部署若还配了 MQTT 就继续双发；没装 paho 时只走 HTTP，
不影响启动。日志写到 %ProgramData%\\SmartTerminal\\logs\\agent.log（5 MB × 3）。
"""

from __future__ import annotations

import json
import logging
import logging.handlers
import os
import signal
import socket
import sys
import threading
import time
from datetime import datetime, timezone
from typing import Any, Optional

import argparse
from urllib.parse import urlsplit

try:
    import paho.mqtt.client as mqtt
except ImportError:  # paho 是可选依赖：只走 HTTP 的机器不需要它
    mqtt = None

from config import PROGRAMDATA, AgentConfig, ConfigError, load_config

try:
    from common.sender import Sender
except ModuleNotFoundError as _exc:  # 只有「找不到 common 包」才走回退
    if _exc.name not in ("common", "common.sender"):
        raise
    # 仓库里 common/ 在 agents/ 下；部署时它与脚本同目录，直接 import 即可
    import pathlib
    for _base in pathlib.Path(__file__).resolve().parents:
        if (_base / "agents" / "common" / "sender.py").is_file():
            sys.path.insert(0, str(_base / "agents"))
            break
    from common.sender import Sender

try:
    from metrics import (
        CpuSample,
        clock_synced,
        cpu_usage_percent,
        derive_procnet,
        local_ip_addresses,
        read_core_count,
        read_cpu_sample,
        read_disk,
        read_disks,
        read_gpu,
        read_memory,
        read_physical_cores,
        read_services,
        read_temperatures,
        read_uptime_seconds,
        sample_procnet,
    )
    _METRICS_ERROR: "Exception | None" = None
except Exception as _exc:  # 非 Windows / 采集模块缺失：先让 --help 与配置校验可用
    _METRICS_ERROR = _exc
    CpuSample = Any  # 仅用于类型标注

    def _metrics_unavailable(*_args, **_kwargs):
        raise RuntimeError(f"指标采集不可用：{_METRICS_ERROR}")

    clock_synced = cpu_usage_percent = derive_procnet = local_ip_addresses = \
        read_core_count = read_cpu_sample = read_disk = read_disks = read_gpu = \
        read_memory = read_physical_cores = read_services = read_temperatures = \
        read_uptime_seconds = sample_procnet = _metrics_unavailable

LOG = logging.getLogger("windows-agent")

# paho 1.x / 2.x 回调签名不同；没装 paho 时整条 MQTT 分支都不走。
_PAHO_V2 = mqtt is not None and hasattr(mqtt, "CallbackAPIVersion")

LOG_DIR = PROGRAMDATA / "SmartTerminal" / "logs"
LOG_FILE = LOG_DIR / "agent.log"

ALLOWED_BOARD_SCHEMES = ("http", "https")


def utc_now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


class MetricCache:
    """按各自节奏刷新的指标缓存，发布时合并成一帧。

    CPU 使用率必须靠两次采样的差值，所以第一次 refresh 之后
    第二个 tick 才有数——这期间 usage_percent 是 None，屏幕显示 "--"。
    """

    def __init__(self, cfg: AgentConfig) -> None:
        self._cfg = cfg
        self._last: dict[str, float] = {}
        self._cpu_prev: Optional[CpuSample] = None
        # 物理核数不会变，开机读一次就够；读不到时退化成 None，屏幕上只显示线程数
        self._physical_cores: Optional[int] = read_physical_cores()
        # 进程 CPU 与网速都是累计值差分，必须留着上一份原始快照
        self._procnet_prev: Optional[dict[str, Any]] = None
        self._cache: dict[str, Any] = {
            "cpu": {"usage_percent": None, "load1": None, "load5": None,
                    "load15": None, "cores": read_core_count(),
                    "physical_cores": self._physical_cores},
            "memory": {},
            "temperature": {},
            "disk": {},
            "services": {},
            # GPU 每 5 s 刷一次；没有独显时这里会一直是全 null 的占位
            "gpu": {},
            # 进程 / 网速（10 s）、分区列表（30 s）
            "processes": [],
            "process_count": None,
            "network": {"rx_bytes_per_sec": None, "tx_bytes_per_sec": None},
            "disks": [],
        }

    def _due(self, key: str, interval: float, now: float) -> bool:
        if now - self._last.get(key, -1e9) >= interval:
            self._last[key] = now
            return True
        return False

    def refresh(self, now: float) -> None:
        cfg = self._cfg

        if self._due("cpu", cfg.cpu_interval, now):
            cur = read_cpu_sample()
            usage = cpu_usage_percent(self._cpu_prev, cur)
            self._cache["cpu"] = {
                "usage_percent": usage,
                # Windows 没有 loadavg；协议允许字段为 null，不能拿 0 冒充
                "load1": None, "load5": None, "load15": None,
                "cores": read_core_count(),
                "physical_cores": self._physical_cores,
            }
            self._cpu_prev = cur

        if self._due("memory", cfg.memory_interval, now):
            self._cache["memory"] = read_memory()

        if self._due("temperature", cfg.temperature_interval, now):
            self._cache["temperature"] = read_temperatures()

        if self._due("disk", cfg.disk_interval, now):
            self._cache["disk"] = read_disk(cfg.disk_path)

        if self._due("services", cfg.services_interval, now):
            services = read_services(cfg.service_names)
            # 一个都没查到时给空对象；屏幕会显示「未上报」，不会显示 0 个在跑
            self._cache["services"] = services

        if self._due("gpu", cfg.gpu_interval, now):
            self._cache["gpu"] = read_gpu()

        if self._due("procnet", cfg.procnet_interval, now):
            sample = sample_procnet()
            derived = derive_procnet(
                self._procnet_prev, sample, read_core_count() or 1
            )
            self._cache["processes"] = derived["processes"]
            self._cache["process_count"] = derived["process_count"]
            self._cache["network"] = derived["network"]
            self._procnet_prev = sample

        if self._due("disks", cfg.disks_interval, now):
            self._cache["disks"] = read_disks()

    def snapshot(self) -> dict[str, Any]:
        payload = dict(self._cache)
        payload["uptime_seconds"] = read_uptime_seconds()
        return payload

    def prime_cpu(self) -> None:
        """先采一次基线，否则第一条 metrics 的 usage_percent 永远是 None。"""
        self._cpu_prev = read_cpu_sample()


class Agent:
    def __init__(self, cfg: AgentConfig) -> None:
        self._cfg = cfg
        self._running = True
        self._seq = 0
        self._seq_lock = threading.Lock()
        self._cache = MetricCache(cfg)

        # MQTT 只在「装了 paho + 配置了 broker + push_mode 含 mqtt」时才起。
        # 纯 HTTP 部署（默认）走不到这里，paho 不必安装。
        self._client = None
        self._use_mqtt = (
            mqtt is not None
            and cfg.push_mode in ("mqtt", "both")
            and bool(cfg.broker_host)
            and bool(cfg.username)
        )
        if self._use_mqtt:
            self._client = self._build_client()
        elif cfg.push_mode in ("mqtt", "both"):
            LOG.warning("未安装 paho-mqtt 或未配置 MOSQUITTO_HOST，本次只走 HTTP")

        # MQTT 侧只给回调，Sender 不持有 paho 对象，也不导入 paho（R2）
        self._sender = Sender(
            cfg, mqtt_publish=self._mqtt_publish if self._use_mqtt else None
        )

    # ---------- MQTT ----------

    def _build_client(self):
        cfg = self._cfg
        # client_id 固定，避免每次重连在 broker 上留一堆 session
        if _PAHO_V2:
            client = mqtt.Client(
                callback_api_version=mqtt.CallbackAPIVersion.VERSION2,
                client_id=f"{cfg.device_id}-agent",
                protocol=mqtt.MQTTv311,
            )
        else:
            client = mqtt.Client(
                client_id=f"{cfg.device_id}-agent",
                protocol=mqtt.MQTTv311,
            )
        client.username_pw_set(cfg.username, cfg.password)

        lwt = self._envelope(valid_for=cfg.status_valid_for, payload={
            "state": "offline",
            "agent_version": cfg.agent_version,
            "hostname": _hostname(),
            "ips": [],
            "uptime_seconds": 0,
            "clock_synced": False,
        })
        client.will_set(cfg.status_topic, json.dumps(lwt), qos=1, retain=True)

        client.on_connect = self._on_connect
        client.on_disconnect = self._on_disconnect
        return client

    def _on_connect(self, client, userdata, flags, reason_code, properties=None) -> None:
        rc = getattr(reason_code, "value", reason_code)
        if rc != 0:
            LOG.error("broker 拒绝连接：rc=%s（检查用户名密码与 ACL）", rc)
            return
        LOG.info("已连接 %s:%s", self._cfg.broker_host, self._cfg.broker_port)
        self._publish_status()

    def _on_disconnect(self, client, userdata, *args) -> None:
        LOG.warning("与 broker 断开，paho 会自动重连")

    # ---------- 消息构造 ----------

    def _envelope(self, *, valid_for: int, payload: dict[str, Any]) -> dict[str, Any]:
        # paho 的网络线程（on_connect）与主循环都会调这里，seq 必须加锁
        with self._seq_lock:
            self._seq += 1
            seq = self._seq
        return {
            "schema_version": self._cfg.schema_version,
            "device_id": self._cfg.device_id,
            "timestamp_utc": utc_now_iso(),
            "message_id": f"{self._cfg.device_id}-{seq}",
            "valid_for_seconds": valid_for,
            "payload": payload,
        }

    def _mqtt_publish(self, topic: str, envelope: dict[str, Any], retain: bool):
        """Sender 的 MQTT 回调；返回 paho 的 MQTTMessageInfo 供 offline 等确认。

        断线时不 publish：paho 会把 QoS1 消息排队，broker 恢复后一次性灌回去，
        既没有意义又挤占发送窗口。HTTP 通道不受影响。
        """
        if self._client is None or not self._client.is_connected():
            return None
        info = self._client.publish(topic, json.dumps(envelope), qos=1, retain=retain)
        if info.rc != mqtt.MQTT_ERR_SUCCESS:
            LOG.warning("发布失败 topic=%s rc=%s", topic, info.rc)
        return info

    def _status_envelope(self, *, state: str = "online") -> dict[str, Any]:
        cfg = self._cfg
        if state == "online":
            ips = local_ip_addresses(_push_host(cfg.board_url))
            uptime = read_uptime_seconds()
            synced = clock_synced()
        else:
            ips, uptime, synced = [], 0, False
        return self._envelope(
            valid_for=cfg.status_valid_for,
            payload={
                "state": state,
                "agent_version": cfg.agent_version,
                "hostname": _hostname(),
                "ips": ips,
                "uptime_seconds": uptime,
                "clock_synced": synced,
            },
        )

    def _metrics_envelope(self) -> dict[str, Any]:
        return self._envelope(
            valid_for=self._cfg.metrics_valid_for,
            payload=self._cache.snapshot(),
        )

    def _publish_status(self) -> None:
        self._sender.send("status", self._status_envelope(), retain=True)

    def _publish_metrics(self) -> None:
        self._sender.send("metrics", self._metrics_envelope(), retain=False)

    # ---------- 主循环 ----------

    def run(self) -> int:
        cfg = self._cfg
        now = time.monotonic()
        self._cache.prime_cpu()
        self._cache.refresh(now)

        if self._client is not None:
            self._client.connect_async(cfg.broker_host, cfg.broker_port, keepalive=30)
            self._client.loop_start()

        next_metrics = now
        # 纯 HTTP：启动就发第一帧 status（板子要连续 2 帧才 online）。
        # 有 MQTT 时首次 status 由 on_connect 发，主循环错开一个周期，避免启动
        # 瞬间 metrics + status + on_connect status 挤成 3 个请求吃 429。
        # Sender 自带 0.5 s 最小间隔，两帧不会撞在同一个 2 req/s 窗口里。
        if self._client is None:
            next_status = now
        else:
            next_status = now + cfg.status_interval
        while self._running:
            now = time.monotonic()
            self._cache.refresh(now)

            # 不再看 is_connected：MQTT 断开时 HTTP 仍要按 2 s / 5 s 继续发，
            # 这是批次 C「任意一路断了另一路还在」的关键。MQTT 侧由回调自己跳过。
            if now >= next_metrics:
                self._publish_metrics()
                next_metrics = now + cfg.metrics_interval
            if now >= next_status:
                self._publish_status()
                next_status = now + cfg.status_interval
            time.sleep(cfg.loop_tick)

        self._publish_offline()
        # 先让 HTTP 线程把最后一帧（offline）发出去，再断开 MQTT；
        # 最多等 2 s，网络卡住也不能拖住关停（D15）。
        self._sender.close(timeout=2.0)
        if self._client is not None:
            self._client.loop_stop()
            self._client.disconnect()
        return 0

    def stop(self, *_args) -> None:
        LOG.info("收到退出信号，准备断开")
        self._running = False
        # 唤醒 sender 的等待，让退出路径立刻进到发送 offline 那一步
        self._sender.wake()

    def _publish_offline(self) -> None:
        """正常退出时显式发 offline：MQTT retained + HTTP 各一帧（D15）。

        LWT 只在异常断开时由 Broker 代发；任务计划程序停止属于正常断开。
        MQTT 已断时也不能跳过——HTTP 通道仍然可用，正是双发的价值。
        """
        info = self._sender.send(
            "status", self._status_envelope(state="offline"), retain=True
        )
        if info is None:
            return
        try:
            try:
                info.wait_for_publish(timeout=3)
            except TypeError:  # paho 1.6.x 不接受 timeout
                info.wait_for_publish()
        except (RuntimeError, ValueError):
            LOG.warning("offline 消息未能确认送达，交给 LWT 与有效期兜底")


def _hostname() -> str:
    try:
        return socket.gethostname()
    except OSError:
        return "unknown"


def _setup_logging() -> None:
    fmt = logging.Formatter("%(asctime)s %(levelname)s %(name)s: %(message)s")
    LOG.setLevel(logging.INFO)
    LOG.propagate = False

    # 打包成 --windowed exe 时 sys.stdout/stderr 可能是 None，不能硬塞给 Handler
    stream = sys.stderr if sys.stderr is not None else sys.stdout
    if stream is not None:
        console = logging.StreamHandler(stream)
        console.setFormatter(fmt)
        LOG.addHandler(console)

    # 任务计划程序启动时没有控制台，日志只落在文件里。
    # 5 MB × 3 个文件，够查最近几天的断线与板子返回码。
    # 非 Windows（WSL 里跑 --help / --selftest）不建 ProgramData 目录。
    if os.name == "nt":
        try:
            LOG_DIR.mkdir(parents=True, exist_ok=True)
            fh = logging.handlers.RotatingFileHandler(
                LOG_FILE, maxBytes=5 * 1024 * 1024, backupCount=3, encoding="utf-8"
            )
            fh.setFormatter(fmt)
            LOG.addHandler(fh)
        except OSError as exc:
            LOG.warning("无法写日志文件 %s：%s（只输出到控制台）", LOG_FILE, exc)

    # sender 是独立 logger（R7 要求名字固定为 "sender"），不是 windows-agent 的
    # 子 logger，不会自动继承这里的 handler。不桥接的话它的 INFO 汇总只会掉进
    # lastResort（stderr），pythonw 下等于没有日志。
    sender_log = logging.getLogger("sender")
    sender_log.setLevel(logging.INFO)
    sender_log.propagate = False
    for handler in LOG.handlers:
        if handler not in sender_log.handlers:   # 重复调 _setup_logging 不叠加
            sender_log.addHandler(handler)


def _push_host(board_url: str) -> str:
    """从 board_url 取 host，给 local_ip_addresses 选出通往板子的网卡。"""
    try:
        host = urlsplit(board_url).hostname
    except ValueError:
        host = None
    return host or board_url


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="SmartTerminalAgent",
        description="Windows 指标 Agent：纯 HTTP + 设备 token，POST 到板子 /api/v1/ingest。",
        epilog="示例：SmartTerminalAgent.exe --config C:\\ProgramData\\SmartTerminal\\agent.env",
    )
    parser.add_argument(
        "--config", metavar="PATH",
        help="指定 env 配置文件（默认 C:\\ProgramData\\SmartTerminal\\agent.env）",
    )
    parser.add_argument("--board", metavar="URL", help="板子地址，如 http://192.168.0.100")
    parser.add_argument("--id", metavar="DEVICE_ID", help="设备 ID，如 windows-xxxxxx")
    parser.add_argument("--token", metavar="HEX32", help="设备 token（32 位 hex）")
    parser.add_argument(
        "--selftest", action="store_true",
        help="只发一帧 status 和一帧 metrics，打印 HTTP 状态码与响应体；"
             "两帧都 2xx 退出 0，否则 3（pending 403 属正常，说明板子已收到）",
    )
    return parser


def _validate_board_url(board_url: str) -> None:
    parts = urlsplit(board_url if "://" in board_url else f"http://{board_url}")
    if parts.scheme not in ALLOWED_BOARD_SCHEMES or not parts.hostname:
        raise ConfigError(
            f"BOARD_URL 非法：{board_url!r}（需要 http://host[:port]，"
            "如 http://192.168.0.100）"
        )


def _load(args: argparse.Namespace) -> AgentConfig:
    cfg = load_config(
        args.config,
        overrides={"BOARD_URL": args.board, "DEVICE_ID": args.id, "TOKEN": args.token},
    )
    _validate_board_url(cfg.board_url)
    return cfg


def _selftest(cfg: AgentConfig) -> int:
    """同步发一帧 status + 一帧 metrics；打印状态码和响应体前 200 字符。

    复用 Sender 的组帧与 _post，保证与正常运行时字节级一致；不走 worker
    线程，这样才能拿到每一帧的 HTTP 状态码。
    """
    try:
        from metrics import read_cpu_sample  # noqa: F401  (确认采集模块真能用)
    except Exception as exc:
        print(f"selftest 失败：指标采集不可用（{exc}）", file=sys.stderr)
        return 3

    print(f"selftest：{cfg.device_id} -> {cfg.board_url.rstrip('/')}/api/v1/ingest")
    agent = Agent(cfg)
    sender = agent._sender
    if not getattr(sender, "_use_http", False):
        print("selftest 失败：HTTP 未启用（检查 BOARD_URL / TOKEN）", file=sys.stderr)
        sender.close(timeout=0.1)
        return 3

    frames: list[tuple[str, dict[str, Any]]] = []
    now = time.monotonic()
    agent._cache.prime_cpu()
    agent._cache.refresh(now)
    frames.append(("status", agent._status_envelope()))
    frames.append(("metrics", agent._metrics_envelope()))

    failed = 0
    try:
        for index, (kind, envelope) in enumerate(frames):
            if index:
                time.sleep(0.6)  # 板子单设备限流 2 req/s，两帧之间留余量
            body, seq = sender._build_body(kind, envelope)
            print(f"[{kind}] seq={seq} {len(body)} 字节")
            try:
                code, text = sender._post(body)
            except Exception as exc:
                failed += 1
                print(f"[{kind}] 网络错误：{type(exc).__name__}: {exc}")
                continue
            short = (text or "").strip().replace("\n", " ")[:200]
            print(f"[{kind}] HTTP {code} {short}")
            if not 200 <= code < 300:
                failed += 1
    finally:
        sender.close(timeout=2.0)
    return 0 if failed == 0 else 3


def main(argv: "list[str] | None" = None) -> int:
    args = _build_parser().parse_args(argv)
    _setup_logging()

    try:
        cfg = _load(args)
    except ConfigError as exc:
        # 三要素缺失 / 非法：说清楚缺什么、写哪儿，直接退出，不静默重试。
        # LOG 的控制台 handler 打到 stderr，文件 handler 同时留一份（任务计划
        # 程序启动时没有控制台，只能靠日志文件回溯）。
        LOG.error("配置错误，Agent 未启动：\n%s", exc)
        return 2

    if args.selftest:
        return _selftest(cfg)

    LOG.info(
        "启动：device=%s board=%s mode=%s paho=%s python=%s",
        cfg.device_id, cfg.board_url, cfg.push_mode,
        "yes" if mqtt is not None else "no",
        ".".join(map(str, sys.version_info[:3])),
    )
    LOG.info("日志文件：%s", LOG_FILE)

    agent = Agent(cfg)
    # Ctrl+C 与「停止任务」都走同一条退出路径，保证 offline 发得出去
    signal.signal(signal.SIGINT, agent.stop)
    signal.signal(signal.SIGTERM, agent.stop)
    return agent.run()


if __name__ == "__main__":
    sys.exit(main())
