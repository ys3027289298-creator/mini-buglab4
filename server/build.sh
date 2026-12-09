#!/usr/bin/env bash
# 编译服务端：直接把仓库权威实现 src/tpool.c 链入，链接 SQLite 与 pthread。
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC="${CC:-gcc}"
mkdir -p "$ROOT/build/server" "$ROOT/artifacts/runtime"

$CC -std=c11 -O2 -Wall -Wextra \
    -I"$ROOT/include" \
    "$ROOT/server/tpool_server.c" "$ROOT/src/tpool.c" \
    -lsqlite3 -lpthread \
    -o "$ROOT/build/server/tpool_server"

echo "built $ROOT/build/server/tpool_server"
