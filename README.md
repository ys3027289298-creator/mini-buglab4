# mini-buglab4

系统与存储核心组件，缺陷在运行时暴露。

```
make MODE=asan run
make MODE=tsan run
```

本任务（UID `reczz28jHitUyv6e`）负责的模块是 **`slab` 定长对象池**
（`include/slab.h`、`src/slab.c`、`tests/test_slab.c`），任务登记口径为
`mini-buglab4/slab`。其余 19 个组件保持基线 `c04d9ca` 原样，不在本次交付范围内。

## slab：同一块被返回两次 / 接近满时复现

基线 `src/slab.c` 的满判断写成 `if (s->used > s->cap)`（正确应为
`used + obj > cap`）：`used` 按 `obj` 递增，边界处 `used == cap` 时仍返回
`mem + used`（池外一个对象）；同时池没有归还/所有权跟踪，`used` 的读-改-写
无同步，多使用者在微秒级紧间隔、池接近满时可能拿到同一块并互相覆盖。
基线复现证据见 `acceptance/buggy/legacy/` 与 `artifacts/reports/repro_*.log`。

修复保持原 API（`slab_init/slab_get/slab_used` 与 `slab_t` 前四个字段
`mem/cap/obj/used`）兼容，并重做为：

- `nslots = cap / obj` 硬切槽，边界由槽位数封闭，池空才返回 `NULL`；
- 侵入式 LIFO 空闲链（复用块首字，无逐对象标记、无额外堆分配），
  新增 `slab_put` 归还（含范围/对齐校验），块可无限复用；
- get/put/used 全部在同一把 `pthread_mutex_t` 临界区内完成，
  O(1)、无扫描，宽松与接近满走同一条路径。

## 五条硬指标（一键验收，全部同时成立）

```
bash acceptance/run_acceptance.sh     # 退出码 0 = 五闸门 + ASan/TSan 全过
# 或 make slab-accept
```

机器结果 `artifacts/reports/slab_metrics.json`，逐条报告（含日志行号取证）
`artifacts/reports/SLAB_ACCEPTANCE.md`，套件说明见 `acceptance/README.md`。
本机（AMD Ryzen 7 9700X / WSL2 6.18，gcc 13.3，-O3）2026-12-09 正式一轮：

| 闸门 | 口径 | 实测 | 阈值 | 结果 |
|---|---|---|---|---|
| G1 一亿次无同块双发 | 99.99% 占用（65528/65536 常驻）紧循环 1 亿次 + 1000 万宽松 + 两态各 200 万步差分模型 + 16 线程×100 万并发 | 100,000,000 次分配重复 **0**、空取 0、坏指针 0、魔数不一致 0；线程 1600 万次重复 0；模型偏差 0/0 | 重复=0 | PASS |
| G2 分配 P99 | 每态 200 万次 rdtsc 逐样本分位（独立 `lat` 进程） | 宽松 **21.39 ns**、近满 **21.39 ns**（P50 10.69） | ≤ 40 ns | PASS |
| G3 内存利用率 | `slab_used() 已用字节 / cap 总字节`（独立 `util` 进程） | 1 MiB/64 B：切片效率 1.0000；95% 常驻相位均值/最低 **0.949951**；100% 密转 **1.0000** | ≥ 0.90 | PASS |
| G4 近满抖动≤2×基线 | `J=P99−P50` 分位差，两态同口径 | J_loose=10.69 ns，J_full=10.69 ns，比值 **1.000** | ratio ≤ 2.0 | PASS |
| G5 两态行为一致 | 同一 LIFO 模型逐拍差分 + 两态分位对照 | 宽松/近满偏差均为 **0**（各 200 万步）；P99 比 1.000 | 偏差=0 | PASS |

第二次整进程复跑（`artifacts/reports/slab_acceptance_run2.log`）G2 P99
为 32.19 ns、G4 比值仍为 1.000，五闸门全部 PASS。

Sanitizer 证据：强化后的 `tests/test_slab.c`（边界/非整除 cap/LIFO 复用/
两态随机差分/8 线程 160 万次独占 oracle）在 `make MODE=asan`（ASan+UBSan）
与 `make MODE=tsan`（TSan，`setarch x86_64 -R`）下均零诊断、退出 0
（`artifacts/reports/test_slab_asan.log`、`test_slab_tsan.log`）。
基线负对照：原样基线 slab 普通运行确定性打印
`LEGACY_DEFECT_CONFIRMED: get#5 ... region+64 ... slab_used=80`；
ASan 分别在 `repro_legacy_asan.log`（heap-buffer-overflow）与
`repro_baseline_test_asan.log`（原始冒烟用例 global-buffer-overflow）捕获；
TSan 在 `repro_legacy_tsan.log` 捕获基线 `slab.c:7/9` 的 data race。

测量纪律：延迟（G2/G4）、利用率（G3）、正确性（G1/G5）由三个独立进程
分别测量、各自出 JSON，聚合器 `acceptance/aggregate.py` 按原始数值独立
复核闸门；报告数字全部由 JSON/日志生成，不手工誊写。
