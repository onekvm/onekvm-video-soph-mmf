# Cube HDMI 采集通路

[English documentation index](../en/README.md) | 简体中文

NanoKVM Cube（SG2002）的视频使用 **LT6911 HDMI → CSI → VI**。H.264、缩放和
变换经 VPSS 再送 VENC；具备 packed-source 能力的驱动允许同尺寸 H.265 直接使用 VI 帧。
Core 走绑定 H.264/H.265，不读原始帧。改采集、绑定、释放或 HDMI 探测前先读本文。
验收数据和试验过程记在工作区 `docs/`，不要把流水账写回这里。
本文描述 cvi_mpi 运行时 `soph-mmf.so`；不依赖 cvi_mpi 的 `soph-v4l2.so` 见
[v4l2-backend.md](v4l2-backend.md)。

## 内存布局与失败清理

使用 lazy-CMA 设备树时，`ion-region` 只保留 2 MiB，视频缓冲须由
`soph_sys` 的 `ION_HEAP_TYPE_CUSTOM` 路径进入 `onekvm_lazy_cma`。
只请求 `ION_HEAP_TYPE_CARVEOUT` 的旧模块不能配这份设备树；即使内核
release、vermagic 和包版本前缀相同，也不表示分配接口匹配。构建、部署和
重启验收须同时核对启动设备树、实际加载的模块和用户态后端，不能只更新
内存中的模块后忽略磁盘及镜像里的版本。

真实出画后，`/sys/devices/platform/onekvm-lazy-cma/stats` 应记录视频分配，
`/sys/kernel/debug/ion/cvi_lazy-cma_heap_dump/summary` 应包含 VI/VPSS/VENC
缓冲；仅看 `CmaTotal` 或模块加载成功不能证明视频用了正确的堆。

VI 在首次打开设备时初始化 raw-dump 队列和 worker。`SetChnAttr` 已登记
通道、但 VB 分配失败或尚未 `EnableChn` 时，显式停用和最后一次 close 都
必须能够清理，不能访问未初始化的链表或 work。停流结束后先同步取消
worker，再排空剩余释放队列；下一次 EnableChn 复用已初始化的空队列。

模块包提供 `/usr/libexec/onekvm/vi-lifecycle-smoke disable|close`
验证这两条提前退出路径。
只在 Core、watchdog 和其他 VI 使用者停止后运行；测试设置设备和通道属性，
不启动采集。验证后恢复 Core 和 watchdog，并核对网页实际出画及内核日志。

## 本地芯片信息

PCIe 固件初始化必须先直接核对 UXC 寄存器 ID `17 04 83`，不能只凭板型或
`/run` 缓存选择刷写路径。第六档补丁仅用于已审核程序：需要写入时双读整片，
核对前 `0x6000` 字节 SHA-256，持久备份后才写。未知程序保持原样；写后再次
双读整片，核对目标程序哈希和其余区域不变，才允许复位桥片。已经匹配的五页
只读检查后返回，不重复刷写。该路径不适用于 Pro 或 LT6911C/D。
hook 按后端相同的地址特征和顺序识别 C、UXC、D：C、D 和其他 UXC 修订不碰 Flash 并返回成功，
交给后端驱动；只有读取失败或未知硅片才使初始化失败。初始化失败只让采集不可用，
`onekvm.service` 以 `Wants` 依赖它，Core、网页和 SSH 照常启动。

Cube／Lite／PCIe 的 LT6911 由 MMF 用户态后端访问。完成芯片探测后，将实际
`chip_id`、`board_id`、`driver` 原子发布到 `/run/onekvm/lt6911_info/`，文件只读，
芯片型号为 `lt6911c`、`lt6911uxc`、`lt6911d` 或 `unknown`。ADB／SSH 可直接 `cat chip_id`；
也可使用统一 CLI `onekvm-cli show video`。发布只复用探测结果，读文件不探测 I²C、
不读取 Flash、不复位芯片，也不启动采集。缓存位于每次启动清空的 RAM 中，Core
退出后保留最后一次探测结果；尚未探测时目录可以不存在。

停止采集时按实际硅片 ID 探测 C（A000/A001 `16 05`）、UXC（8100/8101
`17 04`）、D（E100/E101 `21 02`），每次探测均关闭对应寄存器窗口；错误或未知
ID 不启动采集、不开放 EDID 写入。i2c-4 上 `0x2b` 应答而 `0x2c`、`0x44` 均不应答
是原厂的 D 地址特征：此时先开 E0EE 探测 D，确认后不再写 C/UXC 的 80EE；否则
仍按 C、UXC、D 顺序。地址只决定顺序，型号仍以寄存器 ID 为准。Core 启动 15 秒后
仍打不开采集源时，状态 `hdmi_error` 为 `video_unavailable`，网页显示视频后端不可用，
之后每 5 秒重试一次。D 的 E080..83 是固件版本，不能用来识别硅片。
探测结果供传感器、EDID 与信息缓存共用；状态请求和活流不重复读取内部 ID。

时序快照按硅片选择单独寄存器图，不再混读后选取最大尺寸。C 使用 D2 HDMI、
C2 CSI；UXC 使用 85 active-size 和停止采集时的 86 RX；D 使用 E0 外部计数，
水平按 SDK 的半像素单位换算。宽高重复一致且完整读取／清理成功后才发布。
D 的时序读取、kick 和 CSI arm 不执行 C/UXC 的 80EE、805A、8010、D283 控制。
PCIe 复位后 UXC 至少静默 250 ms，C/D 或尚未识别的芯片至少 2500 ms；这只是
参考实现的最小访问窗口，不保证 HDMI 已锁定，也不代表 D 已通过 SG2002 实机验收。

D EDID 使用独立 E0/E1 Flash 协议，只访问 SDK metadata 区 0x8000–0x8fff。
写前双读整个 4 KiB metadata 扇区，相同 EDID 跳过擦写；保留板卡字符串及其他
metadata，写后核对整个扇区。成功／失败都尝试所有退出步骤并关闭 E0:EE。
此擦除范围遵循 SDK 协议和宿主模型，仍须 D 实机确认。永久写入完整暂停采集；
PCIe 复位应用，Cube/Lite 明确要求物理电源循环；没有 D RAM writer 或 MCU 程序升级。
D 的 EDID GET 只读缓存，缓存缺失返回暂不可用，不在活流重新打开 Flash 窗口。
PCIe 的验证写入及成功复位保留对应 Flash 缓存；Cube/Lite 在本进程内继续报告原先
加载的值，直到物理电源循环。复位失败使缓存失效，不能据已保存值推断已激活。

Pro 使用内核驱动管理芯片，机型初始化将同一 `/run` 路径链接到
`/proc/lt6911_info`。SG2002 不创建或模拟 Pro 的可写电源／EDID proc 接口。

## 拓扑

```text
HDMI 源
  → LT6911 (I2C)  → MIPI CSI
  → VI            → VPSS phy chn 1 (sc_v1)
  → VENC H.264    → reader 线程队列
  → encoder_read_packet → Core videoLoop → WebRTC
```

| 角色 | 职责 |
|------|------|
| HDMI watcher | 在 source 内跟随分辨率和热插拔。Core `videoLoop` 空闲时不会替 MMF 探 HDMI。 |
| 绑定编码器 | `BindVideoSource` + `ReadEncodedVideo`。活路上不要调 `source_read`。 |
| VENC reader | 唯一的 `GetStream` 所有者。参数集、IDR、改 FPS/码率都在这个线程、两次取流之间做。 |
| 受管截图 | `source_snapshot` 复用已有 VPSS，另开 JPEG。扩展不得再开第二个 MMF source。 |

持续自适应的纯码率/QP 更新不请求 IDR，也不重复写入相同 QP 参数；它们保持参考帧链。只有实际 FPS/GOP 变化沿用重同步请求，启动、丢帧恢复和显式请求仍各自处理关键帧。否则每次调码率都会制造大关键帧突发，干扰弱网反馈。

VBR 的 `MaxBitRate` 是码控目标，不能作为实际输出流量的硬上限。复杂画面快速位移时，
帧级 QP 可以先达到配置上限，实际码率仍超出目标；Coda 的 HVS 宏块量化也会使帧头 QP
与整帧平均 QP 不同。排查需同时记录真实码流大小、QP、编码／收流帧率、发送积压和 CPU，
不能从界面设置值推断实际负载。放宽 QP 或调整宏块码控阈值会改变画质，必须单列代价；
一次实验仍有停顿时不能称已解决，也不据此改默认参数。额外取流和逐帧 RC 日志只用于
诊断，不能代替同条件、真实播放器下的延迟收益表。

