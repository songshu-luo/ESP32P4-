#!/usr/bin/env bash
# Smart Terminal Linux 被控端 —— 一键安装（M2b/B3：自包含下载版）
#
# 推荐用法（一条命令，脚本自己从板子取 agent）：
#   curl -fsSL http://<板子IP>/agent/install-linux.sh \
#     | sudo sh -s -- --id linux-xxxxxx --token <32位hex> --board http://<板子IP>
#
# 源码目录里直接跑（开发用，从本地文件装，不下载）：
#   sudo bash install-linux.sh --id ... --token ... --board ...
#
# 可选参数：
#   --force        覆盖已存在且 token/id 不同的配置
#   --no-systemd   不装 systemd，强制 nohup 常驻（容器 / 精简系统）
#   --dir PATH     临时下载目录（默认自动建临时目录，装完自动删）
#
# 做四件事：取文件 → 写配置(600) → 挂 systemd（没有就 nohup）→ 立刻推首帧。

# 注意：这条脚本会被 `curl … | sudo sh -s --` 执行，而 Ubuntu 的 sh 是 dash，
# 所以这里只能用 POSIX 语法（不能用 BASH_SOURCE、数组、pipefail）。
set -eu
# bash 下补上 pipefail（dash 没有这个选项，跳过即可）
if [ -n "${BASH_VERSION:-}" ]; then set -o pipefail; fi

APPDIR=/opt/smart-terminal-agent
CONFDIR=/etc/smart-terminal-agent
ENVFILE="$CONFDIR/agent.env"
UNIT=/etc/systemd/system/smart-terminal-agent.service
SERVICE=smart-terminal-agent
LOGFILE=/var/log/smart-terminal-agent.log
PIDFILE=/run/smart-terminal-agent.pid

DEVICE_ID=""
DEVICE_TOKEN=""
BOARD_URL=""
FORCE=0
NO_SYSTEMD=0
WORKDIR=""

ok()   { printf "✅ %s\n" "$*"; }
bad()  { printf "❌ %s\n" "$*" >&2; }
info() { printf "   %s\n" "$*"; }
warn() { printf "⚠️  %s\n" "$*"; }

usage() {
    cat <<'TXT'
Smart Terminal Linux 被控端 —— 一键安装

推荐用法（脚本自己从板子取 agent）：
  curl -fsSL http://<板子IP>/agent/install-linux.sh \
    | sudo sh -s -- --id linux-xxxxxx --token <32位hex> --board http://<板子IP>

源码目录里直接跑（开发用，从本地文件装，不下载）：
  sudo bash install-linux.sh --id ... --token ... --board ...

可选参数：
  --force        覆盖已存在且 token/id 不同的配置
  --no-systemd   不装 systemd，强制 nohup 常驻（容器 / 精简系统）
  --dir PATH     临时下载目录（默认自动建临时目录，装完自动删）

做四件事：取文件 → 写配置(600) → 挂 systemd（没有就 nohup）→ 立刻推首帧。
TXT
    exit 0
}

need_value() {
    if [ "$#" -lt 2 ] || [ -z "$2" ]; then
        bad "参数 $1 后面缺值"; exit 1
    fi
}

while [ $# -gt 0 ]; do
    case "$1" in
        --id)         need_value "$1" "${2:-}"; DEVICE_ID="$2";  shift 2 ;;
        --token)      need_value "$1" "${2:-}"; DEVICE_TOKEN="$2"; shift 2 ;;
        --board)      need_value "$1" "${2:-}"; BOARD_URL="$2";  shift 2 ;;
        --dir)        need_value "$1" "${2:-}"; WORKDIR="$2";    shift 2 ;;
        --force)      FORCE=1; shift ;;
        --no-systemd) NO_SYSTEMD=1; shift ;;
        -h|--help)    usage ;;
        *) bad "未知参数：$1（可用 --id/--token/--board/--force/--no-systemd/--dir）"; exit 1 ;;
    esac
done

echo "== Smart Terminal Linux 被控端安装 =="

