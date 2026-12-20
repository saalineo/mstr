/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
/* Bounded equivalence and boundary verification suite:
 * - Independent scalar reference implementations (no shared code with src/mstr.c)
 * - Verification boundaries: UTF-8 0..64, SSO 0..25 (22/23), SIMD remainders 0..96
 * - Differential checks against both mstr_* public APIs and MSTR_TEST_SIMD scalar hooks
 */
#include "mstr.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int mstr_test_simd_enabled_(void);
extern int mstr_test_u8_valid_scalar_(const char *p, size_t len);
extern int mstr_test_u8_valid_short_swar_(const char *p, size_t len);
extern int mstr_test_u8_valid_bytes_(const char *p, size_t len);
extern size_t mstr_test_u8_count_scalar_(const char *p, size_t len);
extern size_t mstr_test_u8_count_short_swar_(const char *p, size_t len);
extern size_t mstr_test_u8_count_bytes_(const char *p, size_t len);
extern void mstr_test_trim_bounds_scalar_(const char *p, size_t len, int left, int right,
                                          size_t *b, size_t *e);
extern void mstr_test_trim_bounds_(const char *p, size_t len, int left, int right,
                                   size_t *b, size_t *e);
extern mstr mstr_test_casemap_scalar_(mstr s, int up);
extern mstr mstr_test_casemap_(mstr s, int up);
extern size_t mstr_test_raw_find_scalar_(const char *h, size_t hl, const char *n, size_t nl);
extern size_t mstr_test_raw_find_(const char *h, size_t hl, const char *n, size_t nl);

static int g_run, g_fail;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        g_run++;                                                                                   \
        if (!(cond)) {                                                                             \
            g_fail++;                                                                              \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
        }                                                                                          \
    } while (0)

static uint32_t rng_next_(uint32_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return *s;
}

/* ==================== Independent Reference Implementations ==================== */

/* Independent RFC 3629 UTF-8 validator (no shared code with src/mstr.c). */
static int ref_u8_valid(const unsigned char *p, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned b0 = p[i];
        if (b0 <= 0x7Fu) {
            i += 1u;
        } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1u >= n || (p[i + 1u] & 0xC0u) != 0x80u) return 0;
            i += 2u;
        } else if (b0 == 0xE0u) {
            if (i + 2u >= n || p[i + 1u] < 0xA0u || p[i + 1u] > 0xBFu || (p[i + 2u] & 0xC0u) != 0x80u) return 0;
            i += 3u;
        } else if ((b0 >= 0xE1u && b0 <= 0xECu) || b0 == 0xEEu || b0 == 0xEFu) {
            if (i + 2u >= n || (p[i + 1u] & 0xC0u) != 0x80u || (p[i + 2u] & 0xC0u) != 0x80u) return 0;
            i += 3u;
        } else if (b0 == 0xEDu) {
            if (i + 2u >= n || p[i + 1u] < 0x80u || p[i + 1u] > 0x9Fu || (p[i + 2u] & 0xC0u) != 0x80u) return 0;
            i += 3u;
        } else if (b0 == 0xF0u) {
            if (i + 3u >= n || p[i + 1u] < 0x90u || p[i + 1u] > 0xBFu ||
                (p[i + 2u] & 0xC0u) != 0x80u || (p[i + 3u] & 0xC0u) != 0x80u) return 0;
            i += 4u;
        } else if (b0 >= 0xF1u && b0 <= 0xF3u) {
            if (i + 3u >= n || (p[i + 1u] & 0xC0u) != 0x80u ||
                (p[i + 2u] & 0xC0u) != 0x80u || (p[i + 3u] & 0xC0u) != 0x80u) return 0;
            i += 4u;
        } else if (b0 == 0xF4u) {
            if (i + 3u >= n || p[i + 1u] < 0x80u || p[i + 1u] > 0x8Fu ||
                (p[i + 2u] & 0xC0u) != 0x80u || (p[i + 3u] & 0xC0u) != 0x80u) return 0;
            i += 4u;
        } else {
            return 0;
        }
    }
    return 1;
}

