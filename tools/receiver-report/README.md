# 接收质量离线报告

使用 Python 3.9+ 标准库读取本机 `analog.status` 快照或接收试验 CSV，生成可离线打开的中文 HTML。可手动运行记录工具，限时跟踪一个持续更新的本机文件。两种工具都只读输入文件，不连接设备，不请求网络。生成的报告会显示文件名，分享前请检查。

在仓库根目录运行以下命令。每次指定新的输出路径，已存在的文件会保留。

```sh
python3 tools/receiver-report/receiver_report.py --demo -o demo.html
python3 tools/receiver-report/receiver_report.py --input ./analog.status -o single.html
python3 tools/receiver-report/receiver_report.py --input ./snapshots --order mtime -o session.html
python3 tools/receiver-report/receiver_report.py --matrix ./odji-analog-matrix.csv -o matrix.html
python3 -B -m unittest discover -s tools/receiver-report -v
```

- `--demo` 内置 8 份合成快照，覆盖初始无数据、通道变化、有同步但画布停更、掉线和恢复，不能作为设备性能证据。
- 单文件可用任意文件名。目录仅读取第一层 `*.status`。默认按文件名字典序排列，建议用 `001.status`、`002.status` 等。按修改时间升序时，同一时间以文件名排序。复制可能改变修改时间。
- 每个文件为一份 UTF-8 快照，每行一个 `key=value`。只处理 `sdr/s2_sdr_daemon.c` 中的接收指标。未知键忽略，重复指标、超范围读数、格式损坏和没有接收指标时会报错。缺项以横线或信息不足显示。

## 限时记录本机状态

在 macOS 或 Linux 上使用已有的本机状态文件。以下命令在前台运行 30 秒，自动生成 `session-01/report.html`。第二条命令用于从已保存的快照重新生成报告。

```sh
python3 -B tools/receiver-report/record_status.py ./analog.status ./session-01 --seconds 30 --interval-ms 200
python3 -B tools/receiver-report/receiver_report.py --input ./session-01 --order name -o replay.html
```

- 指定尚不存在的输出目录。时长为 1 到 86400 秒，间隔默认为 200 毫秒，可取 50 到 2000 毫秒，每次运行最多轮询 36000 次。错过的轮询会跳过。
- 只接受不超过 64 KiB 的普通文件，拒绝符号链接。只保存报告能识别的数值指标，连续相同的读数仅保留第一份。文件名和 `capture_ms` 都表示从记录开始算起的毫秒数。时间线末端对应最后一条变化记录，空白区间不能证明信号连续正常。
- `source_issue` 为 1 表示文件缺失，2 表示不可读、内容无效或修改时间超前超过 2 秒，3 表示文件超过 2 秒没有更新。状态源恢复时重新判断同步历史。源中断单独记录，不计为信号掉线。
- 全程无有效读数仍会生成诊断报告，退出码为 1。参数或输出路径错误时退出码为 2。工具不会在后台继续运行。

## 按时间区间预览

例如只查看从记录开始后第 10 秒起、到第 20 秒前的变化，时间轴仍使用原记录的相对时间。

```sh
python3 -B tools/receiver-report/receiver_report.py --input ./session-01 --start-ms 10000 --end-ms 20000 -o slice.html
```

- 两个参数仅用于 `--input`，须成对指定整数毫秒，满足 `0 <= start < end <= 4294967296`。区间包含起点，不含终点。每份输入都要有 `capture_ms`，按所选顺序严格递增。无时间戳的旧快照仍可省略这两个参数查看全程。
- 按文件内容筛选。记录器把 `capture_ms` 写在首行，因此只需查看每份快照的开头，区间外的正文不做校验。其他布局回退到完整解析。要校验全部快照，请生成全程报告。
- 仅在区间内比较事件，首条记录不继承之前的同步或计数状态。会话累计值和最长画布间隔可能包含更早的历史。时间轴覆盖请求区间，空白处可能是重复读数、漏采或超出记录时段，不能据此推断信号正常。只有状态源异常标记时仍会显示诊断。区间内完全没有记录时退出码为 2，不创建报告。

## 对比已有 CSV

`--matrix` 直接读取 `sdr/analog_matrix.sh` 已生成的 UTF-8 CSV。表头必须含 `route` 和 `antenna`，每行列数与表头一致。按请求路由和天线排列，同一组合的重复试验按 CSV 行号保留。每行独立判读，不计算跨行事件、计数增量或最佳组合。`--order` 仅用于快照目录。

- 仅在 `match=yes` 且 `route_status`、`ant_mode` 与请求一致时判读。回报配置完整但不符或 `match=no` 时标为错配。回报缺失、匹配标记缺失或未知、旧记录缺同步依据或画布龄时标为无法确认。请求缺失、接收指标越界或同步证据矛盾时标为无效。
- 有效行需要 `video_live` 或 `video_age_ms`，并且有 `canvas_age_ms`。有效只表示可判读，包括失同步及待首帧。同步行数只统计有效行，停更是同步行的子集。若有效行数为零，就没有可判断的观测。
- 画布与场速率分列展示，零速率不能证明停更。未用 `frames`、`signal_db` 或会话累计值推算单项性能。`latency` 仅为模式名。CSV 未必包含频点、试验时长和设备型号，请结合试验记录核对条件。

## 解读快照报告

- `video_live` 或 `video_age_ms` 判定同步状态，阈值来自 `sdr/receiver_policy.h`。场龄和画布龄分别表示距上次同步场和成功发布的毫秒数，达到 250 毫秒即过期。`canvas_age_ms=-1` 表示尚未发布。旧快照缺该字段时无法判定停更，报告不会用零速率代替画布龄。
- 事件表按相邻快照记录变化。有同步且画布从新鲜变为过期时记一次停更。画布由过期转为新鲜时记一次画布恢复。由有同步转为无同步时记掉线，反向变化且有历史同步或发布证据时记同步恢复。首次获得同步不算恢复。缺失相应状态时不跨快照推断事件。
- `uptime_s`、`synced_fields`、`video_published` 或 `ant_switches` 回退、已发布或已同步标记归零时按新会话处理。乱序或计数溢出也可能触发分段。若重置后计数已追平，快照可能无法识别这次重置。
- 事件表列出首次观测到变化的快照，汇总中的停更份数包括连续停更快照。采样可能漏掉事件。快照间隔不代表停顿时长，未采集屏幕，无法确认屏幕冻结或端到端延迟。
- `canvas_hz` 与 `field_hz` 分别为发布速率和同步场速率。中位数包含启动零值，按每份有该字段的快照等权统计。未用 `frames` 推算帧率。`max_gap_ms` 为会话中的画布最大间隔，可包含采样前的间隔。
- `quality0/1` 为短窗评分，`-1` 表示不可用。`rx_lane=2` 表示合并。`ant_switches` 包括通道切换和自动轮换。汇总展示末份快照的累计次数。接收重置会使计数归零，建议不同会话分开生成报告。
