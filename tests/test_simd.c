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
extern void mstr_test_simd_replace_byte_(const char *p, char *d, size_t len, unsigned char f, unsigned char t);
extern void mstr_test_replace_byte_scalar_(const char *p, char *d, size_t len, unsigned char f, unsigned char t);
extern int mstr_test_u8_valid_scalar_(const char *p, size_t len);
extern int mstr_test_u8_valid_short_swar_(const char *p, size_t len);
extern int mstr_test_u8_valid_bytes_(const char *p, size_t len);
extern size_t mstr_test_u8_count_scalar_(const char *p, size_t len);
extern size_t mstr_test_u8_count_short_swar_(const char *p, size_t len);
extern size_t mstr_test_u8_count_bytes_(const char *p, size_t len);
extern int mstr_test_u8_slice_bounds_scalar_(const char *p, size_t len, size_t begin, size_t end,
                                             size_t *bb, size_t *be);
extern int mstr_test_u8_slice_bounds_(const char *p, size_t len, size_t begin, size_t end,
                                      size_t *bb, size_t *be);
extern unsigned mstr_test_ctz32_(uint32_t m);
extern unsigned mstr_test_ctz32_scalar_(uint32_t m);
extern unsigned mstr_test_clz32_(uint32_t m);
extern unsigned mstr_test_clz32_scalar_(uint32_t m);
extern void mstr_test_trim_bounds_scalar_(const char *p, size_t len, int left, int right,
                                          size_t *b, size_t *e);
extern void mstr_test_trim_bounds_(const char *p, size_t len, int left, int right,
                                   size_t *b, size_t *e);
extern mstr mstr_test_casemap_scalar_(mstr s, int up);
extern mstr mstr_test_casemap_(mstr s, int up);
extern size_t mstr_test_raw_find_scalar_(const char *h, size_t hl, const char *n, size_t nl);
extern size_t mstr_test_raw_find_(const char *h, size_t hl, const char *n, size_t nl);
extern size_t mstr_test_raw_rfind_scalar_(const char *h, size_t hl, const char *n, size_t nl);
extern size_t mstr_test_raw_rfind_(const char *h, size_t hl, const char *n, size_t nl);
extern mstr mstr_test_trim_case_replace_1b_scalar_(mstr s, mstr_ascii_case mode, mstr from, mstr to);
extern void mstr_test_u8_tiled_(const char *p, size_t len, size_t tile_size, int *out_valid, size_t *out_count);
extern mstr mstr_test_pipe_repl_tiled_(mstr s, const mstr *froms, const mstr *tos, const int *alls,
                                        unsigned count, int trim_left, int trim_right, size_t tile_size);
extern int mstr_test_cset_mode_(mstr chars);
extern size_t mstr_test_find_any_scalar_(mstr hay, mstr chars);
extern mstr mstr_test_trim_chars_scalar_(mstr s, mstr chars);
extern uint64_t mstr_test_odd_backslash64_(uint64_t bs, uint64_t *prev_escaped);
extern uint64_t mstr_test_prefix_xor64_swar_(uint64_t x);
extern uint64_t mstr_test_prefix_xor64_(uint64_t x);
extern mstr_delim_index mstr_test_delim_index_build_limit_(mstr s, mstr delim, size_t u32_limit);
extern size_t mstr_test_lcp_scalar_(mstr a, mstr b);
extern uint16_t mstr_test_hash16_(mstr s);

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

static void test_u8_slice(void)
{
    char buf[256];
    uint32_t rng = 0x9E3779B9u;
    size_t len, i;

    /* Empty slices and empty input */
    {
        size_t bb = 999u, be = 999u;
        CHECK(mstr_test_u8_slice_bounds_("", 0u, 0u, 0u, &bb, &be) == 1 && bb == 0u && be == 0u);
        CHECK(mstr_test_u8_slice_bounds_("", 0u, 0u, 1u, &bb, &be) == 0);
        CHECK(mstr_test_u8_slice_bounds_("", 0u, 1u, 1u, &bb, &be) == 0);
        mstr_scope {
            mstr empty = S("");
            CHECK(mstr_is_empty(mstr_u8_slice(empty, 0u, 0u)));
        }
    }

    /* Short ASCII, 64B exact, and >64B ASCII first/last/empty boundaries */
    for (len = 0; len <= 135u; len++) {
        for (i = 0; i < len; i++) buf[i] = (char)('a' + (int)(i % 26u));
        mstr_scope {
            mstr s = mstr_from_n(buf, len);
            CHECK(mstr_is_empty(mstr_u8_slice(s, 0u, 0u)));
            CHECK(mstr_is_empty(mstr_u8_slice(s, len, len)));
            if (len > 0u) {
                CHECK(mstr_eq(mstr_u8_slice(s, 0u, 1u), mstr_from_n(buf, 1u)));
                CHECK(mstr_eq(mstr_u8_slice(s, len - 1u, len), mstr_from_n(buf + len - 1u, 1u)));
                CHECK(mstr_eq(mstr_u8_slice(s, 0u, len), s));
            }
            if (len >= 4u) {
                CHECK(mstr_is_empty(mstr_u8_slice(s, len / 2u, len / 2u)));
                CHECK(mstr_eq(mstr_u8_slice(s, 1u, len - 1u), mstr_from_n(buf + 1u, len - 2u)));
            }
        }
    }

    /* Multibyte boundary positions straddling 16B / 32B / 64B boundaries */
    {
        static const char *const units[4] = { "A", "\xC3\xA9", "\xE6\x97\xA5", "\xF0\x9F\x98\x80" };
        static const size_t ulens[4] = { 1u, 2u, 3u, 4u };
        size_t pos = 0, cp_count = 0;
        for (i = 0; pos + 4u <= 140u; i++) {
            size_t u = (i * 3u + 1u) & 3u;
            memcpy(buf + pos, units[u], ulens[u]);
            pos += ulens[u];
            cp_count++;
        }
        mstr_scope {
            mstr s = mstr_from_n(buf, pos);
            size_t b, e;
            CHECK(mstr_u8_count(s) == cp_count);
            CHECK(mstr_eq(mstr_u8_slice(s, 0u, cp_count), s));
            CHECK(mstr_eq(mstr_u8_slice(s, 0u, 1u), mstr_from_n(units[1], ulens[1])));
            CHECK(mstr_is_empty(mstr_u8_slice(s, cp_count, cp_count)));
            for (b = 0; b <= cp_count; b++) {
                for (e = b; e <= cp_count; e++) {
                    size_t sb = 0, se = 0, db = 0, de = 0;
                    int sok = mstr_test_u8_slice_bounds_scalar_(buf, pos, b, e, &sb, &se);
                    int dok = mstr_test_u8_slice_bounds_(buf, pos, b, e, &db, &de);
                    CHECK(sok == 1 && dok == 1 && sb == db && se == de);
                    if (b == 0u || e == cp_count || (e - b) <= 3u) {
                        mstr sl = mstr_u8_slice(s, b, e);
                        CHECK(mstr_len(sl) == se - sb);
                        if (se > sb) CHECK(memcmp(mstr_ptr(&sl), buf + sb, se - sb) == 0);
                    }
                }
            }
            {
                size_t bb = 0, be = 0;
                CHECK(mstr_test_u8_slice_bounds_(buf, pos, cp_count, cp_count + 1u, &bb, &be) == 0);
                CHECK(mstr_test_u8_slice_bounds_(buf, pos, cp_count + 1u, cp_count + 1u, &bb, &be) == 0);
            }
        }
    }

    /* Malformed UTF-8: overlong, surrogate, >U+10FFFF, lone continuation, truncated at 64B & EOF,
     * plus invalid bytes after `end` (must stop at `end` without failing). */
    {
        static const unsigned char bad_cases[][10] = {
            { 0xC0, 0x80, 'a', 0xED, 0xA0, 0x80, 'b', 0xF4, 0x90, 0x80 },
            { 0x80, 0xBF, 0xF5, 0x80, 0x80, 0x80, 0xE0, 0x80, 0x80, 0xF0 },
            { 'x', 0xE2, 0x82, 'y', 0xF0, 0x9F, 0x98, 'z', 0xC2, 'w' }
        };
        size_t c, prefix;
        for (c = 0; c < sizeof bad_cases / sizeof bad_cases[0]; c++) {
            for (prefix = 0; prefix <= 66u; prefix += 21u) {
                size_t total = prefix + sizeof bad_cases[c];
                size_t b, e, cnt;
                memset(buf, 'q', prefix);
                memcpy(buf + prefix, bad_cases[c], sizeof bad_cases[c]);
                cnt = mstr_test_u8_count_scalar_(buf, total);
                for (b = 0; b <= cnt + 1u; b++) {
                    for (e = b; e <= cnt + 1u; e++) {
                        size_t sb = 0, se = 0, db = 0, de = 0;
                        int sok = mstr_test_u8_slice_bounds_scalar_(buf, total, b, e, &sb, &se);
                        int dok = mstr_test_u8_slice_bounds_(buf, total, b, e, &db, &de);
                        CHECK(sok == dok);
                        if (sok) CHECK(sb == db && se == de);
                    }
                }
            }
        }
    }

    /* Differential fuzz-like sweep against scalar across lengths 0..140 */
    for (len = 0; len <= 140u; len++) {
        unsigned trial;
        for (trial = 0; trial < 12u; trial++) {
            size_t cnt, k;
            for (i = 0; i < len; i++) {
                uint32_t r = u8_rng_(&rng);
                if (trial < 4u) buf[i] = (char)('a' + (int)(r % 26u));
                else if (trial < 8u) {
                    static const unsigned char valid_pool[] = {
                        'a', 'Z', 0xC3, 0xA9, 0xE2, 0x82, 0xAC, 0xF0, 0x9F, 0x98, 0x80
                    };
                    buf[i] = (char)valid_pool[r % (sizeof valid_pool)];
                } else {
                    buf[i] = (char)(unsigned char)(r & 0xFFu);
                }
            }
            cnt = mstr_test_u8_count_scalar_(buf, len);
            for (k = 0; k < 10u; k++) {
                size_t b = (size_t)(u8_rng_(&rng) % (uint32_t)(cnt + 3u));
                size_t e = b + (size_t)(u8_rng_(&rng) % (uint32_t)(cnt + 3u - b));
                size_t sb = 0, se = 0, db = 0, de = 0;
                int sok = mstr_test_u8_slice_bounds_scalar_(buf, len, b, e, &sb, &se);
                int dok = mstr_test_u8_slice_bounds_(buf, len, b, e, &db, &de);
                CHECK(sok == dok);
                if (sok) {
                    CHECK(sb == db && se == de);
                    mstr_scope {
                        mstr s = mstr_from_n(buf, len);
                        mstr sl = mstr_u8_slice(s, b, e);
                        CHECK(mstr_len(sl) == se - sb);
                        if (se > sb) CHECK(memcmp(mstr_ptr(&sl), buf + sb, se - sb) == 0);
                    }
                }
            }
        }
    }
}

