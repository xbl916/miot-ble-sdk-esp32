/**
 * @file sensors_i2c.h
 * @brief I2C 三传感器（SHT40/SCD40/SGP40）驱动接口
 *
 * 缺传感器或读失败时，对应字段置为哨兵值（温度 8.8℃ / 湿度 88% /
 * CO₂ 88ppm / VOC 88），便于调试时一眼区分"传感器没接"与"真实读数"。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/* 经典 ESP32 默认 I2C 引脚（可改） */
#define SENSOR_I2C_SDA   21
#define SENSOR_I2C_SCL   22

/* 哨兵值：传感器缺失时上报这些数 */
#define SENSOR_SENTINEL      88.0f   /* 湿度 % / VOC index / CO2（整型用 88） */
#define SENSOR_SENTINEL_C    8.8f    /* 温度 ℃（0.1℃ 单位下 = 88） */
#define SENSOR_SENTINEL_I    88      /* CO2 ppm / VOC 整型 */

typedef struct {
    float temp_c;        /* SHT40 温度 ℃ */
    float hum_pct;       /* SHT40 湿度 % */
    bool  sht_ok;
    uint16_t co2_ppm;    /* SCD40 CO2 ppm */
    float scd_temp_c;    /* SCD40 内置温度（参考） */
    bool  scd_ok;
    float voc_index;     /* SGP40 VOC Index 0~500 */
    bool  sgp_ok;
} sensors_state_t;

/** 初始化 I2C 总线与三个设备句柄。失败返回非 ESP_OK。 */
esp_err_t sensors_i2c_init(void);

/** 轮询读取三个传感器并刷新缓存。建议 ≥1s 调一次（SCD40 周期测量 5s）。 */
void sensors_poll(void);

/** 返回最近一次读取的缓存（只读）。 */
const sensors_state_t *sensors_get(void);

/** 打印三个传感器在位状态（OK / MISSING）。 */
void sensors_status_log(void);