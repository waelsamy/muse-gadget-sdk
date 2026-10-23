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

"""Tailscale on the 86 panel (components/muse_ts): its settings, setup commands
and status on the host, and the build rules that keep it, and the vendored
MicroLink, out of every other build."""

from __future__ import annotations

import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
TS = ROOT / "components" / "muse_ts"
MUSE = ROOT / "components" / "muse"
HOME = ROOT / "components" / "muse_home"
VENDOR = ROOT / "third_party" / "microlink"
ML = VENDOR / "components" / "microlink"
WG = ML / "components" / "wireguard_lwip" / "src"
FRAGMENT = ROOT / "devices" / "sdkconfig.muse-tailscale"
PINNED = "4856f01da173e5ee6011e0f84ff9d51afa807412"
# The vendored files Meta changed (third_party/microlink/README.md lists each).
PATCHED = {
    "components/microlink/include/microlink_internal.h",
    "components/microlink/src/microlink.c",
    "components/microlink/src/ml_coord.c",
    "components/microlink/src/ml_derp.c",
    "components/microlink/src/ml_net_io.c",
    "components/microlink/src/ml_wg_mgr.c",
    "components/microlink/components/wireguard_lwip/src/wireguardif.c",
    "components/microlink/components/wireguard_lwip/src/wireguard-platform.h",
    "components/microlink/components/wireguard_lwip/src/wireguard-platform-esp32.c",
}
# What the Tailscale fragment may set: the switch, lwIP's room for MicroLink,
# and MicroLink's sizes. Never a credential.
FRAGMENT_KEYS = {
    "CONFIG_MUSE_HOME_TAILSCALE": "y",
    "CONFIG_LWIP_MAX_SOCKETS": "16",
    "CONFIG_LWIP_TCPIP_TASK_STACK_SIZE": "4096",
    "CONFIG_ML_MAX_PEERS": "16",
    "CONFIG_ML_NVS_MAX_PEERS": "16",
    "CONFIG_ML_H2_BUFFER_SIZE_KB": "128",
    "CONFIG_ML_JSON_BUFFER_SIZE_KB": "128",
}
SEEDS = ("MUSE_HOME_TS_AUTHKEY", "MUSE_HOME_TS_HA", "MUSE_HOME_TS_HOSTNAME")


def kconfig_block(source: str, symbol: str) -> str:
    start = source.index(f"config {symbol}\n")
    following = re.search(r"\n\s*(config |choice|endchoice|menu|endmenu)", source[start + 1:])
    return source[start:start + 1 + following.start()] if following else source[start:]


def function_body(source: str, signature: str) -> str:
    """From signature to the first closing brace at the start of a line."""
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


def compiler() -> list[str]:
    cc = shlex.split(os.environ.get("CC", "cc"))
    if not cc or shutil.which(cc[0]) is None:
        raise unittest.SkipTest("C compiler not available")
    return cc


def without_comments(source: str) -> str:
    source = re.sub(r"/\*.*?\*/", "", source, flags=re.S)
    return re.sub(r"//[^\n]*", "", source)


def outside_tailscale_blocks(source: str) -> str:
    """The source with every #if CONFIG_MUSE_HOME_TAILSCALE ... #endif block
    taken out (those blocks hold no other #if)."""
    return re.sub(r"^#if CONFIG_MUSE_HOME_TAILSCALE\n.*?^#endif\n", "", source, flags=re.M | re.S)


class SetupCommands(unittest.TestCase):
    """ts_config.c against an in-memory NVS (tests/muse_ts_harness.c)."""

    @classmethod
    def setUpClass(cls):
        cc = compiler()
        cls.tmp = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.tmp.name) / "muse_ts_harness"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                        "-include", str(HERE / "host_compat.h"), f"-I{TS}", str(HERE / "muse_ts_harness.c"),
                        str(TS / "ts_config.c"), "-o", str(cls.binary)], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case: int) -> None:
        run = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr)

    def test_authkey_is_checked_saved_and_never_echoed(self):
        self.run_case(0)

    def test_home_assistant_address_is_a_tailnet_address_or_a_name(self):
        self.run_case(1)

    def test_name_up_down_status_and_unknown_commands(self):
        self.run_case(2)

    def test_forget_erases_the_namespace_and_keeps_the_seed_key_out(self):
        self.run_case(3)

    def test_stored_settings_win_over_seeds(self):
        self.run_case(4)

    def test_status_has_no_secrets_and_is_escaped(self):
        self.run_case(5)

    def test_a_joined_panel_needs_no_key_and_a_new_key_is_sent(self):
        self.run_case(6)

    def test_lwip_never_forwards_into_the_tailnet(self):
        self.run_case(7)

    def test_the_time_floor_stays_ahead(self):
        self.run_case(8)

    def test_a_key_under_another_ts_command_is_refused(self):
        self.run_case(9)

    def test_an_auth_key_under_any_command_is_a_secret(self):
        self.run_case(10)

    def test_nvs_keys_fit_and_live_in_ts(self):
        header = (TS / "ts_config.h").read_text()
        self.assertIn('#define TS_NVS_NS       "ts"', header)
        keys = dict(re.findall(r'#define (TS_KEY_\w+)\s+"([^"]+)"', header))
        self.assertEqual(set(keys.values()), {"authkey", "ha", "name", "en", "joined", "tfloor"})
        for name, key in keys.items():
            self.assertLessEqual(len(key), 15, name)
        # The node key muse_ts.c checks MicroLink saved: its namespace and key, as microlink.c has them.
        core = (ML / "src" / "microlink.c").read_text()
        self.assertIn('#define TS_ML_NVS_NS    "microlink"', header)
        self.assertIn('#define TS_ML_NODE_KEY  "wg_private"', header)
        self.assertIn('#define NVS_NAMESPACE       "microlink"', core)
        self.assertIn('#define NVS_KEY_WG_PRI      "wg_private"', core)


class SessionDecisions(unittest.TestCase):
    """muse_ts.c itself, one pass at a time (ts_step), against a fake clock, NVS, Wi-Fi and MicroLink
    (tests/muse_ts_session_harness.c, tests/muse_ts_fakes)."""

    @classmethod
    def setUpClass(cls):
        cc = compiler()
        cls.tmp = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.tmp.name) / "muse_ts_session_harness"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                        "-include", str(HERE / "host_compat.h"), f"-I{HERE / 'muse_ts_fakes'}", f"-I{TS}",
                        f"-I{TS / 'include'}", f"-I{ML / 'include'}", f"-I{WG}",
                        str(HERE / "muse_ts_session_harness.c"), str(TS / "ts_config.c"), "-o", str(cls.binary)],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case: int) -> None:
        run = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr[-3000:])

    def test_the_first_join_sends_the_key_once(self):
        self.run_case(0)

    def test_no_address_or_no_approval_isnt_joined(self):
        self.run_case(1)

    def test_a_joined_panel_waiting_for_approval_isnt_switched(self):
        self.run_case(16)

    def test_the_route_guard_holds_only_while_a_session_can_run(self):
        self.run_case(17)

    def test_a_refused_first_key_waits_for_a_new_one(self):
        self.run_case(2)

    def test_a_refused_node_key_turns_to_the_auth_key(self):
        self.run_case(3)

    def test_a_refused_node_key_without_a_key_waits(self):
        self.run_case(4)

    def test_a_joined_panel_switches_ways_more_slowly_each_time(self):
        self.run_case(5)

    def test_tasks_that_dont_end_hold_off_the_next_session(self):
        self.run_case(6)

    def test_forget_wipes_microlinks_keys_only_after_its_tasks(self):
        self.run_case(7)

    def test_an_unsaved_node_key_never_registers(self):
        self.run_case(8)

    def test_the_time_floor_is_kept_while_a_session_runs(self):
        self.run_case(9)

    def test_no_session_before_the_clock_is_set(self):
        self.run_case(10)

    def test_the_clock_is_the_home_pages(self):
        # One SNTP client and one time zone on the panel, the home pages' (components/muse_home/muse_home_clock.c):
        # muse_ts sets neither, and takes the clock as set by the Home header's own rule.
        for path in TS.rglob("*.[ch]"):
            with self.subTest(file=path.name):
                source = without_comments(path.read_text())
                self.assertNotRegex(source, r"sntp|setenv\(|tzset\(|settimeofday\(")
        self.assertFalse((TS / "muse_time.c").exists())
        clock = (HOME / "muse_home_clock.c").read_text()
        threshold = re.search(r"#define CLOCK_VALID_AFTER (\d+)", clock).group(1)
        self.assertIn(f"#define TS_CLOCK_SET_AFTER {threshold}\n", (TS / "ts_config.h").read_text())
        self.assertNotRegex((TS / "Kconfig").read_text(), r"SNTP_SERVER|_TZ\b")

    def test_home_assistants_endpoint_and_tunnel_and_their_listener(self):
        self.run_case(11)

    def test_the_tunnel_counts_only_while_its_netif_is_up(self):
        self.run_case(12)

    def test_a_ts_ha_name_gives_the_address_it_resolves_to(self):
        self.run_case(15)

    def test_ts_ha_is_microlinks_priority_peer_found_in_the_whole_netmap(self):
        self.run_case(18)

    def test_the_relay_says_where_it_is_and_whether_its_home_assistants(self):
        self.run_case(19)

    def test_a_connected_session_reconnects_by_itself(self):
        self.run_case(13)

    def test_an_expired_node_key_says_so(self):
        self.run_case(14)

    def test_the_fakes_match_microlink(self):
        fake = (HERE / "muse_ts_fakes" / "microlink_internal.h").read_text()
        real = (ML / "include" / "microlink_internal.h").read_text()
        for name in ("ML_MAX_DERP_REGIONS", "ML_DISCO_TRUST_DURATION_MS"):
            with self.subTest(constant=name):
                value = re.search(rf"#define {name}\s+(\d+)", real).group(1)
                self.assertIn(f"#define {name} {value}\n", fake)
        for name in ("ML_EVT_WG_READY", "ML_EVT_SHUTDOWN_REQUEST"):
            with self.subTest(event=name):
                bit = re.search(rf"#define {name}\s+BIT(\d+)\n", real).group(1)
                self.assertIn(f"#define {name} (1 << {bit})\n", fake)
        idf = os.environ.get("IDF_PATH")
        if idf and Path(idf, "components/lwip/port/include/lwipopts.h").is_file():
            lwipopts = Path(idf, "components/lwip/port/include/lwipopts.h").read_text()
            name = re.search(r'#define TCPIP_THREAD_NAME\s+("\w+")', lwipopts).group(1)
            self.assertIn(f"#define TCPIP_THREAD_NAME {name}\n", (HERE / "muse_ts_fakes" / "ml_lwip_lock.h").read_text())
        enum = lambda text: re.findall(r"^\s*(ML_REG_\w+)", text, re.M)
        self.assertEqual(enum(fake), enum(real))
        self.assertEqual(enum(real)[0], "ML_REG_UNKNOWN")
        self.assertIn("ML_REG_UNKNOWN = 0,", real)
        for field in ("microlink_config_t config;", "EventGroupHandle_t events;", "uint32_t vpn_ip;",
                      "ml_derp_region_t derp_regions[ML_MAX_DERP_REGIONS];", "uint8_t derp_region_count;",
                      "uint16_t derp_home_region;", "volatile uint8_t muse_reg;", "uint16_t region_id;",
                      "char code[8];", "microlink_state_t state;", "ml_peer_t peers[ML_MAX_PEERS];",
                      "int wg_peer_index;", "volatile bool muse_prio_known;", "volatile uint16_t muse_prio_region;",
                      "volatile uint16_t muse_derp_region;"):
            with self.subTest(field=field):
                self.assertIn(field, real)
        setter = "void muse_ml_set_priority(microlink_t *ml, uint32_t ip, const char *name);"
        self.assertIn(setter, real)
        self.assertIn(setter, fake)
        # The fake's peer table is as big as the Tailscale build's.
        self.assertIn("#define ML_MAX_PEERS            CONFIG_ML_MAX_PEERS\n", real)
        self.assertIn(f"#define ML_MAX_PEERS {FRAGMENT_KEYS['CONFIG_ML_MAX_PEERS']} ", fake)


class HandshakeTimestamps(unittest.TestCase):
    """The vendored wireguard-lwip's timestamps with Muse's floor (wireguard-platform-esp32.c), on the host
    against a fake clock (tests/wg_time_harness.c)."""

    @classmethod
    def setUpClass(cls):
        cc = compiler()
        cls.tmp = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.tmp.name) / "wg_time_harness"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Dgettimeofday=fake_gettimeofday",
                        f"-I{HERE / 'muse_ts_fakes'}", f"-I{WG}", str(HERE / "wg_time_harness.c"),
                        str(WG / "wireguard-platform-esp32.c"), "-o", str(cls.binary)],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case: int) -> None:
        run = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr)

    def test_without_a_clock_or_a_floor_its_the_uptime(self):
        self.run_case(0)

    def test_the_floor_holds_after_a_restart_without_a_clock(self):
        self.run_case(1)

    def test_a_clock_stepped_back_never_takes_them_back(self):
        self.run_case(2)


class RouteGuard(unittest.TestCase):
    """lwIP's route guard for the tailnet (components/muse_ts/lwip/muse_ts_lwip_hooks.c), built as it's built
    into lwIP and asked as lwIP's ip4.c asks, against a fake netif list (tests/muse_ts_lwip_harness.c)."""

    @classmethod
    def setUpClass(cls):
        cc = compiler()
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        cls.binary = tmp / "muse_ts_lwip_harness"
        # wg_init_interface()'s numbering of its netif, from the vendored source, for case 7.
        init = function_body((ML / "src" / "ml_wg_mgr.c").read_text(), "static esp_err_t wg_init_interface(microlink_t *ml) {")
        numbering = re.search(r"\n(    netif->num = 0;\n    for \(struct netif \*n = netif_list; n != NULL;\) \{\n.*?\n    \}\n)",
                              init, re.S)
        assert numbering, "wg_init_interface() doesn't number its netif"
        (tmp / "wg_number.h").write_text(f"static void wg_number(struct netif *netif)\n{{\n{numbering.group(1)}}}\n")
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                        '-DESP_IDF_LWIP_HOOK_FILENAME="muse_ts_lwip_hooks.h"',
                        "-DLWIP_HOOK_IP4_ROUTE_SRC=ip4_route_src_hook",   # as lwipopts.h sets it
                        f"-I{HERE / 'muse_ts_fakes'}", f"-I{TS / 'lwip'}", f"-I{tmp}", str(HERE / "muse_ts_lwip_harness.c"),
                        str(TS / "lwip" / "muse_ts_lwip_hooks.c"), "-o", str(cls.binary)],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case: int) -> None:
        run = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr)

    def test_without_the_tunnel_the_tailnet_goes_nowhere(self):
        self.run_case(0)

    def test_with_the_tunnel_the_tailnet_goes_through_it(self):
        self.run_case(1)

    def test_a_tunnel_netif_that_isnt_up_carries_nothing(self):
        self.run_case(2)

    def test_a_network_on_100_64_10_gets_no_tailnet_packets(self):
        self.run_case(3)

    def test_the_tunnels_name_is_what_so_bindtodevice_takes(self):
        self.run_case(4)

    def test_aborting_takes_every_connection_to_that_address_and_nothing_else(self):
        self.run_case(5)

    def test_without_a_session_that_can_run_the_tailnet_is_routed_normally(self):
        self.run_case(6)

    def test_microlinks_netif_has_a_number_of_its_own_so_a_bound_socket_never_finds_another(self):
        self.run_case(7)


