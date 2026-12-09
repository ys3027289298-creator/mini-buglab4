#!/usr/bin/env bash
#
# 服务端端到端冒烟：构建 -> 启动（临时数据库）-> 接口驱动接单/完成 ->
# 核对 HTTP JSON 与 SQLite 线程表/接单记录 -> 校验前端页面 -> 关闭服务。
# 退出码非零表示端到端链路有问题。
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
REP="$ROOT/artifacts/reports"
mkdir -p "$REP" "$ROOT/artifacts/runtime"

PORT="${TPORT_SMOKE:-18091}"
DB="$ROOT/artifacts/runtime/smoke_$$.db"
LOG="$REP/server_smoke_server.log"
BASE="http://127.0.0.1:${PORT}"
FAIL=0

say() { printf '  %s\n' "$*"; }
fail() { echo "SMOKE FAIL: $*"; FAIL=1; }

"$ROOT/server/build.sh" > "$REP/server_build.log" 2>&1 || {
    echo "server build failed"; tail -30 "$REP/server_build.log"; exit 2;
}

rm -f "$DB"
TPORT="$PORT" TP_DB="$DB" TP_STATIC_DIR="$ROOT/server/static" \
    "$ROOT/build/server/tpool_server" > "$LOG" 2>&1 &
SRV=$!

cleanup() {
    kill "$SRV" 2>/dev/null || true
    wait "$SRV" 2>/dev/null || true
    rm -f "$DB" "$DB-journal" "$DB-wal" "$DB-shm"
}
trap cleanup EXIT

# 等待监听就绪（最多 5 秒）
ready=0
for _ in $(seq 1 50); do
    if curl -fsS "$BASE/api/pools" >/dev/null 2>&1; then ready=1; break; fi
    if ! kill -0 "$SRV" 2>/dev/null; then
        echo "server exited early; log:"; cat "$LOG"; exit 2
    fi
    sleep 0.1
done
[ "$ready" = 1 ] || { echo "server not ready; log:"; cat "$LOG"; exit 2; }
say "server ready on $BASE (pid=$SRV, db=$DB)"

# 1. 前端页面可取且包含面板标题
HTML="$(curl -fsS "$BASE/")" || fail "GET / failed"
echo "$HTML" | grep -q "线程池接单监控" || fail "index.html missing dashboard title"
say "GET / serves dashboard (${#HTML} bytes)"

# 2. 初始三个池，档位 4/16/64，计数全零
curl -fsS "$BASE/api/pools" > "$REP/smoke_pools_initial.json" || fail "GET /api/pools failed"
python3 - "$REP/smoke_pools_initial.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
assert [p["name"] for p in d] == ["dispatch-4", "dispatch-16", "dispatch-64"], d
assert [p["workers"] for p in d] == [4, 16, 64], d
assert all(p["total_submitted"] == 0 and p["accepted_total"] == 0 for p in d), d
print("  initial pools OK:", [(p["name"], p["workers"]) for p in d])
PY
[ $? -eq 0 ] || fail "initial pools payload mismatch"

# 3. 向 dispatch-4 突发 20 单：4 单立即接单，16 单排队
curl -fsS -X POST "$BASE/api/pools/dispatch-4/submit" \
    -H 'Content-Type: application/json' -d '{"n":20}' \
    > "$REP/smoke_submit20.json" || fail "submit burst failed"
python3 - "$REP/smoke_submit20.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert r["ok"] and r["n"] == 20 and r["immediate"] == 4 and r["queued"] == 16, r
s = r["stats"]
assert (s["total"], s["busy"], s["accepted"], s["queued"], s["completed"]) == (20, 4, 4, 16, 0), s
print("  burst 20 -> immediate=4 queued=16 stats=", s)
PY
[ $? -eq 0 ] || fail "burst accounting mismatch"

