# mini-buglab4

系统与存储核心组件，缺陷在运行时暴露。

```
make MODE=asan run      # AddressSanitizer + UBSan
make MODE=tsan run      # ThreadSanitizer（部分 WSL2 内核内存布局不兼容，会 FATAL）
make MODE=plain run     # -O2，性能与无插桩行为
```

## WAL 写入校验（walchk / walsrv / walobj / walhttp）

### 原始缺陷
`src/walchk.c` 的长度判断写成 `if (w->len > 32) return -1;`，是 off-by-one：
长度**正好等于容量 32** 的记录不返回错误、也不走任何后续检查就放行；旧 `wal_sum`
的循环又被 `i < 32` 钳住，截断记录算不出差异。于是一条被物理截断成 32 字节的记录
能写进日志、校验通过，恢复时读到半条；越界类报错一次都不会触发，问题在压测里静默漏过。

### 修复后的规则（全部有断言覆盖，见 `tests/test_walchk.c`）
1. `len == cap`：与更短记录**同等**过序号 + 校验和，损坏即拒，不再免检；
2. `len > cap`：拒绝（`WAL_E_LEN`），且长度检查先于一切，绝不按 `len` 越界读 body；
3. `len < cap`：完整通过、损坏/截断被 CRC 拦下；
4. 序号不符拒绝（`WAL_E_SEQ`），拒绝不推进期望序号；
5. 单条校验 < 50ns（plain/-O2 实测约 3ns，L1 常驻小工作集，100 万次计时）；
6. 连续 100 万条无漏校，注入的损坏样本全部拦截；
7. 长度 0..32 每一档都满足前三条；
8. 容量 32..4096 每一档都满足前两条。

### 校验和
CRC32(IEEE)，按小端规范字节喂入，与主机字节序无关，覆盖 `len`、`seq`、整条 `body`
（不再钳 32 字节）。x86 上用 CPUID 运行时探测 SSE4.2，经 **IFUNC** 在加载期绑定
`crc32` 硬件指令版本（无 SSE4.2 的平台回退表驱动软件版）。注意不能用
`getauxval(AT_HWCAP)`：部分 WSL2 内核只上报 FPU 位，会漏掉 SSE4.2。

### 写入路径与存储
- 服务端 `wsrv_append` 重算 CRC，不信任客户端带来的校验和；通过/拒绝都落 SQLite
  校验表 `wal_check(id,seq,len,result,reason,segment,ts)`，拒绝记录不进段、不推进序号。
- 通过的记录按 12 字节定长头（len/seq/crc，小端）+ 变长体组成帧，追加到当前日志段；
  段满整体推进对象存储（`walobj`，本地文件系统实现，`wal_obj_ops` 可替换为 S3/OSS）。
- 恢复 `wsrv_recover_segment` 逐帧 `wal_decode`：半条帧（头在体被截断）定界为
  `WAL_E_SHORT` 落表并停止，绝不把半条当整记录；坏帧报 CRC 但帧长仍可定界，后续帧继续。

### HTTP 接口与前端
`walsrvd` 单线程事件循环，无第三方依赖：

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/status?limit=N` | 每条校验结果（id/seq/len/result/reason/segment） |
| GET | `/stats` | 通过、超长、序号、CRC、半条计数 |
| POST | `/records` | `{seq,len,body_b64}`，服务端校验后返回 result/reason |
| GET | `/` | `web/index.html` 前端，按接口展示每条状态 |

```
make MODE=plain
./build/plain/walsrvd --db /tmp/w/state.db --obj /tmp/w/objects --web web \
    --cap 32 --port 8080 --rotate 65536
./tests/e2e.sh asan     # 端到端：边界/接口/对象存储/收尾，12 项断言
```

### 文件
- `include/walchk.h` `src/walchk.c`：记录格式、CRC、校验、帧定界解码
- `include/walobj.h` `src/walobj.c`：对象存储抽象 + 本地 FS 后端
- `include/walsrv.h` `src/walsrv.c`：写入路径、SQLite 校验表、切段、恢复
- `include/walhttp.h` `src/walhttp.c`：HTTP 接口
- `src/walsrvd.c`：守护进程入口
- `web/index.html`：前端
- `tests/test_walchk.c` `tests/test_walsrv.c` `tests/e2e.sh`：单元与端到端测试
