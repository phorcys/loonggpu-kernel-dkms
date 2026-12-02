# LG200 双屏 atomic 桌面验证

`loonggpu-kms-desktop` 使用标准 DRM atomic 及 dumb-buffer/PRIME 接口，把同一个大
framebuffer 的两个窗口送到两路已有的 active CRTC。它覆盖跨屏提交、不同源窗口、
两路完成通知及旧缓冲删除/重新分配；不创建 shader、IB、GPUVM 或私有 ioctl。

各布局、格式、导入路径和驱动版本的实机结果分别记录在工作区 `WORKLOG.md`。
主机 fixture、内核完成通知和目视反馈是不同证据，不能互相替代；也不能把一个
组合的成功推广到其它组合。运行前确认候选允许用户 DRM open。

## 前提与构建

使用支持整数 source window 和 8192×4320 framebuffer 画布的 v2 候选。
先确认两屏控制台均正常，退出其他 KMS 客户端。工具要求恰好两个 active CRTC，
且每路仅有 primary plane；活动 cursor/overlay 会被拒绝。两路使用现有模式和
路由，不更改 connector、MODE_ID 或原请求同步极性。

```sh
cc -std=gnu11 -O2 -Wall -Wextra -Werror tools/loonggpu-kms-desktop.c \
    $(pkg-config --cflags --libs libdrm) -o loonggpu-kms-desktop
python3 tests/verify-kms-desktop.py
```

主机测试编译真实工具和包含真实 producer 的 fixture，不打开 DRM 设备。

## 单次实机序列

先记录运行 ko srcversion、kernel log 起点和 DRM/debugfs 状态，确认是允许用户
DRM 打开的候选。使用当前设备节点，例如：

```sh
sudo ./loonggpu-kms-desktop /dev/dri/card0 horizontal
```

工具输出 output0/1 对应的 CRTC、plane、模式和源位置，不能未经核对就把 output0
等同于内屏。1920×1200 加 1920×1080 横排创建 3840×1200 画布；纵排用
`vertical` 创建 1920×2280 画布。每个 framebuffer 只用一个 BO，两路引用同一
FB_ID 和 pitch，第二路通过 SRC_X 或 SRC_Y 选择自己的窗口。未使用的画布区域和
行尾 padding 为灰色，两屏的窗口内均应有完整四边边框。

每一步收到 `DISPLAY` 或 `RECREATED` 后保存状态。对于已经验收的 DC 路径，优先在
事件和输出 fence 成功后读取实际 framebuffer 窗口、保存截图并与独立预期比较；
CPU 参考图不能当作实际输出。窗口读回通过后再输入下一步，不再常规请求用户目视。
物理链路现象无法通过读回确认时，另行协调人工观察。图案合同如下：

| 步骤 | 操作 | output0 | output1 |
|---|---|---|---|
| 基线 | 启动，先 TEST_ONLY 后一次完整 atomic 提交 | 白框；蓝/洋红/青/黄 | 黄框；红/绿/蓝/白 |
| 翻页 | 输入 `f` 回车 | 黄框；红/绿/蓝/白 | 白框；蓝/洋红/青/黄 |
| 释放旧缓冲 | 输入 `r` 回车，删除非活动 FB/BO 并重新分配填图 | 保持上一幅图 | 保持上一幅图 |
| 显示重新分配的缓冲 | 输入 `f` 回车 | 白框；蓝/洋红/青/黄 | 黄框；红/绿/蓝/白 |
| 恢复 | 输入 `q` 回车 | 原平面/控制台 | 原平面/控制台 |

四种颜色的顺序均为左上、右上、左下、右下。每步应完整、稳定，无跨屏图案串扰、
偏移、缺边或旧图残留。横排完成并恢复确认后，另起进程用 `vertical` 重复上述序列。
`r` 会检查 FB 删除、munmap 和 BO 销毁的返回值；任何失败均停止后续分配并尝试恢复。
`r` 不保证分配器返回相同的物理地址，需同时记录 debugfs 扫描地址，不把分配成功
称作物理地址复用证明。

## 完成与退出边界

