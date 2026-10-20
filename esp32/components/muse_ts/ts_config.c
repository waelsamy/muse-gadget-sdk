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

#include "ts_config.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/* ---- checks ---- */

static bool is_alnum(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

const char *ts_authkey_problem(const char *key)
{
    static const char *const not_auth[] = { "tskey-client-", "tskey-api-", "tskey-scim-", "tskey-webhook-" };
    size_t n = key ? strlen(key) : 0;
    if (n < TS_AUTHKEY_MIN || n >= TS_AUTHKEY_MAX || strncmp(key, "tskey-", 6) != 0) {
        return "error: not an auth key (tskey-...)";
    }
    for (size_t i = 0; i < n; i++) {
        if (!is_alnum(key[i]) && key[i] != '-' && key[i] != '_') {
            return "error: not an auth key (tskey-...)";
        }
    }
    for (size_t i = 0; i < sizeof(not_auth) / sizeof(not_auth[0]); i++) {
        if (!strncmp(key, not_auth[i], strlen(not_auth[i]))) {
            return "error: an OAuth or API secret, not an auth key";
        }
    }
    return NULL;
}

bool ts_authkey_ok(const char *key)
{
    return ts_authkey_problem(key) == NULL;
}

/* One label of a host name, n characters at s. */
static bool label_ok(const char *s, size_t n)
{
    if (n == 0 || n > 63 || s[0] == '-' || s[n - 1] == '-') {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (!is_alnum(s[i]) && s[i] != '-') {
            return false;
        }
    }
    return true;
}

bool ts_name_ok(const char *name)
{
    return name && label_ok(name, strlen(name));
}

bool ts_ip_in_tailnet(uint32_t ip)
{
    return (ip & 0xFFC00000u) == 0x64400000u;   /* 100.64.0.0/10 */
}

void ts_ip_str(uint32_t ip, char *out)
{
    snprintf(out, 16, "%u.%u.%u.%u", (unsigned)(ip >> 24), (unsigned)((ip >> 16) & 0xFF),
             (unsigned)((ip >> 8) & 0xFF), (unsigned)(ip & 0xFF));
}

/* A dotted quad, strictly: four numbers 0-255, no leading zeros. */
static bool parse_ipv4(const char *s, uint32_t *out)
{
    uint32_t ip = 0;
    for (int part = 0; part < 4; part++) {
        if (part > 0 && *s++ != '.') {
            return false;
        }
        if (*s < '0' || *s > '9' || (s[0] == '0' && s[1] >= '0' && s[1] <= '9')) {
            return false;
        }
        unsigned v = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9' && digits < 3) {
            v = v * 10 + (unsigned)(*s++ - '0');
            digits++;
        }
        if (v > 255) {
            return false;
        }
        ip = ip << 8 | v;
    }
    if (*s) {
        return false;
    }
    *out = ip;
    return true;
}

static bool starts_with(const char *s, const char *prefix)
{
    size_t n = strlen(prefix);
    for (size_t i = 0; i < n; i++) {
        if (lower(s[i]) != prefix[i]) {
            return false;
        }
    }
    return true;
}

