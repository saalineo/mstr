/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
#include "mstr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

static int g_fail, g_run;
#define CHECK(c)                                                              \
    do {                                                                      \
        g_run++;                                                              \
        if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
    } while (0)

static const char LONG40[] = "0123456789abcdefghijklmnopqrstuvwxyz!?:;";   /* 40 bytes */

/* REGION values over local buffers, tagged with the depth/serial of a REAL live
 * scope so they stay valid under MSTR_CHECKED. */
static unsigned g_depth;
static uint64_t g_serial;
static mstr region_of(const char *buf, size_t n) { return mstr_make_long_(MSTR_REGION, buf, n, g_depth, g_serial); }

static void test_layout(void)
{
    mstr z = mstr_empty(), l;
    CHECK(sizeof(mstr) == 24);
    CHECK(sizeof(void *) == 8);
    CHECK(mstr_state(&z) == MSTR_SSO && mstr_len(z) == 0 && mstr_is_empty(z));
    CHECK(z.b[23] == 0);
    mstr zz;
    memset(&zz, 0, sizeof zz);
    CHECK(mstr_eq(zz, z)); /* all-zero is empty */

    mstr s = S("hello");
    CHECK(mstr_state(&s) == MSTR_SSO && mstr_len(s) == 5);
    CHECK(s.b[23] == (5 << 2) && s.b[5] == 0);
    CHECK(strcmp(mstr_ptr(&s), "hello") == 0);

    mstr s22 = S("0123456789012345678901");
    mstr s23 = S("01234567890123456789012");
    CHECK(mstr_state(&s22) == MSTR_SSO && mstr_len(s22) == 22 && s22.b[22] == 0);
    CHECK(mstr_state(&s23) == MSTR_STATIC && mstr_len(s23) == 23);

    l = region_of(LONG40, 40);
    CHECK(mstr_state(&l) == MSTR_REGION && mstr_len(l) == 40);
    CHECK(mstr_depth_(&l) == g_depth && mstr_serial_(&l) == g_serial);
    CHECK((l.b[23] & 3) == MSTR_REGION && (l.b[23] >> 7) == 0);
    CHECK(mstr_ptr(&l) == LONG40);
}

static void test_embedded_nul(void)
{
    mstr a = S("ab\0cd");
    mstr b = mstr_from_n("ab\0cd", 5);
    mstr ab = S("ab");
    mstr cd = S("cd");
    mstr nc = mstr_from_n("\0c", 2);
    CHECK(mstr_len(a) == 5);
    CHECK(mstr_ptr(&a)[2] == '\0' && mstr_ptr(&a)[3] == 'c');
    CHECK(mstr_eq(a, b));
    CHECK(mstr_eq_p(&a, &b) && !mstr_eq_p(&a, &ab));
    CHECK(!mstr_eq(a, ab));
    CHECK(mstr_cmp(a, ab) > 0 && mstr_cmp_p(&a, &ab) > 0);
    CHECK(mstr_find(a, cd) == 3 && mstr_find_p(&a, &cd) == 3);
    CHECK(mstr_find(a, nc) == 2 && mstr_find_p(&a, &nc) == 2);
    mstr sl = mstr_slice(a, 1, 4);
    CHECK(mstr_len(sl) == 3 && mstr_ptr(&sl)[1] == '\0');
}

