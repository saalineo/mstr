/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
/* Checked-mode death tests. Built against the MSTR_CHECKED library variant.
 * Each case runs in a forked child; we require SIGABRT and a useful message. */
#ifndef MSTR_CHECKED
#error "test_death.c must be built with MSTR_CHECKED"
#endif
#define _POSIX_C_SOURCE 200809L
#include "mstr.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_fail, g_run;
#define CHECK(c)                                                                         \
    do {                                                                                 \
        g_run++;                                                                         \
        if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
    } while (0)

static mstr big(size_t n, char ch)
{
    char buf[256];
    memset(buf, ch, n);
    return mstr_from_n(buf, n);
}

typedef void (*body_fn)(void);

static void expect_death(const char *name, body_fn f, const char *m1, const char *m2)
{
    int fd[2], st = 0, ok;
    char out[4096];
    size_t n = 0;
    ssize_t r;
    pid_t pid;
    if (pipe(fd) != 0) { perror("pipe"); exit(2); }
    fflush(NULL);
    pid = fork();
    if (pid == 0) {
        dup2(fd[1], 2);
        close(fd[0]);
        close(fd[1]);
        f();
        _exit(0); /* survived: the check did not fire */
    }
    close(fd[1]);
    while (n < sizeof out - 1 && (r = read(fd[0], out + n, sizeof out - 1 - n)) > 0) n += (size_t)r;
    out[n] = 0;
    close(fd[0]);
    waitpid(pid, &st, 0);
    ok = WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT && strstr(out, m1) && (!m2 || strstr(out, m2));
    g_run++;
    if (!ok) {
        g_fail++;
        fprintf(stderr, "FAIL death test '%s' (status %d)\n--- child stderr ---\n%s--------------------\n", name, st, out);
    }
}

/* ---- the violations ---- */
static void d_use_after_scope(void)
{
    mstr leaked = S("");
    mstr_scope { leaked = big(50, 'a'); }
    (void)mstr_len(leaked);
}
static void d_use_after_scope_view(void)
{
    mstr view = S("");
    mstr_scope { view = mstr_slice(big(60, 'a'), 5, 50); }
    (void)mstr_eq(view, S("x"));
}
static void d_use_after_scope_eq_p(void)
{
    mstr view = S("");
    mstr x = S("x");
    mstr_scope { view = mstr_slice(big(60, 'a'), 5, 50); }
    (void)mstr_eq_p(&view, &x);
}
static void d_use_after_scope_eq_p_self(void)
{
    mstr view = S("");
    mstr_scope { view = mstr_slice(big(60, 'a'), 5, 50); }
    (void)mstr_eq_p(&view, &view);
}
static void d_use_after_scope_cmp_p(void)
{
    mstr view = S("");
    mstr x = S("x");
    mstr_scope { view = mstr_slice(big(60, 'a'), 5, 50); }
    (void)mstr_cmp_p(&view, &x);
}
static void d_use_after_scope_cmp_p_self(void)
{
    mstr view = S("");
    mstr_scope { view = mstr_slice(big(60, 'a'), 5, 50); }
    (void)mstr_cmp_p(&view, &view);
}
static void d_use_after_scope_find_p(void)
{
    mstr view = S("");
    mstr x = S("a");
    mstr_scope { view = mstr_slice(big(60, 'a'), 5, 50); }
    (void)mstr_find_p(&view, &x);
}
static void d_use_after_scope_each_src(void)
{
    mstr src = S("");
    mstr_scope { src = big(50, ','); }
    mstr_each(tok, src, S(",")) { (void)tok; }
}
static void d_use_after_scope_each_delim(void)
{
    mstr delim = S("");
    mstr_scope { delim = big(30, ','); }
    mstr_each(tok, S(""), delim) { (void)tok; }
}
static void d_use_after_scope_lines_src(void)
{
    mstr src = S("");
    mstr_scope { src = big(50, '\n'); }
    mstr_lines(ln, src) { (void)ln; }
}
static void d_use_after_scope_split_src(void)
{
    mstr src = S("");
    size_t cnt = 0;
    mstr_scope { src = big(50, ','); }
    (void)mstr_split(src, S(","), &cnt);
}
static void d_use_after_scope_split_delim(void)
{
    mstr delim = S("");
    size_t cnt = 0;
    mstr_scope { delim = big(30, ','); }
    (void)mstr_split(S(""), delim, &cnt);
}
static void d_null_eq_p_a(void) { mstr x = S("x"); (void)mstr_eq_p(NULL, &x); }
static void d_null_eq_p_b(void) { mstr x = S("x"); (void)mstr_eq_p(&x, NULL); }
static void d_null_cmp_p_a(void) { mstr x = S("x"); (void)mstr_cmp_p(NULL, &x); }
static void d_null_cmp_p_b(void) { mstr x = S("x"); (void)mstr_cmp_p(&x, NULL); }
static void d_null_find_p_a(void) { mstr x = S("x"); (void)mstr_find_p(NULL, &x); }
static void d_null_find_p_b(void) { mstr x = S("x"); (void)mstr_find_p(&x, NULL); }
static void d_same_depth_reused(void)
{ /* a new scope at the same depth must not resurrect the old string */
    mstr old = S("");
    mstr_scope { old = big(50, 'a'); }
    mstr_scope { (void)big(50, 'b'); (void)mstr_ptr(&old); }
}
static void d_use_after_promote(void)
{
    mstr_scope_t s = mstr_scope_enter();
    mstr r = big(50, 'p');
    mstr p = mstr_promote(&s, r);
    (void)p;
    (void)mstr_slice(r, 0, 30); /* r's bytes were moved; r is dead */
}
static void d_nested_use_after_inner(void)
{
    mstr_scope {
        mstr inner_val = S("");
        mstr_scope { inner_val = mstr_cat(big(30, 'i'), big(30, 'j')); }
        (void)mstr_cat(inner_val, S("x"));
    }
}

