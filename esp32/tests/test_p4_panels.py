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

"""The Waveshare ESP32-P4 panels' build profile: Kconfig, overlays, partition
table, component pins and the board driver's settings."""

from __future__ import annotations

import importlib
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"
DRIVER = MUSE / "boards" / "board_waveshare_p4_4b.c"
PANELS = {
    # board.sh name: (overlay profile, MUSE_BOARD_ID, Kconfig board symbol, driver .name)
    "p4-4b": ("waveshare-p4-4b", "waveshare_p4_4b", "MUSE_BOARD_WAVESHARE_P4_4B",
              "Waveshare ESP32-P4-WIFI6-Touch-LCD-4B"),
    "p4-86": ("waveshare-p4-86", "waveshare_p4_86", "MUSE_BOARD_WAVESHARE_P4_86",
              "Waveshare ESP32-P4-86-Panel-ETH-2RO"),
}
P4_IDS = [ids[1] for ids in PANELS.values()]
# The LVGL features the home pages (components/muse_home) need, which both
# P4 overlays turn on.
HOME_LVGL = ("LV_USE_SNAPSHOT", "LV_USE_MATRIX", "LV_USE_FLOAT", "LV_USE_VECTOR_GRAPHIC", "LV_USE_THORVG",
             "LV_USE_THORVG_INTERNAL", "LV_USE_SVG", "LV_USE_LOTTIE", "LV_USE_TINY_TTF",
             "LV_TINY_TTF_CACHE_GLYPH_CNT", "LV_USE_DRAW_SW_COMPLEX_GRADIENTS", "LV_GRADIENT_MAX_STOPS",
             "LV_DRAW_SW_SHADOW_CACHE_SIZE", "LV_DRAW_LAYER_SIMPLE_BUF_SIZE", "LV_DRAW_THREAD_STACK_SIZE")
# The home pages' clock: SNTP takes the NTP server DHCP offers, with the
# Kconfig one in a second slot (components/muse_home/muse_home_clock.c).
HOME_SNTP = {"CONFIG_LWIP_DHCP_GET_NTP_SRV": "y", "CONFIG_LWIP_SNTP_MAX_SERVERS": "2"}
# What a P4 panel's overlay may set: the board, its chip, flash and PSRAM, its
# panel, the C6's ESP-Hosted and Bluetooth, the Wi-Fi access point choice,
# LVGL's draw units, the vector avatar, the home pages' LVGL features and SNTP,
# and the 86 panel's relay level and watchdog. Everything else comes from the
# shared overlays loaded before it.
BOARD_OVERLAY_KEY = re.compile(
    r"CONFIG_(IDF_TARGET|MUSE_BOARD_WAVESHARE_P4_\w+|ESPTOOLPY_FLASHSIZE\w*|PARTITION_TABLE_CUSTOM_FILENAME"
    r"|ESP32P4_\w+|SPIRAM\w*|CACHE_L2_\w+|BSP_LCD_\w+|ESP_HOSTED_\w+|BT_\w+|LV_DRAW_SW_DRAW_UNIT_CNT"
    r"|HOMEHUB_WIFI_STRONGEST_AP|MUSE_VECTOR_AVATAR|MUSE_P4_86_RELAY_ACTIVE_LEVEL|ESP_TASK_WDT_\w+|"
    + "|".join(HOME_LVGL) + "|" + "|".join(key[len("CONFIG_"):] for key in HOME_SNTP) + ")")
# Lines that had no effect in the build the 86 panel was verified with.
DEAD = ("CONFIG_ESP_HOSTED=", "CONFIG_BT_NIMBLE_42_FEATURE_SUPPORT", "CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM",
        "CONFIG_SPIRAM_IGNORE_NOTFOUND")


def overlay(profile: str) -> dict[str, str]:
    """CONFIG_X -> value from devices/sdkconfig.muse-PROFILE, `=n` for not set."""
    values = {}
    for line in (ROOT / "devices" / f"sdkconfig.muse-{profile}").read_text().splitlines():
        unset = re.match(r"# (CONFIG_\w+) is not set$", line)
        if unset:
            values[unset.group(1)] = "n"
        elif line.startswith("CONFIG_"):
            key, value = line.split("=", 1)
            values[key] = value
    return values


def built(path: Path) -> dict[str, str]:
    """The same from a build's sdkconfig."""
    values = {}
    for line in path.read_text().splitlines():
        unset = re.match(r"# (CONFIG_\w+) is not set$", line)
        if unset:
            values[unset.group(1)] = "n"
        elif line.startswith("CONFIG_"):
            key, value = line.split("=", 1)
            values[key] = value
    return values


