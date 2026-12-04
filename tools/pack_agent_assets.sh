#!/usr/bin/env bash
# 生成 /agent/ 分发的安装资产（M2b B2a）
#
# 产物（会被编进固件，必须提交进仓库）：
#   firmware/esp32-terminal/main/agent_assets/install-linux.sh
#   firmware/esp32-terminal/main/agent_assets/linux-agent.tar.gz
#
# 什么时候必须重跑：
#   agents/linux/ 或 agents/common/sender.py 有任何改动之后。
#   忘了重跑的表现：板子 /agent/ 发的还是上一版脚本，客户装上去是旧代码。
#
# 用法：bash tools/pack_agent_assets.sh

set -euo pipefail

PROJ="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SRC_LINUX="$PROJ/agents/linux"
SRC_COMMON="$PROJ/agents/common"
OUT="$PROJ/firmware/esp32-terminal/main/agent_assets"

[ -f "$SRC_LINUX/install-linux.sh" ] || { echo "缺少 $SRC_LINUX/install-linux.sh" >&2; exit 1; }
[ -f "$SRC_COMMON/sender.py" ]       || { echo "缺少 $SRC_COMMON/sender.py" >&2; exit 1; }

mkdir -p "$OUT"

# 1) 安装脚本原样拷过去（B3 会把它改成自包含下载版）
install -m 644 "$SRC_LINUX/install-linux.sh" "$OUT/install-linux.sh"

# 2) 负载打成一个 tar.gz：解包后是 agent/ 下一层文件，脚本按这个结构安装
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/agent"
for f in linux_agent.py metrics_linux.py config.py uninstall-linux.sh linux-agent.env.example; do
    install -m 644 "$SRC_LINUX/$f" "$TMP/agent/$f"
done
install -m 644 "$SRC_COMMON/sender.py" "$TMP/agent/sender.py"
install -m 644 "$SRC_LINUX/README.md" "$TMP/agent/README.md"
# 固定 mtime，避免每次打包都变（否则固件二进制每次都不同，不好比对）
find "$TMP/agent" -type f -exec touch -d "2026-01-01 00:00:00" {} +
tar --sort=name --mtime="2026-01-01 00:00:00" --owner=0 --group=0 --numeric-owner \
    -czf "$OUT/linux-agent.tar.gz" -C "$TMP" agent

echo "== 生成完成 =="
ls -l "$OUT"
echo "install-linux.sh 行数: $(wc -l < "$OUT/install-linux.sh")"
echo "tar 内容:"
tar -tzf "$OUT/linux-agent.tar.gz"
