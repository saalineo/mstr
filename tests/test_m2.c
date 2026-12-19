/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
#include "mstr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static int g_fail, g_run;
#define CHECK(c)                                                                         \
    do {                                                                                 \
        g_run++;                                                                         \
        if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
    } while (0)

static mstr big(size_t n, char ch)
{
    mstr r;
    char *d = (char *)malloc(n);
    memset(d, ch, n);
    r = mstr_from_n(d, n);
    free(d);
    return r;
}
static int is_nul_term(mstr s) { return mstr_ptr(&s)[mstr_len(s)] == '\0'; }

static void test_cat(void)
{
    mstr_scope {
        mstr a = mstr_cat(S("hello, "), S("world"));
        CHECK(mstr_state(&a) == MSTR_SSO && mstr_eq(a, S("hello, world")));
        mstr b = mstr_cat(S("0123456789012"), S("456789012")); /* 22 */
        CHECK(mstr_state(&b) == MSTR_SSO && mstr_len(b) == 22);
        mstr c = mstr_cat(S("0123456789012"), S("4567890123")); /* 23 */
        CHECK(mstr_state(&c) == MSTR_REGION && mstr_len(c) == 23 && is_nul_term(c));
        CHECK(mstr_eq(mstr_cat(S(""), S("")), S("")));
        mstr e = mstr_cat(S("a\0b"), S("\0c"));
        CHECK(mstr_len(e) == 5 && mstr_ptr(&e)[2] == 'b' && mstr_ptr(&e)[3] == '\0');
        mstr v = mstr_cat(c, c);
        CHECK(mstr_len(v) == 46 && mstr_find(v, S("3012")) == 22);
    }
}

static void test_replace(void)
{
    mstr_scope {
        CHECK(mstr_eq(mstr_replace(S("a-b-c"), S("-"), S("+")), S("a+b-c")));
        CHECK(mstr_eq(mstr_replace_all(S("a-b-c"), S("-"), S("+")), S("a+b+c")));
        CHECK(mstr_eq(mstr_replace_all(S("aaa"), S("aa"), S("b")), S("ba"))); /* non-overlapping */
        CHECK(mstr_eq(mstr_replace_all(S("abc"), S("b"), S("")), S("ac")));
        CHECK(mstr_eq(mstr_replace_all(S("abc"), S("abc"), S("")), S("")));
        CHECK(mstr_eq(mstr_replace_all(S("a.b"), S("."), S("<->")), S("a<->b")));
        size_t before = mstr_debug_arena_used_();
        mstr h = S("no match anywhere in this long literal text");
        mstr r = mstr_replace_all(h, S("zzz"), S("y"));
        CHECK(mstr_ptr(&r) == mstr_ptr(&h) && mstr_debug_arena_used_() == before); /* no alloc */
        CHECK(mstr_eq(mstr_replace_all(S("abc"), S(""), S("x")), S("abc")));        /* empty from */
        mstr grown = mstr_replace_all(S("x.y.z"), S("."), S("[a long replacement text]"));
        CHECK(mstr_state(&grown) == MSTR_REGION && is_nul_term(grown));
        CHECK(mstr_eq(grown, S("x[a long replacement text]y[a long replacement text]z")));
        mstr nul = mstr_replace_all(mstr_from_n("a\0b\0c", 5), mstr_from_n("\0", 1), S("--"));
        CHECK(mstr_eq(nul, S("a--b--c")));

        /* Stack-cache boundaries for fl > 1 (cache holds 64 match offsets):
         * 0 matches, exactly 64 matches, and >64 matches (expansion, contraction,
         * empty replacement, and overlapping patterns across the boundary). */
        {
            static const size_t counts[] = {0, 64, 65, 100};
            size_t ci, k;
            for (ci = 0; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
                size_t n = counts[ci];
                mstr in = mstr_cat(mstr_repeat(S("x-ab-"), n), S("tail"));
                mstr exp_grow = mstr_cat(mstr_repeat(S("x-ABCDEF-"), n), S("tail"));
                mstr exp_shrink = mstr_cat(mstr_repeat(S("x-Z-"), n), S("tail"));
                mstr exp_empty = mstr_cat(mstr_repeat(S("x--"), n), S("tail"));
                if (n == 0) {
                    mstr long_in = mstr_repeat(S("x-yz-"), 20);
                    size_t arena_b = mstr_debug_arena_used_();
                    mstr z = mstr_replace_all(in, S("ab"), S("ABCDEF"));
                    mstr zl = mstr_replace_all(long_in, S("ab"), S("ABCDEF"));
                    CHECK(mstr_eq(z, in) && mstr_ptr(&zl) == mstr_ptr(&long_in) &&
                          mstr_debug_arena_used_() == arena_b);
                } else {
                    CHECK(mstr_eq(mstr_replace_all(in, S("ab"), S("ABCDEF")), exp_grow));
                    CHECK(mstr_eq(mstr_replace_all(in, S("ab"), S("Z")), exp_shrink));
                    CHECK(mstr_eq(mstr_replace_all(in, S("ab"), S("")), exp_empty));
                }
                /* Single replacement should only touch the first match. */
                if (n > 0) {
                    mstr exp_one = mstr_cat(S("x-ABCDEF-"),
                                            mstr_cat(mstr_repeat(S("x-ab-"), n - 1), S("tail")));
                    CHECK(mstr_eq(mstr_replace(in, S("ab"), S("ABCDEF")), exp_one));
                }
            }
            /* Overlapping pattern across the 64-match boundary: "aa" in 2*n + 1 'a's */
            for (k = 64; k <= 66; k++) {
                mstr aas = mstr_repeat(S("a"), 2 * k + 1);
                mstr exp_ov = mstr_cat(mstr_repeat(S("b"), k), S("a"));
                CHECK(mstr_eq(mstr_replace_all(aas, S("aa"), S("b")), exp_ov));
            }
            /* Overlapping pattern "aba" in "ababa..." crossing cache boundary */
            {
                mstr in_ov = mstr_repeat(S("ab"), 131); /* 262 bytes: "ab" repeated */
                /* "ababa" contains non-overlapping "aba" starting at 0, 4, 8, ... */
                size_t expected_hits = (mstr_len(in_ov) >= 3) ? (mstr_len(in_ov) - 3) / 4 + 1 : 0;
                mstr got = mstr_replace_all(in_ov, S("aba"), S("XXXX"));
                CHECK(mstr_len(got) == mstr_len(in_ov) + expected_hits);
            }
        }
    }
}

