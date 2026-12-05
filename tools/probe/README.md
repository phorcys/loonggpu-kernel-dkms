# tools/probe — P0-02 受控实验 runner

本目录是 P0-02（受控实验）的运行框架：一个包装器 + 每个实验的 case 文档 + 结果目录。
它只是准备件，本身不做任何硬件操作。

## 1. 用途与边界

- 目标：给 P0 阶段要判定的硬件假设（唯一清单：
  analysis/loonggpu_dkms_v2/appendix/B-hardware-assumptions.md 的 B.2b）
  提供可重复、可取证、可隔离的执行外壳。
- 边界：runner 只运行传入的 --cmd，采集 dmesg 前后快照、退出码与时间。它不加载模块、
  不打开 /dev/*、不写寄存器、不触发 reset。
- 真正的实验命令（ioctl 工具、debugfs 读取、模块加载）属于被包装的 --cmd，
  必须逐项获得授权后才能执行。

## 2. 安全规则（强制，来自 AGENTS.md 第 6 节与 B.2b）

1. 逐项授权：每个 case 执行前必须得到 Lead/用户的明确批准；批准记录通过 --authorized
   传入，并落进结果目录的 meta.txt。没有 blanket authorization。
2. 一次一个实验：runner 用 flock 串行化（.runner.lock），并拒绝同一 case 的并发实例。
   实验期间不要让其它人重建或加载模块。
3. 超时与 kill：每个 --cmd 都有 wall-clock 超时；超时后子进程被 TERM，5 秒后 KILL，
   结果标记 INCONCLUSIVE（先排除 hang，不要直接重试）。
4. canary 与单例：每个实验用已知 canary，例如 0xA5A5A5A5 / 0x5A5A5A5A，一次只改一个变量。
5. quarantine：出现 fault/oops/hang/未知返回时，先恢复（见各 case 的恢复步骤），
   把 case id、症状、内核状态、恢复动作、证据目录写入 quarantine.tsv。
   同一故障 case 不得盲目重试：要么跳过，要么先修 producer。
6. 禁止：并发实验；无授权的模块加载；对未知 opcode/IB 的猜测性提交；自动循环 reset；
   在未恢复的 fault 状态上继续下一个 case。
7. 本任务（P0-02 第一步）不执行任何实验：只建 runner 与文档；执行需逐项授权。

## 3. 目录结构

    tools/probe/
      README.md              本文件
      run_case.sh            包装器（自测：bash -n 与 --cmd true）
      cases/                 E1.md E1b.md E2c.md E3-a.md E3-b.md E3-c.md
                             E3-live.md E6.md E10.md E11.md；以后新增 case 放这里
                             （case id 允许字母/数字/'-'/'_'，run_case.sh 会去读
                             cases/<id>.md 的判据）
      results/<CASE>-<ts>/   每次运行一个目录（见第 5 节）
      results/<case>-<ts>.log  lgprobe e3-a/e3-b/e2c 自己写的结果文件（见第 15 节）
      quarantine.tsv         故障账本（首次写入时创建，见第 7 节）
      .runner.lock           串行锁（运行时生成，不要手工删除正在使用的锁）

## 4. 运行方式

用法：

    tools/probe/run_case.sh --case <id> --timeout <秒> --cmd '<shell 命令>' [--authorized <ticket>]

示例（自测，不涉及硬件）：

    tools/probe/run_case.sh --case SELFTEST --timeout 10 --cmd true

真实实验（必须在授权后；<ticket> 换成 Lead/用户给的批准编号）：

    tools/probe/run_case.sh --case E1 --timeout 120 --authorized '<ticket>' \
        --cmd 'tools/probe/tools/lgprobe --scenario e1 ...'

约束：

- --case 只允许字母、数字、'-'、'_'；同一 case 正在运行时拒绝启动。
- --timeout 缺省 60 秒；最小 1 秒。
- --cmd 为空则报用法错误（exit 2）。
- 硬件门：命令里出现 insmod/modprobe/rmmod/dracut/reboot、/dev/*、/sys/kernel/debug、
  /sys/bus|class|module|devices、/proc/driver 或 probe 工具名时，必须给 --authorized
  且必须是 root，否则拒绝（exit 3）。这是防误触的门，不是沙箱。
- 退出码：被包装命令的状态（超时为 124/137）；2=用法错误，3=未授权硬件命令，
  4=忙碌/重复，5=环境缺工具。
- runner 不修改驱动源码、不运行 tools/run-all-tests.sh、不写 /lib/modules。

## 5. 结果目录与字段

每次运行创建 results/<CASE>-<UTC 时间戳>/（同秒冲突时追加 pid），包含：

    cmd             被执行的命令原文
    stdout          命令 stdout
    stderr          命令 stderr
    dmesg-before    运行前 dmesg 快照（dmesg --time-format iso，失败则退回 dmesg）
    dmesg-after     运行后 dmesg 快照
    dmesg-before.notime / dmesg-after.notime
                    去时间戳副本（仅用于 diff；iso 时间戳的微秒差会让同一行每次都比较不等）
    dmesg.diff      diff -u before.notime after.notime；meta.txt 记录 dmesg_changed /
                    dmesg_added_lines
    exit-code       命令退出码（超时 124/137）
    meta.txt        case/kernel/git_head/timeout/authorized/uid/cmd/started/duration 等
    verdict.md      占位：操作者按 case 的判据填 PASS | FAIL | UNRESOLVED，以及恢复动作与
                    next action（keep | quarantine | never retry）

runner 不自动判 PASS/FAIL：判定必须依据 case 文档的判据与证据。

## 6. 证据采集

1. dmesg：runner 自动做前后快照与 diff；快照保留 iso 时间戳（forensics），diff 使用
   去时间戳副本，否则同一行会因微秒差全部表现为变更。需要完整时间线时，操作者可在
   --cmd 里自行启动 dmesg -w（属于被授权命令的一部分），或另开终端抓取；
   不要与 runner 的 dmesg-before/after 混用同一输出文件。
2. 可观测性计数器（P0-03），debugfs 节点（需要授权读取）：

       /sys/kernel/debug/dri/<minor>/loonggpu_observability

   输出包括 fault_total / fault_resolvable / fault_unresolvable / fault_kcd_side /
   fault_dump_suppressed / stale_fault_drops / tlb_flush / tlb_flush_all / tlb_flush_retry /
   pt_update / vmid_alloc / vmid_free / vmid_handover / queue_submit / admission_refused /
   pgd_writes / pgd_skips / pt_submit_blocked / pt_submit_rejected / pt_gen_mismatch /
   pt_no_update_fence / pt_flush_epoch_abort / gate_fence_fail / pt_clear_refused /
   pt_ticket_failed / pt_ticket_evicted / pt_flush_errors / pt_epoch_aborts /
   pt_gen_regressions / admission_epoch / reset_epoch。
   建议：实验前后各 cat 一次，把差值写进 verdict.md。
3. fence 完成源（E10 用）：

       /sys/kernel/debug/dri/<minor>/loonggpu_fence_info

   关注 Qual irq / timer / base / lag[min..max] / samples：lag 随提交深度增长，说明写回字
   是 issue 时刻写的，此时 RETIRED 不可信。
4. tracepoint（P0-03，需授权开启）：

       /sys/kernel/debug/tracing/events/loonggpu/<event>/...

   事件：loonggpu_iv（IH 包：vmid/pasid/src_data）、loonggpu_mmu_fault（did/side/vmid/
   pasid/addr/status/attributed）、loonggpu_fault_verdict（handled|stale-dropped|
   quarantined）、loonggpu_tlb_flush（vmid/all/kind/pd_addr）、loonggpu_pt_update、
   loonggpu_vm_grab_id、loonggpu_vm_set_ptes、loonggpu_cs、loonggpu_sched_run_job。
   示例（放在 --cmd 内，需要授权）：

       echo 1 > /sys/kernel/debug/tracing/events/loonggpu/enable
       <实验命令>
       cat /sys/kernel/debug/tracing/trace > evidence.trace
       echo 0 > /sys/kernel/debug/tracing/events/loonggpu/enable

5. IOCTL 返回/寄存器读回：优先用返回码与 canary 行为判定；B.2b 明确整块 0x10000 的读回在
   本硬件返回 0（loonggpu_mmu.c:331-336），不要设计依赖寄存器读回的判据。小工具
   （lgprobe 等）尚未实现，case 文档里的命令是占位；实现放 tools/probe/tools/。
6. 证据签名：verdict.md 里写清命令、参数、canary、时间、dmesg 关键行与 tracepoint 文件名。

## 7. quarantine 账本

出现 fault/oops/hang/未知行为后，在恢复之前先记一行（tab 分隔）：

    timestamp_utc  case  symptom  kernel_state  recovery  evidence_dir  retry

规则：同一 case + 同一 symptom 不得盲目重试；retry 列只写 never 或 after-fix；
恢复完成并记录后，才能继续下一个 case。账本不得手工删行（保留历史）。

## 8. 授权流程

1. 操作者选定 case（cases/<id>.md），确认前置条件（模块已按用户流程部署：
   ko → 安装到 /lib/modules → dracut -f → 重启；本目录不重复这些步骤）。
2. 向 Lead/用户申请该 case 的执行授权，得到 ticket。
3. 运行 run_case.sh 时带 --authorized '<ticket>'；meta.txt 会记录它。
4. 结果与 verdict.md 回给 Lead；需要时把结论回写 appendix/B 的对应 H 行。

## 9. 自测（不涉及硬件）

    bash -n tools/probe/run_case.sh
    tools/probe/run_case.sh --case SELFTEST --timeout 10 --cmd true
    tools/probe/run_case.sh --case SELFTEST --timeout 5 --cmd 'echo hi'

第二个应生成结果目录、exit-code 0、stdout=hi、dmesg.diff（可能为空）。
硬件门自测（应被拒绝，exit 3）：

    tools/probe/run_case.sh --case HWGUARD --timeout 5 --cmd 'insmod /nonexistent.ko'

## 10. 禁止事项（再列一次）

- 未授权执行任何 case；把 runner 当沙箱使用。
- 并发运行、重复运行 quarantined case、自动 reset 循环。
- 修改驱动源码/Kbuild/conftest、改 tools/run-all-tests.sh、写 /lib/modules。
- 没读 dmesg.diff 与判据就把结果写成 PASS/FAIL。

## 11. E1/E1b 可执行步骤（lgalias，task-58）

E1 要回答的是“GPU 地址翻译按 VMID 还是 PASID”，但它有一个**可先验证的前置条件**：
两个进程能否把**同一个 VA** 映射到各自的 BO。lgalias 就是这一步的 dry-run 切片，
它不提交任何 GPU 工作（不建 user queue、不写 ring、不按门铃），因此无需 case 的
GPU 授权即可运行；真正触发 GPU 写入时才需要 E1 的 ticket。

构建（在 <worktree> 根）：

    make -C tools/probe lgalias

单进程（同一 VA，两个进程各跑一次，观察输出是否都 va_honoured=yes）：

    tools/probe/lgalias --role a --va-base 0x200000000 --canary 0xA5A5A5A5A5A5A5A5
    tools/probe/lgalias --role b --va-base 0x200000000 --canary 0x5A5A5A5A5A5A5A5A

并发（两个进程同时持有同一 VA，--hold-ms 让 A 保持映射；在 <worktree> 根执行）：

    tools/probe/lgalias --role a --va-base 0x300000000 --canary 0xA5A5A5A5A5A5A5A5 --hold-ms 3000 &
    sleep 0.5
    tools/probe/lgalias --role b --va-base 0x300000000 --canary 0x5A5A5A5A5A5A5A5A
    wait

判读：

- `va_honoured=yes` 且两个进程的 `bo_qword0` 分别是自己的 canary ⇒ 前置条件成立：
  两个 VM 可以同时把同一 VA 指向不同 BO（当前模块实测：VA range
  [0x100000,0xfffff00000)，请求的 0x200000000/0x300000000 均被精确满足）。
- `va_honoured=NO` ⇒ 驱动没有尊重 va_base_required，E1 的双进程同 VA 设计要先改
  （换 VA 或用 replace），结论记 UNRESOLVED。
- exit 0 = 映射与读回成功；2 = 用法错误或 VA 未被满足；1 = 驱动/API 失败。

E1 的 GPU 侧还差“让 GPU 写这个 VA”。两条路，都必须在 case ticket 下跑：

1. **shader/kernel**（cases/E1.md 原设计）：A 用 kernel 把 canary 写到该 VA，
   B 读。需要可用的 compute 命令流（shader），对当前树是最重的一条。
2. **shader-free 的 WB64 写入**：LG2XX 的 CPIPE 用户环支持
   `LG2XX_SCMD32_OP_WB64`（把 64 位常量写到 VA，见
   `lgkcd/kcd_packet_manager_lg2xx.c` 的 `pm_query_status()`：cmd32/addr_hi/addr_lo/
   data_hi/data_lo 五个 dword）。做法是：先用 /dev/kcd + KCD_IOC_ACQUIRE_VM 给
   render fd 的 VM 拿到 PASID（`loonggpu_vm_set_pasid`，否则 userq CREATE 会以
   `vm->pasid == 0` 拒绝），再用 `loonggpu_userq_create` 在映射好的环上建
   COMPUTE user queue，往环里写一个 WB64（目标 = 实验 VA，数据 = canary），
   `loonggpu_userq_doorbell` 按铃，然后 CPU 读回两个进程的 BO，看 canary 落在谁的
   BO 里。
   - 落在提交者自己的 BO ⇒ 该进程自己的页表生效；
   - 落在**另一个进程**的 BO ⇒ 翻译键是共享的（vmid→PGD 被后绑定者覆盖），
     E1 得到“共用”结论，且 H1/H4 需要重新评估；
   - 完全没写、或 dmesg 出现 fault/quarantine ⇒ 该 op 在 user queue 上不被接受
     （UNRESOLVED），停止本 case、按 runner 的 quarantine 流程记录。
   这条路的风险：WB64 是权威写操作，固件若拒绝/行为不同会触发 CPIPE fault 并
   quarantine（整机 compute 暂停，需平台 reset），因此只能单例 + 超时 + canary。
3. 读取方向（“GPU 读 VA 到 BO”）本树**没有** shader-free 原语：SCMD32 只有
   WB32/WB64（写常量）、IB、POLL、WREG、VM_BIND、MAP_PROCESS/QUEUE、DOORBELL、
   INTR/DBAR/ENVT/SBMT/STSCFG/NOP，没有内存到内存/加载类 op。E1 的“读”必须走
   shader。

lgalias 当前**拒绝** `--submit`（exit 2）。GPU 切片实现时应新增
`--submit-wb64`，并在 run_case.sh 里按 E1 的授权项执行。


## 12. lgprobe（硬件实验工具：info/bo/cs/fault）

`lgprobe` 是本目录的用户态探针，`tools/probe/lgprobe.c` + `Makefile`，`make` 生成
`tools/probe/lgprobe`（不进内核构建）。它每个子命令只做一件事，单例、2 s 超时、canary。

    tools/probe/lgprobe info    只读：ABI 版本、GPU info、VRAM/GTT heap、sensor、固件版本
    tools/probe/lgprobe bo      VRAM/GTT BO 分配 + cpu_map + canary 写读校验
    tools/probe/lgprobe cs      在 GFX ring 提交最小 IB（一个 WB32 包），等 2 s fence
    tools/probe/lgprobe fault [hole|unmap]
                                IB 的 WB32 目标指向未映射地址：
                                 hole  = 只 reserve VA、从不映射（页表无 PTE）
                                 unmap = 映射后 unmap（PTE 被清、页表页仍在）

IB 编码取自内核自己的 ring test（loonggpu/loonggpu_pipe.c）：
`LG2XX_SCMD32(OP_WB32,0), addr_lo, addr_hi, value` 四个 dword。
VA 映射粒度必须用 `gart_page_size`（本机 16384，不是 4096），否则 kernel 的
VA ioctl 直接 -EINVAL —— 这是第一次跑 cs 失败的原因。

2026-11-08 首次实测（模块 a868f6a，7.1.7-aosc-main-16k）结论：

- `info`：info 全部可用；GPU_TEMP 传感器 -EINVAL，GFX_ME/GFX_PFP 固件版本
  -EOPNOTSUPP，XDMA 版本返回 0/0。
- `bo`：VRAM（16384 B，heap=VRAM）与 GTT 均分配、cpu_map、canary 校验通过。
- `cs`：seq_no=1，fence 2 s 内 expired，ctx state3 干净（flags=0 hangs=0
  reset_epoch=0），且 GPU 真的执行了 IB —— 目标 BO 的 canary 从 0xA5A5A5A5 变成
  0x5A5A5A5A。dmesg 无新增。
- `fault hole`：提交本身"成功"（fence 到期、无 errno），**fault 是异步到的**
  （约 40 ms 后由 IH 报出），随后驱动判为不可恢复 → CPIPE quarantine → 自动恢复：
  reset path 1、policy 0 退休未证明的 xdma 域、post-reset gate 通过、display
  suspend/resume、reset(1) succeeded。证据见 results/P3-FAULT-*/dmesg-late.txt。
