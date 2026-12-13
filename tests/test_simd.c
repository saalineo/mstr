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

int main(void)
{
    test_bit_helpers();
    test_mask64_unaligned();
    test_find_and_count_short_unaligned_and_exact();
    test_public_apis_sso_and_unpadded_views();
    printf("simd_enabled=%d little_endian=%d: %d checks, %d failed\n",
           mstr_test_simd_enabled_(), mstr_test_little_endian_(), g_run, g_fail);
    return g_fail != 0;
}
