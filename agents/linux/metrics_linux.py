"""Linux 指标采集（纯标准库，对齐 agents/windows/metrics.py 的键名）。

设计约束（对应任务书 M2a D02 / D13）：
  - 只用 /proc、/sys、shutil、os，不依赖 psutil；
  - 读不到的字段一律 None，绝不用 0 冒充（屏幕会显示 "--"）；
  - 帧要 < 8192 B，所以 disks/interfaces 各最多 4 条，processes 只给计数。
"""

from __future__ import annotations

import glob
import os  # noqa: F401  (保留以便调用方按需扩展)
import shutil
import socket
import struct
import subprocess
import time

MAX_DISKS = 4
MAX_INTERFACES = 4

# ---------------------------------------------------------------- 帧格式占位


def _net_empty() -> dict[str, object]:
    return {
        "rx_bytes_per_sec": None,
        "tx_bytes_per_sec": None,
        "interfaces": [],
        "active_id": None,
        "active_type": None,
    }


# ---------------------------------------------------------------- CPU


def read_cpu_sample() -> tuple[int, int] | None:
    """读 /proc/stat 第一行，返回 (total_ticks, idle_ticks)。失败返回 None。"""
    try:
        with open("/proc/stat", "r", encoding="utf-8") as fp:
            line = fp.readline()
    except OSError:
        return None
    parts = line.split()
    if not parts or parts[0] != "cpu" or len(parts) < 5:
        return None
    try:
        values = [int(x) for x in parts[1:]]
    except ValueError:
        return None
    # user nice system idle iowait irq softirq steal
    total = sum(values)
    idle = values[3] + (values[4] if len(values) > 4 else 0)
    return total, idle


def cpu_usage_percent(prev, cur) -> float | None:
    if prev is None or cur is None:
        return None
    dt = cur[0] - prev[0]
    di = cur[1] - prev[1]
    if dt <= 0 or di < 0:
        return None
    usage = 100.0 * (dt - di) / dt
    return round(max(0.0, min(100.0, usage)), 1)


def read_loadavg() -> tuple[float | None, float | None, float | None]:
    try:
        with open("/proc/loadavg", "r", encoding="utf-8") as fp:
            parts = fp.readline().split()
        return float(parts[0]), float(parts[1]), float(parts[2])
    except (OSError, ValueError, IndexError):
        return None, None, None


def read_cores() -> int | None:
    try:
        with open("/proc/cpuinfo", "r", encoding="utf-8") as fp:
            text = fp.read()
        n = text.count("processor")
        return n if n > 0 else None
    except OSError:
        return None


def read_physical_cores() -> int | None:
    """有 physical id 时按 (physical id, core id) 去重；ARM 上通常拿不到。"""
    try:
        with open("/proc/cpuinfo", "r", encoding="utf-8") as fp:
            text = fp.read()
    except OSError:
        return None
    pairs = set()
    physical = core = None
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("physical id"):
            physical = line.split(":", 1)[1].strip()
        elif line.startswith("core id"):
            core = line.split(":", 1)[1].strip()
        elif line.startswith("processor") and physical is not None and core is not None:
            pairs.add((physical, core))
            physical = core = None
    return len(pairs) if pairs else None


# ---------------------------------------------------------------- 内存

_MEM_KEYS = {
    "MemTotal": "total_bytes",
    "MemAvailable": "avail_bytes",
    "MemFree": "free_bytes",
    "SwapTotal": "swap_total_bytes",
    "SwapFree": "swap_free_bytes",
}