- `fault unmap`：同样异步 fault，但驱动判定"该 VM 最近删除了这个地址"，按
  counted-and-dropped 处理、**不 quarantine**（1/64）。设备保持可用。

**注意**：fault 的返回码不能作为"没 fault"的证据 —— lgprobe 看到的是提交/fence，
内核看到的是稍后到达的 IH 中断。判 fault 必须看 dmesg（results 里的 dmesg-late.txt
就是为此保留的）。


## 13. lgprobe 追加：fence-probe 与 alias-write（task-62）

    tools/probe/lgprobe fence-probe    同一 ctx 连提 3 次 WB32，逐 10 ms 记录
                                       "fence 信号" 与 "canary 落盘" 的先后
    tools/probe/lgprobe alias-write    两个 render fd 把同一 VA 映射到各自的 GTT BO，
                                       各写一次 WB32，看写落在哪个 BO

### fence-probe 结论（2026-11-08，a868f6a）

- 3 轮：seq_no=1/2/3，每轮 fence 在 t=10 ms 内信号，同一个 10 ms 采样点上 canary
  已由 GPU 写好；loonggpu_cs_query_fence_result 每轮 RETIRED=1 ERROR=0 error=0，
  confirmed=1/2/3 随 seq 推进，seq_epoch=current_epoch=1。dmesg 无新增。
