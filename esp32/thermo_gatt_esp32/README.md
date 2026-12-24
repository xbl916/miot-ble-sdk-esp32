# 蓝牙温湿度计2（LYWSD03MMC）可绑定固件 —— 经典 ESP32 变体

**本目录是 [esp32/thermo_gatt](../thermo_gatt)（ESP32-C3 版）的经典 ESP32 移植**：
协议层（SDK src/ + GATT 服务）完全一致，只改了三件板级的事：

| 项 | C3 版 | 本版（经典 ESP32） |
|---|---|---|
| 目标芯片 | `esp32c3`（单核 RISC-V） | `esp32`（双核 Xtensa，WiFi/BT 双模） |
| 控制台 | USB-Serial/JTAG | UART0（GPIO1/3，CH340 烧录板） |
| BOOT 键（恢复出厂） | GPIO9 | **GPIO0**（DevKit 板载 BOOT） |
| WiFi | 无 | 关闭（BLE-only，省 ~300KB flash 和 RAM） |

模拟型号仍是蓝牙温湿度计2 `LYWSD03MMC`，PID `0x055B`，标准认证（非 PSK）。
功能与 C3 版相同：MiBeacon V5 加密广播（温/湿/电量轮播）+ 0xFE95 GATT 服务
（REGISTER/LOGIN 标准认证，spec 属性读写）。

> ⚠️ 绑定链路在 C3 上实测通过（2026-11-07）；经典 ESP32 上的 NimBLE 广播
> 参数（itvl、preferred MTU）沿用同一套，但**未单独实测**，如遇扫描不到
> 优先检查 `adv_set_fields` 返回值与 31 字节预算。

## 编译

