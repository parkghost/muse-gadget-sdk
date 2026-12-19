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

#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Clean Markdown reply text for TTS while preserving UTF-8 characters. */
size_t muse_ha_tts_clean_text(const char *in, char *out, size_t out_cap);

/* Build JSON request body for Home Assistant POST /api/tts_get_url.
 * Caller frees the returned string with cJSON_free(). */
char *muse_ha_tts_build_request(const char *engine_id, const char *message, const char *language);

/* Extract playable MP3 URL from Home Assistant /api/tts_get_url JSON response. */
bool muse_ha_tts_parse_response(const char *base_url, const char *json, char *out_url, size_t out_cap);

#ifdef __cplusplus
}
#endif
