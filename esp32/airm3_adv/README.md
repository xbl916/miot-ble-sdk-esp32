# airm3_adv — 树色空气检测仪（SHT40 + SCD40 + SGP40 三合一）经典 ESP32 版

**设备档案**：树色空气检测仪（`shuse.airm.ss006` / PID `0x6651`），米家设备页显示
**温度 / 湿度 / AQI / CO₂ / TVOC / 甲醛** 六属性，全部经广播→网关→云端上云
（手机不在蓝牙范围也能看历史曲线）。

## 传感器与接线

三个模块挂同一条 I2C 总线（地址互不冲突）：

| 模块 | 功能 | I2C 地址 |
|---|---|---|
| **SHT40** | 温度 + 湿度 | `0x44` |
| **SCD40** | CO₂（NDIR） | `0x62` |
| **SGP40** | VOC Index（0~500） | `0x58` |

```text
ESP32 开发板          三传感器模块（并联）
─────────────         ─────────────────────
GPIO21 (SDA)  ←──┬──→ SDA ×3
GPIO22 (SCL)  ←──┼──→ SCL ×3
3.3V          ←──┼──→ VDD ×3   （SCD40 必须 3.3V）
GND           ←──┴──→ GND ×3
GPIO0 (BOOT)       ←── 板载 BOOT 键（短按轮换槽位 / 长按 5s 恢复出厂）
```

## VOC → TVOC / AQI 折算公式（核心）

SGP40 输出的是 **VOC Index（0~500 相对指数）**，不是浓度。本固件按以下公式折算：

```text
TVOC mg/m³ = clamp(VOC_Index × TVOC_MG_PER_INDEX, 0, 2)
AQI        = VOC_Index（直填，0~500 天然落在 AQI spec [0,600] 内）
```

- **系数 `TVOC_MG_PER_INDEX = 0.004`**（在 `app_main.c` 顶部，可调）：
  - Index 50（清洁）→ 0.20 mg/m³
  - Index 100（轻微异味）→ 0.40
  - Index 200（明显异味）→ 0.80
  - Index 500（上限）→ **2.00**（正好顶到 spec 上限，**永不超范围**）
- **为什么必须 clamp 到 [0,2]**：树色 TVOC/HCHO 官方 spec 范围是 [0,2]，超范围云端报
  `-704220043` 并**打坏读口**（要再发合法值满密度连发 ~135s 才恢复）。这是树色档案最大的坑。
- **甲醛槽（HCHO）**：本组合没有真甲醛传感器，固定填 `0.01`（合法背景值）。
  **绝不用 VOC 冒充甲醛**——喷酒精 VOC 会跳高，误导你以为甲醛超标。

## 哨兵值（调试用）

任一传感器缺失/读失败，对应槽位上报哨兵，串口一眼可辨：

| 数据 | 缺传感器时 | 串口显示 |
|---|---|---|
| 温度 | 8.8℃ | `T=8.8` |
| 湿度 | 88% | `H=88.0` |
| CO₂ | 88 ppm | `CO2=88` |
| TVOC | 88×0.004=0.352 | `TVOC=0.352(VOCidx=88)` |
| AQI | 88 | `AQI=88` |

启动日志：

```text
I (xxx) SENSORS: I2C init: SDA=21 SCL=22  SHT40=0x44 SCD40=0x62 SGP40=0x58
I (xxx) SENSORS: SHT40=OK  SCD40=MISSING(88)  SGP40=OK
```

## 编译烧录

需要 [ESP-IDF](https://docs.espressif.com/projects/esp-idf/zh_CN/v6.0/esp32/get-started/) **v6.0**。

```bash
cd esp32/airm3_adv
idf.py build
idf.py -p COM5 flash monitor    # Windows: COM5；Linux: /dev/ttyUSB0
```

## 串口命令（保留自 airm_adv，可手动覆盖传感器值调试）

| 命令 | 作用 |
|---|---|
| `temp 32.5` / `hum 55` / `aqi 77` / `co2 650` | 手动设定对应值（会覆盖传感器读数一轮） |
| `tvoc 0.22` / `hcho 0.08` | 手动设定 TVOC / 甲醛 |
| `fire 0-5` | 只发指定槽事件帧 |
| `info` | 打印当前全部值 + VOC Index |
| `factory` | 恢复出厂 |

> 注意：传感器轮播会每 4s 用真实读数覆盖手动设定值。想长期用手动值调试，
> 把 `sensors_poll()`/`sensors_to_env()` 调用注释掉即可。

## 米家添加

1. **+ → 添加设备** → 发现 **树色空气检测仪（BLE）/ SS006** → 点它 → 绑定
2. 设备页：温度 / 湿度 / AQI / CO₂ / TVOC / 甲醛 + 「蓝牙网关已连接」
3. TVOC/HCHO 上云有 **2~3 分钟延迟**（满密度连发 + 45s 补发），温湿/AQI/CO₂ 实时

## 数据流

```text
SHT40 ──→ 温度/湿度 ──────────────┐
SCD40 ──→ CO₂ ────────────────────┼──→ MiBeacon v5 加密广播（六槽轮播）
SGP40 ──→ VOC Index ──→ ×0.004 ──┘    ├─ TVOC 槽（clamp [0,2]）
                 └──→ 直填 ───────────┘─ AQI 槽
              HCHO 槽 ← 固定 0.01（无真甲醛源）
```