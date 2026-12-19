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

"""Host unit tests for the Azure AI Speech TTS request helpers."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from urllib.parse import urlsplit
import xml.etree.ElementTree as ET

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'
SSML_NS = '{http://www.w3.org/2001/10/synthesis}'
XML_LANG = '{http://www.w3.org/XML/1998/namespace}lang'


class MuseAzureTts(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        harness = out / 'azure_tts.c'
        # argv: "ssml" VOICE TEXT, "url" REGION, "key" KEY or "voice" VOICE. Prints the result, or exits 3 if refused.
        harness.write_text(r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "muse_azure_tts_util.h"

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "ssml") == 0) {
        char *ssml = muse_azure_tts_build_ssml(argv[2], argv[3]);
        if (!ssml) return 3;
        fputs(ssml, stdout);
        free(ssml);
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "key") == 0) {
        return muse_azure_tts_valid_key(argv[2]) ? 0 : 3;
    }
    if (argc == 3 && strcmp(argv[1], "voice") == 0) {
        return muse_azure_tts_valid_voice(argv[2]) ? 0 : 3;
    }
    if (argc == 3 && strcmp(argv[1], "url") == 0) {
        char url[160];
        if (!muse_azure_tts_endpoint(argv[2], url, sizeof(url))) return 3;
        fputs(url, stdout);
        return 0;
    }
    return 2;
}
''')
        cls.binary = out / 'azure_tts'
        subprocess.run(
            ['gcc', '-std=c11', '-Wall', '-Wextra', '-Werror',
             *sanitizer_flags('-fno-sanitize-recover=all'),
             '-I', str(MUSE),
             str(harness), str(MUSE / 'muse_azure_tts_util.c'),
             '-o', str(cls.binary)],
            check=True)

    def run_helper(self, *args):
        res = subprocess.run([str(self.binary), *args], capture_output=True, text=True)
        self.assertIn(res.returncode, (0, 3), res.stderr)
        return res.stdout if res.returncode == 0 else None

    def spoken(self, voice, text):
        ssml = self.run_helper('ssml', voice, text)
        self.assertIsNotNone(ssml)
        root = ET.fromstring(ssml)
        voice_el = root.find(f'{SSML_NS}voice')
        self.assertIsNotNone(voice_el)
        return root, voice_el

    def test_reply_text_cannot_break_the_ssml(self):
        # A reply quoting code or markup must be spoken as written, not parsed as SSML.
        text = '若 a < b && c > "d" 就 <break time=\'5s\'/> 停'
        _, voice_el = self.spoken('zh-TW-HsiaoChenNeural', text)
        self.assertEqual(voice_el.text, text)
        self.assertEqual(len(voice_el), 0)   # no element smuggled in

    def test_language_comes_from_the_voice_name(self):
        root, voice_el = self.spoken('zh-TW-YunJheNeural', '你好')
        self.assertEqual(root.get(XML_LANG), 'zh-TW')
        self.assertEqual(voice_el.get('name'), 'zh-TW-YunJheNeural')
        root, _ = self.spoken('zh-CN-henan-YundengNeural', '你好')
        self.assertEqual(root.get(XML_LANG), 'zh-CN')

    def test_refuses_a_malformed_voice_or_empty_text(self):
        for voice in ('', 'HsiaoChen', 'zh-TW', 'zh-TW-', '-zh-TW-X', 'zh--TW-X', 'zh-TW-X"><x', 'zh-TW-X Neural'):
            with self.subTest(voice=voice):
                self.assertIsNone(self.run_helper('ssml', voice, 'hi'))
        self.assertIsNone(self.run_helper('ssml', 'zh-TW-HsiaoChenNeural', ''))

    def test_endpoint_stays_on_the_regions_speech_host(self):
        url = self.run_helper('url', 'japanwest')
        parts = urlsplit(url)
        self.assertEqual(parts.scheme, 'https')
        self.assertEqual(parts.hostname, 'japanwest.tts.speech.microsoft.com')
        self.assertEqual(parts.path, '/cognitiveservices/v1')

    def test_region_cannot_redirect_the_request(self):
        # The key travels in a header: a region that changes the host would hand it to someone else.
        for region in ('', 'evil.example/x?', 'evil.example#', 'user@evil', 'JapanWest', 'japan west'):
            with self.subTest(region=region):
                self.assertIsNone(self.run_helper('url', region))

    def test_key_cannot_inject_a_header(self):
        # The key goes into the Ocp-Apim-Subscription-Key header, set from the console.
        key = 'A1b2' * 21   # an 84-character key, as Azure issues now
        self.assertIsNotNone(self.run_helper('key', key))
        self.assertIsNotNone(self.run_helper('key', '0123456789abcdef0123456789abcdef'))
        for bad in (key + '\r\nX-Evil: 1', key + ' ', 'short', key + key):
            with self.subTest(key=bad[-12:]):
                self.assertIsNone(self.run_helper('key', bad))

    def test_voice_set_while_running_must_be_a_voice_name(self):
        # voice.configure takes it from Muse: it goes into the SSML's attributes.
        self.assertIsNotNone(self.run_helper('voice', 'zh-TW-YunJheNeural'))
        for bad in ('', 'YunJhe', 'zh-TW-Yun"Jhe', 'zh-TW-<x>'):
            with self.subTest(voice=bad):
                self.assertIsNone(self.run_helper('voice', bad))


if __name__ == '__main__':
    unittest.main()