def read_memory() -> dict[str, object]:
    values: dict[str, int] = {}
    try:
        with open("/proc/meminfo", "r", encoding="utf-8") as fp:
            for line in fp:
                if ":" not in line:
                    continue
                key, rest = line.split(":", 1)
                key = key.strip()
                if key not in _MEM_KEYS:
                    continue
                num = rest.split()[0]
                values[key] = int(num) * 1024  # kB -> B
    except (OSError, ValueError, IndexError):
        return {"total_bytes": None, "used_bytes": None,
                "used_percent": None, "swap_used_percent": None}

    total = values.get("MemTotal")
    avail = values.get("MemAvailable")
    if avail is None:
        avail = values.get("MemFree")
    if not total or avail is None:
        return {"total_bytes": None, "used_bytes": None,
                "used_percent": None, "swap_used_percent": None}

    used = max(0, total - avail)
    swap_total = values.get("SwapTotal") or 0
    swap_free = values.get("SwapFree") or 0
    swap_pct = None
    if swap_total > 0:
        swap_pct = round(100.0 * (swap_total - swap_free) / swap_total, 1)

    return {
        "total_bytes": total,
        "used_bytes": used,
        "used_percent": round(100.0 * used / total, 1),
        "swap_used_percent": swap_pct,
    }


# ---------------------------------------------------------------- 温度


def read_temperatures() -> dict[str, object]:
    """thermal_zone 优先；毫摄氏度 -> 摄氏度。读不到就是 None，不编 0。"""
    zones: dict[str, float] = {}
    for path in sorted(glob.glob("/sys/class/thermal/thermal_zone*/temp")):
        zone = path.rsplit("/", 2)[-2]
        try:
            with open(path, "r", encoding="utf-8") as fp:
                raw = int(fp.read().strip())
        except (OSError, ValueError):
            continue
        celsius = raw / 1000.0 if abs(raw) > 1000 else float(raw)
        if -50.0 < celsius < 200.0:
            zones[zone] = round(celsius, 1)

    if not zones:
        return {"soc_celsius": None, "max_celsius": None, "zones": {}}

    top = max(zones.values())
    return {"soc_celsius": top, "max_celsius": top, "zones": zones}


# ---------------------------------------------------------------- 磁盘


def _usage(path: str) -> dict[str, object]:
    try:
        total, _used, free = shutil.disk_usage(path)
    except OSError:
        return {"path": path, "total_bytes": None,
                "used_bytes": None, "used_percent": None}
    used = total - free
    pct = round(100.0 * used / total, 1) if total else None
    return {"path": path, "total_bytes": total,
            "used_bytes": used, "used_percent": pct}


def read_disk(path: str = "/") -> dict[str, object]:
    return _usage(path)


_SKIP_FS = {"proc", "sysfs", "tmpfs", "devtmpfs", "ramfs", "overlay",
            "squashfs", "cgroup", "cgroup2", "debugfs", "tracefs",
            "autofs", "mqueue", "hugetlbfs", "configfs", "fusectl"}


def read_disks(max_count: int = MAX_DISKS) -> list[dict[str, object]]:
    """只认真实块设备挂载，避免把 tmpfs / 快照目录算进「分区数」。"""
    rows: list[dict[str, object]] = []
    seen = set()
    seen_dev = set()
    try:
        with open("/proc/mounts", "r", encoding="utf-8") as fp:
            for line in fp:
                parts = line.split()
                if len(parts) < 3:
                    continue
                device, mount, fstype = parts[0], parts[1], parts[2]
                if not device.startswith("/dev/"):
                    continue
                if fstype in _SKIP_FS:
                    continue
                if mount in seen:
                    continue
                # 同一个块设备被挂多处（/、/mnt/wslg/distro 等）只算一次
                try:
                    dev = os.stat(mount).st_dev
                except OSError:
                    dev = None
                if dev is not None and dev in seen_dev:
                    continue
                seen.add(mount)
                if dev is not None:
                    seen_dev.add(dev)
                info = _usage(mount)
                info["name"] = mount
                rows.append(info)
                if len(rows) >= max_count:
                    break
    except OSError:
        return []
    return rows


# ---------------------------------------------------------------- 网络

_net_prev: dict[str, tuple[int, int, float]] = {}


_VIRT_PREFIXES = ("veth", "docker", "br-", "virbr", "vmnet", "tun", "tap",
                  "wg", "dummy", "tailscale", "zt", "can", "sit", "ip6tnl")