const char *ts_ha_parse(const char *text, ts_ha_t *out)
{
    memset(out, 0, sizeof(*out));
    const char *p = text ? text : "";
    if (starts_with(p, "https://") || starts_with(p, "wss://")) {
        return "error: http:// (WireGuard encrypts it)";
    }
    if (starts_with(p, "http://")) {
        p += 7;
    } else if (starts_with(p, "ws://")) {
        p += 5;
    } else if (strstr(p, "://")) {
        return "error: http:// or ws:// only";
    }
    size_t n = strcspn(p, ":/");
    if (n == 0) {
        return "error: no address";
    }
    if (n >= sizeof(out->host)) {
        return "error: address too long";
    }
    for (size_t i = 0; i < n; i++) {
        out->host[i] = lower(p[i]);
    }
    p += n;
    unsigned long port = TS_HA_PORT;
    if (*p == ':') {
        p++;
        if (*p < '1' || *p > '9') {
            return "error: bad port";
        }
        port = 0;
        while (*p >= '0' && *p <= '9' && port <= 65535) {
            port = port * 10 + (unsigned long)(*p++ - '0');
        }
        if (port > 65535) {
            return "error: bad port";
        }
    }
    if (*p == '/') {
        p++;
    }
    if (*p) {
        return "error: host[:port] only";
    }
    out->port = (uint16_t)port;

    size_t len = strlen(out->host);
    if (out->host[len - 1] == '.') {
        out->host[--len] = '\0';   /* a fully qualified name's root */
    }
    if (strspn(out->host, "0123456789.") == len) {
        if (!parse_ipv4(out->host, &out->ip)) {
            return "error: not an IPv4 address";
        }
        if (!ts_ip_in_tailnet(out->ip)) {
            return "error: not a tailnet address (100.64.0.0/10)";
        }
        if (out->ip == 0x64646464u) {
            return "error: 100.100.100.100 is Tailscale's DNS";
        }
        out->is_ip = true;
        ts_ip_str(out->ip, out->host);
        return NULL;
    }
    for (const char *label = out->host;;) {
        const char *dot = strchr(label, '.');
        size_t ln = dot ? (size_t)(dot - label) : strlen(label);
        if (!label_ok(label, ln)) {
            return "error: not a host name";
        }
        if (!dot) {
            break;
        }
        label = dot + 1;
    }
    return NULL;
}

int ts_ha_format(const ts_ha_t *ha, char *out, size_t len)
{
    return snprintf(out, len, "%s:%u", ha->host, (unsigned)ha->port);
}

int ts_url(uint32_t ip, uint16_t port, char *out, size_t len)
{
    char a[16];
    ts_ip_str(ip, a);
    return snprintf(out, len, "http://%s:%u", a, (unsigned)port);
}

/* ---- Home Assistant's URLs and secrets ---- */

static bool is_space(char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r');
}

/* A numeric host as lwIP's resolver takes it (ip4addr_aton(), 32-bit arithmetic and all): one to four
 * parts, each decimal, octal (a leading 0) or hex (0x), the last one filling the rest of the address. */
static bool parse_aton(const char *s, uint32_t *out)
{
    uint32_t parts[3];
    int n = 0;
    uint32_t v;
    for (;;) {
        if (*s < '0' || *s > '9') {
            return false;
        }
        unsigned base = 10;
        if (*s == '0') {
            s++;
            base = 8;
            if (*s == 'x' || *s == 'X') {
                base = 16;
                s++;
            }
        }
        for (v = 0;; s++) {
            char c = lower(*s);
            unsigned d = 16;   /* not a digit */
            if (c >= '0' && c <= '9') {
                d = (unsigned)(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                d = (unsigned)(c - 'a' + 10);
            }
            if (d >= base) {
                break;
            }
            v = v * base + d;
        }
        if (*s != '.') {
            break;
        }
        if (n == 3) {
            return false;
        }
        parts[n++] = v;
        s++;
    }
    if (*s && !is_space(*s)) {
        return false;
    }
    for (int i = 0; i < n; i++) {
        if (parts[i] > 0xFF) {
            return false;
        }
    }
    if ((n == 1 && v > 0xFFFFFFu) || (n == 2 && v > 0xFFFFu) || (n == 3 && v > 0xFFu)) {
        return false;
    }
    for (int i = 0; i < n; i++) {
        v |= parts[i] << (24 - 8 * i);
    }
    *out = v;
    return true;
}

/* What lwIP would connect to for url's host: *ip (host order) for an IPv4 address in any form it takes or
 * an IPv4-mapped IPv6 literal, *ts_v6 for an IPv6 literal in Tailscale's range. False for a name. */
static bool url_host_ip(const char *url, uint32_t *ip, bool *ts_v6)
{
    *ts_v6 = false;
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    size_t authority = strcspn(p, "/?#");
    for (size_t i = authority; i > 0; i--) {   /* past any user:password@ */
        if (p[i - 1] == '@') {
            p += i;
            authority -= i;
            break;
        }
    }
    bool literal6 = *p == '[';
    size_t n;
    if (literal6) {
        const char *end = memchr(p, ']', authority);
        if (!end) {
            return false;
        }
        p++;
        n = (size_t)(end - p);
    } else {
        n = strcspn(p, ":/?#");
    }
    char host[TS_HOST_MAX];
    if (n == 0 || n >= sizeof(host)) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        host[i] = lower(p[i]);
    }
    host[n] = '\0';
    if (!literal6) {
        return parse_aton(host, ip);
    }
    if (starts_with(host, "fd7a:115c:a1e0:")) {
        *ts_v6 = true;
        return true;
    }
    return starts_with(host, "::ffff:") && parse_aton(host + 7, ip);
}

