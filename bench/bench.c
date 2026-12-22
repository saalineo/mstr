/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
/* Allocation-count and throughput benchmark: mstr vs SDS vs hand-written malloc code.
 *
 * W1  "normalise": trim + upper + replace(' ' -> '_') on a ~110-byte padded line
 * W2  "csv":       split a ~230-byte, 20-field line; sum the trimmed field lengths
 *
 * Every implementation is first checked to produce the SAME bytes. Then, per
 * implementation: malloc calls and bytes per op (counted at the allocator), arena
 * bumps/bytes per op (mstr only; reclaimed by the scope in O(1), no free call),
 * arena bytes still held when the chain finishes (mstr only) and ns/op (best of 5).
 *
 * Build: see bench/CMakeLists.txt (needs the library compiled with -DMSTR_STATS). */
#define _POSIX_C_SOURCE 200809L
#include "mstr.h"
#include "sds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctype.h>

/* ---------- counting allocator, shared by hand-written code, SDS and mstr ---------- */
static unsigned long long g_mallocs, g_frees, g_bytes;
void *bench_malloc(size_t n) { g_mallocs++; g_bytes += n; return malloc(n); }
void *bench_realloc(void *p, size_t n) { g_mallocs++; g_bytes += n; return realloc(p, n); }
void bench_free(void *p) { if (p) g_frees++; free(p); }
static void *m_alloc(size_t n, void *c) { (void)c; return bench_malloc(n); }
static void *m_realloc(void *p, size_t n, void *c) { (void)c; return bench_realloc(p, n); }
static void m_free(void *p, void *c) { (void)c; bench_free(p); }

static volatile size_t g_sink;
static double now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

/* ================= W1: normalise ================= */
static const char *W1_IN =
    "   the quick brown fox jumps over the lazy dog and keeps running through the quiet forest until night falls   ";

/* Same semantics as mstr_upper (ASCII only), inlined, so the hand-written baselines
 * are not slowed down by a per-character libc call that mstr does not make. */
static inline char up(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
static inline int ws(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

/* hand-written, step by step: every step returns a fresh malloc'd string */
static char *h_trim(const char *s)
{
    size_t b = 0, e = strlen(s), n;
    char *o;
    while (s[b] && ws(s[b])) b++;
    while (e > b && ws(s[e - 1])) e--;
    n = e - b;
    o = (char *)bench_malloc(n + 1);
    memcpy(o, s + b, n);
    o[n] = 0;
    return o;
}
static char *h_upper(const char *s)
{
    size_t n = strlen(s), i;
    char *o = (char *)bench_malloc(n + 1);
    for (i = 0; i <= n; i++) o[i] = up(s[i]);
    return o;
}
static char *h_repl(const char *s)
{
    size_t n = strlen(s), i;
    char *o = (char *)bench_malloc(n + 1);
    for (i = 0; i <= n; i++) o[i] = s[i] == ' ' ? '_' : s[i];
    return o;
}
static size_t w1_malloc_steps(const char *in, char *out, size_t cap)
{
    char *a = h_trim(in), *b = h_upper(a), *c = h_repl(b);
    size_t n = strlen(c);
    if (out && n < cap) memcpy(out, c, n + 1);
    bench_free(a); bench_free(b); bench_free(c);
    return n;
}
/* hand-written, one fused pass, one allocation */
static size_t w1_malloc_fused(const char *in, char *out, size_t cap)
{
    size_t b = 0, e = strlen(in), n, i;
    char *o;
    while (in[b] && ws(in[b])) b++;
    while (e > b && ws(in[e - 1])) e--;
    n = e - b;
    o = (char *)bench_malloc(n + 1);
    for (i = 0; i < n; i++) { char c = in[b + i]; o[i] = c == ' ' ? '_' : up(c); }
    o[n] = 0;
    if (out && n < cap) memcpy(out, o, n + 1);
    bench_free(o);
    return n;
}
/* SDS: one sdsnew, then everything in place */
static size_t w1_sds(const char *in, char *out, size_t cap)
{
    sds s = sdsnew(in);
    size_t n;
    s = sdstrim(s, " \t\n\v\f\r");
    sdstoupper(s);
    s = sdsmapchars(s, " ", "_", 1);
    n = sdslen(s);
    if (out && n < cap) memcpy(out, s, n + 1);
    sdsfree(s);
    return n;
}
static size_t w1_mstr_nested(const char *in, char *out, size_t cap)
{
    size_t n;
    mstr_scope {
        mstr r = mstr_replace_all(mstr_upper(mstr_trim(mstr_from(in))), S(" "), S("_"));
        n = mstr_len(r);
        if (out && n < cap) memcpy(out, mstr_ptr(&r), n + 1);
    }
    return n;
}
static size_t w1_mstr_pipe(const char *in, char *out, size_t cap)
{
    size_t n;
    mstr_scope {
        mstr r = MSTR_PIPE(mstr_from(in), mstr_trim, mstr_upper, mstr_replace_all(S(" "), S("_")));
        n = mstr_len(r);
        if (out && n < cap) memcpy(out, mstr_ptr(&r), n + 1);
    }
    return n;
}
static size_t w1_mstr_fused(const char *in, char *out, size_t cap)
{
    size_t n;
    mstr_scope {
        mstr r = mstr_trim_case_replace_all(mstr_from(in), MSTR_ASCII_UPPER, S(" "), S("_"));
        n = mstr_len(r);
        if (out && n < cap) memcpy(out, mstr_ptr(&r), n + 1);
    }
    return n;
}
/* mstr bytes still held when the chain is done (what a scope would keep alive) */
static size_t w1_retained(int fused)
{
    size_t held = 0;
    mstr_scope {
        mstr x = mstr_from(W1_IN);
        size_t before = mstr_debug_arena_used_();
        mstr r = fused ? MSTR_PIPE(x, mstr_trim, mstr_upper, mstr_replace_all(S(" "), S("_")))
                       : mstr_replace_all(mstr_upper(mstr_trim(x)), S(" "), S("_"));
        g_sink += mstr_len(r);
        held = mstr_debug_arena_used_() - before;
    }
    return held;
}
static size_t w1_retained_transform(void)
{
    size_t held = 0;
    mstr_scope {
        mstr x = mstr_from(W1_IN);
        size_t before = mstr_debug_arena_used_();
        mstr r = mstr_trim_case_replace_all(x, MSTR_ASCII_UPPER, S(" "), S("_"));
        g_sink += mstr_len(r);
        held = mstr_debug_arena_used_() - before;
    }
    return held;
}

/* ================= W2: csv ================= */
static char g_csv[512];
static void build_csv(void)
{
    static const char *words[] = {"alpha", "be", "gamma-ray", "delta", "epsilon-long", "z", "theta", "iota-kappa", "mu", "nu-xi-omicron"};
    size_t i, pos = 0;
    for (i = 0; i < 20; i++) {
        const char *w = words[(i * 7 + 3) % 10];
        pos += (size_t)sprintf(g_csv + pos, "%s%s%s%s", (i % 3) ? " " : "", w, (i % 4) ? "  " : "", i < 19 ? "," : "");
    }
}
static size_t w2_mstr_each(const char *line)
{
    size_t total = 0;
    mstr_scope {
        mstr l = mstr_from(line);
        mstr_each(f, l, S(",")) { total += mstr_len(mstr_trim(f)); }
    }
    return total;
}
static mstr g_csv_m; /* the same line, already an mstr (e.g. read once, scanned many times) */
static size_t w2_mstr_each_prebuilt(const char *line)
{
    size_t total = 0;
    (void)line;
    mstr_each(f, g_csv_m, S(",")) { total += mstr_len(mstr_trim(f)); }
    return total;
}
static size_t w2_mstr_split(const char *line)
{
    size_t total = 0, n, i;
    mstr_scope {
        mstr *f = mstr_split(mstr_from(line), S(","), &n);
        for (i = 0; i < n; i++) total += mstr_len(mstr_trim(f[i]));
    }
    return total;
}
static size_t w2_sds(const char *line)
{
    int n, i;
    size_t total = 0;
    sds *f = sdssplitlen(line, (ssize_t)strlen(line), ",", 1, &n);
    for (i = 0; i < n; i++) { f[i] = sdstrim(f[i], " \t"); total += sdslen(f[i]); }
    sdsfreesplitres(f, n);
    return total;
}
static size_t w2_malloc_dup(const char *line)
{ /* typical C: array of strdup'd fields, trimmed in place */
    size_t total = 0, n = 1, i = 0;
    const char *p;
    char **f;
    for (p = line; *p; p++) n += *p == ',';
    f = (char **)bench_malloc(n * sizeof *f);
    for (p = line; ; ) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p), b = 0;
        char *d = (char *)bench_malloc(len + 1);
        memcpy(d, p, len);
        d[len] = 0;
        while (len > b && (d[len - 1] == ' ' || d[len - 1] == '\t')) d[--len] = 0;
        while (d[b] == ' ' || d[b] == '\t') b++;
        total += len - b;
        f[i++] = d;
        if (!e) break;
        p = e + 1;
    }
    for (i = 0; i < n; i++) bench_free(f[i]);
    bench_free(f);
    return total;
}
static size_t w2_malloc_scan(const char *line)
{ /* hand-written with pointers only: the best case for plain C */
    size_t total = 0;
    const char *p = line;
    for (;;) {
        const char *e = strchr(p, ','), *b = p, *t;
        t = e ? e : p + strlen(p);
        while (b < t && (*b == ' ' || *b == '\t')) b++;
        while (t > b && (t[-1] == ' ' || t[-1] == '\t')) t--;
        total += (size_t)(t - b);
        if (!e) break;
        p = e + 1;
    }
    return total;
}

/* W3: by-value vs pointer-based predicates*/
#define W3_N 64
static mstr g_w3_sso_a[W3_N], g_w3_sso_b[W3_N];
static mstr g_w3_long_a[W3_N], g_w3_long_b[W3_N], g_w3_long_mm[W3_N];
static mstr g_w3_hay[W3_N], g_w3_ndl[W3_N];

static void build_w3(void)
{
    char buf[128];
    size_t i;
    for (i = 0; i < W3_N; i++) {
        /* 20-byte SSO pairs: half equal, half differ at last byte */
        memcpy(buf, "sso-predicate-key-00", 20);
        buf[18] = (char)('0' + (i / 10));
        buf[19] = (char)('0' + (i % 10));
        g_w3_sso_a[i] = mstr_from_n(buf, 20);
        if (i & 1) buf[19] ^= 1;
        g_w3_sso_b[i] = mstr_from_n(buf, 20);

        /* 64-byte REGION pairs: equal, differing at byte 63, and length-mismatch */
        memset(buf, 'a' + (int)(i % 26), 65);
        buf[0] = (char)('A' + (i % 26));
        g_w3_long_a[i] = mstr_from_n(buf, 64);
        if (i & 1) buf[63] ^= 1;
        g_w3_long_b[i] = mstr_from_n(buf, 64);
        g_w3_long_mm[i] = mstr_from_n(buf, (i & 1) ? 65 : 64);

        /* 110-byte haystacks and 6-byte needles (present in half, absent in half) */
        g_w3_hay[i] = mstr_from(W1_IN);
        g_w3_ndl[i] = (i & 1) ? S("forest") : S("absent");
    }
}

