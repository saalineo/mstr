/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
#include "fuzz_common.h"
#include <stdlib.h>

static unsigned char ref_case(unsigned char c, mstr_ascii_case mode)
{
    if (mode == MSTR_ASCII_UPPER && c >= 'a' && c <= 'z') return (unsigned char)(c - 32u);
    if (mode == MSTR_ASCII_LOWER && c >= 'A' && c <= 'Z') return (unsigned char)(c + 32u);
    return c;
}

/* input: [mode][overlap][fl][tl][off_f][off_t][bytes...] */
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    mstr_ascii_case mode;
    unsigned overlap;
    size_t fl, tl, sl, b = 0, e, trimmed_len, i, o = 0;
    const uint8_t *payload;
    size_t plen;
    const char *sp, *fp, *tp;
    char *cased, *ref;

    if (n < 6) return 0;
    mode = (mstr_ascii_case)(d[0] % 3u);
    overlap = d[1] % 3u;
    fl = d[2] % 17u; /* covers 0, 1, and fl > 1 */
    tl = d[3] % 17u; /* covers 0, tl == fl, tl < fl, tl > fl */
    payload = d + 6;
    plen = n - 6;

    mstr_scope {
        mstr s, f, t, res;
        if (overlap == 0u) {
            if (plen < fl + tl) return 0;
            fp = (const char *)payload;
            tp = fp + fl;
            sp = tp + tl;
            sl = plen - fl - tl;
            s = mstr_from_n(sp, sl);
            f = mstr_from_n(fp, fl);
            t = mstr_from_n(tp, tl);
        } else if (overlap == 1u) {
            /* s, from, and to are overlapping slices of the same mstr */
            mstr base = mstr_from_n((const char *)payload, plen);
            size_t f_use = fl <= plen ? fl : plen;
            size_t t_use = tl <= plen ? tl : plen;
            size_t f_off = (plen > f_use) ? (d[4] % (plen - f_use + 1u)) : 0u;
            size_t t_off = (plen > t_use) ? (d[5] % (plen - t_use + 1u)) : 0u;
            size_t s_off = (plen > 0u) ? ((d[4] ^ d[5]) % (plen + 1u)) : 0u;
            size_t s_end = s_off + ((plen > s_off) ? ((d[0] + d[1]) % (plen - s_off + 1u)) : 0u);
            s = mstr_slice(base, s_off, s_end);
            f = mstr_slice(base, f_off, f_off + f_use);
            t = mstr_slice(base, t_off, t_off + t_use);
        } else {
            /* from and to are slices of s itself */
            s = mstr_from_n((const char *)payload, plen);
            size_t f_use = fl <= plen ? fl : plen;
            size_t t_use = tl <= plen ? tl : plen;
            size_t f_off = (plen > f_use) ? (d[4] % (plen - f_use + 1u)) : 0u;
            size_t t_off = (plen > t_use) ? (d[5] % (plen - t_use + 1u)) : 0u;
            f = mstr_slice(s, f_off, f_off + f_use);
            t = mstr_slice(s, t_off, t_off + t_use);
        }

        sp = mstr_ptr(&s);
        sl = mstr_len(s);
        fp = mstr_ptr(&f);
        fl = mstr_len(f);
        tp = mstr_ptr(&t);
        tl = mstr_len(t);

        e = sl;
        while (b < e && is_ws((unsigned char)sp[b])) b++;
        while (e > b && is_ws((unsigned char)sp[e - 1u])) e--;
        trimmed_len = e - b;

        cased = (char *)malloc(trimmed_len + 1u);
        ref = (char *)malloc(trimmed_len * (tl > 1u ? tl : 1u) + 1u);
        if (!cased || !ref) abort();

        for (i = 0; i < trimmed_len; i++) {
            cased[i] = (char)ref_case((unsigned char)sp[b + i], mode);
        }

        for (i = 0; i < trimmed_len;) {
            if (fl > 0u && i + fl <= trimmed_len && memcmp(cased + i, fp, fl) == 0) {
                if (tl > 0u) {
                    memcpy(ref + o, tp, tl);
                    o += tl;
                }
                i += fl;
            } else {
                ref[o++] = cased[i++];
            }
        }

        res = mstr_trim_case_replace_all(s, mode, f, t);
        check_repr(res);
        REQUIRE(mstr_len(res) == o);
        REQUIRE(o == 0u || memcmp(mstr_ptr(&res), ref, o) == 0);

        free(cased);
        free(ref);
    }
    return 0;
}
