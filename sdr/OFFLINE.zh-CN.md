# 本地文件回放

在 `work/sdr` 下编译，输出文件请使用新路径。

```sh
cc -O2 -Wall -Wextra analog_offline.c fm_cvbs_demod.c analog_routes.c -lm -o analog_offline
./analog_offline host16 capture.iq frame16.ppm 15360000 0
./analog_offline host16 capture.iq combined.ppm 15360000 mrc
./analog_offline host8 capture.iq8 frame8.ppm
./analog_offline ap8 phase.s8 phase.ppm
```

输入为已写完的非空普通文件。HOST16 每对为本机字节序的四个 int16，顺序为 I0、Q0、I1、Q1，可选 0（默认）、1 或 mrc。HOST8 每个样本为两个 int8，依次为 I、Q。AP8 每个相位样本占一个字节。默认采样率为 HOST8 7,680,000 Hz，其余 15,360,000 Hz。显式采样率要求正整数，按 PAL 每行 64 微秒和 2,048 点行缓存限制在 32,000,000 Hz 以内。

普通回放每块 65,536 个样本，读缓冲最多 512 KiB。MRC 从第 0 对开始每 1,048,576 对独立估计直流和合并权重，窗口无重叠，最后一窗使用实际剩余对数，读缓冲最多 8 MiB。所有模式共用连续解调状态。多窗口 MRC 的结果可能与旧版整文件一次估计不同。

程序检查样本对齐、读取时短读和末尾增长。裸文件没有长度元数据，无法识别回放开始前已丢失的完整样本，也无法发现同长度替换。输出目录须支持硬链接，临时 PPM 写完并成功关闭后才创建最终文件，已有路径一律拒绝覆盖。只有完成同步场时才保存像素，结尾的半场或失锁数据不会覆盖上一幅完整画面。未得到同步场时返回 1，输出名仍可重试。`fields` 包括自由运行计数，`synced` 只统计同步场。参数错误返回 2，读取或写入失败返回 1，成功解出完整场并写出返回 0。
