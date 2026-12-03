"""A2/A3 自检脚本：校验帧格式、体积、以及 metrics payload 的键是否与 Windows 版一致。

只读，不联网。用法：
  env DEVICE_ID=linux-test DEVICE_TOKEN=dummy BOARD_URL=http://127.0.0.1 python3 verify_frames.py
"""

import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent

# 与 agents/windows/windows_agent.py MetricCache.refresh() 写入的键一一对应
EXPECTED_TOP_KEYS = {
    "cpu", "memory", "temperature", "disk", "services",
    "gpu", "processes", "process_count", "network", "disks", "uptime_seconds",
}

EXPECTED_SUB_KEYS = {
    "cpu": {"usage_percent", "load1", "load5", "load15", "cores", "physical_cores"},
    "memory": {"total_bytes", "used_bytes", "used_percent", "swap_used_percent"},
    "temperature": {"soc_celsius", "max_celsius", "zones"},
    "disk": {"path", "total_bytes", "used_bytes", "used_percent"},
    "network": {"rx_bytes_per_sec", "tx_bytes_per_sec", "interfaces", "active_id", "active_type"},
}

OUTER_KEYS = {"device_id", "boot_id", "seq", "platform"}


def main() -> int:
    out = subprocess.run(
        [sys.executable, "linux_agent.py", "--once", "--dry-run"],
        cwd=HERE, capture_output=True, text=True, timeout=30,
    )
    if out.returncode != 0:
        print("❌ 干跑失败")
        print(out.stdout[-2000:], out.stderr[-2000:])
        return 1

    text = out.stdout
    start = text.find("{")
    decoder = json.JSONDecoder()
    frames, idx = [], start
    while idx >= 0 and idx < len(text):
        try:
            obj, end = decoder.raw_decode(text, idx)
        except json.JSONDecodeError:
            break
        frames.append(obj)
        nxt = text.find("{", end)
        idx = nxt
    if len(frames) != 2:
        print(f"❌ 期望 2 帧，实际 {len(frames)}")
        return 1
    print(f"✅ A2 两帧 JSON 均可解析：{len(frames)} 帧")

    for obj in frames:
        missing = OUTER_KEYS - obj.keys()
        kind = "metrics" if "metrics" in obj else "status"
        inner = obj.get(kind, {})
        inner_missing = {"schema_version", "payload", "valid_for_seconds",
                         "device_id", "timestamp_utc", "message_id"} - inner.keys()
        size = len(json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode())
        if missing or inner_missing:
            print(f"❌ {kind} 缺字段：outer={missing} inner={inner_missing}")
            return 1
        if inner["schema_version"] != 6:
            print(f"❌ schema_version={inner['schema_version']}")
            return 1
        if size >= 8192:
            print(f"❌ {kind} 体积 {size} B ≥ 8192")
            return 1
        print(f"✅ A2 {kind}: 字段齐、schema_version=6、{size} B")

    metrics_payload = next(o["metrics"]["payload"] for o in frames if "metrics" in o)
    got = set(metrics_payload.keys())
    extra, lack = got - EXPECTED_TOP_KEYS, EXPECTED_TOP_KEYS - got
    if extra or lack:
        print(f"❌ A3 顶层键不一致 多={extra} 缺={lack}")
        return 1
    print("✅ A3 顶层键与 Windows 版一致：11 项")

    for key, subs in EXPECTED_SUB_KEYS.items():
        obj = metrics_payload.get(key) or {}
        got_sub = set(obj.keys())
        if subs - got_sub:
            print(f"❌ A3 {key} 缺子键：{subs - got_sub}")
            return 1
        print(f"✅ A3 {key} 子键齐：{len(subs)} 项")

    print("✅ A2/A3 全部通过")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