static void test_queries(void)
{
    mstr h = S("the quick brown fox jumps over the lazy dog"); /* 43, STATIC */
    CHECK(mstr_eq(S("abc"), S("abc")) && !mstr_eq(S("abc"), S("abd")) && !mstr_eq(S("abc"), S("ab")));
    /* SSO equality: empty, equal, unequal, and around the 22-byte SSO boundary */
    CHECK(mstr_eq(S(""), S("")) && mstr_eq(mstr_empty(), S("")) && mstr_eq(mstr_from_n("", 0), mstr_empty()));
    CHECK(!mstr_eq(S(""), S("a")) && !mstr_eq(S("a"), S("")));
    CHECK(mstr_eq(S("0123456789012345678901"), S("0123456789012345678901"))); /* 22B SSO == 22B SSO */
    CHECK(!mstr_eq(S("0123456789012345678901"), S("0123456789012345678902"))); /* 22B SSO != 22B SSO */
    CHECK(!mstr_eq(S("0123456789012345678901"), S("01234567890123456789012"))); /* 22B SSO != 23B STATIC */
    CHECK(mstr_eq(S("01234567890123456789012"), S("01234567890123456789012"))); /* 23B STATIC == 23B STATIC */
    CHECK(mstr_cmp(S("a"), S("b")) == -1 && mstr_cmp(S("b"), S("a")) == 1 && mstr_cmp(S("a"), S("a")) == 0);
    CHECK(mstr_cmp(S("a"), S("ab")) == -1 && mstr_cmp(S(""), S("")) == 0);
    CHECK(mstr_cmp(mstr_from_n("\xff", 1), S("a")) == 1); /* unsigned compare */

    /* mstr_lcp: empty, identical, embedded NULs, unequal lengths, short & long */
    CHECK(mstr_lcp(S(""), S("")) == 0);
    CHECK(mstr_lcp(mstr_empty(), S("abc")) == 0 && mstr_lcp(S("abc"), S("")) == 0);
    CHECK(mstr_lcp(S("abc"), S("abc")) == 3);
    CHECK(mstr_lcp(S("abc"), S("abcdef")) == 3 && mstr_lcp(S("abcdef"), S("abc")) == 3);
    CHECK(mstr_lcp(S("xyz"), S("abc")) == 0);
    CHECK(mstr_lcp(S("0123456789012345678901"), S("0123456789012345678901")) == 22);
    CHECK(mstr_lcp(S("0123456789012345678901"), S("0123456789012345678902")) == 21);
    CHECK(mstr_lcp(S("01234567890123456789012345678901"), S("01234567890123456789012345678901")) == 32);
    CHECK(mstr_lcp(S("01234567890123456789012345678901"), S("012345678901234567X9012345678901")) == 18);
    {
        mstr n1 = mstr_from_n("ab\0cd\0ef", 8);
        mstr n2 = mstr_from_n("ab\0cd\0eg", 8);
        mstr n3 = mstr_from_n("ab\0cd\0ef", 8);
        mstr n4 = mstr_from_n("ab\0\0\0\0\0\0\0\0x", 11);
        mstr n5 = mstr_from_n("ab\0\0\0\0\0\0\0\0y", 11);
        CHECK(mstr_lcp(n1, n2) == 7 && mstr_lcp(n1, n3) == 8);
        CHECK(mstr_lcp(n4, n5) == 10);
        CHECK(mstr_lcp_p(&n1, &n2) == 7 && mstr_lcp_p(&n1, &n1) == 8);
    }

    /* mstr_set16 & mstr_lookup: empty sets, duplicates, 16-item limit, embedded NULs */
    mstr_scope {
        mstr_set16 empty = mstr_set16_build(0, 0);
        mstr dup_in[5];
        mstr nul_in[3];
        mstr_set16 s_dup, s_nul;

        CHECK(mstr_set16_count(&empty) == 0);
        CHECK(mstr_lookup(&empty, S("")) == MSTR_NPOS);
        CHECK(mstr_lookup(&empty, S("alpha")) == MSTR_NPOS);

        dup_in[0] = S("alpha");
        dup_in[1] = S("beta");
        dup_in[2] = S("alpha");
        dup_in[3] = S("gamma");
        dup_in[4] = S("beta");
        s_dup = mstr_set16_build(dup_in, 5);
        CHECK(mstr_set16_count(&s_dup) == 3);
        CHECK(mstr_lookup(&s_dup, S("alpha")) == 0);
        CHECK(mstr_lookup(&s_dup, S("beta")) == 1);
        CHECK(mstr_lookup(&s_dup, S("gamma")) == 2);
        CHECK(mstr_lookup(&s_dup, S("delta")) == MSTR_NPOS);

        nul_in[0] = mstr_from_n("a\0b", 3);
        nul_in[1] = mstr_from_n("a\0c", 3);
        nul_in[2] = mstr_from_n("a\0b", 3);
        s_nul = mstr_set16_build(nul_in, 3);
        CHECK(mstr_set16_count(&s_nul) == 2);
        CHECK(mstr_lookup(&s_nul, mstr_from_n("a\0b", 3)) == 0);
        CHECK(mstr_lookup(&s_nul, mstr_from_n("a\0c", 3)) == 1);
        CHECK(mstr_lookup(&s_nul, mstr_from_n("a\0d", 3)) == MSTR_NPOS);
    }

    CHECK(mstr_find(h, S("the")) == 0);
    CHECK(mstr_rfind(h, S("the")) == 31);
    CHECK(mstr_find(h, S("dog")) == 40 && mstr_rfind(h, S("dog")) == 40);
    CHECK(mstr_find(h, S("cat")) == MSTR_NPOS && mstr_rfind(h, S("cat")) == MSTR_NPOS);
    CHECK(mstr_find(h, S("")) == 0 && mstr_rfind(h, S("")) == mstr_len(h));
    CHECK(mstr_find(S("ab"), S("abc")) == MSTR_NPOS);
    CHECK(mstr_find(S("aaab"), S("aab")) == 1); /* false first-byte hits */
    CHECK(mstr_contains(h, S("fox")) && !mstr_contains(h, S("Fox")));
    CHECK(mstr_starts_with(h, S("the q")) && !mstr_starts_with(h, S("The")));
    CHECK(mstr_ends_with(h, S("lazy dog")) && !mstr_ends_with(h, S("lazy cat")));
    CHECK(mstr_starts_with(S("a"), S("")) && mstr_ends_with(S("a"), S("")));
    CHECK(!mstr_starts_with(S("a"), S("ab")) && !mstr_ends_with(S("a"), S("ba")));
    CHECK(mstr_at(S("xyz"), 1) == 'y');

    /* pointer-based predicate APIs across SSO, STATIC, REGION, and VIEW */
    {
        mstr e0 = mstr_empty(), e1 = S(""), s1 = S("abc"), s2 = S("abd"), s3 = S("ab");
        mstr s22a = S("0123456789012345678901"), s22b = S("0123456789012345678902");
        mstr s23a = S("01234567890123456789012"), s23b = region_of("01234567890123456789012", 23);
        mstr h_reg = mstr_from_n(mstr_ptr(&h), mstr_len(h));
        mstr h_view = mstr_slice(h_reg, 4, 43);
        mstr nd_the = S("the"), nd_dog = S("dog"), nd_cat = S("cat"), nd_long = S("quick brown fox jumps over the lazy");
        mstr a = S("a"), b = S("b"), ff = mstr_from_n("\xff", 1), aaab = S("aaab"), aab = S("aab");

        CHECK(mstr_eq_p(&e0, &e1) && mstr_eq_p(&s1, &s1) && !mstr_eq_p(&s1, &s2) && !mstr_eq_p(&s1, &s3));
        CHECK(mstr_eq_p(&s22a, &s22a) && !mstr_eq_p(&s22a, &s22b) && !mstr_eq_p(&s22a, &s23a));
        CHECK(mstr_eq_p(&s23a, &s23b) && mstr_eq_p(&h, &h_reg) && mstr_eq_p(&h_reg, &h_reg));
        CHECK(!mstr_eq_p(&h_reg, &h_view));

        CHECK(mstr_cmp_p(&a, &b) == -1 && mstr_cmp_p(&b, &a) == 1 && mstr_cmp_p(&a, &a) == 0);
        CHECK(mstr_cmp_p(&a, &s3) == -1 && mstr_cmp_p(&e0, &e1) == 0 && mstr_cmp_p(&ff, &a) == 1);
        CHECK(mstr_cmp_p(&s22a, &s23a) == -1 && mstr_cmp_p(&s23a, &s23b) == 0 && mstr_cmp_p(&h, &h_reg) == 0);
        CHECK(mstr_cmp_p(&h_reg, &h_reg) == 0 && mstr_cmp_p(&h_view, &h_reg) < 0);

        CHECK(mstr_find_p(&h, &nd_the) == 0 && mstr_find_p(&h_reg, &nd_dog) == 40);
        CHECK(mstr_find_p(&h_reg, &nd_cat) == MSTR_NPOS && mstr_find_p(&h_reg, &e0) == 0);
        CHECK(mstr_find_p(&s3, &s1) == MSTR_NPOS && mstr_find_p(&aaab, &aab) == 1);
        CHECK(mstr_find_p(&h_reg, &nd_long) == 4 && mstr_find_p(&h_reg, &h_view) == 4);
        CHECK(mstr_find_p(&h_reg, &h_reg) == 0);
    }
}

