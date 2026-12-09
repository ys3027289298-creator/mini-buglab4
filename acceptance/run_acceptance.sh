#!/usr/bin/env bash
#
# slab 定长对象池 · 五项硬指标一键验收（任务书口径）。
#
#   G1 连续 1 亿次分配不出现同一块被返回两次（近满 99.99% + 微秒级紧循环；
#      另含 1000 万宽松循环、两态 200 万步差分模型、16 线程 x100 万并发独占）
#   G2 分配延迟 P99 <= 40 ns（宽松/近满各 200 万次 rdtsc 逐样本）
#   G3 对象池内存利用率 >= 90%（slab_used 已用字节 / cap 总字节，独立进程）
#   G4 近满抖动 J=P99-P50 分位差 <= 2x 宽松基线
#   G5 宽松与接近满两种状态行为一致（LIFO 模型逐拍差分零偏差 + 分位同分布）
#
# 延迟(G2/G4)与利用率(G3)、正确性(G1/G5)分别由三个独立进程测量，各自产出
# JSON；全部证据段跑完后 aggregate.py 独立复核五道闸门，汇总
# slab_metrics.json 并生成与日志同源的 SLAB_ACCEPTANCE.md。
#
# 退出码：五项闸门 + 仓库 sanitizer 检查全部通过为 0，否则非 0。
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
uptime 2>/dev/null || true

section "1. 构建验收驱动（-O3；不使用 LTO，slab_get 为真实外部调用）"
if ! "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O3 -Wall -Wextra \
        -Iinclude acceptance/slab_accept.c src/slab.c -lpthread -lm \
        -o "$BUILD/slab_accept"; then
    echo "BUILD FAILED"; exit 2
fi
echo "built $BUILD/slab_accept"

section "2. 三个独立测量进程：G1/G5 正确性、G2/G4 延迟抖动、G3 利用率"
"$BUILD/slab_accept" g1 --json "$REP/slab_g1.json" > "$REP/slab_g1.log" 2>&1
rc_g1=$?
cat "$REP/slab_g1.log"
if [ "$rc_g1" -ne 0 ]; then echo "!! G1/G5 进程失败（exit=$rc_g1）"; fail=1; fi

"$BUILD/slab_accept" lat --json "$REP/slab_lat.json" > "$REP/slab_lat.log" 2>&1
rc_lat=$?
cat "$REP/slab_lat.log"
if [ "$rc_lat" -ne 0 ]; then echo "!! G2/G4 进程失败（exit=$rc_lat）"; fail=1; fi

"$BUILD/slab_accept" util --json "$REP/slab_util.json" > "$REP/slab_util.log" 2>&1
rc_util=$?
cat "$REP/slab_util.log"
if [ "$rc_util" -ne 0 ]; then echo "!! G3 进程失败（exit=$rc_util）"; fail=1; fi

section "3. 整进程第二次复跑（计时/稳定性交叉验证，all 模式重跑三段）"
"$BUILD/slab_accept" all > "$REP/slab_acceptance_run2.log" 2>&1
rc2=$?
grep -E '^G[1-5] |ACCEPTANCE VERDICT|G1 dense:|jitter J=' "$REP/slab_acceptance_run2.log" || true
if [ "$rc2" -ne 0 ]; then
    echo "!! 第二次整进程复跑未通过（exit=$rc2），见 slab_acceptance_run2.log"; fail=1
else
    echo ">> 第二次复跑全部闸门通过"
fi

section "4. 基线负对照：c04d9ca 原样 slab 的边界越界返回（普通运行）"
"$CC" -std=c11 -O2 -Wall -Wextra -Iacceptance/buggy/legacy \
    acceptance/repro_legacy.c acceptance/buggy/legacy/slab.c \
    -o "$BUILD/repro_legacy" 2>"$REP/repro_legacy_build.warn"
"$BUILD/repro_legacy" > "$REP/repro_legacy.log" 2>&1 || true
cat "$REP/repro_legacy.log"
if grep -q 'LEGACY_DEFECT_CONFIRMED' "$REP/repro_legacy.log"; then
    echo ">> 基线缺陷按题面边界复现：used==cap 时返回 region+cap 越界块"
else
    echo "!! 未观察到基线越界返回"; fail=1
fi

section "5. 基线缺陷类复现：同一基线源码 + ASan+UBSan（预期被捕获）"
"$CC" -std=c11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -Wall -Wextra -Iacceptance/buggy/legacy \
    acceptance/repro_legacy.c acceptance/buggy/legacy/slab.c \
    -o "$BUILD/repro_legacy_asan" 2>"$REP/repro_legacy_asan_build.warn"
"$BUILD/repro_legacy_asan" > "$REP/repro_legacy_asan.log" 2>&1 || true
if grep -qE 'ERROR: (AddressSanitizer|UndefinedBehaviorSanitizer)|heap-buffer-overflow|runtime error:' \
        "$REP/repro_legacy_asan.log"; then
    echo ">> 基线越界写被 ASan/UBSan 捕获，证据: repro_legacy_asan.log"
    grep -E 'ERROR: AddressSanitizer|SUMMARY:' "$REP/repro_legacy_asan.log" | head -3
