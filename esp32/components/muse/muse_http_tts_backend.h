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
 * Between muse_http_tts.c, which runs the provider, and the one service
 * backend built with it (muse_ha_tts.c or muse_azure_tts.c).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_http_client.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- implemented by the backend ---- */

/* Its settings are all there. */
bool muse_http_tts_backend_configured(void);

/* For the log: the service and voice it speaks with. */
const char *muse_http_tts_backend_name(void);

/* Speaks request `gen`'s cleaned text, passing the MP3 body of the response
 * to muse_http_tts_stream_body(). Runs on the TTS task; may block. Stops
 * early once muse_http_tts_live(gen) turns false. */
bool muse_http_tts_backend_fetch(uint32_t gen, const char *text, size_t *total);

/* ---- provided by muse_http_tts.c ---- */

/* Request `gen` is still the one wanted (not cancelled or replaced). */
bool muse_http_tts_live(uint32_t gen);

/* Reads an opened response's body to its end into the session's MP3 stream.
 * True if all of it arrived and it wasn't empty; *total counts the bytes. */
bool muse_http_tts_stream_body(esp_http_client_handle_t client, uint32_t gen, size_t *total);

/* Whether `url` needs TLS, to attach the certificate bundle. */
bool muse_http_tts_is_https(const char *url);

#ifdef __cplusplus
}
#endif
