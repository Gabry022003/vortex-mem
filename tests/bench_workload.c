/*
 * usage: bench_workload <allocs> <work_ns> [spin_iters]
 *        bench_workload 0 <work_ns>   prints spin_iters for work_ns
 * Prints elapsed seconds. Pass spin_iters calibrated natively when comparing tools
 * (calibrating under a slow instrumentation tool gives ~30x fewer iterations).
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>

static volatile uint64_t sink;

static inline void spin(uint64_t iters)
{
    uint64_t x = sink;
    for (uint64_t i = 0; i < iters; i++)
        x = x * 6364136223846793005ULL + 1442695040888963407ULL;
    sink = x;
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    long allocs = argc > 1 ? atol(argv[1]) : 1000000;
    double work_ns = argc > 2 ? atof(argv[2]) : 0;

    uint64_t iters;
    if (argc > 3)
    {
        iters = strtoull(argv[3], NULL, 10);
    }
    else
    {
        double c0 = now();
        spin(20000000);
        double ns_per_iter = (now() - c0) * 1e9 / 20000000.0;
        iters = (uint64_t)(work_ns / ns_per_iter);
    }
    if (allocs == 0)
    {
        printf("%llu\n", (unsigned long long)iters);
        return 0;
    }

    void *ring[64] = {0};
    double t0 = now();
    for (long i = 0; i < allocs; i++)
    {
        int idx = (int)(i % 64);
        free(ring[idx]);
        size_t sz = 16 + (size_t)((i * 37) % 496);
        ring[idx] = malloc(sz);
        ((volatile char *)ring[idx])[0] = 1;
        spin(iters);
    }
    double t1 = now();
    for (int i = 0; i < 64; i++)
        free(ring[i]);

    printf("%.6f\n", t1 - t0);
    return 0;
}