if [ "$(id -u)" -ne 0 ]; then
    bad "需要 root：请用 sudo 运行（或 curl … | sudo sh -s -- …）"
    exit 1
fi

if [ -z "$DEVICE_ID" ] || [ -z "$DEVICE_TOKEN" ] || [ -z "$BOARD_URL" ]; then
    bad "参数不全：--id / --token / --board 三个都要给"
    info "例：curl -fsSL http://192.168.50.10/agent/install-linux.sh | sudo sh -s -- \\"
    info "      --id linux-3f2a91 --token <32位hex> --board http://192.168.50.10"
    exit 1
fi

BOARD_URL="${BOARD_URL%/}"
case "$BOARD_URL" in
    http://*|https://*) ;;
    *) BOARD_URL="http://$BOARD_URL" ;;
esac

# ---- 1. 依赖（缺什么给中文提示，不自动装包）----
if ! command -v python3 >/dev/null 2>&1; then
    bad "找不到 python3。请先安装：apt install -y python3（或 dnf/yum install python3）"
    exit 1
fi
PY_VER=$(python3 -c 'import sys;print("%d.%d"%sys.version_info[:2])')
info "python3 版本 $PY_VER"
[ "$(python3 -c 'import sys;print(sys.version_info>=(3,7))')" = "True" ] \
    || { bad "python3 太旧（需 3.7+）"; exit 1; }

FETCH=""
if command -v curl >/dev/null 2>&1; then
    FETCH="curl"
elif command -v wget >/dev/null 2>&1; then
    FETCH="wget"
fi
ok "依赖检查通过（下载工具：${FETCH:-无}）"

# ---- 2. 先确认能连上板子，连不上直接给排查方向 ----
probe_board() {
    local url="$1/api/status"
    if [ "$FETCH" = "curl" ]; then
        curl -fsS --max-time 5 "$url" 2>/dev/null | head -c 200
    elif [ "$FETCH" = "wget" ]; then
        wget -q -T 5 -O - "$url" 2>/dev/null | head -c 200
    else
        python3 - "$url" <<'PY' 2>/dev/null | head -c 200
import sys, urllib.request
print(urllib.request.urlopen(sys.argv[1], timeout=5).read().decode("utf-8", "replace"))
PY
    fi
}

if BOARD_JSON=$(probe_board "$BOARD_URL") && [ -n "$BOARD_JSON" ]; then
    ok "板子可达：$BOARD_URL"
else
    bad "连不上板子 $BOARD_URL/api/status"
    info "逐条排查：① 本机与板子是否在同一台路由器下；② 板子 IP 是否变了（去屏幕设置页看）；"
    info "③ 路由器是否开了 AP 隔离 / 访客网络；④ 板子是否断电。"
    exit 1
fi

# ---- 3. 取文件：本地源码目录优先，否则从板子下载 ----
SELF_DIR="$(cd "$(dirname "$0")" 2>/dev/null && pwd || echo .)"
CLEANUP_DIR=""

cleanup() {
    if [ -n "$CLEANUP_DIR" ] && [ -d "$CLEANUP_DIR" ]; then
        rm -rf "$CLEANUP_DIR"
    fi
}
trap cleanup EXIT

if [ -f "$SELF_DIR/linux_agent.py" ] && [ -f "$SELF_DIR/../common/sender.py" ]; then
    SRC_AGENT="$SELF_DIR"
    SRC_COMMON="$SELF_DIR/../common"
    ok "使用本地源码（$SELF_DIR）"
