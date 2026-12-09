#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double mb_now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

typedef struct {
    double memcpy_gbps;
    double memcpy_ms;
    double dcache_clean_ms;
    double dcache_clean_gbps;
    double dcache_dirty_ms;
    double dcache_dirty_gbps;
    double cpu_fp32_ms;
    double cpu_fp32_gflops;
} MaliBenchCpuResult;

void malibench_run_cpu_cache(MaliBenchCpuResult *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    const size_t sz = 2944u * 1840u * 4u; // 21.67 MiB (exact display frame size)
    uint8_t *a = (uint8_t *)malloc(sz);
    uint8_t *b = (uint8_t *)malloc(sz);
    if (!a || !b) {
        free(a); free(b);
        return;
    }
    memset(a, 0x5a, sz);
    memset(b, 0x00, sz);
    memcpy(b, a, sz);

    // 1. Single-thread 21.6 MiB memcpy
    double t0 = mb_now_sec();
    for (int i = 0; i < 20; ++i) memcpy(b, a, sz);
    double dt = mb_now_sec() - t0;
    out->memcpy_ms = (dt * 1000.0) / 20.0;
    out->memcpy_gbps = ((double)sz * 2.0 * 20.0 / dt) / 1e9;

    // 2. Single-thread 21.6 MiB dc cvac (clean lines vs all-dirty lines)
    uintptr_t start = (uintptr_t)b & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)b + sz;
    t0 = mb_now_sec();
    for (int r = 0; r < 10; ++r) {
        b[0] = (uint8_t)r;
        for (uintptr_t p = start; p < end; p += 256u) {
            __asm__ volatile("dc cvac, %0\n\tdc cvac, %1\n\tdc cvac, %2\n\tdc cvac, %3"
                             : : "r"(p), "r"(p + 64u), "r"(p + 128u), "r"(p + 192u) : "memory");
        }
        __asm__ volatile("dsb sy" : : : "memory");
    }
    dt = mb_now_sec() - t0;
    out->dcache_clean_ms = (dt * 1000.0) / 10.0;
    out->dcache_clean_gbps = ((double)sz * 10.0 / dt) / 1e9;

    double dirty_sum = 0.0;
    for (int r = 0; r < 10; ++r) {
        memset(b, (int)(r + 1), sz);
        double tf0 = mb_now_sec();
        for (uintptr_t p = start; p < end; p += 256u) {
            __asm__ volatile("dc cvac, %0\n\tdc cvac, %1\n\tdc cvac, %2\n\tdc cvac, %3"
                             : : "r"(p), "r"(p + 64u), "r"(p + 128u), "r"(p + 192u) : "memory");
        }
        __asm__ volatile("dsb sy" : : : "memory");
        dirty_sum += mb_now_sec() - tf0;
    }
    out->dcache_dirty_ms = (dirty_sum * 1000.0) / 10.0;
    out->dcache_dirty_gbps = ((double)sz * 10.0 / dirty_sum) / 1e9;

    // 3. Single-thread CPU FP32 400M FLOPs (exact match to malibench_android)
    volatile float vm = 0.999999f, vk = 0.000001f;
    volatile uint32_t vn = 50000000u;
    float m = vm, k = vk;
    uint32_t n = vn;
    float x0 = 1.001f, x1 = 1.002f, x2 = 1.003f, x3 = 1.004f;
    t0 = mb_now_sec();
    for (uint32_t i = 0; i < n; ++i) {
        __asm__ volatile(
            "fmadd %s0, %s0, %s4, %s5\n\t"
            "fmadd %s1, %s1, %s4, %s5\n\t"
            "fmadd %s2, %s2, %s4, %s5\n\t"
            "fmadd %s3, %s3, %s4, %s5\n\t"
            : "+w"(x0), "+w"(x1), "+w"(x2), "+w"(x3)
            : "w"(m), "w"(k));
    }
    dt = mb_now_sec() - t0;
    volatile float sink = x0 + x1 + x2 + x3;
    (void)sink;
    out->cpu_fp32_ms = dt * 1000.0;
    out->cpu_fp32_gflops = 0.4 / dt;

    free(a);
    free(b);
}
