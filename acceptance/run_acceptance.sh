#!/usr/bin/env bash
#
# bitmap2 硬指标一键验收（任务书口径）。
#
#   G1  同一位不能同时分配给两个调用方（8 线程 × 20 万次，原子所有权表）
#   G2  释放之后那个位能被再次分配
#   G3  分配到的下标必须落在容量内
#   G4  位图满了之后分配失败
#   G5  分配 <= 20 ns（-O3 稳态，p99）
#   G6  释放 <= 20 ns（-O3 稳态，p99）
#   G7  连续分配释放十万次之后下标不重复
#   G8  容量 64 改到一百万每一档都满足 R1-R4
#   G9  已分配下标数 == 已用位数
#
# 证据链：
#   - 基线（git c04d9ca 原样实现）单线程 100 次分配中 35 次重复；
#   - 基线 8 线程并发 TSan 直接报数据竞争，所有权表记到数百次重复；
#   - 修复后仓库测试在 Makefile ASan+UBSan 与 TSan 模式下零诊断。
#
# 退出码：全部闸门与 sanitizer 检查通过为 0，否则非 0。
# 机器可读结果：artifacts/reports/bitmap_metrics.json
set -u

cd "$(dirname "$0")/.." || exit 2
ROOT="$PWD"
CC="${CC:-gcc}"
BUILD="$ROOT/build/bench"
REP="$ROOT/artifacts/reports"
mkdir -p "$BUILD" "$REP"

fail=0
section() { printf '\n========== %s ==========\n' "$*"; }

section "0. 环境"
"$CC" --version | head -1
uname -s -r -m
grep -m1 'model name' /proc/cpuinfo 2>/dev/null || true
echo "workspace: $ROOT"
git rev-parse HEAD 2>/dev/null || true

section "1. 构建验收压测（-O3 -flto）"
if ! "$CC" -std=c11 -O3 -flto -Wall -Wextra -Iinclude \
        acceptance/bitmap_accept.c src/bitmap2.c -lpthread \
        -o "$BUILD/bitmap_accept"; then
    echo "BUILD FAILED"; exit 2
fi
echo "built $BUILD/bitmap_accept"

section "2. 全部闸门正式运行（产出 bitmap_metrics.json）"
"$BUILD/bitmap_accept" --json "$REP/bitmap_metrics.json" \
    > "$REP/bitmap_acceptance.log" 2>&1
rc=$?
cat "$REP/bitmap_acceptance.log"
if [ "$rc" -ne 0 ]; then echo "!! 存在 FAIL（exit=$rc）"; fail=1
else echo ">> 全部闸门 PASS"; fi

section "3. 整进程第二次复跑（计时稳定性交叉验证）"
"$BUILD/bitmap_accept" > "$REP/bitmap_acceptance_run2.log" 2>&1
rc2=$?
grep -E 'G[1-9] |acceptance:' "$REP/bitmap_acceptance_run2.log" || true
if [ "$rc2" -ne 0 ]; then echo "!! 第二次复跑未通过"; fail=1; fi

section "4. 负对照：基线单线程重复分配（期望 exit=1 且 dup>0）"
"$CC" -std=c11 -O2 -Wall -Wextra -Iacceptance/buggy/legacy \
    acceptance/repro_legacy.c acceptance/buggy/legacy/bitmap2.c \
    -o "$BUILD/repro_legacy"
"$BUILD/repro_legacy" 2>&1 | tee "$REP/repro_legacy.log"
leg_rc=${PIPESTATUS[0]}
if [ "$leg_rc" -ne 1 ]; then
    echo "!! 基线负对照未复现缺陷（exit=$leg_rc）"; fail=1
fi

section "5. 负对照：基线并发 TSan 数据竞争（期望被捕获）"
"$CC" -std=c11 -g -fsanitize=thread -Iacceptance/buggy/legacy \
    acceptance/repro_legacy_race.c acceptance/buggy/legacy/bitmap2.c \
    -lpthread -o "$BUILD/repro_legacy_race"
TS_RUN=""
if command -v setarch >/dev/null 2>&1; then TS_RUN="setarch x86_64 -R"; fi
# shellcheck disable=SC2086
$TS_RUN "$BUILD/repro_legacy_race" > "$REP/repro_legacy_race.log" 2>&1
race_rc=$?
grep -E 'WARNING: ThreadSanitizer|baseline race:' "$REP/repro_legacy_race.log" | head -5 || true
if ! grep -q 'WARNING: ThreadSanitizer' "$REP/repro_legacy_race.log"; then
    echo "!! 基线并发缺陷未被 TSan 捕获"; fail=1
fi

section "6. 修复后仓库测试：Makefile ASan+UBSan 模式"
make MODE=asan build/asan/test_bitmap2 > "$REP/make_asan_bitmap.log" 2>&1
./build/asan/test_bitmap2 > "$REP/test_bitmap2_asan.log" 2>&1
asan_rc=$?
tail -3 "$REP/test_bitmap2_asan.log"
if [ "$asan_rc" -ne 0 ] || grep -qE 'ERROR: (AddressSanitizer|UndefinedBehaviorSanitizer)|runtime error:' \
        "$REP/test_bitmap2_asan.log"; then
    echo "!! ASan/UBSan 段失败"; fail=1
else echo ">> ASan+UBSan：零诊断，功能/口径检查通过"; fi

section "7. 修复后仓库测试：Makefile TSan 模式"
make MODE=tsan build/tsan/test_bitmap2 > "$REP/make_tsan_bitmap.log" 2>&1
# shellcheck disable=SC2086
$TS_RUN ./build/tsan/test_bitmap2 > "$REP/test_bitmap2_tsan.log" 2>&1
tsan_rc=$?
tail -3 "$REP/test_bitmap2_tsan.log"
if [ "$tsan_rc" -ne 0 ] || grep -q 'WARNING: ThreadSanitizer' "$REP/test_bitmap2_tsan.log"; then
    echo "!! TSan 段失败或存在竞争告警"; fail=1
else echo ">> TSan：零告警，通过（TS_RUN='$TS_RUN'）"; fi

section "8. 闸门汇总"
if [ -f "$REP/bitmap_metrics.json" ]; then
    python3 -I - "$REP/bitmap_metrics.json" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    d = json.load(f)
print("  all_pass =", d.get("all_pass"))
print("  failures =", d.get("failures"))
PY
fi

section "结果"
if [ "$fail" -ne 0 ]; then
    echo "run_acceptance: FAILED（见 $REP/ 下日志）"
    exit 1
fi
echo "run_acceptance: ALL CHECKS PASSED —— 全部硬指标同时成立，证据见 $REP/"
exit 0