static void test_case_fmt_misc(void)
{
    mstr_scope {
        CHECK(mstr_eq(mstr_upper(S("Hello, World 1!")), S("HELLO, WORLD 1!")));
        CHECK(mstr_eq(mstr_lower(S("Hello, World 1!")), S("hello, world 1!")));
        mstr up = S("ALREADY UPPER CASE BUT LONG ENOUGH TO BE STATIC");
        CHECK(mstr_ptr((mstr[1]){mstr_upper(up)}) == mstr_ptr(&up)); /* unchanged: same bytes */
        mstr lng = mstr_lower(S("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"));
        CHECK(mstr_state(&lng) == MSTR_REGION && mstr_eq(lng, S("abcdefghijklmnopqrstuvwxyz0123456789")));
        CHECK(mstr_eq(mstr_upper(mstr_from_n("\xe9z", 2)), mstr_from_n("\xe9Z", 2))); /* bytes >127 untouched */

        /* The fused form has exactly the nested operation's semantics, but no
         * intermediate REGIONs. Its match is against the case-mapped bytes. */
        mstr fused = mstr_trim_case_replace_all(S("  a b a b a b a b a b a b  "),
                                                 MSTR_ASCII_UPPER, S("A B"), S("long"));
        mstr nested = mstr_replace_all(mstr_upper(mstr_trim(S("  a b a b a b a b a b a b  "))),
                                       S("A B"), S("long"));
        CHECK(mstr_eq(fused, nested) && mstr_state(&fused) == MSTR_REGION && is_nul_term(fused));
        CHECK(mstr_eq(mstr_trim_case_replace_all(S("  MiXeD  "), MSTR_ASCII_LOWER, S("ix"), S("_")), S("m_ed")));
        CHECK(mstr_eq(mstr_trim_case_replace_all(S("  unchanged  "), MSTR_ASCII_KEEP, S(""), S("x")), S("unchanged")));

        mstr f = mstr_fmt("%d-%s", 42, "x");
        CHECK(mstr_state(&f) == MSTR_SSO && mstr_eq(f, S("42-x")));
        mstr f22 = mstr_fmt("%022d", 7);
        CHECK(mstr_state(&f22) == MSTR_SSO && mstr_len(f22) == 22);
        mstr fl = mstr_fmt("%s|%s|%d", "a fairly long first part", "second", 123456);
        CHECK(mstr_state(&fl) == MSTR_REGION && mstr_eq(fl, S("a fairly long first part|second|123456")));

        CHECK(mstr_eq(mstr_repeat(S("ab"), 3), S("ababab")));
        CHECK(mstr_is_empty(mstr_repeat(S("ab"), 0)) && mstr_is_empty(mstr_repeat(S(""), 99)));
        mstr rl = mstr_repeat(S("0123456789"), 5);
        CHECK(mstr_state(&rl) == MSTR_REGION && mstr_len(rl) == 50 && is_nul_term(rl));
        mstr parts[3] = {S("a"), S("bb"), S("ccc")};
        CHECK(mstr_eq(mstr_join(S(", "), parts, 3), S("a, bb, ccc")));
        CHECK(mstr_is_empty(mstr_join(S(","), parts, 0)));
        CHECK(mstr_eq(mstr_join(S(","), parts, 1), S("a")));
    }
}

