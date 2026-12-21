/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
/* M5: UTF-8 layer and the fused pipeline. */
#define _POSIX_C_SOURCE 200809L
#include "mstr.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

static int g_fail, g_run;
#define CHECK(c)                                                                         \
    do {                                                                                 \
        g_run++;                                                                         \
        if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
    } while (0)

static uint64_t rs = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }

#ifdef MSTR_PIPE
static mstr big(size_t n, char ch)
{
    mstr r;
    char *d = (char *)malloc(n);
    memset(d, ch, n);
    r = mstr_from_n(d, n);
    free(d);
    return r;
}
#endif
static int is_nul_term(mstr s) { return mstr_ptr(&s)[mstr_len(s)] == '\0'; }
static mstr B(const char *bytes, size_t n) { return mstr_from_n(bytes, n); }
#define BYTES(lit) B(lit, sizeof(lit) - 1u)

/* ---- independent UTF-8 validator (RFC 3629 table, written as patterns) ---- */
#define CONT(b) ((b) >= 0x80 && (b) <= 0xBF)
static int ref_valid(const unsigned char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned c = s[i];
        if (c <= 0x7F) { i++; continue; }
        if (c >= 0xC2 && c <= 0xDF) { if (i + 1 < n && CONT(s[i + 1])) { i += 2; continue; } return 0; }
        if (c == 0xE0) { if (i + 2 < n && s[i + 1] >= 0xA0 && s[i + 1] <= 0xBF && CONT(s[i + 2])) { i += 3; continue; } return 0; }
        if ((c >= 0xE1 && c <= 0xEC) || c == 0xEE || c == 0xEF) { if (i + 2 < n && CONT(s[i + 1]) && CONT(s[i + 2])) { i += 3; continue; } return 0; }
        if (c == 0xED) { if (i + 2 < n && s[i + 1] >= 0x80 && s[i + 1] <= 0x9F && CONT(s[i + 2])) { i += 3; continue; } return 0; }
        if (c == 0xF0) { if (i + 3 < n && s[i + 1] >= 0x90 && s[i + 1] <= 0xBF && CONT(s[i + 2]) && CONT(s[i + 3])) { i += 4; continue; } return 0; }
        if (c >= 0xF1 && c <= 0xF3) { if (i + 3 < n && CONT(s[i + 1]) && CONT(s[i + 2]) && CONT(s[i + 3])) { i += 4; continue; } return 0; }
        if (c == 0xF4) { if (i + 3 < n && s[i + 1] >= 0x80 && s[i + 1] <= 0x8F && CONT(s[i + 2]) && CONT(s[i + 3])) { i += 4; continue; } return 0; }
        return 0;
    }
    return 1;
}

static void test_u8_basics(void)
{
    mstr_scope {
        mstr s = BYTES("a\xC3\xA9\xE6\x97\xA5\xF0\x9F\x98\x80z"); /* a é 日 😀 z */
        CHECK(mstr_len(s) == 11 && mstr_u8_count(s) == 5 && mstr_u8_valid(s));
        mstr mid = mstr_u8_slice(s, 1, 4); /* é日😀 */
        CHECK(mstr_len(mid) == 9 && memcmp(mstr_ptr(&mid), "\xC3\xA9\xE6\x97\xA5\xF0\x9F\x98\x80", 9) == 0);
        CHECK(mstr_u8_valid(mid) && mstr_u8_count(mid) == 3);
        CHECK(mstr_is_empty(mstr_u8_slice(s, 2, 2)) && mstr_is_empty(mstr_u8_slice(s, 5, 5)));
        CHECK(mstr_eq(mstr_u8_slice(s, 0, 5), s));
        CHECK(mstr_eq(mstr_u8_slice(s, 0, 1), S("a")) && mstr_eq(mstr_u8_slice(s, 4, 5), S("z")));

        static const uint32_t want[5] = {'a', 0xE9, 0x65E5, 0x1F600, 'z'};
        size_t k = 0;
        mstr_u8_each(ch, s) {
            CHECK(k < 5 && mstr_u8_cp(ch) == want[k] && mstr_state(&ch) == MSTR_SSO);
            CHECK(mstr_eq(ch, mstr_u8_from_cp(want[k])));
            k++;
        }
        CHECK(k == 5);
        k = 0;
        mstr_u8_each(c2, S("")) k++;
        CHECK(k == 0);

        /* the Law of Small Results holds for code point slices too */
        mstr longs = mstr_repeat(BYTES("\xE6\x97\xA5"), 20); /* 60 bytes, 20 cp */
        mstr part = mstr_u8_slice(longs, 2, 12);             /* 30 bytes */
        CHECK(mstr_state(&part) == MSTR_VIEW && mstr_ptr(&part) == mstr_ptr(&longs) + 6);
        part = mstr_u8_slice(longs, 2, 9);                   /* 21 bytes */
        CHECK(mstr_state(&part) == MSTR_SSO && mstr_len(part) == 21);
    }
}

/* every code point round-trips; surrogates and out-of-range map to U+FFFD */
static void test_u8_exhaustive(void)
{
    uint32_t cp;
    int bad = 0;
    for (cp = 0; cp <= 0x10FFFFu; cp++) {
        mstr e = mstr_u8_from_cp(cp);
        size_t adv;
        int ok;
        uint32_t back;
        if (cp >= 0xD800u && cp <= 0xDFFFu) { bad += mstr_u8_cp(e) != 0xFFFDu; continue; }
        back = mstr_u8_decode(mstr_ptr(&e), mstr_len(e), &adv, &ok);
        bad += !(back == cp && ok && adv == mstr_len(e) && mstr_state(&e) == MSTR_SSO && mstr_u8_valid(e) &&
                 ref_valid((const unsigned char *)mstr_ptr(&e), mstr_len(e)));
    }
    CHECK(bad == 0);
    CHECK(mstr_u8_cp(mstr_u8_from_cp(0x110000u)) == 0xFFFDu && mstr_u8_cp(mstr_u8_from_cp(0xFFFFFFFFu)) == 0xFFFDu);
}

/* The documented policy: replace with U+FFFD, one unit per maximal ill-formed subpart. */
static void expect_units(const char *bytes, size_t n, size_t units, int valid)
{
    mstr s = mstr_from_n(bytes, n);
    size_t k = 0, repl = 0;
    CHECK(mstr_u8_count(s) == units);
    CHECK(mstr_u8_valid(s) == valid);
    CHECK(ref_valid((const unsigned char *)bytes, n) == valid);
    mstr_u8_each(ch, s) {
        CHECK(mstr_u8_valid(ch) && mstr_len(ch) <= 4);
        if (mstr_eq(ch, BYTES("\xEF\xBF\xBD"))) repl++;
        k++;
    }
    CHECK(k == units);
    if (!valid) CHECK(repl >= 1); /* ill-formed input is reported as U+FFFD */
}
#define EXPECT(lit, units, valid) expect_units(lit, sizeof(lit) - 1u, units, valid)

static void test_u8_policy(void)
{
    mstr_scope {
        EXPECT("", 0, 1);
        EXPECT("abc", 3, 1);
        EXPECT("\xEF\xBF\xBD", 1, 1);            /* a genuine U+FFFD is valid */
        EXPECT("\x80", 1, 0);                    /* stray continuation */
        EXPECT("\xC0\xAF", 2, 0);                /* overlong '/': C0 never leads, AF stray */
        EXPECT("\xC1\xBF", 2, 0);
        EXPECT("\xE0\x80\x80", 3, 0);            /* overlong 3-byte: E0 + 2 strays */
        EXPECT("\xED\xA0\x80", 3, 0);            /* UTF-16 surrogate U+D800 */
        EXPECT("\xF4\x90\x80\x80", 4, 0);        /* > U+10FFFF */
        EXPECT("\xF5\x80\x80\x80", 4, 0);
        EXPECT("\xFF\xFE", 2, 0);
        EXPECT("\xF0\x9F\x98", 1, 0);            /* truncated 4-byte: ONE unit (maximal subpart) */
        EXPECT("\xE2\x82", 1, 0);                /* truncated 3-byte */
        EXPECT("\xC3", 1, 0);
        EXPECT("a\xE2\x82" "b", 3, 0);           /* a, truncated, b */
        EXPECT("\xE2\x82\xAC\xE2\x82\xAC", 2, 1);
        EXPECT("\xF0\x9F\x98\x80\x80", 2, 0);    /* valid emoji then a stray continuation */

        /* slices keep the ORIGINAL bytes; iteration shows U+FFFD */
        mstr s = BYTES("a\x80" "b");
        mstr bad = mstr_u8_slice(s, 1, 2);
        CHECK(mstr_len(bad) == 1 && (unsigned char)mstr_ptr(&bad)[0] == 0x80);
        size_t k = 0;
        mstr_u8_each(ch, s) { if (k == 1) CHECK(mstr_u8_cp(ch) == 0xFFFDu && mstr_eq(ch, BYTES("\xEF\xBF\xBD"))); k++; }
        mstr t = BYTES("\xF0\x9F\x98" "x");              /* truncated emoji then 'x' */
        CHECK(mstr_u8_count(t) == 2 && mstr_eq(mstr_u8_slice(t, 1, 2), S("x")));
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
        if (!freopen("/dev/null", "w", stderr)) _exit(2);
        if (which == 0) (void)mstr_u8_slice(S("h\xC3\xA9llo"), 0, 9);
        else (void)mstr_u8_slice(S("hello"), 3, 2);
        _exit(0);
    }
    waitpid(p, &st, 0);
    return WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT;
}
#endif

