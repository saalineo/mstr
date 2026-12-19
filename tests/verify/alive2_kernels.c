/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
/* Loop-free / fixed-width C kernels suitable for LLVM IR emission and Alive2
 * translation validation (`alive-tv`):
 *   clang -O0 -S -emit-llvm tests/verify/alive2_kernels.c -o /tmp/k_O0.ll
 *   clang -O2 -S -emit-llvm tests/verify/alive2_kernels.c -o /tmp/k_O2.ll
 *   alive-tv /tmp/k_O0.ll /tmp/k_O2.ll
 *
 * Also provides explicit scalar vs SWAR function pairs (`*_scalar` vs `*_swar`)
 * for bit-exact datapath equivalence checking.
 */
#include <stdint.h>

static inline uint64_t splat64(unsigned char b) { return (uint64_t)b * 0x0101010101010101ull; }

uint64_t casemap_word_scalar(uint64_t w, int up)
{
    unsigned char lo = up ? (unsigned char)'a' : (unsigned char)'A';
    uint64_t out = 0;
    unsigned i;
    for (i = 0; i < 8u; i++) {
        unsigned char c = (unsigned char)((w >> (8u * i)) & 0xFFu);
        unsigned char m = ((unsigned)(c - lo) < 26u) ? (unsigned char)(c ^ 0x20u) : c;
        out |= (uint64_t)m << (8u * i);
    }
    return out;
}

uint64_t casemap_word_swar(uint64_t w, int up)
{
    unsigned char lo = up ? (unsigned char)'a' : (unsigned char)'A';
    uint64_t a = w & 0x7F7F7F7F7F7F7F7Full;
    uint64_t ge_lo = a + splat64((unsigned char)(0x80u - lo));
    uint64_t ge_hi = a + splat64((unsigned char)(0x80u - (lo + 26u)));
    uint64_t mask = ge_lo & ~ge_hi & ~w & 0x8080808080808080ull;
    return w ^ (mask >> 2);
}

uint64_t eq_mask64_scalar(uint64_t w, unsigned char ch)
{
    uint64_t out = 0;
    unsigned i;
    for (i = 0; i < 8u; i++) {
        unsigned char c = (unsigned char)((w >> (8u * i)) & 0xFFu);
        if (c == ch) out |= (uint64_t)0x80u << (8u * i);
    }
    return out;
}

uint64_t eq_mask64_swar(uint64_t w, unsigned char ch)
{
    uint64_t x = w ^ splat64(ch);
    return (x - 0x0101010101010101ull) & ~x & 0x8080808080808080ull;
}

unsigned char trim_case_replace_1b_fused(unsigned char c, int mode, unsigned char f, unsigned char t)
{
    unsigned char mapped = c;
    if (mode == 1 && (unsigned)(c - 'a') < 26u) mapped = (unsigned char)(c - 32u);
    else if (mode == 2 && (unsigned)(c - 'A') < 26u) mapped = (unsigned char)(c + 32u);
    return (mapped == f) ? t : mapped;
}

unsigned char trim_case_replace_1b_nested(unsigned char c, int mode, unsigned char f, unsigned char t)
{
    unsigned char step1 = c;
    if (mode == 1 && step1 >= 'a' && step1 <= 'z') step1 = (unsigned char)(step1 ^ 0x20u);
    if (mode == 2 && step1 >= 'A' && step1 <= 'Z') step1 = (unsigned char)(step1 ^ 0x20u);
    return (step1 == f) ? t : step1;
}
