/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
#define _POSIX_C_SOURCE 200809L
#include "mstr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#if defined(__SANITIZE_ADDRESS__)
#define MSTR_TEST_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define MSTR_TEST_ASAN 1
#endif
#endif

static int g_fail, g_run;
#define CHECK(c)                                                                         \
    do {                                                                                 \
        g_run++;                                                                         \
        if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
    } while (0)

static mstr big(size_t n, char ch)
{
    mstr r;
    char *d = (char *)malloc(n);
    memset(d, ch, n);
    r = mstr_from_n(d, n);
    free(d);
    return r;
}

static void test_box_basic(void)
{
    mstr_scope {
        mstr_box z;
        memset(&z, 0, sizeof z); /* zeroed box is a valid empty box */
        CHECK(mstr_is_empty(mstr_unbox(&z)));
        mstr_box_free(&z);
        mstr_box_free(&z);

        mstr_box sb = mstr_own(S("short text"));
        CHECK(sb.ptr == NULL && sb.len == 10); /* no allocation for <= 22 bytes */
        mstr su = mstr_unbox(&sb);
        CHECK(mstr_state(&su) == MSTR_SSO && mstr_eq(su, S("short text")));
        mstr_box_free(&sb);

        mstr src = big(60, 'b');
        mstr_box hb = mstr_own(src);
        CHECK(hb.ptr != NULL && hb.len == 60 && hb.ptr[60] == '\0');
        CHECK(hb.ptr != mstr_ptr(&src)); /* a real copy */
        mstr hu = mstr_unbox(&hb);
        CHECK(mstr_state(&hu) == MSTR_VIEW && mstr_len(hu) == 60 && mstr_ptr(&hu) == hb.ptr);
        CHECK(mstr_eq(hu, src));
        /* a VIEW ending at the box's NUL needs no copy for C interop */
        CHECK(MSTR_CSTR(hu) == hb.ptr);
        /* slices follow the Law of Small Results */
        mstr part = mstr_slice(hu, 10, 50);
        CHECK(mstr_state(&part) == MSTR_VIEW && mstr_ptr(&part) == hb.ptr + 10);
        part = mstr_slice(hu, 10, 20);
        CHECK(mstr_state(&part) == MSTR_SSO);
        /* cat copies into the scope: independent of the box */
        mstr cat = mstr_cat(hu, S("!"));
        CHECK(mstr_state(&cat) == MSTR_REGION && mstr_ptr(&cat) != hb.ptr);

        mstr_box_free(&hb);
        CHECK(hb.ptr == NULL && hb.len == 0);
        mstr_box_free(&hb); /* same object twice: idempotent no-op */
        CHECK(mstr_len(src) == 60 && mstr_len(cat) == 61); /* owner independence */
    }
}

static void test_box_escapes_scope(void)
{
    mstr_box keep;
    memset(&keep, 0, sizeof keep);
    mstr_scope {
        mstr tmp = mstr_cat(big(40, 'x'), S("-tail"));
        keep = mstr_own(tmp);
    }
    { /* the scope is gone; the box and views of it are still valid */
        mstr v = mstr_unbox(&keep);
        CHECK(mstr_len(v) == 45 && mstr_ptr(&v)[0] == 'x' && mstr_eq(mstr_slice(v, 40, 45), S("-tail")));
        mstr_scope { CHECK(mstr_len(v) == 45); }
    }
    mstr_box_free(&keep);

    { /* embedded NUL round-trips */
        mstr nul = mstr_cat(big(30, 'n'), mstr_from_n("\0\0z", 3));
        mstr_box b = mstr_own(nul);
        mstr back = mstr_unbox(&b);
        CHECK(mstr_len(back) == 33 && mstr_eq(back, nul) && mstr_ptr(&back)[31] == '\0');
        mstr_box_free(&b);
    }
#ifdef MSTR_GNU_ /* mstr_box_auto needs the cleanup attribute */
    { /* the cleanup attribute frees at scope exit */
        mstr_box_auto a = mstr_own(big(50, 'c'));
        CHECK(a.kind == 2);
    }
#endif
}

