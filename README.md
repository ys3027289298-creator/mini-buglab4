# mini-buglab4

系统与存储核心组件，缺陷在运行时暴露。

```
make MODE=asan run
make MODE=tsan run
```

## bloomring（布隆过滤器）36 万键五项验收

`bloomring` 已按任务五条硬指标重写（`include/bloomring.h`、`src/bloomring.c`）：
位图 `m=2^22 bit = 512 KiB`（≤ 1 MiB）、`k=8`、splitmix64 双哈希 +
掩码归约（索引在构造上不可能越界）、固定种子保证同批键两遍位图逐位一致。
36 万键实测 FPR ≈ **0.366%**（门槛 1%），插入 ≈ **5.4 ns**（门槛 80 ns），
查询 ≈ **5.8 ns**（门槛 60 ns），两遍偏差 **0.000 pp**（门槛 0.2 pp）；
`-O0` 下也仅约 13.5 ns / 11.9 ns。

一键复跑五项闸门 + 基线负对照 + ASan/UBSan/TSan 验证：

```
bash acceptance/run_acceptance.sh   # 或 make bloom-accept；退出码 0 = 全过
```

报告与原始数据：`artifacts/reports/BLOOM_ACCEPTANCE.md`、
`artifacts/reports/bloom_metrics.json`；套件说明见 `acceptance/README.md`。

> 说明：仓库中其余 19 个组件仍保留各自的运行时缺陷（属于同 lab 的其他任务），
> `make run` 下 lockfree/numaaff/pagecache/slab/timerwheel 等在 sanitizer
> 模式会报错或中止，与 bloomring 无关。