/* Independent maximal-subpart UTF-8 unit counter (Unicode Table 3-7). */
static size_t ref_u8_count(const unsigned char *p, size_t n)
{
    size_t i = 0, units = 0;
    while (i < n) {
        unsigned b0 = p[i];
        size_t adv = 1u;
        if (b0 <= 0x7Fu) {
            adv = 1u;
        } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
            adv = (i + 1u < n && (p[i + 1u] & 0xC0u) == 0x80u) ? 2u : 1u;
        } else if (b0 == 0xE0u) {
            if (i + 1u < n && p[i + 1u] >= 0xA0u && p[i + 1u] <= 0xBFu) {
                adv = (i + 2u < n && (p[i + 2u] & 0xC0u) == 0x80u) ? 3u : 2u;
            }
        } else if ((b0 >= 0xE1u && b0 <= 0xECu) || b0 == 0xEEu || b0 == 0xEFu) {
            if (i + 1u < n && (p[i + 1u] & 0xC0u) == 0x80u) {
                adv = (i + 2u < n && (p[i + 2u] & 0xC0u) == 0x80u) ? 3u : 2u;
            }
        } else if (b0 == 0xEDu) {
            if (i + 1u < n && p[i + 1u] >= 0x80u && p[i + 1u] <= 0x9Fu) {
                adv = (i + 2u < n && (p[i + 2u] & 0xC0u) == 0x80u) ? 3u : 2u;
            }
        } else if (b0 == 0xF0u) {
            if (i + 1u < n && p[i + 1u] >= 0x90u && p[i + 1u] <= 0xBFu) {
                if (i + 2u < n && (p[i + 2u] & 0xC0u) == 0x80u) {
                    adv = (i + 3u < n && (p[i + 3u] & 0xC0u) == 0x80u) ? 4u : 3u;
                } else {
                    adv = 2u;
                }
            }
        } else if (b0 >= 0xF1u && b0 <= 0xF3u) {
            if (i + 1u < n && (p[i + 1u] & 0xC0u) == 0x80u) {
                if (i + 2u < n && (p[i + 2u] & 0xC0u) == 0x80u) {
                    adv = (i + 3u < n && (p[i + 3u] & 0xC0u) == 0x80u) ? 4u : 3u;
                } else {
                    adv = 2u;
                }
            }
        } else if (b0 == 0xF4u) {
            if (i + 1u < n && p[i + 1u] >= 0x80u && p[i + 1u] <= 0x8Fu) {
                if (i + 2u < n && (p[i + 2u] & 0xC0u) == 0x80u) {
                    adv = (i + 3u < n && (p[i + 3u] & 0xC0u) == 0x80u) ? 4u : 3u;
                } else {
                    adv = 2u;
                }
            }
        }
        i += adv;
        units++;
    }
    return units;
}

static size_t decode_loop_count_(const char *p, size_t n)
{
    size_t i = 0, units = 0;
    while (i < n) {
        size_t adv = 0;
        int ok = 0;
        (void)mstr_u8_decode(p + i, n - i, &adv, &ok);
        CHECK(adv >= 1u && adv <= n - i);
        i += adv;
        units++;
    }
    return units;
}