else
    echo "!! 未观察到 sanitizer 诊断，见 repro_legacy_asan.log"; fail=1
fi

section "6. 原题仓库用例 + 基线 slab：ASan 复现 global-buffer-overflow"
"$CC" -std=c11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -Wall -Wextra -Iacceptance/buggy/legacy \
    acceptance/buggy/legacy/test_slab_baseline.c acceptance/buggy/legacy/slab.c \
    -o "$BUILD/repro_baseline_test_asan" 2>"$REP/repro_baseline_test_asan_build.warn"
"$BUILD/repro_baseline_test_asan" > "$REP/repro_baseline_test_asan.log" 2>&1 || true
if grep -qE 'global-buffer-overflow|ERROR: AddressSanitizer' \
        "$REP/repro_baseline_test_asan.log"; then
    echo ">> 原始冒烟用例在基线 slab 下被 ASan 捕获，证据: repro_baseline_test_asan.log"
    grep -E 'ERROR: AddressSanitizer|SUMMARY:' "$REP/repro_baseline_test_asan.log" | head -3
else
    echo "!! 原始用例未捕获基线缺陷，见 repro_baseline_test_asan.log"; fail=1
fi

section "7. 基线并发缺陷复现：TSan data race（软证据；题面现象本就稀有）"
"$CC" -std=c11 -O1 -g -fsanitize=thread -fno-omit-frame-pointer \
    -Wall -Wextra -Iacceptance/buggy/legacy \
    acceptance/repro_legacy_race.c acceptance/buggy/legacy/slab.c -lpthread \
    -o "$BUILD/repro_legacy_tsan" 2>"$REP/repro_legacy_tsan_build.warn"
TS_RUN=""
if command -v setarch >/dev/null 2>&1; then TS_RUN="setarch x86_64 -R"; fi
# shellcheck disable=SC2086
$TS_RUN "$BUILD/repro_legacy_tsan" > "$REP/repro_legacy_tsan.log" 2>&1 || true
if grep -q 'WARNING: ThreadSanitizer: data race' "$REP/repro_legacy_tsan.log"; then
    echo ">> 基线无同步 used 读改写被 TSan 捕获，证据: repro_legacy_tsan.log（不计入闸门退出码）"
    grep -E 'SUMMARY: ThreadSanitizer|LEGACY_RACE_SUMMARY' "$REP/repro_legacy_tsan.log" | head -3
else
    echo "   本次未抓到 TSan 竞争（调度相关），日志保留: repro_legacy_tsan.log"
fi

section "8. 修复后仓库测试：Makefile ASan+UBSan"
make MODE=asan build/asan/test_slab > "$REP/make_asan_slab.log" 2>&1
make_asan_rc=$?
if [ "$make_asan_rc" -ne 0 ]; then
    echo "!! ASan 构建失败，见 make_asan_slab.log"; fail=1
else
    ./build/asan/test_slab > "$REP/test_slab_asan.log" 2>&1
    asan_rc=$?
    cat "$REP/test_slab_asan.log"
    if [ "$asan_rc" -ne 0 ] || grep -qE 'ERROR: (AddressSanitizer|UndefinedBehaviorSanitizer)|runtime error:|LeakSanitizer' \
            "$REP/test_slab_asan.log"; then
        echo "!! ASan/UBSan 段失败或存在诊断"; fail=1
    else
        echo ">> ASan+UBSan：tests/test_slab.c 零诊断通过"
    fi
fi

section "9. 修复后仓库测试：Makefile TSan"
make MODE=tsan build/tsan/test_slab > "$REP/make_tsan_slab.log" 2>&1
make_tsan_rc=$?
if [ "$make_tsan_rc" -ne 0 ]; then
    echo "!! TSan 构建失败，见 make_tsan_slab.log"; fail=1
else
    # shellcheck disable=SC2086
    $TS_RUN ./build/tsan/test_slab > "$REP/test_slab_tsan.log" 2>&1
    tsan_rc=$?
    cat "$REP/test_slab_tsan.log"
    if [ "$tsan_rc" -ne 0 ] || grep -q 'WARNING: ThreadSanitizer' "$REP/test_slab_tsan.log"; then
        echo "!! TSan 段失败或存在竞争告警"; fail=1
    else
        echo ">> TSan：tests/test_slab.c 零告警通过（TS_RUN='$TS_RUN'）"
    fi
fi

section "10. 聚合 JSON、独立复核五闸门、生成报告（含最终日志原文取证）"
if python3 -I acceptance/aggregate.py \
        --g1 "$REP/slab_g1.json" --lat "$REP/slab_lat.json" --util "$REP/slab_util.json" \
        --out "$REP/slab_metrics.json" --md "$REP/SLAB_ACCEPTANCE.md"; then
    echo ">> 汇总与报告完成：$REP/slab_metrics.json / SLAB_ACCEPTANCE.md"
else
    echo "!! 聚合器判定存在闸门 FAIL"; fail=1
fi

section "结果"
if [ "$fail" -ne 0 ]; then
    echo "run_acceptance: FAILED（见 $REP/ 下日志与 SLAB_ACCEPTANCE.md）"
    exit 1
fi
echo "run_acceptance: ALL CHECKS PASSED —— 五项指标同时成立，证据见 $REP/"
exit 0