static void test_trim_simd(void)
{
    static const char ws_chars[6] = { ' ', '\t', '\n', '\v', '\f', '\r' };
    char buf[300];
    size_t len, off, i;
    unsigned bit;

    /* 32-bit ctz / clz differential check */
    for (bit = 0; bit < 32u; bit++) {
        uint32_t m = (uint32_t)1u << bit;
        CHECK(mstr_test_ctz32_(m) == mstr_test_ctz32_scalar_(m));
        CHECK(mstr_test_clz32_(m) == mstr_test_clz32_scalar_(m));
    }

    /* Empty string */
    mstr_scope {
        mstr empty = S("");
        CHECK(mstr_is_empty(mstr_trim(empty)));
        CHECK(mstr_is_empty(mstr_ltrim(empty)));
        CHECK(mstr_is_empty(mstr_rtrim(empty)));
    }

    /* All six ASCII whitespace characters individually & mixed, plus nibble-colliding non-ws */
    for (i = 0; i < 6u; i++) {
        char w = ws_chars[i];
        memset(buf, w, 90u);
        memcpy(buf + 40u, "CORE", 4u);
        mstr_scope {
            mstr s = mstr_from_n(buf, 90u);
            CHECK(mstr_eq(mstr_trim(s), S("CORE")));
            CHECK(mstr_len(mstr_ltrim(s)) == 50u);
            CHECK(mstr_len(mstr_rtrim(s)) == 44u);
        }
        /* All-whitespace of each char across lengths 0..130 */
        for (len = 0; len <= 130u; len += (len < 16u ? 1u : 7u)) {
            memset(buf, w, len);
            mstr_scope {
                mstr s = mstr_from_n(buf, len);
                CHECK(mstr_is_empty(mstr_trim(s)));
                CHECK(mstr_is_empty(mstr_ltrim(s)));
                CHECK(mstr_is_empty(mstr_rtrim(s)));
            }
        }
    }

    /* Every byte value 0x00..0xFF repeated in a 64B buffer: only the 6 ASCII ws bytes trim */
    for (i = 0; i < 256u; i++) {
        unsigned char c = (unsigned char)i;
        int expect_ws = (c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r');
        size_t b = 0, e = 0, sb = 0, se = 0;
        memset(buf, (char)c, 64u);
        mstr_test_trim_bounds_(buf, 64u, 1, 1, &b, &e);
        mstr_test_trim_bounds_scalar_(buf, 64u, 1, 1, &sb, &se);
        CHECK(b == sb && e == se);
        CHECK(expect_ws ? (b == 64u && e == 64u) : (b == 0u && e == 64u));
    }

    /* Unpadded views with whitespace sentinels outside the view bounds */
    for (off = 0; off < 16u; off++) {
        for (len = 0; len <= 160u; len++) {
            size_t b, e, sb, se;
            /* Fill backing with spaces outside [off, off + len) so over-reads would fail */
            memset(buf, ' ', sizeof buf);
            for (i = 0; i < len; i++) {
                buf[off + i] = ws_chars[i % 6u];
            }
            if (len >= 5u) {
                buf[off] = 'X';
                buf[off + len - 1u] = 'Y';
            }
            /* Test with non-ws edges (O(1) edge check), and with ws edges of varying lengths */
            mstr_test_trim_bounds_(buf + off, len, 1, 1, &b, &e);
            mstr_test_trim_bounds_scalar_(buf + off, len, 1, 1, &sb, &se);
            CHECK(b == sb && e == se);

            if (len >= 72u) {
                /* 35 leading ws, core, 35 trailing ws inside an unpadded MSTR_VIEW */
                memset(buf + off, ' ', 35u);
                buf[off + 35u] = 'A';
                buf[off + len - 36u] = 'Z';
                memset(buf + off + len - 35u, '\t', 35u);
                mstr_scope {
                    mstr backing = mstr_from_n(buf, sizeof buf);
                    mstr view = mstr_slice(backing, off, off + len);
                    mstr t = mstr_trim(view);
                    mstr lt = mstr_ltrim(view);
                    mstr rt = mstr_rtrim(view);
                    CHECK(mstr_len(t) == len - 70u);
                    CHECK(mstr_len(lt) == len - 35u);
                    CHECK(mstr_len(rt) == len - 35u);
                }
            }
        }
    }
}

static void test_casemap_simd(void)
{
    char buf[256];
    size_t off, len, i;

    /* Empty string */
    mstr_scope {
        mstr empty = mstr_from("");
        mstr u = mstr_upper(empty);
        mstr l = mstr_lower(empty);
        CHECK(mstr_is_empty(u) && mstr_is_empty(l));
        CHECK(mstr_eq(u, mstr_test_casemap_scalar_(empty, 1)));
        CHECK(mstr_eq(l, mstr_test_casemap_scalar_(empty, 0)));
    }

    /* Every byte value 0x00..0xFF in both SSO (16B) and SIMD (64B) lengths */
    for (i = 0; i < 256u; i++) {
        unsigned char c = (unsigned char)i;
        size_t lens[2] = { 16u, 64u };
        size_t li;
        for (li = 0; li < 2u; li++) {
            size_t n = lens[li];
            memset(buf, (char)c, n);
            mstr_scope {
                mstr s = mstr_from_n(buf, n);
                mstr u = mstr_upper(s);
                mstr su = mstr_test_casemap_scalar_(s, 1);
                mstr l = mstr_lower(s);
                mstr sl = mstr_test_casemap_scalar_(s, 0);
                CHECK(mstr_eq(u, su));
                CHECK(mstr_eq(l, sl));
                if (c < 'a' || c > 'z') {
                    CHECK(mstr_len(u) == n && memcmp(mstr_ptr(&u), buf, n) == 0);
                    if (n > MSTR_SSO_MAX) CHECK(mstr_ptr(&u) == mstr_ptr(&s));
                }
                if (c < 'A' || c > 'Z') {
                    CHECK(mstr_len(l) == n && memcmp(mstr_ptr(&l), buf, n) == 0);
                    if (n > MSTR_SSO_MAX) CHECK(mstr_ptr(&l) == mstr_ptr(&s));
                }
            }
        }
    }

    /* Mixed-case + non-ASCII bytes across unaligned offsets and lengths 0..160 (SSO + SIMD + tails) */
    for (off = 0; off < 32u; off += 7u) {
        for (len = 0; len <= 160u; len++) {
            for (i = 0; i < len; i++) {
                static const unsigned char pat[] = {
                    'a', 'Z', 'm', 'M', '0', '_', '@', '[', '`', '{',
                    0x80u, 0xC3u, 0xA9u, 0xE2u, 0x82u, 0xACu, 0xFFu
                };
                buf[off + i] = (char)pat[(i + off) % (sizeof pat)];
            }
            mstr_scope {
                mstr s = mstr_from_n(buf + off, len);
                mstr u = mstr_upper(s);
                mstr l = mstr_lower(s);
                CHECK(mstr_eq(u, mstr_test_casemap_scalar_(s, 1)));
                CHECK(mstr_eq(l, mstr_test_casemap_scalar_(s, 0)));
                /* Idempotence and no-allocation on second pass */
                if (len > MSTR_SSO_MAX) {
                    mstr u2 = mstr_upper(u);
                    mstr l2 = mstr_lower(l);
                    CHECK(mstr_ptr(&u2) == mstr_ptr(&u));
                    CHECK(mstr_ptr(&l2) == mstr_ptr(&l));
                }
            }
        }
    }
}

static void test_raw_find_simd(void)
{
    char hay[320];
    char pat[128];
    size_t nl, pos, hl = 192u, i;

    /* Pattern lengths 1..50, plus >50 (51, 64, 100): first, middle, last, absent, near-miss */
    {
        static const size_t extra_lens[] = { 51u, 64u, 100u };
        size_t ti, total = 50u + (sizeof extra_lens / sizeof extra_lens[0]);
        for (ti = 0; ti < total; ti++) {
            nl = (ti < 50u) ? (ti + 1u) : extra_lens[ti - 50u];
            for (i = 0; i < nl; i++) pat[i] = (char)('a' + (i % 23u));

            /* Test positions: first (0), vector-boundary (15, 16, 31, 32, 33), last (hl - nl) */
            {
                size_t positions[7];
                size_t np = 0, pi;
                positions[np++] = 0u;
                positions[np++] = 15u;
                positions[np++] = 16u;
                positions[np++] = 31u;
                positions[np++] = 32u;
                positions[np++] = 33u;
                positions[np++] = hl - nl;

                for (pi = 0; pi < np; pi++) {
                    pos = positions[pi];
                    if (pos + nl > hl) continue;
                    memset(hay, 'Z', hl);
                    /* Plant a near-miss before pos (matching first and last byte) when possible */
                    if (pos >= nl + 2u && nl >= 2u) {
                        memcpy(hay + 1u, pat, nl);
                        hay[1u + (nl / 2u)] = '!';
                    }
                    memcpy(hay + pos, pat, nl);
                    CHECK(mstr_test_raw_find_(hay, hl, pat, nl) == pos);
                    CHECK(mstr_test_raw_find_(hay, hl, pat, nl) ==
                          mstr_test_raw_find_scalar_(hay, hl, pat, nl));
                }

                /* Absent pattern (even with matching endpoints) */
                memset(hay, 'Z', hl);
                if (nl >= 2u && hl >= nl + 10u) {
                    memcpy(hay + 5u, pat, nl);
                    hay[5u + (nl / 2u)] = '?';
                    memcpy(hay + hl - nl, pat, nl);
                    hay[hl - nl + (nl / 2u)] = '?';
                }
                CHECK(mstr_test_raw_find_(hay, hl, pat, nl) == MSTR_NPOS);
                CHECK(mstr_test_raw_find_(hay, hl, pat, nl) ==
                      mstr_test_raw_find_scalar_(hay, hl, pat, nl));
            }
        }
    }

    /* Unaligned offsets + exact-size heap buffer (no padding past hl) */
    for (i = 0; i < 16u; i++) {
        size_t exact_hl = 48u + i;
        char *exact = (char *)malloc(exact_hl);
        CHECK(exact != NULL);
        if (!exact) continue;
        memset(exact, 'x', exact_hl);
        memcpy(pat, "needle_123", 10u);
        memcpy(exact + exact_hl - 10u, pat, 10u);
        CHECK(mstr_test_raw_find_(exact, exact_hl, pat, 10u) == exact_hl - 10u);
        CHECK(mstr_test_raw_find_(exact, exact_hl, pat, 10u) ==
              mstr_test_raw_find_scalar_(exact, exact_hl, pat, 10u));
        free(exact);
    }

    /* Empty needle / needle longer than haystack */
    CHECK(mstr_test_raw_find_(hay, 10u, pat, 0u) == 0u);
    CHECK(mstr_test_raw_find_(hay, 5u, pat, 6u) == MSTR_NPOS);
}

static void test_raw_rfind_simd(void)
{
    char hay[320];
    char pat[128];
    size_t nl, pos, hl = 192u, i;

    /* Pattern lengths 1..50, plus >50 (51, 64, 100): first, middle, last, multi-match, absent, near-miss */
    {
        static const size_t extra_lens[] = { 51u, 64u, 100u };
        size_t ti, total = 50u + (sizeof extra_lens / sizeof extra_lens[0]);
        for (ti = 0; ti < total; ti++) {
            nl = (ti < 50u) ? (ti + 1u) : extra_lens[ti - 50u];
            for (i = 0; i < nl; i++) pat[i] = (char)('a' + (i % 23u));

            /* Test positions: first (0), vector-boundary (15, 16, 31, 32, 33), tail-boundaries, last (hl - nl) */
            {
                size_t positions[10];
                size_t np = 0, pi;
                positions[np++] = 0u;
                positions[np++] = 15u;
                positions[np++] = 16u;
                positions[np++] = 31u;
                positions[np++] = 32u;
                positions[np++] = 33u;
                if (hl >= nl + 33u) positions[np++] = hl - nl - 33u;
                if (hl >= nl + 32u) positions[np++] = hl - nl - 32u;
                if (hl >= nl + 16u) positions[np++] = hl - nl - 16u;
                positions[np++] = hl - nl;

                for (pi = 0; pi < np; pi++) {
                    pos = positions[pi];
                    if (pos + nl > hl) continue;
                    memset(hay, 'Z', hl);
                    /* Plant an earlier match before pos when possible to verify last-match semantics */
                    if (pos >= nl + 1u) {
                        memcpy(hay, pat, nl);
                    }
                    /* Plant a near-miss after pos (matching first and last byte) when possible */
                    if (pos + nl + nl + 1u <= hl && nl >= 3u) {
                        memcpy(hay + hl - nl, pat, nl);
                        hay[hl - nl + (nl / 2u)] = '!';
                    }
                    memcpy(hay + pos, pat, nl);
                    CHECK(mstr_test_raw_rfind_(hay, hl, pat, nl) == pos);
                    CHECK(mstr_test_raw_rfind_(hay, hl, pat, nl) ==
                          mstr_test_raw_rfind_scalar_(hay, hl, pat, nl));
                }

                /* Multiple matches within the same SIMD block */
                if (nl <= 10u) {
                    memset(hay, 'Z', hl);
                    memcpy(hay + 34u, pat, nl);
                    memcpy(hay + 34u + nl, pat, nl);
                    CHECK(mstr_test_raw_rfind_(hay, hl, pat, nl) == 34u + nl);
                    CHECK(mstr_test_raw_rfind_(hay, hl, pat, nl) ==
                          mstr_test_raw_rfind_scalar_(hay, hl, pat, nl));
                }

                /* Absent pattern (even with matching endpoints) */
                memset(hay, 'Z', hl);
                if (nl >= 3u && hl >= nl + 10u) {
                    memcpy(hay + 5u, pat, nl);
                    hay[5u + (nl / 2u)] = '?';
                    memcpy(hay + hl - nl, pat, nl);
                    hay[hl - nl + (nl / 2u)] = '?';
                }
                CHECK(mstr_test_raw_rfind_(hay, hl, pat, nl) == MSTR_NPOS);
                CHECK(mstr_test_raw_rfind_(hay, hl, pat, nl) ==
                      mstr_test_raw_rfind_scalar_(hay, hl, pat, nl));
            }
        }
    }

    /* Short inputs (0..25 bytes) and differential check against scalar */
    for (i = 0; i <= 25u; i++) {
        size_t nlen;
        memset(hay, 'a', i);
        if (i >= 3u) hay[1] = 'b';
        if (i >= 7u) hay[i - 2u] = 'b';
        for (nlen = 0; nlen <= 4u; nlen++) {
            const char *p = (nlen == 1u) ? "b" : (nlen == 2u) ? "ab" : (nlen == 3u) ? "aba" : "baab";
            CHECK(mstr_test_raw_rfind_(hay, i, p, nlen) ==
                  mstr_test_raw_rfind_scalar_(hay, i, p, nlen));
        }
    }

    /* Unaligned offsets + exact-size heap buffer (no padding past hl) */
    for (i = 0; i < 16u; i++) {
        size_t exact_hl = 48u + i;
        char *exact = (char *)malloc(exact_hl);
        CHECK(exact != NULL);
        if (!exact) continue;
        memset(exact, 'x', exact_hl);
        memcpy(pat, "needle_123", 10u);
        memcpy(exact, pat, 10u);
        CHECK(mstr_test_raw_rfind_(exact, exact_hl, pat, 10u) == 0u);
        CHECK(mstr_test_raw_rfind_(exact, exact_hl, pat, 10u) ==
              mstr_test_raw_rfind_scalar_(exact, exact_hl, pat, 10u));
        memcpy(exact + exact_hl - 10u, pat, 10u);
        CHECK(mstr_test_raw_rfind_(exact, exact_hl, pat, 10u) == exact_hl - 10u);
        CHECK(mstr_test_raw_rfind_(exact, exact_hl, pat, 10u) ==
              mstr_test_raw_rfind_scalar_(exact, exact_hl, pat, 10u));
        free(exact);
    }

    /* Empty input / empty needle / needle longer than haystack */
    CHECK(mstr_test_raw_rfind_("", 0u, "", 0u) == 0u);
    CHECK(mstr_test_raw_rfind_("", 0u, "a", 1u) == MSTR_NPOS);
    CHECK(mstr_test_raw_rfind_(hay, 10u, pat, 0u) == 10u);
    CHECK(mstr_test_raw_rfind_(hay, 5u, pat, 6u) == MSTR_NPOS);
}

static void test_trim_case_replace_1b_simd(void)
{
    static const mstr_ascii_case modes[3] = {
        MSTR_ASCII_KEEP, MSTR_ASCII_UPPER, MSTR_ASCII_LOWER
    };
    char buf[256];
    size_t len, off, mi, i;

    /* All 3 modes across lengths 0..160 and unaligned offsets */
    for (mi = 0; mi < 3u; mi++) {
        mstr_ascii_case mode = modes[mi];
        for (off = 0; off < 16u; off += 5u) {
            for (len = 0; len <= 160u; len++) {
                static const unsigned char pat[] = {
                    ' ', '\t', 'a', 'z', 'A', 'Z', 'm', 'M', '0', '_',
                    0x80u, 0xC3u, 0xA9u, 0xFFu
                };
                for (i = 0; i < len; i++) {
                    buf[off + i] = (char)pat[(i + off) % (sizeof pat)];
                }
                mstr_scope {
                    mstr s = mstr_from_n(buf + off, len);
                    mstr got = mstr_trim_case_replace_all(s, mode, mstr_from(" "), mstr_from("_"));
                    mstr ref = mstr_test_trim_case_replace_1b_scalar_(s, mode, mstr_from(" "), mstr_from("_"));
                    CHECK(mstr_eq(got, ref));

                    /* Transformation ordering: trim -> case -> replace */
                    got = mstr_trim_case_replace_all(s, mode, mstr_from("a"), mstr_from("!"));
                    ref = mstr_test_trim_case_replace_1b_scalar_(s, mode, mstr_from("a"), mstr_from("!"));
                    CHECK(mstr_eq(got, ref));

                    got = mstr_trim_case_replace_all(s, mode, mstr_from("A"), mstr_from("!"));
                    ref = mstr_test_trim_case_replace_1b_scalar_(s, mode, mstr_from("A"), mstr_from("!"));
                    CHECK(mstr_eq(got, ref));
                }
            }
        }
    }

    /* No-op input avoids allocation (returns view into original backing for >SSO) */
    mstr_scope {
        char noop_buf[80];
        mstr s, out;
        memset(noop_buf, 'A', sizeof noop_buf);
        s = mstr_from_n(noop_buf, sizeof noop_buf);
        out = mstr_trim_case_replace_all(s, MSTR_ASCII_UPPER, mstr_from(" "), mstr_from("_"));
        CHECK(mstr_eq(out, s));
        CHECK(mstr_ptr(&out) == mstr_ptr(&s));

        out = mstr_trim_case_replace_all(s, MSTR_ASCII_KEEP, mstr_from("A"), mstr_from("A"));
        CHECK(mstr_eq(out, s));
        CHECK(mstr_ptr(&out) == mstr_ptr(&s));
    }

    /* Overlapping input/output views (s, from, and to all slice the same backing mstr) */
    mstr_scope {
        mstr backing = mstr_from("   Hello_World_From_Overlapping_Views_1234567890   ");
        mstr s = mstr_slice(backing, 0u, mstr_len(backing));
        mstr from_view = mstr_slice(backing, 8u, 9u); /* "_" */
        mstr to_view = mstr_slice(backing, 0u, 1u);   /* " " */
        mstr got = mstr_trim_case_replace_all(s, MSTR_ASCII_UPPER, from_view, to_view);
        mstr ref = mstr_test_trim_case_replace_1b_scalar_(s, MSTR_ASCII_UPPER, from_view, to_view);
        CHECK(mstr_eq(got, ref));
        CHECK(mstr_eq(got, mstr_from("HELLO WORLD FROM OVERLAPPING VIEWS 1234567890")));
    }
}

static void test_replace_byte_simd(void)
{
    char src[256], got[256], exp[256];
    size_t len, off, i;

    /* Differential tests across lengths 0..160 and unaligned offsets 0..31 */
    for (off = 0; off < 32u; off += 7u) {
        for (len = 0; len <= 160u; len++) {
            /* 1. No-match input */
            memset(src + off, 'a', len);
            memset(got, 0x5Au, sizeof got);
            memset(exp, 0x5Au, sizeof exp);
            mstr_test_simd_replace_byte_(src + off, got, len, ',', ';');
            mstr_test_replace_byte_scalar_(src + off, exp, len, ',', ';');
            CHECK(len == 0 || memcmp(got, exp, len) == 0);

            /* 2. One match (at start, middle, end) */
            if (len > 0) {
                size_t positions[3];
                size_t pi;
                positions[0] = 0u;
                positions[1] = len / 2u;
                positions[2] = len - 1u;
                for (pi = 0; pi < 3u; pi++) {
                    memset(src + off, 'x', len);
                    src[off + positions[pi]] = ',';
                    mstr_test_simd_replace_byte_(src + off, got, len, ',', ';');
                    mstr_test_replace_byte_scalar_(src + off, exp, len, ',', ';');
                    CHECK(memcmp(got, exp, len) == 0);
                }
            }

            /* 3. Many matches (every 2nd byte, and all bytes matching) */
            for (i = 0; i < len; i++) {
                src[off + i] = (i & 1u) ? ',' : (char)('A' + (i % 26u));
            }
            mstr_test_simd_replace_byte_(src + off, got, len, ',', ';');
            mstr_test_replace_byte_scalar_(src + off, exp, len, ',', ';');
            CHECK(len == 0 || memcmp(got, exp, len) == 0);

            memset(src + off, ',', len);
            mstr_test_simd_replace_byte_(src + off, got, len, ',', ';');
            mstr_test_replace_byte_scalar_(src + off, exp, len, ',', ';');
            CHECK(len == 0 || memcmp(got, exp, len) == 0);
        }
    }

    /* Exact-size unpadded heap buffers + public mstr_replace_all API (no-match, 1 match, many matches, f==t) */
    for (len = 0; len <= 96u; len += 15u) {
        char *exact = len ? (char *)malloc(len) : NULL;
        char *out = len ? (char *)malloc(len) : NULL;
        if (len && (!exact || !out)) { free(exact); free(out); continue; }
        if (len) {
            memset(exact, 'b', len);
            mstr_test_simd_replace_byte_(exact, out, len, 'a', 'z');
            CHECK(memcmp(exact, out, len) == 0);
            if (len >= 10u) {
                exact[0] = 'a';
                exact[len / 2u] = 'a';
                exact[len - 1u] = 'a';
                mstr_test_simd_replace_byte_(exact, out, len, 'a', 'z');
                mstr_test_replace_byte_scalar_(exact, exp, len, 'a', 'z');
                CHECK(memcmp(out, exp, len) == 0);
            }
        }
        free(exact);
        free(out);
    }

    mstr_scope {
        mstr none = mstr_from("abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ");
        mstr one = mstr_from("abcdefghijklmnopqrstuvwxyz,0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ");
        mstr many = mstr_from("a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p,q,r,s,t,u,v,w,x,y,z,0,1,2,3,4,5,6");
        mstr r_none = mstr_replace_all(none, mstr_from(","), mstr_from(";"));
        mstr r_same = mstr_replace_all(many, mstr_from(","), mstr_from(","));
        mstr r_one = mstr_replace_all(one, mstr_from(","), mstr_from(";"));
        mstr r_many = mstr_replace_all(many, mstr_from(","), mstr_from(";"));
        CHECK(mstr_eq(r_none, none));
        CHECK(mstr_ptr(&r_none) == mstr_ptr(&none));
        CHECK(mstr_eq(r_same, many));
        CHECK(mstr_ptr(&r_same) == mstr_ptr(&many));
        CHECK(mstr_eq(r_one, mstr_from("abcdefghijklmnopqrstuvwxyz;0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ")));
        CHECK(mstr_test_count_byte_scalar_(mstr_ptr(&r_many), mstr_len(r_many), ',') == 0u);
        CHECK(mstr_test_count_byte_scalar_(mstr_ptr(&r_many), mstr_len(r_many), ';') == 32u);
    }
}

static unsigned char ref_case_char_(unsigned char c, mstr_ascii_case mode)
{
    if (mode == MSTR_ASCII_UPPER && c >= 'a' && c <= 'z') return (unsigned char)(c - 32u);
    if (mode == MSTR_ASCII_LOWER && c >= 'A' && c <= 'Z') return (unsigned char)(c + 32u);
    return c;
}

static int ref_is_ws_(unsigned char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r');
}

static void check_trim_case_replace_ref_(mstr s, mstr_ascii_case mode, mstr from, mstr to)
{
    const char *sp = mstr_ptr(&s), *fp = mstr_ptr(&from), *tp = mstr_ptr(&to);
    size_t sl = mstr_len(s), fl = mstr_len(from), tl = mstr_len(to);
    size_t b = 0, e = sl, n, i, o = 0;
    char *cased, *ref;
    mstr got;

    while (b < e && ref_is_ws_((unsigned char)sp[b])) b++;
    while (e > b && ref_is_ws_((unsigned char)sp[e - 1u])) e--;
    n = e - b;

    cased = (char *)malloc(n + 1u);
    ref = (char *)malloc(n * (tl > 1u ? tl : 1u) + 1u);
    CHECK(cased != NULL && ref != NULL);
    for (i = 0; i < n; i++) cased[i] = (char)ref_case_char_((unsigned char)sp[b + i], mode);
    for (i = 0; i < n;) {
        if (fl > 0u && i + fl <= n && memcmp(cased + i, fp, fl) == 0) {
            if (tl > 0u) { memcpy(ref + o, tp, tl); o += tl; }
            i += fl;
        } else {
            ref[o++] = cased[i++];
        }
    }
    got = mstr_trim_case_replace_all(s, mode, from, to);
    CHECK(mstr_len(got) == o);
    CHECK(o == 0u || memcmp(mstr_ptr(&got), ref, o) == 0);
    free(cased);
    free(ref);
}

static void check_len_ops_(const char *buf, size_t len)
{
    mstr_scope {
        mstr s = mstr_from_n(buf, len);
        mstr f1 = mstr_from(","), t1 = mstr_from(";");
        mstr f3 = mstr_from("AB,"), t5 = mstr_from("xy123"), t0 = mstr_empty();
        size_t b = 0, e = len, i;

        while (b < e && ref_is_ws_((unsigned char)buf[b])) b++;
        while (e > b && ref_is_ws_((unsigned char)buf[e - 1u])) e--;
        mstr tr = mstr_trim(s);
        CHECK(mstr_len(tr) == e - b);
        CHECK(e == b || memcmp(mstr_ptr(&tr), buf + b, e - b) == 0);

        mstr up = mstr_upper(s);
        CHECK(mstr_len(up) == len);
        for (i = 0; i < len; i++) {
            CHECK((unsigned char)mstr_ptr(&up)[i] == ref_case_char_((unsigned char)buf[i], MSTR_ASCII_UPPER));
        }

        check_trim_case_replace_ref_(s, MSTR_ASCII_UPPER, f1, t1);
        check_trim_case_replace_ref_(s, MSTR_ASCII_LOWER, f3, t5);
        check_trim_case_replace_ref_(s, MSTR_ASCII_KEEP, f3, t0);
    }
}

static void test_boundary_sweeps_0_25_and_15_66(void)
{
    char buf[128];
    size_t len, i;

    for (len = 0u; len <= 25u; len++) {
        for (i = 0; i < len; i++) {
            if (i == 0 || i + 1u == len) buf[i] = ' ';
            else if (i % 5u == 0u) buf[i] = ',';
            else buf[i] = (i & 1u) ? 'a' : 'B';
        }
        check_len_ops_(buf, len);
    }

    for (len = 15u; len <= 66u; len++) {
        for (i = 0; i < len; i++) {
            if (i < 2u || i + 2u >= len) buf[i] = '\t';
            else if (i % 7u == 0u) buf[i] = ',';
            else buf[i] = (i % 3u == 0u) ? 'A' : 'b';
        }
        check_len_ops_(buf, len);
    }
}

static void test_large_boundaries_16k_32k_64k(void)
{
    static const size_t bases[3] = {16384u, 32768u, 65536u};
    static const int deltas[9] = {-65, -33, -17, -1, 0, 1, 17, 33, 65};
    size_t bi, di;

    for (bi = 0; bi < 3u; bi++) {
        for (di = 0; di < 9u; di++) {
            size_t len = (size_t)((ptrdiff_t)bases[bi] + deltas[di]);
            char *buf = (char *)malloc(len);
            size_t i;
            CHECK(buf != NULL);
            for (i = 0; i < len; i++) {
                if (i < 19u || i >= len - 19u) buf[i] = ' ';
                else if (i % 29u == 0u) buf[i] = ',';
                else buf[i] = (i & 1u) ? 'a' : 'B';
            }
            check_len_ops_(buf, len);
            mstr_scope {
                mstr s = mstr_from_n(buf, len);
                CHECK(mstr_u8_valid(s) == 1);
                CHECK(mstr_u8_count(s) == len);
            }
            free(buf);
        }
    }
}

static void test_multibyte_replace_and_overlap_tile_boundaries(void)
{
    static const size_t cuts[6] = {16u, 32u, 64u, 16384u, 32768u, 65536u};
    size_t ci;

    for (ci = 0; ci < 6u; ci++) {
        size_t cut = cuts[ci];
        size_t len = cut + 96u;
        char *buf = (char *)malloc(len);
        size_t i;
        CHECK(buf != NULL);
        for (i = 0; i < len; i++) buf[i] = (char)('a' + (i % 13u));

        /* Place multi-byte patterns straddling cut - 2..cut + 2 */
        if (cut >= 4u) memcpy(buf + cut - 2u, "WXYZ", 4u);
        if (cut >= 32u) memcpy(buf + cut - 3u, "WXYZW", 5u);
        memcpy(buf + 1u, "WXYZ", 4u);
        memcpy(buf + len - 6u, "WXYZ", 4u);

        mstr_scope {
            mstr base = mstr_from_n(buf, len);
            mstr s_sub = mstr_slice(base, 0u, len);
            /* Overlapping s, from, and to views into the same base mstr */
            mstr from_ov = mstr_slice(base, 1u, 5u);      /* "WXYZ" (fl == 4 > 1) */
            mstr to_ov = mstr_slice(base, 2u, 7u);        /* "XYZ.." (tl == 5 != fl) */
            mstr to_eq = mstr_slice(base, cut - 2u, cut + 2u); /* tl == 4 == fl */
            mstr to_short = mstr_slice(base, 1u, 3u);     /* tl == 2 < fl */

            check_trim_case_replace_ref_(s_sub, MSTR_ASCII_KEEP, from_ov, to_ov);
            check_trim_case_replace_ref_(s_sub, MSTR_ASCII_UPPER, from_ov, to_eq);
            check_trim_case_replace_ref_(s_sub, MSTR_ASCII_LOWER, from_ov, to_short);
            check_trim_case_replace_ref_(s_sub, MSTR_ASCII_KEEP, from_ov, mstr_empty());

            /* Also verify mstr_replace_all with overlapping views and fl > 1 */
            mstr r1 = mstr_replace_all(s_sub, from_ov, to_ov);
            mstr r2 = mstr_trim_case_replace_all(s_sub, MSTR_ASCII_KEEP, from_ov, to_ov);
            CHECK(mstr_eq(r1, r2));
        }
        free(buf);
    }
}

static int ref_u8_valid_bytes_(const unsigned char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned c = s[i];
        if (c <= 0x7Fu) { i++; continue; }
        if (c >= 0xC2u && c <= 0xDFu) { if (i + 1u < n && (s[i + 1u] & 0xC0u) == 0x80u) { i += 2u; continue; } return 0; }
        if (c == 0xE0u) { if (i + 2u < n && s[i + 1u] >= 0xA0u && s[i + 1u] <= 0xBFu && (s[i + 2u] & 0xC0u) == 0x80u) { i += 3u; continue; } return 0; }
        if ((c >= 0xE1u && c <= 0xECu) || c == 0xEEu || c == 0xEFu) { if (i + 2u < n && (s[i + 1u] & 0xC0u) == 0x80u && (s[i + 2u] & 0xC0u) == 0x80u) { i += 3u; continue; } return 0; }
        if (c == 0xEDu) { if (i + 2u < n && s[i + 1u] >= 0x80u && s[i + 1u] <= 0x9Fu && (s[i + 2u] & 0xC0u) == 0x80u) { i += 3u; continue; } return 0; }
        if (c == 0xF0u) { if (i + 3u < n && s[i + 1u] >= 0x90u && s[i + 1u] <= 0xBFu && (s[i + 2u] & 0xC0u) == 0x80u && (s[i + 3u] & 0xC0u) == 0x80u) { i += 4u; continue; } return 0; }
        if (c >= 0xF1u && c <= 0xF3u) { if (i + 3u < n && (s[i + 1u] & 0xC0u) == 0x80u && (s[i + 2u] & 0xC0u) == 0x80u && (s[i + 3u] & 0xC0u) == 0x80u) { i += 4u; continue; } return 0; }
        if (c == 0xF4u) { if (i + 3u < n && s[i + 1u] >= 0x80u && s[i + 1u] <= 0x8Fu && (s[i + 2u] & 0xC0u) == 0x80u && (s[i + 3u] & 0xC0u) == 0x80u) { i += 4u; continue; } return 0; }
        return 0;
    }
    return 1;
}