static int ref_is_ws(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

static void ref_trim_bounds(const unsigned char *p, size_t n, int left, int right, size_t *b, size_t *e)
{
    size_t lo = 0, hi = n;
    if (left) {
        while (lo < hi && ref_is_ws(p[lo])) lo++;
    }
    if (right) {
        while (hi > lo && ref_is_ws(p[hi - 1u])) hi--;
    }
    *b = lo;
    *e = hi;
}

static unsigned char ref_case_byte(unsigned char c, int up)
{
    if (up) return (c >= 'a' && c <= 'z') ? (unsigned char)(c - ('a' - 'A')) : c;
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

static size_t ref_raw_find(const char *h, size_t hl, const char *n, size_t nl)
{
    size_t i;
    if (nl == 0u) return 0u;
    if (nl > hl) return MSTR_NPOS;
    for (i = 0; i <= hl - nl; i++) {
        if (memcmp(h + i, n, nl) == 0) return i;
    }
    return MSTR_NPOS;
}

/* ==================== Verification Checks ==================== */

static void verify_u8_valid_up_to_64(void)
{
    unsigned char buf[64];
    uint32_t rng = 0x13579BDFu;
    size_t len, pos, i;

    /* 1. Empty string */
    CHECK(mstr_u8_valid(S("")) == ref_u8_valid(buf, 0u));
    CHECK(mstr_test_u8_valid_bytes_((const char *)buf, 0u) == 1);

    /* 2. Exhaustive 1-byte inputs (256) */
    for (i = 0; i < 256u; i++) {
        buf[0] = (unsigned char)i;
        int exp = ref_u8_valid(buf, 1u);
        CHECK(mstr_test_u8_valid_scalar_((const char *)buf, 1u) == exp);
        CHECK(mstr_test_u8_valid_short_swar_((const char *)buf, 1u) == exp);
        CHECK(mstr_test_u8_valid_bytes_((const char *)buf, 1u) == exp);
        mstr_scope {
            mstr s = mstr_from_n((const char *)buf, 1u);
            CHECK(mstr_u8_valid(s) == exp);
        }
    }

    /* 3. Exhaustive 2-byte inputs (65536) at len=2, plus straddling len=64 boundary */
    for (i = 0; i < 65536u; i++) {
        buf[0] = (unsigned char)(i >> 8);
        buf[1] = (unsigned char)(i & 0xFFu);
        int exp = ref_u8_valid(buf, 2u);
        CHECK(mstr_test_u8_valid_scalar_((const char *)buf, 2u) == exp);
        CHECK(mstr_test_u8_valid_short_swar_((const char *)buf, 2u) == exp);
        CHECK(mstr_test_u8_valid_bytes_((const char *)buf, 2u) == exp);
    }

    /* 4. Every length 0..64: all-ASCII, exact valid multibyte edges, truncated tails,
     *    overlong/surrogate/>U+10FFFF bytes, and random mixed streams. */
    for (len = 0; len <= 64u; len++) {
        static const unsigned char seqs[4][4] = {
            { 0xC3u, 0xA9u, 0u, 0u },
            { 0xE2u, 0x82u, 0xACu, 0u },
            { 0xF0u, 0x9Fu, 0x98u, 0x80u },
            { 0xEDu, 0xA0u, 0x80u, 0u } /* invalid surrogate */
        };
        static const size_t slens[4] = { 2u, 3u, 4u, 3u };
        size_t si, trial;

        /* Exact-size unpadded allocation of size len */
        unsigned char *exact = len ? (unsigned char *)malloc(len) : NULL;
        CHECK(len == 0 || exact != NULL);
        if (len) memset(exact, 'a', len);
        {
            int exp = ref_u8_valid(exact ? exact : buf, len);
            CHECK(mstr_test_u8_valid_bytes_((const char *)(exact ? exact : buf), len) == exp);
            CHECK(mstr_test_u8_valid_short_swar_((const char *)(exact ? exact : buf), len) == exp);
            mstr_scope {
                mstr s = mstr_from_n((const char *)(exact ? exact : buf), len);
                CHECK(mstr_u8_valid(s) == exp);
            }
        }

        /* Place 2/3/4-byte valid & surrogate sequences at every offset in 0..len */
        for (si = 0; si < 4u; si++) {
            size_t sl = slens[si];
            for (pos = 0; pos <= len; pos++) {
                if (len == 0u) continue;
                memset(exact, 'a', len);
                size_t copy_n = (len - pos < sl) ? (len - pos) : sl;
                memcpy(exact + pos, seqs[si], copy_n);
                int exp = ref_u8_valid(exact, len);
                CHECK(mstr_test_u8_valid_scalar_((const char *)exact, len) == exp);
                CHECK(mstr_test_u8_valid_short_swar_((const char *)exact, len) == exp);
                CHECK(mstr_test_u8_valid_bytes_((const char *)exact, len) == exp);
                mstr_scope {
                    mstr s = mstr_from_n((const char *)exact, len);
                    CHECK(mstr_u8_valid(s) == exp);
                }
            }
        }

        /* Random byte trials at every length 0..64 */
        for (trial = 0; trial < 32u; trial++) {
            for (i = 0; i < len; i++) {
                uint32_t r = rng_next_(&rng);
                if (trial < 10u) {
                    static const unsigned char pool[] = {
                        'a', 'z', 0x7Fu, 0x80u, 0xBFu, 0xC0u, 0xC2u, 0xE0u, 0xA0u,
                        0xEDu, 0x9Fu, 0xF0u, 0x90u, 0xF4u, 0x8Fu, 0xF5u, 0xFFu
                    };
                    exact[i] = pool[r % (sizeof pool)];
                } else {
                    exact[i] = (unsigned char)(r & 0xFFu);
                }
            }
            {
                const unsigned char *p = exact ? exact : buf;
                int exp = ref_u8_valid(p, len);
                CHECK(mstr_test_u8_valid_scalar_((const char *)p, len) == exp);
                CHECK(mstr_test_u8_valid_short_swar_((const char *)p, len) == exp);
                CHECK(mstr_test_u8_valid_bytes_((const char *)p, len) == exp);
                mstr_scope {
                    mstr s = mstr_from_n((const char *)p, len);
                    CHECK(mstr_u8_valid(s) == exp);
                }
            }
        }
        free(exact);
    }
}

static void verify_u8_count_vs_scalar(void)
{
    unsigned char buf[96];
    uint32_t rng = 0xCAFEBABEu;
    size_t len, i, trial;

    /* Exhaustive 1-byte and 2-byte inputs */
    for (i = 0; i < 256u; i++) {
        buf[0] = (unsigned char)i;
        size_t exp = ref_u8_count(buf, 1u);
        CHECK(decode_loop_count_((const char *)buf, 1u) == exp);
        CHECK(mstr_test_u8_count_scalar_((const char *)buf, 1u) == exp);
        CHECK(mstr_test_u8_count_short_swar_((const char *)buf, 1u) == exp);
        CHECK(mstr_test_u8_count_bytes_((const char *)buf, 1u) == exp);
    }
    for (i = 0; i < 65536u; i++) {
        buf[0] = (unsigned char)(i >> 8);
        buf[1] = (unsigned char)(i & 0xFFu);
        size_t exp = ref_u8_count(buf, 2u);
        CHECK(decode_loop_count_((const char *)buf, 2u) == exp);
        CHECK(mstr_test_u8_count_scalar_((const char *)buf, 2u) == exp);
        CHECK(mstr_test_u8_count_short_swar_((const char *)buf, 2u) == exp);
        CHECK(mstr_test_u8_count_bytes_((const char *)buf, 2u) == exp);
    }

    /* Sweep lengths 0..96 (covering 0..64 + SIMD remainder 65..96) */
    for (len = 0; len <= 96u; len++) {
        unsigned char *exact = len ? (unsigned char *)malloc(len) : NULL;
        CHECK(len == 0 || exact != NULL);
        for (trial = 0; trial < 24u; trial++) {
            for (i = 0; i < len; i++) {
                uint32_t r = rng_next_(&rng);
                if (trial < 8u) {
                    exact[i] = (unsigned char)(r & 0x7Fu);
                } else if (trial < 16u) {
                    static const unsigned char pool[] = {
                        'a', 0xC2u, 0xDFu, 0xE0u, 0xA0u, 0xEDu, 0x9Fu, 0xF0u, 0x90u, 0x80u, 0xBFu, 0xF5u
                    };
                    exact[i] = pool[r % (sizeof pool)];
                } else {
                    exact[i] = (unsigned char)(r & 0xFFu);
                }
            }
            {
                const unsigned char *p = exact ? exact : buf;
                size_t exp = ref_u8_count(p, len);
                CHECK(decode_loop_count_((const char *)p, len) == exp);
                CHECK(mstr_test_u8_count_scalar_((const char *)p, len) == exp);
                CHECK(mstr_test_u8_count_short_swar_((const char *)p, len) == exp);
                CHECK(mstr_test_u8_count_bytes_((const char *)p, len) == exp);
                mstr_scope {
                    mstr s = mstr_from_n((const char *)p, len);
                    CHECK(mstr_u8_count(s) == exp);
                }
            }
        }
        free(exact);
    }
}

static void verify_trim_and_casemap_and_remainder_loops(void)
{
    static const unsigned char ws[6] = { ' ', '\t', '\n', '\v', '\f', '\r' };
    unsigned char raw[160];
    uint32_t rng = 0x2468ACE0u;
    size_t off, len, i;

    /* Exhaustive all 256 byte values for trim & casemap at boundary lengths 1, 8, 16, 22, 23, 32, 64 */
    {
        static const size_t blens[7] = { 1u, 8u, 16u, 22u, 23u, 32u, 64u };
        size_t li;
        for (li = 0; li < 7u; li++) {
            size_t n = blens[li];
            for (i = 0; i < 256u; i++) {
                size_t b, e, sb, se, rb, re;
                memset(raw, (int)i, n);
                ref_trim_bounds(raw, n, 1, 1, &rb, &re);
                mstr_test_trim_bounds_((const char *)raw, n, 1, 1, &b, &e);
                mstr_test_trim_bounds_scalar_((const char *)raw, n, 1, 1, &sb, &se);
                CHECK(b == rb && e == re && b == sb && e == se);

                mstr_scope {
                    mstr s = mstr_from_n((const char *)raw, n);
                    mstr u = mstr_upper(s);
                    mstr l = mstr_lower(s);
                    mstr su = mstr_test_casemap_scalar_(s, 1);
                    mstr sl = mstr_test_casemap_scalar_(s, 0);
                    unsigned char eu = ref_case_byte((unsigned char)i, 1);
                    unsigned char el = ref_case_byte((unsigned char)i, 0);
                    CHECK(mstr_eq(u, su) && mstr_eq(l, sl));
                    CHECK((unsigned char)mstr_ptr(&u)[0] == eu && (unsigned char)mstr_ptr(&u)[n - 1u] == eu);
                    CHECK((unsigned char)mstr_ptr(&l)[0] == el && (unsigned char)mstr_ptr(&l)[n - 1u] == el);
                }
            }
        }
    }

    /* Unaligned offsets 0..31 and remainder lengths 0..96 for trim_, casemap_, and exact buffers */
    for (off = 0; off < 32u; off += 5u) {
        for (len = 0; len <= 96u; len++) {
            /* Fill sentinel outer bytes with spaces so any over-read fails trim/casemap. */
            memset(raw, ' ', sizeof raw);
            for (i = 0; i < len; i++) {
                uint32_t r = rng_next_(&rng);
                if (i < (len / 4u) || i >= len - (len / 4u)) {
                    raw[off + i] = (r & 3u) ? ws[r % 6u] : (unsigned char)('a' + (r % 26u));
                } else {
                    raw[off + i] = (unsigned char)(r & 0xFFu);
                }
            }
            {
                size_t b, e, sb, se, rb, re;
                int modes[3][2] = { {1, 1}, {1, 0}, {0, 1} };
                int mi;
                for (mi = 0; mi < 3; mi++) {
                    ref_trim_bounds(raw + off, len, modes[mi][0], modes[mi][1], &rb, &re);
                    mstr_test_trim_bounds_((const char *)(raw + off), len, modes[mi][0], modes[mi][1], &b, &e);
                    mstr_test_trim_bounds_scalar_((const char *)(raw + off), len, modes[mi][0], modes[mi][1], &sb, &se);
                    CHECK(b == rb && e == re && b == sb && e == se);
                }

                mstr_scope {
                    mstr backing = mstr_from_n((const char *)raw, sizeof raw);
                    mstr view = mstr_slice(backing, off, off + len);
                    mstr tr = mstr_trim(view);
                    mstr lt = mstr_ltrim(view);
                    mstr rt = mstr_rtrim(view);
                    ref_trim_bounds(raw + off, len, 1, 1, &rb, &re);
                    CHECK(mstr_len(tr) == re - rb);
                    CHECK(re == rb || memcmp(mstr_ptr(&tr), raw + off + rb, re - rb) == 0);
                    ref_trim_bounds(raw + off, len, 1, 0, &rb, &re);
                    CHECK(mstr_len(lt) == re - rb);
                    ref_trim_bounds(raw + off, len, 0, 1, &rb, &re);
                    CHECK(mstr_len(rt) == re - rb);

                    mstr u = mstr_upper(view);
                    mstr l = mstr_lower(view);
                    CHECK(mstr_eq(u, mstr_test_casemap_scalar_(view, 1)));
                    CHECK(mstr_eq(l, mstr_test_casemap_scalar_(view, 0)));
                    CHECK(mstr_len(u) == len && mstr_len(l) == len);
                    for (i = 0; i < len; i++) {
                        CHECK((unsigned char)mstr_ptr(&u)[i] == ref_case_byte(raw[off + i], 1));
                        CHECK((unsigned char)mstr_ptr(&l)[i] == ref_case_byte(raw[off + i], 0));
                    }
                }
            }
        }
    }
}

static void verify_raw_find_vs_scalar(void)
{
    char pat[64];
    uint32_t rng = 0x99887766u;
    size_t hl, nl, trial;

    for (hl = 0; hl <= 96u; hl += (hl < 36u ? 1u : 5u)) {
        char *exact_h = hl ? (char *)malloc(hl) : NULL;
        CHECK(hl == 0 || exact_h != NULL);
        for (nl = 0; nl <= 40u; nl += (nl < 18u ? 1u : 7u)) {
            for (trial = 0; trial < 4u; trial++) {
                size_t i;
                for (i = 0; i < hl; i++) exact_h[i] = (char)('a' + (rng_next_(&rng) % 4u));
                for (i = 0; i < nl; i++) pat[i] = (char)('a' + (rng_next_(&rng) % 4u));
                if (trial == 1u && nl > 0u && nl <= hl) {
                    size_t pos = hl - nl; /* exact tail match at SIMD boundary */
                    memcpy(exact_h + pos, pat, nl);
                } else if (trial == 2u && nl > 0u && hl > nl) {
                    size_t pos = (hl > 33u && nl <= 16u) ? 31u : (hl - nl) / 2u;
                    if (pos + nl <= hl) memcpy(exact_h + pos, pat, nl);
                }
                {
                    const char *hp = exact_h ? exact_h : "";
                    size_t exp = ref_raw_find(hp, hl, pat, nl);
                    CHECK(mstr_test_raw_find_(hp, hl, pat, nl) == exp);
                    CHECK(mstr_test_raw_find_scalar_(hp, hl, pat, nl) == exp);
                    mstr_scope {
                        mstr hs = mstr_from_n(hp, hl);
                        mstr ns = mstr_from_n(pat, nl);
                        CHECK(mstr_find(hs, ns) == exp);
                    }
                }
            }
        }
        free(exact_h);
    }
}

static void verify_sso_boundaries(void)
{
    char buf[32];
    size_t len, i;

    for (i = 0; i < sizeof buf; i++) buf[i] = (char)('a' + (i % 26u));

    /* Exact SSO boundary sweep 0..25 across constructors and transforms */
    for (len = 0; len <= 25u; len++) {
        mstr_scope {
            mstr s = mstr_from_n(buf, len);
            unsigned expect_state = (len <= MSTR_SSO_MAX) ? MSTR_SSO : MSTR_REGION;
            CHECK(mstr_state(&s) == expect_state);
            CHECK(mstr_len(s) == len);
            CHECK(mstr_ptr(&s)[len] == '\0');
            if (expect_state == MSTR_SSO) {
                for (i = len + 1u; i < MSTR_TAG_; i++) CHECK(s.b[i] == 0);
            }

            /* upper / lower preserve SSO boundary */
            mstr up = mstr_upper(s);
            CHECK(mstr_state(&up) == expect_state && mstr_len(up) == len);

            /* cat crossing 22 -> 23 boundary */
            if (len >= 1u) {
                mstr left = mstr_from_n(buf, len - 1u);
                mstr right = mstr_from_n(buf + len - 1u, 1u);
                mstr c = mstr_cat(left, right);
                CHECK(mstr_state(&c) == expect_state && mstr_eq(c, s));
            }

            /* slice on a long source shrinks back to SSO when <= 22, VIEW when > 22 */
            mstr big_src = mstr_from_n(buf, 28u);
            mstr sl = mstr_slice(big_src, 1u, 1u + len);
            CHECK(mstr_state(&sl) == ((len <= MSTR_SSO_MAX) ? MSTR_SSO : MSTR_VIEW));
            CHECK(mstr_len(sl) == len && memcmp(mstr_ptr(&sl), buf + 1u, len) == 0);

            /* fused trim_case_replace_all produces SSO when result <= 22 */
            mstr fused = mstr_trim_case_replace_all(s, MSTR_ASCII_UPPER, S("a"), S("A"));
            CHECK(mstr_state(&fused) == expect_state && mstr_eq(fused, up));
        }
    }
}

static void verify_fused_vs_nested(void)
{
    static const mstr_ascii_case modes[3] = { MSTR_ASCII_KEEP, MSTR_ASCII_UPPER, MSTR_ASCII_LOWER };
    char buf[128];
    uint32_t rng = 0x55AA33CCu;
    size_t len, mi, trial, i;

    for (mi = 0; mi < 3u; mi++) {
        mstr_ascii_case mode = modes[mi];
        for (len = 0; len <= 96u; len += (len < 36u ? 1u : 7u)) {
            for (trial = 0; trial < 4u; trial++) {
                static const unsigned char pat[] = { ' ', '\t', 'a', 'A', 'b', 'B', ',', '_', 0xC3u, 0xA9u };
                for (i = 0; i < len; i++) buf[i] = (char)pat[rng_next_(&rng) % (sizeof pat)];

                mstr_scope {
                    mstr s = mstr_from_n(buf, len);
                    mstr pairs[5][2] = {
                        { S(" "), S("_") },
                        { S("a"), S("!") },
                        { S("A"), S("") },
                        { S("ab"), S("XYZ") },
                        { S(""), S("Q") }
                    };
                    size_t pi;
                    for (pi = 0; pi < 5u; pi++) {
                        mstr from = pairs[pi][0], to = pairs[pi][1];
                        mstr tr = mstr_trim(s);
                        mstr cs = (mode == MSTR_ASCII_UPPER) ? mstr_upper(tr) :
                                  (mode == MSTR_ASCII_LOWER) ? mstr_lower(tr) : tr;
                        mstr nested = mstr_replace_all(cs, from, to);
                        mstr fused = mstr_trim_case_replace_all(s, mode, from, to);
                        CHECK(mstr_eq(fused, nested));
                        CHECK(mstr_state(&fused) == mstr_state(&nested));
                        CHECK(mstr_len(fused) == mstr_len(nested));

                        /* Also cross-check against MSTR_PIPE when available */
#ifdef MSTR_PIPE
                        if (mode == MSTR_ASCII_UPPER) {
                            mstr piped = MSTR_PIPE(s, mstr_trim, mstr_upper, mstr_replace_all(from, to));
                            CHECK(mstr_eq(fused, piped));
                        } else if (mode == MSTR_ASCII_LOWER) {
                            mstr piped = MSTR_PIPE(s, mstr_trim, mstr_lower, mstr_replace_all(from, to));
                            CHECK(mstr_eq(fused, piped));
                        } else {
                            mstr piped = MSTR_PIPE(s, mstr_trim, mstr_replace_all(from, to));
                            CHECK(mstr_eq(fused, piped));
                        }
#endif
                    }
                }
            }
        }
    }
}

#ifdef MSTR_PIPE
static void verify_pipe_lut_vs_nested(void)
{
    static const size_t lens[] = {0, 1, 7, 15, 23, 24, 31, 32, 64, 95};
    size_t li;
    for (li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
        size_t len = lens[li], i;
        char buf[128];
        for (i = 0; i < len; i++) {
            unsigned r = (unsigned)((i * 37u + li * 13u) & 0xFFu);
            if (i < 2u || i + 2u >= len) buf[i] = (i & 1u) ? ' ' : 'a';
            else if ((r % 11u) == 0u) buf[i] = ' ';
            else if ((r % 7u) == 0u) buf[i] = (char)(0x80u + (r & 0x3Fu));
            else if ((r & 1u) == 0u) buf[i] = (char)('a' + (r % 26u));
            else buf[i] = (char)('A' + (r % 26u));
        }
        mstr_scope {
            mstr s = mstr_from_n(buf, len);
            mstr p1 = MSTR_PIPE(s, mstr_upper, mstr_upper, mstr_replace_all(S("A"), S("@")),
                                mstr_replace_all(S("@"), S("_")));
            mstr n1 = mstr_replace_all(mstr_replace_all(mstr_upper(mstr_upper(s)), S("A"), S("@")),
                                       S("@"), S("_"));
            CHECK(mstr_eq(p1, n1));

            mstr p2 = MSTR_PIPE(s, mstr_trim, mstr_upper, mstr_lower,
                                mstr_replace_all(S(" "), S("_")), mstr_replace_all(S("b"), S("z")));
            mstr n2 = mstr_replace_all(mstr_replace_all(mstr_lower(mstr_upper(mstr_trim(s))),
                                                        S(" "), S("_")), S("b"), S("z"));
            CHECK(mstr_eq(p2, n2));

            if (len >= 6u) {
                mstr p3 = MSTR_PIPE(s, mstr_repeat(3), mstr_upper, mstr_lower,
                                    mstr_replace_all(S("a"), S("!")),
                                    mstr_slice_range(2u, len + 2u));
                mstr n3 = mstr_slice(mstr_replace_all(mstr_lower(mstr_upper(mstr_repeat(s, 3))),
                                                      S("a"), S("!")),
                                     2u, len + 2u);
                CHECK(mstr_eq(p3, n3));
            }
        }
    }
}
#endif

int main(void)
{
    verify_u8_valid_up_to_64();
    verify_u8_count_vs_scalar();
    verify_trim_and_casemap_and_remainder_loops();
    verify_raw_find_vs_scalar();
    verify_sso_boundaries();
    verify_fused_vs_nested();
#ifdef MSTR_PIPE
    verify_pipe_lut_vs_nested();
#endif
    printf("verify simd_enabled=%d: %d checks, %d failed\n", mstr_test_simd_enabled_(), g_run, g_fail);
    return g_fail != 0;
}
