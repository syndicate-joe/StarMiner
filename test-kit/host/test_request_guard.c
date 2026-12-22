/* Cases for the functions of main/request_guard.h. They run on the computer, see run.sh.
 *
 * Every input is copied into a heap block of its exact size, so that the address sanitizer reports a
 * read past the given length.
 *
 * Copyright (C) 2026 StarMiner, https://github.com/ustarminer
 * Written by SatSmith, https://github.com/satsmith
 * SPDX-License-Identifier: GPL-3.0-only */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include "request_guard.h"

static int failures = 0;
static int checks = 0;

#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL line %d: %s\n", __LINE__, #cond); } } while (0)

static bool origin_of(const char *head)
{
    size_t n = strlen(head);
    char *exact = malloc(n ? n : 1);
    memcpy(exact, head, n);
    bool r = request_guard_origin_allowed(exact, n);
    free(exact);
    return r;
}

static bool host_of(const char *head)
{
    size_t n = strlen(head);
    char *exact = malloc(n ? n : 1);
    memcpy(exact, head, n);
    bool r = request_guard_host_allowed(exact, n);
    free(exact);
    return r;
}

static bool local_name(const char *text)
{
    size_t n = strlen(text);
    char *exact = malloc(n ? n : 1);
    memcpy(exact, text, n);
    bool r = request_guard_host_name_is_local(exact, n);
    free(exact);
    return r;
}

static bool ipv4_of(const char *text, uint32_t *out)
{
    size_t n = strlen(text);
    char *exact = malloc(n ? n : 1);
    memcpy(exact, text, n);
    bool r = request_guard_parse_ipv4(exact, n, out);
    free(exact);
    return r;
}

#define IP(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))
#define GET "GET /api/v1/info HTTP/1.1\r\nHost: 192.168.1.50:10800\r\n"
#define END "\r\n"

