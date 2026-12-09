#!/usr/bin/env bash
#
# lsmmerge 验收一键脚本（题面八条逐条对应）。
#
#   规模扫描：100 .. 10,000,000 每档同时判 值/条数/升序/耗时
#   重叠扫描：两层重叠 11%..90% 每档同时判 值/条数/升序
#   连续十轮：同一输入压实十轮结果逐字节不变
#
# 额外证据链：
#   - 基线 c04d9ca 的陈旧值/无序输出复现（普通 + ASan 两种构建）
#   - 修复后仓库测试在 Makefile ASan+UBSan 与 TSan 模式下零诊断
#
# 退出码：闸门 + sanitizer 检查全部通过为 0，否则非 0。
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

section "1. 构建验收驱动（-O3 -flto）"
if ! "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O3 -flto -Wall -Wextra \
        -Iinclude acceptance/lsm_accept.c src/lsmmerge.c -o "$BUILD/lsm_accept"; then
    echo "BUILD FAILED"; exit 2
fi
echo "built $BUILD/lsm_accept"

section "2. 正式运行（产出 lsm_metrics.json）"
"$BUILD/lsm_accept" --json "$REP/lsm_metrics.json" > "$REP/lsm_acceptance.log" 2>&1
rc=$?
cat "$REP/lsm_acceptance.log"
if [ "$rc" -ne 0 ]; then
    echo "!! 闸门存在 FAIL（exit=$rc）"; fail=1
else
    echo ">> 全部闸门 PASS"
fi

section "3. 第二次复跑（计时稳定性交叉验证）"
"$BUILD/lsm_accept" > "$REP/lsm_acceptance_run2.log" 2>&1
rc2=$?
grep -E '^PASS|^FAIL|ACCEPTANCE VERDICT' "$REP/lsm_acceptance_run2.log" || true
if [ "$rc2" -ne 0 ]; then echo "!! 第二次复跑未通过"; fail=1; fi

section "4. 基线缺陷复现：c04d9ca 陈旧值 / 旧层值 / 无序输出"
"$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra \
    -Iinclude -Iacceptance acceptance/repro_legacy.c \
    acceptance/buggy/legacy/lsmmerge_baseline.c src/lsmmerge.c \
    -o "$BUILD/repro_legacy"
"$BUILD/repro_legacy" 2>&1 | tee "$REP/repro_legacy.log"
if grep -q 'LEGACY_DEFECT_CONFIRMED' "$REP/repro_legacy.log" &&
   grep -q 'stale-overlap=[1-9]' "$REP/repro_legacy.log"; then
    echo ">> 基线缺陷按题面复现：重叠区陈旧值 + 无序输出"
else
    echo "!! 未观察到基线缺陷"; fail=1
fi

section "5. 缺陷类旁证：基线在 ASan+UBSan 下无内存错误（缺陷是值错，不是越界）"
"$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O1 -g \
    -fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra \
    -Iinclude -Iacceptance acceptance/repro_legacy.c \
    acceptance/buggy/legacy/lsmmerge_baseline.c src/lsmmerge.c \
    -o "$BUILD/repro_legacy_asan"
"$BUILD/repro_legacy_asan" > "$REP/repro_legacy_asan.log" 2>&1
asan_repro_rc=$?
tail -3 "$REP/repro_legacy_asan.log"
if [ "$asan_repro_rc" -ne 0 ] ||
   grep -qE 'ERROR: (AddressSanitizer|UndefinedBehaviorSanitizer)|runtime error:|LeakSanitizer' \
        "$REP/repro_legacy_asan.log"; then
    echo "!! ASan 下复现程序异常退出或出现诊断（预期无越界）"; fail=1
else
    echo ">> ASan+UBSan 下干净跑完：再次确认基线缺陷是“值错”而非越界"
fi

section "6. 修复后仓库测试：Makefile ASan+UBSan"
make MODE=asan build/asan/test_lsmmerge > "$REP/make_asan_lsmmerge.log" 2>&1
if [ "$?" -ne 0 ]; then
    echo "!! ASan 构建失败，见 make_asan_lsmmerge.log"; fail=1
fi
./build/asan/test_lsmmerge > "$REP/test_lsmmerge_asan.log" 2>&1
asan_rc=$?
cat "$REP/test_lsmmerge_asan.log"
if [ "$asan_rc" -ne 0 ] ||
   grep -qE 'ERROR: (AddressSanitizer|UndefinedBehaviorSanitizer)|runtime error:|LeakSanitizer' \
        "$REP/test_lsmmerge_asan.log"; then
    echo "!! ASan/UBSan 段失败或存在诊断"; fail=1
else
    echo ">> ASan+UBSan：lsmmerge 测试零诊断通过"
fi

section "7. 修复后仓库测试：Makefile TSan"
make MODE=tsan build/tsan/test_lsmmerge > "$REP/make_tsan_lsmmerge.log" 2>&1
if [ "$?" -ne 0 ]; then
    echo "!! TSan 构建失败，见 make_tsan_lsmmerge.log"; fail=1
fi
TS_RUN=""
if command -v setarch >/dev/null 2>&1; then TS_RUN="setarch x86_64 -R"; fi
# shellcheck disable=SC2086
$TS_RUN ./build/tsan/test_lsmmerge > "$REP/test_lsmmerge_tsan.log" 2>&1
tsan_rc=$?
tail -3 "$REP/test_lsmmerge_tsan.log"
if [ "$tsan_rc" -ne 0 ] || grep -q 'WARNING: ThreadSanitizer' "$REP/test_lsmmerge_tsan.log"; then
    echo "!! TSan 段失败或存在竞争告警"; fail=1
else
    echo ">> TSan：零告警通过（TS_RUN='$TS_RUN'）"
fi

section "8. JSON 闸门汇总"
python3 -I - "$REP/lsm_metrics.json" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    d = json.load(f)
ok = True
for key, v in d["gates"].items():
    print(f"  {key:30s} {'PASS' if v['pass'] else 'FAIL'}  {v}")
    ok = ok and bool(v["pass"])
print("  all_pass =", d["all_pass"])
if not d.get("all_pass") or not ok:
    sys.exit(1)
PY
json_rc=$?
if [ "$json_rc" -ne 0 ]; then echo "!! JSON 闸门汇总存在 FAIL"; fail=1; fi

section "结果"
if [ "$fail" -ne 0 ]; then
    echo "run_acceptance: FAILED（见 $REP/ 下日志）"
    exit 1
fi
echo "run_acceptance: ALL CHECKS PASSED —— 题面八条同时成立，证据见 $REP/"
exit 0