- 因此 loonggpu_cs_query_fence_status 的 expired=1 是"超时内信号了"（libdrm 出参
  语义），不是"超时"。P3-CS 里"expired=1 但 IB 已执行"是正常的：fence 由 CP 消费完
  ring 后的 WB32+DBAR(+INTR) 触发，本来就晚于 IB 的执行。
- 与 fault 用例的区别：fault 用例里 fence 也是先信号、fault 晚约 40 ms 由 IH 报出，
  这是 ring fence 只跟踪 CP 消费、DBAR 不 drain 图形管道（见
  gfx_ring_emit_fence_gfx 注释）的既有语义，不是 fence 缺陷。客户端必须知道：
  fence 信号不等于该提交的 GPU 访问已结算。
- debugfs loonggpu_fence_info 在 /sys/kernel/debug/dri 下，非 root 读不到
  （permission denied）；UAPI 的 loonggpu_cs_query_fence_result 给了等价且更多的
  信息（RETIRED/ERROR/confirmed/epochs），故以它为准。

### alias-write 结论（E1 写方向）

- 两个 fd（各自 ctx/VM/PASID）都请求 VA 0x200000 并成功映射到自己的 GTT BO；
  A 写 0x11112222 后只有 BO_A 变；B 写 0x33334444 后只有 BO_B 变。
  没有交叉、没有 fault、dmesg 无新增。
- 判定：两个 VM 在同一 VA 上是隔离的，VA 到 BO 的翻译按 VM 走；"两个客户端共用
  同一 VA 翻译"的最坏情形被否定（在 distinct VM 范围内）。
- 未定：本实验里每个 fd 的 vmid 与 pasid 都不同，所以无法区分翻译键是 vmid 还是
  pasid —— 要区分需要"同一 vmid 的两个队列"或"两个 VM 强制同一 vmid"，当前 UAPI
  不具备，H1/H2 的键本身仍 UNRESOLVED。


## 14. lgprobe guard：E11 guard page 实验（task-66）

    tools/probe/lgprobe guard <mid|end|guard|nop|empty>

把一个 IB 放在页末尾（最后一个 dword 结束于页边界），第二页按模式决定是否映射：

    mid    IB 在页内偏移 16，下一页不映射（对照：IB 本身可执行）
    end    IB 结束于页边界，下一页映射（对照：位置本身不改变行为）
    guard  IB 结束于页边界，下一页不映射（E11 本体）
    nop    单个 4 字节 NOP 结束于页边界，下一页不映射（最小合法 IB，预取最敏感）
    empty  0 字节 IB（应当被准入拒绝，用于区分"非法 IB"与"预取"）

### 2026-11-08 结果（HEAD a868f6a）

- mid：IB at 0x104010，执行成功，canary MATCH，dmesg 无新增。
- end：IB at 0x107ff0（= 页尾 16 字节），执行成功，canary MATCH，dmesg 无新增。
  —— 说明"IB 恰好结束于页边界"本身没有问题。
- empty：准入按预期拒绝（IB admission refused (-22)、Failed to process the buffer
  list -22），**但随后进程永久挂在 ttm_eu_reserve_buffers（D 状态）**。这是一个独立的
  驱动缺陷，与 E11 无关，见下。
- nop / guard：**已运行**（E11-RESULT-20261108-204411，在 empty 的挂起修好之后）。
  - nop：4 字节 NOP 恰好停在页边界、下一页不映射 —— **执行成功、fenced、canary MATCH、无 fault**。
    这是对预取最敏感的形状。
  - guard：16 字节 IB 结束于页边界、下一页不映射 —— **执行成功、fenced、canary MATCH、无 fault**。
  - 结论：**CP 没有越过 IB 末尾取指**，guard 页是防御性而非必需（include/loonggpu_hw_contract.h 的
    SUB-02 条目已据此改为 HW-observed；findings 的 SUB-02 按 R2 复核判 refuted）。
  - 范围限制照旧：这是**所测两种形状**的证据，不是对所有长度的证明。

### 发现的缺陷（不是 E11 的结论，但更重要）

loonggpu_cs_ioctl 在 loonggpu_cs_parser_bos() 成功（缓冲区已被
lg_ttm_eu_reserve_buffers 预留）之后才调用 loonggpu_ib_admit()；而
reserved_buffers = true; 写在 admit 之后（loonggpu/loonggpu_cs.c:1603）。admit 拒绝时
goto out -> loonggpu_cs_parser_fini(&parser, r, false)（:1621）-> **跳过
ttm_eu_backoff_reservation**（:870-872），预留永久泄漏。