static mstr g_foreign;
static void *producer(void *arg)
{
    (void)arg;
    mstr_scope_t s = mstr_scope_enter();
    g_foreign = big(50, 't');
    (void)s; /* never left: the thread's arena is freed at thread exit */
    return 0;
}
static void d_cross_thread(void)
{
    pthread_t th;
    pthread_create(&th, 0, producer, 0);
    pthread_join(th, 0);
    (void)mstr_len(g_foreign);
}

static mstr_scope_t g_scope;
static void *leaver(void *arg)
{
    (void)arg;
    mstr_scope_leave(&g_scope);
    return 0;
}
static void d_leave_on_wrong_thread(void)
{
    pthread_t th;
    g_scope = mstr_scope_enter();
    pthread_create(&th, 0, leaver, 0);
    pthread_join(th, 0);
}
static void d_leave_out_of_order_2(void)
{
    mstr_scope_t outer = mstr_scope_enter();
    mstr_scope_t inner = mstr_scope_enter();
    (void)inner;
    mstr_scope_leave(&outer);
}
static void d_leave_out_of_order_3(void)
{
    mstr_scope_t s1 = mstr_scope_enter();
    mstr_scope_t s2 = mstr_scope_enter();
    mstr_scope_t s3 = mstr_scope_enter();
    (void)s1;
    (void)s3;
    mstr_scope_leave(&s2);
}
static void d_leave_out_of_order_mixed(void)
{
    mstr_scope_t outer = mstr_scope_enter();
    mstr_scope { mstr_scope_leave(&outer); }
}
static void d_leave_null(void)
{
    mstr_scope_leave(NULL);
}
static void d_leave_uninit_scope(void)
{
    mstr_scope_t bad;
    memset(&bad, 0xAA, sizeof bad);
    bad.file = __FILE__;
    bad.line = __LINE__;
    mstr_scope_leave(&bad);
}

static void d_box_double_free_copy(void)
{ /* boxes are bit-copyable: freeing a stale copy must be caught */
    mstr_box a = mstr_own(big(50, 'a'));
    mstr_box b = a;
    mstr_box_free(&a);
    mstr_box_free(&b);
}
static void d_box_use_after_free(void)
{
    mstr_box a = mstr_own(big(50, 'a'));
    mstr_box_free(&a);
    (void)mstr_unbox(&a);
}
static void d_oob_slice(void) { mstr_scope { (void)mstr_slice(big(10, 'a'), 2, 99); } }
static void d_inverted_slice(void) { (void)mstr_slice(S("abcdef"), 4, 2); }
static void d_oob_at(void) { (void)mstr_at(S("abc"), 3); }
static void d_len_overflow(void) { (void)mstr_repeat(S("ab"), ((size_t)-1) / 2 + 1); }
static void d_promote_with_open_inner(void)
{
    mstr_scope_t outer = mstr_scope_enter();
    mstr_scope_t inner = mstr_scope_enter();
    (void)inner;
    mstr r = mstr_promote(&outer, S("x"));
    (void)r;
}