# Home Assistant's port (components/muse_home/port/ha_port.c) in the Tailscale build, with src/ha.c, in the
# world tests/test_muse_home.py builds for it (its fake headers, NVS, queue, tasks, store and log), and here a
# fake muse_ts, a WebSocket client and a probe transport that serve three endpoints: the LAN address, Home
# Assistant's tailnet address (placeholders) and Home Assistant Cloud.
HA_TAILNET_TESTS = r"""
#define TAILNET "http://100.101.102.103:8123"
#define TAILNET_HOST "100.101.102.103"
#define TAILNET_WS "ws://100.101.102.103:8123/api/websocket"
#define OTHER_TAILNET "http://100.64.0.1:8123"
#define OTHER_HOST "100.64.0.1"
#define LOCAL_WS "ws://" LOCAL_HOST ":8123/api/websocket"

/* ---- muse_ts, as Home Assistant's port sees it ---- */
#include "ts_config.h"
bool muse_ts_url_in_tailnet(const char *url) { return ts_url_in_tailnet(url); }
static char ts_endpoint[48];   /* muse_ts_ha_tailnet_url(): "" none */
static bool ts_up;             /* the tunnel to it: muse_ts_ha_url() answers ts_endpoint */
static char ts_tunnel[48];     /* or this, the address the tunnel reaches, when it isn't ts_endpoint */
static char ts_ifname[8] = "wg3";
static int ts_aborts, ts_starts;
static char ts_aborted[48];
static void (*ts_listener)(void *arg);
static void *ts_listener_arg;
bool muse_ts_ha_tailnet_url(char *out, size_t len) {
    if (!ts_endpoint[0]) return false;
    snprintf(out, len, "%s", ts_endpoint);
    return true;
}
bool muse_ts_ha_url(char *out, size_t len) {
    const char *url = ts_tunnel[0] ? ts_tunnel : ts_endpoint;
    if (!ts_up || !url[0]) return false;
    snprintf(out, len, "%s", url);
    return true;
}
bool muse_ts_tunnel_ifname(char *out, size_t len) {
    if (!ts_up) return false;
    snprintf(out, len, "%s", ts_ifname);
    return true;
}
void muse_ts_set_ha_listener(void (*fn)(void *arg), void *arg) { ts_listener = fn; ts_listener_arg = arg; }
void muse_ts_start(void) { ts_starts++; }
/* muse_ts's task: the tunnel or the endpoint changed, and its listener runs there. */
static void ts_change(bool up, const char *endpoint) {
    ts_up = up;
    if (endpoint) snprintf(ts_endpoint, sizeof(ts_endpoint), "%s", endpoint);
    if (ts_listener) ts_listener(ts_listener_arg);
}

/* ---- the queue's front: where the listener puts a tunnel's change ---- */
BaseType_t xQueueSendToFront(QueueHandle_t q, const void *item, TickType_t wait) {
    assert(wait == 0);   /* never blocks muse_ts's task */
    if (q->count == q->len) return pdFALSE;
    q->head = (q->head + q->len - 1) % q->len;
    memcpy(q->buf + q->head * q->size, item, q->size);
    q->count++;
    return pdTRUE;
}
static int queued_kind(unsigned i) {   /* the kind of the i-th event in the queue */
    ev_t ev;
    memcpy(&ev, s_q->buf + (s_q->head + i) % s_q->len * s_q->size, sizeof(ev));
    return ev.kind;
}

/* ---- the WebSocket client, and Home Assistant behind it at three endpoints ---- */
enum { EP_L, EP_T, EP_R };
struct fake_ws { char uri[256], ifname[8]; bool started, aborted; esp_event_handler_t handler; };
static struct fake_ws *ws_cur;
static int ws_made, ws_destroyed, opens[3], tailnet_leaks, stops_before_abort;
static bool ep_up[3], connect_due, hold_connect[3];
static struct { char text[1024]; uint32_t gen; } outbox[64];
static int out_n, auths[3];
static int endpoint_of(const char *uri) {   /* the tailnet: Home Assistant's address there, or another it moved to */
    return strstr(uri, TAILNET_HOST) || strstr(uri, OTHER_HOST) ? EP_T : strstr(uri, REMOTE_HOST) ? EP_R : EP_L;
}
esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t *config) {
    assert(!ws_cur);   /* never two clients */
    struct fake_ws *c = calloc(1, sizeof(*c));
    snprintf(c->uri, sizeof(c->uri), "%s", config->uri);
    if (config->if_name) snprintf(c->ifname, sizeof(c->ifname), "%s", config->if_name->ifr_name);
    ws_made++;
    return ws_cur = c;
}
esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t client) {
    assert(client == ws_cur && !client->started);
    free(client);
    ws_cur = NULL;
    ws_destroyed++;
    return ESP_OK;
}
esp_err_t esp_websocket_client_set_uri(esp_websocket_client_handle_t client, const char *uri) {
    (void)client; (void)uri;
    abort();
}
esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t client, esp_websocket_event_id_t event,
                                        esp_event_handler_t handler, void *arg) {
    (void)event; (void)arg;
    client->handler = handler;
    return ESP_OK;
}
esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t client) {
    assert(client == ws_cur && !client->started);
    client->started = true;
    client->aborted = false;
    connect_due = true;
    return ESP_OK;
}
esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t client) {
    assert(client == ws_cur);
    if (client->started && endpoint_of(client->uri) == EP_T && !ts_up && !client->aborted) stops_before_abort++;
    client->started = false;
    return ESP_OK;
}
int esp_websocket_client_send_text(esp_websocket_client_handle_t client, const char *data, int len,
                                   TickType_t timeout) {
    (void)timeout;
    assert(client == ws_cur && client->started && len < 1024 && out_n < 64);
    if (endpoint_of(client->uri) == EP_T && (!ts_up || client->aborted)) tailnet_leaks++;   /* sent without the tunnel */
    memcpy(outbox[out_n].text, data, (size_t)len);
    outbox[out_n].text[len] = '\0';
    outbox[out_n++].gen = s_gen;
    if (strstr(data, "\"type\":\"auth\"")) auths[endpoint_of(client->uri)]++;
    return len;
}
int muse_ts_abort(const char *url) {
    ts_aborts++;
    snprintf(ts_aborted, sizeof(ts_aborted), "%s", url);
    if (ws_cur && ws_cur->started && endpoint_of(ws_cur->uri) == EP_T) ws_cur->aborted = true;   /* an RST */
    return 1;
}
static void deliver(int id, const char *text) {
    esp_websocket_event_data_t d = { 0 };
    if (text) {
        d.data_ptr = text;
        d.data_len = d.payload_len = (int)strlen(text);
        d.op_code = 1;
        d.fin = true;
    }
    ws_cur->handler(NULL, "WEBSOCKET_EVENTS", id, &d);
}
/* Home Assistant's answer: a house with one area and nothing to show. */
static void answer(const char *msg) {
    char reply[256];
    const char *p = strstr(msg, "\"id\":");
    unsigned id = p ? (unsigned)strtoul(p + 5, NULL, 10) : 0;
    if (strstr(msg, "\"type\":\"auth\"")) {
        snprintf(reply, sizeof(reply), "{\"type\":\"auth_ok\",\"ha_version\":\"2026.10.2\"}");
    } else if (strstr(msg, "\"type\":\"get_config\"")) {
        snprintf(reply, sizeof(reply), "{\"id\":%u,\"type\":\"result\",\"success\":true,"
                 "\"result\":{\"state\":\"RUNNING\",\"unit_system\":{\"temperature\":\"C\"}}}", id);
    } else if (strstr(msg, "\"type\":\"config/area_registry/list\"")) {
        snprintf(reply, sizeof(reply), "{\"id\":%u,\"type\":\"result\",\"success\":true,"
                 "\"result\":[{\"area_id\":\"reception\",\"name\":\"Reception\",\"floor_id\":null}]}", id);
    } else if (strstr(msg, "\"type\":\"config/entity_registry/list_for_display\"")) {
        snprintf(reply, sizeof(reply), "{\"id\":%u,\"type\":\"result\",\"success\":true,"
                 "\"result\":{\"entities\":[]}}", id);
    } else if (strstr(msg, "\"type\":\"ping\"")) {
        snprintf(reply, sizeof(reply), "{\"id\":%u,\"type\":\"pong\"}", id);
    } else {
        snprintf(reply, sizeof(reply), "{\"id\":%u,\"type\":\"result\",\"success\":true,\"result\":[]}", id);
    }
    deliver(WEBSOCKET_EVENT_DATA, reply);
}
/* The HA task's passes until its queue is empty, each as ha_task() makes it: the tunnel checked before the
 * event, the event, the probe collected, the tunnel checked again. */
static void passes(void) {
    ev_t ev;
    while (xQueueReceive(s_q, &ev, 0) == pdTRUE) {
        tailnet_check();
        handle(&ev);
        probe_collect();
        tailnet_check();
    }
}
/* What the client's task and Home Assistant do next, then the HA task, until nothing's left. */
static void pump(void) {
    for (int round = 0; round < 1000; round++) {
        bool busy = false;
        if (ws_cur && ws_cur->started && ws_cur->aborted) {   /* the RST reaches the client's task */
            ws_cur->started = false;
            deliver(WEBSOCKET_EVENT_DISCONNECTED, NULL);
            busy = true;
        }
        if (connect_due && ws_cur && ws_cur->started && !hold_connect[endpoint_of(ws_cur->uri)]) {
            connect_due = false;
            busy = true;
            int ep = endpoint_of(ws_cur->uri);
            opens[ep]++;
            if (ep == EP_T && !ws_cur->ifname[0]) tailnet_leaks++;   /* unbound: the default route would take it */
            if (ep != EP_T && ws_cur->ifname[0]) tailnet_leaks++;    /* another endpoint bound to the tunnel */
            bool bound_up = ep != EP_T || (ts_up && !strcmp(ws_cur->ifname, ts_ifname));
            if (ep_up[ep] && bound_up) {
                deliver(WEBSOCKET_EVENT_CONNECTED, NULL);
                deliver(WEBSOCKET_EVENT_DATA, HELLO);
            } else {
                ws_cur->started = false;   /* refused: the client's task ends */
                deliver(WEBSOCKET_EVENT_DISCONNECTED, NULL);
            }
        }
        if (s_q->count) {
            passes();
            busy = true;
        }
        for (int i = 0; i < out_n; i++) {
            if (outbox[i].gen == s_gen && ws_cur && ws_cur->started && !ws_cur->aborted) answer(outbox[i].text);
            busy = true;
        }
        out_n = 0;
        if (!busy) return;
    }
    abort();
}
/* The HA task's loop, on a virtual clock. */
static void run_for(uint32_t ms) {
    for (uint32_t t = 0; t < ms; t += HA_TICK_MS) {
        fake_us += HA_TICK_MS * 1000;
        pump();
        if (probe_fn && !hold_probe) run_probe();
        probe_collect();
        tailnet_check();
        ha_tick();
        pump();
    }
}

/* ---- the probe's transport: an endpoint answers while it's up (the tailnet only bound to its tunnel) ---- */
struct fake_transport { struct fake_transport *parent; char ifname[8]; ws_transport_opcodes_t opcode; bool up; };
static int transports, transports_freed, probes_to[3];
static char probe_ifname[8];
esp_transport_handle_t esp_transport_tcp_init(void) { transports++; return calloc(1, sizeof(struct fake_transport)); }
esp_transport_handle_t esp_transport_ssl_init(void) { return esp_transport_tcp_init(); }
void esp_transport_ssl_crt_bundle_attach(esp_transport_handle_t t, esp_err_t (*crt_bundle_attach)(void *conf)) {
    (void)t; (void)crt_bundle_attach;
}
void esp_transport_tcp_set_interface_name(esp_transport_handle_t t, struct ifreq *if_name) {
    snprintf(t->ifname, sizeof(t->ifname), "%s", if_name->ifr_name);
}
esp_transport_handle_t esp_transport_ws_init(esp_transport_handle_t parent) {
    esp_transport_handle_t t = esp_transport_tcp_init();
    t->parent = parent;
    return t;
}
void esp_transport_ws_set_path(esp_transport_handle_t t, const char *path) { (void)t; (void)path; }
int esp_transport_connect(esp_transport_handle_t t, const char *host, int port, int timeout_ms) {
    (void)port; (void)timeout_ms;
    int ep = endpoint_of(host);
    probes_to[ep]++;
    snprintf(probe_ifname, sizeof(probe_ifname), "%s", t->parent->ifname);
    if (ep == EP_T && !t->parent->ifname[0]) tailnet_leaks++;   /* unbound: the default route would take it */
    t->up = ep_up[ep] && (ep != EP_T || (ts_up && !strcmp(t->parent->ifname, ts_ifname)));
    return t->up ? 0 : -1;
}
int esp_transport_read(esp_transport_handle_t t, char *buffer, int len, int timeout_ms) {
    (void)timeout_ms;
    int n = (int)strlen(HELLO) < len ? (int)strlen(HELLO) : len;
    memcpy(buffer, HELLO, (size_t)n);
    t->opcode = WS_TRANSPORT_OPCODES_TEXT;
    return n;
}
ws_transport_opcodes_t esp_transport_ws_get_read_opcode(esp_transport_handle_t t) { return t->opcode; }
int esp_transport_ws_send_raw(esp_transport_handle_t t, ws_transport_opcodes_t opcode, const char *b, int len,
                              int timeout_ms) {
    (void)t; (void)opcode; (void)b; (void)len; (void)timeout_ms;
    return 0;
}
int esp_transport_close(esp_transport_handle_t t) { (void)t; return 0; }
esp_err_t esp_transport_destroy(esp_transport_handle_t t) { free(t); transports_freed++; return ESP_OK; }

/* ---- the cases ---- */
static int times_seen(const char *text) {
    int n = 0;
    for (const char *p = strstr(logs, text); p; p = strstr(p + 1, text)) n++;
    return n;
}
/* Home Assistant ends the connection in use (it restarts, or its address stops answering). */
static void dropped(void) {
    assert(ws_cur && ws_cur->started);
    ws_cur->started = false;
    deliver(WEBSOCKET_EVENT_DISCONNECTED, NULL);
}
static const char *status(void) {
    static char json[384];
    muse_home_ha_status_json(json, sizeof(json), true);
    return json;
}
static void start(const char *remote, const char *endpoint, bool up) {
    nvs_put("ha_url", LOCAL);
    nvs_put("ha_token", TOKEN);
    nvs_put("ha_url_remote", remote ? remote : "");   /* none: not even the seed */
    snprintf(ts_endpoint, sizeof(ts_endpoint), "%s", endpoint ? endpoint : "");
    ts_up = up;
    ha_port_start();
    assert(ts_starts == 1 && ts_listener);   /* Tailscale starts first */
    apply_settings();                         /* what the HA task does first */
}
static void online_on_the_tailnet(void) {
    start(NULL, TAILNET, true);
    ep_up[EP_T] = true;
    net_up();
    run_for(10000);
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_TAILNET && opens[EP_L] == 2 && opens[EP_T] == 1);
}

/* 0: url_tailnet is muse_ts's endpoint, set after every ha_init with the tunnel's state: nothing goes there while
 * the tunnel is down; it coming up gets the panel there, the client bound to the tunnel's netif. */
static void endpoint_and_tunnel(void) {
    start(NULL, TAILNET, false);
    assert(ha_has_tailnet() && !strcmp(s_tailnet, TAILNET) && !strcmp(s_tailnet_ws, TAILNET_WS) && !s_tailnet_up);
    assert(store_via == MODEL_VIA_LOCAL && hosts_quiet());   /* its address is private: no host in the log */
    ep_up[EP_T] = true;
    net_up();
    run_for(30000);
    assert(opens[EP_L] >= 3 && opens[EP_T] == 0 && !probes_started && ha_status() == HA_OFFLINE);
    ts_change(true, NULL);
    assert(s_q->count == 1 && queued_kind(0) == EV_TAILNET);
    run_for(15000);
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_TAILNET && opens[EP_T] == 1 && s_tailnet_up);
    assert(!strcmp(ws_cur->ifname, "wg3") && store_via == MODEL_VIA_TAILNET && strstr(status(), "\"via\":\"tailnet\""));
    assert(seen("auth ok (HA 2026.10.2) via tailnet") && auths[EP_T] == 1);
    ha_stop();
    apply_settings();   /* every ha_init: the tunnel's state at once, not at its next change */
    assert(s_tailnet_up && !ts_aborts);
}

/* 1: the tunnel going down while online there: its event ahead of the socket data already queued; the connection
 * aborted (an RST) before ha.c closes it, nothing sent after, the next attempt elsewhere. */
static void tunnel_down_aborts(void) {
    start(REMOTE, TAILNET, true);
    ep_up[EP_T] = ep_up[EP_R] = true;
    net_up();
    run_for(10000);
    assert(ha_endpoint() == HA_EP_TAILNET && ha_status() == HA_ONLINE);
    uint32_t gen = s_gen;
    deliver(WEBSOCKET_EVENT_DATA, "{\"id\":1,\"type\":\"event\"}");   /* queued, not yet handled */
    ts_change(false, NULL);
    assert(s_q->count == 2 && queued_kind(0) == EV_TAILNET);
    int sent = out_n;
    pump();
    assert(ts_aborts == 1 && !strcmp(ts_aborted, TAILNET) && !stops_before_abort && !s_tailnet_up);
    for (int i = sent; i < out_n; i++) assert(outbox[i].gen != gen);
    run_for(10000);
    assert(ha_endpoint() == HA_EP_REMOTE && ha_status() == HA_ONLINE && opens[EP_T] == 1 && !tailnet_leaks);
    assert(seen("the tailnet is down"));
}

/* 2: a down event the queue had no room for: logged, and the HA task's next pass finds the tunnel down anyway. */
static void lost_down_event(void) {
    online_on_the_tailnet();
    unsigned len = s_q->len;
    s_q->len = s_q->count;   /* full */
    ts_change(true, NULL);   /* an up lost: nothing to say */
    assert(!seen("tailnet down event not queued"));
    ts_change(false, NULL);
    s_q->len = len;
    assert(seen("tailnet down event not queued") && s_tailnet_up);
    run_for(HA_TICK_MS);
    assert(!s_tailnet_up && ts_aborts == 1 && ha_endpoint() != HA_EP_TAILNET && !tailnet_leaks);
}

/* 3: the tunnel gone with no event at all, an open and HA's auth_required queued: the pass checks the tunnel
 * before the event, so the token never goes. */
static void checked_before_each_event(void) {
    start(NULL, TAILNET, true);
    ep_up[EP_T] = true;
    hold_connect[EP_T] = true;
    net_up();
    run_for(5000);   /* local refused twice: the tailnet next, its connection held */
    assert(ha_endpoint() == HA_EP_TAILNET);
    for (int t = 0; !(ws_cur && ws_cur->started && endpoint_of(ws_cur->uri) == EP_T) && t < 20000; t += HA_TICK_MS) {
        run_for(HA_TICK_MS);
    }
    assert(ws_cur && ws_cur->started && endpoint_of(ws_cur->uri) == EP_T && !strcmp(ws_cur->ifname, "wg3"));
    deliver(WEBSOCKET_EVENT_CONNECTED, NULL);
    deliver(WEBSOCKET_EVENT_DATA, HELLO);
    ts_up = false;   /* no listener call */
    passes();
    assert(!auths[EP_T] && !s_tailnet_up && ts_aborts == 1 && !tailnet_leaks);
    hold_connect[EP_T] = false;
}

/* 4: a new endpoint (another ts.ha, or the address its name resolves to) with no connection in use: ha.c starts
 * over with it at once, local first; before the panel has an address, without a word. None: no tailnet. */
static void endpoint_changes(void) {
    start(NULL, TAILNET, false);
    ts_change(false, OTHER_TAILNET);
    pump();
    assert(!strcmp(s_tailnet, OTHER_TAILNET) && !seen("tailnet address changed"));
    net_up();
    pump();   /* local refused: offline until the next attempt */
    assert(ha_status() == HA_OFFLINE && opens[EP_L] == 1);
    ts_change(true, TAILNET);
    pump();
    assert(seen("Home Assistant's tailnet address changed: starting over") && !strcmp(s_tailnet, TAILNET));
    assert(s_tailnet_up && opens[EP_L] == 2 && ha_status() == HA_OFFLINE && !seen("taken when"));
    ts_change(true, "");
    pump();
    assert(!ha_has_tailnet() && !s_tailnet[0] && !s_tailnet_up && store_via == MODEL_VIA_NONE);
    assert(times_seen("starting over") == 2 && opens[EP_L] == 3);
}

/* 5: the probe: bound to the tunnel's netif on the tailnet, refused without the tunnel, aborted when it goes. */
static void probe_bound_and_aborted(void) {
    start(REMOTE, TAILNET, false);
    assert(ws_probe(NULL, TAILNET_WS) < 0 && !probes_started);
    ts_up = true;
    tailnet_check();
    assert(ws_probe(NULL, TAILNET_WS) == 0 && !strcmp(s_probe.ifname, "wg3") && probes_started == 1);
    assert(probe_stack == 6144 && probe_caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));   /* WireGuard runs on it */
    ep_up[EP_T] = true;
    run_probe();
    assert(probes_to[EP_T] == 1 && !strcmp(probe_ifname, "wg3") && s_probe.answered);
    probe_collect();
    assert(ws_probe(NULL, LOCAL_WS) == 0 && !s_probe.ifname[0] && probe_stack == 4096);   /* the LAN's isn't bound */
    run_probe();
    assert(!strcmp(probe_ifname, ""));
    probe_collect();
    assert(ws_probe(NULL, TAILNET_WS) == 0);   /* in flight when the tunnel goes */
    ts_change(false, NULL);
    pump();
    assert(ts_aborts == 1 && !strcmp(ts_aborted, TAILNET));
    run_probe();
    probe_collect();
    assert(probes_deleted == 3 && !tailnet_leaks);
}

/* 6: the transport's own check: no tailnet open without the tunnel (and the line says just that); the client
 * bound to the tunnel's netif, a new one for a new netif; a close while the tunnel is down aborts. */
static void open_needs_the_tunnel(void) {
    start(NULL, TAILNET, false);
    assert(ws_open(NULL, TAILNET_WS) < 0 && !ws_made);
    assert(seen("not connecting to the tailnet: its tunnel is down") && !seen("reachable only while"));
    ts_up = true;
    tailnet_check();
    assert(ws_open(NULL, TAILNET_WS) == 0 && ws_made == 1 && !strcmp(ws_cur->ifname, "wg3"));
    ws_close(NULL);
    snprintf(ts_ifname, sizeof(ts_ifname), "wg4");   /* the next session's netif */
    assert(ws_open(NULL, TAILNET_WS) == 0 && ws_made == 2 && !strcmp(ws_cur->ifname, "wg4"));
    ws_close(NULL);
    assert(ws_open(NULL, LOCAL_WS) == 0 && ws_made == 3 && !ws_cur->ifname[0]);
    ws_close(NULL);
    assert(!ts_aborts);   /* the tunnel up as far as ha.c knows: closed as ever */
    s_tailnet_up = false;
    ws_close(NULL);
    assert(ts_aborts == 1 && !strcmp(ts_aborted, TAILNET));
}

/* 7: no ts.ha: no tailnet, no fallback named, the tunnel's events change nothing. */
static void no_endpoint(void) {
    start(NULL, NULL, true);
    assert(!ha_has_tailnet() && !s_tailnet[0] && !s_tailnet_up && store_via == MODEL_VIA_NONE && !hosts_quiet());
    ep_up[EP_L] = true;
    net_up();
    run_for(5000);
    ts_change(false, NULL);
    ts_change(true, NULL);
    run_for(5000);
    assert(ha_status() == HA_ONLINE && opens[EP_L] == 1 && !opens[EP_T] && !ts_aborts && !seen("tailnet"));
}

/* 8: the tunnel up, but to another address than url_tailnet (a name resolving elsewhere, before ha.c starts over
 * with it): down for ha.c's endpoint. */
static void tunnel_elsewhere(void) {
    snprintf(ts_tunnel, sizeof(ts_tunnel), "%s", OTHER_TAILNET);
    start(NULL, TAILNET, true);
    assert(ha_has_tailnet() && !s_tailnet_up);
    ts_tunnel[0] = '\0';
    tailnet_check();
    assert(s_tailnet_up);
}

/* 9: ha.url never takes a tailnet address, which is ts.ha's: whenever no session can run, the default route would
 * carry the token there in clear. One stored before this rule, or a seed, is ignored and said so, never the address. */
static void url_refuses_the_tailnet(void) {
    char res[48];   /* muse_ble.c's room for it */
    static const char *const tailnet[] = {
        TAILNET, "ws://100.64.0.1/api/websocket", "http://user@100.64.1.2:8123", "http://1681915905:8123",
        "http://0x64.0x65.0x66.0x67:8123", "ws://[fd7a:115c:a1e0::1]:8123", "http://[::ffff:100.101.102.103]:8123",
    };
    for (size_t i = 0; i < sizeof(tailnet) / sizeof(tailnet[0]); i++) {
        assert(muse_home_command("ha.url", tailnet[i], res, sizeof(res)));
        assert(!strcmp(res, "error: a tailnet address goes in ts.ha") && !nvs_value("ha_url"));
    }
    assert(muse_home_command("ha.url", "http://100.128.0.1:8123", res, sizeof(res)));
    assert(!strcmp(res, "ok: ha.connect applies it"));
    assert(muse_home_command("ha.url", LOCAL, res, sizeof(res)) && !strcmp(nvs_value("ha_url"), LOCAL));
    nvs_put("ha_url", TAILNET);
    nvs_put("ha_token", TOKEN);
    ts_up = true;
    ha_port_start();
    apply_settings();
    assert(!ha_port_configured() && seen("ha_url is a tailnet address: ignored (ts.ha takes it)"));
    assert(!strstr(status(), TAILNET_HOST));
    ep_up[EP_L] = ep_up[EP_T] = true;
    net_up();
    run_for(5000);
    assert(!opens[EP_T] && !opens[EP_L] && !probes_to[EP_T]);
}

/* 10: online on local when a ts.ha name first resolves, as on every boot a few seconds in, or resolves elsewhere:
 * that connection stays, nothing goes to the tailnet meanwhile (ha.c keeps its endpoint: none yet), and once it has
 * ended ha.c starts over with the last one, local first, the tailnet in the order. */
static void endpoint_waits_for_local(void) {
    start(NULL, NULL, false);   /* a name not resolved yet */
    ep_up[EP_L] = ep_up[EP_T] = true;
    net_up();
    run_for(5000);
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_LOCAL && opens[EP_L] == 1);
    uint32_t gen = s_gen;
    struct fake_ws *client = ws_cur;
    ts_change(true, TAILNET);   /* the netmap names it, and the tunnel reaches it */
    run_for(10000);
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_LOCAL && s_gen == gen && ws_cur == client);
    assert(client->started && opens[EP_L] == 1 && !opens[EP_T] && !probes_to[EP_T] && !seen("starting over"));
    assert(!s_tailnet[0] && !ha_has_tailnet() && !s_tailnet_up && store_link == MODEL_LINK_ONLINE);
    assert(times_seen("Home Assistant's tailnet address changed: taken when the local connection ends") == 1);
    ts_change(true, OTHER_TAILNET);   /* and moves while it waits */
    run_for(5000);
    assert(s_gen == gen && client->started && times_seen("tailnet address changed") == 1 && !s_tailnet_up);
    dropped();
    ep_up[EP_L] = false;
    run_for(15000);
    assert(times_seen("Home Assistant's tailnet address changed: starting over") == 1);
    assert(!strcmp(s_tailnet, OTHER_TAILNET) && s_tailnet_up && strstr(ws_cur->uri, OTHER_HOST));
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_TAILNET && opens[EP_L] == 3 && opens[EP_T] == 1);
    assert(auths[EP_T] == 1 && !strcmp(ws_cur->ifname, "wg3") && store_via == MODEL_VIA_TAILNET);
}

/* 11: online on the tailnet when its address changes: that connection is the old address's, so ha.c starts over at
 * once, local first, then the new address; aborted when the tunnel has moved to the new one (it's down for the
 * old), closed as ever while the tunnel still reaches the old one. */
static void endpoint_changes_on_the_tailnet(void) {
    online_on_the_tailnet();
    ts_change(true, OTHER_TAILNET);
    pump();
    assert(seen("Home Assistant's tailnet address changed: starting over") && !seen("taken when"));
    assert(!strcmp(s_tailnet, OTHER_TAILNET) && ts_aborts == 1 && !strcmp(ts_aborted, TAILNET));
    run_for(10000);
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_TAILNET && strstr(ws_cur->uri, OTHER_HOST));
    assert(opens[EP_L] == 4 && opens[EP_T] == 2 && auths[EP_T] == 2);
    snprintf(ts_tunnel, sizeof(ts_tunnel), "%s", OTHER_TAILNET);   /* the tunnel still reaches the old address */
    ts_change(true, TAILNET);
    pump();
    assert(times_seen("starting over") == 2 && !seen("taken when") && ts_aborts == 1 && !s_tailnet_up);
    ts_tunnel[0] = '\0';
    ts_change(true, NULL);
    run_for(10000);
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_TAILNET && strstr(ws_cur->uri, TAILNET_HOST));
    assert(opens[EP_T] == 3 && auths[EP_T] == 3);
}

/* 12: online on the remote when a ts.ha name first resolves (away from home, a few seconds into the boot or later):
 * the tailnet comes before the remote, so ha.c starts over with it at once, closing the remote's connection, and the
 * panel gets there after local's two tries. */
static void endpoint_taken_on_the_remote(void) {
    start(REMOTE, NULL, false);
    ep_up[EP_T] = ep_up[EP_R] = true;
    net_up();
    run_for(10000);
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_REMOTE && opens[EP_L] == 2 && opens[EP_R] == 1);
    uint32_t gen = s_gen;
    ts_change(true, TAILNET);
    pump();
    assert(times_seen("Home Assistant's tailnet address changed: starting over") == 1 && !seen("taken when"));
    assert(!strcmp(s_tailnet, TAILNET) && ha_has_tailnet() && s_tailnet_up && s_gen != gen && opens[EP_L] == 3);
    run_for(10000);
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_TAILNET && opens[EP_L] == 4 && opens[EP_T] == 1);
    assert(opens[EP_R] == 1 && auths[EP_T] == 1 && !strcmp(ws_cur->ifname, "wg3") && store_via == MODEL_VIA_TAILNET);
}

/* 13: online on the remote when the name resolves before its tunnel is up: ha.c starts over with it all the same and
 * is back on the remote after local's tries (no tailnet while its tunnel is down); the tunnel coming up then brings
 * the fail-back's next round within a minute, local's probe and the tailnet's, and the panel switches to the tailnet
 * once quiet, with no second start-over. */
static void tailnet_found_by_a_probe_from_the_remote(void) {
    start(REMOTE, NULL, false);
    ep_up[EP_T] = ep_up[EP_R] = true;
    net_up();
    run_for(10000);
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_REMOTE && opens[EP_R] == 1);
    ts_change(false, TAILNET);   /* in the netmap, not one of WireGuard's peers yet */
    run_for(10000);
    assert(times_seen("Home Assistant's tailnet address changed: starting over") == 1 && !seen("taken when"));
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_REMOTE && opens[EP_L] == 4 && opens[EP_R] == 2);
    assert(!strcmp(s_tailnet, TAILNET) && ha_has_tailnet() && !s_tailnet_up && !opens[EP_T] && !probes_to[EP_T]);
    ts_change(true, NULL);
    run_for(80000);
    assert(probes_to[EP_L] == 1 && probes_to[EP_T] == 1 && seen("the tailnet answers: switching to it"));
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_TAILNET && opens[EP_T] == 1 && auths[EP_T] == 1);
    assert(times_seen("starting over") == 1 && opens[EP_R] == 2 && !strcmp(ws_cur->ifname, "wg3"));
}

/* 14: an attempt under way on the remote when the name resolves: ha.c starts over at once, that attempt closed, and
 * the tailnet is tried after local, before the remote. */
static void endpoint_taken_connecting_on_the_remote(void) {
    start(REMOTE, NULL, false);
    ep_up[EP_T] = ep_up[EP_R] = true;
    hold_connect[EP_R] = true;
    net_up();
    for (int t = 0; !(ws_cur && ws_cur->started && endpoint_of(ws_cur->uri) == EP_R) && t < 20000; t += HA_TICK_MS) {
        run_for(HA_TICK_MS);
    }
    assert(ha_status() == HA_CONNECTING && ha_endpoint() == HA_EP_REMOTE && opens[EP_L] == 2);
    ts_change(true, TAILNET);
    pump();
    assert(times_seen("Home Assistant's tailnet address changed: starting over") == 1 && !seen("taken when"));
    assert(endpoint_of(ws_cur->uri) == EP_L && opens[EP_L] == 3 && ha_status() == HA_OFFLINE);
    run_for(10000);
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_TAILNET && opens[EP_L] == 4 && opens[EP_T] == 1);
    assert(!opens[EP_R] && !auths[EP_R] && store_via == MODEL_VIA_TAILNET);
}

/* 15: offline, the next attempt the remote's, when the name resolves: ha.c starts over at once (as it always did with
 * no connection in use), and the tailnet is tried after local, before the remote. */
static void endpoint_taken_offline_before_the_remote(void) {
    start(REMOTE, NULL, false);
    ep_up[EP_T] = true;   /* the remote down too */
    net_up();
    for (int t = 0; !(ha_status() == HA_OFFLINE && ha_endpoint() == HA_EP_REMOTE) && t < 20000; t += HA_TICK_MS) {
        run_for(HA_TICK_MS);
    }
    assert(ha_status() == HA_OFFLINE && ha_endpoint() == HA_EP_REMOTE && opens[EP_L] == 2 && !opens[EP_R]);
    ts_change(true, TAILNET);
    pump();
    assert(times_seen("Home Assistant's tailnet address changed: starting over") == 1 && opens[EP_L] == 3);
    run_for(10000);
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_TAILNET && opens[EP_L] == 4 && opens[EP_T] == 1);
    assert(!opens[EP_R] && store_via == MODEL_VIA_TAILNET);
}

/* 16: an attempt under way on local when the name resolves waits too (at home it gets the panel online there), and
 * once it has failed (away from home) ha.c starts over with the address at once: local first, then the tailnet. */
static void endpoint_waits_for_an_attempt_on_local(void) {
    start(REMOTE, NULL, false);
    ep_up[EP_T] = ep_up[EP_R] = true;
    hold_connect[EP_L] = true;
    net_up();
    pump();
    assert(ha_status() == HA_CONNECTING && ha_endpoint() == HA_EP_LOCAL && ws_cur->started);
    ts_change(true, TAILNET);
    run_for(5000);
    assert(ha_status() == HA_CONNECTING && ha_endpoint() == HA_EP_LOCAL && !s_tailnet[0] && !seen("starting over"));
    assert(times_seen("Home Assistant's tailnet address changed: taken when the local connection ends") == 1);
    hold_connect[EP_L] = false;   /* refused */
    run_for(10000);
    assert(times_seen("Home Assistant's tailnet address changed: starting over") == 1 && !strcmp(s_tailnet, TAILNET));
    assert(ha_status() == HA_ONLINE && ha_endpoint() == HA_EP_TAILNET && opens[EP_L] == 3 && opens[EP_T] == 1);
    assert(!opens[EP_R] && auths[EP_T] == 1);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: endpoint_and_tunnel(); break;
    case 1: tunnel_down_aborts(); break;
    case 2: lost_down_event(); break;
    case 3: checked_before_each_event(); break;
    case 4: endpoint_changes(); break;
    case 5: probe_bound_and_aborted(); break;
    case 6: open_needs_the_tunnel(); break;
    case 7: no_endpoint(); break;
    case 8: tunnel_elsewhere(); break;
    case 9: url_refuses_the_tailnet(); break;
    case 10: endpoint_waits_for_local(); break;
    case 11: endpoint_changes_on_the_tailnet(); break;
    case 12: endpoint_taken_on_the_remote(); break;
    case 13: tailnet_found_by_a_probe_from_the_remote(); break;
    case 14: endpoint_taken_connecting_on_the_remote(); break;
    case 15: endpoint_taken_offline_before_the_remote(); break;
    case 16: endpoint_waits_for_an_attempt_on_local(); break;
    default: return 2;
    }
    assert(!leaks && !tailnet_leaks && !strstr(logs, TAILNET_HOST) && !strstr(logs, OTHER_HOST));
    return 0;
}
"""