def manifest(path: Path) -> dict[str, dict[str, object]]:
    """An idf_component.yml's dependencies: name -> {version, override_path,
    rules}. Enough YAML for these files, which have no anchors or flows."""
    deps: dict[str, dict[str, object]] = {}
    current = None
    for line in path.read_text().splitlines():
        if line.lstrip().startswith("#") or not line.strip():
            continue
        top = re.match(r"^  ([\w./-]+):\s*(.*)$", line)
        if top:
            current = {"version": top.group(2).strip('"') or None, "rules": []}
            deps[top.group(1)] = current
            continue
        field = re.match(r"^    (version|override_path):\s*(.*)$", line)
        if field and current is not None:
            current[field.group(1)] = field.group(2).strip('"')
            continue
        rule = re.match(r'^      - if: "(.*)"$', line)
        if rule and current is not None:
            current["rules"].append(rule.group(1).replace('\\"', '"'))
    return deps


def rule_ids(rule: str) -> list[str]:
    """The MUSE_BOARD_ID values a rule selects."""
    listed = re.match(r'\$CONFIG\{MUSE_BOARD_ID\} in \[(.*)\]$', rule)
    if listed:
        return re.findall(r'"(\w+)"', listed.group(1))
    single = re.match(r'\$CONFIG\{MUSE_BOARD_ID\} == "(\w+)"$', rule)
    return [single.group(1)] if single else []


def kconfig_block(source: str, symbol: str) -> str:
    start = source.index(f"config {symbol}\n")
    following = re.search(r"\n\s*(config |choice|endchoice|menu|endmenu)", source[start + 1:])
    return source[start:start + 1 + following.start()] if following else source[start:]


class P4KconfigTest(unittest.TestCase):
    def setUp(self) -> None:
        self.kconfig = (MUSE / "Kconfig").read_text()

    def test_boards_need_a_p4_and_have_their_ids(self) -> None:
        board_id = kconfig_block(self.kconfig, "MUSE_BOARD_ID")
        for _, ident, symbol, _ in PANELS.values():
            with self.subTest(symbol=symbol):
                self.assertIn("depends on IDF_TARGET_ESP32P4", kconfig_block(self.kconfig, symbol))
                self.assertIn(f'default "{ident}" if {symbol}', board_id)

    def test_only_the_86_has_relays(self) -> None:
        self.assertEqual(re.findall(r"default y if (.*)", kconfig_block(self.kconfig, "MUSE_RELAYS")),
                         ["MUSE_BOARD_WAVESHARE_P4_86"])
        level = kconfig_block(self.kconfig, "MUSE_P4_86_RELAY_ACTIVE_LEVEL")
        self.assertIn("depends on MUSE_BOARD_WAVESHARE_P4_86", level)
        self.assertIn("range 0 1", level)
        self.assertIn("default 1", level)
        self.assertIn("bsp_board_peripherals.h", level)   # Waveshare's driver: active high
        self.assertIn("default n", kconfig_block(self.kconfig, "MUSE_RELAYS_INTERLOCK"))

    def test_console_is_the_ch343p_uart(self) -> None:
        console = kconfig_block(self.kconfig, "MUSE_CONSOLE_UART")
        defaults = re.findall(r"default y if (.*)", console)
        self.assertEqual(len(defaults), 1, "one default line, as upstream has it")
        for _, _, symbol, _ in PANELS.values():
            self.assertIn(symbol, defaults[0].split(" || "))