/* ---- pipeline scope ownership & cross-scope misuse ---- */
static void d_pipe_after_scope_exit(void)
{
    mstr_pipe_t p;
    mstr_scope { p = mstr_pipe_begin_(S("  hello  ")); }
    (void)mstr_pipe_hop_(&p, mstr_upper(S("world")));
}
static void d_pipe_same_depth_reused(void)
{
    mstr_pipe_t p;
    mstr_scope { p = mstr_pipe_begin_(S("hello")); }
    mstr_scope {
        (void)big(50, 'b');
        (void)mstr_pipe_hop_(&p, big(40, 'c'));
    }
}
static void d_pipe_end_after_scope_exit(void)
{
    mstr_pipe_t p;
    mstr_scope { p = mstr_pipe_begin_(S("hello")); }
    (void)mstr_pipe_end_(&p);
}
static void d_pipe_after_thread_cleanup(void)
{
    mstr_pipe_t p = mstr_pipe_begin_(S("root"));
    mstr_thread_cleanup();
    (void)mstr_pipe_hop_(&p, mstr_upper(S("root")));
}
static void d_pipe_cross_scope_inner(void)
{
    mstr_scope {
        mstr_pipe_t p = mstr_pipe_begin_(big(40, 'a'));
        mstr_scope {
            (void)big(40, 'b');
            (void)mstr_pipe_hop_(&p, mstr_upper(p.v));
        }
    }
}
static void d_pipe_cross_scope_end(void)
{
    mstr_scope {
        mstr_pipe_t p = mstr_pipe_begin_(big(40, 'a'));
        mstr_scope { (void)mstr_pipe_end_(&p); }
    }
}
static mstr_pipe_t g_pipe;
static void *pipe_producer(void *arg)
{
    (void)arg;
    mstr_scope_t s = mstr_scope_enter();
    g_pipe = mstr_pipe_begin_(S("from-worker"));
    (void)s;
    return 0;
}
static void d_pipe_cross_thread(void)
{
    pthread_t th;
    pthread_create(&th, 0, pipe_producer, 0);
    pthread_join(th, 0);
    (void)mstr_pipe_hop_(&g_pipe, S("main"));
}
static void d_pipe_null_hop(void)
{
    (void)mstr_pipe_hop_(NULL, S("x"));
}
static void d_pipe_uninit_zero(void)
{
    mstr_pipe_t p;
    memset(&p, 0, sizeof p);
    (void)mstr_pipe_hop_(&p, S("x"));
}
static void d_pipe_uninit_aa(void)
{
    mstr_pipe_t p;
    memset(&p, 0xAA, sizeof p);
    (void)mstr_pipe_hop_(&p, S("x"));
}

/* ---- sized scope allocation budgets ---- */
static void d_budget_exceeded(void)
{
    mstr_scope_t s = mstr_scope_enter_sized(64);
    (void)big(30, 'a'); /* 32 */
    (void)big(39, 'b'); /* 40 > 32 remaining */
    mstr_scope_leave(&s);
}
static void d_budget_zero_exceeded(void)
{
    mstr_scope_t s = mstr_scope_enter_sized(0);
    (void)big(23, 'z');
    mstr_scope_leave(&s);
}
static void d_budget_child_exceeds_parent(void)
{
    mstr_scope_t parent = mstr_scope_enter_sized(64);
    (void)big(30, 'p'); /* 32 used, 32 remaining */
    mstr_scope { (void)big(39, 'c'); } /* 40 > 32 */
    mstr_scope_leave(&parent);
}
static void d_budget_tighter_child_exceeded(void)
{
    mstr_scope_t parent = mstr_scope_enter_sized(512);
    mstr_scope_t child = mstr_scope_enter_sized(32);
    (void)big(39, 't'); /* 40 > child's 32 */
    mstr_scope_leave(&child);
    mstr_scope_leave(&parent);
}
static void d_budget_looser_child_exceeds_parent(void)
{
    mstr_scope_t parent = mstr_scope_enter_sized(64);
    (void)big(30, 'p'); /* 32 remaining */
    {
        mstr_scope_t child = mstr_scope_enter_sized(256);
        (void)big(39, 'l'); /* 40 > parent's 32 */
        mstr_scope_leave(&child);
    }
    mstr_scope_leave(&parent);
}
static void d_budget_after_promote_exceeded(void)
{
    mstr_scope_t parent = mstr_scope_enter_sized(96);
    (void)big(30, 'p'); /* 32 used, 64 remaining */
    {
        mstr_scope_t child = mstr_scope_enter();
        mstr r = mstr_promote(&child, big(40, 'r')); /* 48 used in parent -> 80 total, 16 remaining */
        (void)r;
    }
    (void)big(23, 'x'); /* 24 > 16 remaining */
    mstr_scope_leave(&parent);
}

