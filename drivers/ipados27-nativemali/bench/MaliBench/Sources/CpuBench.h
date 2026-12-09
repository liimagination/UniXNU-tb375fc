#pragma once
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

void malibench_run_cpu_cache(MaliBenchCpuResult *out);
