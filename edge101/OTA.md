# EDGE101 以太网 OTA

日常固件更新走 HTTP，电脑直接上传至 ESP32，**不需要 USB，也不需要设备反连电脑端口**。

## 一键更新

在仓库根目录执行：

```bash
.venv/bin/python edge101/tools/ota_upload.py
```

脚本会编译 `.pio/build/edge101/firmware.bin`，上传至 `http://192.168.2.2/ota`，等待 ESP32 校验、写入另一应用槽并重启，然后确认 OTA 接口重新上线。

可选环境变量：

- `EDGE101_OTA_HOST`：默认 `192.168.2.2`
- `EDGE101_OTA_KEY`：默认与 `include/config.h` 的 `OTA_PASSWORD` 一致

手工上传命令：

```bash
curl --fail-with-body --max-time 120 \
  -X POST http://192.168.2.2/ota \
  -H 'X-OTA-Key: laya-edge101-ota' \
  -H 'Content-Type: application/octet-stream' \
  --data-binary @edge101/.pio/build/edge101/firmware.bin
```

成功应答：`{"ok":true,"reboot":true}`。

## 安全约束

- 仅当传送带 `stopped`、设备 FIFO/待推列表为空且推杆空闲时接受更新，否则返回 HTTP 409。
- 开始写入前强制停止传送带状态机、禁用 RMT、拉低 STEP、取消推杆并清空 FIFO。
- 错误口令返回 HTTP 403，不进入写入流程。
- 使用 16MB 双应用分区 `default_16MB.csv`，`app0/app1` 各 6.4MB；失败不会覆盖当前正在运行的应用槽。
- OTA 只用于隔离的工业私网。若网络边界改变，应更换默认口令并增加网络层访问控制。

## USB 仅作首次烧录和故障恢复

旧固件没有 HTTP OTA 时，首次必须通过 USB 烧入本版本。此后正常更新不再需要 USB；只有设备无法启动或网络不可用时才回退：

```bash
cd edge101
../.venv/bin/python -m platformio run -e edge101 -t upload --upload-port /dev/ttyACM0
```
