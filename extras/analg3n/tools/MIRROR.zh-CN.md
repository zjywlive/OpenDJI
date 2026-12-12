# 本机画布镜像和 MP4 录像

在 `extras/analg3n` 目录运行。需要 Python 3 和 Pillow。录制需要提供 libx264 的 FFmpeg，原生窗口使用 ffplay。输入是已经存在的 640×360 OSDR 文件，支持 `.shm` 和 `.bin`。本机画布模式无需 ADB。

```sh
python3 tools/g3_mirror.py --canvas preview.shm --web
python3 tools/g3_mirror.py --canvas preview.shm --headless --no-web --fps 30 --duration 15 --record demo.mp4
```

第一条命令打开控制面板。按 R 开始或停止录制，按 S 截图，按 D 切换调试信息。终端按 Q 或 Ctrl+C 正常收尾。第二条命令独立运行 15 秒，禁用网页和窗口。默认不采集音频。

## 接入 OBS

启动带网页服务的镜像，在 OBS 添加浏览器源，尺寸设为 640×360，地址填 `http://127.0.0.1:8765/stream.mjpg`。需要控制按钮时打开 `http://127.0.0.1:8765/`。使用 `--web-port` 更换端口后按终端输出调整地址。服务仅监听本机。

- 首次读到完整帧后显示画面。脚本按序号判断更新，无需逐像素比较。同一序号不会增加帧数，写入中的帧和不完整帧会跳过。
- 一秒内没有新帧时，在下次轮询切换到 `NO SIGNAL`。预览定期发送提示图，已开始写帧的 MP4 也会显示提示。此时无法截取旧画面。`/api/status` 返回 `connected=false`，帧率和码率归零。新序号到达自动恢复。静态文件和发布间隔超过一秒的低频源也会触发提示。
- MP4 以固定帧率采样，短间隔内会重复上一帧。录制从首个可用画面开始。全程无帧会报告失败。曝光时间、端到端时延和实际设备性能没有通过这些检查验证。
- 输出名必须未占用。录制先写入输出目录下的临时子目录，编码成功后用硬链接发布。若名称被占用或文件系统不支持硬链接，程序会报错并显示暂存位置。若请求了音频而音频失败，请在提示的目录查看视频。正常退出后再取用成片。
- 录像、窗口预览和自检启动的 FFmpeg 与 ffplay 会忽略环境变量 `FFREPORT`，避免日志覆盖已有文件。

## 离线验证

```sh
python3 tools/test_mirror.py
python3 tools/g3_mirror.py --selftest
```

测试只用本机合成文件和回环服务。缺少 FFmpeg 时会跳过 MP4 验证。OBS 客户端、实体设备和麦克风需另行验证。
