#!/usr/bin/env bash
# 构建并运行 falshare 统计服务。
#   用法：server/run.sh [端口] [线程数]
#   环境：FALSHARE_DB 指定 SQLite 文件，默认 artifacts/runtime/falshare.db
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PORT="${1:-18092}"
THREADS="${2:-4}"
BIN="$ROOT/build/server/falshare_server"

mkdir -p "$ROOT/build/server" "$ROOT/artifacts/runtime"
cc -O2 -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -I"$ROOT/include" \
   "$ROOT/server/falshare_server.c" "$ROOT/src/falshare.c" \
   -lsqlite3 -lpthread -o "$BIN"

cd "$ROOT"
FALSHARE_PORT="$PORT" FALSHARE_THREADS="$THREADS" exec "$BIN" "$ROOT/server"
