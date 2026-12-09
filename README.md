# mini-buglab4

系统与存储核心组件，缺陷在运行时暴露。

```
make MODE=asan run
make MODE=tsan run
```

## refcount2 引用计数（已修复）

`include/refcount2.h` + `src/refcount2.c` 是服务端内存回收路径使用的
引用计数原语。基线实现先做非原子 `rc--` 再判 `==0`，存在题面缺陷：

- 减到零回收一次后再减，计数变成 `-1`，重复释放路径无防护；
- 两个线程同时减时普通 int 的读改写丢失更新，可能双双判零、
  `destroy` 被调用两次（第二次回收时块可能已分给别人）；
- 回调返回后控制流仍可能围绕对象工作。

修复后的不变量：

1. 计数为 C11 原子 `_Atomic int`；`rc_put` 用
   “仅当 `rc>0` 才 CAS 减一”的循环，CAS 成功者中旧值为 1 的线程
   独占 `1->0` 转换，`destroy` 恰好调用一次；
2. 计数已为 0 时 `rc_put` 直接返回 `RC_PUT_REJECT(-1)`，不写计数、
   不触发回收——零之后不能再减；
3. CAS 写入的值恒非负，任意时刻（含并发）计数不小于 0；
4. 调用回调前快照 `destroy` 指针，回调返回后立即返回，不再解引用对象；
5. `rc_get` 为单条 `lock add`，`rc_put` 快路径为一次 `lock cmpxchg`，
   Ryzen 9700X 上批测中位数 get≈4.4ns / put≈4.4ns（限 20ns）。

返回值：`RC_PUT_ALIVE(0)` 减后仍有引用；`RC_PUT_DESTROY(1)` 本次归零
并回收；`RC_PUT_REJECT(-1)` 计数已为零、重复 put 被拒绝。

验收与证据：

```
make refcount-accept          # 一键跑 acceptance/run_acceptance.sh
```

- `tests/test_refcount2.c`：20778 项断言，覆盖八条验收，
  ASan+UBSan 与 TSan（WSL2 下脚本用 `setarch x86_64 -R` 包裹）零诊断；
- `acceptance/refcount_accept.c`：独立验收驱动（G1–G8 + 计时 + JSON），
  全量含 1..1,000,000 逐档扫描与 4 万轮屏障竞态放大；
- `acceptance/buggy/legacy/`：c04d9ca 基线原样副本，
  `repro_legacy.c` 确定性复现 `rc=-1`，`repro_legacy_race.c` 在 TSan 下
  复现数据竞争与双重回收。
