# E3-live — 活跃队列判据（active 队列 + WB32 canary）

来源：design/cpipe-resource-model.md §8（E3）；cases/E3-a.md、cases/E3-b.md 的判据；
关联假设 H3（槽位是全局 8 还是 per-PASID）、R6（`(pasid, queue_id)` 是否是队列身份）。
风险等级：中（GPU 真的执行队列；若槽位共享，第二条队列可能被固件拒绝或串流）。

## 为什么需要这个装置

E3-a/E3-b 先前的 `lgprobe e3-a/e3-b` 只创建 **inactive** 队列
（`queue_percentage=0`）：KCD 分配槽位/VMID/SDMA id，但不发 `MAP_QUEUES`，固件
看不到队列。那样能测 CREATE 期的软件记账，测不到 admission 与硬件隔离。本装置创建
**active** 队列（`queue_percentage=100`），驱动会在 `LGKCD_IOC_CREATE_QUEUE` 内
提交 `MAP_QUEUES`，固件真正调度；判据是 WB32 写的 canary 是否落地、read pointer
是否前进。

## 工具与前置控制

    tools/probe/lgprobe e3-active --queues N   单进程控制：N 条 active COMPUTE 队列
    tools/probe/lgprobe e3-cross  --queues N   两 PASID：同一组 queue id，交替 canary

先跑 `e3-active --queues 1` 作为已知安全 control（1 队列 1 canary 成功、fault_total
不变）再跑 `e3-cross`。二者都有 `--dry-run`（不 open 设备）。

## 用到的 UAPI（include/kcd_ioctl.h）

每个队列两份 GTT BO（ring 32 KiB：ring 16 KiB + 索引页；canary 16 KiB）：

    LGKCD_IOC_ALLOC_MEMORY_OF_GPU {va_addr, size, GTT|WRITABLE}   -> handle + mmap_offset
    mmap(render_fd, mmap_offset)                                  -> CPU 指针
    LGKCD_IOC_MAP_MEMORY_TO_GPU {handle, gpu_id}                  -> 进程 GPUVM 映射
    LGKCD_IOC_CREATE_QUEUE {ring_base_address=va, ring_size=16384,
                            read_pointer_address=va+16384,
                            write_pointer_address=va+16392,
                            queue_percentage=100}
    WB32 包 {0x10, canary_va_lo, canary_va_hi, value} + 发布 64-bit 字节写索引
    LGKCD_IOC_SUBMIT_QUEUE {queue_id}                             -> HIQ DOORBELL 包
    轮询 canary BO 与 64-bit 字节 read pointer（每队列 --timeout-ms，默认 2000 ms）
    LGKCD_IOC_DESTROY_QUEUE / UNMAP_MEMORY_FROM_GPU / FREE_MEMORY_OF_GPU

两个索引计数器各 8 字节、互不重叠。构造依据、与 DRM userq（硬件可用参考）的逐项
差异表和可疑度排序见 tools/probe/README.md 第 17 节；上板前先跑 e3-alloc
（ALLOC+MAP+VA 回显+BO 回读，不建队列）记录 VA 采纳情况。

没有单独的 `MAP_QUEUES` ioctl：active 是 `queue_percentage>0` 的副作用；KCD 用户
队列也没有 fence 对象，完成由 canary + `rptr` 观察（WB32 与 `cs` 子命令相同）。

## 步骤与判据

1. `e3-active --queues 1 --dry-run` 核对步骤；授权后真实运行，要求
   `RESULT E3-active verdict ok`（canary 落地且 rptr 前进）。
2. `e3-cross --queues 1`：父进程先建 active 队列 id 0 并保持；fork 子进程（新
   mm ⇒ 新 KCD process/PASID）也建 id 0；两边交替写自己的 canary（父 0xA5A5xxxx，
   子 0x5A5Axxxx），每轮各自校验自己的 BO 与 rptr。
3. 读 `RESULT E3-cross ...`：

| 观察 | 结论 | 对 S5 的含义 |
|---|---|---|
| 两进程都建出 id 0，每轮各自 canary 落地、rptr 前进 | per-PASID | 队列身份含 pasid，静态分区可删 |
| 子进程 CREATE 失败（任意 errno） | 全局槽位 | S5 必须让两前端共用一个池 |
| 两边 CREATE 成功但一方 canary/rptr 停住 | 命名空间塌陷 | 禁止超配；按 UNRESOLVED 记录 |
| 控制实验（e3-active）就失败 | 装置错误 | 不记录 E3 结论，先修装置 |

4. `--queues 8` 可扩展到"8 槽是否全局"：两进程各 8 条 active，若槽位全局则第二个
   进程的 CREATE 会在边界失败；用 `RESULT E3-cross child create ...` 记录。

## 超时与清理（active 队列会真的执行）

- 每队列 canary/rptr 轮询上限 `--timeout-ms`（默认 2000 ms）；整命令 watchdog
  `--timeout-s`（默认 120 s，SIGALRM 终止进程，KCD 进程销毁自动回收队列/BO）。
- `CREATE_QUEUE` 本身无法从用户态设超时：驱动的 HIQ drain 超时会兜底，外层用
  `run_case.sh --timeout` 再加 wall-clock。
- 正常路径按 DESTROY → UNMAP → FREE 清理；超时/失败只记录，**不自动重试**。

## 失败判据与恢复

- 第 1 条 active 队列建不起来 → 装置错误（先查 dmesg 与 observability 的
  `fault_kcd_side`），不记录 E3 结论。
- 出现 fault/hang/设备节点消失 → 按 AGENTS.md §6.1 隔离，写 quarantine.tsv
  （case=E3-live，symptom=...，retry=after-fix/never）。

## 取证清单

- `tools/probe/results/E3-active-<ts>.log`、`E3-cross-<ts>.log`（RESULT 行含
  created/queue ids/errno/轮询计数）。
- `loonggpu_observability` 前后快照（fault_total、fault_kcd_side、ih_afull、
  queue_submit）；`dmesg` 前后 diff。
- E3-cross 的两进程 pid 和各自的 queue id 列表（日志已打印）。

## 已知 UNRESOLVED

- LG200 上 GTT ring 的 CPU 写/GPU 读一致性未单独验证：canary 不落地时先怀疑内存
  一致性/映射，而非立即判定固件未执行（用 e3-active 控制区分）。
- 8 槽的硬件归属（全局/两前端各自）仍由 --queues 扩展实验决定。

## 授权项（逐条申请）

- [ ] 创建 1 条 active COMPUTE 队列并提交 WB32 canary（控制实验）。
- [ ] 两个 PASID 同时各建 1 条同 id 的 active 队列并交替提交。
- [ ] （可选）每进程 8 条 active 队列找槽位边界。
- [ ] 读取 debugfs observability / dmesg。
