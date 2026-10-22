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

/*
 * components/muse_ts/ts_config.c on the host: the Tailscale settings, the ts.* setup commands and the
 * status text, against an in-memory store standing in for NVS. tests/test_muse_ts.py runs one case per
 * test: muse_ts_harness CASE.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lwip/muse_ts_lwip_hooks.h"
#include "ts_config.h"

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                                \
        }                                                                           \
    } while (0)

#define CHECK_STR(a, b)                                                                              \
    do {                                                                                             \
        if (strcmp((a), (b)) != 0) {                                                                 \
            fprintf(stderr, "%s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, (a), (b));              \
            exit(1);                                                                                 \
        }                                                                                            \
    } while (0)

/* ---- an in-memory NVS namespace ---- */

#define SLOTS 16
static struct {
    char key[16];
    bool is_str, used;
    char str[256];
    uint8_t u8;
} slot[SLOTS];
static int writes, fail_writes;

static int find(const char *key)
{
    CHECK(strlen(key) <= 15);   /* NVS keys are at most 15 characters */
    for (int i = 0; i < SLOTS; i++) {
        if (slot[i].used && !strcmp(slot[i].key, key)) {
            return i;
        }
    }
    return -1;
}

static int take(const char *key)
{
    int i = find(key);
    for (int j = 0; i < 0 && j < SLOTS; j++) {
        if (!slot[j].used) {
            i = j;
        }
    }
    CHECK(i >= 0);
    slot[i].used = true;
    snprintf(slot[i].key, sizeof(slot[i].key), "%s", key);
    return i;
}

static int get_str(void *ctx, const char *key, char *out, size_t len)
{
    CHECK(ctx == (void *)&slot);
    int i = find(key);
    if (i < 0) {
        return 1;
    }
    if (!slot[i].is_str || strlen(slot[i].str) >= len) {
        return -1;
    }
    strcpy(out, slot[i].str);
    return 0;
}

static int set_str(void *ctx, const char *key, const char *value)
{
    CHECK(ctx == (void *)&slot);
    if (fail_writes) {
        return -1;
    }
    int i = take(key);
    slot[i].is_str = true;
    snprintf(slot[i].str, sizeof(slot[i].str), "%s", value);
    writes++;
    return 0;
}

static int get_u8(void *ctx, const char *key, uint8_t *out)
{
    CHECK(ctx == (void *)&slot);
    int i = find(key);
    if (i < 0) {
        return 1;
    }
    if (slot[i].is_str) {
        return -1;
    }
    *out = slot[i].u8;
    return 0;
}

static int set_u8(void *ctx, const char *key, uint8_t value)
{
    CHECK(ctx == (void *)&slot);
    if (fail_writes) {
        return -1;
    }
    int i = take(key);
    slot[i].is_str = false;
    slot[i].u8 = value;
    writes++;
    return 0;
}

static int erase_all(void *ctx)
{
    CHECK(ctx == (void *)&slot);
    memset(slot, 0, sizeof(slot));
    writes++;
    return 0;
}

static const ts_store_t store = { get_str, set_str, get_u8, set_u8, erase_all, (void *)&slot };

/* lwIP's hooks ask whether they hold the tailnet (muse_ts_lwip_hooks.c has the real flag). */
static bool guard_armed = true;

bool muse_ts_lwip_armed(void)
{
    return guard_armed;
}

static unsigned applied;
static int applies;

static void apply(void *ctx, unsigned what)
{
    CHECK(ctx == (void *)&applied);
    applied |= what;
    applies++;
}

static int status(void *ctx, char *out, size_t len)
{
    CHECK(ctx == (void *)&applied);
    return snprintf(out, len, "connected 100.64.1.2 dbi 3 peers");
}

static const ts_hooks_t hooks = { apply, status, (void *)&applied };

static char res[56];

static bool run(const char *cmd, const char *value)
{
    memset(res, 'x', sizeof(res));
    applied = 0;
    applies = 0;
    bool handled = ts_command(&store, &hooks, cmd, value, res, sizeof(res));
    CHECK(!handled || strlen(cmd) + 2 + strlen(res) <= 63);   /* muse_ble.c's 64-byte "cmd: answer" holds it all */
    return handled;
}

static const char *stored(const char *key)
{
    int i = find(key);
    return i >= 0 && slot[i].is_str ? slot[i].str : NULL;
}

static int stored_u8(const char *key)
{
    int i = find(key);
    return i >= 0 && !slot[i].is_str ? slot[i].u8 : -1;
}

