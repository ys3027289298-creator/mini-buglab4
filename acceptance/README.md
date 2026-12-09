# slab 定长对象池 · 五项验收套件

针对任务书五条硬指标（1 亿次分配无同块双发、分配 P99 ≤ 40 ns、
内存利用率 ≥ 90%、近满抖动 ≤ 基线 2 倍、宽松/近满行为一致）的可复跑验收，
配套基线缺陷复现与 sanitizer 验证。目标组件是 `src/slab.c` +
`include/slab.h`（任务登记模块名 `slab`，基线提交 `c04d9ca`）。

## 一键运行

```bash
bash acceptance/run_acceptance.sh    # 退出码 0 = 五项闸门 + sanitizer 全过
# 或在仓库根目录：
make slab-accept
```

脚本依次执行：

1. 打印环境（gcc/内核/CPU/commit/负载）；
2. 以 `-O3 -Wall -Wextra` 构建 `acceptance/slab_accept`（不使用 LTO，
   `slab_get` 是真实外部调用）；
3. **三个独立测量进程**分别跑 `g1`（G1/G5）、`lat`（G2/G4）、`util`（G3），
   各自产出 `artifacts/reports/slab_{g1,lat,util}.json` 与同名 `.log`；
4. `python3 -I acceptance/aggregate.py` 从原始数值独立复核五闸门，
   汇总 `artifacts/reports/slab_metrics.json` 并生成
   `artifacts/reports/SLAB_ACCEPTANCE.md`（数字全部注入自 JSON，带日志行出处）；
5. 第二次整进程 `all` 复跑，交叉验证计时稳定性；
6. 用 `buggy/legacy/` 中 **git c04d9ca 原样的基线 slab** 跑边界复现
   （`repro_legacy.c`，普通运行应打印 `LEGACY_DEFECT_CONFIRMED`：
   第 5 次分配返回 `region+64`）；
7. 同一基线源码用 ASan+UBSan 构建运行，预期捕获
   `heap-buffer-overflow`（基线 `used > cap` 谓词漏判）；
8. 基线 + TSan 跑 8 线程竞争复现，预期 `data race` at `legacy/slab.c:7/9`
   （调度相关，作为软证据，不计入脚本退出码）；
9. 经仓库 Makefile 以 `MODE=asan` 构建并运行强化后的 `tests/test_slab.c`
   （边界/复用/2×200 万步差分模型/8 线程 160 万次独占，要求零诊断、退出 0）；
10. 经 Makefile 以 `MODE=tsan` 构建运行同一测试（本机 WSL 下自动加
    `setarch x86_64 -R`；要求零 TSan 告警）；
11. 用 `python3 -I` 打印 JSON 五闸门汇总，任一 FAIL 则脚本退出 1。

## 文件说明

| 文件 | 作用 |
|------|------|
| `slab_accept.c` | 五项指标驱动：`g1`（1 亿次近满唯一性 + 1000 万宽松 + 两态差分模型 + 16 线程并发 oracle）、`lat`（两态各 200 万次 rdtsc 逐样本分位 + P99−P50 抖动比 + clock_gettime 旁证）、`util`（95% 常驻搅动 2000 万次 + 100% 密转 500 万次的已用字节/总字节采样）、`all`（复跑用）；支持 `--json` |
| `aggregate.py` | 合并三份模式 JSON，按题面阈值独立判定 G1–G5，写 `slab_metrics.json` 与 `SLAB_ACCEPTANCE.md`；报告数字与 JSON/日志同源 |
| `run_acceptance.sh` | 上述全部步骤的一键脚本 |
| `repro_legacy.c` | 配合 `-Ibuggy/legacy` 编译的基线边界复现驱动（普通/ASan 两用，`__SANITIZE_ADDRESS__` 切换缓冲大小） |
| `repro_legacy_race.c` | 基线无同步 `used` 读改写的 TSan 并发竞争复现 + 跨线程同指针统计 |
| `buggy/legacy/slab.h`、`buggy/legacy/slab.c` | 从基线 commit `c04d9ca` 原样提取的 slab 源码，仅作负对照，不参与正式构建 |

## 测量口径要点（与题面最后一句逐条对应）

- **重复（G1）**：把池压到 99.99% 占用（65528/65536 槽长期持有）后，
  用无间隔紧循环把分配间隔压到纳秒级（比题面“微秒级”更严），连续
  1 亿次成功分配；驱动用占用表 + 魔数校验双保险检测同块双发/覆盖。
  并发面另由 16 线程 × 100 万次、原子 owner 判重覆盖。
- **延迟（G2）**：从逐次样本的分位读，不用批量均值替代；rdtsc 两侧
  栅栏紧贴 `slab_get`，TSC 频率由 `CLOCK_MONOTONIC` 睡眠标定；
  宽松与近满两态都判 P99 ≤ 40 ns。
- **利用率（G3）**：与延迟分属不同进程，公式固定为
  `slab_used() 已用字节 / cap 总字节`，在 95% 常驻与 100% 密转两相位
  周期采样取均值/最小值；另报切片效率与进程 RSS 作旁证。
- **抖动（G4）**：`J(state)=P99(state)−P50(state)` 分位差，
  闸门 `J(near-full) ≤ 2·J(loose)`；同时给出 P99−P1、P99 两态位移。
- **一致性（G5）**：修复后分配路径 O(1) 且与占用率无关；两态分别跑
  与侵入式 LIFO 链同构的软件模型逐拍比对，槽号零偏差（含池空 NULL 路径）。

## 手动构建

```bash
# 正式压测（三个模式）
gcc -std=c11 -O3 -Wall -Wextra -Iinclude \
    acceptance/slab_accept.c src/slab.c -lpthread -lm -o /tmp/slab_accept
/tmp/slab_accept g1  --json /tmp/slab_g1.json
/tmp/slab_accept lat --json /tmp/slab_lat.json
/tmp/slab_accept util --json /tmp/slab_util.json

# 基线负对照
gcc -std=c11 -O2 -Iacceptance/buggy/legacy \
    acceptance/repro_legacy.c acceptance/buggy/legacy/slab.c -o /tmp/repro_legacy
/tmp/repro_legacy
gcc -std=c11 -O1 -g -fsanitize=address,undefined -Iacceptance/buggy/legacy \
    acceptance/repro_legacy.c acceptance/buggy/legacy/slab.c -o /tmp/repro_legacy_asan
/tmp/repro_legacy_asan

# 仓库回归
make MODE=asan build/asan/test_slab && ./build/asan/test_slab
make MODE=tsan build/tsan/test_slab && setarch x86_64 -R ./build/tsan/test_slab
```
