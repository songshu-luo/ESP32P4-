"""Agent 双发通道（批次 C）——同一帧同时走 MQTT 与 HTTP。

设计要点（与批次 C 任务书 D01–D16 对应）：

  - MQTT 只是一个回调：Sender 不导入 paho，也不持有 client；
  - HTTP 在独立守护线程里，send() 只写单槽，永不阻塞主循环；
  - 每路（metrics / status）各一个单槽，新帧覆盖旧帧并记 dropped_local；
  - boot_id 每次进程启动生成一次；seq 进程内单调递增，只在重启时归零；
  - 失败退避 1→2→4→8→16→30 s（±20% 抖动），401 下限 30 s，403 固定 30 s；
  - 400 / 413 是不可重试的错误，直接丢帧；2xx 清槽；其余保留最新帧重试；
  - 连接复用 http.client.HTTPConnection，断线 / 读超时后重建并同帧重试一次。

只用标准库；模块级的 LOG 由 Agent 配置 handler，这里不调 basicConfig。
"""

from __future__ import annotations

import http.client
import json
import logging
import random
import socket
import sys
import threading
import time
import uuid
from datetime import datetime, timezone
from urllib.parse import urlsplit

LOG = logging.getLogger("sender")

# 固件上限：/api/v1/ingest 的 body 8192 字节（D14）
MAX_BODY_BYTES = 8192

INGEST_PATH = "/api/v1/ingest"

# 连接 / 读超时（D04）。HTTPConnection 的 timeout 同时作用于 connect 与 socket，
# 所以连上之后再把 socket 的超时改成读超时。
CONNECT_TIMEOUT = 3.0
READ_TIMEOUT = 4.0

# 失败退避序列（D11）
BACKOFF_STEPS = (1.0, 2.0, 4.0, 8.0, 16.0, 30.0)
AUTH_BACKOFF_MIN = 30.0       # 401（D12）：退太快会被固件锁 60 s
FORBIDDEN_BACKOFF = 30.0      # 403（D12）：固定 30 s

SUMMARY_INTERVAL = 60.0

# 两帧 HTTP 之间的最小间隔：固件单设备限流 2 req/s，启动瞬间 metrics +
# status 容易撞在同一秒，这里留 0.5 s 余量。
MIN_POST_INTERVAL = 0.5

VALID_MODES = ("mqtt", "http", "both")
KINDS = ("metrics", "status")


def _utc_now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _jitter(delay: float) -> float:
    """±20% 抖动，避免多台 Agent 同时重连打爆固件。"""
    return delay * random.uniform(0.8, 1.2)


