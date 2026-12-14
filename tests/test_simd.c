/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
/* Tests for SIMD/SWAR portable infrastructure:
 * - Differential verification against scalar references
 * - Unaligned input pointers (0..63 byte offsets)
 * - Short / SSO inputs (0..22 bytes) and block/tail boundaries
 * - Exact-size unpadded buffers / unpadded MSTR_VIEW slices (no read past p + len)
 */
#include "mstr.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int mstr_test_simd_enabled_(void);
extern int mstr_test_little_endian_(void);
extern unsigned mstr_test_ctz64_(uint64_t m);
extern unsigned mstr_test_ctz64_scalar_(uint64_t m);
extern unsigned mstr_test_popcount64_(uint64_t m);
extern unsigned mstr_test_popcount64_scalar_(uint64_t m);
extern uint64_t mstr_test_mask64_(const char *p, unsigned char ch);
extern uint64_t mstr_test_mask64_scalar_(const char *p, unsigned char ch);
extern size_t mstr_test_swar_find_byte_(const char *p, size_t len, unsigned char ch);
extern size_t mstr_test_simd_find_byte_(const char *p, size_t len, unsigned char ch);
extern size_t mstr_test_find_byte_scalar_(const char *p, size_t len, unsigned char ch);
extern size_t mstr_test_simd_count_byte_(const char *p, size_t len, unsigned char ch);
extern size_t mstr_test_count_byte_scalar_(const char *p, size_t len, unsigned char ch);
extern int mstr_test_u8_valid_scalar_(const char *p, size_t len);
extern int mstr_test_u8_valid_short_swar_(const char *p, size_t len);
extern int mstr_test_u8_valid_bytes_(const char *p, size_t len);
extern size_t mstr_test_u8_count_scalar_(const char *p, size_t len);
extern size_t mstr_test_u8_count_short_swar_(const char *p, size_t len);
extern size_t mstr_test_u8_count_bytes_(const char *p, size_t len);

static int g_run, g_fail;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        g_run++;                                                                                   \
        if (!(cond)) {                                                                             \
            g_fail++;                                                                              \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
        }                                                                                          \
    } while (0)

static void test_bit_helpers(void)
{
    unsigned i;
    static const uint64_t samples[] = {
        0x0000000000000000ull,
        0x0000000000000001ull,
        0x8000000000000000ull,
        0xFFFFFFFFFFFFFFFFull,
        0x0123456789ABCDEFull,
        0xFEDCBA9876543210ull,
        0x5555555555555555ull,
        0xAAAAAAAAAAAAAAAAull,
        0x0000000080000000ull,
        0x0000000100000000ull
    };

    for (i = 0; i < 64u; i++) {
        uint64_t m = (uint64_t)1u << i;
        CHECK(mstr_test_ctz64_(m) == i);
        CHECK(mstr_test_ctz64_scalar_(m) == i);
        CHECK(mstr_test_popcount64_(m) == 1u);
        CHECK(mstr_test_popcount64_scalar_(m) == 1u);

        m |= (uint64_t)0xFFFFFFFFFFFFFFFFull << i;
        CHECK(mstr_test_ctz64_(m) == i);
        CHECK(mstr_test_ctz64_scalar_(m) == i);
        CHECK(mstr_test_popcount64_(m) == mstr_test_popcount64_scalar_(m));
    }

    for (i = 0; i < (unsigned)(sizeof samples / sizeof samples[0]); i++) {
        CHECK(mstr_test_popcount64_(samples[i]) == mstr_test_popcount64_scalar_(samples[i]));
        if (samples[i] != 0) {
            CHECK(mstr_test_ctz64_(samples[i]) == mstr_test_ctz64_scalar_(samples[i]));
        }
    }
}

