# Xorg modesetting 软件显示回归

本项使用标准 modesetting DDX、CPU shadow framebuffer 和硬件光标，检查
X11 绘制、跨屏指针与退出恢复。它不证明 GLX、GPU 加速、BPIPE 性能或所有
RandR 模式切换正确。Xorg 的 legacy KMS ioctl 可以由内核 atomic helper
实现；不要因此宣称客户端使用了 atomic ioctl。

## 隔离环境

确认目标 DRM PCI by-path、运行模块版本、boot ID、连接器和原生模式，保存
内核日志、DRM state/clients 与驱动状态。仅在没有其他 DRM master 的情况下
启动；不要结束用户桌面。分配空闲 VT（VT_OPENQRY 参数是 int），保存原 VT。
使用未占用的 display 编号、独立配置/日志和权限 0600 的随机 MIT cookie，
禁止 TCP。不要在日志中输出 cookie，不修改系统桌面或 seat 服务。

设备配置示例（PCI 地址必须按机器核对）：

```ini
Section "Module"
    Disable "glamoregl"
EndSection
Section "Device"
    Identifier "DC-under-test"
    Driver "modesetting"
    BusID "PCI:0:6:0"
    Option "kmsdev" "/dev/dri/by-path/pci-0000:00:06.0-card"
    Option "AccelMethod" "none"
    Option "ShadowFB" "true"
    Option "SWcursor" "false"
    Option "UseGammaLUT" "false"
EndSection
Section "Screen"
    Identifier "DC-screen"
    Device "DC-under-test"
    DefaultDepth 24
EndSection
```

启动 Xorg 时显式传入 `-config`、`-logfile`、`-auth`、`vtN`、
`-nolisten tcp -noreset -extension GLX`。GLX 不在本项范围，关闭它可避免
系统 swrast 安装问题干扰诊断。若使用私有 `-configdir`，放入一份注释文件
`00-test.conf`；空目录可能被 Xorg 报告为无法读取。检查实际加载的配置、DDX
与 shadow 设置；不能只检查 socket 存在。所有客户端使用同一 DISPLAY 和
XAUTHORITY。设置完整测试截止时间及每条命令 timeout。

## 有限观察

1. 用 `xrandr --current` 获取实际 X 输出名称。它们可能与 DRM 名称不同，
   例如 X 的 HDMI-1 对应 DRM HDMI-A-1。设置两屏原生模式及明确布局。
2. 关闭本次 X 会话的 screensaver/DPMS，设置深色背景，在每个输出放置一个
   xeyes 和文字标签。等待用户确认图像完整、鼠标跨屏、眼睛跟随。
3. 运行有界软件绘制检查，例如
   `x11perf -reps 100 -repeat 1 -time 1 -rect500 -copywinwin500 -shmput500`。
   保存返回值和输出；这些速率不是 GPU 性能。核对 GPU 提交计数未增长。
4. RandR 模式变化与桌面 framebuffer 尺寸变化应分开验证。先保持现有
   `--fb WIDTHxHEIGHT`，只改变一个输出的已验证模式，再恢复；缩小/扩大共享
   framebuffer 是另一例，会重建缓冲并重新设置其他启用的 CRTC。
   每步保存命令耗时、Xorg 日志、DRM 状态和目视结果。
5. 正常结束客户端，再向 Xorg 发 SIGTERM，限时等待退出，恢复原 VT 和
   fbdev blank 状态。检查 DRM clients 为空、光标关闭，删除 cookie，确认
   两屏控制台无残留。超时后的 SIGKILL 必须单独记录，不能算正常退出。

命令超时不能因最终画面正常就计作通过，也不能仅据此判定内核死锁。
保留原始日志，先检查服务端线程是否阻塞、查询是否仍可响应、模式是否已部分
改变。只读查询可使用 `--current` 避免主动探测输出。恢复成功与失败用例的
原因分别记录；后续通过固定桌面尺寸的单变量对照及有界 syscall/内核跟踪
区分客户端等待、EDID 探测、缓冲重建和 modeset 路径。

驱动诊断中的 vendor overflow 位、像素时钟选择读回、Xorg 输入设备错误和
缺失字体等都要保存。视觉稳定不能消除寄存器语义的不确定性，也不能把输入
延迟自动归因于显示驱动。实际版本、结果、未决项及日志位置见工作区 WORKLOG。
