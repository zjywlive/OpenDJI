# 可选视频工具

这组独立程序基于 AnalG3N 的 `a6c86166d28973ad95a734866a540ecffa6721be`，来源为 0x796935/AnalG3N 和 yi5/AnalG3N。保留 [GPL-3.0-or-later](LICENSE) 与[原 OpenDJI MIT 声明](LICENSE.MIT)。本目录于 2026 年 12 月 12 日加入 OpenDJI 画布读写、录像、离线回归测试、编译兼容和本机预览适配。默认 OpenDJI 程序不链接这些源文件。这里未使用预编译 payload，不能据此认定任何已发布安装包具备这些功能。

[AVI 首帧检查](DVR.zh-CN.md) · [BBD1 分块回放](REPLAY.zh-CN.md) · [本机 MP4 与 OBS 预览](tools/MIRROR.zh-CN.md)

## 解码与录像

在本目录运行 `make test` 编译独立程序并测试合成 NTSC、PAL、丢失行、噪声、运动和四种去隔行模式。检测到 FFmpeg 时还会解码校验 AVI。测试还会对照原算法逐字节比较 32 帧 BOB 缩放结果，列出 4∶3 与 16∶9 的单函数耗时。该数值无法直接换算成整机帧率。下面的示例使用本机已有的输入文件，输出文件名须尚未占用。

```sh
build/video output.avi --deint 3 --publish preview.shm < capture.s8
build/video capture.avi --canvas sdr-canvas.bin --fps 30 --frames 300
mkdir -p frames
build/cvbs_replay capture.bbd frames -n 8 -t
```

第一条接受有符号 8 位 FM 相位流，默认每秒 15,360,000 个样本，可用 `--rate` 指定 7,680,000 或 10,240,000。去隔行编号 0、1、2、3 对应 BOB、ELA、WEAVE 和 ADAPTIVE。可选 `--mono`、`--4:3`、`--saturation` 和 `--no-tnr`。输出为 640×360 MJPEG AVI，以首个解码场决定 50 或 60 fps，NTSC 做整帧率近似。该模式按完成场写入，断流不会填补实际流逝时间。

第二条从本机 OSDR 格式的 .bin 或 .shm 画布按指定帧率录像。缺少新画面时重复上一帧。不指定帧数时可用 Ctrl+C 收尾。单段上限为 36,000 帧或接近 AVI 1.0 文件大小上限。第三条回放 15.36 MSPS 的 BBD1 文件，`-t` 启用三线程。仅在处理器支持 FP16 向量运算时使用回放工具的 `-H`。

## 预览与分析

`tools/g3_mirror.py` 使用 Pillow。MP4 录制需要 FFmpeg，桌面播放可用 ffplay。本地画布模式不需要 ADB。装有 Pillow 和 FFmpeg 时可用 `make test-mirror` 验证本机回环预览、断流恢复和 MP4 解码。原有的实时镜像客户端依赖已获授权的兼容视频源。默认 OpenDJI 画布不提供该网络服务。

```sh
python3 tools/g3_mirror.py --canvas preview.shm --web
python3 tools/g3_mirror.py --selftest
python3 tools/video_latency.py result.html full:camera.mp4
```

镜像预览提供本机浏览器、OBS 视频流、截图和 H.264 录制。[延迟分析](tools/LATENCY.zh-CN.md)使用 NumPy、FFmpeg 和 ffprobe，配合 `tools/latency_flash.html` 生成的明暗切换画面及慢动作拍摄片段，得到 HTML 和 JSON。闪烁测试页只应在适合观看闪光的环境下手动使用。合成样本只验证算法，实际延迟需用实机拍摄。
