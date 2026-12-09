# mini-buglab4

系统与存储核心组件，缺陷在运行时暴露。

```
make MODE=asan run
make MODE=tsan run
```

## lockfree（无锁栈）修复记录

本任务（UID `reczz28jSrwvbmwC`）负责的模块是 **`lockfree` 无锁栈**
（`include/lockfree.h`、`src/lockfree.c`、`tests/test_lockfree.c`），
任务登记口径为 `mini-buglab4/lockfree`。其余 19 个组件保持基线 `c04d9ca` 原样。

### 基线缺陷（`c04d9ca`）

`lf_push` 没有满判断：

```c
int t = s->top;
s->v[t] = x;        /* top 越过 LF=8 后写到 v[] 之外 */
s->top = t + 1;
```

压 20 次后 `top == 20`，而 `v` 只有 8 个位置。`lf_pop` 从 `v[top-1]` 取，
所以第 9..20 次压覆盖的是相邻栈内存，随后取回的元素约一半不是自己压进去
的。基线证据（`acceptance/buggy/legacy/` 原样提取）：

```
LEGACY_DEFECT_CONFIRMED: top=20 capacity=8      # 普通运行（确定性）
AddressSanitizer: stack-buffer-overflow          # ASan：lockfree_impl.c:6 in lf_push
repro: of 20 pushes accepted=20 top=20 (capacity 8)
repro: popped=20 wrong=9                         # 同一驱动，取回错值 9 个
```

### 修复后的实现

固定节点池的 Treiber 栈，容量在初始化时确定（8..4096），每个栈独立分配
`cap` 个节点：

- **push**：先从空闲链取一个节点，再原子预占深度名额；任一失败即返回 0，
  不写任何槽。负载在节点发布前写好，`release` CAS 挂上栈顶。
- **pop**：原子摘下栈顶（独占节点），先读回负载再归还空闲链，最后释放
  深度名额；空栈返回 0 且不写 `*out`。
- 栈头与空闲链都是 64 位编码（低 16 位下标 +1，高 48 位版本号），每次
  成功 CAS 版本号 +1，同一头值 2^48 次操作内不重现，ABA 在构造上排除。
- 全程只有原子 CAS/读改写，没有锁；`top` 是原子的 `lf_depth()`，恒在
  `[0, cap]`，就是前端按接口展示的每个栈的深度。

函数级 API 保持兼容：`lf_init/lf_push/lf_pop` 签名不变，`LF` 仍为默认容量
（8），旧调用方无需改代码；新增 `lf_init_cap/lf_destroy/lf_depth/lf_capacity`。
`lf_t` 内部由"固定数组 + top"改为"节点池 + 原子头"，直接读 `s.top` 的代码
请改用 `lf_depth(&s)`（`tests/test_lockfree.c` 已同步）。

### 六条硬指标（一键验收，全部同时成立）

```
bash acceptance/run_acceptance.sh    # 退出码 0 = 全过；或 make lockfree-accept
```

本机（WSL2 6.18 / 16 逻辑核，gcc 13.3，-O2）2026-12-10 一轮：

| 闸门 | 口径 | 实测 | 阈值 | 结果 |
|---|---|---|---|---|
| G1 满后压失败 | 每档容量压满 `cap` 次后连续 16 次压全部返回 0 | 失败 100% | 必须失败 | PASS |
| G2 压取值一致 | 每档容量压满后逐个取出，值严格倒序对上 | 错值 0 | 错值=0 | PASS |
| G3 取空失败 | 空栈 `lf_pop` 返回 0 且 `*out` 原样不动 | 全部保持哨兵值 | 必须失败 | PASS |
| G4 top ≤ 容量 | 每次压/取后 `lf_depth() ∈ [0, cap]` | 越界 0 | 越界=0 | PASS |
| G5 延迟 ≤ 25 ns | 容量 8 / 4096 各 200 万次逐样本 rdtsc P99（压、取分开计） | 压/取 P99 均 **19.74 ns**（P50 10.0） | ≤ 25 ns | PASS |
| G6 百万次无越界 | 容量 8 / 4096 各 50 万次压取（合计 100 万），影子栈逐拍差分；ASan+UBSan 复跑 | 错配 0、深度越界 0、ASan 零诊断 | 越界=0 | PASS |
| G7 容量 8..4096 全档 | 8/16/…/4096 共 10 档，每档跑 G1–G4 + 满后取一次是最后压入值 | 全部通过 | 全部满足 | PASS |

G5 用逐样本分位而不是批量均值；本机 TSC 标定约 0.263 ns/tick，P50 = 10 ns
即 38 个 tick。JSON 里的 `max`/`mean` 会包含 WSL2 宿主机抢占出去的样本
（单次可达毫秒级，与栈实现无关），判定只看逐样本 P99。100 万次压取与容量扫描在 `acceptance/lockfree_accept.c`
（`lat` / `soak` 两个子命令），仓库内一致性测试在 `tests/test_lockfree.c`
（`make MODE=asan run` / `make MODE=tsan run` 会收录）。

### 交付文件

| 文件 | 作用 |
|---|---|
| `include/lockfree.h`、`src/lockfree.c` | 修复后的无锁栈 |
| `tests/test_lockfree.c` | 仓库内一致性测试：容量 8..4096 每档边界/严格 LIFO，8 线程 40 万次并发压取 |
| `acceptance/lockfree_accept.c` | `lat`（P99 ≤ 25 ns，容量 8/4096 各 200 万次）、`soak`（百万次压取 + 边界序列 + 影子栈差分） |
| `acceptance/repro_lockfree.c` | 同一复现驱动，可分别链接修复前/修复后实现做正负对照 |
| `acceptance/repro_legacy.c` | 基线确定性复现（压 20 次 top=20）与 ASan 越界写捕获 |
| `acceptance/buggy/legacy/` | 从 `c04d9ca` 原样提取的基线实现，仅作负对照 |
| `acceptance/run_acceptance.sh` | 一键验收脚本 |
| `artifacts/reports/` | 原始 JSON 与执行日志（脚本生成，报告数字全部来自这里） |

> 其余 19 个组件仍保留各自的运行时缺陷（属于同 lab 的其他任务），
> 与本模块无关。