static void test_mask64_unaligned(void)
{
    static const unsigned char targets[] = { 0x00, 0x01, 0x7F, 0x80, 0xFE, 0xFF, ',', '\n' };
    unsigned char raw[128 + 64];
    size_t off, ti, lane;

    for (off = 0; off < sizeof raw; off++) {
        raw[off] = (unsigned char)((off * 37u + 13u) & 0xFFu);
    }

    /* Unaligned offsets 0..63 against scalar reference */
    for (off = 0; off < 64u; off++) {
        const char *p = (const char *)(raw + off);
        for (ti = 0; ti < sizeof targets / sizeof targets[0]; ti++) {
            unsigned char ch = targets[ti];
            uint64_t got = mstr_test_mask64_(p, ch);
            uint64_t exp = mstr_test_mask64_scalar_(p, ch);
            CHECK(got == exp);
        }
    }

    /* Single hit at every lane 0..63, including at unaligned offsets */
    for (off = 0; off < 16u; off++) {
        char *p = (char *)(raw + off);
        for (ti = 0; ti < sizeof targets / sizeof targets[0]; ti++) {
            unsigned char ch = targets[ti];
            unsigned char fill = (unsigned char)(ch ^ 0x55u);
            memset(p, (int)fill, 64u);
            CHECK(mstr_test_mask64_(p, ch) == 0u);
            for (lane = 0; lane < 64u; lane++) {
                p[lane] = (char)ch;
                CHECK(mstr_test_mask64_(p, ch) == ((uint64_t)1u << lane));
                CHECK(mstr_test_mask64_(p, ch) == mstr_test_mask64_scalar_(p, ch));
                p[lane] = (char)fill;
            }
            memset(p, (int)ch, 64u);
            CHECK(mstr_test_mask64_(p, ch) == 0xFFFFFFFFFFFFFFFFull);
        }
    }
}

static void test_find_and_count_short_unaligned_and_exact(void)
{
    static const unsigned char needles[] = { 0x00, 0x01, 0x7F, 0x80, 0xFE, 0xFF, ',', '\n' };
    unsigned char buf[256];
    size_t off, len, ni;

    for (len = 0; len < sizeof buf; len++) {
        buf[len] = (unsigned char)((len * 29u + 7u) & 0xFFu);
    }

    /* Short (SSO 0..22) and crossing SWAR/SIMD boundaries at unaligned offsets 0..15 */
    for (off = 0; off < 16u; off++) {
        for (len = 0; len <= 160u; len++) {
            const char *p = (const char *)(buf + off);
            for (ni = 0; ni < sizeof needles / sizeof needles[0]; ni++) {
                unsigned char ch = needles[ni];
                size_t exp_find = mstr_test_find_byte_scalar_(p, len, ch);
                size_t exp_cnt = mstr_test_count_byte_scalar_(p, len, ch);
                CHECK(mstr_test_swar_find_byte_(p, len, ch) == exp_find);
                CHECK(mstr_test_simd_find_byte_(p, len, ch) == exp_find);
                CHECK(mstr_test_simd_count_byte_(p, len, ch) == exp_cnt);
            }
        }
    }

    /* Exact-size heap allocations with NO trailing padding and NO NUL terminator.
     * Under ASan, any read past p + len fails immediately. */
    for (len = 0; len <= 140u; len++) {
        char *exact = (char *)malloc(len == 0 ? 1u : len);
        size_t pos;
        CHECK(exact != NULL);
        if (!exact) return;

        for (pos = 0; pos < len; pos++) {
            exact[pos] = 'x';
        }

        /* Not found */
        CHECK(mstr_test_swar_find_byte_(exact, len, ',') == MSTR_NPOS);
        CHECK(mstr_test_simd_find_byte_(exact, len, ',') == MSTR_NPOS);
        CHECK(mstr_test_simd_count_byte_(exact, len, ',') == 0u);

        /* Match at last byte and at first byte */
        if (len > 0) {
            exact[len - 1u] = ',';
            CHECK(mstr_test_swar_find_byte_(exact, len, ',') == len - 1u);
            CHECK(mstr_test_simd_find_byte_(exact, len, ',') == len - 1u);
            CHECK(mstr_test_simd_count_byte_(exact, len, ',') == 1u);

            exact[0] = ',';
            CHECK(mstr_test_swar_find_byte_(exact, len, ',') == 0u);
            CHECK(mstr_test_simd_find_byte_(exact, len, ',') == 0u);
            CHECK(mstr_test_simd_count_byte_(exact, len, ',') == (len == 1u ? 1u : 2u));
        }

        /* SWAR borrow/carry edge case: 0x00 and 0x80 adjacent to 0x01 and 0x7F */
        if (len > 0) {
            for (pos = 0; pos < len; pos++) {
                exact[pos] = (char)(unsigned char)((pos & 1u) ? 0x01u : 0x7Fu);
            }
            CHECK(mstr_test_swar_find_byte_(exact, len, 0x00u) == MSTR_NPOS);
            CHECK(mstr_test_swar_find_byte_(exact, len, 0x80u) == MSTR_NPOS);
            CHECK(mstr_test_simd_find_byte_(exact, len, 0x00u) == MSTR_NPOS);
            CHECK(mstr_test_simd_find_byte_(exact, len, 0x80u) == MSTR_NPOS);
            exact[len - 1u] = (char)0x80u;
            CHECK(mstr_test_swar_find_byte_(exact, len, 0x80u) == len - 1u);
            CHECK(mstr_test_simd_find_byte_(exact, len, 0x80u) == len - 1u);
            CHECK(mstr_test_simd_count_byte_(exact, len, 0x80u) == 1u);
        }

        free(exact);
    }
}