需要 [ESP-IDF](https://docs.espressif.com/projects/esp-idf/zh_CN/v6.0/esp32/get-started/) **v6.0**（其他版本未验证）。

```bash
cd esp32/thermo_gatt_esp32
idf.py build          # sdkconfig.defaults 已写死 target=esp32

# 或者用 Docker（不需要装 IDF）
docker run --rm -v "$PWD:/project" -w /project espressif/idf:v6.0 idf.py build
```

Windows Docker 用户挂载路径写法：`-v "D:/xxx/miot-ble-sdk:/project"`。

## 烧录（首次）

**首次烧录必须整片擦除**，否则 NVS 里残留的旧身份会让设备以"已绑定"状态广播，
米家 App 的添加列表会过滤掉它（表现为扫描不到）：

```bash
idf.py -p COM6 erase-flash
idf.py -p COM6 flash monitor
```

`monitor` 里能看到的关键日志：

```
host synced, MAC xx:xx:xx:xx:xx:xx  bound=0     ← 全新待绑定
wr 0010 #1 len=4 cmd=A2                          ← App 发起注册
REGISTER: did stored (utc=...) bound=1           ← 云端下发 did，绑定成功
*** bind state -> 1 (did stored, adv switches to registered) ***
*** session established: spec channel ready ***  ← LOGIN 成功
spec properties pushed (25.xC / 58.x% / batt 88%)
```

## 改参数

全部集中在 `main/app_main.c` 顶部，注释已标明：

| 想改什么 | 位置 |
|---|---|
| 模拟的型号 / PID | `THERMO_PID`（换型号后需同步 `src/miot_profiles.c` 的 spec 属性表） |
| 广播里的设备名 | `THERMO_NAME` |
| 温/湿/电量读数 | `v_temp / v_hum / v_batt` 与 `sim_tick()` |
| 广播间隔 | `ADV_PERIOD_MS` |
| 绑定后长按 BOOT 5 秒 | 恢复出厂（擦 NVS 重绑），见 `app_main.c` 的按键循环 |

## 验收清单（2026-11-07 实测通过的完整流程）

照着走，每一步都有可观察的证据，不用靠猜：

| 步骤 | 你应该看到 | 判据 |
|---|---|---|
| ① 烧完复位 | 串口 `THERMO: host synced, MAC xx:xx…` + `bound=0` | 未绑定态 |
| ② 空口广播 | `30 58 5b 05 …`（FC=0x5830） | bit5 Capability=1、bit8 registered=0，App 才会列出设备 |
| ③ 米家添加 | App 附近设备出现 `LYWSD03MMC` | 名字来自扫描响应 |
| ④ 绑定 | 串口 `did stored` → `bound=1` → `REGISTER COMPLETE (result 0x11)` | result 必须是 0x11 |
| ⑤ 广播切换 | 空口帧变成 `58 59 5b 05 …` | FC=0x5958，registered=1 |
| ⑥ 登录 | 串口 `LOGIN COMPLETE (0x21)` + `*** session established ***` | 0x21 = 成功 |
| ⑦ 读数 | `spec properties pushed (xx.xC / xx.x% / batt xx%)` | 设备页顶部同步变化 |
| ⑧ 历史曲线 | 跨过整点后出现 | 见下一节，别绑完就下结论 |

删除后重新添加时注意：**先在 App 里删掉旧设备，再添加**。云端留着旧 did 会提示「已被绑定」，
而设备侧擦过 NVS 是全新未绑定态，两边对不上就卡在添加失败。

## 常见问题：页面有实时读数，但「历史数据」一直是空的

**这是正常现象，不是固件 bug。** 2026-11-07 实测了两次（首次添加 / 删除后重加），规律完全一致：

| 轮次 | 绑定成功 | 图表仍空 | 曲线出现 | 间隔 |
|---|---|---|---|---|
| 首次添加 | 12:17 | 12:52 仍空 | **13:05**（跨 13:00 整点） | 48 min |
| 删除重加（第 3 台手机） | 13:18 | 13:56 仍空 | **14:00~14:02**（跨 14:00 整点） | 约 43 min |

两次都卡在「下一个整点」，说明这是云端小时聚合的固定行为，不是偶发。

原因：米家 温湿度计2 的历史曲线来自**云端**，数据链是
「蓝牙网关收到 MiBeacon 广播 → 上报云端 → 云端按小时聚合」。

- 手机 App 直连只给顶部实时读数（页面那 3 秒 GATT 会话），**不产生历史点**
- 所以：设备页显示「未连接蓝牙网关」时，图表必然空；**无网关则永远为空**（型号能力限制）
- 跨过整点、云端攒到 1 个小时样本后才出现第一个点，两个点以上才连成线
- 绑完只等 10 分钟就判定"失败"是判早了：**至少等跨过一次整点**（约 40~60 分钟）

排查顺序（按这个来，90% 是环境问题）：

1. 确认设备页显示「已连接蓝牙网关」；显示「未连接蓝牙网关」先修网关
2. **把手机蓝牙关掉**——App 占着连接时设备会停播广播，网关收不到
3. 设备挪到网关 1 米内，拔插网关电源，重启米家 App
4. 等到下一个整点再看，不要绑完就下结论

想确认设备侧没问题，可以用任意 BLE 扫描工具看广播帧（PC 上用 bleak）：

```
58 59 5b 05 17 02 4d ce 3b 00 10 | 08 07 14 8a f1 | 04 00 00 | c7 e1 1b 59
FC=0x5958  PID=0x055B  cnt  MAC(LSB)              ct            ctr_ext  MIC
```

ct 段在 4B（电量）和 5B（温度/湿度）之间轮换、counter 递增即为正常。

## 实测踩过的坑（代码里有详细注释，改代码前先读）

1. **广播 MAC 字段必须是小端（LSB）序** —— 云端/网关用扫描到的 BLE 地址按 LSB 拼
   nonce 解密广播帧，写成正序则永远解不开，现象是"设备在线、广播正常、页面永远没读数"
   （`app_main.c` 的 `on_sync()`）。
2. **绑定成功必须当场置 bound 并切换广播帧** —— 云端下发 did 后若仍广播未绑定心跳帧，
   App/网关收不到任何属性（`src/miot_auth.c` 的 `register_on_encrypted_did()`）。
3. **未绑定帧必须带 Capability 字节且 registered=0** —— App 添加列表按 Frame Control
   位过滤，缺位直接无视（`src/miot_beacon.c` 的 `miot_beacon_frame_hello()`）。
4. **spec 属性编号必须与米家 spec 一致** —— LYWSD03MMC 用 `2.1/2.2/2.3`，不是某些
   型号的 `2.1001` 私有编号（`src/miot_profiles.c` 的 `thermometer_*`）。
5. **模拟值要缓慢波动** —— 网关对"值没变"的属性只上报一次，写死的值会导致设备页
   顶部有读数但历史图表一直"数据为空"（`sim_tick()`）。
6. IDF v6.0 / mbedTLS 4.x：CCM/ECP/ECDH 的 legacy 接口需要
   `MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS` 与显式开启 `CONFIG_MBEDTLS_*_C`
   （`main/CMakeLists.txt` 与 `sdkconfig.defaults`）。

## 免责声明

见仓库根目录 [NOTICE.md](../../NOTICE.md)。本项目仅用于学习研究，设备读数为模拟数据；
不得用于冒充真实商品设备、绕过米家平台安全机制或其他违反平台协议的用途。