bool ts_url_allowed(const char *url, const char *tunnel_url)
{
    if (!url || !(starts_with(url, "ws://") || starts_with(url, "http://") || !strstr(url, "://"))) {
        return true;   /* TLS checks Home Assistant's certificate; other schemes aren't Home Assistant's */
    }
    uint32_t ip = 0, tunnel = 0;
    bool v6 = false, tunnel_v6 = false;
    if (!url_host_ip(url, &ip, &v6)) {
        return true;
    }
    if (v6) {
        return false;
    }
    if (!ts_ip_in_tailnet(ip)) {
        return true;
    }
    return tunnel_url && *tunnel_url && url_host_ip(tunnel_url, &tunnel, &tunnel_v6) && !tunnel_v6 && tunnel == ip;
}

bool ts_holds_key(const char *text)
{
    for (const char *p = text; p && *p; p++) {
        if (starts_with(p, "tskey-")) {
            return true;
        }
    }
    return false;
}

bool ts_secret(const char *cmd, const char *value)
{
    const char *c = cmd ? cmd : "";
    while (is_space(*c)) {
        c++;
    }
    return starts_with(c, "ts.auth") || ts_holds_key(cmd) || ts_holds_key(value);
}

/* ---- settings ---- */

static void load_str(const ts_store_t *st, const char *key, const char *seed, char *out, size_t len)
{
    int r = st->get_str(st->ctx, key, out, len);
    if (r == 1) {
        strlcpy(out, seed ? seed : "", len);
    } else if (r != 0) {
        out[0] = '\0';
    }
}

void ts_settings_load(const ts_store_t *st, const char *seed_key, const char *seed_ha, const char *seed_name,
                      ts_settings_t *out)
{
    memset(out, 0, sizeof(*out));
    load_str(st, TS_KEY_AUTHKEY, seed_key, out->authkey, sizeof(out->authkey));
    if (out->authkey[0] && !ts_authkey_ok(out->authkey)) {
        memset(out->authkey, 0, sizeof(out->authkey));
    }
    char ha[TS_HA_MAX];
    load_str(st, TS_KEY_HA, seed_ha, ha, sizeof(ha));
    if (ha[0] && ts_ha_parse(ha, &out->ha) != NULL) {
        memset(&out->ha, 0, sizeof(out->ha));
    }
    load_str(st, TS_KEY_NAME, seed_name, out->name, sizeof(out->name));
    if (out->name[0] && !ts_name_ok(out->name)) {
        out->name[0] = '\0';
    }
    for (char *c = out->name; *c; c++) {
        *c = lower(*c);
    }
    uint8_t v = 1;
    out->enabled = st->get_u8(st->ctx, TS_KEY_EN, &v) != 0 || v != 0;
    out->joined = st->get_u8(st->ctx, TS_KEY_JOINED, &v) == 0 && v == 1;
}