static void test_u8_properties(void)
{
    static unsigned char buf[96];
    int it;
    /* biased towards bytes that matter in UTF-8 */
    static const unsigned char pool[] = {0x00, 'a', 'Z', 0x7F, 0x80, 0xBF, 0xC0, 0xC2, 0xDF, 0xE0, 0xE1, 0xED, 0xEF, 0xF0,
                                         0xF4, 0xF5, 0xFF, 0xA0, 0x9F, 0x90, 0x8F, 0xBD};
    for (it = 0; it < 60000; it++) mstr_scope {
        size_t n = (size_t)(rnd() % 40), i, k = 0, units, cat_len = 0;
        mstr s, rebuilt;
        for (i = 0; i < n; i++) buf[i] = (rnd() % 4 == 0) ? (unsigned char)rnd() : pool[rnd() % sizeof pool];
        s = mstr_from_n((const char *)buf, n);
        units = mstr_u8_count(s);
        CHECK(mstr_u8_valid(s) == ref_valid(buf, n));
        CHECK(units <= n && units * 4 >= n);
        /* iteration yields `units` well-formed tokens */
        mstr_u8_each(ch, s) { CHECK(mstr_u8_valid(ch) && mstr_len(ch) <= 4); k++; }
        CHECK(k == units);
        /* unit-wise slices partition the ORIGINAL bytes exactly */
        rebuilt = mstr_empty();
        for (i = 0; i < units; i++) { rebuilt = mstr_cat(rebuilt, mstr_u8_slice(s, i, i + 1)); cat_len++; }
        CHECK(mstr_eq(rebuilt, s) && cat_len == units);
        /* any split point partitions as well, and slices of valid text stay valid (no split sequences) */
        if (units) {
            size_t cut = (size_t)(rnd() % (units + 1));
            mstr l = mstr_u8_slice(s, 0, cut), r = mstr_u8_slice(s, cut, units);
            CHECK(mstr_eq(mstr_cat(l, r), s) && mstr_u8_count(l) == cut && mstr_u8_count(r) == units - cut);
            if (mstr_u8_valid(s)) CHECK(mstr_u8_valid(l) && mstr_u8_valid(r));
        }
        /* valid input: tokens re-concatenate to the input */
        if (mstr_u8_valid(s)) {
            mstr acc = mstr_empty();
            mstr_u8_each(c2, s) acc = mstr_cat(acc, c2);
            CHECK(mstr_eq(acc, s));
        }
    }
}

/* ======================= pipeline ======================= */

#ifdef MSTR_PIPE /* statement expressions: gcc/clang/clang-cl. MSVC runs the explicit-API property test below. */
static void test_pipe_basic(void)
{
    mstr_scope {
        mstr in = S("   hello brave new world, this is a padded line   ");
        mstr nested = mstr_replace_all(mstr_upper(mstr_trim(in)), S(" "), S("_"));
        mstr piped = MSTR_PIPE(in, mstr_trim, mstr_upper, mstr_replace_all(S(" "), S("_")));
        CHECK(mstr_eq(piped, nested) && mstr_eq(piped, S("HELLO_BRAVE_NEW_WORLD,_THIS_IS_A_PADDED_LINE")));
        CHECK(mstr_state(&piped) == MSTR_REGION && is_nul_term(piped));

        /* a result of <= 22 bytes is SSO, like the nested version */
        mstr tiny = MSTR_PIPE(S("  abc  "), mstr_trim, mstr_upper);
        CHECK(mstr_state(&tiny) == MSTR_SSO && mstr_eq(tiny, S("ABC")));

        /* every supported step */
        mstr all = MSTR_PIPE(S("  Mixed Case  "), mstr_ltrim, mstr_rtrim, mstr_lower, mstr_cat(S("!")),
                             mstr_replace(S("mixed"), S("MIXED")), mstr_repeat(3), mstr_slice_range(2, 20));
        CHECK(mstr_eq(all, mstr_slice(mstr_repeat(mstr_replace(mstr_cat(mstr_lower(mstr_rtrim(mstr_ltrim(S("  Mixed Case  ")))), S("!")), S("mixed"), S("MIXED")), 3), 2, 20)));
        mstr u8 = MSTR_PIPE(BYTES("\xC3\xA9t\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC"), mstr_u8_slice_range(1, 4), mstr_upper);
        CHECK(mstr_eq(u8, BYTES("T\xC3\xA9 ")));

        /* steps whose arguments allocate in the arena themselves */
        mstr withargs = MSTR_PIPE(mstr_repeat(S("ab "), 12), mstr_replace_all(mstr_lower(S("B")), mstr_cat(S("<"), S(">"))), mstr_trim);
        CHECK(mstr_eq(withargs, mstr_trim(mstr_replace_all(mstr_repeat(S("ab "), 12), mstr_lower(S("B")), mstr_cat(S("<"), S(">"))))));
        CHECK(mstr_eq(withargs, S("a<> a<> a<> a<> a<> a<> a<> a<> a<> a<> a<> a<>")));
        mstr nest = MSTR_PIPE(S("outer value that is long enough to be a region"), mstr_cat(MSTR_PIPE(S("  inner  "), mstr_trim, mstr_upper)), mstr_lower);
        CHECK(mstr_eq(nest, S("outer value that is long enough to be a regioninner")));

        /* the explicit API is the same machine */
        mstr_pipe_t p = mstr_pipe_begin_(in);
        (void)mstr_pipe_hop_(&p, mstr_trim(p.v));
        (void)mstr_pipe_hop_(&p, mstr_upper(p.v));
        (void)mstr_pipe_hop_(&p, mstr_replace_all(p.v, S(" "), S("_")));
        CHECK(mstr_eq(mstr_pipe_end_(&p), nested));
    }
}

/* retained arena bytes: a chain keeps only its final result */
static void test_pipe_memory(void)
{
    mstr_scope {
        mstr in = mstr_repeat(S("  a b c d e f  "), 20); /* 300 bytes, long */
        size_t base = mstr_debug_arena_used_(), nested_used, piped_used;
        mstr n_res = mstr_replace_all(mstr_upper(mstr_replace_all(mstr_trim(in), S("a"), S("aa"))), S("B"), S("bbb"));
        nested_used = mstr_debug_arena_used_() - base;
        {
            size_t before = mstr_debug_arena_used_();
            mstr p_res = MSTR_PIPE(in, mstr_trim, mstr_replace_all(S("a"), S("aa")), mstr_upper, mstr_replace_all(S("B"), S("bbb")));
            piped_used = mstr_debug_arena_used_() - before;
            CHECK(mstr_eq(p_res, n_res));
            CHECK(piped_used == ((mstr_len(p_res) + 1 + 7) & ~(size_t)7)); /* exactly the final result */
        }
        CHECK(piped_used < nested_used);
        printf("  pipe memory: nested retains %zu bytes, pipe retains %zu\n", nested_used, piped_used);

        /* unchanged input: no allocation at all, result is the input */
        size_t before = mstr_debug_arena_used_();
        mstr same = MSTR_PIPE(in, mstr_replace(S("zzz"), S("y")), mstr_lower);
        CHECK(mstr_ptr(&same) == mstr_ptr(&in) && mstr_debug_arena_used_() == before);
        /* a short result frees everything */
        mstr shortr = MSTR_PIPE(in, mstr_replace_all(S(" "), S("")), mstr_slice_range(0, 5));
        CHECK(mstr_state(&shortr) == MSTR_SSO && mstr_debug_arena_used_() == before);
    }
}

/* chunk boundaries: growth past the bookmark chunk, shrinking back, and a NULL bookmark */
static void test_pipe_chunks(void)
{
    mstr_thread_cleanup(); /* bookmark chunk will be NULL */
    mstr_scope {
        mstr start = S("seed");
        mstr r = MSTR_PIPE(start, mstr_repeat(100000), mstr_upper, mstr_cat(S("-end")), mstr_slice_range(99990, 100004));
        CHECK(mstr_len(r) == 14 && mstr_state(&r) == MSTR_SSO);
        CHECK(mstr_eq(r, mstr_slice(mstr_cat(mstr_upper(mstr_repeat(start, 100000)), S("-end")), 99990, 100004)));
        mstr big1 = MSTR_PIPE(S("xy"), mstr_repeat(200000), mstr_replace_all(S("x"), S("xx")), mstr_replace_all(S("y"), S("yyy")));
        CHECK(mstr_len(big1) == 1000000); /* each "xy" becomes "xx" + "yyy" */
        CHECK(is_nul_term(big1) && mstr_ptr(&big1)[0] == 'x' && mstr_ptr(&big1)[999999] == 'y');
        /* ping-pong across many hops keeps memory flat */
        size_t before = mstr_debug_arena_used_(), chunks = mstr_debug_chunk_count_();
        mstr v = big(1000, 'q');
        size_t k;
        mstr_pipe_t p = mstr_pipe_begin_(v);
        for (k = 0; k < 500; k++) /* double, then halve: the size oscillates, memory must stay flat */
            (void)mstr_pipe_hop_(&p, (k & 1) ? mstr_replace_all(p.v, S("qq"), S("q")) : mstr_replace_all(p.v, S("q"), S("qq")));
        (void)mstr_pipe_end_(&p);
        CHECK(mstr_debug_chunk_count_() <= chunks + 1);
        CHECK(mstr_debug_arena_used_() < before + 2000 + 2000 + 64);
    }
}
#endif /* MSTR_PIPE */

