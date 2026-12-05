# E3-c — 同 vmid 两队列（vmid 是否参与队列身份）

来源：design/cpipe-resource-model.md §8；appendix/B `B.2b` 表。
关联假设：H3；R6；与 E1 的 vmid/pasid 键问题相邻但**不等同**。
风险等级：低（一个 DRM 文件、两个合法队列）。

## 假设

一个 DRM 文件只有一个 VM，因此只有一个 `reserved_vmid`。如果在该文件里建**两个** userq
（不同 VA 的环）都能正常前进，说明 vmid 不是队列身份的一部分，
`(pasid, queue_id)` 足够——那么 `RES_VMID` 与 `RES_QUEUE` 可以解耦，各自独立分配。
反之，如果第二个 MAP_QUEUE 失败或两个队列串流，vmid 就参与队列身份，
分配器必须联合分配 `(VMID, QID)`。

## 前置条件

1. 逐项授权（ticket）；单例。
2. 模块已部署；`loonggpu_drm_userq` 路径可用（DRM userq ioctl，不是 KCD 路径）。
3. **当前内核里"一文件一队列"门禁仍在**（`drm_userq.c` 的 `userq_count || userq_creating ||
   userq_retained` → -EBUSY）。所以本实验**需要一个临时构建**：把该门禁改成允许 2 个队列
   （仅用于实验，实验后恢复；这也是为什么本 case 必须单独授权，且不能在发行模块上跑）。
4. 工具：DRM 侧建两个 userq、各写 canary、交替 doorbell。

## 单变量步骤

变量：同一 VM 下的队列数（1 → 2）。

1. 单 DRM 文件建第 1 个 userq（环 A），写 canary，门铃 50 次，确认前进。
2. 同一文件建第 2 个 userq（环 B，不同 VA），写 canary，门铃 50 次。
3. 交替门铃 100 次（A、B 交替），记录两个环的 wptr/rptr 前进情况与输出。

## 预期判据

| 观察到 | 结论 | 对分配器的含义 |
|---|---|---|
| 两队列都前进、结果不串、无 fault | vmid 不是队列身份 → `(pasid, queue_id)` 足够 | `RES_VMID` 与 `RES_QUEUE` 解耦，各自独立分配 |
| 第二个 MAP_QUEUE 失败 | vmid 参与队列身份 | 必须联合分配 `(VMID, QID)` |
| 两队列串流（A 的输出出现在 B） | vmid 参与队列身份（更强证据） | 同上，且 S5 的删除顺序要重排 |

## 失败判据

- 第 1 个队列就不能前进 → 装置错误（先跑已知安全 control）。
- 门禁没改成功导致第 2 个 CREATE 返回 -EBUSY → 装置未就绪，不是结论。
- fault/hang → 按 §6.1 隔离。

## 恢复步骤

同 E3-a；**额外**：实验结束后把门禁改回原样并重新构建、安装、重启，否则模块处于
非发行状态。

## 取证清单

- 两个环各自的门铃计数、wptr/rptr 前进轨迹、canary 比较。
- 临时构建的 diff（门禁改动）与实验后恢复构建的 srcversion。
- `dmesg.diff`、observability before/after。

## 授权项（逐条申请）

- [ ] 临时构建：放宽"一文件一队列"门禁（实验后恢复）。
- [ ] 建两个 userq 并交替 doorbell 100 次。
- [ ] 安装/重启该临时构建（部署动作另需确认）。
- [ ] 读取 debugfs / tracepoint。
