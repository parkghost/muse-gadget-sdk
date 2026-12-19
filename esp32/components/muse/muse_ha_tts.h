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

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Speaks Muse's replies through a local Home Assistant's TTS
 * (/api/tts_get_url, then the MP3 it links to), as the session's muse_tts.h
 * provider (CONFIG_MUSE_HA_TTS).
 *
 * Call once at startup, before muse_chat_start(). False, leaving replies
 * text, if the URL, token or TTS entity isn't set or memory runs out.
 */
bool muse_ha_tts_init(void);

/* muse_ha_tts_init() succeeded: replies, and voice.speak, can be spoken. */
bool muse_ha_tts_ready(void);

#ifdef __cplusplus
}
#endif