class P4OverlayTest(unittest.TestCase):
    def test_overlays_select_their_board_on_a_p4(self) -> None:
        for profile, _, symbol, _ in PANELS.values():
            with self.subTest(profile=profile):
                values = overlay(profile)
                self.assertEqual(values["CONFIG_IDF_TARGET"], '"esp32p4"')
                self.assertEqual(values[f"CONFIG_{symbol}"], "y")
                self.assertEqual(values["CONFIG_ESPTOOLPY_FLASHSIZE"], '"32MB"')
                self.assertEqual(values["CONFIG_ESP32P4_SELECTS_REV_LESS_V3"], "y")
                self.assertEqual(values["CONFIG_SPIRAM_SPEED_200M"], "y")
                self.assertEqual(values["CONFIG_BSP_LCD_TYPE_720_720_4_INCH"], "y")
                self.assertEqual(values["CONFIG_BSP_LCD_DPI_BUFFER_NUMS"], "2")
                for key in ("CONFIG_ESP_HOSTED_ENABLED", "CONFIG_ESP_HOSTED_P4_DEV_BOARD_FUNC_BOARD",
                            "CONFIG_ESP_HOSTED_ENABLE_BT_NIMBLE", "CONFIG_ESP_HOSTED_MEMPOOL_PREFER_SPIRAM",
                            "CONFIG_BT_CONTROLLER_DISABLED", "CONFIG_BT_NIMBLE_ENABLED"):
                    self.assertEqual(values[key], "y", key)
                for key in HOME_LVGL:
                    self.assertIn(f"CONFIG_{key}", values)
                for key, value in HOME_SNTP.items():
                    self.assertEqual(values[key], value, key)
                self.assertEqual(values["CONFIG_MUSE_VECTOR_AVATAR"], "y")

    def test_the_86_overlay_is_the_4bs_plus_relays_and_watchdog(self) -> None:
        four, eighty_six = overlay("waveshare-p4-4b"), overlay("waveshare-p4-86")
        del four["CONFIG_MUSE_BOARD_WAVESHARE_P4_4B"]
        own = {key: eighty_six.pop(key) for key in list(eighty_six) if key not in four}
        self.assertEqual(eighty_six, four)
        self.assertEqual(own, {
            "CONFIG_MUSE_BOARD_WAVESHARE_P4_86": "y",
            "CONFIG_MUSE_P4_86_RELAY_ACTIVE_LEVEL": "1",
            "CONFIG_ESP_TASK_WDT_EN": "y",
            "CONFIG_ESP_TASK_WDT_INIT": "y",
            "CONFIG_ESP_TASK_WDT_PANIC": "y",
            "CONFIG_ESP_TASK_WDT_TIMEOUT_S": "10",
            "CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0": "n",
            "CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1": "n",
        })

    def test_overlays_are_the_boards_alone(self) -> None:
        for profile, *_ in PANELS.values():
            with self.subTest(profile=profile):
                for key in overlay(profile):
                    self.assertRegex(key, rf"^{BOARD_OVERLAY_KEY.pattern}$")
                    self.assertNotIn("TOKEN", key)
                text = (ROOT / "devices" / f"sdkconfig.muse-{profile}").read_text()
                for dead in DEAD:
                    self.assertNotIn(dead, text)

    def test_the_simulator_has_the_pages_lvgl_features(self) -> None:
        # The home pages were tuned in the simulator: its lv_conf.h has the
        # same LVGL features, at the same values, as the panels' overlays.
        conf = dict(re.findall(r"^#define (LV_\w+) (\S+)", (ROOT / "simulator" / "lv_conf.h").read_text(), re.M))
        for profile, *_ in PANELS.values():
            values = overlay(profile)
            for key in HOME_LVGL:
                with self.subTest(profile=profile, key=key):
                    want = values[f"CONFIG_{key}"]
                    self.assertEqual(conf.get(key), "1" if want == "y" else want)

    def test_overlay_lines_take_effect_in_the_build(self) -> None:
        # A line the build ignores (a misspelt or hidden symbol) reads as a
        # setting the board doesn't get. Checked against any build there is.
        checked = 0
        for profile, *_ in PANELS.values():
            config = ROOT / f"build-muse-{profile}" / "sdkconfig"
            if not config.is_file():
                continue
            checked += 1
            have = built(config)
            for key, value in overlay(profile).items():
                with self.subTest(profile=profile, key=key):
                    self.assertEqual(have.get(key), value)
        if not checked:
            self.skipTest("no build-muse-waveshare-p4-* build")


