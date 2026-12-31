/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 saalineo */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "mstr.h"

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(__SANITIZE_ADDRESS__)
#define MSTR_ASAN_ENABLED_ 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define MSTR_ASAN_ENABLED_ 1
#endif
#endif

#ifdef MSTR_ASAN_ENABLED_
#include <sanitizer/asan_interface.h>
#define MSTR_ASAN_POISON_(addr, size)   ASAN_POISON_MEMORY_REGION((addr), (size))
#define MSTR_ASAN_UNPOISON_(addr, size) ASAN_UNPOISON_MEMORY_REGION((addr), (size))
#else
#define MSTR_ASAN_POISON_(addr, size)   ((void)0)
#define MSTR_ASAN_UNPOISON_(addr, size) ((void)0)
#endif

/* Architecture-specific SIMD feature detection.
 * SIMD is strictly optional: defining MSTR_NO_SIMD forces portable SWAR/scalar paths. */
#if (defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) || \
    defined(_WIN32) || defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86) || \
    defined(__aarch64__) || defined(_M_ARM64)
#define MSTR_LITTLE_ENDIAN_ 1
#else
#define MSTR_LITTLE_ENDIAN_ 0
#endif

#if !defined(MSTR_NO_SIMD) && defined(__AVX2__)
#define MSTR_SIMD_AVX2 1
#define MSTR_SIMD_SSE2 0
#define MSTR_SIMD_NEON 0
#define MSTR_SIMD_ENABLED 1
#define MSTR_UTF8_AVX2 1
#define MSTR_UTF8_SSSE3 0
#define MSTR_UTF8_NEON 0
#include <immintrin.h>
#elif !defined(MSTR_NO_SIMD) && (defined(__SSE2__) || (defined(_MSC_VER) && defined(_M_X64)))
#define MSTR_SIMD_AVX2 0
#define MSTR_SIMD_SSE2 1
#define MSTR_SIMD_NEON 0
#define MSTR_SIMD_ENABLED 1
#define MSTR_UTF8_AVX2 0
#if defined(__SSSE3__)
#define MSTR_UTF8_SSSE3 1
#include <tmmintrin.h>
#else
#define MSTR_UTF8_SSSE3 0
#endif
#if defined(__PCLMUL__)
#include <wmmintrin.h>
#endif
#define MSTR_UTF8_NEON 0
#include <emmintrin.h>
#elif !defined(MSTR_NO_SIMD) && (defined(__aarch64__) || defined(_M_ARM64)) && MSTR_LITTLE_ENDIAN_
#define MSTR_SIMD_AVX2 0
#define MSTR_SIMD_SSE2 0
#define MSTR_SIMD_NEON 1
#define MSTR_SIMD_ENABLED 1
#define MSTR_UTF8_AVX2 0
#define MSTR_UTF8_SSSE3 0
#define MSTR_UTF8_NEON 1
#include <arm_neon.h>
#else
#define MSTR_SIMD_AVX2 0
#define MSTR_SIMD_SSE2 0
#define MSTR_SIMD_NEON 0
#define MSTR_SIMD_ENABLED 0
#define MSTR_UTF8_AVX2 0
#define MSTR_UTF8_SSSE3 0
#define MSTR_UTF8_NEON 0
#endif

/* Bypass SIMD/SWAR prologues for SSO-sized inputs (<= 22 bytes). */
#define MSTR_SIMD_MIN_LEN (MSTR_SSO_MAX + 1u)

#if defined(__unix__) || defined(__APPLE__)
#include <pthread.h>
#define MSTR_HAVE_PTHREAD 1
#endif

#if defined(__GNUC__) || defined(__clang__)
#define MSTR_TLS __thread
#elif defined(_MSC_VER)
#define MSTR_TLS __declspec(thread)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define MSTR_TLS _Thread_local
#else
#error "no thread-local storage keyword known for this compiler"
#endif

void mstr_fail_(const char *file, int line, const char *msg)
{
    if (file) fprintf(stderr, "mstr: %s (at %s:%d)\n", msg, file, line);
    else fprintf(stderr, "mstr: %s\n", msg);
    abort();
}

/* Thread-local arena*/

#define CHUNK_HDR 32u
#define CHUNK_FIRST (64u * 1024u)
#define CHUNK_MAX (1024u * 1024u) /* growth cap; also the largest chunk we cache */
#define FREELIST_MAX 4u
#define BLOCK_BITS 20u /* serials are handed out in blocks of 2^20 per thread */
#define BOX_KEY_BITS 16u /* box keys are handed out in blocks of 2^16 per thread */
#define QUAR_SIZE 64u
#define RING_SIZE 256u /* remembers where recent scopes were entered (checked mode) */
#define DEPTH_MAX 0xFFFFu

typedef struct chunk {
    struct chunk *prev; /* older chunk; also links the free list / detached pool */
    size_t cap, used;
} chunk;

typedef char chunk_hdr_fits_[(sizeof(chunk) <= CHUNK_HDR) ? 1 : -1];

typedef struct frame {
    uint64_t serial;
    const char *file;
    int line;
    int strict;
    size_t base_used;
    size_t budget;
    int bounded;
} frame;

typedef struct ringent {
    uint64_t serial;
    const char *file;
    int line;
} ringent;

typedef struct tstate {
    chunk *cur;
    chunk *freelist;
    size_t nfree, next_size;
    size_t live_bytes;
    frame *frames; /* frames[d] describes the scope at depth d; 0 = root */
    unsigned cap, depth;
    unsigned noalloc_depth;
    const char *noalloc_file;
    int noalloc_line;
    uint64_t counter, block_end;
    uint64_t box_key, box_key_end;
    int inited, warned_root;
    mstr_stats stats;
#ifdef MSTR_CHECKED
    ringent ring[RING_SIZE];
    void *quar[QUAR_SIZE]; /* recently freed box buffers (double-free detection) */
    unsigned qpos;
#endif
} tstate;

static MSTR_TLS tstate g_ts;

/*  atomics: C11 <stdatomic.h> when available, else compiler builtins */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L && !defined(__STDC_NO_ATOMICS__)
#include <stdatomic.h>
typedef _Atomic uint64_t mstr_au64;
static uint64_t a_add(mstr_au64 *p, uint64_t v) { return atomic_fetch_add_explicit(p, v, memory_order_relaxed); }
static uint64_t a_sub_acqrel(mstr_au64 *p, uint64_t v) { return atomic_fetch_sub_explicit(p, v, memory_order_acq_rel); }
static uint64_t a_load(mstr_au64 *p) { return atomic_load_explicit(p, memory_order_relaxed); }
static void a_store(mstr_au64 *p, uint64_t v) { atomic_store_explicit(p, v, memory_order_relaxed); }
#elif defined(__GNUC__) || defined(__clang__)
typedef uint64_t mstr_au64;
static uint64_t a_add(mstr_au64 *p, uint64_t v) { return __atomic_fetch_add(p, v, __ATOMIC_RELAXED); }
static uint64_t a_sub_acqrel(mstr_au64 *p, uint64_t v) { return __atomic_fetch_sub(p, v, __ATOMIC_ACQ_REL); }
static uint64_t a_load(mstr_au64 *p) { return __atomic_load_n(p, __ATOMIC_RELAXED); }
static void a_store(mstr_au64 *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELAXED); }
#elif defined(_MSC_VER)
#include <intrin.h>
typedef volatile uint64_t mstr_au64;
static uint64_t a_add(mstr_au64 *p, uint64_t v) { return (uint64_t)_InterlockedExchangeAdd64((volatile __int64 *)p, (__int64)v); }
static uint64_t a_sub_acqrel(mstr_au64 *p, uint64_t v) { return (uint64_t)_InterlockedExchangeAdd64((volatile __int64 *)p, -(__int64)v); }
static uint64_t a_load(mstr_au64 *p) { return (uint64_t)_InterlockedOr64((volatile __int64 *)p, 0); }
static void a_store(mstr_au64 *p, uint64_t v) { (void)_InterlockedExchange64((volatile __int64 *)p, (__int64)v); }
#else
#error "no atomics available for this compiler"
#endif

/*  global state
 * g_next_block: hands out serial blocks so serials are unique across threads.
 * g_alloc/g_oom/g_used: write-once-before-first-use configuration. */
static mstr_au64 g_next_block = 1; /* block 0 is never used: serial 0 = immortal */
static mstr_au64 g_next_box_block = 1; /* block 0 is never used: key 0 = invalid */
static mstr_au64 g_used;           /* set by the first library allocation */

static void *def_alloc(size_t n, void *ctx) { (void)ctx; return malloc(n); }
static void *def_realloc(void *p, size_t n, void *ctx) { (void)ctx; return realloc(p, n); }
static void def_free(void *p, void *ctx) { (void)ctx; free(p); }
static mstr_allocator g_alloc = {def_alloc, def_realloc, def_free, 0};
static mstr_oom_handler g_oom;
static void *g_oom_ctx;

void mstr_set_allocator(mstr_allocator a)
{
    if (a_load(&g_used)) mstr_fail_(0, 0, "mstr_set_allocator: must be called before first use of the library");
    if (!a.alloc || !a.free) mstr_fail_(0, 0, "mstr_set_allocator: alloc and free are required");
    g_alloc = a;
}

void mstr_set_oom_handler(mstr_oom_handler h, void *ctx)
{
    if (a_load(&g_used)) mstr_fail_(0, 0, "mstr_set_oom_handler: must be called before first use of the library");
    g_oom = h;
    g_oom_ctx = ctx;
}

static void oom_(size_t n)
{
    if (g_oom) {
        g_oom(n, g_oom_ctx);
        mstr_fail_(0, 0, "out of memory: the oom handler returned (it must not)");
    }
    fprintf(stderr, "mstr: out of memory (%lu bytes requested)\n", (unsigned long)n);
    abort();
}

static void *mm_alloc(size_t n)
{
    void *p;
    a_store(&g_used, 1);
    p = g_alloc.alloc(n, g_alloc.ctx);
    if (!p) oom_(n);
    return p;
}

static void mm_free(void *p) { g_alloc.free(p, g_alloc.ctx); }

/* Grow a block from old_n to new_n bytes (contents preserved). */
static void *mm_grow(void *p, size_t old_n, size_t new_n)
{
    void *q;
    if (g_alloc.realloc) {
        a_store(&g_used, 1);
        q = g_alloc.realloc(p, new_n, g_alloc.ctx);
        if (!q) oom_(new_n);
        return q;
    }
    q = mm_alloc(new_n);
    memcpy(q, p, old_n);
    mm_free(p);
    return q;
}

static void *xmalloc(size_t n) { return mm_alloc(n); }

static char *cdata(chunk *c) { return (char *)c + CHUNK_HDR; }

static uint64_t next_serial(tstate *t)
{
    if (t->counter >= t->block_end) {
        uint64_t blk = a_add(&g_next_block, 1u);
        if (blk >= ((uint64_t)1 << (40u - BLOCK_BITS))) mstr_fail_(0, 0, "scope serial space exhausted");
        t->counter = blk << BLOCK_BITS;
        t->block_end = (blk + 1u) << BLOCK_BITS;
    }
    return t->counter++;
}

static uint32_t next_box_key(tstate *t)
{
    if (t->box_key >= t->box_key_end) {
        uint64_t blk = a_add(&g_next_box_block, 1u);
        if (blk >= ((uint64_t)1 << (32u - BOX_KEY_BITS))) mstr_fail_(0, 0, "box key space exhausted");
        t->box_key = blk << BOX_KEY_BITS;
        t->box_key_end = (blk + 1u) << BOX_KEY_BITS;
    }
    return (uint32_t)t->box_key++;
}

static void ts_free(tstate *t)
{
    chunk *c;
    while (t->cur) { c = t->cur; t->cur = c->prev; MSTR_ASAN_UNPOISON_(cdata(c), c->cap); mm_free(c); }
    while (t->freelist) { c = t->freelist; t->freelist = c->prev; MSTR_ASAN_UNPOISON_(cdata(c), c->cap); mm_free(c); }
    mm_free(t->frames);
#ifdef MSTR_CHECKED
    { unsigned i; for (i = 0; i < QUAR_SIZE; i++) if (t->quar[i]) mm_free(t->quar[i]); }
#endif
    memset(t, 0, sizeof *t);
}

#ifdef MSTR_HAVE_PTHREAD
static pthread_key_t g_key;
static pthread_once_t g_key_once = PTHREAD_ONCE_INIT;
static void key_dtor(void *p) { ts_free((tstate *)p); }
static void key_make(void) { (void)pthread_key_create(&g_key, key_dtor); }
#endif

static tstate *ts_get(void)
{
    tstate *t = &g_ts;
    if (!t->inited) {
        t->cap = 16;
        t->frames = (frame *)xmalloc(t->cap * sizeof(frame));
        memset(t->frames, 0, t->cap * sizeof(frame));
        t->frames[0].serial = next_serial(t); /* root scope */
#ifdef MSTR_CHECKED
        t->ring[t->frames[0].serial % RING_SIZE].serial = t->frames[0].serial;
#endif
        t->depth = 0;
        t->next_size = CHUNK_FIRST;
        t->inited = 1;
#ifdef MSTR_HAVE_PTHREAD
        (void)pthread_once(&g_key_once, key_make);
        (void)pthread_setspecific(g_key, t); /* run ts_free at thread exit */
#endif
    }
    return t;
}

void mstr_thread_cleanup(void)
{
    if (g_ts.inited) ts_free(&g_ts);
}

static void release_list(tstate *t, chunk *list)
{
    while (list) {
        chunk *c = list;
        list = c->prev;
        if (c->cap <= CHUNK_MAX && t->nfree < FREELIST_MAX) {
            MSTR_ASAN_POISON_(cdata(c), c->cap);
            c->prev = t->freelist;
            t->freelist = c;
            t->nfree++;
        } else {
            MSTR_ASAN_UNPOISON_(cdata(c), c->cap);
            mm_free(c);
        }
    }
}

/* Remove and return a chunk with cap >= need: pool, then free list, then malloc. */
static chunk *chunk_take(tstate *t, size_t need, chunk **pool)
{
    chunk **pp, *c, *none = 0;
    for (pp = pool ? pool : &none; *pp; pp = &(*pp)->prev)
        if ((*pp)->cap >= need) { c = *pp; *pp = c->prev; goto found; }
    for (pp = &t->freelist; *pp; pp = &(*pp)->prev)
        if ((*pp)->cap >= need) { c = *pp; *pp = c->prev; t->nfree--; goto found; }
    {
        size_t cap = t->next_size;
        if (need > cap) cap = need; /* oversized: dedicated chunk */
        else if (cap < CHUNK_MAX) t->next_size = cap * 2;
        c = (chunk *)xmalloc(CHUNK_HDR + cap);
        c->cap = cap;
        MSTR_ASAN_POISON_(cdata(c), c->cap);
    }
found:
    c->prev = 0;
    c->used = 0;
    return c;
}

static size_t round8(size_t n)
{
    if (n > (size_t)-1 / 2) mstr_fail_(0, 0, "allocation size overflow");
    return (n + 7u) & ~(size_t)7u;
}

static size_t scope_remaining_at_(const tstate *t, unsigned max_depth)
{
    size_t rem = (size_t)-1;
    unsigned d;
    for (d = 0; d <= max_depth; d++) {
        const frame *f = &t->frames[d];
        if (f->bounded) {
            size_t used = t->live_bytes - f->base_used;
            size_t avail = (used < f->budget) ? (f->budget - used) : 0;
            if (avail < rem) rem = avail;
        }
    }
    return rem;
}

static void enforce_budget_at_(const tstate *t, unsigned max_depth, size_t sz, size_t base_live,
                               const char *file, int line, const char *op)
{
    unsigned d;
    for (d = 0; d <= max_depth; d++) {
        const frame *f = &t->frames[d];
        if (f->bounded) {
            size_t used = base_live - f->base_used;
            size_t avail = (used < f->budget) ? (f->budget - used) : 0;
            if (sz > avail) {
                char msg[192];
                const char *err_file = file ? file : f->file;
                int err_line = file ? line : f->line;
                snprintf(msg, sizeof msg,
                         "%s: scope allocation budget exceeded (need %llu bytes, %llu remaining of %llu at depth %u)",
                         op, (unsigned long long)sz, (unsigned long long)avail, (unsigned long long)f->budget, d);
                mstr_fail_(err_file, err_line, msg);
            }
        }
    }
}

static void enforce_noalloc_(const tstate *t, const char *op)
{
    if (t->noalloc_depth > 0) {
        char msg[160];
        snprintf(msg, sizeof msg, "%s: arena allocation forbidden inside active noalloc guard", op);
        mstr_fail_(t->noalloc_file, t->noalloc_line, msg);
    }
}

void mstr_noalloc_enter_(const char *file, int line)
{
    tstate *t = ts_get();
    if (t->noalloc_depth == (unsigned)-1) mstr_fail_(file, line, "mstr_noalloc_enter: guard nesting overflow");
    if (t->noalloc_depth == 0) {
        t->noalloc_file = file;
        t->noalloc_line = line;
    }
    t->noalloc_depth++;
}

void mstr_noalloc_leave_(const char *file, int line)
{
    tstate *t = ts_get();
    if (t->noalloc_depth == 0) mstr_fail_(file, line, "mstr_noalloc_leave: no active noalloc guard on this thread");
    t->noalloc_depth--;
    if (t->noalloc_depth == 0) {
        t->noalloc_file = 0;
        t->noalloc_line = 0;
    }
}

static void *arena_alloc(tstate *t, size_t n)
{
    size_t sz = round8(n);
    chunk *c;
    void *p;
#ifdef MSTR_CHECKED
    if (t->depth == 0 && !t->warned_root) {
        t->warned_root = 1;
        if (!getenv("MSTR_NO_ROOT_WARNING"))
            fprintf(stderr, "mstr: warning: allocating in the implicit root scope; memory is only "
                            "reclaimed at thread exit. Open an mstr_scope (set MSTR_NO_ROOT_WARNING to silence)\n");
    }
#endif
    enforce_noalloc_(t, "arena_alloc");
    enforce_budget_at_(t, t->depth, sz, t->live_bytes, 0, 0, "arena_alloc");
    c = t->cur;
#ifdef MSTR_STATS
    t->stats.bumps++;
    t->stats.bytes += sz;
#endif
    if (!c || c->cap - c->used < sz) {
        chunk *nc = chunk_take(t, sz, 0);
        nc->prev = c;
        t->cur = c = nc;
    }
    p = cdata(c) + c->used;
    c->used += sz;
    t->live_bytes += sz;
    MSTR_ASAN_UNPOISON_(p, n);
    return p;
}

void *mstr_scope_alloc(size_t n) { return arena_alloc(ts_get(), n); }

/* Rewind to a bookmark; returns the detached chunks (still intact) so that
 * promote can read from them before they are recycled. */
static chunk *rewind_detach(tstate *t, chunk *b, size_t off, size_t *old_used)
{
    chunk *pool = 0;
    while (t->cur && t->cur != b) {
        chunk *c = t->cur;
        t->cur = c->prev;
        t->live_bytes -= c->used;
        c->prev = pool;
        pool = c;
    }
    if (t->cur != b) mstr_fail_(0, 0, "arena corrupted: scope bookmark not found");
    if (old_used) *old_used = b ? b->used : 0;
    if (b) {
        assert(off <= b->used);
        t->live_bytes -= (b->used - off);
        b->used = off;
    }
    return pool;
}

/* Poison rewound space in the bookmark chunk and any unused tail of a fresh
 * destination chunk after promote/pipe commit has finished reading sources. */
static void asan_poison_rewound_(chunk *b, size_t boff, size_t old_used, chunk *dest_c, size_t sz)
{
#ifdef MSTR_ASAN_ENABLED_
    if (dest_c == b) {
        if (b && boff + sz < old_used) {
            MSTR_ASAN_POISON_(cdata(b) + boff + sz, old_used - (boff + sz));
        }
    } else {
        if (b && old_used > boff) {
            MSTR_ASAN_POISON_(cdata(b) + boff, old_used - boff);
        }
        if (dest_c && sz < dest_c->cap) {
            MSTR_ASAN_POISON_(cdata(dest_c) + sz, dest_c->cap - sz);
        }
    }
#else
    (void)b; (void)boff; (void)old_used; (void)dest_c; (void)sz;
#endif
}

size_t mstr_debug_arena_used_(void)
{
    size_t n = 0;
    chunk *c;
    for (c = ts_get()->cur; c; c = c->prev) n += c->used;
    return n;
}
size_t mstr_debug_chunk_count_(void)
{
    size_t n = 0;
    chunk *c;
    for (c = ts_get()->cur; c; c = c->prev) n++;
    return n;
}
size_t mstr_debug_free_chunks_(void) { return ts_get()->nfree; }


/* Scopes */

static mstr_scope_t scope_enter_impl_(const char *file, int line, int strict, int bounded, size_t max_bytes)
{
    tstate *t = ts_get();
    mstr_scope_t s;
    if (t->depth >= DEPTH_MAX) mstr_fail_(file, line, "scopes nested too deeply (65535)");
    if (t->depth + 1u >= t->cap) {
        unsigned ncap = t->cap * 2u;
        t->frames = (frame *)mm_grow(t->frames, t->cap * sizeof(frame), ncap * sizeof(frame));
        t->cap = ncap;
    }
    s.chunk = t->cur;
    s.off = t->cur ? t->cur->used : 0;
    s.serial = next_serial(t);
    s.depth = ++t->depth;
    s.active = 1;
    s.file = file;
    s.line = line;
    t->frames[s.depth].serial = s.serial;
    t->frames[s.depth].file = file;
    t->frames[s.depth].line = line;
    t->frames[s.depth].strict = strict;
    t->frames[s.depth].base_used = t->live_bytes;
    t->frames[s.depth].budget = max_bytes;
    t->frames[s.depth].bounded = bounded;
#ifdef MSTR_CHECKED
    t->ring[s.serial % RING_SIZE].serial = s.serial;
    t->ring[s.serial % RING_SIZE].file = file;
    t->ring[s.serial % RING_SIZE].line = line;
#endif
    return s;
}

mstr_scope_t mstr_scope_enter_(const char *file, int line) { return scope_enter_impl_(file, line, 0, 0, 0); }

mstr_scope_t mstr_scope_enter_strict_(const char *file, int line) { return scope_enter_impl_(file, line, 1, 0, 0); }

mstr_scope_t mstr_scope_enter_sized_(size_t max_bytes, const char *file, int line)
{
    return scope_enter_impl_(file, line, 0, 1, max_bytes);
}

size_t mstr_scope_used(void)
{
    tstate *t = ts_get();
    return t->live_bytes - t->frames[t->depth].base_used;
}

size_t mstr_scope_remaining(void)
{
    tstate *t = ts_get();
    return scope_remaining_at_(t, t->depth);
}

#define BOX_HDR 24u
#define BOX_MAGIC_LIVE 0x4D535452u /* "MSTR" */
#define BOX_MAGIC_DEAD 0x44454144u /* "DEAD" */
enum { BOX_EMPTY = 0, BOX_SMALL = 1, BOX_HEAP = 2, BOX_FREED = 3 };

typedef struct bhdr {
    uint32_t magic;
    uint32_t key;
    uint64_t len;
    uint64_t fp; /* 0 = uncomputed; lazily populated on first mstr_box_contains */
} bhdr;
typedef char bhdr_fits_[(sizeof(bhdr) == BOX_HDR) ? 1 : -1];

static void check_sso_(const mstr *s)
{
    unsigned char tag = s->b[MSTR_TAG_];
    size_t n = mstr_sso_len_(s), i;
    if ((tag & MSTR_VIEW_BOX_) != 0 || n > MSTR_SSO_MAX) {
        fprintf(stderr, "mstr: corrupted SSO metadata (tag 0x%02x, len %lu)\n", (unsigned)tag, (unsigned long)n);
        abort();
    }
    if (s->b[n] != '\0') {
        fprintf(stderr, "mstr: SSO string is not NUL-terminated (len %lu)\n", (unsigned long)n);
        abort();
    }
    for (i = n + 1u; i < MSTR_TAG_; i++) {
        if (s->b[i] != 0) {
            fprintf(stderr, "mstr: corrupted SSO padding or uninitialized stack value (len %lu, byte %lu)\n",
                    (unsigned long)n, (unsigned long)i);
            abort();
        }
    }
}

static void check_static_(const mstr *s)
{
    unsigned char tag = s->b[MSTR_TAG_];
    const char *p;
    size_t n;
    unsigned d = mstr_depth_(s);
    uint64_t ser = mstr_serial_(s);
    if (tag != MSTR_STATIC) {
        fprintf(stderr, "mstr: corrupted STATIC tag (0x%02x)\n", (unsigned)tag);
        abort();
    }
    if (d != 0 || ser != 0) {
        fprintf(stderr, "mstr: corrupted STATIC metadata (depth %u, serial %llu)\n", d, (unsigned long long)ser);
        abort();
    }
    memcpy(&p, s->b, sizeof p);
    memcpy(&n, s->b + 8, sizeof n);
    if (!p || n <= MSTR_SSO_MAX) {
        fprintf(stderr, "mstr: corrupted STATIC payload (ptr %p, len %lu)\n", (const void *)p, (unsigned long)n);
        abort();
    }
}

static void check_box_view_(const mstr *s)
{
    unsigned char tag = s->b[MSTR_TAG_];
    const char *p;
    size_t n;
    uintptr_t aligned_p, off_bytes, off_in_box;
    const char *raw;
    bhdr h;
    uint32_t key = mstr_box_key_(s);
    uint32_t off24 = mstr_box_off24_(s);
    if (tag != (unsigned char)(MSTR_VIEW | MSTR_VIEW_BOX_)) {
        fprintf(stderr, "mstr: corrupted box view tag (0x%02x)\n", (unsigned)tag);
        abort();
    }
    memcpy(&p, s->b, sizeof p);
    memcpy(&n, s->b + 8, sizeof n);
    if (!p || n <= MSTR_SSO_MAX || key == 0) {
        fprintf(stderr, "mstr: corrupted box view metadata (key %u, len %lu)\n", (unsigned)key, (unsigned long)n);
        abort();
    }
    aligned_p = (uintptr_t)p & ~(uintptr_t)7;
    off_bytes = (uintptr_t)off24 << 3;
    if (aligned_p <= off_bytes + BOX_HDR) {
        fprintf(stderr, "mstr: corrupted box view offset (key %u, off24 %u)\n", (unsigned)key, (unsigned)off24);
        abort();
    }
    raw = (const char *)(aligned_p - off_bytes - BOX_HDR);
    memcpy(&h, raw, sizeof h);
    if (h.magic != BOX_MAGIC_LIVE || h.key == 0 || h.key != key) {
        fprintf(stderr, "mstr: box view (key %u) used after box was freed\n", (unsigned)key);
        abort();
    }
    off_in_box = off_bytes + ((uintptr_t)p & (uintptr_t)7);
    if (h.len <= MSTR_SSO_MAX || (uint64_t)off_in_box > h.len || (uint64_t)n > h.len - (uint64_t)off_in_box) {
        fprintf(stderr, "mstr: corrupted box view bounds (key %u, off %lu, len %lu, box_len %llu)\n",
                (unsigned)key, (unsigned long)off_in_box, (unsigned long)n, (unsigned long long)h.len);
        abort();
    }
}

void mstr_check_(const mstr *s)
{
    unsigned st, d;
    unsigned char tag;
    const char *p;
    size_t n;
    uint64_t ser;
    tstate *t;
    if (!s) mstr_fail_(0, 0, "mstr_check_: null pointer");
    st = mstr_state(s);
    if (st == MSTR_SSO) {
        check_sso_(s);
        return;
    }
    if (st == MSTR_STATIC) {
        check_static_(s);
        return;
    }
    if (mstr_is_box_view_(s)) {
        check_box_view_(s);
        return;
    }
    tag = s->b[MSTR_TAG_];
    if (tag != (unsigned char)st) {
        fprintf(stderr, "mstr: corrupted %s tag (0x%02x)\n", st == MSTR_REGION ? "REGION" : "VIEW", (unsigned)tag);
        abort();
    }
    memcpy(&p, s->b, sizeof p);
    memcpy(&n, s->b + 8, sizeof n);
    if (!p || n <= MSTR_SSO_MAX) {
        fprintf(stderr, "mstr: corrupted %s payload (ptr %p, len %lu)\n",
                st == MSTR_REGION ? "REGION" : "VIEW", (const void *)p, (unsigned long)n);
        abort();
    }
    ser = mstr_serial_(s);
    d = mstr_depth_(s);
    if (ser == 0) {
        if (st == MSTR_REGION || d != 0) {
            fprintf(stderr, "mstr: corrupted %s metadata (depth %u, serial 0)\n",
                    st == MSTR_REGION ? "REGION" : "VIEW", d);
            abort();
        }
        return; /* VIEW into STATIC / shared / >128MB box: immortal */
    }
    t = ts_get();
    if (d <= t->depth && t->frames[d].serial == ser) return;
#ifdef MSTR_CHECKED
    if (t->ring[ser % RING_SIZE].serial == ser) {
        const ringent *r = &t->ring[ser % RING_SIZE];
        if (r->file)
            fprintf(stderr, "mstr: string from scope entered at %s:%d used after it ended (depth %u)\n", r->file,
                    r->line, d);
        else
            fprintf(stderr, "mstr: string from the implicit root scope used after it ended (depth %u)\n", d);
        abort();
    }
#endif
    fprintf(stderr,
            "mstr: string from scope (depth %u, serial %llu) used after it ended, or on a different thread than "
            "the one that created it\n",
            d, (unsigned long long)ser);
    abort();
}

void mstr_check_release_(const mstr *s)
{
    unsigned st, d;
    uint64_t ser;
    tstate *t;
    if (!s) mstr_fail_(0, 0, "mstr_check_release_: null pointer");
    st = mstr_state(s);
    if (st == MSTR_SSO || st == MSTR_STATIC || mstr_is_box_view_(s)) return;
    ser = mstr_serial_(s);
    if (ser == 0) return; /* VIEW into STATIC / shared / >128MB box: immortal */
    d = mstr_depth_(s);
    t = ts_get();
    if (d <= t->depth && t->frames[d].serial == ser) return;
    mstr_fail_(0, 0, "mstr: dangling or cross-thread string used after its scope ended");
}

/* Is `s` still the scope it claims to be on this thread's stack? */
static int scope_live(const tstate *t, const mstr_scope_t *s)
{
    return s->active && s->depth >= 1 && t->depth >= s->depth && t->frames[s->depth].serial == s->serial;
}

static int inner_frames_strict_(const tstate *t, unsigned from_depth)
{
    unsigned d;
    for (d = from_depth; d <= t->depth; d++) {
        if (!t->frames[d].strict) return 0;
    }
    return 1;
}

void mstr_scope_leave(mstr_scope_t *s)
{
    tstate *t;
    unsigned d;
    if (!s) {
#if defined(MSTR_CHECKED) || defined(MSTR_RELEASE_CHECKS)
        mstr_fail_(0, 0, "mstr_scope_leave: null pointer");
#endif
        return;
    }
    if (!s->active) return;
    t = ts_get();
    if (!scope_live(t, s)) { /* an enclosing scope already unwound us */
#if defined(MSTR_CHECKED) || defined(MSTR_RELEASE_CHECKS)
        mstr_fail_(s->file, s->line,
                   "mstr_scope_leave: scope is not live on this thread (left on another thread, or already unwound)");
#endif
        s->active = 0;
        return;
    }
    if (s->depth != t->depth) {
        if (!inner_frames_strict_(t, s->depth + 1u)) {
            mstr_fail_(s->file, s->line,
                       "mstr_scope_leave: out-of-order leave (expected top depth, inner scope still active)");
        }
    }
    s->active = 0;
    {
        chunk *b = (chunk *)s->chunk;
        size_t old_used = 0;
        chunk *pool = rewind_detach(t, b, s->off, &old_used);
        asan_poison_rewound_(b, s->off, old_used, 0, 0);
        release_list(t, pool);
    }
    for (d = s->depth; d <= t->depth; d++) {
        t->frames[d].serial = 0;
        t->frames[d].strict = 0;
        t->frames[d].base_used = 0;
        t->frames[d].budget = 0;
        t->frames[d].bounded = 0;
    }
    t->depth = s->depth - 1u;
}


/* Allocation of results */

static size_t add_(size_t a, size_t b);

/* Build space for an n-byte result. n <= 22 -> SSO inside *out (the caller
 * fills the returned pointer, which points into *out); else a REGION in the
 * current scope, already NUL-terminated. */
static char *new_(size_t n, mstr *out)
{
    tstate *t;
    char *p;
    if (n <= MSTR_SSO_MAX) {
        *out = mstr_make_sso_("", 0);
        out->b[MSTR_TAG_] = (unsigned char)(n << 2);
        return (char *)out->b;
    }
    t = ts_get();
    p = (char *)arena_alloc(t, add_(n, 1u));
    p[n] = '\0';
    *out = mstr_make_long_(MSTR_REGION, p, n, t->depth, t->frames[t->depth].serial);
    return p;
}

static size_t add_(size_t a, size_t b)
{
    if (a > (size_t)-1 - b) mstr_fail_(0, 0, "string length overflow");
    return a + b;
}
static size_t mul_(size_t a, size_t b)
{
    if (a && b > (size_t)-1 / a) mstr_fail_(0, 0, "string length overflow");
    return a * b;
}

mstr mstr_from_n(const char *p, size_t n)
{
    mstr r;
    char *d = new_(n, &r);
    if (n) memcpy(d, p, n);
    return r;
}

mstr mstr_from(const char *cstr)
{
    return mstr_from_n(cstr, strlen(cstr)); /* strlen on C input, never on mstr data */
}

mstr mstr_promote_(mstr_scope_t *s, mstr v, const char *file, int line)
{
    tstate *t = ts_get();
    unsigned st = mstr_state(&v);
    size_t n, sz;
    const char *p;
    chunk *b = (chunk *)s->chunk;
    size_t boff = s->off, old_used = 0;
    chunk *pool, *c;
    char *dest;
    if (!scope_live(t, s)) mstr_fail_(file, line, "mstr_promote: scope is not the live scope of this thread");
    if (t->depth != s->depth) mstr_fail_(file, line, "mstr_promote: scope has unclosed inner scopes");
    MSTR_VALIDATE_BOUNDARY_(&v);
    /* Nothing to copy if the bytes do not live in this scope's arena range. */
    if (st == MSTR_SSO || st == MSTR_STATIC || mstr_is_box_view_(&v) || mstr_serial_(&v) == 0 || mstr_depth_(&v) < s->depth) {
        mstr_scope_leave(s);
        return v;
    }
    n = mstr_len(v);
    p = mstr_ptr(&v);
    sz = round8(add_(n, 1u));
    enforce_noalloc_(t, "mstr_promote");
    enforce_budget_at_(t, s->depth - 1u, sz, t->frames[s->depth].base_used, file, line, "mstr_promote");
    pool = rewind_detach(t, b, boff, &old_used); /* source bytes stay intact */
    s->active = 0;
    t->frames[s->depth].serial = 0;
    t->frames[s->depth].strict = 0;
    t->frames[s->depth].base_used = 0;
    t->frames[s->depth].budget = 0;
    t->frames[s->depth].bounded = 0;
    t->depth = s->depth - 1u;
    c = t->cur;
    if (!c || c->cap - c->used < sz) {
        chunk *nc = chunk_take(t, sz, &pool);
        nc->prev = c;
        t->cur = c = nc;
    }
    dest = cdata(c) + c->used;
    MSTR_ASAN_UNPOISON_(dest, add_(n, 1u));
    memmove(dest, p, n); /* may overlap the source (same chunk, shifting down) */
    dest[n] = '\0';
    c->used += sz;
    t->live_bytes += sz;
    asan_poison_rewound_(b, boff, old_used, c, sz);
    release_list(t, pool);
    return mstr_make_long_(MSTR_REGION, dest, n, t->depth, t->frames[t->depth].serial);
}

typedef struct promote_item_ {
    size_t orig_idx;
    size_t chunk_idx;
    size_t off;
    size_t len;
    size_t range_idx;
} promote_item_;

typedef struct promote_range_ {
    size_t chunk_idx;
    size_t start;
    size_t end;
    chunk *src_chunk;
    char *dest;
} promote_range_;

static int needs_promote_(const mstr_scope_t *s, const mstr *v)
{
    unsigned st = mstr_state(v);
    return st != MSTR_SSO && st != MSTR_STATIC && !mstr_is_box_view_(v) &&
           mstr_serial_(v) != 0 && mstr_depth_(v) >= s->depth;
}

static int cmp_promote_item_(const void *a, const void *b)
{
    const promote_item_ *x = (const promote_item_ *)a;
    const promote_item_ *y = (const promote_item_ *)b;
    if (x->chunk_idx != y->chunk_idx) return (x->chunk_idx < y->chunk_idx) ? -1 : 1;
    if (x->off != y->off) return (x->off < y->off) ? -1 : 1;
    if (x->len != y->len) return (x->len < y->len) ? -1 : 1;
    return (x->orig_idx < y->orig_idx) ? -1 : (x->orig_idx > y->orig_idx);
}