/* ---- noalloc guard ---- */
static void d_noalloc_scope_alloc(void)
{
    mstr_noalloc_enter();
    (void)mstr_scope_alloc(8);
    mstr_noalloc_leave();
}
static void d_noalloc_long_str(void)
{
    mstr_scope {
        mstr_noalloc { (void)big(30, 'a'); }
    }
}
static void d_noalloc_cstr_view(void)
{
    mstr_scope {
        mstr s = big(40, 'v');
        mstr vw = mstr_slice(s, 2, 35);
        mstr_noalloc { (void)MSTR_CSTR(vw); }
    }
}
static void d_noalloc_nested_still_active(void)
{
    mstr_scope {
        mstr_noalloc_enter();
        mstr_noalloc_enter();
        mstr_noalloc_leave();
        (void)big(30, 'n');
        mstr_noalloc_leave();
    }
}
static void d_noalloc_leave_underflow(void)
{
    mstr_noalloc_leave();
}
static void d_noalloc_promote(void)
{
    mstr_scope_t s = mstr_scope_enter();
    mstr v = big(30, 'p');
    mstr_noalloc { mstr r = mstr_promote(&s, v); (void)r; }
}
static void d_pipe_too_many_descriptors(void)
{
    mstr_scope {
        unsigned k;
        mstr_pipe_t p = mstr_pipe_begin_(S("  abc  "));
        for (k = 0; k < MSTR_PIPE_MAX_; k++) (void)mstr_pipe_push_trim_(&p, 1, 1);
        (void)mstr_pipe_push_trim_(&p, 1, 1);
    }
}
static void d_pipe_fused_oob_slice(void)
{
    mstr_scope {
        mstr_pipe_t p = mstr_pipe_begin_(S("hello"));
        (void)mstr_pipe_push_case_(&p, MSTR_ASCII_UPPER);
        (void)mstr_pipe_push_slice_(&p, 2u, 99u, __FILE__, __LINE__);
        (void)mstr_pipe_end_(&p);
    }
}

/* ---- corrupted metadata & uninitialized stack values ---- */
static const char STATIC_TEXT[] = "0123456789abcdefghijklmnopqrstuvwxyz";

