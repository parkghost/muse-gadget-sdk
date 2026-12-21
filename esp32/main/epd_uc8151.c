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

// ESP32-C3 Super Mini Plus wired to a Good Display GDEW029T5D: 2.9 inch
// 128x296 monochrome e-paper, UC8151D controller on SPI2, manual chip select,
// panel always powered. Displayed rotated 270 degrees (landscape 296x128),
// matching ESPHome's DISPLAY_ROTATION_270_DEGREES: nx = ly, ny = NATIVE_H - 1 - lx.
//
// Init sequence and partial-refresh register LUTs from the
// parkghost/esphome-epaper `epaper_spi` UC8151 driver (Apache-2.0):
// full refresh uses the OTP waveform; partial refresh runs the single-phase
// differential register LUT (0x20..0x24) against `prev`. UC8151 BUSY is
// active-LOW. Pins from nologo_esp32c3_super_mini_plus_epd_v1.yaml.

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

#define EPD_SPI_HZ          (2 * 1000 * 1000)
#define EPD_NATIVE_W        128
#define EPD_NATIVE_H        296
#define EPD_NATIVE_ROW      (EPD_NATIVE_W / 8)       // 16 bytes
#define EPD_W               EPD_NATIVE_H             // 296 (landscape, rotated 270 deg)
#define EPD_H               EPD_NATIVE_W             // 128
#define EPD_LOGICAL_ROW     (EPD_W / 8)              // 37 bytes
#define EPD_FRAME_BYTES     (EPD_NATIVE_ROW * EPD_NATIVE_H)   // 4736 bytes
#define EPD_CHUNK_BYTES     512
#define EPD_BUSY_TIMEOUT_MS 15000

// Single-phase differential partial-refresh waveform LUTs (Good Display "2in9d"
// reference, _PHASE = 0x60 from parkghost/esphome-epaper models/uc8151.py).
#define UC8151_PARTIAL_PHASE 0x60

static const uint8_t s_lut_vcom[44] = {
    0x02, UC8151_PARTIAL_PHASE, 0x00, 0x00, 0x00, 0x01,
};
static const uint8_t s_lut_ww[42] = {0};
static const uint8_t s_lut_bw[42] = {
    0x80, UC8151_PARTIAL_PHASE, 0x00, 0x00, 0x00, 0x01,
};
static const uint8_t s_lut_wb[42] = {
    0x40, UC8151_PARTIAL_PHASE, 0x00, 0x00, 0x00, 0x01,
};
static const uint8_t s_lut_bb[42] = {0};

#if CONFIG_HOMEHUB_C3_EPD29_PANEL_GDEW029T5D_GRAY4
// 4-level gray waveform LUTs for GDEW029T5D (UC8151D), from ZinggJM/GxEPD2_4G
// (src/epd/GxEPD2_290_T5D.cpp). Plane mapping:
//   level 3 (white):      OLD (0x10) = 1, NEW (0x13) = 1
//   level 2 (light gray): OLD (0x10) = 1, NEW (0x13) = 0
//   level 1 (dark gray):  OLD (0x10) = 0, NEW (0x13) = 1
//   level 0 (black):      OLD (0x10) = 0, NEW (0x13) = 0
static const uint8_t s_lut_vcom_4g[44] = {
    0x00, 0x0A, 0x00, 0x00, 0x00, 0x01,
    0x00, 0x14, 0x14, 0x00, 0x00, 0x01,
    0x00, 0x14, 0x00, 0x00, 0x00, 0x01,
    0x00, 0x38, 0x00, 0x00, 0x00, 0x01,
};
static const uint8_t s_lut_ww_4g[42] = {
    0x40, 0x0A, 0x00, 0x00, 0x00, 0x01,
    0x90, 0x14, 0x14, 0x00, 0x00, 0x01,
    0x10, 0x14, 0x0A, 0x00, 0x00, 0x01,
    0xA0, 0x38, 0x00, 0x00, 0x00, 0x01,
};
static const uint8_t s_lut_bw_4g[42] = {
    0x40, 0x0A, 0x00, 0x00, 0x00, 0x01,
    0x90, 0x14, 0x14, 0x00, 0x00, 0x01,
    0x00, 0x14, 0x0A, 0x00, 0x00, 0x01,
    0x99, 0x0C, 0x01, 0x03, 0x04, 0x01,
};
static const uint8_t s_lut_wb_4g[42] = {
    0x40, 0x0A, 0x00, 0x00, 0x00, 0x01,
    0x90, 0x14, 0x14, 0x00, 0x00, 0x01,
    0x00, 0x14, 0x0A, 0x00, 0x00, 0x01,
    0x99, 0x0B, 0x04, 0x04, 0x01, 0x01,
};
static const uint8_t s_lut_bb_4g[42] = {
    0x80, 0x0A, 0x00, 0x00, 0x00, 0x01,
    0x90, 0x14, 0x14, 0x00, 0x00, 0x01,
    0x20, 0x14, 0x0A, 0x00, 0x00, 0x01,
    0x50, 0x24, 0x00, 0x00, 0x00, 0x01,
};
#endif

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