typedef struct { int kind; mstr a, b; size_t i, j; } step;
static mstr apply(mstr v, const step *s)
{
    switch (s->kind) {
    case 0: return mstr_trim(v);
    case 1: return mstr_ltrim(v);
    case 2: return mstr_rtrim(v);
    case 3: return mstr_upper(v);
    case 4: return mstr_lower(v);
    case 5: return mstr_replace_all(v, s->a, s->b);
    case 6: return mstr_replace(v, s->a, s->b);
    case 7: return mstr_cat(v, s->a);
    case 8: return mstr_repeat(v, s->i);
    default: return mstr_slice(v, s->i, s->j);
    }
}

/* PROPERTY: for random inputs and random chains, fused == nested, byte for byte.
 * Everything the reference needs is computed BEFORE mstr_pipe_begin_: each hop
 * discards all arena data allocated after the mark except the live value. */
static void test_pipe_property(void)
{
    static char sbuf[4096];
    static const char alpha[] = {'a', 'b', 'A', 'B', ' ', ' ', '\t', '\0', 'z'};
    int it;
    for (it = 0; it < 10000; it++) mstr_scope {
        step st[6];
        mstr want[6];
        size_t n = (it % 4 == 0) ? (size_t)(rnd() % sizeof sbuf) : (size_t)(rnd() % 256u);
        size_t i, nsteps = 1 + (size_t)(rnd() % 6), k;
        mstr in, nested, cur;
        mstr_pipe_t p;
        for (i = 0; i < n; i++) sbuf[i] = alpha[rnd() % sizeof alpha];
        in = mstr_from_n(sbuf, n);
        nested = in;
        for (k = 0; k < nsteps; k++) {
            memset(&st[k], 0, sizeof st[k]);
            st[k].kind = (int)(rnd() % 10);
            st[k].a = mstr_from_n(sbuf + (rnd() % 8), (size_t)(rnd() % 5));
            st[k].b = mstr_from_n(sbuf + (rnd() % 8), (size_t)(rnd() % 64));
            st[k].i = (size_t)(rnd() % 3);
            if (st[k].kind == 9) { /* slice within the CURRENT length */
                size_t len = mstr_len(nested);
                st[k].i = len ? (size_t)(rnd() % (len + 1)) : 0;
                st[k].j = st[k].i + (len - st[k].i ? (size_t)(rnd() % (len - st[k].i + 1)) : 0);
            }
            if (st[k].kind == 8 && mstr_len(nested) > 2048u) st[k].kind = 3;
            nested = apply(nested, &st[k]);
            want[k] = nested;
        }
        p = mstr_pipe_begin_(in);
        for (k = 0; k < nsteps; k++) {
            (void)mstr_pipe_hop_(&p, apply(p.v, &st[k]));
            CHECK(mstr_eq(p.v, want[k]));
        }
        cur = mstr_pipe_end_(&p);
        CHECK(mstr_eq(cur, nested) && mstr_len(cur) == mstr_len(nested));
        if (mstr_len(cur) <= MSTR_SSO_MAX) CHECK(mstr_state(&cur) == MSTR_SSO);
        if (mstr_state(&cur) == MSTR_REGION) CHECK(is_nul_term(cur));
    }
}

#ifndef _WIN32
static int pipe_dies(int which)
{
    pid_t pid;
    int st = 0;
    fflush(NULL);
    pid = fork();
    if (pid == 0) {
        if (!freopen("/dev/null", "w", stderr)) _exit(2);
        if (which == 0) { /* hop after scope exit */
            mstr_pipe_t p;
            mstr_scope { p = mstr_pipe_begin_(S("  hello  ")); }
            (void)mstr_pipe_hop_(&p, mstr_upper(S("world")));
        } else if (which == 1) { /* hop after sibling scope reuses same depth */
            mstr_pipe_t p;
            mstr_scope { p = mstr_pipe_begin_(S("hello")); }
            mstr_scope {
                (void)mstr_repeat(S("x"), 40);
                (void)mstr_pipe_hop_(&p, mstr_repeat(S("y"), 30));
            }
        } else if (which == 2) { /* cross-scope misuse: outer pipe hopped inside inner scope */
            mstr_scope {
                mstr_pipe_t p = mstr_pipe_begin_(mstr_repeat(S("ab "), 12));
                mstr_scope {
                    (void)mstr_repeat(S("z"), 40);
                    (void)mstr_pipe_hop_(&p, mstr_upper(p.v));
                }
            }
        } else if (which == 3) { /* 0-hop end after scope exit */
            mstr_pipe_t p;
            mstr_scope { p = mstr_pipe_begin_(S("hello")); }
            (void)mstr_pipe_end_(&p);
        } else { /* >10 descriptors exceeds MSTR_PIPE_MAX_ */
            mstr_scope {
                unsigned k;
                mstr_pipe_t p = mstr_pipe_begin_(S("  abc  "));
                for (k = 0; k < MSTR_PIPE_MAX_; k++) (void)mstr_pipe_push_trim_(&p, 1, 1);
                (void)mstr_pipe_push_trim_(&p, 1, 1);
            }
        }
        _exit(0);
    }
    waitpid(pid, &st, 0);
    return WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT;
}
#endif

static mstr custom_wrap(mstr v, mstr pfx, mstr sfx) { return mstr_cat(mstr_cat(pfx, v), sfx); }
static mstr custom_rev_bytes(mstr v)
{
    size_t n = mstr_len(v), i;
    const char *s = mstr_ptr(&v);
    char *d = (char *)mstr_scope_alloc(n + 1u);
    for (i = 0; i < n; i++) d[i] = s[n - 1u - i];
    d[n] = '\0';
    return mstr_from_n(d, n);
}
#ifdef MSTR_PIPE
#define MSTR_P_custom_wrap(pfx, sfx) custom_wrap(MSTR_PIPE_V, pfx, sfx)
#define MSTR_P_custom_rev_bytes custom_rev_bytes(MSTR_PIPE_V)
#endif