static void d_sso_len_23(void)
{
    mstr s = mstr_empty();
    s.b[MSTR_TAG_] = (unsigned char)(23u << 2);
    (void)mstr_len(s);
}
static void d_sso_len_31_eq_fast(void)
{
    mstr s = mstr_empty();
    s.b[MSTR_TAG_] = (unsigned char)(31u << 2);
    (void)mstr_eq(s, S("a"));
}
static void d_sso_len_23_eq_p_fast(void)
{
    mstr s = mstr_empty(), ok = S("a");
    s.b[MSTR_TAG_] = (unsigned char)(23u << 2);
    (void)mstr_eq_p(&s, &ok);
}
static void d_sso_not_nul_terminated(void)
{
    mstr s = mstr_make_sso_("hello", 5);
    s.b[5] = '!';
    (void)mstr_ptr(&s);
}
static void d_sso_not_nul_terminated_eq(void)
{
    mstr s = mstr_make_sso_("hello", 5);
    s.b[5] = '!';
    (void)mstr_eq(s, S("hello"));
}
static void d_sso_bad_padding(void)
{
    mstr s = mstr_make_sso_("hello", 5);
    s.b[10] = 0xAAu;
    (void)mstr_len(s);
}
static void d_sso_box_bit_set(void)
{
    mstr s = mstr_make_sso_("hello", 5);
    s.b[MSTR_TAG_] |= (unsigned char)MSTR_VIEW_BOX_;
    (void)mstr_ptr(&s);
}
static void d_static_nonzero_depth(void)
{
    mstr s = mstr_make_long_(MSTR_STATIC, STATIC_TEXT, sizeof(STATIC_TEXT) - 1u, 1u, 0u);
    (void)mstr_len(s);
}
static void d_static_nonzero_serial(void)
{
    mstr s = mstr_make_long_(MSTR_STATIC, STATIC_TEXT, sizeof(STATIC_TEXT) - 1u, 0u, 1u);
    (void)mstr_ptr(&s);
}
static void d_static_bad_tag_bits(void)
{
    mstr s = S("01234567890123456789012345");
    s.b[MSTR_TAG_] |= (unsigned char)MSTR_VIEW_BOX_;
    (void)mstr_len(s);
}
static void d_static_short_len(void)
{
    mstr s = mstr_make_long_(MSTR_STATIC, STATIC_TEXT, 5u, 0u, 0u);
    (void)mstr_len(s);
}
static void d_static_null_ptr(void)
{
    mstr s = mstr_make_long_(MSTR_STATIC, NULL, 30u, 0u, 0u);
    (void)mstr_ptr(&s);
}
static void d_region_zero_serial(void)
{
    mstr s = mstr_make_long_(MSTR_REGION, STATIC_TEXT, sizeof(STATIC_TEXT) - 1u, 0u, 0u);
    (void)mstr_len(s);
}
static void d_region_bad_tag_bits(void)
{
    mstr_scope {
        mstr s = big(40, 'r');
        s.b[MSTR_TAG_] |= (unsigned char)(1u << 2);
        (void)mstr_len(s);
    }
}
static void d_region_short_len(void)
{
    mstr_scope {
        mstr real = big(40, 'r');
        mstr s = mstr_make_long_(MSTR_REGION, STATIC_TEXT, 10u, mstr_depth_(&real), mstr_serial_(&real));
        (void)mstr_len(s);
    }
}
static void d_view_immortal_nonzero_depth(void)
{
    mstr s = mstr_make_long_(MSTR_VIEW, STATIC_TEXT, sizeof(STATIC_TEXT) - 1u, 1u, 0u);
    (void)mstr_len(s);
}
static void d_view_bad_tag_bits(void)
{
    mstr s = mstr_make_long_(MSTR_VIEW, STATIC_TEXT, sizeof(STATIC_TEXT) - 1u, 0u, 0u);
    s.b[MSTR_TAG_] |= (unsigned char)(3u << 2);
    (void)mstr_ptr(&s);
}
static void d_view_short_len(void)
{
    mstr s = mstr_make_long_(MSTR_VIEW, STATIC_TEXT, 12u, 0u, 0u);
    (void)mstr_len(s);
}
static void d_view_null_ptr(void)
{
    mstr s = mstr_make_long_(MSTR_VIEW, NULL, 30u, 0u, 0u);
    (void)mstr_ptr(&s);
}
static void d_box_view_bad_tag_bits(void)
{
    mstr_box b = mstr_own(S("a long enough string to need a heap buffer.."));
    mstr v = mstr_unbox(&b);
    v.b[MSTR_TAG_] |= (unsigned char)(1u << 2);
    (void)mstr_len(v);
    mstr_box_free(&b);
}
static void d_box_view_zero_key(void)
{
    mstr_box b = mstr_own(S("a long enough string to need a heap buffer.."));
    mstr v = mstr_unbox(&b);
    v.b[16] = v.b[17] = v.b[18] = v.b[19] = 0;
    (void)mstr_ptr(&v);
    mstr_box_free(&b);
}
static void d_box_view_short_len(void)
{
    mstr_box b = mstr_own(S("a long enough string to need a heap buffer.."));
    mstr v = mstr_unbox(&b);
    size_t bad_len = 10u;
    memcpy(v.b + 8, &bad_len, sizeof bad_len);
    (void)mstr_len(v);
    mstr_box_free(&b);
}
static void d_box_view_null_ptr(void)
{
    mstr_box b = mstr_own(S("a long enough string to need a heap buffer.."));
    mstr v = mstr_unbox(&b);
    const char *np = NULL;
    memcpy(v.b, &np, sizeof np);
    (void)mstr_ptr(&v);
    mstr_box_free(&b);
}
static void d_box_view_underflow_off(void)
{
    mstr_box b = mstr_own(S("a long enough string to need a heap buffer.."));
    mstr v = mstr_unbox(&b);
    const char *low = (const char *)(uintptr_t)64u;
    uint32_t big_off24 = 0x100u;
    memcpy(v.b, &low, sizeof low);
    v.b[20] = (unsigned char)(big_off24 & 0xFFu);
    v.b[21] = (unsigned char)((big_off24 >> 8) & 0xFFu);
    v.b[22] = (unsigned char)((big_off24 >> 16) & 0xFFu);
    (void)mstr_ptr(&v);
    mstr_box_free(&b);
}
static void d_box_view_oob_len(void)
{
    mstr_box b = mstr_own(S("a long enough string to need a heap buffer.."));
    mstr v = mstr_unbox(&b);
    size_t huge = b.len + 8u;
    memcpy(v.b + 8, &huge, sizeof huge);
    (void)mstr_len(v);
    mstr_box_free(&b);
}
static void d_stack_uninit_aa(void)
{
    mstr bad;
    memset(&bad, 0xAA, sizeof bad);
    (void)mstr_len_p_(&bad);
}
static void d_stack_uninit_ff(void)
{
    mstr bad;
    memset(&bad, 0xFF, sizeof bad);
    (void)mstr_ptr(&bad);
}
static void d_stack_uninit_55_cstr(void)
{
    mstr bad;
    memset(&bad, 0x55, sizeof bad);
    (void)mstr_cstr_p(&bad);
}
static void d_stack_uninit_sso_like(void)
{
    mstr bad;
    mstr ok = S("ok");
    memset(&bad, 0x41, sizeof bad);
    bad.b[MSTR_TAG_] = (unsigned char)(1u << 2); /* looks like 1-byte SSO, but not NUL-terminated */
    (void)mstr_eq_p(&bad, &ok);
}
static void d_stack_uninit_box_unbox(void)
{
    mstr_box bad;
    memset(&bad, 0xAA, sizeof bad);
    (void)mstr_unbox(&bad);
}
static void d_stack_uninit_box_free(void)
{
    mstr_box bad;
    memset(&bad, 0xAA, sizeof bad);
    mstr_box_free(&bad);
}
static void d_small_box_corrupted(void)
{
    mstr_box b = mstr_own(S("tiny"));
    b.small_.b[4] = '!';
    (void)mstr_unbox(&b);
}