static void test_iter(void)
{
    mstr_scope {
        size_t before = mstr_debug_arena_used_(), n = 0;
        mstr expect[4] = {S("a"), S("b"), S(""), S("c")};
        mstr_each(tok, S("a,b,,c"), S(",")) {
            CHECK(n < 4 && mstr_eq(tok, expect[n]));
            n++;
        }
        CHECK(n == 4);
        mstr text = S("one two  three four five six seven eight nine ten");
        n = 0;
        mstr_each(w, text, S(" ")) { n++; CHECK(mstr_state(&w) == MSTR_SSO); }
        CHECK(n == 11); /* 10 words + one empty from the double space */
        CHECK(mstr_debug_arena_used_() == before);        /* zero allocation */

        n = 0;
        mstr_each(t, S(""), S(",")) { n++; CHECK(mstr_is_empty(t)); }
        CHECK(n == 1);
        n = 0;
        mstr_each(t0, S(""), S("")) { n++; CHECK(mstr_is_empty(t0)); }
        CHECK(n == 1);
        n = 0;
        mstr_each(t1, S(""), S("::")) { n++; CHECK(mstr_is_empty(t1)); }
        CHECK(n == 1);
        {
            mstr lead_trail[3] = {S(""), S("a"), S("")};
            n = 0;
            mstr_each(t2, S(",a,"), S(",")) { CHECK(n < 3 && mstr_eq(t2, lead_trail[n])); n++; }
            CHECK(n == 3);
        }
        {
            mstr only_delims[4] = {S(""), S(""), S(""), S("")};
            n = 0;
            mstr_each(td, S(",,,"), S(",")) { CHECK(n < 4 && mstr_eq(td, only_delims[n])); n++; }
            CHECK(n == 4);
            n = 0;
            mstr_each(td2, S("::::"), S("::")) { CHECK(n < 3 && mstr_is_empty(td2)); n++; }
            CHECK(n == 3);
        }
        {
            mstr consec[4] = {S("a"), S(""), S(""), S("b")};
            n = 0;
            mstr_each(tc, S("a,,,b"), S(",")) { CHECK(n < 4 && mstr_eq(tc, consec[n])); n++; }
            CHECK(n == 4);
            n = 0;
            mstr_each(tc2, S("a<><>b"), S("<>")) { CHECK(n < 3 && mstr_eq(tc2, n == 1 ? S("") : (n == 0 ? S("a") : S("b")))); n++; }
            CHECK(n == 3);
        }
        /* exact 22-byte SSO input and shorter-than-22-byte SSO input */
        {
            mstr s22 = mstr_from("0123456789,01234567890");
            mstr e22[2] = {S("0123456789"), S("01234567890")};
            CHECK(mstr_len(s22) == 22 && mstr_state(&s22) == MSTR_SSO);
            n = 0;
            mstr_each(tok22, s22, S(",")) {
                CHECK(n < 2 && mstr_state(&tok22) == MSTR_SSO && mstr_eq(tok22, e22[n]));
                n++;
            }
            CHECK(n == 2);
        }
        n = 0;
        mstr_each(t3, S("abc"), S("")) { n++; CHECK(mstr_eq(t3, S("abc"))); }
        CHECK(n == 1);
        n = 0;
        mstr_each(t4, S("a<>b<>c"), S("<>")) n++;
        CHECK(n == 3);
        n = 0;
        mstr_each(t5, S("a,b,c,d"), S(",")) { n++; if (n == 2) break; }
        CHECK(n == 2);
        /* nested */
        n = 0;
        mstr_each(row, S("a b;c d e;f"), S(";")) { mstr_each(cell, row, S(" ")) { (void)cell; n++; } }
        CHECK(n == 6);

        /* long (> 22 bytes) inputs: REGION/VIEW, leading/trailing/consecutive delims, SSO vs VIEW tokens */
        mstr src = S("0123456789012345678901234,abcdefghijklmnopqrstuvwxyz");
        n = 0;
        mstr_each(lt, src, S(",")) {
            CHECK(mstr_state(&lt) == MSTR_VIEW);
            CHECK(mstr_ptr(&lt) == mstr_ptr(&src) + (n ? 26 : 0));
            n++;
        }
        CHECK(n == 2);
        {
            mstr reg = mstr_from(",short,,0123456789012345678901,01234567890123456789012,");
            mstr exp[6] = {
                S(""), S("short"), S(""),
                S("0123456789012345678901"),
                S("01234567890123456789012"),
                S("")
            };
            n = 0;
            mstr_each(rt, reg, S(",")) {
                CHECK(n < 6 && mstr_eq(rt, exp[n]));
                if (n == 4) {
                    CHECK(mstr_len(rt) == 23 && mstr_state(&rt) == MSTR_VIEW);
                    CHECK(mstr_ptr(&rt) == mstr_ptr(&reg) + 31);
                } else {
                    CHECK(mstr_state(&rt) == MSTR_SSO);
                }
                n++;
            }
            CHECK(n == 6);
            mstr nodelim = mstr_from("abcdefghijklmnopqrstuvwxyz012345");
            n = 0;
            mstr_each(nd, nodelim, S(",")) {
                CHECK(mstr_state(&nd) == MSTR_VIEW && mstr_eq(nd, nodelim));
                n++;
            }
            CHECK(n == 1);
            mstr empty_d = mstr_from("abcdefghijklmnopqrstuvwxyz012345");
            n = 0;
            mstr_each(ed, empty_d, S("")) {
                CHECK(mstr_state(&ed) == MSTR_VIEW && mstr_eq(ed, empty_d));
                n++;
            }
            CHECK(n == 1);
        }

        n = 0;
        mstr lines[4] = {S("l1"), S(""), S("l3"), S("last")};
        mstr_lines(ln2, S("l1\r\n\nl3\nlast")) { CHECK(n < 4 && mstr_eq(ln2, lines[n])); n++; }
        CHECK(n == 4);
        n = 0;
        mstr_lines(ln3, S("a\nb\n")) n++;
        CHECK(n == 2);
        n = 0;
        mstr_lines(ln4, S("")) n++;
        CHECK(n == 0);
        n = 0;
        mstr_lines(ln5, S("\n")) { n++; CHECK(mstr_is_empty(ln5)); }
        CHECK(n == 1);
        {
            n = 0;
            mstr_lines(l_crlf, S("\r\n")) { n++; CHECK(mstr_is_empty(l_crlf)); }
            CHECK(n == 1);
            n = 0;
            mstr_lines(l_cr2, S("\r\n\r\n")) { n++; CHECK(mstr_is_empty(l_cr2)); }
            CHECK(n == 2);
            mstr cr_exp[2] = {S("a\r"), S("b")};
            n = 0;
            mstr_lines(l_dblcr, S("a\r\r\nb\n")) { CHECK(n < 2 && mstr_eq(l_dblcr, cr_exp[n])); n++; }
            CHECK(n == 2);
            n = 0;
            mstr_lines(l_barecr, S("abc\r")) { CHECK(n == 0 && mstr_eq(l_barecr, S("abc\r"))); n++; }
            CHECK(n == 1);
            mstr long_lines = mstr_from("short\r\n0123456789012345678901\n01234567890123456789012\r\n012345678901234567890123\n");
            mstr ll_exp[4] = {
                S("short"),
                S("0123456789012345678901"),
                S("01234567890123456789012"),
                S("012345678901234567890123")
            };
            n = 0;
            mstr_lines(ll, long_lines) {
                CHECK(n < 4 && mstr_eq(ll, ll_exp[n]));
                if (n < 2) CHECK(mstr_state(&ll) == MSTR_SSO);
                else CHECK(mstr_state(&ll) == MSTR_VIEW);
                n++;
            }
            CHECK(n == 4);
        }

        /* 64-byte block and scalar tail boundaries */
        {
            char buf[200];
            size_t len;
            /* exact 64-byte and 128-byte inputs with no delimiter */
            memset(buf, 'x', 128);
            mstr b64 = mstr_from_n(buf, 64), b128 = mstr_from_n(buf, 128);
            n = 0;
            mstr_each(t64, b64, S(",")) { CHECK(mstr_eq(t64, b64) && mstr_state(&t64) == MSTR_VIEW); n++; }
            CHECK(n == 1);
            n = 0;
            mstr_each(t128, b128, S(",")) { CHECK(mstr_eq(t128, b128) && mstr_state(&t128) == MSTR_VIEW); n++; }
            CHECK(n == 1);

            /* delimiters at 0, 63, 64, 65, 127, 128 (straddling block boundary) */
            memset(buf, 'a', 130);
            buf[0] = ',';
            buf[63] = ',';
            buf[64] = ',';
            buf[65] = ',';
            buf[127] = ',';
            buf[128] = ',';
            {
                mstr bnd = mstr_from_n(buf, 130);
                size_t exp_lens[7] = {0, 62, 0, 0, 61, 0, 1};
                n = 0;
                mstr_each(tb, bnd, S(",")) {
                    CHECK(n < 7 && mstr_len(tb) == exp_lens[n]);
                    n++;
                }
                CHECK(n == 7);
            }

            /* multi-block token (> 128 bytes) followed by dense tokens and tail */
            memset(buf, 'm', 150);
            buf[135] = ',';
            buf[137] = ',';
            buf[140] = ',';
            {
                mstr mb = mstr_from_n(buf, 150);
                size_t exp_lens[4] = {135, 1, 2, 9};
                n = 0;
                mstr_each(tm, mb, S(",")) {
                    CHECK(n < 4 && mstr_len(tm) == exp_lens[n]);
                    n++;
                }
                CHECK(n == 4);
            }

            /* \r\n straddling 64-byte and 128-byte boundaries */
            memset(buf, 'z', 140);
            buf[63] = '\r'; buf[64] = '\n';
            buf[127] = '\r'; buf[128] = '\n';
            {
                mstr crlf_bnd = mstr_from_n(buf, 140);
                size_t exp_lens[3] = {63, 62, 11};
                n = 0;
                mstr_lines(lb, crlf_bnd) {
                    CHECK(n < 3 && mstr_len(lb) == exp_lens[n]);
                    n++;
                }
                CHECK(n == 3);
            }

            /* length sweep across 0..140 bytes checking join(each) == src */
            for (len = 0; len <= 140; len++) {
                mstr_scope {
                    size_t j, k = 0;
                    mstr parts[32];
                    for (j = 0; j < len; j++) {
                        if (j % 7 == 0) buf[j] = ',';
                        else if (j % 11 == 0) buf[j] = '\n';
                        else if (j % 11 == 10 && j + 1 < len) buf[j] = '\r';
                        else buf[j] = (char)('a' + (int)(j % 26));
                    }
                    mstr s = mstr_from_n(buf, len);
                    mstr_each(tok, s, S(",")) { CHECK(k < 32); parts[k++] = tok; }
                    CHECK(k >= 1 && mstr_eq(mstr_join(S(","), parts, k), s));
                    mstr_lines(ln, s) { CHECK(mstr_find(ln, S("\n")) == MSTR_NPOS); }
                }
            }
        }

        size_t cnt = 0;
        mstr *arr = mstr_split(S("x,yy,,zzz"), S(","), &cnt);
        CHECK(cnt == 4 && mstr_eq(arr[0], S("x")) && mstr_eq(arr[1], S("yy")) && mstr_is_empty(arr[2]) && mstr_eq(arr[3], S("zzz")));
        CHECK(((uintptr_t)arr & 7u) == 0);
        arr = mstr_split(S(""), S(","), &cnt);
        CHECK(cnt == 1 && mstr_is_empty(arr[0]));
        arr = mstr_split(S("abc"), S(""), &cnt);
        CHECK(cnt == 1 && mstr_eq(arr[0], S("abc")));
        arr = mstr_split(S(""), S(""), &cnt);
        CHECK(cnt == 1 && mstr_is_empty(arr[0]));
        arr = mstr_split(S("a,b"), S(","), NULL);
        CHECK(mstr_eq(arr[0], S("a")) && mstr_eq(arr[1], S("b")));

        /* leading, trailing, and consecutive delimiters (1-byte and multi-byte) */
        arr = mstr_split(S(",a,b"), S(","), &cnt);
        CHECK(cnt == 3 && mstr_is_empty(arr[0]) && mstr_eq(arr[1], S("a")) && mstr_eq(arr[2], S("b")));
        arr = mstr_split(S(",,a"), S(","), &cnt);
        CHECK(cnt == 3 && mstr_is_empty(arr[0]) && mstr_is_empty(arr[1]) && mstr_eq(arr[2], S("a")));
        arr = mstr_split(S("a,b,"), S(","), &cnt);
        CHECK(cnt == 3 && mstr_eq(arr[0], S("a")) && mstr_eq(arr[1], S("b")) && mstr_is_empty(arr[2]));
        arr = mstr_split(S("a,,"), S(","), &cnt);
        CHECK(cnt == 3 && mstr_eq(arr[0], S("a")) && mstr_is_empty(arr[1]) && mstr_is_empty(arr[2]));
        arr = mstr_split(S(","), S(","), &cnt);
        CHECK(cnt == 2 && mstr_is_empty(arr[0]) && mstr_is_empty(arr[1]));
        arr = mstr_split(S(",,,"), S(","), &cnt);
        CHECK(cnt == 4 && mstr_is_empty(arr[0]) && mstr_is_empty(arr[1]) && mstr_is_empty(arr[2]) && mstr_is_empty(arr[3]));
        arr = mstr_split(S(",a,,b,"), S(","), &cnt);
        CHECK(cnt == 5 && mstr_is_empty(arr[0]) && mstr_eq(arr[1], S("a")) && mstr_is_empty(arr[2]) && mstr_eq(arr[3], S("b")) && mstr_is_empty(arr[4]));

        arr = mstr_split(S("::alpha::beta"), S("::"), &cnt);
        CHECK(cnt == 3 && mstr_is_empty(arr[0]) && mstr_eq(arr[1], S("alpha")) && mstr_eq(arr[2], S("beta")));
        arr = mstr_split(S("alpha::beta::"), S("::"), &cnt);
        CHECK(cnt == 3 && mstr_eq(arr[0], S("alpha")) && mstr_eq(arr[1], S("beta")) && mstr_is_empty(arr[2]));
        arr = mstr_split(S("a::::b"), S("::"), &cnt);
        CHECK(cnt == 3 && mstr_eq(arr[0], S("a")) && mstr_is_empty(arr[1]) && mstr_eq(arr[2], S("b")));
        arr = mstr_split(S(":::"), S("::"), &cnt);
        CHECK(cnt == 2 && mstr_is_empty(arr[0]) && mstr_eq(arr[1], S(":")));
        arr = mstr_split(S("::::"), S("::"), &cnt);
        CHECK(cnt == 3 && mstr_is_empty(arr[0]) && mstr_is_empty(arr[1]) && mstr_is_empty(arr[2]));

        /* 64-byte SIMD block boundary with leading, trailing, and consecutive delimiters */
        {
            char b65[65];
            memset(b65, 'x', sizeof b65);
            b65[0] = ',';
            b65[63] = ',';
            b65[64] = ',';
            mstr s64 = mstr_from_n(b65, 64);
            mstr s65 = mstr_from_n(b65, 65);
            arr = mstr_split(s64, S(","), &cnt);
            CHECK(cnt == 3 && mstr_is_empty(arr[0]) && mstr_len(arr[1]) == 62 && mstr_state(&arr[1]) == MSTR_VIEW && mstr_is_empty(arr[2]));
            arr = mstr_split(s65, S(","), &cnt);
            CHECK(cnt == 4 && mstr_is_empty(arr[0]) && mstr_len(arr[1]) == 62 && mstr_is_empty(arr[2]) && mstr_is_empty(arr[3]));
        }

        /* large token counts across the 64-token stack boundary and multiple spill doublings */
        {
            static const size_t counts[] = {63, 64, 65, 66, 128, 129, 256, 257, 1024};
            size_t ci;
            for (ci = 0; ci < sizeof counts / sizeof counts[0]; ci++) {
                mstr_scope {
                    size_t target = counts[ci], j, k = 0;
                    char bigbuf[16384];
                    size_t pos = 0, arena_before, arena_after;
                    for (j = 0; j < target; j++) {
                        if (j) bigbuf[pos++] = ',';
                        if (j % 5 == 0) {
                            /* empty token (consecutive / leading / trailing) */
                        } else if (j % 7 == 0) {
                            /* > 22 bytes so token becomes MSTR_VIEW */
                            memset(bigbuf + pos, 'A' + (int)(j % 26), 25);
                            pos += 25;
                        } else {
                            bigbuf[pos++] = (char)('a' + (int)(j % 26));
                            bigbuf[pos++] = (char)('0' + (int)(j % 10));
                        }
                    }
                    mstr src = mstr_from_n(bigbuf, pos);
                    arena_before = mstr_debug_arena_used_();
                    arr = mstr_split(src, S(","), &cnt);
                    arena_after = mstr_debug_arena_used_();
                    CHECK(cnt == target);
                    CHECK(arena_after - arena_before == ((target * sizeof(mstr) + 7u) & ~(size_t)7u));
                    mstr_each(tok, src, S(",")) {
                        CHECK(k < cnt && mstr_eq(tok, arr[k]));
                        CHECK(mstr_state(&tok) == mstr_state(&arr[k]));
                        k++;
                    }
                    CHECK(k == cnt);
                    CHECK(mstr_eq(mstr_join(S(","), arr, cnt), src));
                }
            }
            /* > 64 consecutive delimiters (all empty tokens) and multi-byte large split */
            mstr_scope {
                char commas[200];
                memset(commas, ',', sizeof commas);
                mstr cs = mstr_from_n(commas, sizeof commas);
                arr = mstr_split(cs, S(","), &cnt);
                CHECK(cnt == 201);
                for (size_t j = 0; j < cnt; j++) CHECK(mstr_is_empty(arr[j]));
            }
            mstr_scope {
                char mbuf[2048];
                size_t pos = 0, j, k = 0;
                for (j = 0; j < 200; j++) {
                    if (j) { mbuf[pos++] = ':'; mbuf[pos++] = ':'; }
                    if (j % 4 != 0) { mbuf[pos++] = 'v'; mbuf[pos++] = (char)('0' + (int)(j % 10)); }
                }
                mstr ms = mstr_from_n(mbuf, pos);
                arr = mstr_split(ms, S("::"), &cnt);
                CHECK(cnt == 200);
                mstr_each(tok, ms, S("::")) { CHECK(k < cnt && mstr_eq(tok, arr[k])); k++; }
                CHECK(k == cnt);
                CHECK(mstr_eq(mstr_join(S("::"), arr, cnt), ms));
            }
        }
    }
}

