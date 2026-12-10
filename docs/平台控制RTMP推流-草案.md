# 平台控制 RTMP 推流协议

> 带拾音版本已通过真机本地 RTMP 收流验证，并在平台侧完成初测。

## 1. 约定

- 使用现有 `/{sn}/cmd` WebSocket，沿用 `cmd_id`、`command_ack`、`command_result` 格式。
- 推流地址使用设备本地配置项 `rtmpServerUrl`，例如 `rtmp://<RTMP服务器>:<端口>/live/{sn}`。设备以自身序列号替换 `{sn}`，不由平台每次传 URL。真实地址只保存在本地设备配置，不提交到公开仓库。
- 开机不自动推流；平台下发 `start_rtmp` 后开始，`stop_rtmp` 后停止。
- 带拾音版本在同一条 RTMP 流内发送 H.264 视频和 G.711 A-law（`pcm_alaw`）音频，音频为 8 kHz、单声道。播放器可沿用原直播地址，从同一条流读取画面和拾音。
- 平台发往头盔的声音使用单独的 Speaker WebSocket，见《平台语音对讲下行协议》。

## 2. 开始推流

平台下发：

```json
{"cmd":"start_rtmp","cmd_id":"ctl-1001"}
```

设备接受后先回复：

```json
{"cmd":"command_ack","cmd_id":"ctl-1001","status":"accepted"}
```

本地推流任务启动成功后回复：

```json
{"cmd":"command_result","cmd_id":"ctl-1001","request_cmd":"start_rtmp","status":"success"}
```

`success` 表示设备已受理本地推流任务；网络连接可能仍在建立或重试。平台是否收到并播放音视频，以平台实际收流为准。已经在推流时重复收到 `start_rtmp`，直接回复 `accepted` 和 `success`，不重建推流任务。

## 3. 停止推流

平台下发：

```json
{"cmd":"stop_rtmp","cmd_id":"ctl-1002"}
```

设备先回复 `command_ack: accepted`，停止后回复：

```json
{"cmd":"command_result","cmd_id":"ctl-1002","request_cmd":"stop_rtmp","status":"success"}
```

已经停止时重复收到 `stop_rtmp`，仍回复 `accepted` 和 `success`。

## 4. 查询状态

现有 `get_status` 的 `data` 只新增一个布尔字段：

```json
{"streaming":true}
```

`true` 表示本地推流任务正在运行，不保证平台一定能播放；平台判断视频可用仍以实际收流为准。

## 5. 失败与断线

- 地址未配置或本地任务无法创建：`command_ack: accepted` 后返回 `command_result: failed`，`error_code: EXECUTION_FAILED`。RTMP 服务暂时不可达时，任务仍可启动并继续重试。
- 推流中断：设备每 10 秒尝试恢复，直到平台下发 `stop_rtmp` 或设备重启；拍照、录音和 WebSocket 保持可用。连接错误不能使整个巡检程序退出。
- 控制 WebSocket 暂时断开时，已经启动的推流继续；重连后平台可用 `get_status` 查询。
- 设备重启后默认不推流，平台需要重新下发 `start_rtmp`。

## 6. 联调验收

1. 平台下发开始后，同一条流能播放 H.264 视频和 G.711 A-law 拾音。确认声音速度正常，下发停止后音视频结束。
2. 重复开始、重复停止均返回成功，且不产生多个推流任务。
3. RTMP 地址不可达时，拍照、录音及 WebSocket 仍正常；服务恢复后推流自动恢复。
4. 控制 WebSocket 重连不打断已开始的推流；设备重启后需重新下发开始命令。
