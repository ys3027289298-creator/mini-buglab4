# mini-buglab4

系统与存储核心组件，缺陷在运行时暴露。

```
make MODE=asan run
make MODE=tsan run
```

## 页缓存（pagecache）

### 修复的缺陷

旧 `pc_get` 直接把页号当下标，不做边界检查：页号 ≥ 16 时读写都落在
`page[]/valid[]` 数组之外，覆盖相邻的 `hits/miss` 变量；同一越界页号两次
取到的内容不一致。普通构建下读到相邻页内容，ASan 在取页行报越界读。

### 现在的保证

1. 页号超出 `[0, pages)`（含负值）一律返回 `PC_FAIL`，不解引用任何数组；
2. 范围内页号取到的是该页自己的内容，同一页号两次结果相同；
3. 取页只访问长度为 `pages` 的三个堆数组，金丝雀变量 + ASan 双重验证；
4. 16 页热路径 p99 ≤ 30ns（TSC 实测约 10–20ns，见验收 G5）；
5. 一百万随机页号（50% / 99% 越界比例）零越界读，ASan 构建同步验证；
6. 页数从 16 到 1,000,000 逐档（16..2048 全扫，大档位抽样）满足前四条；
7. 线程安全：C11 原子量 + 状态机（0 空闲 / 1 填充中 / 2 已发布），
   CAS 保证每页只填充一次，TSan 在 8 线程热路径与冷填充竞争下零告警。

### 读路径与后端的衔接

- 缓存本体在服务端读路径上：`pc_get()` 命中走 acquire 读 + relaxed 计数；
- 页表落数据库：`ptt_save(id, value, hits)` 回调，每次取页刷新该页命中次数；
- 页内容进对象存储：未命中时 `obj_get(id)` 取内容、`obj_put(id, value)` 回写；
- 前端按接口展示每页命中次数：`pc_hits_of(c, id)`，越界页号返回 -1。

### 验收

```
make accept     # 原生构建（30ns 延迟门）+ ASan/UBSan 构建（越界即中止）
make repro      # 复现修复前的缺陷：普通构建看相邻变量被改写，ASan 看越界读
```

验收程序在 `acceptance/accept_pagecache.c`，固定随机种子可复现；
运行指标写入 `artifacts/reports/pagecache_metrics.json`。
