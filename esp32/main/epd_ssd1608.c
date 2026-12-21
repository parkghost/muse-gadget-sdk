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

// Nologo ESP32-C3 Super Mini Plus wired to a Good Display GDEH029A1:
// 2.9 inch 128x296 monochrome e-paper, SSD1608 (IL3820) controller on SPI2,
// manual chip select, panel always powered. Displayed rotated 270 degrees
// (landscape 296x128), matching ESPHome's DISPLAY_ROTATION_270_DEGREES.
//
// Init sequence and waveform LUTs from parkghost/esphome-epaper `epaper_spi`
// SSD1608 driver (Apache-2.0, based on GxEPD2_290). BUSY is active-HIGH.
// Pins from nologo_esp32c3_super_mini_plus_epd_v1.yaml / v2.yaml.

#include "epd_panel.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "link.led";

#define EPD_HOST            SPI2_HOST
#if CONFIG_HOMEHUB_C3_EPD29_WIRING_V2
#define EPD_PIN_SCLK        4
#define EPD_PIN_MOSI        3
#define EPD_PIN_CS          0
#define EPD_PIN_DC          1
#define EPD_PIN_RST         2
#define EPD_PIN_BUSY        21
#else
// v1: two connectors on different sides (nologo_esp32c3_super_mini_plus_epd_v1.yaml)
#define EPD_PIN_SCLK        6
#define EPD_PIN_MOSI        7
#define EPD_PIN_CS          10
#define EPD_PIN_DC          3
#define EPD_PIN_RST         4
#define EPD_PIN_BUSY        20
#endif

#define EPD_SPI_HZ          (4 * 1000 * 1000)
#define EPD_NATIVE_W        128
#define EPD_NATIVE_H        296
#define EPD_NATIVE_ROW      (EPD_NATIVE_W / 8)       // 16 bytes
#define EPD_W               EPD_NATIVE_H             // 296 (landscape, rotated 270 deg)
#define EPD_H               EPD_NATIVE_W             // 128
#define EPD_LOGICAL_ROW     (EPD_W / 8)              // 37 bytes
#define EPD_CHUNK_BYTES     512
#define EPD_BUSY_TIMEOUT_MS 15000

