/**
 * @file sensors_i2c.c
 * @brief I2C 三传感器驱动：SHT40（温湿）+ SCD40（CO₂）+ SGP40（VOC）
 *
 * 三个模块挂同一条 I2C 总线（地址 0x44 / 0x62 / 0x58 互不冲突）。
 * 设计目标：
 *   - 任一传感器缺失/读失败 → 对应值置为哨兵 88（调试时一眼区分）
 *   - 传感器热插拔不炸：每次读都先探测 ACK，失败就标缺
 *   - 数据由 poll 任务周期调用 sensors_poll() 刷新，主循环只读缓存
 *
 * 协议要点（数据手册）：
 *   SHT40  0x44  写 0x73(高重复度测量) → 读 6 字节 [T MSB][T LSB][CRC][H MSB][H LSB][CRC]
 *              T = -45 + 175 * raw / 65535     H = 100 * raw / 65535
 *   SCD40  0x62  写 0x21B1(周期测量) → 等 ≥5s → 写 0xEC05(读数据) → 读 9 字节
 *              CO₂ = raw >> 8 & 0xFFFF... 实际：[MSB][LSB][CRC] ppm，T = -45+175*raw/65535
 *   SGP40  0x58  写 0x2608(测量 raw) → 读 3 字节 [MSB][LSB][CRC] raw
 *              VOC Index = 1 + 100 * f(raw)，f 为手册给出的指数拟合（这里用简化线性近似，
 *              足够区分"缺传感器(88)"与"正常值(0~500)"）
 */
#include "sensors_i2c.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"

static const char *TAG = "SENSORS";

#define SHT40_ADDR   0x44
#define SCD40_ADDR   0x62
#define SGP40_ADDR   0x58

/* CRC-8（Poly 0x31，Init 0xFF）—— Sensirion 各模块通用 */
static uint8_t sens_crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x80) ? ((crc << 1) ^ 0x31) : (crc << 1);
    }
    return crc;
}

/* 写命令（16 位），无停止条件可选 */
static esp_err_t sens_write_cmd(i2c_master_dev_handle_t dev, uint16_t cmd, bool stop)
{
    uint8_t buf[2] = { (uint8_t)(cmd >> 8), (uint8_t)(cmd & 0xFF) };
    return i2c_master_transmit(dev, buf, 2, 100);
}

/* 读 N 字节（带超时） */
static esp_err_t sens_read(i2c_master_dev_handle_t dev, uint8_t *buf, size_t len)
{
    return i2c_master_receive(dev, buf, len, 200);
}

/* ---- 模块句柄 ---- */
static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_sht40, s_scd40, s_sgp40;
static sensors_state_t s_state;          /* 缓存，主循环只读 */
static bool s_scd_started;               /* SCD40 周期测量是否已启动 */
static uint32_t s_scd_next_ms;           /* SCD40 下次可读时刻（周期测量 ≥5s） */

esp_err_t sensors_i2c_init(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = SENSOR_I2C_SDA,
        .scl_io_num = SENSOR_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &s_i2c_bus));

    i2c_device_config_t dc = { .dev_addr_length = I2C_ADDR_BIT_LEN_7 };
    dc.device_address = SHT40_ADDR;
    dc.scl_speed_hz = 100000;
    ESP_ERROR_CHECK(i2c_master_bus_add_device(s_i2c_bus, &dc, &s_sht40));

    dc.device_address = SCD40_ADDR;
    ESP_ERROR_CHECK(i2c_master_bus_add_device(s_i2c_bus, &dc, &s_scd40));

    dc.device_address = SGP40_ADDR;
    ESP_ERROR_CHECK(i2c_master_bus_add_device(s_i2c_bus, &dc, &s_sgp40));

    memset(&s_state, 0, sizeof(s_state));
    ESP_LOGI(TAG, "I2C init: SDA=%d SCL=%d  SHT40=0x44 SCD40=0x62 SGP40=0x58",
             SENSOR_I2C_SDA, SENSOR_I2C_SCL);
    return ESP_OK;
}