# muse_ble.c whole, in the Tailscale build, in test_muse_home.py's world for it (BLE_COMMAND_TESTS up to its
# main(): its stubs and checks, and the dispatchers its SetupCommandLog links), with muse_ts's names for what
# run_command() calls on ts_config.c and a store in memory, and these cases.
BLE_TS_CASES = r"""
#include "ts_config.h"
#if !CONFIG_MUSE_HOME_TAILSCALE
#error "the Tailscale build's run_command()"
#endif

#define ELSEWHERE TS_ANSWER_KEY_ELSEWHERE
#define UNKNOWN_TS "error: unknown ts command"
#define TS_HA "100.101.102.103"

/* muse_ts's settings (NVS namespace "ts"): a few strings and bytes in memory. */
static struct {
    char key[16], str[TS_AUTHKEY_MAX];
    uint8_t u8;
    bool used, is_str;
} ts_nvs[8];
static int ts_writes;
static int ts_find(const char *key) {
    for (int i = 0; i < 8; i++) {
        if (ts_nvs[i].used && !strcmp(ts_nvs[i].key, key)) return i;
    }
    return -1;
}
static int ts_take(const char *key) {
    int i = ts_find(key);
    for (int j = 0; i < 0 && j < 8; j++) {
        if (!ts_nvs[j].used) i = j;
    }
    assert(i >= 0);
    ts_nvs[i].used = true;
    snprintf(ts_nvs[i].key, sizeof(ts_nvs[i].key), "%s", key);
    ts_writes++;
    return i;
}
static int ts_get_str(void *ctx, const char *key, char *out, size_t len) {
    (void)ctx;
    int i = ts_find(key);
    if (i < 0) return 1;
    if (!ts_nvs[i].is_str || strlen(ts_nvs[i].str) >= len) return -1;
    strcpy(out, ts_nvs[i].str);
    return 0;
}
static int ts_set_str(void *ctx, const char *key, const char *value) {
    (void)ctx;
    int i = ts_take(key);
    ts_nvs[i].is_str = true;
    snprintf(ts_nvs[i].str, sizeof(ts_nvs[i].str), "%s", value);
    return 0;
}
static int ts_get_u8(void *ctx, const char *key, uint8_t *out) {
    (void)ctx;
    int i = ts_find(key);
    if (i < 0) return 1;
    if (ts_nvs[i].is_str) return -1;
    *out = ts_nvs[i].u8;
    return 0;
}
static int ts_set_u8(void *ctx, const char *key, uint8_t value) {
    (void)ctx;
    int i = ts_take(key);
    ts_nvs[i].is_str = false;
    ts_nvs[i].u8 = value;
    return 0;
}
static int ts_erase_all(void *ctx) {
    (void)ctx;
    memset(ts_nvs, 0, sizeof(ts_nvs));
    ts_writes++;
    return 0;
}
static const ts_store_t ts_store = { ts_get_str, ts_set_str, ts_get_u8, ts_set_u8, ts_erase_all, NULL };

/* muse_ts.c's names for what run_command() calls, on ts_config.c as there; ts.status says ts_status_text. */
static const char *ts_status_text = "off";
static int ts_status_fake(void *ctx, char *out, size_t len) {
    (void)ctx;
    return snprintf(out, len, "%s", ts_status_text);
}
bool muse_ts_command(const char *cmd, const char *value, char *res, size_t len) {
    static const ts_hooks_t hooks = { .status = ts_status_fake };
    return ts_command(&ts_store, &hooks, cmd, value, res, len);
}
const char *muse_ts_misplaced_key(const char *cmd, const char *value) {
    return ts_misplaced_key(cmd, value) ? TS_ANSWER_KEY_ELSEWHERE : NULL;
}

/* A setting as saved ("": none). */
static const char *ts_saved(const char *key) {
    int i = ts_find(key);
    return i >= 0 && ts_nvs[i].is_str ? ts_nvs[i].str : "";
}

/* Home Assistant's tailnet address in none of the log, the result kept, its notification and STATUS. */
static void no_address(const char *what) {
    char status[512];
    muse_ble_status_json(status, sizeof(status));
    if (strstr(logs, "100.101") || strstr(s_last, "100.101") || strstr(notified, "100.101") ||
        strstr(status, "100.101")) {
        printf("%s showed the address: log \"%s\", kept \"%s\"\n", what, logs, s_last);
        abort();
    }
}

/* 0: each ts.* command by its name and with ts_config.c's own answer: ts.name's value logged as an allowlisted
 * command's is, ts.authkey's key and ts.ha's address never, nor a value given to a command that takes none. */
static void ts_commands(void) {
    expect("ts.authkey=" TSKEY, "cmd ts.authkey -> ok: saved", "ts.authkey: ok: saved");
    assert(!strcmp(ts_saved(TS_KEY_AUTHKEY), TSKEY));
    expect("ts.authkey=", "cmd ts.authkey -> ok: cleared", "ts.authkey: ok: cleared");
    assert(!ts_saved(TS_KEY_AUTHKEY)[0]);
    static const char *const addresses[] = {
        TS_HA, "http://" TS_HA ":8123", "ws://" TS_HA ":8124/", "homeassistant", "ha.tailnet-abc.ts.net",
    };
    for (size_t i = 0; i < sizeof(addresses) / sizeof(addresses[0]); i++) {
        char line[96];
        snprintf(line, sizeof(line), "ts.ha=%s", addresses[i]);
        expect(line, "cmd ts.ha -> ok: saved", "ts.ha: ok: saved");
        no_address(line);
    }
    assert(ts_saved(TS_KEY_HA)[0]);
    expect("ts.ha=" TS_HA ":0", "cmd ts.ha -> error: bad port", "ts.ha: error: bad port");
    expect("ts.ha=100.63.0.1", "cmd ts.ha -> error: not a tailnet address (100.64/10)",
           "ts.ha: error: not a tailnet address (100.64/10)");
    expect("ts.ha=", "cmd ts.ha -> ok: none", "ts.ha: ok: none");
    assert(!ts_saved(TS_KEY_HA)[0]);
    expect("ts.name=kitchen", "cmd ts.name=kitchen -> ok", "ts.name: ok");
    expect("ts.name=Kitchen-Panel-2", "cmd ts.name=Kitchen-Panel-2 -> ok", "ts.name: ok");
    assert(!strcmp(ts_saved(TS_KEY_NAME), "kitchen-panel-2"));
    /* Nothing like a secret: the name is logged, shown and sent to the control server. Hyphens join words. */
    expect("ts.name=" BARE, "cmd ts.name -> error: looks like a secret", "ts.name: error: looks like a secret");
    assert(!strcmp(ts_saved(TS_KEY_NAME), "kitchen-panel-2"));
    expect("ts.name=living-room-panel-by-the-front-door-downstairs", "cmd ts.name -> ok", "ts.name: ok");
    assert(!strcmp(ts_saved(TS_KEY_NAME), "living-room-panel-by-the-front-door-downstairs"));
    expect("ts.name=kitchen panel", "cmd ts.name -> error: letters, digits and '-' only",
           "ts.name: error: letters, digits and '-' only");
    expect("ts.name=", "cmd ts.name= -> ok", "ts.name: ok");
    expect("ts.down", "cmd ts.down -> ok", "ts.down: ok");
    expect("ts.up", "cmd ts.up -> ok", "ts.up: ok");
    expect("ts.up=" PASS, "cmd ts.up -> ok", "ts.up: ok");
    expect("ts.status", "cmd ts.status -> off", "ts.status: off");
    /* The panel's own tailnet address, masked as the log masks any. */
    ts_status_text = "connected " TS_HA " dbi 3 peers";
    expect("ts.status", "cmd ts.status -> connected 100.x.y.z dbi 3 peers", "ts.status: connected 100.x.y.z dbi 3 peers");
    no_address("ts.status");
    ts_status_text = "off";
    expect("ts.forget", "cmd ts.forget -> ok: leaving the tailnet", "ts.forget: ok: leaving the tailnet");
    expect("ts.forget=" PASS, "cmd ts.forget -> ok: leaving the tailnet", "ts.forget: ok: leaving the tailnet");
    /* Any other spelling: the command it starts with, else its namespace, else "?". */
    expect("ts.ha " TS_HA, "cmd ts.ha -> " UNKNOWN_TS, "ts.ha: " UNKNOWN_TS);
    expect("ts.ha:" TS_HA, "cmd ts.ha -> " UNKNOWN_TS, "ts.ha: " UNKNOWN_TS);
    expect(" ts.ha=" TS_HA, "cmd ts.ha -> " UNKNOWN, "ts.ha: " UNKNOWN);
    expect("TS.HA=" TS_HA, "cmd ? -> " UNKNOWN, "?: " UNKNOWN);
    expect("ts.hA=" TS_HA, "cmd ts. -> " UNKNOWN_TS, "ts.: " UNKNOWN_TS);
    expect("ts.namex=kitchen", "cmd ts.name -> " UNKNOWN_TS, "ts.name: " UNKNOWN_TS);
    expect("ts.bogus=" TS_HA, "cmd ts. -> " UNKNOWN_TS, "ts.: " UNKNOWN_TS);
    no_address("ts.ha's other spellings");
}

/* 1: an auth key under any command but ts.authkey, in its name or its value, or under none: refused before any command
 * runs, nothing saved, and shown by no more than the name the line starts with. */
static void misplaced_keys(void) {
    static const char *const commands[] = {
        "ts.ha", "ts.name", "ts.up", "ts.down", "ts.status", "ts.forget", "wifi.ssid", "wifi.pass", "wifi.forget",
        "hatch.host", "hatch.vm", "hatch.token", "hatch.token+", "ha.url", "ha.room", "ha.token", "ha.remote",
        "ha.req", "home.tz", "volume",
    };
    static const char *const forms[] = { "%s=" TSKEY, "%s=my " TSKEY " key", "%s=http://" TSKEY ":8123", "%s " TSKEY };
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        for (size_t j = 0; j < sizeof(forms) / sizeof(forms[0]); j++) {
            char line[160], log_line[96], kept[96], ssid[sizeof(s_pending_ssid)], pass[sizeof(s_pending_pass)];
            snprintf(line, sizeof(line), forms[j], commands[i]);
            snprintf(log_line, sizeof(log_line), "cmd %s -> " ELSEWHERE, commands[i]);
            snprintf(kept, sizeof(kept), "%s: " ELSEWHERE, commands[i]);
            snprintf(ssid, sizeof(ssid), "%s", s_pending_ssid);
            snprintf(pass, sizeof(pass), "%s", s_pending_pass);
            int writes = ts_writes;
            expect(line, log_line, kept);
            assert(!strcmp(ssid, s_pending_ssid) && !strcmp(pass, s_pending_pass) && ts_writes == writes);
        }
    }
    static const char *const elsewhere[][2] = {
        { "ts.authkey " TSKEY, "ts.authkey" }, { "ts.authkey:" TSKEY, "ts.authkey" }, { "TS.AUTHKEY=" TSKEY, "?" },
        { "ts.authKey=" TSKEY, "ts." }, { "ts.auth=" TSKEY, "ts." }, { TSKEY, "?" }, { " " TSKEY, "?" },
        { ">" TSKEY "=x", "?" }, { "chat=" TSKEY, "?" }, { "face=hi " TSKEY, "?" },
    };
    for (size_t i = 0; i < sizeof(elsewhere) / sizeof(elsewhere[0]); i++) {
        char log_line[96], kept[96];
        snprintf(log_line, sizeof(log_line), "cmd %s -> " ELSEWHERE, elsewhere[i][1]);
        snprintf(kept, sizeof(kept), "%s: " ELSEWHERE, elsewhere[i][1]);
        int writes = ts_writes;
        expect(elsewhere[i][0], log_line, kept);
        assert(ts_writes == writes);
    }
    assert(!ts_saved(TS_KEY_AUTHKEY)[0] && !ts_saved(TS_KEY_HA)[0] && !ts_saved(TS_KEY_NAME)[0]);
    expect("ts.authkey=" TSKEY, "cmd ts.authkey -> ok: saved", "ts.authkey: ok: saved");   /* its own place */
    assert(!strcmp(ts_saved(TS_KEY_AUTHKEY), TSKEY));
}

/* 2: the serial console's lines and BLE writes take the same path: a key saved under ts.authkey and refused under
 * any other command, the line wiped either way, and Home Assistant's address nowhere. */
static void ts_lines(void) {
    serial(">ts.authkey=" TSKEY "\r>ts.ha=" TS_HA "\r>ts.name=kitchen\r>wifi.ssid=" TSKEY "\r");
    assert(strstr(logs, "muse_ble: cmd ts.authkey -> ok: saved\n"));
    assert(strstr(logs, "muse_ble: cmd ts.ha -> ok: saved\n"));
    assert(strstr(logs, "muse_ble: cmd ts.name=kitchen -> ok\n"));
    assert(strstr(logs, "muse_ble: cmd wifi.ssid -> " ELSEWHERE "\n") && strcmp(s_pending_ssid, TSKEY));
    nothing_left("serial lines");
    no_address("serial lines");
    const char *w = "ts.ha=" TS_HA "\r\n";
    assert(write_cmd(w, strlen(w)) == 0 && !strcmp(logged(), "cmd ts.ha -> ok: saved"));
    assert(!strcmp(notified, "ts.ha: ok: saved"));
    no_address("a write");
    w = "hatch.token=" TSKEY;
    assert(write_cmd(w, strlen(w)) == 0 && !strcmp(logged(), "cmd hatch.token -> " ELSEWHERE));
    w = "ts.authkey=" TSKEY "\nts.ha=" TS_HA;
    assert(write_cmd(w, strlen(w)) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(!strcmp(logged(), "cmd refused: more than one line") && !notified[0]);
    no_address("two lines");
}

/* 3: wifi.ssid and wifi.forget refuse a network name holding one of this build's ts.* commands too, as any command's
 * (muse_ble.c's ssid_error()), and show Home Assistant's address after one nowhere. */
static void ts_ssid_lines(void) {
    static const char *const commands[] = {
        "Home ts.ha=" TS_HA, "Home ts.ha " TS_HA, "Home ts.up", "Home TS.Forget", "Home;ts.name=kitchen",
        "Home ts.status", "Home ts.down=1",
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        ssid_case(commands[i], SSID_COMMAND);
    }
    no_address("a network name holding ts.ha");
    ssid_case("ts.net", NULL);
    ssid_case("Home ts", NULL);
    /* A ts.* command's name inside a word is a name's own ("Pets.Hall": ts.ha); followed by '=' it's a command and
     * its value, which a saved network's name holding is forgotten at boot (muse_ble_ssid_holds_setting()). */
    static const char *const names[] = {
        "Pets.Hall", "Guests.Hallway", "Roberts.Upstairs", "Watts.Downstairs", "Parents.Up",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        ssid_case(names[i], NULL);
        assert(!muse_ble_ssid_holds_setting(names[i]));
    }
    ssid_case("Pets.ha=1", SSID_COMMAND);
    assert(muse_ble_ssid_holds_setting("Pets.ha=1") && muse_ble_ssid_holds_setting("Home ts.ha=" TS_HA));
    assert(muse_ble_ssid_holds_setting("Home;ts.name=kitchen") && !muse_ble_ssid_holds_setting("Home ts.up"));
}

int main(int argc, char **argv) {
    assert(argc == 2);
    unsetenv("TZ");
    s_status_handle = 7;
    connect();
    encrypt(0, true);
    subscribe(1, s_status_handle, 1);
    switch (atoi(argv[1])) {
    case 0: ts_commands(); break;
    case 1: misplaced_keys(); break;
    case 2: ts_lines(); break;
    case 3: ts_ssid_lines(); break;
    /* The stock build's own lines, which the Tailscale build leaves as they are. */
    case 4: value_lines(); break;
    case 5: sdk_token_lines(); break;
    case 6: ble_writes(); break;
    case 7: notifications(); break;
    case 8: ssid_lines(); break;
    default: return 2;
    }
    return 0;
}
"""