void mstr_promote_n_(mstr_scope_t *s, mstr *vals, size_t count, const char *file, int line)
{
    tstate *t = ts_get();
    chunk *b = (chunk *)s->chunk;
    size_t boff = s->off, old_used = 0;
    size_t i, k, n_prom = 0, nchunks = 0, nr = 0, total_sz = 0;
    promote_item_ stack_items[32], *items = stack_items;
    promote_range_ stack_ranges[32], *ranges = stack_ranges;
    chunk *stack_chunks[16], **chunks = stack_chunks;
    chunk *c, *pool;

    if (!scope_live(t, s)) mstr_fail_(file, line, "mstr_promote_n: scope is not the live scope of this thread");
    if (t->depth != s->depth) mstr_fail_(file, line, "mstr_promote_n: scope has unclosed inner scopes");
    if (count > 0 && !vals) mstr_fail_(file, line, "mstr_promote_n: null values array");
    for (i = 0; i < count; i++) {
        MSTR_VALIDATE_BOUNDARY_(&vals[i]);
        if (needs_promote_(s, &vals[i])) n_prom++;
    }
    if (n_prom == 0) {
        mstr_scope_leave(s);
        return;
    }

    for (c = t->cur; c != b; c = c->prev) nchunks++;
    nchunks++; /* include bookmark chunk b (or NULL if b == NULL, though n_prom > 0 implies t->cur != NULL) */
    if (nchunks > 16) chunks = (chunk **)xmalloc(mul_(nchunks, sizeof(chunk *)));
    {
        size_t idx = nchunks - 1u;
        for (c = t->cur; c != b; c = c->prev) chunks[idx--] = c;
        chunks[0] = b;
    }

    if (n_prom > 32) {
        items = (promote_item_ *)xmalloc(mul_(n_prom, sizeof(promote_item_)));
        ranges = (promote_range_ *)xmalloc(mul_(n_prom, sizeof(promote_range_)));
    }

    k = 0;
    for (i = 0; i < count; i++) {
        const char *p;
        size_t ci;
        if (!needs_promote_(s, &vals[i])) continue;
        p = mstr_ptr(&vals[i]);
        for (ci = 0; ci < nchunks; ci++) {
            chunk *ch = chunks[ci];
            const char *lo, *hi;
            if (!ch) continue;
            lo = cdata(ch) + (ci == 0 ? boff : 0);
            hi = cdata(ch) + ch->used;
            if ((uintptr_t)p >= (uintptr_t)lo && (uintptr_t)p < (uintptr_t)hi) {
                items[k].orig_idx = i;
                items[k].chunk_idx = ci;
                items[k].off = (size_t)(p - cdata(ch));
                items[k].len = mstr_len(vals[i]);
                items[k].range_idx = 0;
                k++;
                break;
            }
        }
        if (ci == nchunks) mstr_fail_(file, line, "mstr_promote_n: value pointer outside scope arena");
    }

    qsort(items, n_prom, sizeof(promote_item_), cmp_promote_item_);

    for (k = 0; k < n_prom; ) {
        size_t ci = items[k].chunk_idx;
        size_t r_start = items[k].off;
        size_t r_end = items[k].off + items[k].len;
        items[k].range_idx = nr;
        k++;
        while (k < n_prom && items[k].chunk_idx == ci && items[k].off <= r_end) {
            size_t e = items[k].off + items[k].len;
            if (e > r_end) r_end = e;
            items[k].range_idx = nr;
            k++;
        }
        ranges[nr].chunk_idx = ci;
        ranges[nr].start = r_start;
        ranges[nr].end = r_end;
        ranges[nr].src_chunk = chunks[ci];
        ranges[nr].dest = 0;
        total_sz = add_(total_sz, round8(add_(r_end - r_start, 1u)));
        nr++;
    }

    enforce_noalloc_(t, "mstr_promote_n");
    enforce_budget_at_(t, s->depth - 1u, total_sz, t->frames[s->depth].base_used, file, line, "mstr_promote_n");

    pool = rewind_detach(t, b, boff, &old_used);
    s->active = 0;
    t->frames[s->depth].serial = 0;
    t->frames[s->depth].strict = 0;
    t->frames[s->depth].base_used = 0;
    t->frames[s->depth].budget = 0;
    t->frames[s->depth].bounded = 0;
    t->depth = s->depth - 1u;

    for (i = 0; i < nr; i++) {
        size_t r_len = ranges[i].end - ranges[i].start;
        size_t sz = round8(add_(r_len, 1u));
        const char *src = cdata(ranges[i].src_chunk) + ranges[i].start;
        char *dest;
        int need_new;
        c = t->cur;
        need_new = (!c || c->cap - c->used < sz);
        if (!need_new && c == b && i + 1u < nr && ranges[i + 1u].chunk_idx == 0 &&
            b->used + sz > ranges[i + 1u].start) {
            need_new = 1;
        }
        if (need_new) {
            chunk *nc = chunk_take(t, sz, 0);
            nc->prev = c;
            t->cur = c = nc;
        }
        dest = cdata(c) + c->used;
        MSTR_ASAN_UNPOISON_(dest, add_(r_len, 1u));
        memmove(dest, src, r_len);
        dest[r_len] = '\0';
        c->used += sz;
        t->live_bytes += sz;
        ranges[i].dest = dest;
    }

    for (k = 0; k < n_prom; k++) {
        promote_item_ *it = &items[k];
        promote_range_ *rg = &ranges[it->range_idx];
        char *new_p = rg->dest + (it->off - rg->start);
        unsigned st = (it->off + it->len == rg->end) ? MSTR_REGION : MSTR_VIEW;
        vals[it->orig_idx] = mstr_make_long_(st, new_p, it->len, t->depth, t->frames[t->depth].serial);
    }

    if (b && b->used < old_used) {
        MSTR_ASAN_POISON_(cdata(b) + b->used, old_used - b->used);
    }
    release_list(t, pool);

    if (chunks != stack_chunks) mm_free(chunks);
    if (items != stack_items) {
        mm_free(items);
        mm_free(ranges);
    }
}

/* SIMD / SWAR portable infrastructure
 *
 * Safety invariants (enforced across all paths):
 *   1. Never read beyond p + len.
 *   2. Never assume MSTR_VIEW memory is padded or NUL-terminated.
 *   3. Bypass SIMD/SWAR prologues for SSO-sized inputs (len <= MSTR_SSO_MAX).
 *   4. Use memcpy for all potentially unaligned SWAR loads.
 *   5. Always handle remaining bytes with a safe scalar tail.
 */

typedef char iter_size_fits_[(sizeof(size_t) <= 8) ? 1 : -1];

/* --- Portable scalar references --- */

#if defined(MSTR_TEST_SIMD) || \
    (MSTR_SIMD_ENABLED && \
     !((defined(__GNUC__) || defined(__clang__)) && !defined(MSTR_NO_GNU_EXT)) && \
     !defined(_MSC_VER))
static inline unsigned simd_ctz32_scalar_(uint32_t m)
{
    unsigned n = 0;
    if ((m & 0x0000FFFFu) == 0) { n += 16u; m >>= 16; }
    if ((m & 0x000000FFu) == 0) { n += 8u;  m >>= 8; }
    if ((m & 0x0000000Fu) == 0) { n += 4u;  m >>= 4; }
    if ((m & 0x00000003u) == 0) { n += 2u;  m >>= 2; }
    if ((m & 0x00000001u) == 0) { n += 1u; }
    return n;
}
#endif

#if defined(MSTR_TEST_SIMD) || \
    ((MSTR_SIMD_ENABLED || MSTR_UTF8_AVX2 || MSTR_UTF8_SSSE3 || MSTR_UTF8_NEON) && \
     !((defined(__GNUC__) || defined(__clang__)) && !defined(MSTR_NO_GNU_EXT)) && \
     !defined(_MSC_VER))
static inline unsigned simd_clz32_scalar_(uint32_t m)
{
    unsigned n = 0;
    if ((m & 0xFFFF0000u) == 0) { n += 16u; m <<= 16; }
    if ((m & 0xFF000000u) == 0) { n += 8u;  m <<= 8; }
    if ((m & 0xF0000000u) == 0) { n += 4u;  m <<= 4; }
    if ((m & 0xC0000000u) == 0) { n += 2u;  m <<= 2; }
    if ((m & 0x80000000u) == 0) { n += 1u; }
    return n;
}
#endif

#if defined(MSTR_TEST_SIMD) || \
    (!((defined(__GNUC__) || defined(__clang__)) && !defined(MSTR_NO_GNU_EXT)) && \
     !(defined(_MSC_VER) && defined(_M_X64)))
static inline unsigned simd_ctz64_scalar_(uint64_t m)
{
    static const unsigned debruijn[64] = {
        0,  1,  48, 2,  57, 49, 28, 3,  61, 58, 50, 42, 38, 29, 17, 4,
        62, 55, 59, 36, 53, 51, 43, 22, 45, 39, 33, 30, 24, 18, 12, 5,
        63, 47, 56, 27, 60, 41, 37, 16, 54, 35, 52, 21, 44, 32, 23, 11,
        46, 26, 40, 15, 34, 20, 31, 10, 25, 14, 19, 9,  13, 8,  7,  6
    };
    return debruijn[((m & ((uint64_t)0 - m)) * 0x03f79d71b4cb0a89ull) >> 58];
}
#endif

#if defined(MSTR_TEST_SIMD) || \
    (MSTR_SIMD_ENABLED && !((defined(__GNUC__) || defined(__clang__)) && !defined(MSTR_NO_GNU_EXT)))
static inline unsigned simd_popcount64_scalar_(uint64_t m)
{
    m -= (m >> 1) & 0x5555555555555555ull;
    m = (m & 0x3333333333333333ull) + ((m >> 2) & 0x3333333333333333ull);
    m = (m + (m >> 4)) & 0x0f0f0f0f0f0f0f0full;
    return (unsigned)((m * 0x0101010101010101ull) >> 56);
}
#endif

#if defined(MSTR_TEST_SIMD) || !MSTR_SIMD_ENABLED
static inline uint64_t simd_mask64_scalar_(const char *p, unsigned char ch)
{
    uint64_t mask = 0;
    unsigned i;
    for (i = 0; i < 64u; i++) {
        if ((unsigned char)p[i] == ch) mask |= (uint64_t)1u << i;
    }
    return mask;
}
#endif

static inline size_t simd_find_byte_scalar_(const char *p, size_t len, unsigned char ch)
{
    size_t i;
    for (i = 0; i < len; i++) {
        if ((unsigned char)p[i] == ch) return i;
    }
    return MSTR_NPOS;
}

static inline size_t simd_count_byte_scalar_(const char *p, size_t len, unsigned char ch)
{
    size_t i, count = 0;
    for (i = 0; i < len; i++) {
        count += (unsigned char)p[i] == ch;
    }
    return count;
}

/* --- Bit helpers --- */

#if (defined(__GNUC__) || defined(__clang__)) && !defined(MSTR_NO_GNU_EXT)
static inline unsigned iter_ctz64_(uint64_t m) { return (unsigned)__builtin_ctzll(m); }
#if defined(MSTR_TEST_SIMD) || MSTR_SIMD_ENABLED
static inline unsigned iter_popcount64_(uint64_t m) { return (unsigned)__builtin_popcountll(m); }
#endif
#elif defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
static inline unsigned iter_ctz64_(uint64_t m)
{
    unsigned long idx = 0;
    _BitScanForward64(&idx, m);
    return (unsigned)idx;
}
#if defined(MSTR_TEST_SIMD) || MSTR_SIMD_ENABLED
static inline unsigned iter_popcount64_(uint64_t m) { return simd_popcount64_scalar_(m); }
#endif
#else
static inline unsigned iter_ctz64_(uint64_t m) { return simd_ctz64_scalar_(m); }
#if defined(MSTR_TEST_SIMD) || MSTR_SIMD_ENABLED
static inline unsigned iter_popcount64_(uint64_t m) { return simd_popcount64_scalar_(m); }
#endif
#endif

#if MSTR_UTF8_AVX2 || MSTR_UTF8_SSSE3 || MSTR_UTF8_NEON
#if defined(__BMI__)
#if !MSTR_SIMD_AVX2
#include <immintrin.h>
#endif
static inline unsigned iter_tzcnt64_(uint64_t m) { return (unsigned)_tzcnt_u64(m); }
static inline uint64_t iter_blsr64_(uint64_t m) { return (uint64_t)_blsr_u64(m); }
#else
static inline unsigned iter_tzcnt64_(uint64_t m) { return iter_ctz64_(m); }
static inline uint64_t iter_blsr64_(uint64_t m) { return m & (m - 1u); }
#endif
#endif

#if defined(MSTR_TEST_SIMD) || MSTR_SIMD_ENABLED
#if (defined(__GNUC__) || defined(__clang__)) && !defined(MSTR_NO_GNU_EXT)
static inline unsigned iter_ctz32_(uint32_t m) { return (unsigned)__builtin_ctz(m); }
#elif defined(_MSC_VER)
#include <intrin.h>
static inline unsigned iter_ctz32_(uint32_t m)
{
    unsigned long idx = 0;
    _BitScanForward(&idx, m);
    return (unsigned)idx;
}
#else
static inline unsigned iter_ctz32_(uint32_t m) { return simd_ctz32_scalar_(m); }
#endif
#endif

#if MSTR_SIMD_ENABLED
#if defined(__BMI__)
#if !MSTR_SIMD_AVX2
#include <immintrin.h>
#endif
static inline unsigned iter_tzcnt32_(uint32_t m) { return (unsigned)_tzcnt_u32(m); }
#else
static inline unsigned iter_tzcnt32_(uint32_t m) { return iter_ctz32_(m); }
#endif
#endif

#if defined(MSTR_TEST_SIMD) || MSTR_SIMD_ENABLED || MSTR_UTF8_AVX2 || MSTR_UTF8_SSSE3 || MSTR_UTF8_NEON
#if (defined(__GNUC__) || defined(__clang__)) && !defined(MSTR_NO_GNU_EXT)
static inline unsigned iter_clz32_(uint32_t m) { return (unsigned)__builtin_clz(m); }
#elif defined(_MSC_VER)
#include <intrin.h>
static inline unsigned iter_clz32_(uint32_t m)
{
    unsigned long idx = 0;
    _BitScanReverse(&idx, m);
    return 31u - (unsigned)idx;
}
#else
static inline unsigned iter_clz32_(uint32_t m) { return simd_clz32_scalar_(m); }
#endif
#endif

/* --- C99-compatible SWAR helpers (memcpy for unaligned loads) --- */

static inline uint64_t swar_load64_(const char *p)
{
    uint64_t w;
    memcpy(&w, p, sizeof w);
    return w;
}

static inline uint64_t swar_splat64_(unsigned char ch)
{
    return 0x0101010101010101ull * (uint64_t)ch;
}

static inline uint64_t swar_has_zero64_(uint64_t w)
{
    return (w - 0x0101010101010101ull) & ~w & 0x8080808080808080ull;
}

static inline uint64_t swar_eq_mask64_(uint64_t w, unsigned char ch)
{
    return swar_has_zero64_(w ^ swar_splat64_(ch));
}

/* Precondition: len bytes starting at p are readable. Never reads beyond p + len. */
static inline size_t swar_find_byte_(const char *p, size_t len, unsigned char ch)
{
#if MSTR_LITTLE_ENDIAN_
    size_t i = 0;
    if (len < MSTR_SIMD_MIN_LEN) return simd_find_byte_scalar_(p, len, ch);
    while (len - i >= 8u) {
        uint64_t m = swar_eq_mask64_(swar_load64_(p + i), ch);
        if (m != 0) return i + (size_t)(iter_ctz64_(m) >> 3);
        i += 8u;
    }
    for (; i < len; i++) {
        if ((unsigned char)p[i] == ch) return i;
    }
    return MSTR_NPOS;
#else
    return simd_find_byte_scalar_(p, len, ch);
#endif
}

/* --- SIMD 64-byte block mask --- */

#if MSTR_SIMD_AVX2
static inline uint64_t iter_mask64_(const char *p, unsigned char ch)
{
    __m256i vch = _mm256_set1_epi8((char)ch);
    __m256i c0 = _mm256_loadu_si256((const __m256i *)(const void *)p);
    __m256i c1 = _mm256_loadu_si256((const __m256i *)(const void *)(p + 32));
    uint32_t m0 = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(c0, vch));
    uint32_t m1 = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(c1, vch));
    return (uint64_t)m0 | ((uint64_t)m1 << 32);
}
#elif MSTR_SIMD_SSE2
static inline uint64_t iter_mask64_(const char *p, unsigned char ch)
{
    __m128i vch = _mm_set1_epi8((char)ch);
    __m128i c0 = _mm_loadu_si128((const __m128i *)(const void *)p);
    __m128i c1 = _mm_loadu_si128((const __m128i *)(const void *)(p + 16));
    __m128i c2 = _mm_loadu_si128((const __m128i *)(const void *)(p + 32));
    __m128i c3 = _mm_loadu_si128((const __m128i *)(const void *)(p + 48));
    uint64_t m0 = (uint64_t)(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(c0, vch));
    uint64_t m1 = (uint64_t)(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(c1, vch));
    uint64_t m2 = (uint64_t)(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(c2, vch));
    uint64_t m3 = (uint64_t)(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(c3, vch));
    return m0 | (m1 << 16) | (m2 << 32) | (m3 << 48);
}
#elif MSTR_SIMD_NEON
static inline uint64_t iter_mask64_(const char *p, unsigned char ch)
{
    static const uint8_t bit_mask_data[16] = {
        0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
        0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80
    };
    uint8x16_t vch = vdupq_n_u8(ch);
    uint8x16_t bmask = vld1q_u8(bit_mask_data);
    uint8x16_t e0 = vceqq_u8(vld1q_u8((const uint8_t *)p), vch);
    uint8x16_t e1 = vceqq_u8(vld1q_u8((const uint8_t *)(p + 16)), vch);
    uint8x16_t e2 = vceqq_u8(vld1q_u8((const uint8_t *)(p + 32)), vch);
    uint8x16_t e3 = vceqq_u8(vld1q_u8((const uint8_t *)(p + 48)), vch);
    uint8x16_t s0 = vpaddq_u8(vandq_u8(e0, bmask), vandq_u8(e1, bmask));
    uint8x16_t s1 = vpaddq_u8(vandq_u8(e2, bmask), vandq_u8(e3, bmask));
    uint8x16_t s2 = vpaddq_u8(s0, s1);
    uint8x16_t s3 = vpaddq_u8(s2, s2);
    return vgetq_lane_u64(vreinterpretq_u64_u8(s3), 0);
}
#else
static inline uint64_t iter_mask64_(const char *p, unsigned char ch)
{
    return simd_mask64_scalar_(p, ch);
}
#endif

/* --- Dispatched byte scan / count with SSO bypass and safe scalar tail --- */

static inline size_t simd_find_byte_(const char *p, size_t len, unsigned char ch)
{
    size_t i = 0;
    if (len < MSTR_SIMD_MIN_LEN) return simd_find_byte_scalar_(p, len, ch);
#if MSTR_SIMD_ENABLED
    while (len - i >= 64u) {
        uint64_t m = iter_mask64_(p + i, ch);
        if (m != 0) return i + (size_t)iter_ctz64_(m);
        i += 64u;
    }
#endif
    {
        size_t tail = swar_find_byte_(p + i, len - i, ch);
        return tail == MSTR_NPOS ? MSTR_NPOS : i + tail;
    }
}

static inline size_t simd_count_byte_(const char *p, size_t len, unsigned char ch)
{
    size_t i = 0, count = 0;
    if (len < MSTR_SIMD_MIN_LEN) return simd_count_byte_scalar_(p, len, ch);
#if MSTR_SIMD_ENABLED
    while (len - i >= 64u) {
        count += iter_popcount64_(iter_mask64_(p + i, ch));
        i += 64u;
    }
#endif
    return count + simd_count_byte_scalar_(p + i, len - i, ch);
}

static inline void simd_replace_byte_scalar_(const char *p, char *d, size_t len,
                                             unsigned char f, unsigned char t)
{
    size_t i;
    for (i = 0; i < len; i++) {
        d[i] = ((unsigned char)p[i] == f) ? (char)t : p[i];
    }
}

static inline void simd_replace_byte_(const char *p, char *d, size_t len,
                                      unsigned char f, unsigned char t)
{
    size_t i = 0;
    if (len < MSTR_SIMD_MIN_LEN) {
        simd_replace_byte_scalar_(p, d, len, f, t);
        return;
    }
#if MSTR_SIMD_AVX2
    if (len - i >= 32u) {
        __m256i v_f = _mm256_set1_epi8((char)f);
        __m256i v_t = _mm256_set1_epi8((char)t);
        while (len - i >= 32u) {
            __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)(p + i));
            __m256i eq = _mm256_cmpeq_epi8(v, v_f);
            __m256i out = _mm256_blendv_epi8(v, v_t, eq);
            _mm256_storeu_si256((__m256i *)(void *)(d + i), out);
            i += 32u;
        }
    }
#elif MSTR_SIMD_SSE2
    if (len - i >= 16u) {
        __m128i v_f = _mm_set1_epi8((char)f);
        __m128i v_t = _mm_set1_epi8((char)t);
        while (len - i >= 16u) {
            __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
            __m128i eq = _mm_cmpeq_epi8(v, v_f);
            __m128i out = _mm_or_si128(_mm_and_si128(eq, v_t), _mm_andnot_si128(eq, v));
            _mm_storeu_si128((__m128i *)(void *)(d + i), out);
            i += 16u;
        }
    }
#elif MSTR_SIMD_NEON
    if (len - i >= 16u) {
        uint8x16_t v_f = vdupq_n_u8(f);
        uint8x16_t v_t = vdupq_n_u8(t);
        while (len - i >= 16u) {
            uint8x16_t v = vld1q_u8((const uint8_t *)(p + i));
            uint8x16_t eq = vceqq_u8(v, v_f);
            uint8x16_t out = vbslq_u8(eq, v_t, v);
            vst1q_u8((uint8_t *)(d + i), out);
            i += 16u;
        }
    }
#endif
    simd_replace_byte_scalar_(p + i, d + i, len - i, f, t);
}

/* --- ASCII case mapping (scalar, SWAR SSO/tail, and SIMD) --- */

static inline size_t casemap_find_scalar_(const char *p, size_t n, unsigned char lo)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if ((unsigned)((unsigned char)p[i] - lo) < 26u) return i;
    }
    return n;
}

static inline void casemap_apply_scalar_(const char *p, char *d, size_t n, unsigned char lo)
{
    size_t j;
    for (j = 0; j < n; j++) {
        unsigned char c = (unsigned char)p[j];
        d[j] = ((unsigned)(c - lo) < 26u) ? (char)(c ^ 0x20u) : (char)c;
    }
}

#if MSTR_LITTLE_ENDIAN_
static inline void swar_store64_(char *d, uint64_t w)
{
    memcpy(d, &w, sizeof w);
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
#endif

static inline size_t casemap_find_(const char *p, size_t n, unsigned char lo)
{
    size_t i = 0;
#if MSTR_SIMD_AVX2
    if (n - i >= 32u) {
        __m256i v_bias = _mm256_set1_epi8((char)((int)lo - 128));
        __m256i v_lim = _mm256_set1_epi8((char)-102);
        while (n - i >= 32u) {
            __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)(p + i));
            __m256i m = _mm256_cmpgt_epi8(v_lim, _mm256_sub_epi8(v, v_bias));
            if (_mm256_movemask_epi8(m) != 0) return i;
            i += 32u;
        }
    }
#elif MSTR_SIMD_SSE2
    if (n - i >= 16u) {
        __m128i v_bias = _mm_set1_epi8((char)((int)lo - 128));
        __m128i v_lim = _mm_set1_epi8((char)-102);
        while (n - i >= 16u) {
            __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
            __m128i m = _mm_cmpgt_epi8(v_lim, _mm_sub_epi8(v, v_bias));
            if (_mm_movemask_epi8(m) != 0) return i;
            i += 16u;
        }
    }
#elif MSTR_SIMD_NEON
    if (n - i >= 16u) {
        uint8x16_t v_lo = vdupq_n_u8(lo);
        uint8x16_t v_26 = vdupq_n_u8(26u);
        while (n - i >= 16u) {
            uint8x16_t v = vld1q_u8((const uint8_t *)(p + i));
            uint8x16_t m = vcltq_u8(vsubq_u8(v, v_lo), v_26);
            if (vmaxvq_u8(m) != 0) return i;
            i += 16u;
        }
    }
#endif
#if MSTR_LITTLE_ENDIAN_
    while (n - i >= 8u) {
        if (swar_casemap_mask64_(swar_load64_(p + i), lo) != 0) return i;
        i += 8u;
    }
#endif
    {
        size_t tail = casemap_find_scalar_(p + i, n - i, lo);
        return tail == (n - i) ? n : i + tail;
    }
}

static inline void casemap_apply_(const char *p, char *d, size_t n, unsigned char lo)
{
    size_t i = 0;
#if MSTR_SIMD_AVX2
    if (n - i >= 32u) {
        __m256i v_bias = _mm256_set1_epi8((char)((int)lo - 128));
        __m256i v_lim = _mm256_set1_epi8((char)-102);
        __m256i v_20 = _mm256_set1_epi8(0x20);
        while (n - i >= 32u) {
            __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)(p + i));
            __m256i m = _mm256_cmpgt_epi8(v_lim, _mm256_sub_epi8(v, v_bias));
            __m256i r = _mm256_xor_si256(v, _mm256_and_si256(m, v_20));
            _mm256_storeu_si256((__m256i *)(void *)(d + i), r);
            i += 32u;
        }
    }
#elif MSTR_SIMD_SSE2
    if (n - i >= 16u) {
        __m128i v_bias = _mm_set1_epi8((char)((int)lo - 128));
        __m128i v_lim = _mm_set1_epi8((char)-102);
        __m128i v_20 = _mm_set1_epi8(0x20);
        while (n - i >= 16u) {
            __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
            __m128i m = _mm_cmpgt_epi8(v_lim, _mm_sub_epi8(v, v_bias));
            __m128i r = _mm_xor_si128(v, _mm_and_si128(m, v_20));
            _mm_storeu_si128((__m128i *)(void *)(d + i), r);
            i += 16u;
        }
    }
#elif MSTR_SIMD_NEON
    if (n - i >= 16u) {
        uint8x16_t v_lo = vdupq_n_u8(lo);
        uint8x16_t v_26 = vdupq_n_u8(26u);
        uint8x16_t v_20 = vdupq_n_u8(0x20u);
        while (n - i >= 16u) {
            uint8x16_t v = vld1q_u8((const uint8_t *)(p + i));
            uint8x16_t m = vcltq_u8(vsubq_u8(v, v_lo), v_26);
            uint8x16_t r = veorq_u8(v, vandq_u8(m, v_20));
            vst1q_u8((uint8_t *)(d + i), r);
            i += 16u;
        }
    }
#endif
#if MSTR_LITTLE_ENDIAN_
    while (n - i >= 8u) {
        swar_store64_(d + i, swar_casemap_word_(swar_load64_(p + i), lo));
        i += 8u;
    }
#endif
    casemap_apply_scalar_(p + i, d + i, n - i, lo);
}

/* --- Fused ASCII case map + single-byte replace-all (scalar, SWAR, SIMD) --- */

static inline unsigned char trim_case_replace_1b_byte_(unsigned char c, mstr_ascii_case mode,
                                                        unsigned char f, unsigned char t)
{
    if (mode == MSTR_ASCII_UPPER && (unsigned)(c - 'a') < 26u) c = (unsigned char)(c ^ 0x20u);
    else if (mode == MSTR_ASCII_LOWER && (unsigned)(c - 'A') < 26u) c = (unsigned char)(c ^ 0x20u);
    return c == f ? t : c;
}

static inline size_t trim_case_replace_1b_find_scalar_(const char *p, size_t n,
                                                        mstr_ascii_case mode,
                                                        unsigned char f, unsigned char t)
{
    size_t i;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (trim_case_replace_1b_byte_(c, mode, f, t) != c) return i;
    }
    return n;
}

static inline void trim_case_replace_1b_apply_scalar_(const char *p, char *d, size_t n,
                                                      mstr_ascii_case mode,
                                                      unsigned char f, unsigned char t)
{
    size_t i;
    if (mode == MSTR_ASCII_UPPER) {
        for (i = 0; i < n; i++) {
            unsigned char c = (unsigned char)p[i];
            c = (unsigned)(c - 'a') < 26u ? (unsigned char)(c ^ 0x20u) : c;
            d[i] = (char)(c == f ? t : c);
        }
    } else if (mode == MSTR_ASCII_LOWER) {
        for (i = 0; i < n; i++) {
            unsigned char c = (unsigned char)p[i];
            c = (unsigned)(c - 'A') < 26u ? (unsigned char)(c ^ 0x20u) : c;
            d[i] = (char)(c == f ? t : c);
        }
    } else {
        for (i = 0; i < n; i++) {
            unsigned char c = (unsigned char)p[i];
            d[i] = (char)(c == f ? t : c);
        }
    }
}

#if MSTR_LITTLE_ENDIAN_
static inline uint64_t swar_case_replace_word_(uint64_t w, mstr_ascii_case mode,
                                               unsigned char f, uint64_t vt)
{
    uint64_t v1 = w;
    uint64_t z, eq, mask;
    if (mode != MSTR_ASCII_KEEP) {
        unsigned char lo = (mode == MSTR_ASCII_UPPER) ? (unsigned char)'a' : (unsigned char)'A';
        v1 = swar_casemap_word_(w, lo);
    }
    z = v1 ^ swar_splat64_(f);
    eq = ~(((z & 0x7F7F7F7F7F7F7F7FULL) + 0x7F7F7F7F7F7F7F7FULL) | z | 0x7F7F7F7F7F7F7F7FULL);
    mask = (eq >> 7) * 0xFFull;
    return v1 ^ ((v1 ^ vt) & mask);
}
#endif

static inline size_t trim_case_replace_1b_find_(const char *p, size_t n, mstr_ascii_case mode,
                                                unsigned char f, unsigned char t)
{
    size_t i = 0;
    if (mode == MSTR_ASCII_KEEP && f == t) return n;
#if MSTR_SIMD_AVX2
    if (n - i >= 32u) {
        int do_case = (mode != MSTR_ASCII_KEEP);
        unsigned char lo = (mode == MSTR_ASCII_UPPER) ? (unsigned char)'a' : (unsigned char)'A';
        __m256i v_bias = _mm256_set1_epi8((char)((int)lo - 128));
        __m256i v_lim = _mm256_set1_epi8((char)-102);
        __m256i v_20 = _mm256_set1_epi8(0x20);
        __m256i v_f = _mm256_set1_epi8((char)f);
        __m256i v_t = _mm256_set1_epi8((char)t);
        while (n - i >= 32u) {
            __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)(p + i));
            __m256i v1 = v;
            __m256i eq, v2, diff;
            if (do_case) {
                __m256i cm = _mm256_cmpgt_epi8(v_lim, _mm256_sub_epi8(v, v_bias));
                v1 = _mm256_xor_si256(v, _mm256_and_si256(cm, v_20));
            }
            eq = _mm256_cmpeq_epi8(v1, v_f);
            v2 = _mm256_blendv_epi8(v1, v_t, eq);
            diff = _mm256_cmpeq_epi8(v2, v);
            if ((uint32_t)_mm256_movemask_epi8(diff) != 0xFFFFFFFFu) return i;
            i += 32u;
        }
    }
#elif MSTR_SIMD_SSE2
    if (n - i >= 16u) {
        int do_case = (mode != MSTR_ASCII_KEEP);
        unsigned char lo = (mode == MSTR_ASCII_UPPER) ? (unsigned char)'a' : (unsigned char)'A';
        __m128i v_bias = _mm_set1_epi8((char)((int)lo - 128));
        __m128i v_lim = _mm_set1_epi8((char)-102);
        __m128i v_20 = _mm_set1_epi8(0x20);
        __m128i v_f = _mm_set1_epi8((char)f);
        __m128i v_t = _mm_set1_epi8((char)t);
        while (n - i >= 16u) {
            __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
            __m128i v1 = v;
            __m128i eq, v2, diff;
            if (do_case) {
                __m128i cm = _mm_cmpgt_epi8(v_lim, _mm_sub_epi8(v, v_bias));
                v1 = _mm_xor_si128(v, _mm_and_si128(cm, v_20));
            }
            eq = _mm_cmpeq_epi8(v1, v_f);
            v2 = _mm_or_si128(_mm_and_si128(eq, v_t), _mm_andnot_si128(eq, v1));
            diff = _mm_cmpeq_epi8(v2, v);
            if (_mm_movemask_epi8(diff) != 0xFFFF) return i;
            i += 16u;
        }
    }
#elif MSTR_SIMD_NEON
    if (n - i >= 16u) {
        int do_case = (mode != MSTR_ASCII_KEEP);
        unsigned char lo = (mode == MSTR_ASCII_UPPER) ? (unsigned char)'a' : (unsigned char)'A';
        uint8x16_t v_lo = vdupq_n_u8(lo);
        uint8x16_t v_26 = vdupq_n_u8(26u);
        uint8x16_t v_20 = vdupq_n_u8(0x20u);
        uint8x16_t v_f = vdupq_n_u8(f);
        uint8x16_t v_t = vdupq_n_u8(t);
        while (n - i >= 16u) {
            uint8x16_t v = vld1q_u8((const uint8_t *)(p + i));
            uint8x16_t v1 = v;
            uint8x16_t eq, v2, neq;
            if (do_case) {
                uint8x16_t cm = vcltq_u8(vsubq_u8(v, v_lo), v_26);
                v1 = veorq_u8(v, vandq_u8(cm, v_20));
            }
            eq = vceqq_u8(v1, v_f);
            v2 = vbslq_u8(eq, v_t, v1);
            neq = vmvnq_u8(vceqq_u8(v2, v));
            if (vmaxvq_u8(neq) != 0) return i;
            i += 16u;
        }
    }
#endif
#if MSTR_LITTLE_ENDIAN_
    if (n - i >= 8u) {
        uint64_t vt = swar_splat64_(t);
        while (n - i >= 8u) {
            uint64_t w = swar_load64_(p + i);
            if (swar_case_replace_word_(w, mode, f, vt) != w) return i;
            i += 8u;
        }
    }
#endif
    {
        size_t tail = trim_case_replace_1b_find_scalar_(p + i, n - i, mode, f, t);
        return tail == (n - i) ? n : i + tail;
    }
}

static inline void trim_case_replace_1b_apply_(const char *p, char *d, size_t n,
                                                 mstr_ascii_case mode,
                                                 unsigned char f, unsigned char t)
{
    size_t i = 0;
#if MSTR_SIMD_AVX2
    if (n - i >= 32u) {
        int do_case = (mode != MSTR_ASCII_KEEP);
        unsigned char lo = (mode == MSTR_ASCII_UPPER) ? (unsigned char)'a' : (unsigned char)'A';
        __m256i v_bias = _mm256_set1_epi8((char)((int)lo - 128));
        __m256i v_lim = _mm256_set1_epi8((char)-102);
        __m256i v_20 = _mm256_set1_epi8(0x20);
        __m256i v_f = _mm256_set1_epi8((char)f);
        __m256i v_t = _mm256_set1_epi8((char)t);
        while (n - i >= 32u) {
            __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)(p + i));
            __m256i v1 = v;
            __m256i eq, v2;
            if (do_case) {
                __m256i cm = _mm256_cmpgt_epi8(v_lim, _mm256_sub_epi8(v, v_bias));
                v1 = _mm256_xor_si256(v, _mm256_and_si256(cm, v_20));
            }
            eq = _mm256_cmpeq_epi8(v1, v_f);
            v2 = _mm256_blendv_epi8(v1, v_t, eq);
            _mm256_storeu_si256((__m256i *)(void *)(d + i), v2);
            i += 32u;
        }
    }
#elif MSTR_SIMD_SSE2
    if (n - i >= 16u) {
        int do_case = (mode != MSTR_ASCII_KEEP);
        unsigned char lo = (mode == MSTR_ASCII_UPPER) ? (unsigned char)'a' : (unsigned char)'A';
        __m128i v_bias = _mm_set1_epi8((char)((int)lo - 128));
        __m128i v_lim = _mm_set1_epi8((char)-102);
        __m128i v_20 = _mm_set1_epi8(0x20);
        __m128i v_f = _mm_set1_epi8((char)f);
        __m128i v_t = _mm_set1_epi8((char)t);
        while (n - i >= 16u) {
            __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
            __m128i v1 = v;
            __m128i eq, v2;
            if (do_case) {
                __m128i cm = _mm_cmpgt_epi8(v_lim, _mm_sub_epi8(v, v_bias));
                v1 = _mm_xor_si128(v, _mm_and_si128(cm, v_20));
            }
            eq = _mm_cmpeq_epi8(v1, v_f);
            v2 = _mm_or_si128(_mm_and_si128(eq, v_t), _mm_andnot_si128(eq, v1));
            _mm_storeu_si128((__m128i *)(void *)(d + i), v2);
            i += 16u;
        }
    }
#elif MSTR_SIMD_NEON
    if (n - i >= 16u) {
        int do_case = (mode != MSTR_ASCII_KEEP);
        unsigned char lo = (mode == MSTR_ASCII_UPPER) ? (unsigned char)'a' : (unsigned char)'A';
        uint8x16_t v_lo = vdupq_n_u8(lo);
        uint8x16_t v_26 = vdupq_n_u8(26u);
        uint8x16_t v_20 = vdupq_n_u8(0x20u);
        uint8x16_t v_f = vdupq_n_u8(f);
        uint8x16_t v_t = vdupq_n_u8(t);
        while (n - i >= 16u) {
            uint8x16_t v = vld1q_u8((const uint8_t *)(p + i));
            uint8x16_t v1 = v;
            uint8x16_t eq, v2;
            if (do_case) {
                uint8x16_t cm = vcltq_u8(vsubq_u8(v, v_lo), v_26);
                v1 = veorq_u8(v, vandq_u8(cm, v_20));
            }
            eq = vceqq_u8(v1, v_f);
            v2 = vbslq_u8(eq, v_t, v1);
            vst1q_u8((uint8_t *)(d + i), v2);
            i += 16u;
        }
    }
#endif
#if MSTR_LITTLE_ENDIAN_
    if (n - i >= 8u) {
        uint64_t vt = swar_splat64_(t);
        while (n - i >= 8u) {
            swar_store64_(d + i, swar_case_replace_word_(swar_load64_(p + i), mode, f, vt));
            i += 8u;
        }
    }
#endif
    trim_case_replace_1b_apply_scalar_(p + i, d + i, n - i, mode, f, t);
}

/* Core operations  */
static inline mstr make_sub_view_(const mstr *src, const char *p, size_t n)
{
    if (mstr_is_box_view_(src)) {
        const char *sp;
        uintptr_t base;
        size_t total_off, off24;
        memcpy(&sp, src->b, sizeof sp);
        base = ((uintptr_t)sp & ~(uintptr_t)7) - ((uintptr_t)mstr_box_off24_(src) << 3);
        total_off = (size_t)((uintptr_t)p - base);
        off24 = total_off >> 3;
        if (off24 <= 0xFFFFFFu) return mstr_make_box_view_(p, n, mstr_box_key_(src), (uint32_t)off24);
        return mstr_make_long_(MSTR_VIEW, p, n, 0, 0);
    }
    return mstr_make_long_(MSTR_VIEW, p, n, mstr_depth_(src), mstr_serial_(src));
}

/* Core of the Law of Small Results. Precondition: off + n <= len(s). */
mstr mstr_sub_(const mstr *s, size_t off, size_t n)
{
    const char *p = mstr_ptr(s) + off;
    if (n <= MSTR_SSO_MAX) return mstr_make_sso_(p, n); /* demote: R3 */
    /* n > 22 implies s is not SSO, so a VIEW never points into an SSO buffer. */
    assert(mstr_state(s) != MSTR_SSO);
    return make_sub_view_(s, p, n);
}

mstr mstr_slice_(mstr s, size_t begin, size_t end, const char *file, int line)
{
    if (begin > end || end > mstr_len(s)) mstr_fail_(file, line, "mstr_slice: range out of bounds");
    return mstr_sub_(&s, begin, end - begin);
}

char mstr_at_(mstr s, size_t i, const char *file, int line)
{
    if (i >= mstr_len(s)) mstr_fail_(file, line, "mstr_at: index out of bounds");
    return mstr_ptr(&s)[i];
}

int mstr_eq_p_(const mstr *a, const mstr *b)
{
#ifdef MSTR_CHECKED
    if (!a || !b) mstr_fail_(0, 0, "mstr_eq_p: null pointer");
#endif
    if (a == b) { (void)mstr_len_p_(a); return 1; }
    {
        size_t n = mstr_len_p_(a);
        if (n != mstr_len_p_(b)) return 0;
        return n == 0 || memcmp(mstr_ptr(a), mstr_ptr(b), n) == 0;
    }
}

