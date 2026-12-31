/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
#include "mstr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_run;
#define CHECK(c)                                                                         \
    do {                                                                                 \
        g_run++;                                                                         \
        if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
    } while (0)

static mstr make_rep(char ch, size_t n)
{
    char *buf = (char *)malloc(n);
    mstr r;
    if (!buf) abort();
    memset(buf, ch, n);
    r = mstr_from_n(buf, n);
    free(buf);
    return r;
}

static void test_zero_and_one(void)
{
    mstr_scope_t sc = mstr_scope_enter();
    mstr_promote_n(&sc, NULL, 0);
    mstr_scope_leave(&sc); /* idempotent after promote_n */

    sc = mstr_scope_enter();
    mstr one[1];
    one[0] = mstr_from("promote-single-region-string-over-22");
    mstr_promote_n(&sc, one, 1);
    CHECK(mstr_eq(one[0], S("promote-single-region-string-over-22")));

    sc = mstr_scope_enter();
    one[0] = S("static-literal-longer-than-22-bytes");
    mstr_promote_n(&sc, one, 1);
    CHECK(mstr_eq(one[0], S("static-literal-longer-than-22-bytes")));

    sc = mstr_scope_enter();
    one[0] = mstr_from("short-sso");
    mstr_promote_n(&sc, one, 1);
    CHECK(mstr_eq(one[0], S("short-sso")));
}

static void test_mixed_states_and_views(void)
{
    mstr parent_str = make_rep('P', 40);
    mstr_box box = mstr_own(make_rep('B', 40));
    mstr vals[8];

    mstr_scope_t sc = mstr_scope_enter();
    mstr base = mstr_from("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ");
    mstr dead = make_rep('X', 50);
    (void)dead;

    /* Reordered, overlapping, duplicate, and mixed-state values */
    vals[0] = mstr_slice(base, 20, 50);       /* child VIEW (later offset) */
    vals[1] = mstr_slice(base, 0, 30);        /* child VIEW (overlapping vals[0]) */
    vals[2] = S("static-string-long-enough-to-stay"); /* STATIC */
    vals[3] = mstr_from("sso");               /* SSO */
    vals[4] = parent_str;                     /* parent REGION */
    vals[5] = mstr_unbox(&box);               /* box VIEW */
    vals[6] = vals[0];                        /* duplicate VIEW */
    vals[7] = make_rep('Z', 35);              /* child REGION */

    mstr_promote_n(&sc, vals, 8);

    CHECK(mstr_eq(vals[0], S("klmnopqrstuvwxyzABCDEFGHIJKLMN")));
    CHECK(mstr_eq(vals[1], S("0123456789abcdefghijklmnopqrst")));
    CHECK(mstr_eq(vals[2], S("static-string-long-enough-to-stay")));
    CHECK(mstr_eq(vals[3], S("sso")));
    CHECK(mstr_eq(vals[4], parent_str));
    CHECK(mstr_eq(vals[5], mstr_unbox(&box)));
    CHECK(mstr_eq(vals[6], vals[0]));
    CHECK(mstr_ptr(&vals[6]) == mstr_ptr(&vals[0])); /* duplicate shares storage */
    CHECK(mstr_len(vals[7]) == 35 && mstr_ptr(&vals[7])[0] == 'Z' && mstr_ptr(&vals[7])[34] == 'Z');

    mstr_box_free(&box);
}

static void test_disjoint_views_expansion_and_split(void)
{
    /* Two disjoint 25-byte views in one 50-byte string expand under round8(25+1)=32. */
    mstr vals[3];
    mstr_scope_t sc = mstr_scope_enter();
    mstr s = mstr_from("aaaaaaaaaaaaaaaaaaaaaaaaabbbbbbbbbbbbbbbbbbbbbbbbb");
    mstr after = make_rep('C', 32);
    vals[0] = mstr_slice(s, 0, 25);
    vals[1] = mstr_slice(s, 25, 50);
    vals[2] = after;
    mstr_promote_n(&sc, vals, 3);
    CHECK(mstr_len(vals[0]) == 25 && mstr_ptr(&vals[0])[0] == 'a' && mstr_ptr(&vals[0])[24] == 'a');
    CHECK(mstr_len(vals[1]) == 25 && mstr_ptr(&vals[1])[0] == 'b' && mstr_ptr(&vals[1])[24] == 'b');
    CHECK(mstr_len(vals[2]) == 32 && mstr_ptr(&vals[2])[0] == 'C' && mstr_ptr(&vals[2])[31] == 'C');

    /* mstr_split results copied to parent/stack array and promoted */
    mstr out[4];
    size_t n = 0;
    sc = mstr_scope_enter();
    mstr csv = mstr_from("first-long-field-over-22,second-long-field-over-22,third-long-field-over-22");
    mstr *parts = mstr_split(csv, S(","), &n);
    CHECK(n == 3);
    for (size_t i = 0; i < n; i++) out[i] = parts[i];
    mstr_promote_n(&sc, out, n);
    CHECK(mstr_eq(out[0], S("first-long-field-over-22")));
    CHECK(mstr_eq(out[1], S("second-long-field-over-22")));
    CHECK(mstr_eq(out[2], S("third-long-field-over-22")));
}

static void test_multichunk_many_and_sized(void)
{
    mstr vals[48];
    mstr_scope_t parent = mstr_scope_enter_sized(256 * 1024);
    mstr_scope_t child = mstr_scope_enter();
    for (size_t i = 0; i < 48; i++) {
        size_t len = (i == 10 || i == 35) ? 70000 : 40;
        vals[i] = make_rep((char)('A' + (i % 26)), len);
    }
    /* Promote in reverse order to stress arena-order sorting + multi-chunk + >32 items */
    for (size_t i = 0; i < 24; i++) {
        mstr tmp = vals[i];
        vals[i] = vals[47 - i];
        vals[47 - i] = tmp;
    }
    mstr_promote_n(&child, vals, 48);
    for (size_t i = 0; i < 48; i++) {
        size_t orig = 47 - i;
        size_t len = (orig == 10 || orig == 35) ? 70000 : 40;
        char ch = (char)('A' + (orig % 26));
        CHECK(mstr_len(vals[i]) == len);
        CHECK(mstr_ptr(&vals[i])[0] == ch && mstr_ptr(&vals[i])[len - 1] == ch);
    }
    CHECK(mstr_scope_used() >= 140000);
    mstr_scope_leave(&parent);
}

int main(void)
{
    mstr_scope {
        test_zero_and_one();
        test_mixed_states_and_views();
        test_disjoint_views_expansion_and_split();
        test_multichunk_many_and_sized();
    }
    printf("promote_n: %d checks, %d failed\n", g_run, g_fail);
    return g_fail ? 1 : 0;
}