static size_t w3_eq_sso_val(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) acc += (size_t)mstr_eq(g_w3_sso_a[i & (W3_N - 1)], g_w3_sso_b[i & (W3_N - 1)]);
    return acc;
}
static size_t w3_eq_sso_ptr(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) acc += (size_t)mstr_eq_p(&g_w3_sso_a[i & (W3_N - 1)], &g_w3_sso_b[i & (W3_N - 1)]);
    return acc;
}
static size_t w3_eq_long_val(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) acc += (size_t)mstr_eq(g_w3_long_a[i & (W3_N - 1)], g_w3_long_b[i & (W3_N - 1)]);
    return acc;
}
static size_t w3_eq_long_ptr(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) acc += (size_t)mstr_eq_p(&g_w3_long_a[i & (W3_N - 1)], &g_w3_long_b[i & (W3_N - 1)]);
    return acc;
}
static size_t w3_eq_lenmm_val(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) acc += (size_t)mstr_eq(g_w3_long_a[i & (W3_N - 1)], g_w3_long_mm[i & (W3_N - 1)]);
    return acc;
}
static size_t w3_eq_lenmm_ptr(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) acc += (size_t)mstr_eq_p(&g_w3_long_a[i & (W3_N - 1)], &g_w3_long_mm[i & (W3_N - 1)]);
    return acc;
}
static size_t w3_cmp_sso_val(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) acc += (size_t)(mstr_cmp(g_w3_sso_a[i & (W3_N - 1)], g_w3_sso_b[i & (W3_N - 1)]) == 0);
    return acc;
}
static size_t w3_cmp_sso_ptr(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) acc += (size_t)(mstr_cmp_p(&g_w3_sso_a[i & (W3_N - 1)], &g_w3_sso_b[i & (W3_N - 1)]) == 0);
    return acc;
}
static size_t w3_cmp_long_val(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) acc += (size_t)(mstr_cmp(g_w3_long_a[i & (W3_N - 1)], g_w3_long_b[i & (W3_N - 1)]) == 0);
    return acc;
}
static size_t w3_cmp_long_ptr(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) acc += (size_t)(mstr_cmp_p(&g_w3_long_a[i & (W3_N - 1)], &g_w3_long_b[i & (W3_N - 1)]) == 0);
    return acc;
}
static size_t w3_find_long_val(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) acc += mstr_find(g_w3_hay[i & (W3_N - 1)], g_w3_ndl[i & (W3_N - 1)]) & 1u;
    return acc;
}
static size_t w3_find_long_ptr(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) acc += mstr_find_p(&g_w3_hay[i & (W3_N - 1)], &g_w3_ndl[i & (W3_N - 1)]) & 1u;
    return acc;
}

/* W4: iteration (old re-slicing vs cursor-based) */
static size_t w4_raw_find(const char *h, size_t hl, const char *n, size_t nl)
{
    size_t i;
    if (nl == 0) return 0;
    if (nl > hl) return MSTR_NPOS;
    for (i = 0; i + nl <= hl;) {
        const char *hit = (const char *)memchr(h + i, (unsigned char)n[0], hl - nl - i + 1);
        if (!hit) return MSTR_NPOS;
        i = (size_t)(hit - h);
        if (memcmp(hit, n, nl) == 0) return i;
        i++;
    }
    return MSTR_NPOS;
}

static int w4_old_iter_next(mstr *tok, mstr *it)
{
    mstr rest = it[0];
    size_t n = mstr_len(rest), i;
    const char *p = mstr_ptr(&rest);
    if (it[2].b[0]) return 0;
    if (it[2].b[1]) {
        const char *nl;
        size_t e;
        if (n == 0) { it[2].b[0] = 1; return 0; }
        nl = (const char *)memchr(p, '\n', n);
        if (!nl) { *tok = rest; it[2].b[0] = 1; return 1; }
        i = (size_t)(nl - p);
        e = (i > 0 && p[i - 1] == '\r') ? i - 1u : i;
        *tok = mstr_sub_(&rest, 0, e);
        it[0] = mstr_sub_(&rest, i + 1u, n - i - 1u);
        return 1;
    } else {
        size_t dl = mstr_len(it[1]);
        if (dl == 1) {
            const char *hit = (const char *)memchr(p, (unsigned char)mstr_ptr(&it[1])[0], n);
            i = hit ? (size_t)(hit - p) : MSTR_NPOS;
        } else {
            i = dl ? w4_raw_find(p, n, mstr_ptr(&it[1]), dl) : MSTR_NPOS;
        }
        if (i == MSTR_NPOS) { *tok = rest; it[2].b[0] = 1; return 1; }
        *tok = mstr_sub_(&rest, 0, i);
        it[0] = mstr_sub_(&rest, i + dl, n - i - dl);
        return 1;
    }
}

static mstr g_w4_sso, g_w4_long, g_w4_multi, g_w4_lines, g_w4_1k_csv, g_w4_1k_lines;
static void build_w4(void)
{
    char buf[4096];
    size_t pos = 0, i;
    g_w4_sso = mstr_from("a,bb,ccc,dddd,eeeee");
    g_w4_long = mstr_from(
        "0123456789012345678901234,abcdefghijklmnopqrstuvwxyz,"
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ,9876543210987654321098765");
    g_w4_multi = mstr_from(
        "alpha::beta::gamma::delta::epsilon::zeta::eta::theta::iota::kappa");
    g_w4_lines = mstr_from(
        "line1\r\nline2\nline3 is longer than twenty-two bytes\r\n"
        "line4\nline5\r\nline6\nline7\r\nline8\n");
    for (i = 0; i < 120; i++) {
        int len = sprintf(buf + pos, "f%zu-%s%s", i, (i & 1) ? "alpha" : "beta-gamma", i + 1 < 120 ? "," : "");
        pos += (size_t)len;
    }
    g_w4_1k_csv = mstr_from_n(buf, pos);
    pos = 0;
    for (i = 0; i < 64; i++) {
        int len = sprintf(buf + pos, "row-%03zu: payload%s", i, (i & 1) ? "\r\n" : "\n");
        pos += (size_t)len;
    }
    g_w4_1k_lines = mstr_from_n(buf, pos);
}

static size_t w4_each_csv_old(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) {
        mstr tok = mstr_empty(), it[3] = {g_csv_m, S(","), mstr_empty()};
        while (w4_old_iter_next(&tok, it)) acc += mstr_len(tok) + 1u;
    }
    return acc;
}
static size_t w4_each_csv_new(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) mstr_each(tok, g_csv_m, S(",")) acc += mstr_len(tok) + 1u;
    return acc;
}
static size_t w4_each_sso_old(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) {
        mstr tok = mstr_empty(), it[3] = {g_w4_sso, S(","), mstr_empty()};
        while (w4_old_iter_next(&tok, it)) acc += mstr_len(tok) + 1u;
    }
    return acc;
}
static size_t w4_each_sso_new(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) mstr_each(tok, g_w4_sso, S(",")) acc += mstr_len(tok) + 1u;
    return acc;
}
static size_t w4_each_long_old(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) {
        mstr tok = mstr_empty(), it[3] = {g_w4_long, S(","), mstr_empty()};
        while (w4_old_iter_next(&tok, it)) acc += mstr_len(tok) + 1u;
    }
    return acc;
}
static size_t w4_each_long_new(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) mstr_each(tok, g_w4_long, S(",")) acc += mstr_len(tok) + 1u;
    return acc;
}
static size_t w4_each_multi_old(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) {
        mstr tok = mstr_empty(), it[3] = {g_w4_multi, S("::"), mstr_empty()};
        while (w4_old_iter_next(&tok, it)) acc += mstr_len(tok) + 1u;
    }
    return acc;
}
static size_t w4_each_multi_new(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) mstr_each(tok, g_w4_multi, S("::")) acc += mstr_len(tok) + 1u;
    return acc;
}
static size_t w4_lines_old(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) {
        mstr tok = mstr_empty(), it[3] = {g_w4_lines, mstr_empty(), mstr_lines_mode_()};
        while (w4_old_iter_next(&tok, it)) acc += mstr_len(tok) + 1u;
    }
    return acc;
}
static size_t w4_lines_new(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) mstr_lines(ln, g_w4_lines) acc += mstr_len(ln) + 1u;
    return acc;
}
static size_t w4_each_1k_old(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) {
        mstr tok = mstr_empty(), it[3] = {g_w4_1k_csv, S(","), mstr_empty()};
        while (w4_old_iter_next(&tok, it)) acc += mstr_len(tok) + 1u;
    }
    return acc;
}
static size_t w4_each_1k_new(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) mstr_each(tok, g_w4_1k_csv, S(",")) acc += mstr_len(tok) + 1u;
    return acc;
}
static size_t w4_lines_1k_old(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) {
        mstr tok = mstr_empty(), it[3] = {g_w4_1k_lines, mstr_empty(), mstr_lines_mode_()};
        while (w4_old_iter_next(&tok, it)) acc += mstr_len(tok) + 1u;
    }
    return acc;
}
static size_t w4_lines_1k_new(long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) mstr_lines(ln, g_w4_1k_lines) acc += mstr_len(ln) + 1u;
    return acc;
}

/* W5: split (two-pass vs one-pass) */
static mstr g_w5_5k_csv;
static void build_w5(void)
{
    char buf[8192];
    size_t pos = 0, i;
    for (i = 0; i < 500; i++) {
        int len = sprintf(buf + pos, "f%03zu-%s%s", i, (i & 1) ? "alpha" : "beta-gamma", i + 1 < 500 ? "," : "");
        pos += (size_t)len;
    }
    g_w5_5k_csv = mstr_from_n(buf, pos);
}

static mstr *w5_two_pass_split(mstr s, mstr delim, size_t *count)
{
    size_t n = 0, k = 0;
    mstr tok = mstr_empty(), it[3];
    mstr *out;
    it[0] = s; it[1] = delim; it[2] = mstr_empty();
    while (mstr_iter_next_(&tok, it)) n++;
    out = (mstr *)mstr_scope_alloc(n * sizeof(mstr));
    it[0] = s; it[1] = delim; it[2] = mstr_empty();
    while (mstr_iter_next_(&tok, it)) out[k++] = tok;
    if (count) *count = n;
    return out;
}

static size_t w5_run_two_pass(mstr s, mstr delim, long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) mstr_scope {
        size_t n = 0, j;
        mstr *parts = w5_two_pass_split(s, delim, &n);
        for (j = 0; j < n; j++) acc += mstr_len(parts[j]) + 1u;
    }
    return acc;
}
static size_t w5_run_one_pass(mstr s, mstr delim, long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) mstr_scope {
        size_t n = 0, j;
        mstr *parts = mstr_split(s, delim, &n);
        for (j = 0; j < n; j++) acc += mstr_len(parts[j]) + 1u;
    }
    return acc;
}

static size_t w5_csv_old(long iters) { return w5_run_two_pass(g_csv_m, S(","), iters); }
static size_t w5_csv_new(long iters) { return w5_run_one_pass(g_csv_m, S(","), iters); }
static size_t w5_sso_old(long iters) { return w5_run_two_pass(g_w4_sso, S(","), iters); }
static size_t w5_sso_new(long iters) { return w5_run_one_pass(g_w4_sso, S(","), iters); }
static size_t w5_long_old(long iters) { return w5_run_two_pass(g_w4_long, S(","), iters); }
static size_t w5_long_new(long iters) { return w5_run_one_pass(g_w4_long, S(","), iters); }
static size_t w5_multi_old(long iters) { return w5_run_two_pass(g_w4_multi, S("::"), iters); }
static size_t w5_multi_new(long iters) { return w5_run_one_pass(g_w4_multi, S("::"), iters); }
static size_t w5_1k_old(long iters) { return w5_run_two_pass(g_w4_1k_csv, S(","), iters); }
static size_t w5_1k_new(long iters) { return w5_run_one_pass(g_w4_1k_csv, S(","), iters); }
static size_t w5_5k_old(long iters) { return w5_run_two_pass(g_w5_5k_csv, S(","), iters); }
static size_t w5_5k_new(long iters) { return w5_run_one_pass(g_w5_5k_csv, S(","), iters); }

/* ================= W6: mstr_trim (short vs long whitespace runs) ================= */
static char g_w6_no_ws[65];
static char g_w6_short_ws[56];
static char g_w6_long_ws[328];
static char g_w6_all_ws[1025];
static mstr g_w6_no_ws_m, g_w6_short_ws_m, g_w6_long_ws_m, g_w6_all_ws_m;

static void build_w6(void)
{
    static const char ws[6] = { ' ', '\t', '\n', '\v', '\f', '\r' };
    size_t i;
    memset(g_w6_no_ws, 'x', 64);
    g_w6_no_ws[64] = 0;
    g_w6_no_ws_m = mstr_from(g_w6_no_ws);

    for (i = 0; i < 4; i++) g_w6_short_ws[i] = ws[i];
    memset(g_w6_short_ws + 4, 'x', 40);
    for (i = 0; i < 4; i++) g_w6_short_ws[44 + i] = ws[i + 2];
    g_w6_short_ws[48] = 0;
    g_w6_short_ws_m = mstr_from(g_w6_short_ws);

    for (i = 0; i < 128; i++) g_w6_long_ws[i] = ws[i % 6];
    memset(g_w6_long_ws + 128, 'x', 64);
    for (i = 0; i < 128; i++) g_w6_long_ws[192 + i] = ws[(i + 3) % 6];
    g_w6_long_ws[320] = 0;
    g_w6_long_ws_m = mstr_from(g_w6_long_ws);

    for (i = 0; i < 1024; i++) g_w6_all_ws[i] = ws[i % 6];
    g_w6_all_ws[1024] = 0;
    g_w6_all_ws_m = mstr_from(g_w6_all_ws);
}

