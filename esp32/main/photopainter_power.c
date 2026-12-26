/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// The Waveshare ESP32-S3-PhotoPainter's PMIC: an AXP2101 on board V1, a TG28
// with the same registers on V2.0, at 0x34 on I2C (SDA GPIO47, SCL GPIO48).
// Its ALDO4 is the e-paper's only supply. The PMIC keeps its settings through
// a reset, so whatever ran before may have left that rail off or at another
// voltage.
//
// Sources: Waveshare's schematics V1 and V2.0, and the register map in its
// TG28 datasheet V1.0 (REG 90 and 95).

#include "photopainter_power.h"

#include <stdint.h>

#include "driver/i2c_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define PMIC_ADDR        0x34
#define PMIC_SDA_GPIO    47
#define PMIC_SCL_GPIO    48
#define PMIC_TIMEOUT_MS  100
#define REG_LDO_ENABLE   0x90   // bit 3: ALDO4
#define ALDO4_ENABLE     0x08
#define REG_ALDO4_VOLT   0x95   // bits 4-0: 0.5 V + 0.1 V steps
#define ALDO_VOLT_MASK   0x1F
#define ALDO_3V3         28

// Replace the `mask` bits of a register, keeping the others.
static esp_err_t pmic_update(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t mask, uint8_t bits) {
    uint8_t value = 0;
    esp_err_t err = i2c_master_transmit_receive(dev, &reg, 1, &value, 1, PMIC_TIMEOUT_MS);
    if (err != ESP_OK) return err;
    const uint8_t out[] = {reg, (uint8_t)((value & ~mask) | bits)};
    return i2c_master_transmit(dev, out, sizeof(out), PMIC_TIMEOUT_MS);
}

esp_err_t photopainter_epd_power_on(void) {
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PMIC_SDA_GPIO,
        .scl_io_num = PMIC_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PMIC_ADDR,
        .scl_speed_hz = 100000,
    };
    i2c_master_bus_handle_t bus = NULL;
    i2c_master_dev_handle_t dev = NULL;
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &bus);
    if (err != ESP_OK) return err;
    err = i2c_master_bus_add_device(bus, &dev_cfg, &dev);
    if (err == ESP_OK) {
        // The voltage first, so the rail never comes up at another one.
        err = pmic_update(dev, REG_ALDO4_VOLT, ALDO_VOLT_MASK, ALDO_3V3);
        if (err == ESP_OK) err = pmic_update(dev, REG_LDO_ENABLE, ALDO4_ENABLE, ALDO4_ENABLE);
        i2c_master_bus_rm_device(dev);
    }
    i2c_del_master_bus(bus);
    if (err == ESP_OK) vTaskDelay(pdMS_TO_TICKS(50));   // let the panel's supply settle
    return err;
}