/* ---- things that must NOT die ---- */
static void test_valid_uses(void)
{
    mstr z = mstr_empty();
    mstr sso22 = S("0123456789012345678901");
    mstr stat23 = S("01234567890123456789012");
    mstr kept = S("");
    mstr stat_view = mstr_slice(S("a static literal that is longer than twenty-two"), 3, 40);
    mstr_box sb = mstr_own(S("small box"));
    mstr_box hb = mstr_own(S("heap box string that exceeds twenty-two bytes"));
    mstr hv = mstr_unbox(&hb);
    mstr hs = mstr_slice(hv, 5, 35);
    mstr_shared *sh = mstr_share(S("shared string that exceeds twenty-two bytes"));
    mstr shv = mstr_share_get(sh);

    mstr_check_(&z);
    mstr_check_(&sso22);
    mstr_check_(&stat23);
    mstr_check_(&stat_view);
    mstr_check_(&hv);
    mstr_check_(&hs);
    mstr_check_(&shv);
    CHECK(mstr_eq(z, mstr_empty()) && mstr_eq_p(&sso22, &sso22));
    CHECK(mstr_len(mstr_unbox(&sb)) == 9);
    CHECK(mstr_len(hs) == 30 && mstr_len(shv) == 43);

    { /* promoted into the ROOT scope, so it outlives every scope below */
        mstr_scope_t s = mstr_scope_enter();
        mstr r = mstr_cat(big(40, 'k'), S("!"));
        kept = mstr_scope_return(&s, r);
        CHECK(mstr_len(kept) == 41);
    }
    mstr_scope { CHECK(mstr_len(stat_view) == 37 && mstr_ptr(&stat_view)[0] == 't'); }
    /* kept lived in the (root) parent: still valid after other scopes come and go */
    CHECK(mstr_len(kept) == 41);
    mstr_scope { mstr_scope { CHECK(mstr_len(kept) == 41); } }
    CHECK(mstr_len(stat_view) == 37); /* VIEW into STATIC data never expires */
    { /* repeated enter/leave, deep nesting, and idempotent double-leave */
        int i;
        mstr_scope_t sc = mstr_scope_enter();
        mstr v = big(32, 'v');
        CHECK(mstr_len(v) == 32);
        mstr_scope_leave(&sc);
        mstr_scope_leave(&sc);
        for (i = 0; i < 64; i++) {
            mstr_scope_t rep = mstr_scope_enter();
            mstr tmp = big(40, 'r');
            CHECK(mstr_len(tmp) == 40);
            mstr_scope_leave(&rep);
        }
        mstr_scope_leave(&sc); /* still idempotent after subsequent scopes reused the depth */
    }
    mstr_scope { /* valid pipeline inside one scope, plus inner scope entered & left before hop */
        mstr_pipe_t p = mstr_pipe_begin_(big(40, 'a'));
        mstr suffix = S("");
        mstr_scope_t inner = mstr_scope_enter();
        suffix = mstr_promote(&inner, big(30, 'z'));
        (void)mstr_pipe_hop_(&p, mstr_cat(mstr_upper(p.v), suffix));
        CHECK(mstr_len(mstr_pipe_end_(&p)) == 70);
    }
    mstr_scope { /* valid non-allocating ops inside nested noalloc guard */
        mstr s = big(40, 'g');
        mstr_noalloc {
            mstr_noalloc {
                CHECK(mstr_len(mstr_slice(s, 1, 30)) == 29);
                CHECK(mstr_eq(mstr_cat(S("a"), S("b")), S("ab")));
            }
        }
        CHECK(mstr_len(big(30, 'h')) == 30);
    }
    mstr_box_free(&sb);
    mstr_box_free(&hb);
    mstr_share_release(sh);
}

