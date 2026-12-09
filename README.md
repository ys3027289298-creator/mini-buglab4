# mini-buglab4

系统与存储核心组件，缺陷在运行时暴露。

```
make MODE=asan run
make MODE=tsan run
make bench          # falshare 性能基准（-O2，无插桩）
```

## falshare：每线程计数器伪共享（本次修复）

四个线程各写一个计数器，计数结果对得上，耗时却差一个数量级：原实现把四个
`long` 放在同一个结构体里（`typedef struct { long a,b,c,d; } cnt_t;`，32 字节），
四个计数器都落在同一条 64 字节缓存行上。每次加一都会让其他核心上的整行副本
失效，下一次读再跨核取回——这是伪共享。本机量到四线程各加两千万次时：

| 布局 | 四线程耗时 vs 单线程 | 说明 |
| --- | --- | --- |
| 四个计数器同行（原实现） | 约 3～5 倍（见 `make bench` 的同行对照） | 线程越多越慢 |
| 每个计数器独占缓存行（现实现） | 约 1.1～1.4 倍 | 接近线性扩展 |

修复要点：`cnt_t` 改为 64 个槽位的数组，每槽 `_Alignas(64)` 并在 `long` 后填充
到整行，相邻槽位地址差恰为 64 字节；对象本身按 64 字节对齐，堆分配用
`cnt_new()`（`posix_memalign`），不能用普通 `malloc`（只保证 16 字节对齐）。
下标越界（`<0` 或 `>= 64`）是空操作，不再把任意高位下标写进某个槽位。

八项判据（四线程 ≤ 单线程四倍、计数与次数相符、计数器不同行、单次加 ≤ 5 ns、
四线程各加一千万次总数正确、线程数 2..64 每档成立、对齐后 ≤ 三倍、同行时明显
上升）由 `tests/test_falshare.c` 逐条打印：

```
make bench                              # 时间判据：-O2 无插桩，八项全判
make MODE=asan build/asan/test_falshare && ./build/asan/test_falshare
make MODE=tsan build/tsan/test_falshare && ./build/tsan/test_falshare   # WSL2 已自动 setarch -R
```

插桩构建（ASan/TSan）本身是几倍开销，纳秒级读数无意义，因此只校验计数与布局，
时间项标 `SKIP`；时间判据在 `make bench` 里执行。

完整验收（-O2 / ASan / TSan / 原始缺陷复现 / 同行对照，日志落
`artifacts/reports/`）：

```
./acceptance/run_acceptance.sh
```

详见 [`acceptance/README.md`](acceptance/README.md)。

### 服务端与前端

`server/` 把该计数器接到统计路径：W 个工作线程各自在自己的缓存行上累加，
按线程把累计值写入 SQLite 的 `counter_thread` 表，汇总线程每秒往 `counter_log`
写快照；`server/static/index.html` 按接口显示每个线程加了多少。

```
server/run.sh 18092 4        # 构建并启动，浏览器打开 http://127.0.0.1:18092/
server/smoke.sh              # 端到端冒烟：接口 + 数据库核对
```

接口：`GET /api/counters`、`POST /api/incr`（体 `{"n":1000000}`，给每个线程各加
n 次）、`GET /api/counter_log?limit=50`。
