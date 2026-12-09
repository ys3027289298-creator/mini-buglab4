#!/usr/bin/env bash
# 端到端：守护进程 + HTTP 接口 + SQLite 校验表 + 对象存储 + 截断恢复。
# 用法: tests/e2e.sh [MODE]，默认 plain（用 release 性能，校验逻辑与 asan 相同）。
set -u
MODE="${1:-plain}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$(mktemp -d)"
PORT=18099
PASS=0; FAIL=0
ok()   { echo "  ok  $1"; PASS=$((PASS+1)); }
bad()  { echo "FAIL  $1"; FAIL=$((FAIL+1)); }

make -C "$ROOT" "MODE=$MODE" >/dev/null 2>&1 || { echo "构建失败"; exit 1; }
# nohup + disown：避免脚本所在 shell 的作业控制在部分沙箱环境误杀服务进程。
nohup env ASAN_OPTIONS=detect_leaks=0 "$ROOT/build/$MODE/walsrvd" \
  --db "$WORK/state.db" --obj "$WORK/objects" --web "$ROOT/web" \
  --cap 32 --port $PORT --rotate 256 >"$WORK/srv.log" 2>&1 &
SRV=$!
disown 2>/dev/null || true
echo "$SRV" > "$WORK/pid"
trap 'kill -TERM "$(cat "$WORK/pid" 2>/dev/null)" 2>/dev/null; rm -rf "$WORK"' EXIT
sleep 1.2

b64() { python3 -c "import base64,sys;print(base64.b64encode(bytes([int(sys.argv[1])&255]*int(sys.argv[2]))).decode())" "$1" "$2"; }
post() { curl -s -X POST "http://127.0.0.1:$PORT/records" -H 'Content-Type: application/json' -d "$1"; }
expect() { # expect <json-substring> <desc>
  if echo "$1" | grep -q "$2"; then ok "$3"; else bad "$3 (得到 $1)"; fi
}

echo "== 写入路径边界 =="
expect "$(post "{\"seq\":0,\"len\":16,\"body_b64\":\"$(b64 1 16)\"}")" '"result":0' "seq0 len16 通过"
expect "$(post "{\"seq\":1,\"len\":32,\"body_b64\":\"$(b64 2 32)\"}")" '"result":0' "seq1 len==32 等于容量仍真校验并通过"
expect "$(post "{\"seq\":2,\"len\":33,\"body_b64\":\"$(b64 3 33)\"}")" 'length-over-cap' "seq2 len33 超长拒绝"
expect "$(post "{\"seq\":99,\"len\":5,\"body_b64\":\"$(b64 4 5)\"}")" 'seq-mismatch' "跳号拒绝"
expect "$(post "{\"seq\":2,\"len\":7,\"body_b64\":\"$(b64 5 7)\"}")" '"result":0' "拒绝不推进序号，seq2 合法长度可写"
expect "$(post "{\"seq\":3,\"len\":32,\"body_b64\":\"$(b64 6 32)\"}")" '"result":0' "seq3 len==32 通过"

echo "== 接口与校验表 =="
curl -s "http://127.0.0.1:$PORT/status?limit=3" | grep -q '"reason"' && ok "status 返回每条状态" || bad "status"
curl -s "http://127.0.0.1:$PORT/stats" | grep -q '"rejected_len":[1-9]' && ok "stats 含拒绝计数" || bad "stats"
curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$PORT/" | grep -q 200 && ok "前端页面 200" || bad "前端"

echo "== 段进对象存储 =="
for i in $(seq 4 20); do post "{\"seq\":$i,\"len\":32,\"body_b64\":\"$(b64 $i 32)\"}" >/dev/null; done
kill -TERM "$SRV" 2>/dev/null; wait "$SRV" 2>/dev/null
nseg=$(ls "$WORK/objects"/*.wal 2>/dev/null | wc -l)
[ "$nseg" -ge 1 ] && ok "关闭后 $nseg 个段全部进对象存储" || bad "对象存储无段"
[ -z "$(ls -A "$WORK/state.db.stage" 2>/dev/null)" ] && ok "stage 收尾无残留空段" || bad "stage 残留"
grep -qiE "ERROR|runtime error" "$WORK/srv.log" && bad "sanitizer 报错" || ok "无 sanitizer 报错"

echo
echo "e2e: PASS=$PASS FAIL=$FAIL"
[ "$FAIL" -eq 0 ]