static void test_utf8_crossing_block_boundaries(void)
{
    static const size_t cuts[6] = {16u, 32u, 64u, 16384u, 32768u, 65536u};
    static const char *seqs[3] = {"\xC3\xA9", "\xE2\x82\xAC", "\xF0\x9F\x9A\x80"};
    static const size_t slens[3] = {2u, 3u, 4u};
    size_t ci, si, off;

    for (ci = 0; ci < 6u; ci++) {
        size_t cut = cuts[ci];
        size_t len = cut + 64u;
        char *buf = (char *)malloc(len);
        CHECK(buf != NULL);

        for (si = 0; si < 3u; si++) {
            size_t sl = slens[si];
            for (off = 1u; off < sl; off++) {
                memset(buf, 'a', len);
                memcpy(buf + cut - off, seqs[si], sl);
                mstr_scope {
                    mstr s = mstr_from_n(buf, len);
                    size_t expected_units = len - sl + 1u;
                    CHECK(mstr_u8_valid(s) == 1);
                    CHECK(mstr_u8_count(s) == expected_units);
                    mstr slc = mstr_u8_slice(s, cut - off, cut - off + 1u);
                    CHECK(mstr_len(slc) == sl && memcmp(mstr_ptr(&slc), seqs[si], sl) == 0);
                }

                /* Also corrupt one continuation byte across the boundary -> invalid */
                buf[cut] = 'Z';
                mstr_scope {
                    mstr s = mstr_from_n(buf, len);
                    CHECK(mstr_u8_valid(s) == ref_u8_valid_bytes_((const unsigned char *)buf, len));
                    CHECK(mstr_u8_valid(s) == 0);
                }
            }
        }
        free(buf);
    }
}