class P4PartitionTest(unittest.TestCase):
    """The panels use partitions_muse_p4_home.csv: the home pages' image would
    nearly fill partitions_muse.csv's 4 MB app slots. A P4 runs code from quad
    flash only below 16 MB: ESP-IDF v6.0.1 maps nothing past it without the
    experimental CONFIG_BOOTLOADER_CACHE_32BIT_ADDR_QUAD_FLASH, so an app slot
    reaching past it couldn't hold a full image. nvs, otadata, phy_init,
    ota_0's offset and prod_data/prod_bak stay where partitions_muse.csv has
    them, so a panel moves between the two tables (firmware without the home
    pages, the C6 updater) without an erase."""

    STANDARD = "partitions_muse.csv"
    HOME = "partitions_muse_p4_home.csv"
    # muse-gadget.bin as `tools/muse/board.sh build p4-4b|p4-86` built it from
    # scratch, the same size for both (a record: the pages grow). Any panel
    # build there is gets checked too, and the one MUSE_P4_BUILD_DIR names
    # (CI's panel builds).
    HOME_IMAGE = 0x3D1000
    HEADROOM = 0.2   # a fifth of an app slot left for the pages to grow into

    @staticmethod
    def rows(name: str) -> list[list[str]]:
        rows = []
        for line in (ROOT / name).read_text().splitlines():
            if line.strip() and not line.lstrip().startswith("#"):
                rows.append([field.strip() for field in line.split(",")][:5])
        return rows

    @staticmethod
    def size(text: str) -> int:
        units = {"K": 1 << 10, "M": 1 << 20}
        return int(text[:-1]) * units[text[-1]] if text[-1:] in units else int(text, 0)

    @classmethod
    def extents(cls, name: str) -> dict[str, tuple[int, int]]:
        """Partition name -> (offset, size) in bytes."""
        return {r[0]: (cls.size(r[3]), cls.size(r[4])) for r in cls.rows(name)}

    @staticmethod
    def table(profile: str) -> str | None:
        """The table a panel builds with: the last one its defaults name, in
        tools/muse/board.sh's order."""
        named = None
        for path in (ROOT / "sdkconfig.defaults", ROOT / "devices" / "sdkconfig.muse",
                     ROOT / "devices" / f"sdkconfig.muse-{profile}"):
            found = re.findall(r'^CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="(.*)"$', path.read_text(), re.M)
            named = found[-1] if found else named
        return named

    def test_the_panels_use_the_home_table(self) -> None:
        for profile, *_ in PANELS.values():
            with self.subTest(profile=profile):
                self.assertEqual(self.table(profile), self.HOME)
        self.assertIn("CONFIG_PARTITION_TABLE_OFFSET=0x10000", (ROOT / "sdkconfig.defaults").read_text())

    def test_every_partition_ends_inside_the_first_16_mb(self) -> None:
        rows = self.rows(self.HOME)
        self.assertEqual([r[0] for r in rows if r[1] == "app"], ["ota_0", "ota_1"])
        end = 0
        for name, (offset, size) in sorted(self.extents(self.HOME).items(), key=lambda item: item[1]):
            with self.subTest(partition=name):
                self.assertGreaterEqual(offset, end)   # no overlap
                end = offset + size
                self.assertLessEqual(end, 16 << 20)

    def test_nvs_and_ota_0_stay_where_the_standard_table_has_them(self) -> None:
        home, standard = self.rows(self.HOME), self.rows(self.STANDARD)
        self.assertEqual([r[0] for r in home[:3]], ["nvs", "otadata", "phy_init"])
        self.assertEqual(home[:3], standard[:3])
        self.assertEqual(self.extents(self.HOME)["ota_0"][0], self.extents(self.STANDARD)["ota_0"][0])

    def test_prod_data_and_prod_bak_keep_their_fixed_offsets(self) -> None:
        home = {r[0]: r for r in self.rows(self.HOME)}
        standard = {r[0]: r for r in self.rows(self.STANDARD)}
        for name, offset in (("prod_data", 0x820000), ("prod_bak", 0x821000)):
            with self.subTest(partition=name):
                self.assertEqual(home[name], standard[name])
                self.assertEqual(self.size(home[name][3]), offset)

    def test_the_home_image_fits_with_a_fifth_to_spare(self) -> None:
        extents = self.extents(self.HOME)
        slot = extents["ota_0"][1]
        self.assertEqual(extents["ota_1"][1], slot)   # an update has to fit either
        room = int(slot * (1 - self.HEADROOM))
        self.assertLessEqual(self.HOME_IMAGE, room)
        builds = [ROOT / f"build-muse-{profile}" for profile, *_ in PANELS.values()]
        builds = [build for build in builds if (build / "muse-gadget.bin").is_file()]
        if os.environ.get("MUSE_P4_BUILD_DIR"):   # named, so it has to have an image
            builds.append(ROOT / os.environ["MUSE_P4_BUILD_DIR"])
        for build in builds:
            with self.subTest(build=build.name):
                image = build / "muse-gadget.bin"
                self.assertTrue(image.is_file(), f"no {image}")
                self.assertLessEqual(image.stat().st_size, room)

    def test_a_build_folder_with_another_table_stops_the_build(self) -> None:
        # A build folder keeps the table its sdkconfig names, so one set up
        # before this table would quietly put the pages in 4 MB slots.
        source = (ROOT / "cmake" / "validate_config.cmake").read_text()
        start = source.index("if(CONFIG_MUSE_HOME_PANEL AND")
        guard = source[start:source.index("endif()", start) + len("endif()")]
        with tempfile.TemporaryDirectory() as tmp:
            script = Path(tmp) / "guard.cmake"
            for home, table, accepted in (
                (None, self.STANDARD, True),   # boards without the pages
                ("", self.STANDARD, True),
                ("y", self.HOME, True),
                ("y", self.STANDARD, False),   # folders from before this table
                ("y", "partitions_muse_p4.csv", False),
                ("y", "partitions_singleapp.csv", False),
            ):
                with self.subTest(home=home, table=table):
                    setting = "" if home is None else f'set(CONFIG_MUSE_HOME_PANEL "{home}")\n'
                    script.write_text(setting + f'set(CONFIG_PARTITION_TABLE_FILENAME "{table}")\n'
                                      'set(SDKCONFIG "build/sdkconfig")\n' + guard)
                    ran = subprocess.run(["cmake", "-P", str(script)], capture_output=True, text=True)
                    self.assertEqual(ran.returncode == 0, accepted, ran.stderr)
                    if not accepted:
                        self.assertIn("Delete its CONFIG_PARTITION_TABLE_CUSTOM_FILENAME line",
                                      " ".join(ran.stderr.split()))


