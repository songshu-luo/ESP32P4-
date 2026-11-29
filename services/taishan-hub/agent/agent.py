"""泰山派指标 Agent —— 主循环。

职责（protocol/topics-v1.md）：
  - 连接本地 Mosquitto（每设备独立账号，ACL 只能写自己的主题）
  - 设置 LWT：断线时 Broker 代发 state=offline
  - 每 2 s 发布 metrics，每 5 s 发布 status
  - 时间戳用 UTC ISO-8601，带 valid_for_seconds

设计约束：
  - 启动不阻塞：连不上 Broker 就退避重试，进程本身不退出
  - 不产生陈旧数据：采集失败时字段是 None，不补 0
  - 日志写 stdout，交给 systemd 的 journald 统一管理
"""

from __future__ import annotations

import json
import logging
import signal
import sys
import threading
import time
from datetime import datetime, timezone
from typing import Any, Optional

try:
    import paho.mqtt.client as mqtt
except ImportError:  # pragma: no cover
    sys.stderr.write(
        "缺少 paho-mqtt。请安装：sudo apt install python3-paho-mqtt\n"
    )
    raise

from config import AgentConfig, ConfigError, load_config

try:
    from common.sender import Sender
except ModuleNotFoundError as _exc:  # 只有「找不到 common 包」才走回退
    if _exc.name not in ("common", "common.sender"):
        raise
    # 仓库里 common/ 在 agents/ 下；装到 /opt 时用 install-agent.sh 一并拷过去，
    # 与 agent.py 同级，直接 import 即可。
    import pathlib
    for _base in pathlib.Path(__file__).resolve().parents:
        if (_base / "agents" / "common" / "sender.py").is_file():
            sys.path.insert(0, str(_base / "agents"))
            break
    from common.sender import Sender

from metrics import (
    clock_synced,
    cpu_usage_percent,
    local_ip_addresses,
    read_checks,
    read_core_count,
    read_cpu_sample,
    read_disk,
    read_fan,
    read_loadavg,
    read_memory,
    read_services,
    read_temperatures,
    read_uptime_seconds,
)

LOG = logging.getLogger("taishan-agent")

# paho-mqtt 1.x 与 2.x 的回调 API 不同；apt 的 Ubuntu 24.04 包里是 1.6.1，
# 但开发机可能是 2.x。两边都支持，避免部署时再改代码。
_PAHO_V2 = hasattr(mqtt, "CallbackAPIVersion")


def utc_now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


