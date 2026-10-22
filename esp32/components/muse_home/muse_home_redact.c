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

#include "muse_home_redact.h"

#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define TAILNET_MASK "100.x.y.z"
#define TAILNET6 "fd7a:115c:a1e0:"
#define NUMERIC_MASK "x.x.x.x"
#define ALNUM "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"
#define SECRET_RUN 40         /* base64url characters in a row: more than a UUID (36) or an area id of old (32) */
#define SECRET_MIXED_RUN 20   /* letters and digits in a row, capitals, small letters and digits among them */
#define LABEL_MAX 63
#define HOST_CHECK_MAX 255    /* past any host a setting keeps (MUSE_HOST_MAX) */

/* text[at, at + n) becomes mask, which is no longer than n. */
static void put(char *text, size_t at, size_t n, const char *mask)
{
    size_t m = strlen(mask);
    memmove(text + at + m, text + at + n, strlen(text + at + n) + 1);
    memcpy(text + at, mask, m);
}

static bool digit(char c)
{
    return c >= '0' && c <= '9';
}

static bool host_char(char c)
{
    return isalnum((unsigned char)c) || c == '.' || c == '-' || c == '_';
}

/* Up to three digits from *p making lo..hi. */
static bool octet(const char **p, int lo, int hi)
{
    int n = 0, k = 0;
    while (k < 3 && digit(**p)) {
        n = n * 10 + *(*p)++ - '0';
        k++;
    }
    return k && n >= lo && n <= hi;
}

/* Four decimal parts of 0-255, none with a leading zero. */
static bool dotted_quad(const char *s, size_t n)
{
    const char *end = s + n;
    for (int part = 0; part < 4; part++) {
        if (part && (s == end || *s++ != '.')) {
            return false;
        }
        const char *start = s;
        int v = 0;
        while (s < end && digit(*s) && s - start < 3) {
            v = v * 10 + *s++ - '0';
        }
        if (s == start || v > 255 || (*start == '0' && s - start > 1)) {
            return false;
        }
    }
    return s == end;
}

/* Up to the last '@' after the scheme; without one only a "user:password@", as an SSID or a host may hold an '@' of
 * its own. */
static void strip_userinfo(char *text)
{
    char *scheme = strstr(text, "://");
    char *host = scheme ? scheme + 3 : text;
    char *at = strrchr(host, '@');
    if (at && (scheme || memchr(host, ':', (size_t)(at - host)))) {
        memmove(host, at + 1, strlen(at + 1) + 1);
    }
}

/* The host, after any scheme and up to a port or a path: digits, hex digits, 'x' and dots starting with a digit, and
 * not a plain dotted quad. NUMERIC_MASK, or "x" where it wouldn't fit. */
static void mask_numeric_host(char *text)
{
    char *scheme = strstr(text, "://");
    char *host = scheme ? scheme + 3 : text;
    size_t n = strcspn(host, ":/?#");
    if (!n || !digit(*host) || strspn(host, "0123456789abcdefABCDEFxX.") < n || dotted_quad(host, n) ||
        (!scheme && strchr(host, ':') != strrchr(host, ':'))) {   /* a bare IPv6 address, not a host and a port */
        return;
    }
    put(text, (size_t)(host - text), n, n >= strlen(NUMERIC_MASK) ? NUMERIC_MASK : "x");
}

static void mask_tailnet(char *text)
{
    for (char *s = text; (s = strstr(s, "100.")) != NULL; s++) {
        const char *p = s + 4;
        if ((s == text || !digit(s[-1])) && octet(&p, 64, 127) && *p++ == '.' && octet(&p, 0, 255) && *p++ == '.' &&
            octet(&p, 0, 255) && !digit(*p)) {
            put(text, (size_t)(s - text), (size_t)(p - s), TAILNET_MASK);
        }
    }
}

/* What follows Tailscale's IPv6 prefix, in each address in it. */
static void mask_tailnet6(char *text)
{
    size_t k = strlen(TAILNET6);
    for (char *s = text; *s; s++) {
        if (strncasecmp(s, TAILNET6, k) || (s > text && (isxdigit((unsigned char)s[-1]) || s[-1] == ':'))) {
            continue;
        }
        char *e = s + k;
        while (isxdigit((unsigned char)*e) || *e == ':' || *e == '.') {
            e++;
        }
        if (e > s + k) {
            put(text, (size_t)(s + k - text), (size_t)(e - s - k), "x");
        }
        s += k - 1;
    }
}

/* Each host name ending in suffix (a trailing dot aside): what comes before the suffix as "x". */
static void mask_suffix(char *text, const char *suffix)
{
    size_t k = strlen(suffix);
    for (size_t i = 0; text[i]; i++) {
        if (!host_char(text[i]) || (i && host_char(text[i - 1]))) {
            continue;
        }
        size_t n = 0;
        while (host_char(text[i + n])) {
            n++;
        }
        size_t t = text[i + n - 1] == '.' ? n - 1 : n;
        if (t > k && !strncasecmp(text + i + t - k, suffix, k)) {
            put(text, i, t - k, "x");
        }
    }
}

void muse_home_redact(char *text, bool url)
{
    if (url) {
        strip_userinfo(text);
        mask_numeric_host(text);
    }
    mask_tailnet(text);
    mask_tailnet6(text);
    mask_suffix(text, ".ts.net");
    mask_suffix(text, ".nabu.casa");
}

/* Whether a run of characters from set in text is at least min long and, with mixed, holds capitals, small letters
 * and digits. */