int mstr_eq_(mstr a, mstr b)
{
    return mstr_eq_p_(&a, &b);
}

int mstr_cmp_p(const mstr *a, const mstr *b)
{
#ifdef MSTR_CHECKED
    if (!a || !b) mstr_fail_(0, 0, "mstr_cmp_p: null pointer");
#endif
    if (a == b) { (void)mstr_len_p_(a); return 0; }
    {
        size_t la = mstr_len_p_(a), lb = mstr_len_p_(b), m = la < lb ? la : lb;
        int c = m ? memcmp(mstr_ptr(a), mstr_ptr(b), m) : 0;
        if (c) return c < 0 ? -1 : 1;
        return la < lb ? -1 : (la > lb ? 1 : 0);
    }
}

int mstr_cmp(mstr a, mstr b)
{
    return mstr_cmp_p(&a, &b);
}

static inline size_t lcp_bytes_(const char *pa, const char *pb, size_t min_len)
{
    if (min_len == 0 || pa == pb) return min_len;
    {
        size_t i = 0;
#if MSTR_LITTLE_ENDIAN_
        while (min_len - i >= 8u) {
            uint64_t diff = swar_load64_(pa + i) ^ swar_load64_(pb + i);
            if (diff != 0) return i + (size_t)(iter_ctz64_(diff) >> 3);
            i += 8u;
        }
#endif
        while (i < min_len && pa[i] == pb[i]) i++;
        return i;
    }
}

size_t mstr_lcp_p(const mstr *a, const mstr *b)
{
#ifdef MSTR_CHECKED
    if (!a || !b) mstr_fail_(0, 0, "mstr_lcp_p: null pointer");
#endif
    if (a == b) return mstr_len_p_(a);
    {
        size_t la = mstr_len_p_(a), lb = mstr_len_p_(b);
        size_t min_len = la < lb ? la : lb;
        return lcp_bytes_(mstr_ptr(a), mstr_ptr(b), min_len);
    }
}

size_t mstr_lcp(mstr a, mstr b)
{
    return mstr_lcp_p(&a, &b);
}

static size_t raw_find_scalar_(const char *h, size_t hl, const char *n, size_t nl)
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

#if MSTR_SIMD_ENABLED
#define MSTR_LP_SIMD_MAX_PAT 50u

static inline void lp_build_order_(size_t nl, unsigned char *order)
{
    size_t out = 0, k;
    order[out++] = 0u;
    order[out++] = (unsigned char)(nl - 1u);
    for (k = 3u; k < nl - 1u; k += 3u) order[out++] = (unsigned char)k;
    for (k = 2u; k < nl - 1u; k += 3u) order[out++] = (unsigned char)k;
    for (k = 1u; k < nl - 1u; k += 3u) order[out++] = (unsigned char)k;
}
#endif

static size_t raw_find(const char *h, size_t hl, const char *n, size_t nl)
{
    if (nl == 0) return 0;
    if (nl > hl) return MSTR_NPOS;
#if MSTR_SIMD_ENABLED
    if (nl >= 2u && nl <= MSTR_LP_SIMD_MAX_PAT) {
        size_t limit = hl - nl + 1u;
        size_t i = 0;
#if MSTR_SIMD_AVX2
        if (limit >= 32u) {
            unsigned char order[MSTR_LP_SIMD_MAX_PAT];
            __m256i v0 = _mm256_set1_epi8(n[0]);
            __m256i v1 = _mm256_set1_epi8(n[nl - 1u]);
            lp_build_order_(nl, order);
            for (; i + 32u <= limit; i += 32u) {
                __m256i c0 = _mm256_loadu_si256((const __m256i *)(const void *)(h + i));
                __m256i c1 = _mm256_loadu_si256((const __m256i *)(const void *)(h + i + nl - 1u));
                uint32_t found = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(c0, v0)) &
                                 (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(c1, v1));
                if (found != 0u) {
                    size_t k;
                    for (k = 2u; k < nl; k++) {
                        size_t idx = order[k];
                        __m256i ck = _mm256_loadu_si256((const __m256i *)(const void *)(h + i + idx));
                        found &= (uint32_t)_mm256_movemask_epi8(
                            _mm256_cmpeq_epi8(ck, _mm256_set1_epi8(n[idx])));
                        if (found == 0u) break;
                    }
                    if (found != 0u) return i + (size_t)iter_tzcnt32_(found);
                }
            }
        }
#elif MSTR_SIMD_SSE2
        if (limit >= 16u) {
            unsigned char order[MSTR_LP_SIMD_MAX_PAT];
            __m128i v0 = _mm_set1_epi8(n[0]);
            __m128i v1 = _mm_set1_epi8(n[nl - 1u]);
            lp_build_order_(nl, order);
            for (; i + 16u <= limit; i += 16u) {
                __m128i c0 = _mm_loadu_si128((const __m128i *)(const void *)(h + i));
                __m128i c1 = _mm_loadu_si128((const __m128i *)(const void *)(h + i + nl - 1u));
                uint32_t found = (uint32_t)(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(c0, v0)) &
                                 (uint32_t)(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(c1, v1));
                if (found != 0u) {
                    size_t k;
                    for (k = 2u; k < nl; k++) {
                        size_t idx = order[k];
                        __m128i ck = _mm_loadu_si128((const __m128i *)(const void *)(h + i + idx));
                        found &= (uint32_t)(unsigned)_mm_movemask_epi8(
                            _mm_cmpeq_epi8(ck, _mm_set1_epi8(n[idx])));
                        if (found == 0u) break;
                    }
                    if (found != 0u) return i + (size_t)iter_tzcnt32_(found);
                }
            }
        }
#elif MSTR_SIMD_NEON
        if (limit >= 16u) {
            static const uint8_t bit_mask_data[16] = {
                0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
                0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80
            };
            unsigned char order[MSTR_LP_SIMD_MAX_PAT];
            uint8x16_t bmask = vld1q_u8(bit_mask_data);
            uint8x16_t v0 = vdupq_n_u8((uint8_t)n[0]);
            uint8x16_t v1 = vdupq_n_u8((uint8_t)n[nl - 1u]);
            lp_build_order_(nl, order);
            for (; i + 16u <= limit; i += 16u) {
                uint8x16_t c0 = vld1q_u8((const uint8_t *)(h + i));
                uint8x16_t c1 = vld1q_u8((const uint8_t *)(h + i + nl - 1u));
                uint8x16_t found = vandq_u8(vceqq_u8(c0, v0), vceqq_u8(c1, v1));
                if (vmaxvq_u8(found) != 0) {
                    size_t k;
                    for (k = 2u; k < nl; k++) {
                        size_t idx = order[k];
                        uint8x16_t ck = vld1q_u8((const uint8_t *)(h + i + idx));
                        found = vandq_u8(found, vceqq_u8(ck, vdupq_n_u8((uint8_t)n[idx])));
                        if (vmaxvq_u8(found) == 0) break;
                    }
                    if (vmaxvq_u8(found) != 0) {
                        uint8x16_t s0 = vpaddq_u8(vandq_u8(found, bmask), vdupq_n_u8(0));
                        uint8x16_t s1 = vpaddq_u8(s0, s0);
                        uint8x16_t s2 = vpaddq_u8(s1, s1);
                        uint32_t mask = (uint32_t)vgetq_lane_u16(vreinterpretq_u16_u8(s2), 0);
                        return i + (size_t)iter_tzcnt32_(mask);
                    }
                }
            }
        }
#endif
        {
            size_t tail = raw_find_scalar_(h + i, hl - i, n, nl);
            return tail == MSTR_NPOS ? MSTR_NPOS : i + tail;
        }
    }
#endif
    return raw_find_scalar_(h, hl, n, nl);
}

size_t mstr_find_p(const mstr *hay, const mstr *needle)
{
#ifdef MSTR_CHECKED
    if (!hay || !needle) mstr_fail_(0, 0, "mstr_find_p: null pointer");
#endif
    return raw_find(mstr_ptr(hay), mstr_len_p_(hay), mstr_ptr(needle), mstr_len_p_(needle));
}

size_t mstr_find(mstr hay, mstr needle)
{
    return mstr_find_p(&hay, &needle);
}

/* Static frequency-balanced 64-bin byte map (each bin 0..63 holds exactly 4 of 256 byte values). */
static const unsigned char fp64_bin_[256] = {
    32u,  0u,  0u,  0u,  1u,  1u,  1u,  2u,  2u, 22u, 21u,  2u,  3u, 33u,  3u,  3u,
     4u,  4u,  4u,  5u,  5u,  5u,  6u,  6u,  6u,  7u,  7u,  7u,  8u,  8u,  8u,  9u,
     0u, 41u, 54u, 43u, 38u, 37u, 36u, 55u, 53u, 52u, 44u, 45u, 28u, 30u, 27u, 31u,
    23u, 24u, 25u, 26u, 63u, 62u, 61u, 60u, 59u, 58u, 57u, 39u, 47u, 56u, 46u, 40u,
    42u, 32u, 33u, 34u, 35u, 36u, 37u, 38u, 39u, 40u, 41u, 42u, 43u, 44u, 45u, 46u,
    47u, 48u, 49u, 50u, 51u, 52u, 53u, 54u, 55u, 56u, 57u, 51u, 35u, 50u, 34u, 29u,
     9u,  3u, 20u, 12u, 10u,  1u, 16u, 17u,  8u,  5u, 61u, 59u, 11u, 14u,  6u,  4u,
    19u, 62u,  9u,  7u,  2u, 13u, 58u, 15u, 60u, 18u, 63u, 49u,  9u, 48u, 10u, 10u,
    10u, 11u, 11u, 11u, 12u, 12u, 12u, 13u, 13u, 13u, 14u, 14u, 14u, 15u, 15u, 15u,
    16u, 16u, 16u, 17u, 17u, 17u, 18u, 18u, 18u, 19u, 19u, 19u, 20u, 20u, 20u, 21u,
    21u, 21u, 22u, 22u, 22u, 23u, 23u, 23u, 24u, 24u, 24u, 25u, 25u, 25u, 26u, 26u,
    26u, 27u, 27u, 27u, 28u, 28u, 28u, 29u, 29u, 29u, 30u, 30u, 30u, 31u, 31u, 31u,
    32u, 32u, 33u, 33u, 34u, 34u, 35u, 35u, 36u, 36u, 37u, 37u, 38u, 38u, 39u, 39u,
    40u, 40u, 41u, 41u, 42u, 42u, 43u, 43u, 44u, 44u, 45u, 45u, 46u, 46u, 47u, 47u,
    48u, 48u, 49u, 49u, 50u, 50u, 51u, 51u, 52u, 52u, 53u, 53u, 54u, 54u, 55u, 55u,
    56u, 56u, 57u, 57u, 58u, 58u, 59u, 59u, 60u, 60u, 61u, 61u, 62u, 62u, 63u, 63u
};

static uint64_t fp64_bytes_(const unsigned char *p, size_t n)
{
    size_t i = 0u;
    uint64_t fp0 = 0u, fp1 = 0u, fp2 = 0u, fp3 = 0u;
    for (; i + 4u <= n; i += 4u) {
        fp0 |= UINT64_C(1) << fp64_bin_[p[i]];
        fp1 |= UINT64_C(1) << fp64_bin_[p[i + 1u]];
        fp2 |= UINT64_C(1) << fp64_bin_[p[i + 2u]];
        fp3 |= UINT64_C(1) << fp64_bin_[p[i + 3u]];
    }
    for (; i < n; i++) {
        fp0 |= UINT64_C(1) << fp64_bin_[p[i]];
    }
    return fp0 | fp1 | fp2 | fp3;
}

uint64_t mstr_fp64_p(const mstr *s)
{
    size_t n;
    const unsigned char *p;
#ifdef MSTR_CHECKED
    if (!s) mstr_fail_(0, 0, "mstr_fp64_p: null pointer");
#endif
    n = mstr_len_p_(s);
    p = (const unsigned char *)mstr_ptr(s);
    return fp64_bytes_(p, n);
}

uint64_t mstr_fp64(mstr s)
{
    return mstr_fp64_p(&s);
}

static size_t raw_rfind_scalar_(const char *h, size_t hl, const char *n, size_t nl)
{
    size_t i;
    if (nl == 0) return hl;
    if (nl > hl) return MSTR_NPOS;
    for (i = hl - nl + 1; i-- > 0;)
        if (h[i] == n[0] && memcmp(h + i, n, nl) == 0) return i;
    return MSTR_NPOS;
}

static size_t raw_rfind(const char *h, size_t hl, const char *n, size_t nl)
{
    if (nl == 0) return hl;
    if (nl > hl) return MSTR_NPOS;
    if (hl < MSTR_SIMD_MIN_LEN) return raw_rfind_scalar_(h, hl, n, nl);
#if MSTR_SIMD_ENABLED
    if (nl == 1u) {
        size_t i = hl;
#if MSTR_SIMD_AVX2
        if (i >= 32u) {
            __m256i v0 = _mm256_set1_epi8(n[0]);
            for (; i >= 32u; i -= 32u) {
                size_t base = i - 32u;
                __m256i c0 = _mm256_loadu_si256((const __m256i *)(const void *)(h + base));
                uint32_t found = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(c0, v0));
                if (found != 0u) return base + (size_t)(31u - iter_clz32_(found));
            }
        }
#elif MSTR_SIMD_SSE2
        if (i >= 16u) {
            __m128i v0 = _mm_set1_epi8(n[0]);
            for (; i >= 16u; i -= 16u) {
                size_t base = i - 16u;
                __m128i c0 = _mm_loadu_si128((const __m128i *)(const void *)(h + base));
                uint32_t found = (uint32_t)(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(c0, v0));
                if (found != 0u) return base + (size_t)(31u - iter_clz32_(found));
            }
        }
#elif MSTR_SIMD_NEON
        if (i >= 16u) {
            static const uint8_t bit_mask_data[16] = {
                0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
                0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80
            };
            uint8x16_t bmask = vld1q_u8(bit_mask_data);
            uint8x16_t v0 = vdupq_n_u8((uint8_t)n[0]);
            for (; i >= 16u; i -= 16u) {
                size_t base = i - 16u;
                uint8x16_t c0 = vld1q_u8((const uint8_t *)(h + base));
                uint8x16_t found = vceqq_u8(c0, v0);
                if (vmaxvq_u8(found) != 0) {
                    uint8x16_t s0 = vpaddq_u8(vandq_u8(found, bmask), vdupq_n_u8(0));
                    uint8x16_t s1 = vpaddq_u8(s0, s0);
                    uint8x16_t s2 = vpaddq_u8(s1, s1);
                    uint32_t mask = (uint32_t)vgetq_lane_u16(vreinterpretq_u16_u8(s2), 0);
                    return base + (size_t)(31u - iter_clz32_(mask));
                }
            }
        }
#endif
        while (i-- > 0) {
            if (h[i] == n[0]) return i;
        }
        return MSTR_NPOS;
    }
    if (nl <= MSTR_LP_SIMD_MAX_PAT) {
        size_t i = hl - nl + 1u;
#if MSTR_SIMD_AVX2
        if (i >= 32u) {
            unsigned char order[MSTR_LP_SIMD_MAX_PAT];
            __m256i v0 = _mm256_set1_epi8(n[0]);
            __m256i v1 = _mm256_set1_epi8(n[nl - 1u]);
            lp_build_order_(nl, order);
            for (; i >= 32u; i -= 32u) {
                size_t base = i - 32u;
                __m256i c0 = _mm256_loadu_si256((const __m256i *)(const void *)(h + base));
                __m256i c1 = _mm256_loadu_si256((const __m256i *)(const void *)(h + base + nl - 1u));
                uint32_t found = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(c0, v0)) &
                                 (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(c1, v1));
                if (found != 0u) {
                    size_t k;
                    for (k = 2u; k < nl; k++) {
                        size_t idx = order[k];
                        __m256i ck = _mm256_loadu_si256((const __m256i *)(const void *)(h + base + idx));
                        found &= (uint32_t)_mm256_movemask_epi8(
                            _mm256_cmpeq_epi8(ck, _mm256_set1_epi8(n[idx])));
                        if (found == 0u) break;
                    }
                    if (found != 0u) return base + (size_t)(31u - iter_clz32_(found));
                }
            }
        }
#elif MSTR_SIMD_SSE2
        if (i >= 16u) {
            unsigned char order[MSTR_LP_SIMD_MAX_PAT];
            __m128i v0 = _mm_set1_epi8(n[0]);
            __m128i v1 = _mm_set1_epi8(n[nl - 1u]);
            lp_build_order_(nl, order);
            for (; i >= 16u; i -= 16u) {
                size_t base = i - 16u;
                __m128i c0 = _mm_loadu_si128((const __m128i *)(const void *)(h + base));
                __m128i c1 = _mm_loadu_si128((const __m128i *)(const void *)(h + base + nl - 1u));
                uint32_t found = (uint32_t)(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(c0, v0)) &
                                 (uint32_t)(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(c1, v1));
                if (found != 0u) {
                    size_t k;
                    for (k = 2u; k < nl; k++) {
                        size_t idx = order[k];
                        __m128i ck = _mm_loadu_si128((const __m128i *)(const void *)(h + base + idx));
                        found &= (uint32_t)(unsigned)_mm_movemask_epi8(
                            _mm_cmpeq_epi8(ck, _mm_set1_epi8(n[idx])));
                        if (found == 0u) break;
                    }
                    if (found != 0u) return base + (size_t)(31u - iter_clz32_(found));
                }
            }
        }
#elif MSTR_SIMD_NEON
        if (i >= 16u) {
            static const uint8_t bit_mask_data[16] = {
                0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
                0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80
            };
            unsigned char order[MSTR_LP_SIMD_MAX_PAT];
            uint8x16_t bmask = vld1q_u8(bit_mask_data);
            uint8x16_t v0 = vdupq_n_u8((uint8_t)n[0]);
            uint8x16_t v1 = vdupq_n_u8((uint8_t)n[nl - 1u]);
            lp_build_order_(nl, order);
            for (; i >= 16u; i -= 16u) {
                size_t base = i - 16u;
                uint8x16_t c0 = vld1q_u8((const uint8_t *)(h + base));
                uint8x16_t c1 = vld1q_u8((const uint8_t *)(h + base + nl - 1u));
                uint8x16_t found = vandq_u8(vceqq_u8(c0, v0), vceqq_u8(c1, v1));
                if (vmaxvq_u8(found) != 0) {
                    size_t k;
                    for (k = 2u; k < nl; k++) {
                        size_t idx = order[k];
                        uint8x16_t ck = vld1q_u8((const uint8_t *)(h + base + idx));
                        found = vandq_u8(found, vceqq_u8(ck, vdupq_n_u8((uint8_t)n[idx])));
                        if (vmaxvq_u8(found) == 0) break;
                    }
                    if (vmaxvq_u8(found) != 0) {
                        uint8x16_t s0 = vpaddq_u8(vandq_u8(found, bmask), vdupq_n_u8(0));
                        uint8x16_t s1 = vpaddq_u8(s0, s0);
                        uint8x16_t s2 = vpaddq_u8(s1, s1);
                        uint32_t mask = (uint32_t)vgetq_lane_u16(vreinterpretq_u16_u8(s2), 0);
                        return base + (size_t)(31u - iter_clz32_(mask));
                    }
                }
            }
        }
#endif
        while (i-- > 0) {
            if (h[i] == n[0] && memcmp(h + i, n, nl) == 0) return i;
        }
        return MSTR_NPOS;
    }
#endif
    return raw_rfind_scalar_(h, hl, n, nl);
}

size_t mstr_rfind(mstr hay, mstr needle)
{
    return raw_rfind(mstr_ptr(&hay), mstr_len(hay), mstr_ptr(&needle), mstr_len(needle));
}

int mstr_contains(mstr hay, mstr needle) { return mstr_find_p(&hay, &needle) != MSTR_NPOS; }

int mstr_starts_with(mstr s, mstr p)
{
    size_t pl = mstr_len(p);
    return pl <= mstr_len(s) && (pl == 0 || memcmp(mstr_ptr(&s), mstr_ptr(&p), pl) == 0);
}

int mstr_ends_with(mstr s, mstr x)
{
    size_t sl = mstr_len(s), xl = mstr_len(x);
    return xl <= sl && (xl == 0 || memcmp(mstr_ptr(&s) + (sl - xl), mstr_ptr(&x), xl) == 0);
}

static inline int is_ws_(char c)
{
    unsigned char u = (unsigned char)c;
    return u == ' ' || (unsigned)(u - '\t') <= (unsigned)('\r' - '\t');
}

#ifdef MSTR_TEST_SIMD
static void trim_bounds_scalar_(const char *p, size_t n, int left, int right,
                                size_t *out_b, size_t *out_e)
{
    size_t b = 0, e = n;
    if (left) while (b < e && is_ws_(p[b])) b++;
    if (right) while (e > b && is_ws_(p[e - 1u])) e--;
    *out_b = b;
    *out_e = e;
}
#endif

#if MSTR_UTF8_AVX2 || MSTR_UTF8_SSSE3 || MSTR_UTF8_NEON
static const uint8_t ws_nibble_lut_[16] = {
    ' ', 0, 0, 0, 0, 0, 0, 0,
    0, '\t', '\n', '\v', '\f', '\r', 0, 0
};
#endif

#if MSTR_UTF8_NEON
static inline uint32_t ws_mask16_neon_(uint8x16_t v, uint8x16_t lut, uint8x16_t low_mask)
{
    static const uint8_t bit_mask_data[16] = {
        0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
        0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80
    };
    uint8x16_t bmask = vld1q_u8(bit_mask_data);
    uint8x16_t eq = vceqq_u8(v, vqtbl1q_u8(lut, vandq_u8(v, low_mask)));
    uint8x16_t s0 = vpaddq_u8(vandq_u8(eq, bmask), vdupq_n_u8(0));
    uint8x16_t s1 = vpaddq_u8(s0, s0);
    uint8x16_t s2 = vpaddq_u8(s1, s1);
    return (uint32_t)vgetq_lane_u16(vreinterpretq_u16_u8(s2), 0);
}
#endif

static void trim_bounds_(const char *p, size_t n, int left, int right,
                         size_t *out_b, size_t *out_e)
{
    size_t b = 0, e = n;
    if (n == 0u) { *out_b = 0u; *out_e = 0u; return; }

    if (left && is_ws_(p[0])) {
        size_t lim = e < 8u ? e : 8u;
        while (b < lim && is_ws_(p[b])) b++;
#if MSTR_UTF8_AVX2
        if (b == 8u && e - b >= 32u) {
            uint8_t lut_dup[32];
            __m256i lut, low_mask = _mm256_set1_epi8(0x0F);
            memcpy(lut_dup, ws_nibble_lut_, 16u);
            memcpy(lut_dup + 16u, ws_nibble_lut_, 16u);
            lut = _mm256_loadu_si256((const __m256i *)(const void *)lut_dup);
            while (e - b >= 32u) {
                __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)(p + b));
                __m256i cand = _mm256_shuffle_epi8(lut, _mm256_and_si256(v, low_mask));
                uint32_t ws = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, cand));
                uint32_t non_ws = ~ws;
                if (non_ws != 0u) { b += (size_t)iter_ctz32_(non_ws); break; }
                b += 32u;
            }
        }
#elif MSTR_UTF8_SSSE3
        if (b == 8u && e - b >= 16u) {
            __m128i lut = _mm_loadu_si128((const __m128i *)(const void *)ws_nibble_lut_);
            __m128i low_mask = _mm_set1_epi8(0x0F);
            while (e - b >= 16u) {
                __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(p + b));
                __m128i cand = _mm_shuffle_epi8(lut, _mm_and_si128(v, low_mask));
                uint32_t ws = (uint32_t)(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(v, cand));
                uint32_t non_ws = (~ws) & 0xFFFFu;
                if (non_ws != 0u) { b += (size_t)iter_ctz32_(non_ws); break; }
                b += 16u;
            }
        }
#elif MSTR_UTF8_NEON
        if (b == 8u && e - b >= 16u) {
            uint8x16_t lut = vld1q_u8(ws_nibble_lut_);
            uint8x16_t low_mask = vdupq_n_u8(0x0Fu);
            while (e - b >= 16u) {
                uint8x16_t v = vld1q_u8((const uint8_t *)(p + b));
                uint32_t ws = ws_mask16_neon_(v, lut, low_mask);
                uint32_t non_ws = (~ws) & 0xFFFFu;
                if (non_ws != 0u) { b += (size_t)iter_ctz32_(non_ws); break; }
                b += 16u;
            }
        }
#endif
        while (b < e && is_ws_(p[b])) b++;
    }

    if (right && e > b && is_ws_(p[e - 1u])) {
        size_t orig_e = e;
        size_t lim = (e - b < 8u) ? b : (e - 8u);
        while (e > lim && is_ws_(p[e - 1u])) e--;
#if MSTR_UTF8_AVX2
        if (e == orig_e - 8u && e - b >= 32u) {
            uint8_t lut_dup[32];
            __m256i lut, low_mask = _mm256_set1_epi8(0x0F);
            memcpy(lut_dup, ws_nibble_lut_, 16u);
            memcpy(lut_dup + 16u, ws_nibble_lut_, 16u);
            lut = _mm256_loadu_si256((const __m256i *)(const void *)lut_dup);
            while (e - b >= 32u) {
                __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)(p + e - 32u));
                __m256i cand = _mm256_shuffle_epi8(lut, _mm256_and_si256(v, low_mask));
                uint32_t ws = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, cand));
                uint32_t non_ws = ~ws;
                if (non_ws != 0u) { e -= (size_t)iter_clz32_(non_ws); break; }
                e -= 32u;
            }
        }
#elif MSTR_UTF8_SSSE3
        if (e == orig_e - 8u && e - b >= 16u) {
            __m128i lut = _mm_loadu_si128((const __m128i *)(const void *)ws_nibble_lut_);
            __m128i low_mask = _mm_set1_epi8(0x0F);
            while (e - b >= 16u) {
                __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(p + e - 16u));
                __m128i cand = _mm_shuffle_epi8(lut, _mm_and_si128(v, low_mask));
                uint32_t ws = (uint32_t)(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(v, cand));
                uint32_t non_ws = (~ws) & 0xFFFFu;
                if (non_ws != 0u) { e -= (size_t)(iter_clz32_(non_ws) - 16u); break; }
                e -= 16u;
            }
        }
#elif MSTR_UTF8_NEON
        if (e == orig_e - 8u && e - b >= 16u) {
            uint8x16_t lut = vld1q_u8(ws_nibble_lut_);
            uint8x16_t low_mask = vdupq_n_u8(0x0Fu);
            while (e - b >= 16u) {
                uint8x16_t v = vld1q_u8((const uint8_t *)(p + e - 16u));
                uint32_t ws = ws_mask16_neon_(v, lut, low_mask);
                uint32_t non_ws = (~ws) & 0xFFFFu;
                if (non_ws != 0u) { e -= (size_t)(iter_clz32_(non_ws) - 16u); break; }
                e -= 16u;
            }
        }
#else
        (void)orig_e;
#endif
        while (e > b && is_ws_(p[e - 1u])) e--;
    }

    *out_b = b;
    *out_e = e;
}

static mstr trim_(mstr s, int left, int right)
{
    size_t b = 0, e = 0;
    trim_bounds_(mstr_ptr(&s), mstr_len(s), left, right, &b, &e);
    return mstr_sub_(&s, b, e - b);
}

mstr mstr_trim(mstr s) { return trim_(s, 1, 1); }
mstr mstr_ltrim(mstr s) { return trim_(s, 1, 0); }
mstr mstr_rtrim(mstr s) { return trim_(s, 0, 1); }


/* Building operations */


mstr mstr_cat(mstr a, mstr b)
{
    size_t la = mstr_len(a), lb = mstr_len(b);
    mstr r;
    char *d = new_(add_(la, lb), &r);
    if (la) memcpy(d, mstr_ptr(&a), la);
    if (lb) memcpy(d + la, mstr_ptr(&b), lb);
    return r;
}

static mstr replace_(mstr s, mstr from, mstr to, int all)
{
    size_t sl = mstr_len(s), fl = mstr_len(from), tl = mstr_len(to), count = 0, pos, nl;
    const char *sp = mstr_ptr(&s), *fp = mstr_ptr(&from), *tp = mstr_ptr(&to);
    mstr r;
    char *d;
    if (fl == 0) return s;
    if (fl == 1) { /* single-byte pattern: scan with SIMD/SWAR/scalar dispatch */
        unsigned char f = (unsigned char)fp[0];
        size_t k, first = 0;
        if (tl == 1 && f == (unsigned char)tp[0]) return s;
        if (all) {
            count = simd_count_byte_(sp, sl, f);
        } else {
            size_t hit = simd_find_byte_(sp, sl, f);
            if (hit != MSTR_NPOS) { count = 1; first = hit; }
        }
        if (count == 0) return s;
        nl = add_(sl - count, mul_(count, tl));
        d = new_(nl, &r);
        if (!all) {
            memcpy(d, sp, first);
            if (tl) memcpy(d + first, tp, tl);
            memcpy(d + first + tl, sp + first + 1, sl - first - 1u);
            return r;
        }
        if (tl == 1) {
            simd_replace_byte_(sp, d, sl, f, (unsigned char)tp[0]);
            return r;
        }
        for (k = 0; k < sl; k++) {
            if ((unsigned char)sp[k] == f) { if (tl) memcpy(d, tp, tl); d += tl; }
            else *d++ = sp[k];
        }
        return r;
    }
    {
        enum { REPLACE_CACHE_CAP = 64 };
        size_t hits[REPLACE_CACHE_CAP];
        size_t cached = 0, k;
        for (pos = 0; pos <= sl;) {
            size_t i = raw_find(sp + pos, sl - pos, fp, fl);
            if (i == MSTR_NPOS) break;
            if (cached < (size_t)REPLACE_CACHE_CAP) hits[cached++] = pos + i;
            count++;
            pos += i + fl;
            if (!all) break;
        }
        if (count == 0) return s;
        /* new length = sl - count*fl + count*tl, computed without underflow */
        nl = add_(sl - mul_(count, fl), mul_(count, tl));
        d = new_(nl, &r);
        pos = 0;
        for (k = 0; k < cached; k++) {
            size_t gap = hits[k] - pos;
            if (gap) memcpy(d, sp + pos, gap);
            d += gap;
            if (tl) memcpy(d, tp, tl);
            d += tl;
            pos = hits[k] + fl;
        }
        for (count -= cached; count; count--) {
            size_t i = raw_find(sp + pos, sl - pos, fp, fl);
            if (i) memcpy(d, sp + pos, i);
            d += i;
            if (tl) memcpy(d, tp, tl);
            d += tl;
            pos += i + fl;
        }
        if (sl - pos) memcpy(d, sp + pos, sl - pos);
        return r;
    }
}

mstr mstr_replace(mstr s, mstr from, mstr to) { return replace_(s, from, to, 0); }
mstr mstr_replace_all(mstr s, mstr from, mstr to) { return replace_(s, from, to, 1); }

#ifdef MSTR_TEST_SIMD
static mstr casemap_scalar_(mstr s, int up)
{
    size_t n = mstr_len(s);
    const char *p = mstr_ptr(&s);
    unsigned char lo = up ? 'a' : 'A';
    size_t i = casemap_find_scalar_(p, n, lo);
    mstr r;
    char *d;
    if (i == n) return s; /* nothing to change: no allocation */
    d = new_(n, &r);
    if (i) memcpy(d, p, i);
    casemap_apply_scalar_(p + i, d + i, n - i, lo);
    return r;
}
#endif

static mstr casemap_(mstr s, int up)
{
    size_t n = mstr_len(s), i;
    const char *p = mstr_ptr(&s);
    mstr r;
    char *d;
    unsigned char lo = up ? 'a' : 'A';
    i = casemap_find_(p, n, lo);
    if (i == n) return s; /* nothing to change: no allocation */
    d = new_(n, &r);
    if (i) memcpy(d, p, i);
    casemap_apply_(p + i, d + i, n - i, lo);
    return r;
}

mstr mstr_upper(mstr s) { return casemap_(s, 1); }
mstr mstr_lower(mstr s) { return casemap_(s, 0); }

/* Fused trim + ASCII case map + replace-all. This deliberately has a narrow
 * contract: it creates only the final result, never intermediate mstrs. */
static inline unsigned char ascii_case_(unsigned char c, mstr_ascii_case mode)
{
    if (mode == MSTR_ASCII_UPPER && (unsigned)(c - 'a') < 26u) return (unsigned char)(c ^ 0x20u);
    if (mode == MSTR_ASCII_LOWER && (unsigned)(c - 'A') < 26u) return (unsigned char)(c ^ 0x20u);
    return c;
}

static inline int match_case_(const char *p, const char *from, size_t n, mstr_ascii_case mode)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (ascii_case_((unsigned char)p[i], mode) != (unsigned char)from[i]) return 0;
    return 1;
}

mstr mstr_trim_case_replace_all(mstr s, mstr_ascii_case mode, mstr from, mstr to)
{
    const char *sp = mstr_ptr(&s), *fp = mstr_ptr(&from), *tp = mstr_ptr(&to);
    size_t sl = mstr_len(s), b = 0, e = sl, n, fl = mstr_len(from), tl = mstr_len(to);
    size_t i, pos, count = 0, nl;
    int changed = 0;
    mstr r;
    char *d;

    if (mode != MSTR_ASCII_KEEP && mode != MSTR_ASCII_UPPER && mode != MSTR_ASCII_LOWER)
        mstr_fail_(0, 0, "mstr_trim_case_replace_all: invalid ASCII case mode");
    trim_bounds_(sp, sl, 1, 1, &b, &e);
    n = e - b;

    if (fl == 1 && tl == 1) {
        unsigned char f = (unsigned char)fp[0], t = (unsigned char)tp[0];
        size_t first = trim_case_replace_1b_find_(sp + b, n, mode, f, t);
        if (first == n) return mstr_sub_(&s, b, n); /* no-op: no allocation */
        d = new_(n, &r);
        if (first) memcpy(d, sp + b, first);
        trim_case_replace_1b_apply_(sp + b + first, d + first, n - first, mode, f, t);
        return r;
    }

    /* Equal-size substitutions need neither a match count nor a length pass. */
    if (fl != 0 && fl == tl) {
        d = new_(n, &r);
        for (pos = 0; pos < n;) {
            if (fl != 0 && pos + fl <= n && match_case_(sp + b + pos, fp, fl, mode)) {
                if (tl) memcpy(d, tp, tl);
                d += tl;
                pos += fl;
            } else {
                *d++ = (char)ascii_case_((unsigned char)sp[b + pos], mode);
                pos++;
            }
        }
        return r;
    }

    for (i = 0; i < n; i++) {
        if (ascii_case_((unsigned char)sp[b + i], mode) != (unsigned char)sp[b + i]) {
            changed = 1;
            break;
        }
    }
    if (fl != 0) {
        for (pos = 0; pos + fl <= n;) {
            if (match_case_(sp + b + pos, fp, fl, mode)) { count++; pos += fl; }
            else pos++;
        }
    }
    if (count == 0 && !changed) return mstr_sub_(&s, b, n);

    nl = add_(n - mul_(count, fl), mul_(count, tl));
    d = new_(nl, &r);
    for (pos = 0; pos < n;) {
        if (fl != 0 && pos + fl <= n && match_case_(sp + b + pos, fp, fl, mode)) {
            if (tl) memcpy(d, tp, tl);
            d += tl;
            pos += fl;
        } else {
            *d++ = (char)ascii_case_((unsigned char)sp[b + pos], mode);
            pos++;
        }
    }
    return r;
}

mstr mstr_repeat(mstr s, size_t times)
{
    size_t n = mstr_len(s), total = mul_(n, times), i;
    mstr r;
    char *d = new_(total, &r);
    for (i = 0; i < times; i++) memcpy(d + i * n, mstr_ptr(&s), n);
    return r;
}

mstr mstr_join(mstr sep, const mstr *parts, size_t count)
{
    size_t sl = mstr_len(sep), total = 0, i;
    mstr r;
    char *d;
    for (i = 0; i < count; i++) total = add_(total, mstr_len(parts[i]));
    if (count > 1) total = add_(total, mul_(count - 1, sl));
    d = new_(total, &r);
    for (i = 0; i < count; i++) {
        mstr part = parts[i];
        size_t pl = mstr_len(part);
        if (i && sl) { memcpy(d, mstr_ptr(&sep), sl); d += sl; }
        if (pl) { memcpy(d, mstr_ptr(&part), pl); d += pl; }
    }
    return r;
}

mstr mstr_fmt(const char *fmt, ...)
{
    char small[MSTR_SSO_MAX + 1u];
    va_list ap, ap2;
    int n;
    mstr r;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    n = vsnprintf(small, sizeof small, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(ap2); mstr_fail_(0, 0, "mstr_fmt: formatting error"); }
    if ((size_t)n <= MSTR_SSO_MAX) {
        va_end(ap2);
        return mstr_make_sso_(small, (size_t)n);
    }
    {
        char *d = new_((size_t)n, &r);
        (void)vsnprintf(d, (size_t)n + 1u, fmt, ap2);
        va_end(ap2);
    }
    return r;
}

/* Iteration and split */

static inline size_t iter_raw_len_(const mstr *s)
{
    size_t n;
    if (mstr_state(s) == MSTR_SSO) return mstr_sso_len_(s);
    memcpy(&n, s->b + 8, sizeof n);
    return n;
}

static inline const char *iter_raw_ptr_(const mstr *s)
{
    const char *p;
    if (mstr_state(s) == MSTR_SSO) return (const char *)s->b;
    memcpy(&p, s->b, sizeof p);
    return p;
}

static inline void iter_set_tok_(mstr *tok, const mstr *src, const char *p, size_t pos, size_t tok_len)
{
    const char *tp = p + pos;
    if (tok_len <= MSTR_SSO_MAX) {
        memset(tok->b, 0, sizeof tok->b);
        mstr_copy_small_(tok->b, tp, tok_len);
        tok->b[MSTR_TAG_] = (unsigned char)(tok_len << 2);
        return;
    }
    assert(mstr_state(src) != MSTR_SSO);
    *tok = make_sub_view_(src, tp, tok_len);
}

static inline void iter_emit_match_(mstr *tok, mstr *it, const char *p, size_t pos,
                                    size_t match_pos, uint64_t rem_mask, unsigned char block_off)
{
    size_t tok_len = match_pos - pos;
    size_t next_pos = match_pos + 1u;
    if (it[2].b[1] && tok_len > 0 && p[pos + tok_len - 1u] == '\r') tok_len--;
    it[2].b[5] = block_off;
    memcpy(it[2].b + 16, &rem_mask, sizeof rem_mask);
    memcpy(it[2].b + 8, &next_pos, sizeof next_pos);
    iter_set_tok_(tok, &it[0], p, pos, tok_len);
}

