#pragma once

#include <stdexcept>
#include <sys/resource.h>

// Both targets share steady_clock and getrusage. Only CPU affinity differs.
#if defined(__APPLE__)
namespace benchmark_platform {
inline constexpr const char* name = "macOS";
inline constexpr bool supports_cpu_affinity = false;
// macOS affinity tags are scheduling hints, not binding to a specified CPU.
inline bool pin_current_thread(int cpu) { return cpu < 0; }
}
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
namespace benchmark_platform {
inline constexpr const char* name = "Linux";
inline constexpr bool supports_cpu_affinity = true;
inline bool pin_current_thread(int cpu) {
    if (cpu < 0) return true;
    if (cpu >= CPU_SETSIZE) return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
}
}
#else
#error "The benchmarks currently support macOS and Linux only"
#endif

namespace benchmark_platform {
inline double cpu_seconds() {
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0)
        throw std::runtime_error("getrusage failed");
    return usage.ru_utime.tv_sec + usage.ru_stime.tv_sec +
           (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
}
}