class Sender:
    """把一帧信封分发给 MQTT 与 HTTP。

    cfg 需要提供：device_id、status_topic、metrics_topic（后两个可缺省，
    缺省时按 device_id 拼），以及 push_mode / push_target / device_token /
    platform 四个推送字段。
    """

    def __init__(self, cfg, mqtt_publish=None) -> None:
        self._cfg = cfg
        self._mqtt = mqtt_publish
        self._device_id = str(getattr(cfg, "device_id", "") or "")
        self._platform = str(getattr(cfg, "platform", "unknown") or "unknown")

        # 进程级身份：boot_id 只生成一次，seq 只在本进程内递增（D07 / D08）
        self._boot_id = uuid.uuid4().hex[:12]
        self._seq = 0
        self._seq_lock = threading.Lock()
        self._send_lock = threading.Lock()

        # 单槽：kind -> {"ver": int, "seq": int, "body": bytes}
        self._slots: dict[str, dict] = {kind: None for kind in KINDS}
        self._slot_ver = 0
        self._cond = threading.Condition()

        self._stopped = False
        self._worker: threading.Thread | None = None

        # 统计
        self._ok = 0
        self._fail = 0
        self._drop_local = 0
        self._drop_big = 0
        self._failing = False

        # 退避状态
        self._streak = 0
        self._backoff = BACKOFF_STEPS[0]
        self._next_at = 0.0
        self._last_post_at = 0.0
        self._last_summary = time.monotonic()

        # HTTP 连接
        self._conn = None
        self._scheme = "http"
        self._host = ""
        self._port = 80
        self._token = ""

        configured = str(getattr(cfg, "push_mode", "both") or "both").strip().lower()
        if configured not in VALID_MODES:
            LOG.error("PUSH_MODE=%r 非法（只接受 %s），按 both 处理",
                      configured, "/".join(VALID_MODES))
            configured = "both"

        target = str(getattr(cfg, "push_target", "") or "").strip()
        token = str(getattr(cfg, "device_token", "") or "").strip()

        self._mode = configured
        if configured in ("http", "both"):
            if not token:
                # D05：新键没配就静默失败更糟；降级但不阻止 Agent 启动
                LOG.error("未配置 DEVICE_TOKEN，降级为纯 MQTT")
                self._mode = "mqtt"
            elif not target:
                LOG.error("未配置 PUSH_TARGET，降级为纯 MQTT")
                self._mode = "mqtt"
            elif not self._parse_target(target):
                LOG.error("PUSH_TARGET=%r 非法（需要 http://host[:port]），降级为纯 MQTT",
                          target)
                self._mode = "mqtt"

        # "both" 不包含子串 "mqtt"，必须按枚举判断
        self._use_mqtt = self._mode in ("mqtt", "both")
        self._use_http = self._mode in ("http", "both")

        if self._use_http:
            self._worker = threading.Thread(
                target=self._worker_loop, name="sender-http", daemon=True
            )
            self._worker.start()
            LOG.info("HTTP 双发已启用：mode=%s target=%s platform=%s boot_id=%s",
                     self._mode, target, self._platform, self._boot_id)
        else:
            LOG.info("HTTP 双发未启用：mode=%s（只走 MQTT）", self._mode)

    # ---------- 对外接口 ----------

    def send(self, kind: str, envelope: dict, retain: bool = False):
        """主循环调用：MQTT 立即发，HTTP 只写槽，永不阻塞。

        返回 MQTT 回调的返回值（供 offline 帧等待 publish 确认），没有 MQTT
        或 MQTT 未连接时返回 None。
        """
        if kind not in KINDS:
            LOG.error("未知帧类型 %r，已忽略", kind)
            return None

        result = None
        if self._use_mqtt and self._mqtt is not None:
            try:
                result = self._mqtt(self._topic(kind), envelope, retain)
            except Exception as exc:  # 回调异常不能把主循环带走
                LOG.error("MQTT 发布回调异常：%s", exc)

        if self._use_http:
            # 组帧与入槽必须在同一把锁里：on_connect 线程和主循环同时 send 时，
            # 不能让 seq 小的帧后落槽，把新帧盖掉。
            with self._send_lock:
                try:
                    body, seq = self._build_body(kind, envelope)
                except Exception as exc:
                    LOG.error("HTTP 组帧失败（%s）：%s", kind, exc)
                    return result

                if len(body) > MAX_BODY_BYTES:
                    # D14：先量再发，省一次往返；日志能直接看出是哪一路超限
                    with self._cond:
                        self._drop_big += 1
                    LOG.error("HTTP %s 帧 %d 字节 > %d，已丢弃",
                              kind, len(body), MAX_BODY_BYTES)
                    return result

                with self._cond:
                    old = self._slots[kind]
                    # D09：只保最新帧。已经在发送途中的旧帧不算丢弃——它确实发出去了，
                    # 只是响应还没回来；只有「还没发走就被覆盖」才是 drop_local。
                    if old is not None and not old.get("in_flight"):
                        self._drop_local += 1
                    self._slot_ver += 1
                    self._slots[kind] = {
                        "ver": self._slot_ver,
                        "seq": seq,
                        "body": body,
                        "in_flight": False,
                    }
                    self._cond.notify_all()
        return result

    def wake(self) -> None:
        """打断 worker 的等待（退出信号用），不改变停止位。"""
        with self._cond:
            self._cond.notify_all()

    def close(self, timeout: float = 2.0) -> None:
        """置停止位并等 worker 退出；最多等 timeout 秒。"""
        with self._cond:
            self._stopped = True
            self._cond.notify_all()
        worker = self._worker
        if worker is not None:
            worker.join(timeout)
            if worker.is_alive():
                LOG.warning("HTTP 线程未在 %.1f s 内退出（可能正卡在网络超时），"
                            "进程退出时由守护线程结束", timeout)
                return
        self._drop_conn()

    def stats(self) -> dict:
        with self._cond:
            return {
                "mode": self._mode,
                "boot_id": self._boot_id,
                "seq": self._seq,
                "ok": self._ok,
                "fail": self._fail,
                "drop_local": self._drop_local,
                "drop_big": self._drop_big,
                "backoff": round(self._backoff, 2),
                "min_interval": MIN_POST_INTERVAL,
                "pending_metrics": self._slots["metrics"] is not None,
                "pending_status": self._slots["status"] is not None,
                "thread_alive": self._worker.is_alive() if self._worker else False,
            }

    # ---------- 组帧 ----------

    def _topic(self, kind: str) -> str:
        attr = f"{kind}_topic"
        topic = getattr(self._cfg, attr, "")
        if topic:
            return str(topic)
        return f"hub/v1/devices/{self._device_id}/{kind}"

    def _next_seq(self) -> int:
        with self._seq_lock:
            self._seq += 1
            return self._seq

    def _build_body(self, kind: str, envelope: dict) -> tuple[bytes, int]:
        """HTTP 外层字段 + 完整 MQTT 信封（D06 / D07）。"""
        seq = self._next_seq()
        outer = {
            "device_id": self._device_id,
            "boot_id": self._boot_id,
            "seq": seq,
            "platform": self._platform,
            kind: envelope,
        }
        text = json.dumps(outer, ensure_ascii=False, separators=(",", ":"))
        return text.encode("utf-8"), seq

    def _parse_target(self, target: str) -> bool:
        try:
            parts = urlsplit(target if "://" in target else f"http://{target}")
            if parts.scheme not in ("http", "https") or not parts.hostname:
                return False
            port = parts.port  # 非法端口会抛 ValueError
        except ValueError:
            return False

        if parts.path not in ("", "/") or parts.query:
            LOG.warning("PUSH_TARGET 里的路径 %r 会被忽略，固定使用 %s",
                        parts.path + (("?" + parts.query) if parts.query else ""),
                        INGEST_PATH)
        self._scheme = parts.scheme
        self._host = parts.hostname
        self._port = port or (443 if parts.scheme == "https" else 80)
        self._token = str(getattr(self._cfg, "device_token", "") or "").strip()
        return True

    # ---------- HTTP worker ----------

    def _worker_loop(self) -> None:
        while True:
            item = None
            stopping = False
            summary = None
            with self._cond:
                while True:
                    now = time.monotonic()
                    if now - self._last_summary >= SUMMARY_INTERVAL:
                        self._last_summary = now
                        # 不在锁内写日志：文件 I/O 再快也不该挡住 send()
                        summary = (self._ok, self._fail, self._drop_local,
                                   self._drop_big, self._backoff)
                        break

                    if self._stopped:
                        # 退出时只尝试序号最大的一帧：offline 是最后塞进来的，
                        # 先发低序号帧会挤掉 2 s 的关闭窗口，也会让固件乱序 dedup。
                        item = self._pick_locked(newest=True)
                        stopping = True
                        break

                    if not self._has_pending_locked():
                        self._cond.wait(timeout=1.0)
                        continue

                    # 两个条件必须同时满足：退避到期，且距上一帧已过最小间隔。
                    # 只差最小间隔时短等剩余时间，不忙等。
                    next_allowed = max(self._next_at,
                                       self._last_post_at + MIN_POST_INTERVAL)
                    if now < next_allowed:
                        self._cond.wait(timeout=min(next_allowed - now, 1.0))
                        continue

                    # 正常路径按 seq 从小到大发：固件只接受 seq 严格递增的帧，
                    # status 先发会让后到的低 seq metrics 被 dedup 掉。
                    item = self._pick_locked(newest=False)
                    break

            if summary is not None:
                LOG.info("HTTP 汇总：ok=%d fail=%d drop_local=%d drop_big=%d "
                         "当前退避=%.1fs", *summary)
                continue

            if item is None:
                break

            kind, ver, body = item
            try:
                try:
                    code, text = self._post(body)
                except (http.client.HTTPException, OSError) as exc:
                    self._clear_in_flight(kind, ver)
                    self._note_failure()
                    LOG.warning("HTTP 发送失败（%s）：%s: %s",
                                kind, type(exc).__name__, exc)
                    if stopping:
                        break
                    continue

                self._handle_response(kind, ver, code, text)
                self._clear_in_flight(kind, ver)
            except Exception:
                # worker 死掉 = HTTP 永久静默，比单帧失败严重得多。
                # 记完整栈并退避，保证线程继续活下去。
                self._drop_conn()
                delay = self._note_failure()
                LOG.exception("HTTP worker 处理异常（%s），%.1f s 后继续",
                              kind, delay)
            if stopping:
                break

    def _clear_in_flight(self, kind: str, ver: int) -> None:
        with self._cond:
            slot = self._slots[kind]
            if slot is not None and slot["ver"] == ver:
                slot["in_flight"] = False

    def _has_pending_locked(self) -> bool:
        return any(self._slots[kind] is not None for kind in KINDS)

    def _pick_locked(self, newest: bool):
        best = None
        for kind in KINDS:
            slot = self._slots[kind]
            if slot is None:
                continue
            if best is None or (
                slot["seq"] > best[3] if newest else slot["seq"] < best[3]
            ):
                best = (kind, slot["ver"], slot["body"], slot["seq"])
        if best is None:
            return None
        # 标记「已在发送途中」：这期间被新帧覆盖不记 drop_local
        self._slots[best[0]]["in_flight"] = True
        return best[0], best[1], best[2]

    def _handle_response(self, kind: str, ver: int, code: int, text: str) -> None:
        if 200 <= code < 300:
            with self._cond:
                self._ok += 1
                slot = self._slots[kind]
                # 发送期间可能已经有新帧覆盖，不能把新帧一起清掉
                if slot is not None and slot["ver"] == ver:
                    self._slots[kind] = None
                self._streak = 0
                self._backoff = BACKOFF_STEPS[0]
                self._next_at = 0.0
                recovered = self._failing
                self._failing = False
            if recovered:
                LOG.info("HTTP 已恢复（%s 帧送达）", kind)
            return

        # 400 / 413：重试一万次也不会成功，丢帧（D12）
        if code in (400, 413):
            with self._cond:
                self._fail += 1
                slot = self._slots[kind]
                if slot is not None and slot["ver"] == ver:
                    self._slots[kind] = None
                self._next_at = 0.0
                self._failing = True
            LOG.error("HTTP %s 帧被拒绝：%d %s（不可重试，已丢弃）",
                      kind, code, _short(text))
            return

        # 401：token 错，保留帧，退避下限锁 30 s（D12 / R5）
        if code == 401:
            delay = self._note_failure(min_delay=AUTH_BACKOFF_MIN)
            LOG.error("HTTP 401：DEVICE_TOKEN 无效，保留最新帧，%.0f s 后重试", delay)
            return

        # 403：设备不在白名单 / 被禁用，固定 30 s
        if code == 403:
            delay = self._note_failure(fixed_delay=FORBIDDEN_BACKOFF)
            LOG.error("HTTP 403：设备未登记或已禁用，保留最新帧，%.0f s 后重试", delay)
            return

        # 429：固件全局限流 / 单设备限流，按正常退避
        if code == 429:
            delay = self._note_failure()
            LOG.warning("HTTP 429：被固件限流，%.0f s 后重试", delay)
            return

        # 5xx：固件暂时不可用（not_ready 等），重试同一帧
        if 500 <= code < 600:
            delay = self._note_failure()
            LOG.warning("HTTP %d：固件暂时不可用，%.0f s 后重试", code, delay)
            return

        # 其它 3xx/4xx：按永久错误丢帧，避免卡住后续 seq
        with self._cond:
            self._fail += 1
            slot = self._slots[kind]
            if slot is not None and slot["ver"] == ver:
                self._slots[kind] = None
            self._next_at = 0.0
            self._failing = True
        LOG.error("HTTP %s 帧返回未预期状态 %d %s（已丢弃）",
                  kind, code, _short(text))

    def _note_failure(self, *,
                      min_delay: float = 0.0,
                      fixed_delay: float | None = None) -> float:
        """记一次失败并算下次重试时刻；返回实际使用的退避秒数。"""
        with self._cond:
            self._fail += 1
            self._streak += 1
            idx = min(self._streak - 1, len(BACKOFF_STEPS) - 1)
            base = BACKOFF_STEPS[idx]
            if fixed_delay is not None:
                delay = fixed_delay
            else:
                delay = _jitter(base)
                if min_delay:
                    delay = max(min_delay, delay)
            self._backoff = delay
            self._next_at = time.monotonic() + delay
            self._failing = True
            return delay

    # ---------- 连接管理 ----------

    def _ensure_conn(self):
        if self._conn is not None:
            return self._conn
        cls = (http.client.HTTPSConnection if self._scheme == "https"
               else http.client.HTTPConnection)
        conn = cls(self._host, self._port, timeout=CONNECT_TIMEOUT)
        try:
            conn.connect()
        except OSError:
            conn.close()
            raise
        if conn.sock is not None:
            # connect 用 3 s，之后的读写用 4 s（D04）
            conn.sock.settimeout(READ_TIMEOUT)
        self._conn = conn
        return conn

    def _drop_conn(self) -> None:
        conn, self._conn = self._conn, None
        if conn is not None:
            try:
                conn.close()
            except OSError:
                pass

    def _post(self, body: bytes) -> tuple[int, str]:
        """POST 一帧；断线 / 读超时后重建连接，同帧再试一次（D13）。"""
        # 真正发起请求的瞬间就占用最小间隔：失败了也算，避免连续重试打限流。
        with self._cond:
            self._last_post_at = time.monotonic()
        last_exc = None
        for attempt in (1, 2):
            try:
                conn = self._ensure_conn()
                conn.request(
                    "POST",
                    INGEST_PATH,
                    body=body,
                    headers={
                        "Content-Type": "application/json",
                        "Authorization": f"Bearer {self._token}",
                    },
                )
                resp = conn.getresponse()
                data = resp.read()
                code = resp.status
                header = (resp.getheader("Connection") or "").lower()
                if header == "close" or getattr(resp, "will_close", False):
                    self._drop_conn()
                return code, data.decode("utf-8", "replace")
            except (http.client.HTTPException, OSError) as exc:
                last_exc = exc
                self._drop_conn()
                if attempt == 1:
                    continue
                raise
        raise last_exc  # pragma: no cover - 循环必然 return 或 raise

    # ---------- 日志 ----------

