# 接收质量离线报告

使用 Python 3.9+ 标准库读取已保存的本机 `analog.status` 快照，生成可离线打开的中文 HTML。工具只读输入文件，不连接设备，不采集数据，也不请求网络。生成的报告会显示文件名，分享前请检查。

在仓库根目录运行以下命令。每次指定新的输出路径，已存在的文件会保留。

```sh
python3 tools/receiver-report/receiver_report.py --demo -o demo.html
python3 tools/receiver-report/receiver_report.py --input ./analog.status -o single.html
python3 tools/receiver-report/receiver_report.py --input ./snapshots --order mtime -o session.html
python3 -B -m unittest discover -s tools/receiver-report -v
```

- `--demo` 内置 8 份合成快照，覆盖初始无数据、恢复、通道变化和疑似冻结，不能作为设备性能证据。
- 单文件可用任意文件名。目录仅读取第一层 `*.status`。默认按文件名字典序排列，建议用 `001.status`、`002.status` 等。按修改时间升序时，同一时间以文件名排序。复制可能改变修改时间。
- 每个文件为一份 UTF-8 快照，每行一个 `key=value`。只处理 `sdr/s2_sdr_daemon.c` 中的接收指标。未知键忽略，重复指标、超范围读数、格式损坏和没有接收指标时会报错。缺项以横线或信息不足显示。
- `video_live` 或 `video_age_ms` 判定同步状态，阈值来自 `sdr/receiver_policy.h`。失同步且 `video_sticky=1` 只表示曾发布画布。未采集屏幕，无法确认实际冻结时长或端到端延迟。有同步也不能证明画布持续更新。
- `canvas_hz` 与 `field_hz` 分别为发布速率和同步场速率。中位数包含启动零值，按每份有该字段的快照等权统计。未用 `frames` 推算帧率。`max_gap_ms` 为会话中的画布最大间隔，可包含采样前的间隔。
- `quality0/1` 为短窗评分，`-1` 表示不可用。`rx_lane=2` 表示合并。`ant_switches` 包括通道切换和自动轮换。汇总展示末份快照的累计次数。接收重置会使计数归零，建议不同会话分开生成报告。