// GDEH029A1 waveform LUTs (from parkghost/esphome-epaper models/ssd1608.py).
static const uint8_t s_lut_full[30] = {
    0x50, 0xAA, 0x55, 0xAA, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t s_lut_partial[30] = {
    0x10, 0x18, 0x18, 0x08, 0x18, 0x18, 0x08, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x13, 0x14, 0x44, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static spi_device_handle_t s_spi;
static uint8_t *s_chunk;

static esp_err_t epd_send(const uint8_t *buf, size_t n) {
    spi_transaction_t t = {.length = n * 8, .tx_buffer = buf};
    return spi_device_polling_transmit(s_spi, &t);
}

static esp_err_t epd_write(bool data, const uint8_t *buf, size_t len) {
    gpio_set_level(EPD_PIN_DC, data);
    gpio_set_level(EPD_PIN_CS, 0);
    esp_err_t err = ESP_OK;
    while (len && err == ESP_OK) {
        size_t n = len < EPD_CHUNK_BYTES ? len : EPD_CHUNK_BYTES;
        memcpy(s_chunk, buf, n);
        err = epd_send(s_chunk, n);
        buf += n;
        len -= n;
    }
    gpio_set_level(EPD_PIN_CS, 1);
    return err;
}

static esp_err_t epd_cmd(uint8_t cmd, const uint8_t *data, size_t len) {
    esp_err_t err = epd_write(false, &cmd, 1);
    if (err == ESP_OK && len) err = epd_write(true, data, len);
    return err;
}

static esp_err_t epd_cmd1(uint8_t cmd, uint8_t value) { return epd_cmd(cmd, &value, 1); }

// SSD1608 BUSY is active-HIGH: 1 = busy, 0 = idle.
static esp_err_t epd_wait_idle(void) {
    int64_t give_up = esp_timer_get_time() + EPD_BUSY_TIMEOUT_MS * 1000LL;
    while (gpio_get_level(EPD_PIN_BUSY) == 1) {
        if (esp_timer_get_time() > give_up) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_OK;
}

static esp_err_t ssd1608_send_update(uint8_t mode) {
    esp_err_t err = epd_cmd1(0x22, mode);
    if (err == ESP_OK) err = epd_cmd(0x20, NULL, 0);
    if (err == ESP_OK) err = epd_wait_idle();
    return err;
}

static esp_err_t ssd1608_set_ram_area(void) {
    static const uint8_t x_range[] = {0x00, (EPD_NATIVE_W - 1) / 8};
    static const uint8_t y_range[] = {
        0x00, 0x00,
        (EPD_NATIVE_H - 1) & 0xFF,
        (EPD_NATIVE_H - 1) >> 8,
    };
    static const uint8_t y_start[] = {0x00, 0x00};
    esp_err_t err = epd_cmd1(0x11, 0x03);  // data entry mode: x+ y+
    if (err == ESP_OK) err = epd_cmd(0x44, x_range, sizeof(x_range));
    if (err == ESP_OK) err = epd_cmd(0x45, y_range, sizeof(y_range));
    if (err == ESP_OK) err = epd_cmd1(0x4E, 0x00);
    if (err == ESP_OK) err = epd_cmd(0x4F, y_start, sizeof(y_start));
    return err;
}

// Stream a 296x128 1-bpp MSB-first frame (1 = white) rotated 270 degrees
// clockwise directly into s_chunk (32 native rows = 512 bytes per band).
static esp_err_t epd_write_rotated_270(const uint8_t *src) {
    enum { BAND_ROWS = EPD_CHUNK_BYTES / EPD_NATIVE_ROW };  // 32 rows
    gpio_set_level(EPD_PIN_DC, 1);
    gpio_set_level(EPD_PIN_CS, 0);
    esp_err_t err = ESP_OK;
    for (int ny0 = 0; ny0 < EPD_NATIVE_H && err == ESP_OK; ny0 += BAND_ROWS) {
        int rows = EPD_NATIVE_H - ny0;
        if (rows > BAND_ROWS) rows = BAND_ROWS;
        memset(s_chunk, 0xFF, (size_t)rows * EPD_NATIVE_ROW);
        for (int r = 0; r < rows; r++) {
            const int lx = EPD_NATIVE_H - 1 - (ny0 + r);
            const int lx_byte = lx >> 3;
            const uint8_t lx_mask = (uint8_t)(0x80u >> (lx & 7));
            uint8_t *dst_row = s_chunk + (size_t)r * EPD_NATIVE_ROW;
            for (int ly = 0; ly < EPD_H; ly++) {
                const uint8_t sb = src[(size_t)ly * EPD_LOGICAL_ROW + lx_byte];
                if ((sb & lx_mask) == 0) {
                    dst_row[ly >> 3] &= (uint8_t)~(0x80u >> (ly & 7));
                }
            }
        }
        err = epd_send(s_chunk, (size_t)rows * EPD_NATIVE_ROW);
    }
    gpio_set_level(EPD_PIN_CS, 1);
    return err;
}

static esp_err_t ssd1608_init(void) {
    const gpio_config_t out = {
        .pin_bit_mask = 1ULL << EPD_PIN_DC | 1ULL << EPD_PIN_RST | 1ULL << EPD_PIN_CS,
        .mode = GPIO_MODE_OUTPUT,
    };
    const gpio_config_t busy = {
        .pin_bit_mask = 1ULL << EPD_PIN_BUSY,
        .mode = GPIO_MODE_INPUT,
    };
    esp_err_t err = gpio_config(&out);
    if (err == ESP_OK) err = gpio_config(&busy);
    gpio_set_level(EPD_PIN_CS, 1);
    gpio_set_level(EPD_PIN_RST, 1);

    const spi_bus_config_t bus = {
        .sclk_io_num = EPD_PIN_SCLK,
        .mosi_io_num = EPD_PIN_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = EPD_CHUNK_BYTES,
    };
    const spi_device_interface_config_t dev = {
        .mode = 0,
        .clock_speed_hz = EPD_SPI_HZ,
        .spics_io_num = -1,
        .queue_size = 1,
    };
    s_chunk = heap_caps_malloc(EPD_CHUNK_BYTES, MALLOC_CAP_DMA);
    if (!s_chunk) return ESP_ERR_NO_MEM;
    if (err == ESP_OK) err = spi_bus_initialize(EPD_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err == ESP_OK) err = spi_bus_add_device(EPD_HOST, &dev, &s_spi);
    return err;
}

static esp_err_t ssd1608_update(const uint8_t *frame, const uint8_t *prev, bool full) {
    (void)prev;
    static const uint8_t drv[] = {(EPD_NATIVE_H - 1) & 0xFF, (EPD_NATIVE_H - 1) >> 8, 0x00};
    static const uint8_t booster[] = {0xD7, 0xD6, 0x9D};

    // Panel deep-sleeps between updates; hardware reset wakes it.
    gpio_set_level(EPD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));

    esp_err_t err = epd_wait_idle();
    if (err == ESP_OK) err = epd_cmd(0x01, drv, sizeof(drv));
    if (err == ESP_OK) err = epd_cmd(0x0C, booster, sizeof(booster));
    if (err == ESP_OK) err = epd_cmd1(0x2C, 0xA8);  // VCOM setting
    if (err == ESP_OK) err = epd_cmd1(0x3A, 0x1A);  // dummy line
    if (err == ESP_OK) err = epd_cmd1(0x3B, 0x08);  // gate time
    if (err == ESP_OK) {
        err = epd_cmd(0x32, full ? s_lut_full : s_lut_partial, sizeof(s_lut_full));
    }
    if (err == ESP_OK) err = ssd1608_send_update(0xC0);  // enable clock + analog

    if (err == ESP_OK) err = ssd1608_set_ram_area();
    if (err == ESP_OK) err = epd_cmd(0x24, NULL, 0);  // write B/W RAM (1 = white)
    if (err == ESP_OK) err = epd_write_rotated_270(frame);

    int64_t start = esp_timer_get_time();
    if (err == ESP_OK) err = ssd1608_send_update(full ? 0xC4 : 0x04);
    int ms = (int)((esp_timer_get_time() - start) / 1000);

    if (err == ESP_OK) err = ssd1608_send_update(0xC3);  // power off
    if (err == ESP_OK) err = epd_cmd1(0x10, 0x01);       // deep sleep

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "e-paper refresh failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "e-paper %s refresh in %d ms", full ? "full" : "partial", ms);
    return ESP_OK;
}

static const epd_panel_t s_panel = {
    .name            = "Nologo ESP32-C3 Super Mini Plus E029A01 SSD1608",
    .depth           = "1-bit monochrome",
    .width           = EPD_W,
    .height          = EPD_H,
    .bits_per_pixel  = 1,
    .title_y         = 6,
    .title_max_scale = 2,
    .anim_scale      = 1,
    .anim_y          = 32,
    .status_y        = 104,
    .status_scale    = 2,
    .init            = ssd1608_init,
    .update          = ssd1608_update,
};

const epd_panel_t *epd_panel_get(void) { return &s_panel; }