static void test_split_annotations_tiling_boundaries(void)
{
    static const size_t tiles[3] = { 16384u, 32768u, 65536u };
    size_t ti;

    for (ti = 0u; ti < 3u; ti++) {
        size_t tile = tiles[ti];
        size_t total = tile * 2u + 512u;
        char *buf = (char *)malloc(total);
        CHECK(buf != NULL);
        if (!buf) continue;

        /* 1. Leading whitespace & pending trailing whitespace across tile boundaries */
        {
            static const char ws[6] = { ' ', '\t', '\n', '\r', '\v', '\f' };
            size_t i;
            for (i = 0u; i < tile + 128u; i++) buf[i] = ws[i % 6u];
            memcpy(buf + tile + 128u, "CORE_ab", 7u);
            for (i = tile + 135u; i < total; i++) buf[i] = ws[i % 6u];
            mstr_scope {
                mstr s = mstr_from_n(buf, total);
                mstr froms[2] = { S("ab"), S("CORE") };
                mstr tos[2]   = { S("XY"), S("HEAD") };
                int alls[2]   = { 1, 1 };
                mstr r = mstr_test_pipe_repl_tiled_(s, froms, tos, alls, 2u, 1, 1, tile);
                CHECK(mstr_eq(r, S("HEAD_XY")));
            }

            /* Internal whitespace spanning a tile boundary must be preserved, not trimmed */
            memset(buf, 'a', total);
            for (i = tile - 16u; i < tile + 16u; i++) buf[i] = ws[i % 6u];
            buf[0] = ' ';
            buf[total - 1u] = '\t';
            mstr_scope {
                mstr s = mstr_from_n(buf, total);
                mstr froms[2] = { S("aa"), S("b") };
                mstr tos[2]   = { S("b"), S("B") };
                int alls[2]   = { 1, 1 };
                mstr exp = mstr_trim(mstr_replace_all(mstr_replace_all(s, S("aa"), S("b")), S("b"), S("B")));
                mstr got = mstr_test_pipe_repl_tiled_(s, froms, tos, alls, 2u, 1, 1, tile);
                CHECK(mstr_eq(got, exp));
            }
        }

        /* 2. Partial replacement suffixes & multi-byte patterns crossing tile boundaries */
        {
            static const size_t pat_lens[3] = { 5u, 17u, 64u };
            size_t pi;
            for (pi = 0u; pi < 3u; pi++) {
                size_t fl = pat_lens[pi];
                size_t off;
                char *pat = (char *)malloc(fl);
                CHECK(pat != NULL);
                if (!pat) continue;
                for (off = 0u; off < fl; off++) pat[off] = (char)('A' + (off % 23u));
                for (off = 1u; off < fl; off += (fl > 16u ? 15u : 1u)) {
                    memset(buf, 'z', total);
                    memcpy(buf + tile - off, pat, fl);
                    mstr_scope {
                        mstr s = mstr_from_n(buf, total);
                        mstr p0 = mstr_from_n(pat, fl);
                        mstr froms[2] = { p0, S("z[HIT]z") };
                        mstr tos[2]   = { S("[HIT]"), S("!") };
                        int alls[2]   = { 1, 1 };
                        mstr exp = mstr_replace_all(mstr_replace_all(s, p0, S("[HIT]")), S("z[HIT]z"), S("!"));
                        mstr got = mstr_test_pipe_repl_tiled_(s, froms, tos, alls, 2u, 0, 0, tile);
                        CHECK(mstr_eq(got, exp));
                    }
                }
                free(pat);
            }
        }

        /* 3. First-match state (all == 0) preserved across tile boundaries */
        {
            mstr_scope {
                mstr froms[2] = { S("NEEDLE"), S("z") };
                mstr tos[2]   = { S("FOUND"), S("z") };
                int alls[2]   = { 0, 1 };
                /* Case A: match before boundary, second match straddling boundary must be ignored */
                memset(buf, 'z', total);
                memcpy(buf + 100u, "NEEDLE", 6u);
                memcpy(buf + tile - 3u, "NEEDLE", 6u);
                memcpy(buf + tile + 100u, "NEEDLE", 6u);
                mstr sA = mstr_from_n(buf, total);
                mstr expA = mstr_replace(sA, S("NEEDLE"), S("FOUND"));
                mstr gotA = mstr_test_pipe_repl_tiled_(sA, froms, tos, alls, 2u, 0, 0, tile);
                CHECK(mstr_eq(gotA, expA));

                /* Case B: first match straddles boundary, third match in next tile must be ignored */
                memset(buf, 'z', total);
                memcpy(buf + tile - 2u, "NEEDLE", 6u);
                memcpy(buf + tile + 200u, "NEEDLE", 6u);
                mstr sB = mstr_from_n(buf, total);
                mstr expB = mstr_replace(sB, S("NEEDLE"), S("FOUND"));
                mstr gotB = mstr_test_pipe_repl_tiled_(sB, froms, tos, alls, 2u, 0, 0, tile);
                CHECK(mstr_eq(gotB, expB));
            }
        }

        /* 4. UTF-8 up to 3 trailing bytes preserved across tile boundaries */
        {
            static const char *seqs[3] = { "\xC3\xA9", "\xE2\x82\xAC", "\xF0\x9F\x98\x80" };
            static const size_t slens[3] = { 2u, 3u, 4u };
            size_t si, off;
            for (si = 0u; si < 3u; si++) {
                size_t sl = slens[si];
                for (off = 1u; off < sl; off++) {
                    int tv = 0, rv = 0;
                    size_t tc = 0u, rc = 0u;
                    memset(buf, 'a', total);
                    memcpy(buf + tile - off, seqs[si], sl);
                    mstr_test_u8_tiled_(buf, total, tile, &tv, &tc);
                    rv = mstr_test_u8_valid_scalar_(buf, total);
                    rc = mstr_test_u8_count_scalar_(buf, total);
                    CHECK(tv == rv && tv == 1);
                    CHECK(tc == rc && tc == total - sl + 1u);

                    /* Ill-formed continuation byte across tile boundary */
                    buf[tile] = 'X';
                    mstr_test_u8_tiled_(buf, total, tile, &tv, &tc);
                    rv = mstr_test_u8_valid_scalar_(buf, total);
                    rc = mstr_test_u8_count_scalar_(buf, total);
                    CHECK(tv == rv && tv == 0);
                    CHECK(tc == rc);
                }
            }
        }

        free(buf);
    }
}

