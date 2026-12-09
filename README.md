# mini-buglab4

系统与存储核心组件，缺陷在运行时暴露。

```
make MODE=asan run
make MODE=tsan run
```

## timerwheel（八槽时间轮，n=13 丢失）

原实现只有 8 个槽且 `tw_add` 不取模，`n>8` 时越界写、计数永久丢失。
已重构为基 8 多层级联时间轮（11 层 × 8 槽，覆盖全部 int 格数），
保持 `tw_init/tw_add/tw_tick` 接口与 `TWHEEL=8` 不变。

五项硬指标一键验收（任意格数到期 / 1M 常驻 ≤4MiB / 挂载 P99 ≤100ns /
到期 P99 ≤5µs / 八格内外准确度一致）：

```
./acceptance/run_acceptance.sh
```

结果写入 `artifacts/reports/timerwheel_metrics.json`，
完整说明与实测数字见 `artifacts/timerwheel_report.md`。
仓库内快速回归：`make MODE=asan build/asan/test_timerwheel_check && ./build/asan/test_timerwheel_check`。
