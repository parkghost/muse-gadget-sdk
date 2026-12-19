# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Host unit tests for Home Assistant TTS helpers and CMake source selection."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_cjson import cjson_dir, cjson_source  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'
JSON = cjson_dir()


class MuseHaTts(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        harness = out / 'test_ha_tts.c'
        harness.write_text(r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "cJSON.h"
#include "muse_ha_tts_util.h"

int main(void) {
    char buf[256];

    /* Empty / null input. */
    assert(muse_ha_tts_clean_text(NULL, buf, sizeof(buf)) == 0 && buf[0] == '\0');
    assert(muse_ha_tts_clean_text("   \n\t ", buf, sizeof(buf)) == 0 && buf[0] == '\0');

    /* Traditional Chinese + Markdown stripping + link unwrapping + code block removal. */
    const char *md =
        "# 標題\n"
        "> - **重點**與`程式`與~~刪除~~\n"
        "請看[這裡](https://example.com/a?b=1)\n"
        "```python\nprint(1)\n```\n"
        "完成。\n";
    size_t n = muse_ha_tts_clean_text(md, buf, sizeof(buf));
    assert(n == strlen(buf));
    assert(strcmp(buf, "標題 重點與程式與刪除 請看這裡 完成。") == 0);

    /* UTF-8 boundary truncation: "你好世界" is 4 * 3 = 12 bytes.
     * out_cap = 11 allows max 10 bytes, so the 4th 3-byte char must not be split. */
    char small[11];
    size_t tn = muse_ha_tts_clean_text("你好世界", small, sizeof(small));
    assert(tn == 9);
    assert(strcmp(small, "你好世") == 0);

    /* Build request without language. */
    char *req1 = muse_ha_tts_build_request("tts.edge_tts", "你好", "");
    assert(req1 != NULL);
    cJSON *j1 = cJSON_Parse(req1);
    assert(j1 != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(j1, "engine_id")->valuestring, "tts.edge_tts") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(j1, "message")->valuestring, "你好") == 0);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j1, "cache")));
    assert(cJSON_GetObjectItemCaseSensitive(j1, "language") == NULL);
    cJSON *opt1 = cJSON_GetObjectItemCaseSensitive(j1, "options");
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(opt1, "preferred_format")->valuestring, "mp3") == 0);
    cJSON_Delete(j1);
    cJSON_free(req1);

    /* Build request with language. */
    char *req2 = muse_ha_tts_build_request("tts.edge_tts", "Hello", "zh-TW");
    assert(req2 != NULL);
    cJSON *j2 = cJSON_Parse(req2);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(j2, "language")->valuestring, "zh-TW") == 0);
    cJSON_Delete(j2);
    cJSON_free(req2);

    /* Invalid request args. */
    assert(muse_ha_tts_build_request("", "hi", "") == NULL);
    assert(muse_ha_tts_build_request("tts.edge_tts", "", "") == NULL);

    /* Response parsing: prefers path joined with base_url (with/without trailing slash). */
    char url[256];
    assert(muse_ha_tts_parse_response(
        "http://192.168.10.34:8123/",
        "{\"path\":\"/api/tts_proxy/abc.mp3\",\"url\":\"https://ext.example/api/tts_proxy/abc.mp3\"}",
        url, sizeof(url)));
    assert(strcmp(url, "http://192.168.10.34:8123/api/tts_proxy/abc.mp3") == 0);

    /* Fallback to absolute url when path is missing. */
    assert(muse_ha_tts_parse_response(
        "http://192.168.10.34:8123",
        "{\"url\":\"http://192.168.10.34:8123/api/tts_proxy/xyz.mp3\"}",
        url, sizeof(url)));
    assert(strcmp(url, "http://192.168.10.34:8123/api/tts_proxy/xyz.mp3") == 0);

    /* Reject malformed JSON, missing fields, or buffer overflow. */
    assert(!muse_ha_tts_parse_response("http://192.168.10.34:8123", "not json", url, sizeof(url)));
    assert(!muse_ha_tts_parse_response("http://192.168.10.34:8123", "{\"path\":\"relative\"}", url, sizeof(url)));
    char tiny[16];
    assert(!muse_ha_tts_parse_response("http://192.168.10.34:8123", "{\"path\":\"/api/tts_proxy/abc.mp3\"}", tiny, sizeof(tiny)));

    return 0;
}
''')
        cls.binary = out / 'test_ha_tts'
        subprocess.run(
            ['gcc', '-std=c11', '-Wall', '-Wextra', '-Werror',
             *sanitizer_flags('-fno-sanitize-recover=all'),
             '-I', str(MUSE),
             str(harness), str(MUSE / 'muse_ha_tts_util.c'),
             *cjson_source(JSON),
             '-o', str(cls.binary)],
            check=True)

    def test_ha_tts_helpers(self):
        subprocess.run([str(self.binary)], check=True)

    def test_cmake_builds_the_chosen_tts_backend(self):
        # Each service links the shared provider and only its own backend: two
        # backends would define muse_http_tts_backend_fetch twice.
        for service, wanted, unwanted in (
            ('CONFIG_MUSE_HA_TTS', 'muse_ha_tts.c', 'muse_azure_tts.c'),
            ('CONFIG_MUSE_AZURE_TTS', 'muse_azure_tts.c', 'muse_ha_tts.c'),
        ):
            flags = ('CONFIG_HOMEHUB_VOICE=ON', 'CONFIG_HOMEHUB_VOICE_BOARD_VOICE_PE=ON', f'{service}=ON')
            with tempfile.TemporaryDirectory() as d:
                d = Path(d)
                out = d / 'sources.txt'
                hooks = '''
function(idf_component_register)
    cmake_parse_arguments(component "WHOLE_ARCHIVE" ""
        "SRCS;INCLUDE_DIRS;EMBED_FILES;LDFRAGMENTS;REQUIRES;PRIV_REQUIRES" ${ARGN})
    string(REPLACE ";" "\\n" lines "${component_SRCS}")
    file(WRITE "${SOURCES_OUT}" "${lines}")
endfunction()
function(idf_component_get_property name)
    set(${name} test_target PARENT_SCOPE)
endfunction()
function(target_compile_definitions)
endfunction()
function(set_source_files_properties)
endfunction()
'''
                settings = '\n'.join(f'set({f.split("=")[0]} {f.split("=")[1]})' for f in flags)
                (d / 'CMakeLists.txt').write_text(
                    'cmake_minimum_required(VERSION 3.16)\nproject(ha_tts_sources NONE)\n' + hooks + settings + '\n'
                    + f'set(COMPONENT_DIR "{MUSE.as_posix()}")\n'
                    + f'set(SOURCES_OUT "{out.as_posix()}")\n'
                    + f'include("{(MUSE / "CMakeLists.txt").as_posix()}")\n')
                res = subprocess.run(['cmake', '-S', str(d), '-B', str(d / 'build')],
                                     capture_output=True, text=True, timeout=10)
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                sources = out.read_text().splitlines()
                self.assertIn('muse_http_tts.c', sources)
                self.assertIn(wanted, sources)
                self.assertNotIn(unwanted, sources)
                self.assertIn('muse_ha_tts_util.c', sources)   # the reply text cleaner, for both
