"""Linux agent 配置（任务书 D06 / D12）。

来源优先级：环境变量 > /etc/smart-terminal-agent/agent.env > 默认值。
缺 DEVICE_ID / DEVICE_TOKEN / BOARD_URL 任一，load_config 直接抛错，由 main 打日志并 exit 2。
"""

from __future__ import annotations

import os
from dataclasses import dataclass, field
from pathlib import Path

ENV_FILE = "/etc/smart-terminal-agent/agent.env"
DEFAULT_BOARD = "http://192.168.50.10"


class ConfigError(Exception):
    pass


@dataclass
class AgentConfig:
    """字段与 Sender 需要的 cfg 接口保持一致（device_id / push_* / platform）。"""

    device_id: str
    device_token: str
    board_url: str
    agent_version: str = "0.1.0"
    schema_version: int = 6
    platform: str = "linux"

    # 推送通道：产品版固定纯 HTTP（D01）
    push_mode: str = "http"
    push_target: str = ""

    # 节奏（D03）
    metrics_interval: float = 2.0
    status_interval: float = 5.0
    loop_tick: float = 0.5
    metrics_valid_for: int = 8
    status_valid_for: int = 15

    disk_path: str = "/"
    service_names: tuple[str, ...] = field(default_factory=tuple)
    log_level: str = "INFO"

    # Sender 需要 topic 里填的东西；纯 HTTP 下只占位，不建立 MQTT 连接
    @property
    def status_topic(self) -> str:
        return f"hub/v1/devices/{self.device_id}/status"

    @property
    def metrics_topic(self) -> str:
        return f"hub/v1/devices/{self.device_id}/metrics"


def _read_env_file(path: str) -> dict[str, str]:
    values: dict[str, str] = {}
    p = Path(path)
    if not p.exists():
        return values
    try:
        for line in p.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            key, val = line.split("=", 1)
            values[key.strip()] = val.strip().strip('"').strip("'")
    except OSError:
        pass
    return values


def _get(env: dict[str, str], key: str, default: str = "") -> str:
    if key in os.environ and os.environ[key] != "":
        return os.environ[key]
    return env.get(key, default)


def load_config(env_path: str | None = None) -> AgentConfig:
    values = _read_env_file(env_path or ENV_FILE)

    device_id = _get(values, "DEVICE_ID")
    token = _get(values, "DEVICE_TOKEN")
    board = _get(values, "BOARD_URL", DEFAULT_BOARD)

    missing = [name for name, val in
               (("DEVICE_ID", device_id), ("DEVICE_TOKEN", token), ("BOARD_URL", board))
               if not val]
    if missing:
        raise ConfigError(
            "缺少必填配置：" + "、".join(missing)
            + f"（检查 {env_path or ENV_FILE} 或环境变量）"
        )

    def _num(key: str, default: float, minimum: float) -> float:
        raw = _get(values, key)
        if not raw:
            return default
        try:
            val = float(raw)
        except ValueError:
            raise ConfigError(f"{key}={raw!r} 不是数字")
        if val < minimum:
            raise ConfigError(f"{key}={val} 小于下限 {minimum}")
        return val

    return AgentConfig(
        device_id=device_id,
        device_token=token,
        board_url=board,
        push_target=board,
        metrics_interval=_num("METRICS_INTERVAL", 2.0, 0.5),
        status_interval=_num("STATUS_INTERVAL", 5.0, 1.0),
        log_level=_get(values, "LOG_LEVEL", "INFO").upper(),
        agent_version=_get(values, "AGENT_VERSION", "0.1.0"),
    )
