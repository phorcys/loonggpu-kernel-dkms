# 通用 IGT KMS 检查

使用未修改的上游 IGT，补充自有工具和人工观察。这里的子测试使用标准 KMS
与本地 dumb buffer；不运行 Intel/Xe GPU 工作负载，也不证明 GPU 渲染、
导入 dma-buf、一般 DMA 退休或精确扫描原点正确。

## 构建与设备选择

发行版的 intel-gpu-tools 包不一定包含 tests。先检查文件清单，缺少测试时从
上游发行源码构建，记录来源、版本、归档 SHA256 和配置日志。例如 IGT 2.4：

```sh
meson setup build igt-gpu-tools-2.4 \
  -Dtests=enabled '-Dlibdrm_drivers=[]' -Dxe_driver=disabled \
  -Dchamelium=disabled -Doverlay=disabled -Ddocs=disabled \
  -Dman=disabled -Dtestplan=disabled -Drunner=enabled \
  -Doping=disabled -Dvalgrind=disabled
ninja -C build -j4 tests/kms_atomic tests/kms_flip tests/kms_cursor_crc
```

不需要把测试安装到系统。先使用 `--list-subtests` 和 `--describe`，再阅读选中
子测试及公共 fixture，确认其资源、模式、同步、超时和退出行为。编译成功
不等于测试通过；没有 CRC 支持时不能用跳过比较的方式宣称 CRC 测试通过。

根据 PCI by-path 解析实际 card 节点；不要假定始终是 card0。运行时显式设置
`IGT_FORCE_DRIVER=loonggpu`，并使用 `--device drm:/dev/dri/cardN`。前者使
DRIVER_ANY 接受尚未列入 IGT 驱动表的驱动名，后者限定目标节点。检查日志中
实际打开的设备。固定 `IGT_SRANDOM` 并保存值，清除会跳过检查的
`INTEL_SIMULATION` 环境设置。

## 分阶段执行

每个子测试单独进程，限定执行时间（以下用例可先取 50 秒），分别记录退出码、
dynamic subtest 结果、内核日志和恢复结果。前置条件是没有其他 DRM master、
模块版本已核对、相关引擎状态已记录。KMS 软件回归保持 BPIPE/CPIPE 禁用。
禁止在已有桌面占用显示设备时直接执行。

先运行控制用例：

```sh
IGT_FORCE_DRIVER=loonggpu IGT_SRANDOM=151152 \
  build/tests/kms_atomic --device drm:/dev/dri/cardN -e \
  --run-subtest test-only
```

该测试虽名为 test-only，仍有真实的准备 modeset、DPMS 和清理提交。
它通过读取 CRTC/plane 状态，验证 TEST_ONLY 没有改变已提交状态。
`-e` 使 kms_atomic 遍历可用 CRTC/输出组合；从 dynamic subtest 日志确认
具体覆盖了哪些连接器。

控制通过后，依次运行以下独立的 kms_atomic 子测试，每次核查日志后再继续：

- `plane-primary-legacy`、`plane-cursor-legacy`：atomic、legacy 和 universal
  plane 接口之间的状态一致性。
- `plane-invalid-params`、`crtc-invalid-params`、`atomic-invalid-params`：错误
  对象、模式 blob、尺寸与 ioctl 参数的拒绝行为，以及失败后原状态保留。
- `plane-invalid-params-fence`、`crtc-invalid-params-fence`：无效输入 fence 和
  输出指针；依赖 sw_sync，缺失时单独记为 SKIP，不能计通过。
- `atomic-plane-damage`：损伤区域属性及更新后的状态检查；不冒充像素 CRC。

随后用相同设备过滤器执行 kms_flip 的 `basic-plain-flip`、
`2x-plain-flip` 和 `plain-flip-ts-check`。保存测试选择的模式：双屏用例可能
选择共同支持的非原生模式，不能扩大为双屏原生分辨率覆盖。时间戳检查通过
只证明测试断言覆盖的序号/时间间隔关系，不证明硬件扫描原点。