后果：被拒绝的提交所涉及的 BO 保持 dma_resv 锁定，任何后续操作（客户端自己的
bo_va_op UNMAP、另一个共享该 BO 的提交）都会在 ttm_eu_reserve_buffers 永久阻塞，
进程进入不可杀的 D 状态。本次实测：pid 33774 lgprobe，wchan=ttm_eu_reserve_buffers，
utime/stime 长时间不增长。

修复方向（供驱动 owner）：把 reserved_buffers = true; 移到
loonggpu_cs_parser_bos() 成功之后、loonggpu_ib_admit() 之前。


## 15. lgprobe E3-a / E3-b / E2c：队列槽位与 SDMA 容量探针（task-15）

    tools/probe/lgprobe e3-a [options]
    tools/probe/lgprobe e3-b [options]
    tools/probe/lgprobe e2c  [options]

这三个子命令走 `/dev/kcd` UAPI（`include/kcd_ioctl.h`，Makefile 把驱动树
`include/` 加进搜索路径），不是 libdrm 的 GFX 路径。它们创建的是 **inactive 队列**
（`queue_percentage=0`）：KCD 仍会分配进程槽位、VMID 和（SDMA 的）分配器 id，但不会
`MAP_QUEUES`，所以固件看不到任何队列，也不需要把 ring 映射进进程 GPUVM。这是 canary
装置（GPU-mapped ring）就绪前唯一安全的构造；verdict 行会明确写出 firmware
namespace/isolation 需要 canary 阶段，本工具不把 CREATE 期测量当成硬件结论。

    e3-a  一个进程连续 CREATE COMPUTE 队列直到失败，记录第几条失败 + errno
    e3-b  父进程先建满并保持存活；fork 出的子进程（新 mm → 新 KCD process/PASID）
          重复同样构造。比较两边失败点：相同 → per-PASID；子进程 1 条就失败 → 共享
**VER-03 内存注册要求（task-65）**：队列的 ring 与 read/write index 必须是本进程
通过 KCD ALLOC_MEMORY_OF_GPU 分配并 MAP_MEMORY_TO_GPU 注册过的 GPU-VA 区间；
匿名 mmap 的 CPU 指针不在 p->bo_interval_tree 中，CREATE 会返回 -EINVAL
（dmesg：queue index pointers are not in a mapped KCD allocation）。e3-a/e2c 已改为
与 e3-active 相同的分配/映射路径；不要用“把校验放宽”来让旧探针通过。

    e2c   连续 CREATE SDMA 队列直到失败；同时用 LOONGGPU_HW_IP_DMA count 与 XDMA
          firmware instance 数估计引擎数，按 H16（engines x per-engine，默认 8）
          算期望容量并对照