static void test_cset_simd(void)
{
    unsigned char all256[256];
    size_t i;
    for (i = 0u; i < 256u; i++) all256[i] = (unsigned char)i;

    /* 1. Mode selection: empty(0), single(1), LUT1(2), LUT2(3), BMP(4) */
    CHECK(mstr_test_cset_mode_(S("")) == 0);
    CHECK(mstr_test_cset_mode_(S("aaa")) == 1);
    CHECK(mstr_test_cset_mode_(S("<>\"'&")) == 2);       /* HTML delims: distinct low nibbles -> LUT1 */
    CHECK(mstr_test_cset_mode_(S("{}[]:,\"\\")) == 3);   /* JSON delims: colliding low nibbles, <=8 -> LUT2 */
    CHECK(mstr_test_cset_mode_(S("abcdefghijkA")) == 4); /* >8 with collision ('a'/'A') -> BMP */

    /* 2. Empty character sets */
    mstr_scope {
        size_t n = 0u;
        mstr s = S("hello, world!");
        mstr *parts = mstr_split_any(s, S(""), &n);
        CHECK(mstr_find_any(s, S("")) == MSTR_NPOS);
        CHECK(mstr_find_any(S(""), S("abc")) == MSTR_NPOS);
        CHECK(mstr_eq(mstr_trim_chars(s, S("")), s));
        CHECK(n == 1u && mstr_eq(parts[0], s));
    }

    /* 3. Duplicate delimiters */
    mstr_scope {
        size_t n = 0u;
        mstr s = S("..--..core--..--");
        mstr *parts = mstr_split_any(S("a,,;;b,;c"), S(",,,,;;;;"), &n);
        CHECK(n == 7u);
        CHECK(mstr_eq(parts[0], S("a")) && mstr_eq(parts[1], S("")) &&
              mstr_eq(parts[2], S("")) && mstr_eq(parts[3], S("")) &&
              mstr_eq(parts[4], S("b")) && mstr_eq(parts[5], S("")) &&
              mstr_eq(parts[6], S("c")));
        CHECK(mstr_eq(mstr_trim_chars(s, S(".-.-.-")), S("core")));
        CHECK(mstr_find_any(S("abcdefg"), S("eeeee")) == 4u);
    }

    /* 4. All 256 byte values against LUT1 (HTML), LUT2 (JSON), NUL-containing, and full 256B set */
    mstr_scope {
        mstr sets[5];
        size_t si;
        sets[0] = S("<>\"'&");            /* LUT1 */
        sets[1] = S("{}[]:,\"\\");        /* LUT2 */
        sets[2] = mstr_from_n("\x00\x01\x80\xFF", 4u); /* LUT1 with NUL and high bytes */
        sets[3] = mstr_from_n("\x00\x10\x20\x30", 4u); /* LUT2 with NUL (all low nibble 0) */
        sets[4] = mstr_from_n((const char *)all256, 256u); /* BMP (all 256 bytes) */

        for (si = 0u; si < 5u; si++) {
            mstr cs = sets[si];
            size_t off;
            /* Check every single byte 0..255 in a 130-byte buffer at multiple offsets */
            for (off = 0u; off < 16u; off++) {
                char buf[280];
                size_t pos;
                /* First test a 256-byte buffer containing all 256 byte values */
                memcpy(buf, all256, 256u);
                mstr hay_all = mstr_from_n(buf, 256u);
                CHECK(mstr_find_any(hay_all, cs) == mstr_test_find_any_scalar_(hay_all, cs));
                CHECK(mstr_eq(mstr_trim_chars(hay_all, cs), mstr_test_trim_chars_scalar_(hay_all, cs)));

                /* Test unpadded view slice across every byte value 0..255 */
                for (pos = 0u; pos < 256u; pos += 17u) {
                    mstr single = mstr_from_n((const char *)&all256[pos], 1u);
                    memset(buf, (char)all256[pos], 96u);
                    mstr rep = mstr_from_n(buf + off, 64u);
                    CHECK(mstr_find_any(rep, cs) == mstr_test_find_any_scalar_(rep, cs));
                    CHECK(mstr_eq(mstr_trim_chars(rep, cs), mstr_test_trim_chars_scalar_(rep, cs)));
                    CHECK(mstr_find_any(single, cs) == mstr_test_find_any_scalar_(single, cs));
                }
            }

            /* Differential split_any vs scalar reference */
            {
                char sbuf[160];
                size_t ntok = 0u, idx = 0u;
                mstr *toks;
                mstr s;
                for (i = 0u; i < sizeof sbuf; i++) sbuf[i] = (char)all256[(i * 7u) & 0xFFu];
                s = mstr_from_n(sbuf, sizeof sbuf);
                toks = mstr_split_any(s, cs, &ntok);
                for (i = 0u; i < ntok; i++) {
                    size_t tl = mstr_len(toks[i]);
                    if (tl > 0u) CHECK(mstr_find_any(toks[i], cs) == MSTR_NPOS);
                    CHECK(memcmp(mstr_ptr(&toks[i]), sbuf + idx, tl) == 0);
                    idx += tl + 1u;
                }
                CHECK(idx == sizeof sbuf + 1u);
            }
        }
    }
}

