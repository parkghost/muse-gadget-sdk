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

#include "muse_http_tts.h"
#include "muse_http_tts_backend.h"
#include "muse_ha_tts_util.h"
#include "muse_tts.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "muse_tts";

#define TTS_STREAM_BYTES (64 * 1024)
#define TTS_TEXT_MAX     4096
#define TTS_CHUNK_BYTES  2048
/* TLS (Azure) needs more stack for the handshake than plain HTTP. */
#if CONFIG_MUSE_AZURE_TTS
#define TTS_TASK_STACK   8192
#else
#define TTS_TASK_STACK   6144
#endif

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

bool muse_http_tts_is_https(const char *url) {
    return url && strncmp(url, "https://", 8) == 0;
}

bool muse_http_tts_live(uint32_t gen) {
    return atomic_load(&s_active_gen) == gen;
}

bool muse_http_tts_stream_body(esp_http_client_handle_t client, uint32_t gen, size_t *total) {
    *total = 0;
    uint8_t *chunk = malloc(TTS_CHUNK_BYTES);
    if (!chunk) return false;

    bool ok = false;
    for (;;) {
        if (!muse_http_tts_live(gen)) break;
        int n = esp_http_client_read(client, (char *)chunk, TTS_CHUNK_BYTES);
        if (n > 0) {
            size_t off = 0;
            while (off < (size_t)n) {
                if (!muse_http_tts_live(gen)) goto done;
                off += xStreamBufferSend(s_mp3_stream, chunk + off, (size_t)n - off, pdMS_TO_TICKS(50));
            }
            *total += (size_t)n;
        } else if (n == 0) {
            if (esp_http_client_is_complete_data_received(client)) {
                ok = (*total > 0);
            } else {
                ESP_LOGW(TAG, "speech truncated before EOF");
            }
            break;
        } else {
            ESP_LOGW(TAG, "speech read error (%d)", n);
            break;
        }
    }
done:
    free(chunk);
    return ok;
}

static void tts_task(void *arg) {
    (void)arg;

    for (;;) {
        uint32_t job_gen = 0;
        xSemaphoreTake(s_req_mux, portMAX_DELAY);
        if (s_req_gen != 0) {
            job_gen = s_req_gen;
            memcpy(s_work_text, s_req_text, TTS_TEXT_MAX);
            s_req_gen = 0;
        }
        xSemaphoreGive(s_req_mux);

        if (job_gen == 0) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (!muse_http_tts_live(job_gen)) {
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
        bool ok = muse_http_tts_backend_fetch(job_gen, s_work_text, &total);

        if (muse_http_tts_live(job_gen)) {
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

static bool tts_start(const char *text) {
    if (!text || !text[0] || !muse_http_tts_backend_configured()) return false;
    if (++s_gen == 0) s_gen = 1;   /* never 0, which means none */
    uint32_t gen = s_gen;
    xSemaphoreTake(s_req_mux, portMAX_DELAY);   /* (held by the worker only to copy a request) */
    if (muse_ha_tts_clean_text(text, s_req_text, TTS_TEXT_MAX) == 0) {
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

bool muse_http_tts_ready(void) {
    return atomic_load(&s_initialized) && muse_http_tts_backend_configured();
}

bool muse_http_tts_init(void) {
    if (atomic_load(&s_initialized)) return true;

    s_mp3_stream = xStreamBufferCreateWithCaps(TTS_STREAM_BYTES, 1, MALLOC_CAP_SPIRAM);
    s_req_text = heap_caps_malloc(TTS_TEXT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_work_text = heap_caps_malloc(TTS_TEXT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_req_mux = xSemaphoreCreateMutex();
    s_stream_mux = xSemaphoreCreateMutex();
    if (!s_mp3_stream || !s_req_text || !s_work_text || !s_req_mux || !s_stream_mux) {
        ESP_LOGE(TAG, "out of memory initializing TTS");
        return false;
    }

    if (xTaskCreate(tts_task, "muse_tts", TTS_TASK_STACK, NULL, 4, &s_worker) != pdPASS) {
        ESP_LOGE(TAG, "failed to create TTS task");
        return false;
    }

    atomic_store(&s_initialized, true);
    muse_tts_set_provider(&s_provider);
    if (muse_http_tts_backend_configured()) {
        ESP_LOGI(TAG, "speaking replies with %s", muse_http_tts_backend_name());
    } else {
        ESP_LOGW(TAG, "%s not configured; replies stay text until it is", muse_http_tts_backend_name());
    }
    return true;
}