static size_t w6_scalar_trim(mstr s, long iters)
{
    const char *p = mstr_ptr(&s);
    size_t n = mstr_len(s), acc = 0;
    long i;
    for (i = 0; i < iters; i++) {
        size_t b = 0, e = n;
        while (b < e && (p[b] == ' ' || (p[b] >= '\t' && p[b] <= '\r'))) b++;
        while (e > b && (p[e - 1] == ' ' || (p[e - 1] >= '\t' && p[e - 1] <= '\r'))) e--;
        acc += (e - b) + 1u;
    }
    return acc;
}

static size_t w6_mstr_trim(mstr s, long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) {
        mstr t = mstr_trim(s);
        acc += mstr_len(t) + 1u;
    }
    return acc;
}

static size_t w6_no_ws_scalar(long iters) { return w6_scalar_trim(g_w6_no_ws_m, iters); }
static size_t w6_no_ws_simd(long iters) { return w6_mstr_trim(g_w6_no_ws_m, iters); }
static size_t w6_short_scalar(long iters) { return w6_scalar_trim(g_w6_short_ws_m, iters); }
static size_t w6_short_simd(long iters) { return w6_mstr_trim(g_w6_short_ws_m, iters); }
static size_t w6_long_scalar(long iters) { return w6_scalar_trim(g_w6_long_ws_m, iters); }
static size_t w6_long_simd(long iters) { return w6_mstr_trim(g_w6_long_ws_m, iters); }
static size_t w6_all_scalar(long iters) { return w6_scalar_trim(g_w6_all_ws_m, iters); }
static size_t w6_all_simd(long iters) { return w6_mstr_trim(g_w6_all_ws_m, iters); }

/* ================= W7: mstr_upper (scalar vs SWAR/SIMD) ================= */
static char g_w7_sso[24];
static char g_w7_nochg[1025];
static char g_w7_mix128[129];
static char g_w7_mix1k[1025];
static mstr g_w7_sso_m, g_w7_nochg_m, g_w7_mix128_m, g_w7_mix1k_m;

static void build_w7(void)
{
    static const char pat[] = "AbCdEfGhIjKlMnOpQrStUvWxYz012345";
    size_t i;
    for (i = 0; i < 20u; i++) g_w7_sso[i] = pat[i % (sizeof pat - 1u)];
    g_w7_sso[20] = 0;
    g_w7_sso_m = mstr_from(g_w7_sso);

    memset(g_w7_nochg, 'A', 1024);
    g_w7_nochg[1024] = 0;
    g_w7_nochg_m = mstr_from(g_w7_nochg);

    for (i = 0; i < 128u; i++) g_w7_mix128[i] = pat[i % (sizeof pat - 1u)];
    g_w7_mix128[128] = 0;
    g_w7_mix128_m = mstr_from(g_w7_mix128);

    for (i = 0; i < 1024u; i++) g_w7_mix1k[i] = pat[i % (sizeof pat - 1u)];
    g_w7_mix1k[1024] = 0;
    g_w7_mix1k_m = mstr_from(g_w7_mix1k);
}

static size_t w7_scalar_upper(mstr s, long iters)
{
    const char *p = mstr_ptr(&s);
    size_t n = mstr_len(s), acc = 0;
    long i;
    for (i = 0; i < iters; i++) {
        mstr_scope {
            size_t j, k;
            for (j = 0; j < n; j++)
                if ((unsigned)((unsigned char)p[j] - 'a') < 26u) break;
            if (j == n) {
                acc += n + 1u;
            } else {
                char buf[1025];
                for (k = 0; k < n; k++) {
                    unsigned char c = (unsigned char)p[k];
                    buf[k] = ((unsigned)(c - 'a') < 26u) ? (char)(c ^ 0x20u) : (char)c;
                }
                acc += mstr_len(mstr_from_n(buf, n)) + 1u;
            }
        }
    }
    return acc;
}

static size_t w7_mstr_upper(mstr s, long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) {
        mstr_scope {
            mstr u = mstr_upper(s);
            acc += mstr_len(u) + 1u;
        }
    }
    return acc;
}

static size_t w7_sso_scalar(long iters) { return w7_scalar_upper(g_w7_sso_m, iters); }
static size_t w7_sso_simd(long iters) { return w7_mstr_upper(g_w7_sso_m, iters); }
static size_t w7_nochg_scalar(long iters) { return w7_scalar_upper(g_w7_nochg_m, iters); }
static size_t w7_nochg_simd(long iters) { return w7_mstr_upper(g_w7_nochg_m, iters); }
static size_t w7_mix128_scalar(long iters) { return w7_scalar_upper(g_w7_mix128_m, iters); }
static size_t w7_mix128_simd(long iters) { return w7_mstr_upper(g_w7_mix128_m, iters); }
static size_t w7_mix1k_scalar(long iters) { return w7_scalar_upper(g_w7_mix1k_m, iters); }
static size_t w7_mix1k_simd(long iters) { return w7_mstr_upper(g_w7_mix1k_m, iters); }

/* ================= W8: mstr_find (memchr+memcmp vs LP-SIMD-Naive-search) ================= */
static char g_w8_hay[1025];
static mstr g_w8_hay_m;
static mstr g_w8_p4, g_w8_p16, g_w8_p40, g_w8_pabs;

static void build_w8(void)
{
    static const char text[] =
        "the quick brown fox jumps over the lazy dog and keeps running through the quiet forest ";
    size_t i, tlen = sizeof text - 1u;
    for (i = 0; i < 1024u; i++) g_w8_hay[i] = text[i % tlen];
    /* Plant unique match near the end */
    memcpy(g_w8_hay + 960u, "needle_4needle_16_pattern_xyz_0123456789", 40u);
    g_w8_hay[1024] = 0;
    g_w8_hay_m = mstr_from(g_w8_hay);
    g_w8_p4 = mstr_from("le_4");
    g_w8_p16 = mstr_from("needle_16_patter");
    g_w8_p40 = mstr_from("needle_4needle_16_pattern_xyz_0123456789");
    /* Absent pattern starting with 'e' (frequent in English text) */
    g_w8_pabs = mstr_from("e_absent_pattern");
}

static size_t w8_memchr_memcmp(mstr hay, mstr ndl, long iters)
{
    const char *h = mstr_ptr(&hay), *n = mstr_ptr(&ndl);
    size_t hl = mstr_len(hay), nl = mstr_len(ndl), acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        size_t i = 0, res = MSTR_NPOS;
        while (i + nl <= hl) {
            const char *hit = (const char *)memchr(h + i, (unsigned char)n[0], hl - nl - i + 1u);
            if (!hit) break;
            i = (size_t)(hit - h);
            if (memcmp(hit, n, nl) == 0) { res = i; break; }
            i++;
        }
        acc += res + 1u;
    }
    return acc;
}

static size_t w8_mstr_find(mstr hay, mstr ndl, long iters)
{
    size_t acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        acc += mstr_find_p(&hay, &ndl) + 1u;
    }
    return acc;
}

static size_t w8_p4_scalar(long iters) { return w8_memchr_memcmp(g_w8_hay_m, g_w8_p4, iters); }
static size_t w8_p4_simd(long iters) { return w8_mstr_find(g_w8_hay_m, g_w8_p4, iters); }
static size_t w8_p16_scalar(long iters) { return w8_memchr_memcmp(g_w8_hay_m, g_w8_p16, iters); }
static size_t w8_p16_simd(long iters) { return w8_mstr_find(g_w8_hay_m, g_w8_p16, iters); }
static size_t w8_p40_scalar(long iters) { return w8_memchr_memcmp(g_w8_hay_m, g_w8_p40, iters); }
static size_t w8_p40_simd(long iters) { return w8_mstr_find(g_w8_hay_m, g_w8_p40, iters); }
static size_t w8_pabs_scalar(long iters) { return w8_memchr_memcmp(g_w8_hay_m, g_w8_pabs, iters); }
static size_t w8_pabs_simd(long iters) { return w8_mstr_find(g_w8_hay_m, g_w8_pabs, iters); }

/* ================= W9: mstr_trim_case_replace_all (nested vs fused SIMD) ================= */
static char g_w9_sso[24];
static char g_w9_1k[1025];
static char g_w9_noop[1025];
static mstr g_w9_sso_m, g_w9_110_m, g_w9_1k_m, g_w9_noop_m;

static void build_w9(void)
{
    static const char pat[] = "  hello world test  ";
    size_t i;
    memcpy(g_w9_sso, pat, 21u);
    g_w9_sso_m = mstr_from(g_w9_sso);
    g_w9_110_m = mstr_from(W1_IN);

    memset(g_w9_1k, ' ', 8);
    for (i = 8u; i < 1016u; i++) g_w9_1k[i] = W1_IN[(i - 8u) % strlen(W1_IN)];
    memset(g_w9_1k + 1016u, ' ', 8);
    g_w9_1k[1024] = 0;
    g_w9_1k_m = mstr_from(g_w9_1k);

    memset(g_w9_noop, 'A', 1024);
    g_w9_noop[1024] = 0;
    g_w9_noop_m = mstr_from(g_w9_noop);
}

static size_t w9_nested(mstr s, long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) {
        mstr_scope {
            mstr r = mstr_replace_all(mstr_upper(mstr_trim(s)), S(" "), S("_"));
            acc += mstr_len(r) + 1u;
        }
    }
    return acc;
}

static size_t w9_fused(mstr s, long iters)
{
    size_t acc = 0;
    long i;
    for (i = 0; i < iters; i++) {
        mstr_scope {
            mstr r = mstr_trim_case_replace_all(s, MSTR_ASCII_UPPER, S(" "), S("_"));
            acc += mstr_len(r) + 1u;
        }
    }
    return acc;
}

static size_t w9_sso_nested(long iters) { return w9_nested(g_w9_sso_m, iters); }
static size_t w9_sso_fused(long iters) { return w9_fused(g_w9_sso_m, iters); }
static size_t w9_110_nested(long iters) { return w9_nested(g_w9_110_m, iters); }
static size_t w9_110_fused(long iters) { return w9_fused(g_w9_110_m, iters); }
static size_t w9_1k_nested(long iters) { return w9_nested(g_w9_1k_m, iters); }
static size_t w9_1k_fused(long iters) { return w9_fused(g_w9_1k_m, iters); }
static size_t w9_noop_nested(long iters) { return w9_nested(g_w9_noop_m, iters); }
static size_t w9_noop_fused(long iters) { return w9_fused(g_w9_noop_m, iters); }

/* ================= W10: mstr_rfind (scalar vs backward SIMD) ================= */
static char g_w10_hay[1025];
static mstr g_w10_hay_m;
static mstr g_w10_p1, g_w10_p4, g_w10_p16, g_w10_pabs;

static void build_w10(void)
{
    static const char text[] =
        "the quick brown fox jumps over the lazy dog and keeps running through the quiet forest ";
    size_t i, tlen = sizeof text - 1u;
    for (i = 0; i < 1024u; i++) g_w10_hay[i] = text[i % tlen];
    /* Plant unique matches near the beginning so backward search scans ~960 bytes */
    memcpy(g_w10_hay + 32u, "Zneedle_4needle_16_pattern", 26u);
    g_w10_hay[1024] = 0;
    g_w10_hay_m = mstr_from(g_w10_hay);
    g_w10_p1 = mstr_from("Z");
    g_w10_p4 = mstr_from("le_4");
    g_w10_p16 = mstr_from("needle_16_patter");
    /* Absent pattern starting with 'e' (frequent in English text) */
    g_w10_pabs = mstr_from("e_absent_pattern");
}

static size_t w10_scalar_rfind(mstr hay, mstr ndl, long iters)
{
    const char *h = mstr_ptr(&hay), *n = mstr_ptr(&ndl);
    size_t hl = mstr_len(hay), nl = mstr_len(ndl), acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        size_t i, res = MSTR_NPOS;
        if (nl == 0) {
            res = hl;
        } else if (nl <= hl) {
            for (i = hl - nl + 1u; i-- > 0;) {
                if (h[i] == n[0] && memcmp(h + i, n, nl) == 0) { res = i; break; }
            }
        }
        acc += res + 1u;
    }
    return acc;
}