上述基线无异常后，可增加以下显示生命周期用例，每例仍单独检查内核日志：

- `busy-flip`：等待一个 vblank 后连续请求两次翻页，第二次应返回 `EBUSY`。
  这里不提交 GPU 工作，不是忙碌渲染缓冲测试。
- `basic-flip-vs-dpms`、`basic-flip-vs-modeset`：翻页后立即关屏／关闭 CRTC，
  检查事件交付、关闭后的错误码和重新启用；对应双屏用例是
  `2x-flip-vs-dpms`、`2x-flip-vs-modeset`。
- `basic-flip-vs-wf_vblank`：翻页和等待 vblank 事件同时在途，检查各自完成。
- `dpms-vs-vblank-race`、`modeset-vs-vblank-race`：等待线程与关屏／模式操作
  并行，重新启用后等待两个 vblank，检查耗时在上游允许的帧周期范围内。
  IGT 2.4 的 join 不检查等待线程的返回值，因此不能声称验证了线程内每次等待
  的返回码和时长。

这些用例不进行系统睡眠。IGT 自身会对 DPMS/modeset 提前结束的 vblank 事件
修正零时间戳后再检查；这与不带模式变化的 `plain-flip-ts-check` 不同。
保留上游行为并如实记录边界，不能据此声称原始事件全部具有有效非零时间戳。

缓冲生命周期可用 `plain-flip-fb-recreate`、`flip-vs-rmfb` 和
`flip-vs-panning` 作进一步对照。第一个用例在同一 GEM 对象上通过
GetFB/AddFB/RmFB 重建 framebuffer ID，**没有重新分配底层 BO**；第二个在
翻页请求后删除 framebuffer，第三个在翻页请求后移动超宽 framebuffer 的
显示窗口。观察 ioctl、事件、时间戳断言及内核日志，不能将其成功扩大为像素
CRC 或硬件 DMA 退休证明。保存测试实际执行的迭代数，模式重设／链路训练较慢
时，固定时长内覆盖的次数可能很少。

不运行未审查的整套 tests。尤其不要把 suspend、hang/reset、Intel tiling
stress 或随机负载混入本组。出现失败时保留精确命令、种子、输入、日志和
恢复结果，隔离当前用例；不要为获得绿色结果修改 IGT 断言或无依据地重试。

## DRM lease 隔离与主控权

DRM lease 允许主客户端把选定的 connector、CRTC 和 plane 交给另一个客户端。
支持普通双屏 modeset 不代表租约对象过滤、撤销及 master 交接同样正确。
可在上述基线通过后，单独构建未修改的 `tests/kms_lease`，沿用设备过滤、固定
种子、每例独立进程和内核日志检查，但不传 kms_atomic 的 `-e` 参数。

IGT 2.4 文件头列出 i915/xe；实际公共 fixture 使用 `DRIVER_ANY`，Xe 缓存操作
有 `is_xe_device()` 守卫。确认所用版本的这些条件后，才选择以下通用路径：

| 子测试 | 实际检查 |
|---|---|
| `simple-lease` | 获租客户端创建本地线性 FB、设置模式、等待 vblank，再清理 |
| `lease-unleased-crtc`、`lease-unleased-connector` | 租约内对象可访问，租约外对象返回 `ENOENT` |
| `lease-revoke` | 拒绝无权撤销，主客户端撤销后不能再使用原显示对象 |
| `atomic-implicit-crtc` | plane/connector 的 CRTC_ID 不能引用未获租的 CRTC，TEST_ONLY 返回 `EACCES` |
| `possible-crtcs-filtering` | 租约中的 encoder/plane 掩码按可见 CRTC 重新编号 |
| `master-vs-lease`、`multimaster-lease` | 主控权交接影响租约权限，非当前 master 不能创建租约 |
| `implicit-plane-lease` | legacy 租约自动包含 primary/cursor，重复显式加入会被拒绝 |
| `page-flip-implicit-plane`、`setcrtc-implicit-plane`、`cursor-implicit-plane` | legacy 显式或隐式 plane 授权得到正确检查 |