int main(void)
{
    /* masked values */
    CHECK(strcmp(request_guard_masked(NULL), "") == 0);
    CHECK(strcmp(request_guard_masked(""), "") == 0);
    CHECK(strcmp(request_guard_masked("x"), "*****") == 0);
    CHECK(strcmp(request_guard_masked("a long stored value"), "*****") == 0);
    CHECK(request_guard_is_mask("*****"));
    CHECK(!request_guard_is_mask("****"));
    CHECK(!request_guard_is_mask("******"));
    CHECK(!request_guard_is_mask(""));
    CHECK(!request_guard_is_mask(NULL));
    CHECK(!request_guard_is_mask("***** "));

    /* private ranges, at their borders */
    CHECK(request_guard_ipv4_is_private(IP(10, 0, 0, 0)));
    CHECK(request_guard_ipv4_is_private(IP(10, 255, 255, 255)));
    CHECK(!request_guard_ipv4_is_private(IP(9, 255, 255, 255)));
    CHECK(!request_guard_ipv4_is_private(IP(11, 0, 0, 0)));
    CHECK(request_guard_ipv4_is_private(IP(172, 16, 0, 0)));
    CHECK(request_guard_ipv4_is_private(IP(172, 31, 255, 255)));
    CHECK(!request_guard_ipv4_is_private(IP(172, 15, 255, 255)));
    CHECK(!request_guard_ipv4_is_private(IP(172, 32, 0, 0)));
    CHECK(request_guard_ipv4_is_private(IP(192, 168, 0, 0)));
    CHECK(request_guard_ipv4_is_private(IP(192, 168, 4, 2)));
    CHECK(request_guard_ipv4_is_private(IP(192, 168, 255, 255)));
    CHECK(!request_guard_ipv4_is_private(IP(192, 167, 255, 255)));
    CHECK(!request_guard_ipv4_is_private(IP(192, 169, 0, 0)));
    CHECK(!request_guard_ipv4_is_private(0u));
    CHECK(!request_guard_ipv4_is_private(0xFFFFFFFFu));
    CHECK(!request_guard_ipv4_is_private(IP(127, 0, 0, 1)));
    CHECK(!request_guard_ipv4_is_private(IP(169, 254, 1, 1)));
    CHECK(!request_guard_ipv4_is_private(IP(100, 64, 0, 1)));
    CHECK(!request_guard_ipv4_is_private(IP(8, 8, 8, 8)));

    /* address parser */
    uint32_t a = 0;
    CHECK(ipv4_of("192.168.1.20", &a) && a == IP(192, 168, 1, 20));
    CHECK(ipv4_of("10.0.0.1", &a) && a == IP(10, 0, 0, 1));
    CHECK(ipv4_of("255.255.255.255", &a) && a == 0xFFFFFFFFu);
    CHECK(ipv4_of("0.0.0.0", &a) && a == 0u);
    CHECK(!ipv4_of("", &a));
    CHECK(!ipv4_of("1.2.3", &a));
    CHECK(!ipv4_of("1.2.3.", &a));
    CHECK(!ipv4_of("1.2.3.4.", &a));
    CHECK(!ipv4_of("1.2.3.4.5", &a));
    CHECK(!ipv4_of("256.1.1.1", &a));
    CHECK(!ipv4_of("1.2.3.999", &a));
    CHECK(!ipv4_of("1234.1.1.1", &a));
    CHECK(!ipv4_of("1..2.3", &a));
    CHECK(!ipv4_of(".1.2.3", &a));
    CHECK(!ipv4_of("1.2.3.4 ", &a));
    CHECK(!ipv4_of(" 1.2.3.4", &a));
    CHECK(!ipv4_of("1.2.3.4x", &a));
    CHECK(!ipv4_of("0x0a.1.1.1", &a));
    CHECK(!ipv4_of("-1.2.3.4", &a));
    CHECK(!ipv4_of("a.b.c.d", &a));
    CHECK(!ipv4_of("010.0.0.1", &a));
    CHECK(!ipv4_of("10.00.0.1", &a));
    CHECK(!ipv4_of("192.168.01.1", &a));
    CHECK(!ipv4_of("192.168.1.001", &a));
    CHECK(ipv4_of("192.168.0.10", &a) && a == IP(192, 168, 0, 10));
    CHECK(ipv4_of("100.200.0.0", &a) && a == IP(100, 200, 0, 0));

    /* origin: allowed */
    CHECK(origin_of(GET END));
    CHECK(origin_of(GET "Origin: http://192.168.1.20" END END));
    CHECK(origin_of(GET "Origin: http://192.168.1.20:8080" END END));
    CHECK(origin_of(GET "origin: HTTP://10.0.0.5:5173" END END));
    CHECK(origin_of(GET "ORIGIN:http://172.20.1.1" END END));
    CHECK(origin_of(GET "Origin:\t http://192.168.4.2 \t" END END));
    CHECK(origin_of(GET "Origin : http://192.168.4.2" END END));
    CHECK(origin_of(GET "Origin: http://192.168.1.20:1" END END));
    CHECK(origin_of(GET "Origin: http://192.168.1.20:65535" END END));
    CHECK(origin_of(GET "Originator: http://example.com" END END));
    CHECK(origin_of(GET "Origin" END END));
    CHECK(origin_of(GET "Origin http://example.com" END END)); /* no colon: not a header field */
    CHECK(origin_of(GET "Accept: */*" END "Origin: http://192.168.1.20" END "Content-Length: 0" END END));
    CHECK(origin_of(GET "X-Origin: http://example.com" END END));
    CHECK(origin_of(GET "Origin-Trial: abc" END END));
    CHECK(origin_of("POST /api/v1/wifi_get HTTP/1.1\r\nContent-Length: 27\r\n\r\nOrigin: http://example.com\r\n"));
    CHECK(origin_of("GET / HTTP/1.1\nOrigin: http://192.168.1.20\n\n"));
    CHECK(origin_of("Origin: http://example.com\r\n\r\n")); /* a first line is a request line, not a header */
    CHECK(origin_of(""));
    CHECK(origin_of("GET / HTTP/1.1"));

    /* origin: rejected */
    CHECK(!origin_of(GET "Origin: https://192.168.1.20" END END));
    CHECK(!origin_of(GET "Origin: http://example.com" END END));
    CHECK(!origin_of(GET "Origin: http://example.com:10800" END END));
    CHECK(!origin_of(GET "Origin: null" END END));
    CHECK(!origin_of(GET "Origin:" END END));
    CHECK(!origin_of(GET "Origin: " END END));
    CHECK(!origin_of(GET "Origin: http://" END END));
    CHECK(!origin_of(GET "Origin: http://8.8.8.8" END END));
    CHECK(!origin_of(GET "Origin: http://127.0.0.1" END END));
    CHECK(!origin_of(GET "Origin: http://192.168.1.20.example.com" END END));
    CHECK(!origin_of(GET "Origin: http://192.168.1.20@example.com" END END));
    CHECK(!origin_of(GET "Origin: http://example.com@192.168.1.20" END END));
    CHECK(!origin_of(GET "Origin: http://192.168.1.20:" END END));
    CHECK(!origin_of(GET "Origin: http://192.168.1.20:80a" END END));
    CHECK(!origin_of(GET "Origin: http://192.168.1.20:123456" END END));
    CHECK(!origin_of(GET "Origin: http://192.168.1.20/" END END));
    CHECK(!origin_of(GET "Origin: http://192.168.1.20 http://example.com" END END));
    CHECK(!origin_of(GET "Origin: http://[fd00::1]" END END));
    CHECK(!origin_of(GET "Origin: ftp://192.168.1.20" END END));
    CHECK(!origin_of(GET "Origin: http://192.168.1.20" END "Origin: http://example.com" END END));
    CHECK(!origin_of(GET "Origin: http://example.com" END "Origin: http://192.168.1.20" END END));
    CHECK(!origin_of("GET / HTTP/1.1\nOrigin: http://example.com\n\n"));
    CHECK(!origin_of(GET "Origin : http://example.com" END END));
    CHECK(!origin_of(GET "Origin \t: http://example.com" END END));
    CHECK(!origin_of(GET "Origin: http://192.168.1.20:0" END END));
    CHECK(!origin_of(GET "Origin: http://192.168.1.20:080" END END));
    CHECK(!origin_of(GET "Origin: http://192.168.1.20:65536" END END));
    CHECK(!origin_of(GET "Origin: http://192.168.1.20:99999" END END));
    CHECK(!origin_of(GET "Origin: http://192.168.01.20" END END));
    CHECK(!origin_of(GET "Origin: http://0300.0250.1.20" END END));
    CHECK(!origin_of(GET "Origin: http://192.168.1.20:80:80" END END));
    CHECK(!origin_of(GET "Origin: http://localhost" END END));
    CHECK(!origin_of(GET "Origin: http://miner.local" END END));
    CHECK(!origin_of(GET "Origin: file://" END END));

    /* local names */
    CHECK(local_name("miner"));
    CHECK(local_name("miner."));
    CHECK(local_name("my-miner_1"));
    CHECK(local_name("miner.local"));
    CHECK(local_name("MINER.Local"));
    CHECK(local_name("miner.local."));
    CHECK(local_name("a.b.local"));
    CHECK(local_name("miner.lan"));
    CHECK(local_name("miner.home"));
    CHECK(local_name("miner.internal"));
    CHECK(local_name("miner.localdomain"));
    CHECK(local_name("miner.localhost"));
    CHECK(local_name("miner.home.arpa"));
    CHECK(local_name("localhost"));
    CHECK(!local_name(""));
    CHECK(!local_name("."));
    CHECK(!local_name(".local"));
    CHECK(!local_name("miner..local"));
    CHECK(!local_name("miner.local.."));
    CHECK(!local_name("example.com"));
    CHECK(!local_name("example.com."));
    CHECK(!local_name("miner.local.example.com"));
    CHECK(!local_name("miner.lan.example"));
    CHECK(!local_name("examplelocal.com"));
    CHECK(!local_name("miner.xlocal"));
    CHECK(!local_name("home.arpa"));
    CHECK(!local_name("miner.arpa"));
    CHECK(!local_name("miner local"));
    CHECK(!local_name("miner/local"));
    CHECK(!local_name("miner:80"));
    CHECK(!local_name("[fd00::1]"));
    CHECK(!local_name("user@miner"));
    {
        char longest[256];
        memset(longest, 'a', sizeof(longest));
        longest[253] = '\0';
        CHECK(local_name(longest));
        longest[253] = 'a';
        longest[254] = '\0';
        CHECK(!local_name(longest));
    }

    /* host: allowed */
#define REQ "GET /api/v1/info HTTP/1.1\r\n"
    CHECK(host_of(REQ END));
    CHECK(host_of(REQ "Accept: */*" END END));
    CHECK(host_of(REQ "Host: 192.168.1.50:10800" END END));
    CHECK(host_of(REQ "Host: 192.168.1.50" END END));
    CHECK(host_of(REQ "host:192.168.1.50:10800" END END));
    CHECK(host_of(REQ "HOST: 10.0.0.7:80" END END));
    CHECK(host_of(REQ "Host : 172.16.0.9:10800" END END));
    CHECK(host_of(REQ "Host:\t192.168.4.1:10800 \t" END END));
    CHECK(host_of(REQ "Host: 203.0.113.7:10800" END END)); /* an address is not a name */
    CHECK(host_of(REQ "Host: miner" END END));
    CHECK(host_of(REQ "Host: miner:10800" END END));
    CHECK(host_of(REQ "Host: miner.local:10800" END END));
    CHECK(host_of(REQ "Host: MINER.LOCAL" END END));
    CHECK(host_of(REQ "Host: miner.local.:10800" END END));
    CHECK(host_of(REQ "Host: miner.lan" END END));
    CHECK(host_of(REQ "Host: miner.home.arpa:10800" END END));
    CHECK(host_of(REQ "Host: localhost:10800" END END));
    CHECK(host_of(REQ "Host:" END END));
    CHECK(host_of(REQ "Host:   " END END));
    CHECK(host_of(REQ "Hostname: example.com" END END));
    CHECK(host_of(REQ "X-Forwarded-Host: example.com" END END));
    CHECK(host_of(REQ "Host example.com" END END)); /* no colon: not a header field */
    CHECK(host_of(REQ "Host: 192.168.1.50:10800" END "Origin: http://example.com" END END)); /* the origin is another check */
    CHECK(host_of("POST /api/v1/wifi_get HTTP/1.1\r\nContent-Length: 19\r\n\r\nHost: example.com\r\n"));
    CHECK(host_of("Host: example.com\r\n\r\n")); /* a first line is a request line, not a header */
    CHECK(host_of("GET / HTTP/1.1\nHost: 192.168.1.50\n\n"));
    CHECK(host_of(""));

    /* host: rejected */
    CHECK(!host_of(REQ "Host: example.com" END END));
    CHECK(!host_of(REQ "Host: example.com:10800" END END));
    CHECK(!host_of(REQ "host:EXAMPLE.COM:10800" END END));
    CHECK(!host_of(REQ "Host : example.com" END END));
    CHECK(!host_of(REQ "Host: example.com." END END));
    CHECK(!host_of(REQ "Host: 192.168.1.50.example.com" END END));
    CHECK(!host_of(REQ "Host: miner.local.example.com:10800" END END));
    CHECK(!host_of(REQ "Host: 192.168.1.50" END "Host: example.com" END END));
    CHECK(!host_of(REQ "Host: example.com" END "Host: 192.168.1.50" END END));
    CHECK(!host_of(REQ "Host: [::1]:10800" END END));
    CHECK(!host_of(REQ "Host: [fd00::1]" END END));
    CHECK(!host_of(REQ "Host: miner:" END END));
    CHECK(!host_of(REQ "Host: :10800" END END));
    CHECK(!host_of(REQ "Host: miner:123456" END END));
    CHECK(!host_of(REQ "Host: 192.168.1.50:10800:1" END END));
    CHECK(!host_of(REQ "Host: example.com/path" END END));
    CHECK(!host_of(REQ "Host: user@192.168.1.50" END END));
    CHECK(!host_of(REQ "Host: 192.168.1.50 example.com" END END));
    CHECK(!host_of(REQ "Host: 192.168.1" END END));
    CHECK(!host_of(REQ "Host: 192.168.01.50" END END));
    CHECK(!host_of(REQ "Host: .local" END END));
    CHECK(!host_of("GET / HTTP/1.1\nHost: example.com\n\n"));

    /* clock time */
    CHECK(request_guard_is_clock_time(0, 0, 0));
    CHECK(request_guard_is_clock_time(23, 59, 59));
    CHECK(request_guard_is_clock_time(8, 30, 0));
    CHECK(!request_guard_is_clock_time(24, 0, 0));
    CHECK(!request_guard_is_clock_time(0, 60, 0));
    CHECK(!request_guard_is_clock_time(0, 0, 60));
    CHECK(!request_guard_is_clock_time(-1, 0, 0));
    CHECK(!request_guard_is_clock_time(0, -1, 0));
    CHECK(!request_guard_is_clock_time(0, 0, -1));
    CHECK(!request_guard_is_clock_time(65535, 0, 0));
    CHECK(!request_guard_is_clock_time(2147483647, 0, 0));

    /* frame length */
    CHECK(!request_guard_frame_complete(0, 0));
    CHECK(!request_guard_frame_complete(3, 0));
    CHECK(request_guard_frame_complete(4, 0));
    CHECK(!request_guard_frame_complete(4, 1));
    CHECK(request_guard_frame_complete(5, 1));
    CHECK(request_guard_frame_complete(6, 1));
    CHECK(!request_guard_frame_complete(258, 255));
    CHECK(request_guard_frame_complete(259, 255));
    CHECK(request_guard_frame_complete(512, 255));
    CHECK(!request_guard_frame_complete(20, 17));
    CHECK(request_guard_frame_complete(20, 16));

    /* random heads: the parser must stay inside the given length (the sanitizer reports a miss) */
    uint32_t seed = 12345u;
    static const char alphabet[] = "Origin: http://192.168.1.20:80\r\n\tORIGINhtps.:/@ 0123456789Host HOST: miner.local-_[]";
    for (int round = 0; round < 200000; round++) {
        seed = seed * 1664525u + 1013904223u;
        size_t n = (seed >> 16) % 96u;
        char *exact = malloc(n ? n : 1);
        for (size_t i = 0; i < n; i++) {
            seed = seed * 1664525u + 1013904223u;
            exact[i] = alphabet[(seed >> 16) % (sizeof(alphabet) - 1)];
        }
        (void)request_guard_origin_allowed(exact, n);
        (void)request_guard_host_allowed(exact, n);
        (void)request_guard_host_value_allowed(exact, n);
        (void)request_guard_host_name_is_local(exact, n);
        uint32_t ignored;
        (void)request_guard_parse_ipv4(exact, n, &ignored);
        free(exact);
    }
    checks++;

    printf("checks: %d, failures: %d\n", checks, failures);
    return failures ? 1 : 0;
}
