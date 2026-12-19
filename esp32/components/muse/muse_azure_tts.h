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

/*
 * Azure AI Speech's settings, changed while running (CONFIG_MUSE_AZURE_TTS).
 * They start as the build's CONFIG_MUSE_AZURE_TTS_* values; whoever stores
 * them (the app, in NVS) sets them again at startup, before
 * muse_http_tts_init(). A change applies from the next reply spoken.
 *
 * Each setter checks its value (muse_azure_tts_util.h) and returns false,
 * changing nothing, if it isn't one. An empty key turns speech off.
 */
bool muse_azure_tts_set_region(const char *region);
bool muse_azure_tts_set_key(const char *key);
bool muse_azure_tts_set_voice(const char *voice);

/* The region and voice now in use, and whether a key is set (never the key). */
void muse_azure_tts_get(char *region, size_t region_cap, char *voice, size_t voice_cap, bool *has_key);

#ifdef __cplusplus
}
#endif
