#!/usr/bin/env bash
#
# bloomring 五项硬指标一键验收（任务书口径）。
#
#   G1 插入 360000 后 FPR <= 1%
#   G2 位图内存 <= 1 MiB（与 G1 分阶段独立测量）
#   G3 单次插入 <= 80 ns（11 轮批量计时中位数）
#   G4 单次查询 <= 60 ns（已插入键的全 k 位最重路径，11 轮中位数）
#   G5 同批键跑两遍 FPR 偏差 <= 0.2 个百分点（另做位图 memcmp）
#
# 额外证据链：
#   - 基线版本（git HEAD 的 BBITS=256 玩具实现）36 万压测 -> FPR≈100%
#   - 无界位偏移缺陷模式在 ASan/UBSan 下被立即捕获
#   - 修复后仓库测试在 Makefile ASan+UBSan 与 TSan 模式下零诊断
#
# 退出码：五项闸门与修复后 sanitizer 检查全部通过为 0，否则非 0。
# 机器可读结果：artifacts/reports/bloom_metrics.json
# 原始日志：      artifacts/reports/*.log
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
if ! "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O3 -flto -Wall -Wextra \
        -Iinclude acceptance/bloom_accept.c src/bloomring.c -lm \
        -o "$BUILD/bloom_accept"; then
    echo "BUILD FAILED"; exit 2
fi
echo "built $BUILD/bloom_accept"

section "2. 五项闸门正式运行（产出 bloom_metrics.json）"
"$BUILD/bloom_accept" --json "$REP/bloom_metrics.json" \
    > "$REP/bloom_acceptance.log" 2>&1
rc=$?
cat "$REP/bloom_acceptance.log"
if [ "$rc" -ne 0 ]; then
    echo "!! 五项闸门存在 FAIL（exit=$rc）"; fail=1
else
    echo ">> 五项闸门全部 PASS"
fi

section "3. 整进程第二次复跑（计时稳定性交叉验证）"
"$BUILD/bloom_accept" > "$REP/bloom_acceptance_run2.log" 2>&1
rc2=$?
grep -E 'G[1-5] |ACCEPTANCE VERDICT' "$REP/bloom_acceptance_run2.log" || true
if [ "$rc2" -ne 0 ]; then echo "!! 第二次复跑未通过"; fail=1; fi

section "4. 基线复现：仓库提交版 bloomring（BBITS=256）@360000"
"$CC" -std=c11 -O2 -Wall -Wextra -Iacceptance/buggy/legacy \
    acceptance/repro_legacy_stress.c acceptance/buggy/legacy/bloomring.c \
    -o "$BUILD/repro_legacy"
"$BUILD/repro_legacy" 2>&1 | tee "$REP/repro_legacy.log"

section "5. 缺陷类复现：无界位偏移 vs ASan+UBSan（预期被捕获）"
"$CC" -std=c11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -Wall -Wextra acceptance/repro_oob.c -o "$BUILD/repro_oob_asan"
"$BUILD/repro_oob_asan" > "$REP/repro_oob_asan.log" 2>&1
oob_rc=$?
if grep -qE 'stack-buffer-overflow|index [0-9]+ out of bounds' \
        "$REP/repro_oob_asan.log"; then
    echo ">> 缺陷模式被 Sanitizer 捕获（exit=$oob_rc），证据: repro_oob_asan.log"
else
    echo "!! 未观察到越界诊断（exit=$oob_rc），见 repro_oob_asan.log"
    fail=1
fi

section "6. 修复后仓库测试：Makefile ASan+UBSan 模式"
make MODE=asan build/asan/test_bloomring > "$REP/make_asan_bloom.log" 2>&1
./build/asan/test_bloomring > "$REP/test_bloomring_asan.log" 2>&1
asan_rc=$?
cat "$REP/test_bloomring_asan.log"
if [ "$asan_rc" -ne 0 ] || grep -qE 'ERROR: (AddressSanitizer|UndefinedBehaviorSanitizer)|runtime error:' \
        "$REP/test_bloomring_asan.log"; then
    echo "!! ASan/UBSan 段失败"; fail=1
else
    echo ">> ASan+UBSan：零诊断，功能/口径检查通过"
fi

section "7. 修复后仓库测试：Makefile TSan 模式"
make MODE=tsan build/tsan/test_bloomring > "$REP/make_tsan_bloom.log" 2>&1
TS_RUN=""
if command -v setarch >/dev/null 2>&1; then TS_RUN="setarch x86_64 -R"; fi
# shellcheck disable=SC2086
$TS_RUN ./build/tsan/test_bloomring > "$REP/test_bloomring_tsan.log" 2>&1
tsan_rc=$?
cat "$REP/test_bloomring_tsan.log"
if [ "$tsan_rc" -ne 0 ] || grep -q 'WARNING: ThreadSanitizer' \
        "$REP/test_bloomring_tsan.log"; then
    echo "!! TSan 段失败或存在竞争告警"; fail=1
else
    echo ">> TSan：零告警，通过（TS_RUN='$TS_RUN'）"
fi

section "8. JSON 闸门汇总"
python3 -I - "$REP/bloom_metrics.json" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    d = json.load(f)
for key, v in d["gates"].items():
    print(f"  {key:38s} {'PASS' if v['pass'] else 'FAIL'}  ({v})")
print("  all_pass =", d["all_pass"])
PY

section "结果"
if [ "$fail" -ne 0 ]; then
    echo "run_acceptance: FAILED（见 $REP/ 下日志）"
    exit 1
fi
echo "run_acceptance: ALL CHECKS PASSED —— 五项指标同时成立，证据见 $REP/"
exit 0