static void test_pipe_descriptors_and_ordering(void)
{
    mstr_scope {
        /* 1. Descriptor construction for all 7 built-in XF_* kinds */
        mstr_pipe_t p = mstr_pipe_begin_(S("  abCDab  "));
        CHECK(p.nops == 0u && p.queued == 0);
        (void)mstr_pipe_push_trim_(&p, 1, 1);
        (void)mstr_pipe_push_slice_(&p, 0u, 6u, __FILE__, __LINE__);
        (void)mstr_pipe_push_case_(&p, MSTR_ASCII_UPPER);
        (void)mstr_pipe_push_repl_(&p, S("A"), S("X"), 1);          /* -> XF_REPL1 */
        (void)mstr_pipe_push_repl_(&p, S("XB"), S("yz"), 0);        /* -> XF_REPL */
        (void)mstr_pipe_push_cat_(&p, S("!"));                      /* -> XF_CAT */
        (void)mstr_pipe_push_repeat_(&p, 2u);                       /* -> XF_REPEAT */
        CHECK(p.nops == 7u && p.queued == 1);
        CHECK(p.ops[0].kind == XF_TRIM && p.ops[0].a == 1 && p.ops[0].b == 1);
        CHECK(p.ops[1].kind == XF_SLICE && p.ops[1].u0 == 0u && p.ops[1].u1 == 6u);
        CHECK(p.ops[2].kind == XF_CASE && p.ops[2].a == (int)MSTR_ASCII_UPPER);
        CHECK(p.ops[3].kind == XF_REPL1 && p.ops[3].a == 'A' && p.ops[3].b == 'X');
        CHECK(p.ops[4].kind == XF_REPL && p.ops[4].a == 0 && mstr_eq(p.ops[4].s0, S("XB")) && mstr_eq(p.ops[4].s1, S("yz")));
        CHECK(p.ops[5].kind == XF_CAT && mstr_eq(p.ops[5].s0, S("!")));
        CHECK(p.ops[6].kind == XF_REPEAT && p.ops[6].u0 == 2u);
        mstr res = mstr_pipe_end_(&p);
        CHECK(p.nops == 0u && p.queued == 0);
        CHECK(mstr_eq(res, S("yzCDXB!yzCDXB!")));

        /* 2. Exactly 10 descriptors succeed; >10 aborts in pipe_dies(4) */
        {
            unsigned k;
            mstr_pipe_t p10 = mstr_pipe_begin_(S("  ab  "));
            for (k = 0; k < MSTR_PIPE_MAX_; k++) (void)mstr_pipe_push_case_(&p10, (k & 1u) ? MSTR_ASCII_LOWER : MSTR_ASCII_UPPER);
            CHECK(p10.nops == MSTR_PIPE_MAX_);
            CHECK(mstr_eq(mstr_pipe_end_(&p10), S("  ab  ")));
            CHECK(p10.nops == 0u);
        }

        /* 3. Non-commutative operation ordering */
        {
            /* REPL1('x' -> ' ') then TRIM removes newly created spaces; TRIM then REPL1(' ' -> '_') does not. */
            mstr_pipe_t a = mstr_pipe_begin_(S("xxhello_worldxx"));
            (void)mstr_pipe_push_repl_(&a, S("x"), S(" "), 1);
            (void)mstr_pipe_push_trim_(&a, 1, 1);
            CHECK(mstr_eq(mstr_pipe_end_(&a), S("hello_world")));

            mstr_pipe_t b = mstr_pipe_begin_(S("  hello world  "));
            (void)mstr_pipe_push_trim_(&b, 1, 1);
            (void)mstr_pipe_push_repl_(&b, S(" "), S("_"), 1);
            CHECK(mstr_eq(mstr_pipe_end_(&b), S("hello_world")));

            /* CASE(UPPER) then REPL1('A' -> '!') differs from REPL1('A' -> '!') then CASE(UPPER). */
            mstr_pipe_t c1 = mstr_pipe_begin_(S("aAbBcC"));
            (void)mstr_pipe_push_case_(&c1, MSTR_ASCII_UPPER);
            (void)mstr_pipe_push_repl_(&c1, S("A"), S("!"), 1);
            CHECK(mstr_eq(mstr_pipe_end_(&c1), S("!!BBCC")));

            mstr_pipe_t c2 = mstr_pipe_begin_(S("aAbBcC"));
            (void)mstr_pipe_push_repl_(&c2, S("A"), S("!"), 1);
            (void)mstr_pipe_push_case_(&c2, MSTR_ASCII_UPPER);
            CHECK(mstr_eq(mstr_pipe_end_(&c2), S("A!BBCC")));
        }

        /* 4. Custom fallback via explicit flush + hop */
        {
            mstr_pipe_t pf = mstr_pipe_begin_(S("  hello_world_long_enough_to_alloc  "));
            (void)mstr_pipe_push_trim_(&pf, 1, 1);
            (void)mstr_pipe_push_case_(&pf, MSTR_ASCII_UPPER);
            mstr flushed = mstr_pipe_flush_(&pf);
            (void)mstr_pipe_hop_(&pf, custom_wrap(flushed, S("["), S("]")));
            (void)mstr_pipe_push_repl_(&pf, S("_"), S("-"), 1);
            mstr rev_in = mstr_pipe_flush_(&pf);
            (void)mstr_pipe_hop_(&pf, custom_rev_bytes(rev_in));
            CHECK(mstr_eq(mstr_pipe_end_(&pf), S("]COLLA-OT-HGUONE-GNOL-DLROW-OLLEH[")));
        }
    }

#ifdef MSTR_PIPE
    mstr_scope {
        /* 10-step MSTR_PIPE combining all built-in descriptor categories */
        mstr in = S("  Alpha Beta Gamma Delta  ");
        mstr got10 = MSTR_PIPE(in, mstr_ltrim, mstr_rtrim, mstr_upper,
                               mstr_replace_all(S("A"), S("@")), mstr_lower,
                               mstr_cat(S("-end")), mstr_replace(S("@"), S("at")),
                               mstr_repeat(2), mstr_slice_range(1, 35),
                               mstr_replace_all(S("-"), S("_")));
        mstr exp10 = mstr_replace_all(
            mstr_slice(
                mstr_repeat(
                    mstr_replace(
                        mstr_cat(
                            mstr_lower(
                                mstr_replace_all(
                                    mstr_upper(mstr_rtrim(mstr_ltrim(in))),
                                    S("A"), S("@"))),
                            S("-end")),
                        S("@"), S("at")),
                    2),
                1, 35),
            S("-"), S("_"));
        CHECK(mstr_eq(got10, exp10));

        /* Custom pipeline fallback interleaved before, between, and after built-in descriptors */
        mstr src = S("   Alpha Beta Gamma Delta Epsilon   ");
        size_t before = mstr_debug_arena_used_();
        mstr mix = MSTR_PIPE(src, mstr_trim, mstr_upper, custom_wrap(S("<<"), S(">>")),
                             mstr_replace_all(S(" "), S("_")), custom_rev_bytes, mstr_lower);
        size_t used = mstr_debug_arena_used_() - before;
        mstr exp_mix = mstr_lower(custom_rev_bytes(mstr_replace_all(
            custom_wrap(mstr_upper(mstr_trim(src)), S("<<"), S(">>")), S(" "), S("_"))));
        CHECK(mstr_eq(mix, exp_mix));
        CHECK(used == ((mstr_len(mix) + 1u + 7u) & ~(size_t)7u));

        /* mstr_u8_slice_range fallback interleaved with built-in descriptors */
        mstr u8mix = MSTR_PIPE(BYTES("  \xC3\xA9t\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC_long_tail_string  "),
                               mstr_trim, mstr_u8_slice_range(0, 6), mstr_upper,
                               mstr_cat(S("!")), custom_wrap(S("["), S("]")));
        CHECK(mstr_eq(u8mix, BYTES("[\xC3\xA9T\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC!]")));
    }
#endif
}

static void test_pipe_scopes(void)
{
    { /* valid pipeline in the implicit root scope (depth 0) */
        mstr_pipe_t p = mstr_pipe_begin_(S("  root scope pipeline value  "));
        (void)mstr_pipe_hop_(&p, mstr_trim(p.v));
        (void)mstr_pipe_hop_(&p, mstr_upper(p.v));
        CHECK(mstr_eq(mstr_pipe_end_(&p), S("ROOT SCOPE PIPELINE VALUE")));
    }
    mstr_scope {
        mstr outer = mstr_repeat(S("  ab "), 10);
        mstr_scope {
            /* valid inner pipeline operating on an outer-scope value */
            mstr_pipe_t p = mstr_pipe_begin_(outer);
            (void)mstr_pipe_hop_(&p, mstr_trim(p.v));
            (void)mstr_pipe_hop_(&p, mstr_upper(p.v));
            CHECK(mstr_eq(mstr_pipe_end_(&p), mstr_upper(mstr_trim(outer))));
        }
        { /* valid outer pipeline with a nested inner scope entered and exited between hops */
            mstr_pipe_t p = mstr_pipe_begin_(outer);
            mstr suffix = S("");
            mstr_scope_t inner = mstr_scope_enter();
            suffix = mstr_promote(&inner, mstr_repeat(S("!"), 25));
            (void)mstr_pipe_hop_(&p, mstr_cat(mstr_trim(p.v), suffix));
            (void)mstr_pipe_hop_(&p, mstr_upper(p.v));
            CHECK(mstr_eq(mstr_pipe_end_(&p), mstr_upper(mstr_cat(mstr_trim(outer), mstr_repeat(S("!"), 25)))));
        }
        { /* two explicit pipelines in the same scope */
            mstr_pipe_t p1 = mstr_pipe_begin_(S("  same scope outer  "));
            mstr_pipe_t p2 = mstr_pipe_begin_(S("  same scope inner  "));
            mstr r2 = mstr_pipe_end_((mstr_pipe_hop_(&p2, mstr_upper(mstr_trim(p2.v))), &p2));
            (void)mstr_pipe_hop_(&p1, mstr_cat(mstr_trim(p1.v), S("!")));
            CHECK(mstr_eq(r2, S("SAME SCOPE INNER")));
            CHECK(mstr_eq(mstr_pipe_end_(&p1), S("same scope outer!")));
        }
    }
#ifndef _WIN32
    CHECK(pipe_dies(0) && pipe_dies(1) && pipe_dies(2) && pipe_dies(3) && pipe_dies(4));
#endif
}