static void test_box_view_metadata_and_large_offset(void)
{
    /* Box views carry MSTR_VIEW_BOX_ and 24-bit aligned offset; nested unaligned slices work. */
    mstr_box b = mstr_own(S("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"));
    mstr v = mstr_unbox(&b);
    CHECK((v.b[MSTR_TAG_] & MSTR_VIEW_BOX_) != 0);
    mstr s1 = mstr_slice(v, 3, 55);
    mstr s2 = mstr_slice(s1, 6, 45);
    CHECK((s1.b[MSTR_TAG_] & MSTR_VIEW_BOX_) != 0);
    CHECK((s2.b[MSTR_TAG_] & MSTR_VIEW_BOX_) != 0);
    CHECK(mstr_len(s2) == 39 && mstr_ptr(&s2)[0] == '9');
    mstr_check_(&v);
    mstr_check_(&s1);
    mstr_check_(&s2);
    mstr_box_free(&b);

    /* Offsets >= 128 MB exceed the 24-bit 8-byte-aligned range: must not wrap. */
    {
        size_t big_len = (128u * 1024u * 1024u) + 128u;
        char *buf = (char *)malloc(big_len);
        if (buf) {
            memset(buf, 'A', big_len);
            buf[128u * 1024u * 1024u + 16u] = 'Z';
            mstr_scope {
                mstr big_s = mstr_from_n(buf, big_len);
                mstr_box big_b = mstr_own(big_s);
                mstr big_v = mstr_unbox(&big_b);
                mstr near_end = mstr_slice(big_v, 128u * 1024u * 1024u - 64u, 128u * 1024u * 1024u);
                mstr past_128m = mstr_slice(big_v, 128u * 1024u * 1024u + 16u, 128u * 1024u * 1024u + 48u);
                CHECK((near_end.b[MSTR_TAG_] & MSTR_VIEW_BOX_) != 0);
                CHECK((past_128m.b[MSTR_TAG_] & MSTR_VIEW_BOX_) == 0);
                CHECK(mstr_len(past_128m) == 32 && mstr_ptr(&past_128m)[0] == 'Z');
                mstr_check_(&near_end);
                mstr_check_(&past_128m);
                mstr_box_free(&big_b);
            }
            free(buf);
        }
    }
}

#ifndef _WIN32
typedef struct {
    mstr v;
    mstr sl;
    mstr_box b;
} xthread_arg;

static void *xthread_read_view(void *arg)
{
    xthread_arg *a = (xthread_arg *)arg;
    CHECK(mstr_len(a->v) == 44 && mstr_ptr(&a->v)[0] == 'a');
    CHECK(mstr_len(a->sl) == 30 && mstr_ptr(&a->sl)[0] == 'g');
    return NULL;
}

static void *xthread_unbox_and_free(void *arg)
{
    xthread_arg *a = (xthread_arg *)arg;
    mstr v = mstr_unbox(&a->b);
    CHECK(mstr_len(v) == 44 && mstr_ptr(&v)[0] == 'a');
    mstr_box_free(&a->b);
    return NULL;
}

static void test_box_cross_thread(void)
{
    pthread_t th;
    xthread_arg arg;
    memset(&arg, 0, sizeof arg);
    arg.b = mstr_own(S("a long enough string to need a heap buffer.."));
    arg.v = mstr_unbox(&arg.b);
    arg.sl = mstr_slice(arg.v, 5, 35);
    CHECK(pthread_create(&th, NULL, xthread_read_view, &arg) == 0);
    pthread_join(th, NULL);
    mstr_box_free(&arg.b);

    arg.b = mstr_own(S("a long enough string to need a heap buffer.."));
    CHECK(pthread_create(&th, NULL, xthread_unbox_and_free, &arg) == 0);
    pthread_join(th, NULL);
}
#endif

#if defined(MSTR_CHECKED) && !defined(_WIN32)
typedef void (*m4_body_fn)(void);

static void expect_death(const char *name, m4_body_fn f, const char *m1)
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
        _exit(0);
    }
    close(fd[1]);
    while (n < sizeof out - 1 && (r = read(fd[0], out + n, sizeof out - 1 - n)) > 0) n += (size_t)r;
    out[n] = 0;
    close(fd[0]);
    waitpid(pid, &st, 0);
    ok = WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT && (!m1 || strstr(out, m1));
    g_run++;
    if (!ok) {
        g_fail++;
        fprintf(stderr, "FAIL death test '%s' (status %d)\n--- child stderr ---\n%s--------------------\n", name, st, out);
    }
}

