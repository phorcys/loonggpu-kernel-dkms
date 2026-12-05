# E3-b — 两前端/两进程交叉（per-PASID 是否成立 + 找上界）

来源：design/cpipe-resource-model.md §8；appendix/B `B.2b` 表。
关联假设：H3；R6（`(pasid, queue_id)` 是否构成队列身份）。
风险等级：低（只用合法队列数与合法门铃，测的是命名空间是否塌陷）。

## 假设

如果 `queue_id` 是**设备级**命名空间，两个不同 PASID 用同一个 `queue_id` 会互相覆盖：
B 的队列读到的会是 A 写下的 canary。如果按 PASID 命名，两者互不影响。

## 前置条件

1. 逐项授权（ticket）；单例执行。
2. 模块已部署；已知安全 control（1 进程 1 队列 1 提交）先绿。
3. 工具：`tools/probe/lgprobe e3-cross --queues 8`（两个进程各建同 id 的 active
   队列、交替写 canary，见 cases/E3-live.md）。

## 单变量步骤

变量：同一 `queue_id` 是否被两个 PASID 同时使用。

1. 进程 A（pasid A）、进程 B（pasid B）各建 8 个计算队列。
2. A 的第 i 个队列写 `canary_A[i]`；B 的第 i 个队列读同一 VA 后写回输出 BO。
3. 交替 doorbell 100 次（A_i、B_i、A_i、…），记录每次的返回值与完成情况。
4. 读回两边输出 BO，逐 i 比较：B 读到的是自己的还是 A 的。

## 预期判据

| 观察到 | 结论 | 对 S5 的含义 |
|---|---|---|
| B 读到 `canary_A[i]` | 命名空间塌陷（queue_id 全局共享） | 必须单一 8 槽分配器，且两前端共用一个池 |
| 各读各的、无 fault | per-PASID 成立 | `RES_QUEUE` key 含 pasid，cap 可以 >8 |
| 任一队列 fault | 同 E3-a 最坏情形 | 禁止超配，先修隔离 |

**找上界（可选，E3-b 判定 per-PASID 后做）**：把 A 的队列数从 8 加到第一个失败为止
（16/32/…），记录每 PASID 的真实上界。这个数字直接写进 `RES_QUEUE` 的 cap——
今天 DRM 猜 8、KCD 猜 16，两者都不是事实。

## 失败判据

- 两个进程之一建不起队列 → 装置错误。
- B 读到"部分 A 的、部分自己的" → 时序问题（门铃交替顺序有误），重跑并记录，不据此下结论。
- fault/hang → 按 §6.1 隔离。

## 恢复步骤

同 E3-a（隔离、记录、有限恢复、不自动重试）。

## 取证清单

- 每对 (i) 的 canary 比较表、doorbell 返回值、fence 结果。
- `fault_total`/`ih_afull` 前后值、`dmesg.diff`。

## 授权项（逐条申请）

- [ ] 两进程各建 8 个计算队列。
- [ ] 交替 doorbell 100 次。
- [ ] （可选）把 A 加到失败为止找上界。
- [ ] 读取 debugfs / tracepoint。
