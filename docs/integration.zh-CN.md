# 分支整合说明

本地版本从 zjywlive/OpenDJI 的 main（`d796a45a8c`）起步。2026 年 12 月 12 日核对了 65 个可访问的 GitHub 仓库、86 个分支、35 个不同的分支头。xxxavailabe/OpenDJI 返回 404，未推断它的最新状态。Codeberg 和 GitHub 上的 AnalG3N 提交一致。多条历史没有共同祖先，按功能和文件移植，保留原有模式和分支历史。

## 从离线数据开始

| 你手里的数据 | 可以做什么 |
|---|---|
| HOST16、HOST8 或 AP8 采样 | [分块回放](../sdr/OFFLINE.zh-CN.md)导出最后一个完整同步场。未同步时不会写黑图占用文件名 |
| 本机持续更新的 analog.status | [限时记录](../tools/receiver-report/README.md#限时记录本机状态)生成接收时间线，分开显示文件停更、同步丢失和画布停更 |
| 本机 OSDR 画布或有符号 8 位相位流 | [按帧分段录像](../extras/analg3n/DVR.zh-CN.md#按帧分段)逐段生成带索引的 AVI，后续写入失败可保留已完成的片段。[分段巡检](../extras/analg3n/DVR.zh-CN.md#只读检查分段)列出缺段、截断和损坏的帧索引 |
| 一组接收试验 CSV | [试验对比](../tools/receiver-report/README.md)按路由和天线逐项列出画布更新、停更、错配和缺失读数。来自不同试验的行独立判断 |
| 同时拍到参考区和镜片的录像 | [延迟分析](../extras/analg3n/tools/LATENCY.zh-CN.md)检查时间戳，每个镜片变化只匹配一次，输出 HTML 和 JSON |
| 两份已知大小和 SHA-256 的灾备包 | [离线差异清单](../tools/backup-audit/README.md)分别校验两包，按相对路径和内容摘要统计，保留两份原件 |

## 本轮可用功能

| 方向 | 改动与验证入口 |
|---|---|
| 硬件接口与显示 | USB 连续空读会退出。探测传输中断走重连，已收完的短包沿用原通道并清空选路投票。[居中显示](../mods/mods/sdr-view/README.md)能识别画布替换、截断和双文件切换 |
| SDR 接收 | [接收策略](../sdr/README.md#field-timing-and-video-status)支持 AP8 分块发布，AUTO 在 600 毫秒无同步场后轮换通道。DIV 优先参考调制质量，MRC 在两路不相干或强度悬殊时退回单路 |
| 视频处理 | 以实际垂直同步和行同步判断有效场。修正 PAL 分块测试中 I/Q 偏移和末段遗漏。[独立解码器](../extras/analg3n/README.md)覆盖四种去隔行模式、彩色和时域降噪 |
| 性能 | BOB 缩放分别优化宽屏和 4∶3 路径，逐字节对照 32 帧。[BBD1 回放](../extras/analg3n/REPLAY.zh-CN.md)分块读取，支持三线程和跨块间断标记 |
| 应用层 | [ANALOG → SIGNAL → AP8 LATENCY](../mods/mods/analog-menu/README.md)保存 NORMAL 或 LOW。STATS 分别显示上一个同步场和最后一次成功发布画布距今的毫秒数。[离线报告](../tools/receiver-report/README.md)汇总已保存的状态快照 |
| 录像与镜像 | [AVI](../extras/analg3n/DVR.zh-CN.md)在索引、文件头和关闭操作全部成功后才发布成片。[本机 MJPEG 和 MP4](../extras/analg3n/tools/MIRROR.zh-CN.md)支持 OBS 浏览器源，停更一秒显示无信号。录像默认无音频，指定音频但缺轨时会保留暂存视频并报错 |
| 工程维护 | [CI](../.github/workflows/test.yml)复用主机回归入口，增加分集、矩阵 CSV、回放、灾备和离线报告检查。可选镜像测试另行运行 |
| 备份与恢复 | [灾备工具](../tools/backup-audit/README.md)能将已脱敏的报告目录打包并回读。还原时先核对外部摘要和内部清单，再向全新目录写入并逐一复核。[15 个来源的登记表](../tools/backup-audit/scope-2026-12-12.json)包含 6 个待归档来源 |

### 怎样读测试结果

- AP8 默认 NORMAL，每次完整响应最多发布一次。LOW 在 15.36 和 7.68 MSPS 下分别按 128 和 64 KiB 处理，每块约含 8.53 毫秒样本。合成 NTSC 响应共 767,303 字节，LOW 首次在读取 262,144 字节后发布，共两次。NORMAL 共一次。真实链路还有设备缓冲、USB 和显示延迟。
- 运行 `sh sdr/run_quality.sh` 可复现 24 个合成场景。清晰信号与约四倍功率的白噪声交换通道时，DIV 和 MRC 回退均选对 210/210 个窗口。两路固定 90° 相差时合并 105/105 个窗口，窗口中途反相时回退 105/105 个。短窗质量是相位变化的相关性估计，其他调制或相关干扰仍可能误导选路。
- TEST20 的连续 PAL 分成 200 个 4 毫秒窗口后，完成场数与整段解码一致，均为 39，最终像素完全相同。每取 4 毫秒再跳过 57 毫秒的压力场景中，14 个窗口仅首窗覆盖场同步脉冲，缺样期间没有完整场。
- TEST21 在同一合成信号的第 732 毫秒恢复连续输入。740 毫秒附近的脉冲用于重新定位，760 毫秒附近收到第一个完整同步场。已知和未知缺样长度时均用去约 28 毫秒的样本。该指标只对这组采样相位有效，未测设备延迟。
- TEST22 用合成的 PAL 和 NTSC 隔行图案，分别测试 6 个恢复起点和 2 种缺样信息。15.36 和 7.68 MSPS 共 48 组，均要求残场不发布、首个完整场只发布一次，且相对参考画面的亮度峰值信噪比至少为 20 dB。使用固定制式，低采样率仅测亮度。
- STATS 页底部按秒显示最近 30 秒的状态。红色为失同步，橙色为画布停更，主题强调色为画面正常。读不到有效状态时单独计入 NO DATA。可用[主机预览](../mods/mods/analog-menu/README.md#preview-a-saved-status-file)重放限时记录工具生成的快照。
- 模拟画布写入失败时，解调场可持续更新。同步场新鲜而画布超时 250 毫秒时显示 STALLED，从未成功写出时显示 NO CANVAS。旧版快照缺画布时间，只显示 SYNC。恢复成功发布后才重新显示 LIVE。

## 上游整合范围

| 来源 | 已接入 | 验证边界 |
|---|---|---|
| LAP87 `aa0a9dd46b` 和 aduewel | 接收端连续解码、信噪比估计、色度和制式诊断、可调采样窗口、IPC 目录、共享画布、构建优化开关 | 默认使用兼容的接收指令。扩展带宽、增益和保持功能需要设备端协议支持。未移植固件改写、提权或受限访问路径 |
| FelipeCris `d4fca1c`、`b96015b`、`1ec4512`、`050d5e8`、`c9431fe` | 跨步双路 I/Q 输入、选中通道的直流校正、只读多配置预检、VOP 显示后端与独立探测程序 | 显示后端经过模拟内核测试。未替换默认显示链路。头部校验值用于比对，不能证明镜像真实性 |
| SlayMedia `30a4230`、`a9a5eed`、`aeecc86`、`f9b67b5` | 全屏逐帧刷新、菜单边界修复、G3 按键适配、本地菜单命令分发 | 全屏为可选模式。4 毫秒轮询和 100 毫秒保活是调度参数，实际帧率尚未测量 |
| MacieGx `ead3a01` | toybox 数字块长、备份读流诊断隔离、脚本执行权限、失败时保留原备份 | 临时文件和模拟管道测试。镜像与清单分别原子替换，二者之间断电仍可能导致不一致 |
| AnalG3N `a6c86166d2` | [独立解码、去隔行、MJPEG 录像、镜像与延迟工具](../extras/analg3n/README.md) | 通过 OSDR 画布交换视频。未合并其安装包、固件补丁、持久服务、完整设备端 UI、SD 卡菜单录像或屏幕刷新率控制 |
| 其他分支 | nomfpv 的 ELF 校验已在基线中。部分旧分支仅有说明、计划或已有功能 | 未将研究记录、未完成的设备移植计划或历史变体当作已验证的新增功能 |

两路接收增加独立的 MRC 选项，保留原有 COMBINE 及其编号。HOST16 和 HOST16RAW 使用共同时间窗口估计两路相位和相对幅度，并按相近噪声功率的假设加权。此处为独立实现。HOST8 和 AP8 通过短窗口探测选取一路，这两条路径上的 COMBINE 和 MRC 也执行单路选择。

默认显示为居中 2 倍。现有界面使用同一状态目录时，`video-on` 让居中显示暂停，由菜单模块负责 3 倍全屏。启用 `menu-bridge-on` 后，守护进程让出菜单命令文件，由加载器主进程单独分发。外部主机轮询器应停用，避免多个消费者竞争。两项默认均关闭。

M7 定点前端和 USB 队列模型只纳入计算模块和主机测试。没有更改启动加载器、固件、漏洞利用、凭据收集或访问绕过逻辑。未纳入预编译安装器。原分支已有的敏感模块仍在仓库内，本次未运行或扩展它们。

## 主机验证

在仓库根目录运行 `python3 -B tools/test_host.py` 可在临时目录中依次完成以下离线测试，并在有 NumPy 时运行延迟测试。无需连接设备。单独复测时可使用以下命令。

```sh
sh sdr/test_receiver.sh
python3 -B -m unittest discover -s tools/receiver-report
python3 -B -m unittest discover -s tools/backup-audit
python3 -B -m unittest discover -s tools/safe-restore -p 'test_*.py'
python3 -B tools/safe-restore/safe_restore.py selftest
make -C extras/analg3n test
```

完整菜单的 `make -C mods check-host` 需要 Linux 输入头文件。macOS 可运行上述主机用例。接收守护进程的普通版和性能统计版通过 AArch64 静态链接。未验证完整 Android NDK 构建、安装、眼镜运行、设备写回、端到端时延及实机图像质量。装有 Pillow 和 FFmpeg 时可另运行 `make -C extras/analg3n test-mirror`。装有 NumPy 时可运行 `make -C extras/analg3n test-latency` 验证合成延迟和异常处理。