选项（放在子命令前后都可以）：

    --device PATH         DRM render node（ACQUIRE_VM 用；默认 /dev/dri/renderD128）
    --kcd PATH            KCD 字符设备（默认 /dev/kcd）
    --gpu-id N            KCD gpu id（默认取 KCD 报告的第一个 node）
    --max-queues N        CREATE 尝试上限（1..64，默认 64）
    --per-engine N        H16 的每引擎 SDMA 队列数假设（默认 8）
    --results DIR         结果目录（默认 lgprobe 同级 results/）
    --observability PATH  loonggpu_observability 文件（默认
                          /sys/kernel/debug/dri/0000:00:06.1/loonggpu_observability；
                          不存在时 glob /sys/kernel/debug/dri/*/loonggpu_observability）
    --dry-run             只打印将执行的步骤；不开任何设备、不发任何 ioctl

结果写 `<results>/<case>-<timestamp>.log`（时间戳 UTC），stdout 打印同样内容；末尾是
可直接粘进账本的 `RESULT <case> ...` 行（每步 OK/FAIL、errno、关键数字），例如：

    RESULT E3-a create ok created=16 first_failure=17 errno=-ENOSPC
    RESULT E3-a destroy ok destroyed=16
    RESULT E3-a obs fault_total=0->0 delta=0 ... queue_submit=0->0
    RESULT E3-a verdict refused-at-17 => KCD per-process cap (16 slots); ...

判定表（与 cases/E3-a.md、E3-b.md、E2c.md 对应）：

| 观察 | 结论 |
|---|---|
| E3-a 第 9 次 CREATE 失败 | CREATE 期就是全局 8 槽（H3 的反面） |
| E3-a 第 17 次失败（-ENOSPC） | CREATE 期是 KCD 每进程 16 槽；8 槽硬件上限未在此路径生效 |
| E3-b 两进程失败点相同 | CREATE 期命名空间 per-PASID/per-process |
| E3-b 子进程第 1 次就失败 | 槽位共享（device-global） |
| E2c created == engines x 8，下一次 -ENOMEM | H16 的 8/引擎 与池容量一致 |
| E2c created < engines x 8 | 实际每引擎队列数小于 8（或引擎数更少） |
| E2c 先撞 -ENOSPC | KCD 每进程队列上限（16）先于 SDMA 池耗尽；池容量 >= 16 |

安全边界：

- `--dry-run` 不 open 设备；验收用它，不用它做实验。
- 真实运行要 `run_case.sh` 包装 + 逐项授权（cases/E3-a.md / E3-b.md / E2c.md 的
  授权项）；单例执行，出现 fault/hang 按 AGENTS.md §6.1 隔离。
- 这三个命令不提交作业、不写门铃、不碰 reset；observability 只读。
- 活动队列（canary）阶段尚未实现：需要先把 ring BO 通过 KCD memory UAPI 映射进进程
  GPUVM，再打开 `queue_percentage>0`；不要手工改命令行绕过这个顺序。

活动队列（canary）装置见第 16 节：e3-active / e3-cross 子命令。

## 16. lgprobe E3-live：active 队列 + canary（task-16，E3 真正判据）

    tools/probe/lgprobe e3-active [--queues N] [--domain gtt|vram] [options]
    tools/probe/lgprobe e3-cross  [--queues N] [options]
    tools/probe/lgprobe e3-gate [--wait-ms N] [options]
    tools/probe/lgprobe e3-fault [options]
    tools/probe/lgprobe e3-teardown-timeout [--wait-ms N] [options]
    tools/probe/lgprobe h14-inactive [options]
    tools/probe/lgprobe e4b-wptr [options]
    tools/probe/lgprobe e9-events [--events N] [options]
    tools/probe/lgprobe e10-writeback [--packets N] [options]
    tools/probe/lgprobe guard <mid|end|guard|nop|empty> [--dry-run]

**MM-06 硬件判别式（appendix B.5）**：树内所有上板 GPU 访问都用 GTT BO，唯
一的 VRAM BO 只做 CPU canary，所以带 bit48 的 VRAM 数据页 PTE 从未被覆盖。
e3-active --domain vram 把 ring/index/canary 都改为 KCD VRAM BO，再做同一条
WB32 canary；--domain gtt（默认）是对照。判据：canary 落地 + rptr 前进 ⇒
bit48 PTE 成立；fault_total 增长或 submit -EINVAL/-EFAULT ⇒ 真缺陷，探针会打印
BO VA/domain 并抓 dmesg 的 fault addr/vmid。using_ram=1 的 A/B 构建由 Lead 跑。
UAPI 不暴露 vram_base_offset/gmc.mc_mask，探针以 gpuvm_base/limit + BO VA
作为对照键，并在输出中明确标为 UNAVAILABLE。

第 15 节的 e3-a/e3-b 建的是 inactive 队列，测不到 admission 与硬件隔离。这一节的命令
建 **active** 队列（`queue_percentage=100`），驱动会在 `LGKCD_IOC_CREATE_QUEUE` 内提交
`MAP_QUEUES`，固件真正调度：ring 是经 KCD memory UAPI 映射进进程 GPUVM 的 GTT BO，
canary 由一条 WB32 包写入（与 `cs` 子命令相同），完成判据是 canary 落地 + read pointer
前进。详细装置、判据与授权项见 cases/E3-live.md。

    e3-active  单进程控制：创建 N 条 active COMPUTE 队列，各写一条 WB32 canary 并轮询
    e3-cross   两 PASID 判据：父进程先建 id 0..N-1 并保持，fork 子进程（新 mm => 新
               KCD process/PASID）也建同一组 id，交替写各自的 canary；两边都完成
               => per-PASID；子进程 CREATE 失败或一方停住 => 全局/塌陷
    e3-gate    NEW-5 提交门判据：先建一条 active 队列，sleep --wait-ms，再提交一次
               WB32；用于在队列已存在时观察隔离窗口，而不是被 setup 阶段挡住

### e3-gate（NEW-5，为什么需要单独的命令）

上板 E6 实验发现：隔离期间 e3-active 在 **setup 阶段**就以 -EIO 失败
（CREATE_QUEUE / ACQUIRE_VM 比 NEW-5 的提交门更早被拒），所以提交门从未被
触发，submit_refused 一直是 0。这不是门错误，而是测试时序错了：必须在
fault 之前把队列建好，再等隔离窗口，然后提交。

    tools/probe/lgprobe e3-gate [--wait-ms 4000] [options]

流程：建一条 active COMPUTE 队列 -> sleep --wait-ms（默认 3000 ms）-> 读
submit_refused -> 提交一条 WB32（复用 e3-active 的构造与 SUBMIT_QUEUE）->
读 rptr/canary 和 submit_refused 前后值。

判别式（真机，外部注入 fault）：

1. 起 e3-gate --wait-ms 4000；
2. sleep 期间另起 lgprobe fault hole 触发不可恢复 fault / CPIPE quarantine；
3. e3-gate 的 SUBMIT_QUEUE 应返回 **-EAGAIN**，且
   /sys/kernel/debug/kcd/admission 的 submit_refused **+1**；
4. 不注入 fault 的对照运行应 canary 落地、rptr 前进、返回 0。

--dry-run 只打印步骤，不 open 设备、不 sleep。结果为 RESULT E3-gate ...
行；若 setup 仍以 -EIO 失败，说明 fault 注入早于 CREATE，探针会明确打印这是
setup 被拒而不是提交门。--wait-ms 上限 600000。

### e3-fault（KCD 侧 fault 归因，H11 的缺口）

H11 只观测过 DRM 侧 fault；KCD 是 compute 主力路径，必须有自己的归因观测。

    tools/probe/lgprobe e3-fault [options]

建一条 active COMPUTE 队列（只建 ring，不建 canary），把 WB32 写到 ring BO
之后的未映射 VA（target = ring_va + 32768），发布并 SUBMIT_QUEUE；5 秒内轮询
loonggpu_observability 的 fault_total / fault_kcd_side /
cpipe_soft_recovery* 前后值，并打印 dmesg 中的 GPU fault detected ... pasid、
offender pasid、CPIPE quarantined 归因行。

失败形态：5 秒内 fault 计数不涨 => RESULT E3-fault 打印 no fault，不要在没有
observability 文件时下结论（会打印 UNAVAILABLE）；submit 自身错误单独打印，
不能和异步 fault 混为一谈。

### e3-teardown-timeout（P3-07 -ETIME 真机路径）

P3-07 的 -ETIME 语义（超时不假装成功、对象保留可重试）此前从未在真机走到。

    tools/probe/lgprobe e3-teardown-timeout [--wait-ms N] [options]

建一条 active 队列，sleep --wait-ms（期间外部注入 fault），读
/sys/kernel/debug/kcd/teardown 四计数，DESTROY_QUEUE 一次并打印返回码；若为
-ETIME 再 DESTROY 同一 id 一次并打印；再读四计数（timeout/named_leak/
retry_ok/retry_fail）前后值。

失败形态：两次 DESTROY 都成功 => not-observed（隔离窗口没落到拆除上）；
setup 返回 -EIO/-EAGAIN 说明 fault 注入早于 CREATE；四计数不可读打印
UNAVAILABLE；若队列仍 created，探针不进行第三次 destroy，明确留给 KCD
process teardown。

### --queue-type N（H14/E8：MQD queue_type 编码）

    tools/probe/lgprobe e3-active --queue-type 0x10
    tools/probe/lgprobe e3-gate   --queue-type 0x10

--queue-type 只影响 e3-active/e3-gate 建队列时写入 MQD 的 queue_type（默认
0x0=COMPUTE）。H14 要试 0x10 之外的编码，观察 CREATE 是否被驱动/firmware 拒绝；
若 CREATE 返回 -EINVAL/-EOPNOTSUPP，探针按 setup 失败打印 errno，不能把“编码被
拒”误读成“队列容量不足”。--queue-type 对 e3-cross 不生效。

### H14-inactive（安全变体：不直接改 MQD 活跃位）

    tools/probe/lgprobe h14-inactive [options]

用 queue_percentage=0 建队列，让驱动自己算出与逻辑状态一致的 MQD；再往该非活跃
队列提交一条 WB32 并等待 --timeout-ms。判据：canary 仍为 0、rptr 仍为 0、无 fault
=> not-executed，说明固件认活跃位；若 canary/rptr 变化 => EXECUTED，说明活跃位
只是驱动记账。失败形态：CREATE 返回 -EIO/-EINVAL 是 setup 失败；若仍有 fault，
按 fault 计数单独报告，不把“没执行”与“fault 后停住”混为一谈。

### E4b-wptr（wptr 范围语义）

    tools/probe/lgprobe e4b-wptr [options]

建一条 active KCD 队列，依次把 64-bit byte wptr 写成 size(16384)、size+4(16388)、
2^32-4，每次 SUBMIT_QUEUE 并读 rptr。判据：rptr 前进 => 固件按自由运行计数消费；
不动 => 该值是硬边界/被拒。失败形态：doorbell 返回错误单独打印；若 rptr 已经非
零，打印 before/after，不能把“之前已消费”误判成本次消费。

### E9-events（事件环 signal/wait 栅障）

    tools/probe/lgprobe e9-events [--events N] [options]

CREATE_EVENT type=SIGNAL、auto_reset=1，循环 N 次 SET_EVENT + WAIT_EVENTS（1 s
超时），统计 complete/timeout/fail。判据：timeout 或 fail 非零 => 高频 signal/wait
存在丢失/缺栅障；全 complete => 该路径没有观测到丢失。失败形态：CREATE_EVENT 失败
按 setup 失败；WAIT_EVENTS 返回错误与 wait_result=FAIL 分开计数。

### E10-writeback（fence 与最后写回）

    tools/probe/lgprobe e10-writeback [--packets N] [options]

一条含 N 个 WB32 的长 IB（默认 256）提交到 GFX ring；1 ms 轮询 fence 与最终
canary，记录 t_fence/t_canary 及 qual_lag=t_canary-t_fence。fence 之后立刻
UNMAP 该 VA、换一个新 BO 映射到同一 VA、填 0 并再观察 200 ms，检测迟到写。
判据：qual_lag>0 或 late_write=1 => fence 早于输出完成，RETIRED 不可单独当完成
证据；否则只能写“本次未观测到 fence 早于写回”，不能升级为绝对结论。
失败形态：fence 或 canary 一直不出现 => inconclusive；reuse 的 alloc/map 失败单独
打印，不能把装置失败当成 fence 结论。

### E11-guard（IB 尾越界取指）

    tools/probe/lgprobe guard <mid|end|guard|nop|empty> [--dry-run]

沿用既有 guard 装置：guard/nop 让 IB 结束于页边界、下一页不映射；mid/end 是控制，
empty 是 0-byte IB 的 admission 控制。判据：guard/nop 在 IB 尾附近 fault => CP
越界取指；无 fault => 未观测到越界。失败形态：fault 只按 dmesg 归因行判断，
empty 被拒是预期控制，不是 prefetch 结论；E11 会制造 fault，必须在新模块（NEW-7
已修）上跑，NEW-7 之前不要执行。

内存与 ioctl（全部来自 include/kcd_ioctl.h）：

    ALLOC_MEMORY_OF_GPU {va, GTT|WRITABLE} -> handle + mmap_offset
    mmap(render_fd, mmap_offset) -> CPU 指针（写 ring / wptr，读 canary / rptr）
    MAP_MEMORY_TO_GPU {handle, gpu_id}
    CREATE_QUEUE {ring_base_address=va, ring_size=16384,
                  read_pointer_address=va+16384, write_pointer_address=va+16392,
                  queue_percentage=100}  # active；MAP_QUEUES 由驱动提交
    WB32 包写入 ring，发布 64-bit 字节写索引 wptr=(dword 索引+4)*4
    SUBMIT_QUEUE {queue_id} -> HIQ DOORBELL 包（LG200 无 doorbell aperture）
    poll canary BO + 64-bit 字节读索引 rptr
    DESTROY_QUEUE / UNMAP_MEMORY_FROM_GPU / FREE_MEMORY_OF_GPU

两个索引计数器各 8 字节、非重叠（ring+16384 / ring+16392）；构造依据见第 17 节。

判据表：

| 观察 | 结论 | 对 S5 的含义 |
|---|---|---|
| e3-active: canary 落地且 rptr 前进 | active 通路工作 | 可跑 e3-cross |
| e3-cross: 两进程同 id、每轮各自 canary/rptr 正常 | per-PASID | 静态分区可删 |
| e3-cross: 子进程 CREATE 失败 | 全局槽位 | S5 必须共享一个池 |
| e3-cross: 两边 CREATE 成功但一方停住 | 命名空间塌陷 | 禁止超配；记 UNRESOLVED |
| e3-active 控制失败 | 装置错误 | 不记 E3 结论 |

超时与清理（active 队列会让固件真的执行）：

- 每队列 canary/rptr 轮询上限 `--timeout-ms`（默认 2000）；整命令 watchdog
  `--timeout-s`（默认 120，SIGALRM 终止进程，KCD 进程销毁自动回收队列/BO）。
- `CREATE_QUEUE` 无法从用户态设超时：驱动 HIQ drain 超时兜底，外层用
  `run_case.sh --timeout` 再加 wall-clock；失败只记录、不自动重试。
- 正常路径按 DESTROY -> UNMAP -> FREE 清理；结果写
  `results/E3-active-<ts>.log` / `E3-cross-<ts>.log`，含 `RESULT` 行与两边 queue id。

安全边界：`--dry-run` 不 open 设备；真实运行必须逐项授权（cases/E3-live.md 的授权
项）、单例执行；出现 fault/hang 按 AGENTS.md §6.1 隔离。

## 17. E3 装置诊断（task-19）：DRM userq（可用参考）vs e3-active 构造

2026-11-09，纯离线读码 + 用户态改动，未上板、未执行任何创建队列的命令。
对照对象是 DRM 侧 CPIPE 用户队列（loonggpu/loonggpu_drm_userq.c + lgkcd/kcd_userq.c；
Mesa 在硬件上跑通）与 e3-active 走的 KCD HSA 路径（LGKCD_IOC_CREATE_QUEUE）。
目的：找出为什么 active KCD 队列的 WB32 canary 不落地。前两轮已排除的假设
（PGD=0、admission 关闭）不再重复。

### 17.1 差异表（按「能让 canary 不落地」的可疑度排序）

| # | 项目 | DRM userq（可用参考） | e3-active 旧构造 | 判定 |
|---|---|---|---|---|
| 1 | PASID→VMID 绑定 | 保留 VMID 后 lg_userq_schedule_vmid_bind 发 VM_BIND，失败即拒绝 CREATE；注释写明无绑定会在 foreign VMID 里取 ring 页 fault（drm_userq.c:703-753） | KCD 只 allocate_vmid() 记账，不编程 VM_BIND，队列保持 vmid 0（kcd_device_queue_manager.c:614-621,745-753） | 驱动侧差异，探针无法构造；若翻译键是 pasid→vmid 绑定，这一条单独就能让 canary 永不落地。最高 |
| 2 | wptr/rptr 语义 | 64-bit 字节索引；wr=ring-64、rd=ring-56（kcd_userq.c:53-65）；前端按 index >= queue_size、4 字节对齐校验（drm_userq.c:1004-1017） | 32-bit dword 计数；wr=ring+16388、rd=ring+16384，两者相邻 4 字节（固件若按 64-bit 写 rptr 会覆盖 wptr 低半） | 明确差异；已改 |
| 3 | 提交触发 | 发布 wptr 后经 HIQ 发 DOORBELL SCMD32{pasid,queue_id}（kcd_userq.c:203-227）；LG200 无 doorbell aperture（kcd_device.c:160） | 只写 wptr 内存，没有任何 doorbell/触发 | 明确差异；已改（SUBMIT_QUEUE） |
| 4 | MAP_PROCESS 时序 | 先单独发 MAP_PROCESS（PGD 当次从 VM root PD 读出），再单独发 MAP_QUEUE（kcd_userq.c:85-145） | 同一个 MAP_QUEUES HIQ 缓冲里先 MAP_PROCESS（全部进程）再 MAP_QUEUE（pm_fill_map_queues_buffer） | 保留为嫌疑；未改（同一命令流的顺序差异） |
| 5 | MQD 字段 | base=queue_va；length=size/4；rd/wr=计数器地址；queue_type=COMPUTE\|0x10；doorbell_offset=0（kcd_userq.c:46-83） | 同一 lg2xx_mqd 布局、同一 pm 包（kcd_mqd_manager_lg2xx.c:119-146）；LG200 doorbell_off=0 | 无差异 |
| 6 | queue_percentage | 无此字段，MQD 直接带 active 位 | 100 → QUEUE_IS_ACTIVE → MQD 0x10 | 无差异（>0 即 active） |
| 7 | ring_size / MQD length | 用户态要求 power-of-2、64B 对齐；length=size/4 | 16384；length=size/4 | 无差异 |
| 8 | IB/WB32 编码 | 用户态 MCS ring；cs 证明的是 GFX ring 的 WB32（0x10, lo, hi, value） | 同样 4 dwords 写 compute 队列 ring | 编码相同；但 compute 队列解析器接受 WB32 只有 GFX 证据 → 次要嫌疑 |
| 9 | 计数器位置 | ring 前 64 字节块内（ring-64/-56） | ring 后（+16384/+16392） | 无理论差异（MQD 存地址）；已改成非重叠 8 字节对，位置仍在 ring 后 |
| 10 | VA 采纳 | 用户态自己选 GEM VA | 探针假设 gpuvm_base+offset 并写入 MQD；KGD (*mem)->va = va（loonggpu_lgkcd_gpuvm.c:1768） | 读码一致；新增 e3-alloc 把回显/BO 内容变成测量记录 |

### 17.2 已改的构造（e3-active/e3-cross 共用）

1. LIVE_RPTR_OFF=16384、LIVE_WPTR_OFF=16392：两个 8 字节、非重叠的 64-bit 计数器；
   struct liveq.wptr 从 dword 数改为字节数。
2. live_queue_submit()：ring 内仍按 dword 索引放 WB32；发布 wptr=(at+4)*4 字节，
   然后 ioctl(LGKCD_IOC_SUBMIT_QUEUE) 让驱动发 HIQ DOORBELL 包。
3. live_queue_wait()：64-bit 读 rptr 与字节 wptr 比较；超时打印 raw
   canary/rptr/want，并新增 rptr_nonzero 计数（rptr≠0 说明固件消费过，=0 说明从未消费）。

### 17.3 下一次上板的读法（仍未授权，不要执行）

| 观察 | 指向 |
|---|---|
| canary 落地且 rptr==wptr(byte) | 构造差异 #2/#3 是根因 |
| canary 落地但 rptr 停在旧值 | 固件消费了但 rptr 单位不是字节（回到 KFD dword 模型，与 DRM 参考矛盾） |
| canary 不落地且 rptr=0 | 固件未消费：先查 #1（VMID 绑定，驱动侧），再看 #4（MAP_PROCESS 时序） |
| canary 不落地但 rptr≠0 | 固件消费了但 WB32 未执行：查 #8（compute 队列对 SCMD32 的解析） |

### 17.4 e3-alloc（本 task 新增，安全）

    tools/probe/lgprobe e3-alloc [--dry-run]

只做 ALLOC(GTT|WRITABLE) → mmap → 写/回读 BO → MAP → UNMAP → FREE，不建队列、
不提交任何固件命令。打印 request VA、args.va_addr 回显、handle/mmap_offset、
BO[0..7] 内容与 MAP 结果：把「探针假设的 VA == 驱动采纳的 VA」从读码结论变成测量
记录（va_addr 在 UAPI 里是 input-only；若被改写即异常）。

## 18. lgprobe e5-flush-scope：E5 失效范围与同步性装置（task-27）

    tools/probe/lgprobe e5-flush-scope [--model kcd|drm-userq|both]
                                      [--change remap|hole]
                                      [--iterations N] [--other-vmid N]
                                      [--flush-control PATH] [--dry-run]

本节的命令是 **E5 装置**，不是测试：task-27 只实现并跑 --dry-run，**没有**真实
执行过；真实运行要另开窗口、按 cases/E5.md 逐项授权，且先写清失败形态（下文）。
它回答 H9/H10 的一个问题：**映射变了以后，一次提交看到旧翻译还是新翻译，哪种
失效让它确定？** 这是 C7（失效覆盖范围）、C8（失效确认）和 C12（quiescence
判据）解阻的前置实验。

### 18.1 两个翻译模型（E1 已答，H1/H2）

| 模型 | 键 | 队列 vmid | 本装置的 own 模式 |
|---|---|---|---|
| KCD compute queue | PASID（MAP_PROCESS{pasid,pgd}） | 0（模型的一部分） | 宿主 FTLB vmid 0 |
| DRM userq | VMID（reserve+VM_BIND） | vm->reserved_vmid（1..3） | 宿主 FTLB 该 reserved vmid |

两种模型都在同一个 VM 里跑，共用一组 DRM BO/VA（KCD 队列只负责提交，不改变
映射；这一点让两种模型可以用同一套 old/new 观测）。

### 18.2 装置与内存布局

每个模型一次 setup（不按模式重建）：

    ring BO 32 KiB @ ring_base：前 64 B 是 DRM userq 的索引块（wptr @ +0，
                                rptr @ +8），其后 16 KiB 是 MCS ring
    old BO 16 KiB @ shared VA：初始映射，接收「旧翻译」的写
    new BO 16 KiB：remap 后映射到同一 shared VA，接收「新翻译」的写
    KCD 的 rptr/wptr 放在 ring 之后（base+16448 / +16456），不与 ring 重叠

**KCD setup 的顺序是 load-bearing**：打开 DRM fd 后先 probe_kcd_open()
（其内部 LGKCD_IOC_ACQUIRE_VM），**然后**才做任何 VA 映射。原因是
kcd_process_device_init_vm() 会转 loonggpu_vm_make_compute()，而它对「已经有
VA 映射」的 VM 返回 -EINVAL；第一次真跑就是在 BO 分配之后、ACQUIRE_VM 之前先
map 了 old/ring，于是 setup 死在 Failed to create process VM object。BO 分配
本身不建 VA 映射，所以可以先分配；**map 必须后置**。DRM userq 模型没有这个
约束。

队列只建一次：KCD 用 active CREATE_QUEUE（ring_base_address=ring_base+64，
ring_size=16384，queue_percentage=100，SUBMIT_QUEUE 门铃）；DRM userq 用
loonggpu_userq_create()（queue_va=ring_base+64），DOORBELL 发布 64 字节对齐的
字节偏移。每次提交是一条 WB32，目标是 shared VA。完成/分类看 old/new BO 的
第一个 dword：old 收到值 = walk 用了旧页（stale）；new 收到值 = 用了新页；
都没有 = fault 或写丢失。

### 18.3 四种模式（每次提交前发一次失效）

| 模式 | KCD 模型 | DRM userq 模型 |
|---|---|---|
| none | 不写 flush-control | userq none（门铃不失效） |
| own | vmid 0 | userq own（门铃失效 reserved vmid） |
| other | vmid <other>（默认 3） | userq other <other> |
| all | all（FLUSH_ALL） | userq all 或门铃默认（全部 vmid） |

flush-control 是驱动 debugfs 文件 <debugfs>/loonggpu_e5_flush，只有
loonggpu_e5_probe=1 时才存在；命令格式与语义见 loonggpu_debugfs.c 的注释。
它是**测试接口**，默认关闭，不改变发货路径。

### 18.4 每轮步骤

1. 清 old/new 首 dword；old 从 shared VA 解映射；
2. --change remap：把 new 映射到 shared VA；--change hole：不映射（留洞）；
3. 按模式发失效（KCD 直接写 flush-control；DRM 写 userq ... 后门铃）；
4. 提交一条 WB32 到 shared VA，轮询 old/new（--timeout-ms，默认 2000）；
5. 分类：old/new / fault（fault_total 或 fault_kcd_side 增量）/ none；
6. **control**：解映射 new、把 old 映回 shared VA、发 all（DRM 先
   userq default）、再提交一条 control WB32；必须落在 old。control 失败 =
   装置已脏，立即停止该模型，不带着残留状态跑下一个模式。

每模式默认重复 3 次（--iterations）。结果行：

    RESULT E5 mode=<mode> model=<kcd|drm-userq> change=<remap|hole>
        old=N new=N fault=N none=N submit_err=N

### 18.5 判据表（实验要测的，不是已测结论）

| 观察 | 含义 | 影响的 C 项 |
|---|---|---|
| none：old 命中 | walker 保留旧翻译，no-flush 不安全 | C7/C8：任何依赖方都必须等失效 |
| own/all：new 命中，other：old 命中 | 失效范围是 per-vmid 的，且 own 覆盖本队列 | C7：范围可按 vmid 收紧（但仍要 E5 判 PASID 键） |
| KCD own（vmid 0）也 new | 对 PASID 键，flush vmid 0 覆盖其 walk | C7：KCD 侧可用 vmid 0 |
| KCD own 仍 old，只有 all 才 new | PASID 键需要 FLUSH_ALL 或另一选择器 | C7/C8：不能按 vmid 收紧 |
| hole + all：fault 计数上升 | 失效把洞暴露出来（fault 是预期失败形态） | C8/C12：故障必须被计账/软恢复，不能静默重试 |
| 同模式反复 old/new 混合 | 同步性未定（flush 返回不等于 walker 停） | C8/C12：需 ack/quiescence，不能只看命令返回 |
| 提交/门铃超时且 rptr 不前进 | 队列停住（fault/quarantine 嫌疑） | 记录并停止，禁止盲重试 |

### 18.6 失败形态（必须先写清，按 AGENTS.md §6.1）

- **fault**：fault_total/fault_kcd_side 上升，或 dmesg 出现 fault。NEW-2 的
  软恢复现在会尝试自愈（计数 cpipe_soft_recovery*），但这不等于可以继续：
  记录 fault 前后的 observability、当前 mode/iter、old/new/rptr 原始值，写
  quarantine ledger；先用 control 验证设备还能用，再决定是否跑下一个独立模式；
  **同一模式不盲目重试**。若 fault 后 control 失败，整个 campaign 停。
- **hang**：--timeout-s 看门狗到期、或 old/new 都无值且 rptr 停在旧值；停止
  该模型，清理交给进程退出（KCD 进程销毁回收队列），记 quarantine。
- **不可判定（UNRESOLVED）**：old 和 new 都收到值；两者都无值但没有 fault
  增量；control 失败；flush-control 写入失败；observability 读不到。这些一律
  记 UNRESOLVED，不得当作“旧/新”结论。
- **装置脏**：control 没落在 old。停止，不跑下一模式；这通常意味着失效/映射
  状态没回干净，或 flushing 范围不是本装置以为的那个。
- **设备消失/quarantine**：设备节点不可用、observability 不可读、或 fence/
  门铃永久失败；停止 campaign，不做 reset 猜测。

### 18.7 与 C7/C8/C12 的关系

E5 的四种模式只产生证据，不改门禁。结论落地顺序仍是：E5 → 按结果收紧/保留
KCD 与 userq 的 flush 范围（C7）→ 把“依赖方发布前必须有 ack”门禁化（C8）→
用 acknowledged quiescence 替换 RETIRED 判据（C12）。在 E5 未跑之前，发货路径
保持现状：userq 门铃 flush-all、KCD 不依赖 vmid PGD、host flush 仍不完成票据。

### 18.8 授权与运行（task-27 未执行）

真实运行前置：loonggpu_e5_probe=1（产生 debugfs 控制）、隔离设备、单实例、
run_case.sh 包装、cases/E5.md 的逐项授权；先跑 --dry-run 核对步骤，再按
--model kcd --iterations 1 的已知安全子集开始。**task-27 只跑过 dry-run。**

**必须整条命令用 root 跑**：debugfs 控制节点是 0644 root:root，普通用户
access(W_OK) 预检会 fail-closed 退出码 2（debugfs 不接受 chmod 666，改权限不会
生效）。非 root 时预检会直接说明「需要 root」而不是只报 not writable。

### 18.9 第一次真跑之后的修正（task-28，尚未上板复跑）

2026-11-09 第一次真跑（--model kcd --iterations 1）在 mode=none 就看到 new=1，
并两次出现 present-mapping fault（addr 0x104040）。代码核对后的结论：

1. **确有一次隐式 flush，位置在 PT 更新 job 里，而不是用户态 unmap/map 路径**：
   - LG200 默认 vm_update_mode=-1 在 loonggpu_vm.c:4677-4692 解析为 0，即 GPU
     updater；每次 GEM_VA map/unmap 的 PT 写入是一个 VM-owned job（vm->entity）。
   - 该 job 走 loonggpu_ib_schedule() -> loonggpu_vm_flush()（loonggpu_ib.c:223）。
     对 VM-owned job，loonggpu_vm_flush_required() 在 loonggpu_vm.c:1320-1324 为真
     （submitted_gen < required_gen），于是 loonggpu_ring_emit_vm_flush() 在
     loonggpu_vm.c:1450 发出一条 FLUSH。
   - 这条 FLUSH 在同一 ring 帧里**排在 PT 写之前**；它把旧翻译从 TLB 清掉，随后
     job 才写新 PTE。于是第一次 walk 看到的总是新映射——mode=none 与“已 flush”
     不可区分。dmesg 的 vmid 4 pasid 32774 与该 VM 的保留 vmid 一致，说明这条
     flush 覆盖的正是队列使用的 vmid。
2. **control 为什么第一次就 dirty**：GPU updater 的 PT job 是异步的，map/unmap
   ioctl 返回不代表 PTE 已写；control 紧接 remap 就 FLUSH_ALL + 发 WB32，可能在
   PT job 之前执行，于是 control 落到不存在/旧的状态，自检失败。这个失败是装置
   的真实缺口，不是驱动错误。
3. **ring fault 0x104040 的来源**：ring BO 基址 0x100000，KCD rptr 偏移
   E5_RING_BASE_OFF + E5_RING_SIZE = 0x4040，所以 0x104040 是**读指针地址**，
   不是 ring 取指。make_compute 重初始化 PD 后，固件第一次写 rptr 命中旧的
   negative TLB 项，驱动走 “present mapping: flush and retry”，两次都自愈、无
   quarantine——这本身是 fault 处理有效的证据；但装置不该在测量前制造 fault。
4. **修正后的 E5 设计（probe 已改，未上板）**：
   - 前置 vm_update_mode=2（CPU updater）：PTE 在 ioctl 内同步写，不提交 PT job、
     没有隐式 flush。E5 的结论只对这个 updater 模式成立；CPU 写 PTE 的可见性属于
     E7，失败要按 E7 解释，不能混进 E5。
   - 先 prime 再改映射：每轮先 FLUSH_ALL，在 old 映射时提交一条 WB32 并确认 old
     收到（TLB 缓存旧翻译），再改映射、发模式失效、发测量 WB32。none 必须看到
     old；看到 new 就报 STALE-STATE-NOT-ESTABLISHED，整轮无效，不是 E5 结果。
   - setup 先 FLUSH_ALL、再建队列，并检查 fault 计数：setup 阶段任何 fault 增量
     都让本次运行作废（fail-closed），保证测量从干净计数开始。
   - control 在 CPU updater 下是同步确定的；第一次的 dirty 由上面的异步 job 竞争
     解释。

**状态**：probe 只跑过 dry-run；第一次真跑的结果不可作为 E5 结论，需要在
vm_update_mode=2 下按新顺序复跑。

**task-29**：E5 的 KCD 模型不再有自己的 ring/MQD 构造——queue 创建、ring 布局、
wptr 发布、DOORBELL 提交全部走 e3-active 抽出的 live_queue_create_at() /
live_queue_submit_to()（ring 页对齐、计数器紧跟 16 KiB ring 之后）。prime 失败时
打印 submit 返回码、target/ring/shared VA、wptr、rptr 前后值与是否前进、
old/new/want 原始值，不再只有一句字符串。


## 18. E7 / C10: CPU→GPU 写可见性（e7-visibility）

    tools/probe/lgprobe e7-visibility [--samples N] [--values unique|fixed] [options]

这是 E7/C10 的判别式：正常创建 active KCD 队列后，每轮由 CPU 通过 mmap 在 ring
里写一条合法 WB32，携带本轮唯一值（0xE7000000|i），发布 wptr 并 doorbell；
随后在超时内读 canary，分类为：

- ok：读到本轮值（CPU 写 BO 数据后 doorbell 即被 GPU 看到）；
- stale：读到之前某轮的值（需要显式写回/刷新）；
- missing：canary 仍为 0；
- timeout / wrong：单独计数；fixed 模式无法判陈旧，只作对照。

--values fixed 每轮写同一个值，是不能判断 stale 的对照组。探针不做故障注入，
只写合法 canary；每轮有超时，命令有 watchdog，超时退出而不是卡死。

**边界**：本实验覆盖 CPU 写 ring/WB32 数据后经 doorbell 的可见性，不覆盖
MQD/PTE 的原地改写——那条路径由 flush 契约和 E5 结论负责，不能用本实验代替。
**状态**：make/dry-run 通过；真跑由 Lead 在新模块上执行。





