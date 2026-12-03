#!/usr/bin/env bash
# Smart Terminal Linux 被控端 —— 反安装（任务书 M2a D08）
#
# 用法：
#   sudo bash uninstall-linux.sh            # 保留 /etc/smart-terminal-agent/agent.env
#   sudo bash uninstall-linux.sh --purge    # 连配置（含 token）一起删

set -euo pipefail

APPDIR=/opt/smart-terminal-agent
CONFDIR=/etc/smart-terminal-agent
UNIT=/etc/systemd/system/smart-terminal-agent.service
SERVICE=smart-terminal-agent

PURGE=0
[ "${1:-}" = "--purge" ] && PURGE=1
[ "${1:-}" = "-h" ] || [ "${1:-}" = "--help" ] && { sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'; exit 0; }

ok()  { printf "✅ %s\n" "$*"; }
info() { printf "   %s\n" "$*"; }

[ "$(id -u)" -ne 0 ] && { echo "❌ 需要 root：请用 sudo 运行" >&2; exit 1; }

echo "== 卸载 Smart Terminal Linux 被控端 =="

systemctl disable --now "$SERVICE" >/dev/null 2>&1 && ok "服务已停止并取消开机自启" || info "服务本来就没在跑"

rm -f "$UNIT"
systemctl daemon-reload
ok "systemd 单元已删除"

rm -rf "$APPDIR"
ok "程序目录已删除（$APPDIR）"

if [ "$PURGE" -eq 1 ]; then
    rm -rf "$CONFDIR"
    ok "配置已删除（$CONFDIR，含 token）"
else
    info "配置保留在 $CONFDIR/agent.env（含 token）；要一起删就加 --purge"
fi

info "板子上这台设备不会自动消失：请在设备列表里手动删除，token 才会被吊销。"