class HomeAssistantTailnet(unittest.TestCase):
    """ha_port.c's tailnet endpoint (HA_SPEC 3.7, 4.2) in the Tailscale build, with src/ha.c, against a fake
    muse_ts: url_tailnet from muse_ts after every ha_init with the tunnel's state, the tunnel's events to the front
    of the HA task's queue and its state checked on every pass, the tailnet's client and probe bound to the
    tunnel's netif and aborted when it goes, a new endpoint taken by starting over, at once but while a connection
    or an attempt on local lasts, and never the address in the log (HA_TAILNET_TESTS)."""

    @classmethod
    def setUpClass(cls):
        sys.path.insert(0, str(HERE))
        import test_muse_home as home
        parser = Path(os.environ.get("IDF_PATH", "/nonexistent")) / "components/http_parser"
        if not (home.JSON / "cJSON.c").exists() or not (parser / "http_parser.c").exists():
            raise unittest.SkipTest("needs cJSON's sources (configuring a build fetches them) and IDF_PATH's "
                                    "http_parser")
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        headers = dict(home.PORT_FAKE_HEADERS)
        headers["sdkconfig.h"] += "#define CONFIG_MUSE_HOME_TAILSCALE 1\n"
        client = headers["esp_websocket_client.h"]
        field = "    esp_err_t (*crt_bundle_attach)(void *conf);\n} esp_websocket_client_config_t;"
        assert client.count(field) == 1
        headers["esp_websocket_client.h"] = client.replace(
            field, "    esp_err_t (*crt_bundle_attach)(void *conf);\n    struct ifreq *if_name;\n} esp_websocket_client_config_t;")
        headers["esp_transport_tcp.h"] = ("#pragma once\n#include \"esp_transport.h\"\n#define IFNAMSIZ 6\n"
                                          "struct ifreq { char ifr_name[IFNAMSIZ]; };\n"
                                          "void esp_transport_tcp_set_interface_name(esp_transport_handle_t t, "
                                          "struct ifreq *if_name);\n")
        headers["freertos/queue.h"] += "BaseType_t xQueueSendToFront(QueueHandle_t q, const void *item, TickType_t wait);\n"
        fakes = tmp / "fakes"
        for name, text in headers.items():
            (fakes / name).parent.mkdir(parents=True, exist_ok=True)
            (fakes / name).write_text(text)
        world = home.HA_PORT_TESTS[:home.HA_PORT_TESTS.index("/* ---- the WebSocket client, and Home Assistant behind it")]
        objects = []
        for source, flags in ((home.JSON / "cJSON.c", ["-DCJSON_NESTING_LIMIT=16"]),
                              (parser / "http_parser.c", [f"-I{parser}"])):
            objects.append(tmp / f"{source.stem}.o")
            subprocess.run([*compiler(), "-std=gnu11", "-w", *flags, "-c", str(source), "-o", str(objects[-1])],
                           check=True, capture_output=True)
        # src/ha.c is the simulator's, which builds without -Wextra's unused-parameter warning; the world's
        # helpers the home pages' cases use and these don't are unused here.
        includes = [fakes, HOME / "include", HOME, HOME / "src", HOME / "port", TS / "include", TS, parser, home.JSON]
        cls.binary = home.build(tmp, "ha_tailnet_test",
                                [world + HA_TAILNET_TESTS, HOME / "src/ha.c", HOME / "muse_home_redact.c",
                                 TS / "ts_config.c", *objects], includes,
                                extra=["-Wno-unused-parameter", "-Wno-unused-function"])

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case: int) -> None:
        run = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr[-3000:])

    def test_url_tailnet_comes_from_muse_ts_with_the_tunnels_state_after_every_init(self):
        self.run_case(0)

    def test_the_tunnel_going_down_jumps_the_queue_and_aborts_the_connection_first(self):
        self.run_case(1)

    def test_a_lost_down_event_is_logged_and_the_next_pass_finds_it(self):
        self.run_case(2)

    def test_each_event_waits_for_the_tunnels_state_so_the_token_never_goes(self):
        self.run_case(3)

    def test_a_new_endpoint_starts_ha_over_at_once_with_no_connection_in_use(self):
        self.run_case(4)

    def test_the_probe_is_bound_refused_without_the_tunnel_and_aborted(self):
        self.run_case(5)

    def test_the_transport_opens_the_tailnet_only_through_the_tunnel(self):
        self.run_case(6)

    def test_without_ts_ha_nothing_changes(self):
        self.run_case(7)

    def test_a_tunnel_to_another_address_is_down_for_url_tailnet(self):
        self.run_case(8)

    def test_ha_url_refuses_a_tailnet_address_and_ignores_one_kept(self):
        self.run_case(9)

    def test_a_local_connection_stays_and_a_new_endpoint_waits_for_it_to_end(self):
        self.run_case(10)

    def test_a_connection_on_the_old_tailnet_address_starts_over_at_once(self):
        self.run_case(11)

    def test_on_the_remote_a_new_endpoint_starts_ha_over_at_once_and_the_tailnet_comes_first(self):
        self.run_case(12)

    def test_a_tailnet_whose_tunnel_comes_up_later_is_found_by_the_probes_from_the_remote(self):
        self.run_case(13)

    def test_an_attempt_on_the_remote_gives_way_to_a_new_endpoint_tried_before_it(self):
        self.run_case(14)

    def test_offline_before_the_remote_a_new_endpoint_is_tried_before_it(self):
        self.run_case(15)

    def test_an_attempt_on_local_keeps_a_new_endpoint_waiting_until_it_fails(self):
        self.run_case(16)

    def test_the_ha_task_checks_the_tunnel_around_each_event(self):
        port = (HOME / "port" / "ha_port.c").read_text()
        loop = re.search(r"^static void ha_task\(void \*arg\)\n\{\n(.*?)^\}$", port, re.M | re.S).group(1)
        self.assertIn("pdTRUE) {\n#if CONFIG_MUSE_HOME_TAILSCALE\n            tailnet_check();", loop)
        self.assertRegex(loop, r"handle\(&ev\);\n        \}\n        probe_collect\(\);\n#if CONFIG_MUSE_HOME_TAILSCALE\n"
                               r"        tailnet_check\(\);")
        listener = function_body(port, "static void on_tailnet(void *arg)\n")
        self.assertIn("xQueueSendToFront(s_q, &ev, 0)", listener)
        self.assertIn('ESP_LOGE(TAG, "tailnet down event not queued");', listener)
        self.assertNotRegex(port, r"tailnet_kick|muse_ts_url_allowed")
        # Tailscale starts first: nothing in Home Assistant's start keeps it from starting.
        self.assertRegex(port, r"void ha_port_start\(void\)\n\{\n#if CONFIG_MUSE_HOME_TAILSCALE\n(?:    /\*[^\n]*\n)?"
                               r"    muse_ts_set_ha_listener\(on_tailnet, NULL\);\n    muse_ts_start\(\);\n#endif\n")


