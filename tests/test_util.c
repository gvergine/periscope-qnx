/*
 * Tests for the daemon helpers: string table, STRINGS frames, JSON lookups.
 *
 * Copyright 2026 Giovanni Vergine
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pwp/pwp.h"
#include "util.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", \
                                          __FILE__, __LINE__, #c); exit(1); } } while (0)

static void test_strtab(void)
{
    struct strtab t;
    struct buf out = {0};
    char s[32];
    uint8_t type;
    uint32_t len;

    strtab_init(&t);
    uint32_t a = strtab_intern(&t, "/etc/passwd", 11);
    uint32_t b = strtab_intern(&t, "/tmp", 4);
    CHECK(a == 1 && b == 2);
    CHECK(strtab_intern(&t, "/etc/passwd", 11) == a);

    /* Enough strings to force the hash table to grow several times. */
    for (int i = 0; i < 5000; i++) {
        snprintf(s, sizeof s, "/path/%d", i);
        CHECK(strtab_intern(&t, s, strlen(s)) == (uint32_t)i + 3);
    }
    snprintf(s, sizeof s, "/path/%d", 1234);
    CHECK(strtab_intern(&t, s, strlen(s)) == 1234 + 3);

    CHECK(strtab_frame(&t, 0, 2, &out) == 0);
    CHECK(pwp_parse_header(out.data, &type, &len) == 0);
    CHECK(type == PWP_STRINGS);
    CHECK(len == out.len - PWP_HEADER_SIZE);
    const uint8_t *p = out.data + PWP_HEADER_SIZE;
    CHECK(pwp_get_u32(p) == 2);
    CHECK(pwp_get_u32(p + 4) == 1 && pwp_get_u16(p + 8) == 11);
    CHECK(memcmp(p + 10, "/etc/passwd", 11) == 0);
    CHECK(pwp_get_u32(p + 21) == 2 && pwp_get_u16(p + 25) == 4);

    buf_free(&out);
    strtab_free(&t);
}

static void test_json(void)
{
    const char *cmd = "{\"id\": 7, \"cmd\":\"watch\", \"match\":\"name\","
                      " \"value\":\"my \\\"svc\\\"\", \"failures_only\": true,"
                      " \"nested\": {\"cmd\": \"no\"}}";
    char s[64];
    long long v;
    int b;
    struct buf out = {0};

    CHECK(json_get_int(cmd, "id", &v) == 0 && v == 7);
    CHECK(json_get_str(cmd, "cmd", s, sizeof s) == 0 && strcmp(s, "watch") == 0);
    CHECK(json_get_str(cmd, "value", s, sizeof s) == 0 && strcmp(s, "my \"svc\"") == 0);
    CHECK(json_get_bool(cmd, "failures_only", &b) == 0 && b == 1);
    CHECK(json_get_str(cmd, "missing", s, sizeof s) != 0);

    buf_json_str(&out, "a\"b\\c\n");
    CHECK(out.len == strlen("\"a\\\"b\\\\c\\u000a\""));
    CHECK(memcmp(out.data, "\"a\\\"b\\\\c\\u000a\"", out.len) == 0);
    buf_free(&out);
}

static void test_events(void)
{
    struct pwp_event e = { 1700000000123456789ll, 42, 3, PWP_EV_OPEN, PWP_CALL_OPENAT,
                           -1, 13, PWP_O_RDWR | PWP_O_CREAT, 0644, 5, 6, 7, 41 }, d;
    uint8_t enc[PWP_EVENT_SIZE], enc2[PWP_EVENT_SIZE];

    /* Compare encodings: the struct has tail padding. */
    pwp_put_event(enc, &e);
    pwp_get_event(enc, PWP_EVENT_SIZE, &d);
    pwp_put_event(enc2, &d);
    CHECK(memcmp(enc, enc2, sizeof enc) == 0 && d.ppid == 41 && d.t_ns == e.t_ns);
    pwp_get_event(enc, PWP_EVENT_V1_SIZE, &d);   /* a v1 record has no ppid */
    CHECK(d.ppid == 0 && d.err_name_id == 7);
    CHECK(strcmp(errno_name(EACCES), "EACCES") == 0);
    CHECK(errno_name(0) == NULL);
}

static void test_clock(void)
{
    /* 2.9 GHz cycle counter, anchored near the top of the 64-bit range. */
    struct clockconv c = { UINT64_MAX - 1000, 1700000000000000000ll, 2900000000ull };
    struct clockconv ns = { 5000, 1700000000000000000ll, 1000000000ull };

    CHECK(clockconv_wall(&c, c.raw0) == c.wall0_ns);
    CHECK(clockconv_wall(&c, c.raw0 + 2900000000ull) == c.wall0_ns + 1000000000ll);
    /* An hour later, past the counter's wrap: no overflow in the product. */
    CHECK(clockconv_wall(&c, c.raw0 + 3600ull * 2900000000ull) ==
          c.wall0_ns + 3600ll * 1000000000ll);
    CHECK(clockconv_wall(&c, c.raw0 - 29) == c.wall0_ns - 10);  /* before the anchor */
    CHECK(clockconv_wall(&ns, 5000 + 123456789) == ns.wall0_ns + 123456789);
}

int main(void)
{
    test_clock();
    test_strtab();
    test_json();
    test_events();
    puts("test_util: ok");
    return 0;
}
