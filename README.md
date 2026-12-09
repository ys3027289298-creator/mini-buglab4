# mini-buglab4

系统与存储核心组件，缺陷在运行时暴露。

```
make MODE=asan run
make MODE=tsan run
```

## tpool 线程池接单准入（本次修复）

`include/tpool.h` / `src/tpool.c` 是服务端任务分发路径上的线程池记账组件。
原实现的 `tp_submit` 只判断 `workers <= 0`，每次提交都同时累加
`tasks` 与 `busy` 并返回“接单成功”，于是四线程池连续接二十单时
返回成功 20、`busy=20`，上层按接单成功数估出的并行度是实际线程数的五倍，
排队数与接单数之和也对不上总提交数。

修复后的口径（所有计数在同一把互斥锁内更新，支持多线程并发调用）：

- `workers`（W）是线程数即槽位容量，`busy`（B）是当前占用槽位的订单数，恒有 `B <= W`。
- `tp_submit` 返回 `1` 表示存在空闲槽位、订单立即接单（`busy`、`accepted` 各加一）；
  返回 `0` 表示槽位已满，订单进入内联 FIFO 环形队列（`queued` 加一），本次不算接单成功。
- `tp_done` 完成一个在跑订单（`busy` 减一、`completed` 加一），并把队首订单
  提升到空出的槽位（`queued` 减一，`busy`、`accepted` 各加一），空出的位置立即接新单。
- 任何时刻成立：`总提交 tasks(S) = 累计接单 accepted(A) + 排队 queued(Q)`，
  `A = busy(B) + completed(C)`。
- 单池内联队列容量 `TPQ_CAP=65536`，覆盖题面一万单突发（最大排队 9996），
  热路径无堆分配；`tp_snapshot` 提供加锁一致快照供接口层落库。

### 八项指标验收

```
./acceptance/run_acceptance.sh
```

脚本依次执行：`-O2` 全量验收（W=4..64 每一档、N=1..10000 每一档、
200 万步随机差分模型、16+8 线程并发压力、单次接单 30ns 硬闸门，
产出 `artifacts/reports/tpool_metrics.json`）、第二次复跑、`-O0` 全量、
ASan+UBSan 快速、TSan 快速（本机 WSL2 新内核需要 `setarch -R`，脚本与
Makefile 的 tsan 运行已自动包装）、仓库 `tests/test_tpool.c` 的
ASan/TSan 结果，以及 c04d9ca 原始缺陷桩的事故复现。任一环节失败脚本退出码非零。

单独运行仓库测试：

```
make MODE=asan build/asan/test_tpool && ./build/asan/test_tpool
make MODE=tsan build/tsan/test_tpool && setarch -R ./build/tsan/test_tpool
```

### 服务端 / SQLite 线程表 / 前端面板

`server/` 是该组件在服务端分发路径上的完整参考接线，直接链接同一份
`src/tpool.c`（单一事实来源）：

- `server/tpool_server.c`：HTTP/1.1 接口 + SQLite，注册 `dispatch-4`、
  `dispatch-16`、`dispatch-64` 三个池；每次接单/完成驱动 `tp_submit`/`tp_done`，
  计数写入 `thread_pool` 线程表，每条订单写入 `accept_record` 接单记录表。
- `server/static/index.html`：中文监控面板，按接口显示每个池的累计接单、
  总提交、在跑、排队、完成、槽位占用条、记账恒等式与最近接单记录，每秒刷新，
  支持明暗主题与接单/突发/完成操作。

```
server/run.sh 18091          # 构建并启动，浏览器打开 http://127.0.0.1:18091/
server/smoke.sh              # 端到端冒烟：接口 + SQLite 核对 + 页面可取
```

接口：`GET /api/pools`、`GET /api/records?limit=30`、
`POST /api/pools/<name>/submit`（体 `{"n":20}`）、
`POST /api/pools/<name>/done`（体 `{"n":1}`）。