static void test_public_apis_sso_and_unpadded_views(void)
{
    size_t len, off;
    char backing[256];

    for (len = 0; len < sizeof backing; len++) {
        backing[len] = (len % 7u == 0u) ? ',' : (char)('a' + (int)(len % 26u));
    }

    mstr_scope {
        /* Unpadded, unaligned MSTR_VIEW slices and short SSO inputs */
        for (off = 0; off < 16u; off++) {
            for (len = 0; len <= 160u; len++) {
                mstr full = mstr_from_n(backing, sizeof backing);
                mstr view = mstr_slice(full, off, off + len);
                size_t cnt = 0, each_cnt = 0;
                mstr *parts = mstr_split(view, S(","), &cnt);
                size_t exp_delims = mstr_test_count_byte_scalar_(backing + off, len, ',');
                mstr rep1, rep_all;

                CHECK(cnt == exp_delims + 1u);
                mstr_each(tok, view, S(",")) {
                    CHECK(each_cnt < cnt && mstr_eq(tok, parts[each_cnt]));
                    each_cnt++;
                }
                CHECK(each_cnt == cnt);
                CHECK(mstr_eq(mstr_join(S(","), parts, cnt), view));

                /* replace / replace_all with fl == 1 */
                rep1 = mstr_replace(view, S(","), S(";"));
                rep_all = mstr_replace_all(view, S(","), S(";"));
                if (exp_delims == 0) {
                    CHECK(mstr_eq(rep1, view));
                    CHECK(mstr_eq(rep_all, view));
                } else {
                    size_t first = mstr_test_find_byte_scalar_(backing + off, len, ',');
                    CHECK(mstr_at(rep1, first) == ';');
                    CHECK(mstr_test_count_byte_scalar_(mstr_ptr(&rep1), mstr_len(rep1), ',') == exp_delims - 1u);
                    CHECK(mstr_test_count_byte_scalar_(mstr_ptr(&rep_all), mstr_len(rep_all), ',') == 0u);
                    CHECK(mstr_test_count_byte_scalar_(mstr_ptr(&rep_all), mstr_len(rep_all), ';') == exp_delims);
                }
            }
        }
    }
}

static uint32_t u8_rng_(uint32_t *st)
{
    uint32_t x = *st;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *st = x;
    return x;
}

static void check_u8_both_(const char *p, size_t n, int expected)
{
    int sc = mstr_test_u8_valid_scalar_(p, n);
    int sw = mstr_test_u8_valid_short_swar_(p, n);
    int bt = mstr_test_u8_valid_bytes_(p, n);
    CHECK(sc == expected);
    CHECK(sw == sc);
    CHECK(bt == sc);
    mstr_scope {
        mstr s = mstr_from_n(p, n);
        CHECK(mstr_u8_valid(s) == sc);
    }
}

