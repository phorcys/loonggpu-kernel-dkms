# 外部 dma-buf 光标测试

## 预乘 Alpha 对照

在本地 XRGB8888 背景的命令末尾增加 `--cursor-alpha`，输入 `c` 显示光标。
仅支持至少 384×128 的模式，不与 RGB565、source window 或导入光标组合。
沿用已验证的模式参数；不改变驱动或寄存器合同。

屏幕中央两块 64×64 白框区域：左为 CPU 合成参考，右为硬件光标。
每块从上到下为白、红、绿、蓝，从左到右 Alpha 为 0、64、128、255。
底图为相同的 8×8 灰色棋盘，光标 RGB 已乘 Alpha；参考用
`foreground + background * (255-alpha)/255` 合成，四舍五入到 8 位。
两块应肉眼一致：第一列只见底图，末列纯色，中间两列透出棋盘。
允许硬件整数舍入造成不可见的 1 LSB 差异，不以目视宣称逐位一致。
这验证 DRM 默认预乘合同，不预先断言硬件采用哪种混合方式。

该模式只接受 `c` 显示、`h` 隐藏、`q` 退出。隐藏后左参考应保持，右侧
只剩灰色棋盘；退出后确认两屏控制台恢复。每步停留等待反馈。
`tests/verify-kms-window.py` 验证端点、独立浮点合成 oracle、图案坐标和
非法参数；实际硬件混合与控制台恢复仍须目视确认。

## 导入光标生命周期

工具是已有的 `loonggpu-kms-flip`，追加最后两个参数
`--cursor-dma-heap /dev/dma_heap/system`。仅光标及替换对照缓冲从独立 DMA heap
分配，背景仍是本地 dumb BO；不指定参数时保留原本地光标路径。

要求运行包含 SG shadow 支持和映射重复加锁修复（`9f44fa1` 或包含该修复的
后续版本）的驱动，且允许 DRM open。仅有 `9ace95f` 的候选会在导入显示映射时
自锁，不可使用。运行前核对实际加载的模块；实机结果按版本和输出分别记录到
工作区 `WORKLOG.md`，以下命令本身不代表测试已经通过。

按现有方式传入已验证的模式及目标 CONNECTOR_ID，例如 HDMI 标准 1080p：

```sh
cc -O2 -Wall -Wextra -Werror tools/loonggpu-kms-flip.c     $(pkg-config --cflags --libs libdrm) -o /tmp/loonggpu-kms-flip
sudo /tmp/loonggpu-kms-flip /dev/dri/card0     1920 2008 2052 2200 1080 1084 1089 1125 148500 pp CONNECTOR_ID     --cursor-dma-heap /dev/dma_heap/system
```

替换 CARD 和 CONNECTOR_ID 后执行，每一步停下收取目视反馈：

| 输入 | 应观察到的结果 |
|---|---|
| 启动 | 完整白框四色背景，尚无光标 |
| `c` | 中央黑底白框青色十字，64×64 |
| `x` | 同位置改为黄框红十字；旧光标 GEM handle 已关闭，另分配的绿框洋红缓冲不应显示 |
| `m` | 黄框红十字移到右上角，中央无残留 |
| `l` / `b` | 左上 / 右下角只显示对应的四分之一 |
| `o` | 完全移出后无光标残留 |
| `c` / `h` | 移回中央完整显示，然后隐藏 |
| `q` | 退出后核对控制台及另一块屏幕，确认无残留和花屏 |

该工具退出时关闭目标 CRTC，再释放 DRM fd；没有保存和显式恢复原 atomic
控制台状态。必须确认控制台客户端重新接管后的画面，不能把进程退出当作恢复成功。
本地路径已有目视证据不代表导入路径通过；内屏和 HDMI 分别执行。

导入图像为 ARGB8888，64×64，pitch=256、offset=0，匹配 legacy cursor ioctl
内部创建 framebuffer 的合同。它不覆盖 atomic cursor 的非零 offset 或显式输入 fence。
写图案严格配对 DMA_BUF_IOCTL_SYNC START/END WRITE，完成后 PRIME 导入，
解除 CPU 映射并关闭原 dma-buf FD；之后仅由 GEM/plane 引用保持 exporter 存活。
释放导入 handle 使用 GEM_CLOSE，不使用 DESTROY_DUMB。

`x` 的新分配不保证复用旧物理页；目视及 ioctl 返回也不能单独证明硬件 DMA
完全退休。此路径通过 DRM legacy-to-atomic 转换进入与原生 atomic 光标相同的
driver prepare/update/cleanup，但没有本工具自己的输出 fence 或光标翻页事件。

主机 `tests/verify-kms-window.py` 同时验证原有本地/source-window 路径和新导入
producer：三套图案逐像素 ARGB 值、CPU ownership 顺序、原 FD 关闭、GEM 清理、
五个准备失败点、末尾 canary 及非法命令行。DMA/PRIME ioctl 和映射为替身；
实际显示、CPU cache 一致性、exporter 生命周期和硬件退休仍须实机验证。