def _iface_type(name: str) -> str | None:
    """物理网卡类型：wifi / wired；回环或虚拟网卡返回 None。"""
    if name == "lo" or name.startswith(_VIRT_PREFIXES):
        return None
    base = "/sys/class/net/" + name
    if not os.path.isdir(base):
        return None
    is_wifi = os.path.isdir(base + "/wireless") or name.startswith(("wlan", "wl"))
    has_dev = os.path.exists(base + "/device")
    if not is_wifi and not has_dev:
        return None
    return "wifi" if is_wifi else "wired"


def _iface_ip(name: str) -> str | None:
    """该网卡 scope=global 的第一个 IPv4；读不到返回 None。"""
    try:
        out = subprocess.run(
            ["ip", "-4", "-o", "addr", "show", "dev", name, "scope", "global"],
            capture_output=True, text=True, timeout=1.0, check=False,
        ).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    for line in out.splitlines():
        parts = line.split()
        if "inet" in parts:
            idx = parts.index("inet") + 1
            if idx < len(parts):
                return parts[idx].split("/", 1)[0]
    return None


def _iface_operstate(name: str) -> str:
    try:
        with open("/sys/class/net/" + name + "/operstate", "r", encoding="utf-8") as fp:
            return fp.read().strip()
    except OSError:
        return "unknown"


def _iface_link_mbps(name: str) -> float | None:
    try:
        with open("/sys/class/net/" + name + "/speed", "r", encoding="utf-8") as fp:
            value = int(fp.read().strip())
    except (OSError, ValueError):
        return None
    return float(value) if value > 0 else None


def _iface_carrier(name: str) -> int | None:
    """链路载波：1=插线/关联，0=断开；读不到返回 None。"""
    try:
        with open("/sys/class/net/" + name + "/carrier", "r", encoding="utf-8") as fp:
            return int(fp.read().strip())
    except (OSError, ValueError):
        return None


def _iface_score(name: str, active: str | None) -> int:
    """连接质量打分：默认出口 > 有 IPv4 > operstate=up > carrier=1。
    用来在同类型的多张网卡（如 wlan0 空、wlan1 已连接）中挑真正在用的那张。"""
    score = 0
    if active is not None and name == active:
        score += 8
    if _iface_ip(name):
        score += 4
    if _iface_operstate(name) == "up":
        score += 2
    if _iface_carrier(name) == 1:
        score += 2
    return score


def _pick_best(names: list[str], active: str | None) -> str | None:
    if not names:
        return None
    return sorted(names, key=lambda n: (-_iface_score(n, active), n))[0]


def _physical_ifaces() -> list[tuple[str, str]]:
    """按有线/无线各选一张“真正连着”的网卡，返回 (name, type)。

    不能按名字排序取第一：同一无线芯片可能虚拟出多张接口，例如 wlan0 一直
    空着、wlan1 才是连上路由器的那张；按名字会误选空的 wlan0。
    """
    wired: list[str] = []
    wifi: list[str] = []
    try:
        names = sorted(os.listdir("/sys/class/net"))
    except OSError:
        names = []
    for name in names:
        kind = _iface_type(name)
        if kind == "wired":
            wired.append(name)
        elif kind == "wifi":
            wifi.append(name)

    active, _ = _active_interface()
    chosen: list[tuple[str, str]] = []
    best_wired = _pick_best(wired, active)
    if best_wired is not None:
        chosen.append((best_wired, "wired"))
    best_wifi = _pick_best(wifi, active)
    if best_wifi is not None:
        chosen.append((best_wifi, "wifi"))
    return chosen


