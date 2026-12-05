# E1b — 隔离强度（A 运行中 B 读同一 VA）

来源：B.2b 表，E1b 行（同 E1，但 B 在 A 运行中读，不做 quiesce）。
关联假设：H1/H2/H4（同 E1）；本 case 判定隔离强度，而不是翻译键本身。
风险等级：高（并发读写同一 VA，可能 fault/hang；见 B.2b）。

## 假设

如果 A 和 B 共用同一地址空间（E1 的共用结论）或映射在 A 运行时可见，那么 B 在 A
运行中读同一 VA 会看到 A 的中间值（非 canary 的历史值），即无隔离。

## 前置条件

1. E1 已执行并拿到基线结论（共用或隔离）；本 case 只在 E1 已有结果后做。
2. 逐项授权（ticket），一次只跑本 case。
3. A 的 kernel 是长 kernel：循环写递增序列（如 0x1000+i）到同一 VA，运行 50-200 ms。
4. B 的 kernel：在 A 运行期间读该 VA 一次并写回输出 BO；B 尽量与 A 同时提交。
5. 工具占位：lgprobe --scenario e1b --iters N --overlap-ms M（未实现）。

## 单变量步骤

变量：B 的读取时刻（A 运行中 vs E1 的 A 完成后）。

1. 基线 observability 快照与 tracing 开启（同 E1）。
2. A 提交长 kernel（写递增序列），不等待 fence 就进入下一步。
3. B 立即提交读 kernel；记录 B 读到的时间戳/序号（工具应把读到的值写回 BO，
   并在用户态记录 B 提交时刻）。
4. 等待两个 fence；读回 B 的输出值，检查是否落在 A 的序列区间内。
5. 重复 3 次：2 次并发 + 1 次顺序（B 等 A fence 后读）作为对照。
6. 抓 trace（mmu_fault/tlb_flush/iv）与 observability after。

runner 示例：

    tools/probe/run_case.sh --case E1b --timeout 180 --authorized '<ticket>' \
        --cmd 'tools/probe/tools/lgprobe --scenario e1b --va 0x200000000 --iters 100000'

## 预期判据

- B 读到 A 的中间值（落在 A 序列区间且不等于 A 的最终值）⇒ 运行中无隔离；
  结合 E1 结论判断是共用地址空间还是缓存/一致性问题。
- B 读到 0 / 自己的 canary ⇒ 隔离在运行中仍然成立。
- 顺序对照组 B 必须读到 A 的最终值；若对照都不成立 ⇒ 实验无效。

## 失败判据

- A/B 无法重叠运行（调度/提交串行化）⇒ 实验无效，UNRESOLVED。
- 读到随机值、fault 无法归属、或需要 reset ⇒ UNRESOLVED + quarantine。
- oops/hang ⇒ FAIL（安全失败），停止。

## 恢复步骤

同 E1：结束进程、等待 drain、检查 fault 计数；异常写 quarantine.tsv；不自动 reset/重载。

## 取证清单

- B 的读回值 + 提交时刻；A 的序列区间与最终值。
- trace：loonggpu_cs / loonggpu_sched_run_job 的时间戳（判断重叠）、loonggpu_mmu_fault。
- observability before/after、dmesg.diff、verdict.md。

## 授权项（逐条申请）

- [ ] 运行 lgprobe 并并发提交 A/B 作业。
- [ ] 读取 debugfs observability 与 tracepoint。
- [ ] 失败恢复（重载/reset，单独授权）。