bool ts_can_start(bool has_key, bool joined)
{
    return has_key || joined;
}

bool ts_sends_key(bool has_key, bool joined, bool key_turn)
{
    return has_key && (!joined || key_turn);
}

ts_way_t ts_next_way(bool has_key, bool joined, bool key_turn, bool refused_key, bool refused_node)
{
    bool key_ok = has_key && !refused_key;
    bool node_ok = joined && !refused_node;
    if (ts_sends_key(has_key, joined, key_turn)) {
        return key_ok ? TS_WAY_KEY : node_ok ? TS_WAY_NODE : TS_WAY_NONE;
    }
    return node_ok ? TS_WAY_NODE : key_ok && joined ? TS_WAY_KEY : TS_WAY_NONE;
}

bool ts_floor_due(uint64_t now_s, uint32_t stored, uint32_t *next)
{
    if (!now_s || now_s + TS_FLOOR_AHEAD_S / 2 < stored || now_s + TS_FLOOR_AHEAD_S > UINT32_MAX) {
        return false;
    }
    *next = (uint32_t)(now_s + TS_FLOOR_AHEAD_S);
    return true;
}

/* ---- setup commands ---- */

static void apply(const ts_hooks_t *hooks, unsigned what)
{
    if (hooks && hooks->apply) {
        hooks->apply(hooks->ctx, what);
    }
}

bool ts_command(const ts_store_t *st, const ts_hooks_t *hooks, const char *cmd, const char *value, char *res,
                size_t len)
{
    if (strncmp(cmd, "ts.", 3) != 0) {
        return false;
    }
    const char *c = cmd + 3;
    const char *v = value ? value : "";
    char buf[TS_HA_MAX + 16];
    const char *out = "ok";
    if (!strcmp(c, "authkey")) {
        /* Never echoed: no answer below holds any of v. One write, so it's saved or it isn't: the
         * task sends a new key on its next session (TS_APPLY_KEY) whether or not the panel joined. */
        const char *problem = *v ? ts_authkey_problem(v) : NULL;
        if (problem) {
            out = problem;
        } else if (st->set_str(st->ctx, TS_KEY_AUTHKEY, v) != 0) {
            out = "error: not saved";
        } else {
            apply(hooks, TS_APPLY_KEY);
            out = *v ? "ok: saved" : "ok: cleared";
        }
    } else if (!strcmp(c, "ha")) {
        ts_ha_t ha;
        const char *err = *v ? ts_ha_parse(v, &ha) : NULL;
        if (err) {
            out = err;
        } else {
            char stored[TS_HA_MAX] = "";
            if (*v) {
                ts_ha_format(&ha, stored, sizeof(stored));
            }
            if (st->set_str(st->ctx, TS_KEY_HA, stored) != 0) {
                out = "error: not saved";
            } else {
                apply(hooks, TS_APPLY_HA);
                if (!*v) {
                    out = "ok: none";
                } else if (snprintf(buf, sizeof(buf), "ok: http://%s", stored) < (int)len) {
                    out = buf;
                } else {
                    out = "ok: saved (ts.status shows it)";   /* a long name: never a cut-off URL */
                }
            }
        }
    } else if (!strcmp(c, "name")) {
        char name[TS_NAME_MAX] = "";
        if (*v && !ts_name_ok(v)) {
            out = "error: letters, digits and '-' only";
        } else {
            for (size_t i = 0; v[i] && i < sizeof(name) - 1; i++) {
                name[i] = lower(v[i]);
            }
            if (st->set_str(st->ctx, TS_KEY_NAME, name) != 0) {
                out = "error: not saved";
            } else {
                apply(hooks, TS_APPLY_NAME);
            }
        }
    } else if (!strcmp(c, "up") || !strcmp(c, "down")) {
        if (st->set_u8(st->ctx, TS_KEY_EN, c[0] == 'u') != 0) {
            out = "error: not saved";
        } else {
            apply(hooks, TS_APPLY_EN);
        }
    } else if (!strcmp(c, "status")) {
        if (hooks && hooks->status) {
            hooks->status(hooks->ctx, res, len);
        } else {
            snprintf(res, len, "off");
        }
        return true;
    } else if (!strcmp(c, "forget")) {
        uint8_t en = 1;
        bool down = st->get_u8(st->ctx, TS_KEY_EN, &en) == 0 && en == 0;
        if (st->erase_all(st->ctx) != 0) {
            out = "error: not erased";
        } else {
            /* Left means left: a key seed would join again at once as a new machine (a stored empty key wins
             * over it), and a panel that was down stays down. */
            bool kept = st->set_str(st->ctx, TS_KEY_AUTHKEY, "") == 0 && (!down || st->set_u8(st->ctx, TS_KEY_EN, 0) == 0);
            apply(hooks, TS_APPLY_FORGET);
            out = kept ? "ok: leaving the tailnet" : "error: leaving, but a key seed may join again";
        }
    } else {
        out = "error: unknown ts command";
    }
    snprintf(res, len, "%s", out);
    return true;
}

