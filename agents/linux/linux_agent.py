"""Linux 被控端 agent（任务书 M2a）。

产品版通道：纯 HTTP（D01），复用 agents/common/sender.py 的重试/限流/退避，
本模块只负责「按节奏采指标 + 组帧 + 交给 Sender」。

用法：
  python3 linux_agent.py                 # 常驻（systemd 用这个）
  python3 linux_agent.py --once          # 采一次并发一帧后退出（排错用）
  python3 linux_agent.py --once --dry-run  # 只打印将要发的两帧，不联网
"""

from __future__ import annotations

import argparse
import json
import logging
import os
import signal
import sys
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

BASE = Path(__file__).resolve().parent
for cand in (BASE.parent / "common", BASE):
    if (cand / "sender.py").exists():
        sys.path.insert(0, str(cand))
        break

import metrics_linux as m  # noqa: E402
from config import ConfigError, load_config  # noqa: E402
from sender import Sender  # noqa: E402

LOG = logging.getLogger("linux_agent")

EXIT_BAD_CONFIG = 2


def utc_now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


class MetricCache:
    """按各自周期刷新，snapshot() 给出一份完整 payload（键对齐 Windows 版）。"""

    def __init__(self, cfg) -> None:
        self._cfg = cfg
        self._cache: dict[str, Any] = {}
        self._next: dict[str, float] = {}
        self._cpu_prev = m.read_cpu_sample()
        self._physical_cores = m.read_physical_cores()

    def _due(self, key: str, interval: float, now: float) -> bool:
        if now >= self._next.get(key, 0.0):
            self._next[key] = now + interval
            return True
        return False

    def refresh(self, now: float) -> None:
        cfg = self._cfg

        if self._due("cpu", cfg.metrics_interval, now):
            cur = m.read_cpu_sample()
            usage = m.cpu_usage_percent(self._cpu_prev, cur)
            load1, load5, load15 = m.read_loadavg()
            self._cache["cpu"] = {
                "usage_percent": usage,
                "load1": load1,
                "load5": load5,
                "load15": load15,
                "cores": m.read_cores(),
                "physical_cores": self._physical_cores,
            }
            if cur is not None:
                self._cpu_prev = cur

        if self._due("memory", cfg.metrics_interval, now):
            self._cache["memory"] = m.read_memory()

        if self._due("temperature", 30.0, now):
            self._cache["temperature"] = m.read_temperatures()

        if self._due("disk", 30.0, now):
            self._cache["disk"] = m.read_disk(cfg.disk_path)

        if self._due("disks", 30.0, now):
            self._cache["disks"] = m.read_disks()

        if self._due("network", cfg.metrics_interval, now):
            self._cache["network"] = m.read_network()
            self._cache["process_count"] = m.read_process_count()
            self._cache["processes"] = []   # D13：只给计数，不给列表

        if self._due("gpu", 30.0, now):
            self._cache["gpu"] = m.read_gpu()

        if self._due("services", 30.0, now):
            self._cache["services"] = m.read_services(cfg.service_names)

    def snapshot(self) -> dict[str, Any]:
        payload = dict(self._cache)
        payload.setdefault("uptime_seconds", None)
        payload["uptime_seconds"] = m.read_uptime_seconds()
        return payload


