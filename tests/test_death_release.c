/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
/* Release-mode boundary-check death tests. Built with -DMSTR_RELEASE_CHECKS
 * (without MSTR_CHECKED) to verify dangling/cross-thread/freed-box traps. */
#ifndef MSTR_RELEASE_CHECKS
#error "test_death_release.c must be built with MSTR_RELEASE_CHECKS"
#endif
#ifdef MSTR_CHECKED
#error "test_death_release.c must not be built with MSTR_CHECKED"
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

static void expect_death(const char *name, body_fn f, const char *msg)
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
    out[n] = '\0';
    close(fd[0]);
    waitpid(pid, &st, 0);
    ok = WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT && (!msg || strstr(out, msg) != NULL);
    g_run++;
    if (!ok) {
        g_fail++;
        fprintf(stderr, "FAIL release death test '%s' (status %d)\n--- child stderr ---\n%s--------------------\n",
                name, st, out);
    }
}

static void d_region_ptr_after_scope(void)
{
    mstr leaked = S("");
    mstr_scope { leaked = big(48, 'a'); }
    (void)mstr_ptr(&leaked);
}

static void d_view_cstr_after_scope(void)
{
    mstr view = S("");
    mstr_scope { view = mstr_slice(big(64, 'b'), 5, 50); }
    (void)mstr_cstr_p(&view);
}

static void d_own_after_scope(void)
{
    mstr leaked = S("");
    mstr_scope { leaked = big(48, 'c'); }
    mstr_box b = mstr_own(leaked);
    mstr_box_free(&b);
}

static void d_share_after_scope(void)
{
    mstr leaked = S("");
    mstr_scope { leaked = big(48, 'd'); }
    mstr_shared *sh = mstr_share(leaked);
    mstr_share_release(sh);
}

static void d_promote_leaked_after_inner(void)
{
    mstr_scope_t outer = mstr_scope_enter();
    mstr leaked = S("");
    mstr_scope { leaked = big(48, 'e'); }
    mstr r = mstr_promote(&outer, leaked);
    (void)r;
}

typedef struct {
    mstr val;
    mstr_scope_t sc;
} xthread_arg;

static void *xthread_read_fn(void *arg)
{
    xthread_arg *a = (xthread_arg *)arg;
    mstr_scope {
        (void)big(48, 'z'); /* same depth 1 on thread B */
        (void)mstr_ptr(&a->val);
    }
    return NULL;
}

static void d_cross_thread_region_ptr(void)
{
    mstr_scope {
        xthread_arg arg;
        pthread_t th;
        arg.val = big(48, 'x');
        pthread_create(&th, NULL, xthread_read_fn, &arg);
        pthread_join(th, NULL);
    }
}

static void *xthread_leave_fn(void *arg)
{
    xthread_arg *a = (xthread_arg *)arg;
    mstr_scope_leave(&a->sc);
    return NULL;
}

static void d_cross_thread_scope_leave(void)
{
    xthread_arg arg;
    pthread_t th;
    arg.sc = mstr_scope_enter();
    pthread_create(&th, NULL, xthread_leave_fn, &arg);
    pthread_join(th, NULL);
    mstr_scope_leave(&arg.sc);
}

static void d_unbox_freed_box(void)
{
    mstr_box b = mstr_own(big(48, 'f'));
    mstr_box_free(&b);
    (void)mstr_unbox(&b);
}

static void d_box_contains_freed(void)
{
    mstr_box b = mstr_own(big(48, 'g'));
    mstr_box_free(&b);
    (void)mstr_box_contains(&b, S("gg"));
}

int main(void)
{
    mstr_scope {
        mstr sso = mstr_from("short-sso");
        mstr lit = S("static-literal-longer-than-22-bytes");
        mstr reg = big(48, 'k');
        mstr_box bx = mstr_own(reg);
        mstr_shared *sh = mstr_share(reg);
        CHECK(strcmp(mstr_ptr(&sso), "short-sso") == 0);
        CHECK(strcmp(mstr_cstr_p(&lit), "static-literal-longer-than-22-bytes") == 0);
        CHECK(mstr_eq(mstr_unbox(&bx), reg));
        CHECK(mstr_eq(mstr_share_get(sh), reg));
        mstr_share_release(sh);
        mstr_box_free(&bx);
    }

    expect_death("region_ptr_after_scope", d_region_ptr_after_scope, "dangling or cross-thread");
    expect_death("view_cstr_after_scope", d_view_cstr_after_scope, "dangling or cross-thread");
    expect_death("own_after_scope", d_own_after_scope, "dangling or cross-thread");
    expect_death("share_after_scope", d_share_after_scope, "dangling or cross-thread");
    expect_death("promote_leaked_after_inner", d_promote_leaked_after_inner, "dangling or cross-thread");
    expect_death("cross_thread_region_ptr", d_cross_thread_region_ptr, "dangling or cross-thread");
    expect_death("cross_thread_scope_leave", d_cross_thread_scope_leave, "not live on this thread");
    expect_death("unbox_freed_box", d_unbox_freed_box, "already freed");
    expect_death("box_contains_freed", d_box_contains_freed, "already freed");

    printf("death_release: %d checks, %d failed\n", g_run, g_fail);
    return g_fail ? 1 : 0;
}