static void test_csv_and_quoted(void)
{
    /* 1. SWAR odd-backslash run detection & prefix-XOR (and PCLMULQDQ equivalence) */
    {
        uint64_t pats[6] = {
            0u, ~UINT64_C(0), UINT64_C(0x8000000000000001),
            UINT64_C(0xC000000000000003), UINT64_C(0x5555555555555555),
            UINT64_C(0x0123456789ABCDEF)
        };
        size_t pi;
        for (pi = 0u; pi < 6u; pi++) {
            uint64_t prev_sw = 0u, prev_ref = 0u;
            unsigned bit;
            uint64_t ref_esc = 0u;
            for (bit = 0u; bit < 64u; bit++) {
                if (prev_ref) {
                    ref_esc |= (UINT64_C(1) << bit);
                    prev_ref = 0u;
                } else {
                    prev_ref = (pats[pi] >> bit) & 1u;
                }
            }
            CHECK(mstr_test_odd_backslash64_(pats[pi], &prev_sw) == ref_esc);
            CHECK(prev_sw == prev_ref);
            CHECK(mstr_test_prefix_xor64_(pats[pi]) == mstr_test_prefix_xor64_swar_(pats[pi]));
        }
    }

    /* 2. mstr_csv_each: escaped quotes, empty fields, embedded delims, multiline, malformed */
    mstr_scope {
        size_t n = 0u;
        mstr toks[16];
        size_t before;
        mstr s = S("a,,\"b,c\",\"d\"\"e\",\"l1\nl2\",");
        before = mstr_debug_arena_used_();
        mstr_csv_each(tok, s) {
            CHECK(n < 16u);
            toks[n++] = tok;
        }
        CHECK(mstr_debug_arena_used_() == before); /* zero-allocation iterator */
        CHECK(n == 6u);
        CHECK(mstr_eq(toks[0], S("a")));
        CHECK(mstr_eq(toks[1], S("")));
        CHECK(mstr_eq(toks[2], S("\"b,c\"")));
        CHECK(mstr_eq(toks[3], S("\"d\"\"e\"")));
        CHECK(mstr_eq(toks[4], S("\"l1\nl2\"")));
        CHECK(mstr_eq(toks[5], S("")));

        /* Unescape only when requested */
        before = mstr_debug_arena_used_();
        CHECK(mstr_eq(mstr_unescape(toks[0], '"', '"'), S("a")));
        CHECK(mstr_eq(mstr_unescape(toks[2], '"', '"'), S("b,c")));
        CHECK(mstr_eq(mstr_unescape(toks[4], '"', '"'), S("l1\nl2")));
        CHECK(mstr_debug_arena_used_() == before); /* no internal escapes -> 0 alloc */
        CHECK(mstr_eq(mstr_unescape(toks[3], '"', '"'), S("d\"e")));
    }

    /* Empty input & empty quoted field & break early */
    mstr_scope {
        size_t n = 0u;
        mstr last = S("");
        mstr_csv_each(tok, S("")) { last = tok; n++; }
        CHECK(n == 1u && mstr_is_empty(last));

        n = 0u;
        mstr_csv_each(tok, S("\"\",x")) {
            if (n == 0u) CHECK(mstr_eq(mstr_unescape(tok, '"', '"'), S("")));
            n++;
        }
        CHECK(n == 2u);

        n = 0u;
        mstr_csv_each(tok, S("a,b,c")) {
            (void)tok;
            n++;
            if (n == 2u) break;
        }
        CHECK(n == 2u);
    }

    /* Malformed CSV input: unclosed quote, stray quote, lone quote */
    mstr_scope {
        size_t n = 0u;
        mstr *a = mstr_split_quoted(S("\"unclosed,still,one"), ',', '"', '"', &n);
        CHECK(n == 1u && mstr_eq(a[0], S("\"unclosed,still,one")));
        CHECK(mstr_eq(mstr_unescape(a[0], '"', '"'), S("\"unclosed,still,one")));

        mstr *b = mstr_split_quoted(S("a\"b,c\"d,e"), ',', '"', '"', &n);
        CHECK(n == 2u && mstr_eq(b[0], S("a\"b,c\"d")) && mstr_eq(b[1], S("e")));

        mstr *c = mstr_split_quoted(S("\""), ',', '"', '"', &n);
        CHECK(n == 1u && mstr_eq(c[0], S("\"")));
        CHECK(mstr_eq(mstr_unescape(c[0], '"', '"'), S("\"")));
    }

    /* 3. Backslash-escaped quoted splitting across 64-byte block boundaries */
    mstr_scope {
        /* Place \\\" (escaped backslash + escaped quote) and \\" (escaped backslash + closing quote) across byte 64 */
        char buf[160];
        size_t n = 0u;
        mstr *parts;
        memset(buf, 'x', sizeof buf);
        buf[0] = '"';
        buf[62] = '\\'; buf[63] = '\\'; buf[64] = '\\'; buf[65] = '"'; /* escaped \ + escaped " across 64B! */
        buf[66] = ','; /* still inside quotes! */
        buf[67] = '\\'; buf[68] = '\\'; buf[69] = '"'; /* escaped \ + CLOSING " */
        buf[70] = ','; /* real delimiter outside quotes! */
        buf[71] = 'y';
        parts = mstr_split_quoted(mstr_from_n(buf, 72u), ',', '"', '\\', &n);
        CHECK(n == 2u);
        CHECK(mstr_len(parts[0]) == 70u);
        CHECK(mstr_eq(parts[1], S("y")));

        /* Unescape JSON-style escapes */
        CHECK(mstr_eq(mstr_unescape(S("\"a\\\"b\\\\c\\n\\t\""), '"', '\\'), S("a\"b\\c\n\t")));
        /* Trailing backslash in malformed input */
        CHECK(mstr_eq(mstr_unescape(S("\"abc\\"), '"', '\\'), S("\"abc\\")));
    }
}

