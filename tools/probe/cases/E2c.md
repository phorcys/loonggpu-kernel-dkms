# E2c — SDMA 队列容量（每引擎队列数是否真的 8）

来源：`design/s4a-sdma-capacity.md` §2（决策 A+C）；关联假设 **H16**
（`include/loonggpu_hw_contract.h`：SDMA 队列数 = 引擎数 × 每引擎队列数，tag
`UNRESOLVED(E2c)`）；P3-02 S4a 已把 KCD 的 SDMA id 记账放到 KGD idpool，池容量由
`adev->xdma.num_instances * LOONGGPU_SDMA_QUEUES_PER_ENGINE` 决定。
风险等级：低（每条队列都是合法队列；inactive 模式不触固件）。

## 假设

KCD 的 SDMA id 空间是 `num_engines * num_sdma_queues_per_engine`。引擎数来自 KGD
（`adev->xdma.num_instances`，LD200 上硬编码为 1），每引擎队列数是 KCD 侧常量
**8**，没有任何硬件读回途径——它是一条被 idpool 池容量继承的猜测。S4a 之后：

- 池容量 = 引擎数 × 每引擎队列数；第 cap+1 条 SDMA CREATE 由 idpool 拒绝，
  KCD 把它翻译回历史错误码 **-ENOMEM**；
- 若第 17 条才失败且 errno 是 **-ENOSPC**，说明 KCD 每进程队列上限（16）先到，
  SDMA 池还没耗尽。

## 前置条件

1. 逐项授权（ticket），单例执行；模块已按用户流程部署。
2. 已知安全 control：`lgprobe info` 正常、observability 可读。
3. 工具：`tools/probe/lgprobe e2c`（本轮只写装置，未执行）。

## 单变量步骤

变量：SDMA 队列数（期望容量 → +1）。

1. `tools/probe/lgprobe e2c --dry-run` 核对将执行的 ioctl 与路径。
2. 授权后真实运行：

       tools/probe/run_case.sh --case E2c --timeout 180 --authorized '<ticket>' \
           --cmd 'tools/probe/lgprobe e2c --results tools/probe/results'

3. 记录 `RESULT E2c engines ...`（HW_IP_DMA count 与 XDMA firmware instance 数）、
   `RESULT E2c create ...`（created / first_failure / errno）与前后 observability。
4. 与期望容量 `engines × 8` 对照（`--per-engine` 可覆盖 8 只用于敏感性检查）。

## 预期判据

| 观察到 | 结论 | 对 H16/S5 的含义 |
|---|---|---|
| created == engines×8，下一次 CREATE -ENOMEM | 池容量与 H16 一致 | 8/引擎 的假设在 LG200 上可保留；S5 删除分区时沿用该常量 |
| created < engines×8 | 实际每引擎队列数 < 8（或引擎数更少） | 把常量改成实测值，并更新 H16 的 tag/证据 |
| created > engines×8 | 每引擎队列数 > 8 | 同上，改常量；S5 的容量来源仍应是硬件读回 |
| 第 17 条失败且 errno=-ENOSPC | KCD 每进程上限（16）先到 | 池容量 ≥ 16，实验未测到 SDMA 上限；提高 per-engine/换构造重测 |
| 第 1 条就失败 | 装置错误（idpool 未建/CPIPE 失败） | 不记录结论，先修装置 |

## 失败判据

- 第 1 条 SDMA 队列建不起来 → 装置错误；查 `dmesg` 与 observability 的
  `fault_kcd_side`，不要据此改分配器。
- fault/hang/设备节点消失 → 按 AGENTS.md §6.1 隔离并记录 quarantine。

## 恢复步骤

同 E3-a（隔离、记录、有限恢复、不自动重试）。本命令创建的队列在退出前
`LGKCD_IOC_DESTROY_QUEUE` 归还；若进程异常退出，进程销毁时 KCD 会回收。

## 取证清单

- `tools/probe/results/E2c-<timestamp>.log`（含 RESULT 行）。
- `loonggpu_observability` 前后快照（`fault_total`、`ih_afull`、`queue_submit`）。
- `dmesg` 前后 diff；H16 常量与 idpool 容量的源码位置。
- 注意：本轮装置只创建 **inactive** 队列（`queue_percentage=0`），固件从未看到这些
  队列；canary/ring-GPUVM 映射属于后续阶段，不在本 case 的当前装置内。

## 授权项（逐条申请）

- [ ] 创建最多 N 条 SDMA 队列（inactive，超出软件假定的 8）。
- [ ] 读取 debugfs observability。