static void test_slice(void)
{
    mstr sso = S("hello world");
    mstr r = mstr_slice(sso, 6, 11);
    CHECK(mstr_state(&r) == MSTR_SSO && mstr_eq(r, S("world")));

    mstr l = region_of(LONG40, 40);
    r = mstr_slice(l, 5, 10); /* long -> short: demoted */
    CHECK(mstr_state(&r) == MSTR_SSO && mstr_len(r) == 5 && memcmp(mstr_ptr(&r), LONG40 + 5, 5) == 0);
    r = mstr_slice(l, 0, 22);
    CHECK(mstr_state(&r) == MSTR_SSO && mstr_len(r) == 22 && r.b[22] == 0);
    r = mstr_slice(l, 0, 23); /* boundary: first VIEW */
    CHECK(mstr_state(&r) == MSTR_VIEW && mstr_len(r) == 23 && mstr_ptr(&r) == LONG40);
    CHECK(mstr_depth_(&r) == g_depth && mstr_serial_(&r) == g_serial);
    mstr v2 = mstr_slice(r, 1, 23); /* view of view: 22 -> SSO */
    CHECK(mstr_state(&v2) == MSTR_SSO && mstr_len(v2) == 22);
    mstr v3 = mstr_slice(l, 4, 40);
    CHECK(mstr_state(&v3) == MSTR_VIEW && mstr_ptr(&v3) == LONG40 + 4);
    mstr v4 = mstr_slice(v3, 2, 36); /* view of view, zero-copy */
    CHECK(mstr_state(&v4) == MSTR_VIEW && mstr_ptr(&v4) == LONG40 + 6 && mstr_len(v4) == 34);

    mstr st = S("0123456789abcdefghijklmnopqrstuvwxyz"); /* STATIC, 36 */
    mstr sv = mstr_slice(st, 2, 30);
    CHECK(mstr_state(&sv) == MSTR_VIEW && mstr_serial_(&sv) == 0 && mstr_depth_(&sv) == 0);
    CHECK(mstr_len(mstr_slice(st, 3, 3)) == 0 && mstr_state(&(mstr){{0}}) == MSTR_SSO);
}

