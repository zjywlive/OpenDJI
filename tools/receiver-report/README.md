# 接收质量离线报告

使用 Python 3.9+ 标准库读取已保存的本机 `analog.status` 快照，生成可离线打开的中文 HTML。工具只读输入文件，不连接设备，不采集数据，也不请求网络。生成的报告会显示文件名，分享前请检查。

在仓库根目录运行以下命令。每次指定新的输出路径，已存在的文件会保留。

```sh
python3 tools/receiver-report/receiver_report.py --demo -o demo.html
python3 tools/receiver-report/receiver_report.py --input ./analog.status -o single.html
python3 tools/receiver-report/receiver_report.py --input ./snapshots --order mtime -o session.html
python3 -B -m unittest discover -s tools/receiver-report -v
```

- `--demo` 内置 8 份合成快照，覆盖初始无数据、通道变化、有同步但画布停更、掉线和恢复，不能作为设备性能证据。
- 单文件可用任意文件名。目录仅读取第一层 `*.status`。默认按文件名字典序排列，建议用 `001.status`、`002.status` 等。按修改时间升序时，同一时间以文件名排序。复制可能改变修改时间。
- 每个文件为一份 UTF-8 快照，每行一个 `key=value`。只处理 `sdr/s2_sdr_daemon.c` 中的接收指标。未知键忽略，重复指标、超范围读数、格式损坏和没有接收指标时会报错。缺项以横线或信息不足显示。

## 解读报告

- `video_live` 或 `video_age_ms` 判定同步状态，阈值来自 `sdr/receiver_policy.h`。场龄和画布龄分别表示距上次同步场和成功发布的毫秒数，达到 250 毫秒即过期。`canvas_age_ms=-1` 表示尚未发布。旧快照缺该字段时无法判定停更，报告不会用零速率代替画布龄。
- 事件表按相邻快照记录变化。有同步且画布从新鲜变为过期时记一次停更。画布由过期转为新鲜时记一次画布恢复。由有同步转为无同步时记掉线，反向变化且有历史同步或发布证据时记同步恢复。首次获得同步不算恢复。缺失相应状态时不跨快照推断事件。
- `uptime_s`、`synced_fields`、`video_published` 或 `ant_switches` 回退、已发布或已同步标记归零时按新会话处理。乱序或计数溢出也可能触发分段。若重置后计数已追平，快照可能无法识别这次重置。
- 事件表列出首次观测到变化的快照，汇总中的停更份数包括连续停更快照。采样可能漏掉事件。快照间隔不代表停顿时长，未采集屏幕，无法确认屏幕冻结或端到端延迟。
- `canvas_hz` 与 `field_hz` 分别为发布速率和同步场速率。中位数包含启动零值，按每份有该字段的快照等权统计。未用 `frames` 推算帧率。`max_gap_ms` 为会话中的画布最大间隔，可包含采样前的间隔。
- `quality0/1` 为短窗评分，`-1` 表示不可用。`rx_lane=2` 表示合并。`ant_switches` 包括通道切换和自动轮换。汇总展示末份快照的累计次数。接收重置会使计数归零，建议不同会话分开生成报告。
