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

/*
 * XingZhi Cube 1.54-inch TFT: ESP32-S3 at 240 MHz, 16 MB flash, 8 MB octal
 * PSRAM, native USB Serial/JTAG (303a:1001), 1.54" 240x240 ST7789V SPI LCD
 * (no touch), register-less I2S amplifier (MAX98357A) on I2S0 TX and I2S MEMS
 * microphone (INMP441, left channel) on I2S1 RX, and three GPIO buttons
 * (BOOT, Vol-, Vol+).
 *
 * Pins come from the user's verified ESPHome config
 * (xingzhi-voice-assistant.yaml / XingZhi Cube 1.54" TFT).
 */
#include <math.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "dummy_codec.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_lvgl_hold.h"
#include "muse_mem.h"

static const char *TAG = "board";

#define LCD_H_RES 240
#define LCD_V_RES 240
#define LCD_HOST SPI3_HOST
#define LCD_SCLK GPIO_NUM_9
#define LCD_MOSI GPIO_NUM_10
#define LCD_CS GPIO_NUM_14
#define LCD_DC GPIO_NUM_8
#define LCD_RST GPIO_NUM_18
#define LCD_BL GPIO_NUM_13     /* active high PWM */
#define LCD_PCLK_HZ (40 * 1000 * 1000)
/* Two internal DMA buffers of 20 rows (~19 KB total), leaving headroom for
 * Wi-Fi, BLE, and live voice audio. */
#define DRAW_BUF_LINES 20

#define BL_LEDC_MODE LEDC_LOW_SPEED_MODE
#define BL_LEDC_CHANNEL LEDC_CHANNEL_0
#define BL_LEDC_TIMER LEDC_TIMER_0
#define BL_LEDC_RES LEDC_TIMER_10_BIT
#define BL_DUTY_MAX ((1u << 10) - 1u)

/* Register-less simplex I2S audio: MAX98357A speaker amp on I2S0 TX and
 * INMP441 MEMS microphone on I2S1 RX (left slot). */
#define AMP_BCLK GPIO_NUM_15
#define AMP_WS GPIO_NUM_16
#define AMP_DOUT GPIO_NUM_7
#define MIC_BCLK GPIO_NUM_5
#define MIC_WS GPIO_NUM_4
#define MIC_DIN GPIO_NUM_6
#define MIC_GAIN_OFFSET_DB 0

#define TALK_GPIO GPIO_NUM_0   /* BOOT: talk, confirm pairing, Select */
#define MENU_GPIO GPIO_NUM_39  /* Vol-: opens the menu, then moves down */
#define UP_GPIO GPIO_NUM_40    /* Vol+: moves up, or back from a page */

static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_panel_handle_t s_panel;
static muse_gpio_button_t s_talk, s_menu, s_up;
static i2s_chan_handle_t s_mic_rx;
static int s_mic_gain_q8 = 256;
static int32_t s_mic_dc[2];    /* each slot's zero level, x256 */

