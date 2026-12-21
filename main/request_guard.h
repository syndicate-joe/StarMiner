/*
 * request_guard.h
 *
 * Small checks shared by the local TCP service (port 10800) and the Bluetooth
 * setup service. They do not depend on ESP-IDF, so they can be compiled and
 * tested on a host.
 *
 * Part of the StarMiner firmware, a modified version of ESP-Miner.
 * Licensed under the GNU General Public License v3.0, see LICENSE.
 */

#ifndef REQUEST_GUARD_H
#define REQUEST_GUARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Replies carry this value in place of a stored password. Current ESP-Miner
 * uses the same value in its web interface.
 */
#define REQUEST_GUARD_SECRET_MASK "*****"

/* The value a reply carries for a stored password: the mask, or "" when none is stored. */
static inline const char *request_guard_masked(const char *stored)
{
    return (stored != NULL && stored[0] != '\0') ? REQUEST_GUARD_SECRET_MASK : "";
}

/* True when a client sent the mask back. The stored value is then kept. */
static inline bool request_guard_is_mask(const char *value)
{
    return value != NULL && strcmp(value, REQUEST_GUARD_SECRET_MASK) == 0;
}

/*
 * True for an IPv4 address, in host byte order, in one of the private ranges
 * 10.0.0.0/8, 172.16.0.0/12 and 192.168.0.0/16. The AxeOS web interface
 * accepts the same ranges.
 */
static inline bool request_guard_ipv4_is_private(uint32_t address)
{
    return (address >= 0x0A000000u && address <= 0x0AFFFFFFu) ||
           (address >= 0xAC100000u && address <= 0xAC1FFFFFu) ||
           (address >= 0xC0A80000u && address <= 0xC0A8FFFFu);
}

/*
 * Parses "a.b.c.d", exactly `length` characters long, into host byte order.
 * A part is written without a leading zero, as a browser writes it.
 */
static inline bool request_guard_parse_ipv4(const char *text, size_t length, uint32_t *address)
{
    uint32_t result = 0;
    size_t pos = 0;

    for (int part = 0; part < 4; part++) {
        uint32_t value = 0;
        size_t digits = 0;
        const size_t first = pos;
        while (pos < length && digits < 3 && text[pos] >= '0' && text[pos] <= '9') {
            value = value * 10u + (uint32_t)(text[pos] - '0');
            pos++;
            digits++;
        }
        if (digits == 0 || value > 255u || (digits > 1 && text[first] == '0')) {
            return false;
        }
        result = (result << 8) | value;
        if (part < 3) {
            if (pos >= length || text[pos] != '.') {
                return false;
            }
            pos++;
        }
    }
    if (pos != length) {
        return false;
    }
    *address = result;
    return true;
}

/*
 * True for the origin "http://<private IPv4 address>", with an optional ":port"
 * from 1 to 65535.
 */
static inline bool request_guard_origin_value_allowed(const char *value, size_t length)
{
    static const char scheme[] = "http://";
    const size_t scheme_length = sizeof(scheme) - 1;

    if (length <= scheme_length || strncasecmp(value, scheme, scheme_length) != 0) {
        return false;
    }
    const char *host = value + scheme_length;
    const size_t host_length = length - scheme_length;

    size_t address_length = 0;
    while (address_length < host_length && host[address_length] != ':') {
        address_length++;
    }
    if (address_length < host_length) {
        const size_t port_digits = host_length - address_length - 1;
        uint32_t port = 0;
        if (port_digits == 0 || port_digits > 5 || host[address_length + 1] == '0') {
            return false;
        }
        for (size_t i = address_length + 1; i < host_length; i++) {
            if (host[i] < '0' || host[i] > '9') {
                return false;
            }
            port = port * 10u + (uint32_t)(host[i] - '0');
        }
        if (port > 65535u) {
            return false;
        }
    }

    uint32_t address = 0;
    return request_guard_parse_ipv4(host, address_length, &address) &&
           request_guard_ipv4_is_private(address);
}

/*
 * True for the name of a host on the local network: a name without a dot, or a
 * name under one of the domains that are in use on local networks only. Current
 * ESP-Miner treats the same names as local. A name may end with a dot.
 */
static inline bool request_guard_host_name_is_local(const char *name, size_t length)
{
    static const char *const suffixes[] = {
        ".local", ".lan", ".home", ".internal", ".localdomain", ".localhost", ".home.arpa",
    };

    if (length > 0 && name[length - 1] == '.') {
        length--;
    }
    if (length == 0 || length > 253) {
        return false;
    }

    bool has_dot = false;
    for (size_t i = 0; i < length; i++) {
        const char c = name[i];
        if (c == '.') {
            if (i == 0 || name[i - 1] == '.') {
                return false; /* a label is not empty */
            }
            has_dot = true;
        } else if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                     c == '-' || c == '_')) {
            return false;
        }
    }
    if (!has_dot) {
        return true;
    }
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
        const size_t suffix_length = strlen(suffixes[i]);
        if (length > suffix_length && strncasecmp(name + length - suffix_length, suffixes[i], suffix_length) == 0) {
            return true;
        }
    }
    return false;
}