static void iter_init_(mstr *it)
{
    /* Validate input & delimiter once on entry, and cache metadata in it[2]. */
    (void)mstr_len_p_(&it[0]);
    if (it[2].b[1]) {
        it[2].b[3] = 1;
        it[2].b[4] = (unsigned char)'\n';
    } else {
        size_t dl = mstr_len_p_(&it[1]);
        if (dl == 0) {
            it[2].b[3] = 0;
        } else if (dl == 1) {
            it[2].b[3] = 1;
            it[2].b[4] = (unsigned char)iter_raw_ptr_(&it[1])[0];
        } else {
            it[2].b[3] = 2;
        }
    }
    it[2].b[2] = 1;
}

/* it[0] = source string (immutable), it[1] = delimiter (immutable)
 * it[2] = cursor & 64-byte SIMD block mask state:
 *   b[0]      = done
 *   b[1]      = lines mode
 *   b[2]      = initialized (entry validation + metadata cached)
 *   b[3]      = delim kind (0: empty, 1: 1-byte / lines, 2: multi-byte)
 *   b[4]      = single-byte delimiter (when b[3] == 1)
 *   b[5]      = pos - block_base (1..64 while mask != 0)
 *   b[8..15]  = size_t pos (forward byte cursor)
 *   b[16..23] = uint64_t mask (unconsumed matches in current 64B block) */
int mstr_iter_next_(mstr *tok, mstr *it)
{
    size_t pos, n;
    uint64_t mask;
    const char *p;
    if (it[2].b[0]) return 0;
    if (!it[2].b[2]) iter_init_(it);
    memcpy(&pos, it[2].b + 8, sizeof pos);
    memcpy(&mask, it[2].b + 16, sizeof mask);
    p = iter_raw_ptr_(&it[0]);
    if (mask != 0) {
        size_t block_base = pos - it[2].b[5];
        unsigned tz = iter_ctz64_(mask);
        mask &= mask - 1u;
        iter_emit_match_(tok, it, p, pos, block_base + tz, mask, (unsigned char)(tz + 1u));
        return 1;
    }
    n = iter_raw_len_(&it[0]);
    if (pos >= n) {
        it[2].b[0] = 1;
        if (it[2].b[1]) return 0;
        *tok = mstr_empty();
        return 1;
    }
    if (it[2].b[3] == 1) {
        unsigned char ch = it[2].b[4];
        size_t scan = pos;
        if (n >= MSTR_SIMD_MIN_LEN) {
            while (n - scan >= 64u) {
                uint64_t m = iter_mask64_(p + scan, ch);
                if (m != 0) {
                    unsigned tz = iter_ctz64_(m);
                    m &= m - 1u;
                    iter_emit_match_(tok, it, p, pos, scan + tz, m, (unsigned char)(tz + 1u));
                    return 1;
                }
                scan += 64u;
            }
        }
        for (; scan < n; scan++) {
            if ((unsigned char)p[scan] == ch) {
                iter_emit_match_(tok, it, p, pos, scan, 0u, 0u);
                return 1;
            }
        }
    } else if (it[2].b[3] == 2) {
        size_t dl = iter_raw_len_(&it[1]);
        size_t i = raw_find(p + pos, n - pos, iter_raw_ptr_(&it[1]), dl);
        if (i != MSTR_NPOS) {
            size_t next_pos = pos + i + dl;
            iter_set_tok_(tok, &it[0], p, pos, i);
            memcpy(it[2].b + 8, &next_pos, sizeof next_pos);
            return 1;
        }
    }
    it[2].b[0] = 1;
    iter_set_tok_(tok, &it[0], p, pos, n - pos);
    return 1;
}

#define SPLIT_STACK_CAP 64u

/* Spill from the bounded stack buffer to the heap, then double on demand. */
static size_t *split_grow_(size_t *offs, size_t *cap, size_t *stack_offs)
{
    size_t old_cap = *cap;
    size_t ncap = (old_cap <= ((size_t)-1 / sizeof(size_t)) / 2u) ? old_cap * 2u : add_(old_cap, 1u);
    size_t bytes = mul_(ncap, sizeof(size_t));
    if (offs == stack_offs) {
        size_t *heap = (size_t *)mm_alloc(bytes);
        memcpy(heap, stack_offs, old_cap * sizeof(size_t));
        *cap = ncap;
        return heap;
    }
    *cap = ncap;
    return (size_t *)mm_grow(offs, old_cap * sizeof(size_t), bytes);
}

mstr *mstr_split(mstr s, mstr delim, size_t *count)
{
    size_t n = mstr_len_p_(&s);
    size_t dl = mstr_len_p_(&delim);
    const char *p = iter_raw_ptr_(&s);
    size_t stack_offs[SPLIT_STACK_CAP];
    size_t *offs = stack_offs;
    size_t cap = SPLIT_STACK_CAP, k = 0, ntok, i, start;
    mstr *out;

    if (dl == 0) {
        out = (mstr *)mstr_scope_alloc(sizeof(mstr));
        iter_set_tok_(&out[0], &s, p, 0, n);
        if (count) *count = 1u;
        return out;
    }

    if (dl == 1) {
        unsigned char ch = (unsigned char)iter_raw_ptr_(&delim)[0];
        size_t scan = 0;
        if (n >= MSTR_SIMD_MIN_LEN) {
            while (n - scan >= 64u) {
                uint64_t m = iter_mask64_(p + scan, ch);
                while (m != 0) {
                    unsigned tz = iter_ctz64_(m);
                    m &= m - 1u;
                    if (k == cap) offs = split_grow_(offs, &cap, stack_offs);
                    offs[k++] = scan + tz;
                }
                scan += 64u;
            }
        }
        for (; scan < n; scan++) {
            if ((unsigned char)p[scan] == ch) {
                if (k == cap) offs = split_grow_(offs, &cap, stack_offs);
                offs[k++] = scan;
            }
        }
    } else {
        const char *dp = iter_raw_ptr_(&delim);
        size_t pos = 0;
        while (n - pos >= dl) {
            size_t found = raw_find(p + pos, n - pos, dp, dl);
            if (found == MSTR_NPOS) break;
            if (k == cap) offs = split_grow_(offs, &cap, stack_offs);
            offs[k++] = pos + found;
            pos += found + dl;
        }
    }

    ntok = add_(k, 1u);
    out = (mstr *)mstr_scope_alloc(mul_(ntok, sizeof(mstr)));
    start = 0;
    for (i = 0; i < k; i++) {
        size_t end = offs[i];
        iter_set_tok_(&out[i], &s, p, start, end - start);
        start = end + dl;
    }
    iter_set_tok_(&out[k], &s, p, start, n - start);

    if (offs != stack_offs) mm_free(offs);
    if (count) *count = ntok;
    return out;
}

static mstr_delim_index delim_index_build_with_limit_(mstr s, mstr delim, size_t u32_limit)
{
    size_t n = mstr_len_p_(&s);
    size_t dl = mstr_len_p_(&delim);
    const char *p = iter_raw_ptr_(&s);
    mstr_delim_index idx;
    size_t stack_offs[SPLIT_STACK_CAP];
    size_t *offs = stack_offs;
    size_t cap = SPLIT_STACK_CAP, k = 0u, i;

    idx.s = s;
    idx.offs = 0;
    idx.delim_len = dl;
    idx.wide = (n > u32_limit) ? 1 : 0;

    if (dl == 0u || n == 0u) {
        idx.count = 1u;
        return idx;
    }

    if (dl == 1u) {
        unsigned char ch = (unsigned char)iter_raw_ptr_(&delim)[0];
        size_t scan = 0u;
        if (n >= MSTR_SIMD_MIN_LEN) {
            while (n - scan >= 64u) {
                uint64_t m = iter_mask64_(p + scan, ch);
                while (m != 0u) {
                    unsigned tz = iter_ctz64_(m);
                    m &= m - 1u;
                    if (k == cap) offs = split_grow_(offs, &cap, stack_offs);
                    offs[k++] = scan + tz;
                }
                scan += 64u;
            }
        }
        for (; scan < n; scan++) {
            if ((unsigned char)p[scan] == ch) {
                if (k == cap) offs = split_grow_(offs, &cap, stack_offs);
                offs[k++] = scan;
            }
        }
    } else {
        const char *dp = iter_raw_ptr_(&delim);
        size_t pos = 0u;
        while (n - pos >= dl) {
            size_t found = raw_find(p + pos, n - pos, dp, dl);
            if (found == MSTR_NPOS) break;
            if (k == cap) offs = split_grow_(offs, &cap, stack_offs);
            offs[k++] = pos + found;
            pos += found + dl;
        }
    }

    idx.count = add_(k, 1u);
    if (k > 0u) {
        if (!idx.wide) {
            uint32_t *u32 = (uint32_t *)mstr_scope_alloc(mul_(k, sizeof(uint32_t)));
            for (i = 0u; i < k; i++) u32[i] = (uint32_t)offs[i];
            idx.offs = u32;
        } else {
            size_t *sz = (size_t *)mstr_scope_alloc(mul_(k, sizeof(size_t)));
            memcpy(sz, offs, k * sizeof(size_t));
            idx.offs = sz;
        }
    }
    if (offs != stack_offs) mm_free(offs);
    return idx;
}

mstr_delim_index mstr_delim_index_build(mstr s, mstr delim)
{
    return delim_index_build_with_limit_(s, delim, (size_t)UINT32_MAX);
}

mstr mstr_delim_index_at_(const mstr_delim_index *idx, size_t i, const char *file, int line)
{
    size_t n, start, end;
#ifdef MSTR_CHECKED
    if (!idx) mstr_fail_(file, line, "mstr_delim_index_at: null pointer");
#endif
    MSTR_VALIDATE_(&idx->s);
    if (i >= idx->count) mstr_fail_(file, line, "mstr_delim_index_at: index out of bounds");
    n = mstr_len_p_(&idx->s);
    if (i == 0u) {
        start = 0u;
    } else {
        size_t prev = idx->wide ? ((const size_t *)idx->offs)[i - 1u]
                                : (size_t)((const uint32_t *)idx->offs)[i - 1u];
        start = prev + idx->delim_len;
    }
    if (i + 1u == idx->count) {
        end = n;
    } else {
        end = idx->wide ? ((const size_t *)idx->offs)[i]
                        : (size_t)((const uint32_t *)idx->offs)[i];
    }
    return mstr_sub_(&idx->s, start, end - start);
}

static inline uint16_t hash16_bytes_(const char *p, size_t len)
{
    uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)len;
    size_t i = 0;
    while (len - i >= 8u) {
        h = (h ^ swar_load64_(p + i)) * 0x100000001b3ull;
        i += 8u;
    }
    for (; i < len; i++) {
        h = (h ^ (unsigned char)p[i]) * 0x100000001b3ull;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return (uint16_t)(h ^ (h >> 16));
}

mstr_set16 mstr_set16_build(const mstr *items, size_t n)
{
    mstr uniq[16];
    uint16_t htmp[16];
    size_t count = 0u, i, j;
    mstr_set16 set;

    if (n > 0u && !items) mstr_fail_(0, 0, "mstr_set16_build: null items");
    for (i = 0u; i < n; i++) {
        uint16_t h = hash16_bytes_(mstr_ptr(&items[i]), mstr_len_p_(&items[i]));
        int dup = 0;
        for (j = 0u; j < count; j++) {
            if (htmp[j] == h && mstr_eq_p(&uniq[j], &items[i])) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            if (count == 16u) mstr_fail_(0, 0, "mstr_set16_build: exceeds 16 distinct items");
            uniq[count] = items[i];
            htmp[count] = h;
            count++;
        }
    }

    set.count = count;
    if (count == 0u) {
        set.hashes = 0;
        set.items = 0;
        return set;
    }
    {
        uint16_t *hbuf = (uint16_t *)mstr_scope_alloc(mul_(count, sizeof(uint16_t)));
        mstr *ibuf = (mstr *)mstr_scope_alloc(mul_(count, sizeof(mstr)));
        memcpy(hbuf, htmp, count * sizeof(uint16_t));
        memcpy(ibuf, uniq, count * sizeof(mstr));
        set.hashes = hbuf;
        set.items = ibuf;
    }
    return set;
}

size_t mstr_lookup(const mstr_set16 *set, mstr key)
{
    size_t count, i = 0u;
    const uint16_t *hashes;
    const mstr *items;
    uint16_t kh;

#ifdef MSTR_CHECKED
    if (!set) mstr_fail_(0, 0, "mstr_lookup: null set");
#endif
    count = set->count;
    if (count == 0u) {
        (void)mstr_len_p_(&key);
        return MSTR_NPOS;
    }
    hashes = set->hashes;
    items = set->items;
    kh = hash16_bytes_(mstr_ptr(&key), mstr_len_p_(&key));

#if MSTR_SIMD_AVX2
    if (count == 16u) {
        __m256i vh = _mm256_loadu_si256((const __m256i *)hashes);
        __m256i vk = _mm256_set1_epi16((short)kh);
        uint32_t mask = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi16(vh, vk)) & 0x55555555u;
        while (mask != 0u) {
            unsigned idx = iter_ctz32_(mask) >> 1;
            mask &= mask - 1u;
            if (mstr_eq_p(&items[idx], &key)) return idx;
        }
        return MSTR_NPOS;
    }
#endif
#if MSTR_SIMD_AVX2 || MSTR_SIMD_SSE2
    while (count - i >= 8u) {
        __m128i vh = _mm_loadu_si128((const __m128i *)(hashes + i));
        __m128i vk = _mm_set1_epi16((short)kh);
        uint32_t mask = (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi16(vh, vk)) & 0x5555u;
        while (mask != 0u) {
            size_t idx = i + (size_t)(iter_ctz32_(mask) >> 1);
            mask &= mask - 1u;
            if (mstr_eq_p(&items[idx], &key)) return idx;
        }
        i += 8u;
    }
#elif MSTR_SIMD_NEON
    while (count - i >= 8u) {
        uint16x8_t cmp = vceqq_u16(vld1q_u16(hashes + i), vdupq_n_u16(kh));
        uint8x8_t packed = vshrn_n_u16(cmp, 8);
        uint64_t m = vget_lane_u64(vreinterpret_u64_u8(packed), 0);
        while (m != 0u) {
            unsigned tz = iter_ctz64_(m);
            size_t idx = i + (size_t)(tz >> 3);
            m &= ~(0xFFull << (tz & ~7u));
            if (mstr_eq_p(&items[idx], &key)) return idx;
        }
        i += 8u;
    }
#endif

#if MSTR_LITTLE_ENDIAN_
    {
        uint64_t splat = (uint64_t)kh * 0x0001000100010001ull;
        while (count - i >= 4u) {
            uint64_t w = swar_load64_((const char *)(hashes + i));
            uint64_t x = w ^ splat;
            uint64_t m = ((x & 0x7FFF7FFF7FFF7FFFull) + 0x7FFF7FFF7FFF7FFFull) | x;
            uint64_t eq = ~m & 0x8000800080008000ull;
            while (eq != 0u) {
                size_t idx = i + (size_t)(iter_ctz64_(eq) >> 4);
                eq &= eq - 1u;
                if (mstr_eq_p(&items[idx], &key)) return idx;
            }
            i += 4u;
        }
    }
#endif

    for (; i < count; i++) {
        if (hashes[i] == kh && mstr_eq_p(&items[i], &key)) return i;
    }
    return MSTR_NPOS;
}

enum {
    CSET_EMPTY_ = 0,
    CSET_ONE_ = 1,
    CSET_LUT1_ = 2,
    CSET_LUT2_ = 3,
    CSET_BMP_ = 4
};

typedef struct cset_plan_ {
    int mode;
    unsigned char ch1;
    uint8_t lut1[16];
    uint8_t lo_lut[16];
    uint8_t hi_lut[16];
    uint8_t bmp[32];
} cset_plan_;

static void cset_init_(cset_plan_ *plan, const unsigned char *cs, size_t cl)
{
    size_t i, distinct = 0u;
    unsigned char uniq[8];
    unsigned char last_ch = 0u;
    unsigned lo_seen = 0u;
    int lo_coll = 0;

    memset(plan->bmp, 0, sizeof plan->bmp);
    if (cl == 0u) {
        plan->mode = CSET_EMPTY_;
        return;
    }

    for (i = 0u; i < cl; i++) {
        unsigned char c = cs[i];
        uint8_t bit = (uint8_t)(1u << (c & 7u));
        if ((plan->bmp[c >> 3] & bit) == 0u) {
            unsigned ln = (unsigned)(c & 0x0Fu);
            plan->bmp[c >> 3] |= bit;
            if (distinct < 8u) uniq[distinct] = c;
            distinct++;
            last_ch = c;
            if (lo_seen & (1u << ln)) lo_coll = 1;
            lo_seen |= (1u << ln);
        }
    }

    if (distinct == 1u) {
        plan->mode = CSET_ONE_;
        plan->ch1 = last_ch;
        return;
    }
    if (!lo_coll) {
        unsigned k;
        plan->mode = CSET_LUT1_;
        for (k = 0u; k < 16u; k++) plan->lut1[k] = (uint8_t)(k ^ 0x01u);
        for (i = 0u; i < cl; i++) {
            unsigned char c = cs[i];
            plan->lut1[c & 0x0Fu] = c;
        }
        return;
    }
    if (distinct <= 8u) {
        plan->mode = CSET_LUT2_;
        memset(plan->lo_lut, 0, sizeof plan->lo_lut);
        memset(plan->hi_lut, 0, sizeof plan->hi_lut);
        for (i = 0u; i < distinct; i++) {
            unsigned char c = uniq[i];
            uint8_t bit = (uint8_t)(1u << i);
            plan->lo_lut[c & 0x0Fu] |= bit;
            plan->hi_lut[(c >> 4) & 0x0Fu] |= bit;
        }
        return;
    }
    plan->mode = CSET_BMP_;
}

static inline int cset_has_(const cset_plan_ *plan, unsigned char c)
{
    return (int)(((unsigned)plan->bmp[c >> 3] >> (c & 7u)) & 1u);
}

#if MSTR_UTF8_AVX2
static inline uint32_t cset_mask32_avx2_(const cset_plan_ *plan, const char *p,
                                         __m256i l1, __m256i l2, __m256i low_mask, __m256i zero)
{
    __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)p);
    if (plan->mode == CSET_LUT1_) {
        __m256i cand = _mm256_shuffle_epi8(l1, _mm256_and_si256(v, low_mask));
        return (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, cand));
    } else {
        __m256i lo = _mm256_shuffle_epi8(l1, _mm256_and_si256(v, low_mask));
        __m256i hi = _mm256_shuffle_epi8(l2, _mm256_and_si256(_mm256_srli_epi16(v, 4), low_mask));
        __m256i hit = _mm256_and_si256(lo, hi);
        return ~(uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(hit, zero));
    }
}
#elif MSTR_UTF8_SSSE3
static inline uint32_t cset_mask16_ssse3_(const cset_plan_ *plan, const char *p,
                                          __m128i l1, __m128i l2, __m128i low_mask, __m128i zero)
{
    __m128i v = _mm_loadu_si128((const __m128i *)(const void *)p);
    if (plan->mode == CSET_LUT1_) {
        __m128i cand = _mm_shuffle_epi8(l1, _mm_and_si128(v, low_mask));
        return (uint32_t)(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(v, cand));
    } else {
        __m128i lo = _mm_shuffle_epi8(l1, _mm_and_si128(v, low_mask));
        __m128i hi = _mm_shuffle_epi8(l2, _mm_and_si128(_mm_srli_epi16(v, 4), low_mask));
        __m128i hit = _mm_and_si128(lo, hi);
        return (~(uint32_t)(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(hit, zero))) & 0xFFFFu;
    }
}
#elif MSTR_UTF8_NEON
static inline uint32_t cset_mask16_neon_(const cset_plan_ *plan, const char *p,
                                         uint8x16_t l1, uint8x16_t l2, uint8x16_t low_mask, uint8x16_t bmask)
{
    uint8x16_t v = vld1q_u8((const uint8_t *)p);
    uint8x16_t eq, s0, s1, s2;
    if (plan->mode == CSET_LUT1_) {
        uint8x16_t cand = vqtbl1q_u8(l1, vandq_u8(v, low_mask));
        eq = vceqq_u8(v, cand);
    } else {
        uint8x16_t lo = vqtbl1q_u8(l1, vandq_u8(v, low_mask));
        uint8x16_t hi = vqtbl1q_u8(l2, vshrq_n_u8(v, 4));
        eq = vmvnq_u8(vceqzq_u8(vandq_u8(lo, hi)));
    }
    s0 = vpaddq_u8(vandq_u8(eq, bmask), vdupq_n_u8(0));
    s1 = vpaddq_u8(s0, s0);
    s2 = vpaddq_u8(s1, s1);
    return (uint32_t)vgetq_lane_u16(vreinterpretq_u16_u8(s2), 0);
}
#endif

static size_t find_any_scalar_(const char *p, size_t n, const cset_plan_ *plan)
{
    size_t i;
    for (i = 0u; i < n; i++) {
        if (cset_has_(plan, (unsigned char)p[i])) return i;
    }
    return MSTR_NPOS;
}

size_t mstr_find_any(mstr hay, mstr chars)
{
    size_t n = mstr_len_p_(&hay);
    size_t cl = mstr_len_p_(&chars);
    const char *p = mstr_ptr(&hay);
    const unsigned char *cs = (const unsigned char *)mstr_ptr(&chars);
    cset_plan_ plan;
    size_t i = 0u;

    if (cl == 0u || n == 0u) return MSTR_NPOS;
    cset_init_(&plan, cs, cl);
    if (plan.mode == CSET_ONE_) return simd_find_byte_(p, n, plan.ch1);

#if MSTR_UTF8_AVX2
    if (n >= MSTR_SIMD_MIN_LEN && (plan.mode == CSET_LUT1_ || plan.mode == CSET_LUT2_)) {
        uint8_t d1[32], d2[32];
        __m256i l1, l2, low_mask = _mm256_set1_epi8(0x0F), zero = _mm256_setzero_si256();
        const uint8_t *s1 = (plan.mode == CSET_LUT1_) ? plan.lut1 : plan.lo_lut;
        memcpy(d1, s1, 16u); memcpy(d1 + 16u, s1, 16u);
        memcpy(d2, plan.hi_lut, 16u); memcpy(d2 + 16u, plan.hi_lut, 16u);
        l1 = _mm256_loadu_si256((const __m256i *)(const void *)d1);
        l2 = _mm256_loadu_si256((const __m256i *)(const void *)d2);
        for (; i + 32u <= n; i += 32u) {
            uint32_t m = cset_mask32_avx2_(&plan, p + i, l1, l2, low_mask, zero);
            if (m != 0u) return i + (size_t)iter_tzcnt32_(m);
        }
    }
#elif MSTR_UTF8_SSSE3
    if (n >= MSTR_SIMD_MIN_LEN && (plan.mode == CSET_LUT1_ || plan.mode == CSET_LUT2_)) {
        const uint8_t *s1 = (plan.mode == CSET_LUT1_) ? plan.lut1 : plan.lo_lut;
        __m128i l1 = _mm_loadu_si128((const __m128i *)(const void *)s1);
        __m128i l2 = _mm_loadu_si128((const __m128i *)(const void *)plan.hi_lut);
        __m128i low_mask = _mm_set1_epi8(0x0F), zero = _mm_setzero_si128();
        for (; i + 16u <= n; i += 16u) {
            uint32_t m = cset_mask16_ssse3_(&plan, p + i, l1, l2, low_mask, zero);
            if (m != 0u) return i + (size_t)iter_tzcnt32_(m);
        }
    }
#elif MSTR_UTF8_NEON
    if (n >= MSTR_SIMD_MIN_LEN && (plan.mode == CSET_LUT1_ || plan.mode == CSET_LUT2_)) {
        static const uint8_t bit_mask_data[16] = {
            0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
            0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80
        };
        const uint8_t *s1 = (plan.mode == CSET_LUT1_) ? plan.lut1 : plan.lo_lut;
        uint8x16_t l1 = vld1q_u8(s1), l2 = vld1q_u8(plan.hi_lut);
        uint8x16_t low_mask = vdupq_n_u8(0x0Fu), bmask = vld1q_u8(bit_mask_data);
        for (; i + 16u <= n; i += 16u) {
            uint32_t m = cset_mask16_neon_(&plan, p + i, l1, l2, low_mask, bmask);
            if (m != 0u) return i + (size_t)iter_tzcnt32_(m);
        }
    }
#endif
    {
        size_t tail = find_any_scalar_(p + i, n - i, &plan);
        return (tail == MSTR_NPOS) ? MSTR_NPOS : i + tail;
    }
}

mstr mstr_trim_chars(mstr s, mstr chars)
{
    size_t n = mstr_len_p_(&s);
    size_t cl = mstr_len_p_(&chars);
    const char *p = mstr_ptr(&s);
    const unsigned char *cs = (const unsigned char *)mstr_ptr(&chars);
    cset_plan_ plan;
    size_t b = 0u, e = n;

    if (n == 0u || cl == 0u) return s;
    cset_init_(&plan, cs, cl);

    if (cset_has_(&plan, (unsigned char)p[0])) {
#if MSTR_UTF8_AVX2
        if (n >= MSTR_SIMD_MIN_LEN && (plan.mode == CSET_LUT1_ || plan.mode == CSET_LUT2_)) {
            uint8_t d1[32], d2[32];
            __m256i l1, l2, low_mask = _mm256_set1_epi8(0x0F), zero = _mm256_setzero_si256();
            const uint8_t *s1 = (plan.mode == CSET_LUT1_) ? plan.lut1 : plan.lo_lut;
            memcpy(d1, s1, 16u); memcpy(d1 + 16u, s1, 16u);
            memcpy(d2, plan.hi_lut, 16u); memcpy(d2 + 16u, plan.hi_lut, 16u);
            l1 = _mm256_loadu_si256((const __m256i *)(const void *)d1);
            l2 = _mm256_loadu_si256((const __m256i *)(const void *)d2);
            while (e - b >= 32u) {
                uint32_t m = cset_mask32_avx2_(&plan, p + b, l1, l2, low_mask, zero);
                uint32_t non = ~m;
                if (non != 0u) { b += (size_t)iter_tzcnt32_(non); break; }
                b += 32u;
            }
        }
#elif MSTR_UTF8_SSSE3
        if (n >= MSTR_SIMD_MIN_LEN && (plan.mode == CSET_LUT1_ || plan.mode == CSET_LUT2_)) {
            const uint8_t *s1 = (plan.mode == CSET_LUT1_) ? plan.lut1 : plan.lo_lut;
            __m128i l1 = _mm_loadu_si128((const __m128i *)(const void *)s1);
            __m128i l2 = _mm_loadu_si128((const __m128i *)(const void *)plan.hi_lut);
            __m128i low_mask = _mm_set1_epi8(0x0F), zero = _mm_setzero_si128();
            while (e - b >= 16u) {
                uint32_t m = cset_mask16_ssse3_(&plan, p + b, l1, l2, low_mask, zero);
                uint32_t non = (~m) & 0xFFFFu;
                if (non != 0u) { b += (size_t)iter_tzcnt32_(non); break; }
                b += 16u;
            }
        }
#elif MSTR_UTF8_NEON
        if (n >= MSTR_SIMD_MIN_LEN && (plan.mode == CSET_LUT1_ || plan.mode == CSET_LUT2_)) {
            static const uint8_t bit_mask_data[16] = {
                0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
                0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80
            };
            const uint8_t *s1 = (plan.mode == CSET_LUT1_) ? plan.lut1 : plan.lo_lut;
            uint8x16_t l1 = vld1q_u8(s1), l2 = vld1q_u8(plan.hi_lut);
            uint8x16_t low_mask = vdupq_n_u8(0x0Fu), bmask = vld1q_u8(bit_mask_data);
            while (e - b >= 16u) {
                uint32_t m = cset_mask16_neon_(&plan, p + b, l1, l2, low_mask, bmask);
                uint32_t non = (~m) & 0xFFFFu;
                if (non != 0u) { b += (size_t)iter_tzcnt32_(non); break; }
                b += 16u;
            }
        }
#endif
        while (b < e && cset_has_(&plan, (unsigned char)p[b])) b++;
    }

    if (e > b && cset_has_(&plan, (unsigned char)p[e - 1u])) {
#if MSTR_UTF8_AVX2
        if (e - b >= 32u && (plan.mode == CSET_LUT1_ || plan.mode == CSET_LUT2_)) {
            uint8_t d1[32], d2[32];
            __m256i l1, l2, low_mask = _mm256_set1_epi8(0x0F), zero = _mm256_setzero_si256();
            const uint8_t *s1 = (plan.mode == CSET_LUT1_) ? plan.lut1 : plan.lo_lut;
            memcpy(d1, s1, 16u); memcpy(d1 + 16u, s1, 16u);
            memcpy(d2, plan.hi_lut, 16u); memcpy(d2 + 16u, plan.hi_lut, 16u);
            l1 = _mm256_loadu_si256((const __m256i *)(const void *)d1);
            l2 = _mm256_loadu_si256((const __m256i *)(const void *)d2);
            while (e - b >= 32u) {
                uint32_t m = cset_mask32_avx2_(&plan, p + e - 32u, l1, l2, low_mask, zero);
                uint32_t non = ~m;
                if (non != 0u) { e -= (size_t)iter_clz32_(non); break; }
                e -= 32u;
            }
        }
#elif MSTR_UTF8_SSSE3
        if (e - b >= 16u && (plan.mode == CSET_LUT1_ || plan.mode == CSET_LUT2_)) {
            const uint8_t *s1 = (plan.mode == CSET_LUT1_) ? plan.lut1 : plan.lo_lut;
            __m128i l1 = _mm_loadu_si128((const __m128i *)(const void *)s1);
            __m128i l2 = _mm_loadu_si128((const __m128i *)(const void *)plan.hi_lut);
            __m128i low_mask = _mm_set1_epi8(0x0F), zero = _mm_setzero_si128();
            while (e - b >= 16u) {
                uint32_t m = cset_mask16_ssse3_(&plan, p + e - 16u, l1, l2, low_mask, zero);
                uint32_t non = (~m) & 0xFFFFu;
                if (non != 0u) { e -= (size_t)(iter_clz32_(non) - 16u); break; }
                e -= 16u;
            }
        }
#elif MSTR_UTF8_NEON
        if (e - b >= 16u && (plan.mode == CSET_LUT1_ || plan.mode == CSET_LUT2_)) {
            static const uint8_t bit_mask_data[16] = {
                0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
                0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80
            };
            const uint8_t *s1 = (plan.mode == CSET_LUT1_) ? plan.lut1 : plan.lo_lut;
            uint8x16_t l1 = vld1q_u8(s1), l2 = vld1q_u8(plan.hi_lut);
            uint8x16_t low_mask = vdupq_n_u8(0x0Fu), bmask = vld1q_u8(bit_mask_data);
            while (e - b >= 16u) {
                uint32_t m = cset_mask16_neon_(&plan, p + e - 16u, l1, l2, low_mask, bmask);
                uint32_t non = (~m) & 0xFFFFu;
                if (non != 0u) { e -= (size_t)(iter_clz32_(non) - 16u); break; }
                e -= 16u;
            }
        }
#endif
        while (e > b && cset_has_(&plan, (unsigned char)p[e - 1u])) e--;
    }

    return mstr_sub_(&s, b, e - b);
}

mstr *mstr_split_any(mstr s, mstr delims, size_t *count)
{
    size_t n = mstr_len_p_(&s);
    size_t dl = mstr_len_p_(&delims);
    const char *p = iter_raw_ptr_(&s);
    const unsigned char *ds = (const unsigned char *)iter_raw_ptr_(&delims);
    cset_plan_ plan;
    size_t stack_offs[SPLIT_STACK_CAP];
    size_t *offs = stack_offs;
    size_t cap = SPLIT_STACK_CAP, k = 0u, ntok, i, start, scan = 0u;
    mstr *out;

    if (dl == 0u) {
        out = (mstr *)mstr_scope_alloc(sizeof(mstr));
        iter_set_tok_(&out[0], &s, p, 0u, n);
        if (count) *count = 1u;
        return out;
    }

    cset_init_(&plan, ds, dl);
    if (plan.mode == CSET_ONE_) {
        if (n >= MSTR_SIMD_MIN_LEN) {
            while (n - scan >= 64u) {
                uint64_t m = iter_mask64_(p + scan, plan.ch1);
                while (m != 0u) {
                    unsigned tz = iter_ctz64_(m);
                    m &= m - 1u;
                    if (k == cap) offs = split_grow_(offs, &cap, stack_offs);
                    offs[k++] = scan + tz;
                }
                scan += 64u;
            }
        }
        for (; scan < n; scan++) {
            if ((unsigned char)p[scan] == plan.ch1) {
                if (k == cap) offs = split_grow_(offs, &cap, stack_offs);
                offs[k++] = scan;
            }
        }
    } else {
#if MSTR_UTF8_AVX2
        if (n >= MSTR_SIMD_MIN_LEN && (plan.mode == CSET_LUT1_ || plan.mode == CSET_LUT2_)) {
            uint8_t d1[32], d2[32];
            __m256i l1, l2, low_mask = _mm256_set1_epi8(0x0F), zero = _mm256_setzero_si256();
            const uint8_t *s1 = (plan.mode == CSET_LUT1_) ? plan.lut1 : plan.lo_lut;
            memcpy(d1, s1, 16u); memcpy(d1 + 16u, s1, 16u);
            memcpy(d2, plan.hi_lut, 16u); memcpy(d2 + 16u, plan.hi_lut, 16u);
            l1 = _mm256_loadu_si256((const __m256i *)(const void *)d1);
            l2 = _mm256_loadu_si256((const __m256i *)(const void *)d2);
            while (n - scan >= 32u) {
                uint32_t m = cset_mask32_avx2_(&plan, p + scan, l1, l2, low_mask, zero);
                while (m != 0u) {
                    unsigned tz = iter_tzcnt32_(m);
                    m &= m - 1u;
                    if (k == cap) offs = split_grow_(offs, &cap, stack_offs);
                    offs[k++] = scan + tz;
                }
                scan += 32u;
            }
        }
#elif MSTR_UTF8_SSSE3
        if (n >= MSTR_SIMD_MIN_LEN && (plan.mode == CSET_LUT1_ || plan.mode == CSET_LUT2_)) {
            const uint8_t *s1 = (plan.mode == CSET_LUT1_) ? plan.lut1 : plan.lo_lut;
            __m128i l1 = _mm_loadu_si128((const __m128i *)(const void *)s1);
            __m128i l2 = _mm_loadu_si128((const __m128i *)(const void *)plan.hi_lut);
            __m128i low_mask = _mm_set1_epi8(0x0F), zero = _mm_setzero_si128();
            while (n - scan >= 16u) {
                uint32_t m = cset_mask16_ssse3_(&plan, p + scan, l1, l2, low_mask, zero);
                while (m != 0u) {
                    unsigned tz = iter_tzcnt32_(m);
                    m &= m - 1u;
                    if (k == cap) offs = split_grow_(offs, &cap, stack_offs);
                    offs[k++] = scan + tz;
                }
                scan += 16u;
            }
        }
#elif MSTR_UTF8_NEON
        if (n >= MSTR_SIMD_MIN_LEN && (plan.mode == CSET_LUT1_ || plan.mode == CSET_LUT2_)) {
            static const uint8_t bit_mask_data[16] = {
                0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
                0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80
            };
            const uint8_t *s1 = (plan.mode == CSET_LUT1_) ? plan.lut1 : plan.lo_lut;
            uint8x16_t l1 = vld1q_u8(s1), l2 = vld1q_u8(plan.hi_lut);
            uint8x16_t low_mask = vdupq_n_u8(0x0Fu), bmask = vld1q_u8(bit_mask_data);
            while (n - scan >= 16u) {
                uint32_t m = cset_mask16_neon_(&plan, p + scan, l1, l2, low_mask, bmask);
                while (m != 0u) {
                    unsigned tz = iter_tzcnt32_(m);
                    m &= m - 1u;
                    if (k == cap) offs = split_grow_(offs, &cap, stack_offs);
                    offs[k++] = scan + tz;
                }
                scan += 16u;
            }
        }
#endif
        for (; scan < n; scan++) {
            if (cset_has_(&plan, (unsigned char)p[scan])) {
                if (k == cap) offs = split_grow_(offs, &cap, stack_offs);
                offs[k++] = scan;
            }
        }
    }

    ntok = add_(k, 1u);
    out = (mstr *)mstr_scope_alloc(mul_(ntok, sizeof(mstr)));
    start = 0u;
    for (i = 0u; i < k; i++) {
        size_t end = offs[i];
        iter_set_tok_(&out[i], &s, p, start, end - start);
        start = end + 1u;
    }
    iter_set_tok_(&out[k], &s, p, start, n - start);

    if (offs != stack_offs) mm_free(offs);
    if (count) *count = ntok;
    return out;
}

static inline uint64_t odd_backslash_mask64_(uint64_t bs, uint64_t *prev_escaped)
{
    uint64_t bs_eff = bs & ~*prev_escaped;
    uint64_t starts = bs_eff & ~(bs_eff << 1u);
    uint64_t even_carries = bs_eff + (starts & UINT64_C(0x5555555555555555));
    uint64_t odd_carries = bs_eff + (starts & UINT64_C(0xAAAAAAAAAAAAAAAA));
    uint64_t even_escaped = (even_carries ^ bs_eff) & UINT64_C(0xAAAAAAAAAAAAAAAA);
    uint64_t odd_escaped = (odd_carries ^ bs_eff) & UINT64_C(0x5555555555555555);
    uint64_t escaped = even_escaped | odd_escaped | *prev_escaped;
    *prev_escaped = (uint64_t)(odd_carries < bs_eff);
    return escaped;
}

static inline uint64_t prefix_xor64_swar_(uint64_t x)
{
    x ^= x << 1u;
    x ^= x << 2u;
    x ^= x << 4u;
    x ^= x << 8u;
    x ^= x << 16u;
    x ^= x << 32u;
    return x;
}

static inline uint64_t prefix_xor64_(uint64_t x)
{
#if !defined(MSTR_NO_SIMD) && defined(__PCLMUL__) && (defined(__SSE2__) || defined(__AVX2__))
    __m128i vx = _mm_cvtsi64_si128((long long)x);
    __m128i all1 = _mm_set1_epi8(-1);
    return (uint64_t)_mm_cvtsi128_si64(_mm_clmulepi64_si128(vx, all1, 0));
#elif !defined(MSTR_NO_SIMD) && defined(__ARM_FEATURE_CRYPTO) && (defined(__aarch64__) || defined(_M_ARM64))
    return (uint64_t)vmull_p64((poly64_t)x, ~(poly64_t)0);
#else
    return prefix_xor64_swar_(x);
#endif
}

static uint64_t quoted_block_delims64_(const char *p, unsigned char delim, unsigned char quote,
                                       unsigned char escape, uint64_t *in_quote, uint64_t *prev_escaped)
{
    uint64_t dm = iter_mask64_(p, delim);
    uint64_t qm = (quote != 0u) ? iter_mask64_(p, quote) : 0u;
    uint64_t in_q;
    if (quote != 0u && escape != 0u && escape != quote) {
        uint64_t bs = iter_mask64_(p, escape);
        uint64_t esc = odd_backslash_mask64_(bs, prev_escaped);
        qm &= ~esc;
    }
    in_q = prefix_xor64_(qm) ^ *in_quote;
    *in_quote = ((in_q >> 63u) != 0u) ? ~UINT64_C(0) : 0u;
    return dm & ~in_q;
}

