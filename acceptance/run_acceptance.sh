#!/usr/bin/env bash
# lockfree 无锁栈：题面六条硬指标的一键验收 + 基线负对照 + sanitizer。
#
#   1) 栈满后压必须失败（返回 0）
#   2) 压进去的元素取出来与压进去的相同（严格 LIFO）
#   3) 取空栈必须失败且不写 *out
#   4) 栈顶数字（lf_depth）不超过容量
#   5) 压/取各 <= 25 ns（逐样本 P99，容量 8 与 4096 两档）
#   6) 连续压取 100 万次无一次越界写（ASan 复跑同一数量级）
#   7) 容量 8..4096 每一档都满足前四条（每档 5 条边界序列断言）
#   8) 压满之后再取一次，取到的是最后压进去的那个
#   9) 无锁：仅原子操作，无 mutex；TSan 下并发压取零告警
#
# 退出码 0 = 全部闸门通过。

set -uo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
REP=artifacts/reports
mkdir -p "$REP"

FAILED=0
gate() { # gate <名字> <命令...>
    local name=$1; shift
    if "$@"; then echo "PASS  $name"; else echo "FAIL  $name"; FAILED=1; fi
}

echo "== 环境"
echo "commit: $(git rev-parse --short HEAD 2>/dev/null || echo unknown)"
gcc --version | head -1
uname -r
nproc
uptime
echo

echo "== 构建（正式测量：-O2，无 sanitizer）"
gcc -O2 -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Iinclude \
    acceptance/lockfree_accept.c src/lockfree.c -o build/lockfree_accept || exit 1

echo "== 构建（越界写见证：ASan+UBSan，-O1）"
mkdir -p build/asan
gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -std=c11 \
    -D_POSIX_C_SOURCE=200809L -Iinclude \
    acceptance/lockfree_accept.c src/lockfree.c -o build/asan/lockfree_accept || exit 1
echo

echo "== G5 延迟：压/取各 200 万次逐样本 P99 <= 25 ns（容量 8 / 4096）"
./build/lockfree_accept lat --json "$REP/lockfree_lat.json" 2>&1 | tee "$REP/lockfree_lat.log"
gate "G5 延迟 P99 <= 25 ns" test "${PIPESTATUS[0]}" -eq 0

echo
echo "== G1/G2/G3/G4/G6/G7 压测：连续压取 100 万次 + 边界序列"
./build/lockfree_accept soak --json "$REP/lockfree_soak.json" 2>&1 | tee "$REP/lockfree_soak.log"
gate "G1..G4/G6/G7 压测" test "${PIPESTATUS[0]}" -eq 0

echo
echo "== G6 越界写：同一 100 万次压取以 ASan+UBSan 复跑（任何越界写即中止）"
if ./build/asan/lockfree_accept soak > "$REP/lockfree_soak_asan.log" 2>&1; then
    echo "PASS  ASan 复跑 100 万次压取，零诊断"
else
    echo "FAIL  ASan 复跑有诊断，见 $REP/lockfree_soak_asan.log"
    FAILED=1
fi
grep -q "bad=0 -> PASS" "$REP/lockfree_soak_asan.log" || { echo "FAIL  ASan 压测未通过闸门"; FAILED=1; }

echo
echo "== 基线负对照（c04d9ca 原样实现）"
gcc -O2 -fno-stack-protector -std=c11 -D_POSIX_C_SOURCE=200809L -Iacceptance/buggy/legacy \
    acceptance/repro_legacy.c acceptance/buggy/legacy/lockfree_impl.c -o build/repro_legacy || exit 1
./build/repro_legacy > "$REP/lockfree_legacy.log" 2>&1
if grep -q "LEGACY_DEFECT_CONFIRMED: top=20 capacity=8" "$REP/lockfree_legacy.log"; then
    echo "PASS  基线普通运行：压 20 次 top=20、容量 8，越界写 v[8..19]"
else
    echo "FAIL  基线未复现确定性证据"; FAILED=1
fi

gcc -O1 -g -fsanitize=address -std=c11 -D_POSIX_C_SOURCE=200809L -Iacceptance/buggy/legacy \
    acceptance/repro_legacy.c acceptance/buggy/legacy/lockfree_impl.c -o build/repro_legacy_asan || exit 1
