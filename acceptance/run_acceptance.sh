#!/usr/bin/env bash
#
# refcount2 引用计数 · 任务书八条验收一键脚本。
#
#   G1 减到零时回收且只回收一次
#   G2 减到零之后不能再减（重复 put 拒绝）
#   G3 计数任何时刻不小于零
#   G4 回收之后的块不再被访问（destroy 内 free + ASan 看守）
#   G5 rc_get / rc_put 单次各 <= 20 ns（-O3，绑核 + 11 轮 x 200 万批测）
#   G6 连续十万次加与减之后计数平衡并归零
#   G7 引用数 1..1,000,000 每一档上下遍历满足前三条
#   G8 两个线程同时减时只回收一次（2/8 线程 + 两万轮屏障竞态放大）
#
# 固定闸门：O3 全量驱动（含 G5）、O3 二次复跑、ASan+UBSan 驱动与仓库用例、
#           TSan 驱动与仓库用例。
# 证据段：c04d9ca 基线的确定性 rc=-1 复现（必须观察到）、基线并发竞争
#           被 TSan/双重回收复现（调度相关，不计入退出码）。
#
# 退出码：固定闸门全部通过为 0，否则非 0。
set -u

cd "$(dirname "$0")/.." || exit 2
ROOT="$PWD"
CC="${CC:-gcc}"
BUILD="$ROOT/build/accept"
REP="$ROOT/artifacts/reports"
mkdir -p "$BUILD" "$REP"

fail=0
section() { printf '\n========== %s ==========\n' "$*"; }

# WSL2 内核下 TSan 常因 ASLR 报 “unexpected memory mapping”，
# 用 setarch -R 关闭地址随机化包裹运行（与本仓库兄弟组件验收一致）。
TS_RUN=""
if command -v setarch >/dev/null 2>&1; then
    TS_RUN="setarch x86_64 -R"
fi

section "0. 环境"
"$CC" --version | head -1
uname -s -r -m
grep -m1 'model name' /proc/cpuinfo 2>/dev/null || true
echo "workspace: $ROOT"
git rev-parse HEAD 2>/dev/null || true
echo "TS_RUN='$TS_RUN'"

section "1. 构建 O3 验收驱动（库与驱动分开编译，无 LTO；rc_get/rc_put 为真实外部调用）"
if ! "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O3 -Wall -Wextra -Iinclude \
        -c src/refcount2.c -o "$BUILD/refcount2_o3.o"; then
    echo "BUILD FAILED: refcount2.o"; exit 2
fi
if ! "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O3 -Wall -Wextra -Iinclude \
        acceptance/refcount_accept.c "$BUILD/refcount2_o3.o" \
        -lpthread -lm -o "$BUILD/refcount_accept"; then
    echo "BUILD FAILED: refcount_accept"; exit 2
fi
echo "built $BUILD/refcount_accept"

section "2. 八条闸门全量运行（G5 计时 / G7 百万档 / G8 四万轮竞态）"
"$BUILD/refcount_accept" --json "$REP/refcount_accept.json" \
        > "$REP/refcount_accept.log" 2>&1
rc=$?
cat "$REP/refcount_accept.log"
if [ "$rc" -ne 0 ]; then
    echo "!! 全量验收驱动失败（exit=$rc），见 $REP/refcount_accept.log"; fail=1
else
    echo ">> 全量闸门通过"
fi

section "3. 全量驱动第二次复跑（稳定性交叉验证）"
"$BUILD/refcount_accept" > "$REP/refcount_accept_run2.log" 2>&1
rc2=$?
grep -E '^  G|ACCEPTANCE VERDICT|median=' "$REP/refcount_accept_run2.log" || true
if [ "$rc2" -ne 0 ]; then
    echo "!! 第二次复跑失败（exit=$rc2）"; fail=1
else
    echo ">> 第二次复跑全部闸门通过"
fi

section "4. ASan+UBSan 构建验收驱动并以 --quick 复跑（G4 释放后访问 / G8 竞态）"
if "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O1 -g \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -Wall -Wextra -Iinclude \
        acceptance/refcount_accept.c src/refcount2.c \
        -lpthread -lm -o "$BUILD/refcount_accept_asan" \
        2> "$REP/accept_asan_build.warn"; then
    "$BUILD/refcount_accept_asan" --quick \
        --json "$REP/refcount_accept_asan.json" \
        > "$REP/refcount_accept_asan.log" 2>&1
    rc=$?
    tail -12 "$REP/refcount_accept_asan.log"
    if [ "$rc" -ne 0 ] || grep -qE \
            'ERROR: (AddressSanitizer|UndefinedBehaviorSanitizer)|runtime error:|LeakSanitizer' \
            "$REP/refcount_accept_asan.log"; then
        echo "!! ASan/UBSan 验收驱动失败或存在诊断"; fail=1
    else
        echo ">> ASan+UBSan 验收驱动零诊断通过"
    fi
else
    echo "!! ASan 验收驱动构建失败，见 accept_asan_build.warn"; fail=1
fi

section "5. TSan 构建验收驱动并以 --quick 复跑（原子/屏障同步零竞争告警）"
if "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O1 -g -fsanitize=thread \
        -fno-omit-frame-pointer -Wall -Wextra -Iinclude \
        acceptance/refcount_accept.c src/refcount2.c \
        -lpthread -lm -o "$BUILD/refcount_accept_tsan" \
        2> "$REP/accept_tsan_build.warn"; then
    # shellcheck disable=SC2086
    $TS_RUN "$BUILD/refcount_accept_tsan" --quick \
        --json "$REP/refcount_accept_tsan.json" \
        > "$REP/refcount_accept_tsan.log" 2>&1
    rc=$?
    tail -12 "$REP/refcount_accept_tsan.log"
    if [ "$rc" -ne 0 ] || grep -q 'WARNING: ThreadSanitizer' \
            "$REP/refcount_accept_tsan.log"; then
        echo "!! TSan 验收驱动失败或存在竞争告警"; fail=1
    else
        echo ">> TSan 验收驱动零告警通过（TS_RUN='$TS_RUN'）"
    fi
