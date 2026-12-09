# bitmap2 硬指标验收套件

针对任务书每条硬指标的可复跑验收，配套根因复现与 sanitizer 验证。

## 一键运行

```bash
bash acceptance/run_acceptance.sh    # 退出码 0 = 全部通过
# 或在仓库根目录：
make bitmap-accept
```

脚本依次执行：

1. 打印环境（gcc/内核/CPU/commit）；
2. 以 `-O3 -flto -Wall -Wextra` 构建 `bitmap_accept`；
3. 运行全部闸门，产出 `artifacts/reports/bitmap_metrics.json` 与
   `bitmap_acceptance.log`（任一闸门 FAIL 则脚本最终退出 1）；
4. 第二次整进程复跑，交叉验证计时稳定性；
5. 用 `buggy/legacy/` 中 **git HEAD 原样的基线 bitmap2** 复现“释放后重复分配”
   （基线一百次里 35 次拿到重复下标）；
6. 用 TSan 构建 `repro_legacy_race.c`，验证“无同步读-改-写”竞争被立即捕获
   （基线 8 线程并发记到数百次同一位重复分配）；
7. 经仓库 Makefile 以 `MODE=asan` 构建并运行强化后的 `tests/test_bitmap2.c`
   （要求零 sanitizer 诊断、测试自身退出 0）；
8. 经 Makefile 以 `MODE=tsan` 构建运行同一测试（本机 6.18 内核下自动加
   `setarch x86_64 -R`；要求零 TSan 告警）；
9. 用 `python3 -I` 汇总 JSON 闸门。

## 文件说明

| 文件 | 作用 |
|------|------|
| `bitmap_accept.c` | 闸门驱动：并发所有权表（G1/G3/G9）、容量档位扫描（G2/G3/G4/G8）、十万次循环（G7）、批内 TSC 计时（G5/G6）；输出人类可读报告与 `--json` 机器结果；全过退出 0 |
| `repro_legacy.c` | 以任务口径压测基线组件（配合 `-Ibuggy/legacy` 与 `buggy/legacy/bitmap2.c` 编译） |
| `repro_legacy_race.c` | 基线并发竞争复现；TSan 下应报 `data race` |
| `run_acceptance.sh` | 上述全部步骤的一键脚本 |
| `buggy/legacy/bitmap2.h`、`buggy/legacy/bitmap2.c` | 从基线 commit `c04d9ca` 原样提取的 bitmap2 源码，仅作负对照，不参与正式构建 |

## 测量口径要点

- **并发唯一性（G1）**：8 线程各 20 万次 `bbitmap_alloc` + `bbitmap_free`，
  每个取到的下标在存活窗口内先用 `atomic_exchange` 登记所有权；若已有存活
  持有者即判“同一位分配两次”。同一策路分别跑容量 64 与 1,000,000。
- **容量档位（G8）**：64 / 128 / 1000 / 65536 / 1000000，每档验证填满、
  满后返回 -1、释放一半能正好补满、下标在 `[0,cap)`、`occupied==popcount`。
- **计时（G5/G6）**：单线程 pin 到固定核；每次计时点包 256 个同类操作
  （alloc 批次与 free 批次各自独立），样本 = 批周期数 / 256 / TSC 频率，
  稳态占用固定为 50%。**注意**：判定的是**单次分配**与**单次释放**各自
  的延迟，而不是“一次分配+一次释放”的往返；后者天然包含两次原子操作。
- **占用口径（G9）**：`bbitmap_occupied()` 是分配/释放时原子维护的计数，
  `bbitmap_popcount()` 是对位图逐字置一计数的独立统计；两路必须恒相等，
  这正是前端“已用比例 = occupied / capacity”的数据来源。

## 手动构建

```bash
# 正式压测
gcc -std=c11 -O3 -flto -Wall -Wextra -Iinclude \
    acceptance/bitmap_accept.c src/bitmap2.c -lpthread -o /tmp/bitmap_accept
/tmp/bitmap_accept --json /tmp/bitmap_metrics.json

# 基线负对照（单线程）
gcc -std=c11 -O2 -Iacceptance/buggy/legacy \
    acceptance/repro_legacy.c acceptance/buggy/legacy/bitmap2.c -o /tmp/legacy
/tmp/legacy

# 基线并发竞争复现（预期 TSan 中止/告警）
gcc -std=c11 -g -fsanitize=thread -Iacceptance/buggy/legacy \
    acceptance/repro_legacy_race.c acceptance/buggy/legacy/bitmap2.c \
    -lpthread -o /tmp/repro_race
setarch x86_64 -R /tmp/repro_race
```