static void reset(void)
{
    memset(slot, 0, sizeof(slot));
    writes = fail_writes = 0;
}

/* No piece of the key, 8 characters or more, anywhere in s. */
static void check_no_key(const char *s, const char *key)
{
    size_t n = strlen(key);
    for (size_t i = 0; i + 8 <= n; i++) {
        char piece[9];
        memcpy(piece, key + i, 8);
        piece[8] = '\0';
        if (strstr(s, piece)) {
            fprintf(stderr, "a piece of the key (%zu) is in: %s\n", i, s);
            exit(1);
        }
    }
}

/* ---- cases ---- */

static const char KEY[] = "tskey-auth-kAbCdEf1CNTRL-0123456789abcdefghijKLMNOPqrst";

/* 0: ts.authkey saves a good key in one write, refuses others, never echoes it, and leaves the join. */
static void authkey(void)
{
    reset();
    set_u8((void *)&slot, TS_KEY_JOINED, 1);
    int before = writes;
    CHECK(run("ts.authkey", KEY));
    CHECK_STR(res, "ok: saved");
    CHECK_STR(stored(TS_KEY_AUTHKEY), KEY);
    CHECK(writes == before + 1);            /* saved or not: nothing half-done */
    CHECK(stored_u8(TS_KEY_JOINED) == 1);   /* the task sends a new key on its next session anyway */
    CHECK(applied == TS_APPLY_KEY && applies == 1);
    check_no_key(res, KEY);

    static const char *const bad[] = {
        "tskey-short",                                       /* too short */
        "auth-kAbCdEf1CNTRL-0123456789abcdefghij",           /* no tskey- */
        "tskey-auth-kAbCdEf1CNTRL-0123456789 abcdefghij",    /* a space */
        "tskey-client-kAbCdEf1CNTRL-0123456789?ephemeral=false",   /* an OAuth secret: not a key */
        "tskey-auth-kAbCdEf1CNTRL-0123456789abcdefghij\"x",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(run("ts.authkey", bad[i]));
        CHECK_STR(res, "error: not an auth key (tskey-...)");
        CHECK_STR(stored(TS_KEY_AUTHKEY), KEY);   /* unchanged */
        CHECK(applies == 0);
        check_no_key(res, bad[i]);
    }
    /* Tailscale's other secrets look like keys but can't register a machine: said so, never saved. */
    static const char *const other[] = {
        "tskey-client-kAbCdEf1CNTRL-0123456789abcdefghij",   /* an OAuth client secret */
        "tskey-api-kAbCdEf1CNTRL-0123456789abcdefghij",      /* an API access token */
        "tskey-scim-kAbCdEf1CNTRL-0123456789abcdefghij",
        "tskey-webhook-kAbCdEf1CNTRL-0123456789abcdefghij",
    };
    for (size_t i = 0; i < sizeof(other) / sizeof(other[0]); i++) {
        CHECK(run("ts.authkey", other[i]));
        CHECK_STR(res, "error: an OAuth or API secret, not an auth key");
        CHECK_STR(stored(TS_KEY_AUTHKEY), KEY);
        CHECK(applies == 0);
        check_no_key(res, other[i]);
        CHECK(!ts_authkey_ok(other[i]));
    }
    CHECK(ts_authkey_ok("tskey-kAbCdEf1CNTRL-0123456789abcdef"));   /* an older key's form */
    char longest[TS_AUTHKEY_MAX];
    memset(longest, 'a', sizeof(longest) - 1);
    memcpy(longest, "tskey-", 6);
    longest[sizeof(longest) - 1] = '\0';
    CHECK(ts_authkey_ok(longest));
    char too_long[TS_AUTHKEY_MAX + 1];
    memset(too_long, 'a', sizeof(too_long) - 1);
    memcpy(too_long, "tskey-", 6);
    too_long[sizeof(too_long) - 1] = '\0';
    CHECK(!ts_authkey_ok(too_long));
    CHECK(!ts_authkey_ok(NULL));

    /* Empty clears it: a stored empty key wins over the seed, and a joined panel goes on without it. */
    CHECK(run("ts.authkey", ""));
    CHECK_STR(res, "ok: cleared");
    CHECK_STR(stored(TS_KEY_AUTHKEY), "");
    CHECK(stored_u8(TS_KEY_JOINED) == 1);
    CHECK(applied == TS_APPLY_KEY);
    ts_settings_t s;
    ts_settings_load(&store, KEY, "", "", &s);
    CHECK_STR(s.authkey, "");
    CHECK(s.joined && ts_can_start(false, s.joined));

    fail_writes = 1;
    CHECK(run("ts.authkey", KEY));
    CHECK_STR(res, "error: not saved");
    CHECK_STR(stored(TS_KEY_AUTHKEY), "");   /* unchanged */
    CHECK(applies == 0);
    check_no_key(res, KEY);
}

