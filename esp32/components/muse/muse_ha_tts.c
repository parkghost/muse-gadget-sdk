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

/* Home Assistant backend of muse_http_tts.c: /api/tts_get_url, then the MP3 it links to. */

#include "muse_http_tts_backend.h"
#include "muse_ha_tts_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "sdkconfig.h"

static const char *TAG = "muse_ha_tts";

#define HA_TTS_RESP_MAX     2048
#define HA_TTS_URL_MAX      512
#define HA_TTS_TIMEOUT_MS   15000

static bool build_tts_endpoint(const char *base_url, char *out, size_t out_cap) {
    if (!base_url || !base_url[0] || !out || out_cap == 0) return false;
    size_t len = strlen(base_url);
    while (len > 0 && base_url[len - 1] == '/') {
        len--;
    }
    static const char suffix[] = "/api/tts_get_url";
    if (len == 0 || len + sizeof(suffix) > out_cap) return false;
    memcpy(out, base_url, len);
    memcpy(out + len, suffix, sizeof(suffix));
    return true;
}

static bool fetch_audio_url(uint32_t job_gen, const char *text, char *out_url, size_t out_cap) {
    char endpoint[HA_TTS_URL_MAX];
    if (!build_tts_endpoint(CONFIG_MUSE_HA_TTS_URL, endpoint, sizeof(endpoint))) {
        ESP_LOGW(TAG, "invalid HA TTS base URL");
        return false;
    }

    char *body = muse_ha_tts_build_request(CONFIG_MUSE_HA_TTS_ENGINE_ID, text, CONFIG_MUSE_HA_TTS_LANGUAGE);
    if (!body) {
        ESP_LOGW(TAG, "failed to build tts_get_url request");
        return false;
    }
    size_t body_len = strlen(body);

    char auth[256];
    int auth_len = snprintf(auth, sizeof(auth), "Bearer %s", CONFIG_MUSE_HA_TTS_TOKEN);
    if (auth_len <= 7 || (size_t)auth_len >= sizeof(auth)) {
        cJSON_free(body);
        ESP_LOGW(TAG, "HA TTS token invalid length");
        return false;
    }

    esp_http_client_config_t cfg = {
        .url = endpoint,
        .method = HTTP_METHOD_POST,
        .timeout_ms = HA_TTS_TIMEOUT_MS,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .crt_bundle_attach = muse_http_tts_is_https(endpoint) ? esp_crt_bundle_attach : NULL,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        cJSON_free(body);
        return false;
    }

    bool ok = false;
    char *resp = NULL;
    if (esp_http_client_set_header(client, "Content-Type", "application/json") != ESP_OK ||
        esp_http_client_set_header(client, "Authorization", auth) != ESP_OK) {
        ESP_LOGW(TAG, "failed to set request headers");
        goto cleanup;
    }

    esp_err_t err = esp_http_client_open(client, (int)body_len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "tts_get_url connect failed: %s", esp_err_to_name(err));
        goto cleanup;
    }

    size_t written = 0;
    while (written < body_len) {
        if (!muse_http_tts_live(job_gen)) goto cleanup;
        int w = esp_http_client_write(client, body + written, (int)(body_len - written));
        if (w <= 0) {
            ESP_LOGW(TAG, "tts_get_url write failed");
            goto cleanup;
        }
        written += (size_t)w;
    }

    if (esp_http_client_fetch_headers(client) < 0) {
        ESP_LOGW(TAG, "tts_get_url fetch headers failed");
        goto cleanup;
    }

    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGW(TAG, "tts_get_url HTTP status %d", status);
        goto cleanup;
    }

    resp = malloc(HA_TTS_RESP_MAX);
    if (!resp) goto cleanup;

    size_t resp_len = 0;
    while (resp_len < HA_TTS_RESP_MAX - 1) {
        if (!muse_http_tts_live(job_gen)) goto cleanup;
        int r = esp_http_client_read(client, resp + resp_len, (int)(HA_TTS_RESP_MAX - 1 - resp_len));
        if (r < 0) {
            ESP_LOGW(TAG, "tts_get_url read failed");
            goto cleanup;
        }
        if (r == 0) break;
        resp_len += (size_t)r;
    }
    resp[resp_len] = '\0';

    if (!muse_ha_tts_parse_response(CONFIG_MUSE_HA_TTS_URL, resp, out_url, out_cap)) {
        ESP_LOGW(TAG, "tts_get_url response missing audio URL");
        goto cleanup;
    }
    ok = true;

cleanup:
    free(resp);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    cJSON_free(body);
    return ok;
}

static bool stream_mp3_url(uint32_t job_gen, const char *audio_url, size_t *total_out) {
    *total_out = 0;
    esp_http_client_config_t cfg = {
        .url = audio_url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = HA_TTS_TIMEOUT_MS,
        .buffer_size = 4096,
        .crt_bundle_attach = muse_http_tts_is_https(audio_url) ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;

    bool ok = false;
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "tts_proxy connect failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    if (esp_http_client_fetch_headers(client) < 0) {
        ESP_LOGW(TAG, "tts_proxy fetch headers failed");
        goto cleanup;
    }
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGW(TAG, "tts_proxy HTTP status %d", status);
        goto cleanup;
    }
    ok = muse_http_tts_stream_body(client, job_gen, total_out);

cleanup:
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return ok;
}

bool muse_http_tts_backend_configured(void) {
    return CONFIG_MUSE_HA_TTS_URL[0] != '\0' && CONFIG_MUSE_HA_TTS_TOKEN[0] != '\0' &&
           CONFIG_MUSE_HA_TTS_ENGINE_ID[0] != '\0';
}

const char *muse_http_tts_backend_name(void) {
    return "Home Assistant " CONFIG_MUSE_HA_TTS_ENGINE_ID;
}

bool muse_http_tts_backend_fetch(uint32_t gen, const char *text, size_t *total) {
    char audio_url[HA_TTS_URL_MAX];
    *total = 0;
    if (!fetch_audio_url(gen, text, audio_url, sizeof(audio_url)) || !muse_http_tts_live(gen)) {
        return false;
    }
    return stream_mp3_url(gen, audio_url, total);
}