int mstr_csv_next_(mstr *tok, mstr *it)
{
    size_t pos, n, scan;
    uint64_t mask, in_quote;
    const char *p;

    if (it[2].b[0]) return 0;
    if (!it[2].b[1]) {
        MSTR_VALIDATE_(&it[0]);
        it[2].b[1] = 1;
        pos = 0u;
        mask = 0u;
        memcpy(it[2].b + 8, &pos, sizeof pos);
        memcpy(it[2].b + 16, &mask, sizeof mask);
    } else {
        memcpy(&pos, it[2].b + 8, sizeof pos);
        memcpy(&mask, it[2].b + 16, sizeof mask);
    }

    p = iter_raw_ptr_(&it[0]);
    n = iter_raw_len_(&it[0]);

    if (mask != 0u) {
        size_t block_base = pos - (size_t)it[2].b[4];
        unsigned tz = iter_ctz64_(mask);
        size_t hit = block_base + tz;
        size_t next_pos = hit + 1u;
        mask &= mask - 1u;
        iter_set_tok_(tok, &it[0], p, pos, hit - pos);
        it[2].b[4] = (unsigned char)(tz + 1u);
        memcpy(it[2].b + 8, &next_pos, sizeof next_pos);
        memcpy(it[2].b + 16, &mask, sizeof mask);
        return 1;
    }

    if (pos >= n) {
        it[2].b[0] = 1;
        if (it[2].b[3]) {
            it[2].b[3] = 0;
            *tok = mstr_empty();
            return 1;
        }
        if (n == 0u && !it[2].b[5]) {
            it[2].b[5] = 1;
            *tok = mstr_empty();
            return 1;
        }
        return 0;
    }

    in_quote = it[2].b[2] ? ~UINT64_C(0) : 0u;
    scan = pos;
    if (n >= MSTR_SIMD_MIN_LEN) {
        while (n - scan >= 64u) {
            uint64_t prev_esc = 0u;
            uint64_t m = quoted_block_delims64_(p + scan, (unsigned char)',', (unsigned char)'"',
                                                (unsigned char)'"', &in_quote, &prev_esc);
            if (m != 0u) {
                unsigned tz = iter_ctz64_(m);
                size_t hit = scan + tz;
                size_t next_pos = hit + 1u;
                m &= m - 1u;
                iter_set_tok_(tok, &it[0], p, pos, hit - pos);
                it[2].b[2] = (unsigned char)(in_quote != 0u);
                it[2].b[3] = (unsigned char)(next_pos == n);
                it[2].b[4] = (unsigned char)(tz + 1u);
                memcpy(it[2].b + 8, &next_pos, sizeof next_pos);
                memcpy(it[2].b + 16, &m, sizeof m);
                return 1;
            }
            scan += 64u;
        }
    }
    for (; scan < n; scan++) {
        unsigned char c = (unsigned char)p[scan];
        if (c == (unsigned char)'"') {
            in_quote = ~in_quote;
        } else if (c == (unsigned char)',' && in_quote == 0u) {
            size_t next_pos = scan + 1u;
            iter_set_tok_(tok, &it[0], p, pos, scan - pos);
            it[2].b[2] = 0u;
            it[2].b[3] = (unsigned char)(next_pos == n);
            it[2].b[4] = 0u;
            memcpy(it[2].b + 8, &next_pos, sizeof next_pos);
            mask = 0u;
            memcpy(it[2].b + 16, &mask, sizeof mask);
            return 1;
        }
    }
    it[2].b[0] = 1;
    it[2].b[2] = (unsigned char)(in_quote != 0u);
    iter_set_tok_(tok, &it[0], p, pos, n - pos);
    return 1;
}

mstr *mstr_split_quoted(mstr s, char delim, char quote, char escape, size_t *count)
{
    size_t n = mstr_len_p_(&s);
    const char *p = iter_raw_ptr_(&s);
    size_t stack_offs[SPLIT_STACK_CAP];
    size_t *offs = stack_offs;
    size_t cap = SPLIT_STACK_CAP, k = 0u, ntok, i, start, scan = 0u;
    uint64_t in_quote = 0u, prev_esc = 0u;
    unsigned char dch = (unsigned char)delim;
    unsigned char qch = (unsigned char)quote;
    unsigned char ech = (unsigned char)escape;
    mstr *out;

    if (n >= MSTR_SIMD_MIN_LEN) {
        while (n - scan >= 64u) {
            uint64_t m = quoted_block_delims64_(p + scan, dch, qch, ech, &in_quote, &prev_esc);
            while (m != 0u) {
                unsigned tz = iter_ctz64_(m);
                m &= m - 1u;
                if (k == cap) offs = split_grow_(offs, &cap, stack_offs);
                offs[k++] = scan + tz;
            }
            scan += 64u;
        }
    }
    for (; scan < n; scan++) {
        unsigned char c = (unsigned char)p[scan];
        if (qch != 0u && ech != 0u && ech != qch) {
            if (prev_esc) {
                prev_esc = 0u;
                continue;
            }
            if (c == ech) {
                prev_esc = 1u;
                continue;
            }
        }
        if (qch != 0u && c == qch) {
            in_quote = ~in_quote;
        } else if (c == dch && in_quote == 0u) {
            if (k == cap) offs = split_grow_(offs, &cap, stack_offs);
            offs[k++] = scan;
        }
    }

    ntok = add_(k, 1u);
    out = (mstr *)mstr_scope_alloc(mul_(ntok, sizeof(mstr)));
    start = 0u;
    for (i = 0u; i < k; i++) {
        size_t end = offs[i];
        iter_set_tok_(&out[i], &s, p, start, end - start);
        start = end + 1u;
    }
    iter_set_tok_(&out[k], &s, p, start, n - start);

    if (offs != stack_offs) mm_free(offs);
    if (count) *count = ntok;
    return out;
}

mstr mstr_unescape(mstr field, char quote, char escape)
{
    size_t n = mstr_len_p_(&field);
    const char *p = mstr_ptr(&field);
    size_t b = 0u, e = n, out_len = 0u, i;
    int has_esc = 0;
    unsigned char qch = (unsigned char)quote;
    unsigned char ech = (unsigned char)escape;
    mstr out;
    char *d;

    if (qch != 0u && n >= 2u && (unsigned char)p[0] == qch && (unsigned char)p[n - 1u] == qch) {
        b = 1u;
        e = n - 1u;
    }

    if (ech != 0u) {
        if (ech == qch && qch != 0u) {
            for (i = b; i < e; i++) {
                if ((unsigned char)p[i] == qch && i + 1u < e && (unsigned char)p[i + 1u] == qch) {
                    has_esc = 1;
                    i++;
                }
                out_len++;
            }
        } else {
            for (i = b; i < e; i++) {
                if ((unsigned char)p[i] == ech && i + 1u < e) {
                    has_esc = 1;
                    i++;
                }
                out_len++;
            }
        }
    } else {
        out_len = e - b;
    }

    if (!has_esc) return mstr_sub_(&field, b, e - b);
    if (out_len == 0u) return mstr_empty();

    d = new_(out_len, &out);
    if (ech == qch && qch != 0u) {
        for (i = b; i < e; i++) {
            if ((unsigned char)p[i] == qch && i + 1u < e && (unsigned char)p[i + 1u] == qch) {
                *d++ = (char)qch;
                i++;
            } else {
                *d++ = p[i];
            }
        }
    } else {
        for (i = b; i < e; i++) {
            if ((unsigned char)p[i] == ech && i + 1u < e) {
                char nxt = p[++i];
                if (ech == (unsigned char)'\\') {
                    if (nxt == 'n') nxt = '\n';
                    else if (nxt == 'r') nxt = '\r';
                    else if (nxt == 't') nxt = '\t';
                }
                *d++ = nxt;
            } else {
                *d++ = p[i];
            }
        }
    }
    return out;
}

/* Ownership: boxes */

mstr_box mstr_own(mstr s)
{
    size_t n = mstr_len(s);
    mstr_box b;
    memset(&b, 0, sizeof b);
    b.len = n;
    if (n <= MSTR_SSO_MAX) {
        b.small_ = mstr_sub_(&s, 0, n);
        b.kind = BOX_SMALL;
    } else {
        char *raw = (char *)mm_alloc(add_(BOX_HDR + 1u, n));
        bhdr h;
        h.magic = BOX_MAGIC_LIVE;
        h.key = next_box_key(ts_get());
        h.len = n;
        h.fp = 0u;
        memcpy(raw, &h, sizeof h);
        b.ptr = raw + BOX_HDR;
        memcpy(b.ptr, mstr_ptr(&s), n);
        b.ptr[n] = '\0';
        b.kind = BOX_HEAP;
    }
    return b;
}

mstr mstr_unbox(const mstr_box *b)
{
#if defined(MSTR_CHECKED) || defined(MSTR_RELEASE_CHECKS)
    if (!b) mstr_fail_(0, 0, "mstr_unbox: null pointer");
#endif
    switch (b->kind) {
    case BOX_EMPTY:
#ifdef MSTR_CHECKED
        if (b->ptr != 0 || b->len != 0)
            mstr_fail_(0, 0, "mstr_unbox: corrupted empty box metadata");
#endif
        return mstr_empty();
    case BOX_SMALL:
#ifdef MSTR_CHECKED
        mstr_check_(&b->small_);
        if (mstr_state(&b->small_) != MSTR_SSO || b->len != mstr_sso_len_(&b->small_) || b->ptr != 0)
            mstr_fail_(0, 0, "mstr_unbox: corrupted small box metadata");
#endif
        return b->small_;
    case BOX_HEAP: {
        bhdr h;
#ifdef MSTR_CHECKED
        if (!b->ptr || b->len <= MSTR_SSO_MAX)
            mstr_fail_(0, 0, "mstr_unbox: corrupted heap box metadata");
#endif
        memcpy(&h, b->ptr - BOX_HDR, sizeof h);
#ifdef MSTR_CHECKED
        if (h.magic != BOX_MAGIC_LIVE || h.key == 0)
            mstr_fail_(0, 0, "mstr_unbox: the box was already freed");
        if (h.len != b->len)
            mstr_fail_(0, 0, "mstr_unbox: corrupted heap box length");
#endif
        return mstr_make_box_view_(b->ptr, b->len, h.key, 0);
    }
    case BOX_FREED:
#if defined(MSTR_CHECKED) || defined(MSTR_RELEASE_CHECKS)
        mstr_fail_(0, 0, "mstr_unbox: the box was already freed");
#endif
        return mstr_empty();
    default:
#if defined(MSTR_CHECKED) || defined(MSTR_RELEASE_CHECKS)
        mstr_fail_(0, 0, "mstr_unbox: invalid or uninitialized box");
#endif
        return mstr_empty();
    }
}

void mstr_box_free(mstr_box *b)
{
#if defined(MSTR_CHECKED) || defined(MSTR_RELEASE_CHECKS)
    if (!b) mstr_fail_(0, 0, "mstr_box_free: null pointer");
    if (b->kind > BOX_FREED) mstr_fail_(0, 0, "mstr_box_free: invalid or uninitialized box");
#endif
#ifdef MSTR_CHECKED
    if (b->kind == BOX_HEAP && (!b->ptr || b->len <= MSTR_SSO_MAX))
        mstr_fail_(0, 0, "mstr_box_free: corrupted heap box metadata");
#endif
    if (b->kind == BOX_HEAP) {
        char *raw = b->ptr - BOX_HDR;
#ifdef MSTR_CHECKED
        {
            tstate *t = ts_get();
            bhdr h;
            void **slot;
            memcpy(&h, raw, sizeof h);
            if (h.magic != BOX_MAGIC_LIVE || h.key == 0)
                mstr_fail_(0, 0, "mstr_box_free: double free (this buffer was already freed through another copy of the box)");
            h.magic = BOX_MAGIC_DEAD;
            h.key = 0;
            memcpy(raw, &h, sizeof h);
            memset(b->ptr, 0xDD, b->len + 1u); /* stale views now read poison */
            slot = &t->quar[t->qpos++ % QUAR_SIZE];
            if (*slot) mm_free(*slot);
            *slot = raw; /* really freed only after 64 more frees */
        }
#else
        mm_free(raw);
#endif
    }
    if (b->kind != BOX_EMPTY) b->kind = BOX_FREED;
    b->ptr = 0;
    b->len = 0;
    b->small_ = mstr_empty();
}

/* Sharing across threads */

#define SHARE_HDR 24u
struct mstr_shared {
    mstr_au64 refs;
    uint64_t len;
    mstr_au64 fp; /* 0 = uncomputed; lazily initialized with relaxed atomics */
};
typedef char share_hdr_fits_[(sizeof(struct mstr_shared) <= SHARE_HDR) ? 1 : -1];

static const char *share_data(const mstr_shared *sh) { return (const char *)sh + SHARE_HDR; }

mstr_shared *mstr_share(mstr s)
{
    size_t n = mstr_len(s);
    mstr_shared *sh = (mstr_shared *)mm_alloc(add_(SHARE_HDR + 1u, n));
    char *d = (char *)sh + SHARE_HDR;
    a_store(&sh->refs, 1u);
    sh->len = n;
    a_store(&sh->fp, 0u);
    if (n) memcpy(d, mstr_ptr(&s), n);
    d[n] = '\0';
    return sh;
}

mstr_shared *mstr_share_retain(mstr_shared *sh)
{
    if (a_add(&sh->refs, 1u) == 0) mstr_fail_(0, 0, "mstr_share_retain: the share was already released");
    return sh;
}

void mstr_share_release(mstr_shared *sh)
{
    uint64_t prev = a_sub_acqrel(&sh->refs, 1u);
    if (prev == 0) mstr_fail_(0, 0, "mstr_share_release: refcount underflow (released more often than retained)");
    if (prev == 1u) mm_free(sh);
}

mstr mstr_share_get(const mstr_shared *sh)
{
    size_t n = (size_t)sh->len;
    if (n <= MSTR_SSO_MAX) return mstr_make_sso_(share_data(sh), n);
    return mstr_make_long_(MSTR_VIEW, share_data(sh), n, 0, 0);
}

int mstr_box_contains(const mstr_box *b, mstr needle)
{
    size_t nl;
#if defined(MSTR_CHECKED) || defined(MSTR_RELEASE_CHECKS)
    if (!b) mstr_fail_(0, 0, "mstr_box_contains: null pointer");
#endif
    MSTR_VALIDATE_BOUNDARY_(&needle);
    nl = mstr_len(needle);
    switch (b->kind) {
    case BOX_EMPTY:
#ifdef MSTR_CHECKED
        if (b->ptr != 0 || b->len != 0)
            mstr_fail_(0, 0, "mstr_box_contains: corrupted empty box metadata");
#endif
        return nl == 0u;
    case BOX_SMALL:
#ifdef MSTR_CHECKED
        mstr_check_(&b->small_);
        if (mstr_state(&b->small_) != MSTR_SSO || b->len != mstr_sso_len_(&b->small_) || b->ptr != 0)
            mstr_fail_(0, 0, "mstr_box_contains: corrupted small box metadata");
#endif
        return mstr_contains(b->small_, needle);
    case BOX_HEAP: {
        bhdr h;
        uint64_t ndl_fp;
#ifdef MSTR_CHECKED
        if (!b->ptr || b->len <= MSTR_SSO_MAX)
            mstr_fail_(0, 0, "mstr_box_contains: corrupted heap box metadata");
#endif
        memcpy(&h, b->ptr - BOX_HDR, sizeof h);
#ifdef MSTR_CHECKED
        if (h.magic != BOX_MAGIC_LIVE || h.key == 0)
            mstr_fail_(0, 0, "mstr_box_contains: the box was already freed");
        if (h.len != b->len)
            mstr_fail_(0, 0, "mstr_box_contains: corrupted heap box length");
#endif
        if (nl == 0u) return 1;
        if (nl > b->len) return 0;
        if (h.fp == 0u) {
            h.fp = fp64_bytes_((const unsigned char *)b->ptr, b->len);
            memcpy(b->ptr - BOX_HDR + offsetof(bhdr, fp), &h.fp, sizeof h.fp);
        }
        ndl_fp = mstr_fp64_p(&needle);
        if (!mstr_fp64_may_contain(h.fp, ndl_fp)) return 0;
        return raw_find(b->ptr, b->len, mstr_ptr(&needle), nl) != MSTR_NPOS;
    }
    case BOX_FREED:
#if defined(MSTR_CHECKED) || defined(MSTR_RELEASE_CHECKS)
        mstr_fail_(0, 0, "mstr_box_contains: the box was already freed");
#endif
        return 0;
    default:
#if defined(MSTR_CHECKED) || defined(MSTR_RELEASE_CHECKS)
        mstr_fail_(0, 0, "mstr_box_contains: invalid or uninitialized box");
#endif
        return 0;
    }
}

int mstr_shared_contains(const mstr_shared *sh, mstr needle)
{
    size_t n, nl;
    uint64_t hay_fp, ndl_fp;
#ifdef MSTR_CHECKED
    if (!sh) mstr_fail_(0, 0, "mstr_shared_contains: null pointer");
#endif
    MSTR_VALIDATE_(&needle);
    n = (size_t)sh->len;
    nl = mstr_len(needle);
    if (nl == 0u) return 1;
    if (nl > n) return 0;
    hay_fp = a_load((mstr_au64 *)&sh->fp);
    if (hay_fp == 0u) {
        hay_fp = fp64_bytes_((const unsigned char *)share_data(sh), n);
        a_store((mstr_au64 *)&sh->fp, hay_fp);
    }
    ndl_fp = mstr_fp64_p(&needle);
    if (!mstr_fp64_may_contain(hay_fp, ndl_fp)) return 0;
    return raw_find(share_data(sh), n, mstr_ptr(&needle), nl) != MSTR_NPOS;
}

uint64_t mstr_box_fp_raw_(const mstr_box *b)
{
    bhdr h;
    if (!b || b->kind != BOX_HEAP || !b->ptr) return 0u;
    memcpy(&h, b->ptr - BOX_HDR, sizeof h);
    return h.fp;
}

uint64_t mstr_shared_fp_raw_(const mstr_shared *sh)
{
    if (!sh) return 0u;
    return a_load((mstr_au64 *)&sh->fp);
}

size_t mstr_share_refs_(const mstr_shared *sh) { return (size_t)a_load((mstr_au64 *)&sh->refs); }

/* UTF-8 layer */

#define U8_REPL 0xFFFDu

uint32_t mstr_u8_decode(const char *p, size_t n, size_t *adv, int *ok)
{
    unsigned char c = (unsigned char)p[0], lo = 0x80, hi = 0xBF;
    uint32_t cp;
    size_t need, i, k;
    if (ok) *ok = 1;
    if (c < 0x80) { *adv = 1; return c; }
    if (c >= 0xC2 && c <= 0xDF) { need = 1; cp = c & 0x1Fu; }
    else if (c >= 0xE0 && c <= 0xEF) {
        need = 2; cp = c & 0x0Fu;
        if (c == 0xE0) lo = 0xA0;       /* no overlongs */
        else if (c == 0xED) hi = 0x9F;  /* no surrogates */
    } else if (c >= 0xF0 && c <= 0xF4) {
        need = 3; cp = c & 0x07u;
        if (c == 0xF0) lo = 0x90;       /* no overlongs */
        else if (c == 0xF4) hi = 0x8F;  /* <= U+10FFFF */
    } else { /* 80..C1, F5..FF can never start a sequence */
        *adv = 1;
        if (ok) *ok = 0;
        return U8_REPL;
    }
    i = 1;
    for (k = 0; k < need; k++) {
        unsigned char b;
        if (i >= n) goto bad; /* truncated */
        b = (unsigned char)p[i];
        if (b < lo || b > hi) goto bad;
        cp = (cp << 6) | (b & 0x3Fu);
        i++;
        lo = 0x80; hi = 0xBF;
    }
    *adv = i;
    return cp;
bad:
    *adv = i; /* the maximal well-formed prefix, at least the lead byte */
    if (ok) *ok = 0;
    return U8_REPL;
}

static int u8_valid_scalar_at_(const char *p, size_t n, size_t base, size_t *out_err)
{
    size_t i = 0, adv;
    int ok;
    while (i < n) {
        (void)mstr_u8_decode(p + i, n - i, &adv, &ok);
        if (!ok) {
            if (out_err) *out_err = base + i;
            return 0;
        }
        i += adv;
    }
    return 1;
}

#ifdef MSTR_TEST_SIMD
/* Preserved scalar UTF-8 validator (correctness reference). */
static int mstr_u8_valid_scalar_(const char *p, size_t n)
{
    return u8_valid_scalar_at_(p, n, 0u, 0);
}
#endif

/* Short-input ASCII SWAR check using two 64-bit memcpy loads.
 * Falls back to u8_valid_scalar_at_ if any non-ASCII byte is encountered. */
static int u8_valid_short_swar_at_(const char *p, size_t n, size_t base, size_t *out_err)
{
    size_t i = 0;
    while (n - i >= 16u) {
        uint64_t lo = swar_load64_(p + i);
        uint64_t hi = swar_load64_(p + i + 8u);
        if (((lo | hi) & 0x8080808080808080ull) != 0) {
            return u8_valid_scalar_at_(p + i, n - i, base + i, out_err);
        }
        i += 16u;
    }
    if (n - i >= 8u) {
        if ((swar_load64_(p + i) & 0x8080808080808080ull) != 0) {
            return u8_valid_scalar_at_(p + i, n - i, base + i, out_err);
        }
        i += 8u;
    }
    for (; i < n; i++) {
        if ((unsigned char)p[i] >= 0x80u) {
            return u8_valid_scalar_at_(p + i, n - i, base + i, out_err);
        }
    }
    return 1;
}

#ifdef MSTR_TEST_SIMD
static int mstr_u8_valid_short_swar_(const char *p, size_t n)
{
    return u8_valid_short_swar_at_(p, n, 0u, 0);
}
#endif

#if MSTR_UTF8_AVX2 || MSTR_UTF8_SSSE3 || MSTR_UTF8_NEON
static inline size_t u8_align_cp_start_(const char *p, size_t i)
{
    size_t start = (i >= 4u) ? (i - 4u) : 0u;
    while (start > 0u && ((unsigned char)p[start] & 0xC0u) == 0x80u) start--;
    return start;
}

static inline int u8_prev_incomplete_(const char *p, size_t i)
{
    if (i == 0) return 0;
    if ((unsigned char)p[i - 1u] >= 0xC0u) return 1;
    if (i >= 2u && (unsigned char)p[i - 2u] >= 0xE0u) return 1;
    if (i >= 3u && (unsigned char)p[i - 3u] >= 0xF0u) return 1;
    return 0;
}

/* Keiser & Lemire ("Validating UTF-8 in Less Than One Instruction Per Byte")
 * nibble-lookup error bit encoding. */
#define U8_TOO_SHORT_  0x01u /* lead byte followed by non-continuation */
#define U8_TOO_LONG_   0x02u /* ASCII byte followed by continuation */
#define U8_OVERLONG_3_ 0x04u /* E0 followed by 80..9F */
#define U8_SURROGATE_  0x08u /* ED followed by A0..BF */
#define U8_OVERLONG_2_ 0x10u /* C0..C1 followed by 80..BF */
#define U8_TOO_LARGE_  0x20u /* F4 followed by 90..BF, or F5..FF followed by 80..BF */
#define U8_OVERLONG_4_ 0x40u /* F0 followed by 80..8F, or F5..FF followed by 80..BF */
#define U8_TWO_CONTS_  0x80u /* continuation followed by continuation */

static const uint8_t u8_b1_high_[16] = {
    U8_TOO_LONG_, U8_TOO_LONG_, U8_TOO_LONG_, U8_TOO_LONG_,
    U8_TOO_LONG_, U8_TOO_LONG_, U8_TOO_LONG_, U8_TOO_LONG_,
    U8_TWO_CONTS_, U8_TWO_CONTS_, U8_TWO_CONTS_, U8_TWO_CONTS_,
    U8_TOO_SHORT_ | U8_OVERLONG_2_,
    U8_TOO_SHORT_,
    U8_TOO_SHORT_ | U8_OVERLONG_3_ | U8_SURROGATE_,
    U8_TOO_SHORT_ | U8_TOO_LARGE_ | U8_OVERLONG_4_
};

static const uint8_t u8_b1_low_[16] = {
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_OVERLONG_4_ | U8_OVERLONG_3_ | U8_OVERLONG_2_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_OVERLONG_2_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_TOO_LARGE_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_TOO_LARGE_ | U8_OVERLONG_4_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_TOO_LARGE_ | U8_OVERLONG_4_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_TOO_LARGE_ | U8_OVERLONG_4_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_TOO_LARGE_ | U8_OVERLONG_4_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_TOO_LARGE_ | U8_OVERLONG_4_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_TOO_LARGE_ | U8_OVERLONG_4_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_TOO_LARGE_ | U8_OVERLONG_4_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_TOO_LARGE_ | U8_OVERLONG_4_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_TOO_LARGE_ | U8_OVERLONG_4_ | U8_SURROGATE_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_TOO_LARGE_ | U8_OVERLONG_4_,
    U8_TOO_SHORT_ | U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_TOO_LARGE_ | U8_OVERLONG_4_
};

static const uint8_t u8_b2_high_[16] = {
    U8_TOO_SHORT_, U8_TOO_SHORT_, U8_TOO_SHORT_, U8_TOO_SHORT_,
    U8_TOO_SHORT_, U8_TOO_SHORT_, U8_TOO_SHORT_, U8_TOO_SHORT_,
    U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_OVERLONG_2_ | U8_OVERLONG_3_ | U8_OVERLONG_4_,
    U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_OVERLONG_2_ | U8_OVERLONG_3_ | U8_TOO_LARGE_,
    U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_OVERLONG_2_ | U8_SURROGATE_ | U8_TOO_LARGE_,
    U8_TOO_LONG_ | U8_TWO_CONTS_ | U8_OVERLONG_2_ | U8_SURROGATE_ | U8_TOO_LARGE_,
    U8_TOO_SHORT_, U8_TOO_SHORT_, U8_TOO_SHORT_, U8_TOO_SHORT_
};
#endif

#if MSTR_UTF8_AVX2
static inline uint64_t u8_cont_mask64_avx2_(__m256i c0, __m256i c1)
{
    __m256i thr = _mm256_set1_epi8((char)0xC0u);
    uint32_t m0 = (uint32_t)_mm256_movemask_epi8(_mm256_cmpgt_epi8(thr, c0));
    uint32_t m1 = (uint32_t)_mm256_movemask_epi8(_mm256_cmpgt_epi8(thr, c1));
    return (uint64_t)m0 | ((uint64_t)m1 << 32);
}

static inline __m256i u8_prev_avx2_(__m256i cur, __m256i prev, int k)
{
    /* k is 1, 2, or 3 */
    __m256i perm = _mm256_permute2x128_si256(prev, cur, 0x21);
    return k == 1 ? _mm256_alignr_epi8(cur, perm, 15)
         : k == 2 ? _mm256_alignr_epi8(cur, perm, 14)
                  : _mm256_alignr_epi8(cur, perm, 13);
}

static inline __m256i u8_check_block_avx2_(__m256i cur, __m256i prev,
                                           __m256i t1, __m256i t2, __m256i t3)
{
    __m256i low_mask = _mm256_set1_epi8(0x0F);
    __m256i prev1 = u8_prev_avx2_(cur, prev, 1);
    __m256i prev2 = u8_prev_avx2_(cur, prev, 2);
    __m256i prev3 = u8_prev_avx2_(cur, prev, 3);
    __m256i b1h = _mm256_shuffle_epi8(t1, _mm256_and_si256(_mm256_srli_epi16(prev1, 4), low_mask));
    __m256i b1l = _mm256_shuffle_epi8(t2, _mm256_and_si256(prev1, low_mask));
    __m256i b2h = _mm256_shuffle_epi8(t3, _mm256_and_si256(_mm256_srli_epi16(cur, 4), low_mask));
    __m256i special = _mm256_and_si256(_mm256_and_si256(b1h, b1l), b2h);
    __m256i is_3 = _mm256_subs_epu8(prev2, _mm256_set1_epi8((char)0xDFu));
    __m256i is_4 = _mm256_subs_epu8(prev3, _mm256_set1_epi8((char)0xEFu));
    __m256i sc = _mm256_or_si256(is_3, is_4);
    __m256i must_cont = _mm256_andnot_si256(_mm256_cmpeq_epi8(sc, _mm256_setzero_si256()),
                                            _mm256_set1_epi8((char)U8_TWO_CONTS_));
    return _mm256_xor_si256(special, must_cont);
}

static int u8_valid_simd_at_(const char *p, size_t n, size_t *out_err)
{
    /* Duplicate 16-byte tables into both 128-bit lanes via stack copies */
    uint8_t b1h_dup[32], b1l_dup[32], b2h_dup[32];
    __m256i prev = _mm256_setzero_si256();
    __m256i err;
    __m256i t1, t2, t3;
    size_t i = 0;

    memcpy(b1h_dup, u8_b1_high_, 16u);
    memcpy(b1h_dup + 16u, u8_b1_high_, 16u);
    memcpy(b1l_dup, u8_b1_low_, 16u);
    memcpy(b1l_dup + 16u, u8_b1_low_, 16u);
    memcpy(b2h_dup, u8_b2_high_, 16u);
    memcpy(b2h_dup + 16u, u8_b2_high_, 16u);
    t1 = _mm256_loadu_si256((const __m256i *)(const void *)b1h_dup);
    t2 = _mm256_loadu_si256((const __m256i *)(const void *)b1l_dup);
    t3 = _mm256_loadu_si256((const __m256i *)(const void *)b2h_dup);

    while (n - i >= 64u) {
        __m256i c0 = _mm256_loadu_si256((const __m256i *)(const void *)(p + i));
        __m256i c1 = _mm256_loadu_si256((const __m256i *)(const void *)(p + i + 32u));
        __m256i hi = _mm256_or_si256(c0, c1);
        if (_mm256_movemask_epi8(hi) == 0) {
            /* Pure ASCII block is valid only if previous block had no incomplete sequence. */
            if (u8_prev_incomplete_(p, i)) {
                size_t start = u8_align_cp_start_(p, i);
                return u8_valid_scalar_at_(p + start, n - start, start, out_err);
            }
            prev = c1;
        } else {
            err = _mm256_or_si256(u8_check_block_avx2_(c0, prev, t1, t2, t3),
                                  u8_check_block_avx2_(c1, c0, t1, t2, t3));
            if (!_mm256_testz_si256(err, err)) {
                size_t start = u8_align_cp_start_(p, i);
                return u8_valid_scalar_at_(p + start, n - start, start, out_err);
            }
            prev = c1;
        }
        i += 64u;
    }

    /* Safe zero-padded 64-byte tail block (never reads past p + n). */
    if (i < n) {
        unsigned char tail[64];
        __m256i c0, c1;
        memset(tail, 0, sizeof tail);
        memcpy(tail, p + i, n - i);
        c0 = _mm256_loadu_si256((const __m256i *)(const void *)tail);
        c1 = _mm256_loadu_si256((const __m256i *)(const void *)(tail + 32u));
        err = _mm256_or_si256(u8_check_block_avx2_(c0, prev, t1, t2, t3),
                              u8_check_block_avx2_(c1, c0, t1, t2, t3));
        if (!_mm256_testz_si256(err, err)) {
            size_t start = u8_align_cp_start_(p, i);
            return u8_valid_scalar_at_(p + start, n - start, start, out_err);
        }
    } else if (n >= 1u) {
        /* Exact multiple of 64: reject incomplete sequence at end of input. */
        if ((unsigned char)p[n - 1u] >= 0xC0u) { if (out_err) *out_err = n - 1u; return 0; }
        if (n >= 2u && (unsigned char)p[n - 2u] >= 0xE0u) { if (out_err) *out_err = n - 2u; return 0; }
        if (n >= 3u && (unsigned char)p[n - 3u] >= 0xF0u) { if (out_err) *out_err = n - 3u; return 0; }
    }
    return 1;
}
#elif MSTR_UTF8_SSSE3
static inline uint64_t u8_cont_mask64_ssse3_(__m128i c0, __m128i c1, __m128i c2, __m128i c3)
{
    __m128i thr = _mm_set1_epi8((char)0xC0u);
    uint64_t m0 = (uint64_t)(unsigned)_mm_movemask_epi8(_mm_cmplt_epi8(c0, thr));
    uint64_t m1 = (uint64_t)(unsigned)_mm_movemask_epi8(_mm_cmplt_epi8(c1, thr));
    uint64_t m2 = (uint64_t)(unsigned)_mm_movemask_epi8(_mm_cmplt_epi8(c2, thr));
    uint64_t m3 = (uint64_t)(unsigned)_mm_movemask_epi8(_mm_cmplt_epi8(c3, thr));
    return m0 | (m1 << 16) | (m2 << 32) | (m3 << 48);
}

static inline __m128i u8_check_block_ssse3_(__m128i cur, __m128i prev,
                                            __m128i t1, __m128i t2, __m128i t3)
{
    __m128i low_mask = _mm_set1_epi8(0x0F);
    __m128i p1 = _mm_alignr_epi8(cur, prev, 15);
    __m128i p2 = _mm_alignr_epi8(cur, prev, 14);
    __m128i p3 = _mm_alignr_epi8(cur, prev, 13);
    __m128i s = _mm_and_si128(
        _mm_and_si128(
            _mm_shuffle_epi8(t1, _mm_and_si128(_mm_srli_epi16(p1, 4), low_mask)),
            _mm_shuffle_epi8(t2, _mm_and_si128(p1, low_mask))),
        _mm_shuffle_epi8(t3, _mm_and_si128(_mm_srli_epi16(cur, 4), low_mask)));
    __m128i sc = _mm_or_si128(_mm_subs_epu8(p2, _mm_set1_epi8((char)0xDFu)),
                              _mm_subs_epu8(p3, _mm_set1_epi8((char)0xEFu)));
    __m128i m = _mm_andnot_si128(_mm_cmpeq_epi8(sc, _mm_setzero_si128()),
                                 _mm_set1_epi8((char)U8_TWO_CONTS_));
    return _mm_xor_si128(s, m);
}

static int u8_valid_simd_at_(const char *p, size_t n, size_t *out_err)
{
    __m128i t1 = _mm_loadu_si128((const __m128i *)(const void *)u8_b1_high_);
    __m128i t2 = _mm_loadu_si128((const __m128i *)(const void *)u8_b1_low_);
    __m128i t3 = _mm_loadu_si128((const __m128i *)(const void *)u8_b2_high_);
    __m128i prev = _mm_setzero_si128();
    size_t i = 0;

    while (n - i >= 64u) {
        __m128i c0 = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
        __m128i c1 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 16u));
        __m128i c2 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 32u));
        __m128i c3 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 48u));
        __m128i hi = _mm_or_si128(_mm_or_si128(c0, c1), _mm_or_si128(c2, c3));
        if (_mm_movemask_epi8(hi) == 0) {
            if (u8_prev_incomplete_(p, i)) {
                size_t start = u8_align_cp_start_(p, i);
                return u8_valid_scalar_at_(p + start, n - start, start, out_err);
            }
            prev = c3;
        } else {
            __m128i e = _mm_or_si128(
                _mm_or_si128(u8_check_block_ssse3_(c0, prev, t1, t2, t3),
                             u8_check_block_ssse3_(c1, c0, t1, t2, t3)),
                _mm_or_si128(u8_check_block_ssse3_(c2, c1, t1, t2, t3),
                             u8_check_block_ssse3_(c3, c2, t1, t2, t3)));
            if (_mm_movemask_epi8(_mm_cmpeq_epi8(e, _mm_setzero_si128())) != 0xFFFF) {
                size_t start = u8_align_cp_start_(p, i);
                return u8_valid_scalar_at_(p + start, n - start, start, out_err);
            }
            prev = c3;
        }
        i += 64u;
    }

    if (i < n) {
        unsigned char tail[64];
        __m128i c0, c1, c2, c3, e;
        memset(tail, 0, sizeof tail);
        memcpy(tail, p + i, n - i);
        c0 = _mm_loadu_si128((const __m128i *)(const void *)tail);
        c1 = _mm_loadu_si128((const __m128i *)(const void *)(tail + 16u));
        c2 = _mm_loadu_si128((const __m128i *)(const void *)(tail + 32u));
        c3 = _mm_loadu_si128((const __m128i *)(const void *)(tail + 48u));
        e = _mm_or_si128(
            _mm_or_si128(u8_check_block_ssse3_(c0, prev, t1, t2, t3),
                         u8_check_block_ssse3_(c1, c0, t1, t2, t3)),
            _mm_or_si128(u8_check_block_ssse3_(c2, c1, t1, t2, t3),
                         u8_check_block_ssse3_(c3, c2, t1, t2, t3)));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(e, _mm_setzero_si128())) != 0xFFFF) {
            size_t start = u8_align_cp_start_(p, i);
            return u8_valid_scalar_at_(p + start, n - start, start, out_err);
        }
    } else if (n >= 1u) {
        if ((unsigned char)p[n - 1u] >= 0xC0u) { if (out_err) *out_err = n - 1u; return 0; }
        if (n >= 2u && (unsigned char)p[n - 2u] >= 0xE0u) { if (out_err) *out_err = n - 2u; return 0; }
        if (n >= 3u && (unsigned char)p[n - 3u] >= 0xF0u) { if (out_err) *out_err = n - 3u; return 0; }
    }
    return 1;
}
#elif MSTR_UTF8_NEON
static inline uint64_t u8_cont_mask64_neon_(uint8x16_t c0, uint8x16_t c1, uint8x16_t c2, uint8x16_t c3)
{
    static const uint8_t bit_mask_data[16] = {
        0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
        0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80
    };
    int8x16_t thr = vdupq_n_s8(-64);
    uint8x16_t bmask = vld1q_u8(bit_mask_data);
    uint8x16_t e0 = vcltq_s8(vreinterpretq_s8_u8(c0), thr);
    uint8x16_t e1 = vcltq_s8(vreinterpretq_s8_u8(c1), thr);
    uint8x16_t e2 = vcltq_s8(vreinterpretq_s8_u8(c2), thr);
    uint8x16_t e3 = vcltq_s8(vreinterpretq_s8_u8(c3), thr);
    uint8x16_t s0 = vpaddq_u8(vandq_u8(e0, bmask), vandq_u8(e1, bmask));
    uint8x16_t s1 = vpaddq_u8(vandq_u8(e2, bmask), vandq_u8(e3, bmask));
    uint8x16_t s2 = vpaddq_u8(s0, s1);
    uint8x16_t s3 = vpaddq_u8(s2, s2);
    return vgetq_lane_u64(vreinterpretq_u64_u8(s3), 0);
}

