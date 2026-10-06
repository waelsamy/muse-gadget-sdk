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

"""Compile the 86 panel's relay driver and Muse's relay restore against fakes."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"

COMMON = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_ALLOWED 0x10D
static void fake_log(const char *tag, const char *fmt, ...) { (void)tag; (void)fmt; }
#define ESP_LOGI fake_log
#define ESP_LOGW fake_log
'''

DRIVER_FAKES = COMMON + r'''
#define CONFIG_MUSE_P4_86_RELAY_ACTIVE_LEVEL ACTIVE
#define ESP_RETURN_ON_ERROR(x, tag, msg) do { esp_err_t e_ = (x); (void)(tag); if (e_ != ESP_OK) return e_; } while (0)
typedef int gpio_num_t;
#define GPIO_NUM_32 32
#define GPIO_NUM_46 46
typedef enum { GPIO_MODE_DISABLE, GPIO_MODE_INPUT, GPIO_MODE_OUTPUT } gpio_mode_t;
typedef struct {
    uint64_t pin_bit_mask;
    gpio_mode_t mode;
    int pull_up_en, pull_down_en, intr_type;
} gpio_config_t;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
static int s_critical;
#define portENTER_CRITICAL(m) ((void)(m), assert(!s_critical), s_critical = 1)
#define portEXIT_CRITICAL(m) ((void)(m), assert(s_critical), s_critical = 0)
static const char *TAG = "board";
static int level[64], set_count[64], closes[64];
static bool output[64];
static int64_t now_us;
static int64_t esp_timer_get_time(void) { return now_us; }
static esp_err_t gpio_set_level(gpio_num_t pin, uint32_t l) {
    level[pin] = (int)l;
    set_count[pin]++;
    if (output[pin] && (int)l == ACTIVE) closes[pin]++;
    return ESP_OK;
}
static esp_err_t gpio_config(const gpio_config_t *c) {
    for (int pin = 0; pin < 64; pin++) {
        if (!(c->pin_bit_mask & (1ULL << pin))) continue;
        assert(c->mode == GPIO_MODE_OUTPUT);
        assert(!c->pull_up_en && !c->pull_down_en);
        assert(set_count[pin] == 1 && level[pin] == !ACTIVE);   /* open before it drives */
        output[pin] = true;
    }
    return ESP_OK;
}
'''

DRIVER_TESTS = r'''
static void boot_open(void) {
    assert(relays_init() == ESP_OK);
    for (int i = 0; i < RELAYS; i++) {
        int pin = RELAY_GPIO[i];
        assert(output[pin] && level[pin] == !ACTIVE && closes[pin] == 0);
        assert(!relay_get(i));
    }
    assert(RELAY_GPIO[0] == 32 && RELAY_GPIO[1] == 46);
}
static void rate_limit(void) {
    assert(relays_init() == ESP_OK);
    now_us = 1000;
    assert(relay_set(0, true) == ESP_OK && level[32] == ACTIVE && relay_get(0));
    now_us += 100000;
    assert(relay_set(0, false) == ESP_ERR_INVALID_STATE && level[32] == ACTIVE && relay_get(0));
    assert(relay_set(1, true) == ESP_OK && level[46] == ACTIVE);   /* each relay has its own clock */
    now_us += 399999;
    assert(relay_set(0, false) == ESP_ERR_INVALID_STATE);
    now_us += 1;
    assert(relay_set(0, false) == ESP_OK && level[32] == !ACTIVE && !relay_get(0));
    int sets = set_count[46];
    assert(relay_set(1, true) == ESP_OK && set_count[46] == sets);   /* unchanged: no write */
    now_us += 99999;
    assert(relay_set(1, false) == ESP_ERR_INVALID_STATE);
    now_us += 1;
    assert(relay_set(1, false) == ESP_OK && level[46] == !ACTIVE);
    assert(!s_critical);
}
static void bad_channels(void) {
    assert(relays_init() == ESP_OK);
    assert(relay_set(-1, true) == ESP_ERR_INVALID_ARG && relay_set(2, true) == ESP_ERR_INVALID_ARG);
    assert(!relay_get(-1) && !relay_get(2));
    assert(closes[32] == 0 && closes[46] == 0);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: boot_open(); break;
    case 1: rate_limit(); break;
    case 2: bad_channels(); break;
    default: return 2;
    }
    return 0;
}
'''

RESTORE_FAKES = COMMON + r'''
typedef struct {
    int relay_count;
    esp_err_t (*relay_set)(int ch, bool on);
    bool (*relay_get)(int ch);
} muse_board_t;
static bool relay[2];
static int relay_sets;
static esp_err_t fake_set(int ch, bool on) { relay[ch] = on; relay_sets++; return ESP_OK; }
static bool fake_get(int ch) { return relay[ch]; }
static const muse_board_t board = { 2, fake_set, fake_get };
static const muse_board_t *muse_board = &board;
typedef enum {
    ESP_RST_UNKNOWN, ESP_RST_POWERON, ESP_RST_EXT, ESP_RST_SW, ESP_RST_PANIC, ESP_RST_INT_WDT,
    ESP_RST_TASK_WDT, ESP_RST_WDT, ESP_RST_DEEPSLEEP, ESP_RST_BROWNOUT,
} esp_reset_reason_t;
static esp_reset_reason_t reason = ESP_RST_POWERON;
static esp_reset_reason_t esp_reset_reason(void) { return reason; }
typedef int nvs_handle_t;
#define NVS_READWRITE 1
static int nvs_restore = -1, nvs_on = -1, writes;
static esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h) {
    assert(ns[0] == 'r' && mode == NVS_READWRITE);
    *h = 7;
    return ESP_OK;
}
static int *key(const char *k) { return k[0] == 'r' ? &nvs_restore : &nvs_on; }
static esp_err_t nvs_get_u8(nvs_handle_t h, const char *k, uint8_t *out) {
    assert(h == 7);
    if (*key(k) < 0) return 0x1102;
    *out = (uint8_t)*key(k);
    return ESP_OK;
}
static esp_err_t nvs_set_u8(nvs_handle_t h, const char *k, uint8_t v) { assert(h == 7); *key(k) = v; writes++; return ESP_OK; }
static esp_err_t nvs_commit(nvs_handle_t h) { assert(h == 7); return ESP_OK; }
'''

RESTORE_TESTS = r'''
static void off_by_default(void) {
    nvs_on = 3;
    muse_relays_init();
    assert(!muse_relays_restore() && relay_sets == 0 && writes == 0);
    assert(muse_relays_set(0, true) == ESP_OK && relay[0] && writes == 0);   /* not saved while off */
}
static void power_on_restores(void) {
    nvs_restore = 1; nvs_on = 2;
    muse_relays_init();
    assert(muse_relays_restore() && !relay[0] && relay[1] && relay_sets == 1);
}
static void crash_stays_open(int why) {
    reason = (esp_reset_reason_t)why;
    nvs_restore = 1; nvs_on = 3;
    muse_relays_init();
    assert(relay_sets == 0 && !relay[0] && !relay[1]);
    assert(nvs_on == 0);   /* a later power loss doesn't bring back the old state */
}
static void saves_while_on(void) {
    muse_relays_init();
    relay[0] = true;
    muse_relays_set_restore(true);
    assert(nvs_restore == 1 && nvs_on == 1);
    assert(muse_relays_set(1, true) == ESP_OK && nvs_on == 3);
    muse_relays_set_restore(false);
    assert(nvs_restore == 0);
    int w = writes;
    assert(muse_relays_set(1, false) == ESP_OK && writes == w && nvs_on == 3);
}
/* CONFIG_MUSE_RELAYS_INTERLOCK: one relay closes only while the other is open. */
static void interlock(void) {
    muse_relays_init();
    assert(muse_relays_set(0, true) == ESP_OK && relay[0]);
#if CONFIG_MUSE_RELAYS_INTERLOCK
    assert(muse_relays_set(1, true) == ESP_ERR_NOT_ALLOWED && !relay[1] && relay_sets == 1);
    assert(muse_relays_set(1, false) == ESP_OK);   /* opening is never refused */
    assert(muse_relays_set(0, false) == ESP_OK && muse_relays_set(1, true) == ESP_OK && relay[1]);
#else
    assert(muse_relays_set(1, true) == ESP_OK && relay[1]);
#endif
}
static void interlock_restore(void) {
    nvs_restore = 1; nvs_on = 3;
    muse_relays_init();
#if CONFIG_MUSE_RELAYS_INTERLOCK
    assert(relay[0] && !relay[1] && relay_sets == 1);
#else
    assert(relay[0] && relay[1] && relay_sets == 2);
#endif
}
int main(int argc, char **argv) {
    assert(argc == 2);
    int t = atoi(argv[1]);
    switch (t) {
    case 0: off_by_default(); break;
    case 1: power_on_restores(); break;
    case 2: saves_while_on(); break;
    case 3: interlock(); break;
    case 4: interlock_restore(); break;
    default:
        if (t >= 100) { crash_stays_open(t - 100); break; }
        return 2;
    }
    return 0;
}
'''


def relay_block(board):
    start = board.index("#define RELAY_ON")
    end = board.index("#endif", board.index("static bool relay_get(int ch)"))
    return board[start:end]


def without_includes(source):
    return re.sub(r"^#(?:include|pragma once).*$", "", source, flags=re.M)


def build(tmp, name, source, *defines):
    c = Path(tmp) / f"{name}.c"
    c.write_text(source)
    binary = c.with_suffix("")
    subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall", "-Wextra", "-Werror",
                    *defines, str(c), "-o", str(binary)], check=True, capture_output=True)
    return binary


class P4_86Relays(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        board = (MUSE / "boards/board_waveshare_p4_4b.c").read_text()
        driver = DRIVER_FAKES + relay_block(board) + DRIVER_TESTS
        cls.drivers = {level: build(cls.tmp.name, f"relays_{level}", driver, f"-DACTIVE={level}")
                       for level in (0, 1)}
        restore = (RESTORE_FAKES + without_includes((MUSE / "muse_relays.h").read_text())
                   + without_includes((MUSE / "muse_relays.c").read_text()) + RESTORE_TESTS)
        cls.restore = build(cls.tmp.name, "restore", restore)
        cls.interlocked = build(cls.tmp.name, "interlocked", restore, "-DCONFIG_MUSE_RELAYS_INTERLOCK=1")

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_driver(self, case):
        for level, binary in self.drivers.items():
            with self.subTest(active_level=level):
                subprocess.run([str(binary), str(case)], check=True)

    def test_relays_are_open_before_their_pins_drive(self):
        self.run_driver(0)

    def test_each_relay_changes_at_most_every_500_ms(self):
        self.run_driver(1)

    def test_bad_channels_are_refused(self):
        self.run_driver(2)

    def test_restore_is_off_by_default(self):
        subprocess.run([str(self.restore), "0"], check=True)

    def test_power_on_restores_saved_relays(self):
        subprocess.run([str(self.restore), "1"], check=True)

    def test_states_are_saved_only_while_restore_is_on(self):
        subprocess.run([str(self.restore), "2"], check=True)

    def test_interlock_keeps_one_relay_open(self):
        for binary in (self.restore, self.interlocked):
            for case in (3, 4):
                with self.subTest(binary=binary.name, case=case):
                    subprocess.run([str(binary), str(case)], check=True)

    def test_no_restore_after_crash_watchdog_brownout_or_restart(self):
        # esp_reset_reason_t values in the fake: SW, PANIC, INT_WDT, TASK_WDT, WDT, BROWNOUT, EXT.
        for why in (3, 4, 5, 6, 7, 9, 2):
            with self.subTest(reason=why):
                subprocess.run([str(self.restore), str(100 + why)], check=True)


if __name__ == "__main__":
    unittest.main()