static void test_delim_index(void)
{
    /* 1. Empty input, empty delimiter, and no-match: 0 arena bytes */
    mstr_scope {
        size_t before = mstr_debug_arena_used_();
        mstr_delim_index idx1 = mstr_delim_index_build(S(""), S(","));
        mstr_delim_index idx2 = mstr_delim_index_build(S("hello"), S(""));
        mstr_delim_index idx3 = mstr_delim_index_build(S("hello world"), S(","));
        CHECK(mstr_delim_index_count(&idx1) == 1u && mstr_is_empty(mstr_delim_index_at(&idx1, 0u)));
        CHECK(mstr_delim_index_count(&idx2) == 1u && mstr_eq(mstr_delim_index_at(&idx2, 0u), S("hello")));
        CHECK(mstr_delim_index_count(&idx3) == 1u && mstr_eq(mstr_delim_index_at(&idx3, 0u), S("hello world")));
        CHECK(mstr_debug_arena_used_() == before);
    }

    /* 2. Large token counts (50,000 tokens): exact match with mstr_split and 0-alloc lookups */
    mstr_scope {
        mstr big_csv = mstr_repeat(S("a,bb,ccc,dddd,"), 12500u); /* 50,000 delimiters -> 50,001 tokens */
        size_t before = mstr_debug_arena_used_();
        mstr_delim_index idx = mstr_delim_index_build(big_csv, S(","));
        size_t idx_bytes = mstr_debug_arena_used_() - before;
        size_t after_build = mstr_debug_arena_used_();
        CHECK(idx.wide == 0);
        CHECK(mstr_delim_index_count(&idx) == 50001u);
        CHECK(idx_bytes <= 50000u * sizeof(uint32_t) + 16u);
        CHECK(mstr_eq(mstr_delim_index_at(&idx, 0u), S("a")));
        CHECK(mstr_eq(mstr_delim_index_at(&idx, 1u), S("bb")));
        CHECK(mstr_eq(mstr_delim_index_at(&idx, 2u), S("ccc")));
        CHECK(mstr_eq(mstr_delim_index_at(&idx, 3u), S("dddd")));
        CHECK(mstr_eq(mstr_delim_index_at(&idx, 49999u), S("dddd")));
        CHECK(mstr_is_empty(mstr_delim_index_at(&idx, 50000u)));
        CHECK(mstr_debug_arena_used_() == after_build); /* lookups do not allocate */
    }

    /* 3. Offset boundaries: uint32_t (len <= limit) vs size_t fallback (len > limit), multi-byte delim */
    mstr_scope {
        mstr s64 = mstr_repeat(S("ab::cd::"), 8u); /* 64 bytes */
        mstr s65 = mstr_cat(s64, S("Z"));         /* 65 bytes */
        mstr_delim_index idx_u32 = mstr_test_delim_index_build_limit_(s64, S("::"), 64u);
        mstr_delim_index idx_sz  = mstr_test_delim_index_build_limit_(s65, S("::"), 64u);
        size_t k;
        CHECK(idx_u32.wide == 0 && mstr_delim_index_count(&idx_u32) == 17u);
        CHECK(idx_sz.wide == 1 && mstr_delim_index_count(&idx_sz) == 17u);
        for (k = 0u; k < 16u; k++) {
            mstr exp = (k & 1u) ? S("cd") : S("ab");
            CHECK(mstr_eq(mstr_delim_index_at(&idx_u32, k), exp));
            CHECK(mstr_eq(mstr_delim_index_at(&idx_sz, k), exp));
        }
        CHECK(mstr_is_empty(mstr_delim_index_at(&idx_u32, 16u)));
        CHECK(mstr_eq(mstr_delim_index_at(&idx_sz, 16u), S("Z")));
    }
}

static mstr ref_u8_sanitize_(mstr s)
{
    const char *p = mstr_ptr(&s);
    size_t n = mstr_len(s), pos = 0u, adv, out_len = 0u, out_pos = 0u;
    int ok;
    while (pos < n) {
        (void)mstr_u8_decode(p + pos, n - pos, &adv, &ok);
        out_len += ok ? adv : 3u;
        pos += adv;
    }
    char *buf = (char *)malloc(out_len ? out_len : 1u);
    pos = 0u;
    while (pos < n) {
        (void)mstr_u8_decode(p + pos, n - pos, &adv, &ok);
        if (ok) {
            memcpy(buf + out_pos, p + pos, adv);
            out_pos += adv;
        } else {
            buf[out_pos] = (char)0xEF;
            buf[out_pos + 1u] = (char)0xBF;
            buf[out_pos + 2u] = (char)0xBD;
            out_pos += 3u;
        }
        pos += adv;
    }
    mstr r = mstr_from_n(buf, out_len);
    free(buf);
    return r;
}

static void test_u8_sanitize(void)
{
    /* 1. Valid input remains zero-copy (0 arena allocations, identical pointer) */
    mstr_scope {
        mstr ascii = mstr_repeat(S("valid_ascii_"), 20u);
        mstr mb = mstr_repeat(S("\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80"), 20u);
        mstr sso = S("\xC3\xA9t\xC3\xA9");
        size_t before = mstr_debug_arena_used_();
        mstr r_ascii = mstr_u8_sanitize(ascii);
        mstr r_mb = mstr_u8_sanitize(mb);
        mstr r_sso = mstr_u8_sanitize(sso);
        mstr r_empty = mstr_u8_sanitize(mstr_empty());
        CHECK(mstr_debug_arena_used_() == before);
        CHECK(mstr_ptr(&r_ascii) == mstr_ptr(&ascii));
        CHECK(mstr_ptr(&r_mb) == mstr_ptr(&mb));
        CHECK(mstr_eq(r_sso, sso) && mstr_is_empty(r_empty));
    }

    /* 2. Malformed sequences at 64B/128B block boundaries + valid 4B sequence ending at 60 */
    mstr_scope {
        char buf[192];
        size_t i;
        /* Case A: valid 4-byte emoji at [57..60], invalid 0xFF at [64] */
        memset(buf, 'a', sizeof buf);
        memcpy(buf + 57u, "\xF0\x9F\x98\x80", 4u);
        buf[64] = (char)0xFF;
        mstr sA = mstr_from_n(buf, 128u);
        mstr gotA = mstr_u8_sanitize(sA);
        mstr expA = ref_u8_sanitize_(sA);
        CHECK(mstr_u8_valid(gotA) == 1);
        CHECK(mstr_u8_count(gotA) == mstr_u8_count(sA));
        CHECK(mstr_eq(gotA, expA));

        /* Case B: truncated 3-byte sequence straddling 64B boundary (62..64) + overlong at 127 */
        memset(buf, 'b', sizeof buf);
        buf[62] = (char)0xE2;
        buf[63] = (char)0x82;
        buf[64] = 'Z'; /* breaks 3-byte sequence -> 1 maximal subpart \xE2\x82 -> U+FFFD */
        buf[127] = (char)0xC0;
        buf[128] = (char)0xAF; /* overlong -> 2 maximal subparts -> 2x U+FFFD */
        mstr sB = mstr_from_n(buf, 192u);
        mstr gotB = mstr_u8_sanitize(sB);
        mstr expB = ref_u8_sanitize_(sB);
        CHECK(mstr_u8_valid(gotB) == 1);
        CHECK(mstr_u8_count(gotB) == mstr_u8_count(sB));
        CHECK(mstr_eq(gotB, expB));

        /* Case C: maximal subpart for surrogate & >U+10FFFF */
        mstr sC = mstr_from_n("\xED\xA0\x80\xF4\x90\x80\x80", 7u);
        mstr gotC = mstr_u8_sanitize(sC);
        mstr expC = ref_u8_sanitize_(sC);
        CHECK(mstr_u8_valid(gotC) == 1);
        CHECK(mstr_u8_count(gotC) == 7u); /* 7 single-byte maximal subparts -> 7x U+FFFD */
        CHECK(mstr_eq(gotC, expC));

        /* 3. Incomplete final sequences at exact 64B, 128B, and short lengths */
        for (i = 1u; i <= 3u; i++) {
            size_t lens[3] = { 10u, 64u, 128u };
            size_t li;
            for (li = 0u; li < 3u; li++) {
                size_t len = lens[li];
                memset(buf, 'x', len);
                if (i == 1u) buf[len - 1u] = (char)0xC2;
                else if (i == 2u) { buf[len - 2u] = (char)0xE2; buf[len - 1u] = (char)0x82; }
                else { buf[len - 3u] = (char)0xF0; buf[len - 2u] = (char)0x9F; buf[len - 1u] = (char)0x98; }
                mstr sI = mstr_from_n(buf, len);
                mstr gotI = mstr_u8_sanitize(sI);
                mstr expI = ref_u8_sanitize_(sI);
                CHECK(mstr_u8_valid(gotI) == 1);
                CHECK(mstr_u8_count(gotI) == mstr_u8_count(sI));
                CHECK(mstr_eq(gotI, expI));
            }
        }
    }
}