static inline uint8x16_t u8_check_block_neon_(uint8x16_t cur, uint8x16_t prev,
                                              uint8x16_t t1, uint8x16_t t2, uint8x16_t t3)
{
    uint8x16_t low_mask = vdupq_n_u8(0x0Fu);
    uint8x16_t p1 = vextq_u8(prev, cur, 15);
    uint8x16_t p2 = vextq_u8(prev, cur, 14);
    uint8x16_t p3 = vextq_u8(prev, cur, 13);
    uint8x16_t s = vandq_u8(
        vandq_u8(vqtbl1q_u8(t1, vshrq_n_u8(p1, 4)),
                 vqtbl1q_u8(t2, vandq_u8(p1, low_mask))),
        vqtbl1q_u8(t3, vshrq_n_u8(cur, 4)));
    uint8x16_t sc = vorrq_u8(vqsubq_u8(p2, vdupq_n_u8(0xDFu)),
                             vqsubq_u8(p3, vdupq_n_u8(0xEFu)));
    uint8x16_t m = vandq_u8(vcgtq_u8(sc, vdupq_n_u8(0u)), vdupq_n_u8(U8_TWO_CONTS_));
    return veorq_u8(s, m);
}

static int u8_valid_simd_at_(const char *p, size_t n, size_t *out_err)
{
    uint8x16_t t1 = vld1q_u8(u8_b1_high_);
    uint8x16_t t2 = vld1q_u8(u8_b1_low_);
    uint8x16_t t3 = vld1q_u8(u8_b2_high_);
    uint8x16_t prev = vdupq_n_u8(0u);
    size_t i = 0;

    while (n - i >= 64u) {
        uint8x16_t c0 = vld1q_u8((const uint8_t *)(p + i));
        uint8x16_t c1 = vld1q_u8((const uint8_t *)(p + i + 16u));
        uint8x16_t c2 = vld1q_u8((const uint8_t *)(p + i + 32u));
        uint8x16_t c3 = vld1q_u8((const uint8_t *)(p + i + 48u));
        uint8x16_t hi = vorrq_u8(vorrq_u8(c0, c1), vorrq_u8(c2, c3));
        if (vmaxvq_u8(hi) < 0x80u) {
            if (u8_prev_incomplete_(p, i)) {
                size_t start = u8_align_cp_start_(p, i);
                return u8_valid_scalar_at_(p + start, n - start, start, out_err);
            }
            prev = c3;
        } else {
            uint8x16_t e = vorrq_u8(
                vorrq_u8(u8_check_block_neon_(c0, prev, t1, t2, t3),
                         u8_check_block_neon_(c1, c0, t1, t2, t3)),
                vorrq_u8(u8_check_block_neon_(c2, c1, t1, t2, t3),
                         u8_check_block_neon_(c3, c2, t1, t2, t3)));
            if (vmaxvq_u8(e) != 0) {
                size_t start = u8_align_cp_start_(p, i);
                return u8_valid_scalar_at_(p + start, n - start, start, out_err);
            }
            prev = c3;
        }
        i += 64u;
    }

    if (i < n) {
        unsigned char tail[64];
        uint8x16_t c0, c1, c2, c3, e;
        memset(tail, 0, sizeof tail);
        memcpy(tail, p + i, n - i);
        c0 = vld1q_u8(tail);
        c1 = vld1q_u8(tail + 16u);
        c2 = vld1q_u8(tail + 32u);
        c3 = vld1q_u8(tail + 48u);
        e = vorrq_u8(
            vorrq_u8(u8_check_block_neon_(c0, prev, t1, t2, t3),
                     u8_check_block_neon_(c1, c0, t1, t2, t3)),
            vorrq_u8(u8_check_block_neon_(c2, c1, t1, t2, t3),
                     u8_check_block_neon_(c3, c2, t1, t2, t3)));
        if (vmaxvq_u8(e) != 0) {
            size_t start = u8_align_cp_start_(p, i);
            return u8_valid_scalar_at_(p + start, n - start, start, out_err);
        }
    } else if (n >= 1u) {
        if ((unsigned char)p[n - 1u] >= 0xC0u) { if (out_err) *out_err = n - 1u; return 0; }
        if (n >= 2u && (unsigned char)p[n - 2u] >= 0xE0u) { if (out_err) *out_err = n - 2u; return 0; }
        if (n >= 3u && (unsigned char)p[n - 3u] >= 0xF0u) { if (out_err) *out_err = n - 3u; return 0; }
    }
    return 1;
}
#elif MSTR_SIMD_SSE2
static int u8_valid_simd_at_(const char *p, size_t n, size_t *out_err)
{
    size_t i = 0;
    while (n - i >= 64u) {
        __m128i c0 = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
        __m128i c1 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 16u));
        __m128i c2 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 32u));
        __m128i c3 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 48u));
        __m128i hi = _mm_or_si128(_mm_or_si128(c0, c1), _mm_or_si128(c2, c3));
        if (_mm_movemask_epi8(hi) != 0) {
            return u8_valid_scalar_at_(p + i, n - i, i, out_err);
        }
        i += 64u;
    }
    return u8_valid_short_swar_at_(p + i, n - i, i, out_err);
}
#else
static int u8_valid_simd_at_(const char *p, size_t n, size_t *out_err)
{
    return u8_valid_short_swar_at_(p, n, 0u, out_err);
}
#endif

static int u8_valid_bytes_at_(const char *p, size_t n, size_t *out_err)
{
    if (n < 64u) return u8_valid_short_swar_at_(p, n, 0u, out_err);
    return u8_valid_simd_at_(p, n, out_err);
}

static int mstr_u8_valid_bytes_(const char *p, size_t n)
{
    return u8_valid_bytes_at_(p, n, 0);
}

int mstr_u8_valid(mstr s)
{
    return mstr_u8_valid_bytes_(mstr_ptr(&s), mstr_len(s));
}

mstr mstr_u8_sanitize(mstr s)
{
    const char *p = mstr_ptr(&s);
    size_t n = mstr_len_p_(&s);
    size_t err_pos = 0u, pos, out_len, out_pos, adv;
    int ok;
    mstr out;
    char *d;

    if (u8_valid_bytes_at_(p, n, &err_pos)) return s; /* valid fast path: zero-copy */

    /* err_pos is already on the exact first invalid maximal-subpart boundary! */
    out_len = err_pos;
    pos = err_pos;
    while (pos < n) {
        (void)mstr_u8_decode(p + pos, n - pos, &adv, &ok);
        out_len = add_(out_len, ok ? adv : 3u);
        pos += adv;
    }

    d = new_(out_len, &out);
    if (err_pos > 0u) memcpy(d, p, err_pos);
    out_pos = err_pos;
    pos = err_pos;
    while (pos < n) {
        (void)mstr_u8_decode(p + pos, n - pos, &adv, &ok);
        if (ok) {
            memcpy(d + out_pos, p + pos, adv);
            out_pos += adv;
        } else {
            d[out_pos] = (char)0xEF;
            d[out_pos + 1u] = (char)0xBF;
            d[out_pos + 2u] = (char)0xBD;
            out_pos += 3u;
        }
        pos += adv;
    }
    return out;
}

static size_t mstr_u8_count_scalar_(const char *p, size_t n)
{
    size_t i = 0, adv, count = 0;
    while (i < n) {
        (void)mstr_u8_decode(p + i, n - i, &adv, 0);
        i += adv;
        count++;
    }
    return count;
}

static size_t mstr_u8_count_short_swar_(const char *p, size_t n)
{
    size_t i = 0;
    while (n - i >= 16u) {
        uint64_t lo = swar_load64_(p + i);
        uint64_t hi = swar_load64_(p + i + 8u);
        if (((lo | hi) & 0x8080808080808080ull) != 0) {
            return i + mstr_u8_count_scalar_(p + i, n - i);
        }
        i += 16u;
    }
    if (n - i >= 8u) {
        if ((swar_load64_(p + i) & 0x8080808080808080ull) != 0) {
            return i + mstr_u8_count_scalar_(p + i, n - i);
        }
        i += 8u;
    }
    for (; i < n; i++) {
        if ((unsigned char)p[i] >= 0x80u) {
            return i + mstr_u8_count_scalar_(p + i, n - i);
        }
    }
    return n;
}

#if MSTR_UTF8_AVX2
static size_t mstr_u8_count_simd_(const char *p, size_t n)
{
    uint8_t b1h_dup[32], b1l_dup[32], b2h_dup[32];
    __m256i prev = _mm256_setzero_si256();
    __m256i err, t1, t2, t3;
    size_t i = 0, cont = 0;

    memcpy(b1h_dup, u8_b1_high_, 16u);
    memcpy(b1h_dup + 16u, u8_b1_high_, 16u);
    memcpy(b1l_dup, u8_b1_low_, 16u);
    memcpy(b1l_dup + 16u, u8_b1_low_, 16u);
    memcpy(b2h_dup, u8_b2_high_, 16u);
    memcpy(b2h_dup + 16u, u8_b2_high_, 16u);
    t1 = _mm256_loadu_si256((const __m256i *)(const void *)b1h_dup);
    t2 = _mm256_loadu_si256((const __m256i *)(const void *)b1l_dup);
    t3 = _mm256_loadu_si256((const __m256i *)(const void *)b2h_dup);

    while (n - i >= 64u) {
        __m256i c0 = _mm256_loadu_si256((const __m256i *)(const void *)(p + i));
        __m256i c1 = _mm256_loadu_si256((const __m256i *)(const void *)(p + i + 32u));
        __m256i hi = _mm256_or_si256(c0, c1);
        if (_mm256_movemask_epi8(hi) == 0) {
            if (u8_prev_incomplete_(p, i)) return mstr_u8_count_scalar_(p, n);
            prev = c1;
        } else {
            err = _mm256_or_si256(u8_check_block_avx2_(c0, prev, t1, t2, t3),
                                  u8_check_block_avx2_(c1, c0, t1, t2, t3));
            if (!_mm256_testz_si256(err, err)) return mstr_u8_count_scalar_(p, n);
            cont += (size_t)iter_popcount64_(u8_cont_mask64_avx2_(c0, c1));
            prev = c1;
        }
        i += 64u;
    }

    if (i < n) {
        unsigned char tail[64];
        __m256i c0, c1;
        memset(tail, 0, sizeof tail);
        memcpy(tail, p + i, n - i);
        c0 = _mm256_loadu_si256((const __m256i *)(const void *)tail);
        c1 = _mm256_loadu_si256((const __m256i *)(const void *)(tail + 32u));
        err = _mm256_or_si256(u8_check_block_avx2_(c0, prev, t1, t2, t3),
                              u8_check_block_avx2_(c1, c0, t1, t2, t3));
        if (!_mm256_testz_si256(err, err)) return mstr_u8_count_scalar_(p, n);
        cont += (size_t)iter_popcount64_(u8_cont_mask64_avx2_(c0, c1));
    } else if (u8_prev_incomplete_(p, n)) {
        return mstr_u8_count_scalar_(p, n);
    }
    return n - cont;
}
#elif MSTR_UTF8_SSSE3
static size_t mstr_u8_count_simd_(const char *p, size_t n)
{
    __m128i t1 = _mm_loadu_si128((const __m128i *)(const void *)u8_b1_high_);
    __m128i t2 = _mm_loadu_si128((const __m128i *)(const void *)u8_b1_low_);
    __m128i t3 = _mm_loadu_si128((const __m128i *)(const void *)u8_b2_high_);
    __m128i prev = _mm_setzero_si128();
    size_t i = 0, cont = 0;

    while (n - i >= 64u) {
        __m128i c0 = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
        __m128i c1 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 16u));
        __m128i c2 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 32u));
        __m128i c3 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 48u));
        __m128i hi = _mm_or_si128(_mm_or_si128(c0, c1), _mm_or_si128(c2, c3));
        if (_mm_movemask_epi8(hi) == 0) {
            if (u8_prev_incomplete_(p, i)) return mstr_u8_count_scalar_(p, n);
            prev = c3;
        } else {
            __m128i e = _mm_or_si128(
                _mm_or_si128(u8_check_block_ssse3_(c0, prev, t1, t2, t3),
                             u8_check_block_ssse3_(c1, c0, t1, t2, t3)),
                _mm_or_si128(u8_check_block_ssse3_(c2, c1, t1, t2, t3),
                             u8_check_block_ssse3_(c3, c2, t1, t2, t3)));
            if (_mm_movemask_epi8(_mm_cmpeq_epi8(e, _mm_setzero_si128())) != 0xFFFF) {
                return mstr_u8_count_scalar_(p, n);
            }
            cont += (size_t)iter_popcount64_(u8_cont_mask64_ssse3_(c0, c1, c2, c3));
            prev = c3;
        }
        i += 64u;
    }

    if (i < n) {
        unsigned char tail[64];
        __m128i c0, c1, c2, c3, e;
        memset(tail, 0, sizeof tail);
        memcpy(tail, p + i, n - i);
        c0 = _mm_loadu_si128((const __m128i *)(const void *)tail);
        c1 = _mm_loadu_si128((const __m128i *)(const void *)(tail + 16u));
        c2 = _mm_loadu_si128((const __m128i *)(const void *)(tail + 32u));
        c3 = _mm_loadu_si128((const __m128i *)(const void *)(tail + 48u));
        e = _mm_or_si128(
            _mm_or_si128(u8_check_block_ssse3_(c0, prev, t1, t2, t3),
                         u8_check_block_ssse3_(c1, c0, t1, t2, t3)),
            _mm_or_si128(u8_check_block_ssse3_(c2, c1, t1, t2, t3),
                         u8_check_block_ssse3_(c3, c2, t1, t2, t3)));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(e, _mm_setzero_si128())) != 0xFFFF) {
            return mstr_u8_count_scalar_(p, n);
        }
        cont += (size_t)iter_popcount64_(u8_cont_mask64_ssse3_(c0, c1, c2, c3));
    } else if (u8_prev_incomplete_(p, n)) {
        return mstr_u8_count_scalar_(p, n);
    }
    return n - cont;
}
#elif MSTR_UTF8_NEON
static size_t mstr_u8_count_simd_(const char *p, size_t n)
{
    uint8x16_t t1 = vld1q_u8(u8_b1_high_);
    uint8x16_t t2 = vld1q_u8(u8_b1_low_);
    uint8x16_t t3 = vld1q_u8(u8_b2_high_);
    uint8x16_t prev = vdupq_n_u8(0u);
    size_t i = 0, cont = 0;

    while (n - i >= 64u) {
        uint8x16_t c0 = vld1q_u8((const uint8_t *)(p + i));
        uint8x16_t c1 = vld1q_u8((const uint8_t *)(p + i + 16u));
        uint8x16_t c2 = vld1q_u8((const uint8_t *)(p + i + 32u));
        uint8x16_t c3 = vld1q_u8((const uint8_t *)(p + i + 48u));
        uint8x16_t hi = vorrq_u8(vorrq_u8(c0, c1), vorrq_u8(c2, c3));
        if (vmaxvq_u8(hi) < 0x80u) {
            if (u8_prev_incomplete_(p, i)) return mstr_u8_count_scalar_(p, n);
            prev = c3;
        } else {
            uint8x16_t e = vorrq_u8(
                vorrq_u8(u8_check_block_neon_(c0, prev, t1, t2, t3),
                         u8_check_block_neon_(c1, c0, t1, t2, t3)),
                vorrq_u8(u8_check_block_neon_(c2, c1, t1, t2, t3),
                         u8_check_block_neon_(c3, c2, t1, t2, t3)));
            if (vmaxvq_u8(e) != 0) return mstr_u8_count_scalar_(p, n);
            cont += (size_t)iter_popcount64_(u8_cont_mask64_neon_(c0, c1, c2, c3));
            prev = c3;
        }
        i += 64u;
    }

    if (i < n) {
        unsigned char tail[64];
        uint8x16_t c0, c1, c2, c3, e;
        memset(tail, 0, sizeof tail);
        memcpy(tail, p + i, n - i);
        c0 = vld1q_u8(tail);
        c1 = vld1q_u8(tail + 16u);
        c2 = vld1q_u8(tail + 32u);
        c3 = vld1q_u8(tail + 48u);
        e = vorrq_u8(
            vorrq_u8(u8_check_block_neon_(c0, prev, t1, t2, t3),
                     u8_check_block_neon_(c1, c0, t1, t2, t3)),
            vorrq_u8(u8_check_block_neon_(c2, c1, t1, t2, t3),
                     u8_check_block_neon_(c3, c2, t1, t2, t3)));
        if (vmaxvq_u8(e) != 0) return mstr_u8_count_scalar_(p, n);
        cont += (size_t)iter_popcount64_(u8_cont_mask64_neon_(c0, c1, c2, c3));
    } else if (u8_prev_incomplete_(p, n)) {
        return mstr_u8_count_scalar_(p, n);
    }
    return n - cont;
}
#elif MSTR_SIMD_SSE2
static size_t mstr_u8_count_simd_(const char *p, size_t n)
{
    size_t i = 0;
    while (n - i >= 64u) {
        __m128i c0 = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
        __m128i c1 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 16u));
        __m128i c2 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 32u));
        __m128i c3 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 48u));
        __m128i hi = _mm_or_si128(_mm_or_si128(c0, c1), _mm_or_si128(c2, c3));
        if (_mm_movemask_epi8(hi) != 0) {
            return i + mstr_u8_count_scalar_(p + i, n - i);
        }
        i += 64u;
    }
    return i + mstr_u8_count_short_swar_(p + i, n - i);
}
#else
static size_t mstr_u8_count_simd_(const char *p, size_t n)
{
    return mstr_u8_count_short_swar_(p, n);
}
#endif

static size_t mstr_u8_count_bytes_(const char *p, size_t n)
{
    if (n < 64u) return mstr_u8_count_short_swar_(p, n);
    return mstr_u8_count_simd_(p, n);
}

size_t mstr_u8_count(mstr s)
{
    return mstr_u8_count_bytes_(mstr_ptr(&s), mstr_len(s));
}

#ifdef MSTR_TEST_SIMD
typedef struct u8_tile_state_ {
    unsigned char tail[3];
    unsigned tail_len;
    int valid;
    size_t count;
} u8_tile_state_;

static void u8_tile_init_(u8_tile_state_ *st)
{
    st->tail_len = 0u;
    st->valid = 1;
    st->count = 0u;
}

static void u8_tile_feed_(u8_tile_state_ *st, const char *p, size_t n)
{
    size_t hold = 0u, body;
    if (n == 0u) return;
    if (st->tail_len > 0u) {
        if (st->tail_len + n < 4u) {
            memcpy(st->tail + st->tail_len, p, n);
            st->tail_len += (unsigned)n;
            return;
        }
        {
            unsigned char buf[7];
            size_t take = (n < 4u) ? n : 4u;
            size_t avail = (size_t)st->tail_len + take;
            size_t pos = 0u, adv;
            int ok;
            memcpy(buf, st->tail, st->tail_len);
            memcpy(buf + st->tail_len, p, take);
            while (pos < (size_t)st->tail_len) {
                if (avail - pos < 4u) {
                    st->tail_len = (unsigned)(avail - pos);
                    memcpy(st->tail, buf + pos, st->tail_len);
                    return;
                }
                (void)mstr_u8_decode((const char *)buf + pos, avail - pos, &adv, &ok);
                if (!ok) st->valid = 0;
                st->count++;
                pos += adv;
            }
            {
                size_t consumed = pos - (size_t)st->tail_len;
                p += consumed;
                n -= consumed;
                st->tail_len = 0u;
            }
        }
    }
    if (n == 0u) return;
    if ((unsigned char)p[n - 1u] >= 0xC0u) hold = 1u;
    else if (n >= 2u && (unsigned char)p[n - 2u] >= 0xE0u) hold = 2u;
    else if (n >= 3u && (unsigned char)p[n - 3u] >= 0xF0u) hold = 3u;
    body = n - hold;
    if (body > 0u) {
        if (st->valid && !mstr_u8_valid_bytes_(p, body)) st->valid = 0;
        st->count += mstr_u8_count_bytes_(p, body);
    }
    if (hold > 0u) {
        memcpy(st->tail, p + body, hold);
        st->tail_len = (unsigned)hold;
    }
}

static void u8_tile_finish_(u8_tile_state_ *st)
{
    size_t pos = 0u, adv;
    int ok;
    while (pos < (size_t)st->tail_len) {
        (void)mstr_u8_decode((const char *)st->tail + pos, (size_t)st->tail_len - pos, &adv, &ok);
        if (!ok) st->valid = 0;
        st->count++;
        pos += adv;
    }
    st->tail_len = 0u;
}
#endif

mstr mstr_u8_from_cp(uint32_t cp)
{
    char b[4];
    if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) cp = U8_REPL;
    if (cp < 0x80u) { b[0] = (char)cp; return mstr_make_sso_(b, 1); }
    if (cp < 0x800u) {
        b[0] = (char)(0xC0u | (cp >> 6)); b[1] = (char)(0x80u | (cp & 0x3Fu));
        return mstr_make_sso_(b, 2);
    }
    if (cp < 0x10000u) {
        b[0] = (char)(0xE0u | (cp >> 12)); b[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        b[2] = (char)(0x80u | (cp & 0x3Fu));
        return mstr_make_sso_(b, 3);
    }
    b[0] = (char)(0xF0u | (cp >> 18)); b[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
    b[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu)); b[3] = (char)(0x80u | (cp & 0x3Fu));
    return mstr_make_sso_(b, 4);
}

uint32_t mstr_u8_cp(mstr ch)
{
    size_t adv;
    if (mstr_len(ch) == 0) return U8_REPL;
    return mstr_u8_decode(mstr_ptr(&ch), mstr_len(ch), &adv, 0);
}

static int u8_slice_bounds_scalar_from_(const char *p, size_t n, size_t begin, size_t end,
                                        size_t i, size_t k, size_t bb, int have_b,
                                        size_t *out_bb, size_t *out_be)
{
    size_t adv;
    for (;;) {
        if (!have_b && k == begin) { bb = i; have_b = 1; }
        if (k == end) { *out_bb = bb; *out_be = i; return 1; }
        if (i >= n) return 0;
        (void)mstr_u8_decode(p + i, n - i, &adv, 0);
        i += adv;
        k++;
    }
}

static size_t u8_ascii_prefix_len_(const char *p, size_t n)
{
    size_t i = 0;
    while (n - i >= 16u) {
        uint64_t lo = swar_load64_(p + i);
        uint64_t hi = swar_load64_(p + i + 8u);
        if (((lo | hi) & 0x8080808080808080ull) != 0) break;
        i += 16u;
    }
    if (n - i >= 8u) {
        if ((swar_load64_(p + i) & 0x8080808080808080ull) == 0) i += 8u;
    }
    for (; i < n; i++) {
        if ((unsigned char)p[i] >= 0x80u) break;
    }
    return i;
}

#if MSTR_UTF8_AVX2 || MSTR_UTF8_SSSE3 || MSTR_UTF8_NEON
static inline size_t u8_prev_back_(const char *p, size_t i)
{
    if (i >= 1u && (unsigned char)p[i - 1u] >= 0xC0u) return 1u;
    if (i >= 2u && (unsigned char)p[i - 2u] >= 0xE0u) return 2u;
    if (i >= 3u && (unsigned char)p[i - 3u] >= 0xF0u) return 3u;
    return 0u;
}

static inline int u8_locate_in_mask_(uint64_t leads, size_t base_i, size_t k,
                                     size_t begin, size_t end,
                                     size_t *bb, int *have_b, size_t *be)
{
    unsigned cps = iter_popcount64_(leads);
    if (!*have_b && begin < k + cps) {
        size_t rb = begin - k;
        while (rb--) leads = iter_blsr64_(leads);
        *bb = base_i + (size_t)iter_tzcnt64_(leads);
        *have_b = 1;
        if (end < k + cps) {
            size_t re = end - begin;
            while (re--) leads = iter_blsr64_(leads);
            *be = base_i + (size_t)iter_tzcnt64_(leads);
            return 1;
        }
        return 0;
    }
    if (end < k + cps) {
        size_t re = end - k;
        while (re--) leads = iter_blsr64_(leads);
        *be = base_i + (size_t)iter_tzcnt64_(leads);
        return 1;
    }
    return 0;
}
#endif

#if MSTR_UTF8_AVX2
static int u8_slice_bounds_simd_(const char *p, size_t n, size_t begin, size_t end,
                                 size_t *out_bb, size_t *out_be)
{
    uint8_t b1h_dup[32], b1l_dup[32], b2h_dup[32];
    __m256i prev = _mm256_setzero_si256();
    __m256i err, t1, t2, t3;
    size_t i = 0, k = 0, bb = 0;
    int have_b = 0;

    memcpy(b1h_dup, u8_b1_high_, 16u);
    memcpy(b1h_dup + 16u, u8_b1_high_, 16u);
    memcpy(b1l_dup, u8_b1_low_, 16u);
    memcpy(b1l_dup + 16u, u8_b1_low_, 16u);
    memcpy(b2h_dup, u8_b2_high_, 16u);
    memcpy(b2h_dup + 16u, u8_b2_high_, 16u);
    t1 = _mm256_loadu_si256((const __m256i *)(const void *)b1h_dup);
    t2 = _mm256_loadu_si256((const __m256i *)(const void *)b1l_dup);
    t3 = _mm256_loadu_si256((const __m256i *)(const void *)b2h_dup);

    while (n - i >= 64u) {
        __m256i c0 = _mm256_loadu_si256((const __m256i *)(const void *)(p + i));
        __m256i c1 = _mm256_loadu_si256((const __m256i *)(const void *)(p + i + 32u));
        __m256i hi = _mm256_or_si256(c0, c1);
        uint64_t leads;
        if (_mm256_movemask_epi8(hi) == 0) {
            if (u8_prev_incomplete_(p, i)) {
                size_t back = u8_prev_back_(p, i);
                size_t i_start = i - back;
                size_t k_start = k - (back > 0u ? 1u : 0u);
                if (have_b && bb == i_start) have_b = 0;
                return u8_slice_bounds_scalar_from_(p, n, begin, end, i_start, k_start,
                                                    bb, have_b, out_bb, out_be);
            }
            leads = ~((uint64_t)0);
        } else {
            err = _mm256_or_si256(u8_check_block_avx2_(c0, prev, t1, t2, t3),
                                  u8_check_block_avx2_(c1, c0, t1, t2, t3));
            if (!_mm256_testz_si256(err, err)) {
                size_t back = u8_prev_back_(p, i);
                size_t i_start = i - back;
                size_t k_start = k - (back > 0u ? 1u : 0u);
                if (have_b && bb == i_start) have_b = 0;
                return u8_slice_bounds_scalar_from_(p, n, begin, end, i_start, k_start,
                                                    bb, have_b, out_bb, out_be);
            }
            leads = ~u8_cont_mask64_avx2_(c0, c1);
        }
        if (u8_locate_in_mask_(leads, i, k, begin, end, &bb, &have_b, out_be)) {
            *out_bb = bb;
            return 1;
        }
        k += (size_t)iter_popcount64_(leads);
        prev = c1;
        i += 64u;
    }

    if (i < n) {
        size_t rem = n - i;
        unsigned char tail[64];
        __m256i c0, c1;
        uint64_t leads;
        memset(tail, 0, sizeof tail);
        memcpy(tail, p + i, rem);
        c0 = _mm256_loadu_si256((const __m256i *)(const void *)tail);
        c1 = _mm256_loadu_si256((const __m256i *)(const void *)(tail + 32u));
        err = _mm256_or_si256(u8_check_block_avx2_(c0, prev, t1, t2, t3),
                              u8_check_block_avx2_(c1, c0, t1, t2, t3));
        if (!_mm256_testz_si256(err, err)) {
            size_t back = u8_prev_back_(p, i);
            size_t i_start = i - back;
            size_t k_start = k - (back > 0u ? 1u : 0u);
            if (have_b && bb == i_start) have_b = 0;
            return u8_slice_bounds_scalar_from_(p, n, begin, end, i_start, k_start,
                                                bb, have_b, out_bb, out_be);
        }
        leads = (~u8_cont_mask64_avx2_(c0, c1)) & (((uint64_t)1u << rem) - 1u);
        if (u8_locate_in_mask_(leads, i, k, begin, end, &bb, &have_b, out_be)) {
            *out_bb = bb;
            return 1;
        }
        k += (size_t)iter_popcount64_(leads);
    }

    if (!have_b) {
        if (begin != k) return 0;
        bb = n;
    }
    if (end != k) return 0;
    *out_bb = bb;
    *out_be = n;
    return 1;
}
#elif MSTR_UTF8_SSSE3
static int u8_slice_bounds_simd_(const char *p, size_t n, size_t begin, size_t end,
                                 size_t *out_bb, size_t *out_be)
{
    __m128i t1 = _mm_loadu_si128((const __m128i *)(const void *)u8_b1_high_);
    __m128i t2 = _mm_loadu_si128((const __m128i *)(const void *)u8_b1_low_);
    __m128i t3 = _mm_loadu_si128((const __m128i *)(const void *)u8_b2_high_);
    __m128i prev = _mm_setzero_si128();
    size_t i = 0, k = 0, bb = 0;
    int have_b = 0;

    while (n - i >= 64u) {
        __m128i c0 = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
        __m128i c1 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 16u));
        __m128i c2 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 32u));
        __m128i c3 = _mm_loadu_si128((const __m128i *)(const void *)(p + i + 48u));
        __m128i hi = _mm_or_si128(_mm_or_si128(c0, c1), _mm_or_si128(c2, c3));
        uint64_t leads;
        if (_mm_movemask_epi8(hi) == 0) {
            if (u8_prev_incomplete_(p, i)) {
                size_t back = u8_prev_back_(p, i);
                size_t i_start = i - back;
                size_t k_start = k - (back > 0u ? 1u : 0u);
                if (have_b && bb == i_start) have_b = 0;
                return u8_slice_bounds_scalar_from_(p, n, begin, end, i_start, k_start,
                                                    bb, have_b, out_bb, out_be);
            }
            leads = ~((uint64_t)0);
        } else {
            __m128i e = _mm_or_si128(
                _mm_or_si128(u8_check_block_ssse3_(c0, prev, t1, t2, t3),
                             u8_check_block_ssse3_(c1, c0, t1, t2, t3)),
                _mm_or_si128(u8_check_block_ssse3_(c2, c1, t1, t2, t3),
                             u8_check_block_ssse3_(c3, c2, t1, t2, t3)));
            if (_mm_movemask_epi8(_mm_cmpeq_epi8(e, _mm_setzero_si128())) != 0xFFFF) {
                size_t back = u8_prev_back_(p, i);
                size_t i_start = i - back;
                size_t k_start = k - (back > 0u ? 1u : 0u);
                if (have_b && bb == i_start) have_b = 0;
                return u8_slice_bounds_scalar_from_(p, n, begin, end, i_start, k_start,
                                                    bb, have_b, out_bb, out_be);
            }
            leads = ~u8_cont_mask64_ssse3_(c0, c1, c2, c3);
        }
        if (u8_locate_in_mask_(leads, i, k, begin, end, &bb, &have_b, out_be)) {
            *out_bb = bb;
            return 1;
        }
        k += (size_t)iter_popcount64_(leads);
        prev = c3;
        i += 64u;
    }

    if (i < n) {
        size_t rem = n - i;
        unsigned char tail[64];
        __m128i c0, c1, c2, c3, e;
        uint64_t leads;
        memset(tail, 0, sizeof tail);
        memcpy(tail, p + i, rem);
        c0 = _mm_loadu_si128((const __m128i *)(const void *)tail);
        c1 = _mm_loadu_si128((const __m128i *)(const void *)(tail + 16u));
        c2 = _mm_loadu_si128((const __m128i *)(const void *)(tail + 32u));
        c3 = _mm_loadu_si128((const __m128i *)(const void *)(tail + 48u));
        e = _mm_or_si128(
            _mm_or_si128(u8_check_block_ssse3_(c0, prev, t1, t2, t3),
                         u8_check_block_ssse3_(c1, c0, t1, t2, t3)),
            _mm_or_si128(u8_check_block_ssse3_(c2, c1, t1, t2, t3),
                         u8_check_block_ssse3_(c3, c2, t1, t2, t3)));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(e, _mm_setzero_si128())) != 0xFFFF) {
            size_t back = u8_prev_back_(p, i);
            size_t i_start = i - back;
            size_t k_start = k - (back > 0u ? 1u : 0u);
            if (have_b && bb == i_start) have_b = 0;
            return u8_slice_bounds_scalar_from_(p, n, begin, end, i_start, k_start,
                                                bb, have_b, out_bb, out_be);
        }
        leads = (~u8_cont_mask64_ssse3_(c0, c1, c2, c3)) & (((uint64_t)1u << rem) - 1u);
        if (u8_locate_in_mask_(leads, i, k, begin, end, &bb, &have_b, out_be)) {
            *out_bb = bb;
            return 1;
        }
        k += (size_t)iter_popcount64_(leads);
    }

    if (!have_b) {
        if (begin != k) return 0;
        bb = n;
    }
    if (end != k) return 0;
    *out_bb = bb;
    *out_be = n;
    return 1;
}
#elif MSTR_UTF8_NEON
static int u8_slice_bounds_simd_(const char *p, size_t n, size_t begin, size_t end,
                                 size_t *out_bb, size_t *out_be)
{
    uint8x16_t t1 = vld1q_u8(u8_b1_high_);
    uint8x16_t t2 = vld1q_u8(u8_b1_low_);
    uint8x16_t t3 = vld1q_u8(u8_b2_high_);
    uint8x16_t prev = vdupq_n_u8(0u);
    size_t i = 0, k = 0, bb = 0;
    int have_b = 0;

    while (n - i >= 64u) {
        uint8x16_t c0 = vld1q_u8((const uint8_t *)(p + i));
        uint8x16_t c1 = vld1q_u8((const uint8_t *)(p + i + 16u));
        uint8x16_t c2 = vld1q_u8((const uint8_t *)(p + i + 32u));
        uint8x16_t c3 = vld1q_u8((const uint8_t *)(p + i + 48u));
        uint8x16_t hi = vorrq_u8(vorrq_u8(c0, c1), vorrq_u8(c2, c3));
        uint64_t leads;
        if (vmaxvq_u8(hi) < 0x80u) {
            if (u8_prev_incomplete_(p, i)) {
                size_t back = u8_prev_back_(p, i);
                size_t i_start = i - back;
                size_t k_start = k - (back > 0u ? 1u : 0u);
                if (have_b && bb == i_start) have_b = 0;
                return u8_slice_bounds_scalar_from_(p, n, begin, end, i_start, k_start,
                                                    bb, have_b, out_bb, out_be);
            }
            leads = ~((uint64_t)0);
        } else {
            uint8x16_t e = vorrq_u8(
                vorrq_u8(u8_check_block_neon_(c0, prev, t1, t2, t3),
                         u8_check_block_neon_(c1, c0, t1, t2, t3)),
                vorrq_u8(u8_check_block_neon_(c2, c1, t1, t2, t3),
                         u8_check_block_neon_(c3, c2, t1, t2, t3)));
            if (vmaxvq_u8(e) != 0) {
                size_t back = u8_prev_back_(p, i);
                size_t i_start = i - back;
                size_t k_start = k - (back > 0u ? 1u : 0u);
                if (have_b && bb == i_start) have_b = 0;
                return u8_slice_bounds_scalar_from_(p, n, begin, end, i_start, k_start,
                                                    bb, have_b, out_bb, out_be);
            }
            leads = ~u8_cont_mask64_neon_(c0, c1, c2, c3);
        }
        if (u8_locate_in_mask_(leads, i, k, begin, end, &bb, &have_b, out_be)) {
            *out_bb = bb;
            return 1;
        }
        k += (size_t)iter_popcount64_(leads);
        prev = c3;
        i += 64u;
    }

    if (i < n) {
        size_t rem = n - i;
        unsigned char tail[64];
        uint8x16_t c0, c1, c2, c3, e;
        uint64_t leads;
        memset(tail, 0, sizeof tail);
        memcpy(tail, p + i, rem);
        c0 = vld1q_u8(tail);
        c1 = vld1q_u8(tail + 16u);
        c2 = vld1q_u8(tail + 32u);
        c3 = vld1q_u8(tail + 48u);
        e = vorrq_u8(
            vorrq_u8(u8_check_block_neon_(c0, prev, t1, t2, t3),
                     u8_check_block_neon_(c1, c0, t1, t2, t3)),
            vorrq_u8(u8_check_block_neon_(c2, c1, t1, t2, t3),
                     u8_check_block_neon_(c3, c2, t1, t2, t3)));
        if (vmaxvq_u8(e) != 0) {
            size_t back = u8_prev_back_(p, i);
            size_t i_start = i - back;
            size_t k_start = k - (back > 0u ? 1u : 0u);
            if (have_b && bb == i_start) have_b = 0;
            return u8_slice_bounds_scalar_from_(p, n, begin, end, i_start, k_start,
                                                bb, have_b, out_bb, out_be);
        }
        leads = (~u8_cont_mask64_neon_(c0, c1, c2, c3)) & (((uint64_t)1u << rem) - 1u);
        if (u8_locate_in_mask_(leads, i, k, begin, end, &bb, &have_b, out_be)) {
            *out_bb = bb;
            return 1;
        }
        k += (size_t)iter_popcount64_(leads);
    }

    if (!have_b) {
        if (begin != k) return 0;
        bb = n;
    }
    if (end != k) return 0;
    *out_bb = bb;
    *out_be = n;
    return 1;
}
#endif

static int u8_slice_bounds_(const char *p, size_t n, size_t begin, size_t end,
                            size_t *out_bb, size_t *out_be)
{
#if MSTR_UTF8_AVX2 || MSTR_UTF8_SSSE3 || MSTR_UTF8_NEON
    if (n >= 64u) {
        return u8_slice_bounds_simd_(p, n, begin, end, out_bb, out_be);
    }
#endif
    {
        size_t ascii = u8_ascii_prefix_len_(p, n);
        if (end <= ascii) {
            *out_bb = begin;
            *out_be = end;
            return 1;
        }
        if (ascii == n) return 0;
        return u8_slice_bounds_scalar_from_(p, n, begin, end, ascii, ascii,
                                            begin, begin <= ascii, out_bb, out_be);
    }
}

mstr mstr_u8_slice_(mstr s, size_t begin, size_t end, const char *file, int line)
{
    size_t n = mstr_len(s), bb = 0, be = 0;
    const char *p = mstr_ptr(&s);
    if (begin > end) mstr_fail_(file, line, "mstr_u8_slice: range out of bounds (begin > end)");
    if (!u8_slice_bounds_(p, n, begin, end, &bb, &be)) {
        mstr_fail_(file, line, "mstr_u8_slice: range out of bounds (past the last code point)");
    }
    return mstr_sub_(&s, bb, be - bb);
}

int mstr_u8_next_(mstr *ch, mstr *it)
{
    mstr rest = it[0];
    size_t n = mstr_len(rest), adv;
    int ok;
    if (n == 0) return 0;
    (void)mstr_u8_decode(mstr_ptr(&rest), n, &adv, &ok);
    *ch = ok ? mstr_sub_(&rest, 0, adv) : mstr_make_sso_("\xEF\xBF\xBD", 3);
    it[0] = mstr_sub_(&rest, adv, n - adv);
    return 1;
}

