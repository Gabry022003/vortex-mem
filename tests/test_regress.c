/* regression scenarios for run_tests.c, picked by argv[1] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <pthread.h>
#include "vortex.h"

#pragma GCC diagnostic ignored "-Wstringop-overflow"
#pragma GCC diagnostic ignored "-Warray-bounds"
#pragma GCC diagnostic ignored "-Wuse-after-free"

static void *volatile g_keep[256];

__attribute__((noinline)) static void *balanced_alloc(size_t n)
{
    return malloc(n);
}

__attribute__((noinline)) static void balanced_free(void *p)
{
    free(p);
}

/* everything freed: no leak, no loop-leak finding */
static void scenario_balanced(void)
{
    for (int i = 0; i < 2000; i++)
    {
        void *p = balanced_alloc(64);
        memset(p, 1, 64);
        balanced_free(p);
    }
}

__attribute__((noinline)) static char *buggy_alloc_site(void)
{
    return malloc(10);
}

/* overflow found at free(), report must have the alloc stack */
static void scenario_overflow(void)
{
    volatile char *s = buggy_alloc_site();
    for (int i = 0; i <= 10; i++)
        s[i] = 'A';
    free((void *)s);
}

__attribute__((noinline)) static char *uaf_alloc_site(void)
{
    return malloc(32);
}

static void scenario_uaf(void)
{
    volatile char *p = uaf_alloc_site();
    free((void *)p);
    p[0] = 'X';
}

/* exact count even with sampling */
static void scenario_leaks(void)
{
    for (int i = 0; i < 100; i++)
    {
        void *p = malloc(32);
        ((volatile char *)p)[0] = 1;
        g_keep[i] = p;
    }
}


/* guard pages (VORTEX_GUARD=1) */
__attribute__((noinline)) static char *guard_site(size_t n)
{
    return malloc(n);
}

static void scenario_guard_overflow(void)
{
    for (int i = 0; i < 8; i++)
    {
        volatile char *p = guard_site(64);
        p[64] = 'X';
        free((void *)p);
    }
}

/* 1 in 4 blocks is left-aligned */
static void scenario_guard_underflow(void)
{
    for (int i = 0; i < 8; i++)
    {
        volatile char *p = guard_site(64);
        p[-1] = 'X';
        free((void *)p);
    }
}

static void scenario_guard_uaf_read(void)
{
    volatile char *p = guard_site(64);
    p[0] = 1;
    free((void *)p);
    volatile char c = p[0];
    (void)c;
}

static void scenario_guard_uaf_write(void)
{
    volatile char *p = guard_site(64);
    free((void *)p);
    p[0] = 'X';
}

static void scenario_guard_double_free(void)
{
    char *p = guard_site(64);
    free(p);
    free(p);
}

static void scenario_guard_realloc(void)
{
    char *p = guard_site(32);
    memset(p, 'A', 32);
    p = realloc(p, 4000);
    for (int i = 0; i < 32; i++)
        if (p[i] != 'A')
            exit(2);
    p = realloc(p, 16);
    for (int i = 0; i < 16; i++)
        if (p[i] != 'A')
            exit(3);
    free(p);
    volatile char *z = calloc(8, 8);
    for (int i = 0; i < 64; i++)
        if (z[i] != 0)
            exit(4);
    free((void *)z);
}

/* VORTEX_GUARD_EXACT=1 */
static void scenario_guard_exact(void)
{
    for (int i = 0; i < 3; i++)
    {
        volatile char *p = guard_site(13);
        p[13] = 'X';
        free((void *)p);
    }
}

static void scenario_guard_clean(void)
{
    for (int i = 0; i < 500; i++)
    {
        volatile char *p = guard_site(48 + (size_t)(i % 5) * 16);
        for (int j = 0; j < 48; j++)
            p[j] = (char)j;
        free((void *)p);
    }
}

/* crashes */
static volatile int *volatile g_null_ptr = NULL;

__attribute__((noinline)) static void crash_null_deref(void)
{
    *g_null_ptr = 1;
}

static void scenario_crash_null(void)
{
    for (int i = 0; i < 10; i++)
    {
        void *p = malloc(100);
        ((volatile char *)p)[0] = 1;
        g_keep[i] = p;
    }
    crash_null_deref();
}

static void scenario_crash_abort(void)
{
    for (int i = 0; i < 5; i++)
        g_keep[i] = malloc(50);
    abort();
}


/* ~25 MB, free 9 of 10: free space trapped between survivors. heap is sampled every 250ms */
static void scenario_heap_bloat(void)
{
    enum { N = 50000 };
    static void *blocks[N];
    for (int i = 0; i < N; i++)
    {
        blocks[i] = malloc(512);
        ((volatile char *)blocks[i])[0] = 1;
    }
    for (int i = 0; i < N; i++)
        if (i % 10 != 0)
            free(blocks[i]);
    usleep(900 * 1000);
    for (int i = 0; i < N; i += 10)
        free(blocks[i]);
}

static void scenario_api(void)
{
    if (!vx_is_active())
    {
        fprintf(stderr, "Vortex API: Not active\n");
        exit(1);
    }
    vx_checkpoint("milestone_init");
    vx_pause();
    void *p = malloc(1024);
    (void)p;
    vx_resume();
    vx_checkpoint("milestone_resumed");
    void *leaked = malloc(2048);
    g_keep[0] = leaked;
}