class SetupCommandLog(unittest.TestCase):
    """muse_ble.c's run_command() in the Tailscale build, whole (BLE_TS_CASES): the home pages' command log with
    the ts.* commands in its lists, each shown by its name and only ts.name's value logged, never the auth key or
    Home Assistant's tailnet address; a key under any other command, or none, refused before any command runs and
    never shown; the stock build's lines as they are."""

    @classmethod
    def setUpClass(cls):
        sys.path.insert(0, str(HERE))
        import test_muse_home as home
        parser = Path(os.environ.get("IDF_PATH", "/nonexistent")) / "components/http_parser"
        if not (home.JSON / "cJSON.c").exists() or not (parser / "http_parser.c").exists():
            raise unittest.SkipTest("needs cJSON's sources (configuring a build fetches them) and IDF_PATH's "
                                    "http_parser")
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        cc = compiler()
        flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                 "-include", str(HERE / "host_compat.h")]

        def headers(name, files):
            for header, text in files.items():
                (tmp / name / header).parent.mkdir(parents=True, exist_ok=True)
                (tmp / name / header).write_text(text)
            return tmp / name

        def compile_c(name, source, includes, extra=()):
            if isinstance(source, str):
                (tmp / f"{name}.c").write_text(source)
                source = tmp / f"{name}.c"
            subprocess.run([*cc, *extra, *(f"-I{d}" for d in includes), "-c", str(source), "-o",
                            str(tmp / f"{name}.o")], check=True, capture_output=True)
            return tmp / f"{name}.o"

        # The dispatchers as test_muse_home.py's SetupCommandLog links them (the stock build's port/ha_port.c: the
        # Tailscale build's ha.url refusal is HomeAssistantTailnet's), and ts_config.c behind muse_ts's names.
        port = [headers("port", home.PORT_FAKE_HEADERS), HOME / "include", HOME, HOME / "src", HOME / "port", parser,
                home.JSON]
        unused = ["-Wno-unused-function", "-Wno-unused-variable", "-Wno-unused-parameter"]
        objects = [
            compile_c("ha_port_fakes", home.HA_PORT_FAKES, port, [*flags, *unused]),
            compile_c("ha", HOME / "src/ha.c", port, [*flags, "-Wno-unused-parameter"]),
            compile_c("cjson", home.JSON / "cJSON.c", [], ["-std=gnu11", "-w", "-DCJSON_NESTING_LIMIT=16"]),
            compile_c("http_parser", parser / "http_parser.c", [parser], ["-std=gnu11", "-w"]),
            compile_c("clock", home.CLOCK_COMMAND_ONLY,
                      [headers("clock", home.CLOCK_FAKE_HEADERS), HOME / "include", HOME], flags),
            compile_c("redact", HOME / "muse_home_redact.c", [HOME / "include"], flags),
            compile_c("ts_config", TS / "ts_config.c", [TS], flags),
        ]
        ble = dict(home.BLE_FAKE_HEADERS)
        ble["sdkconfig.h"] += "#define CONFIG_MUSE_HOME_TAILSCALE 1\n"
        sdk = re.search(r'^#define COMMAND ("[^"]*")$', (ROOT / "main/sdk_token_console.c").read_text(), re.M)
        read_line = re.search(r"^static bool read_line\(char \*buf, size_t cap\)\n\{\n.*?^\}\n",
                              (MUSE / "muse_input.c").read_text(), re.M | re.S)
        world = home.BLE_COMMAND_TESTS[:home.BLE_COMMAND_TESTS.index("int main(int argc, char **argv) {")]
        source = (world + BLE_TS_CASES).replace("@SDK_TOKEN_COMMAND@", sdk.group(1))
        source = source.replace("@READ_LINE@", read_line.group(0))
        # The stock build's cases these don't run are unused here.
        cls.binary = home.build(tmp, "ble_ts_commands", [source, *objects],
                                [headers("ble", ble), MUSE, HOME / "include", TS / "include", TS],
                                extra=["-Wno-unused-function"])

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case: int) -> None:
        ran = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(ran.returncode, 0, ran.stdout[-3000:] + ran.stderr[-3000:])

    def test_each_ts_command_shows_its_name_and_only_ts_name_its_value(self):
        self.run_case(0)

    def test_a_key_under_any_other_command_is_refused_and_never_shown(self):
        self.run_case(1)

    def test_serial_lines_and_ble_writes_take_the_same_path(self):
        self.run_case(2)

    def test_a_network_name_holding_a_ts_command_is_refused(self):
        self.run_case(3)

    def test_the_stock_builds_lines_are_as_they_are_there(self):
        for case in (4, 5, 6, 7, 8):
            with self.subTest(case=case):
                self.run_case(case)

    def test_every_ts_command_is_listed_and_only_ts_name_logs_a_value(self):
        # The lists as each build compiles them: the Tailscale build's name every command ts_command() takes, so
        # none shows as its namespace alone, and log a value only for ts.name; the stock build's are the home
        # pages' own, ts.authkey alone among them.
        sys.path.insert(0, str(HERE))
        import test_muse_home as home
        ble = (MUSE / "muse_ble.c").read_text()
        taken = {f"ts.{name}" for name in re.findall(r'!strcmp\(c, "([^"]+)"\)',
                                                     function_body((TS / "ts_config.c").read_text(), "bool ts_command("))}
        self.assertEqual(taken, {"ts.authkey", "ts.ha", "ts.name", "ts.up", "ts.down", "ts.status", "ts.forget"})

        def lists(on):
            source = home.unifdef(ble, "CONFIG_MUSE_HOME_TAILSCALE", on)
            found = {}
            for name in ("VALUE_LOGGED", "COMMANDS", "NAMESPACES", "NAMES"):
                array = re.search(rf"^static const char \*const {name}\[\] = \{{(.*?)\}};", source, re.M | re.S)
                self.assertIsNotNone(array, name)
                found[name] = set(re.findall(r'"([^"]+)"', array.group(1)))
            return found

        on, off = lists(1), lists(0)
        self.assertLessEqual(taken, on["COMMANDS"])
        self.assertEqual(on["VALUE_LOGGED"] & taken, {"ts.name"})
        self.assertEqual({name for name in off["COMMANDS"] | off["VALUE_LOGGED"] if name.startswith("ts.")},
                         {"ts.authkey"})
        self.assertEqual(on["COMMANDS"] - off["COMMANDS"], taken - {"ts.authkey"})
        self.assertEqual(on["VALUE_LOGGED"] - off["VALUE_LOGGED"], {"ts.name"})
        self.assertEqual((on["NAMESPACES"], on["NAMES"]), (off["NAMESPACES"], off["NAMES"]))


