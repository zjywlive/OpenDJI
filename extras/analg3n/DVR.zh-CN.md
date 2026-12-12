# 本地 AVI 录像与重试

在本目录运行以下命令。第一条录像命令读取本地 640×360 的 OSDR 画布，第二条读取有符号 8 位相位流。各输出路径须互不相同且尚未被占用。

```sh
make all
build/video clip.avi --canvas live.shm --fps 30 --frames 90
build/video decoded.avi --publish preview.shm < capture.s8
```

画布为空、被截断、格式不符或首帧仍在更新时，程序会报错退出。成功读取首帧后，录制过程中暂时读不到新帧时会沿用上一帧。示例录制 90 帧，画面可能重复。省略 `--frames` 可录到单个 AVI 的上限，也可按 Ctrl+C 提前收尾。

## 按帧分段

```sh
build/video clip.avi --canvas live.shm --fps 30 --frames 90 --segment-frames 40
build/video decoded.avi --segment-frames 300 --publish preview.shm < capture.s8
```

第一条命令按同一时钟录制 90 帧，依次生成 `clip.000001.avi`、`clip.000002.avi` 和 `clip.000003.avi`，分别有 40、40、10 帧。分段时，程序去掉末尾的小写 `.avi` 后追加编号和扩展名，原路径 `clip.avi` 不写入。第二条命令连续解码到输入结束，每 300 帧保存一段，共用一个预览画布。两种分段录制均可用 `--frames` 限制总帧数，省略或设为 0 时不设总数上限。

`--segment-frames` 取 1 到 36000。每个 AVI 最多 36000 帧，视频数据接近 4 GiB 时会提前收尾，为索引等预留空间。默认单文件模式到达上限即停止，分段模式收到下一帧后才开始下一段。每段独立写入 RIFF 文件头和 `idx1` 索引。

预览画布不能与录像前缀文件或任一编号片段同名。例如录制 `clip.avi` 时，指定 `--publish ./clip.000002.avi` 会在发布第一段前报错退出。其他目录可以使用相同文件名。

## 只读检查分段

录制结束后，在 macOS 或 Linux 上用 Python 3.9 及以上版本运行。参数与分段录制时的基础路径相同，可省略末尾的小写 `.avi`。不要传入某一段的编号文件名。

```sh
python3 -B tools/avi_audit.py clip.avi
python3 -B tools/avi_audit.py clip.avi --expected-segments 3
python3 -B tools/avi_audit.py clip.avi --expected-segments 3 --decode
```

标准输出为一份 JSON。退出码 `0` 表示检查通过，`1` 表示没有分段、缺段、编号异常、分段帧率不一致或某段无法通过检查，`2` 表示基础路径或目录访问有误。命令行参数用法错误也返回 `2`，用法提示写入标准错误。

- `segments` 按编号排序。通过的段包含字节数、帧数和帧率，失败的段给出首个 `error`，能定位到帧时给出从 1 开始的 `error_frame`。后续分段继续检查。`valid_frames` 只累计通过的段。
- 同一次录制的帧率固定。结构合格的片段若出现多种帧率，顶层返回 `"ok": false`、`"error": "mixed_frame_rates"` 和升序去重的 `"frame_rates": [50, 60]`（示例）。可按每段的 `fps` 定位差异。解码失败的段仍参与帧率比较，检测到文件变化的段除外。该诊断不扣减单段检查通过的 `valid_frames`，也不要求各段帧数相等。帧率一致无法排除混入其他批次。
- `missing_ranges` 按闭区间列出从 1 到最大已发现编号之间的缺口。例如只找到第 2、5 段时输出 `[[1,1],[3,4]]`。没有预期总段数时无法判断末尾是否整段丢失。
- 已知最后的编号时可传入 `--expected-segments`。第二条命令检查第 1 到 3 段，能发现末段缺失。多出的编号列入 `unexpected_segments`，退出码也为 1。请使用实际计划或记录的段数，文件大小上限可能导致提前切段。
- `invalid_names` 列出同前缀下编号不合规的 `clip.<编号>.avi`。编号须为正整数，至少六位，仅按需补零。单文件 `clip.avi`、其他含点前缀及临时文件均忽略。

默认只按本项目写入格式核对 RIFF 头、帧块边界、JPEG 首尾标记、填充和每条 `idx1`。结构检查无需 FFmpeg，可能漏掉 JPEG 内部损坏。目录各级和片段均拒绝符号链接，macOS 上请使用实际路径，如 `/private/tmp`。构建后运行 `python3 -B tools/test_avi_audit.py build` 可在临时目录复测。

加上 `--decode` 时，工具让本机 FFmpeg 从同一已打开的文件读取结构合格的片段，丢弃解码画面，核对输出帧数。不会写出新录像或修复原件。找不到 FFmpeg 时返回 `ffmpeg_unavailable` 和退出码 2。

- 每段的 `structure_ok` 表示结构核对结果，`decoded_frames` 只在解码成功且帧数与索引一致时提供。`valid_frames` 只计通过全部所选检查的片段。
- `decode_failed` 表示 FFmpeg 报错，也可能是本机版本不支持所需选项。`decode_incomplete` 表示没有收到完成记录，`decode_frame_count` 表示帧数不符。每段允许的秒数为帧数除以 20 后向下取整，最短 30 秒，超时记作 `decode_timeout`。任何一段失败都会使退出码为 1，其余段继续检查。
- 成功解码无法证明画面内容正确或来自同一批录制。请在录制结束后运行。检查期间检测到文件变化会标记 `segment_changed`。

## 中断与重试

程序在目标目录写入临时文件。至少录到一帧、写完索引、回填文件头并成功关闭后，才通过硬链接创建最终 AVI。目标目录须支持硬链接。如果其他程序在录制期间抢先创建了同名文件，录像会报错退出并丢弃此次临时文件，保留对方的文件。

空输入、未解出完整场的相位流、首帧前中断或写入失败都不会发布当前段。分段时若后续文件重名或写入失败，先前完成的片段仍可单独播放。编号每次从 1 开始，重试请换用新前缀。已有完整帧时，Ctrl+C 会保留已录内容并完成索引。`--publish` 在首个解码场创建独立的实时画布，画布初始化失败会清理本次创建的未发布画布。使用不同路径写法指向同一个 AVI 和画布也会被拒绝。已发布的画布会保留，重跑时请为它指定新路径。强制终止或异常断电可能留下 `.video-XXXXXX` 临时文件。

在本目录执行 `python3 -B test_dvr.py build` 可用离线合成数据验证首帧检查、空输入、写入失败、同名重试、并发冲突、分段节拍和 Ctrl+C 收尾。测试用进程文件大小限制模拟写入失败，不会填满磁盘。`make test` 还会对比相位流分段前后的 MJPEG 数据。若本机有 FFmpeg，测试会分别解码各段。