# 4. 接口读到的线程表计数与之一致（证明走数据库而非仅内存）
curl -fsS "$BASE/api/pools" > "$REP/smoke_pools_after.json" || fail "pools after submit failed"
python3 - "$REP/smoke_pools_after.json" <<'PY'
import json, sys
d = {p["name"]: p for p in json.load(open(sys.argv[1]))}
p = d["dispatch-4"]
assert (p["total_submitted"], p["busy"], p["accepted_total"], p["queued"], p["completed"]) == (20, 4, 4, 16, 0), p
assert d["dispatch-16"]["total_submitted"] == 0 and d["dispatch-64"]["workers"] == 64
print("  /api/pools from DB dispatch-4:", {k: p[k] for k in ("total_submitted","accepted_total","queued","busy","completed")})
PY
[ $? -eq 0 ] || fail "API/DB pool row mismatch"

# 5. SQLite 线程表与接单记录落库核对
sqlite3 "$DB" "SELECT name||' W='||workers||' S='||total_submitted||' A='||accepted_total||' Q='||queued||' B='||busy||' C='||completed FROM thread_pool ORDER BY id;" \
    > "$REP/smoke_db_thread_pool.txt" 2>&1 || fail "sqlite query thread_pool failed"
grep -q "dispatch-4 W=4 S=20 A=4 Q=16 B=4 C=0" "$REP/smoke_db_thread_pool.txt" \
    || fail "thread_pool row wrong: $(cat "$REP/smoke_db_thread_pool.txt")"
NREC="$(sqlite3 "$DB" "SELECT COUNT(*) FROM accept_record WHERE pool_name='dispatch-4';")"
[ "$NREC" = "20" ] || fail "accept_record rows=$NREC expected 20"
NACC="$(sqlite3 "$DB" "SELECT COUNT(*) FROM accept_record WHERE outcome='accepted';")"
NQUE="$(sqlite3 "$DB" "SELECT COUNT(*) FROM accept_record WHERE outcome='queued';")"
[ "$NACC" = "4" ] && [ "$NQUE" = "16" ] || fail "record outcomes accepted=$NACC queued=$NQUE"
say "SQLite thread_pool row and 20 accept_record rows (4 accepted / 16 queued) verified"

# 6. 完成 4 单：每次完成提升一个队首，B 保持 4，Q 降到 12，C=4，A=8
curl -fsS -X POST "$BASE/api/pools/dispatch-4/done" \
    -H 'Content-Type: application/json' -d '{"n":4}' \
    > "$REP/smoke_done4.json" || fail "done batch failed"
python3 - "$REP/smoke_done4.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
s = r["stats"]
assert (s["busy"], s["queued"], s["accepted"], s["completed"]) == (4, 12, 8, 4), s
print("  done x4 ->", s)
PY
[ $? -eq 0 ] || fail "done/promotion accounting mismatch"

# 7. 接单记录接口可查（最新在前，限 5 条）
curl -fsS "$BASE/api/records?pool=dispatch-4&limit=5" \
    > "$REP/smoke_records.json" || fail "records API failed"
python3 - "$REP/smoke_records.json" <<'PY'
import json, sys
rows = json.load(open(sys.argv[1]))
assert len(rows) == 5, rows
assert all(r["pool"] == "dispatch-4" for r in rows)
assert rows[0]["outcome"] == "completed", rows[0]
print("  /api/records latest 5:", [(r["seq"], r["outcome"]) for r in rows])
PY
[ $? -eq 0 ] || fail "records API payload mismatch"

# 8. 另一个池独立计数：dispatch-64 突发 70 单 -> 64 接单 + 6 排队
curl -fsS -X POST "$BASE/api/pools/dispatch-64/submit" \
    -H 'Content-Type: application/json' -d '{"n":70}' \
    > "$REP/smoke_submit70.json" || fail "dispatch-64 burst failed"
python3 - "$REP/smoke_submit70.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert r["immediate"] == 64 and r["queued"] == 6, r
print("  dispatch-64 burst 70 -> immediate=64 queued=6")
PY
[ $? -eq 0 ] || fail "dispatch-64 cap mismatch"

if [ "$FAIL" -eq 0 ]; then
    echo "SERVER SMOKE: PASS (http+sqlite+frontend chain verified)"
    exit 0
fi
echo "SERVER SMOKE: FAIL"
exit 1