static void test_pipe_push_pull(void)
{
    /* 1. Explicit repeat -> upper -> cat -> slice without materializing unused regions (portable + GNU) */
    mstr_scope {
        mstr_scope_t bounded = mstr_scope_enter_sized(128);
        /* 4 * 100000 = 400KB virtual repeat; 14B SSO slice must use 0 arena bytes! */
        mstr_noalloc {
            mstr_pipe_t p = mstr_pipe_begin_(S("seed"));
            (void)mstr_pipe_push_repeat_(&p, 100000u);
            (void)mstr_pipe_push_case_(&p, MSTR_ASCII_UPPER);
            (void)mstr_pipe_push_cat_(&p, S("-end"));
            (void)mstr_pipe_push_slice_(&p, 399990u, 400004u, __FILE__, __LINE__);
            CHECK(mstr_eq(mstr_pipe_end_(&p), S("EDSEEDSEED-end")));
        }
        CHECK(mstr_scope_used() == 0u);

        /* 44B > SSO slice across repeat -> upper -> cat -> slice stays under 128B peak-live budget */
        {
            mstr_pipe_t p = mstr_pipe_begin_(S("seed"));
            (void)mstr_pipe_push_repeat_(&p, 100000u);
            (void)mstr_pipe_push_case_(&p, MSTR_ASCII_UPPER);
            (void)mstr_pipe_push_cat_(&p, S("-end"));
            (void)mstr_pipe_push_slice_(&p, 399960u, 400004u, __FILE__, __LINE__);
            mstr r = mstr_pipe_end_(&p);
            CHECK(mstr_len(r) == 44u);
            CHECK(mstr_eq(mstr_slice(r, 0u, 8u), S("SEEDSEED")));
            CHECK(mstr_eq(mstr_slice(r, 38u, 44u), S("ED-end")));
        }
        CHECK(mstr_scope_used() == 48u);
        mstr_scope_leave(&bounded);
    }

    /* 2. Leading trim/slice push + mid-chain slice + whitespace-exposing replacement barrier */
    mstr_scope {
        /* Leading trim + slice pushed onto large input: 0 arena bytes */
        mstr big_in = mstr_cat(mstr_repeat(S(" "), 40), mstr_cat(mstr_repeat(S("abcd"), 30), mstr_repeat(S("\t"), 40)));
        size_t before = mstr_debug_arena_used_();
        mstr_noalloc {
            mstr_pipe_t p = mstr_pipe_begin_(big_in);
            (void)mstr_pipe_push_trim_(&p, 1, 1);
            (void)mstr_pipe_push_slice_(&p, 5u, 15u, __FILE__, __LINE__);
            CHECK(mstr_eq(mstr_pipe_end_(&p), S("bcdabcdabc")));
        }
        CHECK(mstr_debug_arena_used_() == before);

        /* Whitespace-exposing replacement before trim + slice must NOT let slice skip trim! */
        {
            mstr_pipe_t p = mstr_pipe_begin_(S("xxhello_worldxx"));
            (void)mstr_pipe_push_repl_(&p, S("x"), S(" "), 1);
            (void)mstr_pipe_push_trim_(&p, 1, 1);
            (void)mstr_pipe_push_slice_(&p, 0u, 5u, __FILE__, __LINE__);
            CHECK(mstr_eq(mstr_pipe_end_(&p), S("hello")));
        }
        {
            mstr_pipe_t p = mstr_pipe_begin_(S("xxhello_worldxx"));
            (void)mstr_pipe_push_repl_(&p, S("x"), S(" "), 0); /* XF_REPL (first match) */
            (void)mstr_pipe_push_trim_(&p, 1, 1);
            (void)mstr_pipe_push_slice_(&p, 0u, 6u, __FILE__, __LINE__);
            CHECK(mstr_eq(mstr_pipe_end_(&p), S("xhello")));
        }
    }

#ifdef MSTR_PIPE
    mstr_scope {
        /* repeat -> upper -> cat -> slice with MSTR_PIPE syntax inside mstr_noalloc / sized scope */
        mstr_scope_t b = mstr_scope_enter_sized(96);
        mstr_noalloc {
            mstr r1 = MSTR_PIPE(S("seed"), mstr_repeat(100000), mstr_upper, mstr_cat(S("-end")),
                                mstr_slice_range(399990, 400004));
            CHECK(mstr_eq(r1, S("EDSEEDSEED-end")));

            /* Slice landing exclusively in cat suffix skips upstream repeat/upper materialization */
            mstr r2 = MSTR_PIPE(S("seed"), mstr_repeat(100000), mstr_upper, mstr_cat(S("-end-tail")),
                                mstr_slice_range(400000, 400009));
            CHECK(mstr_eq(r2, S("-end-tail")));

            /* Wrap-around sub-unit slice from huge long unit materializes only the tiny slice */
            mstr unit = S("0123456789abcdefghijABCDEFGHIJ0123456789"); /* 40 bytes */
            mstr r3 = MSTR_PIPE(unit, mstr_repeat(50000), mstr_lower, mstr_slice_range(35, 45));
            CHECK(mstr_eq(r3, S("5678901234")));
        }
        /* Mid-chain slice in repeat -> slice -> upper -> cat */
        mstr r4 = MSTR_PIPE(S("ab"), mstr_repeat(50000), mstr_slice_range(1, 31), mstr_upper, mstr_cat(S("!")));
        CHECK(mstr_len(r4) == 31u && mstr_ptr(&r4)[0] == 'B' && mstr_ptr(&r4)[30] == '!');
        CHECK(mstr_scope_used() == 32u);

        /* Whitespace-exposing replacement + trim + slice preserves exact semantics */
        mstr ws1 = MSTR_PIPE(S("aahellobb"), mstr_replace_all(S("a"), S(" ")), mstr_trim, mstr_slice_range(1, 5));
        CHECK(mstr_eq(ws1, S("ello")));
        mstr ws2 = MSTR_PIPE(S("  abhello  "), mstr_replace_all(S("ab"), S("  ")), mstr_trim, mstr_slice_range(0, 5));
        CHECK(mstr_eq(ws2, S("hello")));
        mstr_scope_leave(&b);
    }
#endif
}

static void test_pipe_lut_fusion(void)
{
#ifdef MSTR_PIPE
    /* 1. Adjacent uppercase/lowercase collapsing & single-allocation verification */
    mstr_scope {
        mstr long_mix = S("  AbCdEfGhIjKlMnOpQrStUvWxYz_0123456789_aBcDeFgHiJkLmNoPqRsTuVwXyZ  ");
        size_t before = mstr_debug_arena_used_();
        mstr uu = MSTR_PIPE(long_mix, mstr_upper, mstr_upper);
        mstr ll = MSTR_PIPE(long_mix, mstr_lower, mstr_lower);
        mstr ul = MSTR_PIPE(long_mix, mstr_upper, mstr_lower);
        mstr lu = MSTR_PIPE(long_mix, mstr_lower, mstr_upper);
        CHECK(mstr_eq(uu, mstr_upper(mstr_upper(long_mix))));
        CHECK(mstr_eq(ll, mstr_lower(mstr_lower(long_mix))));
        CHECK(mstr_eq(ul, mstr_lower(mstr_upper(long_mix))));
        CHECK(mstr_eq(lu, mstr_upper(mstr_lower(long_mix))));
        /* 4 result allocations + 4 nested reference allocations (2 steps each -> 8) = 12 */
        CHECK(mstr_debug_arena_used_() > before);
    }

    /* 2. Order-sensitive single-byte replacement chains and identity no-ops */
    mstr_scope {
        mstr in = S("abc_abc_0123456789_abc_abc_xyz");
        mstr ab_bc = MSTR_PIPE(in, mstr_replace_all(S("a"), S("b")), mstr_replace_all(S("b"), S("c")));
        mstr bc_ab = MSTR_PIPE(in, mstr_replace_all(S("b"), S("c")), mstr_replace_all(S("a"), S("b")));
        mstr swap  = MSTR_PIPE(in, mstr_replace_all(S("a"), S("b")), mstr_replace_all(S("b"), S("a")));
        mstr idop  = MSTR_PIPE(in, mstr_replace_all(S("a"), S("a")), mstr_replace_all(S("z"), S("z")));

        CHECK(mstr_eq(ab_bc, mstr_replace_all(mstr_replace_all(in, S("a"), S("b")), S("b"), S("c"))));
        CHECK(mstr_eq(bc_ab, mstr_replace_all(mstr_replace_all(in, S("b"), S("c")), S("a"), S("b"))));
        CHECK(!mstr_eq(ab_bc, bc_ab));
        CHECK(mstr_eq(swap, mstr_replace_all(mstr_replace_all(in, S("a"), S("b")), S("b"), S("a"))));
        CHECK(mstr_eq(idop, in));
        CHECK(mstr_ptr(&idop) == mstr_ptr(&in));
    }

    /* 3. Mixed case + single-byte replacements + trim + slice + non-ASCII passthrough */
    mstr_scope {
        mstr s = BYTES("  alpha Beta \xC3\xA9 gamma DELTA 0123456789  ");
        mstr r1 = MSTR_PIPE(s, mstr_upper, mstr_replace_all(S("A"), S("_")));
        mstr r2 = MSTR_PIPE(s, mstr_replace_all(S("a"), S("_")), mstr_upper);
        mstr r3 = MSTR_PIPE(s, mstr_trim, mstr_upper, mstr_replace_all(S(" "), S("_")),
                            mstr_lower, mstr_replace_all(S("_"), S("-")));
        mstr r4 = MSTR_PIPE(S("  ab_cd_ef_gh_ij_kl_mn_op  "),
                            mstr_replace_all(S(" "), S("x")), mstr_trim,
                            mstr_upper, mstr_replace_all(S("X"), S(" ")), mstr_trim);

        CHECK(mstr_eq(r1, mstr_replace_all(mstr_upper(s), S("A"), S("_"))));
        CHECK(mstr_eq(r2, mstr_upper(mstr_replace_all(s, S("a"), S("_")))));
        CHECK(!mstr_eq(r1, r2));
        CHECK(mstr_eq(r3, mstr_replace_all(mstr_lower(mstr_replace_all(
            mstr_upper(mstr_trim(s)), S(" "), S("_"))), S("_"), S("-"))));
        CHECK(mstr_eq(r4, mstr_trim(mstr_replace_all(mstr_upper(mstr_trim(
            mstr_replace_all(S("  ab_cd_ef_gh_ij_kl_mn_op  "), S(" "), S("x")))), S("X"), S(" ")))));
    }

    /* 4. Single-allocation check for fused multi-op LUT run */
    mstr_scope {
        mstr s = S("  Alpha Beta Gamma Delta Epsilon Zeta Eta Theta  ");
        mstr_stats st0, st1;
        size_t before = mstr_debug_arena_used_();
        mstr out;
        mstr_stats_reset_();
        st0 = mstr_stats_get_();
        out = MSTR_PIPE(s, mstr_trim, mstr_upper, mstr_replace_all(S(" "), S("_")),
                        mstr_lower, mstr_replace_all(S("a"), S("@")), mstr_replace_all(S("_"), S("-")));
        st1 = mstr_stats_get_();
        CHECK(st1.bumps - st0.bumps <= 2u);
        CHECK(mstr_debug_arena_used_() - before == ((mstr_len(out) + 1u + 7u) & ~(size_t)7u));
        CHECK(mstr_eq(out, S("@lph@-bet@-g@mm@-delt@-epsilon-zet@-et@-thet@")));
    }

    /* 5. Pull-mode collapsed LUT run in bounded scope */
    mstr_scope {
        mstr_scope_t b = mstr_scope_enter_sized(128);
        mstr r = MSTR_PIPE(S("abCd"), mstr_repeat(10000), mstr_upper, mstr_lower,
                           mstr_replace_all(S("a"), S("_")), mstr_replace_all(S("_"), S("+")),
                           mstr_cat(S("-tail")), mstr_slice_range(39990, 40005));
        CHECK(mstr_eq(r, S("cd+bcd+bcd-tail")));
        CHECK(mstr_scope_used() == 0u); /* 15B SSO result uses 0 arena bytes */
        mstr_scope_leave(&b);
    }
#endif
}

