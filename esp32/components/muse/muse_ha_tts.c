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

#include "muse_ha_tts.h"
#include "muse_ha_tts_util.h"
#include "muse_tts.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "muse_ha_tts";

#define HA_TTS_STREAM_BYTES (64 * 1024)
#define HA_TTS_TEXT_MAX     4096
#define HA_TTS_RESP_MAX     2048
#define HA_TTS_URL_MAX      512
#define HA_TTS_CHUNK_BYTES  2048
#define HA_TTS_TIMEOUT_MS   15000

static StreamBufferHandle_t s_mp3_stream;
static SemaphoreHandle_t s_req_mux;
static SemaphoreHandle_t s_stream_mux;
static TaskHandle_t s_worker;

static char *s_req_text;
static char *s_work_text;
static uint32_t s_req_gen;

static atomic_uint_least32_t s_active_gen;
static atomic_uint_least32_t s_stream_gen;
static atomic_int s_stream_state;
static atomic_bool s_initialized;

static bool is_https_url(const char *url) {
    return url && strncmp(url, "https://", 8) == 0;
}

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
        .crt_bundle_attach = is_https_url(endpoint) ? esp_crt_bundle_attach : NULL,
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
        if (atomic_load(&s_active_gen) != job_gen) goto cleanup;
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
        if (atomic_load(&s_active_gen) != job_gen) goto cleanup;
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
    uint8_t *chunk = malloc(HA_TTS_CHUNK_BYTES);
    if (!chunk) return false;

    esp_http_client_config_t cfg = {
        .url = audio_url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = HA_TTS_TIMEOUT_MS,
        .buffer_size = 4096,
        .crt_bundle_attach = is_https_url(audio_url) ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        free(chunk);
        return false;
    }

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

    for (;;) {
        if (atomic_load(&s_active_gen) != job_gen) {
            goto cleanup;
        }
        int n = esp_http_client_read(client, (char *)chunk, HA_TTS_CHUNK_BYTES);
        if (n > 0) {
            size_t off = 0;
            while (off < (size_t)n) {
                if (atomic_load(&s_active_gen) != job_gen) {
                    goto cleanup;
                }
                size_t sent = xStreamBufferSend(s_mp3_stream, chunk + off, (size_t)n - off,
                                                pdMS_TO_TICKS(50));
                off += sent;
            }
            *total_out += (size_t)n;
        } else if (n == 0) {
            if (esp_http_client_is_complete_data_received(client)) {
                ok = (*total_out > 0);
            } else {
                ESP_LOGW(TAG, "tts_proxy truncated before EOF");
            }
            break;
        } else {
            ESP_LOGW(TAG, "tts_proxy read error (%d)", n);
            break;
        }
    }

cleanup:
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    free(chunk);
    return ok;
}

static void ha_tts_task(void *arg) {
    (void)arg;
    char audio_url[HA_TTS_URL_MAX];

    for (;;) {
        uint32_t job_gen = 0;
        xSemaphoreTake(s_req_mux, portMAX_DELAY);
        if (s_req_gen != 0) {
            job_gen = s_req_gen;
            memcpy(s_work_text, s_req_text, HA_TTS_TEXT_MAX);
            s_req_gen = 0;
        }
        xSemaphoreGive(s_req_mux);

        if (job_gen == 0) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (atomic_load(&s_active_gen) != job_gen) {
            continue;
        }

        xSemaphoreTake(s_stream_mux, portMAX_DELAY);
        atomic_store(&s_stream_gen, 0);
        xStreamBufferReset(s_mp3_stream);
        atomic_store(&s_stream_state, MUSE_TTS_RUNNING);
        atomic_store(&s_stream_gen, job_gen);
        xSemaphoreGive(s_stream_mux);

        int64_t t0 = esp_timer_get_time();
        size_t total = 0;
        bool ok = fetch_audio_url(job_gen, s_work_text, audio_url, sizeof(audio_url));
        if (ok && atomic_load(&s_active_gen) == job_gen) {
            ok = stream_mp3_url(job_gen, audio_url, &total);
        } else {
            ok = false;
        }

        if (atomic_load(&s_active_gen) == job_gen) {
            atomic_store(&s_stream_state, ok ? MUSE_TTS_DONE : MUSE_TTS_FAILED);
            ESP_LOGI(TAG, "tts %s: %u bytes in %lld ms",
                     ok ? "done" : "failed",
                     (unsigned)total,
                     (long long)((esp_timer_get_time() - t0) / 1000));
        }
    }
}

