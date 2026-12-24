# air3sensor_adv — 空气三合一监测（SHT40 + SCD40 + SGP40）

**经典 ESP32（Xtensa 双核）变体**，设备档案沿用米家智能温湿度计 3 Pro（`MJWSD07MMC` / PID `0x9AB9`），温/湿/CO₂/电量四槽位正好对上三个传感器。

## 传感器与接线

三个模块挂同一条 I2C 总线（地址互不冲突）：

| 模块 | 功能 | I2C 地址 |
|---|---|---|
| **SHT40** | 温度 + 湿度 | `0x44` |
| **SCD40** | CO₂（NDIR，内置温度补偿） | `0x62` |
| **SGP40** | VOC Index（空气好坏指数 0~500） | `0x58` |

```text
ESP32 开发板          三传感器模块（并联）
─────────────         ─────────────────────
GPIO21 (SDA)  ←──┬──→ SDA（三个模块的 SDA 拧在一起）
GPIO22 (SCL)  ←──┼──→ SCL（三个模块的 SCL 拧在一起）
3.3V          ←──┼──→ VDD（三个模块的 VDD）
GND           ←──┴──→ GND（三个模块的 GND）
GPIO0 (BOOT)       ←── 板载 BOOT 键（短按唤醒 / 长按 5s 恢复出厂）
```

> 模块板载通常已有上拉电阻；若没有，在 SDA/SCL 各加一个 4.7kΩ 上拉到 3.3V。
> SCD40 必须 3.3V 供电（5V 会烧）。

## 哨兵值设计（调试用）

任一传感器缺失或读失败，对应上报 **88**：

| 数据 | 正常值 | 缺传感器 |
|---|---|---|
| 温度 | 真实 ℃ | **8.8℃**（= 88 × 0.1） |
| 湿度 | 真实 % | **88%** |
| CO₂ | 真实 ppm | **88 ppm** |
| VOC Index | 0~500 | **88** |

串口启动时会打印：

```text
I (xxx) SENSORS: I2C init: SDA=21 SCL=22  SHT40=0x44 SCD40=0x62 SGP40=0x58
I (xxx) SENSORS: SHT40=OK  SCD40=OK  SGP40=MISSING(88)
```

一眼就能看出哪个传感器没接好。

## VOC 为什么不上广播？

米家广播帧有 **31 字节硬上限**，温/湿/CO₂/电量已经占满（三帧轮换）。
SGP40 的 VOC Index 改走 **GATT spec 通道**（手机连接时可见）+ **串口日志**。
米家 App 设备页暂不显示 VOC（3 Pro 档案没有 VOC 槽位），但数据在 spec 推送里带着。

## 编译

需要 [ESP-IDF](https://docs.espressif.com/projects/esp-idf/zh_CN/v6.0/esp32/get-started/) **v6.0**。

```bash
cd esp32/air3sensor_adv
idf.py build
idf.py -p COM5 flash monitor    # Windows: COM5；Linux: /dev/ttyUSB0
```

## 按键（GPIO0）

- **短按**：开 120s 唤醒窗口（App 能更快连上）
- **长按 5s**：恢复出厂（擦 NVS，回到未绑定态）

## 数据流

```text
SHT40 ──→ 温度/湿度 ──┐
SCD40 ──→ CO₂ ────────┼──→ MiBeacon v5 加密广播（温/湿/CO₂/电量 三帧轮换）
SGP40 ──→ VOC ────────┘    └──→ GATT spec 通道（手机连接时推 7.1001/7.1002/8.1029/4.1003）
```

缺传感器时对应值置 88，米家页面会显示 8.8℃ / 88% / 88ppm，一眼区分。