/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
#define _POSIX_C_SOURCE 200809L
#include "mstr.h"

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
        fprintf(stderr, "FAIL pipe_guard test '%s' (status %d)\n--- child stderr ---\n%s--------------------\n",
                name, st, out);
    }
}

static void d_stray_alloc_in_queued_pipe(void)
{
    mstr_scope {
        mstr_pipe_t p = mstr_pipe_begin_(S("  hello pipeline world over 22 bytes  "));
        mstr stray;
        (void)mstr_pipe_push_trim_(&p, 1, 1);
        stray = mstr_from("stray-arena-allocation-exceeding-sso");
        (void)stray;
        (void)mstr_pipe_hop_(&p, S(""));
    }
}

static void d_hop_after_end(void)
{
    mstr_scope {
        mstr_pipe_t p = mstr_pipe_begin_(S("  hello  "));
        (void)mstr_pipe_end_(&p);
        (void)mstr_pipe_hop_(&p, S("x"));
    }
}

static void d_double_end(void)
{
    mstr_scope {
        mstr_pipe_t p = mstr_pipe_begin_(S("  hello  "));
        (void)mstr_pipe_end_(&p);
        (void)mstr_pipe_end_(&p);
    }
}

static void d_hop_after_pipe_eq(void)
{
    mstr_scope {
        mstr_pipe_t p = mstr_pipe_begin_(S("  hello  "));
        (void)mstr_pipe_push_trim_(&p, 1, 1);
        (void)mstr_pipe_eq(&p, S("hello"));
        (void)mstr_pipe_end_(&p);
    }
}

static void test_early_exit_clears_guard(void)
{
    mstr_scope {
        /* Start a pipeline and exit the inner scope early without mstr_pipe_end_. */
        for (int i = 0; i < 1; i++) {
            mstr_scope_t inner = mstr_scope_enter();
            mstr_pipe_t p = mstr_pipe_begin_(S("  abandoned pipeline input over 22 bytes  "));
            (void)mstr_pipe_push_trim_(&p, 1, 1);
            mstr_scope_leave(&inner);
            break;
        }
        /* Subsequent allocations and pipelines must work normally. */
        mstr ok = mstr_from("subsequent-allocation-after-early-exit");
        CHECK(mstr_eq(ok, S("subsequent-allocation-after-early-exit")));
        mstr_pipe_t p2 = mstr_pipe_begin_(S("  works fine  "));
        (void)mstr_pipe_push_trim_(&p2, 1, 1);
        (void)mstr_pipe_push_case_(&p2, MSTR_ASCII_UPPER);
        CHECK(mstr_eq(mstr_pipe_end_(&p2), S("WORKS FINE")));
    }
}

int main(void)
{
    test_early_exit_clears_guard();
    expect_death("stray_alloc_in_queued_pipe", d_stray_alloc_in_queued_pipe, "arena allocation occurred inside active pipeline");
    expect_death("hop_after_end", d_hop_after_end, "invalid or uninitialized pipeline");
    expect_death("double_end", d_double_end, "invalid or uninitialized pipeline");
    expect_death("hop_after_pipe_eq", d_hop_after_pipe_eq, "invalid or uninitialized pipeline");

    printf("pipe_guard: %d checks, %d failed\n", g_run, g_fail);
    return g_fail ? 1 : 0;
}
