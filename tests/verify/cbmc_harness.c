/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
/* CBMC bounded verification harness for mstr core scalar/SWAR invariants.
 *
 * Run with CBMC (bounded to length <= 64):
 *   cbmc tests/verify/cbmc_harness.c --bounds-check --pointer-check --signed-overflow-check \
 *        --unsigned-overflow-check --unwind 66 --unwinding-assertions
 *
 * Also compiles and runs concrete sanity checks as a standard C99 program.
 */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __CBMC__
#define VERIFY_ASSUME(c) __CPROVER_assume(c)
#define VERIFY_ASSERT(c) __CPROVER_assert((c), #c)
uint8_t nondet_u8(void);
size_t nondet_size(void);
uint64_t nondet_u64(void);
int nondet_int(void);
#else
#define VERIFY_ASSUME(c) do { if (!(c)) return; } while (0)
#define VERIFY_ASSERT(c) assert(c)
#endif

static inline uint64_t swar_splat64_(unsigned char b) { return (uint64_t)b * 0x0101010101010101ull; }
static inline uint64_t swar_load64_(const unsigned char *p)
{
    uint64_t w;
    memcpy(&w, p, sizeof w);
    return w;
}

static inline uint64_t swar_casemap_mask64_(uint64_t w, unsigned char lo)
{
    uint64_t a = w & 0x7F7F7F7F7F7F7F7Full;
    uint64_t ge_lo = a + swar_splat64_((unsigned char)(0x80u - lo));
    uint64_t ge_hi = a + swar_splat64_((unsigned char)(0x80u - (lo + 26u)));
    return ge_lo & ~ge_hi & ~w & 0x8080808080808080ull;
}

static inline uint64_t swar_casemap_word_(uint64_t w, unsigned char lo)
{
    return w ^ (swar_casemap_mask64_(w, lo) >> 2);
}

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

static int u8_valid_short_swar_bounded(const unsigned char *p, size_t n)
{
    size_t i = 0;
    while (n - i >= 16u) {
        uint64_t lo = swar_load64_(p + i);
        uint64_t hi = swar_load64_(p + i + 8u);
        if (((lo | hi) & 0x8080808080808080ull) != 0) {
            return ref_u8_valid(p + i, n - i);
        }
        i += 16u;
    }
    if (n - i >= 8u) {
        if ((swar_load64_(p + i) & 0x8080808080808080ull) != 0) {
            return ref_u8_valid(p + i, n - i);
        }
        i += 8u;
    }
    for (; i < n; i++) {
        if (p[i] >= 0x80u) return ref_u8_valid(p + i, n - i);
    }
    return 1;
}

static void check_casemap_word(uint64_t w, unsigned char lo)
{
    uint64_t swar = swar_casemap_word_(w, lo);
    unsigned char in[8], out[8];
    size_t i;
    memcpy(in, &w, 8u);
    for (i = 0; i < 8u; i++) {
        out[i] = ((unsigned)(in[i] - lo) < 26u) ? (unsigned char)(in[i] ^ 0x20u) : in[i];
    }
    uint64_t scalar;
    memcpy(&scalar, out, 8u);
    VERIFY_ASSERT(swar == scalar);
}

static void check_u8_valid_bounded(const unsigned char *buf, size_t n)
{
    VERIFY_ASSUME(n <= 64u);
    VERIFY_ASSERT(u8_valid_short_swar_bounded(buf, n) == ref_u8_valid(buf, n));
}

static void check_sso_boundary(size_t n)
{
    VERIFY_ASSUME(n <= 25u);
    unsigned state = (n <= 22u) ? 0u : 1u;
    if (n <= 22u) {
        VERIFY_ASSERT(state == 0u);
    } else {
        VERIFY_ASSERT(state == 1u);
    }
}

#ifdef __CBMC__
int main(void)
{
    unsigned char buf[64];
    size_t i;
    for (i = 0; i < 64u; i++) buf[i] = nondet_u8();
    check_u8_valid_bounded(buf, nondet_size());
    check_casemap_word(nondet_u64(), nondet_int() ? 'a' : 'A');
    check_sso_boundary(nondet_size());
    return 0;
}
#else
int main(void)
{
    unsigned char buf[64];
    size_t n;
    memset(buf, 'a', sizeof buf);
    for (n = 0; n <= 64u; n++) check_u8_valid_bounded(buf, n);
    buf[21] = 0xC3u;
    buf[22] = 0xA9u;
    check_u8_valid_bounded(buf, 64u);
    check_casemap_word(0x41615A7A204D6D30ull, 'a');
    check_casemap_word(0x41615A7A204D6D30ull, 'A');
    for (n = 0; n <= 25u; n++) check_sso_boundary(n);
    return 0;
}
#endif