static void test_scopes(void)
{
    size_t base = mstr_debug_arena_used_(), i;
    mstr_scope {
        mstr a = big(100, 'a');
        size_t mid = mstr_debug_arena_used_();
        CHECK(mid > base);
        mstr_scope {
            mstr b = big(1000, 'b');
            CHECK(mstr_len(b) == 1000);
            CHECK(mstr_debug_arena_used_() > mid);
        }
        CHECK(mstr_debug_arena_used_() == mid); /* inner rewound, outer intact */
        CHECK(mstr_len(a) == 100 && mstr_ptr(&a)[99] == 'a');
#ifndef MSTR_STRICT_SCOPE /* strict variant: break skips the rewind (documented) */
        for (i = 0; i < 5; i++) mstr_scope { (void)big(50, 'x'); if (i == 2) break; }
#else
        for (i = 0; i < 5; i++) mstr_scope { (void)big(50, 'x'); }
#endif
        CHECK(mstr_debug_arena_used_() == mid);
    }
    CHECK(mstr_debug_arena_used_() == base);

    /* oversized and multi-chunk allocation, then rewind returns chunks */
    size_t chunks = mstr_debug_chunk_count_();
    mstr_scope {
        mstr huge = big(300000, 'h'); /* dedicated chunk */
        CHECK(mstr_len(huge) == 300000 && is_nul_term(huge) && mstr_ptr(&huge)[299999] == 'h');
        for (i = 0; i < 50; i++) (void)big(20000, 'p'); /* several standard chunks */
        CHECK(mstr_debug_chunk_count_() > chunks + 2);
    }
    CHECK(mstr_debug_chunk_count_() == chunks);
    CHECK(mstr_debug_free_chunks_() >= 1 && mstr_debug_free_chunks_() <= 4);
    /* many iterations reuse cached chunks instead of growing */
    for (i = 0; i < 200; i++) mstr_scope { (void)big(100000, 'q'); }
    CHECK(mstr_debug_free_chunks_() <= 4 && mstr_debug_chunk_count_() == chunks);

    /* nested manual scopes (including >16 frames growth) and LIFO leave */
    {
        size_t s0 = mstr_debug_arena_used_();
        mstr_scope_t a = mstr_scope_enter();
        mstr sa = big(64, '1');
        size_t s1 = mstr_debug_arena_used_();
        mstr_scope_t b = mstr_scope_enter();
        mstr sb = big(64, '2');
        size_t s2 = mstr_debug_arena_used_();
        mstr_scope_t c = mstr_scope_enter();
        (void)big(128, '3');
        CHECK(mstr_debug_arena_used_() > s2 && s2 > s1 && s1 > s0);
        mstr_scope_leave(&c);
        CHECK(mstr_debug_arena_used_() == s2);
        CHECK(mstr_len(sb) == 64 && mstr_ptr(&sb)[0] == '2');
        mstr_scope_leave(&b);
        CHECK(mstr_debug_arena_used_() == s1);
        CHECK(mstr_len(sa) == 64 && mstr_ptr(&sa)[63] == '1');
        mstr_scope_leave(&a);
        CHECK(mstr_debug_arena_used_() == s0);
    }
    {
        mstr_scope_t stack[40];
        size_t marks[40];
        size_t base_used = mstr_debug_arena_used_();
        for (i = 0; i < 40; i++) {
            marks[i] = mstr_debug_arena_used_();
            stack[i] = mstr_scope_enter();
            (void)big(40, (char)('a' + (i % 26)));
        }
        for (i = 40; i > 0; i--) {
            mstr_scope_leave(&stack[i - 1]);
            CHECK(mstr_debug_arena_used_() == marks[i - 1]);
        }
        CHECK(mstr_debug_arena_used_() == base_used);
    }

    /* repeated manual enter/leave and idempotent double-leave */
    {
        size_t before_rep = mstr_debug_arena_used_();
        for (i = 0; i < 500; i++) {
            mstr_scope_t sc = mstr_scope_enter();
            mstr tmp = big(90, 'r');
            CHECK(mstr_len(tmp) == 90);
            mstr_scope_leave(&sc);
            mstr_scope_leave(&sc); /* idempotent */
            CHECK(mstr_debug_arena_used_() == before_rep);
        }
        CHECK(mstr_debug_chunk_count_() == chunks);
    }

#ifdef MSTR_STRICT_SCOPE
    { /* strict mode: break inside inner mstr_scope skips inner leave; outer reclaims all */
        size_t before_strict = mstr_debug_arena_used_();
        mstr_scope {
            for (i = 0; i < 5; i++) {
                mstr_scope {
                    (void)big(120, 's');
                    if (i == 1) break;
                }
            }
            CHECK(mstr_debug_arena_used_() > before_strict);
        }
        CHECK(mstr_debug_arena_used_() == before_strict);
    }
#endif

#ifndef _WIN32
    { /* out-of-order manual leave must abort in both release and strict modes (no silent unwind) */
        pid_t pid;
        int st = 0;
        fflush(NULL);
        pid = fork();
        if (pid == 0) {
            freopen("/dev/null", "w", stderr);
            mstr_scope_t outer = mstr_scope_enter();
            mstr_scope_t inner = mstr_scope_enter();
            (void)inner;
            mstr_scope_leave(&outer);
            _exit(0);
        }
        waitpid(pid, &st, 0);
        CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT);
    }
