/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
#include "fuzz_common.h"

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (n < 4) return 0;
    mstr_scope {
        size_t k = (d[0] % 40) + 1; /* exercises both <=32 stack and >32 heap paths */
        mstr vals[40];
        char exp_ch[40];
        size_t exp_len[40];
        const uint8_t *p = d + 1;
        size_t rem = n - 1;
        mstr_scope_t sc = mstr_scope_enter();
        mstr shared_src = mstr_from_n((const char *)d, n > 80 ? 80 : n);

        for (size_t i = 0; i < k; i++) {
            uint8_t tag = rem ? p[0] : (uint8_t)i;
            if (rem) { p++; rem--; }
            if ((tag & 3u) == 0 && mstr_len(shared_src) > 24) {
                size_t slen = mstr_len(shared_src);
                size_t a = (rem ? p[0] : i) % slen;
                size_t b = (rem > 1 ? p[1] : slen) % (slen + 1);
                size_t lo = a < b ? a : b;
                size_t hi = a < b ? b : a;
                vals[i] = mstr_slice(shared_src, lo, hi);
                exp_len[i] = hi - lo;
                exp_ch[i] = (hi > lo) ? (char)d[lo] : 0;
            } else if ((tag & 3u) == 1 && i > 0) {
                vals[i] = vals[i - 1]; /* duplicate */
                exp_len[i] = exp_len[i - 1];
                exp_ch[i] = exp_ch[i - 1];
            } else {
                size_t len = (tag & 0x3fu) + 1u;
                char ch = (char)('a' + (i % 26));
                char buf[64];
                memset(buf, ch, len);
                vals[i] = mstr_from_n(buf, len);
                exp_len[i] = len;
                exp_ch[i] = ch;
            }
        }
        mstr_promote_n(&sc, vals, k);
        for (size_t i = 0; i < k; i++) {
            check_repr(vals[i]);
            REQUIRE(mstr_len(vals[i]) == exp_len[i]);
            if (exp_len[i] > 0) REQUIRE(mstr_ptr(&vals[i])[0] == exp_ch[i]);
        }
    }
    return 0;
}