else
    if [ -z "$FETCH" ]; then
        bad "系统里既没有 curl 也没有 wget，无法从板子下载 agent"
        info "装一个再来：apt install -y curl"
        exit 1
    fi
    if [ -n "$WORKDIR" ]; then
        mkdir -p "$WORKDIR"
        TMP="$WORKDIR"
    else
        TMP="$(mktemp -d)"
        CLEANUP_DIR="$TMP"
    fi
    TARBALL="$TMP/linux-agent.tar.gz"
    info "正在从板子下载 agent：$BOARD_URL/agent/linux-agent.tar.gz"
    if [ "$FETCH" = "curl" ]; then
        curl -fsSL --max-time 60 -o "$TARBALL" "$BOARD_URL/agent/linux-agent.tar.gz" \
            || { bad "下载失败（板子上的 /agent/ 可能不可用，固件需 ≥ 20261204）"; exit 1; }
    else
        wget -q -T 60 -O "$TARBALL" "$BOARD_URL/agent/linux-agent.tar.gz" \
            || { bad "下载失败（板子上的 /agent/ 可能不可用，固件需 ≥ 20261204）"; exit 1; }
    fi
    SIZE=$(wc -c < "$TARBALL")
    tar tzf "$TARBALL" >/dev/null 2>&1 || { bad "下载到的包解不开（损坏或不是 tar.gz，${SIZE} 字节）"; exit 1; }
    mkdir -p "$TMP/unpack"
    tar xzf "$TARBALL" -C "$TMP/unpack"
    SRC_AGENT="$TMP/unpack/agent"
    SRC_COMMON="$TMP/unpack/agent"
    [ -f "$SRC_AGENT/linux_agent.py" ] || { bad "包结构不对：找不到 agent/linux_agent.py"; exit 1; }
    ok "agent 已下载（${SIZE} 字节）"
fi

for f in linux_agent.py metrics_linux.py config.py; do
    [ -f "$SRC_AGENT/$f" ] || { bad "缺少 $f（源目录 $SRC_AGENT）"; exit 1; }
done
# sender.py 在本地源码模式下来自 ../common，下载模式下来自包内 agent/
[ -f "$SRC_COMMON/sender.py" ] || { bad "缺少 sender.py（$SRC_COMMON）"; exit 1; }

# ---- 4. 文件落地 ----
mkdir -p "$APPDIR" "$CONFDIR"
install -m 644 "$SRC_COMMON/sender.py"      "$APPDIR/sender.py"
install -m 755 "$SRC_AGENT/linux_agent.py"  "$APPDIR/linux_agent.py"
install -m 644 "$SRC_AGENT/metrics_linux.py" "$APPDIR/metrics_linux.py"
install -m 644 "$SRC_AGENT/config.py"       "$APPDIR/config.py"
if [ -f "$SRC_AGENT/uninstall-linux.sh" ]; then
    install -m 755 "$SRC_AGENT/uninstall-linux.sh" "$APPDIR/uninstall-linux.sh"
fi
ok "文件已安装到 $APPDIR"

# ---- 5. 配置（不覆盖已有不同 token，除非 --force）----
if [ -f "$ENVFILE" ]; then
    OLD_TOKEN=$(grep -E '^DEVICE_TOKEN=' "$ENVFILE" | head -1 | cut -d= -f2- || true)
    OLD_ID=$(grep -E '^DEVICE_ID=' "$ENVFILE" | head -1 | cut -d= -f2- || true)
    if [ "$OLD_TOKEN" != "$DEVICE_TOKEN" ] || [ "$OLD_ID" != "$DEVICE_ID" ]; then
        if [ "$FORCE" -ne 1 ]; then
            bad "$ENVFILE 已存在且设备信息不同（现存 $OLD_ID）。"
            info "确要替换请加 --force；或先执行 $APPDIR/uninstall-linux.sh --purge"
            exit 1
        fi
        info "按 --force 覆盖原配置（$OLD_ID → $DEVICE_ID）"
    fi
fi

umask 077
cat > "$ENVFILE" <<EOF
# Smart Terminal Linux agent 配置（含 token，权限 600）
DEVICE_ID=$DEVICE_ID
DEVICE_TOKEN=$DEVICE_TOKEN
BOARD_URL=$BOARD_URL
METRICS_INTERVAL=2
STATUS_INTERVAL=5
LOG_LEVEL=INFO
EOF
chmod 600 "$ENVFILE"
ok "配置已写入 $ENVFILE（权限 600）"

