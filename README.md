# ESP32-S3 屏板 —— ESP32-CAM 远程视频播放器

皓骅电子 ESP32-S3 屏板（ILI9341 240×320 SPI + XPT2046 电阻触摸，16MB/8MB）刷成远程视频屏：
接 mqtt-hub，列出 camera 设备，点选后经 hub 转发、UDP 分片接收该 cam 的 JPEG 帧，软件解码流畅播放。

## 硬件（官方教程 doc.dounao.cn mcu.0016.LVGL.esp32 02.button.first.md）

| 部件 | 型号 | 引脚 |
|---|---|---|
| 屏幕 | ILI9341 240×320（SPI） | MISO=19 MOSI=23 CLK=18 **CS=5 DC=26 RST=27 POWER=14** |
| 触摸 | XPT2046（电阻，共用 SPI） | **CS=25** |
| USB-UART | CH343（1a86:55d3） | 需主机 ch343/ch34x 驱动，或换原生 USB 口 |

## 编译 / 烧录

```bash
# 编译（首次下载平台+工具链，需联网）
pio run -d boards/esp32s3-camview

# 烧录（先填好 src/secrets.h 的 MQTT_PASSWORD）
pio run -d boards/esp32s3-camview -t upload --upload-port /dev/ttyUSB0

# 监视串口
pio device monitor -d boards/esp32s3-camview
```

直接 esptool（等价）：
```bash
esptool.py --chip esp32s3 --port /dev/ttyUSB0 --baud 115200 \
  write_flash 0x0 .pio/build/esp32s3-camview/bootloader.bin \
              0x8000 .pio/build/esp32s3-camview/partition-table.bin \
              0xe000 .pio/build/esp32s3-camview/boot_app0.bin \
              0x10000 .pio/build/esp32s3-camview/firmware.bin
```

## hub 侧改动（已改，需 `sudo systemctl restart mqtt-hub` 生效）

- `src/screen-relay.js`（新增）：UDP 转发器 + camera 列表下发 + relay.start/stop 处理
- `src/index.js`：`startScreenRelay({ brokerHandle })` 接线
- `src/config.js`：新增 `screen` 设备类型；屏可订阅 `devices/{id}/cameras`

## 设备注册

```bash
# 1. 重启 hub 后，注册 screen 设备（拿 mqtt_password）
curl -s -X POST http://127.0.0.1:3000/api/auth/login \
  -H 'Content-Type: application/json' -d '{"username":"admin","password":"admin123"}'   # 取 token
curl -s -X POST http://127.0.0.1:3000/api/devices -H "Authorization: Bearer <TOKEN>" \
  -H 'Content-Type: application/json' \
  -d '{"id":"esp32s3-screen","name":"ESP32-S3 远程视频屏","type":"screen","capabilities":["telemetry","state","event","command"]}'
# 2. 把返回的 mqtt_password 填进 src/secrets.h 的 MQTT_PASSWORD，重新 pio run
```

## 数据流

```
ESP32-CAM --UDP:9449--> hub(udp-cam.js 重组 blob 'frame')
   --> screen-relay.js 重新分片(24B 头) --UDP:9451--> 屏 --> JPEGDEC 解码 --> ILI9341

屏 MQTT(id=esp32s3-screen):
  event cams.list        -> hub 下发 devices/{id}/cameras(retain) 相机列表
  event relay.start{cam} -> hub 命令 cam "stream start" + 注册 UDP 转发
  event relay.stop{cam}  -> hub 注销转发 + 命令 cam "stream stop"
```

## 待上电实测微调

- 屏幕方向（MADCTL 0x28）/ 颜色序（BGR 位）
- 触摸校准（教程只给 cal_y0=423 cal_y1=3948，X 与方向需实测）
- POWER 脚极性（power_on=0 假设低电平点亮）
- JPEG 字节序（RGB565_BIG_ENDIAN）与实际屏是否一致
