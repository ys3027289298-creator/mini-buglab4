#!/usr/bin/env bash
#
# tpool 八项指标一键验收（题面口径）。
#
#   1. -O2 全量验收：W=4..64 每档、N=1..10000 每档、200 万步随机差分、
#      多线程压力、30ns 延迟硬闸门，产出 artifacts/reports/tpool_metrics.json
#   2. -O2 第二次复跑（计时稳定性交叉验证）
#   3. -O0 全量功能验收（计时在无优化构建中只作旁证）
#   4. ASan+UBSan 快速全功能（--quick 扫描档）
#   5. TSan 快速全功能（WSL2 新内核需要 setarch -R 关闭 ASLR）
#   6. 仓库 tests/test_tpool.c 在 Makefile ASan / TSan 模式下的结果
#   7. c04d9ca 原始缺陷桩的事故复现（20 单接给 4 线程）
#   8. 服务端 + SQLite 线程表 + 前端接口的端到端冒烟（server/smoke.sh）
#
# 退出码：任何一节失败即为非零。原始日志全部落在 artifacts/reports/。
set -u

cd "$(dirname "$0")/.." || exit 2
ROOT="$PWD"
CC="${CC:-gcc}"
VER="$ROOT/acceptance/tpool_accept.c"
POOL_SRC="$ROOT/src/tpool.c"
BUILD="$ROOT/build/accept"
REP="$ROOT/artifacts/reports"
mkdir -p "$BUILD" "$REP"

fail=0
section() { printf '\n========== %s ==========\n' "$*"; }
record_rc() { # record_rc <name> <rc>
    local name="$1" rc="$2"
    if [ "$rc" -ne 0 ]; then echo "!! [$name] failed rc=$rc"; fail=1; else echo ">> [$name] passed"; fi
}

TSAN_WRAP=""
if command -v setarch >/dev/null 2>&1; then TSAN_WRAP="setarch -R"; fi

# 共享评测机上常有其他任务的重负载；把 O2 计时验收固定到采样得到的
# 最空闲核，减少调度迁移与抢占对纳秒计时的干扰（计时判定本身也用中位数）。
PIN_WRAP=""
if command -v taskset >/dev/null 2>&1; then
    IDLE_CORE="$(python3 - <<'PY'
import time
def snap():
    d = {}
    for line in open('/proc/stat'):
        p = line.split()
        if p[0].startswith('cpu') and len(p[0]) > 3 and p[0][3:].isdigit():
            f = list(map(int, p[1:]))
            d[int(p[0][3:])] = (f[3] + (f[4] if len(f) > 4 else 0), sum(f))
    return d
a = snap(); time.sleep(0.25); b = snap()
best, best_busy = 0, None
for c, cur in b.items():
    if c not in a:
        continue
    busy = (cur[1] - a[c][1]) - (cur[0] - a[c][0])
    if best_busy is None or busy < best_busy:
        best, best_busy = c, busy
print(best)
PY
)"
    PIN_WRAP="taskset -c ${IDLE_CORE:-0}"
    echo "O2 acceptance CPU pin: $PIN_WRAP"
fi

section "0. 环境"
"$CC" --version | head -1
uname -s -r -m
grep -m1 'model name' /proc/cpuinfo 2>/dev/null || true
echo "workspace: $ROOT"
git rev-parse HEAD 2>/dev/null || true
echo "tsan wrap: ${TSAN_WRAP:-<none>}"

section "1. 全量八项验收 (-O2，含 30ns 硬闸门 + JSON)"
if ! "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra \
        -I"$ROOT/include" "$VER" "$POOL_SRC" -lpthread \
        -o "$BUILD/tpool_accept_O2" 2>"$REP/build_o2.err"; then
    echo "BUILD FAILED (-O2); see $REP/build_o2.err"; cat "$REP/build_o2.err"; exit 2
fi
$PIN_WRAP "$BUILD/tpool_accept_O2" --json "$REP/tpool_metrics.json" \
    2>&1 | tee "$REP/tpool_acceptance.log"
record_rc "full-O2-acceptance" "${PIPESTATUS[0]}"
grep -q '"verdict": "PASS"' "$REP/tpool_metrics.json" \
    && echo ">> json verdict PASS" || { echo "!! json verdict not PASS"; fail=1; }

section "2. 全量验收第二次复跑（稳定性）"
$PIN_WRAP "$BUILD/tpool_accept_O2" > "$REP/tpool_acceptance_run2.log" 2>&1
record_rc "full-O2-rerun" "$?"
grep -E 'M4\]|worst-of|ACCEPTANCE VERDICT' "$REP/tpool_acceptance_run2.log" | tail -6

section "3. 全量功能验收 (-O0，计时仅旁证)"
if ! "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O0 -g -Wall -Wextra \
        -I"$ROOT/include" "$VER" "$POOL_SRC" -lpthread \
        -o "$BUILD/tpool_accept_O0" 2>"$REP/build_o0.err"; then
    echo "BUILD FAILED (-O0); see $REP/build_o0.err"; cat "$REP/build_o0.err"; exit 2