static void test_utf8_validation(void)
{
    static const struct { const char *s; size_t n; int ok; } cases[] = {
        /* ASCII */
        { "", 0, 1 },
        { "a", 1, 1 },
        { "hello world", 11, 1 },
        { "0123456789abcdef", 16, 1 },
        { "0123456789abcdef012345", 22, 1 },
        /* Valid multibyte boundaries */
        { "\xC2\x80", 2, 1 },             /* U+0080 */
        { "\xDF\xBF", 2, 1 },             /* U+07FF */
        { "\xE0\xA0\x80", 3, 1 },         /* U+0800 */
        { "\xED\x9F\xBF", 3, 1 },         /* U+D7FF */
        { "\xEE\x80\x80", 3, 1 },         /* U+E000 */
        { "\xEF\xBF\xBF", 3, 1 },         /* U+FFFF */
        { "\xF0\x90\x80\x80", 4, 1 },     /* U+10000 */
        { "\xF4\x8F\xBF\xBF", 4, 1 },     /* U+10FFFF */
        /* Overlong encodings */
        { "\xC0\x80", 2, 0 },
        { "\xC1\xBF", 2, 0 },
        { "\xE0\x80\x80", 3, 0 },
        { "\xE0\x9F\xBF", 3, 0 },
        { "\xF0\x80\x80\x80", 4, 0 },
        { "\xF0\x8F\xBF\xBF", 4, 0 },
        /* Surrogates and > U+10FFFF */
        { "\xED\xA0\x80", 3, 0 },
        { "\xED\xBF\xBF", 3, 0 },
        { "\xF4\x90\x80\x80", 4, 0 },
        { "\xF5\x80\x80\x80", 4, 0 },
        { "\xFF", 1, 0 },
        /* Incomplete sequences */
        { "\xC2", 1, 0 },
        { "\xE2\x82", 2, 0 },
        { "\xF0\x9F\x98", 3, 0 },
        /* Invalid continuation bytes */
        { "\x80", 1, 0 },
        { "\xBF", 1, 0 },
        { "\xC2\x41", 2, 0 },
        { "\xE2\x28\xA1", 3, 0 },
        { "\xE2\x82\x28", 3, 0 },
        { "\xF0\x90\x80\x41", 4, 0 },
        { "\xF0\x28\x8C\x28", 4, 0 },
        { "\x80\x80\x80\x80", 4, 0 },
        { "a\x80", 2, 0 },
        { "\xC2\x80\x80", 3, 0 },
        { "\xE2\x82\xAC\x80", 4, 0 },
        { "\xF0\x9F\x98\x80\x80", 5, 0 }
    };
    size_t i, off, len;
    char buf[256];
    uint32_t rng = 0x12345678u;

    /* Unit cases */
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        check_u8_both_(cases[i].s, cases[i].n, cases[i].ok);
    }

    /* ASCII sweep across short/SSO, SWAR, 64-byte SIMD, and tail boundaries */
    memset(buf, 'A', sizeof buf);
    for (len = 0; len <= 192u; len++) {
        check_u8_both_(buf, len, 1);
    }

    /* Valid multibyte sequences straddling 64-byte block boundaries */
    for (off = 60u; off <= 66u; off++) {
        static const struct { const char *seq; size_t len; } seqs[] = {
            { "\xC3\xA9", 2 },             /* é */
            { "\xE2\x82\xAC", 3 },         /* € */
            { "\xF0\x9F\x98\x80", 4 }      /* 😀 */
        };
        size_t si;
        for (si = 0; si < sizeof seqs / sizeof seqs[0]; si++) {
            /* Valid sequence straddling boundary */
            memset(buf, 'x', 128u);
            memcpy(buf + off, seqs[si].seq, seqs[si].len);
            check_u8_both_(buf, 128u, 1);

            /* Incomplete sequence at exact end of 64-byte and 65-byte buffers */
            if (seqs[si].len > 1u) {
                size_t k;
                for (k = 1u; k < seqs[si].len; k++) {
                    size_t total = 64u;
                    char *exact = (char *)malloc(total);
                    CHECK(exact != NULL);
                    if (exact) {
                        memset(exact, 'x', total);
                        memcpy(exact + (total - k), seqs[si].seq, k);
                        check_u8_both_(exact, total, 0);
                        free(exact);
                    }
                    total = 65u;
                    exact = (char *)malloc(total);
                    CHECK(exact != NULL);
                    if (exact) {
                        memset(exact, 'x', total);
                        memcpy(exact + (total - k), seqs[si].seq, k);
                        check_u8_both_(exact, total, 0);
                        free(exact);
                    }
                }
            }

            /* Corrupt each valid sequence at boundary with bad bytes */
            memset(buf, 'x', 128u);
            memcpy(buf + off, seqs[si].seq, seqs[si].len);
            buf[off + seqs[si].len - 1u] = 'Z';
            check_u8_both_(buf, 128u, 0);
        }
    }

    /* Differential fuzz: random mixes of valid UTF-8 and random bytes */
    for (i = 0; i < 1000u; i++) {
        size_t n = (size_t)(u8_rng_(&rng) % 193u);
        size_t pos = 0;
        int mode = (int)(u8_rng_(&rng) % 3u);
        while (pos < n) {
            uint32_t r = u8_rng_(&rng);
            if (mode == 0 && (r % 16u) != 0u) {
                /* Mostly ASCII */
                buf[pos++] = (char)(r & 0x7Fu);
            } else if (mode == 1) {
                /* Valid UTF-8 stream */
                size_t rem = n - pos;
                unsigned kind = r % 4u;
                if (kind == 0 || rem == 1u) {
                    buf[pos++] = (char)(r & 0x7Fu);
                } else if (kind == 1 || rem == 2u) {
                    buf[pos++] = (char)(0xC2u + (r % 30u));
                    buf[pos++] = (char)(0x80u + ((r >> 8) & 0x3Fu));
                } else if (kind == 2 || rem == 3u) {
                    buf[pos++] = (char)0xE2u;
                    buf[pos++] = (char)(0x80u + ((r >> 8) & 0x3Fu));
                    buf[pos++] = (char)(0x80u + ((r >> 16) & 0x3Fu));
                } else {
                    buf[pos++] = (char)0xF0u;
                    buf[pos++] = (char)(0x90u + ((r >> 8) % 0x30u));
                    buf[pos++] = (char)(0x80u + ((r >> 16) & 0x3Fu));
                    buf[pos++] = (char)(0x80u + ((r >> 24) & 0x3Fu));
                }
            } else {
                buf[pos++] = (char)(r & 0xFFu);
            }
        }
        {
            int sc = mstr_test_u8_valid_scalar_(buf, n);
            CHECK(mstr_test_u8_valid_short_swar_(buf, n) == sc);
            CHECK(mstr_test_u8_valid_bytes_(buf, n) == sc);
        }
    }

    /* Differential test: all 2-byte pairs (b0, b1) at offset 63 (straddling 64B boundary) */
    {
        unsigned b0, b1;
        memset(buf, 'a', 68u);
        for (b0 = 0; b0 < 256u; b0++) {
            buf[63] = (char)(unsigned char)b0;
            for (b1 = 0; b1 < 256u; b1++) {
                int sc;
                buf[64] = (char)(unsigned char)b1;
                sc = mstr_test_u8_valid_scalar_(buf, 68u);
                CHECK(mstr_test_u8_valid_short_swar_(buf, 68u) == sc);
                CHECK(mstr_test_u8_valid_bytes_(buf, 68u) == sc);
            }
        }
    }
}