# RFC 7541 Appendix B: the digits' Huffman codes.
HUFFMAN_DIGITS = {"0": "00000", "1": "00001", "2": "00010", "3": "011001", "4": "011010", "5": "011011",
                  "6": "011100", "7": "011101", "8": "011110", "9": "011111"}


def huffman(digits: str) -> bytes:
    bits = "".join(HUFFMAN_DIGITS[c] for c in digits)
    bits += "1" * (-len(bits) % 8)   # padding: the start of EOS
    return bytes(int(bits[i:i + 8], 2) for i in range(0, len(bits), 8))


def literal_status(status: str, first: int = 0x48, coded: bool | None = None) -> bytes:
    """:status as Go's hpack encoder writes one that isn't in the static table: a literal with :status's
    name (index 8, with incremental indexing unless first says otherwise), its value Huffman-coded when
    that's shorter, or as coded says."""
    code = huffman(status)
    if coded is None:
        coded = len(code) < len(status)
    value = bytes([0x80 | len(code)]) + code if coded else bytes([len(status)]) + status.encode()
    return bytes([first]) + value


class RegisterStatus(unittest.TestCase):
    """The RegisterResponse's :status (a Muse patch in the vendored ml_coord.c): muse_h2_status() lifted out
    as it is (tests/ml_h2_status_harness.c) and given header blocks HPACK-encoded here."""

    @classmethod
    def setUpClass(cls):
        cc = compiler()
        cls.tmp = tempfile.TemporaryDirectory()
        coord = (ML / "src" / "ml_coord.c").read_text()
        lifted = function_body(coord, "static int muse_hpack_int(") + function_body(coord, "static int muse_h2_status(")
        (Path(cls.tmp.name) / "ml_h2_status.inc").write_text(lifted)
        cls.binary = Path(cls.tmp.name) / "ml_h2_status_harness"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", '-DML_H2_STATUS_SRC="ml_h2_status.inc"',
                        f"-I{cls.tmp.name}", str(HERE / "ml_h2_status_harness.c"), "-o", str(cls.binary)],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def statuses(self, *blocks: bytes) -> list[int]:
        run = subprocess.run([str(self.binary), *(b.hex() for b in blocks)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr)
        return [int(line) for line in run.stdout.split()]

    def test_every_status_as_go_sends_it(self):
        codes = [str(s) for s in range(100, 600)]
        want = [int(c) for c in codes]
        self.assertEqual(self.statuses(*(literal_status(c) for c in codes)), want)
        for coded in (True, False):
            self.assertEqual(self.statuses(*(literal_status(c, coded=coded) for c in codes)), want)
        for first in (0x08, 0x18):   # without indexing, never indexed
            self.assertEqual(self.statuses(*(literal_status(c, first) for c in codes)), want)
        self.assertEqual(self.statuses(*(bytes([0x88 + i]) for i in range(7))), [200, 204, 206, 304, 400, 404, 500])
        # After dynamic table size updates (4096, 0), and whatever follows in the block.
        self.assertEqual(self.statuses(bytes([0x3F, 0xE1, 0x1F, 0x88]), bytes([0x20]) + literal_status("401"),
                                       literal_status("403") + bytes([0x5F, 0x10]) + b"application/json"),
                         [200, 401, 403])

    def test_what_isnt_a_status_is_not_known(self):
        blocks = [
            b"",
            bytes([0xBE]),                                          # the dynamic table
            bytes([0x87]),                                          # :scheme https
            bytes([0x8F]),                                          # accept-charset
            bytes([0x48]),                                          # cut off
            bytes([0x48, 0x03]) + b"40",
            bytes([0x48, 0x82, 0x68]),
            bytes([0x5F, 0x03]) + b"401",                           # content-type's name
            bytes([0x40, 0x07]) + b":status" + bytes([0x03]) + b"401",   # a new name: not read
            literal_status("40"),
            literal_status("4011"),
            bytes([0x48, 0x03]) + b"4a1",
            bytes([0x48, 0x82, 0x10, 0x02]),                        # "201" with a 0 in its padding
            bytes([0x48, 0x82]) + huffman("01"),
            bytes([0x48, 0x83]) + huffman("40") + b"\xff",          # a byte of padding too many
            bytes([0x3F]),                                          # a size update cut off
            bytes([0xFF] * 6),                                      # an index too big to read
        ]
        self.assertEqual(self.statuses(*blocks), [0] * len(blocks))


class DerpFollow(unittest.TestCase):
    """The priority peer and the home DERP region that follows it (Muse patches in the vendored ml_coord.c):
    muse_peer_named(), muse_derp_follow() and, with cJSON's sources, muse_node_id() and muse_prio_changes()
    lifted out as they are, with muse_derp_follow_t from microlink_internal.h (tests/ml_derp_follow_harness.c)."""

    @classmethod
    def setUpClass(cls):
        cc = compiler()
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        coord = (ML / "src" / "ml_coord.c").read_text()
        internal = (ML / "include" / "microlink_internal.h").read_text()
        lifted = (re.search(r"typedef struct \{[^}]*\} muse_derp_follow_t;\n", internal).group(0)
                  + "".join(f"{line}\n" for line in re.findall(r"^#define MUSE_DERP_\w+ .*$", coord, re.M))
                  + function_body(coord, "static bool muse_peer_named(")
                  + function_body(coord, "static uint16_t muse_derp_follow("))
        flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", f"-I{tmp}", '-DML_DERP_FOLLOW_SRC="ml_derp_follow.inc"']
        sources = [str(HERE / "ml_derp_follow_harness.c")]
        sys.path.insert(0, str(HERE))
        import test_muse_home as home
        cls.deltas = (home.JSON / "cJSON.c").exists()
        if cls.deltas:
            lifted += (function_body(coord, "static int64_t muse_node_id(")
                       + function_body(coord, "static void muse_prio_changes("))
            sources.append(str(tmp / "cJSON.o"))
            subprocess.run([*cc, "-std=gnu11", "-w", "-DCJSON_NESTING_LIMIT=16", "-c", str(home.JSON / "cJSON.c"),
                            "-o", sources[-1]], check=True, capture_output=True)
            flags += ["-DML_DERP_FOLLOW_CJSON", f"-I{home.JSON}"]
        (tmp / "ml_derp_follow.inc").write_text(lifted)
        cls.binary = tmp / "ml_derp_follow_harness"
        subprocess.run([*cc, *flags, *sources, "-o", str(cls.binary)], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case: int) -> None:
        run = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr)

    def test_a_name_is_a_peers_whole_magicdns_name_or_its_first_label(self):
        self.run_case(0)

    def test_the_home_follows_the_peers_region_and_holds_steady(self):
        self.run_case(1)

    def test_the_long_polls_deltas_name_the_peer_by_node_id(self):
        if not self.deltas:
            self.skipTest("needs cJSON's sources (configuring a build fetches them)")
        self.run_case(2)

    def test_the_harness_reads_microlinks_own_fields(self):
        internal = (ML / "include" / "microlink_internal.h").read_text()
        for field in ("volatile bool muse_prio_known;", "int64_t muse_prio_id;", "volatile uint16_t muse_prio_region;",
                      "muse_derp_follow_t muse_follow;"):
            with self.subTest(field=field):
                self.assertIn(field, internal)