def read_network() -> dict[str, object]:
    """物理网卡按有线/无线各一条上报，含各自 IPv4；/proc/net/dev 差分算速率。"""
    now = time.monotonic()
    cur: dict[str, tuple[int, int]] = {}
    try:
        with open("/proc/net/dev", "r", encoding="utf-8") as fp:
            lines = fp.readlines()[2:]
    except OSError:
        return _net_empty()

    for line in lines:
        if ":" not in line:
            continue
        name, rest = line.split(":", 1)
        name = name.strip()
        fields = rest.split()
        if len(fields) < 9:
            continue
        try:
            rx = int(fields[0])
            tx = int(fields[8])
        except ValueError:
            continue
        cur[name] = (rx, tx)

    interfaces: list[dict[str, object]] = []
    total_rx = total_tx = 0
    have_rate = False
    for name, kind in _physical_ifaces():
        rx, tx = cur.get(name, (0, 0))
        ip = _iface_ip(name)
        state = _iface_operstate(name)
        prev = _net_prev.get(name)
        rx_rate = tx_rate = None
        if prev is not None:
            elapsed = now - prev[2]
            if elapsed > 0 and rx >= prev[0] and tx >= prev[1]:
                rx_rate = int((rx - prev[0]) / elapsed)
                tx_rate = int((tx - prev[1]) / elapsed)
                total_rx += rx_rate
                total_tx += tx_rate
                have_rate = True
        interfaces.append({
            "id": name,
            "name": name,
            "type": kind,
            "status": "up" if (state in ("up", "unknown") or bool(ip)) else "down",
            "link_mbps": _iface_link_mbps(name),
            "ip": ip,
            "rx_bytes_per_sec": rx_rate,
            "tx_bytes_per_sec": tx_rate,
        })

    _net_prev.clear()
    for name, (rx, tx) in cur.items():
        _net_prev[name] = (rx, tx, now)

    out = _net_empty()
    out["interfaces"] = interfaces
    out["rx_bytes_per_sec"] = total_rx if have_rate else None
    out["tx_bytes_per_sec"] = total_tx if have_rate else None
    active, kind = _active_interface()
    out["active_id"] = active
    out["active_type"] = kind
    return out


def _active_interface() -> tuple[str | None, str | None]:
    """按默认路由判断主用网卡；查不到就给 None。"""
    try:
        with open("/proc/net/route", "r", encoding="utf-8") as fp:
            next(fp)
            for line in fp:
                parts = line.split()
                if len(parts) < 4:
                    continue
                iface, dest, _gw, flags = parts[0], parts[1], parts[2], parts[3]
                if dest != "00000000":
                    continue
                if int(flags, 16) & 0x1 == 0:
                    continue
                if iface.startswith(("wlan", "wl")):
                    return iface, "wifi"
                return iface, "wired"
    except (OSError, ValueError, IndexError):
        pass
    return None, None


# ---------------------------------------------------------------- 杂项


def read_uptime_seconds() -> int | None:
    try:
        with open("/proc/uptime", "r", encoding="utf-8") as fp:
            return int(float(fp.readline().split()[0]))
    except (OSError, ValueError, IndexError):
        return None


def read_process_count() -> int | None:
    try:
        entries = os.listdir("/proc")
    except OSError:
        return None
    return sum(1 for e in entries if e.isdigit())


def hostname() -> str:
    return socket.gethostname()


def local_ips() -> list[str]:
    """本机非回环 IPv4，最多 4 条。

    用 `ip -4 -o addr show scope global` 取全局地址（顺序即内核顺序，
    第一条通常就是主用网卡）；拿不到再退到 UDP 选路。
    注意：早期版本解析 /proc/net/fib_trie 时把以 "|--" 开头的地址行全
    跳过了，导致在真机上恒返回空（屏幕显示 ip=-），故改用 iproute2。
    """
    ips: list[str] = []
    try:
        out = subprocess.run(
            ["ip", "-4", "-o", "addr", "show", "scope", "global"],
            capture_output=True, text=True, timeout=1.5, check=False,
        ).stdout
        for line in out.splitlines():
            parts = line.split()
            if "inet" not in parts:
                continue
            idx = parts.index("inet") + 1
            if idx >= len(parts):
                continue
            addr = parts[idx].split("/", 1)[0].strip()
            if addr and addr not in ips:
                ips.append(addr)
    except (OSError, subprocess.SubprocessError):
        pass
    if not ips:
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.settimeout(0.2)
            s.connect(("1.1.1.1", 53))  # 只做选路，不发包
            addr = s.getsockname()[0]
            if addr and not addr.startswith("127."):
                ips.append(addr)
            s.close()
        except OSError:
            pass
    return [ip for ip in ips if not ip.startswith("127.")][:4]


