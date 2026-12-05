"""Windows 指标 Agent —— 配置加载（纯 HTTP + 设备 token）。

设备只需要三样东西就能上线：板子地址、设备 ID、设备 token。
MOSQUITTO_* 与 WINDOWS_AGENT_USER/PASS 只为旧部署保留：有就用，没有不报错。

查找顺序（后面的覆盖前面的）：
  1. 同目录 agent.env                          —— 开发调试用
  2. %ProgramData%\\taishan-hub\\windows-agent.env —— 旧部署路径（兼容）
  3. %ProgramData%\\SmartTerminal\\agent.env     —— 正式部署路径
  4. 真实环境变量                              —— 临时覆盖用
  5. 命令行参数                                —— 优先级最高

指定 --config PATH 时只读该文件（其余文件候选跳过），环境变量与命令行
仍然可以覆盖，便于排障时临时指一台板子。

必填键：BOARD_URL / DEVICE_ID / TOKEN（旧键名 PUSH_TARGET /
WINDOWS_DEVICE_ID / DEVICE_TOKEN 也认）。缺任一项抛 ConfigError。
"""

from __future__ import annotations

import os
from dataclasses import dataclass
from pathlib import Path

ENV_FILENAME = "agent.env"
LEGACY_ENV_FILENAME = "windows-agent.env"

PROGRAMDATA = Path(os.environ.get("ProgramData", r"C:\ProgramData"))
# 正式部署路径（Windows 安装脚本写的那个文件）
DEPLOY_ENV_PATH = PROGRAMDATA / "SmartTerminal" / ENV_FILENAME
# 旧部署路径：升级上来的机器可能还留着，继续读，避免升级即掉线
LEGACY_DEPLOY_ENV_PATH = PROGRAMDATA / "taishan-hub" / LEGACY_ENV_FILENAME
# 开发调试：脚本同目录
DEV_ENV_PATH = Path(__file__).resolve().parent / ENV_FILENAME


class ConfigError(RuntimeError):
    """配置缺失或非法。"""


def _read_env_file(path: Path) -> dict[str, str]:
    """解析 KEY=VALUE；忽略空行与 # 注释，容忍 UTF-8 BOM。"""
    values: dict[str, str] = {}
    try:
        with open(path, "r", encoding="utf-8-sig") as fh:
            for raw in fh:
                line = raw.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                key, _, value = line.partition("=")
                values[key.strip()] = value.strip().strip('"').strip("'")
    except FileNotFoundError:
        return {}
    return values


@dataclass(frozen=True)
class AgentConfig:
    device_id: str
    # 板子 base URL，形如 http://192.168.0.100；Sender 从 push_target 读它
    board_url: str = ""
    device_token: str = ""

    # 旧 MQTT 部署字段：只为兼容老 env 保留，纯 HTTP 部署留空即可
    broker_host: str = ""
    broker_port: int = 1883
    username: str = ""
    password: str = ""

    agent_version: str = "0.2.0"
    schema_version: int = 6

    # 采样/发布节奏，与 protocol/topics-v1.md §4.2 一致
    cpu_interval: float = 2.0
    memory_interval: float = 2.0
    temperature_interval: float = 30.0
    disk_interval: float = 30.0
    services_interval: float = 10.0
    # nvidia-smi 每次要起一个进程（60~120 ms），比读 /proc 贵，所以放慢到 5 s
    gpu_interval: float = 5.0
    # 进程 CPU / 网速的累计值差分：一条 240 ms 的 Get-Process，10 s 一次足够
    procnet_interval: float = 10.0
    disks_interval: float = 30.0
    metrics_interval: float = 2.0
    status_interval: float = 5.0
    loop_tick: float = 0.5

    metrics_valid_for: int = 8
    status_valid_for: int = 15

    disk_path: str = "C:\\"
    service_names: tuple[str, ...] = ()

    # 纯 HTTP 是默认；留 mqtt / both 只为兼容老机器，Sender 行为不改
    push_mode: str = "http"
    platform: str = "windows"

    @property
    def push_target(self) -> str:
        """Sender 读这个属性当 HTTP base URL。"""
        return self.board_url

    @property
    def status_topic(self) -> str:
        return f"hub/v1/devices/{self.device_id}/status"

    @property
    def metrics_topic(self) -> str:
        return f"hub/v1/devices/{self.device_id}/metrics"


def _parse_services(raw: str) -> tuple[str, ...]:
    return tuple(s.strip() for s in raw.split(",") if s.strip())


# 允许用真实环境变量临时覆盖配置项（调试时不改文件）。
# 新键在前，旧键在后；同时存在时新键优先（下面 _first 的取值顺序决定）。
_ENV_ALIASES = {
    "BOARD_URL": ("SMART_TERMINAL_BOARD", "BOARD_URL", "PUSH_TARGET"),
    "DEVICE_ID": ("SMART_TERMINAL_ID", "DEVICE_ID", "WINDOWS_DEVICE_ID"),
    "TOKEN": ("SMART_TERMINAL_TOKEN", "TOKEN", "DEVICE_TOKEN"),
    "MOSQUITTO_HOST": ("MOSQUITTO_HOST",),
    "MOSQUITTO_PORT": ("MOSQUITTO_PORT",),
    "WINDOWS_AGENT_USER": ("WINDOWS_AGENT_USER",),
    "WINDOWS_AGENT_PASS": ("WINDOWS_AGENT_PASS",),
    "WINDOWS_DISK_PATH": ("WINDOWS_DISK_PATH",),
    "WINDOWS_SERVICES": ("WINDOWS_SERVICES",),
    "PUSH_MODE": ("PUSH_MODE",),
}

