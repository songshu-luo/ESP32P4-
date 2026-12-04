#!/usr/bin/env bash
# Smart Terminal Linux 被控端 —— 反安装（M2a D08 / M2b-B3 补 nohup 形态）
#
# 用法：
#   sudo bash uninstall-linux.sh            # 保留 /etc/smart-terminal-agent/agent.env
#   sudo bash uninstall-linux.sh --purge    # 连配置（含 token）一起删

# 会被 `sh` 执行（dash），所以只用 POSIX 语法；bash 下再补 pipefail。
set -eu
if [ -n "${BASH_VERSION:-}" ]; then set -o pipefail; fi

APPDIR=/opt/smart-terminal-agent
CONFDIR=/etc/smart-terminal-agent
UNIT=/etc/systemd/system/smart-terminal-agent.service
SERVICE=smart-terminal-agent
PIDFILE=/run/smart-terminal-agent.pid

PURGE=0
case "${1:-}" in
    --purge) PURGE=1 ;;
    -h|--help)
        cat <<'TXT'
Smart Terminal Linux 被控端 —— 反安装

用法：
  sudo bash uninstall-linux.sh            # 保留 /etc/smart-terminal-agent/agent.env
  sudo bash uninstall-linux.sh --purge    # 连配置（含 token）一起删
TXT
        exit 0 ;;
esac

ok()  { printf "✅ %s\n" "$*"; }
info() { printf "   %s\n" "$*"; }

[ "$(id -u)" -ne 0 ] && { echo "❌ 需要 root：请用 sudo 运行" >&2; exit 1; }

echo "== 卸载 Smart Terminal Linux 被控端 =="

if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
    if systemctl disable --now "$SERVICE" >/dev/null 2>&1; then
        ok "systemd 服务已停止并取消开机自启"
    else
        info "systemd 服务本来就没在跑"
    fi
fi

# nohup 形态（无 systemd 的机器）
if [ -f "$PIDFILE" ]; then
    PID=$(cat "$PIDFILE" 2>/dev/null || true)
    if [ -n "$PID" ] && kill -0 "$PID" 2>/dev/null; then
        kill "$PID" 2>/dev/null || true
        ok "已结束后台进程（PID $PID）"
    fi
    rm -f "$PIDFILE"
fi
pkill -f "$APPDIR/linux_agent.py" 2>/dev/null && ok "已清理残留 agent 进程" || true

rm -f "$UNIT"
if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
    systemctl daemon-reload
fi
ok "systemd 单元已删除（若有）"

rm -rf "$APPDIR"
ok "程序目录已删除（$APPDIR）"

if [ "$PURGE" -eq 1 ]; then
    rm -rf "$CONFDIR"
    ok "配置已删除（$CONFDIR，含 token）"
else
    info "配置保留在 $CONFDIR/agent.env（含 token）；要一起删就加 --purge"
fi

info "板子上这台设备不会自动消失：请在设备列表里手动删除，token 才会被吊销。"