int main(void)
{
    setenv("MSTR_NO_ROOT_WARNING", "1", 1);
    test_valid_uses();
    expect_death("use after scope end", d_use_after_scope, "used after it ended", "test_death.c:");
    expect_death("view used after scope end", d_use_after_scope_view, "used after it ended", "test_death.c:");
    expect_death("mstr_eq_p after scope end", d_use_after_scope_eq_p, "used after it ended", "test_death.c:");
    expect_death("mstr_eq_p self after scope end", d_use_after_scope_eq_p_self, "used after it ended", "test_death.c:");
    expect_death("mstr_cmp_p after scope end", d_use_after_scope_cmp_p, "used after it ended", "test_death.c:");
    expect_death("mstr_cmp_p self after scope end", d_use_after_scope_cmp_p_self, "used after it ended", "test_death.c:");
    expect_death("mstr_find_p after scope end", d_use_after_scope_find_p, "used after it ended", "test_death.c:");
    expect_death("mstr_each dead src", d_use_after_scope_each_src, "used after it ended", "test_death.c:");
    expect_death("mstr_each dead delim", d_use_after_scope_each_delim, "used after it ended", "test_death.c:");
    expect_death("mstr_lines dead src", d_use_after_scope_lines_src, "used after it ended", "test_death.c:");
    expect_death("mstr_split dead src", d_use_after_scope_split_src, "used after it ended", "test_death.c:");
    expect_death("mstr_split dead delim", d_use_after_scope_split_delim, "used after it ended", "test_death.c:");
    expect_death("mstr_eq_p null a", d_null_eq_p_a, "null pointer", NULL);
    expect_death("mstr_eq_p null b", d_null_eq_p_b, "null pointer", NULL);
    expect_death("mstr_cmp_p null a", d_null_cmp_p_a, "null pointer", NULL);
    expect_death("mstr_cmp_p null b", d_null_cmp_p_b, "null pointer", NULL);
    expect_death("mstr_find_p null a", d_null_find_p_a, "null pointer", NULL);
    expect_death("mstr_find_p null b", d_null_find_p_b, "null pointer", NULL);
    expect_death("same depth reused", d_same_depth_reused, "used after it ended", "test_death.c:");
    expect_death("use after promote source rewind", d_use_after_promote, "used after it ended", "test_death.c:");
    expect_death("nested inner value used in outer", d_nested_use_after_inner, "used after it ended", "test_death.c:");
    expect_death("cross-thread use", d_cross_thread, "different thread", NULL);
    expect_death("leave on wrong thread", d_leave_on_wrong_thread, "not live on this thread", "test_death.c:");
    expect_death("leave out of order 2", d_leave_out_of_order_2, "out-of-order leave", "test_death.c:");
    expect_death("leave out of order 3", d_leave_out_of_order_3, "out-of-order leave", "test_death.c:");
    expect_death("leave out of order mixed", d_leave_out_of_order_mixed, "out-of-order leave", "test_death.c:");
    expect_death("leave null scope", d_leave_null, "null pointer", NULL);
    expect_death("leave uninit scope", d_leave_uninit_scope, "not live on this thread", "test_death.c:");
    expect_death("slice out of bounds", d_oob_slice, "out of bounds", "test_death.c:");
    expect_death("slice begin > end", d_inverted_slice, "out of bounds", "test_death.c:");
    expect_death("at out of bounds", d_oob_at, "out of bounds", "test_death.c:");
    expect_death("length overflow", d_len_overflow, "overflow", NULL);
    expect_death("promote with open inner scope", d_promote_with_open_inner, "unclosed inner scopes", "test_death.c:");
    expect_death("box double free through a copy", d_box_double_free_copy, "double free", NULL);
    expect_death("box used after free", d_box_use_after_free, "already freed", NULL);
    expect_death("sso len > 22", d_sso_len_23, "corrupted SSO metadata", NULL);
    expect_death("sso len 31 via mstr_eq", d_sso_len_31_eq_fast, "corrupted SSO metadata", NULL);
    expect_death("sso len 23 via mstr_eq_p", d_sso_len_23_eq_p_fast, "corrupted SSO metadata", NULL);
    expect_death("sso missing NUL", d_sso_not_nul_terminated, "not NUL-terminated", NULL);
    expect_death("sso missing NUL via mstr_eq", d_sso_not_nul_terminated_eq, "not NUL-terminated", NULL);
    expect_death("sso bad trailing padding", d_sso_bad_padding, "corrupted SSO padding", NULL);
    expect_death("sso box bit set", d_sso_box_bit_set, "corrupted SSO metadata", NULL);
    expect_death("static nonzero depth", d_static_nonzero_depth, "corrupted STATIC metadata", NULL);
    expect_death("static nonzero serial", d_static_nonzero_serial, "corrupted STATIC metadata", NULL);
    expect_death("static bad tag bits", d_static_bad_tag_bits, "corrupted STATIC tag", NULL);
    expect_death("static short len", d_static_short_len, "corrupted STATIC payload", NULL);
    expect_death("static null ptr", d_static_null_ptr, "corrupted STATIC payload", NULL);
    expect_death("region zero serial", d_region_zero_serial, "corrupted REGION metadata", NULL);
    expect_death("region bad tag bits", d_region_bad_tag_bits, "corrupted REGION tag", NULL);
    expect_death("region short len", d_region_short_len, "corrupted REGION payload", NULL);
    expect_death("immortal view nonzero depth", d_view_immortal_nonzero_depth, "corrupted VIEW metadata", NULL);
    expect_death("view bad tag bits", d_view_bad_tag_bits, "corrupted VIEW tag", NULL);
    expect_death("view short len", d_view_short_len, "corrupted VIEW payload", NULL);
    expect_death("view null ptr", d_view_null_ptr, "corrupted VIEW payload", NULL);
    expect_death("box view bad tag bits", d_box_view_bad_tag_bits, "corrupted box view tag", NULL);
    expect_death("box view zero key", d_box_view_zero_key, "corrupted box view metadata", NULL);
    expect_death("box view short len", d_box_view_short_len, "corrupted box view metadata", NULL);
    expect_death("box view null ptr", d_box_view_null_ptr, "corrupted box view metadata", NULL);
    expect_death("box view offset underflow", d_box_view_underflow_off, "corrupted box view offset", NULL);
    expect_death("box view out-of-bounds len", d_box_view_oob_len, "corrupted box view bounds", NULL);
    expect_death("stack uninit 0xAA", d_stack_uninit_aa, "corrupted box view tag", NULL);
    expect_death("stack uninit 0xFF", d_stack_uninit_ff, "corrupted STATIC tag", NULL);
    expect_death("stack uninit 0x55", d_stack_uninit_55_cstr, "corrupted REGION tag", NULL);
    expect_death("stack uninit sso-like", d_stack_uninit_sso_like, "not NUL-terminated", NULL);
    expect_death("stack uninit box unbox", d_stack_uninit_box_unbox, "invalid or uninitialized box", NULL);
    expect_death("stack uninit box free", d_stack_uninit_box_free, "invalid or uninitialized box", NULL);
    expect_death("small box corrupted", d_small_box_corrupted, "not NUL-terminated", NULL);
    expect_death("pipe hop after scope exit", d_pipe_after_scope_exit, "used after enclosing scope ended", "test_death.c:");
    expect_death("pipe same depth reused", d_pipe_same_depth_reused, "used after enclosing scope ended", "test_death.c:");
    expect_death("pipe end after scope exit", d_pipe_end_after_scope_exit, "used after enclosing scope ended", "test_death.c:");
    expect_death("pipe after thread cleanup", d_pipe_after_thread_cleanup, "used after enclosing scope ended", NULL);
    expect_death("pipe cross-scope inner hop", d_pipe_cross_scope_inner, "cross-scope pipeline misuse", "test_death.c:");
    expect_death("pipe cross-scope inner end", d_pipe_cross_scope_end, "cross-scope pipeline misuse", "test_death.c:");
    expect_death("pipe cross-thread hop", d_pipe_cross_thread, "different thread", NULL);
    expect_death("pipe null hop", d_pipe_null_hop, "null pointer", NULL);
    expect_death("pipe zero-init hop", d_pipe_uninit_zero, "uninitialized pipeline", NULL);
    expect_death("pipe 0xAA-init hop", d_pipe_uninit_aa, "used after enclosing scope ended", NULL);
    expect_death("sized scope budget exceeded", d_budget_exceeded, "budget exceeded", "test_death.c:");
    expect_death("sized scope zero budget exceeded", d_budget_zero_exceeded, "budget exceeded", "test_death.c:");
    expect_death("sized parent exceeded by child", d_budget_child_exceeds_parent, "budget exceeded", "test_death.c:");
    expect_death("sized tighter child exceeded", d_budget_tighter_child_exceeded, "budget exceeded", "test_death.c:");
    expect_death("sized looser child exceeds parent", d_budget_looser_child_exceeds_parent, "budget exceeded", "test_death.c:");
    expect_death("sized parent exceeded after promote", d_budget_after_promote_exceeded, "budget exceeded", "test_death.c:");
    expect_death("noalloc scope_alloc", d_noalloc_scope_alloc, "noalloc guard", "test_death.c:");
    expect_death("noalloc long string", d_noalloc_long_str, "noalloc guard", "test_death.c:");
    expect_death("noalloc cstr view copy", d_noalloc_cstr_view, "noalloc guard", "test_death.c:");
    expect_death("noalloc nested still active", d_noalloc_nested_still_active, "noalloc guard", "test_death.c:");
    expect_death("noalloc leave underflow", d_noalloc_leave_underflow, "no active noalloc guard", "test_death.c:");
    expect_death("noalloc promote copy", d_noalloc_promote, "noalloc guard", "test_death.c:");
    expect_death("pipe descriptor max 10 exceeded", d_pipe_too_many_descriptors, "maximum of 10", NULL);
    expect_death("pipe fused slice out of bounds", d_pipe_fused_oob_slice, "out of bounds", "test_death.c:");
    printf("%d death/validity checks, %d failed\n", g_run, g_fail);
    return g_fail != 0;
}
