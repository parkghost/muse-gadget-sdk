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
"""The test-rig console on boards without the Muse UI (CONFIG_HOMEHUB_PAIR_CONFIRM_CONSOLE, main/pair_confirm_console.c):
">pair.confirm" is the setup button's short press, answered as tools/mg_confirm.py expects, and ">crash" a deliberate
panic. Only a dev build can have it: no profile turns it on, and a build without the option compiles none of it."""

from __future__ import annotations

import os
import re
import shlex
import signal
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MAIN = ROOT / "main"
OPTION = "CONFIG_HOMEHUB_PAIR_CONFIRM_CONSOLE"
# What compiles the console confirm in: the test rig's option or a product's
# CONFIG_HOMEHUB_PAIR_CONFIRM_USB (">pair.confirm" only).
GATE = "CONFIG_HOMEHUB_PAIR_CONFIRM_SERIAL"


def body(source: str, signature: str) -> str:
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


def calls(code: str) -> list[str]:
    """The functions `code` calls, in order (comments dropped)."""
    code = re.sub(r"//[^\n]*", "", code)
    return re.findall(r"\b([a-z_][a-z0-9_]*)\(", code)


class OnlyInDevBuilds(unittest.TestCase):
    def test_the_option_needs_a_dev_build_and_is_off(self) -> None:
        kconfig = (MAIN / "Kconfig.projbuild").read_text()
        block = kconfig[kconfig.index("config HOMEHUB_PAIR_CONFIRM_CONSOLE"):]
        block = block[:block.index("\n    config ")]
        self.assertRegex(block, r"depends on HOMEHUB_DEV_BUILD\b")
        self.assertRegex(block, r"!MUSE_ENABLED\b")
        self.assertRegex(block, r"!MUSE_GADGET_BLE_AUDIO\b")
        self.assertIn("default n", block)

    def test_no_profile_turns_it_on(self) -> None:
        for path in [*sorted(ROOT.glob("sdkconfig.defaults*")), *sorted((ROOT / "devices").glob("sdkconfig.*"))]:
            self.assertNotRegex(path.read_text(), rf"(?m)^{OPTION}=y", path.name)

    def test_a_build_with_it_says_so(self) -> None:
        validate = (ROOT / "cmake/validate_config.cmake").read_text()
        block = validate[validate.index("if(CONFIG_HOMEHUB_PAIR_CONFIRM_CONSOLE)"):]
        block = block[:block.index("\nendif()") + 8]
        self.assertIn("if(NOT CONFIG_HOMEHUB_DEV_BUILD)", block)
        self.assertIn("message(FATAL_ERROR", block)
        self.assertIn("message(WARNING", block)
        start = body((MAIN / "pair_confirm_console.c").read_text(), "void pair_confirm_console_start(void) {")
        self.assertLess(start.index("ESP_LOGW(TAG, \"test-rig build"), start.index("#if CONFIG_GADGET_SDK_TOKEN_CONSOLE"),
                        "the boot warning comes whichever reader takes the lines")
        app = (MAIN / "app.c").read_text()
        self.assertRegex(app, rf"#if {GATE}\n    pair_confirm_console_start\(\);\n#endif")

    def test_the_readers_have_the_buttons_stack(self) -> None:
        source = (MAIN / "pair_confirm_console.c").read_text()
        self.assertIn("#define READER_STACK 4096", source)
        self.assertEqual(source.count("READER_STACK, NULL"), 2)

    def test_a_build_without_it_compiles_none_of_it(self) -> None:
        cmake = (MAIN / "CMakeLists.txt").read_text()
        self.assertRegex(cmake, rf'if\({GATE}\)\s*\n\s*list\(APPEND GADGET_SRCS "pair_confirm_console.c"\)')
        self.assertEqual(cmake.count("pair_confirm_console.c"), 1)
        for name in ("app.c", "sdk_token_console.c"):
            stack: list[str] = []
            for n, line in enumerate((MAIN / name).read_text().splitlines(), 1):
                stripped = line.strip()
                if stripped.startswith("#if"):
                    stack.append(stripped)
                elif stripped.startswith("#el"):
                    stack[-1] = stripped
                elif stripped.startswith("#endif"):
                    stack.pop()
                code = line.split("//")[0]
                if re.search(r"pair_confirm_console|app_console_pair_confirm", code):
                    self.assertTrue(any(GATE in c and not c.startswith("#else") for c in stack),
                                    f"{name}:{n} outside #if {GATE}: {stripped}")

    def test_the_gate_is_one_of_the_two_options(self) -> None:
        kconfig = (MAIN / "Kconfig.projbuild").read_text()
        block = kconfig[kconfig.index("config HOMEHUB_PAIR_CONFIRM_SERIAL"):]
        block = block[:block.index("\n\n")]
        self.assertRegex(block, r"default y if HOMEHUB_PAIR_CONFIRM_CONSOLE \|\| HOMEHUB_PAIR_CONFIRM_USB\b")
        self.assertNotRegex(block, r"\bprompt\b|bool \"", "nobody turns the gate on by itself")