static size_t u8_ascii_prefix_simd_(const char *p, size_t n)
{
    size_t i = 0u;
#if MSTR_SIMD_AVX2
    while (n - i >= 32u) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)(p + i));
        if (_mm256_movemask_epi8(v) != 0) break;
        i += 32u;
    }
#elif MSTR_SIMD_SSE2
    while (n - i >= 16u) {
        __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
        if (_mm_movemask_epi8(v) != 0) break;
        i += 16u;
    }
#elif MSTR_SIMD_NEON
    while (n - i >= 16u) {
        uint8x16_t v = vld1q_u8((const uint8_t *)(p + i));
        if (vmaxvq_u8(v) >= 0x80u) break;
        i += 16u;
    }
#endif
    while (n - i >= 8u) {
        if ((swar_load64_(p + i) & 0x8080808080808080ull) != 0u) break;
        i += 8u;
    }
    while (i < n && (unsigned char)p[i] < 0x80u) i++;
    return i;
}

static void u8_widen_ascii_(const char *p, uint16_t *d, size_t n)
{
    size_t i = 0u;
#if MSTR_SIMD_AVX2
    while (n - i >= 16u) {
        __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
        __m256i w = _mm256_cvtepu8_epi16(v);
        _mm256_storeu_si256((__m256i *)(void *)(d + i), w);
        i += 16u;
    }
#elif MSTR_SIMD_SSE2
    {
        __m128i zero = _mm_setzero_si128();
        while (n - i >= 16u) {
            __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
            _mm_storeu_si128((__m128i *)(void *)(d + i), _mm_unpacklo_epi8(v, zero));
            _mm_storeu_si128((__m128i *)(void *)(d + i + 8u), _mm_unpackhi_epi8(v, zero));
            i += 16u;
        }
    }
#elif MSTR_SIMD_NEON
    while (n - i >= 16u) {
        uint8x16_t v = vld1q_u8((const uint8_t *)(p + i));
        vst1q_u16(d + i, vmovl_u8(vget_low_u8(v)));
        vst1q_u16(d + i + 8u, vmovl_u8(vget_high_u8(v)));
        i += 16u;
    }
#endif
    for (; i < n; i++) d[i] = (uint16_t)(unsigned char)p[i];
}

static size_t u16_ascii_prefix_len_(const uint16_t *p, size_t n)
{
    size_t i = 0u;
#if MSTR_SIMD_AVX2
    {
        __m256i hi = _mm256_set1_epi16((short)0xFF80);
        while (n - i >= 16u) {
            __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)(p + i));
            if (!_mm256_testz_si256(v, hi)) break;
            i += 16u;
        }
    }
#elif MSTR_SIMD_SSE2
    {
        __m128i hi = _mm_set1_epi16((short)0xFF80);
        __m128i zero = _mm_setzero_si128();
        while (n - i >= 8u) {
            __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
            if (_mm_movemask_epi8(_mm_cmpeq_epi16(_mm_and_si128(v, hi), zero)) != 0xFFFF) break;
            i += 8u;
        }
    }
#elif MSTR_SIMD_NEON
    while (n - i >= 8u) {
        uint16x8_t v = vld1q_u16(p + i);
        if (vmaxvq_u16(v) >= 0x80u) break;
        i += 8u;
    }
#endif
    while (i < n && p[i] < 0x80u) i++;
    return i;
}

static void u16_narrow_ascii_(const uint16_t *p, char *d, size_t n)
{
    size_t i = 0u;
#if MSTR_SIMD_AVX2
    while (n - i >= 16u) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(const void *)(p + i));
        __m256i pk = _mm256_packus_epi16(v, v);
        __m256i perm = _mm256_permute4x64_epi64(pk, 0xD8);
        _mm_storeu_si128((__m128i *)(void *)(d + i), _mm256_castsi256_si128(perm));
        i += 16u;
    }
#elif MSTR_SIMD_SSE2
    while (n - i >= 8u) {
        __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
        __m128i pk = _mm_packus_epi16(v, v);
        _mm_storel_epi64((__m128i *)(void *)(d + i), pk);
        i += 8u;
    }
#elif MSTR_SIMD_NEON
    while (n - i >= 8u) {
        uint16x8_t v = vld1q_u16(p + i);
        vst1_u8((uint8_t *)(d + i), vqmovn_u16(v));
        i += 8u;
    }
#endif
    for (; i < n; i++) d[i] = (char)(unsigned char)p[i];
}

uint16_t *mstr_u8_to_utf16(mstr s, size_t *out_len)
{
    const char *p = mstr_ptr(&s);
    size_t n = mstr_len_p_(&s);
    size_t ascii, u16_len, pos, adv;
    uint16_t *out, *d;
    int ok;

    if (n == 0u) {
        out = (uint16_t *)mstr_scope_alloc(sizeof(uint16_t));
        out[0] = 0u;
        if (out_len) *out_len = 0u;
        return out;
    }

    ascii = u8_ascii_prefix_simd_(p, n);
    if (ascii == n) {
        out = (uint16_t *)mstr_scope_alloc(mul_(add_(n, 1u), sizeof(uint16_t)));
        u8_widen_ascii_(p, out, n);
        out[n] = 0u;
        if (out_len) *out_len = n;
        return out;
    }

    u16_len = ascii;
    pos = ascii;
    while (pos < n) {
        if ((unsigned char)p[pos] < 0x80u) {
            u16_len++;
            pos++;
        } else {
            uint32_t cp = mstr_u8_decode(p + pos, n - pos, &adv, &ok);
            u16_len += (cp > 0xFFFFu) ? 2u : 1u;
            pos += adv;
        }
    }

    out = (uint16_t *)mstr_scope_alloc(mul_(add_(u16_len, 1u), sizeof(uint16_t)));
    if (ascii > 0u) u8_widen_ascii_(p, out, ascii);
    d = out + ascii;
    pos = ascii;
    while (pos < n) {
        if ((unsigned char)p[pos] < 0x80u) {
            *d++ = (uint16_t)(unsigned char)p[pos++];
        } else {
            uint32_t cp = mstr_u8_decode(p + pos, n - pos, &adv, &ok);
            if (cp <= 0xFFFFu) {
                *d++ = (uint16_t)cp;
            } else {
                uint32_t v = cp - 0x10000u;
                *d++ = (uint16_t)(0xD800u | (v >> 10u));
                *d++ = (uint16_t)(0xDC00u | (v & 0x3FFu));
            }
            pos += adv;
        }
    }
    *d = 0u;
    if (out_len) *out_len = u16_len;
    return out;
}

mstr mstr_from_utf16(const uint16_t *p, size_t len)
{
    size_t ascii, u8_len, i;
    mstr out;
    char *d;

#ifdef MSTR_CHECKED
    if (!p && len > 0u) mstr_fail_(0, 0, "mstr_from_utf16: null pointer");
#endif
    if (len == 0u) return mstr_empty();

    ascii = u16_ascii_prefix_len_(p, len);
    if (ascii == len) {
        d = new_(len, &out);
        u16_narrow_ascii_(p, d, len);
        return out;
    }

    u8_len = ascii;
    i = ascii;
    while (i < len) {
        uint16_t u = p[i];
        if (u < 0x80u) {
            u8_len = add_(u8_len, 1u);
            i++;
        } else if (u < 0x800u) {
            u8_len = add_(u8_len, 2u);
            i++;
        } else if (u < 0xD800u || u > 0xDFFFu) {
            u8_len = add_(u8_len, 3u);
            i++;
        } else if (u <= 0xDBFFu && i + 1u < len && p[i + 1u] >= 0xDC00u && p[i + 1u] <= 0xDFFFu) {
            u8_len = add_(u8_len, 4u);
            i += 2u;
        } else {
            u8_len = add_(u8_len, 3u);
            i++;
        }
    }

    d = new_(u8_len, &out);
    if (ascii > 0u) u16_narrow_ascii_(p, d, ascii);
    d += ascii;
    i = ascii;
    while (i < len) {
        uint16_t u = p[i];
        if (u < 0x80u) {
            *d++ = (char)(unsigned char)u;
            i++;
        } else if (u < 0x800u) {
            *d++ = (char)(0xC0u | (u >> 6u));
            *d++ = (char)(0x80u | (u & 0x3Fu));
            i++;
        } else if (u < 0xD800u || u > 0xDFFFu) {
            *d++ = (char)(0xE0u | (u >> 12u));
            *d++ = (char)(0x80u | ((u >> 6u) & 0x3Fu));
            *d++ = (char)(0x80u | (u & 0x3Fu));
            i++;
        } else if (u <= 0xDBFFu && i + 1u < len && p[i + 1u] >= 0xDC00u && p[i + 1u] <= 0xDFFFu) {
            uint32_t cp = 0x10000u + ((((uint32_t)u - 0xD800u) << 10u) | ((uint32_t)p[i + 1u] - 0xDC00u));
            *d++ = (char)(0xF0u | (cp >> 18u));
            *d++ = (char)(0x80u | ((cp >> 12u) & 0x3Fu));
            *d++ = (char)(0x80u | ((cp >> 6u) & 0x3Fu));
            *d++ = (char)(0x80u | (cp & 0x3Fu));
            i += 2u;
        } else {
            *d++ = (char)0xEF;
            *d++ = (char)0xBF;
            *d++ = (char)0xBD;
            i++;
        }
    }
    return out;
}

/* Fused pipeline: results slide down over their dead inputs */

/* Is p inside arena bytes allocated after the bookmark (b, off)? */
static int above_mark(const tstate *t, const chunk *b, size_t off, const char *p)
{
    const chunk *c;
    for (c = t->cur; c; c = c->prev) {
        uintptr_t lo = (uintptr_t)((const char *)c + CHUNK_HDR) + (c == b ? off : 0u);
        uintptr_t hi = (uintptr_t)((const char *)c + CHUNK_HDR) + c->used;
        if ((uintptr_t)p >= lo && (uintptr_t)p < hi) return 1;
        if (c == b) break;
    }
    return 0;
}

static void pipe_validate_scope_(const tstate *t, const mstr_pipe_t *p, const char *fn)
{
    char msg[192];
    if (!p) {
        snprintf(msg, sizeof msg, "%s: null pointer", fn);
        mstr_fail_(0, 0, msg);
    }
    if (p->serial == 0) {
        snprintf(msg, sizeof msg, "%s: invalid or uninitialized pipeline", fn);
        mstr_fail_(0, 0, msg);
    }
    if (p->depth > t->depth || t->frames[p->depth].serial != p->serial) {
#ifdef MSTR_CHECKED
        if (t->ring[p->serial % RING_SIZE].serial == p->serial) {
            const ringent *re = &t->ring[p->serial % RING_SIZE];
            snprintf(msg, sizeof msg, "%s: pipeline used after enclosing scope ended (depth %u)", fn, p->depth);
            mstr_fail_(re->file, re->line, msg);
        }
#endif
        snprintf(msg, sizeof msg,
                 "%s: pipeline used after enclosing scope ended, or on a different thread (depth %u, serial %llu)",
                 fn, p->depth, (unsigned long long)p->serial);
        mstr_fail_(0, 0, msg);
    }
    if (t->depth != p->depth) {
        snprintf(msg, sizeof msg, "%s: cross-scope pipeline misuse (started at depth %u, used at depth %u)",
                 fn, p->depth, t->depth);
        mstr_fail_(t->frames[t->depth].file, t->frames[t->depth].line, msg);
    }
}

static mstr pipe_commit_at_(tstate *t, chunk **mark_chunk, size_t *mark_off, mstr r, const char *op_name)
{
    chunk *b = *mark_chunk, *c, *pool;
    unsigned st = mstr_state(&r);
    size_t n = 0, sz, boff = *mark_off, old_used = 0;
    const char *src = 0;
    char *dest;
    int copy = 0;
    if ((st == MSTR_REGION || st == MSTR_VIEW) && !mstr_is_box_view_(&r) && mstr_serial_(&r) != 0) {
        src = mstr_ptr(&r);
        n = mstr_len(r);
        copy = above_mark(t, b, boff, src);
    }
    pool = rewind_detach(t, b, boff, &old_used); /* drops the dead input and all step temporaries */
    if (!copy) { /* SSO, STATIC, or bytes that live below the mark: nothing to keep */
        asan_poison_rewound_(b, boff, old_used, 0, 0);
        release_list(t, pool);
        return r;
    }
    sz = round8(add_(n, 1u));
    enforce_noalloc_(t, op_name);
    enforce_budget_at_(t, t->depth, sz, t->live_bytes, 0, 0, op_name);
    c = t->cur;
    if (!c || c->cap - c->used < sz) { /* no room at the mark: continue in a fresh chunk */
        chunk *nc = chunk_take(t, sz, &pool);
        nc->prev = c;
        t->cur = c = nc;
        *mark_chunk = nc;
        *mark_off = 0;
    }
    dest = cdata(c) + c->used;
    MSTR_ASAN_UNPOISON_(dest, add_(n, 1u));
    if (dest != src) memmove(dest, src, n); /* overlap-safe; the source stays intact in `pool` until now */
    dest[n] = '\0';
    c->used += sz;
    t->live_bytes += sz;
    asan_poison_rewound_(b, boff, old_used, c, sz);
    release_list(t, pool);
    return mstr_make_long_(MSTR_REGION, dest, n, t->depth, t->frames[t->depth].serial);
}

static int pipe_op_is_fusible_(mstr_xf_kind k)
{
    return k == MSTR_XF_TRIM_ || k == MSTR_XF_SLICE_ || k == MSTR_XF_CASE_ || k == MSTR_XF_REPL1_;
}

static int pipe_op_is_pull_compat_(mstr_xf_kind k)
{
    return k == MSTR_XF_CASE_ || k == MSTR_XF_REPL1_ || k == MSTR_XF_SLICE_ ||
           k == MSTR_XF_CAT_ || k == MSTR_XF_REPEAT_;
}

static void pipe_copy_mapped_(char *d, const char *s, size_t n, int has_map, const unsigned char *map)
{
    size_t i = 0u;
    if (!n) return;
    if (!has_map) {
        memcpy(d, s, n);
        return;
    }
    for (; i + 4u <= n; i += 4u) {
        d[i] = (char)map[(unsigned char)s[i]];
        d[i + 1u] = (char)map[(unsigned char)s[i + 1u]];
        d[i + 2u] = (char)map[(unsigned char)s[i + 2u]];
        d[i + 3u] = (char)map[(unsigned char)s[i + 3u]];
    }
    for (; i < n; i++) d[i] = (char)map[(unsigned char)s[i]];
}

static void pipe_lut_apply_case_(unsigned char *map, mstr_ascii_case mode)
{
    unsigned c;
    unsigned char lo_ch = (mode == MSTR_ASCII_UPPER) ? (unsigned char)'a' : (unsigned char)'A';
    for (c = 0u; c < 256u; c++) {
        if ((unsigned)(map[c] - lo_ch) < 26u) map[c] ^= 0x20u;
    }
}

static void pipe_fused_analyze_(mstr cur, const mstr_xf_op *ops, unsigned count,
                                size_t *out_lo, size_t *out_hi, int *out_has_map,
                                unsigned char *map)
{
    const char *base = mstr_ptr(&cur);
    size_t lo = 0u, hi = mstr_len(cur);
    int has_map = 0;
    unsigned k, c;

    for (c = 0u; c < 256u; c++) map[c] = (unsigned char)c;

    for (k = 0u; k < count; k++) {
        const mstr_xf_op *op = &ops[k];
        if (op->kind == MSTR_XF_TRIM_) {
            if (!has_map) {
                size_t tb = 0u, te = 0u;
                trim_bounds_(base + lo, hi - lo, op->a, op->b, &tb, &te);
                hi = lo + te;
                lo += tb;
            } else {
                if (op->a) while (lo < hi && is_ws_((char)map[(unsigned char)base[lo]])) lo++;
                if (op->b) while (hi > lo && is_ws_((char)map[(unsigned char)base[hi - 1u]])) hi--;
            }
        } else if (op->kind == MSTR_XF_SLICE_) {
            size_t cur_len = hi - lo;
            if (op->u0 > op->u1 || op->u1 > cur_len) {
                mstr_fail_(op->file, op->line, "mstr_slice: range out of bounds");
            }
            hi = lo + op->u1;
            lo += op->u0;
        } else if (op->kind == MSTR_XF_CASE_) {
            if (k + 1u < count && ops[k + 1u].kind == MSTR_XF_CASE_) continue;
            pipe_lut_apply_case_(map, (mstr_ascii_case)op->a);
            has_map = 1;
        } else if (op->kind == MSTR_XF_REPL1_) {
            unsigned char f1 = (unsigned char)op->a;
            unsigned char t1 = (unsigned char)op->b;
            if (f1 == t1) continue;
            for (c = 0u; c < 256u; c++) {
                if (map[c] == f1) map[c] = t1;
            }
            has_map = 1;
        }
    }
    *out_lo = lo;
    *out_hi = hi;
    *out_has_map = has_map;
}

static mstr pipe_exec_fused_run_(mstr cur, const mstr_xf_op *ops, unsigned count)
{
    enum {
        PIPE_MAP_NONE_ = 0,
        PIPE_MAP_CASE_,
        PIPE_MAP_REPL1_,
        PIPE_MAP_CASE_REPL1_,
        PIPE_MAP_LUT_
    } map_shape = PIPE_MAP_NONE_;
    mstr_ascii_case simple_case = MSTR_ASCII_KEEP;
    unsigned char simple_f = 0, simple_t = 0;
    unsigned char map[256];
    int has_map = 0;
    const char *base = mstr_ptr(&cur);
    size_t lo = 0, hi = mstr_len(cur), out_len, first, j;
    unsigned k, c;

    for (c = 0; c < 256u; c++) map[c] = (unsigned char)c;

    for (k = 0; k < count; k++) {
        const mstr_xf_op *op = &ops[k];
        if (op->kind == MSTR_XF_TRIM_) {
            if (!has_map) {
                size_t tb = 0, te = 0;
                trim_bounds_(base + lo, hi - lo, op->a, op->b, &tb, &te);
                hi = lo + te;
                lo += tb;
            } else {
                if (op->a) while (lo < hi && is_ws_((char)map[(unsigned char)base[lo]])) lo++;
                if (op->b) while (hi > lo && is_ws_((char)map[(unsigned char)base[hi - 1u]])) hi--;
            }
        } else if (op->kind == MSTR_XF_SLICE_) {
            size_t cur_len = hi - lo;
            if (op->u0 > op->u1 || op->u1 > cur_len) {
                mstr_fail_(op->file, op->line, "mstr_slice: range out of bounds");
            }
            hi = lo + op->u1;
            lo += op->u0;
        } else if (op->kind == MSTR_XF_CASE_) {
            /* Adjacent ASCII case ops collapse to the last one in the run. */
            if (k + 1u < count && ops[k + 1u].kind == MSTR_XF_CASE_) continue;
            pipe_lut_apply_case_(map, (mstr_ascii_case)op->a);
            has_map = 1;
            if (map_shape == PIPE_MAP_NONE_ || map_shape == PIPE_MAP_CASE_) {
                map_shape = PIPE_MAP_CASE_;
                simple_case = (mstr_ascii_case)op->a;
            } else {
                map_shape = PIPE_MAP_LUT_;
            }
        } else if (op->kind == MSTR_XF_REPL1_) {
            unsigned char f1 = (unsigned char)op->a;
            unsigned char t1 = (unsigned char)op->b;
            if (f1 == t1) continue;
            for (c = 0; c < 256u; c++) {
                if (map[c] == f1) map[c] = t1;
            }
            has_map = 1;
            if (map_shape == PIPE_MAP_NONE_) {
                map_shape = PIPE_MAP_REPL1_;
                simple_f = f1;
                simple_t = t1;
            } else if (map_shape == PIPE_MAP_CASE_) {
                map_shape = PIPE_MAP_CASE_REPL1_;
                simple_f = f1;
                simple_t = t1;
            } else {
                map_shape = PIPE_MAP_LUT_;
            }
        }
    }

    out_len = hi - lo;
    if (out_len == 0u) return mstr_empty();
    if (out_len <= MSTR_SSO_MAX) {
        mstr out = mstr_empty();
        if (!has_map) {
            mstr_copy_small_(out.b, base + lo, out_len);
        } else {
            for (j = 0; j < out_len; j++) out.b[j] = map[(unsigned char)base[lo + j]];
        }
        out.b[MSTR_TAG_] = (unsigned char)(out_len << 2);
        return out;
    }

    if (!has_map) return mstr_sub_(&cur, lo, out_len);

    if (map_shape == PIPE_MAP_CASE_) {
        unsigned char lo_ch = (simple_case == MSTR_ASCII_UPPER) ? (unsigned char)'a' : (unsigned char)'A';
        first = casemap_find_(base + lo, out_len, lo_ch);
        if (first == out_len) return mstr_sub_(&cur, lo, out_len);
        {
            mstr out;
            char *d = new_(out_len, &out);
            if (first) memcpy(d, base + lo, first);
            casemap_apply_(base + lo + first, d + first, out_len - first, lo_ch);
            return out;
        }
    }

    if (map_shape == PIPE_MAP_REPL1_) {
        first = trim_case_replace_1b_find_(base + lo, out_len, MSTR_ASCII_KEEP, simple_f, simple_t);
        if (first == out_len) return mstr_sub_(&cur, lo, out_len);
        {
            mstr out;
            char *d = new_(out_len, &out);
            if (first) memcpy(d, base + lo, first);
            simd_replace_byte_(base + lo + first, d + first, out_len - first, simple_f, simple_t);
            return out;
        }
    }

    if (map_shape == PIPE_MAP_CASE_REPL1_) {
        first = trim_case_replace_1b_find_(base + lo, out_len, simple_case, simple_f, simple_t);
        if (first == out_len) return mstr_sub_(&cur, lo, out_len);
        {
            mstr out;
            char *d = new_(out_len, &out);
            if (first) memcpy(d, base + lo, first);
            trim_case_replace_1b_apply_(base + lo + first, d + first, out_len - first,
                                        simple_case, simple_f, simple_t);
            return out;
        }
    }

    first = out_len;
    for (j = 0; j < out_len; j++) {
        unsigned char ch = (unsigned char)base[lo + j];
        if (map[ch] != ch) { first = j; break; }
    }
    if (first == out_len) return mstr_sub_(&cur, lo, out_len);

    {
        mstr out;
        char *d = new_(out_len, &out);
        if (first) memcpy(d, base + lo, first);
        pipe_copy_mapped_(d + first, base + lo + first, out_len - first, 1, map);
        return out;
    }
}

mstr_pipe_t mstr_pipe_begin_(mstr x)
{
    tstate *t = ts_get();
    mstr_pipe_t p;
    MSTR_VALIDATE_(&x);
    p.chunk = t->cur;
    p.off = t->cur ? t->cur->used : 0;
    p.serial = t->frames[t->depth].serial;
    p.depth = t->depth;
    p.nops = 0;
    p.queued = 0;
    p.v = x;
    return p;
}

static mstr_xf_op *pipe_push_slot_(mstr_pipe_t *p, const char *fn)
{
    tstate *t = ts_get();
    mstr_xf_op *op;
    pipe_validate_scope_(t, p, fn);
    if (p->nops >= MSTR_PIPE_MAX_) mstr_fail_(0, 0, "mstr_pipe: descriptor count exceeds maximum of 10");
    op = &p->ops[p->nops++];
    memset(op, 0, sizeof *op);
    p->queued = 1;
    return op;
}

mstr mstr_pipe_push_trim_(mstr_pipe_t *p, int left, int right)
{
    mstr_xf_op *op = pipe_push_slot_(p, "mstr_pipe_push_trim_");
    op->kind = MSTR_XF_TRIM_;
    op->a = left;
    op->b = right;
    return mstr_empty();
}

mstr mstr_pipe_push_slice_(mstr_pipe_t *p, size_t begin, size_t end, const char *file, int line)
{
    mstr_xf_op *op = pipe_push_slot_(p, "mstr_pipe_push_slice_");
    op->kind = MSTR_XF_SLICE_;
    op->u0 = begin;
    op->u1 = end;
    op->file = file;
    op->line = line;
    return mstr_empty();
}

mstr mstr_pipe_push_case_(mstr_pipe_t *p, mstr_ascii_case mode)
{
    mstr_xf_op *op = pipe_push_slot_(p, "mstr_pipe_push_case_");
    op->kind = MSTR_XF_CASE_;
    op->a = (int)mode;
    return mstr_empty();
}

mstr mstr_pipe_push_repl_(mstr_pipe_t *p, mstr from, mstr to, int all)
{
    mstr_xf_op *op = pipe_push_slot_(p, "mstr_pipe_push_repl_");
    MSTR_VALIDATE_(&from);
    MSTR_VALIDATE_(&to);
    if (all && mstr_len(from) == 1u && mstr_len(to) == 1u) {
        op->kind = MSTR_XF_REPL1_;
        op->a = (int)(unsigned char)mstr_ptr(&from)[0];
        op->b = (int)(unsigned char)mstr_ptr(&to)[0];
    } else {
        op->kind = MSTR_XF_REPL_;
        op->a = all;
        op->s0 = from;
        op->s1 = to;
    }
    return mstr_empty();
}

mstr mstr_pipe_push_cat_(mstr_pipe_t *p, mstr suffix)
{
    mstr_xf_op *op = pipe_push_slot_(p, "mstr_pipe_push_cat_");
    MSTR_VALIDATE_(&suffix);
    op->kind = MSTR_XF_CAT_;
    op->s0 = suffix;
    return mstr_empty();
}

mstr mstr_pipe_push_repeat_(mstr_pipe_t *p, size_t count)
{
    mstr_xf_op *op = pipe_push_slot_(p, "mstr_pipe_push_repeat_");
    op->kind = MSTR_XF_REPEAT_;
    op->u0 = count;
    return mstr_empty();
}

static void pipe_eval_into_buf_(mstr base_val, const mstr_xf_op *ops, const size_t *lens,
                                unsigned k, size_t req_b, size_t req_e,
                                char *d, int has_map, const unsigned char *map)
{
    const mstr_xf_op *op;
    size_t need = req_e - req_b;
    if (need == 0u) return;
    if (k == 0u) {
        pipe_copy_mapped_(d, mstr_ptr(&base_val) + req_b, need, has_map, map);
        return;
    }
    op = &ops[k - 1u];

    if (op->kind == MSTR_XF_SLICE_) {
        pipe_eval_into_buf_(base_val, ops, lens, k - 1u, op->u0 + req_b, op->u0 + req_e, d, has_map, map);
        return;
    }
    if (op->kind == MSTR_XF_CASE_ || op->kind == MSTR_XF_REPL1_) {
        unsigned char map2[256];
        unsigned c, j;
        unsigned run_start = k - 1u;
        int changed = 0;
        while (run_start > 0u &&
               (ops[run_start - 1u].kind == MSTR_XF_CASE_ || ops[run_start - 1u].kind == MSTR_XF_REPL1_)) {
            run_start--;
        }
        for (c = 0u; c < 256u; c++) map2[c] = (unsigned char)c;
        /* Forward-compose ops[run_start .. k - 1] into map2, collapsing adjacent case ops. */
        for (j = run_start; j < k; j++) {
            const mstr_xf_op *mop = &ops[j];
            if (mop->kind == MSTR_XF_CASE_) {
                if (j + 1u < k && ops[j + 1u].kind == MSTR_XF_CASE_) continue;
                pipe_lut_apply_case_(map2, (mstr_ascii_case)mop->a);
                changed = 1;
            } else {
                unsigned char f1 = (unsigned char)mop->a;
                unsigned char t1 = (unsigned char)mop->b;
                if (f1 == t1) continue;
                for (c = 0u; c < 256u; c++) {
                    if (map2[c] == f1) map2[c] = t1;
                }
                changed = 1;
            }
        }
        if (!changed) {
            pipe_eval_into_buf_(base_val, ops, lens, run_start, req_b, req_e, d, has_map, map);
            return;
        }
        if (has_map) {
            for (c = 0u; c < 256u; c++) map2[c] = map[map2[c]];
        }
        pipe_eval_into_buf_(base_val, ops, lens, run_start, req_b, req_e, d, 1, map2);
        return;
    }
    if (op->kind == MSTR_XF_CAT_) {
        size_t left_len = lens[k - 1u];
        if (req_e <= left_len) {
            pipe_eval_into_buf_(base_val, ops, lens, k - 1u, req_b, req_e, d, has_map, map);
        } else if (req_b >= left_len) {
            pipe_copy_mapped_(d, mstr_ptr(&op->s0) + (req_b - left_len), need, has_map, map);
        } else {
            size_t ln = left_len - req_b;
            pipe_eval_into_buf_(base_val, ops, lens, k - 1u, req_b, left_len, d, has_map, map);
            pipe_copy_mapped_(d + ln, mstr_ptr(&op->s0), req_e - left_len, has_map, map);
        }
        return;
    }
    if (op->kind == MSTR_XF_REPEAT_) {
        size_t unit_len = lens[k - 1u];
        size_t start_off = req_b % unit_len;
        if (need <= unit_len - start_off) {
            pipe_eval_into_buf_(base_val, ops, lens, k - 1u, start_off, start_off + need, d, has_map, map);
        } else if (need < unit_len) {
            size_t first_n = unit_len - start_off;
            pipe_eval_into_buf_(base_val, ops, lens, k - 1u, start_off, unit_len, d, has_map, map);
            pipe_eval_into_buf_(base_val, ops, lens, k - 1u, 0u, need - first_n, d + first_n, has_map, map);
        } else {
            size_t first_n = unit_len - start_off;
            size_t pos = unit_len;
            pipe_eval_into_buf_(base_val, ops, lens, k - 1u, start_off, unit_len, d, has_map, map);
            if (start_off > 0u) {
                pipe_eval_into_buf_(base_val, ops, lens, k - 1u, 0u, start_off, d + first_n, has_map, map);
            }
            while (pos < need) {
                size_t chunk_n = (pos < need - pos) ? pos : (need - pos);
                memcpy(d + pos, d, chunk_n);
                pos += chunk_n;
            }
        }
        return;
    }
    mstr_fail_(0, 0, "mstr_pipe: unsupported descriptor in demand slice");
}

static size_t pipe_pull_compute_lens_(mstr base_val, const mstr_xf_op *ops, unsigned count,
                                      size_t *lens)
{
    unsigned k;
    lens[0] = mstr_len(base_val);
    for (k = 0u; k < count; k++) {
        const mstr_xf_op *op = &ops[k];
        if (op->kind == MSTR_XF_CASE_ || op->kind == MSTR_XF_REPL1_) {
            lens[k + 1u] = lens[k];
        } else if (op->kind == MSTR_XF_SLICE_) {
            if (op->u0 > op->u1 || op->u1 > lens[k]) {
                mstr_fail_(op->file, op->line, "mstr_slice: range out of bounds");
            }
            lens[k + 1u] = op->u1 - op->u0;
        } else if (op->kind == MSTR_XF_CAT_) {
            lens[k + 1u] = add_(lens[k], mstr_len(op->s0));
        } else if (op->kind == MSTR_XF_REPEAT_) {
            lens[k + 1u] = mul_(lens[k], op->u0);
        } else {
            mstr_fail_(0, 0, "mstr_pipe: unsupported descriptor in length pass");
        }
    }
    return lens[count];
}

static mstr pipe_exec_pull_slice_(mstr base_val, const mstr_xf_op *ops, unsigned count)
{
    size_t lens[MSTR_PIPE_MAX_ + 1u];
    size_t out_len = pipe_pull_compute_lens_(base_val, ops, count, lens);
    mstr out;
    char *d;
    if (out_len == 0u) return mstr_empty();
    if (out_len <= MSTR_SSO_MAX) {
        out = mstr_empty();
        d = (char *)out.b;
        out.b[MSTR_TAG_] = (unsigned char)(out_len << 2);
    } else {
        d = new_(out_len, &out);
    }
    pipe_eval_into_buf_(base_val, ops, lens, count, 0u, out_len, d, 0, 0);
    return out;
}

enum { PIPE_REPL_RING_CAP_ = 64u };

typedef struct pipe_repl_stage {
    const char *fp, *tp;
    size_t fl, tl;
    unsigned char f1, t1;
    int all;
    int done;
    int changed;
    unsigned head, len;
    unsigned char ring[PIPE_REPL_RING_CAP_];
} pipe_repl_stage;

enum {
    MSTR_TILE_16K_ = 16384u,
    MSTR_TILE_32K_ = 32768u,
    MSTR_TILE_64K_ = 65536u,
    MSTR_TILE_THRESHOLD_ = 262144u
};

enum {
    PIPE_REPL_MODE_SIZE_ = 0,
    PIPE_REPL_MODE_EMIT_ = 1,
    PIPE_REPL_MODE_EQ_ = 2,
    PIPE_REPL_MODE_FIND_ = 3
};

typedef struct pipe_repl_ctx {
    pipe_repl_stage *stages;
    unsigned nstages;
    int emit;
    int abort;
    int trim_left;
    int trim_right;
    int trim_leading_done;
    size_t pending_ws;
    size_t out_len;
    char *out_buf;
    const char *eq_target;
    size_t out_pos;
    pipe_repl_stage find_stage;
    size_t find_hit;
} pipe_repl_ctx;

static int pipe_op_is_repl_chainable_(const mstr_xf_op *op)
{
    if (op->kind == MSTR_XF_REPL1_) return 1;
    if (op->kind == MSTR_XF_REPL_) return mstr_len(op->s0) <= PIPE_REPL_RING_CAP_;
    return 0;
}

static inline void pipe_repl_ring_append_(pipe_repl_stage *s, const char *p, size_t take)
{
    unsigned tail = (s->head + s->len) & (PIPE_REPL_RING_CAP_ - 1u);
    unsigned first = PIPE_REPL_RING_CAP_ - tail;
    if (take <= first) {
        memcpy(&s->ring[tail], p, take);
    } else {
        memcpy(&s->ring[tail], p, first);
        memcpy(&s->ring[0], p + first, take - first);
    }
    s->len += (unsigned)take;
}

static inline int pipe_repl_ring_eq_(const pipe_repl_stage *s)
{
    unsigned first = PIPE_REPL_RING_CAP_ - s->head;
    if (s->fl <= first) {
        return memcmp(&s->ring[s->head], s->fp, s->fl) == 0;
    }
    return memcmp(&s->ring[s->head], s->fp, first) == 0 &&
           memcmp(&s->ring[0], s->fp + first, s->fl - first) == 0;
}

static void pipe_repl_find_sink_(pipe_repl_ctx *ctx, const char *p, size_t n)
{
    pipe_repl_stage *s = &ctx->find_stage;
    if (n == 0u || ctx->abort) return;
    if (s->len > 0u) {
        unsigned old_rem = s->len;
        while (s->len > 0u && n > 0u) {
            size_t want = s->fl - (size_t)s->len;
            size_t take = (n < want) ? n : want;
            pipe_repl_ring_append_(s, p, take);
            p += take;
            n -= take;
            if ((size_t)s->len < s->fl) return;
            if (pipe_repl_ring_eq_(s)) {
                ctx->find_hit = ctx->out_pos;
                ctx->abort = 1;
                return;
            } else {
                s->head = (s->head + 1u) & (PIPE_REPL_RING_CAP_ - 1u);
                s->len--;
                if (s->len == 0u) s->head = 0u;
                ctx->out_pos++;
                if (--old_rem == 0u) {
                    p -= s->len;
                    n += s->len;
                    s->head = 0u;
                    s->len = 0u;
                    break;
                }
            }
        }
    }
    while (n >= s->fl) {
        size_t hit = (s->fl == 1u) ? simd_find_byte_(p, n, s->f1) : raw_find(p, n, s->fp, s->fl);
        if (hit == MSTR_NPOS) {
            size_t safe = n - (s->fl - 1u);
            if (safe > 0u) {
                ctx->out_pos += safe;
                p += safe;
                n -= safe;
            }
            break;
        }
        ctx->find_hit = ctx->out_pos + hit;
        ctx->abort = 1;
        return;
    }
    if (n > 0u) {
        memcpy(s->ring, p, n);
        s->head = 0u;
        s->len = (unsigned)n;
    }
}

static void pipe_repl_emit_sink_(pipe_repl_ctx *ctx, const char *p, size_t n)
{
    if (n == 0u || ctx->abort) return;
    if (ctx->trim_left && !ctx->trim_leading_done) {
        size_t i = 0u;
        while (i < n && is_ws_(p[i])) i++;
        if (i == n) return;
        ctx->trim_leading_done = 1;
        p += i;
        n -= i;
    }
    if (ctx->emit == PIPE_REPL_MODE_SIZE_) {
        if (ctx->trim_right) {
            size_t k = n;
            while (k > 0u && is_ws_(p[k - 1u])) k--;
            if (k == 0u) {
                ctx->pending_ws = add_(ctx->pending_ws, n);
                return;
            }
            ctx->out_len = add_(ctx->out_len, add_(ctx->pending_ws, k));
            ctx->pending_ws = n - k;
        } else {
            ctx->out_len = add_(ctx->out_len, n);
        }
    } else if (ctx->emit == PIPE_REPL_MODE_EMIT_) {
        size_t rem = ctx->out_len - ctx->out_pos;
        if (n > rem) n = rem;
        if (n == 0u) return;
        memcpy(ctx->out_buf + ctx->out_pos, p, n);
        ctx->out_pos += n;
    } else if (ctx->emit == PIPE_REPL_MODE_EQ_) {
        if (n > ctx->out_len - ctx->out_pos ||
            memcmp(p, ctx->eq_target + ctx->out_pos, n) != 0) {
            ctx->abort = 1;
            return;
        }
        ctx->out_pos += n;
    } else {
        pipe_repl_find_sink_(ctx, p, n);
    }
}

