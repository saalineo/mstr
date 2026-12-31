/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
/* ASan manual poisoning death tests: verify stale reads into rewound or
 * recycled arena memory are caught as use-after-poison in unchecked mode. */
#define _POSIX_C_SOURCE 200809L
#include "mstr.h"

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

static void expect_asan_poison(const char *name, body_fn f)
{
    int fd[2], st = 0, ok;
    char out[8192];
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
    ok = ((WIFEXITED(st) && WEXITSTATUS(st) != 0) || WIFSIGNALED(st)) &&
         strstr(out, "AddressSanitizer") != NULL &&
         strstr(out, "use-after-poison") != NULL;
    g_run++;
    if (!ok) {
        g_fail++;
        fprintf(stderr, "FAIL asan poison test '%s' (status %d)\n--- child stderr ---\n%s--------------------\n",
                name, st, out);
    }
}

static void stale_read_after_scope_exit(void)
{
    const char *volatile stale = NULL;
    volatile char sink = 0;
    mstr_scope {
        char buf[64];
        mstr s;
        memset(buf, 'a', sizeof buf);
        s = mstr_from_n(buf, 48);
        stale = mstr_ptr(&s);
    }
    sink = stale[0];
    (void)sink;
}

static void stale_read_detached_chunk(void)
{
    const char *volatile stale = NULL;
    volatile char sink = 0;
    mstr_scope {
        char *buf = (char *)malloc(70000);
        mstr s;
        if (!buf) _exit(2);
        memset(buf, 'b', 70000);
        s = mstr_from_n(buf, 70000);
        stale = mstr_ptr(&s);
        free(buf);
    }
    sink = stale[0];
    (void)sink;
}

static void stale_read_after_promote(void)
{
    const char *volatile stale = NULL;
    volatile char sink = 0;
    mstr_scope_t sc = mstr_scope_enter();
    mstr a, b;
    char buf[64];
    memset(buf, 'c', sizeof buf);
    a = mstr_from_n(buf, 48);
    memset(buf, 'd', sizeof buf);
    b = mstr_from_n(buf, 48);
    stale = mstr_ptr(&b);
    a = mstr_promote(&sc, a);
    (void)a;
    sink = stale[0];
    (void)sink;
}

int main(void)
{
    mstr_scope {
        mstr out;
        mstr_scope_t inner = mstr_scope_enter();
        char buf[64];
        mstr dead;
        memset(buf, 'x', sizeof buf);
        dead = mstr_from_n(buf, 40);
        (void)dead;
        out = mstr_from_n("promoted-payload-exceeding-sso-limit", 36);
        out = mstr_promote(&inner, out);
        CHECK(mstr_eq(out, S("promoted-payload-exceeding-sso-limit")));
    }

    expect_asan_poison("stale_read_after_scope_exit", stale_read_after_scope_exit);
    expect_asan_poison("stale_read_detached_chunk", stale_read_detached_chunk);
    expect_asan_poison("stale_read_after_promote", stale_read_after_promote);

    printf("asan_poison: %d checks, %d failed\n", g_run, g_fail);
    return g_fail ? 1 : 0;
}