class TheProductOption(unittest.TestCase):
    """CONFIG_HOMEHUB_PAIR_CONFIRM_USB: for a product whose button is out of reach."""

    def test_it_is_off_unless_a_profile_asks(self) -> None:
        kconfig = (MAIN / "Kconfig.projbuild").read_text()
        block = kconfig[kconfig.index("config HOMEHUB_PAIR_CONFIRM_USB"):]
        block = block[:block.index("\n    config ")]
        self.assertIn("default n", block)
        self.assertRegex(block, r"!MUSE_ENABLED\b")

    def test_a_build_with_it_warns_at_configure_time(self) -> None:
        validate = (ROOT / "cmake/validate_config.cmake").read_text()
        block = validate[validate.index("if(CONFIG_HOMEHUB_PAIR_CONFIRM_USB)"):]
        block = block[:block.index("\nendif()") + 8]
        self.assertIn("message(WARNING", block)


class TheButtonsPress(unittest.TestCase):
    def test_it_confirms_as_the_short_press_does(self) -> None:
        app = (MAIN / "app.c").read_text()
        press = body(app, "static void on_button_short_press(void) {")
        branch = press[press.index("if (link_pairing_confirmation_required()) {"):press.index("if (!config_setup_complete())")]
        console = body(app, "const char *app_console_pair_confirm(void) {").split("{", 1)[1]   # its body
        button = [c for c in calls(branch) if c != "button_press_up_seq"]
        self.assertEqual([c for c in calls(console) if c != "link_pairing_confirm_seq"], button,
                         "the console confirm makes the button's pairing-branch calls, in order")
        self.assertIn("link_pairing_confirm_active_session(link_pairing_confirm_seq())", console,
                      "the press is taken as now: it confirms only a prompt already showing")
        self.assertIn('return "confirmed";', console)

    def test_it_announces_a_wait(self) -> None:
        app = (MAIN / "app.c").read_text()
        finished = body(app, "static void on_pairing_client_finished(uint32_t session_generation) {")
        self.assertLess(finished.index("link_pairing_arm_confirmation(session_generation)"),
                        finished.index("pair_confirm_console_pending();"), "announced once the press can confirm")

    def test_the_sdk_token_console_hands_it_its_words(self) -> None:
        command = body((MAIN / "sdk_token_console.c").read_text(), "bool sdk_token_console_command(const char *line) {")
        self.assertIn("if (pair_confirm_console_command(line)) return true;", command.split("\n", 3)[2])