/* ---- status ---- */

/* Only what's safe in a JSON string anywhere: quotes, backslashes and control characters become '?'. */
static void json_safe(char *dst, const char *src, size_t len)
{
    size_t i = 0;
    for (; src && src[i] && i + 1 < len; i++) {
        dst[i] = src[i] == '"' || src[i] == '\\' || (unsigned char)src[i] < 0x20 ? '?' : src[i];
    }
    dst[i] = '\0';
}

int ts_status_json(const ts_status_t *s, char *out, size_t len)
{
    char ip[16] = "", ha_ip[16] = "", name[sizeof(s->name)], code[sizeof(s->derp_code)], ha[TS_HA_MAX];
    if (s->ip) {
        ts_ip_str(s->ip, ip);
    }
    if (s->ha_ip) {
        ts_ip_str(s->ha_ip, ha_ip);
    }
    json_safe(name, s->name, sizeof(name));
    json_safe(code, s->derp_code, sizeof(code));
    json_safe(ha, s->ha, sizeof(ha));
    return snprintf(out, len,
                    "{\"state\":\"%s\",\"enabled\":%s,\"key\":%s,\"joined\":%s,\"ip\":\"%s\",\"name\":\"%s\","
                    "\"derp\":{\"region\":%u,\"code\":\"%s\"},\"peers\":%d,"
                    "\"ha\":{\"addr\":\"%s\",\"ip\":\"%s\",\"peer\":\"%s\",\"url\":\"%s\"},"
                    "\"time\":{\"synced\":%s,\"server\":\"%s\"},\"key_expiry\":%" PRId64 ","
                    "\"mem\":{\"internal\":%" PRIu32 ",\"internal_min\":%" PRIu32 ",\"psram\":%" PRIu32 "}}",
                    s->state ? s->state : "off", s->enabled ? "true" : "false", s->key ? "true" : "false",
                    s->joined ? "true" : "false", ip, name, (unsigned)s->derp, code, s->peers, ha, ha_ip,
                    s->ha_path ? s->ha_path : "", s->ha_url, s->clock ? "true" : "false",
                    s->time_server ? s->time_server : "", s->key_expiry, s->internal_free, s->internal_min,
                    s->psram_free);
}

int ts_status_line(const ts_status_t *s, char *out, size_t len)
{
    const char *state = s->state ? s->state : "off";
    if (!s->ip) {
        return snprintf(out, len, "%s", state);
    }
    char ip[16], code[sizeof(s->derp_code)];
    ts_ip_str(s->ip, ip);
    json_safe(code, s->derp_code, sizeof(code));
    return snprintf(out, len, "%s %s %s %d peers", state, ip, code[0] ? code : "-", s->peers);
}