class KconfigRules(unittest.TestCase):
    def setUp(self):
        self.kconfig = (TS / "Kconfig").read_text()

    def test_only_the_86_panel_has_the_menu(self):
        menu = self.kconfig[self.kconfig.index("menu "):]
        self.assertTrue(menu.split("\n", 2)[1].strip() == "depends on MUSE_BOARD_WAVESHARE_P4_86")
        self.assertEqual(self.kconfig.count("\nmenu "), 1)

    def test_off_by_default_and_selects_what_microlink_needs(self):
        block = kconfig_block(self.kconfig, "MUSE_HOME_TAILSCALE")
        self.assertIn("default n", block)
        self.assertIn("depends on MUSE_HOME_HA", block)   # ha_port_start() starts it
        selects = set(re.findall(r"^\s*select (\w+)", block, re.M))
        self.assertEqual(selects, {"MBEDTLS_CHACHA20_C", "MBEDTLS_CHACHAPOLY_C", "ESP_NETIF_BRIDGE_EN"})

    def test_seeds_default_empty_and_stay_out_of_tracked_overlays(self):
        for seed in SEEDS:
            block = kconfig_block(self.kconfig, seed)
            self.assertIn('default ""', block)
            self.assertIn("depends on MUSE_HOME_TAILSCALE", block)
        for overlay in (ROOT / "devices").glob("sdkconfig*"):
            text = overlay.read_text()
            for seed in SEEDS:
                self.assertNotIn(seed, text, overlay.name)
            self.assertNotIn("tskey-", text, overlay.name)
            self.assertNotIn("ML_TAILSCALE_AUTH_KEY", text, overlay.name)

    def test_the_fragment_holds_only_its_own_keys(self):
        values = {}
        for line in FRAGMENT.read_text().splitlines():
            if line.startswith("CONFIG_"):
                key, value = line.split("=", 1)
                values[key] = value
            else:
                self.assertTrue(line == "" or line.startswith("#"), line)
        self.assertEqual(values, FRAGMENT_KEYS)

    def test_board_sh_adds_the_fragment_for_the_86_panel_only(self):
        board_sh = (ROOT / "tools" / "muse" / "board.sh").read_text()
        block = re.search(r'if \[ -n "\$\{MUSE_TAILSCALE:-\}" \]; then\n(.*?)\nfi\n', board_sh, re.S)
        self.assertIsNotNone(block)
        self.assertIn('[ "$board" = p4-86 ] || {', block.group(1))
        self.assertIn('B=$B-tailscale; defaults="$defaults;devices/sdkconfig.muse-tailscale"', block.group(1))
        self.assertIn("log=/tmp/muse_build_$board${MUSE_TAILSCALE:+-tailscale}.log", board_sh)


class BuildRules(unittest.TestCase):
    def test_microlink_comes_only_with_the_86_panels_switch(self):
        manifest = (TS / "idf_component.yml").read_text()
        deps = re.findall(r'^  (\w+):\n    path: "([^"]+)"\n    rules:\n((?:      - if: .*\n)+)', manifest, re.M)
        self.assertEqual([d[0] for d in deps], ["microlink", "wireguard_lwip"])
        for name, path, rules in deps:
            with self.subTest(dependency=name):
                self.assertTrue((TS / path / "CMakeLists.txt").is_file(), path)
                self.assertTrue(str((TS / path).resolve()).startswith(str(VENDOR)), path)
                # Board first: MUSE_HOME_TAILSCALE exists only once it matched.
                self.assertEqual(re.findall(r'- if: "(.*)"', rules),
                                 ['$CONFIG{MUSE_BOARD_ID} == \\"waveshare_p4_86\\"',
                                  "$CONFIG{MUSE_HOME_TAILSCALE} == True"])

    def test_sources_build_only_with_the_switch(self):
        cmake = (TS / "CMakeLists.txt").read_text()
        self.assertRegex(cmake, r'if\(CONFIG_MUSE_HOME_TAILSCALE\)\n    list\(APPEND srcs "muse_ts.c" "ts_config.c"\)\nendif\(\)')
        self.assertRegex(cmake, r"idf_component_register\(\n    SRCS \$\{srcs\}\n")
        for owner in (MUSE, HOME):
            with self.subTest(component=owner.name):
                self.assertRegex((owner / "CMakeLists.txt").read_text(), r"\bmuse_ts\b")

    def test_every_tailscale_call_sits_inside_its_switch(self):
        for path in (MUSE / "muse_ble.c", MUSE / "muse_input.c", HOME / "port" / "ha_port.c"):
            with self.subTest(file=str(path.relative_to(ROOT))):
                source = path.read_text()
                self.assertIn("#if CONFIG_MUSE_HOME_TAILSCALE\n", source)
                rest = without_comments(outside_tailscale_blocks(source))
                # muse_ble.c's command log names ts.authkey and the ts. namespace in every build, so a line that
                # starts with either shows that name, whichever build reads it.
                rest = re.sub(r"static const char \*const (COMMANDS|NAMESPACES)\[\] = \{.*?\};", "", rest, flags=re.S)
                self.assertNotRegex(rest, r"muse_ts|EV_TAILNET|on_tailnet|\btailnet_|\bs_tailnet|ifname|if_name|ifreq|ts_res|"
                                          r"\"ts\.|ts\.authkey")

    def test_the_auth_key_is_never_echoed_and_its_buffers_are_wiped(self):
        # What's logged is the home pages' command log's, with the ts.* commands in its lists (SetupCommandLog runs
        # it); here, that a line holding a key is refused before any command runs, that the serial console hands it
        # to that path alone (face= and chat= say or send what they're given), and that both command buffers are
        # wiped whatever took them, a key's line too.
        ble = (MUSE / "muse_ble.c").read_text()
        run = function_body(ble, "static void run_command(char *cmd)\n")
        misplaced = re.search(r"#if CONFIG_MUSE_HOME_TAILSCALE\n    const char \*misplaced = muse_ts_misplaced_key\(cmd, v\);"
                              r"[^\n]*\n    if \(misplaced\) \{\n        res = misplaced;\n"
                              r"    \} else if \(!strcmp\(cmd, \"ts\.name\"\) && muse_home_name_looks_secret\(v\)\) \{\n"
                              r"        res = \"error: looks like a secret\";[^\n]*\n    \} else\n#endif\n", run)
        self.assertIsNotNone(misplaced)
        self.assertTrue(run[misplaced.end():].startswith('    if (!strcmp(cmd, "wifi.ssid")) {'))   # before every command
        self.assertLess(run.index("mbedtls_platform_zeroize(cmd, len);"), run.index("muse_state_poke();"))
        access = function_body(ble, "static int on_access(")
        self.assertRegex(access, r"run_command\(cmd\);\n            \} else \{\n[^}]*\n            \}\n        \}\n"
                                 r"        mbedtls_platform_zeroize\(cmd, CMD_MAX \+ 1\);[^\n]*\n        free\(cmd\);")
        serial = function_body((MUSE / "muse_input.c").read_text(), "static void serial_task(void *arg)\n")
        self.assertRegex(serial, r"#if CONFIG_MUSE_HOME_TAILSCALE\n            if \(line && muse_ts_holds_key\(line\)\) \{\n"
                                 r"                muse_ble_command\(line\);[^\n]*\n            \} else\n#endif\n"
                                 r"            if \(line && !console_command\(line, whole\)\) \{\n"
                                 r"                muse_ble_command\(line\);\n            \}\n"
                                 r"            if \(line\) \{\n                mbedtls_platform_zeroize\(line, SERIAL_LINE\);")

    def test_lwip_gets_the_tailnet_hooks_with_the_switch_alone(self):
        cmake = (TS / "CMakeLists.txt").read_text()
        block = cmake[cmake.index("if(CONFIG_MUSE_HOME_TAILSCALE AND NOT CMAKE_BUILD_EARLY_EXPANSION)"):]
        self.assertEqual(cmake.count("ESP_IDF_LWIP_HOOK_FILENAME"), 1)
        self.assertIn('target_compile_definitions(${lwip_lib} PRIVATE '
                      '"-DESP_IDF_LWIP_HOOK_FILENAME=\\"muse_ts_lwip_hooks.h\\"")', block)
        self.assertIn('target_include_directories(${lwip_lib} PRIVATE "${COMPONENT_DIR}/lwip")', block)
        self.assertIn('target_sources(${lwip_lib} PRIVATE "${COMPONENT_DIR}/lwip/muse_ts_lwip_hooks.c")', block)
        self.assertIn("message(FATAL_ERROR", block[:block.index("target_include_directories")])   # never without it
        hook = (TS / "lwip" / "muse_ts_lwip_hooks.h").read_text()
        self.assertIn("#define LWIP_HOOK_IP4_CANFORWARD(p, addr)", hook)
        # The route guard takes ESP-IDF's source routing hook's place in lwIP's own sources, and stops the
        # build if lwipopts.h ever stops setting it.
        self.assertRegex(hook, r"#ifdef ESP_IDF_LWIP_HOOK_FILENAME[^\n]*\n#ifndef LWIP_HOOK_IP4_ROUTE_SRC\n#error [^\n]*\n#endif\n"
                               r"(?:.*\n)*?#undef LWIP_HOOK_IP4_ROUTE_SRC\n#define LWIP_HOOK_IP4_ROUTE_SRC muse_ts_ip4_route_src\n#endif\n")
        idf = os.environ.get("IDF_PATH")
        if idf and Path(idf, "components/lwip/port/include/lwipopts.h").is_file():
            lwipopts = Path(idf, "components/lwip/port/include/lwipopts.h").read_text()
            self.assertRegex(lwipopts, r"\n#define LWIP_HOOK_IP4_ROUTE_SRC\s+ip4_route_src_hook\n")
        # Every build directory there is: lwIP's ip4.c has the hooks, and lwIP builds the guard, in the
        # Tailscale build alone.
        checked = 0
        for commands in ROOT.glob("build*/compile_commands.json"):
            config = commands.parent / "sdkconfig"
            if not config.is_file():
                continue
            entries = json.loads(commands.read_text())
            ip4 = [e for e in entries if e["file"].endswith("/core/ipv4/ip4.c")]
            if not ip4:
                continue
            checked += 1
            variant = "CONFIG_MUSE_HOME_TAILSCALE=y" in config.read_text()
            with self.subTest(build=commands.parent.name):
                command = ip4[0].get("command", " ".join(ip4[0].get("arguments", [])))
                self.assertEqual("ESP_IDF_LWIP_HOOK_FILENAME" in command, variant)
                guard = [e for e in entries if e["file"].endswith("/muse_ts/lwip/muse_ts_lwip_hooks.c")]
                self.assertEqual(len(guard), 1 if variant else 0)
                if guard:   # one of lwIP's own objects, so its ip4.c links against it
                    self.assertIn("__idf_lwip.dir", guard[0].get("output", "") + guard[0].get("command", ""))
        if not checked:
            self.skipTest("no build directory")

    def test_validate_config_refuses_what_microlink_cant_run_on(self):
        source = (ROOT / "cmake" / "validate_config.cmake").read_text()
        start = source.index("if(CONFIG_MUSE_HOME_TAILSCALE)")
        guard = source[start:]
        if shutil.which("cmake") is None:
            self.skipTest("cmake not available")
        good = {
            "CONFIG_MUSE_HOME_TAILSCALE": "y", "CONFIG_MUSE_HOME_HA": "y", "CONFIG_SPIRAM": "y",
            "CONFIG_LWIP_TCPIP_CORE_LOCKING": "y", "CONFIG_ESP_NETIF_BRIDGE_EN": "y",
            "CONFIG_MBEDTLS_CHACHA20_C": "y", "CONFIG_MBEDTLS_CHACHAPOLY_C": "y", "CONFIG_LWIP_MAX_SOCKETS": "16",
            "CONFIG_LWIP_TCPIP_TASK_STACK_SIZE": "4096",
        }
        fragment = "sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-tailscale"
        cases = [
            ({}, True),
            ({"SDKCONFIG_DEFAULTS": fragment}, True),
            ({"CONFIG_MUSE_HOME_TAILSCALE": ""}, True),
            # The variant's fragment, with the switch Kconfig dropped (another board, no Home Assistant).
            ({"CONFIG_MUSE_HOME_TAILSCALE": "", "SDKCONFIG_DEFAULTS": fragment}, False),
            ({"CONFIG_MUSE_HOME_TAILSCALE": "", "SDKCONFIG_DEFAULTS": "sdkconfig.defaults;devices/sdkconfig.muse"}, True),
            ({"CONFIG_SPIRAM": ""}, False),
            ({"CONFIG_LWIP_TCPIP_CORE_LOCKING": ""}, False),
            ({"CONFIG_ESP_NETIF_BRIDGE_EN": ""}, False),
            ({"CONFIG_ESP_NETIF_BRIDGE_EN": "", "CONFIG_LWIP_PPP_SUPPORT": "y"}, True),
            ({"CONFIG_MBEDTLS_CHACHAPOLY_C": ""}, False),
            ({"CONFIG_LWIP_MAX_SOCKETS": "10"}, False),
            # The stock stack, as turning the switch on in a build directory's own sdkconfig leaves it.
            ({"CONFIG_LWIP_TCPIP_TASK_STACK_SIZE": "3072"}, False),
            ({"CONFIG_LWIP_TCPIP_TASK_STACK_SIZE": "6144"}, True),
            ({"CONFIG_ML_ENABLE_CONFIG_HTTPD": "y"}, False),
            ({"CONFIG_ML_ENABLE_CELLULAR": "y"}, False),
            ({"CONFIG_ML_ZERO_COPY_WG": "y"}, False),
            ({"CONFIG_ML_TAILSCALE_AUTH_KEY": "tskey-auth-x"}, False),
            ({"CONFIG_ML_WIFI_PASSWORD": "pw"}, False),
        ]
        with tempfile.TemporaryDirectory() as tmp:
            script = Path(tmp) / "guard.cmake"
            for change, accepted in cases:
                with self.subTest(change=change):
                    values = {**good, **change}
                    lines = "".join(f'set({k} "{v}")\n' for k, v in values.items())
                    script.write_text(lines + "set(GADGET_CONFIG_REGEN_HINT x)\n" + guard)
                    ran = subprocess.run(["cmake", "-P", str(script)], capture_output=True, text=True)
                    self.assertEqual(ran.returncode == 0, accepted, ran.stderr)
                    if not accepted:
                        self.assertNotIn("tskey-auth-x", ran.stderr)   # the message never shows a value

    def test_other_builds_gain_no_tailscale_settings(self):
        # Checked against any build directory there is: only the Tailscale
        # variant has MicroLink's or the panel's Tailscale settings.
        checked = 0
        for config in ROOT.glob("build*/sdkconfig"):
            text = config.read_text()
            variant = "CONFIG_MUSE_HOME_TAILSCALE=y" in text
            checked += 1
            with self.subTest(build=config.parent.name):
                if not variant:
                    self.assertNotRegex(text, r"CONFIG_ML_\w+=")
                if "CONFIG_MUSE_BOARD_WAVESHARE_P4_86=y" not in text:
                    self.assertNotIn("MUSE_HOME_TAILSCALE", text)
                    self.assertNotIn("CONFIG_MUSE_HOME_TS_", text)
        if not checked:
            self.skipTest("no build directory")


