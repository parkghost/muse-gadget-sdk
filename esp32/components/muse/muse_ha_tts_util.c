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

#include "muse_ha_tts_util.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"

static bool is_space_char(unsigned char ch) {
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v';
}

static size_t utf8_expected_len(unsigned char lead) {
    if ((lead & 0x80) == 0) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    if ((lead & 0xF8) == 0xF0) return 4;
    return 1;
}

static size_t trim_utf8_boundary(const char *buf, size_t len) {
    if (len == 0) return 0;
    size_t i = len;
    while (i > 0 && ((unsigned char)buf[i - 1] & 0xC0) == 0x80) {
        i--;
    }
    if (i == 0) return 0;
    /* buf[i - 1] is either ASCII or a UTF-8 lead byte. */
    size_t start = i - 1;
    size_t expected = utf8_expected_len((unsigned char)buf[start]);
    if (len - start < expected) {
        return start;
    }
    return len;
}

static bool emit_char(char ch, char *out, size_t max_len, size_t *len, bool *pending_space) {
    if (is_space_char((unsigned char)ch)) {
        if (*len > 0) *pending_space = true;
        return true;
    }
    if (*pending_space) {
        if (*len >= max_len) return false;
        out[(*len)++] = ' ';
        *pending_space = false;
    }
    if (*len >= max_len) return false;
    out[(*len)++] = ch;
    return true;
}

size_t muse_ha_tts_clean_text(const char *in, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return 0;
    if (!in || !in[0]) {
        out[0] = '\0';
        return 0;
    }

    size_t max_len = out_cap - 1;
    size_t len = 0;
    bool pending_space = false;
    bool at_line_start = true;
    bool truncated = false;
    const char *p = in;

    while (*p && !truncated) {
        if (p[0] == '`' && p[1] == '`' && p[2] == '`') {
            p += 3;
            while (*p) {
                if (p[0] == '`' && p[1] == '`' && p[2] == '`') {
                    p += 3;
                    break;
                }
                p++;
            }
            if (len > 0) pending_space = true;
            at_line_start = false;
            continue;
        }

        if (at_line_start) {
            if (*p == ' ' || *p == '\t') {
                p++;
                continue;
            }
            if (*p == '#') {
                while (*p == '#') p++;
                while (*p == ' ' || *p == '\t') p++;
                continue;
            }
            if (*p == '>') {
                p++;
                while (*p == ' ' || *p == '\t') p++;
                continue;
            }
            if ((*p == '-' || *p == '*' || *p == '+') && (p[1] == ' ' || p[1] == '\t')) {
                p += 2;
                while (*p == ' ' || *p == '\t') p++;
                continue;
            }
            at_line_start = false;
        }

        if (*p == '\n' || *p == '\r') {
            if (len > 0) pending_space = true;
            at_line_start = true;
            p++;
            continue;
        }

        if (*p == '[' ) {
            const char *close_br = p + 1;
            while (*close_br && *close_br != ']' && *close_br != '\n' && *close_br != '\r') {
                close_br++;
            }
            if (*close_br == ']' && close_br[1] == '(') {
                const char *close_par = close_br + 2;
                while (*close_par && *close_par != ')' && *close_par != '\n' && *close_par != '\r') {
                    close_par++;
                }
                if (*close_par == ')') {
                    for (const char *q = p + 1; q < close_br; q++) {
                        if (*q == '*' || *q == '`' || *q == '~') continue;
                        if (!emit_char(*q, out, max_len, &len, &pending_space)) {
                            truncated = true;
                            break;
                        }
                    }
                    p = close_par + 1;
                    continue;
                }
            }
        }

        if (*p == '*' || *p == '`' || *p == '~') {
            p++;
            continue;
        }

        if (!emit_char(*p, out, max_len, &len, &pending_space)) {
            truncated = true;
            break;
        }
        p++;
    }

    if (truncated) {
        len = trim_utf8_boundary(out, len);
    }
    while (len > 0 && out[len - 1] == ' ') {
        len--;
    }
    out[len] = '\0';
    return len;
}

char *muse_ha_tts_build_request(const char *engine_id, const char *message, const char *language) {
    if (!engine_id || !engine_id[0] || !message || !message[0]) {
        return NULL;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;

    cJSON *options = cJSON_CreateObject();
    if (!options) {
        cJSON_Delete(root);
        return NULL;
    }

    if (!cJSON_AddStringToObject(root, "engine_id", engine_id) ||
        !cJSON_AddStringToObject(root, "message", message) ||
        !cJSON_AddBoolToObject(root, "cache", 1) ||
        (language && language[0] && !cJSON_AddStringToObject(root, "language", language)) ||
        !cJSON_AddStringToObject(options, "preferred_format", "mp3") ||
        !cJSON_AddItemToObject(root, "options", options)) {
        cJSON_Delete(options);
        cJSON_Delete(root);
        return NULL;
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

bool muse_ha_tts_parse_response(const char *base_url, const char *json, char *out_url, size_t out_cap) {
    if (!json || !out_url || out_cap == 0) return false;
    out_url[0] = '\0';

    cJSON *root = cJSON_Parse(json);
    if (!root) return false;

    bool ok = false;
    const cJSON *path_item = cJSON_GetObjectItemCaseSensitive(root, "path");
    if (cJSON_IsString(path_item) && path_item->valuestring && path_item->valuestring[0] == '/') {
        if (base_url && base_url[0]) {
            size_t base_len = strlen(base_url);
            while (base_len > 0 && base_url[base_len - 1] == '/') {
                base_len--;
            }
            size_t path_len = strlen(path_item->valuestring);
            if (base_len > 0 && base_len + path_len < out_cap) {
                memcpy(out_url, base_url, base_len);
                memcpy(out_url + base_len, path_item->valuestring, path_len);
                out_url[base_len + path_len] = '\0';
                ok = true;
            }
        }
    }

    if (!ok) {
        const cJSON *url_item = cJSON_GetObjectItemCaseSensitive(root, "url");
        if (cJSON_IsString(url_item) && url_item->valuestring) {
            const char *u = url_item->valuestring;
            if ((strncmp(u, "http://", 7) == 0 || strncmp(u, "https://", 8) == 0) &&
                strlen(u) < out_cap) {
                memcpy(out_url, u, strlen(u) + 1);
                ok = true;
            }
        }
    }

    cJSON_Delete(root);
    return ok;
}