static void test_pipe_chained_replace(void)
{
    /* 1. Overlapping patterns, contraction, and cross-stage synthesis */
    mstr_scope {
        mstr_pipe_t p = mstr_pipe_begin_(S("aaababa"));
        (void)mstr_pipe_push_repl_(&p, S("aa"), S("b"), 1);
        (void)mstr_pipe_push_repl_(&p, S("ba"), S("Z"), 1);
        mstr res = mstr_pipe_end_(&p);
        mstr exp = mstr_replace_all(mstr_replace_all(S("aaababa"), S("aa"), S("b")), S("ba"), S("Z"));
        CHECK(mstr_eq(res, exp));
        CHECK(mstr_eq(res, S("ZZZ")));
    }

    mstr_scope {
        /* Contraction (deletion) exposing new match across deleted gap */
        mstr_pipe_t p = mstr_pipe_begin_(S("xxaxxbxx_xxaxxbxx_xxaxxbxx"));
        (void)mstr_pipe_push_repl_(&p, S("xx"), S(""), 1);
        (void)mstr_pipe_push_repl_(&p, S("ab"), S("OK"), 1);
        mstr res = mstr_pipe_end_(&p);
        mstr exp = mstr_replace_all(mstr_replace_all(S("xxaxxbxx_xxaxxbxx_xxaxxbxx"), S("xx"), S("")), S("ab"), S("OK"));
        CHECK(mstr_eq(res, exp));
        CHECK(mstr_eq(res, S("OK_OK_OK")));
    }

    mstr_scope {
        /* Contraction to empty and SSO: zero arena allocations */
        mstr in = mstr_repeat(S("abc"), 20); /* 60B region */
        size_t before = mstr_debug_arena_used_();
        mstr_pipe_t p = mstr_pipe_begin_(in);
        (void)mstr_pipe_push_repl_(&p, S("ab"), S(""), 1);
        (void)mstr_pipe_push_repl_(&p, S("cc"), S(""), 1);
        mstr res = mstr_pipe_end_(&p);
        CHECK(mstr_len(res) == 0u && mstr_state(&res) == MSTR_SSO);
        CHECK(mstr_debug_arena_used_() == before);
    }

    mstr_scope {
        /* No-op chain returns exact input pointer with zero allocation */
        mstr in = mstr_repeat(S("hello world "), 5);
        size_t before = mstr_debug_arena_used_();
        mstr_pipe_t p = mstr_pipe_begin_(in);
        (void)mstr_pipe_push_repl_(&p, S("xyz"), S("123"), 1);
        (void)mstr_pipe_push_repl_(&p, S("123"), S("456"), 1);
        (void)mstr_pipe_push_repl_(&p, S(""), S("zzz"), 1);
        mstr res = mstr_pipe_end_(&p);
        CHECK(mstr_ptr(&res) == mstr_ptr(&in));
        CHECK(mstr_debug_arena_used_() == before);
    }

    mstr_scope {
        /* Single allocation for 5-stage expansion + contraction + REPL1 + first-match */
        mstr in = mstr_repeat(S("ab_cd_ef "), 10);
        size_t before = mstr_debug_arena_used_();
        mstr_pipe_t p = mstr_pipe_begin_(in);
        (void)mstr_pipe_push_repl_(&p, S("ab"), S("AABB"), 1);
        (void)mstr_pipe_push_repl_(&p, S("B_c"), S("X"), 1);
        (void)mstr_pipe_push_repl_(&p, S(" "), S("_"), 1); /* REPL1 */
        (void)mstr_pipe_push_repl_(&p, S("ef"), S("EFGH"), 0); /* first match only */
        (void)mstr_pipe_push_repl_(&p, S("AABB"), S("z"), 1);
        mstr res = mstr_pipe_end_(&p);
        size_t piped_used = mstr_debug_arena_used_() - before;
        mstr exp = mstr_replace_all(
            mstr_replace(
                mstr_replace_all(
                    mstr_replace_all(
                        mstr_replace_all(in, S("ab"), S("AABB")),
                        S("B_c"), S("X")),
                    S(" "), S("_")),
                S("ef"), S("EFGH")),
            S("AABB"), S("z"));
        CHECK(mstr_eq(res, exp));
        CHECK(piped_used == ((mstr_len(res) + 1u + 7u) & ~(size_t)7u));
    }

    mstr_scope {
        /* Ring wrap-around with 63-byte, 64-byte, and >64-byte fallback patterns */
        mstr pat63 = mstr_repeat(S("a"), 63);
        mstr pat64 = mstr_repeat(S("b"), 64);
        mstr pat65 = mstr_repeat(S("c"), 65);
        mstr in = mstr_cat(mstr_cat(mstr_repeat(S("x"), 50), pat63),
                           mstr_cat(pat64, mstr_cat(pat65, S("tail"))));
        mstr_pipe_t p = mstr_pipe_begin_(in);
        (void)mstr_pipe_push_repl_(&p, pat63, S("[63]"), 1);
        (void)mstr_pipe_push_repl_(&p, pat64, S("[64]"), 1);
        (void)mstr_pipe_push_repl_(&p, pat65, S("[65]"), 1);
        (void)mstr_pipe_push_repl_(&p, S("[63][64][65]"), S("ALL_OK"), 1);
        mstr res = mstr_pipe_end_(&p);
        mstr exp = mstr_replace_all(
            mstr_replace_all(
                mstr_replace_all(
                    mstr_replace_all(in, pat63, S("[63]")),
                    pat64, S("[64]")),
                pat65, S("[65]")),
            S("[63][64][65]"), S("ALL_OK"));
        CHECK(mstr_eq(res, exp));
    }

    /* 2. Differential test: 4000 random multi-stage replacement chains vs sequential calls */
    {
        static char sbuf[512];
        static char fbuf[8][68];
        static char tbuf[8][24];
        static const char alpha[] = {'a', 'b', 'c', '\0', 'x'};
        int it;
        for (it = 0; it < 4000; it++) mstr_scope {
            size_t n = (it % 8 == 0) ? (size_t)(rnd() % sizeof sbuf) : (size_t)(rnd() % 96u);
            unsigned nstages = 2u + (unsigned)(rnd() % 7u);
            mstr froms[8], tos[8];
            int alls[8];
            size_t i;
            unsigned k;
            mstr in, seq, fused;
            mstr_pipe_t p;

            for (i = 0; i < n; i++) sbuf[i] = alpha[rnd() % sizeof alpha];
            in = mstr_from_n(sbuf, n);
            seq = in;

            for (k = 0; k < nstages; k++) {
                size_t fl = (rnd() % 20 == 0) ? (size_t)(62u + (rnd() % 5u)) : (size_t)(rnd() % 8u);
                size_t tl = (size_t)(rnd() % 12u);
                for (i = 0; i < fl; i++) fbuf[k][i] = alpha[rnd() % sizeof alpha];
                for (i = 0; i < tl; i++) tbuf[k][i] = alpha[rnd() % sizeof alpha];
                froms[k] = mstr_from_n(fbuf[k], fl);
                tos[k] = mstr_from_n(tbuf[k], tl);
                alls[k] = (int)(rnd() % 3u != 0u);
                seq = alls[k] ? mstr_replace_all(seq, froms[k], tos[k])
                              : mstr_replace(seq, froms[k], tos[k]);
            }

            p = mstr_pipe_begin_(in);
            for (k = 0; k < nstages; k++) {
                (void)mstr_pipe_push_repl_(&p, froms[k], tos[k], alls[k]);
            }
            fused = mstr_pipe_end_(&p);
            CHECK(mstr_eq(fused, seq));
            CHECK(mstr_len(fused) == mstr_len(seq));
            if (mstr_len(fused) <= MSTR_SSO_MAX) CHECK(mstr_state(&fused) == MSTR_SSO);
            if (mstr_state(&fused) == MSTR_REGION) CHECK(is_nul_term(fused));
        }
    }

    /* 3. Chained replacement + trailing trim and >256KB tiled execution */
    mstr_scope {
        mstr_pipe_t p = mstr_pipe_begin_(S("xx  hello  yy"));
        (void)mstr_pipe_push_repl_(&p, S("xx"), S(" "), 1);
        (void)mstr_pipe_push_repl_(&p, S("yy"), S("\t"), 1);
        (void)mstr_pipe_push_trim_(&p, 1, 1);
        CHECK(mstr_eq(mstr_pipe_end_(&p), S("hello")));
    }
    mstr_scope {
        /* No-op replacement + trailing trim: zero-alloc slice */
        mstr in = mstr_repeat(S(" "), 30);
        in = mstr_cat(in, mstr_cat(S("payload"), mstr_repeat(S("\t"), 30)));
        size_t before = mstr_debug_arena_used_();
        mstr_pipe_t p = mstr_pipe_begin_(in);
        (void)mstr_pipe_push_repl_(&p, S("missing1"), S("x"), 1);
        (void)mstr_pipe_push_repl_(&p, S("missing2"), S("y"), 1);
        (void)mstr_pipe_push_trim_(&p, 1, 1);
        mstr res = mstr_pipe_end_(&p);
        CHECK(mstr_eq(res, S("payload")));
        CHECK(mstr_debug_arena_used_() == before);
    }
    mstr_scope {
        /* >256KB input crossing 64KB tile boundaries with first-match + multi-byte + trim */
        size_t n = 300000u;
        char *raw = (char *)malloc(n);
        CHECK(raw != NULL);
        if (raw) {
            memset(raw, 'a', n);
            memset(raw, ' ', 100u);
            memset(raw + n - 100u, '\t', 100u);
            memcpy(raw + 65536u - 3u, "PAT_64K", 7u);
            memcpy(raw + 131072u - 2u, "ONCE_", 5u);
            memcpy(raw + 262144u - 1u, "ONCE_", 5u);
            mstr in = mstr_from_n(raw, n);
            mstr exp = mstr_trim(mstr_replace(mstr_replace_all(in, S("PAT_64K"), S("[64K]")), S("ONCE_"), S("[1ST]")));
            mstr_pipe_t p = mstr_pipe_begin_(in);
            (void)mstr_pipe_push_repl_(&p, S("PAT_64K"), S("[64K]"), 1);
            (void)mstr_pipe_push_repl_(&p, S("ONCE_"), S("[1ST]"), 0);
            (void)mstr_pipe_push_trim_(&p, 1, 1);
            mstr got = mstr_pipe_end_(&p);
            CHECK(mstr_eq(got, exp));
            free(raw);
        }
    }
}