static esp_err_t init(void)
{
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_talk, TALK_GPIO), TAG, "talk button");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_menu, MENU_GPIO), TAG, "menu button");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_up, UP_GPIO), TAG, "up button");
    s_talk.pressed = gpio_get_level(TALK_GPIO) == 0;
    return ESP_OK;
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    *touch = NULL;

    const ledc_timer_config_t bl_timer = {
        .speed_mode = BL_LEDC_MODE,
        .duty_resolution = BL_LEDC_RES,
        .timer_num = BL_LEDC_TIMER,
        .freq_hz = 20000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t bl_ch = {
        .gpio_num = LCD_BL,
        .speed_mode = BL_LEDC_MODE,
        .channel = BL_LEDC_CHANNEL,
        .timer_sel = BL_LEDC_TIMER,
        .duty = 0,
    };
    if (ledc_timer_config(&bl_timer) != ESP_OK || ledc_channel_config(&bl_ch) != ESP_OK) {
        ESP_LOGE(TAG, "backlight pwm");
        return NULL;
    }

    const spi_bus_config_t bus = {
        .sclk_io_num = LCD_SCLK,
        .mosi_io_num = LCD_MOSI,
        .miso_io_num = GPIO_NUM_NC,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = LCD_H_RES * DRAW_BUF_LINES * (int)sizeof(uint16_t),
    };
    if (spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        ESP_LOGE(TAG, "spi bus");
        return NULL;
    }

    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = LCD_CS,
        .dc_gpio_num = LCD_DC,
        .spi_mode = 0,
        .pclk_hz = LCD_PCLK_HZ,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    if (esp_lcd_new_panel_io_spi(LCD_HOST, &io_cfg, &s_io) != ESP_OK) {
        ESP_LOGE(TAG, "panel io");
        return NULL;
    }

    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 16,
    };
    if (esp_lcd_new_panel_st7789(s_io, &panel_cfg, &s_panel) != ESP_OK) {
        ESP_LOGE(TAG, "st7789");
        return NULL;
    }
    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
    esp_lcd_panel_invert_color(s_panel, true);
    esp_lcd_panel_disp_on_off(s_panel, true);

    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.task_core_id = MUSE_UI_CORE;
    adapter_cfg.task_priority = MUSE_UI_PRIORITY;
    if (esp_lv_adapter_init(&adapter_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "lv adapter");
        return NULL;
    }
    const esp_lv_adapter_display_config_t disp_cfg = {
        .panel = s_panel,
        .panel_io = s_io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = LCD_H_RES,
            .ver_res = LCD_V_RES,
            .buffer_height = DRAW_BUF_LINES,
            .use_psram = false,
            .require_double_buffer = true,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *disp = esp_lv_adapter_register_display(&disp_cfg);
    if (!disp || esp_lv_adapter_start() != ESP_OK) {
        ESP_LOGE(TAG, "lv display");
        return NULL;
    }
    return disp;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

static void set_brightness(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    ledc_set_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL, (uint32_t)pct * BL_DUTY_MAX / 100);
    ledc_update_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL);
}

static void panel_sleep(bool sleep)
{
    esp_lcd_panel_disp_sleep(s_panel, sleep);
}

static void display_pause(bool pause)
{
    muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, pause);
}

static unsigned poll_buttons(void)
{
    unsigned ev = muse_gpio_button_poll(&s_talk) | muse_gpio_button_poll(&s_menu) << 2;
    if (muse_gpio_button_poll(&s_up) & MUSE_BTN_TALK_PRESS) {
        ev |= MUSE_BTN_UP;
    }
    return ev;
}

static void wait_buttons(int timeout_ms)
{
    muse_gpio_button_t *const buttons[] = { &s_talk, &s_menu, &s_up };
    muse_gpio_buttons_wait(buttons, 3, timeout_ms);
}

/* The microphone's data interface has no set_fmt, so esp_codec_dev_open()
 * leaves its 32-bit INMP441 slot timing intact. */
static int mic_enable(const audio_codec_data_if_t *h, esp_codec_dev_type_t type, bool on)
{
    (void)h;
    (void)type;
    (void)on;
    return ESP_CODEC_DEV_OK;
}

static int mic_read(const audio_codec_data_if_t *h, uint8_t *data, int size)
{
    (void)h;
    size_t got = 0;
    if (i2s_channel_read(s_mic_rx, data, size, &got, pdMS_TO_TICKS(1000)) != ESP_OK || got != (size_t)size) {
        return ESP_CODEC_DEV_READ_FAIL;
    }
    int16_t *s = (int16_t *)data;
    for (int i = 0; i < size / 2; i++) {
        int32_t *dc = &s_mic_dc[i & 1];
        *dc += (s[i] * 256 - *dc) >> 8;
        int v = (s[i] - (*dc >> 8)) * s_mic_gain_q8 >> 8;
        s[i] = v > INT16_MAX ? INT16_MAX : v < INT16_MIN ? INT16_MIN : v;
    }
    return ESP_CODEC_DEV_OK;
}

static void set_mic_gain(esp_codec_dev_handle_t mic, int db)
{
    (void)mic;
    db = db < 0 ? 0 : db > 60 ? 60 : db;
    s_mic_gain_q8 = (int)(256.0f * powf(10.0f, (db - MIC_GAIN_OFFSET_DB) / 20.0f));
}

