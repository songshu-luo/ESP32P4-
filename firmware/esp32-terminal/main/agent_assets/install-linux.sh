#!/usr/bin/env bash
# Smart Terminal Linux 被控端 —— 一键安装（任务书 M2a D07）
#
# 用法：
#   sudo bash install-linux.sh --id linux-3f2a91 --token <32位hex> --board http://192.168.50.10
#   可选：--force  允许覆盖已存在的不同 token
#
# 只做三件事：装文件、写配置、挂 systemd。不改系统其它配置。

set -euo pipefail

APPDIR=/opt/smart-terminal-agent
CONFDIR=/etc/smart-terminal-agent
ENVFILE="$CONFDIR/agent.env"
UNIT=/etc/systemd/system/smart-terminal-agent.service
SERVICE=smart-terminal-agent

DEVICE_ID=""
DEVICE_TOKEN=""
BOARD_URL=""
FORCE=0

ok()   { printf "✅ %s\n" "$*"; }
bad()  { printf "❌ %s\n" "$*" >&2; }
info() { printf "   %s\n" "$*"; }

usage() {
    sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'
    exit 0
}

while [ $# -gt 0 ]; do
    case "$1" in
        --id)     DEVICE_ID="${2:-}"; shift 2 ;;
        --token)  DEVICE_TOKEN="${2:-}"; shift 2 ;;
        --board)  BOARD_URL="${2:-}"; shift 2 ;;
        --force)  FORCE=1; shift ;;
        -h|--help) usage ;;
        *) bad "未知参数：$1"; exit 1 ;;
    esac
done

echo "== Smart Terminal Linux 被控端安装 =="

if [ "$(id -u)" -ne 0 ]; then
    bad "需要 root：请用 sudo 运行"
    exit 1
fi

if [ -z "$DEVICE_ID" ] || [ -z "$DEVICE_TOKEN" ] || [ -z "$BOARD_URL" ]; then
    bad "参数不全：--id / --token / --board 三个都要给"
    exit 1
fi

# ---- 1. 依赖检查（装不了包就明确告诉用户怎么装，不自动 apt）----
if ! command -v python3 >/dev/null 2>&1; then
    bad "找不到 python3。请先安装：apt install -y python3（或 dnf/yum install python3）"
    exit 1
fi
PY_VER=$(python3 -c 'import sys;print("%d.%d"%sys.version_info[:2])')
info "python3 版本 $PY_VER"
ok "依赖检查通过"

# ---- 2. 文件落地 ----
SRC_DIR="$(cd "$(dirname "$0")" && pwd)"
for f in linux_agent.py metrics_linux.py config.py; do
    if [ ! -f "$SRC_DIR/$f" ]; then
        bad "安装包缺少 $f（请把整个 agents/linux 目录一起拷过来）"
        exit 1
    fi
done
if [ ! -f "$SRC_DIR/../common/sender.py" ]; then
    bad "找不到 ../common/sender.py —— 请保持 agents/linux 与 agents/common 的目录结构"
    exit 1
fi

mkdir -p "$APPDIR" "$CONFDIR"
install -m 644 "$SRC_DIR/../common/sender.py" "$APPDIR/sender.py"
install -m 755 "$SRC_DIR/linux_agent.py"    "$APPDIR/linux_agent.py"
install -m 644 "$SRC_DIR/metrics_linux.py"  "$APPDIR/metrics_linux.py"
install -m 644 "$SRC_DIR/config.py"         "$APPDIR/config.py"
ok "文件已安装到 $APPDIR"

# ---- 3. 配置（不覆盖已有不同 token，除非 --force）----
if [ -f "$ENVFILE" ]; then
    OLD_TOKEN=$(grep -E '^DEVICE_TOKEN=' "$ENVFILE" | head -1 | cut -d= -f2- || true)
    OLD_ID=$(grep -E '^DEVICE_ID=' "$ENVFILE" | head -1 | cut -d= -f2- || true)
    if [ "$OLD_TOKEN" != "$DEVICE_TOKEN" ] || [ "$OLD_ID" != "$DEVICE_ID" ]; then
        if [ "$FORCE" -ne 1 ]; then
            bad "$ENVFILE 已存在且设备信息不同（$OLD_ID）。"
            info "确要替换请加 --force；或先执行 uninstall-linux.sh --purge"
            exit 1
        fi
        info "按 --force 覆盖原配置"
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

# ---- 4. systemd ----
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
ok "systemd 单元已写入 $UNIT"

systemctl daemon-reload
systemctl enable "$SERVICE" >/dev/null 2>&1 || true
systemctl restart "$SERVICE"
sleep 2

if systemctl is-active --quiet "$SERVICE"; then
    ok "服务已启动：$SERVICE"
else
    bad "服务未能启动，查看日志：journalctl -u $SERVICE -n 50 --no-pager"
    exit 1
fi

echo
info "设备：$DEVICE_ID → $BOARD_URL"
info "提醒：若板子上还没按「允许」，首次上报会收到 403 pending，这是正常的。"
info "看日志：journalctl -u $SERVICE -f"