_VALID_PUSH_MODES = ("mqtt", "http", "both")

# 必填三要素：(当前键名, 兼容旧键名, 覆盖用环境变量名)
_REQUIRED = (
    ("BOARD_URL", ("PUSH_TARGET",), "SMART_TERMINAL_BOARD"),
    ("DEVICE_ID", ("WINDOWS_DEVICE_ID",), "SMART_TERMINAL_ID"),
    ("TOKEN", ("DEVICE_TOKEN",), "SMART_TERMINAL_TOKEN"),
)


def _first(values: dict[str, str], keys: tuple[str, ...]) -> str:
    for key in keys:
        value = (values.get(key) or "").strip()
        if value:
            return value
    return ""


def load_config(
    env_path: "Path | str | None" = None,
    overrides: "dict[str, str] | None" = None,
) -> AgentConfig:
    """读配置。

    env_path 给定时只读该文件（命令行 --config）；overrides 是命令行覆盖项，
    优先级最高（空值忽略）。
    """
    if env_path is not None:
        candidates = [Path(env_path)]
    else:
        # 后面的覆盖前面的：同目录开发文件 -> 旧路径 -> 正式路径
        candidates = [DEV_ENV_PATH, LEGACY_DEPLOY_ENV_PATH, DEPLOY_ENV_PATH]

    values: dict[str, str] = {}
    for path in candidates:
        values.update(_read_env_file(path))

    # 环境变量覆盖文件（新键优先于旧键）
    for canonical, aliases in _ENV_ALIASES.items():
        for alias in aliases:
            if os.environ.get(alias):
                values[canonical] = os.environ[alias]
                break
    # 把文件里的旧键归一到当前键名
    for canonical, aliases in _ENV_ALIASES.items():
        if canonical in values:
            continue
        found = _first(values, aliases)
        if found:
            values[canonical] = found

    # 命令行覆盖优先级最高
    for key, value in (overrides or {}).items():
        if value:
            values[key] = value

    primary_path = Path(env_path) if env_path is not None else DEPLOY_ENV_PATH
    hint_paths = " 或 ".join(str(p) for p in candidates)

    # 三要素一次全部校验：缺几个就全列出来，免得用户改一个重启一次
    missing: list[str] = []
    for key, aliases, env_name in _REQUIRED:
        if not _first(values, (key,) + aliases):
            alias_text = ("（旧键名 " + " / ".join(aliases) + " 也认）"
                          if aliases else "")
            missing.append(
                f"  - {key}{alias_text}；也可用环境变量 {env_name} 覆盖"
            )
    if missing:
        raise ConfigError(
            "配置缺失，Agent 无法启动（BOARD_URL / DEVICE_ID / TOKEN 三要素必填）：\n"
            + "\n".join(missing)
            + f"\n  应写进：{primary_path}"
            + f"\n  当前查找的文件：{hint_paths}"
            + f"\n  示例：{primary_path} 里写三行 "
              "BOARD_URL=http://192.168.0.100、DEVICE_ID=windows-xxxxxx、TOKEN=<32位hex>"
        )

    def get(key: str, aliases: tuple[str, ...] = ()) -> str:
        return _first(values, (key,) + aliases)

    try:
        port = int(values.get("MOSQUITTO_PORT", "1883"))
    except ValueError as exc:
        raise ConfigError(
            f"MOSQUITTO_PORT 不是整数：{values.get('MOSQUITTO_PORT')!r}"
        ) from exc

    push_mode = (values.get("PUSH_MODE", "http").strip().lower() or "http")
    if push_mode not in _VALID_PUSH_MODES:
        raise ConfigError(
            f"PUSH_MODE 取值非法：{push_mode!r}（只接受 {' / '.join(_VALID_PUSH_MODES)}）"
        )

    return AgentConfig(
        device_id=get("DEVICE_ID", ("WINDOWS_DEVICE_ID",)),
        board_url=get("BOARD_URL", ("PUSH_TARGET",)).rstrip("/"),
        device_token=get("TOKEN", ("DEVICE_TOKEN",)),
        broker_host=(values.get("MOSQUITTO_HOST") or "").strip(),
        broker_port=port,
        username=(values.get("WINDOWS_AGENT_USER") or "").strip(),
        password=(values.get("WINDOWS_AGENT_PASS") or "").strip(),
        disk_path=values.get("WINDOWS_DISK_PATH", "C:\\"),
        service_names=_parse_services(values.get("WINDOWS_SERVICES", "W32Time")),
        push_mode=push_mode,
    )