#endif
}

#ifndef MSTR_STRICT_SCOPE
static mstr early(int which)
{
    mstr_scope {
        (void)big(5000, 'e');
        if (which) return S("returned"); /* cleanup attribute rewinds on return */
    }
    return S("fell out");
}
static void test_gcc_cleanup(void)
{
    size_t base = mstr_debug_arena_used_();
    CHECK(mstr_eq(early(1), S("returned")) && mstr_debug_arena_used_() == base);
    CHECK(mstr_eq(early(0), S("fell out")) && mstr_debug_arena_used_() == base);
    mstr_scope { (void)big(300, 'g'); goto out; }
out:
    CHECK(mstr_debug_arena_used_() == base);
}
#endif

static mstr make_greeting(mstr who)
{
    mstr_scope_t s = mstr_scope_enter();
    mstr tmp = mstr_cat(S("Hello, dear and very honoured "), who);
    mstr up = mstr_upper(tmp);
    return mstr_scope_return(&s, mstr_cat(up, S("!")));
}

static void test_promote(void)
{
    size_t base;
    mstr_thread_cleanup(); /* fresh arena: bookmark chunk is NULL */
    base = mstr_debug_arena_used_();
    mstr_scope {
        mstr g = make_greeting(S("guest"));
        CHECK(mstr_eq(g, S("HELLO, DEAR AND VERY HONOURED GUEST!")) && is_nul_term(g));
        CHECK(mstr_state(&g) == MSTR_REGION);
        /* only the promoted string (rounded) remains in the arena */
        CHECK(mstr_debug_arena_used_() == base + 40);
        mstr g2 = make_greeting(S("another"));
        CHECK(mstr_eq(g, S("HELLO, DEAR AND VERY HONOURED GUEST!")));
        CHECK(mstr_eq(g2, S("HELLO, DEAR AND VERY HONOURED ANOTHER!")));
    }

    mstr_scope { /* same-chunk, overlapping: source starts inside destination */
        mstr_scope_t s = mstr_scope_enter();
        (void)mstr_scope_alloc(8);
        mstr r = big(40, 'o');
        const char *rp = mstr_ptr(&r); /* read before promote: r is dead afterwards */
        mstr p = mstr_promote(&s, r);
        CHECK(mstr_len(p) == 40 && memcmp(mstr_ptr(&p), "oooooooooooooooooooooooooooooooooooooooo", 40) == 0);
        CHECK(is_nul_term(p) && mstr_ptr(&p) + 8 == rp);
        CHECK(mstr_debug_arena_used_() > 0);
    }

    mstr_scope { /* source in a later chunk than the bookmark chunk */
        mstr_scope_t s = mstr_scope_enter();
        (void)big(100000, 'j'); /* pushes into a new chunk */
        mstr r = mstr_cat(big(70, 'k'), S("tail"));
        mstr p = mstr_promote(&s, r);
        CHECK(mstr_len(p) == 74 && mstr_ptr(&p)[69] == 'k' && mstr_eq(mstr_slice(p, 70, 74), S("tail")) && is_nul_term(p));
    }

    mstr_scope { /* values from older scopes, SSO and STATIC pass through unchanged */
        mstr outer = big(64, 'z');
        mstr_scope_t s = mstr_scope_enter();
        mstr view = mstr_slice(outer, 2, 60); /* VIEW into the parent: still valid */
        mstr p = mstr_promote(&s, view);
        CHECK(mstr_state(&p) == MSTR_VIEW && mstr_ptr(&p) == mstr_ptr(&outer) + 2);
        mstr_scope_t s2 = mstr_scope_enter();
        mstr lit = S("a static string longer than twenty-two bytes");
        mstr p2 = mstr_promote(&s2, lit);
        CHECK(mstr_state(&p2) == MSTR_STATIC && mstr_ptr(&p2) == mstr_ptr(&lit));
        mstr_scope_t s3 = mstr_scope_enter();
        mstr p3 = mstr_scope_return(&s3, S("tiny"));
        CHECK(mstr_state(&p3) == MSTR_SSO && mstr_eq(p3, S("tiny")));
        mstr_scope_leave(&s); /* already closed by promote: no-op */
    }

    mstr_scope { /* a VIEW into the child's data is copied (promoted to REGION) */
        mstr_scope_t s = mstr_scope_enter();
        mstr child = big(80, 'v');
        mstr p = mstr_promote(&s, mstr_slice(child, 5, 70));
        CHECK(mstr_state(&p) == MSTR_REGION && mstr_len(p) == 65 && is_nul_term(p));
        CHECK(mstr_ptr(&p)[0] == 'v' && mstr_ptr(&p)[64] == 'v');
    }
}

