# E3-a — 队列槽位的真实上限（单进程 9 个计算队列）

来源：design/cpipe-resource-model.md §8（E3 三个子实验之一）；appendix/B `B.2b` 表。
关联假设：H3（CPIPE 槽位是"两个前端各 8 槽"还是"全局 8 槽"）；LEAD-01（三个 queue 位图
只是容量声明，且被 `topology_valid()` 要求相等）。
风险等级：低到中（会创建超过软件假定的队列数；最坏情形是第 9 个门铃引发 fault/quarantine）。

## 假设

软件两侧都不与固件核对槽位：KCD 允许每进程 16 个（`kcd_process_queue_manager.c` 的
per-process 位图），DRM 允许每设备 8 个（`drm_userq.c` 的 idpool 容量 = `num_queue_per_pipe`），
而"8"的唯一来源是硬编码的 `num_queue_per_pipe = 8`（`loonggpu_gfx.c`）。因此：

- 若第 9 个 CREATE 被拒 → 槽位是**全局 8**（H3 的反面），`RES_QUEUE` cap=8 且 key 不含 pasid；
- 若第 9 个 CREATE 成功、第 9 个作业正常完成、前 8 个仍可提交 → **per-PASID**（下界 9，
  上界需 E3-b 的扩展去找）；
- 若 CREATE 成功但第 9 个门铃引发 fault/quarantine → 固件接受、硬件不隔离，是**最坏情形**，
  记 UNRESOLVED 并禁止任何超配。

## 前置条件

1. 逐项授权（ticket），且**只跑本 case**，不与其他 case 并发。
2. 模块已按用户流程部署（ko → /lib/modules → dracut -f → 重启）。
3. 已知安全 control 先跑一遍：1 队列 1 提交成功、fence 正常、`fault_total` 不变。
4. 工具：`tools/probe/lgprobe e3-active --queues 1`（active 队列 + WB32 canary，
   即控制实验；装置与判据见 cases/E3-live.md）。单进程建满到失败仍可用
   `lgprobe e3-a`（inactive，仅 CREATE 期记账）。
5. 记录基线：`loonggpu_observability` 快照、`dmesg` 前后 diff、trace 已开启。

## 单变量步骤

变量：队列数（8 → 9）。

1. 单进程（pasid A，无 SDMA 队列）循环创建**计算**队列 9 次，每次记录返回值与 `queue_id`。
2. 对第 1、第 8、第 9 个队列各提交一次 canary 作业并等 fence（不并发，逐个来）。
3. 记录每次提交的 fence 结果、输出 BO 的 canary、`fault_total`/`ih_afull` 变化。

runner 示例（装置就绪后）：

    tools/probe/run_case.sh --case E3-a --timeout 180 --authorized '<ticket>' \
        --cmd 'tools/probe/tools/lgprobe --scenario e3a --queues 9 --canary'

## 预期判据

| 观察到 | 结论 | 对 S5 的含义 |
|---|---|---|
| 第 9 个 CREATE 返回 -ENOSPC 类错误 | 全局 8 槽 | `RES_QUEUE` 一把池、cap=8，`-ENOSPC` 成为真实用户可见错误 |
| 第 9 个 CREATE 成功 + 第 9 个作业正常 + 前 8 个仍可提交 | per-PASID（下界 9） | `RES_QUEUE` 变"每 pasid 一个 cap"，需 per-pasid 生命周期 |
| 第 9 个 CREATE 成功但门铃 fault/quarantine | 最坏情形（固件接受、硬件不隔离） | 禁止超配：全局 cap=8 + 两前端合计计数 |
| 第 9 个 CREATE 成功但第 9 个作业 fence 超时 | UNRESOLVED | 需换队列数/提交顺序重测（单变量），不得据此改分配器 |

## 失败判据

- 第 1 个队列就建不起来 → 装置错误，先修工具，不记录结论。
- 出现 fault 且无法归因到第 9 个队列（vmid/pasid 字段对不上）→ 装置错误。
- 出现 hang、设备节点消失、reset 无法完成 → 按 AGENTS.md §6.1 隔离该 case 并停止本实验。

## 恢复步骤

1. 若发生 fault：按 quarantine 流程记录 case ID 与 symptom，确认其它客户端仍可最小提交。
2. 若 CPIPE 进入 FAILED：需重载模块（单独授权），**不要**自动 reset 循环。
3. 写 `quarantine.tsv`：case=E3-a，symptom=<fault 地址/门铃号>，retry=after-fix/never。

## 取证清单

- 9 次 CREATE 的返回值与 queue_id；第 1/8/9 个作业的 fence 时间与 canary。
- trace：`loonggpu_iv`、`loonggpu_mmu_fault`、`loonggpu_fault_verdict`。
- `dmesg.diff`、observability before/after、verdict.md。

## 授权项（逐条申请）

- [ ] 创建 9 个计算队列（超出软件假定的 8）。
- [ ] 对第 1/8/9 个队列提交 canary 作业。
- [ ] 读取 debugfs / tracepoint。
