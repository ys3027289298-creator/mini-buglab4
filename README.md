# mini-buglab4

系统与存储核心组件，缺陷在运行时暴露。

```
make MODE=asan run
make MODE=tsan run
```

## logrot 日志轮转（本次修复）

`include/logrot.h` / `src/logrot.c` 修复了“单次写入超过段上限只滚一次、
超出字节被清零丢弃”的缺陷：`rot_write` 现在按段容量循环切分，滚够次数，
滚动后新段从 0 开始，且 `gen * limit + bytes` 恒等于累计写入量。

验收测试 `tests/test_logrot.c` 含独立参考切段模型与逐段台账核对，覆盖：

- 350B/上限100 现场复现：滚 3 次、三段 100B + 当前段 50B、总量 350；
- 写入后当前段 ≤ 上限；滚动次数与超出量一致；新段余数正确；段总量 == 写入总量；
- 连续 10000 次写入（随机 1..997B 与 1B 两种）后总量对账；
- 单次写入量 1B..1MiB 共 163 个档位；上限 100B..1GiB 共 45 个档位
  （含端点与边界邻值，每档 5 组工况）；
- 20 万次 1..350B 混合压测 + 3000 组随机上限/序列差分（固定种子可复现）。

```
make MODE=asan build/asan/test_logrot && ./build/asan/test_logrot
make bench-logrot          # -O2 滚动延迟闸门：单次滚动 <= 80ns（实测约 2~5ns）
```

说明：在 WSL2 新内核（6.18）上 TSan 可能报
`unexpected memory mapping`，这是 TSan 与 ASLR 的环境问题，与代码无关；
用 `setarch "$(uname -m)" -R ./build/tsan/test_logrot` 关闭 ASLR 即可运行。