初始和恢复提交是 blocking + ALLOW_MODESET；翻页是 NONBLOCK 且不允许 modeset。
每次真实提交同时请求两路 PAGE_FLIP_EVENT 和 OUT_FENCE_PTR。工具使用 libdrm
handler2 按 CRTC ID 收集事件，拒绝当前批次重复/未知 CRTC，并查询每个 sync_file
的 status 必须为 1；只收到一路事件、一条 fence、或一个错误 fence 都不能通过。
事件序号/时间戳及每路 fence status 会打印到日志。完成等待最多两秒，失败不重试。事件和输出 fence 由同一个 DRM 完成机制产生，
不是两个独立的硬件 DMA 退休证明；两路也不保证同一物理时刻换帧。

命令等待五分钟后会明确打印 input timeout 并尝试恢复。EOF、q、SIGINT/SIGTERM
也走恢复；信号处理只设置 sig_atomic_t，DRM 操作在主流程中执行。工具保存两路
原 primary 的十个可写属性，恢复时原样提交，再释放测试缓冲。保持原控制台及其
framebuffer 所有者存活，测试期间不运行另一个改变 KMS 状态的进程。恢复失败会
返回错误，移除测试 FB 可能使对应输出关闭，需按已知稳定驱动恢复流程处置。

超时后的事件 user_data 仍保留到 DRM fd 关闭，恢复使用独立的 completion 对象，
不会把迟到事件指向已退出的栈帧。同步 ioctl 本身及内核故障的恢复不由这个工具
保证；它不是 fault/reset runner。

主机 fixture 覆盖横/纵布局边界、不同屏幕尺寸、两种图案、画布空白与 padding/
末尾 canary、实际请求的对象/FB/source 属性、原属性恢复、构造失败不提交、两路
事件乱序、缺事件/缺 fence 的有限超时、重复/未知事件、错误 sync_file 状态、查询
失败、fence FD 清理及八种资源释放错误组合的首个 errno 保留。属性提交和 sync_file 查询用替身，事件解析走真实 libdrm
和 pipe；不冒充内核 atomic 接受、真实 fence、画面或扫描退休验证。

## 外部 DMA heap 与延迟输入 fence

导入路径要求包含 SG shadow scanout 及映射重复加锁修复（内核提交 `9f44fa1`
或包含该修复的后续版本）。仅有 `9ace95f` 的候选会在首次导入显示提交中自锁，
不能用于本测试。确认运行中的模块身份，不只检查工作树版本。
默认仍分配本地 dumb BO；加 `--dma-heap` 后，source 从独立的系统 DMA heap
分配，经 PRIME FD 导入 LoongGPU，然后用标准 ADDFB2 创建 framebuffer。
Source FB offset 为 256 字节，pitch 按 DC 的 256 字节要求对齐。CPU 写入均配对
DMA_BUF_IOCTL_SYNC START/END WRITE，关闭 imported handle 使用 GEM_CLOSE。
两屏引用同一个 imported FB，但驱动各自的 plane state 持有不同 shadow 目标。

下述软件 sync_file 自检独立于显示测试；每次实机测试的候选身份、布局、格式、
输入命令及目视结果应保留到日志中，不能只记录自检成功。

```sh
sudo ./loonggpu-kms-desktop --sync-self-test /sys/kernel/debug/sync/sw_sync
sudo ./loonggpu-kms-desktop /dev/dri/card0 horizontal \
    --dma-heap /dev/dma_heap/system --sw-sync /sys/kernel/debug/sync/sw_sync
```

第一条只创建软件 timeline 和 sync_file，验证 fence 先不完成、递增后完成；
它不打开 DRM 节点，不测试输入 fence 在 atomic 中的行为。工具引用的是 Linux
`drivers/dma-buf/sw_sync.c` 的 CONFIG_SW_SYNC 验证 ABI，不增加 LoongGPU ioctl。
若内核没有该验证节点，可先只指定 `--dma-heap`；`g` 会明确报告未执行。

在同一交互流程中增加以下操作；每一步仍先收取双屏目视反馈，再继续：

