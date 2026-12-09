#!/usr/bin/env bash
# 启动 tpool 服务端 + SQLite + 前端面板。
# 用法：server/run.sh [port]   （默认 18091）
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PORT="${1:-${TPORT:-18091}}"
export TPORT="$PORT"
export TP_DB="${TP_DB:-$ROOT/artifacts/runtime/tpool.db}"
export TP_STATIC_DIR="$ROOT/server/static"
mkdir -p "$(dirname "$TP_DB")"

if [ ! -x "$ROOT/build/server/tpool_server" ]; then
    "$ROOT/server/build.sh"
fi

echo "前端面板: http://127.0.0.1:${PORT}/"
echo "接口:     http://127.0.0.1:${PORT}/api/pools"
exec "$ROOT/build/server/tpool_server"
