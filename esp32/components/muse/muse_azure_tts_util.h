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

/* A Speech resource region: [a-z0-9] only, so it can't change the host. */
bool muse_azure_tts_valid_region(const char *region);

/* A resource key: 16 to 128 of [A-Za-z0-9]. */
bool muse_azure_tts_valid_key(const char *key);

/* A voice short name, <lang>-<REGION>-<name> of [A-Za-z0-9-]. */
bool muse_azure_tts_valid_voice(const char *voice);

/* https://<region>.tts.speech.microsoft.com/cognitiveservices/v1 into out.
 * False if region is empty or holds anything but [a-z0-9], or out is too small. */
bool muse_azure_tts_endpoint(const char *region, char *out, size_t out_cap);

/* The SSML body speaking `text` with `voice` (e.g. zh-TW-HsiaoChenNeural),
 * its xml:lang taken from the voice's name, the text XML-escaped. NULL if the
 * voice name isn't <lang>-<REGION>-<name> of [A-Za-z0-9-], text is empty, or
 * memory runs out. The caller frees it with free(). */
char *muse_azure_tts_build_ssml(const char *voice, const char *text);

#ifdef __cplusplus
}
#endif