static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    i2s_chan_handle_t amp_tx = NULL;
    i2s_chan_config_t amp_chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    amp_chan.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&amp_chan, &amp_tx, NULL), TAG, "amp channel");
    const i2s_std_config_t amp_std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = AMP_BCLK,
            .ws = AMP_WS,
            .dout = AMP_DOUT,
            .din = I2S_GPIO_UNUSED,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(amp_tx, &amp_std), TAG, "amp std");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(amp_tx), TAG, "amp enable");

    i2s_chan_config_t mic_chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    mic_chan.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&mic_chan, NULL, &s_mic_rx), TAG, "mic channel");
    i2s_std_config_t mic_std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = MIC_BCLK,
            .ws = MIC_WS,
            .dout = I2S_GPIO_UNUSED,
            .din = MIC_DIN,
        },
    };
    /* 32-bit slots (64 clocks a frame) for the INMP441; each sample is the
     * slot's top 16 bits. */
    mic_std.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT;
    mic_std.slot_cfg.ws_width = 32;
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_mic_rx, &mic_std), TAG, "mic std");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_mic_rx), TAG, "mic enable");

    audio_codec_i2s_cfg_t amp_i2s = { .port = I2S_NUM_0, .tx_handle = amp_tx };
    const audio_codec_data_if_t *amp_data = audio_codec_new_i2s_data(&amp_i2s);
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(amp_data && gpio_if, ESP_ERR_NO_MEM, TAG, "codec interfaces");

    dummy_codec_cfg_t amp_dummy = { .gpio_if = gpio_if, .pa_pin = -1 };
    const audio_codec_if_t *amp_codec = dummy_codec_new(&amp_dummy);
    ESP_RETURN_ON_FALSE(amp_codec, ESP_FAIL, TAG, "dummy codec");
    static const audio_codec_data_if_t mic_data = { .enable = mic_enable, .read = mic_read };

    esp_codec_dev_cfg_t out_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = amp_codec,
        .data_if = amp_data,
    };
    esp_codec_dev_cfg_t in_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .data_if = &mic_data,
    };
    *spk = esp_codec_dev_new(&out_cfg);
    *mic = esp_codec_dev_new(&in_cfg);
    ESP_RETURN_ON_FALSE(*spk && *mic, ESP_FAIL, TAG, "codec dev");
    ESP_LOGI(TAG, "audio: MAX98357A on I2S0 tx (15/16/7), INMP441 on I2S1 rx (5/4/6)");
    return ESP_OK;
}

static esp_err_t power_off(void)
{
    set_brightness(0);
    esp_lcd_panel_disp_on_off(s_panel, false);
    while (gpio_get_level(TALK_GPIO) == 0) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    ESP_RETURN_ON_ERROR(esp_sleep_enable_ext0_wakeup(TALK_GPIO, 0), TAG, "wake button");
    esp_deep_sleep_start();
    return ESP_FAIL;
}

static void safe_display_off(void)
{
    muse_board_pin_hold(LCD_BL, 0);
}

static bool safe_key(void)
{
    return muse_gpio_safe_key(TALK_GPIO, true);
}

static const muse_board_t s_board = {
    .name = "XingZhi Cube 1.54-inch TFT",
    .width = LCD_H_RES,
    .height = LCD_V_RES,
    .round = false,
    .touch = false,
    .diagonal_in = 1.54f,
    .talk_button = "boot",
    .aux_button = "Vol-",
    .wake_button = "boot",
    .talk_hint = { LV_ALIGN_BOTTOM_LEFT, 8, -8 },
    .aux_hint = { LV_ALIGN_BOTTOM_RIGHT, -8, -8 },
    .frame_ms = 40,
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .safe_display_off = safe_display_off,
    .panel_sleep = panel_sleep,
    .display_pause = display_pause,
    .audio_init = audio_init,
    .mic_slot = 0,              /* left channel (INMP441 L/R tied low) */
    .set_mic_gain = set_mic_gain,
    .poll_buttons = poll_buttons,
    .wait_buttons = wait_buttons,
    .read_power = NULL,
    .power_off = power_off,
    .safe_key = safe_key,
};

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