| 命令 | 行为 | 要验证的画面/记录 |
|---|---|---|
| `d` | CPU 改写当前 source 的相反 phase，再调用标准 DIRTYFB | 同一个 FB_ID 的两路图案均更新；此调用没有工具自己的事件/输出 fence，不能用提交返回代替目视 |
| `g` | 为下一块 source 提交 NONBLOCK、两路 IN_FENCE_FD，以及事件/输出 fence；producer 在 ioctl 返回之后才完成内容 | 日志先出现 `PENDING`，随后 producer `error=0 forced=0`；最终图案符合日志 phase，两路事件/输出 fence 均完成 |
| `c` | 关闭当前 source 的 CPU VMA、imported GEM handle 和 dma-buf FD，保留 framebuffer | 两屏保持图案；随后 `f` 或 `g` 切到另一块，再 `r` 释放/重新分配刚才关闭的 source |

`phase0` 对应 output0 白框蓝/洋红/青/黄、output1 黄框红/绿/蓝/白；`phase1`
交换两套图案。`g` 把非活动 source 先填成相反的旧 phase；只有在 NONBLOCK ioctl
返回、且 input/event/两条输出 fence 在接下来 150 ms 都未就绪后，主进程才通知
独立子进程：写目标 phase、结束 CPU access、递增 timeline。正确画面必须是
后写的 phase；仅看到事件不能排除驱动在 prepare 时复制了旧内容。

子进程在两秒没有收到正常指令时仍会释放输入 fence，并设置 `forced=1`。
这能让错误的阻塞 prepare 返回，但结果必须判失败，不把兜底释放当通过。子进程
CPU 写入失败也会释放 fence，向父进程报告 errno；本次失败后不继续翻页测试。
父进程最终关闭 timeline，未发信号的 fence 将由 sw_sync 关闭路径置错完成。
子进程四秒 alarm 是进程边界，不是内核 D-state 或 GPU 故障的恢复机制。不要将
此验证 timeline 用于长期生产同步。

`c` 后当前 source 已没有用户映射，不能再对它做 `d`；先切走再 `r`。工具对这种
误用报错并进入恢复，不偷偷换一块 source 继续宣称生命周期测试成功。

新增主机 fixture 使用实际工具、fork、共享匿名映射、pipe 和 libdrm 事件解码；
DMA/PRIME/atomic/SW_SYNC ioctl 为替身。验证了 source 非零 offset、CPU sync、
各分配失败后的清理、关闭 source 后保留 FB、两路 IN_FENCE 属性、正常延迟完成、
提前完成拒绝、错误阻塞的超时兜底与 producer 失败。它不证明 exporter 的真实
映射、实际 KMS fence 等待或显示内容。主机覆盖 XRGB8888 与 RGB565；实机覆盖
按格式分别记录。外部光标使用独立的 [光标测试流程](loonggpu-kms-cursor.md)。

## 保留导入 framebuffer 的系统睡眠

控制台恢复成功不能证明活动导入 framebuffer 和客户端在系统睡眠后仍可用。
使用上述外部 DMA heap 路径可单独检查这个合同，不需要创建 GPU 任务。
这是额外的真实系统睡眠实验，必须先与用户协调合盖及唤醒；普通关屏或模式
恢复不算系统睡眠证据。

1. 核对运行模块、两屏模式及无其他 KMS 客户端，启动导入缓冲测试并确认基线图案。
   保留原控制台 framebuffer 所有者和测试进程，记录 PID、进程启动时间、可执行
   文件及 DRM master 身份，并保存两路 FB_ID、源窗口和实际扫描地址。
2. 使用有期限、只响应一次新合盖事件的监听器。触发前重新核对上述进程身份、
   模块和睡眠计数；不重启测试程序、不重载模块。监听结束后释放临时 lid inhibitor，
   不修改系统持久策略。测试工具本身仍有五分钟输入超时，应在时限内完成观察。
3. 唤醒后核对同一 boot、成功计数恰好增加一、失败计数不变，以及内核的 deep/S3
   进入和退出日志。先确认原图案和亮度，再检查原客户端仍持有 master，保存恢复
   后的 framebuffer 和扫描状态。不要把日志中的无关设备恢复错误隐去。
4. 输入 `g`，验证恢复后的延迟 producer、两路事件及输出 fence，并目视确认新图案；
   随后输入 `d`，确认原导入源仍能经 CPU 同步和 DIRTYFB 更新两路画面。
5. 输入 `q`，检查恢复提交完成、进程退出和 clients 清空，最后确认两屏控制台。
   每一步都保留日志；出现失败先保存现场，不盲目重复睡眠。