static esp_err_t epd_write_fill(uint8_t value, size_t len) {
    gpio_set_level(EPD_PIN_DC, 1);
    gpio_set_level(EPD_PIN_CS, 0);
    memset(s_chunk, value, EPD_CHUNK_BYTES);
    esp_err_t err = ESP_OK;
    while (len && err == ESP_OK) {
        size_t n = len < EPD_CHUNK_BYTES ? len : EPD_CHUNK_BYTES;
        err = epd_send(s_chunk, n);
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

// UC8151 BUSY is active-LOW: 0 = busy, 1 = idle.
static esp_err_t epd_wait_idle(void) {
    int64_t give_up = esp_timer_get_time() + EPD_BUSY_TIMEOUT_MS * 1000LL;
    while (gpio_get_level(EPD_PIN_BUSY) == 0) {
        if (esp_timer_get_time() > give_up) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_OK;
}

// Stream a 296x128 1-bpp MSB-first frame (1 = white) rotated 270 degrees
// clockwise directly into s_chunk (32 native rows = 512 bytes per band),
// so no extra 4.7 KB rotation buffer is needed on RAM-tight targets.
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

static esp_err_t uc8151_init_full(void) {
    static const uint8_t panel_setting[] = {0x1F, 0x0D};  // KW, LUT from OTP
    static const uint8_t resolution[] = {
        EPD_NATIVE_W & 0xFF,
        (EPD_NATIVE_H >> 8) & 0xFF,
        EPD_NATIVE_H & 0xFF,
    };
    esp_err_t err = epd_cmd(0x00, panel_setting, sizeof(panel_setting));
    if (err == ESP_OK) err = epd_cmd(0x61, resolution, sizeof(resolution));
    if (err == ESP_OK) err = epd_cmd1(0x50, 0x97);  // VCOM and data interval
    return err;
}

static esp_err_t uc8151_init_partial(void) {
    static const uint8_t power_setting[] = {0x03, 0x00, 0x2B, 0x2B, 0x03};
    static const uint8_t booster[] = {0x17, 0x17, 0x17};
    static const uint8_t panel_setting[] = {0xBF, 0x0D};  // LUT from register
    static const uint8_t resolution[] = {
        EPD_NATIVE_W & 0xFF,
        (EPD_NATIVE_H >> 8) & 0xFF,
        EPD_NATIVE_H & 0xFF,
    };
    esp_err_t err = epd_cmd(0x01, power_setting, sizeof(power_setting));
    if (err == ESP_OK) err = epd_cmd(0x06, booster, sizeof(booster));
    if (err == ESP_OK) err = epd_cmd(0x00, panel_setting, sizeof(panel_setting));
    if (err == ESP_OK) err = epd_cmd1(0x30, 0x3C);  // PLL control
    if (err == ESP_OK) err = epd_cmd(0x61, resolution, sizeof(resolution));
    if (err == ESP_OK) err = epd_cmd1(0x82, 0x12);  // VCOM DC setting
    if (err == ESP_OK) err = epd_cmd(0x20, s_lut_vcom, sizeof(s_lut_vcom));
    if (err == ESP_OK) err = epd_cmd(0x21, s_lut_ww, sizeof(s_lut_ww));
    if (err == ESP_OK) err = epd_cmd(0x22, s_lut_bw, sizeof(s_lut_bw));
    if (err == ESP_OK) err = epd_cmd(0x23, s_lut_wb, sizeof(s_lut_wb));
    if (err == ESP_OK) err = epd_cmd(0x24, s_lut_bb, sizeof(s_lut_bb));
    return err;
}

static esp_err_t uc8151_init(void) {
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

static esp_err_t uc8151_update(const uint8_t *frame, const uint8_t *prev, bool full) {
    // Panel sleeps between updates; hardware reset wakes it.
    gpio_set_level(EPD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));

    esp_err_t err = epd_wait_idle();
    if (err == ESP_OK) err = uc8151_init_full();
    if (err == ESP_OK && !full && prev != NULL) {
        err = uc8151_init_partial();
    }

    // OLD data (0x10): full -> 0xFF, partial -> previous frame.
    if (err == ESP_OK) err = epd_cmd(0x10, NULL, 0);
    if (err == ESP_OK) {
        if (!full && prev != NULL) {
            err = epd_write_rotated_270(prev);
        } else {
            err = epd_write_fill(0xFF, EPD_FRAME_BYTES);
        }
    }

    // NEW data (0x13): current frame (1 = white, 0 = black).
    if (err == ESP_OK) err = epd_cmd(0x13, NULL, 0);
    if (err == ESP_OK) err = epd_write_rotated_270(frame);

    int64_t start = esp_timer_get_time();
    if (err == ESP_OK) err = epd_cmd(0x04, NULL, 0);  // power on
    if (err == ESP_OK) err = epd_wait_idle();
    if (err == ESP_OK) err = epd_cmd(0x12, NULL, 0);  // display refresh
    if (err == ESP_OK) err = epd_wait_idle();
    int ms = (int)((esp_timer_get_time() - start) / 1000);

    if (err == ESP_OK) err = epd_cmd1(0x50, 0xF7);    // border floating
    if (err == ESP_OK) err = epd_cmd(0x02, NULL, 0);  // power off
    if (err == ESP_OK) err = epd_wait_idle();
    if (err == ESP_OK) err = epd_cmd1(0x07, 0xA5);    // deep sleep

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "e-paper refresh failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "e-paper %s refresh in %d ms", full ? "full" : "partial", ms);
    return ESP_OK;
}

#if CONFIG_HOMEHUB_C3_EPD29_PANEL_GDEW029T5D_GRAY4
// Stream one 1-bit plane of a 296x128 packed 2-bpp MSB-first frame rotated
// 270 degrees clockwise directly into s_chunk (bit_shift 1 = 0x10 OLD, 0 = 0x13 NEW).
static esp_err_t epd_write_gray4_plane_rotated_270(const uint8_t *frame, int bit_shift) {
    enum { BAND_ROWS = EPD_CHUNK_BYTES / EPD_NATIVE_ROW, LOGICAL_ROW_2BPP = EPD_W / 4 };
    gpio_set_level(EPD_PIN_DC, 1);
    gpio_set_level(EPD_PIN_CS, 0);
    esp_err_t err = ESP_OK;
    for (int ny0 = 0; ny0 < EPD_NATIVE_H && err == ESP_OK; ny0 += BAND_ROWS) {
        int rows = EPD_NATIVE_H - ny0;
        if (rows > BAND_ROWS) rows = BAND_ROWS;
        memset(s_chunk, 0, (size_t)rows * EPD_NATIVE_ROW);
        for (int r = 0; r < rows; r++) {
            const int lx = EPD_NATIVE_H - 1 - (ny0 + r);
            const int lx_byte = lx >> 2;
            const int lx_shift = 6 - 2 * (lx & 3);
            uint8_t *dst_row = s_chunk + (size_t)r * EPD_NATIVE_ROW;
            for (int ly = 0; ly < EPD_H; ly++) {
                const uint8_t level = (uint8_t)((frame[(size_t)ly * LOGICAL_ROW_2BPP + lx_byte] >> lx_shift) & 0x03);
                if ((level >> bit_shift) & 1) {
                    dst_row[ly >> 3] |= (uint8_t)(0x80u >> (ly & 7));
                }
            }
        }
        err = epd_send(s_chunk, (size_t)rows * EPD_NATIVE_ROW);
    }
    gpio_set_level(EPD_PIN_CS, 1);
    return err;
}

static esp_err_t uc8151_init_gray4(void) {
    static const uint8_t panel_setting[] = {0xBF, 0x0D};  // LUT from register, 128x296
    static const uint8_t resolution[] = {
        EPD_NATIVE_W & 0xFF,
        (EPD_NATIVE_H >> 8) & 0xFF,
        EPD_NATIVE_H & 0xFF,
    };
    esp_err_t err = epd_cmd(0x00, panel_setting, sizeof(panel_setting));
    if (err == ESP_OK) err = epd_cmd(0x61, resolution, sizeof(resolution));
    if (err == ESP_OK) err = epd_cmd1(0x82, 0x08);  // less negative VCOM for brighter white / balanced gray
    if (err == ESP_OK) err = epd_cmd1(0x50, 0x17);  // VCOM and data interval (matches GxEPD2_4G)
    if (err == ESP_OK) err = epd_cmd(0x20, s_lut_vcom_4g, sizeof(s_lut_vcom_4g));
    if (err == ESP_OK) err = epd_cmd(0x21, s_lut_ww_4g, sizeof(s_lut_ww_4g));
    if (err == ESP_OK) err = epd_cmd(0x22, s_lut_bw_4g, sizeof(s_lut_bw_4g));
    if (err == ESP_OK) err = epd_cmd(0x23, s_lut_wb_4g, sizeof(s_lut_wb_4g));
    if (err == ESP_OK) err = epd_cmd(0x24, s_lut_bb_4g, sizeof(s_lut_bb_4g));
    return err;
}

static esp_err_t uc8151_fast_clear_white(void) {
    // Fast single-phase clear-to-white register LUT (~1s): sends OLD=0x00,
    // NEW=0xFF so every pixel receives the BW white-clearing pulse before the
    // gentler 4-gray waveform runs.
    enum { CLEAR_FRAMES = 0x30 };
    static const uint8_t lut_vcom[44] = {0x02, CLEAR_FRAMES, 0x00, 0x00, 0x00, 0x01};
    static const uint8_t lut_zero[42] = {0};
    static const uint8_t lut_bw[42] = {0x80, CLEAR_FRAMES, 0x00, 0x00, 0x00, 0x01};
    static const uint8_t panel_setting[] = {0xBF, 0x0D};  // LUT from register
    static const uint8_t power_setting[] = {0x03, 0x00, 0x2B, 0x2B, 0x03};
    static const uint8_t booster[] = {0x17, 0x17, 0x17};
    static const uint8_t resolution[] = {
        EPD_NATIVE_W & 0xFF,
        (EPD_NATIVE_H >> 8) & 0xFF,
        EPD_NATIVE_H & 0xFF,
    };

    esp_err_t err = epd_cmd(0x01, power_setting, sizeof(power_setting));
    if (err == ESP_OK) err = epd_cmd(0x06, booster, sizeof(booster));
    if (err == ESP_OK) err = epd_cmd(0x00, panel_setting, sizeof(panel_setting));
    if (err == ESP_OK) err = epd_cmd1(0x30, 0x3C);  // PLL 50 Hz
    if (err == ESP_OK) err = epd_cmd(0x61, resolution, sizeof(resolution));
    if (err == ESP_OK) err = epd_cmd1(0x82, 0x12);  // VCOM DC
    if (err == ESP_OK) err = epd_cmd1(0x50, 0x97);
    if (err == ESP_OK) err = epd_cmd(0x20, lut_vcom, sizeof(lut_vcom));
    if (err == ESP_OK) err = epd_cmd(0x21, lut_zero, sizeof(lut_zero));
    if (err == ESP_OK) err = epd_cmd(0x22, lut_bw, sizeof(lut_bw));
    if (err == ESP_OK) err = epd_cmd(0x23, lut_zero, sizeof(lut_zero));
    if (err == ESP_OK) err = epd_cmd(0x24, lut_zero, sizeof(lut_zero));
    if (err == ESP_OK) err = epd_cmd(0x10, NULL, 0);
    if (err == ESP_OK) err = epd_write_fill(0x00, EPD_FRAME_BYTES);
    if (err == ESP_OK) err = epd_cmd(0x13, NULL, 0);
    if (err == ESP_OK) err = epd_write_fill(0xFF, EPD_FRAME_BYTES);
    if (err == ESP_OK) err = epd_cmd(0x04, NULL, 0);  // power on
    if (err == ESP_OK) err = epd_wait_idle();
    if (err == ESP_OK) err = epd_cmd(0x12, NULL, 0);  // fast clear refresh
    if (err == ESP_OK) err = epd_wait_idle();
    return err;
}

static esp_err_t uc8151_update_gray4(const uint8_t *frame) {
    gpio_set_level(EPD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));

    esp_err_t err = epd_wait_idle();
    int64_t start = esp_timer_get_time();

    // Fast register-LUT white clear before applying the 4-gray waveform.
    if (err == ESP_OK) err = uc8151_fast_clear_white();
    if (err == ESP_OK) err = uc8151_init_gray4();

    // 0x10 = MSB of 2-bit level, 0x13 = LSB of 2-bit level.
    if (err == ESP_OK) err = epd_cmd(0x10, NULL, 0);
    if (err == ESP_OK) err = epd_write_gray4_plane_rotated_270(frame, 1);
    if (err == ESP_OK) err = epd_cmd(0x13, NULL, 0);
    if (err == ESP_OK) err = epd_write_gray4_plane_rotated_270(frame, 0);

    if (err == ESP_OK) err = epd_cmd(0x12, NULL, 0);  // 4-gray display refresh
    if (err == ESP_OK) err = epd_wait_idle();
    int ms = (int)((esp_timer_get_time() - start) / 1000);

    if (err == ESP_OK) err = epd_cmd1(0x50, 0xF7);    // border floating
    if (err == ESP_OK) err = epd_cmd(0x02, NULL, 0);  // power off
    if (err == ESP_OK) err = epd_wait_idle();
    if (err == ESP_OK) err = epd_cmd1(0x07, 0xA5);    // deep sleep

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "e-paper gray4 refresh failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "e-paper gray4 refresh in %d ms (with fast clear)", ms);
    return ESP_OK;
}
#endif

static const epd_panel_t s_panel = {
#if CONFIG_HOMEHUB_C3_EPD29_PANEL_GDEW029T5D_GRAY4
    .name            = "Nologo ESP32-C3 Super Mini Plus WFT0290CZ10 4-Gray UC8151",
    .depth           = "4 gray levels, 2 bits per pixel",
#else
    .name            = "Nologo ESP32-C3 Super Mini Plus WFT0290CZ10 UC8151",
    .depth           = "1-bit monochrome",
#endif
    .width           = EPD_W,
    .height          = EPD_H,
    .bits_per_pixel  = 1,
    .title_y         = 6,
    .title_max_scale = 2,
    .anim_scale      = 1,
    .anim_y          = 32,
    .status_y        = 104,
    .status_scale    = 2,
    .init            = uc8151_init,
    .update          = uc8151_update,
#if CONFIG_HOMEHUB_C3_EPD29_PANEL_GDEW029T5D_GRAY4
    .update_gray4    = uc8151_update_gray4,
#endif
};

const epd_panel_t *epd_panel_get(void) { return &s_panel; }