class Agent:
    def __init__(self, cfg) -> None:
        self._cfg = cfg
        self._running = True
        self._seq = 0
        self._cache = MetricCache(cfg)
        self._sender = Sender(cfg)
        LOG.info("agent 启动：device_id=%s board=%s metrics=%.1fs status=%.1fs",
                 cfg.device_id, cfg.push_target, cfg.metrics_interval, cfg.status_interval)

    # ---------- 帧 ----------

    def _envelope(self, *, valid_for: int, payload: dict[str, Any]) -> dict[str, Any]:
        self._seq += 1
        return {
            "schema_version": self._cfg.schema_version,
            "device_id": self._cfg.device_id,
            "timestamp_utc": utc_now_iso(),
            "message_id": f"{self._cfg.device_id}-{self._seq}",
            "valid_for_seconds": valid_for,
            "payload": payload,
        }

    def _status_payload(self, state: str) -> dict[str, Any]:
        return {
            "state": state,
            "agent_version": self._cfg.agent_version,
            "hostname": m.hostname(),
            "ips": m.local_ips(),
            "uptime_seconds": m.read_uptime_seconds(),
            "clock_synced": m.clock_synced(),
        }

    def publish_status(self, state: str = "online") -> None:
        self._sender.send("status", self._envelope(
            valid_for=self._cfg.status_valid_for,
            payload=self._status_payload(state),
        ))

    def publish_metrics(self) -> None:
        self._sender.send("metrics", self._envelope(
            valid_for=self._cfg.metrics_valid_for,
            payload=self._cache.snapshot(),
        ))

    # ---------- 主循环 ----------

    def run(self) -> int:
        now = time.monotonic()
        self._cache.refresh(now)
        # 首帧 metrics 立刻发，status 错开一个周期，避免启动瞬间撞限流（0.5 s 间隔）
        next_metrics = now
        next_status = now + self._cfg.status_interval

        while self._running:
            now = time.monotonic()
            self._cache.refresh(now)
            if now >= next_metrics:
                self.publish_metrics()
                next_metrics = now + self._cfg.metrics_interval
            if now >= next_status:
                self.publish_status("online")
                next_status = now + self._cfg.status_interval
            time.sleep(self._cfg.loop_tick)

        return 0

    def stop(self, *_args) -> None:
        if not self._running:
            return
        LOG.info("收到退出信号，发 offline 帧")
        self._running = False
        # 固件侧状态从 ONLINE 只能靠时间衰减：5 s -> stale、15 s -> offline
        # （fail_streak 仅在 UNKNOWN/OFFLINE 分支生效，实测连发 3 帧 offline 也不会加速）。
        # 所以只发 1 帧表明「主动下线」，不多发、不拖慢停止时间。
        self.publish_status("offline")
        self._sender.close(timeout=2.0)


def _setup_logging(level: str) -> None:
    logging.basicConfig(
        level=getattr(logging, level, logging.INFO),
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
        stream=sys.stdout,
    )


def _once(cfg, dry_run: bool) -> int:
    agent = Agent(cfg)
    now = time.monotonic()
    agent._cache.refresh(now)   # 首帧就带上采集值
    frames = [
        ("metrics", agent._envelope(valid_for=cfg.metrics_valid_for,
                                    payload=agent._cache.snapshot())),
        ("status", agent._envelope(valid_for=cfg.status_valid_for,
                                   payload=agent._status_payload("online"))),
    ]
    if dry_run:
        for kind, env in frames:
            outer = {"device_id": cfg.device_id, "boot_id": "dryrun",
                     "seq": 0, "platform": cfg.platform, kind: env}
            print(json.dumps(outer, ensure_ascii=False, indent=2))
        LOG.info("dry-run：以上两帧未发送")
        return 0

    agent.publish_metrics()
    time.sleep(0.6)          # 避开 0.5 s 最小间隔
    agent.publish_status("online")
    LOG.info("已发送一帧 metrics + 一帧 status")
    agent._sender.close(timeout=3.0)
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Smart Terminal Linux agent")
    parser.add_argument("--once", action="store_true", help="采一次就退出")
    parser.add_argument("--dry-run", action="store_true", help="只打印帧，不联网")
    parser.add_argument("--config", default=None, help="env 文件路径（默认 /etc/smart-terminal-agent/agent.env）")
    args = parser.parse_args()

    try:
        cfg = load_config(args.config)
    except ConfigError as exc:
        _setup_logging("INFO")
        LOG.error("%s", exc)
        return EXIT_BAD_CONFIG

    _setup_logging(cfg.log_level)

    if args.once:
        return _once(cfg, args.dry_run)

    agent = Agent(cfg)
    signal.signal(signal.SIGTERM, agent.stop)
    signal.signal(signal.SIGINT, agent.stop)
    return agent.run()


if __name__ == "__main__":
    raise SystemExit(main())