这里验证的是静止导入画面跨睡眠及唤醒后的操作；睡眠发生时没有在途提交或
未完成的输入 fence。它不覆盖运行中的 compositor、GPU 工作负载、runtime PM、
不同 exporter、所有格式或多次循环，也不证明导入缓冲零拷贝或一般 DMA 退休。
具体版本和实际结果记录在工作区 `WORKLOG.md`，不从一轮通过推广整个 PM 合同。

## RGB565 格式

添加 `--rgb565` 可在本地 dumb BO 和外部 DMA heap 两条路径选择 RGB565；
默认仍为 XRGB8888。标志可与上述选项任意排序，重复或缺少参数会报错。
本地 BO 请求 16 bpp，导入 BO 按每像素两字节计算行距，均保持 256 字节对齐。
例如 3840 像素的横向双屏画布，RGB565 pitch 为 7680，而 XRGB8888 为 15360。

```sh
sudo ./loonggpu-kms-desktop /dev/dri/card0 horizontal --rgb565
sudo ./loonggpu-kms-desktop /dev/dri/card0 vertical --rgb565 \
    --dma-heap /dev/dma_heap/system --sw-sync /sys/kernel/debug/sync/sw_sync
```

图案及交互命令不变，红/绿/蓝/白/青/洋红/黄使用 RGB565 的准确端点值。
退出仍通过带 ALLOW_MODESET 的 atomic 提交恢复原 console framebuffer 与源窗口，
因此在原控制台为 32 位时必须额外目视确认文字颜色和清晰度恢复正常。

主机测试独立检查两种格式的像素值、横纵源窗口、非零 offset、padding/canary、
CREATE_DUMB bpp、ADDFB2 格式与行距，以及两种格式的导入失败清理和延迟 producer。
导入 fixture 使用 192 像素宽，32 位 pitch=768、16 位 pitch=512，避免两种格式
都落在同一个对齐行距而掩盖计算错误。这些 ioctl 为替身，不能代替实际显示验证。

## 双屏 atomic 光标

`cursor` 替代 `horizontal`/`vertical`，保持两屏现有控制台 primary，只修改各自
原本关闭的 cursor plane。工具按 possible_crtcs 与 type 查找两块不同的光标平面，
拒绝已占用、缺失或有歧义的路由；退出时原样恢复这些平面属性。要求两屏已激活，
没有活动的 cursor/overlay。此模式使用完整 atomic ioctl，不走 legacy cursor ioctl。

```sh
sudo ./loonggpu-kms-desktop CARD cursor
sudo ./loonggpu-kms-desktop CARD cursor \
    --dma-heap /dev/dma_heap/system --sw-sync /sys/kernel/debug/sync/sw_sync
```

两路光标共享一个 64×64 ARGB8888 framebuffer，pitch=256、offset=256，分别显示
在各屏中央。两个 buffer 使用不同 BO。原生 dumb BO 多分配一行，外部缓冲多分配
256 字节，保证最后一行在对象内；前缀填充为不同于光标的字节，检查错用零偏移的
情况。内核仍可能为各 plane 创建独立 shadow，不代表共享物理扫描地址或 zero-copy。

- phase0：黑底、白色两像素边框、青色四像素十字，两屏图案相同。
- phase1：黑底、黄色边框、红色十字，两屏图案相同。
- `f/r/g/d/c/q` 与 primary 测试相同；`g` 必须先保持旧 phase，只有 producer
  收到指令后才写目标 phase。每次真实 atomic 提交仍要求两路事件与成功输出 fence。
- `d` 必须确认两路光标都更新；`c` 后保持 framebuffer 引用，先切到另一块再 `r`。
- `q` 应移除两路测试光标，控制台文字保持原颜色和清晰度。

此模式不支持 RGB565、不同光标尺寸、source crop 或缩放，不验证透明 alpha 混合。
非零 framebuffer offset 与非零 SRC_X/Y 是不同合同；本测试 SRC_X/Y 始终为零。
主机 fixture 覆盖路由拒绝、只写光标属性及恢复、逐像素 ARGB/前缀/canary、两种
分配路径的尺寸和偏移、失败清理、正常/提前/阻塞/失败 producer。DRM/DMA ioctl
为替身；实际显示和 DMA 退休证据仍必须分别记录。