static bool long_run(const char *text, const char *set, size_t min, bool mixed)
{
    for (const char *s = text; *s; s++) {
        size_t n = strspn(s, set);
        bool upper = false, lower = false, digits = false;
        for (size_t i = 0; i < n; i++) {
            upper = upper || isupper((unsigned char)s[i]);
            lower = lower || islower((unsigned char)s[i]);
            digits = digits || digit(s[i]);
        }
        if (n >= min && (!mixed || (upper && lower && digits))) {
            return true;
        }
        s += n;
        if (!*s) {
            break;
        }
    }
    return false;
}

/* The prefixes, or a SECRET_RUN of run_chars, or a SECRET_MIXED_RUN of letters and digits mixing all three kinds. */
static bool looks_secret(const char *text, const char *run_chars)
{
    static const char *const prefixes[] = { "mgst_", "tskey-" };
    for (const char *s = text; *s; s++) {
        for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
            if (!strncasecmp(s, prefixes[i], strlen(prefixes[i]))) {
                return true;
            }
        }
    }
    return long_run(text, run_chars, SECRET_RUN, false) || long_run(text, ALNUM, SECRET_MIXED_RUN, true);
}

bool muse_home_looks_secret(const char *text)
{
    return looks_secret(text, ALNUM "-_");
}

bool muse_home_name_looks_secret(const char *text)
{
    return looks_secret(text, ALNUM "_");
}

/* The code point of the UTF-8 character at s, its length in *n: 0 where none starts there (a stray or cut
 * continuation byte, an overlong form, a surrogate, past U+10FFFF), as the Settings row's Wi-Fi name reads it. */
static uint32_t utf8_char(const unsigned char *s, size_t *n)
{
    static const uint32_t least[] = { 0, 0, 0x80, 0x800, 0x10000 };   /* below it, an overlong form */
    size_t k = *s < 0x80 ? 1 : (*s & 0xe0) == 0xc0 ? 2 : (*s & 0xf0) == 0xe0 ? 3 : (*s & 0xf8) == 0xf0 ? 4 : 0;
    uint32_t c = k == 1 ? *s : *s & (0x7f >> k);
    for (size_t i = 1; i < k; i++) {
        if ((s[i] & 0xc0) != 0x80) {
            k = 0;
            break;
        }
        c = c << 6 | (s[i] & 0x3f);
    }
    *n = k && c >= least[k] && c <= 0x10ffff && (c < 0xd800 || c > 0xdfff) ? k : 0;
    return c;
}

bool muse_home_has_control(const char *text, bool utf8)
{
    for (const unsigned char *s = (const unsigned char *)text; *s;) {
        size_t n;
        uint32_t c = utf8_char(s, &n);
        if (!n) {
            if (utf8) {
                return true;
            }
            s++;
            continue;
        }
        if (c < 0x20 || (c >= 0x7f && c < 0xa0) || c == 0x2028 || c == 0x2029) {
            return true;
        }
        s += n;
    }
    return false;
}

const char *muse_home_ssid_shown(const char *ssid, char *buf, size_t len)
{
    char redacted[33];   /* an SSID's 32 bytes */
    size_t n = strlen(ssid);
    bool odd = strchr(ssid, '=') || muse_home_has_control(ssid, true) || muse_home_looks_secret(ssid) ||
               n >= sizeof(redacted);
    if (!odd) {
        memcpy(redacted, ssid, n + 1);
        muse_home_redact(redacted, false);
        odd = strcmp(redacted, ssid) != 0;
    }
    if (!odd) {
        return ssid;
    }
    snprintf(buf, len, "(%u characters)", (unsigned)n);
    return buf;
}

bool muse_home_host_ok(const char *host, size_t n)
{
    if (memchr(host, ':', n)) {
        size_t colons = 0;
        for (size_t i = 0; i < n; i++) {
            if (!isxdigit((unsigned char)host[i]) && host[i] != ':' && host[i] != '.') {
                return false;
            }
            colons += host[i] == ':';
        }
        return colons >= 2;
    }
    if (n && host[n - 1] == '.') {
        n--;
    }
    for (size_t i = 0;; i++) {
        size_t k = 0;
        while (i + k < n && (isalnum((unsigned char)host[i + k]) || host[i + k] == '-')) {
            k++;
        }
        if (!k || k > LABEL_MAX || host[i] == '-' || host[i + k - 1] == '-') {
            return false;
        }
        i += k;
        if (i == n) {
            return true;
        }
        if (host[i] != '.') {
            return false;
        }
    }
}

const char *muse_home_hatch_host_error(const char *host)
{
    char shown[HOST_CHECK_MAX + 1];
    size_t n = strlen(host);
    if (!n) {
        return NULL;
    }
    if (n > HOST_CHECK_MAX || !muse_home_host_ok(host, n)) {
        return "error: not a host name";
    }
    if (muse_home_name_looks_secret(host)) {
        return "error: looks like a secret";
    }
    memcpy(shown, host, n + 1);
    muse_home_redact(shown, false);
    if (strcmp(shown, host)) {
        return "error: private address, not a Muse server";
    }
    muse_home_redact(shown, true);
    return strcmp(shown, host) ? "error: not a host name" : NULL;
}

const char *muse_home_hatch_vm_error(const char *vm)
{
    static const size_t groups[] = { 8, 4, 4, 4, 12 };
    const size_t count = sizeof(groups) / sizeof(groups[0]);
    if (!*vm) {
        return NULL;
    }
    for (size_t i = 0; i < count; i++) {
        if (strspn(vm, "0123456789abcdefABCDEF") != groups[i]) {
            return "error: not a VM id";
        }
        vm += groups[i];
        if (*vm != (i + 1 < count ? '-' : '\0')) {
            return "error: not a VM id";
        }
        vm += *vm == '-';
    }
    return NULL;
}