static void test_cstr(void)
{
    mstr_scope {
        mstr sso = S("short");
        CHECK(strcmp(MSTR_CSTR(sso), "short") == 0);
        mstr st = S("a static string that is certainly long enough");
        CHECK(MSTR_CSTR(st) == mstr_ptr(&st));
        mstr reg = big(40, 'r');
        CHECK(MSTR_CSTR(reg) == mstr_ptr(&reg) && strlen(MSTR_CSTR(reg)) == 40);
        /* VIEW ending at the buffer's NUL: no copy */
        mstr tail = mstr_slice(reg, 10, 40);
        size_t used = mstr_debug_arena_used_();
        CHECK(MSTR_CSTR(tail) == mstr_ptr(&tail) && mstr_debug_arena_used_() == used);
        /* VIEW without NUL after it: copy into the scope */
        mstr mid = mstr_slice(reg, 2, 35);
        const char *c = MSTR_CSTR(mid);
        CHECK(c != mstr_ptr(&mid) && strlen(c) == 33 && mstr_debug_arena_used_() > used);
        CHECK(strcmp(MSTR_CSTR(S("")), "") == 0);
        CHECK(strcmp(MSTR_CSTR(mstr_cat(S("ab"), S("cd"))), "abcd") == 0);
    }
}

/* ---- property tests against naive references ---- */
static uint64_t rs = 0x2545F4914F6CDD1Dull;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }

static size_t naive_replace_all(const char *s, size_t sl, const char *f, size_t fl, const char *t, size_t tl, char *out)
{
    size_t i = 0, o = 0;
    while (i < sl) {
        if (fl && i + fl <= sl && memcmp(s + i, f, fl) == 0) { memcpy(out + o, t, tl); o += tl; i += fl; }
        else out[o++] = s[i++];
    }
    return o;
}

