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

// Waveshare ESP32-S3-Zero wired to a DKE DEPG0420: 4.2 inch 400x300
// black/white/red e-paper, SSD1683 controller on SPI2, manual chip select,
// panel always powered. The status screen dithers to the three inks, two bits
// a pixel (0 black, 1 white, 3 red); each refresh splits that into the
// controller's black/white plane (0x24, 1 = white) and red plane (0x26,
// 1 = red).
//
// Command sequence from the SSD1683 datasheet, as used by the
// parkghost/esphome-epaper `epaper_spi` SSD1683 driver (Apache-2.0) that
// drives this wiring: the OTP waveform (no host LUT), a full refresh with
// 0x22 0xF7, and a fast one that loads the LUT for a forced temperature
// (0x1A 0x5A) before 0x22 0xC7. Pins from the board's ESPHome configs: two
// wirings, v1 and v2 (CONFIG_HOMEHUB_S3_ZERO_SSD1683_WIRING_*).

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

#define EPD_HOST        SPI2_HOST
#if CONFIG_HOMEHUB_S3_ZERO_SSD1683_WIRING_V1
#define EPD_PIN_SCLK    12
#define EPD_PIN_MOSI    11
#define EPD_PIN_CS      8
#define EPD_PIN_DC      9
#define EPD_PIN_RST     10
#define EPD_PIN_BUSY    7
#else
#define EPD_PIN_SCLK    4
#define EPD_PIN_MOSI    3
#define EPD_PIN_CS      5
#define EPD_PIN_DC      1
#define EPD_PIN_RST     2
#define EPD_PIN_BUSY    6
#endif
// Hand-wired module: keep the clock at what the ESPHome config runs.
#define EPD_SPI_HZ      (4 * 1000 * 1000)
#define EPD_W           400
#define EPD_H           300
#define EPD_ROW_BYTES   (EPD_W / 8)                // one plane, 1 bit a pixel
#define EPD_PLANE_BYTES (EPD_ROW_BYTES * EPD_H)
#define EPD_CHUNK_BYTES (EPD_ROW_BYTES * 40)
#define INK_WHITE       1
#define INK_RED         3
// A full three-colour waveform takes about 15 s.
#define EPD_BUSY_TIMEOUT_MS 30000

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

// Sends the plane of `frame` (2 bits a pixel, leftmost in the top bits) that
// has a bit set where the pixel's ink is `ink`.
static esp_err_t epd_write_plane(const uint8_t *frame, uint8_t ink) {
    gpio_set_level(EPD_PIN_DC, 1);
    gpio_set_level(EPD_PIN_CS, 0);
    esp_err_t err = ESP_OK;
    for (size_t done = 0; done < EPD_PLANE_BYTES && err == ESP_OK;) {
        size_t n = EPD_PLANE_BYTES - done < EPD_CHUNK_BYTES ? EPD_PLANE_BYTES - done : EPD_CHUNK_BYTES;
        for (size_t i = 0; i < n; i++) {
            const uint8_t *src = frame + (done + i) * 2;
            uint8_t bits = 0;
            for (int k = 0; k < 8; k++) {
                uint8_t code = src[k / 4] >> (6 - 2 * (k % 4)) & 0x03;
                bits = (uint8_t)(bits << 1 | (code == ink));
            }
            s_chunk[i] = bits;
        }
        err = epd_send(s_chunk, n);
        done += n;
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

static esp_err_t epd_wait_idle(void) {
    int64_t give_up = esp_timer_get_time() + EPD_BUSY_TIMEOUT_MS * 1000LL;
    while (gpio_get_level(EPD_PIN_BUSY) == 1) {
        if (esp_timer_get_time() > give_up) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_OK;
}

// 0x22 display update control, then 0x20 master activation and wait.
static esp_err_t ssd1683_activate(uint8_t mode) {
    esp_err_t err = epd_cmd1(0x22, mode);
    if (err == ESP_OK) err = epd_cmd(0x20, NULL, 0);
    if (err == ESP_OK) err = epd_wait_idle();
    return err;
}

static esp_err_t ssd1683_set_cursor(void) {
    esp_err_t err = epd_cmd1(0x4E, 0x00);
    uint8_t y[] = {0x00, 0x00};
    if (err == ESP_OK) err = epd_cmd(0x4F, y, sizeof(y));
    return err;
}

static esp_err_t ssd1683_init(void) {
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

static esp_err_t ssd1683_update(const uint8_t *frame, const uint8_t *prev, bool full) {
    (void)prev;
    // The panel sleeps between refreshes; only a hardware reset wakes it.
    gpio_set_level(EPD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));

    esp_err_t err = epd_wait_idle();
    if (err == ESP_OK) err = epd_cmd(0x12, NULL, 0);   // software reset
    if (err == ESP_OK) err = epd_wait_idle();
    uint8_t drv[] = {(EPD_H - 1) & 0xFF, (EPD_H - 1) >> 8, 0x00};
    if (err == ESP_OK) err = epd_cmd(0x01, drv, sizeof(drv));
    if (err == ESP_OK) err = epd_cmd1(0x3C, 0x05);     // border follows white
    if (err == ESP_OK) err = epd_cmd1(0x18, 0x80);     // internal temperature sensor
    if (err == ESP_OK) err = epd_cmd1(0x11, 0x03);     // X then Y increment
    uint8_t x_range[] = {0x00, EPD_ROW_BYTES - 1};
    if (err == ESP_OK) err = epd_cmd(0x44, x_range, sizeof(x_range));
    uint8_t y_range[] = {0x00, 0x00, (EPD_H - 1) & 0xFF, (EPD_H - 1) >> 8};
    if (err == ESP_OK) err = epd_cmd(0x45, y_range, sizeof(y_range));

    if (err == ESP_OK) err = ssd1683_set_cursor();
    if (err == ESP_OK) err = epd_cmd(0x24, NULL, 0);
    if (err == ESP_OK) err = epd_write_plane(frame, INK_WHITE);
    if (err == ESP_OK) err = ssd1683_set_cursor();
    if (err == ESP_OK) err = epd_cmd(0x26, NULL, 0);
    if (err == ESP_OK) err = epd_write_plane(frame, INK_RED);

    int64_t start = esp_timer_get_time();
    if (full) {
        if (err == ESP_OK) err = ssd1683_activate(0xF7);
    } else {
        uint8_t temp[] = {0x5A, 0x00};
        if (err == ESP_OK) err = epd_cmd(0x1A, temp, sizeof(temp));
        if (err == ESP_OK) err = ssd1683_activate(0x91);
        if (err == ESP_OK) err = ssd1683_activate(0xC7);
    }
    int ms = (int)((esp_timer_get_time() - start) / 1000);
    if (err == ESP_OK) err = epd_cmd1(0x10, 0x01);     // deep sleep

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "e-paper refresh failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "e-paper %s refresh in %d ms", full ? "full" : "fast", ms);
    return ESP_OK;
}

static const epd_panel_t s_panel = {
    .name            = "Waveshare ESP32-S3-Zero DEPG0420 SSD1683",
    .depth           = "3 colours, 2 bits per pixel",
    .width           = EPD_W,
    .height          = EPD_H,
    .bits_per_pixel  = 2,
    .ink_mask        = 1 << 0 | 1 << INK_WHITE | 1 << INK_RED,
    .title_y         = 12,
    .title_max_scale = 4,
    .anim_scale      = 3,
    .anim_y          = 56,
    .status_y        = 248,
    .status_scale    = 3,
    .init            = ssd1683_init,
    .update          = ssd1683_update,
};

const epd_panel_t *epd_panel_get(void) { return &s_panel; }