class P4ComponentPinTest(unittest.TestCase):
    MANIFESTS = (MUSE / "idf_component.yml", ROOT / "main" / "idf_component.yml")
    UPDATER = ROOT / "tools" / "muse" / "c6_update"

    def test_the_c6_updater_matches_muse(self) -> None:
        deps = manifest(self.UPDATER / "main" / "idf_component.yml")
        self.assertEqual(deps["espressif/esp_hosted"]["version"], "~2.13.0")
        self.assertEqual(deps["espressif/esp_wifi_remote"]["version"],
                         manifest(MUSE / "idf_component.yml")["espressif/esp_wifi_remote"]["version"])
        # The standard table: its NVS and ota_0 are where the panels' home table has them.
        table = re.search(r'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="(.*)"',
                          (self.UPDATER / "sdkconfig.defaults").read_text()).group(1)
        self.assertEqual((self.UPDATER / table).resolve(), (ROOT / P4PartitionTest.STANDARD).resolve())

    def test_esp_hosted_matches_the_c6s_2_13(self) -> None:
        for path in self.MANIFESTS:
            with self.subTest(manifest=str(path.relative_to(ROOT))):
                hosted = manifest(path)["espressif/esp_hosted"]
                self.assertEqual(hosted["version"], "~2.13.0")   # never ^3: 3.x can't talk to a 2.x C6
                self.assertEqual([rule_ids(r) for r in hosted["rules"]], [P4_IDS])

    def test_main_requires_esp_hosted_for_each_panel(self) -> None:
        cmake = (ROOT / "main" / "CMakeLists.txt").read_text()
        block = re.search(r"if\(([^)]*)\)\n    list\(APPEND GADGET_REQUIRES esp_hosted\)", cmake)
        self.assertIsNotNone(block)
        self.assertEqual(sorted(block.group(1).split(" OR ")),
                         sorted(f"CONFIG_{symbol}" for _, _, symbol, _ in PANELS.values()))

    def test_the_panels_resolve_what_they_were_checked_with(self) -> None:
        deps = manifest(MUSE / "idf_component.yml")
        for name in ("waveshare/esp32_p4_wifi6_touch_lcd_4b", "espressif/esp_wifi_remote"):
            with self.subTest(name=name):
                self.assertTrue(str(deps[name]["version"]).startswith("~"), deps[name]["version"])
                self.assertEqual([rule_ids(r) for r in deps[name]["rules"]], [P4_IDS])
        self.assertEqual(deps["waveshare/esp32_p4_wifi6_touch_lcd_4b"]["version"], "~3.0.1")
        self.assertEqual(deps["espressif/esp_wifi_remote"]["version"], "~1.6.5")

    def test_lvgl_9_6_with_the_vendored_adapter(self) -> None:
        # LVGL 9.6 for every board; the adapter is third_party/'s copy, which
        # the BSPs that depend on it get too. Nothing else is overridden.
        deps = manifest(MUSE / "idf_component.yml")
        self.assertEqual(deps["lvgl/lvgl"]["version"], "9.6.0")
        adapter = deps["espressif/esp_lvgl_adapter"]
        self.assertEqual(adapter["version"], "0.6.4")
        self.assertEqual(adapter.get("override_path"), "../../third_party/esp_lvgl_adapter")
        self.assertTrue((MUSE / adapter["override_path"] / "idf_component.yml").is_file())
        for name, dep in deps.items():
            if name != "espressif/esp_lvgl_adapter":
                self.assertNotIn("override_path", dep, name)
        for ident in P4_IDS:
            self.assertIn(ident, rule_ids(adapter["rules"][0]))