static size_t w10_mstr_rfind(mstr hay, mstr ndl, long iters)
{
    size_t acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        acc += mstr_rfind(hay, ndl) + 1u;
    }
    return acc;
}

static size_t w10_p1_scalar(long iters) { return w10_scalar_rfind(g_w10_hay_m, g_w10_p1, iters); }
static size_t w10_p1_simd(long iters) { return w10_mstr_rfind(g_w10_hay_m, g_w10_p1, iters); }
static size_t w10_p4_scalar(long iters) { return w10_scalar_rfind(g_w10_hay_m, g_w10_p4, iters); }
static size_t w10_p4_simd(long iters) { return w10_mstr_rfind(g_w10_hay_m, g_w10_p4, iters); }
static size_t w10_p16_scalar(long iters) { return w10_scalar_rfind(g_w10_hay_m, g_w10_p16, iters); }
static size_t w10_p16_simd(long iters) { return w10_mstr_rfind(g_w10_hay_m, g_w10_p16, iters); }
static size_t w10_pabs_scalar(long iters) { return w10_scalar_rfind(g_w10_hay_m, g_w10_pabs, iters); }
static size_t w10_pabs_simd(long iters) { return w10_mstr_rfind(g_w10_hay_m, g_w10_pabs, iters); }

/* ================= W11: mstr_replace_all (fl==1, tl==1: scalar vs SIMD) ================= */
static char g_w11_sso[24];
static char g_w11_nomatch[1025];
static char g_w11_one[1025];
static char g_w11_many[1025];
static mstr g_w11_sso_m, g_w11_nomatch_m, g_w11_one_m, g_w11_many_m;

static void build_w11(void)
{
    size_t i;
    memcpy(g_w11_sso, "a,b,c,d,e,f,g,h,i,j", 20u);
    g_w11_sso_m = mstr_from(g_w11_sso);

    memset(g_w11_nomatch, 'x', 1024u);
    g_w11_nomatch[1024] = 0;
    g_w11_nomatch_m = mstr_from(g_w11_nomatch);

    memset(g_w11_one, 'x', 1024u);
    g_w11_one[512] = ',';
    g_w11_one[1024] = 0;
    g_w11_one_m = mstr_from(g_w11_one);

    for (i = 0; i < 1024u; i++) g_w11_many[i] = (i % 8u == 0u) ? ',' : (char)('a' + (i % 26u));
    g_w11_many[1024] = 0;
    g_w11_many_m = mstr_from(g_w11_many);
}

static size_t w11_scalar_replace_1b(mstr s, char f, char t, long iters)
{
    const char *sp = mstr_ptr(&s);
    size_t sl = mstr_len(s), acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        mstr_scope {
            size_t k, count = 0;
            for (k = 0; k < sl; k++) count += (sp[k] == f);
            if (count == 0) {
                acc += mstr_len(s) + (size_t)(unsigned char)sp[0];
            } else {
                mstr out = mstr_from_n(sp, sl);
                char *d = (char *)mstr_ptr(&out);
                for (k = 0; k < sl; k++) d[k] = (sp[k] == f) ? t : sp[k];
                acc += mstr_len(out) + (size_t)(unsigned char)d[0];
            }
        }
    }
    return acc;
}

static size_t w11_simd_replace_1b(mstr s, long iters)
{
    mstr from = mstr_from(","), to = mstr_from(";");
    size_t acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        mstr_scope {
            mstr out = mstr_replace_all(s, from, to);
            acc += mstr_len(out) + (size_t)(unsigned char)mstr_ptr(&out)[0];
        }
    }
    return acc;
}

static size_t w11_sso_scalar(long iters) { return w11_scalar_replace_1b(g_w11_sso_m, ',', ';', iters); }
static size_t w11_sso_simd(long iters) { return w11_simd_replace_1b(g_w11_sso_m, iters); }
static size_t w11_nomatch_scalar(long iters) { return w11_scalar_replace_1b(g_w11_nomatch_m, ',', ';', iters); }
static size_t w11_nomatch_simd(long iters) { return w11_simd_replace_1b(g_w11_nomatch_m, iters); }
static size_t w11_one_scalar(long iters) { return w11_scalar_replace_1b(g_w11_one_m, ',', ';', iters); }
static size_t w11_one_simd(long iters) { return w11_simd_replace_1b(g_w11_one_m, iters); }
static size_t w11_many_scalar(long iters) { return w11_scalar_replace_1b(g_w11_many_m, ',', ';', iters); }
static size_t w11_many_simd(long iters) { return w11_simd_replace_1b(g_w11_many_m, iters); }

/* ================= W12: multi-KB and out-of-cache workloads ================= */
#define W12_16K (16u * 1024u)
#define W12_64K (64u * 1024u)
#define W12_OOC_SLOTS 8192u
#define W12_OOC_STRIDE 4096u /* 32 MB total working set (> LLC) */

static char g_w12_16k[W12_16K + 1u];
static char g_w12_64k[W12_64K + 1u];
static char *g_w12_ooc_buf;
static mstr g_w12_16k_m, g_w12_64k_m;
static mstr g_w12_ooc_m[W12_OOC_SLOTS];

static void build_w12(void)
{
    size_t i;
    for (i = 0; i < W12_16K; i++) {
        if (i < 32u || i >= W12_16K - 32u) g_w12_16k[i] = ' ';
        else if (i % 19u == 0u) g_w12_16k[i] = ',';
        else g_w12_16k[i] = (i & 1u) ? (char)('a' + (i % 26u)) : (char)('A' + (i % 26u));
    }
    g_w12_16k[W12_16K] = 0;
    g_w12_16k_m = mstr_from(g_w12_16k);

    for (i = 0; i < W12_64K; i++) {
        if (i < 48u || i >= W12_64K - 48u) g_w12_64k[i] = ' ';
        else if (i % 23u == 0u) g_w12_64k[i] = ',';
        else g_w12_64k[i] = (i & 1u) ? (char)('a' + (i % 26u)) : (char)('A' + (i % 26u));
    }
    g_w12_64k[W12_64K] = 0;
    g_w12_64k_m = mstr_from(g_w12_64k);

    g_w12_ooc_buf = (char *)malloc((size_t)W12_OOC_SLOTS * W12_OOC_STRIDE);
    if (!g_w12_ooc_buf) abort();
    for (i = 0; i < W12_OOC_SLOTS; i++) {
        char *p = g_w12_ooc_buf + i * W12_OOC_STRIDE;
        size_t j;
        for (j = 0; j < W12_OOC_STRIDE - 1u; j++) {
            p[j] = (j % 17u == 0u) ? ',' : (char)('a' + ((i + j) % 26u));
        }
        p[W12_OOC_STRIDE - 1u] = 0;
        g_w12_ooc_m[i] = mstr_make_long_(MSTR_STATIC, p, W12_OOC_STRIDE - 1u, 0, 0);
    }
}

static size_t w12_scalar_upper_m(mstr s, long iters)
{
    const char *sp = mstr_ptr(&s);
    size_t sl = mstr_len(s), acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        mstr_scope {
            mstr out = mstr_from_n(sp, sl);
            char *d = (char *)mstr_ptr(&out);
            size_t k;
            for (k = 0; k < sl; k++) d[k] = up(sp[k]);
            acc += mstr_len(out) + (size_t)(unsigned char)d[0];
        }
    }
    return acc;
}

static size_t w12_simd_upper_m(mstr s, long iters)
{
    size_t acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        mstr_scope {
            mstr out = mstr_upper(s);
            acc += mstr_len(out) + (size_t)(unsigned char)mstr_ptr(&out)[0];
        }
    }
    return acc;
}

static size_t w12_scalar_fused_m(mstr s, long iters)
{
    const char *sp = mstr_ptr(&s);
    size_t sl = mstr_len(s), acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        mstr_scope {
            size_t b = 0, e = sl, n, k;
            while (b < e && ws(sp[b])) b++;
            while (e > b && ws(sp[e - 1u])) e--;
            n = e - b;
            mstr out = mstr_from_n(sp + b, n);
            char *d = (char *)mstr_ptr(&out);
            for (k = 0; k < n; k++) {
                char c = up(sp[b + k]);
                d[k] = (c == ',') ? ';' : c;
            }
            acc += mstr_len(out) + (size_t)(unsigned char)d[0];
        }
    }
    return acc;
}

static size_t w12_simd_fused_m(mstr s, long iters)
{
    mstr from = mstr_from(","), to = mstr_from(";");
    size_t acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        mstr_scope {
            mstr out = mstr_trim_case_replace_all(s, MSTR_ASCII_UPPER, from, to);
            acc += mstr_len(out) + (size_t)(unsigned char)mstr_ptr(&out)[0];
        }
    }
    return acc;
}

static size_t w12_16k_upper_scalar(long iters) { return w12_scalar_upper_m(g_w12_16k_m, iters); }
static size_t w12_16k_upper_simd(long iters) { return w12_simd_upper_m(g_w12_16k_m, iters); }
static size_t w12_64k_upper_scalar(long iters) { return w12_scalar_upper_m(g_w12_64k_m, iters); }
static size_t w12_64k_upper_simd(long iters) { return w12_simd_upper_m(g_w12_64k_m, iters); }
static size_t w12_16k_repl_scalar(long iters) { return w11_scalar_replace_1b(g_w12_16k_m, ',', ';', iters); }
static size_t w12_16k_repl_simd(long iters) { return w11_simd_replace_1b(g_w12_16k_m, iters); }
static size_t w12_64k_repl_scalar(long iters) { return w11_scalar_replace_1b(g_w12_64k_m, ',', ';', iters); }
static size_t w12_64k_repl_simd(long iters) { return w11_simd_replace_1b(g_w12_64k_m, iters); }
static size_t w12_16k_fused_scalar(long iters) { return w12_scalar_fused_m(g_w12_16k_m, iters); }
static size_t w12_16k_fused_simd(long iters) { return w12_simd_fused_m(g_w12_16k_m, iters); }
static size_t w12_64k_fused_scalar(long iters) { return w12_scalar_fused_m(g_w12_64k_m, iters); }
static size_t w12_64k_fused_simd(long iters) { return w12_simd_fused_m(g_w12_64k_m, iters); }

static size_t w12_ooc_upper_scalar(long iters)
{
    size_t acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        mstr s = g_w12_ooc_m[(size_t)rep & (W12_OOC_SLOTS - 1u)];
        const char *sp = mstr_ptr(&s);
        size_t sl = mstr_len(s), k;
        mstr_scope {
            mstr out = mstr_from_n(sp, sl);
            char *d = (char *)mstr_ptr(&out);
            for (k = 0; k < sl; k++) d[k] = up(sp[k]);
            acc += mstr_len(out) + (size_t)(unsigned char)d[0];
        }
    }
    return acc;
}

static size_t w12_ooc_upper_simd(long iters)
{
    size_t acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        mstr s = g_w12_ooc_m[(size_t)rep & (W12_OOC_SLOTS - 1u)];
        mstr_scope {
            mstr out = mstr_upper(s);
            acc += mstr_len(out) + (size_t)(unsigned char)mstr_ptr(&out)[0];
        }
    }
    return acc;
}

static size_t w12_ooc_repl_scalar(long iters)
{
    size_t acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        mstr s = g_w12_ooc_m[(size_t)rep & (W12_OOC_SLOTS - 1u)];
        const char *sp = mstr_ptr(&s);
        size_t sl = mstr_len(s), k;
        mstr_scope {
            mstr out = mstr_from_n(sp, sl);
            char *d = (char *)mstr_ptr(&out);
            for (k = 0; k < sl; k++) d[k] = (sp[k] == ',') ? ';' : sp[k];
            acc += mstr_len(out) + (size_t)(unsigned char)d[0];
        }
    }
    return acc;
}

static size_t w12_ooc_repl_simd(long iters)
{
    mstr from = mstr_from(","), to = mstr_from(";");
    size_t acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        mstr s = g_w12_ooc_m[(size_t)rep & (W12_OOC_SLOTS - 1u)];
        mstr_scope {
            mstr out = mstr_replace_all(s, from, to);
            acc += mstr_len(out) + (size_t)(unsigned char)mstr_ptr(&out)[0];
        }
    }
    return acc;
}

