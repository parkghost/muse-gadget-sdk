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

/* Azure AI Speech backend of muse_http_tts.c: one POST of SSML to the
 * text-to-speech REST API, whose MP3 response streams back as it is made. */

#include "muse_azure_tts.h"
#include "muse_http_tts_backend.h"
#include "muse_azure_tts_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

static const char *TAG = "muse_azure_tts";

#define AZURE_TTS_URL_MAX     160
#define AZURE_TTS_TIMEOUT_MS  15000
#define AZURE_TTS_FORMAT      "audio-24khz-48kbitrate-mono-mp3"

#define AZURE_REGION_MAX      32
#define AZURE_KEY_MAX         129
#define AZURE_VOICE_MAX       64

/* The settings in use: written by the setters, copied by each request. */
typedef struct {
    char region[AZURE_REGION_MAX];
    char key[AZURE_KEY_MAX];
    char voice[AZURE_VOICE_MAX];
} azure_settings_t;

static azure_settings_t s_settings = {
    .region = CONFIG_MUSE_AZURE_TTS_REGION,
    .key = CONFIG_MUSE_AZURE_TTS_KEY,
    .voice = CONFIG_MUSE_AZURE_TTS_VOICE,
};
static SemaphoreHandle_t s_mux;
static StaticSemaphore_t s_mux_buf;
static char s_name[sizeof("Azure AI Speech ") + AZURE_VOICE_MAX];

static void lock(void) {
    /* Made on first use: the setters may run before muse_http_tts_init(). */
    static portMUX_TYPE once = portMUX_INITIALIZER_UNLOCKED;
    taskENTER_CRITICAL(&once);
    if (!s_mux) s_mux = xSemaphoreCreateMutexStatic(&s_mux_buf);
    taskEXIT_CRITICAL(&once);
    xSemaphoreTake(s_mux, portMAX_DELAY);
}

static void unlock(void) {
    xSemaphoreGive(s_mux);
}

static bool set_field(char *field, size_t cap, const char *value, bool ok) {
    if (!ok || strlen(value) >= cap) return false;
    lock();
    memcpy(field, value, strlen(value) + 1);
    unlock();
    return true;
}

bool muse_azure_tts_set_region(const char *region) {
    return set_field(s_settings.region, sizeof(s_settings.region), region,
                     muse_azure_tts_valid_region(region));
}

bool muse_azure_tts_set_key(const char *key) {
    return set_field(s_settings.key, sizeof(s_settings.key), key,
                     key && (!key[0] || muse_azure_tts_valid_key(key)));
}

bool muse_azure_tts_set_voice(const char *voice) {
    return set_field(s_settings.voice, sizeof(s_settings.voice), voice,
                     muse_azure_tts_valid_voice(voice));
}

void muse_azure_tts_get(char *region, size_t region_cap, char *voice, size_t voice_cap, bool *has_key) {
    lock();
    if (region && region_cap) snprintf(region, region_cap, "%s", s_settings.region);
    if (voice && voice_cap) snprintf(voice, voice_cap, "%s", s_settings.voice);
    if (has_key) *has_key = s_settings.key[0] != '\0';
    unlock();
}

static void snapshot(azure_settings_t *out) {
    lock();
    *out = s_settings;
    unlock();
}

bool muse_http_tts_backend_configured(void) {
    azure_settings_t now;
    snapshot(&now);
    bool ok = now.key[0] && muse_azure_tts_valid_region(now.region) && muse_azure_tts_valid_voice(now.voice);
    memset(now.key, 0, sizeof(now.key));
    return ok;
}

const char *muse_http_tts_backend_name(void) {
    char voice[AZURE_VOICE_MAX];
    muse_azure_tts_get(NULL, 0, voice, sizeof(voice), NULL);
    snprintf(s_name, sizeof(s_name), "Azure AI Speech %s", voice);
    return s_name;
}

bool muse_http_tts_backend_fetch(uint32_t gen, const char *text, size_t *total) {
    *total = 0;
    /* In PSRAM-backed heap rather than on the task's stack. */
    azure_settings_t *now = malloc(sizeof(*now));
    if (!now) return false;
    snapshot(now);
    char url[AZURE_TTS_URL_MAX];
    char *ssml = NULL;
    esp_http_client_handle_t client = NULL;
    bool ok = false;
    if (!now->key[0] || !muse_azure_tts_endpoint(now->region, url, sizeof(url))) {
        ESP_LOGW(TAG, "Azure key or region not set");
        goto cleanup;
    }
    ssml = muse_azure_tts_build_ssml(now->voice, text);
    if (!ssml) {
        ESP_LOGW(TAG, "could not build SSML (voice name %s)", now->voice);
        goto cleanup;
    }
    size_t body_len = strlen(ssml);

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = AZURE_TTS_TIMEOUT_MS,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
    };
    client = esp_http_client_init(&cfg);
    if (!client) goto cleanup;

    if (esp_http_client_set_header(client, "Ocp-Apim-Subscription-Key", now->key) != ESP_OK ||
        esp_http_client_set_header(client, "Content-Type", "application/ssml+xml") != ESP_OK ||
        esp_http_client_set_header(client, "X-Microsoft-OutputFormat", AZURE_TTS_FORMAT) != ESP_OK ||
        esp_http_client_set_header(client, "User-Agent", "muse-gadget") != ESP_OK) {
        ESP_LOGW(TAG, "failed to set request headers");
        goto cleanup;
    }

    esp_err_t err = esp_http_client_open(client, (int)body_len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "connect failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    size_t written = 0;
    while (written < body_len) {
        if (!muse_http_tts_live(gen)) goto cleanup;
        int w = esp_http_client_write(client, ssml + written, (int)(body_len - written));
        if (w <= 0) {
            ESP_LOGW(TAG, "write failed");
            goto cleanup;
        }
        written += (size_t)w;
    }
    if (esp_http_client_fetch_headers(client) < 0) {
        ESP_LOGW(TAG, "fetch headers failed");
        goto cleanup;
    }
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        /* 401: wrong key or region; 429: the free tier's rate limit. */
        ESP_LOGW(TAG, "HTTP status %d", status);
        goto cleanup;
    }
    ok = muse_http_tts_stream_body(client, gen, total);

cleanup:
    if (client) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    free(ssml);
    memset(now, 0, sizeof(*now));   /* the key */
    free(now);
    return ok;
}