static void test_properties(void)
{
    static char sbuf[256], fbuf[4], tbuf[8], obuf[2048];
    int it;
    for (it = 0; it < 20000; it++) mstr_scope {
        size_t sl = (size_t)(rnd() % 120), fl = 1 + (size_t)(rnd() % 3), tl = (size_t)(rnd() % 6), i, on;
        mstr_ascii_case mode = (mstr_ascii_case)(rnd() % 3);
        for (i = 0; i < sl; i++) sbuf[i] = (char)(" aAbB\0"[rnd() % 6]);
        for (i = 0; i < fl; i++) fbuf[i] = (char)("aAbB\0"[rnd() % 5]);
        for (i = 0; i < tl; i++) tbuf[i] = (char)("xY "[rnd() % 3]);
        mstr s = mstr_from_n(sbuf, sl), f = mstr_from_n(fbuf, fl), t = mstr_from_n(tbuf, tl);
        mstr r = mstr_replace_all(s, f, t);
        on = naive_replace_all(sbuf, sl, fbuf, fl, tbuf, tl, obuf);
        CHECK(mstr_len(r) == on && memcmp(mstr_ptr(&r), obuf, on) == 0 && is_nul_term(r));
        if (mstr_len(r) <= MSTR_SSO_MAX) CHECK(mstr_state(&r) == MSTR_SSO); /* Law of Small Results */
        /* split + join round-trips */
        size_t cnt;
        mstr *parts = mstr_split(s, f, &cnt);
        mstr j = mstr_join(f, parts, cnt);
        CHECK(mstr_eq(j, s));
        /* cat associativity on lengths and bytes */
        mstr c1 = mstr_cat(mstr_cat(s, f), t), c2 = mstr_cat(s, mstr_cat(f, t));
        CHECK(mstr_eq(c1, c2) && mstr_len(c1) == sl + fl + tl);
        if (mstr_len(c1) <= MSTR_SSO_MAX) CHECK(mstr_state(&c1) == MSTR_SSO);

        {
            mstr trimmed = mstr_trim(s);
            mstr cased = mode == MSTR_ASCII_UPPER ? mstr_upper(trimmed) :
                         mode == MSTR_ASCII_LOWER ? mstr_lower(trimmed) : trimmed;
            mstr nested = mstr_replace_all(cased, f, t);
            mstr fused = mstr_trim_case_replace_all(s, mode, f, t);
            CHECK(mstr_eq(fused, nested));
        }
    }
}

#ifndef _WIN32
static int budget_dies(int which)
{
    pid_t pid;
    int st = 0;
    fflush(NULL);
    pid = fork();
    if (pid == 0) {
        if (!freopen("/dev/null", "w", stderr)) _exit(2);
        if (which == 0) {
            mstr_scope_t s = mstr_scope_enter_sized(32);
            (void)big(40, 'a'); /* 41 -> rounds to 48 > 32 */
            mstr_scope_leave(&s);
        } else if (which == 1) {
            mstr_scope_t s = mstr_scope_enter_sized(0);
            (void)mstr_scope_alloc(1);
            mstr_scope_leave(&s);
        } else if (which == 2) {
            mstr_scope_t outer = mstr_scope_enter_sized(64);
            (void)big(30, 'a'); /* 31 -> 32 used, 32 remaining */
            mstr_scope {
                (void)big(39, 'b'); /* 40 -> 40 > 32 remaining */
            }
            mstr_scope_leave(&outer);
        } else if (which == 3) {
            mstr_scope_t outer = mstr_scope_enter_sized(256);
            mstr_scope_t inner = mstr_scope_enter_sized(32);
            (void)big(35, 'c'); /* 36 -> 40 > 32 */
            mstr_scope_leave(&inner);
            mstr_scope_leave(&outer);
        } else {
            mstr_scope_t outer = mstr_scope_enter_sized(64);
            (void)big(30, 'a'); /* 32 used, 32 remaining */
            {
                mstr_scope_t inner = mstr_scope_enter_sized(128);
                (void)big(39, 'd'); /* 40 > parent's 32 remaining */
                mstr_scope_leave(&inner);
            }
            mstr_scope_leave(&outer);
        }
        _exit(0);
    }
    waitpid(pid, &st, 0);
    return WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT;
}
#endif

static void test_sized_scopes(void)
{
    int i;
    /* Unbounded scope reports (size_t)-1 remaining. */
    CHECK(mstr_scope_remaining() == (size_t)-1);
    mstr_scope {
        CHECK(mstr_scope_used() == 0);
        CHECK(mstr_scope_remaining() == (size_t)-1);
        (void)big(30, 'u'); /* 31 -> 32 */
        CHECK(mstr_scope_used() == 32);
        CHECK(mstr_scope_remaining() == (size_t)-1);
    }

    /* 0-byte budget permits SSO, STATIC, VIEW, and 0-byte allocations. */
    {
        mstr stat = S("a static string longer than twenty-two bytes");
        mstr_scope_t z = mstr_scope_enter_sized(0);
        mstr sso = mstr_cat(S("ab"), S("cd"));
        mstr vw = mstr_slice(stat, 2, 30);
        CHECK(mstr_scope_used() == 0 && mstr_scope_remaining() == 0);
        CHECK(mstr_eq(sso, S("abcd")) && mstr_len(vw) == 28);
        (void)mstr_scope_alloc(0);
        CHECK(mstr_scope_used() == 0 && mstr_scope_remaining() == 0);
        mstr_scope_leave(&z);
    }

    /* Exact budget boundary, 8-byte rounding, and pipe peak-live reuse. */
    {
        mstr_scope_t s = mstr_scope_enter_sized(96);
        CHECK(mstr_scope_used() == 0 && mstr_scope_remaining() == 96);
        mstr a = big(31, 'a'); /* 31+1 = 32 */
        CHECK(mstr_len(a) == 31 && mstr_scope_used() == 32 && mstr_scope_remaining() == 64);
        mstr b = big(63, 'b'); /* 63+1 = 64 -> exact remaining 0 */
        CHECK(mstr_len(b) == 63 && mstr_scope_used() == 96 && mstr_scope_remaining() == 0);
        mstr_scope_leave(&s);
    }
    {
        mstr_scope_t s = mstr_scope_enter_sized(128);
        /* Two sequential 40-byte pipes (each allocates 40+40 during hop, then rewinds to 40) */
        for (i = 0; i < 4; i++) {
            mstr_pipe_t p = mstr_pipe_begin_(S("   hello sized pipeline world   "));
            (void)mstr_pipe_hop_(&p, mstr_trim(p.v));    /* 26+1 -> 32 */
            (void)mstr_pipe_hop_(&p, mstr_upper(p.v));   /* 26+1 -> 32 */
            (void)mstr_pipe_end_(&p);
        }
        /* All 4 iterations keep only their 4 retained 32-byte results -> 128 bytes total */
        CHECK(mstr_scope_used() == 128 && mstr_scope_remaining() == 0);
        mstr_scope_leave(&s);
    }

    /* Nested child scopes: sequential reuse (peak-live) and tighter/looser child caps. */
    {
        mstr_scope_t parent = mstr_scope_enter_sized(160);
        (void)big(60, 'p'); /* 61 -> 64 used, 96 remaining */
        CHECK(mstr_scope_used() == 64 && mstr_scope_remaining() == 96);

        for (i = 0; i < 10; i++) {
            mstr_scope {
                CHECK(mstr_scope_used() == 0 && mstr_scope_remaining() == 96);
                (void)big(88, 'c'); /* 89 -> 96 bytes: hits peak-live 160 in parent */
                CHECK(mstr_scope_used() == 96 && mstr_scope_remaining() == 0);
            }
            CHECK(mstr_scope_used() == 64 && mstr_scope_remaining() == 96);
        }

        { /* Tighter child budget (48 < parent's 96) */
            mstr_scope_t child = mstr_scope_enter_sized(48);
            CHECK(mstr_scope_used() == 0 && mstr_scope_remaining() == 48);
            (void)big(31, 't'); /* 32 */
            CHECK(mstr_scope_used() == 32 && mstr_scope_remaining() == 16);
            mstr_scope_leave(&child);
        }
        CHECK(mstr_scope_used() == 64 && mstr_scope_remaining() == 96);

        { /* Looser child budget (200 > parent's 96) is capped by parent remaining */
            mstr_scope_t child = mstr_scope_enter_sized(200);
            CHECK(mstr_scope_used() == 0 && mstr_scope_remaining() == 96);
            mstr kept = mstr_promote(&child, mstr_cat(big(25, 'm'), S("!"))); /* 26+1 -> 32 */
            CHECK(mstr_len(kept) == 26);
        }
        CHECK(mstr_scope_used() == 96 && mstr_scope_remaining() == 64);

        { /* Promotion reclaims child temporaries so parent is charged only for the promoted value */
            mstr_scope_t child = mstr_scope_enter();
            (void)big(25, 'x'); /* 32 temporary */
            mstr v = big(25, 'y'); /* 32 retained (32 + 32 == 64 remaining while child is open) */
            mstr p = mstr_promote(&child, v);
            CHECK(mstr_len(p) == 25);
        }
        CHECK(mstr_scope_used() == 128 && mstr_scope_remaining() == 32);

        { /* Promoting SSO into a tight parent consumes 0 bytes */
            mstr_scope_t child = mstr_scope_enter();
            mstr p = mstr_promote(&child, S("tiny"));
            CHECK(mstr_eq(p, S("tiny")));
        }
        CHECK(mstr_scope_used() == 128 && mstr_scope_remaining() == 32);
        mstr_scope_leave(&parent);
    }

#ifndef _WIN32
    CHECK(budget_dies(0) && budget_dies(1) && budget_dies(2) && budget_dies(3) && budget_dies(4));
#endif
}