H.264 的新 `MaxBitRate` 从下一帧进入码控（osdrv `495d985` 起的 `soph_vc_driver`）。
此前要等下一个自然 GOP 起点：GOP 300 时最长 5 s，强制 IDR 还会把计数清零。H.265 AVBR
每个统计周期（≤ 20 帧）重算。上限低于画面在 QP 48 下所需码率时，只靠 QP 压不住
（107 运动页 1 Mbps 上限下仍有 2.5 Mbps），所以有上限（手动码率或自动码率给出的上限）
时开启厂商 PSKIP 跳帧：码率缓冲超出约 1.1 s（H.264）/ 1.2 s（H.265）的上限码量就编
跳过帧，代价是编码帧率下降。跳过帧只能计入码率缓冲，不能进 RC 模型（osdrv `ed61172`），
否则模型把它当成省下的预算，QP 降到 18–20，变成约 1 帧/s。实测见
[v4l2-backend.md](v4l2-backend.md#码率上限)。

H.264 和需要缩放、镜像、翻转的输出使用 **VI→VPSS→VENC**，由 VPSS 做 UYVY→NV21。
`SYS_Bind(VI,VENC)` 可以 ioctl 成功，但解开 VI→VPSS 后 Preraw `IntCnt` 会停在 0，
`EncodedFrame=0`。双绑 VI→VPSS+VENC 会在几块 UYVY 池耗尽后变成 `VENC waitq is full`。

## H.265 原始帧直通

直通仅接纳输入／输出同尺寸、不超过 1920×1080、无镜像或翻转、尚无 JPEG 消费者的
H.265 编码器，并要求 `soph_vc_driver` 的只读 `hevc_packed_source=Y`。
旧驱动、缺失能力或 `ONEKVM_HEVC_VI_DIRECT=0` 使用 VPSS；不能仅按版本或机型推断支持。
驱动逐帧配置 packed／NV21 布局，并仅对 HEVC 的这几种格式放行源格式切换；
保留 H.264 的格式变更拒绝和其他格式检查。

启动前，sample-common 的 `CVI_VI_SetChnAttr` 经链接包装器为上述尺寸设置一帧最新
VI 队列，并使用三块 VI 私有 VB，覆盖 DMA、最新帧缓存和 VPSS 三个同时存在的所有者。禁止在 VI 运行时修改属性。直通关闭 VPSS 输出通道，
保留 VI→VPSS online 连接供前端正常运行；不做 `SYS_Bind(VI,VENC)`，不双绑消费者。
VPSS 线程仍有少量接收／释放工作，不能称为完全关闭 VPSS。

唯一 reader 以 `GetChnFrame` 借用 VI VB，按真实 UYVY 布局（行距按 16 字节对齐）
描述物理地址，再手动 `SendFrame`；不映射、复制或 invalidate 整幅原始图像。
reader 按缓存输入 FPS、目标 FPS 和 VI `u32TimeRef` 在提交前选帧，丢弃的原始帧立即归还。
VENC 的 FPS 仍描述转换后的实际输出；不得丢弃编码后的 P 帧来代替原始帧降帧。

手动模式启用 `bIsoSendFrmEn`，没有绑定编码线程。此时 fd 可读只说明已提交输入，
`GetStream` 必须使用正的有界等待完成硬件中断；沿用绑定模式的零超时会反复返回 BUSY。
RC／IDR 请求只能由 reader 在整帧完成后执行；单独参数集不是硬件完成边界。
独立参数集暂存到首个 VCL AU；`ReleaseStream` 成功且确认该帧完成后才归还 VI lease。
即使发送超时也不能提前释放可能仍由硬件读取的帧；关闭或切回 VPSS 时须成功 ResetChn 后才能归还。
厂商 `ResetChn` 拒绝仍在接收的通道（`Chn N is not stopped`），对 H.26x 也只检查状态；未完成的帧
先 `StopRecvFrame` 再 `ResetChn`，按丢帧处理并清掉暂存的参数集。直通是手动送帧，没有 SYS bind
worker，提前停止不会留下 worker。若直接 ResetChn 失败就返回，会跳过整个拆除、VI lease 不还，
后端只能反复重置 HDMI，H.265 停在 0 fps，直到重启 Core。送帧后必须取回码流才释放 vcodec 锁：
只送不取会让同一进程和下一个进程都卡在 `EnterVcodecLock`，重启 Core 也无效，只能重启设备。
网络、加密和慢客户端只持有复制出的压缩 AU，不持有原始 VI 缓冲。

截图、JPEG、CPU 像素读取或无信号占位先停止并 join 直通 reader，再切回 VPSS，
切换成功前不得改变输入布局或释放原始帧。回退后同一编码器生命周期保持 VPSS，
避免抢占截图和反复切换；停止／重建编码器后重新判断。截图须先让出直通，再记录
VPSS 的原运行状态，不能把直通时关闭的 scaler 当作整个视频空闲。

## 绑定路径

- `StartRecvFrame` 必须在 SYS bind 之后。否则 `enable_bind_mode` 仍为假，bind kthread 不会起来。
- 绑定 VPSS→VENC 时 `bIsoSendFrmEn` 必须关掉。绑定路径从不 `SendFrame`；打开隔离后编码计数涨、`GetStream` 队列为空。
- 首 AU 到达前不要因 VI `FrameRate=0` 走 `maybe_rebuild` 或打 LT6911 `80ee`。
- HDMI watcher 的初始信号可能晚于 WebRTC 建链。source 重开（包括 EDID 操作）、新绑定，以及同一 VENC 从占位切回 VI 时，都要建立独立的 5 秒首帧窗口；旧 `cached_signal=0`、旧 reader 时间戳或恢复中的 timing 样本不能缩短它。窗口内 watcher 不探测 LT6911、不重建 VI，包路径等待新 AU；超时后才回到有界失锁恢复。1.5 秒只用于已证明活流的停顿。从占位恢复仍须至少三包新 AU、跨越 30 ms，再请求新 IDR 后发布；不能用窗口或时序样本替代真实帧确认。
- 绑定后超过首帧窗口仍完全没有 AU 时，必须撤销绑定时乐观设置的 `cached_signal=1` 并启动静默失锁探测；不能无限期只请求 IDR。HEVC VI 直通与 VPSS 路径相同：重建不成功就切回 VPSS 送无信号占位，不能为等重武装一直保留直通。Core 启动时就没有 HDMI 信号的场景，保留直通会让 H.265 一直 0 fps、每秒约 14 次 `vi_sdk_get_chn_frame NG`，网页一直停在“正在连接视频”。连续 CSI `0x0`、HDMI 仍报当前尺寸时，仅在有绑定消费者且 VI DMA 运行时累计软件重武装样本，不能把参数固定成 `false` 导致恢复门永远打不开。软件恢复重开 source 时不能用旧的 HDMI active-size 计数推断 CSI 已锁定并跳过 `lt6911_start_csi()`。完整 PCIe GPIO 复位后的重开则可以保留真正恢复的桥片锁定。
- 失锁后 PCIe 被动探测未读到时序（`wait_for_signal`）时，重建的接收端仍给一次首帧窗口并把 `cached_signal` 置 1，只为让 watcher 不碰 LT6911；对外的 `source_signal_present` 在 `awaiting_hdmi_timing` 且 `hdmi_waiting_for_signal` 时必须报无信号，直到真实 AU 确认。否则状态会在画面没有任何帧的约 5 s 内翻回“已连接”，网页的无信号判断收不到，WebSocket 播放会显示缓冲进度条。
- PCIe 冷启动在 CSI 武装前探测 HDMI 2.5 s，并采纳 UXC 接收端 `0x8680/0x867e` 的早期尺寸（`0x86a3` 尚未报 `0x55` 锁定时就已有效；VI 未启动，读取安全；仍要求两次一致）。只读 0x85 计数时，这一阶段恒为 `0x0`，开机必然回退 640×480 再盲扩，冷启动约 12–37 次 `isp_err_chk`；改后 107 信源 1080p／640×480 冷启动均直接按实际尺寸启动，0 次。优先用窗口内稳定/最大的合法 timing，其次用 `/run/onekvm/last-hdmi-input` 记住的活路分辨率，再才回退 640×480。绑定 640/720×480 bootstrap 时不要把 `cached_signal` 设成 live，否则 watcher 要等占位路径才会 grow 到 1080p，WebRTC 会先锁在 640 SPS。
- 活路 HDMI watcher 用静默探测：只读 0xd28b/0x85ea/0xe08c 计数，不写 `0x80ee`、不打 `D283`。PCIe 640/720×480 bootstrap 在还没有消费者时也静默探测。完整快照用于 CSI/VI 启动前，以及已进入占位、VI 不再接收真实帧的断信号恢复期；C 和 UXC 都必须核对占位阶段及 MMF 实际已解绑 VI→VPSS，不能单靠 `awaiting_hdmi_timing` 或 PCIe 的等待标志推断安全。重新绑定即停止完整快照，先给新采集首帧窗口。
- 冷启动若已经读到桥片锁定的合法时序，无消费者时不要仅凭静默计数暂时为零就把接收端盲目升到 1080p；这会破坏已锁定的 720×480 输入。只有 fallback bootstrap 才需要空闲 grow 探测，或者等绑定消费者后以真实 AU 判断。冷启动实测得到的 640×480（`initial_input_measured`）同理不得盲扩：107 信源 640×480 时盲扩到 1080 会持续报宽度不足，直到消费者到来才缩回。
- Cube WAVE4 进程里只有一个 H.264/H.265 worker。绑定后不要 `DestroyChn` / `StopRecvFrame` 切换 H.264↔H.265。要换编码走设备视频设置的 `ResetVideo`（先 unbind）。
- RustDesk/RTSP 共用绑定主路；info 报实际 codec。

## 热路径

活流两帧之间队列经常为空。热路径只做：等 reader，再 `take_ready`。

不要在活包路径上：

- 读 `/proc/cvitek/vi`（整份 dump 会把 60fps 打成 30–50）
- 读 `/proc/cvitek/vi_dbg`（会 `msleep` 并卡住 CSI）
- 对活着的 1080 或更高探 LT6911 I2C（`80ee` 会打乱前端）
- `submit_h26x_frame`（CPU 帧拷贝）；直通 reader 的原生物理帧 `SendFrame` 除外
- `augment_keyframe`（IDR 已带齐 SPS/PPS 时）

VPSS 路径是 VI VB → VPSS VB → VENC；H.265 直通为 VI VB → VENC。
两条路径都没有用户态原始像素 `memcpy`。
`GetStream` 必须在 `ReleaseStream` 前把压缩 AU 拷出驱动缓冲，这是唯一必要的码流拷贝。
reader 先检查所有 pack 的长度、偏移和容量，再把 AU 直接拷进可复用 vector；
队列、`take_ready_h26x_into` 与 `encoder_take_packet` 逐级移动所有权，不再经过独立 scratch。
Core 的 `Bytes::from_owner` 持有该缓冲，发送完成后由 `encoder_free_taken_packet` 归还
reader 的共享池。池最多保留 3 个、每个 capacity 不超过 1 MiB 的缓冲；队列仍最多 16 个 AU。
归还后的 vector 保留有效长度，下一次只按实际包长 resize，不能每帧清零整个 1 MiB。
已取走的包可以比编码器活得更久，因此归还必须持有池的 shared owner，不能访问已销毁的编码器。

Core / `wait_ready_h26x_packet` 不要用 `std::condition_variable::wait_for`（musl/riscv64 会立刻返回），也不要 `FUTEX_WAIT_PRIVATE`（会丢唤醒，16 槽 reader 打满后变成 VENC 60 / Core 1 FPS）。现行等待使用 eventfd + poll，保留 deadline、40 ms 超时和 stop 检查；只有 eventfd 创建失败时才回退 1 ms 轮询。

MMF 资源策略仍为一路 H264/H265 加一路 JPEG。双 H264、双 H265 的第二次独立分配
返回 `RESOURCE_BUSY`；两个客户端订阅同一主码流属于分发测试，不能当成双硬件编码。
缓冲复用和事件等待保持 H264、H265、H264 + JPEG 的帧率与编码参数，不改变压缩码率。
性能测量须区分 MMF ABI 与网络分发：单 H26x CPU 未测到明确增益，混合编码的 H264
取包等待缩短；Core 分发和 VNC 调度的收益不能归因于硬件编码变快。JPEG 改为 fd
事件等待的独立候选没有测到明显收益，未保留。JPEG 的事务门禁和长等待锁范围见下文。

## VENC reader

同步绑定模式的 fd 就绪条件必须同时满足：已有编码帧，且 `sem_send` 已发布可取的
stream。仅看 `u32LeftStreamFrames` 会在 worker 发布之前提前返回可读，导致非阻塞
`GetStream` 反复 BUSY；仅看信号量又可能抢走 worker 的初始启动 token。poll 只观察
这两个条件，不消费 token；异步、隔离发送和非绑定路径保留原来的队列计数语义。

H.264/H.265 的用户态 MMF runtime 按通道缓存 pack 占用的物理页映射，最多 256 项、
4 MiB。`GetStream` 为每个 pack 固定映射，`ReleaseStream` 解除固定；LRU 只淘汰未固定
的映射，防止同一 AU 后面的 pack 使前面的视图失效。超限或全部固定时使用一次性映射，
成功 reset/destroy 后清空。JPEG 保留一次性映射。缓存不改变缓冲所有权，也不能替代
内核在发布 DMA 输出前的 cache invalidate/flush。

内核同步绑定 worker 的 pack 描述数组随通道上下文预分配，容量为驱动的
`MAX_NUM_PACKS`；逐帧取流和释放只复用该数组，退出 worker 后才可销毁通道。
编码器字符设备每次 open 另有独立的 ioctl 暂存数组，使用现有的通道 ioctl
信号量保护，包括共享 fd、dup 和不同 open 的并发调用。它只借给
`CVI_VENC_GetStreamInto`，复制回用户态后仍由文件对象持有，失败时不能 vfree；
最后一个文件引用释放后再 kfree。原 `CVI_VENC_GetStream` 的分配所有权不变，
供其他内核调用者使用。用户态结构和 ioctl ABI 不变，JPEG 暂存描述仍清零。
`prealloc_bind_packs`、`prealloc_ioctl_packs` 默认为真且加载后只读，可分别关闭
做对照；不能在运行中切换缓冲所有权。

独立线程 `GetStream`。用户态有界队列最多 16 个 AU，只吸收同步 CryptoDMA/发送的短暂调度停顿。
队满时不能等消费者，否则约 50 ms 的停顿就会把背压传回 VPSS 并触发 `VENC waitq is full`。
reader 必须立刻丢掉陈旧链、在两次 `GetStream` 之间请求一次新 IDR，并继续排空硬件流。

无消费者时保留唯一 reader 排空晚到的 AU。空队列后等待驱动 fd 和独立的控制
eventfd，500 ms 只作空闲 watchdog；恢复消费者和停止必须显式唤醒控制 fd。
清除旧事件后、进入 poll 前重查 discard/stop，避免丢失恢复通知。活流取包仍保留
40 ms watchdog；不能通过停止 VI、销毁绑定 worker 或增加第二个 GetStream 所有者
降低空闲 CPU。

内核绑定 worker 的输入队列用 `SEMA_WAIT(vb_jobs.sem)`（`down_interruptible`）
等待新帧，空闲时没有定时超时，也不计入 load average。新帧入队和
`venc_stop_bind_thread()` 都必须 post 该信号量；醒来后先检查中断、停止和通道
状态，再取输入帧。收到中断时退出并完成 `thread_exited`，不能重试形成忙循环。
普通和异步 H.26x handler 遵循同一规则。公开 API 的 `SEMA_TIMEWAIT` 保留超时语义。
旧的 `down_timeout` 输入等待会处于 D 状态并给 load 持续贡献约 1，因此排查时
仍要核对线程状态和等待栈，不能仅凭 load ≥ 1 判断编码器繁忙。

`SetChnAttr`（含改 FPS）和 `RequestIDR` 只能在 reader 线程、两次 `GetStream` 之间做。
HTTP 或其他线程不能对活通道直接调这些 ioctl，否则会和 `GetStream` 抢 `EnterVcodecLock`。
VPSS/VENC 延迟 proc 只在等下一包或队满时读，不要挡 `GetStream`。reader 最多 2 Hz 读
`vpss`/`venc` proc，不要读 `vi`/`vi_dbg`。status/SSE 只读缓存。

CVITEK 会把 H.264 PPS（H.265 还包括 VPS/SPS/PPS）拆成 IDR 前的独立 AU。
等 IDR 时仍须缓存这些参数集，并在关键 AU 缺项时按 VPS/SPS/PPS 顺序补齐。
丢掉所有非 IDR 会让浏览器收到 RTP 但无法初始化解码器。

只改目标 FPS、码率或 QP 时不要拆 VI/VENC 通道：reader 在两次 `GetStream` 之间改
`u32MaxBitRate` / `SetRcParam`，只在 FPS/GOP 变化时补一次 IDR。不要 `close_encoder`。
H.264 用 VBR（Coda 的 AVBR `MotionLv` 在 107 上一直是 0，静帧 QP 钳死、live 改
`MaxBitRate` 也不会重算 target）。H.265 仍用 AVBR：`s32MinStillPercent=90`，
`u32MaxStillQP=40`，`u32MotionSensitivity=100`，`u32StatTime=1`，
`s32AvbrFrmLostOpen=0`。
驱动 CreateChn 默认也曾是 `FrmLostOpen=1`、`MaxStillQP=1`、`ChangePos` 下限 50。
不要把 `MaxStillQP` 设成 1。
`MinStillPercent=5` / `MaxStillQP=40` 会把静帧压到 200–300 kbps，画面发糊。
H.265 走 WAVE4 固件 RC（`cviRcEn=0` / `hostPicRCEnable=0`）。静帧/运动只在目标码率或 MaxQP 真变时发 `ENC_SET_PARA_CHANGE`（`W4_CMD_ENC_RC_TARGET_RATE`）。记录见 `docs/avbr-wave4-firmware-rc.md`。

## CSIBDG 与画面宽

CSI 桥是 **精确匹配**：宽度大于设定（GT）或小于设定（LS）都会把前端打挂。

- `u32PicWidth` / VENC 宽用真实 HDMI 或目标尺寸（800 就是 800）。
- 64 对齐只用于 VB stride，不要拿对齐后的值去配 CSIBDG。
- `video.resolution=0`（自动）时，VI/VENC 跟当前 **支持的** HDMI 输入。480 对应 **640×480**，不是 854×480。
- 目标分辨率只改 VPSS/VENC。VI 接收端：HDMI 变大立刻放大；HDMI 变小要等 CSI 有效尺寸跟上。HDMI 时序空白时不要缩小。
- VI 已经停帧（`FrameRate=0`）时例外：HDMI I2C 连续给出另一个支持的模式，就跟过去重建。假 1440 把 CSIBDG 配大之后，源已经回到 1080、CSI 仍是 `0x0`，再等 CSI 会对死。
- PCIe 冷启动先触发 D283 测量，并在 VI/CSI 尚未启动、读取 `80ee` 不会破坏活流的窗口内，最多等待 2.5 秒，要求两次连续一致的合法 HDMI 时序。窗口内读到的最大合法时序和本次启动记住的活路尺寸可作候选；均不可用时才用 640×480 bootstrap。若 CSI/HDMI 连续 3 次仍全为 `0x0`，把接收端提升到 1920×1080 上限再试，处理同屏器另一端已经把源协商到 1080p、而本端读不到时序的情况。这是接收器探测，不是输入分辨率白名单。
- 同一几何也会卡住：VI 停帧、CSI `0x0`、HDMI 仍报当前尺寸时，重开 source 并在 VI 启动前重新武装 LT6911 CSI。只有在真实 AU 恢复后，才清除本次恢复状态。输出缩放只改 VPSS/VENC，不能清掉仍在等待真实 AU 的 HDMI 恢复计时。
- PCIe 正常切换参考 139 的「停采集 → 等新时序 → 重开采集」流程。VENC 停包 250 ms 后，连续两次静默读数全零才进入占位；关闭旧 MMF source 后最多等 2 秒，要求两次一致的合法新时序。不同几何立即采用；同一几何持续约 1.2 秒也可重新锁定，但必须重新武装 CSI，并用新 AU 证明恢复。普通七档切换无需 GPIO 复位。
- 等新时序时，要与**旧采集流实际配置的输入尺寸**比较，不能与 watcher 推测的下一档接收尺寸比较。139 的重开流程使用旧 CIF 宽高；107 若拿推测值比较，1280×720→720×400 时可能把桥片残留的旧 1280×720 当成新时序，随后二次重建。
- 139 只对 V4L2 CIF 执行 `STREAMOFF`、释放缓冲、重配后 `STREAMON`，宽高变化才重开 VEPU；107 的 LT6911UXC 和 MMF 没有对应的 V4L2 事件与流重配接口。107 的 `CVI_VI_DisableChn` 在断流时约等待 270–320 ms；先保留驱动停机保护，不能仅凭这段计时缩短内核等待。清理临时分段计时后，107 从 720×400 到 1920×1080 的十二档实机测试为 12/12，四角、色条、输入与编码尺寸均正确；低档首帧约 1.2–1.5 秒，1024×768 及更高约 0.7–0.8 秒。
- 对 107 正常切换路径分段计时：最低三档关闭旧 MMF source 用 558–657 ms，随后读取两次一致的新 HDMI 接收尺寸只用约 118 ms。关闭阶段包含 H.26x 编码器约 167–169 ms、VI 通道停流约 273–277 ms、ISP 停止约 51–301 ms；完整 SYS 退出约 4–5 ms。再次测试最低四档时，关旧流加确认新时序为 919–1076 ms，重开 source 只需约 70 ms（其中 MMF 初始化约 59–61 ms）。139 的 CIF 局部重开与 107 的完整 MMF 重建在资源边界上不同。若继续优化 107，重点是安全缩短旧流关闭与桥片等待，保留编码器尾帧清空和 VI 停流保护；仅跳过重开时的 SYS/VB 初始化最多节约约 60 ms，单独缩短内核停流等待也已实测无收益。
- 单独把 107 的 VENC 停包后空时序探测门槛从 250 ms 降到 100 ms，OE/kas 应用 IPK 在 107 测最低三档：候选 107／139 中位数为 2364／2159 ms，原版同档为 2360／2067 ms；三台设备的图案和尺寸均正确，但 107 没有可测提速。已撤回源码并在 107 安装原逻辑 IPK，后端 SHA-256 恢复为 `2eb50519448b32cff82b71dc8c33433d7ffa3e2f1cf91035a80a815b02bd0d3d`。报告在 `/tmp/onekvm-107-early-probe-trial-20260928/report.json`。
- 107 的 LT6911UXC 已安装第六档低时钟等待固件（整片 SHA-256 `92a0098275ef49ddceec7b66dc648f00cc2e382a4bdb7188561ee3e50227247a`），保留此前 19.904 MHz BIOS 修正、EDID 与板卡数据。写前、写后各 128 KiB 整片回读和五页逐页校验均通过。与 105／139 同源递增十二档，三台均 12/12 图案及输入／编码尺寸正确；107／139 网页首帧中位数为 1829／2117.5 ms，107 在 11/12 档更快。最低六档重复测试均 6/6，107／139 中位数为 1813.5／1951 ms，107 六档均快。107 五档输出缩放通过，断信号占位连续截图稳定并能恢复实况。原始镜像、回读和报告见 `artifacts/firmware/107-lt6911uxc-stage6-candidate-20260928.md`。这些是同源端到端时间，139 的偶发慢档不能被当作固件自身提速的独立量测。
- 图案先显示、再改变 99 HDMI 模式的端到端测试中，107／139 由 720×400 逐档升至 1920×1080 各 12/12 正确；从 `xrandr` 命令开始到网页首个正确图案的中位数为 2119／2024 ms。107 与 139 在此测法下已接近，但个别模式互有快慢，不等于每档都更快。报告在 `/tmp/onekvm-direct-switch-full-20260928/report.json`；旧测法先切模式再显示图案，不能直接与该端到端时间相减比较。
- 固定 1920×1080 输入并先确认画面稳定，再用浏览器逐帧计时五档输出缩放：107 5/5 正确，640×480、800×600、1024×768、1280×720、1920×1080 分别为 306／309／331／279／330 ms，中位数 309 ms；105 同轮中位数 258 ms。首次未等待 HDMI 输入恢复的试验把 107 的一次 9.6 秒断信号恢复误算作缩放延迟，测试套件现已加入输入稳定门槛。报告在 `/tmp/onekvm-output-precise-stable-20260928/report.json`。
- PCIe 在旧 VI 已停止的恢复窗口可读取 LT6911UXC 的 HDMI 接收侧 `0x86:7e/80` 尺寸，两次一致后用它配置新 VI；活动画面仍不读取。720×400 实测该尺寸在模式命令结束后约 0.66 秒出现，但 `0x86a3` 仍为 `0x88`，CSI 到约 3.03 秒才给出尺寸、约 3.19 秒才报锁定，因此早期尺寸只用于准备接收端，不能当作已有图像。采用这一流程后，同源十二档输入四角、色条与尺寸 12/12 通过；从测试图案就绪到网页首帧的中位数为 807 ms，139 同轮为 705 ms。固定 1080p 输入的五档输出缩放 5/5 通过。关闭 99 的 HDMI 输出并暂停其自动显示配置后，连续八次截图均为占位图，没有旧桌面残留。原始报告在 `/tmp/onekvm-139-flow-rx-full-20260928/report.json` 与 `/tmp/onekvm-107-rx-output-20260928/report.json`。
- 139 的 TC358743 `SOURCE_CHANGE` 事件和 `QUERY_DV_TIMINGS` 可安全连续读取；107 的 LT6911UXC 没有等价事件，完整时序读取会打开 `80ee`，反复读取低像素时钟模式可能使 CSI 失锁，静默读取在停 VI 后又可能一直报零。不能把 139 的四次时序采样或事件触发直接搬到 107。实机尝试提前使用两次空白读数启动重开后，720×400 的画面虽短暂出现，下一档却停在旧尺寸占位；增加到四次完整采样仍复现，改用静默采样则低档生效需 4.7–10.6 秒。当前两次完整采样加已验证的恢复门槛通过了低档回归。
- 对齐 139「锁定新时序后直接启动采集」的步骤：107 PCIe 仅在正常停流并连续两次读到相同的新 HDMI 接收尺寸后，重开时复用该时序，不再额外执行 `kick_hdmi` 或在 CSI 启动时写 `D283`；冷启动、同尺寸失锁和无信号恢复仍保留重新测量。107 与 139 同源十二档输入切换均为 12/12 正确，107 固定 1080p 输入的五档输出缩放为 5/5；107 断信号后显示干净占位图，恢复输入后同一浏览器会话显示实时画面。107 最低六档网页首帧中位数从 1167 ms 降至 1106 ms；同轮 139 为 843 ms，LT6911UXC 在低档发布新时序及 CSI 出帧仍较慢。报告在 `/tmp/onekvm-139-flow-comparison-current/report.json`、`/tmp/onekvm-107-cached-timing-trial/report.json` 和 `/tmp/onekvm-107-cached-timing-output/report.json`。
- 后续将正常切换路径中与 `D283` 配套的 100／50 ms 等待一并跳过，冷启动和恢复路径不变。105／107／139 共用 HDMI 输入，由 720×400 逐档升至 1920×1080，三台各 12/12 通过四角、色条和输入／编码尺寸检查；首帧中位数分别为 1788／618／689 ms。107 最低四档为 1174／875／916／977 ms，139 同轮为 1008／525／816／544 ms；低档差距仍在。107 五档输出缩放 5/5 通过，断信号后的占位连续截图稳定；恢复 HDMI 后，107 和 139 均重新识别到同一测试图案。报告在 `/tmp/onekvm-three-no-cached-settle-full-20260928/report.json`、`/tmp/onekvm-107-no-cached-settle-output-20260928/report.json` 和 `/tmp/onekvm-107-after-disconnect-live-20260928/report.json`。
- HDMI 持续为零时保留原接收尺寸和占位编码尺寸，等待输入回来，不为探测而轮换 640×480／720×400，也不在无输入时打 GPIO。占位已解开 VI→VPSS，此时可用 `80ee` 完整时序读取发现重新接入的 LT6911UXC：断信号后，静默读数可能仍是 `0×0`，而完整读取已报告新的 HDMI active size。读到合法时序后软件重开 source；只有时序已出现、但重开后仍没有真实 AU 的情况，才按冷却时间使用 GPIO 复位兜底。完整复位需独占 GPIOB3，低电平 1 秒、拉高后至少 1 秒才探测；设备树不能为该线设置 `gpio-hog`。
- Cube Alpha 的 CIF 驱动占用 GPIOE1 作为 `snsr-reset`。LicheeRV Nano 主板把 GPIOE1 接到 CSI FPC 的 `CAM_IO0`。实机通过 CIF 接口拉低 GPIOE1，低电平期间连续三次读到芯片 ID `16 05`，LT6911C 的 I²C 仍工作。这条线在 HDMI 转 CSI 子板上的走线尚待核实。Cube 空白失锁时关闭旧 MMF source，在 VI 启动前重新测量 HDMI、武装 CSI，再重建 VI/VPSS/VENC。PCIe 的 GPIOB3 属于板型专用恢复路径。[LicheeRV Nano 70418 原理图](https://cn.dl.sipeed.com/LICHEE/LicheeRV_Nano/02_Schematic/LicheeRV_Nano-70418_Schematic.pdf)
- CSI FPC 的 3.3 V 来自主板 `VDD3V3_SYS`。Cube Alpha（LT6911C）的运行设备树和内核接口未提供桥片供电控制，子板能否独立关断电源仍需看实际线路。Sipeed 固件的 `/proc/lontium/power` 使用可选复位 GPIO，`power` 状态表示驱动请求。Cube 空闲停流期间桥片仍供电。
- 同源七档 720×400 至 1920×1080 实机验证，105／107／139 均识别四角、色条、输入状态和编码尺寸（21/21）。网页生效时间中位数分别为 2.688／1.914／1.184 秒。107 固定 1920×1080 输入的五档输出缩放全部通过，网页生效中位数 0.750 秒。107 断输入后占位图稳定，输入恢复后的同一浏览器会话约 2 秒重新显示实时画面；日志确认该轮未执行 GPIO 复位。历史短复位测量保存在 `local-docs/`。
- 720 宽度的 VI YUV 旁路行距按 16 字节对齐，VPSS online 输入必须使用同一行距；按 64 字节计算会让 720×400/480 逐行错位。修复后 107 实测 720×400@70、720×480@60 及其余 640×480 至 1920×1080 输入，四角与色条均正常。
- 不要只信 HDMI I2C，也不要只信 CSI 当前宽。只信 HDMI 会在 MIPI 仍是 1920 时把 VI 配成 800；只信 CSI 会在 800→1080 时把接收端留在 800。
- CSI 已是合法模式时，忽略 I2C 垃圾 OOR 读数。

HDMI 输入不是固定模式白名单：接受 `320×200` 到 `2880×1620` 范围内、不超过 5 MP 的偶数尺寸。用户设置的 FPS 是输出上限，不能当成实测 HDMI 刷新率来拒绝合法输入；启动、保留 CSI 锁定、模式恢复与越界分类都先按有效帧率判定。输出通常受 **5 MP @ 30 FPS**（150M pixel/s）吞吐预算约束；1920×1080 单独支持最高 90 FPS，输入和输出两端均使用这一上限。超过 1920×1080 的画幅最高 30 FPS。4K 时序仍会被识别，但无论帧率均报告 `out_of_range`，不得用于重建 VI。

## HDMI 探测与 LT6911

HDMI 重建和 LT6911 CSI 时序归 **watcher**。不要读 `/proc/cvitek/vi` 判断热插拔。

- 活路（已绑定消费者、`cached_signal==1`）完全跳过 LT6911；HDMI 在不在看 VENC 包。即使 1 Hz `80ee` 最终也会拖死 CSI。
- 空闲时保持 LT6911、VI 和 VI→VPSS 已配置，但不读 LT6911 I²C；状态查询只返回缓存。消费者接入后先直接恢复 VPSS/VENC，任何分辨率只要 VENC 正常出包都不得探 LT6911。模式切换或无信号先表现为 VENC 停帧并切换占位，随后 watcher 才解析 LT6911 CSI（`0xc238`/`0xc206`）并恢复。这样会把空闲期间发生的模式切换延迟到下一个消费者，但不会在消费者到来前用状态探测打停低时钟 CSI。
- 绑定编码器实际停帧后再进入恢复探测。
- 半速锁例外：目标 ≥48 FPS 而 VENC `EncFramePerSec` 连续约 2 s 钉在一半（1080p60→30，720p120→60）时，AU 仍在 1.5 s 存活窗口内，watcher 不会探。用已有 2 Hz `venc` proc 的 `EncFramePerSec`，不要读 `vi`/`vi_dbg`。确认后 `reopen_source`（先 teardown 再 `lt6911_start_csi`）。同一目标帧率只重装一次，直到帧率回到目标附近；真 1080p30 源会闪一次然后停。

开机 `open_source` 分两段写 LT6911，都在 **VI init 之前**。Core 重启不会重跑 `prepare-hdmi`，所以这是 MMF 的职责。不要合成「先 D283 再 805a」的单次 80ee 会话。实际顺序必须是：只读缓存 LT6911 已锁定的合法时序 → 回收上一进程的 VI owner → 必要时 D283 测量并确定输入几何 → `lt6911_start_csi()` → 回收遗留 VB/VENC/VPSS → MMF SYS/VB 与 `SAMPLE_PLAT_VI_INIT()`。不能先启动 VI 再 arm CSI；残留的 1080p CSI 会立刻打中 640p bootstrap 的 CSIBDG 精确宽度检查。

NanoKVM 上 Core 先于 MMF 模块启动，加载脚本从第一个 `soph_*` 模块到 `prepare-hdmi` 完成一直持有 `/run/lock/onekvm-lt6911-flash.lock`（固件工具和 EDID 写入用同一把锁）。所以 `source_create` 在任何 LT6911 访问之前先确认 `mmf::runtime_present()`、再以 `LOCK_SH|LOCK_NB` 探测这把锁；模块未就绪或锁被占用时直接返回错误，不读桥片，由 Core 200 ms 后重试。这项检查只放在首次创建 source，重开和恢复路径不检查：那时模块早已就绪，同进程的 EDID 写入可能正短暂持锁。

PCIe 例外：VI 尚未启动时若 CSI 已报告稳定、受支持的 active size，直接保留固件现有锁定并启动 VI，不再执行 GPIO reset、`kick_hdmi` 或 `lt6911_start_csi`。这用于固件已经接受、但重新 arm 会丢锁的低时钟模式。只有 CSI 未锁定或请求几何与 CSI 不一致时才走下面的恢复序列。持久化 EDID 在写入时已经更新桥片；创建 source 不得再次无条件恢复 EDID并连做两次 GPIO reset。

1. 先只读一次 LT6911 时序，再由 `mmf::reclaim_stale_runtime()` 回收上一代 VI owner。只在发现遗留 VB pool 时执行 vendor VI teardown，而且每个进程最多一次；旧 VI 尚未清理时重编程 CSI 会在活 HDMI 上锁死 vendor 前端。底层 VB/VENC/VPSS 强制回收仍留在 `initialize_runtime()`，不能提前到 `CVI_SYS_GetVersion()` / `CVI_LOG_SetLevelConf()` 之前，否则会使同一进程的 `libsys` SHM 映射失效。
2. `lt6911_kick_hdmi()`：开 `80ee`，写 `D283=0x11` 启动测量。只在打开 source 时做一次，不要从活 watcher 重复。启动探测可在 750 ms 截止时间内读时序，得到连续两次一致值后立即停止。
3. 冷启动的 `lt6911_start_csi()` 与 `prepare-hdmi` 相同：**先** `0x805a=0x80`、`0x8010=0x00`，等 100 ms，**再** `D283=0x11`，再等 50 ms，最后关 `80ee`。PCIe 正常模式切换已确认新时序时，使用 `lt6911_start_csi_with_cached_timing()`，直接关闭 `80ee` 并启动 VI；跳过重复 `D283` 及其前后 100／50 ms 等待。
4. `mmf::initialize()` 创建 SYS/VB 并执行 `SAMPLE_PLAT_VI_INIT()`；只有到这一步才启动 VI。空闲 `DisableChn` 之后再次 `EnableChn` 也要先走第 3 步。

输入几何必须在第 3 步之前确定。`StartViChn` 后不要为了发布状态再调用 `read_hdmi_input()`；低时钟模式会在第一次消费者到来前被这次 `80ee` 读取打停。启动后沿用已配置的输入几何，真正停帧后再由恢复 watcher 更新。

MMF 初始化失败的回滚按所有权执行：`SAMPLE_PLAT_VI_INIT()` 负责清理它已经取得的 sensor/dev/ISP/SYS 资源，外层不得再调用一次完整 `DestroyVi`。`shutdown_vendor_system()` 只释放成功取得并记录为 owned 的 VI 和 SYS；否则 `/dev/vi` 的 release 会对从未 prepare 的 `clk_csi_mac0_vip` 再做一次 unprepare。

不要在 `StartViChn` 之后打 `0x805a=0x88`（CSIBDG 精确匹配，TX 掉到 0 会把 IntCnt 打成 0）。`reboot -f` 只复位 SoC，不复位 LT6911。

## 无信号占位

绑定路径不能在 HDMI 丢失后把同一个 VENC 通道改成 `SendFrame` 占位：`VPSS_UnBind` 不会清掉厂商驱动的 `currBindMode`，随后直送帧会和 `venc-handler` 在全局 VPU 锁上互锁，并耗尽 VPSS VB pool。

无信号期间保持 VPSS→VENC 绑定，只解开 **VI→VPSS**，把 NV21 占位转成 UYVY 后 `CVI_VPSS_SendFrame` 送到 group 0。WAVE4 按平常绑定路径出 IDR/P。输入恢复后重新 `VI_Bind_VPSS`。前端控制台不要叠 Vue 占位图。

占位静帧没有采集时钟，每帧按编码器输出帧率送入，不能随上层调用频率送：soph-v4l2.so 原先编码器一返回就送下一帧，无信号时跑到 100–320 fps，码控按输出帧率分配的每帧预算失效，码率上限也守不住。实测见 [no-signal.md](no-signal.md)。

`StartRecvFrame` 发生在 1.5 s live grace 里。无 HDMI 时 WAVE4 随后把静帧编成 P/skip，reader 若仍在等「自然第一帧 IDR」会把 `RequestIDR` 合并掉，WebRTC 拿不到可解码的 AU。进入占位后必须 `h26x_reader_force_idr`（清队含残留关键帧，并在 reader 线程发 ioctl），且在匹配当前 VENC 宽高的 IDR 到达前不要把 AU 交给 Core。H.264 再按 SPS 尺寸丢掉残留 CSI 包。

超过几何范围的 HDMI 模式仍在 status 中提供 `hdmi_error=out_of_range` 和实测 `input_width/height`，UI 显示「不支持的分辨率」；绑定视频同样走 VPSS 上游静帧。合法的 2560×1440 输入配合 60 FPS 设置时自动限制到 30 FPS，不能因此显示越界占位。

VI `FrameRate` 列开机约 1 秒是 0，不能单靠这一列判无信号。已经收到过 AU 后，判定输入消失仍要等 VENC 最近一包超过存活窗口（当前 1.5 s）；新绑定或从空闲恢复后使用独立的 5 秒首帧窗口，避免慢锁定被误判成无信号并触发 LT6911 恢复。

## 空闲与释放

Cube 的 `soph-mmf` 可通过服务环境变量 `ONEKVM_MMF_CAPTURE_IDLE_SECONDS` 启用空闲拆链，未设置或设为 `0` 时使用原有暂停流程。超过指定秒数无采集请求，且没有借出的帧或仍被客户端持有的编码器资源时，关闭 MMF 采集链。直播、取原始帧和截图按需重新读取 HDMI 时序并建立采集通道。状态查询只读缓存，休眠期间修改配置或 EDID 不会启动采集。LT6911 在空闲期间保持供电。

无消费者时 Core `videoLoop` 停在 `waitForConsumer`。空闲先 `CVI_VPSS_DisableChn` 停 scaler（`CVI_VIP_SCL`），再 `CVI_VI_DisableChn` 停 VI，保持 VI→VPSS 绑定。消费者到来时 `enable_vi_dma()` 依次 `lt6911_start_csi`、`SetChnAttr`、`EnableChn`，不调用 `EnableDev`。拆除采集通道前也要先恢复 VI DMA（空闲 `DisableChn` 后直接停会挂住），但这里用 `enable_vi_dma_for_teardown()`，不重新 arm CSI：640 bootstrap 扩到 1080 时，重新 arm 会让旧 640 CSIBDG 一直收到 1080 帧，直到新 VI 建好（640 bootstrap 扩到 1080 的那段从约 32 次降到 6 次）。实时切换信源分辨率：107 在网页观看时 640↔1080 切换 20 次全部出图，`isp_err_chk` 共 26 次，多数每次 1 条，出现在旧 VI 已停、新 VI 未起的空档；偶尔 3–5 条（watcher 发现晚、桥片已输出新模式）。拆除本身约 0.65 s（VENC 0.1–0.2 s、`DestroyIsp` 0.25–0.4 s、VI 停 0.1–0.3 s），无输入时 `vi_stop_streaming` 等满后正常结束。拆除前写 `0x805a=0x88` 关 CSI 输出无效：UXC 固件锁定新模式后会自行恢复输出，同测 25 次，不要再试。这要求 osdrv `382c705` 及以后的 VI 模块（保留设备计数并重置每轮出流状态，见 [dynamic-ion.md](dynamic-ion.md)）；MMF 与视频模块随同一批更新发布，不兼容旧模块。H.265 VI 直通在空闲时由 reader 持有 VI lease，暂不关闭 VI；`pause_vi_dma()` 在仍有未进入 discard 的直通 reader 或持有采集帧时不关闭 VI，避免解绑无关编码器时停掉直通输入。空闲期间 HDMI 改变尺寸后，下一个消费者先在旧几何上启用 VI 并进入占位；占位探测连续两次得到同一受支持、但与当前接收几何不同的 HDMI 模式时，直接按新模式重开 source，不再以旧几何试 VI。旧几何试 VI 时 LT6911 读数为 0x0，会清零 dead-VI follow 计数，导致永远等不到缩小重开（107 实测 1080p→640×480 循环占位，旧模块基线同样复现）。保留 VPSS→VENC、VENC bind worker 和唯一的用户态 VENC reader；reader 进入 discard 模式，以有界 fd poll 排空停 scaler 后的迟到 AU。直接解绑而不先排空在途帧，会让无输入的 worker 在最终 `StopRecvFrame` 时卡进厂商锁。重新绑定先 `EnableChn` VPSS。

`unbind_h26x_from_capture` 只断开 SYS bind，不停 VI。不要因为 CSI `0x0` + HDMI 仍是 1080 就 `reopen_source`（空闲停 VI 和占位都会出现这个读数）。从空闲恢复走 `resume_vi_dma()` + `resume_vpss_channel`，不重开 source。

重新绑定 VENC 时先清除旧的 `last_packet_ns` 和 `read_error`，再退出 discard 并强制 IDR；这样首帧沿用 `bound_since_ns` 的 1.5 秒 grace，不会把空闲前的旧时间戳误判为 VENC 停帧并切换 placeholder。Enable 失败则保持关闭并让 Core 重试，不要拆 VI。

最终关闭仍由同一个 MMF teardown 执行。不能先停 reader 再取消正在编码的 bind worker；驱动的 safety reset 可能让 Coda9 在下一进程执行 sequence init 时仍为 busy。`close_h26x_encoder` 的顺序是：

1. 若仍绑定且 scaler 已停，先恢复 VI DMA / VPSS，让已经进入厂商 `GetStream` 的 reader 有机会退出锁
2. reader 进入 discard，清掉用户态队列，然后 `pause_vpss_channel` 停止新输入
3. 保留唯一 reader 排空最后一个在途 AU；等待有界静默期后 join reader
4. Unbind（不停 VI DMA），使驱动的 `enable_bind_mode` 变为 false
5. 调用一次 `StopRecvFrame`，唤醒并 join 已空闲的 bind kthread，清掉 `currBindMode`
6. `ResetChn` / `DestroyChn`

不要在 SYS binding 仍启用时先调用 `StopRecvFrame`：这只会把 channel 标成 STOP，既没有回收 bind kthread，也扩大了最后一帧与 reader 退出的竞态。
不要在 `finish_idle_h26x_drain` 里 join：DisableChn 之后仍可能有迟到 AU，唯一 reader 必须继续排空。
reader 运行期间由它独占从 `GetStream` 到 `ReleaseStream` 的生命周期。空闲控制路径置 discard 后仍由 reader 复制或丢弃并释放尾包。控制线程提前释放会撤销用户态映射并把 pack 地址还原为内核地址，随后 reader 的复制可能在 `memcpy` 崩溃。

驱动侧 bind worker 的生命周期由 `osdrv-sg200x` 源码处理（显式 task 引用、completion、Destroy 前 join）。
`soph_sys`、`soph_base`、`soph_vc_driver` 必须来自同一模块包，禁止单独热替换 vc 模块。
该生命周期由 MMF 和匹配驱动处理，Core/systemd 不做模块重载或清池 workaround。

CV181x 的 VPU 与 JPEG 保持常开策略：分别在 probe 中用 `devm_clk_bulk_get`
取得必需时钟，`clk_bulk_prepare_enable` 为每个设备的每个时钟只持有一个引用。
部分取得／prepare／enable 失败时必须回滚并让 probe 返回错误；devres action
在 probe 失败或 remove 时平衡释放，不能在 remove 后留下时钟引用。

VPU 的 H.264、H.265 时钟均保持开启；VDI 逐帧软件开关和 PM 的双核心 mask
不再改变 CCF 引用。单核心请求仍须切换共享 SRAM 的选择，双核心 PM 请求
只访问共享寄存器，不改变 SRAM 所有者。JPEG 对 `clk_vc_src0`、
`clk_cfg_reg_vc`、`clk_axi_video_codec` 另持有独立引用；任何设备只能释放
自己的引用，不能根据 `__clk_is_enabled` 推断引用归属。禁用 clock gating 的
调试标志不能妨碍设备退出时释放引用。

排查时分别核对频率和引用计数：播放、空闲恢复和切换编码格式时计数应有界，
不能逐帧累加。旧版 HAL 关闭主体被 `#if 0` 禁用而 enable 反复增加引用；
这属于驱动生命周期问题，不代表频率变高，也不能单凭它认定 CSI 失锁原因。
不能在 MMF 修改分频、卸载模块或手工递减引用来掩盖驱动问题。

H.26x ready eventfd 只在入队、错误及控制状态变化时通知；消费者出队不回写 ready。
等待方必须先检查队列，清空通知后再检查队列，最后才 poll，避免丢唤醒或遗漏队列内的 AU。

## 延迟

绑定 H.26x 的编码出包时间在唯一 reader 完成 `read_h26x_packet_into` 后采样
`CLOCK_MONOTONIC`，在入队前与 AU 一起保存，随后原样作为 ABI packet `pts_ns`
交给 Core（`BOUND_ENCODED_TIME` 特性位）。它包含 vendor 取包/复制完成之前的
观察误差，但保留后端队列、Core 环和发送队列的等待，不能在消费队列时重打戳。

绑定路径没有 `acquire_capture_frame`。VENC pack `u64PTS` 是编码完成时刻，不能当采集起点。

采集是 HDMI IN 到编码器前：当前 progressive 帧（`1/输入帧率`）+ VPSS `CostTime`。帧率取 reader 跟随实测 HDMI 节奏的输入帧率，不能用创建编码器时的 `cfg.input_fps`（例如配置 90、实际输入 60 时会把一帧 16.7 ms 算成 11.1 ms）。
关闭原始帧最新缓存时，VI 私有池使用 **2** 块（fill + consume）；启用最新帧缓存的尺寸使用 **3** 块，避免缓存／DMA／VPSS 同时持有时缺块。第三块不增加排队：VI 在写完一帧时打 `ktime` 戳，VPSS 离线模式原样传给 VENC，107 1080p60 实测 VENC `RcvFrmPts` 距当前单调时钟最小约 7.4 ms（含读 proc 开销，VPSS `CostTime` 约 6.1 ms），若多排一帧会 ≥ 23 ms。1080p60 约 23 ms（16.7 + CostTime ~6.5）。

VI 原始帧不再用公共 VB 池：SYS 初始化时公共池数为 0，VI 帧来自名为 `vi_raw` 的私有池，经 `CVI_VI_AttachVbPool` 挂到 VI 通道 0。`CVI_VI_SetChnAttr` 会清掉通道的池绑定，所以挂池放在 `SetChnAttr` 的 `--wrap` 包装里，紧接着的 `EnableChn` 才能取到块。VI 原始块按当前接收尺寸估算 UYVY 容量（含旋转布局）。若厂商通道属性需要更大的块，`SetChnAttr` 包装先确保新池有足够容量并挂到通道，随后才允许 `EnableChn`。仍有借用导致旧池无法销毁时，停止本次扩池并返回错误。HDMI 几何变化走完整 VI 重建，按新尺寸重新分配；VPSS 块继续按输出尺寸分配。空闲暂停时：VPSS 通道 `DisableChn` 后卸下并销毁其输出池，VI `DisableChn` 后卸下并销毁 `vi_raw`；恢复时先重建池再 `EnableChn`。块仍被持有（编码器、截图帧）时 `DestroyPool` 失败，池保留并重新挂上，下次暂停再试。销毁的池回到 onekvm-lazy-cma 保留池，内存压力下由 shrinker 归还 Linux。107 1080p60 空闲占用 40.0→8.5 MB（剩 VENC 缓冲），开流重新启用到关键帧与改动前相同。

不要把 progressive 改成 50%：`VI_EARLY_INTERRUPT` 只有 proc 字段，没有 ioctl，驱动从不写 `enEalyInt`；YUV HDMI 是 `input_mem`，VPSS 等整帧进 DRAM。
不要计入 VENC waitq / `HwEncTime`（那是编码），也不要计入 VPSS `u32Depth`（截图 doneq）。编码缓存 = VENC `HwEncTime`。

## 受管截图

截图走 v1 ABI 的可选 `source_snapshot`：复用已有 source/VPSS，申请受管 JPEG encoder，直接提交 VPSS VB 物理帧，把 JPEG 复制到调用者缓冲区后释放。截图不映射或 invalidate 整幅 NV21。
Core 只做鉴权和成品 JPEG 转发。扩展不得创建第二个 MMF source，也不得在绑定串流路径调用 `source_read`。
显式截图尺寸必须匹配当前输出，不能为采样重设实时流分辨率。

绑定 VPSS 输出保持 `Depth=1`，供低频截图获取最新完成帧。vendor 的满队列处理会释放旧帧、保留新帧；空闲时 DisableChn 清空队列。
帧必须保持借用直到 JPEG stream 已释放；失败时先排掉已提交结果、ReleaseStream，再 Stop/Destroy JPEG 和归还 VPSS 帧。原本暂停的 VPSS 在截图结束后恢复暂停。
请求期限覆盖取帧和 JPEG 查询/送帧，最长配置 1000 ms；vendor JPEG GetStream 忽略传入 timeout，实际硬件等待由驱动控制，不能视为严格的调用时限。结果 PTS 是 backend 单调时钟观察时刻，不是曝光时间。

已确认无信号或 `out_of_range` 时立即返回 `UNSUPPORTED`，不要用占位图制造 JPEG，也不要在占位 `SendFrame` 还握着 source 锁时去 `GetChnFrame`。

当前 policy 允许一路 H.26x 与一路 JPEG，不能据此断言芯片只能一路 H.26x。
`BACKGROUND` 用途不自动抢占实时 encoder；KVM 空闲也不表示 encoder 已销毁。后台合成需要 Core 的显式所有权交接。

## MJPEG 与 VNC

VNC 订阅 Core 的常驻逻辑绑定 JPEG encoder，复用同一 source 和 VPSS ch1，
不逐帧截图，也不从 WebRTC H.264 解码。JPEG 客户端接收原生 encoding 21 或
Tight JPEG；Core 将压缩包写入共享 ring，VNC 借用 ring 槽并直接写 socket。
仅 RGB 客户端需要像素解码和脏块检测，兼容路径最多 15 FPS。

- JPEG 硬件输入借用 VPSS VB descriptor/物理地址，不映射或 invalidate 整幅
  NV21。CPU 读取像素时才使用原有映射接口。VB 必须保持借用直到 JPEG 完成；
  错误路径先排流、释放 stream 和停止 JPEG 通道，再归还帧，不能为缩短锁等待提前释放 VB。
- 流式 JPEG 的 2 MiB 压缩输出缓冲通过共享池回收，池最多缓存三个空闲缓冲。
  vector 的可写长度与实际 JPEG 包长分别保存，不能逐帧缩短再清零整个缓冲。
  已交出的包可比 encoder 活得更久，包的 owner 必须持有 pool，避免 reset/close
  后回收访问已析构对象。驱动到 backend、Core 到 ring 仍有压缩码流复制。
- JPEG 数据事务由 `g_mmf_transaction_mutex` 独占。锁顺序为 encoder →
  source → transaction → global；控制操作取得 transaction 后才取得 global。
  bound JPEG 配置和恢复 VPSS 后释放 source，取帧、编码等待和归还只持
  transaction；事务完成不重新取得 source，避免控制线程等待事务时死锁。
  shutdown、重建、截图和手动编码都受同一事务门禁保护。
- VPSS GetFrame 成功立即登记 held；映射失败也走统一归还。Destroy 或
  Release 失败时保留描述符、VB 和待释放状态，下一次读取/截图/绑定先重试。
  手动 JPEG 借用的 raw 帧须等 `source_release` 后归还，不能由 JPEG teardown
  提前回收仍由 CPU 使用的帧。未完成清理时禁止销毁 capture pool/SYS。
- vendor JPU 在 SendFrame 成功后持锁，GetStream/ReleaseStream 才解锁，
  DestroyChn 会再次取得同一锁。QueryStatus/GetStream 失败后不能直接销毁：
  先尝试排掉已提交结果，未完成则保留 runtime 的 cleanup_pending，禁止同尺寸
  快捷复用旧通道或修改编码器配置。删除 ABI owner 时清除 owner 指针，硬件隔离
  状态继续留在 runtime。真实硬件超时的 vendor 取流错误分支存在遗漏解锁，
  此时保留资源可避免过早释放，但不能承诺无需驱动修复即可恢复。
- H26x bound owned 包已由唯一 reader 归还 vendor stream，ABI release 的
  软件清理不取得 global；borrowed/manual 包仍按硬件所有权释放。坏包、空包
  和分配失败后保留未归还 stream，排空并请求 IDR，恢复时跳过依赖旧参考链的帧。
- Core 的 MJPEG 帧尺寸取本帧 JPEG SOF，不使用 HDMI 输入尺寸或取包后再查的
  当前尺寸；输出缩放和切换中的旧帧都必须携带匹配的元数据。读取帧头不解码像素。
- 主编码器的实际 codec 在安装、reset 和所有权恢复时缓存。MJPEG/status 的
  codec 查询不得等待 H.26x 的阻塞取帧锁。
- 关闭 WebRTC 会话与释放主 H.26x 硬件通道不是同一动作；JPEG 仍依赖现有
  VI/VPSS 采集。不能绕过 Core 的需求管理和后端拆卸顺序，直接销毁主通道。

## 帧率、通道与 carveout

- 采集一律走 phy chn 1（`sc_v1`，最大输出宽 2880）。phy chn 0（`sc_d`，最大 1920）上 1:1 2560 会 tile，NV21 全 0。HDMI 1080→1440 同一 PID 不换通道。
- watcher 通过 `CVI_VI_QueryChnStatus` 读取 vendor 共享内存中已缓存的输入 FPS，两次稳定样本后更新帧率转换；它只是复制统计，不读 `/proc/cvitek/vi`、不取帧、不访问 LT6911。不能用用户设置覆盖缓存的输入帧率，也不能为测量 FPS 在活动流上打开 `80ee`。
- VPSS 路径的源帧率使用上述采集 FPS，目标帧率取用户上限、输入帧率及输入／输出像素预算的最小值，实际丢帧发生在编码前。VENC 的源与目标都使用转换后的有效 FPS，不再额外施加 60/30 FPS floor。把 VPSS 两端都填成目标值会关闭转换，仅改 VENC 的标称目标也不能保证实际降帧。720p 高刷时 `input_fps`/`TarFr` 可到 120。
- `video.fps=0` 为自动模式，省去用户帧率上限，使用缓存的实测输入 FPS；启动仍以 60 FPS 建立流水线，稳定采样后跟随输入。重配、恢复及半速检测沿用这一语义，并继续遵守像素吞吐和大尺寸最高 30 FPS 的限制。
- Core 只改 FPS 时走编码器实时更新；后端同时更新 VPSS 的目标 FPS、直通 reader 的输入 FPS 和 source 中保存的用户上限，不能只更新 VENC，也无需重建采集通道。
- 配置 GOP 为 0 时按输出帧率取 5 秒的帧数。显式 GOP 保持不变。丢包和队列溢出仍立即请求 IDR。新观众不请求 IDR，也不为他保存整段 GOP。环只留约 1 秒（64 个 AU）；上一张 IDR 还在环里就从那里接着读，已经被盖掉就丢掉 P 帧，等到下一张计划中的 IDR。
- JPEG 码流缓冲按宽×高的一半分配，下限 512 KiB，上限 2 MiB（与用户态返回缓冲相同），并按 1 KiB 对齐。`u32BufSize` 留 0 会让驱动分配 9 MiB。
- MMF 在 packet 的可选 `duration_ns` 尾字段报告帧率限制后的标称时长，供媒体时长使用；旧调用者仍可传基础大小，后端不能越界写尾字段。Core 的 WebRTC RTP 时钟独立按单调时间累计量化到 90 kHz，保留真实停顿且不累计逐帧截断误差；上一 AU 到当前 AU 的间隔须在标记当前 AU 前推进，不能误用普通 duration 接口将间隔错记到下一帧。详见 Core 的视频 ABI 规范。
- VPSS 和 VENC 都按输入、输出两端较严格的像素率限制帧率，避免小输入放大到 1620p 时 scaler 仍跑 60 FPS。
- 显式最大输入/输出为 **2880×1620@30**（4.67 MP、约 140 Mpixel/s），使用 **64 MiB** 视频 carveout：高于 2560×1440 时 VI 私有池两块 UYVY，VPSS 私有池仍三块。
- 720p@120 需要源真出 1280×720@120（CEA VIC 47）；Cube 默认 EDID 不含该模式。
- 活着的受支持模式不要探 LT6911 I2C。
- CSI 半速（活包仍在、帧率是目标的一半）按上面 HDMI 节重装，不要当无信号占位，也不要为查帧率去 dump `/proc/cvitek/vi`。

## SRTP CryptoDMA

`write_sample` 在视频线程上同步 `block_on` 加密。完成位是 `CRYPTODMA_WR_INT`，不要 `wait_event` 活 DTB 上那条从不触发的 PLIC 59。
大面积快速变化时，除关键帧外也要检查连续大 P 帧的发送吞吐。发送慢于编码会
覆盖 64 个 AU 的共享环；若已经没有可用关键帧，单纯等待计划中的下一张关键帧
会把发送变慢扩大为数秒无新画面。播放中的读游标确认被覆盖且环中没有可用
关键帧时，Core 主动请求新 IDR；恢复请求至少间隔 500 ms，并与普通 PLI 共用
最近请求时间，避免重复。初次连接没有读游标时仍等待计划中的关键帧。
`q` 是写头与读游标的序号差，可以大于
64，并不表示额外分配了同样多的缓冲；`drop` 在恢复读到关键帧时才累计跳过数。
网络 `packetsLost=0` 不能排除这种发送前丢帧。不能通过增大环或提高线程优先级
代替定位发送吞吐，且正常的新连接等待策略与已经开始播放的积压要分别统计。

完整计数器路径的 CPU 计算放在可缓存暂存区，使用机器字异或，避免对 coherent
内存逐字节读写。DMA 输入和输出始终独立；缓存数据缓冲按
`DMA_TO_DEVICE`／`DMA_FROM_DEVICE` 显式同步所有权和清零，描述符仍 coherent。
完整计数器可按有界分组合并为一次 ECB，再逐包生成 HMAC，不能恢复原生
CTR 描述符链。旧驱动在尚无输出时拒绝合并，可保留原来的逐包硬件路径；
DMA／复制失败和已有完成前缀时不能重试。性能验收须以
真实 HID 快速往返拖动、实际源帧率和单／多会话条件分别验证；低速拖动不能
证明快速拖动的积压和冻结已经修复。

单次 `ETIMEDOUT` 只让当前批次走软件；Core 以 1、2、4、8、16、30 秒（封顶）
指数退避自动探测恢复。不要因一次瞬态超时在进程生命周期内永久禁用 offload。
`CONCURRENT_H265_VIDEO` 必须同时满足两项条件：GetCaps 的 CTR、HMAC-SHA1、
AES-CM batch 和 H.265 并发位全部存在，且
`/sys/module/cvitek_spacc/parameters/ctr_explicit_counters` 为只读的 `Y`。
完整计数器模式用硬件 ECB 生成 CTR 密钥流，避开原生 CTR 偶发丢失 IV 低字的
问题；旧驱动即使返回并发位也不得开放。节点不存在、读取失败、模式为 `N` 或
任一能力缺失时保持软件 SRTP，不能仅凭算法能力判断并发安全。

驱动的并发能力还限定独立输入／输出（coherent 或私有且显式同步的缓存页）、
burst 16/6、poll 1µs；offload
层排除 chaining 和 RTOS GHASH。所有影响条件加载后只读，Core 启动时缓存能力。
H.265 使用协商协议对应的硬件或软件 SRTP；不改成固定算法，也不通过整机
环境变量永久关闭其他编码格式的硬件路径。

## WebSocket 分发

Core 为同一 AU、相同元数据的订阅者只序列化一次 OKVF 消息，共用不可变
`Bytes`。每个客户端有独立的 64 条消息队列，正常消费者保留连续 AU；落后
越过队列后请求 IDR，并等待关键帧再发送。不能从任意最新 P 帧继续。
OKVF 的 sequence 只为主视频 AU 递增，由分发锁内的独立计数器生成；音频和
独立 JPEG 编码不能占用这个序号。浏览器用跳号判断参考链是否断裂，混用媒体
全局序号会误丢 P 帧并持续请求 IDR，降低编码和播放帧率。旧扩展媒体全局序号
仍可能混入音频/JPEG，不能直接记为 H26x 丢帧。双客户端仍分别传输码流，
不减少网络副本数；验证须保存各客户端码流实际解码。

浏览器 JMuxer 的 duration 单位为整数毫秒，会逐包截断小数。客户端转换
OKVF 的微秒时长时必须累计不足一毫秒的余量，以交替的整数毫秒保持总时长；
不能把 60 FPS 的每包 16.667 ms 都变成 16 ms，否则每秒少 40 ms，MSE
反复追空缓冲。短暂 waiting 保留已显示的最后一帧；持续缓冲才显示缓冲提示，
emptied 或真实断开仍按新连接/连接错误处理。
帧率采样在 emptied 时清除旧播放源的计数和采样基线；不能把新源的
totalVideoFrames 与上一个源累积的回调数比较。rVFC 回调可能合并，降级
计数使用 metadata.presentedFrames，不按回调次数计算显示帧率。

VNC 前台由 frame/audio/eventfd 和 socket 事件唤醒，空闲轮询上限 20ms。
Native/Tight JPEG 每客户端保留一个在途 owner，通过非阻塞 sendmsg 分段发送；
超过 2 秒仍未写完关闭对应客户端。在途消息期间推迟同连接的库回复和音频，
PCM 最多延期 500ms，超过预算关闭该客户端。resize 等全部在途 JPEG 完成或
超时，仍可能被慢客户端拖延最多 2 秒；Raw/ZRLE 库发送仍为同步。

### EDID 临时写入

临时能力只由启动前完成的硅片、固件特征和对应协议检查产生，不能按
“可写”或“支持 HPD”推断。HTTP 查询只读能力和当前 EDID 缓存，不在运行中探测 RAM。
写入持有 source 注册锁、source mutex、MMF 事务锁，先完整停止旧 VI/VPSS/VENC，
再独占 I²C，并取得与 Flash 诊断相同的跨进程 flock。UXC 保存 `80EE`、MCU 看门狗 `8010`、`B000` HPD、`B00B` 控制位和
`B00A` 索引；访问期间关闭 MCU 看门狗、拉低 HPD 200 ms，双读原 RAM 后写满
256 字节并回读。保持 HPD 低验证 MCU 恢复后 RAM，再恢复全部控制寄存器。
失败时回写并校验原 RAM；无法恢复则返回明确错误。此路径不接触 Flash 擦写寄存器。

成功后发布当前 RAM EDID 缓存，以无 GPIO reset 的 source 重建恢复采集；后台
encoder 按 MMF generation 丢弃旧状态。真正的 GPIO reset 使缓存失效，随后恢复
Flash EDID。UXC 进程启动前重新检查 RAM，不将上次服务进程的临时缓存当作真值。
该机制只开放存储方式选择，动态画布/分辨率策略属于独立功能。

Cube C 使用独立协议：核对 `A000/A001=16 05`，保留 `C006` 其余位并拉低 bit 3，
等待 200 ms；`C08E=03` 后向 `C090` 单字节顺序写满 256 字节，再设 `C08E=02`、
恢复 HPD。`80EE` 进入写 `01`、退出固定写 `00`，不读其原值，不使用 UXC 看门狗。
每次请求前必须有有效的已知原 EDID，失败时最多三次回写完整原值并尝试全部清理；
仍无法恢复时禁用临时能力并报错，不能改走永久 writer。

C 尚无芯片 RAM 自读协议，GET 返回固件启动选择和本进程成功写入的已知值，
不能把 Flash 或 `C090` 固定读值称作实际 RAM 回读。初始化只对匹配固件双读程序
特征及启动来源；永久区全 FF 时双读内置 EDID。非空但无效的永久区保持能力关闭。
`/run/onekvm/lt6911c-shadow.bin` 原子记录基线、最后已知 EDID 与写入中状态，
不写持久存储。Core 重启保留记录，若上次写入中断则在 VI 启动前恢复原 EDID；
记录损坏或与固件来源不符时关闭临时能力。未经本后端的外部 RAM 修改或桥片
独立复位不在这份缓存的可验证范围内，实机验收仍须从源端完整读回。

C 的永久 writer 双读持久区；相同数据跳过擦写，新数据逐页等待完成并双读校验。
已验证 Shadow 能力时，永久请求在同一次采集暂停中先保存 Flash，再将相同数据
写入 RAM 并触发 HPD，成功返回 `HOTPLUG`，不要求重新上电。HPD 本身不会重新
加载永久区。Flash 成功后即使 RAM 应用或采集重建失败，也返回保存成功及
`POWER_CYCLE`，避免把部分成功报作写入失败而诱发重复擦写。未验证 Shadow 的
C 固件保留 `POWER_CYCLE`；系统重启不能代替重新上电。

107 的验证覆盖 Core 持续运行时完整 256 字节的源端 DDC 读回、三个界面入口的
显式临时请求、720p／1080p 切换、无信号占位和恢复。720p 切换后临时 EDID 仍保留；
恢复原 EDID 后整片 128 KiB Flash 与测试前相同。这里不包含自动画布策略、其他固件
或机型的实机验收，也没有把寄存器访问与活跃 VI 并发执行。
