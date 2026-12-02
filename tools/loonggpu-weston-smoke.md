# Weston 软件合成与 atomic KMS 验证

这项回归补充单独 KMS 工具：使用未修改的 Weston DRM backend，通过标准
atomic ioctl 驱动输出，使用 Pixman 和 Wayland SHM 客户端避免混入 GPU
渲染问题。它不代替 Vulkan WSI、GPU 加速桌面、IGT 或长期稳定性验证。
实际版本、命令、日志、目视结果和未决项记录在工作区 `WORKLOG.md`。

## 前置条件

- 已加载本轮待验证驱动，记录模块 srcversion、boot ID 和内核日志基线。
- 没有其他 DRM master 或桌面会话；不要为测试擅自结束用户桌面。
- Weston 支持 `--renderer=pixman`，具有 `seatd-launch`、`weston-simple-shm`
  和 `weston-presentation-shm`。使用私有 seatd 实例，不修改系统 seat 服务。
- 使用独立、归当前执行用户所有、权限 0700 的 `XDG_RUNTIME_DIR`；显式指定
  socket 名与配置路径，不复用已有桌面。明确指定目标 `--drm-device=cardN`，
  从 PCI by-path 解析，不能默认 card0 永远是目标设备。
- 记录启动的 PID，并设置整个观察过程的截止时间。停止时先终止测试客户端，
  再向 Weston 发 SIGTERM 等待其恢复 KMS 和 VT，最后回收私有 seatd。
  超时升级终止必须单独记录，不能算正常退出。

## 配置与启动

按实际连接器名称填写独立配置文件，例如：

```ini
[core]
backend=drm
renderer=pixman
idle-time=0
require-input=false
require-outputs=all-found
pageflip-timeout=5000
xwayland=false

[shell]
background-color=0x18324a
panel-position=top
locking=false
animation=none
close-animation=none
startup-animation=none

[output]
name=eDP-1
mode=preferred

[output]
name=HDMI-A-1
mode=preferred
```

在私有 `seatd-launch` 内启动 Weston，传入
`--backend=drm --renderer=pixman --drm-device=cardN --socket=lg-dc-test`
以及 `--config=配置绝对路径 --idle-time=0 --continue-without-input`。
使用相同 runtime 和 `WAYLAND_DISPLAY=lg-dc-test` 启动 SHM 客户端。
检查日志确实选择 Pixman、atomic KMS，以及各输出的预期分辨率；仅进程存活
或 socket 存在不能证明两屏成功启用。

## 观察序列

1. 启动 `weston-simple-shm -F xrgb8888`，确认双屏桌面完整、格式色条正确。
   Weston 16 的 `-F` 分支画的是静态格式测试图，虽然仍请求 frame callback，
   **固定色条不是卡帧证据**。省略 `-F` 才使用随时间变化的图案。
2. 启动 `weston-presentation-shm -f` 并保存标准输出。检查连续反馈的提交号、
   presentation sequence 和时间，不把刷新率上限当实际吞吐率。
3. 使用 Super/Win + 鼠标左键拖动窗口，跨越两个输出再返回。确认鼠标、窗口
   内容及移动后背景无残留，分别记录两屏反馈。
4. 按上述顺序正常退出，检查所有客户端已结束，DRM clients 和光标状态恢复，
   两屏控制台正常，增量内核日志没有新的驱动错误。

每步等待当前画面的目视反馈。测试窗口超时关闭后，不接受对过时画面的反馈
作为当前状态证明。保存 Weston、客户端、seatd、内核日志；EDID、输入设备和
主题警告单独记录，不隐去，也不自动归因为显示驱动故障。

presentation feedback 能证明这条客户端到 KMS 的完成路径持续推进；它不证明
驱动的精确扫描位置时间戳正确，也不能单独证明旧缓冲的所有 DMA 已排空。
本项使用本地 dumb scanout 和软件合成，不覆盖导入 dma-buf、显式同步或 GPU
渲染；这些应由各自测试独立验证。

## 活动桌面的真实睡眠

先完成当前桌面的目视基线，再与用户协调一次合盖、约 20 秒后开盖。
使用单次、限时的 lid 监听器和临时 `handle-lid-switch` inhibitor，避免外接
显示器改变 logind 的合盖策略；不修改系统策略，不自动重试或循环睡眠。
以实际 deep/S3 日志和 suspend 成功计数增量确认睡眠，不能用熄屏代替。

保留同一个 Weston 和 presentation 客户端跨越睡眠。记录二者及私有 seatd
的 PID、进程启动时间和 executable，检查 Weston 仍持有目标 DRM 设备。
通过 seatd 传递设备 fd 时，debugfs `clients` 的 opener 可以是 seatd；
不要要求该列一定等于 Weston PID。应核对已记录的 opener、唯一活动 master
和实际持有 fd 的 compositor，不能只放宽为“有任意 master 即可”。

保存睡前、发起睡眠时、唤醒后和退出后的 DRM 状态、内核日志及呈现日志。
唤醒后检查同一客户端继续产生新反馈，提交号和序列继续前进；跨输出移动时
序列属于不同输出，不能用一个全局严格递增断言替代逐输出检查。
另行目视确认动画、双屏桌面、跨屏鼠标和内屏亮度，再正常结束客户端、Weston
及私有 seatd，确认两路控制台无残留且临时 inhibitor 已释放。

单独检查唤醒附近的时间警告和长帧间隔。Weston 16 的 `weston_output_finish_frame`
在事件时间加一帧周期与当前时间相差超过一秒时打印 `time until next presentation`
警告，并把下一帧计划移到当前时间。该警告不能单独区分延迟读取的旧事件与
驱动时间戳错误；保存原始反馈和 PM 时间线，不通过修改时间戳或忽略日志消除它。
软件恢复推进和目视通过应与这类尚未定位的时序问题分别记录。

定位时可用独立 trace instance 记录 DRM vblank、事件交付和 PM 阶段，并限于
测试 compositor 的 DRM fd 跟踪 `read`。`drm_vblank_event_delivered` 表示向
文件队列交付，不能当成用户态已经读取。按 CRTC 和 sequence 关联原始
`drm_event_vblank`，比较事件内时间、入队时间、冻结/解冻和读取时间。
若同一事件在冻结前已带正确时间入队、解冻后才读到，保留其原时间；将它
改成读取时刻会伪造呈现时间。分析 syscall 的 realtime 与 DRM monotonic
时，必须分别采样睡前/睡后时钟偏移，因为 monotonic 不包含系统睡眠时间。
核对 trace 丢失计数，并注明 ptrace 对调度的扰动；退出后移除独立跟踪实例。

一次通过只覆盖该驱动版本、这组输出和软件合成客户端。它不证明输入 fence
或 GPU 作业在途时的挂起，也不代替 runtime PM、100 次循环或 GPU 加速桌面。