/* 1: ts.ha takes an address or a name, normalises it, and refuses what can't be Home Assistant's. */
static void ha_addresses(void)
{
    static const struct {
        const char *in, *out;   /* out: the stored form, or the error */
    } cases[] = {
        { "100.101.102.103", "100.101.102.103:8123" },
        { "http://100.101.102.103:8123/", "100.101.102.103:8123" },
        { "ws://100.64.0.1:80", "100.64.0.1:80" },
        { "HTTP://100.64.1.2", "100.64.1.2:8123" },
        { "homeassistant", "homeassistant:8123" },
        { "HomeAssistant.tail1234.ts.net.", "homeassistant.tail1234.ts.net:8123" },
        { "ha-1.tail1234.ts.net:8443", "ha-1.tail1234.ts.net:8443" },
        { "homeassistant-in-the-garage-cupboard.tail1234.ts.net",
          "homeassistant-in-the-garage-cupboard.tail1234.ts.net:8123" },
        { "http://a123456789b123456789c123456789d123456789e123456789f123456789xyz.ts.net:65535/",
          "a123456789b123456789c123456789d123456789e123456789f123456789xyz.ts.net:65535" },
        { "192.168.1.10", "error: not a tailnet address (100.64/10)" },
        { "100.128.0.1", "error: not a tailnet address (100.64/10)" },
        { "100.63.255.255", "error: not a tailnet address (100.64/10)" },
        { "100.100.100.100", "error: that's Tailscale's DNS, not Home Assistant" },
        { "https://100.101.102.103", "error: http:// (WireGuard encrypts it)" },
        { "wss://homeassistant", "error: http:// (WireGuard encrypts it)" },
        { "ftp://homeassistant", "error: http:// or ws:// only" },
        { "100.101.102", "error: not an IPv4 address" },
        { "100.256.102.103", "error: not an IPv4 address" },
        { "100.064.1.2", "error: not an IPv4 address" },
        { "100.101.102.103:0", "error: bad port" },
        { "100.101.102.103:65536", "error: bad port" },
        { "100.101.102.103:", "error: bad port" },
        { "100.101.102.103/api/websocket", "error: host[:port] only" },
        { "user:pw@100.101.102.103", "error: bad port" },
        { "user@homeassistant", "error: not a host name" },
        { "-ha.ts.net", "error: not a host name" },
        { "ha..ts.net", "error: not a host name" },
        { "http://", "error: no address" },
        { ":8123", "error: no address" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        reset();
        CHECK(run("ts.ha", cases[i].in));
        if (!strncmp(cases[i].out, "error:", 6)) {
            CHECK_STR(res, cases[i].out);
            CHECK(stored(TS_KEY_HA) == NULL);
            CHECK(applies == 0);
        } else {
            CHECK_STR(res, "ok: saved");   /* never the address: it's private */
            CHECK_STR(stored(TS_KEY_HA), cases[i].out);
            CHECK(applied == TS_APPLY_HA);
        }
    }
    reset();
    CHECK(run("ts.ha", ""));
    CHECK_STR(res, "ok: none");
    CHECK_STR(stored(TS_KEY_HA), "");

    ts_ha_t ha;
    CHECK(ts_ha_parse("100.101.102.103:8124", &ha) == NULL);
    CHECK(ha.is_ip && ha.ip == 0x64656667u && ha.port == 8124);
    char url[TS_URL_MAX];
    ts_url(ha.ip, ha.port, url, sizeof(url));
    CHECK_STR(url, "http://100.101.102.103:8124");
    ts_url(0xFFFFFFFFu, 65535, url, sizeof(url));
    CHECK_STR(url, "http://255.255.255.255:65535");
    CHECK(ts_ha_parse("homeassistant", &ha) == NULL && !ha.is_ip && ha.port == TS_HA_PORT);
    CHECK(ts_ip_in_tailnet(0x64400000u) && ts_ip_in_tailnet(0x647FFFFFu));
    CHECK(!ts_ip_in_tailnet(0x643FFFFFu) && !ts_ip_in_tailnet(0x64800000u));

    /* A URL Home Assistant's layer takes for ha.url, and whether its host is a tailnet address (ts.ha's). */
    static const struct {
        const char *url;
        bool tailnet;
    } urls[] = {
        { "http://100.101.102.103:8123", true }, { "ws://100.64.0.1/api/websocket", true },
        { "https://100.64.0.1", true }, { "http://user:pw@100.64.1.2:8123/", true }, { "100.101.102.103", true },
        { "HTTP://100.101.102.103:8123", true }, { "http://192.168.1.10:8123", false },
        { "http://100.128.0.1:8123", false }, { "http://100.63.255.255", false },
        { "http://homeassistant.local:8123", false }, { "http://100.101.102.103.example:8123", false },
        { "http://user@host/100.101.102.103", false },
        { "http://192.168.1.10/@100.64.0.1", false }, { "http://100.101.102.103/a@b", true }, { "", false },
        { NULL, false },
        /* Hosts lwIP reads as an address without asking DNS (ip4addr_aton()): fewer parts, octal, hex. */
        { "http://1681915905:8123", true }, { "http://100.64.1:8123", true }, { "http://100.101.102:8123", true },
        { "http://0x64.0x65.0x66.0x67:8123", true }, { "http://0144.0145.0146.0147:8123", true },
        { "http://100.0x40.0.1/", true }, { "http://0x64400001:8123", true }, { "http://100.64.1?x", true },
        { "http://192.168.010.1:8123", false }, { "http://4294967296:8123", false },
        { "http://0144.0145.0146.0148:8123", false }, { "http://1681915905a:8123", false },
        { "http://100.64.0.1.:8123", false },
        /* Tailscale's IPv6 range, and a tailnet address mapped into IPv6. */
        { "http://[fd7a:115c:a1e0::1]:8123", true }, { "ws://[FD7A:115C:A1E0:ab12:4843:cd96:6258:b240]/", true },
        { "http://[::ffff:100.101.102.103]:8123", true }, { "http://[::FFFF:6465:6667]:8123", true },
        { "http://[0:0:0:0:0:ffff:100.64.0.1]/", true }, { "http://[fd7a:115c:a1e1::1]:8123", false },
        { "http://[::ffff:192.168.1.10]:8123", false }, { "http://[fd00::10]:8123", false },
        { "http://[fd7a:115c:a1e0::1::2]/", false }, { "http://[::ffff:100.101.102.103:8123", false },
        { "http://[1:2:3:4:5:6:7:8:9]/", false },
    };
    for (size_t i = 0; i < sizeof(urls) / sizeof(urls[0]); i++) {
        if (ts_url_in_tailnet(urls[i].url) != urls[i].tailnet) {
            fprintf(stderr, "%s: tailnet %d\n", urls[i].url ? urls[i].url : "(null)", !urls[i].tailnet);
            exit(1);
        }
    }
}

/* 2: ts.name, ts.up and ts.down, ts.status, unknown and other commands. */
static void other_commands(void)
{
    reset();
    CHECK(run("ts.name", "Kitchen-Panel"));
    CHECK_STR(res, "ok");
    CHECK_STR(stored(TS_KEY_NAME), "kitchen-panel");
    CHECK(applied == TS_APPLY_NAME);
    CHECK(run("ts.name", "kitchen panel"));
    CHECK_STR(res, "error: letters, digits and '-' only");
    CHECK(run("ts.name", "-panel"));
    CHECK_STR(res, "error: letters, digits and '-' only");
    CHECK(run("ts.name", "a.b"));
    CHECK_STR(res, "error: letters, digits and '-' only");
    CHECK_STR(stored(TS_KEY_NAME), "kitchen-panel");
    CHECK(run("ts.name", ""));
    CHECK_STR(stored(TS_KEY_NAME), "");

    CHECK(run("ts.down", ""));
    CHECK_STR(res, "ok");
    CHECK(stored_u8(TS_KEY_EN) == 0 && applied == TS_APPLY_EN);
    ts_settings_t s;
    ts_settings_load(&store, "", "", "", &s);
    CHECK(!s.enabled);
    CHECK(run("ts.up", ""));
    CHECK(stored_u8(TS_KEY_EN) == 1);
    ts_settings_load(&store, "", "", "", &s);
    CHECK(s.enabled);

    int before = writes;
    CHECK(run("ts.status", ""));
    CHECK_STR(res, "connected 100.64.1.2 dbi 3 peers");
    CHECK(writes == before && applies == 0);

    CHECK(run("ts.reboot", ""));
    CHECK_STR(res, "error: unknown ts command");
    CHECK(!run("ha.url", "http://x"));
    CHECK(!run("tsx.authkey", KEY));
    CHECK(!run("wifi.pass", "secret"));
}

/* 3: ts.forget erases the namespace and tells the task; an empty key stays, so a key seed can't join
 * again as a new machine, and so does ts.down; Home Assistant's address and the name go back to seeds. */
static void forget(void)
{
    reset();
    run("ts.authkey", KEY);
    run("ts.ha", "100.101.102.103");
    run("ts.name", "panel");
    set_u8((void *)&slot, TS_KEY_JOINED, 1);
    set_u8((void *)&slot, TS_KEY_EN, 1);
    CHECK(run("ts.forget", ""));
    CHECK_STR(res, "ok: leaving the tailnet");
    CHECK(applied == TS_APPLY_FORGET);
    CHECK_STR(stored(TS_KEY_AUTHKEY), "");
    CHECK(stored(TS_KEY_HA) == NULL && stored(TS_KEY_NAME) == NULL);
    CHECK(stored_u8(TS_KEY_JOINED) == -1 && stored_u8(TS_KEY_EN) == -1);
    ts_settings_t s;
    ts_settings_load(&store, KEY, "100.64.0.1", "seeded", &s);
    CHECK_STR(s.authkey, "");                  /* the seed key doesn't come back */
    CHECK_STR(s.ha.host, "100.64.0.1");
    CHECK_STR(s.name, "seeded");
    CHECK(s.enabled && !s.joined && !ts_can_start(s.authkey[0] != '\0', s.joined));

    /* Down, then forgotten: still down. */
    run("ts.authkey", KEY);
    run("ts.down", "");
    CHECK(run("ts.forget", ""));
    CHECK_STR(res, "ok: leaving the tailnet");
    CHECK(stored_u8(TS_KEY_EN) == 0);
    ts_settings_load(&store, KEY, "", "", &s);
    CHECK(!s.enabled && s.authkey[0] == '\0');

    /* Erased (erase_all never fails here), but the empty key not kept: said so, and the task still told. */
    fail_writes = 1;
    CHECK(run("ts.forget", ""));
    CHECK_STR(res, "error: leaving, but a key seed may join again");
    CHECK(applied == TS_APPLY_FORGET);
    fail_writes = 0;
}

/* 4: what's stored wins, even empty; seeds fill the rest; a bad seed counts as none. */
static void settings(void)
{
    reset();
    ts_settings_t s;
    ts_settings_load(&store, KEY, "http://100.101.102.103", "Panel-1", &s);
    CHECK_STR(s.authkey, KEY);
    CHECK(s.ha.is_ip && s.ha.ip == 0x64656667u && s.ha.port == TS_HA_PORT);
    CHECK_STR(s.name, "panel-1");
    CHECK(s.enabled && !s.joined);

    ts_settings_load(&store, "not-a-key", "192.168.1.5", "bad name", &s);
    CHECK_STR(s.authkey, "");
    CHECK_STR(s.ha.host, "");
    CHECK_STR(s.name, "");

    set_str((void *)&slot, TS_KEY_HA, "homeassistant:8123");
    set_str((void *)&slot, TS_KEY_NAME, "");
    set_u8((void *)&slot, TS_KEY_JOINED, 1);
    set_u8((void *)&slot, TS_KEY_EN, 0);
    ts_settings_load(&store, KEY, "100.101.102.103", "seeded", &s);
    CHECK(!s.ha.is_ip);
    CHECK_STR(s.ha.host, "homeassistant");
    CHECK_STR(s.name, "");
    CHECK(!s.enabled && s.joined);

    /* An unreadable entry: no value, not the seed. */
    int i = take(TS_KEY_AUTHKEY);
    slot[i].is_str = false;
    ts_settings_load(&store, KEY, "", "", &s);
    CHECK_STR(s.authkey, "");
}

/* 5: the status: JSON with everything but secrets, escaped; the one-line form. */
static void status_text(void)
{
    ts_status_t st = {
        .state = "connected",
        .enabled = true,
        .key = true,
        .joined = true,
        .clock = true,
        .ip = 0x64400102u,
        .name = "muse-p4-86-a1b2c3.tail\"1234\\.ts.net",
        .derp = 24,
        .derp_code = "dbi",
        .peers = 3,
        .ha = "100.101.102.103:8123",
        .ha_is_ip = true,
        .ha_ip = 0x64656667u,
        .ha_path = "direct",
        .ha_region = 3,
        .ha_url = "http://100.101.102.103:8123",
        .ha_tailnet = "http://100.101.102.103:8123",
        .key_expiry = 1793000000,
        .internal_free = 123456,
        .internal_min = 98765,
        .psram_free = 30000000,
    };
    char out[768];
    int n = ts_status_json(&st, out, sizeof(out));
    CHECK(n > 0 && n < (int)sizeof(out));
    CHECK_STR(out,
              "{\"state\":\"connected\",\"enabled\":true,\"key\":true,\"joined\":true,\"ip\":\"100.64.1.2\","
              "\"name\":\"muse-p4-86-a1b2c3.tail?1234?.ts.net\",\"derp\":{\"region\":24,\"code\":\"dbi\"},"
              "\"peers\":3,\"ha\":{\"set\":true,\"address\":true,\"resolved\":true,\"peer\":\"direct\","
              "\"endpoint\":true,\"reachable\":true,\"region\":3},"
              "\"clock\":true,\"key_expiry\":1793000000,"
              "\"mem\":{\"internal\":123456,\"internal_min\":98765,\"psram\":30000000}}");
    CHECK(!strstr(out, "tskey") && !strstr(out, "100.101.102.103"));
    ts_status_t named = { .state = "connected", .ha = "homeassistant:8123", .ha_path = "absent" };
    ts_status_json(&named, out, sizeof(out));
    CHECK(strstr(out, "\"ha\":{\"set\":true,\"address\":false,\"resolved\":false,\"peer\":\"absent\","
                      "\"endpoint\":false,\"reachable\":false,\"region\":0}") && !strstr(out, "homeassistant"));
    char line[56];
    ts_status_line(&st, line, sizeof(line));
    CHECK_STR(line, "connected 100.64.1.2 dbi 3 peers");

    ts_status_t off = { .state = "no auth key" };
    ts_status_json(&off, out, sizeof(out));
    CHECK(strstr(out, "\"state\":\"no auth key\",\"enabled\":false,\"key\":false"));
    CHECK(strstr(out, "\"ip\":\"\""));
    CHECK(strstr(out, "\"ha\":{\"set\":false,\"address\":false,\"resolved\":false,\"peer\":\"\","
                      "\"endpoint\":false,\"reachable\":false,\"region\":0}"));
    CHECK(strstr(out, "\"clock\":false,"));
    ts_status_line(&off, line, sizeof(line));
    CHECK_STR(line, "no auth key");
    ts_status_t nocode = { .state = "registering", .ip = 0x64400102u, .peers = 0 };
    ts_status_line(&nocode, line, sizeof(line));
    CHECK_STR(line, "registering 100.64.1.2 - 0 peers");

    /* At its longest it still fits the console's 768 bytes (muse_input.c). */
    ts_status_t longest = {
        .state = "waiting for approval", .enabled = true, .key = true, .joined = true, .clock = true,
        .ip = 0x647FFFFFu, .derp = 65535, .derp_code = "abcdefg", .peers = -2147483647, .ha_ip = 0x647FFFFFu,
        .ha_path = "absent", .ha_region = 65535, .key_expiry = INT64_MIN, .internal_free = UINT32_MAX,
        .internal_min = UINT32_MAX, .psram_free = UINT32_MAX,
    };
    memset(longest.name, 'n', sizeof(longest.name) - 1);
    memset(longest.ha, 'h', sizeof(longest.ha) - 1);
    memset(longest.ha_url, 'u', sizeof(longest.ha_url) - 1);
    memset(longest.ha_tailnet, 't', sizeof(longest.ha_tailnet) - 1);
    n = ts_status_json(&longest, out, sizeof(out));
    CHECK(n > 0 && n < (int)sizeof(out));
}

/* 6: when a session may start, and when it sends the key. */
static void session_rules(void)
{
    CHECK(!ts_can_start(false, false));        /* nothing to join with */
    CHECK(ts_can_start(true, false));
    CHECK(ts_can_start(false, true));          /* joined, key cleared: the node key carries it */
    CHECK(ts_can_start(true, true));
    CHECK(ts_sends_key(true, false, false));   /* the first join */
    CHECK(!ts_sends_key(true, true, false));   /* joined: the node key alone */
    CHECK(ts_sends_key(true, true, true));     /* a new key, or the node key alone didn't connect */
    CHECK(!ts_sends_key(false, false, true));
    CHECK(!ts_sends_key(false, true, true));

    /* ts_next_way(has_key, joined, key_turn, refused_key, refused_node) */
    CHECK(ts_next_way(true, false, false, false, false) == TS_WAY_KEY);    /* the first join */
    CHECK(ts_next_way(true, false, false, true, false) == TS_WAY_NONE);    /* its key refused: wait for a new one */
    CHECK(ts_next_way(false, false, false, false, false) == TS_WAY_NONE);  /* nothing to join with */
    CHECK(ts_next_way(true, true, false, false, false) == TS_WAY_NODE);    /* joined: the node key */
    CHECK(ts_next_way(true, true, true, false, false) == TS_WAY_KEY);      /* a new key, or the node key failed */
    CHECK(ts_next_way(true, true, true, true, false) == TS_WAY_NODE);      /* that key refused: the node key */
    CHECK(ts_next_way(true, true, false, false, true) == TS_WAY_KEY);      /* the node key refused: the key */
    CHECK(ts_next_way(true, true, false, true, true) == TS_WAY_NONE);      /* both refused */
    CHECK(ts_next_way(false, true, false, false, false) == TS_WAY_NODE);   /* joined, key cleared */
    CHECK(ts_next_way(false, true, true, false, false) == TS_WAY_NODE);    /* no key to turn to */
    CHECK(ts_next_way(false, true, false, false, true) == TS_WAY_NONE);    /* the machine is gone, no key */

    /* ts_guard_armed(enabled, has_key, joined, session): while a session can run, or one hasn't gone yet. */
    CHECK(ts_guard_armed(true, true, false, false) && ts_guard_armed(true, false, true, false));
    CHECK(ts_guard_armed(true, true, true, false));
    CHECK(!ts_guard_armed(true, false, false, false));   /* never set up */
    CHECK(!ts_guard_armed(false, true, true, false));    /* ts.down */
    CHECK(ts_guard_armed(false, true, true, true) && ts_guard_armed(true, false, false, true));   /* still stopping */
}

/* 7: lwIP's forwarding hook: nothing is forwarded into 100.64.0.0/10, the rest is lwIP's to decide. */
static void forwarding_hook(void)
{
    static const struct {
        uint32_t addr;   /* host order, as ip4_canforward() passes it */
        int want;
    } cases[] = {
        { 0x64400000u, 0 },    /* the range's first address */
        { 0x64400102u, 0 },    /* 100.64.1.2, a peer */
        { 0x64656667u, 0 },    /* 100.101.102.103, Home Assistant */
        { 0x64646464u, 0 },    /* 100.100.100.100, Tailscale's DNS */
        { 0x647FFFFFu, 0 },    /* its last */
        { 0x643FFFFFu, -1 },   /* 100.63.255.255 */
        { 0x64800000u, -1 },   /* 100.128.0.0 */
        { 0xC0A8010Au, -1 },   /* 192.168.1.10, the LAN */
        { 0x0A000001u, -1 },   /* 10.0.0.1 */
        { 0x08080808u, -1 },   /* 8.8.8.8 */
        { 0xE40000FBu, -1 },   /* 228.0.0.251: lwIP's own rules */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int got = LWIP_HOOK_IP4_CANFORWARD(NULL, cases[i].addr);
        if (got != cases[i].want) {
            fprintf(stderr, "address %08x: %d, not %d\n", (unsigned)cases[i].addr, got, cases[i].want);
            exit(1);
        }
    }
    guard_armed = false;   /* no session can run: no tailnet, lwIP's own rules for all of it */
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CHECK(LWIP_HOOK_IP4_CANFORWARD(NULL, cases[i].addr) == -1);
    }
    guard_armed = true;
}