static void check_u8_count_both_(const char *p, size_t n, size_t expected_scalar)
{
    size_t sc = mstr_test_u8_count_scalar_(p, n);
    CHECK(sc == expected_scalar);
    CHECK(mstr_test_u8_count_short_swar_(p, n) == sc);
    CHECK(mstr_test_u8_count_bytes_(p, n) == sc);
    mstr_scope {
        mstr s = mstr_from_n(p, n);
        CHECK(mstr_u8_count(s) == sc);
    }
}

static void test_u8_count(void)
{
    static const struct { const char *s; size_t n; size_t expected; } cases[] = {
        { "", 0, 0 },
        { "a", 1, 1 },
        { "hello world", 11, 11 },
        { "\xC2\x80", 2, 1 },
        { "\xE0\xA0\x80", 3, 1 },
        { "\xF0\x90\x80\x80", 4, 1 },
        /* Maximal-subpart U+FFFD semantics on malformed sequences */
        { "\xE0\x80\x80", 3, 3 },         /* E0, 80, 80 -> 3 replacement units */
        { "\xE0\x9F\xBF", 3, 3 },
        { "\xC0\x80", 2, 2 },
        { "\xC1\xBF", 2, 2 },
        { "\xF0\x80\x80\x80", 4, 4 },
        { "\xF0\x8F\xBF\xBF", 4, 4 },
        { "\xED\xA0\x80", 3, 3 },         /* surrogate */
        { "\xED\xBF\xBF", 3, 3 },
        { "\xF4\x90\x80\x80", 4, 4 },     /* > U+10FFFF */
        { "\xF5\x80\x80\x80", 4, 4 },
        { "\xFF", 1, 1 },
        { "\xC2", 1, 1 },                 /* truncated 2-byte -> 1 unit */
        { "\xE2\x82", 2, 1 },             /* truncated 3-byte (maximal subpart) -> 1 unit */
        { "\xF0\x9F\x98", 3, 1 },         /* truncated 4-byte (maximal subpart) -> 1 unit */
        { "\x80", 1, 1 },
        { "\x80\x80\x80\x80", 4, 4 },
        { "\xC2\x41", 2, 2 },             /* C2, 'A' -> 2 units */
        { "\xE2\x28\xA1", 3, 3 },
        { "\xE2\x82\x28", 3, 2 },         /* E2 82 (1 unit), '(' (1 unit) -> 2 units */
        { "\xF0\x90\x80\x41", 4, 2 },     /* F0 90 80 (1 unit), 'A' (1 unit) -> 2 units */
        { "\xF0\x28\x8C\x28", 4, 4 },
        { "\xC2\x80\x80", 3, 2 },
        { "\xE2\x82\xAC\x80", 4, 2 },
        { "\xF0\x9F\x98\x80\x80", 5, 2 }
    };
    size_t i, off, len;
    char buf[256];
    uint32_t rng = 0x87654321u;

    /* Unit cases */
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        check_u8_count_both_(cases[i].s, cases[i].n, cases[i].expected);
    }

    /* E0 80 80 embedded across >64-byte ASCII-heavy buffer at various offsets */
    for (off = 0; off <= 80u; off++) {
        memset(buf, 'A', 128u);
        memcpy(buf + off, "\xE0\x80\x80", 3u);
        check_u8_count_both_(buf, 128u, 128u); /* 125 ASCII + 3 replacement units */
    }

    /* ASCII sweep across short/SSO, SWAR, 64-byte SIMD, and tail boundaries */
    memset(buf, 'A', sizeof buf);
    for (len = 0; len <= 192u; len++) {
        check_u8_count_both_(buf, len, len);
    }

    /* Unaligned ASCII + sparse multibyte */
    for (off = 0; off < 16u; off++) {
        memset(buf, 'x', sizeof buf);
        memcpy(buf + off + 61u, "\xE2\x82\xAC", 3u);
        check_u8_count_both_(buf + off, 130u, 128u);
    }

    /* Valid and corrupted multibyte sequences straddling 64-byte block boundaries */
    for (off = 60u; off <= 66u; off++) {
        static const struct { const char *seq; size_t len; } seqs[] = {
            { "\xC3\xA9", 2 },
            { "\xE2\x82\xAC", 3 },
            { "\xF0\x9F\x98\x80", 4 }
        };
        size_t si;
        for (si = 0; si < sizeof seqs / sizeof seqs[0]; si++) {
            memset(buf, 'x', 128u);
            memcpy(buf + off, seqs[si].seq, seqs[si].len);
            check_u8_count_both_(buf, 128u, 128u - (seqs[si].len - 1u));

            if (seqs[si].len > 1u) {
                size_t k;
                for (k = 1u; k < seqs[si].len; k++) {
                    size_t total = 64u;
                    char *exact = (char *)malloc(total);
                    CHECK(exact != NULL);
                    if (exact) {
                        memset(exact, 'x', total);
                        memcpy(exact + (total - k), seqs[si].seq, k);
                        check_u8_count_both_(exact, total, (total - k) + 1u);
                        free(exact);
                    }
                }
            }
        }
    }

    /* Differential fuzz: ASCII-heavy, random valid multibyte UTF-8, and arbitrary bytes */
    for (i = 0; i < 1500u; i++) {
        size_t n = (size_t)(u8_rng_(&rng) % 257u);
        size_t pos = 0;
        int mode = (int)(u8_rng_(&rng) % 3u);
        while (pos < n) {
            uint32_t r = u8_rng_(&rng);
            if (mode == 0 && (r % 16u) != 0u) {
                buf[pos++] = (char)(r & 0x7Fu);
            } else if (mode == 1) {
                size_t rem = n - pos;
                unsigned kind = r % 4u;
                if (kind == 0 || rem == 1u) {
                    buf[pos++] = (char)(r & 0x7Fu);
                } else if (kind == 1 || rem == 2u) {
                    buf[pos++] = (char)(0xC2u + (r % 30u));
                    buf[pos++] = (char)(0x80u + ((r >> 8) & 0x3Fu));
                } else if (kind == 2 || rem == 3u) {
                    buf[pos++] = (char)0xE2u;
                    buf[pos++] = (char)(0x80u + ((r >> 8) & 0x3Fu));
                    buf[pos++] = (char)(0x80u + ((r >> 16) & 0x3Fu));
                } else {
                    buf[pos++] = (char)0xF0u;
                    buf[pos++] = (char)(0x90u + ((r >> 8) % 0x30u));
                    buf[pos++] = (char)(0x80u + ((r >> 16) & 0x3Fu));
                    buf[pos++] = (char)(0x80u + ((r >> 24) & 0x3Fu));
                }
            } else {
                buf[pos++] = (char)(r & 0xFFu);
            }
        }
        {
            size_t sc = mstr_test_u8_count_scalar_(buf, n);
            CHECK(mstr_test_u8_count_short_swar_(buf, n) == sc);
            CHECK(mstr_test_u8_count_bytes_(buf, n) == sc);
            mstr_scope {
                mstr s = mstr_from_n(buf, n);
                CHECK(mstr_u8_count(s) == sc);
            }
        }
    }

    /* Differential test: all 2-byte pairs (b0, b1) at offset 63 (straddling 64B boundary) */
    {
        unsigned b0, b1;
        memset(buf, 'a', 68u);
        for (b0 = 0; b0 < 256u; b0++) {
            buf[63] = (char)(unsigned char)b0;
            for (b1 = 0; b1 < 256u; b1++) {
                size_t sc;
                buf[64] = (char)(unsigned char)b1;
                sc = mstr_test_u8_count_scalar_(buf, 68u);
                CHECK(mstr_test_u8_count_short_swar_(buf, 68u) == sc);
                CHECK(mstr_test_u8_count_bytes_(buf, 68u) == sc);
            }
        }
    }
}

int main(void)
{
    test_bit_helpers();
    test_mask64_unaligned();
    test_find_and_count_short_unaligned_and_exact();
    test_public_apis_sso_and_unpadded_views();
    test_utf8_validation();
    test_u8_count();
    printf("simd_enabled=%d little_endian=%d: %d checks, %d failed\n",
           mstr_test_simd_enabled_(), mstr_test_little_endian_(), g_run, g_fail);
    return g_fail != 0;
}