static void test_trim(void)
{
    CHECK(mstr_eq(mstr_trim(S("  \t hi \r\n")), S("hi")));
    CHECK(mstr_eq(mstr_ltrim(S("  hi  ")), S("hi  ")));
    CHECK(mstr_eq(mstr_rtrim(S("  hi  ")), S("  hi")));
    CHECK(mstr_is_empty(mstr_trim(S("   \t\n"))) && mstr_is_empty(mstr_trim(S(""))));
    CHECK(mstr_eq(mstr_trim(S("\v\fx\f\v")), S("x")));

    char buf[64];
    memset(buf, ' ', sizeof buf);
    memcpy(buf + 5, LONG40, 40);
    mstr l = region_of(buf, 50);
    mstr t = mstr_trim(l); /* 40 bytes: stays a zero-copy VIEW */
    CHECK(mstr_state(&t) == MSTR_VIEW && mstr_ptr(&t) == buf + 5 && mstr_len(t) == 40);
    mstr lt = mstr_ltrim(l);
    CHECK(mstr_state(&lt) == MSTR_VIEW && mstr_len(lt) == 45);
    memset(buf, ' ', sizeof buf);
    memcpy(buf + 20, "abc", 3);
    t = mstr_trim(region_of(buf, 60)); /* long -> 3 bytes: demoted */
    CHECK(mstr_state(&t) == MSTR_SSO && mstr_eq(t, S("abc")));
    memset(buf, ' ', sizeof buf);
    t = mstr_trim(region_of(buf, 60)); /* all-whitespace long -> empty SSO */
    CHECK(mstr_state(&t) == MSTR_SSO && mstr_len(t) == 0);
}

/* xorshift for deterministic property tests */
static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void)
{
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
    return rng_state;
}