/* ================= W13: UTF-8 validation, counting, and slicing ================= */
static char g_w13_ascii_sso[24];
static char g_w13_ascii_1k[1025];
static char g_w13_ascii_16k[16385];
static char g_w13_mb_sso[24];
static char g_w13_mb_1k[1025];
static char g_w13_mb_16k[16385];
static mstr g_w13_ascii_sso_m, g_w13_ascii_1k_m, g_w13_ascii_16k_m;
static mstr g_w13_mb_sso_m, g_w13_mb_1k_m, g_w13_mb_16k_m;

static void fill_utf8_mb(char *dst, size_t cap)
{
    static const char seqs[][5] = {
        "a", "\xC3\xA9", "\xE2\x82\xAC", "\xF0\x9F\x9A\x80"
    };
    static const size_t lens[4] = {1u, 2u, 3u, 4u};
    size_t pos = 0, idx = 0;
    while (pos < cap) {
        size_t l = lens[idx & 3u];
        if (pos + l > cap) break;
        memcpy(dst + pos, seqs[idx & 3u], l);
        pos += l;
        idx++;
    }
    while (pos < cap) dst[pos++] = 'x';
    dst[cap] = 0;
}

static void build_w13(void)
{
    size_t i;
    memcpy(g_w13_ascii_sso, "hello utf-8 world!!", 20u);
    g_w13_ascii_sso_m = mstr_from(g_w13_ascii_sso);
    for (i = 0; i < 1024u; i++) g_w13_ascii_1k[i] = (char)('a' + (i % 26u));
    g_w13_ascii_1k[1024] = 0;
    g_w13_ascii_1k_m = mstr_from(g_w13_ascii_1k);
    for (i = 0; i < 16384u; i++) g_w13_ascii_16k[i] = (char)('a' + (i % 26u));
    g_w13_ascii_16k[16384] = 0;
    g_w13_ascii_16k_m = mstr_from(g_w13_ascii_16k);

    fill_utf8_mb(g_w13_mb_sso, 20u);
    g_w13_mb_sso_m = mstr_from(g_w13_mb_sso);
    fill_utf8_mb(g_w13_mb_1k, 1024u);
    g_w13_mb_1k_m = mstr_from(g_w13_mb_1k);
    fill_utf8_mb(g_w13_mb_16k, 16384u);
    g_w13_mb_16k_m = mstr_from(g_w13_mb_16k);
}

static int w13_ref_u8_valid(const unsigned char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned c = s[i];
        if (c <= 0x7Fu) { i++; continue; }
        if (c >= 0xC2u && c <= 0xDFu) {
            if (i + 1u < n && (s[i + 1u] & 0xC0u) == 0x80u) { i += 2u; continue; }
            return 0;
        }
        if (c == 0xE0u) {
            if (i + 2u < n && s[i + 1u] >= 0xA0u && s[i + 1u] <= 0xBFu && (s[i + 2u] & 0xC0u) == 0x80u) { i += 3u; continue; }
            return 0;
        }
        if ((c >= 0xE1u && c <= 0xECu) || c == 0xEEu || c == 0xEFu) {
            if (i + 2u < n && (s[i + 1u] & 0xC0u) == 0x80u && (s[i + 2u] & 0xC0u) == 0x80u) { i += 3u; continue; }
            return 0;
        }
        if (c == 0xEDu) {
            if (i + 2u < n && s[i + 1u] >= 0x80u && s[i + 1u] <= 0x9Fu && (s[i + 2u] & 0xC0u) == 0x80u) { i += 3u; continue; }
            return 0;
        }
        if (c == 0xF0u) {
            if (i + 3u < n && s[i + 1u] >= 0x90u && s[i + 1u] <= 0xBFu && (s[i + 2u] & 0xC0u) == 0x80u && (s[i + 3u] & 0xC0u) == 0x80u) { i += 4u; continue; }
            return 0;
        }
        if (c >= 0xF1u && c <= 0xF3u) {
            if (i + 3u < n && (s[i + 1u] & 0xC0u) == 0x80u && (s[i + 2u] & 0xC0u) == 0x80u && (s[i + 3u] & 0xC0u) == 0x80u) { i += 4u; continue; }
            return 0;
        }
        if (c == 0xF4u) {
            if (i + 3u < n && s[i + 1u] >= 0x80u && s[i + 1u] <= 0x8Fu && (s[i + 2u] & 0xC0u) == 0x80u && (s[i + 3u] & 0xC0u) == 0x80u) { i += 4u; continue; }
            return 0;
        }
        return 0;
    }
    return 1;
}

static size_t w13_scalar_valid(mstr s, long iters)
{
    const unsigned char *p = (const unsigned char *)mstr_ptr(&s);
    size_t n = mstr_len(s), acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) acc += (size_t)w13_ref_u8_valid(p, n);
    return acc;
}

static size_t w13_mstr_valid(mstr s, long iters)
{
    size_t acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) acc += (size_t)mstr_u8_valid(s);
    return acc;
}

static size_t w13_scalar_count(mstr s, long iters)
{
    const unsigned char *p = (const unsigned char *)mstr_ptr(&s);
    size_t n = mstr_len(s), acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) {
        size_t i, c = 0;
        for (i = 0; i < n; i++) c += ((p[i] & 0xC0u) != 0x80u);
        acc += c;
    }
    return acc;
}

static size_t w13_mstr_count(mstr s, long iters)
{
    size_t acc = 0;
    long rep;
    for (rep = 0; rep < iters; rep++) acc += mstr_u8_count(s);
    return acc;
}

static size_t w13_ascii_valid_sso_sc(long iters) { return w13_scalar_valid(g_w13_ascii_sso_m, iters); }
static size_t w13_ascii_valid_sso_m(long iters) { return w13_mstr_valid(g_w13_ascii_sso_m, iters); }
static size_t w13_ascii_valid_1k_sc(long iters) { return w13_scalar_valid(g_w13_ascii_1k_m, iters); }
static size_t w13_ascii_valid_1k_m(long iters) { return w13_mstr_valid(g_w13_ascii_1k_m, iters); }
static size_t w13_ascii_valid_16k_sc(long iters) { return w13_scalar_valid(g_w13_ascii_16k_m, iters); }
static size_t w13_ascii_valid_16k_m(long iters) { return w13_mstr_valid(g_w13_ascii_16k_m, iters); }
static size_t w13_mb_valid_sso_sc(long iters) { return w13_scalar_valid(g_w13_mb_sso_m, iters); }
static size_t w13_mb_valid_sso_m(long iters) { return w13_mstr_valid(g_w13_mb_sso_m, iters); }
static size_t w13_mb_valid_1k_sc(long iters) { return w13_scalar_valid(g_w13_mb_1k_m, iters); }
static size_t w13_mb_valid_1k_m(long iters) { return w13_mstr_valid(g_w13_mb_1k_m, iters); }
static size_t w13_mb_valid_16k_sc(long iters) { return w13_scalar_valid(g_w13_mb_16k_m, iters); }
static size_t w13_mb_valid_16k_m(long iters) { return w13_mstr_valid(g_w13_mb_16k_m, iters); }
static size_t w13_ascii_count_1k_sc(long iters) { return w13_scalar_count(g_w13_ascii_1k_m, iters); }
static size_t w13_ascii_count_1k_m(long iters) { return w13_mstr_count(g_w13_ascii_1k_m, iters); }
static size_t w13_mb_count_1k_sc(long iters) { return w13_scalar_count(g_w13_mb_1k_m, iters); }
static size_t w13_mb_count_1k_m(long iters) { return w13_mstr_count(g_w13_mb_1k_m, iters); }
static size_t w13_mb_count_16k_sc(long iters) { return w13_scalar_count(g_w13_mb_16k_m, iters); }
static size_t w13_mb_count_16k_m(long iters) { return w13_mstr_count(g_w13_mb_16k_m, iters); }

/* ================= W14: push/pull pipeline fusion allocation reduction ================= */
static size_t w14_nested_sso(void)
{
    size_t acc = 0;
    mstr_scope {
        mstr r = mstr_slice(mstr_cat(mstr_upper(mstr_repeat(S("seed"), 10000)), S("-end")), 39990, 40004);
        acc = mstr_len(r) + (size_t)(unsigned char)mstr_ptr(&r)[0];
    }
    return acc;
}
static size_t w14_pipe_sso(void)
{
    size_t acc = 0;
    mstr_scope {
        mstr r = MSTR_PIPE(S("seed"), mstr_repeat(10000), mstr_upper, mstr_cat(S("-end")), mstr_slice_range(39990, 40004));
        acc = mstr_len(r) + (size_t)(unsigned char)mstr_ptr(&r)[0];
    }
    return acc;
}
static size_t w14_nested_long(void)
{
    size_t acc = 0;
    mstr_scope {
        mstr r = mstr_slice(mstr_cat(mstr_upper(mstr_repeat(S("seed"), 10000)), S("-end")), 39960, 40004);
        acc = mstr_len(r) + (size_t)(unsigned char)mstr_ptr(&r)[0];
    }
    return acc;
}
static size_t w14_pipe_long(void)
{
    size_t acc = 0;
    mstr_scope {
        mstr r = MSTR_PIPE(S("seed"), mstr_repeat(10000), mstr_upper, mstr_cat(S("-end")), mstr_slice_range(39960, 40004));
        acc = mstr_len(r) + (size_t)(unsigned char)mstr_ptr(&r)[0];
    }
    return acc;
}
typedef size_t (*w14_fn)(void);

/* ================= W15: multi-op LUT fusion (nested vs MSTR_PIPE) ================= */
static size_t w15_nested(mstr s)
{
    size_t acc = 0;
    mstr_scope {
        mstr r = mstr_lower(mstr_replace_all(mstr_replace_all(mstr_upper(s), S(" "), S("_")), S("A"), S("@")));
        acc = mstr_len(r) + (size_t)(unsigned char)mstr_ptr(&r)[0];
    }
    return acc;
}
static size_t w15_pipe(mstr s)
{
    size_t acc = 0;
    mstr_scope {
        mstr r = MSTR_PIPE(s, mstr_upper, mstr_replace_all(S(" "), S("_")),
                           mstr_replace_all(S("A"), S("@")), mstr_lower);
        acc = mstr_len(r) + (size_t)(unsigned char)mstr_ptr(&r)[0];
    }
    return acc;
}
static size_t w15_sso_nested(void) { return w15_nested(g_w9_sso_m); }
static size_t w15_sso_pipe(void) { return w15_pipe(g_w9_sso_m); }
static size_t w15_110_nested(void) { return w15_nested(g_w9_110_m); }
static size_t w15_110_pipe(void) { return w15_pipe(g_w9_110_m); }
static size_t w15_1k_nested(void) { return w15_nested(g_w9_1k_m); }
static size_t w15_1k_pipe(void) { return w15_pipe(g_w9_1k_m); }

/* ================= harness ================= */
typedef size_t (*w1_fn)(const char *, char *, size_t);
typedef size_t (*w2_fn)(const char *);
typedef size_t (*w3_fn)(long);
typedef struct { const char *name; double ns, mallocs, bytes, bumps, bumpbytes, retained; } row;

/* W16: mstr_lcp (scalar byte-by-byte vs 8-byte XOR SWAR) */
static size_t w16_lcp_scalar_ref(const mstr *a, const mstr *b)
{
    size_t la = mstr_len(*a), lb = mstr_len(*b);
    size_t m = la < lb ? la : lb;
    const char *pa = mstr_ptr(a), *pb = mstr_ptr(b);
    size_t i = 0;
    while (i < m && pa[i] == pb[i]) i++;
    return i;
}

static mstr g_w16_sso_a[W3_N], g_w16_sso_b[W3_N];
static mstr g_w16_64_a[W3_N], g_w16_64_b[W3_N];
static mstr g_w16_1k_a[W3_N], g_w16_1k_b[W3_N];
static mstr g_w16_unaligned_a[W3_N], g_w16_unaligned_b[W3_N];