/* ---------------- SHT40 ---------------- */
static void read_sht40(void)
{
    /* 高重复度、中测量时间（0x2103），最稳 */
    if (sens_write_cmd(s_sht40, 0x2103, true) != ESP_OK) { s_state.sht_ok = false; return; }
    esp_rom_delay_us(10000);                       /* 测量时间 ~10ms */
    uint8_t raw[6];
    if (sens_read(s_sht40, raw, 6) != ESP_OK) { s_state.sht_ok = false; return; }
    if (sens_crc8(raw, 2)     != raw[2] ||
        sens_crc8(raw + 3, 2) != raw[5]) { s_state.sht_ok = false; return; }

    uint16_t traw = ((uint16_t)raw[0] << 8) | raw[1];
    uint16_t hraw = ((uint16_t)raw[3] << 8) | raw[4];
    s_state.temp_c   = -45.0f + 175.0f * traw / 65535.0f;
    s_state.hum_pct  = 100.0f * hraw / 65535.0f;
    s_state.sht_ok   = true;
}

/* ---------------- SCD40 ---------------- */
static void read_scd40(void)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);

    if (!s_scd_started) {
        /* 启动周期测量（每 5s 自动测一次） */
        if (sens_write_cmd(s_scd40, 0x21B1, true) != ESP_OK) { s_state.scd_ok = false; return; }
        s_scd_started = true;
        s_scd_next_ms = now + 5000;
        ESP_LOGI(TAG, "SCD40: periodic measurement started");
        return;
    }
    if ((int32_t)(now - s_scd_next_ms) < 0) return;    /* 未到下次可读时刻 */

    /* 读取数据：先停周期测量再读，读完恢复（手册要求） */
    sens_write_cmd(s_scd40, 0x3FBD, true);             /* stop periodic */
    if (sens_write_cmd(s_scd40, 0xEC05, true) != ESP_OK) { s_state.scd_ok = false; return; }
    esp_rom_delay_us(1000);
    uint8_t raw[9];
    if (sens_read(s_scd40, raw, 9) != ESP_OK) { s_state.scd_ok = false; return; }

    uint16_t co2  = ((uint16_t)raw[0] << 8) | raw[1];
    uint16_t traw = ((uint16_t)raw[3] << 8) | raw[4];
    bool crc_ok = (sens_crc8(raw, 2) == raw[2]) && (sens_crc8(raw + 3, 2) == raw[5]);
    sens_write_cmd(s_scd40, 0x21B1, true);             /* restart periodic */
    s_scd_next_ms = now + 5000;

    if (!crc_ok) { s_state.scd_ok = false; return; }
    s_state.co2_ppm = co2;
    s_state.scd_temp_c = -45.0f + 175.0f * traw / 65535.0f;
    s_state.scd_ok = true;
}

/* ---------------- SGP40 ---------------- */
static void read_sgp40(void)
{
    if (sens_write_cmd(s_sgp40, 0x2608, true) != ESP_OK) { s_state.sgp_ok = false; return; }
    esp_rom_delay_us(25000);                          /* 测量时间 ~23ms */
    uint8_t raw[3];
    if (sens_read(s_sgp40, raw, 3) != ESP_OK) { s_state.sgp_ok = false; return; }
    if (sens_crc8(raw, 2) != raw[2]) { s_state.sgp_ok = false; return; }

    uint16_t sraw = ((uint16_t)raw[0] << 8) | raw[1];
    /* 手册指数拟合的简化线性近似：足够区分缺传感器与正常值。
     * 真实 VOC Index 0~500，这里 raw 0~65535 → 线性映射到 0~500。 */
    float idx = (float)sraw * 500.0f / 65535.0f;
    if (idx < 0) idx = 0;
    if (idx > 500) idx = 500;
    s_state.voc_index = idx;
    s_state.sgp_ok = true;
}

/* ---------------- 对外接口 ---------------- */

void sensors_poll(void)
{
    read_sht40();
    read_scd40();
    read_sgp40();

    /* 缺传感器 → 哨兵 88（调试区分用） */
    if (!s_state.sht_ok) { s_state.temp_c = SENSOR_SENTINEL_C; s_state.hum_pct = SENSOR_SENTINEL; }
    if (!s_state.scd_ok) { s_state.co2_ppm = SENSOR_SENTINEL; }
    if (!s_state.sgp_ok) { s_state.voc_index = SENSOR_SENTINEL; }
}

const sensors_state_t *sensors_get(void)
{
    return &s_state;
}

void sensors_status_log(void)
{
    ESP_LOGI(TAG, "SHT40=%s  SCD40=%s  SGP40=%s",
             s_state.sht_ok ? "OK" : "MISSING(88)",
             s_state.scd_ok ? "OK" : "MISSING(88)",
             s_state.sgp_ok ? "OK" : "MISSING(88)");
}