else
    echo "!! TSan 验收驱动构建失败，见 accept_tsan_build.warn"; fail=1
fi

section "6. 仓库回归用例 tests/test_refcount2.c：Makefile ASan+UBSan"
if make MODE=asan build/asan/test_refcount2 \
        > "$REP/make_asan_test.log" 2>&1; then
    ./build/asan/test_refcount2 > "$REP/test_refcount2_asan.log" 2>&1
    rc=$?
    tail -4 "$REP/test_refcount2_asan.log"
    if [ "$rc" -ne 0 ] || grep -qE \
            'ERROR: (AddressSanitizer|UndefinedBehaviorSanitizer)|runtime error:|LeakSanitizer' \
            "$REP/test_refcount2_asan.log"; then
        echo "!! 仓库用例 ASan/UBSan 段失败或有诊断"; fail=1
    else
        echo ">> tests/test_refcount2.c 在 ASan+UBSan 下 20778 项检查零诊断通过"
    fi
else
    echo "!! Makefile ASan 构建失败，见 make_asan_test.log"; fail=1
fi

section "7. 仓库回归用例 tests/test_refcount2.c：Makefile TSan"
if make MODE=tsan build/tsan/test_refcount2 \
        > "$REP/make_tsan_test.log" 2>&1; then
    # shellcheck disable=SC2086
    $TS_RUN ./build/tsan/test_refcount2 > "$REP/test_refcount2_tsan.log" 2>&1
    rc=$?
    tail -4 "$REP/test_refcount2_tsan.log"
    if [ "$rc" -ne 0 ] || grep -q 'WARNING: ThreadSanitizer' \
            "$REP/test_refcount2_tsan.log"; then
        echo "!! 仓库用例 TSan 段失败或存在竞争告警"; fail=1
    else
        echo ">> tests/test_refcount2.c 在 TSan 下零告警通过（TS_RUN='$TS_RUN'）"
    fi
else
    echo "!! Makefile TSan 构建失败，见 make_tsan_test.log"; fail=1
fi

section "8. 基线负对照 A：c04d9ca 原样实现单线程复现“零后再减计数=-1”"
if "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra \
        -Iacceptance/buggy/legacy \
        acceptance/repro_legacy.c acceptance/buggy/legacy/refcount2.c \
        -o "$BUILD/repro_legacy" 2>"$REP/repro_legacy_build.warn"; then
    "$BUILD/repro_legacy" > "$REP/repro_legacy.log" 2>&1 || true
    cat "$REP/repro_legacy.log"
    if grep -q 'LEGACY_DEFECT_CONFIRMED' "$REP/repro_legacy.log"; then
        echo ">> 基线缺陷按题面确定性复现：减到零后再减，rc=-1"
    else
        echo "!! 未观察到基线负数计数"; fail=1
    fi
else
    echo "!! 基线复现程序构建失败"; fail=1
fi

section "9. 基线负对照 B：并发同时减的双重回收 / TSan 数据竞争（证据段）"
if "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O1 -g -fsanitize=thread \
        -fno-omit-frame-pointer -Wall -Wextra \
        -Iacceptance/buggy/legacy \
        acceptance/repro_legacy_race.c acceptance/buggy/legacy/refcount2.c \
        -lpthread -o "$BUILD/repro_legacy_race_tsan" \
        2>"$REP/repro_legacy_race_build.warn"; then
    # shellcheck disable=SC2086
    $TS_RUN "$BUILD/repro_legacy_race_tsan" > "$REP/repro_legacy_race_tsan.log" 2>&1 || true
    grep -E 'WARNING: ThreadSanitizer: data race|SUMMARY: ThreadSanitizer|LEGACY_RACE_SUMMARY|LEGACY_DOUBLE_RECLAIM_CONFIRMED' \
        "$REP/repro_legacy_race_tsan.log" | head -8 || true
    if grep -q 'WARNING: ThreadSanitizer: data race' \
            "$REP/repro_legacy_race_tsan.log"; then
        echo ">> 基线无同步计数读改写被 TSan 捕获（refcount2.c rc_put）"
    else
        echo "   本次未抓到 TSan 竞争（调度相关），日志保留于 reports/"
    fi
    if grep -q 'LEGACY_DOUBLE_RECLAIM_CONFIRMED' \
            "$REP/repro_legacy_race_tsan.log"; then
        echo ">> 基线并发双重回收在本次复跑中实际发生（见日志轮次统计）"
    fi
else
    echo "!! 基线竞态复现程序构建失败（证据段，不计闸门）"
fi

section "10. JSON 报告复核"
for j in refcount_accept.json refcount_accept_asan.json refcount_accept_tsan.json; do
    if [ -f "$REP/$j" ] && python3 -I -c "import json,sys; json.load(open('$REP/$j', encoding='utf-8'))"; then
        echo ">> $j 是合法 JSON"
    else
        echo "!! $j 缺失或不是合法 JSON"; fail=1
    fi
done

section "结果"
if [ "$fail" -ne 0 ]; then
    echo "run_acceptance: FAILED（见 $REP/ 下日志）"
    exit 1
fi
echo "run_acceptance: ALL CHECKS PASSED —— 八条验收同时成立，证据见 $REP/"
exit 0
