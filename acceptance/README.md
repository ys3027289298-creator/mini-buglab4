# bloomring 五项验收套件

针对任务书五条硬指标（36 万键：FPR ≤ 1%、位图 ≤ 1 MiB、插入 ≤ 80 ns、
查询 ≤ 60 ns、同批键两遍 FPR 偏差 ≤ 0.2 pp）的可复跑验收，
配套根因复现与 sanitizer 验证。

## 一键运行

```bash
bash acceptance/run_acceptance.sh    # 退出码 0 = 全部通过
# 或在仓库根目录：
make bloom-accept
```

脚本依次执行：

1. 打印环境（gcc/内核/CPU/commit）；
2. 以 `-O3 -flto -Wall -Wextra` 构建 `bloom_accept`；
3. 运行五项闸门，产出 `artifacts/reports/bloom_metrics.json` 与
   `bloom_acceptance.log`（任一闸门 FAIL 则脚本最终退出 1）；
4. 第二次整进程复跑，交叉验证计时稳定性；
5. 用 `buggy/legacy/` 中 **git HEAD 原样的基线 bloomring** 跑 36 万压测
   （基线 BBITS=256，FPR≈100%，作为“修复前不可用”的负对照）；
6. 用 ASan+UBSan 构建 `repro_oob.c`，验证“无界位偏移”缺陷类被立即捕获；
7. 经仓库 Makefile 以 `MODE=asan` 构建并运行强化后的 `tests/test_bloomring.c`
   （要求零 sanitizer 诊断、测试自身退出 0）；
8. 经 Makefile 以 `MODE=tsan` 构建运行同一测试（本机 6.18 内核下自动加
   `setarch x86_64 -R`；要求零 TSan 告警）；
9. 用 `python3 -I` 汇总 JSON 中五个闸门。

完整结果与分析见 [`../artifacts/reports/BLOOM_ACCEPTANCE.md`](../artifacts/reports/BLOOM_ACCEPTANCE.md)。

## 文件说明

| 文件 | 作用 |
|------|------|
| `bloom_accept.c` | 五项指标压测驱动：两遍 FPR + 位图 memcmp（G1/G5）、内存口径（G2）、11 轮批量计时中位（G3/G4）、FPR-理论曲线对照、随机唯一键稳健性；输出人类可读报告与 `--json` 机器结果；五项全过退出 0 |
| `repro_legacy_stress.c` | 以任务口径压测基线组件（配合 `-Ibuggy/legacy` 与 `buggy/legacy/bloomring.c` 编译） |
| `repro_oob.c` | 刻意保留“位偏移不按位图长度归约”的缺陷模式；ASan/UBSan 下应报 `stack-buffer-overflow` / `index ... out of bounds` 并中止 |
| `run_acceptance.sh` | 上述全部步骤的一键脚本 |
| `buggy/legacy/bloomring.h`、`buggy/legacy/bloomring.c` | 从基线 commit `c04d9ca` 原样提取的 bloomring 源码，仅作负对照，不参与正式构建 |

## 测量口径要点

- 插入键 `0..359999`；FPR 探测键从 `1<<20` 起（与插入域严格不相交），
  每遍 2,000,000 个；两遍使用同一批键与同一批探测键。
- 计时用 `CLOCK_MONOTONIC_RAW` 包裹整批操作，`ns/op = 批耗时/操作数`，
  2 轮预热 + 11 轮取中位数；插入每轮在计时区外清空位图。
- G4 以**已插入键**（k 位全 1 的完整路径）为最重保守口径；另报不存在键
  的早退出路径。
- G5 偏差 = `|FPR_run1 − FPR_run2| × 100`（百分点）；确定性实现下为 0，
  且两张位图 `memcmp` 相同。
- FPR 与内存分属不同测量阶段、不同过滤器实例，分别记录。

## 手动构建

```bash
# 正式压测
gcc -std=c11 -D_POSIX_C_SOURCE=200809L -O3 -flto -Wall -Wextra -Iinclude \
    acceptance/bloom_accept.c src/bloomring.c -lm -o /tmp/bloom_accept
/tmp/bloom_accept --json /tmp/bloom_metrics.json

# 基线负对照
gcc -std=c11 -O2 -Iacceptance/buggy/legacy \
    acceptance/repro_legacy_stress.c acceptance/buggy/legacy/bloomring.c -o /tmp/legacy
/tmp/legacy

# 越界缺陷复现（预期 sanitizer 中止）
gcc -std=c11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    acceptance/repro_oob.c -o /tmp/repro_oob_asan
/tmp/repro_oob_asan
```