class MetricCache:
    """按各自节奏更新的指标缓存，发布时合并成一帧。

    每个字段记录上次刷新时刻；循环 tick 只负责合并，采集节奏由 interval 决定。
    """

    def __init__(self, cfg: AgentConfig) -> None:
        self._cfg = cfg
        self._last: dict[str, float] = {}
        self._cpu_prev = None
        self._cpu_prev_at = 0.0
        self._cache: dict[str, Any] = {
            "cpu": {"usage_percent": None, "load1": None, "load5": None, "load15": None,
                    "cores": read_core_count()},
            "memory": {},
            "temperature": {},
            "disk": {},
            "disks": [],
            "services": {},
            "fan": {},
            "checks": [],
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
            load = read_loadavg()
            usage = cpu_usage_percent(self._cpu_prev, cur) if self._cpu_prev_at else None
            self._cache["cpu"] = {
                "usage_percent": usage,
                "load1": load["load1"],
                "load5": load["load5"],
                "load15": load["load15"],
                "cores": read_core_count(),
            }
            self._cpu_prev, self._cpu_prev_at = cur, now

        if self._due("memory", cfg.memory_interval, now):
            self._cache["memory"] = read_memory()

        if self._due("temperature", cfg.temperature_interval, now):
            self._cache["temperature"] = read_temperatures()

        if self._due("disk", cfg.disk_interval, now):
            self._cache["disk"] = read_disk(cfg.disk_path)
            self._cache["disks"] = [read_disk(p) for p in cfg.disk_paths]

        if self._due("services", cfg.services_interval, now):
            self._cache["services"] = read_services(cfg.service_names)
            self._cache["fan"] = read_fan()

        if self._due("checks", cfg.checks_interval, now):
            # read_checks 内部逐项 try/except，单项异常只会把自己标成 down，
            # 不会抛出——这里不需要再包一层，也不能因为检查失败影响其它字段。
            self._cache["checks"] = read_checks(
                profile=cfg.checks_profile, docker_ttl=cfg.docker_cache_ttl
            )

    def snapshot(self) -> dict[str, Any]:
        payload = dict(self._cache)
        payload["uptime_seconds"] = read_uptime_seconds()
        return payload

    def prime_cpu(self, now: float) -> None:
        """先采一次 CPU 基线，否则第一条消息使用率永远是 None。"""
        self._cpu_prev = read_cpu_sample()
        self._cpu_prev_at = now


class Agent:
    def __init__(self, cfg: AgentConfig) -> None:
        self._cfg = cfg
        self._running = True
        self._seq = 0
        self._seq_lock = threading.Lock()
        self._cache = MetricCache(cfg)
        self._client = self._build_client()
        # MQTT 侧只给回调，Sender 不持有 paho 对象，也不导入 paho（R2）
        self._sender = Sender(cfg, mqtt_publish=self._mqtt_publish)

    # ---------- MQTT ----------

    def _build_client(self) -> mqtt.Client:
        cfg = self._cfg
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

        # LWT：Broker 发现连接异常断开时，代发这条离线消息（retained）。
        lwt = self._envelope(state="offline", valid_for=cfg.status_valid_for, payload={
            "state": "offline",
            "agent_version": cfg.agent_version,
            "hostname": self._hostname(),
            "ips": [],
            "uptime_seconds": 0,
            "clock_synced": False,
        })
        client.will_set(cfg.status_topic, json.dumps(lwt), qos=1, retain=True)

        client.on_connect = self._on_connect
        client.on_disconnect = self._on_disconnect
        return client

    @staticmethod
    def _hostname() -> str:
        import socket
        try:
            return socket.gethostname()
        except OSError:
            return "unknown"

    def _on_connect(self, client, userdata, flags, reason_code, properties=None) -> None:
        rc = getattr(reason_code, "value", reason_code)
        if rc != 0:
            LOG.error("broker 拒绝连接：rc=%s（检查用户名密码与 ACL）", rc)
            return
        LOG.info("已连接 %s:%s", self._cfg.broker_host, self._cfg.broker_port)
        # 连上立刻发一次 status，让订阅方不必等 5 s。
        self._publish_status()

    def _on_disconnect(self, client, userdata, *args) -> None:
        LOG.warning("与 broker 断开，paho 会自动重连")

    # ---------- 消息构造 ----------

    def _envelope(self, *, state: str, valid_for: int, payload: dict[str, Any]) -> dict[str, Any]:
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

        断线时不 publish：paho 会把 QoS1 消息排队，broker 恢复后一次性灌回去。
        HTTP 通道不受影响。
        """
        if not self._client.is_connected():
            return None
        info = self._client.publish(topic, json.dumps(envelope), qos=1, retain=retain)
        if info.rc != mqtt.MQTT_ERR_SUCCESS:
            LOG.warning("发布失败 topic=%s rc=%s", topic, info.rc)
        return info

    def _publish_status(self) -> None:
        cfg = self._cfg
        envelope = self._envelope(
            state="online",
            valid_for=cfg.status_valid_for,
            payload={
                "state": "online",
                "agent_version": cfg.agent_version,
                "hostname": self._hostname(),
                "ips": local_ip_addresses(),
                "uptime_seconds": read_uptime_seconds(),
                "clock_synced": clock_synced(),
            },
        )
        self._sender.send("status", envelope, retain=True)

    def _publish_metrics(self) -> None:
        cfg = self._cfg
        envelope = self._envelope(
            state="online",
            valid_for=cfg.metrics_valid_for,
            payload=self._cache.snapshot(),
        )
        self._sender.send("metrics", envelope, retain=False)

    # ---------- 主循环 ----------

    def run(self) -> int:
        cfg = self._cfg
        now = time.monotonic()
        self._cache.prime_cpu(now)
        self._cache.refresh(now)

        # 先起网络循环（后台线程），主线程只管节奏。
        self._client.connect_async(cfg.broker_host, cfg.broker_port, keepalive=30)
        self._client.loop_start()

        next_metrics = now
        # 首次 status 交给 on_connect 发（连上就发）。主循环这里错开一个周期：
        # 固件单设备限流 2 req/s，启动瞬间 metrics + status + on_connect status
        # 会挤成 3 个请求，白白吃一个 429。
        next_status = now + cfg.status_interval
        while self._running:
            now = time.monotonic()
            self._cache.refresh(now)

            # 发布节奏由 protocol/topics-v1.md §4.2 规定：
            # metrics 2 s，status 5 s。不能跟着 loop_tick 走。
            # 不看 is_connected：MQTT 断开时 HTTP 仍要继续发（批次 C），
            # MQTT 侧由回调自己跳过。
            if now >= next_metrics:
                self._publish_metrics()
                next_metrics = now + cfg.metrics_interval
            if now >= next_status:
                self._publish_status()
                next_status = now + cfg.status_interval
            time.sleep(cfg.loop_tick)

        self._publish_offline()
        # 先让 HTTP 把最后一帧（offline）发出去，最多等 2 s（D15）
        self._sender.close(timeout=2.0)
        self._client.loop_stop()
        self._client.disconnect()
        return 0

    def stop(self, *_args) -> None:
        LOG.info("收到退出信号，准备断开")
        self._running = False
        # 唤醒 sender 的等待，让退出路径立刻进到发送 offline 那一步
        self._sender.wake()

    def _publish_offline(self) -> None:
        """主动关闭时显式发一条 offline。

        LWT 只在非正常断开时由 Broker 代发；systemd stop / 重启属于「正常断开」，
        Broker 不会补发离线消息，retained 的 status 会一直停在 online。
        订阅方虽然有 valid_for_seconds 兜底，但让状态立刻正确更好。
        """
        cfg = self._cfg
        envelope = self._envelope(
            state="offline",
            valid_for=cfg.status_valid_for,
            payload={
                "state": "offline",
                "agent_version": cfg.agent_version,
                "hostname": self._hostname(),
                "ips": [],
                "uptime_seconds": 0,
                "clock_synced": False,
            },
        )
        info = self._sender.send("status", envelope, retain=True)
        if info is None:
            return
        try:
            # loop_start() 的后台线程负责收发；这里只等这一帧确认送达。
            # paho 1.6.x 的 wait_for_publish() 不接受 timeout 参数，2.x 才接受。
            try:
                info.wait_for_publish(timeout=3)
            except TypeError:
                info.wait_for_publish()
        except (RuntimeError, ValueError):
            # 等不到就退化为「让 LWT/有效期兜底」，不阻塞关停。
            LOG.warning("offline 消息未能确认送达")


def main() -> int:
    logging.basicConfig(
        level=logging.INFO,
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
    )
    try:
        cfg = load_config()
    except ConfigError as exc:
        LOG.error("%s", exc)
        return 2

    agent = Agent(cfg)
    signal.signal(signal.SIGTERM, agent.stop)
    signal.signal(signal.SIGINT, agent.stop)
    LOG.info("启动：device=%s broker=%s:%s",
             cfg.device_id, cfg.broker_host, cfg.broker_port)
    return agent.run()


if __name__ == "__main__":
    sys.exit(main())