static void d_stale_unbox_view(void)
{
    mstr_box b = mstr_own(S("a long enough string to need a heap buffer.."));
    mstr v = mstr_unbox(&b);
    CHECK(mstr_ptr(&v)[0] == 'a');
    mstr_box_free(&b);
    (void)mstr_ptr(&v);
}

static void d_stale_sliced_view(void)
{
    mstr_box b = mstr_own(S("a long enough string to need a heap buffer.."));
    mstr v = mstr_unbox(&b);
    mstr s1 = mstr_slice(v, 3, 40);
    mstr s2 = mstr_slice(s1, 6, 35);
    mstr_box_free(&b);
    (void)mstr_len(s2);
}

static void d_stale_iter_view(void)
{
    mstr_box b = mstr_own(S("prefix,a-long-enough-token-over-twenty-two-bytes,suffix"));
    mstr v = mstr_unbox(&b);
    mstr saved = S("");
    mstr_each(tok, v, S(",")) {
        if (mstr_len(tok) > 22) saved = tok;
    }
    mstr_box_free(&b);
    (void)mstr_ptr(&saved);
}

static void d_box_double_free_copy(void)
{
    mstr_box a = mstr_own(S("a long enough string to need a heap buffer.."));
    mstr_box b = a;
    mstr_box_free(&a);
    mstr_box_free(&b);
}

static void d_box_unbox_stale_copy(void)
{
    mstr_box a = mstr_own(S("a long enough string to need a heap buffer.."));
    mstr_box b = a;
    mstr_box_free(&a);
    (void)mstr_unbox(&b);
}

static void *d_xthread_reader(void *arg)
{
    mstr *v = (mstr *)arg;
    (void)mstr_len(*v);
    return NULL;
}

static void d_stale_view_cross_thread(void)
{
    mstr_box b = mstr_own(S("a long enough string to need a heap buffer.."));
    mstr v = mstr_unbox(&b);
    mstr sl = mstr_slice(v, 5, 35);
    pthread_t th;
    mstr_box_free(&b);
    pthread_create(&th, NULL, d_xthread_reader, &sl);
    pthread_join(th, NULL);
}

static void test_box_temporal_death(void)
{
    expect_death("stale unbox view", d_stale_unbox_view, "used after box was freed");
    expect_death("stale sliced view", d_stale_sliced_view, "used after box was freed");
    expect_death("stale iter view", d_stale_iter_view, "used after box was freed");
    expect_death("box double free copy", d_box_double_free_copy, "double free");
    expect_death("box unbox stale copy", d_box_unbox_stale_copy, "already freed");
    expect_death("stale view cross thread", d_stale_view_cross_thread, "used after box was freed");
}
#endif

static void test_share_basic(void)
{
    mstr_shared *keep = NULL, *tiny = NULL;
    mstr_scope {
        mstr src = big(70, 's');
        keep = mstr_share(src);
        tiny = mstr_share(S("tiny"));
    }
    { /* independent of the source scope */
        mstr v = mstr_share_get(keep), v2 = mstr_share_get(keep);
        CHECK(mstr_state(&v) == MSTR_VIEW && mstr_len(v) == 70 && mstr_ptr(&v) == mstr_ptr(&v2));
        CHECK(mstr_ptr(&v)[0] == 's' && mstr_ptr(&v)[69] == 's' && mstr_ptr(&v)[70] == '\0');
        CHECK(mstr_share_refs_(keep) == 1);
        CHECK(mstr_share_retain(keep) == keep && mstr_share_refs_(keep) == 2);
        mstr_share_release(keep);
        CHECK(mstr_share_refs_(keep) == 1);
        mstr_scope { CHECK(mstr_len(mstr_share_get(keep)) == 70); } /* a VIEW with no scope tag survives scopes */
    }
    {
        mstr t = mstr_share_get(tiny);
        CHECK(mstr_state(&t) == MSTR_SSO && mstr_eq(t, S("tiny")));
    }
    mstr_share_release(keep);
    mstr_share_release(tiny);
}