static void test_properties(void)
{
    static char buf[300];
    int iter;
    for (iter = 0; iter < 20000; iter++) {
        size_t n = (size_t)(rnd() % 200), i;
        for (i = 0; i < n; i++) { /* heavy on whitespace and NUL */
            uint64_t r = rnd() % 6;
            buf[i] = r == 0 ? ' ' : r == 1 ? '\0' : r == 2 ? '\t' : (char)('a' + rnd() % 26);
        }
        buf[n] = 0;
        mstr s = n > 22 ? region_of(buf, n) : mstr_make_sso_(buf, n);
        size_t b = n ? (size_t)(rnd() % (n + 1)) : 0, e = b + (n - b ? (size_t)(rnd() % (n - b + 1)) : 0);
        mstr r[4];
        int k;
        r[0] = mstr_slice(s, b, e);
        r[1] = mstr_trim(s);
        r[2] = mstr_ltrim(r[0]);
        r[3] = mstr_rtrim(mstr_slice(s, 0, e));
        CHECK(mstr_len(r[0]) == e - b && memcmp(mstr_ptr(&r[0]), buf + b, e - b) == 0);
        for (k = 0; k < 4; k++) {
            size_t len = mstr_len(r[k]);
            if (len <= MSTR_SSO_MAX) {
                CHECK(mstr_state(&r[k]) == MSTR_SSO);             /* Law of Small Results */
                CHECK(r[k].b[len] == 0);                          /* NUL-terminated */
            } else {
                CHECK(mstr_state(&r[k]) == MSTR_VIEW);
                CHECK(mstr_ptr(&r[k]) >= buf && mstr_ptr(&r[k]) + len <= buf + n); /* not into an SSO */
            }
        }
        /* trim agrees with a naive reference */
        size_t tb = 0, te = n;
        while (tb < te && (buf[tb] == ' ' || (buf[tb] >= '\t' && buf[tb] <= '\r'))) tb++;
        while (te > tb && (buf[te - 1] == ' ' || (buf[te - 1] >= '\t' && buf[te - 1] <= '\r'))) te--;
        CHECK(mstr_len(r[1]) == te - tb && memcmp(mstr_ptr(&r[1]), buf + tb, te - tb) == 0);
        /* find agrees with a naive reference */
        if (n >= 2) {
            size_t nb = (size_t)(rnd() % (n - 1)), nl = 1 + (size_t)(rnd() % 3), ref = MSTR_NPOS, last = MSTR_NPOS, j;
            if (nb + nl > n) nl = n - nb;
            mstr nd = mstr_slice(s, nb, nb + nl);
            for (j = 0; j + nl <= n; j++)
                if (memcmp(buf + j, mstr_ptr(&nd), nl) == 0) { if (ref == MSTR_NPOS) ref = j; last = j; }
            CHECK(mstr_find(s, nd) == ref && mstr_rfind(s, nd) == last);
            CHECK(mstr_find_p(&s, &nd) == ref);
        }
        CHECK(mstr_eq_p(&s, &r[1]) == mstr_eq(s, r[1]));
        CHECK(mstr_cmp_p(&s, &r[0]) == mstr_cmp(s, r[0]));
    }
}

#ifndef _WIN32
static int dies(int which)
{
    pid_t p;
    int st;
    fflush(NULL);
    p = fork();
    if (p == 0) {
        freopen("/dev/null", "w", stderr);
        if (which == 0) (void)mstr_slice(S("abc"), 2, 9);
        else if (which == 1) (void)mstr_slice(S("abc"), 2, 1);
        else (void)mstr_at(S("abc"), 3);
        _exit(0);
    }
    waitpid(p, &st, 0);
    return WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT;
}
#endif

int main(void)
{
    mstr_scope {
    mstr real = mstr_from_n(LONG40, 40);
    g_depth = mstr_depth_(&real);
    g_serial = mstr_serial_(&real);
    test_layout();
    test_embedded_nul();
    test_queries();
    test_slice();
    test_trim();
    test_properties();
#ifndef _WIN32
    CHECK(dies(0)); CHECK(dies(1)); CHECK(dies(2));
#endif
    }
    printf("%d checks, %d failed\n", g_run, g_fail);
    return g_fail != 0;
}