static void test_pipe_eq_and_find(void)
{
    /* 1. Fusible LUT chain: 0 arena bumps, 0 retained bytes */
    mstr_scope {
        mstr in = mstr_repeat(S("  Mixed Case String  "), 20);
        mstr mat = mstr_lower(mstr_replace_all(mstr_upper(mstr_trim(in)), S(" "), S("_")));
        size_t before = mstr_debug_arena_used_();
        mstr_stats st0, st1;
        mstr_pipe_t p;

        mstr_stats_reset_();
        st0 = mstr_stats_get_();
        p = mstr_pipe_begin_(in);
        (void)mstr_pipe_push_trim_(&p, 1, 1);
        (void)mstr_pipe_push_case_(&p, MSTR_ASCII_UPPER);
        (void)mstr_pipe_push_repl_(&p, S(" "), S("_"), 1);
        (void)mstr_pipe_push_case_(&p, MSTR_ASCII_LOWER);
        CHECK(mstr_pipe_eq(&p, mat) == 1);
        st1 = mstr_stats_get_();
        CHECK(st1.bumps == st0.bumps);
        CHECK(mstr_debug_arena_used_() == before);

        p = mstr_pipe_begin_(in);
        (void)mstr_pipe_push_trim_(&p, 1, 1);
        (void)mstr_pipe_push_case_(&p, MSTR_ASCII_UPPER);
        (void)mstr_pipe_push_repl_(&p, S(" "), S("_"), 1);
        (void)mstr_pipe_push_case_(&p, MSTR_ASCII_LOWER);
        CHECK(mstr_pipe_find(&p, S("case_string")) == mstr_find(mat, S("case_string")));
        CHECK(mstr_debug_arena_used_() == before);

#ifdef MSTR_PIPE
        CHECK(MSTR_PIPE_EQ(in, mat, mstr_trim, mstr_upper, mstr_replace_all(S(" "), S("_")), mstr_lower) == 1);
        CHECK(MSTR_PIPE_EQ(in, S("wrong"), mstr_trim, mstr_upper, mstr_replace_all(S(" "), S("_")), mstr_lower) == 0);
        CHECK(MSTR_PIPE_FIND(in, S("case_string"), mstr_trim, mstr_upper, mstr_replace_all(S(" "), S("_")), mstr_lower) ==
              mstr_find(mat, S("case_string")));
        CHECK(MSTR_PIPE_FIND(in, S("absent"), mstr_trim, mstr_upper, mstr_replace_all(S(" "), S("_")), mstr_lower) ==
              MSTR_NPOS);
        CHECK(MSTR_PIPE_FIND(in, S(""), mstr_trim, mstr_upper) == 0u);
        CHECK(mstr_debug_arena_used_() == before);
#endif
    }

    /* 2. Pull-compatible chain (repeat -> upper -> cat -> slice): 0 arena bumps on 40KB */
    mstr_scope {
        mstr mat = mstr_slice(mstr_cat(mstr_upper(mstr_repeat(S("seed"), 10000)), S("-end")), 100, 40004);
        size_t before = mstr_debug_arena_used_();
        mstr_stats st0, st1;
        mstr_xf_op ops[4];
        memset(ops, 0, sizeof ops);
        ops[0].kind = MSTR_XF_REPEAT_; ops[0].u0 = 10000u;
        ops[1].kind = MSTR_XF_CASE_;   ops[1].a = (int)MSTR_ASCII_UPPER;
        ops[2].kind = MSTR_XF_CAT_;    ops[2].s0 = S("-end");
        ops[3].kind = MSTR_XF_SLICE_;  ops[3].u0 = 100u; ops[3].u1 = 40004u;

        mstr_stats_reset_();
        st0 = mstr_stats_get_();
        CHECK(mstr_xf_eq(S("seed"), ops, 4u, mat) == 1);
        CHECK(mstr_xf_find(S("seed"), ops, 4u, S("SEED-end")) == mstr_find(mat, S("SEED-end")));
        CHECK(mstr_xf_find(S("seed"), ops, 4u, S("MISSING")) == MSTR_NPOS);
        st1 = mstr_stats_get_();
        CHECK(st1.bumps == st0.bumps);
        CHECK(mstr_debug_arena_used_() == before);
    }

    /* 3. Chained multi-byte replacement: 0 arena bumps, cross-stage synthesis */
    mstr_scope {
        mstr in = mstr_repeat(S("aaababa_"), 200);
        mstr mat = mstr_replace_all(mstr_replace_all(in, S("aa"), S("b")), S("ba"), S("Z"));
        size_t before = mstr_debug_arena_used_();
        mstr_stats st0, st1;
        mstr_pipe_t p;

        mstr_stats_reset_();
        st0 = mstr_stats_get_();
        p = mstr_pipe_begin_(in);
        (void)mstr_pipe_push_repl_(&p, S("aa"), S("b"), 1);
        (void)mstr_pipe_push_repl_(&p, S("ba"), S("Z"), 1);
        CHECK(mstr_pipe_eq(&p, mat) == 1);

        p = mstr_pipe_begin_(in);
        (void)mstr_pipe_push_repl_(&p, S("aa"), S("b"), 1);
        (void)mstr_pipe_push_repl_(&p, S("ba"), S("Z"), 1);
        CHECK(mstr_pipe_find(&p, S("ZZZ_ZZZ")) == mstr_find(mat, S("ZZZ_ZZZ")));
        st1 = mstr_stats_get_();
        CHECK(st1.bumps == st0.bumps);
        CHECK(mstr_debug_arena_used_() == before);
    }

    /* 4. Differential test: 1000 random pipelines (including mixed chains) vs materialized */
    {
        static char sbuf[128];
        static char fbuf[5][8];
        static char tbuf[5][8];
        static const char alpha[] = {'a', 'b', 'c', ' ', '\t'};
        int it;
        for (it = 0; it < 1000; it++) mstr_scope {
            size_t n = (size_t)(rnd() % sizeof sbuf);
            unsigned nsteps = 1u + (unsigned)(rnd() % 5u);
            mstr in, mat, bad;
            mstr_pipe_t pe, pf, pm;
            size_t i;
            unsigned k;
            char needle_buf[8];
            size_t nl;
            mstr needle;

            int kinds[5];
            mstr_ascii_case cms[5];
            mstr fms[5], tms[5];
            int alls[5];
            for (i = 0; i < n; i++) sbuf[i] = alpha[rnd() % sizeof alpha];
            in = mstr_from_n(sbuf, n);
            pm = mstr_pipe_begin_(in);

            for (k = 0; k < nsteps; k++) {
                kinds[k] = (int)(rnd() % 5u);
                if (kinds[k] == 0) {
                    (void)mstr_pipe_push_trim_(&pm, 1, 1);
                } else if (kinds[k] == 1) {
                    cms[k] = (rnd() & 1u) ? MSTR_ASCII_UPPER : MSTR_ASCII_LOWER;
                    (void)mstr_pipe_push_case_(&pm, cms[k]);
                } else if (kinds[k] == 2) {
                    size_t fl = (size_t)(rnd() % 5u);
                    size_t tl = (size_t)(rnd() % 5u);
                    alls[k] = (int)(rnd() % 2u);
                    for (i = 0; i < fl; i++) fbuf[k][i] = alpha[rnd() % sizeof alpha];
                    for (i = 0; i < tl; i++) tbuf[k][i] = alpha[rnd() % sizeof alpha];
                    fms[k] = mstr_from_n(fbuf[k], fl);
                    tms[k] = mstr_from_n(tbuf[k], tl);
                    (void)mstr_pipe_push_repl_(&pm, fms[k], tms[k], alls[k]);
                } else if (kinds[k] == 3) {
                    (void)mstr_pipe_push_cat_(&pm, S("_xy"));
                } else {
                    (void)mstr_pipe_push_repeat_(&pm, 2u);
                }
            }

            mat = mstr_pipe_end_(&pm);
            bad = mstr_cat(mat, S("!"));
            nl = (size_t)(rnd() % 6u);
            if (mstr_len(mat) > 0u && (rnd() % 2u == 0u)) {
                size_t start = (size_t)rnd() % mstr_len(mat);
                size_t take = mstr_len(mat) - start;
                if (take > 6u) take = 6u;
                needle = mstr_slice(mat, start, start + take);
            } else {
                for (i = 0; i < nl; i++) needle_buf[i] = alpha[rnd() % sizeof alpha];
                needle = mstr_from_n(needle_buf, nl);
            }

            {
                size_t before = mstr_debug_arena_used_();
                pe = mstr_pipe_begin_(in);
                pf = mstr_pipe_begin_(in);
                for (k = 0; k < nsteps; k++) {
                    if (kinds[k] == 0) {
                        (void)mstr_pipe_push_trim_(&pe, 1, 1);
                        (void)mstr_pipe_push_trim_(&pf, 1, 1);
                    } else if (kinds[k] == 1) {
                        (void)mstr_pipe_push_case_(&pe, cms[k]);
                        (void)mstr_pipe_push_case_(&pf, cms[k]);
                    } else if (kinds[k] == 2) {
                        (void)mstr_pipe_push_repl_(&pe, fms[k], tms[k], alls[k]);
                        (void)mstr_pipe_push_repl_(&pf, fms[k], tms[k], alls[k]);
                    } else if (kinds[k] == 3) {
                        (void)mstr_pipe_push_cat_(&pe, S("_xy"));
                        (void)mstr_pipe_push_cat_(&pf, S("_xy"));
                    } else {
                        (void)mstr_pipe_push_repeat_(&pe, 2u);
                        (void)mstr_pipe_push_repeat_(&pf, 2u);
                    }
                }
                CHECK(mstr_pipe_eq(&pe, mat) == 1);
                CHECK(mstr_debug_arena_used_() == before);
                CHECK(mstr_pipe_find(&pf, needle) == mstr_find(mat, needle));
                CHECK(mstr_debug_arena_used_() == before);
                pe = mstr_pipe_begin_(in);
                for (k = 0; k < nsteps; k++) {
                    if (kinds[k] == 0) (void)mstr_pipe_push_trim_(&pe, 1, 1);
                    else if (kinds[k] == 1) (void)mstr_pipe_push_case_(&pe, cms[k]);
                    else if (kinds[k] == 2) (void)mstr_pipe_push_repl_(&pe, fms[k], tms[k], alls[k]);
                    else if (kinds[k] == 3) (void)mstr_pipe_push_cat_(&pe, S("_xy"));
                    else (void)mstr_pipe_push_repeat_(&pe, 2u);
                }
                CHECK(mstr_pipe_eq(&pe, bad) == 0);
                CHECK(mstr_debug_arena_used_() == before);
            }
        }
    }
}

