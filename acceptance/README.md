# refcount2 验收套件

对应任务书八条验收（引用计数服务端回收路径：计数表 / 接口展示 / 定时批回收
场景下的原语正确性）。一键运行：

```bash
make refcount-accept        # 等价于 bash acceptance/run_acceptance.sh
# 或直接：
bash acceptance/run_acceptance.sh
```

退出码 0 表示固定闸门全部通过；日志与 JSON 证据写入
`artifacts/reports/`。

## 闸门与八条验收的对应

| 闸门 | 验收条款 | 驱动中的做法 |
|---|---|---|
| G1–G3 | 归零只回收一次；零后不能再减；计数恒 ≥0 | 完整生命周期 + 10 万次重复 `rc_put` barrage，每次断言返回值、`rc_count`、回收次数 |
| G4 | 回收之后的块不再被访问 | `rc_t` 内嵌堆块，`destroy` 内 `memset` 毒化并 `free`；4096（驱动全量 2048）块走完回收；ASan/UBSan 构建复跑驱动与仓库用例看守库自身 |
| G5 | 加/减各不超过 20 ns | `-O3` 库与驱动分开编译（真实外部调用、无 LTO），计时前按 `/proc/stat` 采样把线程绑到最空闲核，11 轮 × 200 万次 `clock_gettime` 批测均值（含预热），闸门取中位数 ≤ 20 ns；附 rdtsc 逐调用样本 |
| G6 | 连续十万次加与减后计数为零 | 10 万次 `get/put` 配对（净额归零）后释放初始引用；另跑 10 万 get + 10 万 put + 初始引用释放到 0 |
| G7 | 1→1,000,000 每一档满足前三条 | 逐档 `get` 上行、逐档 `put` 下行，每档校验返回值与计数；归零后再做 1000 次拒绝检查 |
| G8 | 两线程同时减只回收一次 | 2 线程 ×2000 轮（rc=2 合法配对与 rc=1 含一次多余释放两种）、8 线程 ×500 轮、双常驻线程双屏障竞态放大 2 万轮 ×2 变体；每轮断言恰好一次 `DESTROY` |

驱动支持 `all`（默认）/ `correct`（跳过计时）/ `bench`（仅计时）、
`--quick`（sanitizer 复跑用小规模）、`--race-rounds N`、`--json path`。
sanitizer 构建下 G5 自动 SKIP（插桩计时无意义），其余闸门照常。

## 仓库回归用例

`tests/test_refcount2.c` 是断言式回归（20778 项检查，失败返回 1），
覆盖同样的条款并包含 8 线程 ×2 万配对压力与 4096 堆块释放路径：

```bash
make MODE=asan build/asan/test_refcount2 && ./build/asan/test_refcount2
make MODE=tsan build/tsan/test_refcount2   # WSL2 下：
setarch x86_64 -R ./build/tsan/test_refcount2
```

`run_acceptance.sh` 第 6/7 段自动完成上述 Makefile ASan+UBSan / TSan
验证并检查日志中零诊断、零竞争告警。

## 基线负对照（`buggy/legacy/`）

`buggy/legacy/refcount2.{h,c}` 是基线提交 `c04d9ca` 的原样副本，
不参与修复后的构建，仅用于复现缺陷、证明验收有效：

- `repro_legacy.c`：单线程确定性复现“零后再减 → `rc=-1`”，
  输出 `LEGACY_DEFECT_CONFIRMED`；
- `repro_legacy_race.c`：屏障对齐的双线程同时减，TSan 稳定报告
  `refcount2.c:6 in rc_put` 的数据竞争，并可观察到
  `LEGACY_DOUBLE_RECLAIM_CONFIRMED`（4000 轮中约 1 轮双重回收，
  与题面“稀有但压测必现”的描述一致）；回调内 `free` 载荷时
  ASan 还可捕获 double-free。

## 修复要点

- `rc.rc` 改为 `_Atomic int`；`rc_get` 为单条原子 RMW；
- `rc_put` 用“`rc>0` 才 CAS 减一”的重试循环：CAS 成功且旧值为 1
  的唯一线程调用一次 `destroy`；`rc==0` 直接返回
  `RC_PUT_REJECT(-1)`，不写计数、不触发回调；
- 回调前快照 `destroy` 指针，回调返回后立即返回，不再触碰对象。

返回值约定：`RC_PUT_ALIVE(0)` / `RC_PUT_DESTROY(1)` /
`RC_PUT_REJECT(-1)`。原有 `rc_init/rc_get/rc_put` 签名与
`rc_t.rc`、`rc_t.destroy` 字段名保持不变。