static void build_w16(void)
{
    int i;
    for (i = 0; i < W3_N; i++) {
        char sa[22], sb[22], la[64], lb[64];
        char buf_1k_a[1024], buf_1k_b[1024];
        char buf_ua_a[264], buf_ua_b[264];
        memset(sa, 'a' + (i & 7), 20);
        memcpy(sb, sa, 20);
        sb[17 + (i & 1)] ^= 1;
        g_w16_sso_a[i] = mstr_from_n(sa, 20);
        g_w16_sso_b[i] = mstr_from_n(sb, 20);

        memset(la, 'k' + (i & 7), 64);
        memcpy(lb, la, 64);
        lb[55 + (i & 7)] ^= 1;
        g_w16_64_a[i] = mstr_from_n(la, 64);
        g_w16_64_b[i] = mstr_from_n(lb, 64);

        memset(buf_1k_a, 'A' + (i & 7), sizeof buf_1k_a);
        memcpy(buf_1k_b, buf_1k_a, sizeof buf_1k_b);
        buf_1k_b[1000 + (i & 7)] ^= 1;
        g_w16_1k_a[i] = mstr_from_n(buf_1k_a, sizeof buf_1k_a);
        g_w16_1k_b[i] = mstr_from_n(buf_1k_b, sizeof buf_1k_b);

        memset(buf_ua_a, 'M' + (i & 7), sizeof buf_ua_a);
        memcpy(buf_ua_b, buf_ua_a, sizeof buf_ua_b);
        buf_ua_b[250 + (i & 7)] ^= 1;
        g_w16_unaligned_a[i] = mstr_slice(mstr_from_n(buf_ua_a, sizeof buf_ua_a), 3, 259);
        g_w16_unaligned_b[i] = mstr_slice(mstr_from_n(buf_ua_b, sizeof buf_ua_b), 3, 259);
    }
}

static size_t w16_sso_scalar(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += w16_lcp_scalar_ref(&g_w16_sso_a[i & (W3_N - 1)], &g_w16_sso_b[i & (W3_N - 1)]);
    return acc;
}
static size_t w16_sso_swar(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += mstr_lcp_p(&g_w16_sso_a[i & (W3_N - 1)], &g_w16_sso_b[i & (W3_N - 1)]);
    return acc;
}
static size_t w16_64_scalar(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += w16_lcp_scalar_ref(&g_w16_64_a[i & (W3_N - 1)], &g_w16_64_b[i & (W3_N - 1)]);
    return acc;
}
static size_t w16_64_swar(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += mstr_lcp_p(&g_w16_64_a[i & (W3_N - 1)], &g_w16_64_b[i & (W3_N - 1)]);
    return acc;
}
static size_t w16_1k_scalar(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += w16_lcp_scalar_ref(&g_w16_1k_a[i & (W3_N - 1)], &g_w16_1k_b[i & (W3_N - 1)]);
    return acc;
}
static size_t w16_1k_swar(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += mstr_lcp_p(&g_w16_1k_a[i & (W3_N - 1)], &g_w16_1k_b[i & (W3_N - 1)]);
    return acc;
}
static size_t w16_unaligned_scalar(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += w16_lcp_scalar_ref(&g_w16_unaligned_a[i & (W3_N - 1)], &g_w16_unaligned_b[i & (W3_N - 1)]);
    return acc;
}
static size_t w16_unaligned_swar(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += mstr_lcp_p(&g_w16_unaligned_a[i & (W3_N - 1)], &g_w16_unaligned_b[i & (W3_N - 1)]);
    return acc;
}

/* W17: mstr_set16 lookup (ordinary string-array scan vs mstr_lookup) */
static mstr g_w17_sso_items[16];
static mstr g_w17_long_items[16];
static mstr g_w17_sso_hit[W3_N], g_w17_sso_miss[W3_N];
static mstr g_w17_long_hit[W3_N], g_w17_long_miss[W3_N];
static mstr_set16 g_w17_sso_set, g_w17_long_set;

static size_t w17_array_lookup_ref(const mstr *items, size_t n, mstr key)
{
    size_t i;
    for (i = 0u; i < n; i++) {
        if (mstr_eq_p(&items[i], &key)) return i;
    }
    return MSTR_NPOS;
}

static void build_w17(void)
{
    int i;
    for (i = 0; i < 16; i++) {
        char sbuf[24], lbuf[64];
        int sn = snprintf(sbuf, sizeof sbuf, "sso-key-prefix-%02d", i);
        g_w17_sso_items[i] = mstr_from_n(sbuf, (size_t)sn);

        memset(lbuf, 'P', 56);
        snprintf(lbuf + 56, 8, "-%02d-end", i);
        g_w17_long_items[i] = mstr_from_n(lbuf, 63);
    }
    g_w17_sso_set = mstr_set16_build(g_w17_sso_items, 16);
    g_w17_long_set = mstr_set16_build(g_w17_long_items, 16);

    for (i = 0; i < W3_N; i++) {
        char sbuf[24], lbuf[64];
        int sn;
        g_w17_sso_hit[i] = g_w17_sso_items[i & 15];
        sn = snprintf(sbuf, sizeof sbuf, "sso-key-prefix-X%02d", i & 15);
        g_w17_sso_miss[i] = mstr_from_n(sbuf, (size_t)sn);

        g_w17_long_hit[i] = g_w17_long_items[i & 15];
        memset(lbuf, 'P', 56);
        snprintf(lbuf + 56, 8, "-X%02d-no", i & 15);
        g_w17_long_miss[i] = mstr_from_n(lbuf, 63);
    }
}

static size_t w17_sso_hit_arr(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += w17_array_lookup_ref(g_w17_sso_items, 16, g_w17_sso_hit[i & (W3_N - 1)]);
    return acc;
}
static size_t w17_sso_hit_set(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += mstr_lookup(&g_w17_sso_set, g_w17_sso_hit[i & (W3_N - 1)]);
    return acc;
}
static size_t w17_sso_miss_arr(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += (w17_array_lookup_ref(g_w17_sso_items, 16, g_w17_sso_miss[i & (W3_N - 1)]) != MSTR_NPOS);
    return acc;
}
static size_t w17_sso_miss_set(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += (mstr_lookup(&g_w17_sso_set, g_w17_sso_miss[i & (W3_N - 1)]) != MSTR_NPOS);
    return acc;
}
static size_t w17_long_hit_arr(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += w17_array_lookup_ref(g_w17_long_items, 16, g_w17_long_hit[i & (W3_N - 1)]);
    return acc;
}
static size_t w17_long_hit_set(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += mstr_lookup(&g_w17_long_set, g_w17_long_hit[i & (W3_N - 1)]);
    return acc;
}
static size_t w17_long_miss_arr(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += (w17_array_lookup_ref(g_w17_long_items, 16, g_w17_long_miss[i & (W3_N - 1)]) != MSTR_NPOS);
    return acc;
}
static size_t w17_long_miss_set(long iters)
{
    size_t acc = 0; long i;
    for (i = 0; i < iters; i++) acc += (mstr_lookup(&g_w17_long_set, g_w17_long_miss[i & (W3_N - 1)]) != MSTR_NPOS);
    return acc;
}

static row run_w14(const char *name, w14_fn f, long iters)
{
    row r;
    double best = 1e30;
    int rep;
    long i;
    unsigned long long m0, b0;
    mstr_stats s0;
    for (i = 0; i < 200; i++) g_sink += f();
    for (rep = 0; rep < 5; rep++) {
        double t0 = now_ns(), t1;
        for (i = 0; i < iters; i++) g_sink += f();
        t1 = now_ns();
        if ((t1 - t0) / (double)iters < best) best = (t1 - t0) / (double)iters;
    }
    m0 = g_mallocs; b0 = g_bytes; mstr_stats_reset_();
    for (i = 0; i < 100; i++) g_sink += f();
    s0 = mstr_stats_get_();
    r.name = name; r.ns = best;
    r.mallocs = (double)(g_mallocs - m0) / 100.0; r.bytes = (double)(g_bytes - b0) / 100.0;
    r.bumps = (double)s0.bumps / 100.0; r.bumpbytes = (double)s0.bytes / 100.0;
    r.retained = 0;
    return r;
}

static row run_w1(const char *name, w1_fn f, int is_mstr, size_t retained)
{
    row r;
    const long iters = 300000;
    double best = 1e30;
    int rep;
    long i;
    unsigned long long m0, b0;
    mstr_stats s0;
    for (i = 0; i < 20000; i++) g_sink += f(W1_IN, 0, 0); /* warm up (incl. arena chunk) */
    for (rep = 0; rep < 5; rep++) {
        double t0 = now_ns(), t1;
        for (i = 0; i < iters; i++) g_sink += f(W1_IN, 0, 0);
        t1 = now_ns();
        if ((t1 - t0) / (double)iters < best) best = (t1 - t0) / (double)iters;
    }
    m0 = g_mallocs; b0 = g_bytes; mstr_stats_reset_();
    for (i = 0; i < 1000; i++) g_sink += f(W1_IN, 0, 0);
    s0 = mstr_stats_get_();
    r.name = name; r.ns = best;
    r.mallocs = (double)(g_mallocs - m0) / 1000.0; r.bytes = (double)(g_bytes - b0) / 1000.0;
    r.bumps = is_mstr ? (double)s0.bumps / 1000.0 : 0; r.bumpbytes = is_mstr ? (double)s0.bytes / 1000.0 : 0;
    r.retained = (double)retained;
    return r;
}
static row run_w2(const char *name, w2_fn f, int is_mstr)
{
    row r;
    const long iters = 200000;
    double best = 1e30;
    int rep;
    long i;
    unsigned long long m0, b0;
    mstr_stats s0;
    for (i = 0; i < 10000; i++) g_sink += f(g_csv);
    for (rep = 0; rep < 5; rep++) {
        double t0 = now_ns(), t1;
        for (i = 0; i < iters; i++) g_sink += f(g_csv);
        t1 = now_ns();
        if ((t1 - t0) / (double)iters < best) best = (t1 - t0) / (double)iters;
    }
    m0 = g_mallocs; b0 = g_bytes; mstr_stats_reset_();
    for (i = 0; i < 1000; i++) g_sink += f(g_csv);
    s0 = mstr_stats_get_();
    r.name = name; r.ns = best;
    r.mallocs = (double)(g_mallocs - m0) / 1000.0; r.bytes = (double)(g_bytes - b0) / 1000.0;
    r.bumps = is_mstr ? (double)s0.bumps / 1000.0 : 0; r.bumpbytes = is_mstr ? (double)s0.bytes / 1000.0 : 0;
    r.retained = 0;
    return r;
}

typedef struct { const char *name; double val_ns, ptr_ns; } w3_row;

static w3_row run_w3(const char *name, w3_fn f_val, w3_fn f_ptr)
{
    w3_row r;
    const long iters = 2000000;
    double best_val = 1e30, best_ptr = 1e30;
    int rep;
    if (f_val(W3_N) != f_ptr(W3_N)) {
        fprintf(stderr, "W3 mismatch in %s (%zu vs %zu)\n", name, f_val(W3_N), f_ptr(W3_N));
        exit(1);
    }
    g_sink += f_val(20000);
    g_sink += f_ptr(20000);
    for (rep = 0; rep < 5; rep++) {
        double t0 = now_ns(), t1;
        g_sink += f_val(iters);
        t1 = now_ns();
        if ((t1 - t0) / (double)iters < best_val) best_val = (t1 - t0) / (double)iters;

        t0 = now_ns();
        g_sink += f_ptr(iters);
        t1 = now_ns();
        if ((t1 - t0) / (double)iters < best_ptr) best_ptr = (t1 - t0) / (double)iters;
    }
    r.name = name;
    r.val_ns = best_val;
    r.ptr_ns = best_ptr;
    return r;
}

