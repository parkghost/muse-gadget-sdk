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

#include "muse_azure_tts_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool is_alnum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool muse_azure_tts_valid_region(const char *region) {
    if (!region || !region[0]) return false;
    for (const char *p = region; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9'))) return false;
    }
    return true;
}

bool muse_azure_tts_valid_key(const char *key) {
    if (!key) return false;
    size_t n = 0;
    for (const char *p = key; *p; p++, n++) {
        if (!is_alnum(*p) || n >= 128) return false;
    }
    return n >= 16;
}

bool muse_azure_tts_endpoint(const char *region, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return false;
    out[0] = '\0';
    if (!muse_azure_tts_valid_region(region)) return false;
    int n = snprintf(out, out_cap, "https://%s.tts.speech.microsoft.com/cognitiveservices/v1", region);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* The voice's language: what comes before its second '-' (zh-TW of
 * zh-TW-HsiaoChenNeural). 0 if the name isn't <lang>-<REGION>-<name>. */
static size_t voice_lang_len(const char *voice) {
    size_t dashes = 0, lang_len = 0, i = 0;
    for (; voice[i]; i++) {
        char c = voice[i];
        if (c == '-') {
            if (i == 0 || voice[i - 1] == '-') return 0;
            if (++dashes == 2) lang_len = i;
        } else if (!is_alnum(c)) {
            return 0;
        }
    }
    if (dashes < 2 || voice[i - 1] == '-') return 0;
    return lang_len;
}

bool muse_azure_tts_valid_voice(const char *voice) {
    return voice && voice[0] && voice_lang_len(voice) > 0;
}

static const char *xml_entity(char c) {
    switch (c) {
        case '&': return "&amp;";
        case '<': return "&lt;";
        case '>': return "&gt;";
        case '"': return "&quot;";
        case '\'': return "&apos;";
        default: return NULL;
    }
}

char *muse_azure_tts_build_ssml(const char *voice, const char *text) {
    if (!voice || !text || !text[0]) return NULL;
    size_t lang_len = voice_lang_len(voice);
    if (lang_len == 0) return NULL;

    static const char head1[] = "<speak version=\"1.0\" xmlns=\"http://www.w3.org/2001/10/synthesis\" xml:lang=\"";
    static const char head2[] = "\"><voice name=\"";
    static const char head3[] = "\">";
    static const char tail[] = "</voice></speak>";

    size_t text_len = 0;
    for (const char *p = text; *p; p++) {
        const char *e = xml_entity(*p);
        text_len += e ? strlen(e) : 1;
    }
    size_t voice_len = strlen(voice);
    size_t total = (sizeof(head1) - 1) + lang_len + (sizeof(head2) - 1) + voice_len + (sizeof(head3) - 1) +
                   text_len + (sizeof(tail) - 1);
    char *out = malloc(total + 1);
    if (!out) return NULL;

    char *w = out;
    memcpy(w, head1, sizeof(head1) - 1); w += sizeof(head1) - 1;
    memcpy(w, voice, lang_len); w += lang_len;
    memcpy(w, head2, sizeof(head2) - 1); w += sizeof(head2) - 1;
    memcpy(w, voice, voice_len); w += voice_len;
    memcpy(w, head3, sizeof(head3) - 1); w += sizeof(head3) - 1;
    for (const char *p = text; *p; p++) {
        const char *e = xml_entity(*p);
        if (e) {
            size_t el = strlen(e);
            memcpy(w, e, el);
            w += el;
        } else {
            *w++ = *p;
        }
    }
    memcpy(w, tail, sizeof(tail) - 1); w += sizeof(tail) - 1;
    *w = '\0';
    return out;
}
