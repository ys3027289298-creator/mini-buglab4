# 验收说明

`acceptance/` 是 falshare 计数器修复的验收材料。验收脚本：

```
./acceptance/run_acceptance.sh
```

默认把日志、基准 JSON 写到 `artifacts/reports/`。任何一项失败退出码非零。

## 运行时缺陷

`src/falshare.c` 原实现（c04d9ca）把四个 `long` 计数器放在同一个结构体里：

```c
typedef struct { long a; long b; long c; long d; } cnt_t;   /* 32 字节 */
```

四个线程各写其中一个。x86-64 上一条缓存行 64 字节，四个计数器都落在同一行。
每次写入让其他核心整行失效，下一轮读写要跨核取回整行。计数结果仍然正确
（每个槽位只被一个线程写），但写吞吐从 ~1 ns/次 跌到 ~5.5 ns/次，线程越多越
明显：同一次数下四线程比单线程慢约 3～5 倍（本机 WSL2 实测，
见 `make bench` 的 `packed_vs_aligned` 与 `acceptance/repro_legacy.c`）。

服务端统计路径每个请求都要加计数；这条路上出现伪共享时单机吞吐直接下降一个数量级。

## 修复

- 每个计数器独占一条缓存行：`cnt_slot_t { _Alignas(64) long v; char pad[56]; }`，
  `cnt_t` 是 64 个槽位的数组，相邻槽位地址差恰为 64 字节。
- `cnt_t` 对象本身 `_Alignas(64)`；需要堆分配时用 `cnt_new()`（`posix_memalign`），
  普通 `malloc` 只保证 16 字节对齐，不能用来分配 `cnt_t`。
- 下标越界（`<0` 或 `>= 64`）是空操作，不再像原实现那样把任意高位下标落进 `d` 槽。

## 八项判据与对应检查

| 判据 | 检查位置 |
| --- | --- |
| 四线程耗时 ≤ 单线程四倍 | `tests/test_falshare.c` 第 1 项；`bench/falshare_bench.c` |
| 每个计数器的值与线程加的次相符 | `tests/test_falshare.c` 第 2 项 |
| 四个计数器地址不在同一缓存行 | `tests/test_falshare.c` 第 3 项；`acceptance/repro_shared_line.c` |
| 单次加 ≤ 5 ns | `tests/test_falshare.c` 第 4 项；`bench` 的 `ns_per_inc` |
| 四线程各加 10M 之后总数正确 | `tests/test_falshare.c` 第 5 项 |
| 线程数 2..64 每档满足前三项 | `tests/test_falshare.c` 第 6 项；`bench` 的 `tiers` |
| 按缓存行对齐后耗时 ≤ 三倍 | `tests/test_falshare.c` 第 7 项 |
| 同一缓存行上放多个计数器时耗时明显上升 | `tests/test_falshare.c` 第 8 项；`bench` 的 `packed_vs_aligned` |

## 时间判据为什么分开测

`make MODE=asan run` 与 `make MODE=tsan run` 的插桩本身是几倍开销，纳秒级读数没
有意义。插桩构建只校验计数与布局（与时间无关的判据），时间项打印为 `SKIP`。
时间判据在 `make bench`（`-O2`、无插桩）里执行。

## 缺陷对照

- `acceptance/buggy/legacy/falshare.c`：原样保留的 c04d9ca 实现。
  `acceptance/repro_legacy.c` 用它跑同一次数，必须被判为“四线程远超四倍”。
- `acceptance/buggy/legacy/shared_line.c`：容器 64 字节对齐、但四个计数器仍在同
  一条缓存行。它证明判据看的是“地址是否同行”，而不是“结构体在不在对齐边界上”。

这两个程序在脚本里被要求“失败”：脚本判断的是“判据能不能抓住”，而不是它们
各自返回 0。若它们返回 0，说明验收判据失灵，脚本报 `ACCEPTANCE: FAIL`。

## 服务端接线

`server/falshare_server.c` 起 W 个工作线程，线程 w 只写 `cnt_t.slot[w]`。
每个请求投递 n 次给每个线程，线程在自己的缓存行上累加，并按线程把累计值
upsert 到 SQLite 的 `counter_thread` 表；汇总线程每秒往 `counter_log` 写一条快照。
`server/static/index.html` 按接口显示每个线程加了多少。端到端核对：

```
server/smoke.sh
```

## 复跑建议

- 纳秒级判据依赖机器负载，建议空载跑。基准取三轮最小值。
- 核心数少于线程数时（例如 16 核跑 64 线程），档位时间用各线程 CPU 时间之和
  与单线程同量比较，避免把分时排队算到伪共享账上。
- 在 WSL2 上 TSan 偶尔因地址空间随机化起不来，脚本与 Makefile 已用 `setarch -R` 包装。