/* 8: the time floor: rewritten once the timestamps' clock is within half of it, kept ahead of it. */
static void time_floor(void)
{
    uint32_t next = 0;
    CHECK(!ts_floor_due(0, 0, &next));                       /* no clock, no floor: nothing to keep */
    CHECK(ts_floor_due(1800000000u, 0, &next));              /* none yet */
    CHECK(next == 1800000000u + TS_FLOOR_AHEAD_S);
    uint32_t stored = next;
    CHECK(!ts_floor_due(1800000000u + TS_FLOOR_AHEAD_S / 2 - 1, stored, &next));
    CHECK(ts_floor_due(1800000000u + TS_FLOOR_AHEAD_S / 2, stored, &next));
    CHECK(next == 1800000000u + TS_FLOOR_AHEAD_S / 2 + TS_FLOOR_AHEAD_S);
    CHECK(next > stored);                                    /* always ahead of every timestamp sent */
    CHECK(ts_floor_due(1900000000u, stored, &next));         /* the clock ran past it (stored long ago) */
    CHECK(next == 1900000000u + TS_FLOOR_AHEAD_S);
    CHECK(!ts_floor_due(UINT32_MAX - 10, 0, &next));         /* past 2106: never a wrapped value */
    /* A session waits for the clock: set from the Home header's 2023-11-14 on, as muse_home_clock.c has it. */
    CHECK(!ts_clock_set(0) && !ts_clock_set(TS_CLOCK_SET_AFTER - 1));
    CHECK(ts_clock_set(TS_CLOCK_SET_AFTER) && ts_clock_set(1800000000));
}