class P4ToolsTest(unittest.TestCase):
    def test_board_sh_ports_and_avatar_know_both_panels(self) -> None:
        board_sh = (ROOT / "tools" / "muse" / "board.sh").read_text()
        ports = (ROOT / "tools" / "muse" / "ports.py").read_text()
        avatar = (ROOT / "tools" / "muse" / "avatar.py").read_text()
        for name, (profile, _, _, driver_name) in PANELS.items():
            with self.subTest(board=name):
                self.assertRegex(board_sh, rf"\n    {name}\)\s+profile={profile};\s+target=esp32p4 ;;")
                self.assertIn(f'    "{name}": CH343,', ports)
                self.assertIn(f'"{driver_name}": "{name}",', avatar)
                for listing in (r"COMMANDS = \((.*)\)", r"CHAT_BOARDS = \((.*)\)"):
                    found = re.search(listing, ports if listing.startswith("COMMANDS") else avatar)
                    self.assertIn(f'"{name}"', found.group(1))

    def test_flashing_a_panel_warns_and_doesnt_open_the_port_first(self) -> None:
        board_sh = (ROOT / "tools" / "muse" / "board.sh").read_text()
        flash = board_sh[board_sh.index('port=$(python "$root/tools/muse/ports.py"'):]
        self.assertNotIn("chat.py", flash)
        for name in PANELS:
            self.assertRegex(flash, rf"\n    {name}\) echo \"warning: [^\n]*look alike on USB")

    def test_avatar_passes_the_warning_on_after_a_good_flash(self) -> None:
        sys.path.insert(0, str(ROOT / "tools" / "muse"))
        avatar = importlib.import_module("avatar")
        warning = "warning: the 86 panel and the 4B look alike on USB: check the board on PORT is the 86 panel"
        said: list[str] = []
        with mock.patch.object(avatar, "board_sh", return_value=(True, f"{warning}\nHash of data verified.")), \
                mock.patch.object(avatar, "say", said.append):
            avatar.flash("p4-86", "PORT")
        self.assertIn(warning, said)
        self.assertNotIn("Hash of data verified.", said)


class P4DriverTest(unittest.TestCase):
    def setUp(self) -> None:
        self.driver = DRIVER.read_text()

    def test_lvgl_draws_into_two_frame_buffers_in_place(self) -> None:
        self.assertIn("disp_cfg.tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT;", self.driver)
        self.assertRegex(self.driver, r"#if CONFIG_BSP_LCD_DPI_BUFFER_NUMS < 2\n#error ")

    def test_a_512_px_muse_with_its_captions_pinned_low(self) -> None:
        # 8 px per cell. A Muse bigger than the 466 px layout's 320 px pins the
        # captions near the screen's bottom; a tall screen with the usual Muse
        # (the C6 2.06's 410x502) keeps that layout's.
        self.assertIn(".avatar_px = 512,", self.driver)
        ui = (MUSE / "muse_ui.c").read_text()
        self.assertRegex(ui, re.compile(r"\} else if \(s_canvas_px > MUSE_PX_W \* 5\) \{\s*/\*.*?\*/"
                                        r"\s*cap_bottom = s_h / 2 - 54;", re.S))

    def test_names_match_the_tools(self) -> None:
        for *_, name in PANELS.values():
            self.assertIn(f'.name = "{name}",', self.driver)

    def test_no_power_off(self) -> None:
        # Only LP IOs (GPIO0-15) wake a P4 from deep sleep, and BOOT is GPIO35:
        # a panel that powered off would stay off until RESET. So the driver
        # sets no power_off, and Settings has no Power off.
        self.assertRegex(self.driver, r"#define BOOT_GPIO GPIO_NUM_35\b")
        code = re.sub(r"/\*.*?\*/", "", self.driver, flags=re.S)
        for word in (".power_off", "esp_deep_sleep", "esp_sleep_"):
            self.assertNotIn(word, code)


if __name__ == "__main__":
    unittest.main()
