#!/usr/bin/env bash
# 端到端冒烟：启动服务 → 投递累加 → 等并入 → 核对接口与 SQLite 计数表。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# 本机代理环境变量会把 127.0.0.1 也绕出去，强制直连。
export no_proxy=127.0.0.1 NO_PROXY=127.0.0.1
PORT="${FALSHARE_PORT:-18092}"
DB="$ROOT/artifacts/runtime/smoke_falshare.db"
LOGF="$ROOT/artifacts/reports/server_smoke.log"
PAGE="$ROOT/artifacts/runtime/smoke_page.html"
mkdir -p "$ROOT/artifacts/reports" "$ROOT/artifacts/runtime"
rm -f "$DB" "$DB-journal" "$DB-wal" "$DB-shm"

FALSHARE_PORT="$PORT" FALSHARE_THREADS=4 FALSHARE_DB="$DB" "$ROOT/server/run.sh" "$PORT" 4 \
  >"$LOGF" 2>&1 &
SRV=$!
trap 'kill $SRV 2>/dev/null || true; wait $SRV 2>/dev/null || true' EXIT

# 等端口就绪
for _ in $(seq 1 100); do
  curl -sf "http://127.0.0.1:$PORT/api/counters" >/dev/null && break
  sleep 0.1
done
curl -sf "http://127.0.0.1:$PORT/api/counters" >/dev/null || { echo "服务未就绪"; exit 1; }

echo "== 页面可取"
curl -sf "http://127.0.0.1:$PORT/" >"$PAGE"
grep -q "falshare 每线程计数器" "$PAGE"

echo "== 初始快照"
curl -sf "http://127.0.0.1:$PORT/api/counters" | tee "$ROOT/artifacts/reports/smoke_counters_initial.json"

echo "== 投递：每线程各加 3,000,000（两次）"
curl -sf -X POST -H 'content-type: application/json' -d '{"n":3000000}' \
  "http://127.0.0.1:$PORT/api/incr" | tee "$ROOT/artifacts/reports/smoke_incr_1.json"
curl -sf -X POST -H 'content-type: application/json' -d '{"n":3000000}' \
  "http://127.0.0.1:$PORT/api/incr" | tee "$ROOT/artifacts/reports/smoke_incr_2.json"

echo "== 等待工作线程并入（最多 60 秒）"
ok=0
for _ in $(seq 1 600); do
  out="$(curl -sf "http://127.0.0.1:$PORT/api/counters")"
  python3 - "$out" <<'PY' && { ok=1; break; }
import json,sys
d=json.loads(sys.argv[1])
sys.exit(0 if d["total"] >= 4*6000000 and d["pending_total"] == 0 else 1)
PY
  sleep 0.1
done
[ "$ok" = 1 ] || { echo "并入未完成"; exit 1; }
echo "$out" | tee "$ROOT/artifacts/reports/smoke_counters_final.json"

echo "== 接口与数据库核对"
python3 - "$ROOT/artifacts/reports/smoke_counters_final.json" <<'PY'
import json,sys
d=json.load(open(sys.argv[1]))
expect=4*6000000
assert d["nthreads"]==4, d["nthreads"]
assert d["total"]==expect, (d["total"],expect)
vals=[t["value"] for t in d["threads"]]
assert vals==[6000000]*4, vals
print(f"  接口：四线程各自 {vals}，总数 {d['total']}")
PY

echo "== 等待数据库落盘（最多 10 秒）"
DB="$DB" python3 <<'PY'
import os, sqlite3, sys, time
db = os.environ["DB"]
deadline = time.time() + 10
rows = []
while time.time() < deadline:
    con = sqlite3.connect(db)
    rows = con.execute("SELECT thread_id,value FROM counter_thread ORDER BY thread_id").fetchall()
    log = con.execute("SELECT count(*) FROM counter_log").fetchone()[0]
    top = con.execute("SELECT max(total) FROM counter_log").fetchone()[0] or 0
    con.close()
    if [v for _, v in rows] == [6000000] * 4 and log >= 1 and top >= 24000000:
        print(f"  数据库 counter_thread：{rows}，counter_log 快照 {log} 条，最新总数 {top}")
        sys.exit(0)
    time.sleep(0.2)
print(f"  数据库未就绪：counter_thread={rows} counter_log={log} max_total={top}")
sys.exit(1)
PY

echo "== 快照接口"
curl -sf "http://127.0.0.1:$PORT/api/counter_log?limit=5" | tee "$ROOT/artifacts/reports/smoke_log.json" >/dev/null
echo "server smoke: PASS"
