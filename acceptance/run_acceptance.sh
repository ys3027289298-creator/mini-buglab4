#!/usr/bin/env bash
#
# timerwheel 五项硬指标一键验收（题面口径）。
#
#   G1 任意格数定时器都能到期（1024 段扫描 + 32 个边界/大格数 + 3000 事件混合差分）
#   G2 一百万定时器常驻内存 <= 4 MiB（轮表分块字节核算；另起 --mem-only 进程采样 RSS）
#   G3 挂载一次 P99 <= 100 ns（100 万次 rdtsc 逐次样本；附 11 轮批量均摊）
#   G4 到期处理 P99 <= 5 us（1M 常驻负载下 20 万次 tw_tick 逐拍样本）
#   G5 八格以内/以上准确度一致（两组格号最大误差均为 0、精确率 100%）
#
# 额外证据链：
#   - 基线 c04d9ca 的八槽桩 n=13 丢失复现（普通运行 + ASan 越界捕获）
#   - 修复后仓库测试在 Makefile ASan+UBSan 与 TSan 模式下零诊断
#
# 退出码：五项闸门 +  sanitizer 检查全部通过为 0，否则非 0。
# 机器可读结果：artifacts/reports/timerwheel_metrics.json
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
        -Iinclude acceptance/timerwheel_accept.c src/timerwheel.c -lm \
        -o "$BUILD/timerwheel_accept"; then
    echo "BUILD FAILED"; exit 2
fi
echo "built $BUILD/timerwheel_accept"

section "2. 五项闸门正式运行（产出 timerwheel_metrics.json）"
"$BUILD/timerwheel_accept" --json "$REP/timerwheel_metrics.json" \
    > "$REP/timerwheel_acceptance.log" 2>&1
rc=$?
cat "$REP/timerwheel_acceptance.log"
if [ "$rc" -ne 0 ]; then
    echo "!! 五项闸门存在 FAIL（exit=$rc）"; fail=1
else
    echo ">> 五项闸门全部 PASS"
fi

section "3. 第二次复跑（计时稳定性交叉验证）"
"$BUILD/timerwheel_accept" > "$REP/timerwheel_acceptance_run2.log" 2>&1
rc2=$?
grep -E '^PASS|^FAIL|ACCEPTANCE VERDICT' "$REP/timerwheel_acceptance_run2.log" || true
if [ "$rc2" -ne 0 ]; then echo "!! 第二次复跑未通过"; fail=1; fi

section "4. 内存相位独立进程采样（G2 旁证）"
"$BUILD/timerwheel_accept" --mem-only > "$REP/timerwheel_mem_only.log" 2>&1
rcm=$?
cat "$REP/timerwheel_mem_only.log"
if [ "$rcm" -ne 0 ]; then echo "!! mem-only 闸门未过"; fail=1; fi

section "5. 基线缺陷复现：c04d9ca 八槽桩 n=13 丢失"
"$CC" -std=c11 -O2 -Wall -Wextra acceptance/repro_legacy.c -o "$BUILD/repro_legacy"
"$BUILD/repro_legacy" 2>&1 | tee "$REP/repro_legacy.log"
if grep -q 'n=13 never read back -> LOST' "$REP/repro_legacy.log"; then
    echo ">> 基线缺陷按题面复现：n=13 永久丢失"
else
    echo "!! 未观察到基线丢失现象"; fail=1
fi

section "6. 缺陷类复现：越界写 vs ASan+UBSan（预期被捕获）"
"$CC" -std=c11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -Wall -Wextra acceptance/repro_legacy.c -o "$BUILD/repro_legacy_asan"
"$BUILD/repro_legacy_asan" > "$REP/repro_legacy_asan.log" 2>&1
oob_rc=$?
if grep -qE 'stack-buffer-overflow|heap-buffer-overflow|index [0-9]+ out of bounds|runtime error:' \
        "$REP/repro_legacy_asan.log"; then
    echo ">> 越界缺陷被 Sanitizer 捕获（exit=$oob_rc），证据: repro_legacy_asan.log"
else
    echo "!! 未观察到越界诊断（exit=$oob_rc），见 repro_legacy_asan.log"
    fail=1
fi

section "7. 修复后仓库测试：Makefile ASan+UBSan"
make MODE=asan build/asan/test_timerwheel build/asan/test_timerwheel_check \
    > "$REP/make_asan_timerwheel.log" 2>&1
make_asan_rc=$?
if [ "$make_asan_rc" -ne 0 ]; then
    echo "!! ASan 构建失败，见 make_asan_timerwheel.log"; fail=1
fi
./build/asan/test_timerwheel > "$REP/test_timerwheel_asan.log" 2>&1
asan_smoke_rc=$?
./build/asan/test_timerwheel_check > "$REP/test_timerwheel_check_asan.log" 2>&1
asan_check_rc=$?
cat "$REP/test_timerwheel_asan.log"
tail -3 "$REP/test_timerwheel_check_asan.log"
if [ "$asan_smoke_rc" -ne 0 ] || [ "$asan_check_rc" -ne 0 ] || \
   grep -qE 'ERROR: (AddressSanitizer|UndefinedBehaviorSanitizer)|runtime error:|LeakSanitizer' \
   "$REP/test_timerwheel_asan.log" "$REP/test_timerwheel_check_asan.log"; then
    echo "!! ASan/UBSan 段失败或存在诊断"; fail=1
else
    echo ">> ASan+UBSan：两个 timerwheel 测试零诊断通过"
fi

section "8. 修复后仓库测试：Makefile TSan"
make MODE=tsan build/tsan/test_timerwheel_check \
    > "$REP/make_tsan_timerwheel.log" 2>&1
if [ "$?" -ne 0 ]; then
    echo "!! TSan 构建失败，见 make_tsan_timerwheel.log"; fail=1
fi
TS_RUN=""
if command -v setarch >/dev/null 2>&1; then TS_RUN="setarch x86_64 -R"; fi
# shellcheck disable=SC2086
$TS_RUN ./build/tsan/test_timerwheel_check > "$REP/test_timerwheel_check_tsan.log" 2>&1
tsan_rc=$?
tail -3 "$REP/test_timerwheel_check_tsan.log"
if [ "$tsan_rc" -ne 0 ] || grep -q 'WARNING: ThreadSanitizer' \
        "$REP/test_timerwheel_check_tsan.log"; then
    echo "!! TSan 段失败或存在竞争告警"; fail=1
else
    echo ">> TSan：零告警通过（TS_RUN='$TS_RUN'）"
fi

section "9. JSON 闸门汇总"
python3 -I - "$REP/timerwheel_metrics.json" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    d = json.load(f)
ok = True
for key, v in d["gates"].items():
    print(f"  {key:34s} {'PASS' if v['pass'] else 'FAIL'}  {v}")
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
echo "run_acceptance: ALL CHECKS PASSED —— 五项指标同时成立，证据见 $REP/"
exit 0