/*
 * True for the Host header of a request that is addressed to the device on the
 * local network: an IPv4 address or a local name, with an optional ":port". An
 * empty value counts as a request without the header. A request that names a
 * public domain is refused: the device is reached by its address or by a local
 * name.
 */
static inline bool request_guard_host_value_allowed(const char *value, size_t length)
{
    if (length == 0) {
        return true;
    }

    /* an optional ":port" is one to five digits after the last colon */
    size_t host_length = length;
    while (host_length > 0 && value[host_length - 1] >= '0' && value[host_length - 1] <= '9') {
        host_length--;
    }
    if (host_length > 0 && value[host_length - 1] == ':') {
        const size_t port_digits = length - host_length;
        if (port_digits == 0 || port_digits > 5) {
            return false;
        }
        host_length--;
    } else {
        host_length = length; /* no port: the digits belong to the host */
    }

    uint32_t address = 0;
    return request_guard_parse_ipv4(value, host_length, &address) ||
           request_guard_host_name_is_local(value, host_length);
}

/* The form of a function that judges the value of one header. */
typedef bool (*request_guard_value_check)(const char *value, size_t length);

/*
 * Walks the head of an HTTP request: the request line and the headers, up to
 * the empty line. True when `check` accepts the value of every header called
 * `name`. A request without such a header passes.
 */
static inline bool request_guard_headers_pass(const char *request, size_t length, const char *name,
                                              request_guard_value_check check)
{
    const size_t name_length = strlen(name);
    size_t pos = 0;

    /* the request line is not a header */
    while (pos < length && request[pos] != '\n') {
        pos++;
    }
    pos++;

    while (pos < length) {
        size_t line_end = pos;
        while (line_end < length && request[line_end] != '\n') {
            line_end++;
        }
        size_t line_length = line_end - pos;
        if (line_length > 0 && request[pos + line_length - 1] == '\r') {
            line_length--;
        }
        if (line_length == 0) {
            break; /* the headers end here */
        }
        if (line_length > name_length && strncasecmp(request + pos, name, name_length) == 0) {
            /* the header name, then the colon; blanks between them are passed over */
            size_t colon = name_length;
            while (colon < line_length && (request[pos + colon] == ' ' || request[pos + colon] == '\t')) {
                colon++;
            }
            if (colon < line_length && request[pos + colon] == ':') {
                const char *value = request + pos + colon + 1;
                size_t value_length = line_length - colon - 1;
                while (value_length > 0 && (value[0] == ' ' || value[0] == '\t')) {
                    value++;
                    value_length--;
                }
                while (value_length > 0 && (value[value_length - 1] == ' ' || value[value_length - 1] == '\t')) {
                    value_length--;
                }
                if (!check(value, value_length)) {
                    return false;
                }
            }
        }
        pos = line_end + 1;
    }
    return true;
}

/*
 * Checks the Origin header of an HTTP request. A request without an Origin
 * header is allowed. A request with one is allowed only when the origin is a
 * private address, which is what a page served from the local network sends.
 */
static inline bool request_guard_origin_allowed(const char *request, size_t length)
{
    return request_guard_headers_pass(request, length, "Origin", request_guard_origin_value_allowed);
}

/*
 * Checks the Host header of an HTTP request. A request without a Host header is
 * allowed. A request with one is allowed when it names an IPv4 address or a
 * local name.
 */
static inline bool request_guard_host_allowed(const char *request, size_t length)
{
    return request_guard_headers_pass(request, length, "Host", request_guard_host_value_allowed);
}

/* True for a time of day: hour 0 to 23, minute and second 0 to 59. */
static inline bool request_guard_is_clock_time(int hour, int minute, int second)
{
    return hour >= 0 && hour <= 23 && minute >= 0 && minute <= 59 && second >= 0 && second <= 59;
}

/*
 * A command frame holds a head byte, a command byte, the payload length, the
 * payload and a checksum byte. True when `frame_length` bytes hold all of them.
 */
static inline bool request_guard_frame_complete(size_t frame_length, uint8_t payload_length)
{
    return frame_length >= 4u && (size_t)payload_length + 4u <= frame_length;
}

#ifdef __cplusplus
}
#endif

#endif /* REQUEST_GUARD_H */