static void test_lazy_fingerprints_and_zonemap(void)
{
    /* 1. Lazy zero-init & zero-overhead when unused */
    mstr_scope {
        mstr s = mstr_cat(S("alpha_beta_gamma_"), S("delta_epsilon_zeta"));
        mstr_box empty = {0};
        mstr_box small = mstr_own(S("small_sso_box"));
        mstr_box heap = mstr_own(s);
        mstr_shared *sh = mstr_share(s);

        CHECK(mstr_box_fp_raw_(&heap) == 0u);
        CHECK(mstr_shared_fp_raw_(sh) == 0u);
        (void)mstr_unbox(&heap);
        (void)mstr_share_get(sh);
        CHECK(mstr_box_fp_raw_(&heap) == 0u);   /* unbox did not compute fp */
        CHECK(mstr_shared_fp_raw_(sh) == 0u);   /* share_get did not compute fp */

        CHECK(mstr_box_contains(&empty, S("")) == 1);
        CHECK(mstr_box_contains(&empty, S("a")) == 0);
        CHECK(mstr_box_contains(&small, S("sso")) == 1);
        CHECK(mstr_box_contains(&small, S("xyz")) == 0);

        CHECK(mstr_box_contains(&heap, S("XYZ")) == 0);
        CHECK(mstr_box_fp_raw_(&heap) == mstr_fp64(s));
        CHECK(mstr_box_contains(&heap, S("beta_gamma")) == 1);

        CHECK(mstr_shared_contains(sh, S("XYZ")) == 0);
        CHECK(mstr_shared_fp_raw_(sh) == mstr_fp64(s));
        CHECK(mstr_shared_contains(sh, S("delta_epsilon")) == 1);
        CHECK(mstr_shared_contains(sh, S("")) == 1);

        mstr_box_free(&heap);
        mstr_box_free(&small);
        mstr_share_release(sh);
    }

    /* 2. Batch / zonemap filtering across 64 boxes and 64 shared blocks */
    {
        enum { NBLOCKS = 64, NQUERIES = 16 };
        mstr_box boxes[NBLOCKS];
        mstr_shared *shares[NBLOCKS];
        int i, q;
        for (i = 0; i < NBLOCKS; i++) mstr_scope {
            mstr base = mstr_repeat(S("0123456789abcdef_"), 4);
            mstr row = (i % 7 == 0) ? mstr_cat(base, S("ERROR_TIMEOUT")) : mstr_cat(base, S("INFO_OK"));
            boxes[i] = mstr_own(row);
            shares[i] = mstr_share(row);
            CHECK(mstr_box_fp_raw_(&boxes[i]) == 0u);
            CHECK(mstr_shared_fp_raw_(shares[i]) == 0u);
        }
        for (q = 0; q < NQUERIES; q++) {
            mstr ndl = (q % 4 == 0) ? S("ERROR_TIMEOUT")
                     : (q % 4 == 1) ? S("INFO_OK")
                     : (q % 4 == 2) ? S("CRITICAL_PANIC")
                                    : S("0123456789");
            size_t box_hits = 0u, share_hits = 0u, ref_hits = 0u;
            for (i = 0; i < NBLOCKS; i++) {
                int bh = mstr_box_contains(&boxes[i], ndl);
                int shh = mstr_shared_contains(shares[i], ndl);
                int rh = mstr_contains(mstr_unbox(&boxes[i]), ndl);
                CHECK(bh == rh);
                CHECK(shh == rh);
                box_hits += (size_t)bh;
                share_hits += (size_t)shh;
                ref_hits += (size_t)rh;
            }
            CHECK(box_hits == ref_hits && share_hits == ref_hits);
        }
        for (i = 0; i < NBLOCKS; i++) {
            mstr_box_free(&boxes[i]);
            mstr_share_release(shares[i]);
        }
    }
}

int main(void)
{
    test_box_basic();
    test_box_escapes_scope();
    test_box_view_metadata_and_large_offset();
#ifndef _WIN32
    test_box_cross_thread();
#endif
#if defined(MSTR_CHECKED) && !defined(_WIN32)
    test_box_temporal_death();
#endif
    test_share_basic();
    test_lazy_fingerprints_and_zonemap();
    printf("%d checks, %d failed\n", g_run, g_fail);
    return g_fail != 0;
}