static void print_w3(const w3_row *rows, int n, int md)
{
    int i;
    if (md) {
        printf("\n### W3: predicates (by-value vs pointer-based, LTO off)\n\n"
               "| predicate | by-value (ns/op) | pointer (ns/op) | speedup |\n|---|---:|---:|---:|\n");
        for (i = 0; i < n; i++)
            printf("| %s | %.2f | %.2f | %.2fx |\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    } else {
        printf("\nW3: predicates (by-value vs pointer-based)\n%-26s %12s %12s %10s\n",
               "predicate", "by-val ns", "ptr ns", "speedup");
        for (i = 0; i < n; i++)
            printf("%-26s %12.2f %12.2f %9.2fx\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    }
}

static w3_row run_w4_n(const char *name, w3_fn f_old, w3_fn f_new, long iters)
{
    w3_row r;
    double best_old = 1e30, best_new = 1e30;
    int rep;
    if (f_old(4) != f_new(4)) {
        fprintf(stderr, "W4 mismatch in %s (%zu vs %zu)\n", name, f_old(4), f_new(4));
        exit(1);
    }
    g_sink += f_old(iters / 20 > 0 ? iters / 20 : 1);
    g_sink += f_new(iters / 20 > 0 ? iters / 20 : 1);
    for (rep = 0; rep < 5; rep++) {
        double t0 = now_ns(), t1;
        g_sink += f_old(iters);
        t1 = now_ns();
        if ((t1 - t0) / (double)iters < best_old) best_old = (t1 - t0) / (double)iters;

        t0 = now_ns();
        g_sink += f_new(iters);
        t1 = now_ns();
        if ((t1 - t0) / (double)iters < best_new) best_new = (t1 - t0) / (double)iters;
    }
    r.name = name;
    r.val_ns = best_old;
    r.ptr_ns = best_new;
    return r;
}

static w3_row run_w4(const char *name, w3_fn f_old, w3_fn f_new)
{
    return run_w4_n(name, f_old, f_new, 200000);
}

static void print_w4(const w3_row *rows, int n, int md)
{
    int i;
    if (md) {
        printf("\n### W4: iteration (old vs cursor-based)\n\n"
               "| workload | old (ns/op) | cursor (ns/op) | speedup |\n|---|---:|---:|---:|\n");
        for (i = 0; i < n; i++)
            printf("| %s | %.1f | %.1f | %.2fx |\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    } else {
        printf("\nW4: iteration (old vs cursor-based)\n%-26s %12s %12s %10s\n",
               "workload", "old ns", "cursor ns", "speedup");
        for (i = 0; i < n; i++)
            printf("%-26s %12.1f %12.1f %9.2fx\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    }
}

static void print_w5(const w3_row *rows, int n, int md)
{
    int i;
    if (md) {
        printf("\n### W5: mstr_split (two-pass vs one-pass)\n\n"
               "| workload | two-pass (ns/op) | one-pass (ns/op) | speedup |\n|---|---:|---:|---:|\n");
        for (i = 0; i < n; i++)
            printf("| %s | %.1f | %.1f | %.2fx |\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    } else {
        printf("\nW5: mstr_split (two-pass vs one-pass)\n%-26s %12s %12s %10s\n",
               "workload", "two-pass ns", "one-pass ns", "speedup");
        for (i = 0; i < n; i++)
            printf("%-26s %12.1f %12.1f %9.2fx\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    }
}

static void print_w6(const w3_row *rows, int n, int md)
{
    int i;
    if (md) {
        printf("\n### W6: mstr_trim (short vs long whitespace runs)\n\n"
               "| workload | scalar (ns/op) | mstr_trim (ns/op) | speedup |\n|---|---:|---:|---:|\n");
        for (i = 0; i < n; i++)
            printf("| %s | %.1f | %.1f | %.2fx |\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    } else {
        printf("\nW6: mstr_trim (short vs long whitespace runs)\n%-26s %12s %12s %10s\n",
               "workload", "scalar ns", "mstr_trim ns", "speedup");
        for (i = 0; i < n; i++)
            printf("%-26s %12.1f %12.1f %9.2fx\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    }
}

static void print_w7(const w3_row *rows, int n, int md)
{
    int i;
    if (md) {
        printf("\n### W7: mstr_upper (scalar vs SWAR/SIMD)\n\n"
               "| workload | scalar (ns/op) | mstr_upper (ns/op) | speedup |\n|---|---:|---:|---:|\n");
        for (i = 0; i < n; i++)
            printf("| %s | %.1f | %.1f | %.2fx |\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    } else {
        printf("\nW7: mstr_upper (scalar vs SWAR/SIMD)\n%-26s %12s %12s %10s\n",
               "workload", "scalar ns", "mstr_upper ns", "speedup");
        for (i = 0; i < n; i++)
            printf("%-26s %12.1f %12.1f %9.2fx\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    }
}

static void print_w8(const w3_row *rows, int n, int md)
{
    int i;
    if (md) {
        printf("\n### W8: mstr_find (memchr+memcmp vs LP-SIMD-Naive-search)\n\n"
               "| workload | memchr+memcmp (ns/op) | mstr_find (ns/op) | speedup |\n|---|---:|---:|---:|\n");
        for (i = 0; i < n; i++)
            printf("| %s | %.1f | %.1f | %.2fx |\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    } else {
        printf("\nW8: mstr_find (memchr+memcmp vs LP-SIMD-Naive-search)\n%-26s %12s %12s %10s\n",
               "workload", "memchr ns", "mstr_find ns", "speedup");
        for (i = 0; i < n; i++)
            printf("%-26s %12.1f %12.1f %9.2fx\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    }
}

static void print_w9(const w3_row *rows, int n, int md)
{
    int i;
    if (md) {
        printf("\n### W9: mstr_trim_case_replace_all (nested vs fused SIMD)\n\n"
               "| workload | nested (ns/op) | fused (ns/op) | speedup |\n|---|---:|---:|---:|\n");
        for (i = 0; i < n; i++)
            printf("| %s | %.1f | %.1f | %.2fx |\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    } else {
        printf("\nW9: mstr_trim_case_replace_all (nested vs fused SIMD)\n%-26s %12s %12s %10s\n",
               "workload", "nested ns", "fused ns", "speedup");
        for (i = 0; i < n; i++)
            printf("%-26s %12.1f %12.1f %9.2fx\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    }
}

static void print_w10(const w3_row *rows, int n, int md)
{
    int i;
    if (md) {
        printf("\n### W10: mstr_rfind (scalar vs backward SIMD)\n\n"
               "| workload | scalar (ns/op) | mstr_rfind (ns/op) | speedup |\n|---|---:|---:|---:|\n");
        for (i = 0; i < n; i++)
            printf("| %s | %.1f | %.1f | %.2fx |\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    } else {
        printf("\nW10: mstr_rfind (scalar vs backward SIMD)\n%-26s %12s %12s %10s\n",
               "workload", "scalar ns", "mstr_rfind ns", "speedup");
        for (i = 0; i < n; i++)
            printf("%-26s %12.1f %12.1f %9.2fx\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    }
}

static void print_w11(const w3_row *rows, int n, int md)
{
    int i;
    if (md) {
        printf("\n### W11: mstr_replace_all (fl==1, tl==1: scalar vs SIMD)\n\n"
               "| workload | scalar (ns/op) | mstr_replace_all (ns/op) | speedup |\n|---|---:|---:|---:|\n");
        for (i = 0; i < n; i++)
            printf("| %s | %.1f | %.1f | %.2fx |\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    } else {
        printf("\nW11: mstr_replace_all (fl==1, tl==1: scalar vs SIMD)\n%-26s %12s %16s %10s\n",
               "workload", "scalar ns", "replace_all ns", "speedup");
        for (i = 0; i < n; i++)
            printf("%-26s %12.1f %16.1f %9.2fx\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    }
}

static void print_w12(const w3_row *rows, int n, int md)
{
    int i;
    if (md) {
        printf("\n### W12: multi-KB and out-of-cache (scalar vs mstr SIMD)\n\n"
               "| workload | scalar (ns/op) | mstr (ns/op) | speedup |\n|---|---:|---:|---:|\n");
        for (i = 0; i < n; i++)
            printf("| %s | %.1f | %.1f | %.2fx |\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    } else {
        printf("\nW12: multi-KB and out-of-cache (scalar vs mstr SIMD)\n%-26s %12s %12s %10s\n",
               "workload", "scalar ns", "mstr ns", "speedup");
        for (i = 0; i < n; i++)
            printf("%-26s %12.1f %12.1f %9.2fx\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    }
}

static void print_w13(const w3_row *rows, int n, int md)
{
    int i;
    if (md) {
        printf("\n### W13: UTF-8 validation and counting (scalar vs mstr)\n\n"
               "| workload | scalar (ns/op) | mstr (ns/op) | speedup |\n|---|---:|---:|---:|\n");
        for (i = 0; i < n; i++)
            printf("| %s | %.1f | %.1f | %.2fx |\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    } else {
        printf("\nW13: UTF-8 validation and counting (scalar vs mstr)\n%-26s %12s %12s %10s\n",
               "workload", "scalar ns", "mstr ns", "speedup");
        for (i = 0; i < n; i++)
            printf("%-26s %12.1f %12.1f %9.2fx\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    }
}

static void print_w16(const w3_row *rows, int n, int md)
{
    int i;
    if (md) {
        printf("\n### W16: mstr_lcp (scalar vs 8-byte XOR SWAR)\n\n"
               "| workload | scalar (ns/op) | swar (ns/op) | speedup |\n|---|---:|---:|---:|\n");
        for (i = 0; i < n; i++)
            printf("| %s | %.1f | %.1f | %.2fx |\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    } else {
        printf("\nW16: mstr_lcp (scalar vs 8-byte XOR SWAR)\n%-26s %12s %12s %10s\n",
               "workload", "scalar ns", "swar ns", "speedup");
        for (i = 0; i < n; i++)
            printf("%-26s %12.1f %12.1f %9.2fx\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    }
}

static void print_w17(const w3_row *rows, int n, int md)
{
    int i;
    if (md) {
        printf("\n### W17: mstr_set16 lookup (string-array vs mstr_set16)\n\n"
               "| workload | array (ns/op) | set16 (ns/op) | speedup |\n|---|---:|---:|---:|\n");
        for (i = 0; i < n; i++)
            printf("| %s | %.1f | %.1f | %.2fx |\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    } else {
        printf("\nW17: mstr_set16 lookup (string-array vs mstr_set16)\n%-26s %12s %12s %10s\n",
               "workload", "array ns", "set16 ns", "speedup");
        for (i = 0; i < n; i++)
            printf("%-26s %12.1f %12.1f %9.2fx\n", rows[i].name, rows[i].val_ns, rows[i].ptr_ns,
                   rows[i].val_ns / rows[i].ptr_ns);
    }
}

static void print_rows(const char *title, const row *rows, int n, int md, int with_retained)
{
    int i;
    if (md) {
        printf("\n### %s\n\n| implementation | malloc calls/op | bytes malloc'd/op | arena bumps/op | arena bytes/op |%s ns/op |\n|---|---:|---:|---:|---:|%s---:|\n",
               title, with_retained ? " arena bytes held after chain |" : "", with_retained ? "---:|" : "");
        for (i = 0; i < n; i++) {
            printf("| %s | %.2f | %.0f | %.2f | %.0f |", rows[i].name, rows[i].mallocs, rows[i].bytes, rows[i].bumps, rows[i].bumpbytes);
            if (with_retained) { if (rows[i].retained > 0) printf(" %.0f |", rows[i].retained); else printf(" - |"); }
            printf(" %.0f |\n", rows[i].ns);
        }
    } else {
        printf("\n%s\n%-26s %10s %12s %10s %12s %10s\n", title, "implementation", "malloc/op", "bytes/op", "bumps/op", "bumpB/op", "ns/op");
        for (i = 0; i < n; i++)
            printf("%-26s %10.2f %12.0f %10.2f %12.0f %10.0f\n", rows[i].name, rows[i].mallocs, rows[i].bytes, rows[i].bumps, rows[i].bumpbytes, rows[i].ns);
    }
}

int main(int argc, char **argv)
{
    int md = argc > 1 && strcmp(argv[1], "--md") == 0;
    mstr_allocator a;
    char ref[512], got[512];
    size_t rn, gn, i;
    row r1[6], r2[6], r14[4], r15[6];
    w3_row r3[6], r4[7], r5[6], r6[4], r7[4], r8[4], r9[4], r10[4], r11[4], r12[8], r13[9], r16[4], r17[4];
    w1_fn f1[6] = {w1_malloc_steps, w1_malloc_fused, w1_sds, w1_mstr_nested, w1_mstr_pipe, w1_mstr_fused};
    w2_fn f2[6] = {w2_mstr_each, w2_mstr_each_prebuilt, w2_mstr_split, w2_sds, w2_malloc_dup, w2_malloc_scan};

    a.alloc = m_alloc; a.realloc = m_realloc; a.free = m_free; a.ctx = 0;
    mstr_set_allocator(a);
    build_csv();
    g_csv_m = mstr_from(g_csv);
    build_w3();
    build_w4();
    build_w5();
    build_w6();
    build_w7();
    build_w8();
    build_w9();
    build_w10();
    build_w11();
    build_w12();
    build_w13();
    build_w16();
    build_w17();

    /* all implementations must agree before anything is timed */
    rn = w1_malloc_fused(W1_IN, ref, sizeof ref);
    for (i = 0; i < 6; i++) {
        gn = f1[i](W1_IN, got, sizeof got);
        if (gn != rn || memcmp(ref, got, rn + 1) != 0) { fprintf(stderr, "W1 mismatch in impl %zu\n", i); return 1; }
    }
    for (i = 1; i < 6; i++)
        if (f2[i](g_csv) != f2[0](g_csv)) { fprintf(stderr, "W2 mismatch in impl %zu (%zu vs %zu)\n", i, f2[i](g_csv), f2[0](g_csv)); return 1; }
    if (!md) printf("all implementations agree: W1 -> \"%s\" (%zu bytes); W2 sum of trimmed field lengths = %zu\n", ref, rn, f2[0](g_csv));

    r1[0] = run_w1("malloc, step by step", f1[0], 0, 0);
    r1[1] = run_w1("malloc, fused loop", f1[1], 0, 0);
    r1[2] = run_w1("SDS (in place)", f1[2], 0, 0);
    r1[3] = run_w1("mstr, nested calls", f1[3], 1, w1_retained(0));
    r1[4] = run_w1("mstr, MSTR_PIPE", f1[4], 1, w1_retained(1));
    r1[5] = run_w1("mstr, fused transform", f1[5], 1, w1_retained_transform());
    r2[0] = run_w2("mstr_each, from char*", f2[0], 1);
    r2[1] = run_w2("mstr_each, input is mstr", f2[1], 1);
    r2[2] = run_w2("mstr_split", f2[2], 1);
    r2[3] = run_w2("SDS sdssplitlen", f2[3], 0);
    r2[4] = run_w2("malloc, strdup fields", f2[4], 0);
    r2[5] = run_w2("malloc, pointer scan", f2[5], 0);
    print_rows("W1: trim + upper + replace (110-byte line)", r1, 6, md, 1);
    print_rows("W2: split a 20-field CSV line and sum trimmed lengths", r2, 6, md, 0);
    r3[0] = run_w3("eq (20B SSO)", w3_eq_sso_val, w3_eq_sso_ptr);
    r3[1] = run_w3("eq (64B REGION)", w3_eq_long_val, w3_eq_long_ptr);
    r3[2] = run_w3("eq (64B len mismatch)", w3_eq_lenmm_val, w3_eq_lenmm_ptr);
    r3[3] = run_w3("cmp (20B SSO)", w3_cmp_sso_val, w3_cmp_sso_ptr);
    r3[4] = run_w3("cmp (64B REGION)", w3_cmp_long_val, w3_cmp_long_ptr);
    r3[5] = run_w3("find (110B hay, 6B ndl)", w3_find_long_val, w3_find_long_ptr);
    print_w3(r3, 6, md);
    r4[0] = run_w4("each: 20-field CSV (1B)", w4_each_csv_old, w4_each_csv_new);
    r4[1] = run_w4("each: SSO <=22B (1B)", w4_each_sso_old, w4_each_sso_new);
    r4[2] = run_w4("each: long >22B tokens", w4_each_long_old, w4_each_long_new);
    r4[3] = run_w4("each: multi-byte delim", w4_each_multi_old, w4_each_multi_new);
    r4[4] = run_w4("lines: mixed \\n / \\r\\n", w4_lines_old, w4_lines_new);
    r4[5] = run_w4("each: ~1.3KB CSV (1B)", w4_each_1k_old, w4_each_1k_new);
    r4[6] = run_w4("lines: ~1.1KB (\\n/\\r\\n)", w4_lines_1k_old, w4_lines_1k_new);
    print_w4(r4, 7, md);
    r5[0] = run_w4("split: 20-field CSV (1B)", w5_csv_old, w5_csv_new);
    r5[1] = run_w4("split: SSO <=22B (1B)", w5_sso_old, w5_sso_new);
    r5[2] = run_w4("split: long >22B tokens", w5_long_old, w5_long_new);
    r5[3] = run_w4("split: multi-byte delim", w5_multi_old, w5_multi_new);
    r5[4] = run_w4("split: ~1.3KB CSV (120)", w5_1k_old, w5_1k_new);
    r5[5] = run_w4("split: ~5.5KB CSV (500)", w5_5k_old, w5_5k_new);
    print_w5(r5, 6, md);
    r6[0] = run_w4("trim: 0 ws (O(1) edge)", w6_no_ws_scalar, w6_no_ws_simd);
    r6[1] = run_w4("trim: short ws (4B+4B)", w6_short_scalar, w6_short_simd);
    r6[2] = run_w4("trim: long ws (128B+128B)", w6_long_scalar, w6_long_simd);
    r6[3] = run_w4("trim: all ws (1KB)", w6_all_scalar, w6_all_simd);
    print_w6(r6, 4, md);
    r7[0] = run_w4("upper: SSO (20B)", w7_sso_scalar, w7_sso_simd);
    r7[1] = run_w4("upper: no change (1KB)", w7_nochg_scalar, w7_nochg_simd);
    r7[2] = run_w4("upper: mixed (128B)", w7_mix128_scalar, w7_mix128_simd);
    r7[3] = run_w4("upper: mixed (1KB)", w7_mix1k_scalar, w7_mix1k_simd);
    print_w7(r7, 4, md);
    r8[0] = run_w4("find: 4B in 1KB", w8_p4_scalar, w8_p4_simd);
    r8[1] = run_w4("find: 16B in 1KB", w8_p16_scalar, w8_p16_simd);
    r8[2] = run_w4("find: 40B in 1KB", w8_p40_scalar, w8_p40_simd);
    r8[3] = run_w4("find: absent 16B in 1KB", w8_pabs_scalar, w8_pabs_simd);
    print_w8(r8, 4, md);
    r9[0] = run_w4("fused: SSO (20B)", w9_sso_nested, w9_sso_fused);
    r9[1] = run_w4("fused: 110B line", w9_110_nested, w9_110_fused);
    r9[2] = run_w4("fused: 1KB line", w9_1k_nested, w9_1k_fused);
    r9[3] = run_w4("fused: 1KB no-op", w9_noop_nested, w9_noop_fused);
    print_w9(r9, 4, md);
    r10[0] = run_w4("rfind: 1B in 1KB", w10_p1_scalar, w10_p1_simd);
    r10[1] = run_w4("rfind: 4B in 1KB", w10_p4_scalar, w10_p4_simd);
    r10[2] = run_w4("rfind: 16B in 1KB", w10_p16_scalar, w10_p16_simd);
    r10[3] = run_w4("rfind: absent 16B in 1KB", w10_pabs_scalar, w10_pabs_simd);
    print_w10(r10, 4, md);
    r11[0] = run_w4("replace_1b: SSO (20B)", w11_sso_scalar, w11_sso_simd);
    r11[1] = run_w4("replace_1b: no match (1KB)", w11_nomatch_scalar, w11_nomatch_simd);
    r11[2] = run_w4("replace_1b: 1 match (1KB)", w11_one_scalar, w11_one_simd);
    r11[3] = run_w4("replace_1b: many (1KB)", w11_many_scalar, w11_many_simd);
    print_w11(r11, 4, md);
    r12[0] = run_w4_n("upper: 16KB", w12_16k_upper_scalar, w12_16k_upper_simd, 20000);
    r12[1] = run_w4_n("upper: 64KB", w12_64k_upper_scalar, w12_64k_upper_simd, 5000);
    r12[2] = run_w4_n("replace_1b: 16KB", w12_16k_repl_scalar, w12_16k_repl_simd, 20000);
    r12[3] = run_w4_n("replace_1b: 64KB", w12_64k_repl_scalar, w12_64k_repl_simd, 5000);
    r12[4] = run_w4_n("fused: 16KB", w12_16k_fused_scalar, w12_16k_fused_simd, 20000);
    r12[5] = run_w4_n("fused: 64KB", w12_64k_fused_scalar, w12_64k_fused_simd, 5000);
    r12[6] = run_w4_n("upper: OOC (32MB ring)", w12_ooc_upper_scalar, w12_ooc_upper_simd, 20000);
    r12[7] = run_w4_n("replace_1b: OOC (32MB ring)", w12_ooc_repl_scalar, w12_ooc_repl_simd, 20000);
    print_w12(r12, 8, md);
    r13[0] = run_w4("u8_valid: ASCII SSO (19B)", w13_ascii_valid_sso_sc, w13_ascii_valid_sso_m);
    r13[1] = run_w4("u8_valid: ASCII (1KB)", w13_ascii_valid_1k_sc, w13_ascii_valid_1k_m);
    r13[2] = run_w4_n("u8_valid: ASCII (16KB)", w13_ascii_valid_16k_sc, w13_ascii_valid_16k_m, 20000);
    r13[3] = run_w4("u8_valid: multibyte SSO (20B)", w13_mb_valid_sso_sc, w13_mb_valid_sso_m);
    r13[4] = run_w4("u8_valid: multibyte (1KB)", w13_mb_valid_1k_sc, w13_mb_valid_1k_m);
    r13[5] = run_w4_n("u8_valid: multibyte (16KB)", w13_mb_valid_16k_sc, w13_mb_valid_16k_m, 20000);
    r13[6] = run_w4("u8_count: ASCII (1KB)", w13_ascii_count_1k_sc, w13_ascii_count_1k_m);
    r13[7] = run_w4("u8_count: multibyte (1KB)", w13_mb_count_1k_sc, w13_mb_count_1k_m);
    r13[8] = run_w4_n("u8_count: multibyte (16KB)", w13_mb_count_16k_sc, w13_mb_count_16k_m, 20000);
    print_w13(r13, 9, md);
    if (w14_nested_sso() != w14_pipe_sso() || w14_nested_long() != w14_pipe_long()) {
        fprintf(stderr, "W14 mismatch\n");
        return 1;
    }
    r14[0] = run_w14("nested: repeat->slice 14B", w14_nested_sso, 5000);
    r14[1] = run_w14("MSTR_PIPE: repeat->slice 14B", w14_pipe_sso, 200000);
    r14[2] = run_w14("nested: repeat->slice 44B", w14_nested_long, 5000);
    r14[3] = run_w14("MSTR_PIPE: repeat->slice 44B", w14_pipe_long, 200000);
    print_rows("W14: push/pull fusion (repeat(10k)->upper->cat->slice)", r14, 4, md, 0);
    if (w15_sso_nested() != w15_sso_pipe() || w15_110_nested() != w15_110_pipe() ||
        w15_1k_nested() != w15_1k_pipe()) {
        fprintf(stderr, "W15 mismatch\n");
        return 1;
    }
    r15[0] = run_w14("nested: 4-op LUT SSO (21B)", w15_sso_nested, 200000);
    r15[1] = run_w14("MSTR_PIPE: 4-op LUT SSO (21B)", w15_sso_pipe, 200000);
    r15[2] = run_w14("nested: 4-op LUT (110B)", w15_110_nested, 100000);
    r15[3] = run_w14("MSTR_PIPE: 4-op LUT (110B)", w15_110_pipe, 100000);
    r15[4] = run_w14("nested: 4-op LUT (1KB)", w15_1k_nested, 50000);
    r15[5] = run_w14("MSTR_PIPE: 4-op LUT (1KB)", w15_1k_pipe, 50000);
    print_rows("W15: multi-op LUT fusion (upper->repl->repl->lower)", r15, 6, md, 0);
    r16[0] = run_w4("lcp: SSO (20B)", w16_sso_scalar, w16_sso_swar);
    r16[1] = run_w4("lcp: 64B REGION", w16_64_scalar, w16_64_swar);
    r16[2] = run_w4_n("lcp: 1KB (mismatch @1003)", w16_1k_scalar, w16_1k_swar, 200000);
    r16[3] = run_w4_n("lcp: 256B unaligned (+3)", w16_unaligned_scalar, w16_unaligned_swar, 500000);
    print_w16(r16, 4, md);
    r17[0] = run_w4("set16: SSO hit (16 items)", w17_sso_hit_arr, w17_sso_hit_set);
    r17[1] = run_w4("set16: SSO miss (16 items)", w17_sso_miss_arr, w17_sso_miss_set);
    r17[2] = run_w4("set16: 63B hit (16 items)", w17_long_hit_arr, w17_long_hit_set);
    r17[3] = run_w4("set16: 63B miss (16 items)", w17_long_miss_arr, w17_long_miss_set);
    print_w17(r17, 4, md);
    free(g_w12_ooc_buf);
    return g_sink == 0;
}