def _short(text: str, limit: int = 200) -> str:
    text = (text or "").strip().replace("\n", " ")
    return text if len(text) <= limit else text[:limit] + "…"


# ---------------------------------------------------------------- selftest


class _SelfTestConfig:
    """selftest 用的最小配置，不读真实 env。"""

    def __init__(self, device_id: str, target: str, token: str) -> None:
        self.device_id = device_id
        self.push_mode = "http"
        self.push_target = target
        self.device_token = token
        self.platform = "windows"
        self.status_topic = f"hub/v1/devices/{device_id}/status"
        self.metrics_topic = f"hub/v1/devices/{device_id}/metrics"


def _parse_args(argv: list[str]) -> dict[str, str]:
    values = {"target": "", "token": "", "device-id": "windows-main"}
    i = 0
    while i < len(argv):
        arg = argv[i]
        if arg in ("--target", "--token", "--device-id"):
            if i + 1 >= len(argv):
                raise ValueError(f"{arg} 缺少参数")
            values[arg[2:]] = argv[i + 1]
            i += 2
        elif arg in ("-h", "--help"):
            raise ValueError("help")
        else:
            raise ValueError(f"未知参数 {arg}")
    return values


def _selftest(argv: list[str]) -> int:
    """只发 3 帧 status（state=online），逐帧打印 HTTP 返回码。"""
    try:
        args = _parse_args(argv)
    except ValueError as exc:
        if str(exc) != "help":
            sys.stderr.write(f"{exc}\n")
        sys.stderr.write(
            "用法：python sender.py --selftest --target http://192.168.0.100 "
            "--token <32hex> [--device-id windows-main]\n"
        )
        return 2

    if not args["target"] or not args["token"]:
        sys.stderr.write("--target 与 --token 必填\n")
        return 2

    cfg = _SelfTestConfig(args["device-id"], args["target"], args["token"])
    sender = Sender(cfg, mqtt_publish=None)
    if not sender._use_http:  # selftest 就是验 HTTP，降级了直接报错
        sys.stderr.write("HTTP 未启用：检查 --target / --token 是否合法\n")
        sender.close(timeout=0.1)
        return 2

    print(f"selftest：{args['device-id']} -> {args['target']}{INGEST_PATH} "
          f"（3 帧 status，state=online）")
    failed = 0
    try:
        for i in range(1, 4):
            envelope = {
                "schema_version": 6,
                "device_id": args["device-id"],
                "timestamp_utc": _utc_now_iso(),
                "message_id": f"{args['device-id']}-selftest-{i}",
                "valid_for_seconds": 15,
                "payload": {
                    "state": "online",
                    "agent_version": "selftest",
                    "hostname": _hostname(),
                    "ips": [],
                    "uptime_seconds": 0,
                    "clock_synced": True,
                },
            }
            body, seq = sender._build_body("status", envelope)
            try:
                code, text = sender._post(body)
            except (http.client.HTTPException, OSError) as exc:
                failed += 1
                print(f"[{i}/3] seq={seq} 网络错误：{type(exc).__name__}: {exc}")
            else:
                if not 200 <= code < 300:
                    failed += 1
                print(f"[{i}/3] seq={seq} HTTP {code} {_short(text)}")
            if i < 3:
                time.sleep(0.8)  # 固件单设备 2 req/s，留足余量
    finally:
        sender.close(timeout=2.0)
    return 0 if failed == 0 else 1


def _hostname() -> str:
    try:
        return socket.gethostname()
    except OSError:
        return "unknown"


if __name__ == "__main__":
    if "--selftest" in sys.argv[1:]:
        rest = [a for a in sys.argv[1:] if a != "--selftest"]
        sys.exit(_selftest(rest))
    sys.stderr.write("本文件是 Agent 的 HTTP/MQTT 双发模块；自测请加 --selftest\n")
    sys.exit(2)