#ifndef _WIN32
static int noalloc_dies(int which)
{
    pid_t pid;
    int st = 0;
    fflush(NULL);
    pid = fork();
    if (pid == 0) {
        if (!freopen("/dev/null", "w", stderr)) _exit(2);
        if (which == 0) {
            mstr_noalloc_enter();
            (void)mstr_scope_alloc(16);
            mstr_noalloc_leave();
        } else if (which == 1) {
            mstr_scope {
                mstr_noalloc { (void)big(30, 'a'); }
            }
        } else if (which == 2) {
            mstr_scope {
                mstr_noalloc_enter();
                mstr_noalloc_enter();
                mstr_noalloc_leave(); /* outer guard still active */
                (void)big(30, 'b');
                mstr_noalloc_leave();
            }
        } else {
            mstr_noalloc_leave(); /* underflow */
        }
        _exit(0);
    }
    waitpid(pid, &st, 0);
    return WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT;
}
#endif

#ifndef MSTR_STRICT_SCOPE
static mstr noalloc_early_return(int which)
{
    mstr_noalloc {
        mstr s = mstr_cat(S("early"), S("-ret"));
        if (which == 1) return s;
        mstr_noalloc {
            mstr inner = mstr_trim(S("  nested  "));
            if (which == 2) return inner;
            if (which == 3) break;
        }
        if (which == 4) goto out;
    }
    return S("normal");
out:
    return S("goto");
}
#endif

static void test_noalloc_guards(void)
{
    mstr_scope {
        mstr src = mstr_cat(big(25, 'a'), S(",bbb,ccc"));
        size_t before = mstr_debug_arena_used_();
        size_t toks = 0;

        /* Zero-allocation operations succeed inside mstr_noalloc. */
        mstr_noalloc {
            mstr lit = S("static string longer than twenty-two bytes");
            mstr sso = mstr_cat(S("hi"), S("!"));
            mstr vw = mstr_slice(src, 0, 26);
            mstr noop = mstr_lower(src);
            mstr_each(tok, src, S(",")) {
                toks += mstr_len(tok) > 0 ? 1u : 0u;
            }
            CHECK(mstr_len(lit) == 42 && mstr_eq(sso, S("hi!")) && mstr_len(vw) == 26);
            CHECK(mstr_ptr(&noop) == mstr_ptr(&src) && toks == 3u);
            CHECK(strcmp(MSTR_CSTR(lit), mstr_ptr(&lit)) == 0);
        }
        CHECK(mstr_debug_arena_used_() == before);

        /* Nested manual guards restore allocation only when outermost leaves. */
        mstr_noalloc_enter();
        mstr_noalloc_enter();
        CHECK(mstr_eq(mstr_trim(S("  ok  ")), S("ok")));
        mstr_noalloc_leave();
        CHECK(mstr_eq(mstr_cat(S("a"), S("b")), S("ab")));
        mstr_noalloc_leave();

        /* Allocations work normally once all guards have exited. */
        CHECK(mstr_len(big(32, 'z')) == 32);

#ifndef MSTR_STRICT_SCOPE
        /* Early return, break, and goto out of mstr_noalloc clean up the guard. */
        CHECK(mstr_eq(noalloc_early_return(1), S("early-ret")));
        CHECK(mstr_len(big(32, '1')) == 32);
        CHECK(mstr_eq(noalloc_early_return(2), S("nested")));
        CHECK(mstr_len(big(32, '2')) == 32);
        CHECK(mstr_eq(noalloc_early_return(3), S("normal")));
        CHECK(mstr_len(big(32, '3')) == 32);
        CHECK(mstr_eq(noalloc_early_return(4), S("goto")));
        CHECK(mstr_len(big(32, '4')) == 32);
#endif
    }
#ifndef _WIN32
    CHECK(noalloc_dies(0) && noalloc_dies(1) && noalloc_dies(2) && noalloc_dies(3));
#endif
}

int main(void)
{
    test_cat();
    test_replace();
    test_case_fmt_misc();
    test_iter();
    test_scopes();
    test_sized_scopes();
    test_noalloc_guards();
#ifndef MSTR_STRICT_SCOPE
    test_gcc_cleanup();
#endif
    test_promote();
    test_cstr();
    test_properties();
    printf("%d checks, %d failed\n", g_run, g_fail);
    return g_fail != 0;
}