./build/repro_legacy_asan > "$REP/lockfree_legacy_asan.log" 2>&1
if grep -q "AddressSanitizer: stack-buffer-overflow" "$REP/lockfree_legacy_asan.log" &&
   grep -q "lockfree_impl.c:6 in lf_push" "$REP/lockfree_legacy_asan.log"; then
    echo "PASS  基线 ASan 在 lf_push 的 s->v[t] 处报越界写"
else
    echo "FAIL  基线 ASan 未捕获越界写"; FAILED=1
fi

echo
echo "== 修复前/修复后，同一复现驱动（压 20 次再逐个核对）"
gcc -O2 -std=c11 -D_POSIX_C_SOURCE=200809L -Iacceptance/buggy/legacy \
    acceptance/repro_lockfree.c acceptance/buggy/legacy/lockfree_impl.c \
    acceptance/buggy/legacy/lockfree_access.c -o build/repro_legacy_pair || exit 1
./build/repro_legacy_pair > "$REP/lockfree_legacy_pair.log" 2>&1
legacy_rc=$?
if [ "$legacy_rc" -gt 0 ] && grep -q "accepted=20 top=20" "$REP/lockfree_legacy_pair.log"; then
    echo "PASS  基线：20 次全被接受、top=20，取回错值 $legacy_rc 个"
else
    echo "FAIL  基线未按预期表现为错位取回"; FAILED=1
fi

gcc -O2 -std=c11 -D_POSIX_C_SOURCE=200809L -Iinclude \
    acceptance/repro_lockfree.c src/lockfree.c -o build/repro_fixed_pair || exit 1
./build/repro_fixed_pair > "$REP/lockfree_fixed_pair.log" 2>&1
if [ $? -eq 0 ] && grep -q "accepted=8 top=8" "$REP/lockfree_fixed_pair.log"; then
    echo "PASS  修复后：20 次中只接受 8 次、top=8，取回全部正确"
else
    echo "FAIL  修复后复现驱动未通过"; FAILED=1
fi

echo
echo "== 仓库内一致性测试：容量 8..4096 每档 + 8 线程并发"
make MODE=asan build/asan/test_lockfree > "$REP/lockfree_test_asan.log" 2>&1
if ./build/asan/test_lockfree >> "$REP/lockfree_test_asan.log" 2>&1; then
    echo "PASS  ASan/UBSan 测试（容量 8..4096 每档 + 并发）"
else
    echo "FAIL  ASan/UBSan 测试，见 $REP/lockfree_test_asan.log"; FAILED=1
fi

make MODE=tsan build/tsan/test_lockfree > "$REP/lockfree_test_tsan.log" 2>&1
setarch "$(uname -m)" -R ./build/tsan/test_lockfree >> "$REP/lockfree_test_tsan.log" 2>&1
if [ $? -eq 0 ] && ! grep -q "ThreadSanitizer" "$REP/lockfree_test_tsan.log"; then
    echo "PASS  TSan 并发压取零告警"
else
    echo "FAIL  TSan 有告警/失败，见 $REP/lockfree_test_tsan.log"; FAILED=1
fi

echo
echo "== 汇总 JSON（python3 -I 独立复核）"
python3 -I - "$REP" <<'PY'
import json, sys, os
rep = sys.argv[1]
lat = json.load(open(os.path.join(rep, "lockfree_lat.json")))
soak = json.load(open(os.path.join(rep, "lockfree_soak.json")))
print("  lat  cases:", [(c["cap"], round(c["push"]["p99"], 2), round(c["pop"]["p99"], 2)) for c in lat["cases"]], "pass:", lat["pass"])
print("  soak pushes/pops/boundary:", soak["target_ops"], soak["boundary_rounds"], soak["boundary_bad"], "pass:", soak["pass"])
ok = lat["pass"] and soak["pass"] and all(c["push"]["p99"] <= 25.0 and c["pop"]["p99"] <= 25.0 for c in lat["cases"])
sys.exit(0 if ok else 1)
PY
if [ $? -ne 0 ]; then echo "FAIL  JSON 复核未通过"; FAILED=1; else echo "PASS  JSON 复核"; fi

echo
if [ "$FAILED" -eq 0 ]; then echo "RESULT: PASS"; else echo "RESULT: FAIL"; fi
exit "$FAILED"