# ---- 6. 先推一帧：立刻知道 token / 屏确认对不对 ----
info "先推一帧试试（token 不对这里就会报错）"
FIRST_OUT=$(python3 "$APPDIR/linux_agent.py" --once 2>&1 | tail -5 || true)
if printf '%s' "$FIRST_OUT" | grep -qiE 'pending|403'; then
    warn "板子回 403 pending：设备还在等屏幕上按「允许」，按下后会自动开始上报"
elif printf '%s' "$FIRST_OUT" | grep -qiE 'unknown_device|401'; then
    warn "板子不认这个 token（可能已被删除），请回 APP 重新添加"
elif printf '%s' "$FIRST_OUT" | grep -qiE 'error|exception|traceback'; then
    warn "首帧失败：$FIRST_OUT"
else
    ok "首帧已发出"
fi
[ -n "$FIRST_OUT" ] && info "首帧输出：$(printf '%s' "$FIRST_OUT" | tr '\n' ' ' | cut -c1-200)"

# 首帧刚发完，立刻起常驻进程会撞上固件 0.5 s/2 req 的限流（会回 429 后自愈），
# 这里等 1 秒把窗口让开，日志更干净。
sleep 1

# ---- 7. 常驻：systemd 优先，没有就 nohup ----
HAS_SYSTEMD=0
if [ "$NO_SYSTEMD" -eq 0 ] && command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
    HAS_SYSTEMD=1
fi

if [ "$HAS_SYSTEMD" -eq 1 ]; then
    # 之前若是 nohup 形态，必须先收掉旧进程，否则两个 agent 抢同一个 token
    # （表现是帧重复、seq 乱跳，看板子在 dedup）
    if [ -f "$PIDFILE" ]; then
        OLD_PID=$(cat "$PIDFILE" 2>/dev/null || true)
        if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null; then
            kill "$OLD_PID" 2>/dev/null || true
            sleep 1
            info "已结束旧的 nohup 进程（PID $OLD_PID）"
        fi
        rm -f "$PIDFILE"
    fi

    cat > "$UNIT" <<EOF
[Unit]
Description=Smart Terminal Linux Agent
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
ExecStart=/usr/bin/python3 $APPDIR/linux_agent.py
Restart=always
RestartSec=5
Environment=PYTHONUNBUFFERED=1

[Install]
WantedBy=multi-user.target
EOF
    chmod 644 "$UNIT"
    systemctl daemon-reload
    systemctl enable "$SERVICE" >/dev/null 2>&1 || true
    systemctl restart "$SERVICE"
    sleep 2
    if systemctl is-active --quiet "$SERVICE"; then
        ok "systemd 服务已启动并设为开机自启：$SERVICE"
        info "看日志：journalctl -u $SERVICE -f"
    else
        bad "服务未能启动，查看：journalctl -u $SERVICE -n 50 --no-pager"
        exit 1
    fi
else
    warn "系统没有可用的 systemd，降级为 nohup 常驻（重启后不会自动起来）"
    if [ -f "$PIDFILE" ]; then
        OLD_PID=$(cat "$PIDFILE" 2>/dev/null || true)
        if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null; then
            kill "$OLD_PID" 2>/dev/null || true
            sleep 1
        fi
    fi
    nohup python3 "$APPDIR/linux_agent.py" >> "$LOGFILE" 2>&1 &
    echo $! > "$PIDFILE"
    sleep 2
    if kill -0 "$(cat "$PIDFILE")" 2>/dev/null; then
        ok "agent 已在后台运行（PID $(cat "$PIDFILE")）"
        info "看日志：tail -f $LOGFILE"
    else
        bad "agent 没起来，日志最后几行："
        tail -20 "$LOGFILE" >&2 || true
        exit 1
    fi
fi

echo
ok "安装完成"
info "设备：$DEVICE_ID → $BOARD_URL"
info "板子屏上应能看到这台设备转「在线」（连续 2 帧，约 1 秒后）"
info "卸载：sudo bash $APPDIR/uninstall-linux.sh [--purge]"