/* 9: a key under any ts.* command but ts.authkey, in its name or its value, is refused: ts.ha and ts.name
 * would otherwise take it for a host or a name and say it back; nothing saved, nothing applied. */
static void misplaced_keys(void)
{
    static const char *const cmds[] = { "ts.ha", "ts.name", "ts.up", "ts.down", "ts.status", "ts.forget", "ts.reboot" };
    char value[96];
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        for (int form = 0; form < 2; form++) {
            reset();
            snprintf(value, sizeof(value), form ? "http://%s:8123" : "%s", KEY);
            CHECK(run(cmds[i], value));
            CHECK_STR(res, TS_ANSWER_KEY_ELSEWHERE);
            CHECK(writes == 0 && applies == 0);
            check_no_key(res, KEY);
        }
    }
    char cmd[96];
    snprintf(cmd, sizeof(cmd), "ts.authkey %s", KEY);   /* '=' missing: muse_ble.c shows its name alone */
    reset();
    applies = 0;
    CHECK(ts_command(&store, &hooks, cmd, "", res, sizeof(res)));
    CHECK_STR(res, TS_ANSWER_KEY_ELSEWHERE);
    CHECK(stored(TS_KEY_AUTHKEY) == NULL && applies == 0);
    CHECK(run("ts.authkey", KEY));                       /* its own command takes it */
    CHECK_STR(res, "ok: saved");
    CHECK(!ts_misplaced_key("ts.authkey", KEY) && !ts_misplaced_key("ts.ha", "100.101.102.103"));
    CHECK(ts_misplaced_key("TS.AUTHKEY", KEY) && ts_misplaced_key(" ts.authkey", KEY));
    CHECK(ts_misplaced_key("wifi.ssid", "TSKEY-AUTH-X") && ts_misplaced_key("chat", "hi tskey-x"));
    CHECK(ts_misplaced_key(KEY, "") && ts_misplaced_key(KEY, NULL));
    CHECK(!ts_misplaced_key(NULL, NULL) && !ts_misplaced_key("wifi.ssid", "home") && !ts_misplaced_key("tskey", ""));
}