/* pause/resume mixed with free/realloc: 0 errors, 0 leaks */
static void scenario_pause_free(void)
{
    void *before = malloc(100);
    vx_pause();
    void *during[50];
    for (int i = 0; i < 50; i++)
    {
        during[i] = malloc(64 + (size_t)i);
        ((volatile char *)during[i])[0] = 1;
    }
    free(before);
    g_keep[0] = malloc(4096); /* paused: not a leak */
    vx_resume();
    for (int i = 0; i < 49; i++)
        free(during[i]);
    char *r = realloc(during[49], 10000);
    if (!r)
        exit(6);
    r[9999] = 1;
    free(r);
}

static void scenario_realloc_zero(void)
{
    void *p = malloc(10);
    void *q = realloc(p, 0);
    if (q != NULL)
        exit(5);
}

/* children write their own report */
static void scenario_child_report(void)
{
    pid_t pid = fork();
    if (pid == 0)
    {
        g_keep[0] = malloc(77);
        execl("./bin/test_regress", "./bin/test_regress", "child_leak", (char *)NULL);
        _exit(1);
    }
    int st;
    waitpid(pid, &st, 0);
}

static void scenario_child_leak(void)
{
    g_keep[0] = malloc(88);
}

static void scenario_sigterm(void)
{
    for (int i = 0; i < 5; i++)
        g_keep[i] = malloc(333);
    raise(SIGTERM);
    usleep(20 * 1000 * 1000);
}

/* glibc aborts inside free() with the arena locked */
static void scenario_heap_corrupt(void)
{
    for (int i = 0; i < 3; i++)
        g_keep[i] = malloc(40);
    /* top byte of the chunk size */
    volatile char *p = malloc(20);
    p[-1] = 'Z';
    free((void *)p);
}

/* concurrent stripe resizes, expect exactly 8 x 3000 leaks */
#define MT_THREADS 8
#define MT_BLOCKS 30000
static void *mt_worker(void *arg)
{
    (void)arg;
    void **v = malloc(MT_BLOCKS * sizeof(void *));
    for (int i = 0; i < MT_BLOCKS; i++)
    {
        v[i] = malloc(16 + (size_t)(i % 7) * 8);
        ((volatile char *)v[i])[0] = 1;
    }
    for (int i = 0; i < MT_BLOCKS; i++)
        if (i % 10 != 0)
            free(v[i]);
    static void *volatile sink;
    sink = v[0];
    (void)sink;
    free(v);
    return NULL;
}

static void scenario_mt_stress(void)
{
    pthread_t t[MT_THREADS];
    for (int i = 0; i < MT_THREADS; i++)
        pthread_create(&t[i], NULL, mt_worker, NULL);
    for (int i = 0; i < MT_THREADS; i++)
        pthread_join(t[i], NULL);
}

int main(int argc, char **argv)
{
    const char *s = argc > 1 ? argv[1] : "";
    if (strcmp(s, "mt_stress") == 0)
    {
        scenario_mt_stress();
        return 0;
    }
    if (strcmp(s, "pause_free") == 0)
        scenario_pause_free();
    else if (strcmp(s, "realloc_zero") == 0)
        scenario_realloc_zero();
    else if (strcmp(s, "child_report") == 0)
        scenario_child_report();
    else if (strcmp(s, "child_leak") == 0)
        scenario_child_leak();
    else if (strcmp(s, "sigterm") == 0)
        scenario_sigterm();
    else if (strcmp(s, "heap_corrupt") == 0)
        scenario_heap_corrupt();
    else
    if (strcmp(s, "balanced") == 0)
        scenario_balanced();
    else if (strcmp(s, "overflow") == 0)
        scenario_overflow();
    else if (strcmp(s, "uaf") == 0)
        scenario_uaf();
    else if (strcmp(s, "leaks") == 0)
        scenario_leaks();
    else if (strcmp(s, "guard_overflow") == 0)
        scenario_guard_overflow();
    else if (strcmp(s, "guard_underflow") == 0)
        scenario_guard_underflow();
    else if (strcmp(s, "guard_uaf_read") == 0)
        scenario_guard_uaf_read();
    else if (strcmp(s, "guard_uaf_write") == 0)
        scenario_guard_uaf_write();
    else if (strcmp(s, "guard_double_free") == 0)
        scenario_guard_double_free();
    else if (strcmp(s, "guard_realloc") == 0)
        scenario_guard_realloc();
    else if (strcmp(s, "guard_exact") == 0)
        scenario_guard_exact();
    else if (strcmp(s, "guard_clean") == 0)
        scenario_guard_clean();
    else if (strcmp(s, "heap_bloat") == 0)
        scenario_heap_bloat();
    else if (strcmp(s, "crash_null") == 0)
        scenario_crash_null();
    else if (strcmp(s, "crash_abort") == 0)
        scenario_crash_abort();
    else if (strcmp(s, "api") == 0)
        scenario_api();
    else
    {
        fprintf(stderr, "usage: %s balanced|overflow|uaf|leaks|guard_*|crash_*\n", argv[0]);
        return 2;
    }
    return 0;
}