def clock_synced() -> bool | None:
    """是否已同步：先问 systemd（兼容 chrony / timesyncd / ntp），再退回痕迹判断。

    早期版本只认 systemd-timesyncd 的两个路径，而泰山派用 chrony，
    于是恒为 None（固件显示 clock_synced=0），故改为问 timedatectl。
    """
    try:
        out = subprocess.run(
            ["timedatectl", "show", "-p", "NTPSynchronized", "--value"],
            capture_output=True, text=True, timeout=1.5, check=False,
        ).stdout.strip().lower()
        if out == "yes":
            return True
        if out == "no":
            return False
    except (OSError, subprocess.SubprocessError):
        pass
    for line in ("/run/systemd/timesync/synchronized", "/var/lib/systemd/timesync/clock"):
        if os.path.exists(line):
            return True
    return None


def _first_number(text: str) -> float | None:
    """取文本里第一个数字，兼容 '12@800000000Hz'、'12%'、'12'。"""
    import re
    match = re.search(r"-?\d+(?:\.\d+)?", text or "")
    return float(match.group()) if match else None


def _gpu_usage_percent() -> float | None:
    """瑞芯微(Mali) GPU 负载：devfreq load 优先，其次 utilisation/utilization。"""
    for pattern in ("/sys/class/devfreq/*gpu*/load",
                    "/sys/class/devfreq/*gpu*/utilisation",
                    "/sys/class/devfreq/*gpu*/utilization"):
        for path in sorted(glob.glob(pattern)):
            try:
                with open(path, "r", encoding="utf-8") as fp:
                    value = _first_number(fp.read())
            except OSError:
                continue
            if value is not None and 0.0 <= value <= 100.0:
                return round(value, 1)
    return None


def _gpu_name() -> str | None:
    for path in sorted(glob.glob("/sys/class/devfreq/*gpu*/device/of_node/compatible")):
        try:
            with open(path, "rb") as fp:
                raw = fp.read()
        except OSError:
            continue
        for part in raw.split(b"\x00"):
            text = part.decode("ascii", "ignore").strip()
            low = text.lower()
            if "mali" in low or "gpu" in low:
                for gen in ("g610", "g57", "g52", "g31", "g78"):
                    if gen in low:
                        return "Mali-" + gen.upper()
                return text
    if glob.glob("/sys/class/devfreq/*gpu*"):
        return "Mali GPU"
    return None


def _gpu_temp_celsius() -> float | None:
    for type_path in sorted(glob.glob("/sys/class/thermal/thermal_zone*/type")):
        try:
            with open(type_path, "r", encoding="utf-8") as fp:
                zone_type = fp.read().strip().lower()
        except OSError:
            continue
        if "gpu" not in zone_type:
            continue
        temp_path = type_path.rsplit("/", 1)[0] + "/temp"
        try:
            with open(temp_path, "r", encoding="utf-8") as fp:
                raw = int(fp.read().strip())
        except (OSError, ValueError):
            continue
        celsius = raw / 1000.0 if abs(raw) > 1000 else float(raw)
        if -50.0 < celsius < 200.0:
            return round(celsius, 1)
    return None


def read_gpu() -> dict[str, object]:
    """瑞芯微(Mali) GPU：利用率读 devfreq load，温度读 gpu-thermal；显存一般拿不到。"""
    return {
        "name": _gpu_name(),
        "usage_percent": _gpu_usage_percent(),
        "temp_celsius": _gpu_temp_celsius(),
        "memory_used_bytes": None,
        "memory_total_bytes": None,
    }


def read_services(_names: tuple[str, ...] = ()) -> dict[str, object]:
    """本阶段不查服务状态；给空对象，屏幕显示「未上报」而不是 0 个在跑。"""
    return {}