class VendoredMicroLink(unittest.TestCase):
    def test_pinned_and_licensed(self):
        readme = (VENDOR / "README.md").read_text()
        self.assertIn(PINNED, readme)
        self.assertIn("https://github.com/espkvm/microlink", readme)
        self.assertIn("based on reverse engineering of the Tailscale protocol", (VENDOR / "LICENSE").read_text())
        self.assertIn("MIT License", (VENDOR / "LICENSE").read_text())
        wg_license = (VENDOR / "components/microlink/components/wireguard_lwip/LICENSE").read_text()
        self.assertIn("Daniel Hope", wg_license)
        self.assertTrue((VENDOR / "x25519-license.txt").is_file())

    def test_only_the_listed_files_differ_from_upstream(self):
        listed = {}
        for line in (VENDOR / "UPSTREAM.sha256").read_text().splitlines():
            digest, path = line.split("  ", 1)
            listed[path] = digest
        vendored = {str(p.relative_to(VENDOR)) for p in VENDOR.rglob("*") if p.is_file()}
        self.assertEqual(vendored - set(listed), {"README.md", "UPSTREAM.sha256"})
        self.assertEqual(set(listed) - vendored, set())
        readme = (VENDOR / "README.md").read_text()
        for path, digest in sorted(listed.items()):
            with self.subTest(file=path):
                same = hashlib.sha256((VENDOR / path).read_bytes()).hexdigest() == digest
                self.assertEqual(same, path not in PATCHED)
                if path in PATCHED:
                    self.assertIn(f"`{path}`", readme)

    def test_no_warning_names_a_peer(self):
        # A peer's MagicDNS name or address (Home Assistant's among them) only at info, which the panel's builds
        # leave out (LOG_LOCAL_LEVEL=2 without CONFIG_MUSE_HOME_TS_VERBOSE).
        named = 0
        for name in ("ml_wg_mgr.c", "ml_coord.c"):
            source = (ML / "src" / name).read_text()
            for call in re.findall(r"ESP_LOG[WE]\(TAG,[^;]*;", source):
                self.assertNotRegex(call, r"hostname|evict_ip", f"{name}: {call}")
            named += len(re.findall(r"ESP_LOGI\(TAG,[^;]*hostname[^;]*;", source))
        self.assertGreaterEqual(named, 7)

    def test_patches_are_the_ones_described(self):
        wg = (WG / "wireguardif.c").read_text()
        # printf only inside WG_DEBUG, which is compiled out (WG_DEBUG_LOGGING 0).
        self.assertIn("#define WG_DEBUG_LOGGING 0\n", wg)
        code = re.sub(r"^#define WG_DEBUG\(\.\.\.\) .*$", "", without_comments(wg), flags=re.M)
        self.assertNotRegex(code, r"\bprintf\(")
        # Forwarding is lwIP's hook's to refuse (components/muse_ts/lwip): the output function is upstream's.
        # ip_current_input_netif() is NULL while lwIP forwards, so a check on it there never fired.
        self.assertNotIn("ip_current_input_netif", wg)
        self.assertNotIn("Muse", function_body(wg, "static err_t wireguardif_output(struct netif *netif,"))
        self.assertIn("!ip4_addr_eq(ip_2_ip4(&dest), netif_ip4_addr(device->netif))", wg)
        # The endpoint wireguardif_output() reads changes under the core lock; the handshake runs outside it.
        derp = function_body(wg, "err_t wireguardif_connect_derp(struct netif *netif, u8_t peer_index) {")
        self.assertLess(derp.index("bool locked = wg_core_lock();"), derp.index("ip_addr_set_any(false, &peer->ip);"))
        self.assertLess(derp.index("peer->last_initiation_tx = 0;"), derp.index("wg_core_unlock(locked);"))
        self.assertLess(derp.index("wg_core_unlock(locked);"), derp.index("wireguard_start_handshake(netif, peer);"))
        periodic = wg[wg.index("void wireguardif_periodic(struct netif *netif) {"):]
        periodic = periodic[:periodic.index("\n}\n")]
        lock, unlock, start = (periodic.index(s) for s in ("bool locked = wg_core_lock();", "wg_core_unlock(locked);",
                                                           "wireguard_start_handshake("))
        self.assertLess(lock, periodic.index("wireguardif_send_keepalive("))
        self.assertLess(periodic.index("wireguardif_send_keepalive("), unlock)
        self.assertLess(unlock, start)   # the handshake's X25519 work runs unlocked
        derp = (VENDOR / "components/microlink/src/ml_derp.c").read_text()
        self.assertRegex(derp, r"ml_derp_disconnect\(ml\);\r?\n    ESP_LOGI\(TAG, \"DERP I/O task exiting\"\);")
        wg_mgr = (VENDOR / "components/microlink/src/ml_wg_mgr.c").read_text()
        exit_block = wg_mgr[wg_mgr.index("/* Shutdown WireGuard interface */"):wg_mgr.index('"WG Manager task exiting"')]
        self.assertIn("void *device = netif->state;", exit_block)
        # The pointer goes under the core lock, right after netif_remove() and before any free.
        self.assertRegex(without_comments(exit_block),
                         r"netif_remove\(netif\);\s*ml->wg_netif = NULL;\s*ml_lwip_unlock\(_wl\);\s*\}\s*free\(netif\);")
        self.assertEqual(exit_block.count("ml->wg_netif = NULL;"), 1)
        self.assertLess(exit_block.index("netif_remove(netif);"), exit_block.index("mem_free(device);"))
        self.assertLess(exit_block.index("mbedtls_platform_zeroize(device, sizeof(struct wireguard_device));"),
                        exit_block.index("mem_free(device);"))
        # Every endpoint and address write is under the core lock; the relay-down line is rate-limited.
        self.assertEqual(len(re.findall(r"wireguardif_update_endpoint\(", wg_mgr)), 3)
        self.assertEqual(len(re.findall(r"ml_lwip_lock\(\);   /\* Muse: the peer is lwIP's too \*/\s*"
                                        r"wireguardif_update_endpoint\(", wg_mgr)), 3)
        # Its netif gets a number of its own under the core lock, before it goes into lwIP's list (RouteGuard runs it).
        init = function_body(wg_mgr, "static esp_err_t wg_init_interface(microlink_t *ml) {")
        self.assertLess(init.index("bool _l = ml_lwip_lock();"), init.index("netif->num = 0;"))
        self.assertLess(init.index("netif->num = 0;"), init.index("netif_list = netif;"))
        self.assertLess(init.index("netif_list = netif;"), init.rindex("ml_lwip_unlock(_l);"))
        vpn_ip = function_body(wg_mgr, "static void wg_update_vpn_ip(microlink_t *ml) {")
        self.assertLess(vpn_ip.index("ml_lwip_lock();"), vpn_ip.index("IP4_ADDR(&netif->ip_addr.u_addr.ip4"))
        derp_cb = function_body(wg_mgr, "static err_t wg_derp_output_cb(")
        self.assertIn("now_ms - s_dropped_logged_ms >= 10000", derp_cb)
        # The registration: its answer noted, never its text, and the key's copies wiped.
        coord = (ML / "src" / "ml_coord.c").read_text()
        register = function_body(coord, "static int do_register(microlink_t *ml, ml_noise_state_t *noise) {")
        self.assertIn("ml->muse_reg = ML_REG_UNKNOWN;", "\n".join(register.split("\n")[:4]))
        for answer in ("ML_REG_REFUSED", "ML_REG_NEEDS_LOGIN", "ML_REG_UNAPPROVED", "ML_REG_NODE_EXPIRED", "ML_REG_OK"):
            self.assertIn(f"ml->muse_reg = {answer};", register)
        self.assertNotRegex(register, r"ESP_LOG\w\([^;]*(reg_err|auth_url|parse_start|json_data)")
        self.assertNotIn("First 100 chars", coord)
        # A 4xx (but a timeout or too many requests) is a refusal, read from the first HEADERS frame's
        # :status (RegisterStatus checks the reader) before the body, which needn't be JSON.
        refusal = "if (http_status >= 400 && http_status < 500 && http_status != 408 && http_status != 429) {"
        self.assertIn(refusal, register)
        self.assertIn("ml->muse_reg = ML_REG_REFUSED;", register[register.index(refusal):][:200])
        self.assertLess(register.index("http_status = muse_h2_status(hb, hl);"), register.index(refusal))
        self.assertLess(register.index(refusal), register.index("cJSON_Parse(parse_start)"))
        self.assertLess(register.index(refusal), register.index('"No DATA frame in RegisterResponse"'))
        self.assertNotRegex(without_comments(register), r"\bfree\((json_str|h2_buf)\)")
        self.assertIn("mbedtls_platform_zeroize(auth_key->valuestring, strlen(auth_key->valuestring));", register)
        self.assertLess(register.index("mbedtls_platform_zeroize(auth_key->valuestring"),
                        register.index("cJSON_Delete(root);"))
        internal = (ML / "include" / "microlink_internal.h").read_text()
        self.assertIn("volatile uint8_t muse_reg;", internal)
        # An admin's approval comes in a map's self Node, in the first map and in the long poll's.
        approval = function_body(coord, "static void muse_note_approval(microlink_t *ml, cJSON *node) {")
        self.assertIn("ml->muse_reg == ML_REG_UNAPPROVED", approval)
        self.assertIn('cJSON_IsTrue(cJSON_GetObjectItem(node, "MachineAuthorized"))', approval)
        self.assertIn("ml->muse_reg = ML_REG_OK;", approval)
        for handler in ("static int do_fetch_peers(microlink_t *ml, ml_noise_state_t *noise) {",
                        "static int poll_map_update(microlink_t *ml, ml_noise_state_t *noise) {"):
            with self.subTest(handler=handler):
                self.assertRegex(function_body(coord, handler).replace("\r", ""),
                                 r'cJSON \*node = cJSON_GetObjectItem\(\w+, "Node"\);\n\s*if \(node\) \{\n'
                                 r"\s*muse_note_approval\(ml, node\);")
        # The handshake timestamps: never back, the app's floor in, the clock read outside the spinlock.
        platform = (WG / "wireguard-platform-esp32.c").read_text()
        tai = function_body(platform, "void wireguard_tai64n_now(uint8_t *output) {")
        self.assertLess(tai.index("uint64_t wall = wall_us();"), tai.index("portENTER_CRITICAL(&s_time_lock);"))
        self.assertIn("if (now_us <= s_last_us) {\n        now_us = s_last_us + 1;\n    }", tai)
        header = (WG / "wireguard-platform.h").read_text()
        self.assertIn("void wireguard_platform_set_time_floor(uint64_t unix_seconds);", header)
        self.assertIn("uint64_t wireguard_platform_time_now(void);", header)
        core = (VENDOR / "components/microlink/src/microlink.c").read_text()
        self.assertEqual(len(re.findall(r"xQueueCreateWithCaps\(", core)), 6)
        self.assertNotRegex(core, r"xQueueCreate\(|vQueueDelete\(")

    def test_the_relay_follows_the_priority_peer(self):
        # The priority peer is looked for in every netmap, noted before wg_mgr gets it, and in the long poll's
        # deltas, which Tailscale names it in by node ID (DerpFollow runs those functions).
        coord = (ML / "src" / "ml_coord.c").read_text()
        parse = function_body(coord, "static void parse_peers_from_map_response(microlink_t *ml, cJSON *root, bool whole) {")
        self.assertLess(parse.index("muse_prio_get(ml, &prio);"), parse.index('cJSON_GetObjectItem(root, "Peers")'))
        self.assertIn("if (whole || cJSON_IsArray(peers)) {", parse)
        self.assertLess(parse.index("muse_prio_note(ml, &prio, update,"), parse.index("xQueueSend(ml->peer_update_queue"))
        self.assertIn("check_removed:\n    muse_prio_changes(ml, root);", parse)
        # A Stream=false answer is the whole netmap, Peers or not (it leaves out an empty list); without that a
        # tailnet with no other node would bring a fresh netmap on every pass.
        fetch = function_body(coord, "static int do_fetch_peers(microlink_t *ml, ml_noise_state_t *noise) {")
        poll = function_body(coord, "static int poll_map_update(microlink_t *ml, ml_noise_state_t *noise) {")
        self.assertIn("parse_peers_from_map_response(ml, map_json, true);", fetch)
        self.assertIn("parse_peers_from_map_response(ml, update_json, false);", poll)
        self.assertEqual(len(re.findall(r"parse_peers_from_map_response\(", coord)), 3)
        # The home: chosen once the map and its DERP map are read, before the relay connects, then on every pass
        # of the long poll, after a changed priority peer has brought a fresh netmap.
        self.assertLess(fetch.index("ml->muse_derp_own = "), fetch.index("muse_derp_check(ml, NULL);"))
        task = function_body(coord, "void ml_coord_task(void *arg) {")
        self.assertLess(task.index("ml->muse_prio_gen != ml->muse_prio_gen_seen"), task.index("muse_derp_check(ml, &noise);"))
        self.assertLess(task.index("muse_derp_check(ml, &noise);"), task.index("int poll_ret = poll_map_update("))
        # Once chosen, the server's HomeDERP (only the PreferredDERP sent, said back) doesn't undo it.
        register = function_body(coord, "static int do_register(microlink_t *ml, ml_noise_state_t *noise) {")
        for handler in (register, fetch):
            first = handler.index("uint16_t muse_home = ml->derp_home_region;")
            self.assertLess(first, handler.index('cJSON_GetObjectItem(node, "HomeDERP")'))
            self.assertRegex(handler[first:], r"if \(ml->derp_home_probed\) \{\s*ml->derp_home_region = muse_home;")
        # Each endpoint update notes the PreferredDERP it sends, so a move is said once.
        update = function_body(coord, "static int do_send_endpoint_update(microlink_t *ml, ml_noise_state_t *noise) {")
        self.assertLess(update.index("ml->muse_derp_said = "), update.index('"PreferredDERP"'))
        # The relay goes where the home is, says where it is, and a relay that's down is tried again.
        derp = (ML / "src" / "ml_derp.c").read_text()
        connect = without_comments(function_body(derp, "esp_err_t ml_derp_connect(microlink_t *ml) {"))
        self.assertEqual(connect.count("ml->derp_home_region"), 1)   # read once: the coord task may move it
        self.assertIn("const uint16_t home = ml->derp_home_region;", connect)
        self.assertLess(connect.index("ml->muse_derp_region = home ? home : ML_DERP_REGION;"),
                        connect.index("ml->derp.connected = true;"))
        self.assertIn("ml->muse_derp_region = 0;", function_body(derp, "void ml_derp_disconnect(microlink_t *ml) {"))
        relay = function_body(derp, "void ml_derp_tx_task(void *arg) {")
        self.assertIn("ml->muse_derp_region != ml->derp_home_region", relay)
        self.assertIn("loop_start - muse_tried_ms >= 30000", relay)
        # The priority peer gets a CallMeMaybe with its probes, and one when the relay connects.
        wg_mgr = (ML / "src" / "ml_wg_mgr.c").read_text()
        self.assertIn("disco_send_call_me_maybe(ml, i);",
                      function_body(wg_mgr, "static void disco_periodic_probes(microlink_t *ml) {"))
        self.assertIn("muse_call_priority(ml);", function_body(wg_mgr, "void ml_wg_mgr_task(void *arg) {"))


if __name__ == "__main__":
    unittest.main()