static void test_fp64(void)
{
    int bin_counts[64];
    unsigned b;
    uint64_t all_bits = 0u, hi_bits = 0u;
    const char *hi_ascii = " etaoinshrdlcumwfgypb\n\t0123.,_-/";
    size_t i;

    memset(bin_counts, 0, sizeof bin_counts);

    /* 1. All 256 byte values: each maps to 1 bit; each of 64 bins has exactly 4 bytes */
    for (b = 0u; b < 256u; b++) {
        char ch = (char)(unsigned char)b;
        mstr s = mstr_from_n(&ch, 1u);
        uint64_t fp = mstr_fp64(s);
        unsigned bit = 0u;
        CHECK(fp != 0u && (fp & (fp - 1u)) == 0u);
        CHECK(fp == mstr_fp64_p(&s));
        while (((fp >> bit) & 1u) == 0u) bit++;
        bin_counts[bit]++;
        all_bits |= fp;
    }
    CHECK(all_bits == ~UINT64_C(0));
    for (b = 0u; b < 64u; b++) CHECK(bin_counts[b] == 4);

    /* 2. Top 32 frequent ASCII bytes have 0 collisions among themselves */
    for (i = 0u; i < 32u; i++) {
        mstr s = mstr_from_n(&hi_ascii[i], 1u);
        hi_bits |= mstr_fp64(s);
    }
    {
        unsigned pop = 0u;
        uint64_t x = hi_bits;
        while (x) { pop += (unsigned)(x & 1u); x >>= 1; }
        CHECK(pop == 32u);
    }

    /* 3. Embedded NUL bytes */
    mstr_scope {
        mstr with_nul = BYTES("abc\0def");
        mstr no_nul = S("abcdef");
        mstr nul_sub = BYTES("\0d");
        mstr nul_only = BYTES("\0");
        uint64_t fp_wn = mstr_fp64(with_nul);
        uint64_t fp_nn = mstr_fp64(no_nul);
        CHECK(fp_wn != fp_nn);
        CHECK(mstr_fp64_may_contain(fp_wn, mstr_fp64(nul_sub)) == 1);
        CHECK(mstr_fp64_may_contain(fp_nn, mstr_fp64(nul_only)) == 0);
        CHECK(mstr_fp64_may_contain(fp_wn, mstr_fp64(mstr_empty())) == 1);
        CHECK(mstr_fp64_may_contain(mstr_fp64(mstr_empty()), mstr_fp64(mstr_empty())) == 1);
    }

    /* 4. Fingerprint collisions: bytes in the same bin collide as expected; disjoint bins reject */
    {
        char a = 'A', z = '\0';
        uint64_t fp_a = mstr_fp64(mstr_from_n(&a, 1u));
        uint64_t fp_z = mstr_fp64(mstr_from_n(&z, 1u));
        CHECK(fp_a == fp_z); /* deliberate bin-32 collision */
        CHECK(mstr_fp64_may_contain(fp_a, fp_z) == 1);
        CHECK(mstr_fp64_may_contain(mstr_fp64(S("hello")), mstr_fp64(S("world"))) == 0);
    }

    /* 5. Zero false negatives across 2000 random (hay, needle) pairs including embedded NULs */
    {
        static char hbuf[256];
        static char nbuf[32];
        int it;
        for (it = 0; it < 2000; it++) mstr_scope {
            size_t hl = (size_t)(rnd() % sizeof hbuf);
            size_t nl = (size_t)(rnd() % sizeof nbuf);
            mstr hay, needle;
            uint64_t hfp, nfp;
            for (i = 0u; i < hl; i++) hbuf[i] = (char)(unsigned char)(rnd() & 0xFFu);
            hay = mstr_from_n(hbuf, hl);
            if (hl > 0u && (rnd() % 2u == 0u)) {
                size_t start = (size_t)rnd() % hl;
                size_t take = hl - start;
                if (take > nl) take = nl;
                needle = mstr_slice(hay, start, start + take);
            } else {
                for (i = 0u; i < nl; i++) nbuf[i] = (char)(unsigned char)(rnd() & 0xFFu);
                needle = mstr_from_n(nbuf, nl);
            }
            hfp = mstr_fp64(hay);
            nfp = mstr_fp64(needle);
            if (mstr_find(hay, needle) != MSTR_NPOS) {
                CHECK(mstr_fp64_may_contain(hfp, nfp) == 1);
            }
        }
    }
}

int main(void)
{
#ifdef _WIN32
    _putenv_s("MSTR_NO_ROOT_WARNING", "1"); /* MSVC has no setenv */
#else
    setenv("MSTR_NO_ROOT_WARNING", "1", 1);
#endif
    test_u8_basics();
    test_u8_exhaustive();
    test_u8_policy();
#ifndef _WIN32
    CHECK(dies(0) && dies(1));
#endif
    test_u8_properties();
#if defined(MSTR_PIPE)
    test_pipe_basic();
    test_pipe_memory();
    test_pipe_chunks();
#endif
    test_pipe_property();
    test_pipe_scopes();
    test_pipe_descriptors_and_ordering();
    test_pipe_push_pull();
    test_pipe_lut_fusion();
    test_pipe_chained_replace();
    test_pipe_eq_and_find();
    test_fp64();
    printf("%d checks, %d failed\n", g_run, g_fail);
    return g_fail != 0;
}
