#!/usr/bin/env bash
# falshare 验收脚本：逐条核对八项判据，任何一项失败退出码非零。
#
# 用法：acceptance/run_acceptance.sh [报告目录]
#   默认报告目录 artifacts/reports。
#
# 依次执行：
#   1) -O2 无插桩：仓库验收测试（八项全判）
#   2) -O2 基准：线程数 1..64 每档墙钟/CPU 时间/计数/布局，落 JSON
#   3) ASan+UBSan 构建：计数与布局判据、内存检查
#   4) TSan 构建：并发写竞态检查（本机 WSL2 新内核需要 setarch -R）
#   5) 缺陷对照：c04d9ca 原始实现复现伪共享（必须被抓住）
#   6) 对照实验：容器对齐但计数器同行（必须被抓住）
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-$ROOT/artifacts/reports}"
BUILD="$ROOT/build/acceptance"
mkdir -p "$OUT" "$BUILD"

CC="${CC:-cc}"
BASE="-D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -I$ROOT/include"
FAIL=0
say() { printf '%s\n' "$*"; }
fail() { say "ACCEPTANCE FAIL: $*"; FAIL=1; }

say "== 环境：$(nproc) 核，$(uname -s) $(uname -r)"

# ---------- 1) -O2 无插桩：仓库验收测试 ----------
say "== [1/6] -O2 验收测试（八项全判）"
$CC -O2 $BASE -g "$ROOT/tests/test_falshare.c" "$ROOT/src/falshare.c" -lpthread \
    -o "$BUILD/test_falshare_o2" 2>"$OUT/build_o2.err" || fail "编译 test_falshare（-O2）"
if "$BUILD/test_falshare_o2" >"$OUT/test_falshare_o2.log" 2>&1; then
    say "  通过（日志 $OUT/test_falshare_o2.log）"
else
    fail "test_falshare（-O2）"
    sed 's/^/    /' "$OUT/test_falshare_o2.log" | tail -30
fi

# ---------- 2) 基准：每档指标落 JSON ----------
say "== [2/6] 基准：线程数 1..64 每档"
$CC -O2 $BASE -g "$ROOT/bench/falshare_bench.c" "$ROOT/src/falshare.c" -lpthread \
    -o "$BUILD/falshare_bench" 2>"$OUT/build_bench.err" || fail "编译 falshare_bench"
"$BUILD/falshare_bench" >"$OUT/falshare_bench.log" 2>&1
"$BUILD/falshare_bench" --json >"$OUT/falshare_metrics.json" 2>&1
sed 's/^/    /' "$OUT/falshare_bench.log"
if ! python3 - "$OUT/falshare_metrics.json" <<'PY'; then
import json, sys
d = json.load(open(sys.argv[1]))
base = d["tiers"][0]
bad = 0
for t in d["tiers"]:
    if not (t["counts_ok"] and t["layout_ok"]):
        print(f"  线程 {t['threads']}: 计数/布局不通过")
        bad += 1
    # CPU 时间判据：不超过理想（单线程同次数）的四倍
    if t["cpu_ratio"] > 4.0:
        print(f"  线程 {t['threads']}: CPU 比 {t['cpu_ratio']} > 4")
        bad += 1
if base["ns_per_inc"] > 5.0:
    print(f"  单次加 {base['ns_per_inc']} ns > 5 ns")
    bad += 1
print(f"  单次加 {base['ns_per_inc']:.3f} ns；各档计数/布局/CPU 比全部"
      f"{'通过' if bad == 0 else '失败'}")
sys.exit(1 if bad else 0)
PY
    fail "基准指标未达标"
fi

# ---------- 3) ASan+UBSan ----------
say "== [3/6] ASan+UBSan 构建"
$CC $BASE -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$ROOT/tests/test_falshare.c" "$ROOT/src/falshare.c" -lpthread \
    -o "$BUILD/test_falshare_asan" 2>"$OUT/build_asan.err" || fail "编译 ASan"
ASAN_OPTIONS=detect_leaks=1 "$BUILD/test_falshare_asan" >"$OUT/test_falshare_asan.log" 2>&1
if [ $? -eq 0 ]; then
    say "  通过（日志 $OUT/test_falshare_asan.log）"
else
    fail "test_falshare（ASan）"
    tail -20 "$OUT/test_falshare_asan.log" | sed 's/^/    /'
fi
tail -2 "$OUT/test_falshare_asan.log" | sed 's/^/    /'

# ---------- 4) TSan ----------
say "== [4/6] TSan 构建"
$CC $BASE -g -fsanitize=thread "$ROOT/tests/test_falshare.c" "$ROOT/src/falshare.c" \
    -lpthread -o "$BUILD/test_falshare_tsan" 2>"$OUT/build_tsan.err" || fail "编译 TSan"
TSAN_WRAP=""
command -v setarch >/dev/null 2>&1 && TSAN_WRAP="setarch -R"
$TSAN_WRAP "$BUILD/test_falshare_tsan" >"$OUT/test_falshare_tsan.log" 2>&1
if [ $? -ne 0 ]; then
    fail "test_falshare（TSan）"
    tail -20 "$OUT/test_falshare_tsan.log" | sed 's/^/    /'
fi
if grep -q "ThreadSanitizer" "$OUT/test_falshare_tsan.log"; then
    fail "TSan 报告了数据竞争"
    grep -A6 "ThreadSanitizer" "$OUT/test_falshare_tsan.log" | head -20 | sed 's/^/    /'
else
    say "  通过（日志 $OUT/test_falshare_tsan.log）"
fi
tail -2 "$OUT/test_falshare_tsan.log" | sed 's/^/    /'

# ---------- 5) 原始缺陷复现 ----------
say "== [5/6] 缺陷对照：c04d9ca 原始实现 vs 现实现"
LEGACY="-I$ROOT/acceptance/buggy/legacy"
$CC -O2 -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -I"$ROOT/include" $LEGACY -g \
    "$ROOT/acceptance/repro_legacy.c" "$ROOT/src/falshare.c" \
    "$ROOT/acceptance/buggy/legacy/falshare.c" \
    -lpthread -o "$BUILD/repro_legacy" 2>"$OUT/build_repro.err" || fail "编译 repro_legacy"
if "$BUILD/repro_legacy" >"$OUT/repro_legacy.log" 2>&1; then
    say "  事故已复现且被抓住（$OUT/repro_legacy.log）"
else
    fail "原始实现未被抓住"
    sed 's/^/    /' "$OUT/repro_legacy.log" | tail -10
fi
sed 's/^/    /' "$OUT/repro_legacy.log"

# ---------- 6) 对照实验：对齐但同行 ----------
say "== [6/6] 对照实验：容器对齐、计数器同行"
$CC -O2 -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra $LEGACY -g \
    "$ROOT/acceptance/repro_shared_line.c" "$ROOT/acceptance/buggy/legacy/shared_line.c" \
    -lpthread -o "$BUILD/repro_shared_line" 2>"$OUT/build_shared_line.err" || fail "编译 repro_shared_line"
if "$BUILD/repro_shared_line" >"$OUT/repro_shared_line.log" 2>&1; then
    fail "同行布局被判通过（判据失灵）"
else
    say "  同行布局被判失败（符合预期）"
fi
sed 's/^/    /' "$OUT/repro_shared_line.log"

if [ "$FAIL" -eq 0 ]; then
    say "ACCEPTANCE: PASS"
    exit 0
fi
say "ACCEPTANCE: FAIL"
exit 1