fi
"$BUILD/tpool_accept_O0" > "$REP/tpool_accept_O0.log" 2>&1
record_rc "full-O0-acceptance" "$?"
tail -4 "$REP/tpool_accept_O0.log"

section "4. ASan+UBSan 快速验收 (--quick)"
if ! "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O1 -g -Wall -Wextra \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I"$ROOT/include" "$VER" "$POOL_SRC" -lpthread \
        -o "$BUILD/tpool_accept_asan" 2>"$REP/build_asan.err"; then
    echo "BUILD FAILED (asan); see $REP/build_asan.err"; cat "$REP/build_asan.err"; exit 2
fi
"$BUILD/tpool_accept_asan" --quick > "$REP/tpool_accept_asan.log" 2>&1
rc_asan=$?
record_rc "asan-quick-acceptance" "$rc_asan"
grep -iE 'ERROR: (AddressSanitizer|UndefinedBehaviorSanitizer)|runtime error|LeakSanitizer' \
    "$REP/tpool_accept_asan.log" | head -10 || true
tail -3 "$REP/tpool_accept_asan.log"

section "5. TSan 快速验收 (--quick，setarch -R)"
if ! "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O1 -g -Wall -Wextra \
        -fsanitize=thread -fno-omit-frame-pointer \
        -I"$ROOT/include" "$VER" "$POOL_SRC" -lpthread \
        -o "$BUILD/tpool_accept_tsan" 2>"$REP/build_tsan.err"; then
    echo "BUILD FAILED (tsan); see $REP/build_tsan.err"; cat "$REP/build_tsan.err"; exit 2
fi
$TSAN_WRAP "$BUILD/tpool_accept_tsan" --quick > "$REP/tpool_accept_tsan.log" 2>&1
rc_tsan=$?
record_rc "tsan-quick-acceptance" "$rc_tsan"
if grep -qE 'WARNING: ThreadSanitizer|data race|FATAL: ThreadSanitizer' \
        "$REP/tpool_accept_tsan.log"; then
    echo "!! TSan reported diagnostics:"; grep -E 'WARNING: ThreadSanitizer|data race|FATAL' \
        "$REP/tpool_accept_tsan.log" | head -20; fail=1
else
    echo ">> TSan no race diagnostics"
fi
tail -3 "$REP/tpool_accept_tsan.log"

section "6. 仓库 tests/test_tpool.c（Makefile asan / tsan）"
make MODE=asan build/asan/test_tpool > "$REP/make_test_tpool_asan_build.log" 2>&1 \
    || { echo "!! make asan build failed"; tail -20 "$REP/make_test_tpool_asan_build.log"; fail=1; }
if [ -x "$ROOT/build/asan/test_tpool" ]; then
    "$ROOT/build/asan/test_tpool" > "$REP/test_tpool_asan.log" 2>&1
    record_rc "repo-test-asan" "$?"
    tail -2 "$REP/test_tpool_asan.log"
fi
make MODE=tsan build/tsan/test_tpool > "$REP/make_test_tpool_tsan_build.log" 2>&1 \
    || { echo "!! make tsan build failed"; tail -20 "$REP/make_test_tpool_tsan_build.log"; fail=1; }
if [ -x "$ROOT/build/tsan/test_tpool" ]; then
    $TSAN_WRAP "$ROOT/build/tsan/test_tpool" > "$REP/test_tpool_tsan.log" 2>&1
    record_rc "repo-test-tsan" "$?"
    if grep -qE 'WARNING: ThreadSanitizer|data race|FATAL: ThreadSanitizer' \
            "$REP/test_tpool_tsan.log"; then
        echo "!! repo test TSan race diagnostics"; fail=1
    fi
    tail -2 "$REP/test_tpool_tsan.log"
fi

section "7. c04d9ca 基线缺陷复现"
"$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra \
    -I"$ROOT/acceptance" \
    "$ROOT/acceptance/repro_baseline.c" \
    "$ROOT/acceptance/buggy/legacy/tpool.c" -lpthread \
    -o "$BUILD/repro_baseline" 2>"$REP/build_repro.err"
"$BUILD/repro_baseline" 2>&1 | tee "$REP/repro_baseline.log"
record_rc "baseline-repro" "${PIPESTATUS[0]}"

section "8. 服务端 / SQLite 线程表 / 前端接口端到端冒烟"
if [ -x "$ROOT/server/smoke.sh" ]; then
    "$ROOT/server/smoke.sh" 2>&1 | tee "$REP/server_smoke.log"
    record_rc "server-db-frontend-smoke" "${PIPESTATUS[0]}"
else
    echo "server/smoke.sh absent, skipped"
fi

section "汇总"
echo "报告目录: $REP"
ls -1 "$REP" 2>/dev/null | sed 's/^/  /'
if [ "$fail" -eq 0 ]; then
    echo "TPool ACCEPTANCE: ALL SECTIONS PASSED"
    exit 0
fi
echo "TPool ACCEPTANCE: SOME SECTIONS FAILED"
exit 1