static void pipe_repl_push_stage_(pipe_repl_ctx *ctx, unsigned idx, const char *p, size_t n)
{
    pipe_repl_stage *s;
    if (n == 0u || ctx->abort) return;
    if (idx == ctx->nstages) {
        pipe_repl_emit_sink_(ctx, p, n);
        return;
    }
    s = &ctx->stages[idx];
    if (s->done) {
        pipe_repl_push_stage_(ctx, idx + 1u, p, n);
        return;
    }

    if (s->len > 0u) {
        unsigned old_rem = s->len;
        while (s->len > 0u && n > 0u) {
            size_t want = s->fl - (size_t)s->len;
            size_t take = (n < want) ? n : want;
            pipe_repl_ring_append_(s, p, take);
            p += take;
            n -= take;
            if ((size_t)s->len < s->fl) return;
            if (pipe_repl_ring_eq_(s)) {
                s->head = 0u;
                s->len = 0u;
                s->changed = 1;
                pipe_repl_push_stage_(ctx, idx + 1u, s->tp, s->tl);
                if (!s->all) {
                    s->done = 1;
                    pipe_repl_push_stage_(ctx, idx + 1u, p, n);
                    return;
                }
                break;
            } else {
                unsigned char ch = s->ring[s->head];
                s->head = (s->head + 1u) & (PIPE_REPL_RING_CAP_ - 1u);
                s->len--;
                if (s->len == 0u) s->head = 0u;
                pipe_repl_push_stage_(ctx, idx + 1u, (const char *)&ch, 1u);
                if (--old_rem == 0u) {
                    p -= s->len;
                    n += s->len;
                    s->head = 0u;
                    s->len = 0u;
                    break;
                }
            }
        }
    }

    while (n >= s->fl) {
        size_t hit = (s->fl == 1u) ? simd_find_byte_(p, n, s->f1) : raw_find(p, n, s->fp, s->fl);
        if (hit == MSTR_NPOS) {
            size_t safe = n - (s->fl - 1u);
            if (safe > 0u) {
                pipe_repl_push_stage_(ctx, idx + 1u, p, safe);
                p += safe;
                n -= safe;
            }
            break;
        }
        if (hit > 0u) pipe_repl_push_stage_(ctx, idx + 1u, p, hit);
        s->changed = 1;
        pipe_repl_push_stage_(ctx, idx + 1u, s->tp, s->tl);
        p += hit + s->fl;
        n -= hit + s->fl;
        if (!s->all) {
            s->done = 1;
            pipe_repl_push_stage_(ctx, idx + 1u, p, n);
            return;
        }
    }

    if (n > 0u) {
        memcpy(s->ring, p, n);
        s->head = 0u;
        s->len = (unsigned)n;
    }
}

static void pipe_repl_run_pass_tiled_(pipe_repl_ctx *ctx, const char *sp, size_t sl, size_t tile_size)
{
    unsigned i;
    if (tile_size == 0u || tile_size >= sl) {
        pipe_repl_push_stage_(ctx, 0u, sp, sl);
    } else {
        size_t off;
        for (off = 0u; off < sl && !ctx->abort; off += tile_size) {
            size_t chunk = (sl - off < tile_size) ? (sl - off) : tile_size;
            pipe_repl_push_stage_(ctx, 0u, sp + off, chunk);
        }
    }
    for (i = 0u; i < ctx->nstages && !ctx->abort; i++) {
        pipe_repl_stage *s = &ctx->stages[i];
        if (s->len > 0u) {
            unsigned first = PIPE_REPL_RING_CAP_ - s->head;
            if (first >= s->len) {
                pipe_repl_push_stage_(ctx, i + 1u, (const char *)&s->ring[s->head], s->len);
            } else {
                pipe_repl_push_stage_(ctx, i + 1u, (const char *)&s->ring[s->head], first);
                pipe_repl_push_stage_(ctx, i + 1u, (const char *)&s->ring[0], s->len - first);
            }
            s->head = 0u;
            s->len = 0u;
        }
    }
}

static mstr pipe_exec_fused_repl_run_tiled_(mstr cur, const mstr_xf_op *ops, unsigned count,
                                           int trim_left, int trim_right, size_t tile_size)
{
    pipe_repl_stage stages[MSTR_PIPE_MAX_];
    pipe_repl_ctx ctx;
    const char *sp = mstr_ptr(&cur);
    size_t sl = mstr_len(cur);
    unsigned i;
    int any_changed = 0;
    mstr out;
    char *d;

    for (i = 0u; i < count; i++) {
        const mstr_xf_op *op = &ops[i];
        pipe_repl_stage *s = &stages[i];
        s->head = 0u;
        s->len = 0u;
        s->changed = 0;
        if (op->kind == MSTR_XF_REPL1_) {
            s->f1 = (unsigned char)op->a;
            s->t1 = (unsigned char)op->b;
            s->fp = (const char *)&s->f1;
            s->tp = (const char *)&s->t1;
            s->fl = 1u;
            s->tl = 1u;
            s->all = 1;
            s->done = (s->f1 == s->t1);
        } else {
            s->fp = mstr_ptr(&op->s0);
            s->tp = mstr_ptr(&op->s1);
            s->fl = mstr_len(op->s0);
            s->tl = mstr_len(op->s1);
            s->f1 = s->fl ? (unsigned char)s->fp[0] : 0u;
            s->t1 = s->tl ? (unsigned char)s->tp[0] : 0u;
            s->all = op->a;
            s->done = (s->fl == 0u || (s->fl == s->tl && memcmp(s->fp, s->tp, s->fl) == 0));
        }
    }

    /* Pass 1: zero-write sizing pass with overflow-checked length accumulation */
    ctx.stages = stages;
    ctx.nstages = count;
    ctx.emit = PIPE_REPL_MODE_SIZE_;
    ctx.abort = 0;
    ctx.trim_left = trim_left;
    ctx.trim_right = trim_right;
    ctx.trim_leading_done = 0;
    ctx.pending_ws = 0u;
    ctx.out_len = 0u;
    ctx.out_buf = 0;
    ctx.eq_target = 0;
    ctx.out_pos = 0u;
    ctx.find_hit = MSTR_NPOS;
    pipe_repl_run_pass_tiled_(&ctx, sp, sl, tile_size);

    for (i = 0u; i < count; i++) {
        if (stages[i].changed) { any_changed = 1; break; }
    }
    if (!any_changed) {
        if (!trim_left && !trim_right) return cur;
        {
            size_t tb = 0u, te = 0u;
            trim_bounds_(sp, sl, trim_left, trim_right, &tb, &te);
            return mstr_sub_(&cur, tb, te - tb);
        }
    }
    if (ctx.out_len == 0u) return mstr_empty();

    /* Allocate final output buffer once */
    d = new_(ctx.out_len, &out);

    /* Pass 2: fused emission into the single output buffer */
    for (i = 0u; i < count; i++) {
        pipe_repl_stage *s = &stages[i];
        s->head = 0u;
        s->len = 0u;
        s->done = (s->fl == 0u || (s->fl == s->tl && memcmp(s->fp, s->tp, s->fl) == 0));
    }
    ctx.emit = PIPE_REPL_MODE_EMIT_;
    ctx.abort = 0;
    ctx.trim_leading_done = 0;
    ctx.pending_ws = 0u;
    ctx.out_buf = d;
    ctx.eq_target = 0;
    ctx.out_pos = 0u;
    pipe_repl_run_pass_tiled_(&ctx, sp, sl, tile_size);
    return out;
}

static mstr pipe_exec_fused_repl_run_(mstr cur, const mstr_xf_op *ops, unsigned count,
                                     int trim_left, int trim_right)
{
    size_t sl = mstr_len(cur);
    size_t tile_size = (sl > MSTR_TILE_THRESHOLD_) ? (size_t)MSTR_TILE_64K_ : 0u;
    return pipe_exec_fused_repl_run_tiled_(cur, ops, count, trim_left, trim_right, tile_size);
}

mstr mstr_pipe_flush_(mstr_pipe_t *p)
{
    tstate *t = ts_get();
    unsigned nops, idx = 0;
    chunk *arg_chunk;
    size_t arg_off;
    mstr cur;
    pipe_validate_scope_(t, p, "mstr_pipe_flush_");
    p->queued = 0;
    nops = p->nops;
    if (nops == 0u) return p->v;

    /* Preserve any step arguments allocated above p->off until all ops finish. */
    arg_chunk = t->cur;
    arg_off = t->cur ? t->cur->used : 0u;
    cur = p->v;

    /* Push leading trim/slice operations directly onto the input range (0 alloc). */
    {
        size_t in_b = 0u, in_e = mstr_len(cur);
        const char *in_p = mstr_ptr(&cur);
        while (idx < nops && (p->ops[idx].kind == MSTR_XF_TRIM_ || p->ops[idx].kind == MSTR_XF_SLICE_)) {
            const mstr_xf_op *op = &p->ops[idx];
            if (op->kind == MSTR_XF_TRIM_) {
                size_t tb = 0u, te = 0u;
                trim_bounds_(in_p + in_b, in_e - in_b, op->a, op->b, &tb, &te);
                in_e = in_b + te;
                in_b += tb;
            } else {
                size_t clen = in_e - in_b;
                if (op->u0 > op->u1 || op->u1 > clen) {
                    mstr_fail_(op->file, op->line, "mstr_slice: range out of bounds");
                }
                in_e = in_b + op->u1;
                in_b += op->u0;
            }
            idx++;
        }
        if (in_b > 0u || in_e < mstr_len(cur)) cur = mstr_sub_(&cur, in_b, in_e - in_b);
    }

    while (idx < nops) {
        const mstr_xf_op *op = &p->ops[idx];
        unsigned pull_end = idx, last_slice = nops;
        if (pipe_op_is_pull_compat_(op->kind)) {
            while (pull_end < nops && pipe_op_is_pull_compat_(p->ops[pull_end].kind)) {
                if (p->ops[pull_end].kind == MSTR_XF_SLICE_) last_slice = pull_end;
                pull_end++;
            }
        }
        if (last_slice < nops) {
            cur = pipe_exec_pull_slice_(cur, &p->ops[idx], last_slice + 1u - idx);
            idx = last_slice + 1u;
        } else if (op->kind == MSTR_XF_TRIM_ && op->a && op->b &&
                   idx + 2u < nops && p->ops[idx + 1u].kind == MSTR_XF_CASE_ &&
                   p->ops[idx + 2u].kind == MSTR_XF_REPL_ && p->ops[idx + 2u].a) {
            cur = mstr_trim_case_replace_all(cur, (mstr_ascii_case)p->ops[idx + 1u].a,
                                             p->ops[idx + 2u].s0, p->ops[idx + 2u].s1);
            idx += 3u;
        } else if (op->kind == MSTR_XF_TRIM_ && op->a && op->b &&
                   idx + 1u < nops && p->ops[idx + 1u].kind == MSTR_XF_REPL_ &&
                   p->ops[idx + 1u].a) {
            cur = mstr_trim_case_replace_all(cur, MSTR_ASCII_KEEP,
                                             p->ops[idx + 1u].s0, p->ops[idx + 1u].s1);
            idx += 2u;
        } else if (idx > 0u && p->ops[idx - 1u].kind == MSTR_XF_TRIM_ && p->ops[idx - 1u].a && p->ops[idx - 1u].b &&
                   op->kind == MSTR_XF_CASE_ && idx + 1u < nops &&
                   p->ops[idx + 1u].kind == MSTR_XF_REPL_ && p->ops[idx + 1u].a) {
            cur = mstr_trim_case_replace_all(cur, (mstr_ascii_case)op->a,
                                             p->ops[idx + 1u].s0, p->ops[idx + 1u].s1);
            idx += 2u;
        } else if (pipe_op_is_repl_chainable_(op)) {
            unsigned end = idx + 1u;
            int has_multi = (op->kind == MSTR_XF_REPL_);
            while (end < nops && pipe_op_is_repl_chainable_(&p->ops[end])) {
                if (p->ops[end].kind == MSTR_XF_REPL_) has_multi = 1;
                end++;
            }
            if (has_multi && end - idx >= 2u) {
                unsigned repl_end = end;
                int tl = 0, tr = 0;
                while (end < nops && p->ops[end].kind == MSTR_XF_TRIM_) {
                    tl |= p->ops[end].a;
                    tr |= p->ops[end].b;
                    end++;
                }
                cur = pipe_exec_fused_repl_run_(cur, &p->ops[idx], repl_end - idx, tl, tr);
                idx = end;
            } else if (pipe_op_is_fusible_(op->kind)) {
                end = idx + 1u;
                while (end < nops && pipe_op_is_fusible_(p->ops[end].kind)) end++;
                cur = pipe_exec_fused_run_(cur, &p->ops[idx], end - idx);
                idx = end;
            } else {
                cur = op->a ? mstr_replace_all(cur, op->s0, op->s1) : mstr_replace(cur, op->s0, op->s1);
                idx++;
            }
        } else if (pipe_op_is_fusible_(op->kind)) {
            unsigned end = idx + 1u;
            while (end < nops && pipe_op_is_fusible_(p->ops[end].kind)) end++;
            cur = pipe_exec_fused_run_(cur, &p->ops[idx], end - idx);
            idx = end;
        } else if (op->kind == MSTR_XF_REPL_) {
            cur = op->a ? mstr_replace_all(cur, op->s0, op->s1) : mstr_replace(cur, op->s0, op->s1);
            idx++;
        } else if (op->kind == MSTR_XF_CAT_) {
            cur = mstr_cat(cur, op->s0);
            idx++;
        } else if (op->kind == MSTR_XF_REPEAT_) {
            cur = mstr_repeat(cur, op->u0);
            idx++;
        } else {
            mstr_fail_(0, 0, "mstr_pipe_flush_: unknown pipeline descriptor");
        }
        if (idx < nops) cur = pipe_commit_at_(t, &arg_chunk, &arg_off, cur, "mstr_pipe_flush_");
    }

    p->nops = 0;
    {
        chunk *bm = (chunk *)p->chunk;
        size_t boff = p->off;
        p->v = pipe_commit_at_(t, &bm, &boff, cur, "mstr_pipe_flush_");
        p->chunk = bm;
        p->off = boff;
    }
    return p->v;
}

static void pipe_guard_mark_(const tstate *t, const mstr_pipe_t *p, const char *fn)
{
    const chunk *bm = (const chunk *)p->chunk;
    size_t boff = p->off;
    size_t prev_end = boff;
    size_t cur_used = t->cur ? t->cur->used : 0u;
    if ((mstr_state(&p->v) == MSTR_REGION || mstr_state(&p->v) == MSTR_VIEW) &&
        !mstr_is_box_view_(&p->v) && mstr_serial_(&p->v) != 0 &&
        above_mark(t, bm, boff, mstr_ptr(&p->v))) {
        prev_end = (size_t)(mstr_ptr(&p->v) - cdata((chunk *)bm)) + round8(add_(mstr_len(p->v), 1u));
    }
    if (t->cur != bm || cur_used != prev_end) {
        char msg[192];
        snprintf(msg, sizeof msg,
                 "%s: arena allocation occurred inside active pipeline (would be silently invalidated)", fn);
        mstr_fail_(0, 0, msg);
    }
}

mstr mstr_pipe_hop_(mstr_pipe_t *p, mstr r)
{
    tstate *t = ts_get();
    chunk *bm;
    size_t boff;
    pipe_validate_scope_(t, p, "mstr_pipe_hop_");
    bm = (chunk *)p->chunk;
    boff = p->off;
    if (p->queued) {
        pipe_guard_mark_(t, p, "mstr_pipe_hop_");
        p->queued = 0;
        return p->v;
    }
    p->nops = 0;
    MSTR_VALIDATE_(&r);
    p->v = pipe_commit_at_(t, &bm, &boff, r, "mstr_pipe_hop_");
    p->chunk = bm;
    p->off = boff;
    return p->v;
}

mstr mstr_pipe_end_(mstr_pipe_t *p)
{
    tstate *t = ts_get();
    mstr res;
    pipe_validate_scope_(t, p, "mstr_pipe_end_");
    res = (p->nops > 0u) ? mstr_pipe_flush_(p) : p->v;
    p->serial = 0;
    return res;
}

static void pipe_repl_init_stages_(pipe_repl_stage *stages, const mstr_xf_op *ops, unsigned count)
{
    unsigned i;
    for (i = 0u; i < count; i++) {
        const mstr_xf_op *op = &ops[i];
        pipe_repl_stage *s = &stages[i];
        s->head = 0u;
        s->len = 0u;
        s->changed = 0;
        if (op->kind == MSTR_XF_REPL1_) {
            s->f1 = (unsigned char)op->a;
            s->t1 = (unsigned char)op->b;
            s->fp = (const char *)&s->f1;
            s->tp = (const char *)&s->t1;
            s->fl = 1u;
            s->tl = 1u;
            s->all = 1;
            s->done = (s->f1 == s->t1);
        } else {
            s->fp = mstr_ptr(&op->s0);
            s->tp = mstr_ptr(&op->s1);
            s->fl = mstr_len(op->s0);
            s->tl = mstr_len(op->s1);
            s->f1 = s->fl ? (unsigned char)s->fp[0] : 0u;
            s->t1 = s->tl ? (unsigned char)s->tp[0] : 0u;
            s->all = op->a;
            s->done = (s->fl == 0u || (s->fl == s->tl && memcmp(s->fp, s->tp, s->fl) == 0));
        }
    }
}

static mstr pipe_peel_leading_(mstr cur, const mstr_xf_op *ops, unsigned nops, unsigned *out_idx)
{
    unsigned idx = 0u;
    size_t in_b = 0u, in_e = mstr_len(cur);
    const char *in_p = mstr_ptr(&cur);
    while (idx < nops && (ops[idx].kind == MSTR_XF_TRIM_ || ops[idx].kind == MSTR_XF_SLICE_)) {
        const mstr_xf_op *op = &ops[idx];
        if (op->kind == MSTR_XF_TRIM_) {
            size_t tb = 0u, te = 0u;
            trim_bounds_(in_p + in_b, in_e - in_b, op->a, op->b, &tb, &te);
            in_e = in_b + te;
            in_b += tb;
        } else {
            size_t clen = in_e - in_b;
            if (op->u0 > op->u1 || op->u1 > clen) {
                mstr_fail_(op->file, op->line, "mstr_slice: range out of bounds");
            }
            in_e = in_b + op->u1;
            in_b += op->u0;
        }
        idx++;
    }
    if (in_b > 0u || in_e < mstr_len(cur)) cur = mstr_sub_(&cur, in_b, in_e - in_b);
    *out_idx = idx;
    return cur;
}

static int pipe_all_fusible_(const mstr_xf_op *ops, unsigned idx, unsigned nops)
{
    unsigned k;
    for (k = idx; k < nops; k++) {
        if (!pipe_op_is_fusible_(ops[k].kind)) return 0;
    }
    return 1;
}

static int pipe_all_pull_compat_(const mstr_xf_op *ops, unsigned idx, unsigned nops)
{
    unsigned k;
    for (k = idx; k < nops; k++) {
        if (!pipe_op_is_pull_compat_(ops[k].kind)) return 0;
    }
    return 1;
}

static int pipe_is_repl_tail_(const mstr_xf_op *ops, unsigned idx, unsigned nops,
                              unsigned *out_repl_end, int *out_tl, int *out_tr)
{
    unsigned end = idx;
    int tl = 0, tr = 0;
    while (end < nops && pipe_op_is_repl_chainable_(&ops[end])) end++;
    if (end == idx) return 0;
    *out_repl_end = end;
    while (end < nops && ops[end].kind == MSTR_XF_TRIM_) {
        tl |= ops[end].a;
        tr |= ops[end].b;
        end++;
    }
    *out_tl = tl;
    *out_tr = tr;
    return end == nops && !tr;
}

static void pipe_rewind_temp_(tstate *t, chunk *bm, size_t boff)
{
    size_t old_used = 0;
    chunk *pool = rewind_detach(t, bm, boff, &old_used);
    asan_poison_rewound_(bm, boff, old_used, 0, 0);
    release_list(t, pool);
}

int mstr_xf_eq(mstr s, const mstr_xf_op *ops, unsigned nops, mstr target)
{
    unsigned idx = 0u, repl_end = 0u;
    int tl = 0, tr = 0;
    mstr cur;
    MSTR_VALIDATE_(&s);
    MSTR_VALIDATE_(&target);
    if (nops > MSTR_PIPE_MAX_) mstr_fail_(0, 0, "mstr_xf_eq: descriptor count exceeds maximum of 10");
    if (nops == 0u) return mstr_eq_p(&s, &target);

    cur = pipe_peel_leading_(s, ops, nops, &idx);
    if (idx == nops) return mstr_eq_p(&cur, &target);

    if (pipe_all_fusible_(ops, idx, nops)) {
        unsigned char map[256];
        size_t lo = 0u, hi = 0u, out_len, i;
        int has_map = 0;
        const char *base = mstr_ptr(&cur), *tp = mstr_ptr(&target);
        pipe_fused_analyze_(cur, &ops[idx], nops - idx, &lo, &hi, &has_map, map);
        out_len = hi - lo;
        if (out_len != mstr_len(target)) return 0;
        if (!has_map) return out_len == 0u || memcmp(base + lo, tp, out_len) == 0;
        for (i = 0u; i < out_len; i++) {
            if (map[(unsigned char)base[lo + i]] != (unsigned char)tp[i]) return 0;
        }
        return 1;
    }

    if (pipe_all_pull_compat_(ops, idx, nops)) {
        size_t lens[MSTR_PIPE_MAX_ + 1u];
        size_t out_len = pipe_pull_compute_lens_(cur, &ops[idx], nops - idx, lens);
        size_t off;
        char buf[4096];
        const char *tp = mstr_ptr(&target);
        if (out_len != mstr_len(target)) return 0;
        for (off = 0u; off < out_len; off += sizeof buf) {
            size_t chunk_n = (out_len - off < sizeof buf) ? (out_len - off) : sizeof buf;
            pipe_eval_into_buf_(cur, &ops[idx], lens, nops - idx, off, off + chunk_n, buf, 0, 0);
            if (memcmp(buf, tp + off, chunk_n) != 0) return 0;
        }
        return 1;
    }

    if (pipe_is_repl_tail_(ops, idx, nops, &repl_end, &tl, &tr)) {
        pipe_repl_stage stages[MSTR_PIPE_MAX_];
        pipe_repl_ctx ctx;
        const char *sp = mstr_ptr(&cur);
        size_t sl = mstr_len(cur);
        size_t tile_size = (sl > MSTR_TILE_THRESHOLD_) ? (size_t)MSTR_TILE_64K_ : 0u;
        pipe_repl_init_stages_(stages, &ops[idx], repl_end - idx);
        memset(&ctx, 0, sizeof ctx);
        ctx.stages = stages;
        ctx.nstages = repl_end - idx;
        ctx.emit = PIPE_REPL_MODE_EQ_;
        ctx.trim_left = tl;
        ctx.out_len = mstr_len(target);
        ctx.eq_target = mstr_ptr(&target);
        pipe_repl_run_pass_tiled_(&ctx, sp, sl, tile_size);
        return !ctx.abort && ctx.out_pos == ctx.out_len;
    }

    {
        tstate *t = ts_get();
        mstr_pipe_t tmp = mstr_pipe_begin_(cur);
        chunk *bm = (chunk *)tmp.chunk;
        size_t boff = tmp.off;
        unsigned k;
        mstr res;
        int eq;
        for (k = idx; k < nops; k++) tmp.ops[tmp.nops++] = ops[k];
        tmp.queued = 1;
        res = mstr_pipe_flush_(&tmp);
        eq = mstr_eq_p(&res, &target);
        pipe_rewind_temp_(t, bm, boff);
        return eq;
    }
}

size_t mstr_xf_find(mstr s, const mstr_xf_op *ops, unsigned nops, mstr needle)
{
    unsigned idx = 0u, repl_end = 0u;
    int tl = 0, tr = 0;
    mstr cur;
    size_t nl;
    const char *np;
    MSTR_VALIDATE_(&s);
    MSTR_VALIDATE_(&needle);
    if (nops > MSTR_PIPE_MAX_) mstr_fail_(0, 0, "mstr_xf_find: descriptor count exceeds maximum of 10");
    if (nops == 0u) return mstr_find_p(&s, &needle);

    cur = pipe_peel_leading_(s, ops, nops, &idx);
    if (idx == nops) return mstr_find_p(&cur, &needle);

    nl = mstr_len(needle);
    np = mstr_ptr(&needle);

    if (pipe_all_fusible_(ops, idx, nops)) {
        unsigned char map[256];
        size_t lo = 0u, hi = 0u, out_len;
        int has_map = 0;
        const char *base = mstr_ptr(&cur);
        pipe_fused_analyze_(cur, &ops[idx], nops - idx, &lo, &hi, &has_map, map);
        out_len = hi - lo;
        if (nl == 0u) return 0u;
        if (nl > out_len) return MSTR_NPOS;
        if (!has_map) {
            return (nl == 1u) ? simd_find_byte_(base + lo, out_len, (unsigned char)np[0])
                              : raw_find(base + lo, out_len, np, nl);
        }
        if (nl <= 2048u) {
            char buf[4096];
            size_t overlap = nl - 1u;
            size_t step = sizeof buf - overlap;
            size_t off = overlap;
            if (overlap > 0u) pipe_copy_mapped_(buf, base + lo, overlap, 1, map);
            while (off < out_len) {
                size_t take = (out_len - off < step) ? (out_len - off) : step;
                size_t hit;
                pipe_copy_mapped_(buf + overlap, base + lo + off, take, 1, map);
                hit = (nl == 1u) ? simd_find_byte_(buf, overlap + take, (unsigned char)np[0])
                                 : raw_find(buf, overlap + take, np, nl);
                if (hit != MSTR_NPOS) return (off - overlap) + hit;
                if (overlap > 0u) memmove(buf, buf + take, overlap);
                off += take;
            }
            return MSTR_NPOS;
        }
    }

    if (pipe_all_pull_compat_(ops, idx, nops)) {
        size_t lens[MSTR_PIPE_MAX_ + 1u];
        size_t out_len = pipe_pull_compute_lens_(cur, &ops[idx], nops - idx, lens);
        if (nl == 0u) return 0u;
        if (nl > out_len) return MSTR_NPOS;
        if (nl <= 2048u) {
            char buf[4096];
            size_t overlap = nl - 1u;
            size_t step = sizeof buf - overlap;
            size_t off = overlap;
            if (overlap > 0u) pipe_eval_into_buf_(cur, &ops[idx], lens, nops - idx, 0u, overlap, buf, 0, 0);
            while (off < out_len) {
                size_t take = (out_len - off < step) ? (out_len - off) : step;
                size_t hit;
                pipe_eval_into_buf_(cur, &ops[idx], lens, nops - idx, off, off + take, buf + overlap, 0, 0);
                hit = (nl == 1u) ? simd_find_byte_(buf, overlap + take, (unsigned char)np[0])
                                 : raw_find(buf, overlap + take, np, nl);
                if (hit != MSTR_NPOS) return (off - overlap) + hit;
                if (overlap > 0u) memmove(buf, buf + take, overlap);
                off += take;
            }
            return MSTR_NPOS;
        }
    }

    if (nl > 0u && nl <= PIPE_REPL_RING_CAP_ &&
        pipe_is_repl_tail_(ops, idx, nops, &repl_end, &tl, &tr)) {
        pipe_repl_stage stages[MSTR_PIPE_MAX_];
        pipe_repl_ctx ctx;
        const char *sp = mstr_ptr(&cur);
        size_t sl = mstr_len(cur);
        size_t tile_size = (sl > MSTR_TILE_THRESHOLD_) ? (size_t)MSTR_TILE_64K_ : 0u;
        pipe_repl_init_stages_(stages, &ops[idx], repl_end - idx);
        memset(&ctx, 0, sizeof ctx);
        ctx.stages = stages;
        ctx.nstages = repl_end - idx;
        ctx.emit = PIPE_REPL_MODE_FIND_;
        ctx.trim_left = tl;
        ctx.find_hit = MSTR_NPOS;
        ctx.find_stage.fp = np;
        ctx.find_stage.fl = nl;
        ctx.find_stage.f1 = (unsigned char)np[0];
        ctx.find_stage.all = 0;
        pipe_repl_run_pass_tiled_(&ctx, sp, sl, tile_size);
        return ctx.find_hit;
    }

    {
        tstate *t = ts_get();
        mstr_pipe_t tmp = mstr_pipe_begin_(cur);
        chunk *bm = (chunk *)tmp.chunk;
        size_t boff = tmp.off;
        unsigned k;
        mstr res;
        size_t pos;
        for (k = idx; k < nops; k++) tmp.ops[tmp.nops++] = ops[k];
        tmp.queued = 1;
        res = mstr_pipe_flush_(&tmp);
        pos = mstr_find_p(&res, &needle);
        pipe_rewind_temp_(t, bm, boff);
        return pos;
    }
}

int mstr_pipe_eq(mstr_pipe_t *p, mstr target)
{
    tstate *t = ts_get();
    chunk *bm;
    size_t boff;
    int eq;
    pipe_validate_scope_(t, p, "mstr_pipe_eq");
    bm = (chunk *)p->chunk;
    boff = p->off;
    eq = mstr_xf_eq(p->v, p->ops, p->nops, target);
    p->nops = 0u;
    p->queued = 0;
    p->serial = 0;
    pipe_rewind_temp_(t, bm, boff);
    return eq;
}

size_t mstr_pipe_find(mstr_pipe_t *p, mstr needle)
{
    tstate *t = ts_get();
    chunk *bm;
    size_t boff;
    size_t pos;
    pipe_validate_scope_(t, p, "mstr_pipe_find");
    bm = (chunk *)p->chunk;
    boff = p->off;
    pos = mstr_xf_find(p->v, p->ops, p->nops, needle);
    p->nops = 0u;
    p->queued = 0;
    p->serial = 0;
    pipe_rewind_temp_(t, bm, boff);
    return pos;
}

mstr_stats mstr_stats_get_(void) { return ts_get()->stats; }
void mstr_stats_reset_(void) { memset(&ts_get()->stats, 0, sizeof(mstr_stats)); }

/* C interop */

const char *mstr_cstr_p(const mstr *s)
{
    unsigned st;
    size_t n;
    const char *p;
    mstr r;
    char *d;
    MSTR_VALIDATE_BOUNDARY_(s);
    st = mstr_state(s);
    if (st != MSTR_VIEW) return mstr_ptr(s); /* SSO, REGION, STATIC are NUL-terminated */
    n = mstr_len(*s);
    p = mstr_ptr(s);
    if (p[n] == '\0') return p; /* view ends at the buffer's NUL */
    d = new_(n, &r);            /* n > 22 for any VIEW, so this is a REGION */
    memcpy(d, p, n);
    return d;
}

#ifdef MSTR_TEST_SIMD
/* Internal hooks used only by tests/test_simd.c to verify optimized paths
 * against portable scalar references. Never compiled into libmstr.a. */
int mstr_test_simd_enabled_(void) { return MSTR_SIMD_ENABLED; }
int mstr_test_little_endian_(void) { return MSTR_LITTLE_ENDIAN_; }
unsigned mstr_test_ctz64_(uint64_t m) { return iter_ctz64_(m); }
unsigned mstr_test_ctz64_scalar_(uint64_t m) { return simd_ctz64_scalar_(m); }
unsigned mstr_test_popcount64_(uint64_t m) { return iter_popcount64_(m); }
unsigned mstr_test_popcount64_scalar_(uint64_t m) { return simd_popcount64_scalar_(m); }
uint64_t mstr_test_mask64_(const char *p, unsigned char ch) { return iter_mask64_(p, ch); }
uint64_t mstr_test_mask64_scalar_(const char *p, unsigned char ch) { return simd_mask64_scalar_(p, ch); }
size_t mstr_test_swar_find_byte_(const char *p, size_t len, unsigned char ch) { return swar_find_byte_(p, len, ch); }
size_t mstr_test_simd_find_byte_(const char *p, size_t len, unsigned char ch) { return simd_find_byte_(p, len, ch); }
size_t mstr_test_find_byte_scalar_(const char *p, size_t len, unsigned char ch) { return simd_find_byte_scalar_(p, len, ch); }
size_t mstr_test_simd_count_byte_(const char *p, size_t len, unsigned char ch) { return simd_count_byte_(p, len, ch); }
size_t mstr_test_count_byte_scalar_(const char *p, size_t len, unsigned char ch) { return simd_count_byte_scalar_(p, len, ch); }
void mstr_test_simd_replace_byte_(const char *p, char *d, size_t len, unsigned char f, unsigned char t)
{
    simd_replace_byte_(p, d, len, f, t);
}
void mstr_test_replace_byte_scalar_(const char *p, char *d, size_t len, unsigned char f, unsigned char t)
{
    simd_replace_byte_scalar_(p, d, len, f, t);
}
int mstr_test_u8_valid_scalar_(const char *p, size_t len) { return mstr_u8_valid_scalar_(p, len); }
int mstr_test_u8_valid_short_swar_(const char *p, size_t len) { return mstr_u8_valid_short_swar_(p, len); }
int mstr_test_u8_valid_bytes_(const char *p, size_t len) { return mstr_u8_valid_bytes_(p, len); }
size_t mstr_test_u8_count_scalar_(const char *p, size_t len) { return mstr_u8_count_scalar_(p, len); }
size_t mstr_test_u8_count_short_swar_(const char *p, size_t len) { return mstr_u8_count_short_swar_(p, len); }
size_t mstr_test_u8_count_bytes_(const char *p, size_t len) { return mstr_u8_count_bytes_(p, len); }
int mstr_test_u8_slice_bounds_scalar_(const char *p, size_t len, size_t begin, size_t end,
                                      size_t *bb, size_t *be)
{
    return u8_slice_bounds_scalar_from_(p, len, begin, end, 0u, 0u, 0u, 0, bb, be);
}
int mstr_test_u8_slice_bounds_(const char *p, size_t len, size_t begin, size_t end,
                               size_t *bb, size_t *be)
{
    return u8_slice_bounds_(p, len, begin, end, bb, be);
}
unsigned mstr_test_ctz32_(uint32_t m) { return iter_ctz32_(m); }
unsigned mstr_test_ctz32_scalar_(uint32_t m) { return simd_ctz32_scalar_(m); }
unsigned mstr_test_clz32_(uint32_t m) { return iter_clz32_(m); }
unsigned mstr_test_clz32_scalar_(uint32_t m) { return simd_clz32_scalar_(m); }
void mstr_test_trim_bounds_scalar_(const char *p, size_t len, int left, int right,
                                   size_t *b, size_t *e)
{
    trim_bounds_scalar_(p, len, left, right, b, e);
}
void mstr_test_trim_bounds_(const char *p, size_t len, int left, int right,
                            size_t *b, size_t *e)
{
    trim_bounds_(p, len, left, right, b, e);
}
mstr mstr_test_casemap_scalar_(mstr s, int up) { return casemap_scalar_(s, up); }
mstr mstr_test_casemap_(mstr s, int up) { return casemap_(s, up); }
size_t mstr_test_raw_find_scalar_(const char *h, size_t hl, const char *n, size_t nl)
{
    return raw_find_scalar_(h, hl, n, nl);
}
size_t mstr_test_raw_find_(const char *h, size_t hl, const char *n, size_t nl)
{
    return raw_find(h, hl, n, nl);
}
size_t mstr_test_raw_rfind_scalar_(const char *h, size_t hl, const char *n, size_t nl)
{
    return raw_rfind_scalar_(h, hl, n, nl);
}
size_t mstr_test_raw_rfind_(const char *h, size_t hl, const char *n, size_t nl)
{
    return raw_rfind(h, hl, n, nl);
}
mstr mstr_test_trim_case_replace_1b_scalar_(mstr s, mstr_ascii_case mode, mstr from, mstr to)
{
    const char *sp = mstr_ptr(&s), *fp = mstr_ptr(&from), *tp = mstr_ptr(&to);
    size_t sl = mstr_len(s), b = 0, e = sl, n;
    unsigned char f = (unsigned char)fp[0], t = (unsigned char)tp[0];
    size_t first;
    mstr r;
    char *d;
    trim_bounds_(sp, sl, 1, 1, &b, &e);
    n = e - b;
    first = trim_case_replace_1b_find_scalar_(sp + b, n, mode, f, t);
    if (first == n) return mstr_sub_(&s, b, n);
    d = new_(n, &r);
    if (first) memcpy(d, sp + b, first);
    trim_case_replace_1b_apply_scalar_(sp + b + first, d + first, n - first, mode, f, t);
    return r;
}
void mstr_test_u8_tiled_(const char *p, size_t len, size_t tile_size, int *out_valid, size_t *out_count)
{
    u8_tile_state_ st;
    size_t off;
    u8_tile_init_(&st);
    if (tile_size == 0u) {
        u8_tile_feed_(&st, p, len);
    } else {
        for (off = 0u; off < len; off += tile_size) {
            size_t chunk = (len - off < tile_size) ? (len - off) : tile_size;
            u8_tile_feed_(&st, p + off, chunk);
        }
    }
    u8_tile_finish_(&st);
    *out_valid = st.valid;
    *out_count = st.count;
}
mstr mstr_test_pipe_repl_tiled_(mstr s, const mstr *froms, const mstr *tos, const int *alls,
                                 unsigned count, int trim_left, int trim_right, size_t tile_size)
{
    mstr_xf_op ops[MSTR_PIPE_MAX_];
    unsigned i;
    for (i = 0u; i < count; i++) {
        memset(&ops[i], 0, sizeof ops[i]);
        ops[i].kind = MSTR_XF_REPL_;
        ops[i].a = alls[i];
        ops[i].s0 = froms[i];
        ops[i].s1 = tos[i];
    }
    return pipe_exec_fused_repl_run_tiled_(s, ops, count, trim_left, trim_right, tile_size);
}
int mstr_test_cset_mode_(mstr chars)
{
    cset_plan_ plan;
    cset_init_(&plan, (const unsigned char *)mstr_ptr(&chars), mstr_len(chars));
    return plan.mode;
}
size_t mstr_test_find_any_scalar_(mstr hay, mstr chars)
{
    cset_plan_ plan;
    size_t cl = mstr_len(chars);
    if (cl == 0u) return MSTR_NPOS;
    cset_init_(&plan, (const unsigned char *)mstr_ptr(&chars), cl);
    return find_any_scalar_(mstr_ptr(&hay), mstr_len(hay), &plan);
}
mstr mstr_test_trim_chars_scalar_(mstr s, mstr chars)
{
    cset_plan_ plan;
    size_t n = mstr_len(s), cl = mstr_len(chars), b = 0u, e = n;
    const char *p = mstr_ptr(&s);
    if (n == 0u || cl == 0u) return s;
    cset_init_(&plan, (const unsigned char *)mstr_ptr(&chars), cl);
    while (b < e && cset_has_(&plan, (unsigned char)p[b])) b++;
    while (e > b && cset_has_(&plan, (unsigned char)p[e - 1u])) e--;
    return mstr_sub_(&s, b, e - b);
}
uint64_t mstr_test_odd_backslash64_(uint64_t bs, uint64_t *prev_escaped)
{
    return odd_backslash_mask64_(bs, prev_escaped);
}
uint64_t mstr_test_prefix_xor64_swar_(uint64_t x) { return prefix_xor64_swar_(x); }
uint64_t mstr_test_prefix_xor64_(uint64_t x) { return prefix_xor64_(x); }
mstr_delim_index mstr_test_delim_index_build_limit_(mstr s, mstr delim, size_t u32_limit)
{
    return delim_index_build_with_limit_(s, delim, u32_limit);
}
size_t mstr_test_lcp_scalar_(mstr a, mstr b)
{
    size_t la = mstr_len(a), lb = mstr_len(b);
    size_t min_len = la < lb ? la : lb;
    const char *pa = mstr_ptr(&a), *pb = mstr_ptr(&b);
    size_t i = 0;
    while (i < min_len && pa[i] == pb[i]) i++;
    return i;
}
uint16_t mstr_test_hash16_(mstr s)
{
    return hash16_bytes_(mstr_ptr(&s), mstr_len(s));
}
#endif