带 dynamic 子测试的项目应分别确认 eDP 和 HDMI 的有效路由，不把一个输出通过
推广到另一个。无 dynamic 输出的项目按其内部资源遍历记录，不能虚构组合数。
`simple-lease` 的画图没有 CRC 断言；这些用例不覆盖实际 VR 合成器、同时运行的
两个渲染客户端、导入缓冲、租约跨睡眠或 GPU 任务。最终仍需确认控制台恢复。

## Framebuffer 创建、查询和所有权

单独构建 `tests/kms_addfb_basic` 和 `tests/kms_getfb`，阅读相应版本的 fixture
后选择下列通用检查。它们创建本地线性 dumb BO 和 FB 对象，不把测试 FB 交给
扫描输出；ADDFB 成功不等于任意 plane 都能显示该对象。plane 的 pitch 对齐、
源窗口、格式及模式限制仍由 atomic 检查和实机画面验证。

`kms_addfb_basic` 的确定性范围：

- `basic`、`no-handle`，以及 `unused-handle/pitches/offsets/modifier`：有效
  创建与删除、无句柄及多余 plane 数组成员的拒绝。
- `bad-pitch-{0,32,63,128,256,999,1024,65536}`：行距不足或使对象越界；
  这些输入不单独证明 DC 的 256 字节对齐规则。
- `size-max`、`too-wide`、`too-high`、`bo-too-small`、`small-bo`：XRGB8888
  与 RGB565 的容量边界。`size-max` 只在设备公布 C8 时验证其成功路径；
  不支持 C8 时其失败不能替代已支持格式的容量检查。
- `addfb25-modifier-no-flag`、`addfb25-bad-modifier`：非零 modifier 缺少
  MODIFIERS 标志，以及 INVALID modifier 的拒绝；Intel modifier 值只作为
  无效输入使用，并不测试 Intel tiling。
- `invalid-get-prop[-any]`、`invalid-set-prop[-any]`：FB 不是可通过这些
  接口操作属性的对象；`master-rmfb` 验证另一 file 不能删除不属于它的 FB，
  不应把标题解释成“只有 master 才能删除自己的 FB”。

`kms_getfb` 选择 `getfb-handle-{zero,valid,closed,not-fb}`、
`getfb-addfb-different-handles`、`getfb-repeated-different-handles`、
`getfb2-handle-{zero,closed,not-fb}`、`getfb2-into-addfb2`，检查元数据、对象
类型、删除后查询、独立 GEM handle 以及 GETFB2 结果重新创建 FB。
`getfb-repeated-different-handles` 实际使用同一个 fd 连续查询两次，检查返回
不同 handle；不要沿用其描述文字中的“different fd”作为测试范围。

`getfb-handle-protection` 与 `getfb2-handle-protection` 在 fork 的子进程中
降权，验证非 master 且无特权的查询仍可返回元数据，但 GEM handle 必须为零。
这不是跨用户读取像素内容的测试。每个子测试独立进程，保留权限变化和清理结果。

本组不包含 NV12、Intel tiling、GPU 提交或 `legacy-format` 的随机 bpp/depth
循环。没有运行的格式与随机维度单独留空，不把固定种子误写成已经做过 fuzz。

## 恢复与证据

记录原 VT；超时先 SIGTERM，有限等待后才升级 SIGKILL，并把升级单独记录。
退出后恢复 VT 与 fbdev blank，检查 DRM clients、光标状态、MMU fault、GPU
提交计数及内核增量日志。内核 ring 覆盖时用基线尾部重合确认日志连续性。
最后取得控制台目视确认。PASS、SKIP、FAIL、TIMEOUT 和尚未运行分别记录；
这组结果不代表所有 IGT、DC/KMS 或电源管理要求已完成。
