/**
 * @file wireguard-platform-esp32.c
 * @brief ESP32 platform implementation for wireguard-lwip
 */

#include "wireguard-platform.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"   // Muse: the timestamp's spinlock
#include "lwip/sys.h"
#include <string.h>
#include <sys/time.h>

/* ============================================================================
 * Time Functions
 * ========================================================================== */

uint32_t wireguard_sys_now() {
    // Use lwIP's built-in time function
    return sys_now();
}

// Muse: the timestamp never goes back, across restarts too. It is the greatest
// of the wall clock (once set), the app's floor plus the uptime since it was
// given (wireguard_platform_set_time_floor(): the app keeps one in NVS, for a
// restart where SNTP can't set the clock) and the last one handed out plus a
// microsecond. The clock and the uptime are read outside the spinlock.
static portMUX_TYPE s_time_lock = portMUX_INITIALIZER_UNLOCKED;
static uint64_t s_floor_us;     // Unix time in µs as of s_floor_set_us of uptime; 0: none
static int64_t s_floor_set_us;
static uint64_t s_last_us;      // the last timestamp handed out, Unix µs

// The wall clock in Unix µs, or 0 while it isn't set (still before 2020).
static uint64_t wall_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if (tv.tv_sec < 1577836800) { /* 2020-01-01 */
        return 0;
    }
    return (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
}

// Under s_time_lock: the greater of the wall clock and the floor, 0 for neither.
static uint64_t floor_or_wall_us(uint64_t wall, int64_t up) {
    if (s_floor_us) {
        uint64_t floor = s_floor_us + (uint64_t)(up - s_floor_set_us);
        if (floor > wall) {
            return floor;
        }
    }
    return wall;
}

void wireguard_platform_set_time_floor(uint64_t unix_seconds) {
    int64_t up = esp_timer_get_time();
    portENTER_CRITICAL(&s_time_lock);
    s_floor_us = unix_seconds * 1000000ULL;
    s_floor_set_us = up;
    portEXIT_CRITICAL(&s_time_lock);
}

uint64_t wireguard_platform_time_now(void) {
    uint64_t wall = wall_us();
    int64_t up = esp_timer_get_time();
    portENTER_CRITICAL(&s_time_lock);
    uint64_t t = floor_or_wall_us(wall, up);
    if (t < s_last_us) {
        t = s_last_us;   // stamps from the uptime count too: a floor past them still helps
    }
    portEXIT_CRITICAL(&s_time_lock);
    return t / 1000000ULL;
}

void wireguard_tai64n_now(uint8_t *output) {
    // TAI64N format: 8 bytes seconds + 4 bytes nanoseconds.
    //
    // This must be wall-clock time, not uptime. A peer keeps the greatest
    // timestamp it has seen from us and rejects any handshake initiation whose
    // timestamp is not greater (replay protection, WireGuard spec 5.1). With
    // uptime, every reboot restarts the counter near zero, so the peer rejects
    // us with "handshake replay" until our uptime passes the previous session's
    // — a device that ran for hours cannot reconnect at all after a reboot.
    // The system clock is expected to be set (e.g. by SNTP) before connecting.
    // Before it is (still in 1970), fall back to uptime: no worse than before.
    // Muse: or to the app's floor, and never to less than the last one.
    uint64_t wall = wall_us();
    int64_t up = esp_timer_get_time();
    portENTER_CRITICAL(&s_time_lock);
    uint64_t now_us = floor_or_wall_us(wall, up);
    if (!now_us) {
        now_us = (uint64_t)up;
    }
    if (now_us <= s_last_us) {
        now_us = s_last_us + 1;
    }
    s_last_us = now_us;
    portEXIT_CRITICAL(&s_time_lock);
    uint64_t seconds = now_us / 1000000ULL;
    uint32_t nanoseconds = (uint32_t)(now_us % 1000000ULL) * 1000;

    // TAI64 starts at 1970-01-01 00:00:10 TAI (Unix epoch + 10 seconds)
    // Add TAI offset: 2^62 + Unix time
    seconds += 0x400000000000000AULL;

    // Write in big-endian format
    output[0] = (seconds >> 56) & 0xFF;
    output[1] = (seconds >> 48) & 0xFF;
    output[2] = (seconds >> 40) & 0xFF;
    output[3] = (seconds >> 32) & 0xFF;
    output[4] = (seconds >> 24) & 0xFF;
    output[5] = (seconds >> 16) & 0xFF;
    output[6] = (seconds >> 8) & 0xFF;
    output[7] = seconds & 0xFF;

    output[8] = (nanoseconds >> 24) & 0xFF;
    output[9] = (nanoseconds >> 16) & 0xFF;
    output[10] = (nanoseconds >> 8) & 0xFF;
    output[11] = nanoseconds & 0xFF;
}

/* ============================================================================
 * Random Number Generation
 * ========================================================================== */

void wireguard_random_bytes(void *bytes, size_t size) {
    // Use ESP32 hardware RNG
    esp_fill_random(bytes, size);
}

/* ============================================================================
 * Load Management
 * ========================================================================== */

bool wireguard_is_under_load() {
    // For now, always return false (not under load)
    // Could be enhanced to check:
    // - Free heap memory
    // - CPU usage
    // - Number of active connections
    return false;
}