class TheWords(unittest.TestCase):
    HARNESS = r'''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define TAG "t"
#define ESP_LOGI(tag, fmt, ...) fprintf(stderr, "log: " fmt "\n", ##__VA_ARGS__)
#define ESP_LOGW ESP_LOGI
#define pdMS_TO_TICKS(ms) (ms)
static inline void vTaskDelay(int ms) { (void)ms; }
static int presses;
static const char *app_console_pair_confirm(void) {
    int p = presses++;
    return p == 0 ? "not_confirmed" : p == 1 ? "confirmed" : "not_waiting";
}
static int resets;
static void app_console_setup_reset(void) { resets++; }
@COMMAND@
@PENDING@
#define CONFIRM_LINE_MAX 64
typedef struct { char buf[CONFIRM_LINE_MAX]; size_t len; bool overflow; } line_reader_t;
@FEED@
static void line(line_reader_t *r, const char *text) { for (const char *c = text; *c; c++) feed(r, *c); }
int main(int argc, char **argv) {
    line_reader_t r = {0};
    if (argc > 1 && !strcmp(argv[1], "reset")) {
        line(&r, "setup.reset\n");
        printf("resets %d\n", resets);
        line(&r, ">setup.reset\n");
        printf("resets %d\n", resets);
        return 0;
    }
    if (argc > 1) { line(&r, ">crash\n"); return 0; }
    pair_confirm_console_pending();
    line(&r, ">pair.confirm\r\n");
    line(&r, ">pair.confirm\r\n");
    line(&r, ">pair.confirm\n");
    line(&r, "pair.confirm\n");
    line(&r, ">pair.confirmed\n");
    line(&r, ">xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx>pair.confirm\n");
    printf("presses %d\n", presses);
    return 0;
}
'''

    def build(self, folder: str, test_rig: bool = True) -> Path:
        source = (MAIN / "pair_confirm_console.c").read_text()
        harness = ("#define CONFIG_HOMEHUB_PAIR_CONFIRM_CONSOLE 1\n" if test_rig else "") + (self.HARNESS.replace("@COMMAND@", body(source, "bool pair_confirm_console_command(const char *line) {"))
                   .replace("@PENDING@", body(source, "void pair_confirm_console_pending(void) {"))
                   .replace("@FEED@", body(source, "static void feed(line_reader_t *r, char c) {")))
        src, exe = Path(folder) / "t.c", Path(folder) / "t"
        src.write_text(harness)
        cc = shlex.split(os.environ.get("CC", "cc"))
        r = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(), "-g", str(src), "-o", str(exe)],
                           text=True, capture_output=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return exe

    def test_pair_confirm_answers_as_mg_confirm_expects(self) -> None:
        with tempfile.TemporaryDirectory(prefix="pair-confirm-") as folder:
            r = subprocess.run([str(self.build(folder))], text=True, capture_output=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.splitlines(), ["@pair.pending", "@pair.confirm consumed", "@pair.confirm confirmed",
                                                 "@pair.confirm none", "presses 3"],
                         "not yet on show, then a confirm, then nothing waiting; bare, longer and overlong lines do nothing")
        self.assertIn("pair.confirm confirmed nothing (not_confirmed)", r.stderr, "the log says why")
        self.assertIn("pair.confirm confirmed nothing (not_waiting)", r.stderr, "the log says why")

    def test_setup_reset_needs_the_prefix(self) -> None:
        with tempfile.TemporaryDirectory(prefix="pair-confirm-") as folder:
            r = subprocess.run([str(self.build(folder, test_rig=False)), "reset"], text=True, capture_output=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.splitlines(), ["resets 0", "@setup.reset ok", "resets 1"])

    def test_crash_panics(self) -> None:
        with tempfile.TemporaryDirectory(prefix="pair-confirm-") as folder:
            r = subprocess.run([str(self.build(folder)), "crash"], text=True, capture_output=True)
        self.assertEqual(r.returncode, -signal.SIGABRT, r.stdout + r.stderr)
        self.assertEqual(r.stdout.strip(), "@crash")

    def test_a_product_build_does_not_crash_on_request(self) -> None:
        with tempfile.TemporaryDirectory(prefix="pair-confirm-") as folder:
            exe = self.build(folder, test_rig=False)
            crash = subprocess.run([str(exe), "crash"], text=True, capture_output=True)
            confirm = subprocess.run([str(exe)], text=True, capture_output=True)
        self.assertEqual(crash.returncode, 0, crash.stdout + crash.stderr)
        self.assertNotIn("@crash", crash.stdout)
        self.assertIn("@pair.confirm confirmed", confirm.stdout, "the press still works")


if __name__ == "__main__":
    unittest.main()