/* 10: what a setup command never logs or echoes: ts.authkey however it's typed, and a tailnet key under any
 * command, or none at all (then the command itself is hidden: ts_holds_key). */
static void secrets(void)
{
    static const struct {
        const char *cmd, *value;
        bool secret, key_in_cmd;
    } cases[] = {
        { "ts.authkey", KEY, true, false },
        { "ts.authkey", "", true, false },
        { "TS.AUTHKEY", "x", true, false },
        { "ts.authKey", "x", true, false },
        { "ts.auth", "kAbCdEf1CNTRL-0123456789", true, false },
        { " ts.authkey", "x", true, false },
        { "ts.ha", "tskey-auth-kAbCdEf1CNTRL-0123456789", true, false },   /* under the wrong command */
        { "ha.url", "TSKEY-AUTH-X", true, false },
        { "tskey-auth-kAbCdEf1CNTRL-0123456789", "", true, true },         /* without its command */
        { "tskey-auth-kAbCdEf1CNTRL-0123456789 ", "", true, true },
        { "x tskey-api-k", "", true, true },
        { "ts.ha", "100.101.102.103", false, false },
        { "ts.status", "", false, false },
        { "ts.name", "kitchen", false, false },
        { "wifi.ssid", "home", false, false },
        { "tskey", "", false, false },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (ts_secret(cases[i].cmd, cases[i].value) != cases[i].secret || ts_holds_key(cases[i].cmd) != cases[i].key_in_cmd) {
            fprintf(stderr, "case %zu (%s): wrong\n", i, cases[i].cmd);
            exit(1);
        }
    }
    CHECK(!ts_secret(NULL, NULL) && !ts_holds_key(NULL) && !ts_holds_key(""));
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        return 2;
    }
    switch (atoi(argv[1])) {
    case 0: authkey(); break;
    case 1: ha_addresses(); break;
    case 2: other_commands(); break;
    case 3: forget(); break;
    case 4: settings(); break;
    case 5: status_text(); break;
    case 6: session_rules(); break;
    case 7: forwarding_hook(); break;
    case 8: time_floor(); break;
    case 9: misplaced_keys(); break;
    case 10: secrets(); break;
    default: return 2;
    }
    return 0;
}
