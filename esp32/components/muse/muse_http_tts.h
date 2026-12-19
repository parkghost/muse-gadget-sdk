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
 * Speaks Muse's replies through an HTTP text-to-speech service, as the
 * session's muse_tts.h provider: Home Assistant (CONFIG_MUSE_HA_TTS) or Azure
 * AI Speech (CONFIG_MUSE_AZURE_TTS). A task of its own fetches the MP3 and
 * hands it to the session as it arrives.
 *
 * Call once at startup, before muse_chat_start(). False, leaving replies
 * text, if memory runs out. While the service isn't configured (Azure's
 * settings can be set later, muse_azure_tts.h), replies stay text.
 */
bool muse_http_tts_init(void);

/* Set up and configured: replies, and voice.speak, can be spoken now. */
bool muse_http_tts_ready(void);

#ifdef __cplusplus
}
#endif