/* ---- muse_tts.h provider: called on Muse's session task, never blocking on the network ---- */

static uint32_t s_gen;   /* the request start() last made; 0 before any */

static bool configured(void) {
    return CONFIG_MUSE_HA_TTS_URL[0] != '\0' && CONFIG_MUSE_HA_TTS_TOKEN[0] != '\0' &&
           CONFIG_MUSE_HA_TTS_ENGINE_ID[0] != '\0';
}

static bool tts_start(const char *text) {
    if (!text || !text[0]) return false;
    if (++s_gen == 0) s_gen = 1;   /* never 0, which means none */
    uint32_t gen = s_gen;
    xSemaphoreTake(s_req_mux, portMAX_DELAY);   /* (held by the worker only to copy a request) */
    if (muse_ha_tts_clean_text(text, s_req_text, HA_TTS_TEXT_MAX) == 0) {
        xSemaphoreGive(s_req_mux);
        return false;
    }
    s_req_gen = gen;
    atomic_store(&s_active_gen, gen);
    xSemaphoreGive(s_req_mux);
    xTaskNotifyGive(s_worker);
    return true;
}

static size_t tts_read(uint8_t *buf, size_t len) {
    uint32_t gen = atomic_load(&s_active_gen);
    if (!gen || !buf || !len) return 0;
    size_t got = 0;
    xSemaphoreTake(s_stream_mux, portMAX_DELAY);
    if (atomic_load(&s_stream_gen) == gen && atomic_load(&s_active_gen) == gen) {
        got = xStreamBufferReceive(s_mp3_stream, buf, len, 0);
    }
    xSemaphoreGive(s_stream_mux);
    return got;
}

static muse_tts_state_t tts_state(void) {
    uint32_t gen = atomic_load(&s_active_gen);
    if (!gen) return MUSE_TTS_IDLE;
    if (atomic_load(&s_stream_gen) != gen) return MUSE_TTS_RUNNING;   /* the worker hasn't taken it yet */
    return (muse_tts_state_t)atomic_load(&s_stream_state);
}

static void tts_cancel(void) {
    atomic_store(&s_active_gen, 0);   /* the worker stops at its next check; read() returns nothing more */
}

static const muse_tts_provider_t s_provider = {
    .start = tts_start, .read = tts_read, .state = tts_state, .cancel = tts_cancel,
};

bool muse_ha_tts_ready(void) {
    return atomic_load(&s_initialized);
}

bool muse_ha_tts_init(void) {
    if (atomic_load(&s_initialized)) return true;

    if (!configured()) {
        ESP_LOGW(TAG, "Home Assistant URL, token or TTS entity not set; replies stay text");
        return false;
    }

    s_mp3_stream = xStreamBufferCreateWithCaps(HA_TTS_STREAM_BYTES, 1, MALLOC_CAP_SPIRAM);
    s_req_text = heap_caps_malloc(HA_TTS_TEXT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_work_text = heap_caps_malloc(HA_TTS_TEXT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_req_mux = xSemaphoreCreateMutex();
    s_stream_mux = xSemaphoreCreateMutex();
    if (!s_mp3_stream || !s_req_text || !s_work_text || !s_req_mux || !s_stream_mux) {
        ESP_LOGE(TAG, "out of memory initializing HA TTS");
        return false;
    }

    if (xTaskCreate(ha_tts_task, "ha_tts", 6144, NULL, 4, &s_worker) != pdPASS) {
        ESP_LOGE(TAG, "failed to create HA TTS task");
        return false;
    }

    atomic_store(&s_initialized, true);
    muse_tts_set_provider(&s_provider);
    ESP_LOGI(TAG, "speaking replies with %s", CONFIG_MUSE_HA_TTS_ENGINE_ID);
    return true;
}