static void test_utf16_interop(void)
{
    /* 1. Empty input */
    mstr_scope {
        size_t u16_len = 99u;
        uint16_t *u16 = mstr_u8_to_utf16(mstr_empty(), &u16_len);
        size_t before = mstr_debug_arena_used_();
        mstr back = mstr_from_utf16(u16, 0u);
        CHECK(u16_len == 0u && u16[0] == 0u);
        CHECK(mstr_is_empty(back) && mstr_debug_arena_used_() == before);
    }

    /* 2. ASCII fast path across lengths 0..130 and unaligned offsets */
    mstr_scope {
        char buf[160];
        size_t len, off;
        for (off = 0u; off < 16u; off++) {
            for (len = 0u; len <= 130u; len += (len < 32u ? 1u : 17u)) {
                size_t i, u16_len = 0u;
                for (i = 0u; i < len; i++) buf[off + i] = (char)(' ' + (i % 95u));
                mstr s = mstr_from_n(buf + off, len);
                uint16_t *u16 = mstr_u8_to_utf16(s, &u16_len);
                mstr rt = mstr_from_utf16(u16, u16_len);
                CHECK(u16_len == len && u16[u16_len] == 0u);
                CHECK(mstr_eq(rt, s));
            }
        }
    }

    /* 3. BMP + Surrogate pairs + Mixed ASCII/BMP/Surrogate round-trip */
    mstr_scope {
        mstr mix = mstr_repeat(S("A\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80\xF4\x8F\xBF\xBF"), 12u);
        size_t u16_len = 0u;
        uint16_t *u16 = mstr_u8_to_utf16(mix, &u16_len);
        mstr rt = mstr_from_utf16(u16, u16_len);
        CHECK(u16_len == 12u * 7u); /* 1 + 1 + 1 + 2 + 2 = 7 uint16_t per repeat */
        CHECK(u16[u16_len] == 0u);
        CHECK(u16[3] == 0xD83Du && u16[4] == 0xDE00u); /* U+1F600 */
        CHECK(u16[5] == 0xDBFFu && u16[6] == 0xDFFFu); /* U+10FFFF */
        CHECK(mstr_eq(rt, mix));
    }

    /* 4. Invalid UTF-8 -> U+FFFD (0xFFFD), matching mstr_u8_sanitize */
    mstr_scope {
        mstr bad = mstr_from_n("hi\xFF\xE2\x82Z\xC0\xAF", 8u);
        size_t u16_len = 0u;
        uint16_t *u16 = mstr_u8_to_utf16(bad, &u16_len);
        mstr rt = mstr_from_utf16(u16, u16_len);
        CHECK(u16_len == mstr_u8_count(bad));
        CHECK(mstr_eq(rt, mstr_u8_sanitize(bad)));
    }

    /* 5. Invalid surrogate sequences in mstr_from_utf16 */
    mstr_scope {
        static const uint16_t s1[1] = { 0xD800u };
        static const uint16_t s2[2] = { 0xDBFFu, 'A' };
        static const uint16_t s3[2] = { 'B', 0xDC00u };
        static const uint16_t s4[2] = { 0xDC00u, 0xD800u };
        static const uint16_t s5[3] = { 0xD800u, 0xD83Du, 0xDE00u };
        CHECK(mstr_eq(mstr_from_utf16(s1, 1u), S("\xEF\xBF\xBD")));
        CHECK(mstr_eq(mstr_from_utf16(s2, 2u), S("\xEF\xBF\xBD" "A")));
        CHECK(mstr_eq(mstr_from_utf16(s3, 2u), S("B\xEF\xBF\xBD")));
        CHECK(mstr_eq(mstr_from_utf16(s4, 2u), S("\xEF\xBF\xBD\xEF\xBF\xBD")));
        CHECK(mstr_eq(mstr_from_utf16(s5, 3u), S("\xEF\xBF\xBD\xF0\x9F\x98\x80")));
    }
}

static void test_lcp_differential(void)
{
    char bufa[128], bufb[128];
    size_t off_a, off_b, len_a, len_b, mm;

    for (size_t i = 0; i < sizeof bufa; i++) {
        bufa[i] = (char)((i % 29u) + 'A');
        if (i % 11u == 5u) bufa[i] = '\0';
        bufb[i] = bufa[i];
    }

    /* Sweep unaligned offsets (0..7) and lengths (0..40) with mismatches at various positions */
    for (off_a = 0; off_a < 8u; off_a++) {
        for (off_b = 0; off_b < 8u; off_b++) {
            for (len_a = 0; len_a <= 36u; len_a += 3u) {
                for (len_b = 0; len_b <= 36u; len_b += 5u) {
                    mstr a = mstr_from_n(bufa + off_a, len_a);
                    mstr b = mstr_from_n(bufb + off_b, len_b);
                    /* Note: bufa + off_a and bufb + off_b may differ when off_a != off_b */
                    CHECK(mstr_lcp(a, b) == mstr_test_lcp_scalar_(a, b));
                    CHECK(mstr_lcp_p(&a, &b) == mstr_test_lcp_scalar_(a, b));
                }
            }
        }
    }

    /* Identical buffers with single-byte mismatch at every position 0..72 */
    for (mm = 0; mm <= 72u; mm++) {
        memcpy(bufb, bufa, 80u);
        if (mm < 72u) bufb[mm] ^= 0x01;
        for (off_a = 0; off_a < 8u; off_a++) {
            mstr a = mstr_from_n(bufa + off_a, 72u - off_a);
            mstr b = mstr_from_n(bufb + off_a, 72u - off_a);
            size_t got = mstr_lcp(a, b);
            size_t exp = mstr_test_lcp_scalar_(a, b);
            CHECK(got == exp);
        }
    }
}

static void test_set16_and_collisions(void)
{
    mstr_scope {
        /* Find a deterministic 16-bit hash collision pair */
        char seen_buf[65536];
        char key_buf[32];
        int seen_idx[65536];
        mstr c1 = mstr_empty(), c2 = mstr_empty();
        int found_coll = 0;
        int k;

        memset(seen_buf, 0, sizeof seen_buf);
        for (k = 0; k < 2000; k++) {
            int n = snprintf(key_buf, sizeof key_buf, "coll-key-%d", k);
            mstr s = mstr_from_n(key_buf, (size_t)n);
            uint16_t h = mstr_test_hash16_(s);
            if (seen_buf[h]) {
                int prev_k = seen_idx[h];
                char prev_buf[32];
                int pn = snprintf(prev_buf, sizeof prev_buf, "coll-key-%d", prev_k);
                c1 = mstr_from_n(prev_buf, (size_t)pn);
                c2 = s;
                found_coll = 1;
                break;
            }
            seen_buf[h] = 1;
            seen_idx[h] = k;
        }
        CHECK(found_coll == 1);
        CHECK(mstr_test_hash16_(c1) == mstr_test_hash16_(c2));
        CHECK(!mstr_eq(c1, c2));

        /* Test collision rejection and collision co-existence across all set sizes 1..16 */
        for (size_t sz = 1u; sz <= 16u; sz++) {
            mstr items[16];
            size_t j;
            items[0] = c1;
            for (j = 1u; j < sz; j++) {
                char b[32];
                int bn = snprintf(b, sizeof b, "filler-%zu", j);
                items[j] = mstr_from_n(b, (size_t)bn);
            }
            mstr_set16 s1 = mstr_set16_build(items, sz);
            CHECK(mstr_set16_count(&s1) == sz);
            CHECK(mstr_lookup(&s1, c1) == 0u);
            CHECK(mstr_lookup(&s1, c2) == MSTR_NPOS);
            for (j = 1u; j < sz; j++) {
                CHECK(mstr_lookup(&s1, items[j]) == j);
            }

            if (sz >= 2u) {
                items[sz - 1u] = c2;
                mstr_set16 s2 = mstr_set16_build(items, sz);
                CHECK(mstr_set16_count(&s2) == sz);
                CHECK(mstr_lookup(&s2, c1) == 0u);
                CHECK(mstr_lookup(&s2, c2) == sz - 1u);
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
    test_u8_slice();
    test_trim_simd();
    test_casemap_simd();
    test_raw_find_simd();
    test_raw_rfind_simd();
    test_trim_case_replace_1b_simd();
    test_replace_byte_simd();
    test_boundary_sweeps_0_25_and_15_66();
    test_large_boundaries_16k_32k_64k();
    test_multibyte_replace_and_overlap_tile_boundaries();
    test_utf8_crossing_block_boundaries();
    test_split_annotations_tiling_boundaries();
    test_cset_simd();
    test_csv_and_quoted();
    test_delim_index();
    test_u8_sanitize();
    test_utf16_interop();
    test_lcp_differential();
    test_set16_and_collisions();
    printf("simd_enabled=%d little_endian=%d: %d checks, %d failed\n",
           mstr_test_simd_enabled_(), mstr_test_little_endian_(), g_run, g_fail);
    return g_fail != 0;
}
