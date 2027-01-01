# 无信号画面

[English](../en/no-signal.md) | 简体中文

`onekvm-ui` 把 PNG 放进语言包 `/usr/share/onekvm/l10n/<语言>/no-signal/`。
`onekvm-no-signal-cache` 把这些 PNG 转成 NV21，写到
`/data/onekvm/cache/no-signal/<语言>/`，并把 `current` 指到当前目录。
`/data/onekvm/personalization/no-signal.png` 存在时，画面改用留黑边后的
`custom/`，移除该图片后回到当前语言。

`soph-mmf.so` 读取 `/data/onekvm/cache/no-signal/current/<宽>x<高>.nv21`。
文件不存在时输出黑帧。其他输出尺寸选用最接近的缓存并留黑边。`current`
指向变化后，后端重新读取，并以 IDR 开始下一帧。

原始帧和绑定编码器各自按需缓存一张 NV21 图片。尺寸相同时直接读入目标缓冲区。
绑定编码器停流并成功暂停采集后，释放它的 CPU 缓冲区。原始帧的借用指针
仍由视频源管理。重连后首次装载图片时，即使地址和文件都没变，也要重新准备
两块 DMA 副本并请求 IDR。

同一 NV21 内存缓冲区也可能被新图片覆盖。缓存身份变化时必须同时使两块
VPSS 用户帧 DMA 副本失效，分别重新转换并刷新后再复用；只比较源指针会继续显示旧图。

占位画面没有采集时钟。V4L2 后端按编码器输出帧率送帧，码控按此节拍分配每帧比特并执行码率上限。MMF 后端由厂商绑定路径控制送帧节拍。

`assets/no-signal/` 和 `src/no_signal_frames.inc` 不再进入运行时。
