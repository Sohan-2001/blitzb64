#ifndef Py_LIMITED_API
  #define Py_LIMITED_API 0x030A0000
#endif
#define PY_SSIZE_T_CLEAN
#include <Python.h>

#if defined(_WIN32)
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
#else
  #include <errno.h>
  #include <fcntl.h>
  #include <limits.h>
  #include <sched.h>
  #include <sys/mman.h>
  #include <sys/resource.h>
  #include <sys/stat.h>
  #include <unistd.h>
  #if defined(__APPLE__)
    #include <mach/mach.h>
    #include <sys/sysctl.h>
  #endif
#endif

#if defined(__x86_64__) || defined(_M_X64) || defined(__amd64__)
  #define BLITZB64_X86_64 1
  #if defined(_MSC_VER)
    #include <intrin.h>
    #include <immintrin.h>
    #define BLITZB64_TARGET_SSSE3
    #define BLITZB64_TARGET_AVX2
    #define BLITZB64_TARGET_AVX512VBMI
  #else
    #include <immintrin.h>
    #define BLITZB64_TARGET_SSSE3      __attribute__((target("ssse3")))
    #define BLITZB64_TARGET_AVX2       __attribute__((target("avx2")))
    #define BLITZB64_TARGET_AVX512VBMI __attribute__((target("avx512f,avx512bw,avx512vbmi")))
  #endif
#else
  #define BLITZB64_X86_64 0
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
  #define BLITZB64_ARM64 1
  #include <arm_neon.h>
#else
  #define BLITZB64_ARM64 0
#endif

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_MSC_VER)
  #define BB64_RESTRICT __restrict
#else
  #define BB64_RESTRICT __restrict__
#endif

// ---------------------------------------------------------------------------
// CPU & OS Resource Inspection (Thread-safe once-init + live memory/CPU checks)
// ---------------------------------------------------------------------------
static bool g_has_ssse3 = false;
static bool g_has_avx2 = false;
static bool g_has_avx512vbmi = false;
static bool g_has_neon = false;
static unsigned g_hw_threads = 4;
static std::once_flag g_cpu_once;
static std::once_flag g_tables_once;

#if defined(_WIN32)
static HANDLE g_win_low_mem_handle = nullptr;
static std::once_flag g_low_mem_once;

static bool is_low_memory_pressure() {
    std::call_once(g_low_mem_once, []() {
        g_win_low_mem_handle = CreateMemoryResourceNotification(LowMemoryResourceNotification);
    });
    if (g_win_low_mem_handle) {
        BOOL low = FALSE;
        if (QueryMemoryResourceNotification(g_win_low_mem_handle, &low) && low) {
            return true;
        }
    }
    return false;
}
#else
static bool is_low_memory_pressure() {
  #if defined(__linux__)
    FILE* f = fopen("/proc/pressure/memory", "r");
    if (f) {
        char line[128];
        bool high_pressure = false;
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "some ", 5) == 0) {
                const char* p = strstr(line, "avg10=");
                if (p) {
                    double avg10 = strtod(p + 6, nullptr);
                    if (avg10 > 25.0) high_pressure = true;
                }
                break;
            }
        }
        fclose(f);
        if (high_pressure) return true;
    }
  #endif
    return false;
}
#endif

static unsigned query_allowed_cpus() {
#if defined(_WIN32)
    DWORD_PTR proc_mask = 0, sys_mask = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &proc_mask, &sys_mask) && proc_mask != 0) {
        unsigned count = 0;
        for (DWORD_PTR m = proc_mask; m != 0; m >>= 1) {
            count += (unsigned)(m & 1);
        }
        if (count > 0) return count;
    }
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? (unsigned)si.dwNumberOfProcessors : 4u;
#else
    unsigned count = 0;
  #if defined(__linux__) && defined(CPU_ALLOC)
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        int c = CPU_COUNT(&set);
        if (c > 0) count = (unsigned)c;
    }
    // Respect cgroup v2 CPU quota when running inside containers (Docker/K8s)
    FILE* f = fopen("/sys/fs/cgroup/cpu.max", "r");
    if (f) {
        char quota_buf[64] = {};
        unsigned long long period = 0;
        if (fscanf(f, "%63s %llu", quota_buf, &period) == 2 && period > 0 && strcmp(quota_buf, "max") != 0) {
            unsigned long long quota = strtoull(quota_buf, nullptr, 10);
            if (quota > 0) {
                unsigned cg_cpus = (unsigned)((quota + period - 1) / period);
                if (cg_cpus < 1) cg_cpus = 1;
                if (count == 0 || cg_cpus < count) count = cg_cpus;
            }
        }
        fclose(f);
    }
  #endif
    if (count == 0) {
        unsigned hc = std::thread::hardware_concurrency();
        count = hc > 0 ? hc : 4u;
    }
    return count;
#endif
}

static uint64_t query_available_memory_bytes() {
#if defined(_WIN32)
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        uint64_t avail = (uint64_t)ms.ullAvailPhys;
        if (ms.ullAvailVirtual > 0 && (uint64_t)ms.ullAvailVirtual < avail) {
            avail = (uint64_t)ms.ullAvailVirtual;
        }
        if (ms.ullAvailPageFile > 0 && (uint64_t)ms.ullAvailPageFile < avail) {
            avail = (uint64_t)ms.ullAvailPageFile;
        }
        if (is_low_memory_pressure() && avail > 64ULL * 1024ULL * 1024ULL) {
            avail = 64ULL * 1024ULL * 1024ULL;
        }
        return avail;
    }
    return 512ULL * 1024ULL * 1024ULL;
#else
    uint64_t avail = 0;
  #if defined(__linux__)
    FILE* f = fopen("/proc/meminfo", "r");
    if (f) {
        char key[64];
        unsigned long long val_kb = 0;
        while (fscanf(f, "%63s %llu kB", key, &val_kb) >= 1) {
            if (strcmp(key, "MemAvailable:") == 0) {
                avail = (uint64_t)val_kb * 1024ULL;
                break;
            }
            int ch;
            while ((ch = fgetc(f)) != '\n' && ch != EOF) {}
        }
        fclose(f);
    }
    // Check cgroup v2 / v1 container memory ceiling so containerized APIs avoid cgroup OOM kills
    auto read_ull_file = [](const char* path, unsigned long long* out) -> bool {
        FILE* cf = fopen(path, "r");
        if (!cf) return false;
        char buf[64] = {};
        bool ok = (fscanf(cf, "%63s", buf) == 1 && strcmp(buf, "max") != 0);
        fclose(cf);
        if (!ok) return false;
        *out = strtoull(buf, nullptr, 10);
        return *out > 0;
    };
    unsigned long long cg_max = 0, cg_cur = 0;
    if (read_ull_file("/sys/fs/cgroup/memory.max", &cg_max) &&
        read_ull_file("/sys/fs/cgroup/memory.current", &cg_cur)) {
        uint64_t cg_avail = (cg_max > cg_cur) ? (uint64_t)(cg_max - cg_cur) : (8ULL * 1024ULL * 1024ULL);
        if (avail == 0 || cg_avail < avail) avail = cg_avail;
    } else if (read_ull_file("/sys/fs/cgroup/memory/memory.limit_in_bytes", &cg_max) &&
               read_ull_file("/sys/fs/cgroup/memory/memory.usage_in_bytes", &cg_cur)) {
        if (cg_max < (1ULL << 50)) {
            uint64_t cg_avail = (cg_max > cg_cur) ? (uint64_t)(cg_max - cg_cur) : (8ULL * 1024ULL * 1024ULL);
            if (avail == 0 || cg_avail < avail) avail = cg_avail;
        }
    }
  #endif
  #if defined(__APPLE__)
    if (avail == 0) {
        mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
        vm_statistics64_data_t vmstat;
        if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vmstat, &count) == KERN_SUCCESS) {
            uint64_t page_sz = (uint64_t)vm_page_size;
            avail = ((uint64_t)vmstat.free_count + (uint64_t)vmstat.inactive_count) * page_sz;
        }
        if (avail == 0) {
            uint64_t memsize = 0;
            size_t len = sizeof(memsize);
            if (sysctlbyname("hw.memsize", &memsize, &len, nullptr, 0) == 0 && memsize > 0) {
                avail = memsize / 2;
            }
        }
    }
  #endif
  #if defined(_SC_AVPHYS_PAGES) && defined(_SC_PAGESIZE)
    if (avail == 0) {
        long pages = sysconf(_SC_AVPHYS_PAGES);
        long psize = sysconf(_SC_PAGESIZE);
        if (pages > 0 && psize > 0) avail = (uint64_t)pages * (uint64_t)psize;
    }
  #endif
    struct rlimit rl;
    if (getrlimit(RLIMIT_AS, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur > 0) {
        uint64_t cap = (uint64_t)rl.rlim_cur / 2;
        if (avail == 0 || cap < avail) avail = cap;
    }
    if (is_low_memory_pressure() && avail > 64ULL * 1024ULL * 1024ULL) {
        avail = 64ULL * 1024ULL * 1024ULL;
    }
    return avail > 0 ? avail : (512ULL * 1024ULL * 1024ULL);
#endif
}

// ---------------------------------------------------------------------------
// Process-Wide OS Resource Governor (Prevents multi-request OOM & thread storms)
// ---------------------------------------------------------------------------
static std::atomic<uint64_t> g_cfg_max_memory_bytes{0};   // 0 = auto (~65% usable OS RAM)
static std::atomic<unsigned> g_cfg_max_workers{0};        // 0 = auto (allowed_cpus)
static std::atomic<unsigned> g_cfg_max_concurrent_jobs{0}; // 0 = auto (clamped CPUs / low-mem)

static std::mutex g_gov_mu;
static std::condition_variable g_gov_cv;
static unsigned g_active_heavy_jobs = 0;
static uint64_t g_reserved_memory_bytes = 0;
static std::atomic<uint64_t> g_reserved_mmap_bytes{0};
static std::atomic<unsigned> g_active_extra_workers{0};

static unsigned effective_max_workers() {
    unsigned cfg = g_cfg_max_workers.load(std::memory_order_relaxed);
    unsigned w = (cfg > 0) ? cfg : query_allowed_cpus();
    if (w < 1) w = 1;
    if (w > 32) w = 32;
    return w;
}

static unsigned effective_max_concurrent_jobs() {
    unsigned cfg = g_cfg_max_concurrent_jobs.load(std::memory_order_relaxed);
    if (cfg > 0) return cfg;
    if (is_low_memory_pressure()) return 2u;
    unsigned cpus = query_allowed_cpus();
    if (cpus < 2) return 2u;
    if (cpus > 16) return 16u;
    return cpus;
}

static uint64_t effective_memory_budget_unlocked(uint64_t in_flight_reserved) {
    uint64_t avail = query_available_memory_bytes();
    uint64_t total_pool = avail + in_flight_reserved;
    uint64_t auto_budget = (total_pool * 65ULL) / 100ULL;
    if (auto_budget < 16ULL * 1024ULL * 1024ULL) auto_budget = 16ULL * 1024ULL * 1024ULL;
    uint64_t cfg = g_cfg_max_memory_bytes.load(std::memory_order_relaxed);
    if (cfg > 0 && cfg < auto_budget) return cfg;
    return auto_budget;
}

struct HeavyJobGuard {
    uint64_t reserved = 0;
    bool active = false;

    void acquire(uint64_t est_bytes) {
        release();
        reserved = est_bytes;
        std::unique_lock<std::mutex> lk(g_gov_mu);
        g_gov_cv.wait(lk, [&]() {
            if (g_active_heavy_jobs == 0) return true; // Forward-progress guarantee
            unsigned max_jobs = effective_max_concurrent_jobs();
            if (g_active_heavy_jobs >= max_jobs) return false;
            uint64_t budget = effective_memory_budget_unlocked(g_reserved_memory_bytes);
            return (g_reserved_memory_bytes + reserved) <= budget;
        });
        g_active_heavy_jobs++;
        g_reserved_memory_bytes += reserved;
        active = true;
    }

    void release() {
        if (!active) return;
        {
            std::lock_guard<std::mutex> lk(g_gov_mu);
            if (g_active_heavy_jobs > 0) g_active_heavy_jobs--;
            if (g_reserved_memory_bytes >= reserved) g_reserved_memory_bytes -= reserved;
            else g_reserved_memory_bytes = 0;
            active = false;
        }
        reserved = 0;
        g_gov_cv.notify_all();
    }

    ~HeavyJobGuard() { release(); }
};

struct MmapReservationGuard {
    uint64_t reserved = 0;

    bool try_acquire(size_t total_mapping_bytes) {
        release();
        if ((uint64_t)total_mapping_bytes > 1024ULL * 1024ULL * 1024ULL) return false;
        if (is_low_memory_pressure()) return false;

        uint64_t avail = query_available_memory_bytes();
        uint64_t cfg_mem = g_cfg_max_memory_bytes.load(std::memory_order_relaxed);
        uint64_t cap = avail / 2;
        if (cfg_mem > 0 && (cfg_mem / 2) < cap) cap = cfg_mem / 2;
        uint64_t req = (uint64_t)total_mapping_bytes;

        uint64_t cur = g_reserved_mmap_bytes.load(std::memory_order_relaxed);
        while (true) {
            if (cur + req > cap) return false;
            if (g_reserved_mmap_bytes.compare_exchange_weak(cur, cur + req, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                reserved = req;
                return true;
            }
        }
    }

    void release() {
        if (reserved > 0) {
            g_reserved_mmap_bytes.fetch_sub(reserved, std::memory_order_acq_rel);
            reserved = 0;
        }
    }

    ~MmapReservationGuard() { release(); }
};

struct WorkerSlotGuard {
    unsigned claimed = 0;

    unsigned acquire(unsigned want_extra) {
        release();
        if (want_extra == 0) return 0;
        unsigned max_w = effective_max_workers();
        unsigned max_extra = (max_w > 1) ? (max_w - 1) : 0;
        if (max_extra == 0) return 0;

        unsigned cur = g_active_extra_workers.load(std::memory_order_relaxed);
        while (true) {
            if (cur >= max_extra) return 0;
            unsigned avail = max_extra - cur;
            unsigned take = (want_extra < avail) ? want_extra : avail;
            if (g_active_extra_workers.compare_exchange_weak(cur, cur + take, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                claimed = take;
                return take;
            }
        }
    }

    void release() {
        if (claimed > 0) {
            g_active_extra_workers.fetch_sub(claimed, std::memory_order_acq_rel);
            claimed = 0;
        }
    }

    ~WorkerSlotGuard() { release(); }
};

#if !defined(_WIN32)
static inline void posix_advise_sequential(int fd) {
  #if defined(POSIX_FADV_SEQUENTIAL)
    (void)posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
  #else
    (void)fd;
  #endif
}
static inline void posix_advise_dontneed(int fd, off_t off, size_t len) {
  #if defined(POSIX_FADV_DONTNEED)
    (void)posix_fadvise(fd, off, (off_t)len, POSIX_FADV_DONTNEED);
  #else
    (void)fd; (void)off; (void)len;
  #endif
}
static inline void mmap_advise_sequential(void* p, size_t len) {
  #if defined(MADV_SEQUENTIAL)
    (void)madvise(p, len, MADV_SEQUENTIAL);
  #else
    (void)p; (void)len;
  #endif
}
static inline void mmap_advise_dontneed(void* p, size_t len) {
  #if defined(MADV_DONTNEED)
    (void)madvise(p, len, MADV_DONTNEED);
  #else
    (void)p; (void)len;
  #endif
}
#endif

static bool safe_encode_out_len(size_t in_len, size_t* out_len) {
    // Max in_len before ((in_len + 2) / 3) * 4 overflows size_t
    if (in_len > (SIZE_MAX / 4) * 3 - 2) return false;
    size_t len = ((in_len + 2) / 3) * 4;
    if (len > (size_t)PY_SSIZE_T_MAX) return false;
    *out_len = len;
    return true;
}

static void init_cpu_features() {
    std::call_once(g_cpu_once, []() {
#if BLITZB64_X86_64
  #if defined(_MSC_VER)
        int info[4] = {0, 0, 0, 0};
        __cpuid(info, 0);
        int max_leaf = info[0];
        if (max_leaf >= 1) {
            __cpuid(info, 1);
            g_has_ssse3 = (info[2] & (1 << 9)) != 0;
            bool osxsave = (info[2] & (1 << 27)) != 0;
            bool avx     = (info[2] & (1 << 28)) != 0;
            if (max_leaf >= 7 && osxsave) {
                unsigned long long xcr0 = _xgetbv(0);
                if (avx && (xcr0 & 0x6) == 0x6) {
                    int info7[4] = {0, 0, 0, 0};
                    __cpuidex(info7, 7, 0);
                    g_has_avx2 = (info7[1] & (1 << 5)) != 0;
                    bool avx512_os = (xcr0 & 0xE0) == 0xE0;
                    if (avx512_os) {
                        bool avx512f  = (info7[1] & (1 << 16)) != 0;
                        bool avx512bw = (info7[1] & (1 << 30)) != 0;
                        bool vbmi     = (info7[2] & (1 << 1)) != 0;
                        g_has_avx512vbmi = avx512f && avx512bw && vbmi;
                    }
                }
            }
        }
  #else
    #if !defined(__clang__)
        __builtin_cpu_init();
    #endif
        g_has_ssse3      = __builtin_cpu_supports("ssse3");
        g_has_avx2       = __builtin_cpu_supports("avx2");
        g_has_avx512vbmi = __builtin_cpu_supports("avx512f")
                        && __builtin_cpu_supports("avx512bw")
                        && __builtin_cpu_supports("avx512vbmi");
  #endif
#elif BLITZB64_ARM64
        g_has_neon = true;
#endif
        g_hw_threads = query_allowed_cpus();
    });
}

// ---------------------------------------------------------------------------
// Scalar tables & fallbacks
// ---------------------------------------------------------------------------
static const char B64_STD_TABLE[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char B64_URL_TABLE[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

static uint8_t B64_DEC_STD[256];
static uint8_t B64_DEC_URL[256];
alignas(16) static uint8_t COMPACT_LUT8[256][16];
static uint8_t POPCNT8[256];

static void init_dec_tables() {
    std::call_once(g_tables_once, []() {
        memset(B64_DEC_STD, 0xFF, 256);
        memset(B64_DEC_URL, 0xFF, 256);
        for (int i = 0; i < 64; ++i) {
            B64_DEC_STD[(uint8_t)B64_STD_TABLE[i]] = (uint8_t)i;
            B64_DEC_URL[(uint8_t)B64_URL_TABLE[i]] = (uint8_t)i;
        }
        for (int m = 0; m < 256; ++m) {
            memset(COMPACT_LUT8[m], 0x80, 16);
            uint8_t pos = 0;
            for (int b = 0; b < 8; ++b) {
                if (m & (1 << b)) {
                    COMPACT_LUT8[m][pos++] = (uint8_t)b;
                }
            }
            POPCNT8[m] = pos;
        }
    });
}

static size_t b64_encode_scalar(const uint8_t* BB64_RESTRICT in, size_t len, char* BB64_RESTRICT out, bool urlsafe) {
    const char* tbl = urlsafe ? B64_URL_TABLE : B64_STD_TABLE;
    size_t i = 0, j = 0;
    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | (uint32_t)in[i + 2];
        out[j]     = tbl[(v >> 18) & 0x3F];
        out[j + 1] = tbl[(v >> 12) & 0x3F];
        out[j + 2] = tbl[(v >> 6)  & 0x3F];
        out[j + 3] = tbl[v & 0x3F];
        i += 3;
        j += 4;
    }
    size_t rem = len - i;
    if (rem == 1) {
        uint32_t v = (uint32_t)in[i];
        out[j]     = tbl[(v >> 2) & 0x3F];
        out[j + 1] = tbl[(v & 0x03) << 4];
        out[j + 2] = '=';
        out[j + 3] = '=';
        j += 4;
    } else if (rem == 2) {
        uint32_t v = ((uint32_t)in[i] << 8) | (uint32_t)in[i + 1];
        out[j]     = tbl[(v >> 10) & 0x3F];
        out[j + 1] = tbl[(v >> 4)  & 0x3F];
        out[j + 2] = tbl[(v & 0x0F) << 2];
        out[j + 3] = '=';
        j += 4;
    }
    return j;
}

static bool b64_decode_scalar_strict(
    const char* BB64_RESTRICT in, size_t len, uint8_t* BB64_RESTRICT out, size_t* out_len, bool urlsafe, bool allow_padding = true
) {
    if (len == 0) { *out_len = 0; return true; }
    if (len % 4 != 0) return false;
    const uint8_t* tbl = urlsafe ? B64_DEC_URL : B64_DEC_STD;

    size_t pad = 0;
    if (allow_padding) {
        if (in[len - 1] == '=') pad++;
        if (in[len - 2] == '=') pad++;
    }

    size_t body = pad ? (len - 4) : len;
    size_t i = 0, j = 0;
    while (i < body) {
        uint8_t a = tbl[(uint8_t)in[i]];
        uint8_t b = tbl[(uint8_t)in[i + 1]];
        uint8_t c = tbl[(uint8_t)in[i + 2]];
        uint8_t d = tbl[(uint8_t)in[i + 3]];
        if ((a | b | c | d) & 0x80) return false;
        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c << 6) | (uint32_t)d;
        out[j]     = (uint8_t)(v >> 16);
        out[j + 1] = (uint8_t)(v >> 8);
        out[j + 2] = (uint8_t)v;
        i += 4;
        j += 3;
    }
    if (pad == 1) {
        uint8_t a = tbl[(uint8_t)in[i]];
        uint8_t b = tbl[(uint8_t)in[i + 1]];
        uint8_t c = tbl[(uint8_t)in[i + 2]];
        if (((a | b | c) & 0x80) || in[i + 3] != '=') return false;
        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c << 6);
        out[j]     = (uint8_t)(v >> 16);
        out[j + 1] = (uint8_t)(v >> 8);
        j += 2;
    } else if (pad == 2) {
        uint8_t a = tbl[(uint8_t)in[i]];
        uint8_t b = tbl[(uint8_t)in[i + 1]];
        if (((a | b) & 0x80) || in[i + 2] != '=' || in[i + 3] != '=') return false;
        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12);
        out[j]     = (uint8_t)(v >> 16);
        j += 1;
    }
    *out_len = j;
    return true;
}

// ---------------------------------------------------------------------------
// x86_64 SIMD Kernels: SSSE3, AVX2, AVX-512 VBMI
// ---------------------------------------------------------------------------
#if BLITZB64_X86_64

template <bool UrlSafe>
BLITZB64_TARGET_SSSE3
static size_t b64_encode_ssse3_chunk(const uint8_t* BB64_RESTRICT in, size_t len, char* BB64_RESTRICT out) {
    size_t i = 0, j = 0;
    if (len >= 20) {
        const __m128i shuf  = _mm_setr_epi8(1, 0, 2, 1, 4, 3, 5, 4, 7, 6, 8, 7, 10, 9, 11, 10);
        const __m128i mask0 = _mm_set1_epi32(0x0FC0FC00);
        const __m128i mul0  = _mm_set1_epi32(0x04000040);
        const __m128i mask1 = _mm_set1_epi32(0x003F03F0);
        const __m128i mul1  = _mm_set1_epi32(0x01000010);
        const __m128i c51   = _mm_set1_epi8(51);
        const __m128i c26   = _mm_set1_epi8(26);
        const __m128i c13   = _mm_set1_epi8(13);
        const __m128i lut   = UrlSafe
            ? _mm_setr_epi8(71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -17, 32, 65, 0, 0)
            : _mm_setr_epi8(71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -19, -16, 65, 0, 0);

        while (i + 16 <= len) {
            __m128i v = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(in + i)), shuf);
            __m128i indices = _mm_or_si128(
                _mm_mulhi_epu16(_mm_and_si128(v, mask0), mul0),
                _mm_mullo_epi16(_mm_and_si128(v, mask1), mul1)
            );
            __m128i key = _mm_or_si128(
                _mm_subs_epu8(indices, c51),
                _mm_and_si128(_mm_cmpgt_epi8(c26, indices), c13)
            );
            __m128i ascii = _mm_add_epi8(indices, _mm_shuffle_epi8(lut, key));
            _mm_storeu_si128((__m128i*)(out + j), ascii);
            i += 12;
            j += 16;
        }
    }
    j += b64_encode_scalar(in + i, len - i, out + j, UrlSafe);
    return j;
}

template <bool UrlSafe>
BLITZB64_TARGET_SSSE3
static bool b64_decode_ssse3_strict_chunk(
    const char* BB64_RESTRICT in, size_t len, uint8_t* BB64_RESTRICT out, size_t* out_len, bool allow_padding = true
) {
    if (len % 4 != 0) return false;
    if (len == 0) { *out_len = 0; return true; }

    size_t i = 0, j = 0;
    if (len >= 24) {
        const __m128i mask_0f = _mm_set1_epi8(0x0F);
        const __m128i special = _mm_set1_epi8(UrlSafe ? '_' : '/');
        const __m128i lut_lo  = UrlSafe
            ? _mm_setr_epi8(0x14,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x18,0x08,0x08,0x09,0x08,0x0A)
            : _mm_setr_epi8(0x14,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x18,0x09,0x08,0x08,0x08,0x0A);
        const __m128i lut_hi  = UrlSafe
            ? _mm_setr_epi8(0x00,0x00,0x01,0x04,0x08,0x12,0x08,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00)
            : _mm_setr_epi8(0x00,0x00,0x03,0x04,0x08,0x10,0x08,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00);
        const __m128i lut_roll = UrlSafe
            ? _mm_setr_epi8(0, 0, 17, 4, -65, -65, -71, -71, -32, 0, 0, 0, 0, 0, 0, 0)
            : _mm_setr_epi8(0, 16, 19, 4, -65, -65, -71, -71, 0, 0, 0, 0, 0, 0, 0, 0);
        const __m128i mask_3    = _mm_set1_epi8(3);
        const __m128i mul_ub    = _mm_set1_epi32(0x01400140);
        const __m128i mul_wd    = _mm_set1_epi32(0x00011000);
        const __m128i pack_shuf = _mm_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);
        const __m128i zero      = _mm_setzero_si128();

        size_t limit = len - 8;
        while (i + 16 <= limit) {
            __m128i str = _mm_loadu_si128((const __m128i*)(in + i));
            __m128i lo  = _mm_and_si128(str, mask_0f);
            __m128i hi  = _mm_and_si128(_mm_srli_epi32(str, 4), mask_0f);
            __m128i valid = _mm_and_si128(_mm_shuffle_epi8(lut_lo, lo), _mm_shuffle_epi8(lut_hi, hi));
            if (_mm_movemask_epi8(_mm_cmpeq_epi8(valid, zero)) != 0) return false;

            __m128i eq_sp = _mm_cmpeq_epi8(str, special);
            __m128i roll_key = UrlSafe
                ? _mm_add_epi8(hi, _mm_and_si128(eq_sp, mask_3))
                : _mm_add_epi8(hi, eq_sp);
            __m128i vals = _mm_add_epi8(str, _mm_shuffle_epi8(lut_roll, roll_key));
            __m128i m1 = _mm_madd_epi16(_mm_maddubs_epi16(vals, mul_ub), mul_wd);
            __m128i res = _mm_shuffle_epi8(m1, pack_shuf);
            _mm_storeu_si128((__m128i*)(out + j), res);
            i += 16;
            j += 12;
        }
    }

    size_t tail_out = 0;
    if (!b64_decode_scalar_strict(in + i, len - i, out + j, &tail_out, UrlSafe, allow_padding)) return false;
    *out_len = j + tail_out;
    return true;
}

template <bool UseStream, bool UrlSafe>
BLITZB64_TARGET_AVX2
static size_t b64_encode_avx2_chunk(const uint8_t* BB64_RESTRICT in, size_t len, char* BB64_RESTRICT out) {
    size_t i = 0, j = 0;
    if (len >= 64) {
        bool aligned_stream = false;
        if constexpr (UseStream) {
            if (((uintptr_t)out & 3) == 0) {
                while ((i < 6 || ((uintptr_t)(out + j) & 31) != 0) && (i + 3 <= len)) {
                    b64_encode_scalar(in + i, 3, out + j, UrlSafe);
                    i += 3;
                    j += 4;
                }
                aligned_stream = (((uintptr_t)(out + j) & 31) == 0);
            } else {
                b64_encode_scalar(in, 6, out, UrlSafe);
                i = 6;
                j = 8;
            }
        } else {
            b64_encode_scalar(in, 6, out, UrlSafe);
            i = 6;
            j = 8;
        }

        const __m256i shuf = _mm256_setr_epi8(
            5, 4, 6, 5,   8, 7, 9, 8,   11, 10, 12, 11,   14, 13, 15, 14,
            1, 0, 2, 1,   4, 3, 5, 4,    7,  6,  8,  7,   10,  9, 11, 10
        );
        const __m256i mask0 = _mm256_set1_epi32(0x0FC0FC00);
        const __m256i mul0  = _mm256_set1_epi32(0x04000040);
        const __m256i mask1 = _mm256_set1_epi32(0x003F03F0);
        const __m256i mul1  = _mm256_set1_epi32(0x01000010);
        const __m256i c51   = _mm256_set1_epi8(51);
        const __m256i c26   = _mm256_set1_epi8(26);
        const __m256i c13   = _mm256_set1_epi8(13);
        const __m256i lut   = UrlSafe
            ? _mm256_setr_epi8(
                71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -17, 32, 65, 0, 0,
                71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -17, 32, 65, 0, 0)
            : _mm256_setr_epi8(
                71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -19, -16, 65, 0, 0,
                71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -19, -16, 65, 0, 0);

        while (i + 28 <= len) {
            __m256i v = _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)(in + i - 4)), shuf);
            __m256i indices = _mm256_or_si256(
                _mm256_mulhi_epu16(_mm256_and_si256(v, mask0), mul0),
                _mm256_mullo_epi16(_mm256_and_si256(v, mask1), mul1)
            );
            __m256i key = _mm256_or_si256(
                _mm256_subs_epu8(indices, c51),
                _mm256_and_si256(_mm256_cmpgt_epi8(c26, indices), c13)
            );
            __m256i ascii = _mm256_add_epi8(indices, _mm256_shuffle_epi8(lut, key));
            if constexpr (UseStream) {
                if (aligned_stream) _mm256_stream_si256((__m256i*)(out + j), ascii);
                else _mm256_storeu_si256((__m256i*)(out + j), ascii);
            } else {
                _mm256_storeu_si256((__m256i*)(out + j), ascii);
            }
            i += 24;
            j += 32;
        }
        if constexpr (UseStream) {
            if (aligned_stream) _mm_sfence();
        }
    }
    j += b64_encode_scalar(in + i, len - i, out + j, UrlSafe);
    return j;
}

template <bool UrlSafe>
BLITZB64_TARGET_AVX2
static inline __m256i avx2_decode_32_packed(
    const char* BB64_RESTRICT p,
    __m256i mask_0f, __m256i special, __m256i lut_lo, __m256i lut_hi, __m256i lut_roll,
    __m256i mask_3, __m256i mul_ub, __m256i mul_wd, __m256i pack_shuf, __m256i zero,
    __m256i& err_acc
) {
    __m256i str = _mm256_loadu_si256((const __m256i*)p);
    __m256i lo  = _mm256_and_si256(str, mask_0f);
    __m256i hi  = _mm256_and_si256(_mm256_srli_epi32(str, 4), mask_0f);
    __m256i valid = _mm256_and_si256(_mm256_shuffle_epi8(lut_lo, lo), _mm256_shuffle_epi8(lut_hi, hi));
    err_acc = _mm256_or_si256(err_acc, _mm256_cmpeq_epi8(valid, zero));
    __m256i eq_sp = _mm256_cmpeq_epi8(str, special);
    __m256i roll_key = UrlSafe ? _mm256_add_epi8(hi, _mm256_and_si256(eq_sp, mask_3))
                               : _mm256_add_epi8(hi, eq_sp);
    __m256i vals = _mm256_add_epi8(str, _mm256_shuffle_epi8(lut_roll, roll_key));
    __m256i m1 = _mm256_madd_epi16(_mm256_maddubs_epi16(vals, mul_ub), mul_wd);
    return _mm256_shuffle_epi8(m1, pack_shuf);
}

template <bool UseStream, bool UrlSafe>
BLITZB64_TARGET_AVX2
static bool b64_decode_avx2_strict_chunk(
    const char* BB64_RESTRICT in, size_t len, uint8_t* BB64_RESTRICT out, size_t* out_len, bool allow_padding = true
) {
    if (len % 4 != 0) return false;
    if (len == 0) { *out_len = 0; return true; }

    size_t i = 0, j = 0;
    if (len >= 44) {
        const __m256i mask_0f = _mm256_set1_epi8(0x0F);
        const __m256i special = _mm256_set1_epi8(UrlSafe ? '_' : '/');
        const __m256i lut_lo  = UrlSafe
            ? _mm256_setr_epi8(
                0x14, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C,
                0x1C, 0x1C, 0x18, 0x08, 0x08, 0x09, 0x08, 0x0A,
                0x14, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C,
                0x1C, 0x1C, 0x18, 0x08, 0x08, 0x09, 0x08, 0x0A)
            : _mm256_setr_epi8(
                0x14, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C,
                0x1C, 0x1C, 0x18, 0x09, 0x08, 0x08, 0x08, 0x0A,
                0x14, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C,
                0x1C, 0x1C, 0x18, 0x09, 0x08, 0x08, 0x08, 0x0A);
        const __m256i lut_hi  = UrlSafe
            ? _mm256_setr_epi8(
                0x00, 0x00, 0x01, 0x04, 0x08, 0x12, 0x08, 0x10,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x01, 0x04, 0x08, 0x12, 0x08, 0x10,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00)
            : _mm256_setr_epi8(
                0x00, 0x00, 0x03, 0x04, 0x08, 0x10, 0x08, 0x10,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x03, 0x04, 0x08, 0x10, 0x08, 0x10,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
        const __m256i lut_roll = UrlSafe
            ? _mm256_setr_epi8(
                0, 0, 17, 4, -65, -65, -71, -71, -32, 0, 0, 0, 0, 0, 0, 0,
                0, 0, 17, 4, -65, -65, -71, -71, -32, 0, 0, 0, 0, 0, 0, 0)
            : _mm256_setr_epi8(
                0, 16, 19, 4, -65, -65, -71, -71, 0, 0, 0, 0, 0, 0, 0, 0,
                0, 16, 19, 4, -65, -65, -71, -71, 0, 0, 0, 0, 0, 0, 0, 0);
        const __m256i mask_3    = _mm256_set1_epi8(3);
        const __m256i mul_ub    = _mm256_set1_epi32(0x01400140);
        const __m256i mul_wd    = _mm256_set1_epi32(0x00011000);
        const __m256i pack_shuf = _mm256_setr_epi8(
            2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1,
            2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);
        const __m256i perm_idx  = _mm256_setr_epi32(0, 1, 2, 4, 5, 6, 3, 7);
        const __m256i zero      = _mm256_setzero_si256();
        __m256i err_acc = zero;

        if constexpr (UseStream) {
            size_t body_limit = len - 4;
            while (((uintptr_t)(out + j) & 31) != 0 && (i + 4 <= body_limit)) {
                size_t step_out = 0;
                if (!b64_decode_scalar_strict(in + i, 4, out + j, &step_out, UrlSafe, false)) return false;
                i += 4;
                j += 3;
            }
            if (((uintptr_t)(out + j) & 31) == 0) {
                const __m256i p0_m  = _mm256_setr_epi32(0, 1, 2, 4, 5, 6, 0, 0);
                const __m256i p1a_m = _mm256_setr_epi32(0, 0, 0, 0, 0, 0, 0, 1);
                const __m256i p1b_m = _mm256_setr_epi32(2, 4, 5, 6, 0, 0, 0, 0);
                const __m256i p2a_m = _mm256_setr_epi32(0, 0, 0, 0, 0, 1, 2, 4);
                const __m256i p2b_m = _mm256_setr_epi32(5, 6, 0, 0, 0, 0, 0, 0);
                const __m256i p3_m  = _mm256_setr_epi32(0, 0, 0, 1, 2, 4, 5, 6);

                while (i + 128 <= body_limit) {
                    __m256i pk0 = avx2_decode_32_packed<UrlSafe>(in + i,      mask_0f, special, lut_lo, lut_hi, lut_roll, mask_3, mul_ub, mul_wd, pack_shuf, zero, err_acc);
                    __m256i pk1 = avx2_decode_32_packed<UrlSafe>(in + i + 32, mask_0f, special, lut_lo, lut_hi, lut_roll, mask_3, mul_ub, mul_wd, pack_shuf, zero, err_acc);
                    __m256i pk2 = avx2_decode_32_packed<UrlSafe>(in + i + 64, mask_0f, special, lut_lo, lut_hi, lut_roll, mask_3, mul_ub, mul_wd, pack_shuf, zero, err_acc);
                    __m256i pk3 = avx2_decode_32_packed<UrlSafe>(in + i + 96, mask_0f, special, lut_lo, lut_hi, lut_roll, mask_3, mul_ub, mul_wd, pack_shuf, zero, err_acc);

                    __m256i out0 = _mm256_blend_epi32(
                        _mm256_permutevar8x32_epi32(pk0, p0_m),
                        _mm256_permutevar8x32_epi32(pk1, p1a_m), 0xC0);
                    __m256i out1 = _mm256_blend_epi32(
                        _mm256_permutevar8x32_epi32(pk1, p1b_m),
                        _mm256_permutevar8x32_epi32(pk2, p2a_m), 0xF0);
                    __m256i out2 = _mm256_blend_epi32(
                        _mm256_permutevar8x32_epi32(pk2, p2b_m),
                        _mm256_permutevar8x32_epi32(pk3, p3_m), 0xFC);

                    _mm256_stream_si256((__m256i*)(out + j),      out0);
                    _mm256_stream_si256((__m256i*)(out + j + 32), out1);
                    _mm256_stream_si256((__m256i*)(out + j + 64), out2);
                    i += 128;
                    j += 96;
                }
                _mm_sfence();
                if (!_mm256_testz_si256(err_acc, err_acc)) return false;
            }
        }

        size_t limit = len - 12;
        while (i + 32 <= limit) {
            __m256i packed = avx2_decode_32_packed<UrlSafe>(in + i, mask_0f, special, lut_lo, lut_hi, lut_roll, mask_3, mul_ub, mul_wd, pack_shuf, zero, err_acc);
            __m256i res = _mm256_permutevar8x32_epi32(packed, perm_idx);
            _mm256_storeu_si256((__m256i*)(out + j), res);
            i += 32;
            j += 24;
        }
        if (!_mm256_testz_si256(err_acc, err_acc)) {
            return false;
        }
    }

    size_t tail_out = 0;
    if (!b64_decode_scalar_strict(in + i, len - i, out + j, &tail_out, UrlSafe, allow_padding)) {
        return false;
    }
    *out_len = j + tail_out;
    return true;
}

template <bool UseStream, bool UrlSafe>
BLITZB64_TARGET_AVX512VBMI
static size_t b64_encode_avx512vbmi_chunk(const uint8_t* BB64_RESTRICT in, size_t len, char* BB64_RESTRICT out) {
    size_t i = 0, j = 0;
    if (len >= 96) {
        bool aligned_stream = false;
        if constexpr (UseStream) {
            if (((uintptr_t)out & 3) == 0) {
                while (((uintptr_t)(out + j) & 63) != 0 && (i + 3 <= len)) {
                    b64_encode_scalar(in + i, 3, out + j, UrlSafe);
                    i += 3;
                    j += 4;
                }
                aligned_stream = (((uintptr_t)(out + j) & 63) == 0);
            }
        }

        alignas(64) static const int8_t shuf_bytes[64] = {
             1,  0,  2,  1,   4,  3,  5,  4,   7,  6,  8,  7,  10,  9, 11, 10,
            13, 12, 14, 13,  16, 15, 17, 16,  19, 18, 20, 19,  22, 21, 23, 22,
            25, 24, 26, 25,  28, 27, 29, 28,  31, 30, 32, 31,  34, 33, 35, 34,
            37, 36, 38, 37,  40, 39, 41, 40,  43, 42, 44, 43,  46, 45, 47, 46
        };
        const __m512i shuf = _mm512_load_si512((const __m512i*)shuf_bytes);
        const __m512i mask0 = _mm512_set1_epi32(0x0FC0FC00);
        const __m512i mul0  = _mm512_set1_epi32(0x04000040);
        const __m512i mask1 = _mm512_set1_epi32(0x003F03F0);
        const __m512i mul1  = _mm512_set1_epi32(0x01000010);
        const char* tbl_ptr = UrlSafe ? B64_URL_TABLE : B64_STD_TABLE;
        const __m512i lut64 = _mm512_loadu_si512((const __m512i*)tbl_ptr);

        while (i + 48 <= len) {
            __m512i v = _mm512_maskz_loadu_epi8(0x0000FFFFFFFFFFFFULL, in + i);
            v = _mm512_permutexvar_epi8(shuf, v);
            __m512i indices = _mm512_or_si512(
                _mm512_mulhi_epu16(_mm512_and_si512(v, mask0), mul0),
                _mm512_mullo_epi16(_mm512_and_si512(v, mask1), mul1)
            );
            __m512i ascii = _mm512_permutexvar_epi8(indices, lut64);
            if constexpr (UseStream) {
                if (aligned_stream) _mm512_stream_si512((__m512i*)(out + j), ascii);
                else _mm512_storeu_si512((__m512i*)(out + j), ascii);
            } else {
                _mm512_storeu_si512((__m512i*)(out + j), ascii);
            }
            i += 48;
            j += 64;
        }
        if constexpr (UseStream) {
            if (aligned_stream) _mm_sfence();
        }
    }
    j += b64_encode_scalar(in + i, len - i, out + j, UrlSafe);
    return j;
}

template <bool UrlSafe>
BLITZB64_TARGET_AVX512VBMI
static bool b64_decode_avx512vbmi_strict_chunk(
    const char* BB64_RESTRICT in, size_t len, uint8_t* BB64_RESTRICT out, size_t* out_len, bool allow_padding = true
) {
    if (len % 4 != 0) return false;
    if (len == 0) { *out_len = 0; return true; }

    size_t i = 0, j = 0;
    if (len >= 68) {
        init_dec_tables();
        const uint8_t* tbl = UrlSafe ? B64_DEC_URL : B64_DEC_STD;
        const __m512i lut_lo = _mm512_loadu_si512((const __m512i*)(tbl));
        const __m512i lut_hi = _mm512_loadu_si512((const __m512i*)(tbl + 64));
        const __m512i mul_ub = _mm512_set1_epi32(0x01400140);
        const __m512i mul_wd = _mm512_set1_epi32(0x00011000);
        alignas(64) static const int8_t pack48_bytes[64] = {
             2,  1,  0,   6,  5,  4,  10,  9,  8,  14, 13, 12,
            18, 17, 16,  22, 21, 20,  26, 25, 24,  30, 29, 28,
            34, 33, 32,  38, 37, 36,  42, 41, 40,  46, 45, 44,
            50, 49, 48,  54, 53, 52,  58, 57, 56,  62, 61, 60,
             0,  0,  0,   0,  0,  0,   0,  0,  0,   0,  0,  0,  0,  0,  0,  0
        };
        const __m512i pack48 = _mm512_load_si512((const __m512i*)pack48_bytes);
        const __m512i bit7 = _mm512_set1_epi8((char)0x80);

        __mmask64 err_mask = 0;
        size_t limit = len - 4;
        while (i + 64 <= limit) {
            __m512i str  = _mm512_loadu_si512((const __m512i*)(in + i));
            __m512i vals = _mm512_permutex2var_epi8(lut_lo, str, lut_hi);
            err_mask |= _mm512_movepi8_mask(str) | _mm512_test_epi8_mask(vals, bit7);
            __m512i m1   = _mm512_madd_epi16(_mm512_maddubs_epi16(vals, mul_ub), mul_wd);
            __m512i res  = _mm512_permutexvar_epi8(pack48, m1);
            _mm512_mask_storeu_epi8(out + j, 0x0000FFFFFFFFFFFFULL, res);
            i += 64;
            j += 48;
        }
        if (err_mask != 0) return false;
    }

    size_t tail_out = 0;
    if (!b64_decode_scalar_strict(in + i, len - i, out + j, &tail_out, UrlSafe, allow_padding)) return false;
    *out_len = j + tail_out;
    return true;
}

#endif // BLITZB64_X86_64

#if BLITZB64_ARM64
static inline uint8x16x4_t neon_load_u8x4(const uint8_t* p) {
    uint8x16x4_t r;
    r.val[0] = vld1q_u8(p);
    r.val[1] = vld1q_u8(p + 16);
    r.val[2] = vld1q_u8(p + 32);
    r.val[3] = vld1q_u8(p + 48);
    return r;
}

template <bool UrlSafe>
static size_t b64_encode_neon_chunk(const uint8_t* BB64_RESTRICT in, size_t len, char* BB64_RESTRICT out) {
    size_t i = 0, j = 0;
    if (len >= 48) {
        const char* tbl_ptr = UrlSafe ? B64_URL_TABLE : B64_STD_TABLE;
        uint8x16x4_t lut = neon_load_u8x4((const uint8_t*)tbl_ptr);
        uint8x16_t mask3f = vdupq_n_u8(0x3F);

        while (i + 48 <= len) {
            uint8x16x3_t src = vld3q_u8(in + i);
            uint8x16_t b0 = src.val[0], b1 = src.val[1], b2 = src.val[2];

            uint8x16_t c0 = vshrq_n_u8(b0, 2);
            uint8x16_t c1 = vandq_u8(vorrq_u8(vshlq_n_u8(b0, 4), vshrq_n_u8(b1, 4)), mask3f);
            uint8x16_t c2 = vandq_u8(vorrq_u8(vshlq_n_u8(b1, 2), vshrq_n_u8(b2, 6)), mask3f);
            uint8x16_t c3 = vandq_u8(b2, mask3f);

            uint8x16x4_t dst;
            dst.val[0] = vqtbl4q_u8(lut, c0);
            dst.val[1] = vqtbl4q_u8(lut, c1);
            dst.val[2] = vqtbl4q_u8(lut, c2);
            dst.val[3] = vqtbl4q_u8(lut, c3);
            vst4q_u8((uint8_t*)(out + j), dst);

            i += 48;
            j += 64;
        }
    }
    j += b64_encode_scalar(in + i, len - i, out + j, UrlSafe);
    return j;
}

template <bool UrlSafe>
static bool b64_decode_neon_strict_chunk(
    const char* BB64_RESTRICT in, size_t len, uint8_t* BB64_RESTRICT out, size_t* out_len, bool allow_padding = true
) {
    if (len % 4 != 0) return false;
    if (len == 0) { *out_len = 0; return true; }

    size_t i = 0, j = 0;
    if (len >= 68) {
        init_dec_tables();
        const uint8_t* tbl = UrlSafe ? B64_DEC_URL : B64_DEC_STD;
        uint8x16x4_t lut_lo = neon_load_u8x4(tbl);
        uint8x16x4_t lut_hi = neon_load_u8x4(tbl + 64);
        uint8x16_t off64 = vdupq_n_u8(64);
        uint8x16_t err_acc = vdupq_n_u8(0);

        size_t limit = len - 4;
        while (i + 64 <= limit) {
            uint8x16x4_t s = vld4q_u8((const uint8_t*)(in + i));
            auto map_vec = [&](uint8x16_t c) -> uint8x16_t {
                uint8x16_t v0 = vqtbl4q_u8(lut_lo, c);
                uint8x16_t v1 = vqtbl4q_u8(lut_hi, vsubq_u8(c, off64));
                uint8x16_t hi_mask = vcgeq_u8(c, off64);
                uint8x16_t val = vbslq_u8(hi_mask, v1, v0);
                uint8x16_t oob = vcgeq_u8(c, vdupq_n_u8(128));
                val = vorrq_u8(val, vandq_u8(oob, vdupq_n_u8(0x80)));
                err_acc = vorrq_u8(err_acc, val);
                return val;
            };
            uint8x16_t a = map_vec(s.val[0]);
            uint8x16_t b = map_vec(s.val[1]);
            uint8x16_t c = map_vec(s.val[2]);
            uint8x16_t d = map_vec(s.val[3]);

            uint8x16x3_t dst;
            dst.val[0] = vorrq_u8(vshlq_n_u8(a, 2), vshrq_n_u8(b, 4));
            dst.val[1] = vorrq_u8(vshlq_n_u8(b, 4), vshrq_n_u8(c, 2));
            dst.val[2] = vorrq_u8(vshlq_n_u8(c, 6), d);
            vst3q_u8(out + j, dst);

            i += 64;
            j += 48;
        }
        if (vmaxvq_u8(vandq_u8(err_acc, vdupq_n_u8(0x80))) != 0) {
            return false;
        }
    }

    size_t tail_out = 0;
    if (!b64_decode_scalar_strict(in + i, len - i, out + j, &tail_out, UrlSafe, allow_padding)) return false;
    *out_len = j + tail_out;
    return true;
}
#endif // BLITZB64_ARM64

// ---------------------------------------------------------------------------
// Fast SIMD-assisted non-strict counting & stripping
// ---------------------------------------------------------------------------
static bool has_non_b64_prefix(const char* in, size_t len, bool urlsafe) {
    const uint8_t* tbl = urlsafe ? B64_DEC_URL : B64_DEC_STD;
    size_t n = len < 256 ? len : 256;
    for (size_t i = 0; i < n; ++i) {
        uint8_t ch = (uint8_t)in[i];
        if (ch == '=') {
            if (i + 2 < len) return true;
        } else if (tbl[ch] & 0x80) {
            return true;
        }
    }
    return false;
}

#if BLITZB64_X86_64
BLITZB64_TARGET_AVX2
static size_t count_valid_avx2(const char* BB64_RESTRICT in, size_t len, bool urlsafe, bool* saw_pad) {
    const uint8_t* tbl = urlsafe ? B64_DEC_URL : B64_DEC_STD;
    size_t i = 0, total = 0;
    if (len >= 32) {
        const __m256i mask_0f = _mm256_set1_epi8(0x0F);
        const __m256i eq_ch   = _mm256_set1_epi8('=');
        const __m256i ones    = _mm256_set1_epi8(1);
        const __m256i zero    = _mm256_setzero_si256();
        const __m256i lut_lo  = urlsafe
            ? _mm256_setr_epi8(
                0x14,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x18,0x08,0x08,0x09,0x08,0x0A,
                0x14,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x18,0x08,0x08,0x09,0x08,0x0A)
            : _mm256_setr_epi8(
                0x14,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x18,0x09,0x08,0x08,0x08,0x0A,
                0x14,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x18,0x09,0x08,0x08,0x08,0x0A);
        const __m256i lut_hi  = urlsafe
            ? _mm256_setr_epi8(
                0x00,0x00,0x01,0x04,0x08,0x12,0x08,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                0x00,0x00,0x01,0x04,0x08,0x12,0x08,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00)
            : _mm256_setr_epi8(
                0x00,0x00,0x03,0x04,0x08,0x10,0x08,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                0x00,0x00,0x03,0x04,0x08,0x10,0x08,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00);

        while (i + 32 <= len) {
            __m256i acc = zero;
            size_t inner_end = std::min(len - (len - i) % 32, i + 255 * 32);
            while (i + 32 <= inner_end) {
                __m256i str = _mm256_loadu_si256((const __m256i*)(in + i));
                if (!_mm256_testz_si256(_mm256_cmpeq_epi8(str, eq_ch), ones)) {
                    __m256i s = _mm256_sad_epu8(acc, zero);
                    uint64_t tmp[4]; _mm256_storeu_si256((__m256i*)tmp, s);
                    total += (size_t)(tmp[0] + tmp[1] + tmp[2] + tmp[3]);
                    goto scalar_tail;
                }
                __m256i lo = _mm256_and_si256(str, mask_0f);
                __m256i hi = _mm256_and_si256(_mm256_srli_epi32(str, 4), mask_0f);
                __m256i valid = _mm256_and_si256(_mm256_shuffle_epi8(lut_lo, lo), _mm256_shuffle_epi8(lut_hi, hi));
                __m256i is_ok = _mm256_andnot_si256(_mm256_cmpeq_epi8(valid, zero), ones);
                acc = _mm256_add_epi8(acc, is_ok);
                i += 32;
            }
            __m256i s = _mm256_sad_epu8(acc, zero);
            uint64_t tmp[4]; _mm256_storeu_si256((__m256i*)tmp, s);
            total += (size_t)(tmp[0] + tmp[1] + tmp[2] + tmp[3]);
        }
    }
scalar_tail:
    for (; i < len; ++i) {
        uint8_t ch = (uint8_t)in[i];
        if (ch == '=') { *saw_pad = true; break; }
        total += (size_t)((tbl[ch] & 0x80) == 0);
    }
    return total;
}
#endif

static size_t count_valid_chars(const char* BB64_RESTRICT in, size_t len, bool urlsafe, bool* saw_pad) {
#if BLITZB64_X86_64
    if (g_has_avx2) return count_valid_avx2(in, len, urlsafe, saw_pad);
#endif
    const uint8_t* tbl = urlsafe ? B64_DEC_URL : B64_DEC_STD;
    size_t total = 0;
    for (size_t i = 0; i < len; ++i) {
        uint8_t ch = (uint8_t)in[i];
        if (ch == '=') { *saw_pad = true; break; }
        total += (size_t)((tbl[ch] & 0x80) == 0);
    }
    return total;
}

#if BLITZB64_X86_64
BLITZB64_TARGET_AVX2
static size_t strip_valid_avx2(const char* BB64_RESTRICT in, size_t len, char* BB64_RESTRICT clean, bool urlsafe, bool* saw_pad) {
    const uint8_t* tbl = urlsafe ? B64_DEC_URL : B64_DEC_STD;
    size_t i = 0, out_n = 0;

    if (len >= 32) {
        const __m256i mask_0f = _mm256_set1_epi8(0x0F);
        const __m256i eq_ch   = _mm256_set1_epi8('=');
        const __m256i lut_lo  = urlsafe
            ? _mm256_setr_epi8(
                0x14,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x18,0x08,0x08,0x09,0x08,0x0A,
                0x14,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x18,0x08,0x08,0x09,0x08,0x0A)
            : _mm256_setr_epi8(
                0x14,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x18,0x09,0x08,0x08,0x08,0x0A,
                0x14,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x1C,0x18,0x09,0x08,0x08,0x08,0x0A);
        const __m256i lut_hi  = urlsafe
            ? _mm256_setr_epi8(
                0x00,0x00,0x01,0x04,0x08,0x12,0x08,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                0x00,0x00,0x01,0x04,0x08,0x12,0x08,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00)
            : _mm256_setr_epi8(
                0x00,0x00,0x03,0x04,0x08,0x10,0x08,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                0x00,0x00,0x03,0x04,0x08,0x10,0x08,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00);
        const __m256i zero = _mm256_setzero_si256();

        while (i + 32 <= len) {
            __m256i str = _mm256_loadu_si256((const __m256i*)(in + i));
            __m256i lo  = _mm256_and_si256(str, mask_0f);
            __m256i hi  = _mm256_and_si256(_mm256_srli_epi32(str, 4), mask_0f);
            __m256i inv = _mm256_cmpeq_epi8(
                _mm256_and_si256(_mm256_shuffle_epi8(lut_lo, lo), _mm256_shuffle_epi8(lut_hi, hi)), zero);
            uint32_t inv_mask = (uint32_t)_mm256_movemask_epi8(inv);
            if (inv_mask == 0) {
                _mm256_storeu_si256((__m256i*)(clean + out_n), str);
                out_n += 32;
                i += 32;
            } else {
                uint32_t eq_mask = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(str, eq_ch));
                if (eq_mask != 0) break;
                uint32_t ok_mask = ~inv_mask;
                __m128i lo128 = _mm256_castsi256_si128(str);
                __m128i hi128 = _mm256_extracti128_si256(str, 1);

                uint8_t m0 = (uint8_t)(ok_mask & 0xFF);
                _mm_storel_epi64((__m128i*)(clean + out_n), _mm_shuffle_epi8(lo128, _mm_load_si128((const __m128i*)COMPACT_LUT8[m0])));
                out_n += POPCNT8[m0];

                uint8_t m1 = (uint8_t)((ok_mask >> 8) & 0xFF);
                _mm_storel_epi64((__m128i*)(clean + out_n), _mm_shuffle_epi8(_mm_srli_si128(lo128, 8), _mm_load_si128((const __m128i*)COMPACT_LUT8[m1])));
                out_n += POPCNT8[m1];

                uint8_t m2 = (uint8_t)((ok_mask >> 16) & 0xFF);
                _mm_storel_epi64((__m128i*)(clean + out_n), _mm_shuffle_epi8(hi128, _mm_load_si128((const __m128i*)COMPACT_LUT8[m2])));
                out_n += POPCNT8[m2];

                uint8_t m3 = (uint8_t)((ok_mask >> 24) & 0xFF);
                _mm_storel_epi64((__m128i*)(clean + out_n), _mm_shuffle_epi8(_mm_srli_si128(hi128, 8), _mm_load_si128((const __m128i*)COMPACT_LUT8[m3])));
                out_n += POPCNT8[m3];

                i += 32;
            }
        }
    }

    for (; i < len; ++i) {
        uint8_t ch = (uint8_t)in[i];
        if (ch == '=') { *saw_pad = true; break; }
        uint8_t is_ok = (uint8_t)((tbl[ch] & 0x80) == 0);
        clean[out_n] = (char)ch;
        out_n += is_ok;
    }
    return out_n;
}
#endif

static size_t strip_invalid_to_buf(const char* BB64_RESTRICT in, size_t len, char* BB64_RESTRICT clean, bool urlsafe, bool* saw_pad) {
#if BLITZB64_X86_64
    if (g_has_avx2) return strip_valid_avx2(in, len, clean, urlsafe, saw_pad);
#endif
    const uint8_t* tbl = urlsafe ? B64_DEC_URL : B64_DEC_STD;
    size_t out_n = 0;
    for (size_t i = 0; i < len; ++i) {
        uint8_t ch = (uint8_t)in[i];
        if (ch == '=') { *saw_pad = true; break; }
        uint8_t is_ok = (uint8_t)((tbl[ch] & 0x80) == 0);
        clean[out_n] = (char)ch;
        out_n += is_ok;
    }
    return out_n;
}

// ---------------------------------------------------------------------------
// Resource-Aware, Exception-Safe, Deadlock-Free Parallel Task Dispatcher
// ---------------------------------------------------------------------------
static constexpr size_t MIN_BYTES_PER_THREAD = 256ULL * 1024ULL;
static constexpr int MAX_THREADS_CAP = 32;

static int resolve_threads(int requested, size_t data_len, size_t per_thread_mem = 0) {
    if (data_len < MIN_BYTES_PER_THREAD) return 1;
    if (is_low_memory_pressure()) return 1;

    // Live OS CPU affinity / quota + configured global worker cap
    unsigned max_w = effective_max_workers();
    int t = requested > 0 ? requested : (int)max_w;
    if (requested <= 0 && t > (int)max_w) t = (int)max_w;
    if (g_cfg_max_workers.load(std::memory_order_relaxed) > 0 && t > (int)max_w) t = (int)max_w;
    if (t > MAX_THREADS_CAP) t = MAX_THREADS_CAP;

    // Respect global CPU budget across concurrent requests to prevent 800-thread storms
    unsigned used_extra = g_active_extra_workers.load(std::memory_order_relaxed);
    unsigned max_extra = (max_w > 1) ? (max_w - 1) : 0;
    unsigned free_extra = (used_extra < max_extra) ? (max_extra - used_extra) : 0;
    if (t > (int)(1 + free_extra)) t = (int)(1 + free_extra);

    // Never launch more threads than meaningful work slices
    size_t by_work = data_len / MIN_BYTES_PER_THREAD;
    if (by_work < 1) by_work = 1;
    if ((size_t)t > by_work) t = (int)by_work;

    // Live OS memory availability check: scale down threads if RAM is constrained
    uint64_t avail_mem = query_available_memory_bytes();
    if (avail_mem < 64ULL * 1024ULL * 1024ULL) {
        return 1; // Low memory mode: avoid thread stack + per-thread buffer overhead
    }
    if (per_thread_mem > 0) {
        uint64_t max_by_mem = (avail_mem / 4) / (uint64_t)per_thread_mem;
        if (max_by_mem < 1) max_by_mem = 1;
        if ((uint64_t)t > max_by_mem) t = (int)max_by_mem;
    }
    if (t < 1) t = 1;
    return t;
}

template <typename Fn>
static void dispatch_parallel(int t, Fn&& fn) noexcept {
    if (t <= 1) {
        fn(0);
        return;
    }
    if (t > MAX_THREADS_CAP) t = MAX_THREADS_CAP;

    // Claim only globally budgeted helper worker slots; remaining tasks run safely inline
    WorkerSlotGuard wguard;
    int spawn_n = (int)wguard.acquire((unsigned)(t - 1));
    if (spawn_n <= 0) {
        for (int k = 0; k < t; ++k) fn(k);
        return;
    }

#if defined(_WIN32)
    struct WorkItem {
        Fn* fn_ptr;
        int idx;
    };
    WorkItem items[MAX_THREADS_CAP];
    PTP_WORK works[MAX_THREADS_CAP] = {};
    auto cb = [](PTP_CALLBACK_INSTANCE, PVOID ctx, PTP_WORK) {
        WorkItem* w = (WorkItem*)ctx;
        (*w->fn_ptr)(w->idx);
    };
    for (int k = 0; k < spawn_n; ++k) {
        items[k] = WorkItem{&fn, k};
        works[k] = CreateThreadpoolWork(cb, &items[k], nullptr);
        if (works[k]) {
            SubmitThreadpoolWork(works[k]);
        } else {
            // OS threadpool resource failure -> safe inline execution (no deadlock, no crash)
            fn(k);
        }
    }
    for (int k = spawn_n; k < t; ++k) {
        fn(k);
    }
    for (int k = 0; k < spawn_n; ++k) {
        if (works[k]) {
            WaitForThreadpoolWorkCallbacks(works[k], FALSE);
            CloseThreadpoolWork(works[k]);
        }
    }
#else
    struct ThreadJoinGuard {
        std::thread threads[MAX_THREADS_CAP];
        int count = 0;
        ~ThreadJoinGuard() {
            for (int i = 0; i < count; ++i) {
                if (threads[i].joinable()) {
                    try { threads[i].join(); } catch (...) {}
                }
            }
        }
    } guard;

    for (int k = 0; k < spawn_n; ++k) {
        try {
            guard.threads[guard.count] = std::thread([&fn, k]() { fn(k); });
            guard.count++;
        } catch (const std::system_error&) {
            // OS refused thread creation (EAGAIN / RLIMIT_NPROC / ENOMEM) -> run inline safely
            fn(k);
        } catch (...) {
            fn(k);
        }
    }
    for (int k = spawn_n; k < t; ++k) {
        fn(k);
    }
    // ~ThreadJoinGuard guarantees every spawned thread is joined before returning
#endif
}

static void encode_slice(const uint8_t* in, size_t len, char* out, bool urlsafe, bool stream) {
#if BLITZB64_X86_64
    if (g_has_avx512vbmi) {
        if (urlsafe) {
            if (stream) b64_encode_avx512vbmi_chunk<true, true>(in, len, out);
            else b64_encode_avx512vbmi_chunk<false, true>(in, len, out);
        } else {
            if (stream) b64_encode_avx512vbmi_chunk<true, false>(in, len, out);
            else b64_encode_avx512vbmi_chunk<false, false>(in, len, out);
        }
        return;
    }
    if (g_has_avx2) {
        if (urlsafe) {
            if (stream) b64_encode_avx2_chunk<true, true>(in, len, out);
            else b64_encode_avx2_chunk<false, true>(in, len, out);
        } else {
            if (stream) b64_encode_avx2_chunk<true, false>(in, len, out);
            else b64_encode_avx2_chunk<false, false>(in, len, out);
        }
        return;
    }
    if (g_has_ssse3) {
        if (urlsafe) b64_encode_ssse3_chunk<true>(in, len, out);
        else b64_encode_ssse3_chunk<false>(in, len, out);
        return;
    }
#elif BLITZB64_ARM64
    if (g_has_neon) {
        if (urlsafe) b64_encode_neon_chunk<true>(in, len, out);
        else b64_encode_neon_chunk<false>(in, len, out);
        return;
    }
#endif
    b64_encode_scalar(in, len, out, urlsafe);
}

static bool decode_slice_strict(const char* in, size_t len, uint8_t* out, size_t* out_len, bool urlsafe, bool allow_padding, bool stream) {
#if BLITZB64_X86_64
    if (g_has_avx512vbmi) {
        return urlsafe
            ? b64_decode_avx512vbmi_strict_chunk<true>(in, len, out, out_len, allow_padding)
            : b64_decode_avx512vbmi_strict_chunk<false>(in, len, out, out_len, allow_padding);
    }
    if (g_has_avx2) {
        if (urlsafe) {
            return stream
                ? b64_decode_avx2_strict_chunk<true, true>(in, len, out, out_len, allow_padding)
                : b64_decode_avx2_strict_chunk<false, true>(in, len, out, out_len, allow_padding);
        } else {
            return stream
                ? b64_decode_avx2_strict_chunk<true, false>(in, len, out, out_len, allow_padding)
                : b64_decode_avx2_strict_chunk<false, false>(in, len, out, out_len, allow_padding);
        }
    }
    if (g_has_ssse3) {
        return urlsafe
            ? b64_decode_ssse3_strict_chunk<true>(in, len, out, out_len, allow_padding)
            : b64_decode_ssse3_strict_chunk<false>(in, len, out, out_len, allow_padding);
    }
#elif BLITZB64_ARM64
    if (g_has_neon) {
        return urlsafe
            ? b64_decode_neon_strict_chunk<true>(in, len, out, out_len, allow_padding)
            : b64_decode_neon_strict_chunk<false>(in, len, out, out_len, allow_padding);
    }
#endif
    (void)stream;
    return b64_decode_scalar_strict(in, len, out, out_len, urlsafe, allow_padding);
}

static void parallel_encode(const uint8_t* in, size_t len, char* out, bool urlsafe, bool use_stream, int req_threads) {
    int t = resolve_threads(req_threads, len);
    if (t == 1 || len < MIN_BYTES_PER_THREAD) {
        encode_slice(in, len, out, urlsafe, use_stream);
        return;
    }

    size_t chunk = ((len / (size_t)t) / 48) * 48;
    if (chunk == 0) {
        encode_slice(in, len, out, urlsafe, use_stream);
        return;
    }

    dispatch_parallel(t, [&](int k) {
        size_t s = (size_t)k * chunk;
        size_t e = (k == t - 1) ? len : (size_t)(k + 1) * chunk;
        encode_slice(in + s, e - s, out + (s / 3) * 4, urlsafe, use_stream);
    });
}

static bool parallel_decode_strict(const char* in, size_t len, uint8_t* out, size_t* out_len, bool urlsafe, bool use_stream, int req_threads) {
    if (len == 0) { *out_len = 0; return true; }
    if (len % 4 != 0) return false;

    size_t pad = 0;
    if (in[len - 1] == '=') pad++;
    if (in[len - 2] == '=') pad++;
    size_t expected_out = (len / 4) * 3 - pad;

    int t = resolve_threads(req_threads, len);
    if (t == 1 || len < MIN_BYTES_PER_THREAD) {
        size_t actual = 0;
        bool ok = decode_slice_strict(in, len, out, &actual, urlsafe, true, use_stream);
        if (ok) *out_len = actual;
        return ok;
    }

    size_t chunk = ((len / (size_t)t) / 64) * 64;
    if (chunk == 0 || (size_t)(t - 1) * chunk >= len - 4) {
        size_t actual = 0;
        bool ok = decode_slice_strict(in, len, out, &actual, urlsafe, true, use_stream);
        if (ok) *out_len = actual;
        return ok;
    }

    std::atomic<bool> ok_flag{true};
    dispatch_parallel(t, [&](int k) {
        size_t s = (size_t)k * chunk;
        size_t e = (k == t - 1) ? len : (size_t)(k + 1) * chunk;
        size_t dummy = 0;
        if (!decode_slice_strict(in + s, e - s, out + (s / 4) * 3, &dummy, urlsafe, k == (t - 1), use_stream)) {
            ok_flag.store(false, std::memory_order_relaxed);
        }
    });

    if (!ok_flag.load(std::memory_order_relaxed)) return false;
    *out_len = expected_out;
    return true;
}

// ---------------------------------------------------------------------------
// Non-strict MIME / whitespace-wrapped decoder (OOM-safe, zero GIL deadlock)
// ---------------------------------------------------------------------------
struct NonStrictPlan {
    int t = 1;
    int active = 1;
    size_t slice = 0;
    size_t total_chars = 0;
    size_t exact_out = 0;
    bool use_parallel = false;
    size_t lens[MAX_THREADS_CAP] = {};
    uint8_t pads[MAX_THREADS_CAP] = {};
    size_t char_off[MAX_THREADS_CAP + 1] = {};
    char head3[MAX_THREADS_CAP * 3] = {};
    char tail3[MAX_THREADS_CAP * 3] = {};
    size_t skip_head[MAX_THREADS_CAP] = {};
};

static void plan_non_strict_parallel(const char* BB64_RESTRICT in, size_t len, bool urlsafe, int req_threads, NonStrictPlan& plan) {
    const uint8_t* tbl = urlsafe ? B64_DEC_URL : B64_DEC_STD;
    plan.use_parallel = false;
    if (len < 512 * 1024) return;

    constexpr size_t STRIP_BYTES = 256 * 1024;
    int t = resolve_threads(req_threads, len, STRIP_BYTES);
    if (t <= 1) return;

    size_t slice = len / (size_t)t;
    plan.t = t;
    plan.slice = slice;

    dispatch_parallel(t, [&](int k) {
        size_t s = (size_t)k * slice;
        size_t e = (k == t - 1) ? len : (size_t)(k + 1) * slice;
        bool sp = false;
        plan.lens[k] = count_valid_chars(in + s, e - s, urlsafe, &sp);
        plan.pads[k] = sp ? 1 : 0;
    });

    int active = t;
    for (int k = 0; k < t; ++k) {
        if (plan.pads[k]) { active = k + 1; break; }
    }
    plan.active = active;

    plan.char_off[0] = 0;
    bool all_big = true;
    for (int k = 0; k < active; ++k) {
        plan.char_off[k + 1] = plan.char_off[k] + plan.lens[k];
        if (plan.lens[k] < 16) all_big = false;
    }
    size_t total_chars = plan.char_off[active];
    if (!all_big || total_chars < 64) return;

    plan.total_chars = total_chars;
    size_t rem = total_chars % 4;
    plan.exact_out = (total_chars / 4) * 3 + (rem >= 2 ? (rem - 1) : 0);

    for (int k = 0; k < active; ++k) {
        size_t s = (size_t)k * slice;
        size_t e = (k == t - 1) ? len : (size_t)(k + 1) * slice;
        size_t got = 0;
        for (size_t p = s; p < e && got < 3; ++p) {
            uint8_t ch = (uint8_t)in[p];
            if (ch == '=') break;
            if ((tbl[ch] & 0x80) == 0) plan.head3[k * 3 + got++] = (char)ch;
        }
        size_t slice_end = e;
        if (plan.pads[k]) {
            const char* eqp = (const char*)memchr(in + s, '=', e - s);
            if (eqp) slice_end = (size_t)(eqp - in);
        }
        size_t rgot = 0;
        for (size_t p = slice_end; p > s && rgot < 3; --p) {
            uint8_t ch = (uint8_t)in[p - 1];
            if ((tbl[ch] & 0x80) == 0) {
                plan.tail3[k * 3 + (2 - rgot)] = (char)ch;
                rgot++;
            }
        }
    }
    plan.use_parallel = true;
}

static bool execute_non_strict_parallel(const char* BB64_RESTRICT in, size_t len, uint8_t* BB64_RESTRICT out, size_t* out_len, bool urlsafe, NonStrictPlan& plan) {
    const uint8_t* tbl = urlsafe ? B64_DEC_URL : B64_DEC_STD;
    int t = plan.t;
    int active = plan.active;
    size_t slice = plan.slice;

    for (int k = 0; k < active - 1; ++k) {
        size_t end_mod = plan.char_off[k + 1] % 4;
        if (end_mod != 0) {
            size_t need = 4 - end_mod;
            char quad[4];
            size_t idx = 0;
            for (size_t q = 0; q < end_mod; ++q) quad[idx++] = plan.tail3[k * 3 + (3 - end_mod + q)];
            for (size_t q = 0; q < need; ++q) quad[idx++] = plan.head3[(k + 1) * 3 + q];
            plan.skip_head[k + 1] = need;
            size_t quad_out_off = ((plan.char_off[k + 1] - end_mod) / 4) * 3;
            size_t dummy = 0;
            b64_decode_scalar_strict(quad, 4, out + quad_out_off, &dummy, urlsafe, false);
        }
    }

    std::atomic<bool> mem_ok{true};
    dispatch_parallel(active, [&](int k) {
        size_t s = (size_t)k * slice;
        size_t e = (k == t - 1) ? len : (size_t)(k + 1) * slice;
        size_t sh = plan.skip_head[k];
        size_t avail = plan.lens[k] - sh;
        size_t end_trim = (k < active - 1) ? (plan.char_off[k + 1] % 4) : (plan.total_chars % 4);
        size_t dec_chars = avail - end_trim;
        if (dec_chars == 0) return;

        size_t skipped = 0;
        while (skipped < sh && s < e) {
            uint8_t ch = (uint8_t)in[s++];
            if ((tbl[ch] & 0x80) == 0) skipped++;
        }

        constexpr size_t STRIP = 256 * 1024;
        char* clean = (char*)malloc(STRIP + 64);
        if (!clean) {
            mem_ok.store(false, std::memory_order_relaxed);
            return;
        }
        size_t out_off = ((plan.char_off[k] + sh) / 4) * 3;
        size_t carry = 0, produced = 0;
        bool sp = false;
        while (s < e && produced < dec_chars && !sp) {
            size_t take = std::min(STRIP - carry, e - s);
            size_t n = strip_invalid_to_buf(in + s, take, clean + carry, urlsafe, &sp);
            s += take;
            size_t tot = carry + n;
            if (produced + tot > dec_chars) tot = dec_chars - produced;
            size_t full4 = (tot / 4) * 4;
            if (full4 > 0) {
                size_t dn = 0;
                decode_slice_strict(clean, full4, out + out_off, &dn, urlsafe, false, false);
                out_off += dn;
                produced += full4;
            }
            carry = tot - full4;
            if (carry > 0) memmove(clean, clean + full4, carry);
        }
        free(clean);
    });

    if (!mem_ok.load(std::memory_order_relaxed)) return false;

    size_t j = (plan.total_chars / 4) * 3;
    size_t rem = plan.total_chars % 4;
    if (rem >= 2) {
        const char* t3 = &plan.tail3[(active - 1) * 3 + (3 - rem)];
        uint8_t a = tbl[(uint8_t)t3[0]];
        uint8_t b = tbl[(uint8_t)t3[1]];
        if (rem == 2) {
            out[j++] = (uint8_t)((a << 2) | (b >> 4));
        } else {
            uint8_t c = tbl[(uint8_t)t3[2]];
            out[j++] = (uint8_t)((a << 2) | (b >> 4));
            out[j++] = (uint8_t)(((b & 0x0F) << 4) | (c >> 2));
        }
    }
    *out_len = j;
    return true;
}

static bool b64_decode_non_strict(
    const char* BB64_RESTRICT in, size_t len, uint8_t* BB64_RESTRICT out, size_t* out_len, bool urlsafe, int req_threads = 0
) {
    NonStrictPlan plan;
    plan_non_strict_parallel(in, len, urlsafe, req_threads, plan);
    if (plan.use_parallel) {
        return execute_non_strict_parallel(in, len, out, out_len, urlsafe, plan);
    }

    const uint8_t* tbl = urlsafe ? B64_DEC_URL : B64_DEC_STD;
    if (len >= 65536) {
        constexpr size_t STRIP = 256 * 1024;
        char* clean = (char*)malloc(STRIP + 64);
        if (clean) {
            size_t j = 0, carry = 0, pos = 0;
            bool saw_pad = false;
            while (pos < len && !saw_pad) {
                size_t take = std::min(STRIP - carry, len - pos);
                size_t n = strip_invalid_to_buf(in + pos, take, clean + carry, urlsafe, &saw_pad);
                pos += take;
                size_t total = carry + n;
                size_t full4 = (total / 4) * 4;
                if (full4 > 0) {
                    size_t dec_n = 0;
                    decode_slice_strict(clean, full4, out + j, &dec_n, urlsafe, false, false);
                    j += dec_n;
                }
                carry = total - full4;
                if (carry > 0) memmove(clean, clean + full4, carry);
            }
            if (carry >= 2) {
                uint8_t a = tbl[(uint8_t)clean[0]], b = tbl[(uint8_t)clean[1]];
                if (carry == 2) out[j++] = (uint8_t)((a << 2) | (b >> 4));
                else {
                    uint8_t c = tbl[(uint8_t)clean[2]];
                    out[j++] = (uint8_t)((a << 2) | (b >> 4));
                    out[j++] = (uint8_t)(((b & 0x0F) << 4) | (c >> 2));
                }
            }
            free(clean);
            *out_len = j;
            return true;
        }
    }

    uint32_t acc = 0;
    int bits = 0;
    size_t j = 0;
    for (size_t i = 0; i < len; ++i) {
        uint8_t ch = (uint8_t)in[i];
        if (ch == '=') break;
        uint8_t val = tbl[ch];
        if (val & 0x80) continue;
        acc = (acc << 6) | val;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[j++] = (uint8_t)((acc >> bits) & 0xFF);
        }
    }
    *out_len = j;
    return true;
}

// ---------------------------------------------------------------------------
// Platform Path, Same-File Detection, Safe Chunked I/O, & Error Helpers
// ---------------------------------------------------------------------------
#if defined(_WIN32)
using NativePath = std::vector<wchar_t>;
using PlatformErr = DWORD;

static bool py_to_native_path(PyObject* obj, NativePath& out) {
    PyObject* fs_path = PyOS_FSPath(obj);
    if (!fs_path) return false;
    PyObject* unicode_path = nullptr;
    if (PyUnicode_Check(fs_path)) {
        unicode_path = fs_path;
        Py_INCREF(unicode_path);
    } else if (PyBytes_Check(fs_path)) {
        unicode_path = PyUnicode_DecodeFSDefaultAndSize(PyBytes_AsString(fs_path), PyBytes_Size(fs_path));
    } else {
        PyErr_SetString(PyExc_TypeError, "Path must be str, bytes, or os.PathLike");
        Py_DECREF(fs_path);
        return false;
    }
    Py_DECREF(fs_path);
    if (!unicode_path) return false;

    Py_ssize_t wlen = 0;
    wchar_t* wstr = PyUnicode_AsWideCharString(unicode_path, &wlen);
    Py_DECREF(unicode_path);
    if (!wstr) return false;
    try {
        out.assign(wstr, wstr + wlen);
        out.push_back(L'\0');
    } catch (const std::bad_alloc&) {
        PyMem_Free(wstr);
        PyErr_NoMemory();
        return false;
    }
    PyMem_Free(wstr);
    return true;
}

static void set_platform_error(const char* prefix, PlatformErr err) {
    wchar_t* msg = nullptr;
    DWORD n = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), (LPWSTR)&msg, 0, nullptr
    );
    if (n && msg) {
        PyObject* u = PyUnicode_FromWideChar(msg, (Py_ssize_t)n);
        LocalFree(msg);
        if (u) {
            PyErr_Format(PyExc_OSError, "%s (WinError %lu): %U", prefix, (unsigned long)err, u);
            Py_DECREF(u);
            return;
        }
    }
    PyErr_Format(PyExc_OSError, "%s (WinError %lu)", prefix, (unsigned long)err);
}

static bool win_read_exact(HANDLE h, void* buf, size_t len, DWORD* err_out) {
    uint8_t* p = (uint8_t*)buf;
    size_t rem = len;
    while (rem > 0) {
        DWORD chunk = rem > (32ULL * 1024ULL * 1024ULL) ? (DWORD)(32ULL * 1024ULL * 1024ULL) : (DWORD)rem;
        DWORD rd = 0;
        if (!ReadFile(h, p, chunk, &rd, nullptr) || rd == 0) {
            *err_out = GetLastError();
            return false;
        }
        p += rd;
        rem -= rd;
    }
    return true;
}

static bool win_write_exact(HANDLE h, const void* buf, size_t len, DWORD* err_out) {
    const uint8_t* p = (const uint8_t*)buf;
    size_t rem = len;
    while (rem > 0) {
        DWORD chunk = rem > (32ULL * 1024ULL * 1024ULL) ? (DWORD)(32ULL * 1024ULL * 1024ULL) : (DWORD)rem;
        DWORD wr = 0;
        if (!WriteFile(h, p, chunk, &wr, nullptr) || wr == 0) {
            *err_out = GetLastError();
            return false;
        }
        p += wr;
        rem -= wr;
    }
    return true;
}

static bool win_is_same_file(HANDLE hfIn, const wchar_t* dst) {
    HANDLE hfDst = CreateFileW(dst, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hfDst == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION infoIn{}, infoDst{};
    bool same = GetFileInformationByHandle(hfIn, &infoIn) && GetFileInformationByHandle(hfDst, &infoDst)
             && infoIn.dwVolumeSerialNumber == infoDst.dwVolumeSerialNumber
             && infoIn.nFileIndexHigh == infoDst.nFileIndexHigh
             && infoIn.nFileIndexLow == infoDst.nFileIndexLow;
    CloseHandle(hfDst);
    return same;
}

#else
using NativePath = std::vector<char>;
using PlatformErr = int;

static bool py_to_native_path(PyObject* obj, NativePath& out) {
    PyObject* bytes_path = nullptr;
    if (!PyUnicode_FSConverter(obj, &bytes_path)) return false;
    const char* s = PyBytes_AsString(bytes_path);
    Py_ssize_t len = PyBytes_Size(bytes_path);
    try {
        out.assign(s, s + len);
        out.push_back('\0');
    } catch (const std::bad_alloc&) {
        Py_DECREF(bytes_path);
        PyErr_NoMemory();
        return false;
    }
    Py_DECREF(bytes_path);
    return true;
}

static void set_platform_error(const char* prefix, PlatformErr err) {
    errno = err;
    PyErr_SetFromErrno(PyExc_OSError);
    (void)prefix;
}

static bool write_all_posix(int fd, const void* buf, size_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    size_t rem = len;
    while (rem > 0) {
        ssize_t n = write(fd, p, rem);
        if (n < 0) { if (errno == EINTR) continue; return false; }
        p += n; rem -= (size_t)n;
    }
    return true;
}

static bool read_all_posix(int fd, void* buf, size_t len) {
    uint8_t* p = (uint8_t*)buf;
    size_t rem = len;
    while (rem > 0) {
        ssize_t n = read(fd, p, rem);
        if (n < 0) { if (errno == EINTR) continue; return false; }
        if (n == 0) return false;
        p += n; rem -= (size_t)n;
    }
    return true;
}

static bool posix_is_same_file(const struct stat& st_in, const char* dst) {
    struct stat st_dst;
    if (stat(dst, &st_dst) != 0) return false;
    return st_in.st_dev == st_dst.st_dev && st_in.st_ino == st_dst.st_ino;
}
#endif

// Kept for compatibility; actual full-mmap checks use atomic MmapReservationGuard to prevent TOCTOU races
static bool should_use_full_mmap(size_t total_mapping_bytes) {
    MmapReservationGuard guard;
    return guard.try_acquire(total_mapping_bytes);
}

// ---------------------------------------------------------------------------
// File <-> File core helpers (GIL released, OOM-safe, bounded streaming fallback)
// ---------------------------------------------------------------------------
#if defined(_WIN32)
static bool stream_encode_win(HANDLE hfIn, HANDLE hfOut, size_t in_len, bool urlsafe, int threads, DWORD* out_err, const char** err_ctx) {
    // 12 MiB input -> 16 MiB output (multiple of 48B and 64B, bounded ~28 MiB RAM even for 50+ GB files!)
    const size_t WIN_IN = (in_len >= 12ULL * 1024ULL * 1024ULL) ? (12ULL * 1024ULL * 1024ULL) : in_len;
    const size_t WIN_OUT = ((WIN_IN + 2) / 3) * 4;
    uint8_t* ibuf = (uint8_t*)malloc(WIN_IN);
    char* obuf = (char*)malloc(WIN_OUT);
    if (!ibuf || !obuf) {
        free(ibuf); free(obuf);
        *out_err = ERROR_OUTOFMEMORY; *err_ctx = "allocate stream buffer";
        return false;
    }

    size_t rem = in_len;
    while (rem > 0) {
        size_t take = rem > WIN_IN ? WIN_IN : rem;
        if (!win_read_exact(hfIn, ibuf, take, out_err)) {
            *err_ctx = "read input file";
            free(ibuf); free(obuf);
            return false;
        }
        size_t out_n = ((take + 2) / 3) * 4;
        parallel_encode(ibuf, take, obuf, urlsafe, false, threads);
        if (!win_write_exact(hfOut, obuf, out_n, out_err)) {
            *err_ctx = "write output file";
            free(ibuf); free(obuf);
            return false;
        }
        rem -= take;
    }
    free(ibuf); free(obuf);
    return true;
}

static bool core_file_to_base64(
    const wchar_t* src, const wchar_t* dst, bool urlsafe, int threads,
    size_t* bytes_written, PlatformErr* out_err, const char** err_ctx, bool* same_file_err
) {
    *same_file_err = false;
    HANDLE hfIn = CreateFileW(src, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hfIn == INVALID_HANDLE_VALUE) { *out_err = GetLastError(); *err_ctx = "open input file"; return false; }

    if (GetFileType(hfIn) != FILE_TYPE_DISK) {
        *out_err = ERROR_INVALID_PARAMETER; *err_ctx = "input must be a regular disk file";
        CloseHandle(hfIn); return false;
    }
    if (win_is_same_file(hfIn, dst)) {
        *same_file_err = true; CloseHandle(hfIn); return false;
    }

    LARGE_INTEGER fsz;
    if (!GetFileSizeEx(hfIn, &fsz)) { *out_err = GetLastError(); *err_ctx = "stat input file"; CloseHandle(hfIn); return false; }
    size_t in_len = (size_t)fsz.QuadPart;
    size_t out_len = 0;
    if (!safe_encode_out_len(in_len, &out_len)) {
        *out_err = ERROR_ARITHMETIC_OVERFLOW; *err_ctx = "file too large";
        CloseHandle(hfIn); return false;
    }

    if (in_len == 0) {
        CloseHandle(hfIn);
        HANDLE hfOut = CreateFileW(dst, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hfOut == INVALID_HANDLE_VALUE) { *out_err = GetLastError(); *err_ctx = "create output file"; return false; }
        CloseHandle(hfOut);
        *bytes_written = 0;
        return true;
    }

    HeavyJobGuard job_guard;
    if (in_len >= 1024 * 1024) {
        job_guard.acquire(28ULL * 1024ULL * 1024ULL);
    }

    // Try fast full-file mmap when size fits safely inside global atomic OS RAM budget
    MmapReservationGuard mmap_guard;
    if (in_len >= 256 * 1024 && mmap_guard.try_acquire(in_len + out_len)) {
        HANDLE hmIn = CreateFileMappingW(hfIn, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (hmIn) {
            const uint8_t* pIn = (const uint8_t*)MapViewOfFile(hmIn, FILE_MAP_READ, 0, 0, 0);
            if (pIn) {
                HANDLE hfOut = CreateFileW(dst, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hfOut == INVALID_HANDLE_VALUE) {
                    *out_err = GetLastError(); *err_ctx = "create output file";
                    UnmapViewOfFile(pIn); CloseHandle(hmIn); CloseHandle(hfIn); return false;
                }
                LARGE_INTEGER osz; osz.QuadPart = (LONGLONG)out_len;
                if (!SetFilePointerEx(hfOut, osz, nullptr, FILE_BEGIN) || !SetEndOfFile(hfOut)) {
                    *out_err = GetLastError(); *err_ctx = "resize output file";
                    CloseHandle(hfOut); DeleteFileW(dst); UnmapViewOfFile(pIn); CloseHandle(hmIn); CloseHandle(hfIn); return false;
                }
                HANDLE hmOut = CreateFileMappingW(hfOut, nullptr, PAGE_READWRITE, 0, 0, nullptr);
                if (hmOut) {
                    char* pOut = (char*)MapViewOfFile(hmOut, FILE_MAP_WRITE, 0, 0, 0);
                    if (pOut) {
                        parallel_encode(pIn, in_len, pOut, urlsafe, true, threads);
                        UnmapViewOfFile(pOut); CloseHandle(hmOut); CloseHandle(hfOut);
                        UnmapViewOfFile(pIn); CloseHandle(hmIn); CloseHandle(hfIn);
                        *bytes_written = out_len;
                        return true;
                    }
                    CloseHandle(hmOut);
                }
                CloseHandle(hfOut);
                DeleteFileW(dst);
                UnmapViewOfFile(pIn);
            }
            CloseHandle(hmIn);
        }
        // If mmap/MapViewOfFile failed due to address space/memory limits, fall through to bounded streaming!
    }

    HANDLE hfOut = CreateFileW(dst, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hfOut == INVALID_HANDLE_VALUE) {
        *out_err = GetLastError(); *err_ctx = "create output file";
        CloseHandle(hfIn); return false;
    }
    bool ok = stream_encode_win(hfIn, hfOut, in_len, urlsafe, threads, out_err, err_ctx);
    CloseHandle(hfOut);
    CloseHandle(hfIn);
    if (!ok) { DeleteFileW(dst); return false; }
    *bytes_written = out_len;
    return true;
}

static bool stream_decode_strict_win(HANDLE hfIn, HANDLE hfOut, size_t in_len, bool urlsafe, int threads, size_t* actual_out, DWORD* out_err, const char** err_ctx, bool* invalid_b64) {
    // 16 MiB input -> 12 MiB output (multiple of 64 chars)
    const size_t WIN_IN = (in_len >= 16ULL * 1024ULL * 1024ULL) ? (16ULL * 1024ULL * 1024ULL) : in_len;
    const size_t WIN_OUT = (WIN_IN / 4 + 1) * 3 + 32;
    char* ibuf = (char*)malloc(WIN_IN);
    uint8_t* obuf = (uint8_t*)malloc(WIN_OUT);
    if (!ibuf || !obuf) {
        free(ibuf); free(obuf);
        *out_err = ERROR_OUTOFMEMORY; *err_ctx = "allocate stream buffer";
        return false;
    }

    size_t rem = in_len, written_total = 0;
    while (rem > 0) {
        size_t take = rem > WIN_IN ? WIN_IN : rem;
        if (!win_read_exact(hfIn, ibuf, take, out_err)) {
            *err_ctx = "read input file"; free(ibuf); free(obuf); return false;
        }
        bool is_last = (rem == take);
        size_t out_n = 0;
        bool dec_ok = false;
        if (is_last) {
            dec_ok = parallel_decode_strict(ibuf, take, obuf, &out_n, urlsafe, false, threads);
        } else {
            // Check no mid-stream '=' in non-final windows
            dec_ok = parallel_decode_strict(ibuf, take, obuf, &out_n, urlsafe, false, threads);
            if (dec_ok && (ibuf[take - 1] == '=')) dec_ok = false;
        }
        if (!dec_ok) {
            *invalid_b64 = true; free(ibuf); free(obuf); return false;
        }
        if (out_n > 0 && !win_write_exact(hfOut, obuf, out_n, out_err)) {
            *err_ctx = "write output file"; free(ibuf); free(obuf); return false;
        }
        written_total += out_n;
        rem -= take;
    }
    free(ibuf); free(obuf);
    *actual_out = written_total;
    return true;
}

static bool core_base64_to_file(
    const wchar_t* src, const wchar_t* dst, bool urlsafe, bool validate, bool ignore_whitespace, int threads,
    size_t* bytes_written, PlatformErr* out_err, const char** err_ctx, bool* invalid_b64, bool* same_file_err
) {
    *invalid_b64 = false;
    *same_file_err = false;
    HANDLE hfIn = CreateFileW(src, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hfIn == INVALID_HANDLE_VALUE) { *out_err = GetLastError(); *err_ctx = "open input file"; return false; }

    if (GetFileType(hfIn) != FILE_TYPE_DISK) {
        *out_err = ERROR_INVALID_PARAMETER; *err_ctx = "input must be a regular disk file";
        CloseHandle(hfIn); return false;
    }
    if (win_is_same_file(hfIn, dst)) {
        *same_file_err = true; CloseHandle(hfIn); return false;
    }

    LARGE_INTEGER fsz;
    if (!GetFileSizeEx(hfIn, &fsz)) { *out_err = GetLastError(); *err_ctx = "stat input file"; CloseHandle(hfIn); return false; }
    size_t in_len = (size_t)fsz.QuadPart;

    if (in_len == 0) {
        CloseHandle(hfIn);
        HANDLE hfOut = CreateFileW(dst, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hfOut == INVALID_HANDLE_VALUE) { *out_err = GetLastError(); *err_ctx = "create output file"; return false; }
        CloseHandle(hfOut);
        *bytes_written = 0;
        return true;
    }

    if (in_len < 256 * 1024) {
        char* ibuf = (char*)malloc(in_len);
        uint8_t* obuf = (uint8_t*)malloc((in_len / 4 + 1) * 3 + 32);
        if (!ibuf || !obuf) {
            free(ibuf); free(obuf); CloseHandle(hfIn);
            *out_err = ERROR_OUTOFMEMORY; *err_ctx = "allocate small buffer"; return false;
        }
        if (!win_read_exact(hfIn, ibuf, in_len, out_err)) {
            *err_ctx = "read input file"; free(ibuf); free(obuf); CloseHandle(hfIn); return false;
        }
        CloseHandle(hfIn);

        size_t actual_out = 0;
        bool ok = parallel_decode_strict(ibuf, in_len, obuf, &actual_out, urlsafe, false, 1);
        if (!ok) {
            if (!validate || ignore_whitespace) {
                ok = b64_decode_non_strict(ibuf, in_len, obuf, &actual_out, urlsafe, 1);
                if (!ok) { *out_err = ERROR_OUTOFMEMORY; *err_ctx = "decode memory"; free(ibuf); free(obuf); return false; }
            } else {
                free(ibuf); free(obuf); *invalid_b64 = true; return false;
            }
        }
        HANDLE hfOut = CreateFileW(dst, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hfOut == INVALID_HANDLE_VALUE) {
            *out_err = GetLastError(); *err_ctx = "create output file"; free(ibuf); free(obuf); return false;
        }
        if (actual_out > 0 && !win_write_exact(hfOut, obuf, actual_out, out_err)) {
            *err_ctx = "write output file"; CloseHandle(hfOut); DeleteFileW(dst); free(ibuf); free(obuf); return false;
        }
        CloseHandle(hfOut); free(ibuf); free(obuf);
        *bytes_written = actual_out;
        return true;
    }

    HeavyJobGuard job_guard;
    if (in_len >= 1024 * 1024) {
        job_guard.acquire(28ULL * 1024ULL * 1024ULL);
    }

    size_t max_out_est = (in_len / 4 + 1) * 3;
    MmapReservationGuard mmap_guard;
    if (mmap_guard.try_acquire(in_len + max_out_est)) {
        HANDLE hmIn = CreateFileMappingW(hfIn, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (hmIn) {
            const char* pIn = (const char*)MapViewOfFile(hmIn, FILE_MAP_READ, 0, 0, 0);
            if (pIn) {
                size_t max_out = max_out_est;
                if (in_len % 4 == 0) {
                    size_t pad = 0;
                    if (pIn[in_len - 1] == '=') pad++;
                    if (pIn[in_len - 2] == '=') pad++;
                    max_out = (in_len / 4) * 3 - pad;
                } else if (validate && !ignore_whitespace) {
                    UnmapViewOfFile(pIn); CloseHandle(hmIn); CloseHandle(hfIn);
                    *invalid_b64 = true; return false;
                }

                HANDLE hfOut = CreateFileW(dst, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hfOut == INVALID_HANDLE_VALUE) {
                    *out_err = GetLastError(); *err_ctx = "create output file";
                    UnmapViewOfFile(pIn); CloseHandle(hmIn); CloseHandle(hfIn); return false;
                }
                LARGE_INTEGER osz; osz.QuadPart = (LONGLONG)max_out;
                if (!SetFilePointerEx(hfOut, osz, nullptr, FILE_BEGIN) || !SetEndOfFile(hfOut)) {
                    *out_err = GetLastError(); *err_ctx = "resize output file";
                    CloseHandle(hfOut); DeleteFileW(dst); UnmapViewOfFile(pIn); CloseHandle(hmIn); CloseHandle(hfIn); return false;
                }
                HANDLE hmOut = CreateFileMappingW(hfOut, nullptr, PAGE_READWRITE, 0, 0, nullptr);
                if (hmOut) {
                    uint8_t* pOut = (uint8_t*)MapViewOfFile(hmOut, FILE_MAP_WRITE, 0, 0, 0);
                    if (pOut) {
                        size_t actual_out = 0;
                        bool ok = false;
                        bool mem_fail = false;
                        if ((!validate || ignore_whitespace) && has_non_b64_prefix(pIn, in_len, urlsafe)) {
                            ok = b64_decode_non_strict(pIn, in_len, pOut, &actual_out, urlsafe, threads);
                            if (!ok) mem_fail = true;
                        } else {
                            ok = parallel_decode_strict(pIn, in_len, pOut, &actual_out, urlsafe, true, threads);
                            if (!ok && (!validate || ignore_whitespace)) {
                                ok = b64_decode_non_strict(pIn, in_len, pOut, &actual_out, urlsafe, threads);
                                if (!ok) mem_fail = true;
                            }
                        }

                        UnmapViewOfFile(pOut); CloseHandle(hmOut);
                        if (!ok) {
                            CloseHandle(hfOut); DeleteFileW(dst);
                            UnmapViewOfFile(pIn); CloseHandle(hmIn); CloseHandle(hfIn);
                            if (mem_fail) { *out_err = ERROR_OUTOFMEMORY; *err_ctx = "decode memory"; }
                            else *invalid_b64 = true;
                            return false;
                        }
                        if (actual_out != max_out) {
                            LARGE_INTEGER trunc_sz; trunc_sz.QuadPart = (LONGLONG)actual_out;
                            SetFilePointerEx(hfOut, trunc_sz, nullptr, FILE_BEGIN);
                            SetEndOfFile(hfOut);
                        }
                        CloseHandle(hfOut);
                        UnmapViewOfFile(pIn); CloseHandle(hmIn); CloseHandle(hfIn);
                        *bytes_written = actual_out;
                        return true;
                    }
                    CloseHandle(hmOut);
                }
                CloseHandle(hfOut); DeleteFileW(dst);
                UnmapViewOfFile(pIn);
            }
            CloseHandle(hmIn);
        }
        // Fallback to bounded streaming below if full mmap couldn't be allocated
    }

    // Bounded streaming fallback for multi-GB files or tight memory
    if (validate && !ignore_whitespace) {
        if (in_len % 4 != 0) { CloseHandle(hfIn); *invalid_b64 = true; return false; }
        HANDLE hfOut = CreateFileW(dst, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hfOut == INVALID_HANDLE_VALUE) { *out_err = GetLastError(); *err_ctx = "create output file"; CloseHandle(hfIn); return false; }
        size_t actual_out = 0;
        bool ok = stream_decode_strict_win(hfIn, hfOut, in_len, urlsafe, threads, &actual_out, out_err, err_ctx, invalid_b64);
        CloseHandle(hfOut); CloseHandle(hfIn);
        if (!ok) { DeleteFileW(dst); return false; }
        *bytes_written = actual_out;
        return true;
    }

    // Non-strict streaming decode (char-by-char / 256K L2 strips with bounded RAM!)
    HANDLE hfOut = CreateFileW(dst, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hfOut == INVALID_HANDLE_VALUE) { *out_err = GetLastError(); *err_ctx = "create output file"; CloseHandle(hfIn); return false; }
    constexpr size_t STREAM_STRIP = 256 * 1024;
    char* rbuf = (char*)malloc(STREAM_STRIP);
    char* cbuf = (char*)malloc(STREAM_STRIP + 64);
    uint8_t* obuf = (uint8_t*)malloc(STREAM_STRIP + 64);
    if (!rbuf || !cbuf || !obuf) {
        free(rbuf); free(cbuf); free(obuf); CloseHandle(hfOut); DeleteFileW(dst); CloseHandle(hfIn);
        *out_err = ERROR_OUTOFMEMORY; *err_ctx = "allocate stream buffer"; return false;
    }
    const uint8_t* tbl = urlsafe ? B64_DEC_URL : B64_DEC_STD;
    size_t rem = in_len, carry = 0, total_written = 0;
    bool saw_pad = false, write_ok = true;
    while (rem > 0 && !saw_pad) {
        size_t take = rem > STREAM_STRIP ? STREAM_STRIP : rem;
        if (!win_read_exact(hfIn, rbuf, take, out_err)) { *err_ctx = "read input file"; write_ok = false; break; }
        rem -= take;
        size_t n = strip_invalid_to_buf(rbuf, take, cbuf + carry, urlsafe, &saw_pad);
        size_t tot = carry + n;
        size_t full4 = (tot / 4) * 4;
        if (full4 > 0) {
            size_t dn = 0;
            decode_slice_strict(cbuf, full4, obuf, &dn, urlsafe, false, false);
            if (dn > 0 && !win_write_exact(hfOut, obuf, dn, out_err)) { *err_ctx = "write output file"; write_ok = false; break; }
            total_written += dn;
        }
        carry = tot - full4;
        if (carry > 0) memmove(cbuf, cbuf + full4, carry);
    }
    if (write_ok && carry >= 2) {
        uint8_t tail_bytes[2];
        size_t tn = 0;
        uint8_t a = tbl[(uint8_t)cbuf[0]], b = tbl[(uint8_t)cbuf[1]];
        if (carry == 2) { tail_bytes[tn++] = (uint8_t)((a << 2) | (b >> 4)); }
        else {
            uint8_t c = tbl[(uint8_t)cbuf[2]];
            tail_bytes[tn++] = (uint8_t)((a << 2) | (b >> 4));
            tail_bytes[tn++] = (uint8_t)(((b & 0x0F) << 4) | (c >> 2));
        }
        if (!win_write_exact(hfOut, tail_bytes, tn, out_err)) { *err_ctx = "write output file"; write_ok = false; }
        total_written += tn;
    }
    free(rbuf); free(cbuf); free(obuf);
    CloseHandle(hfOut); CloseHandle(hfIn);
    if (!write_ok) { DeleteFileW(dst); return false; }
    *bytes_written = total_written;
    return true;
}

#else // POSIX (Linux / macOS)

static bool stream_encode_posix(int fd_in, int fd_out, size_t in_len, bool urlsafe, int threads, int* out_err, const char** err_ctx) {
    const size_t WIN_IN = (in_len >= 12ULL * 1024ULL * 1024ULL) ? (12ULL * 1024ULL * 1024ULL) : in_len;
    const size_t WIN_OUT = ((WIN_IN + 2) / 3) * 4;
    uint8_t* ibuf = (uint8_t*)malloc(WIN_IN);
    char* obuf = (char*)malloc(WIN_OUT);
    if (!ibuf || !obuf) { free(ibuf); free(obuf); *out_err = ENOMEM; *err_ctx = "alloc"; return false; }

    size_t rem = in_len;
    off_t in_off = 0, out_off = 0;
    while (rem > 0) {
        size_t take = rem > WIN_IN ? WIN_IN : rem;
        if (!read_all_posix(fd_in, ibuf, take)) { *out_err = errno; *err_ctx = "read"; free(ibuf); free(obuf); return false; }
        posix_advise_dontneed(fd_in, in_off, take);
        in_off += (off_t)take;
        size_t out_n = ((take + 2) / 3) * 4;
        parallel_encode(ibuf, take, obuf, urlsafe, false, threads);
        if (!write_all_posix(fd_out, obuf, out_n)) { *out_err = errno; *err_ctx = "write"; free(ibuf); free(obuf); return false; }
        posix_advise_dontneed(fd_out, out_off, out_n);
        out_off += (off_t)out_n;
        rem -= take;
    }
    free(ibuf); free(obuf);
    return true;
}

static bool core_file_to_base64(
    const char* src, const char* dst, bool urlsafe, int threads,
    size_t* bytes_written, PlatformErr* out_err, const char** err_ctx, bool* same_file_err
) {
    *same_file_err = false;
    int fd_in = open(src, O_RDONLY);
    if (fd_in < 0) { *out_err = errno; *err_ctx = "open input file"; return false; }
    struct stat st;
    if (fstat(fd_in, &st) != 0) { *out_err = errno; *err_ctx = "stat input file"; close(fd_in); return false; }
    if (S_ISDIR(st.st_mode)) { *out_err = EISDIR; *err_ctx = "input is a directory"; close(fd_in); return false; }
    if (!S_ISREG(st.st_mode)) { *out_err = EINVAL; *err_ctx = "input must be a regular file"; close(fd_in); return false; }
    if (posix_is_same_file(st, dst)) { *same_file_err = true; close(fd_in); return false; }

    size_t in_len = (size_t)st.st_size;
    size_t out_len = 0;
    if (!safe_encode_out_len(in_len, &out_len)) { *out_err = EOVERFLOW; *err_ctx = "file too large"; close(fd_in); return false; }

    if (in_len == 0) {
        close(fd_in);
        int fd_out = open(dst, O_RDWR | O_CREAT | O_TRUNC, 0666);
        if (fd_out < 0) { *out_err = errno; *err_ctx = "create output file"; return false; }
        close(fd_out);
        *bytes_written = 0;
        return true;
    }

    posix_advise_sequential(fd_in);
    HeavyJobGuard job_guard;
    if (in_len >= 1024 * 1024) {
        job_guard.acquire(28ULL * 1024ULL * 1024ULL);
    }

    MmapReservationGuard mmap_guard;
    if (in_len >= 256 * 1024 && mmap_guard.try_acquire(in_len + out_len)) {
        void* pIn = mmap(nullptr, in_len, PROT_READ, MAP_PRIVATE, fd_in, 0);
        if (pIn != MAP_FAILED) {
            mmap_advise_sequential(pIn, in_len);
            int fd_out = open(dst, O_RDWR | O_CREAT | O_TRUNC, 0666);
            if (fd_out < 0) { *out_err = errno; *err_ctx = "create"; munmap(pIn, in_len); close(fd_in); return false; }
            if (ftruncate(fd_out, (off_t)out_len) != 0) { *out_err = errno; *err_ctx = "ftruncate"; close(fd_out); unlink(dst); munmap(pIn, in_len); close(fd_in); return false; }
            void* pOut = mmap(nullptr, out_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd_out, 0);
            if (pOut != MAP_FAILED) {
                mmap_advise_sequential(pOut, out_len);
                parallel_encode((const uint8_t*)pIn, in_len, (char*)pOut, urlsafe, true, threads);
                mmap_advise_dontneed(pOut, out_len);
                mmap_advise_dontneed(pIn, in_len);
                munmap(pOut, out_len); posix_advise_dontneed(fd_out, 0, out_len); close(fd_out);
                munmap(pIn, in_len); posix_advise_dontneed(fd_in, 0, in_len); close(fd_in);
                *bytes_written = out_len;
                return true;
            }
            close(fd_out); unlink(dst);
            munmap(pIn, in_len);
        }
    }

    int fd_out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd_out < 0) { *out_err = errno; *err_ctx = "create"; close(fd_in); return false; }
    bool ok = stream_encode_posix(fd_in, fd_out, in_len, urlsafe, threads, out_err, err_ctx);
    close(fd_out); close(fd_in);
    if (!ok) { unlink(dst); return false; }
    *bytes_written = out_len;
    return true;
}

static bool core_base64_to_file(
    const char* src, const char* dst, bool urlsafe, bool validate, bool ignore_whitespace, int threads,
    size_t* bytes_written, PlatformErr* out_err, const char** err_ctx, bool* invalid_b64, bool* same_file_err
) {
    *invalid_b64 = false;
    *same_file_err = false;
    int fd_in = open(src, O_RDONLY);
    if (fd_in < 0) { *out_err = errno; *err_ctx = "open input"; return false; }
    struct stat st;
    if (fstat(fd_in, &st) != 0) { *out_err = errno; *err_ctx = "stat"; close(fd_in); return false; }
    if (S_ISDIR(st.st_mode)) { *out_err = EISDIR; *err_ctx = "input is a directory"; close(fd_in); return false; }
    if (!S_ISREG(st.st_mode)) { *out_err = EINVAL; *err_ctx = "input must be a regular file"; close(fd_in); return false; }
    if (posix_is_same_file(st, dst)) { *same_file_err = true; close(fd_in); return false; }

    size_t in_len = (size_t)st.st_size;
    if (in_len == 0) {
        close(fd_in);
        int fd_out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd_out < 0) { *out_err = errno; *err_ctx = "create"; return false; }
        close(fd_out);
        *bytes_written = 0;
        return true;
    }

    if (in_len < 256 * 1024) {
        char* ibuf = (char*)malloc(in_len);
        uint8_t* obuf = (uint8_t*)malloc((in_len / 4 + 1) * 3 + 32);
        if (!ibuf || !obuf) { free(ibuf); free(obuf); close(fd_in); *out_err = ENOMEM; *err_ctx = "alloc"; return false; }
        if (!read_all_posix(fd_in, ibuf, in_len)) { *out_err = errno; *err_ctx = "read"; free(ibuf); free(obuf); close(fd_in); return false; }
        close(fd_in);
        size_t actual_out = 0;
        bool ok = parallel_decode_strict(ibuf, in_len, obuf, &actual_out, urlsafe, false, 1);
        if (!ok) {
            if (!validate || ignore_whitespace) {
                ok = b64_decode_non_strict(ibuf, in_len, obuf, &actual_out, urlsafe, 1);
                if (!ok) { *out_err = ENOMEM; *err_ctx = "alloc"; free(ibuf); free(obuf); return false; }
            } else {
                free(ibuf); free(obuf); *invalid_b64 = true; return false;
            }
        }
        int fd_out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd_out < 0) { *out_err = errno; *err_ctx = "create"; free(ibuf); free(obuf); return false; }
        if (actual_out > 0 && !write_all_posix(fd_out, obuf, actual_out)) { *out_err = errno; *err_ctx = "write"; close(fd_out); unlink(dst); free(ibuf); free(obuf); return false; }
        close(fd_out); free(ibuf); free(obuf);
        *bytes_written = actual_out;
        return true;
    }

    HeavyJobGuard job_guard;
    if (in_len >= 1024 * 1024) {
        job_guard.acquire(28ULL * 1024ULL * 1024ULL);
    }

    size_t max_out_est = (in_len / 4 + 1) * 3;
    MmapReservationGuard mmap_guard;
    if (mmap_guard.try_acquire(in_len + max_out_est)) {
        void* pInVoid = mmap(nullptr, in_len, PROT_READ, MAP_PRIVATE, fd_in, 0);
        if (pInVoid != MAP_FAILED) {
            const char* pIn = (const char*)pInVoid;
            size_t max_out = max_out_est;
            if (in_len % 4 == 0) {
                size_t pad = 0;
                if (pIn[in_len - 1] == '=') pad++;
                if (pIn[in_len - 2] == '=') pad++;
                max_out = (in_len / 4) * 3 - pad;
            } else if (validate && !ignore_whitespace) {
                munmap(pInVoid, in_len); close(fd_in);
                *invalid_b64 = true; return false;
            }

            int fd_out = open(dst, O_RDWR | O_CREAT | O_TRUNC, 0666);
            if (fd_out < 0) { *out_err = errno; *err_ctx = "create"; munmap(pInVoid, in_len); close(fd_in); return false; }
            if (ftruncate(fd_out, (off_t)max_out) != 0) { *out_err = errno; *err_ctx = "ftruncate"; close(fd_out); unlink(dst); munmap(pInVoid, in_len); close(fd_in); return false; }
            void* pOutVoid = mmap(nullptr, max_out, PROT_READ | PROT_WRITE, MAP_SHARED, fd_out, 0);
            if (pOutVoid != MAP_FAILED) {
                size_t actual_out = 0;
                bool ok = false, mem_fail = false;
                if ((!validate || ignore_whitespace) && has_non_b64_prefix(pIn, in_len, urlsafe)) {
                    ok = b64_decode_non_strict(pIn, in_len, (uint8_t*)pOutVoid, &actual_out, urlsafe, threads);
                    if (!ok) mem_fail = true;
                } else {
                    ok = parallel_decode_strict(pIn, in_len, (uint8_t*)pOutVoid, &actual_out, urlsafe, true, threads);
                    if (!ok && (!validate || ignore_whitespace)) {
                        ok = b64_decode_non_strict(pIn, in_len, (uint8_t*)pOutVoid, &actual_out, urlsafe, threads);
                        if (!ok) mem_fail = true;
                    }
                }
                munmap(pOutVoid, max_out);
                if (!ok) {
                    close(fd_out); unlink(dst); munmap(pInVoid, in_len); close(fd_in);
                    if (mem_fail) { *out_err = ENOMEM; *err_ctx = "alloc"; }
                    else *invalid_b64 = true;
                    return false;
                }
                if (actual_out != max_out && ftruncate(fd_out, (off_t)actual_out) != 0) {}
                close(fd_out); munmap(pInVoid, in_len); close(fd_in);
                *bytes_written = actual_out;
                return true;
            }
            close(fd_out); unlink(dst);
            munmap(pInVoid, in_len);
        }
    }

    // Bounded streaming fallback for multi-GB files or low memory
    if (validate && !ignore_whitespace && in_len % 4 != 0) {
        close(fd_in); *invalid_b64 = true; return false;
    }
    int fd_out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd_out < 0) { *out_err = errno; *err_ctx = "create"; close(fd_in); return false; }

    if (validate && !ignore_whitespace) {
        const size_t WIN_IN = (in_len >= 16ULL * 1024ULL * 1024ULL) ? (16ULL * 1024ULL * 1024ULL) : in_len;
        const size_t WIN_OUT = (WIN_IN / 4 + 1) * 3 + 32;
        char* ibuf = (char*)malloc(WIN_IN);
        uint8_t* obuf = (uint8_t*)malloc(WIN_OUT);
        if (!ibuf || !obuf) { free(ibuf); free(obuf); close(fd_out); unlink(dst); close(fd_in); *out_err = ENOMEM; *err_ctx = "alloc"; return false; }
        size_t rem = in_len, total_written = 0;
        while (rem > 0) {
            size_t take = rem > WIN_IN ? WIN_IN : rem;
            if (!read_all_posix(fd_in, ibuf, take)) { *out_err = errno; *err_ctx = "read"; free(ibuf); free(obuf); close(fd_out); unlink(dst); close(fd_in); return false; }
            size_t out_n = 0;
            bool ok = parallel_decode_strict(ibuf, take, obuf, &out_n, urlsafe, false, threads);
            if (ok && rem != take && ibuf[take - 1] == '=') ok = false;
            if (!ok) { *invalid_b64 = true; free(ibuf); free(obuf); close(fd_out); unlink(dst); close(fd_in); return false; }
            if (out_n > 0 && !write_all_posix(fd_out, obuf, out_n)) { *out_err = errno; *err_ctx = "write"; free(ibuf); free(obuf); close(fd_out); unlink(dst); close(fd_in); return false; }
            total_written += out_n;
            rem -= take;
        }
        free(ibuf); free(obuf); close(fd_out); close(fd_in);
        *bytes_written = total_written;
        return true;
    }

    constexpr size_t STREAM_STRIP = 256 * 1024;
    char* rbuf = (char*)malloc(STREAM_STRIP);
    char* cbuf = (char*)malloc(STREAM_STRIP + 64);
    uint8_t* obuf = (uint8_t*)malloc(STREAM_STRIP + 64);
    if (!rbuf || !cbuf || !obuf) { free(rbuf); free(cbuf); free(obuf); close(fd_out); unlink(dst); close(fd_in); *out_err = ENOMEM; *err_ctx = "alloc"; return false; }
    const uint8_t* tbl = urlsafe ? B64_DEC_URL : B64_DEC_STD;
    size_t rem = in_len, carry = 0, total_written = 0;
    bool saw_pad = false, io_ok = true;
    while (rem > 0 && !saw_pad) {
        size_t take = rem > STREAM_STRIP ? STREAM_STRIP : rem;
        if (!read_all_posix(fd_in, rbuf, take)) { *out_err = errno; *err_ctx = "read"; io_ok = false; break; }
        rem -= take;
        size_t n = strip_invalid_to_buf(rbuf, take, cbuf + carry, urlsafe, &saw_pad);
        size_t tot = carry + n;
        size_t full4 = (tot / 4) * 4;
        if (full4 > 0) {
            size_t dn = 0;
            decode_slice_strict(cbuf, full4, obuf, &dn, urlsafe, false, false);
            if (dn > 0 && !write_all_posix(fd_out, obuf, dn)) { *out_err = errno; *err_ctx = "write"; io_ok = false; break; }
            total_written += dn;
        }
        carry = tot - full4;
        if (carry > 0) memmove(cbuf, cbuf + full4, carry);
    }
    if (io_ok && carry >= 2) {
        uint8_t tail_bytes[2]; size_t tn = 0;
        uint8_t a = tbl[(uint8_t)cbuf[0]], b = tbl[(uint8_t)cbuf[1]];
        if (carry == 2) tail_bytes[tn++] = (uint8_t)((a << 2) | (b >> 4));
        else {
            uint8_t c = tbl[(uint8_t)cbuf[2]];
            tail_bytes[tn++] = (uint8_t)((a << 2) | (b >> 4));
            tail_bytes[tn++] = (uint8_t)(((b & 0x0F) << 4) | (c >> 2));
        }
        if (!write_all_posix(fd_out, tail_bytes, tn)) { *out_err = errno; *err_ctx = "write"; io_ok = false; }
        total_written += tn;
    }
    free(rbuf); free(cbuf); free(obuf); close(fd_out); close(fd_in);
    if (!io_ok) { unlink(dst); return false; }
    *bytes_written = total_written;
    return true;
}
#endif

// ---------------------------------------------------------------------------
// Python API (Py_LIMITED_API 3.10+ abi3 compatible)
// ---------------------------------------------------------------------------
struct BytesView {
    const char* data = nullptr;
    size_t len = 0;
    PyObject* owned = nullptr;
    ~BytesView() { Py_XDECREF(owned); }
    bool acquire(PyObject* obj) {
        if (PyBytes_Check(obj)) {
            data = PyBytes_AsString(obj);
            len = (size_t)PyBytes_Size(obj);
            return data != nullptr;
        }
        if (PyByteArray_Check(obj)) {
            data = PyByteArray_AsString(obj);
            len = (size_t)PyByteArray_Size(obj);
            return data != nullptr;
        }
        if (PyUnicode_Check(obj)) {
            PyErr_SetString(PyExc_TypeError, "a bytes-like object is required, not 'str'");
            return false;
        }
        owned = PyBytes_FromObject(obj);
        if (!owned) return false;
        data = PyBytes_AsString(owned);
        len = (size_t)PyBytes_Size(owned);
        return data != nullptr;
    }
};

static PyObject* py_b64encode(PyObject* self, PyObject* args, PyObject* kwargs) {
    static const char* kwlist[] = {"data", "urlsafe", "threads", nullptr};
    PyObject* data_obj = nullptr;
    int urlsafe = 0, threads = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|pi", (char**)kwlist, &data_obj, &urlsafe, &threads)) return nullptr;

    BytesView view;
    if (!view.acquire(data_obj)) return nullptr;

    size_t in_len = view.len;
    size_t out_len = 0;
    if (!safe_encode_out_len(in_len, &out_len)) {
        PyErr_SetString(PyExc_OverflowError, "Input too large to Base64 encode");
        return nullptr;
    }

    HeavyJobGuard job_guard;
    if (in_len >= 1024 * 1024) {
        Py_BEGIN_ALLOW_THREADS
        job_guard.acquire(out_len);
        Py_END_ALLOW_THREADS
    }

    PyObject* out_obj = PyBytes_FromStringAndSize(nullptr, (Py_ssize_t)out_len);
    if (!out_obj) return nullptr;

    if (in_len > 0) {
        const uint8_t* in_ptr = (const uint8_t*)view.data;
        char* out_ptr = PyBytes_AsString(out_obj);
        Py_BEGIN_ALLOW_THREADS
        parallel_encode(in_ptr, in_len, out_ptr, urlsafe != 0, in_len >= 1024 * 1024, threads);
        Py_END_ALLOW_THREADS
    }
    return out_obj;
}

static PyObject* py_b64decode(PyObject* self, PyObject* args, PyObject* kwargs) {
    static const char* kwlist[] = {"data", "urlsafe", "validate", "threads", nullptr};
    PyObject* data_obj = nullptr;
    int urlsafe = 0, validate = 1, threads = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|ppi", (char**)kwlist, &data_obj, &urlsafe, &validate, &threads)) return nullptr;

    BytesView view;
    if (!view.acquire(data_obj)) return nullptr;

    const char* in_ptr = view.data;
    size_t in_len = view.len;
    if (in_len == 0) return PyBytes_FromStringAndSize("", 0);

    HeavyJobGuard job_guard;
    if (in_len >= 1024 * 1024) {
        size_t est_dec = (in_len / 4 + 1) * 3;
        Py_BEGIN_ALLOW_THREADS
        job_guard.acquire(est_dec);
        Py_END_ALLOW_THREADS
    }

    // Non-strict MIME/whitespace path: clean 2-phase GIL release/reacquire (zero PyGILState_Ensure deadlock!)
    if (!validate && has_non_b64_prefix(in_ptr, in_len, urlsafe != 0)) {
        NonStrictPlan plan;
        Py_BEGIN_ALLOW_THREADS
        plan_non_strict_parallel(in_ptr, in_len, urlsafe != 0, threads, plan);
        Py_END_ALLOW_THREADS

        if (plan.use_parallel) {
            PyObject* exact_obj = PyBytes_FromStringAndSize(nullptr, (Py_ssize_t)plan.exact_out);
            if (!exact_obj) return nullptr;
            uint8_t* out_ptr = (uint8_t*)PyBytes_AsString(exact_obj);
            size_t actual_out = 0;
            bool ok = false;
            Py_BEGIN_ALLOW_THREADS
            ok = execute_non_strict_parallel(in_ptr, in_len, out_ptr, &actual_out, urlsafe != 0, plan);
            Py_END_ALLOW_THREADS
            if (!ok) {
                Py_DECREF(exact_obj);
                return PyErr_NoMemory();
            }
            if (actual_out != plan.exact_out) {
                PyObject* trimmed = PyBytes_FromStringAndSize(PyBytes_AsString(exact_obj), (Py_ssize_t)actual_out);
                Py_DECREF(exact_obj);
                return trimmed;
            }
            return exact_obj;
        }
    }

    size_t max_out = (in_len / 4 + 1) * 3;
    if (in_len % 4 == 0) {
        size_t pad = 0;
        if (in_ptr[in_len - 1] == '=') pad++;
        if (in_ptr[in_len - 2] == '=') pad++;
        max_out = (in_len / 4) * 3 - pad;
    } else if (validate) {
        PyErr_SetString(PyExc_ValueError, "Incorrect padding (length not a multiple of 4)");
        return nullptr;
    }
    if (max_out > (size_t)PY_SSIZE_T_MAX) {
        PyErr_SetString(PyExc_OverflowError, "Decoded size exceeds limit");
        return nullptr;
    }

    PyObject* out_obj = PyBytes_FromStringAndSize(nullptr, (Py_ssize_t)max_out);
    if (!out_obj) return nullptr;

    uint8_t* out_ptr = (uint8_t*)PyBytes_AsString(out_obj);
    size_t actual_out = 0;
    bool ok = false, mem_fail = false;

    Py_BEGIN_ALLOW_THREADS
    ok = parallel_decode_strict(in_ptr, in_len, out_ptr, &actual_out, urlsafe != 0, in_len >= 1024 * 1024, threads);
    if (!ok && !validate) {
        ok = b64_decode_non_strict(in_ptr, in_len, out_ptr, &actual_out, urlsafe != 0, threads);
        if (!ok) mem_fail = true;
    }
    Py_END_ALLOW_THREADS

    if (!ok) {
        Py_DECREF(out_obj);
        if (mem_fail) return PyErr_NoMemory();
        PyErr_SetString(PyExc_ValueError, "Invalid base64-encoded input");
        return nullptr;
    }
    if (actual_out != max_out) {
        PyObject* trimmed = PyBytes_FromStringAndSize(PyBytes_AsString(out_obj), (Py_ssize_t)actual_out);
        Py_DECREF(out_obj);
        return trimmed;
    }
    return out_obj;
}

static PyObject* py_file_to_base64(PyObject* self, PyObject* args, PyObject* kwargs) {
    static const char* kwlist[] = {"src_path", "dst_path", "urlsafe", "threads", nullptr};
    PyObject* src_obj = nullptr, *dst_obj = nullptr;
    int urlsafe = 0, threads = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO|pi", (char**)kwlist, &src_obj, &dst_obj, &urlsafe, &threads)) return nullptr;

    NativePath psrc, pdst;
    if (!py_to_native_path(src_obj, psrc) || !py_to_native_path(dst_obj, pdst)) return nullptr;

    size_t written = 0;
    PlatformErr err = 0;
    const char* err_ctx = "";
    bool same_file = false, ok = false;

    Py_BEGIN_ALLOW_THREADS
    ok = core_file_to_base64(psrc.data(), pdst.data(), urlsafe != 0, threads, &written, &err, &err_ctx, &same_file);
    Py_END_ALLOW_THREADS

    if (!ok) {
        if (same_file) PyErr_SetString(PyExc_ValueError, "Source and destination paths refer to the same file");
        else set_platform_error(err_ctx, err);
        return nullptr;
    }
    return PyLong_FromSize_t(written);
}

static PyObject* py_base64_to_file(PyObject* self, PyObject* args, PyObject* kwargs) {
    static const char* kwlist[] = {"src_path", "dst_path", "urlsafe", "validate", "ignore_whitespace", "threads", nullptr};
    PyObject* src_obj = nullptr, *dst_obj = nullptr;
    int urlsafe = 0, validate = 1, ignore_ws = 0, threads = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO|pppi", (char**)kwlist,
            &src_obj, &dst_obj, &urlsafe, &validate, &ignore_ws, &threads)) return nullptr;

    NativePath psrc, pdst;
    if (!py_to_native_path(src_obj, psrc) || !py_to_native_path(dst_obj, pdst)) return nullptr;

    size_t written = 0;
    PlatformErr err = 0;
    const char* err_ctx = "";
    bool invalid_b64 = false, same_file = false, ok = false;

    Py_BEGIN_ALLOW_THREADS
    ok = core_base64_to_file(
        psrc.data(), pdst.data(), urlsafe != 0, validate != 0, ignore_ws != 0, threads,
        &written, &err, &err_ctx, &invalid_b64, &same_file
    );
    Py_END_ALLOW_THREADS

    if (!ok) {
        if (same_file) PyErr_SetString(PyExc_ValueError, "Source and destination paths refer to the same file");
        else if (invalid_b64) PyErr_SetString(PyExc_ValueError, "Invalid base64-encoded file");
        else set_platform_error(err_ctx, err);
        return nullptr;
    }
    return PyLong_FromSize_t(written);
}

static PyObject* py_file_to_b64_bytes(PyObject* self, PyObject* args, PyObject* kwargs) {
    static const char* kwlist[] = {"src_path", "urlsafe", "threads", nullptr};
    PyObject* src_obj = nullptr;
    int urlsafe = 0, threads = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|pi", (char**)kwlist, &src_obj, &urlsafe, &threads)) return nullptr;

    NativePath psrc;
    if (!py_to_native_path(src_obj, psrc)) return nullptr;

#if defined(_WIN32)
    HANDLE hfIn = CreateFileW(psrc.data(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hfIn == INVALID_HANDLE_VALUE) { set_platform_error("open input file", GetLastError()); return nullptr; }
    if (GetFileType(hfIn) != FILE_TYPE_DISK) { CloseHandle(hfIn); set_platform_error("input must be a regular disk file", ERROR_INVALID_PARAMETER); return nullptr; }
    LARGE_INTEGER fsz;
    if (!GetFileSizeEx(hfIn, &fsz)) { DWORD e = GetLastError(); CloseHandle(hfIn); set_platform_error("stat input file", e); return nullptr; }
    size_t in_len = (size_t)fsz.QuadPart;
    if (in_len == 0) { CloseHandle(hfIn); return PyBytes_FromStringAndSize("", 0); }
    size_t out_len = 0;
    if (!safe_encode_out_len(in_len, &out_len)) { CloseHandle(hfIn); PyErr_SetString(PyExc_OverflowError, "File too large"); return nullptr; }

    HeavyJobGuard job_guard;
    if (in_len >= 1024 * 1024) {
        Py_BEGIN_ALLOW_THREADS
        job_guard.acquire(out_len);
        Py_END_ALLOW_THREADS
    }

    PyObject* out_obj = PyBytes_FromStringAndSize(nullptr, (Py_ssize_t)out_len);
    if (!out_obj) { CloseHandle(hfIn); return nullptr; }
    char* out_ptr = PyBytes_AsString(out_obj);
    DWORD win_err = 0; const char* err_ctx = ""; bool ok = true;

    Py_BEGIN_ALLOW_THREADS
    bool did_mmap = false;
    MmapReservationGuard mmap_guard;
    if (in_len >= 256 * 1024 && mmap_guard.try_acquire(in_len)) {
        HANDLE hmIn = CreateFileMappingW(hfIn, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (hmIn) {
            const uint8_t* pIn = (const uint8_t*)MapViewOfFile(hmIn, FILE_MAP_READ, 0, 0, 0);
            if (pIn) {
                did_mmap = true;
                parallel_encode(pIn, in_len, out_ptr, urlsafe != 0, in_len >= 1024 * 1024, threads);
                UnmapViewOfFile(pIn); CloseHandle(hmIn); CloseHandle(hfIn);
            } else {
                CloseHandle(hmIn);
            }
        }
    }
    if (!did_mmap) {
        const size_t WIN_IN = (in_len >= 12ULL * 1024ULL * 1024ULL) ? (12ULL * 1024ULL * 1024ULL) : in_len;
        uint8_t* ibuf = (uint8_t*)malloc(WIN_IN);
        if (!ibuf) { win_err = ERROR_OUTOFMEMORY; err_ctx = "alloc"; ok = false; }
        else {
            size_t rem = in_len, out_off = 0;
            while (rem > 0) {
                size_t take = rem > WIN_IN ? WIN_IN : rem;
                if (!win_read_exact(hfIn, ibuf, take, &win_err)) { err_ctx = "read"; ok = false; break; }
                parallel_encode(ibuf, take, out_ptr + out_off, urlsafe != 0, false, threads);
                out_off += ((take + 2) / 3) * 4;
                rem -= take;
            }
            free(ibuf);
        }
        CloseHandle(hfIn);
    }
    Py_END_ALLOW_THREADS
    if (!ok) { Py_DECREF(out_obj); set_platform_error(err_ctx, win_err); return nullptr; }
    return out_obj;
#else
    int fd = open(psrc.data(), O_RDONLY);
    if (fd < 0) { set_platform_error("open", errno); return nullptr; }
    struct stat st;
    if (fstat(fd, &st) != 0) { int e = errno; close(fd); set_platform_error("stat", e); return nullptr; }
    if (S_ISDIR(st.st_mode)) { close(fd); set_platform_error("input is a directory", EISDIR); return nullptr; }
    if (!S_ISREG(st.st_mode)) { close(fd); set_platform_error("input must be a regular file", EINVAL); return nullptr; }
    posix_advise_sequential(fd);
    size_t in_len = (size_t)st.st_size;
    if (in_len == 0) { close(fd); return PyBytes_FromStringAndSize("", 0); }
    size_t out_len = 0;
    if (!safe_encode_out_len(in_len, &out_len)) { close(fd); PyErr_SetString(PyExc_OverflowError, "File too large"); return nullptr; }

    HeavyJobGuard job_guard;
    if (in_len >= 1024 * 1024) {
        Py_BEGIN_ALLOW_THREADS
        job_guard.acquire(out_len);
        Py_END_ALLOW_THREADS
    }

    PyObject* out_obj = PyBytes_FromStringAndSize(nullptr, (Py_ssize_t)out_len);
    if (!out_obj) { close(fd); return nullptr; }
    char* out_ptr = PyBytes_AsString(out_obj);
    int perr = 0; bool ok = true;

    Py_BEGIN_ALLOW_THREADS
    bool did_mmap = false;
    MmapReservationGuard mmap_guard;
    if (in_len >= 256 * 1024 && mmap_guard.try_acquire(in_len)) {
        void* pIn = mmap(nullptr, in_len, PROT_READ, MAP_PRIVATE, fd, 0);
        if (pIn != MAP_FAILED) {
            did_mmap = true;
            mmap_advise_sequential(pIn, in_len);
            parallel_encode((const uint8_t*)pIn, in_len, out_ptr, urlsafe != 0, in_len >= 1024 * 1024, threads);
            mmap_advise_dontneed(pIn, in_len);
            munmap(pIn, in_len); posix_advise_dontneed(fd, 0, in_len); close(fd);
        }
    }
    if (!did_mmap) {
        const size_t WIN_IN = (in_len >= 12ULL * 1024ULL * 1024ULL) ? (12ULL * 1024ULL * 1024ULL) : in_len;
        uint8_t* ibuf = (uint8_t*)malloc(WIN_IN);
        if (!ibuf) { perr = ENOMEM; ok = false; }
        else {
            size_t rem = in_len, out_off = 0;
            off_t in_off = 0;
            while (rem > 0) {
                size_t take = rem > WIN_IN ? WIN_IN : rem;
                if (!read_all_posix(fd, ibuf, take)) { perr = errno; ok = false; break; }
                posix_advise_dontneed(fd, in_off, take);
                in_off += (off_t)take;
                parallel_encode(ibuf, take, out_ptr + out_off, urlsafe != 0, false, threads);
                out_off += ((take + 2) / 3) * 4;
                rem -= take;
            }
            free(ibuf);
        }
        close(fd);
    }
    Py_END_ALLOW_THREADS
    if (!ok) { Py_DECREF(out_obj); set_platform_error("read", perr); return nullptr; }
    return out_obj;
#endif
}

static PyObject* py_b64_bytes_to_file(PyObject* self, PyObject* args, PyObject* kwargs) {
    static const char* kwlist[] = {"data", "dst_path", "urlsafe", "validate", "ignore_whitespace", "threads", nullptr};
    PyObject* data_obj = nullptr, *dst_obj = nullptr;
    int urlsafe = 0, validate = 1, ignore_ws = 0, threads = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO|pppi", (char**)kwlist,
            &data_obj, &dst_obj, &urlsafe, &validate, &ignore_ws, &threads)) return nullptr;

    BytesView view;
    if (!view.acquire(data_obj)) return nullptr;
    NativePath pdst;
    if (!py_to_native_path(dst_obj, pdst)) return nullptr;

    const char* in_ptr = view.data;
    size_t in_len = view.len;
    size_t actual_out = 0;
    PlatformErr err = 0;
    const char* err_ctx = "";
    bool invalid_b64 = false, ok = true;

    Py_BEGIN_ALLOW_THREADS
    HeavyJobGuard job_guard;
    if (in_len >= 1024 * 1024) {
        job_guard.acquire(28ULL * 1024ULL * 1024ULL);
    }
#if defined(_WIN32)
    if (in_len == 0) {
        HANDLE hfOut = CreateFileW(pdst.data(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hfOut == INVALID_HANDLE_VALUE) { err = GetLastError(); err_ctx = "create output file"; ok = false; }
        else CloseHandle(hfOut);
    } else if (in_len < 256 * 1024) {
        uint8_t* obuf = (uint8_t*)malloc((in_len / 4 + 1) * 3 + 32);
        if (!obuf) { err = ERROR_OUTOFMEMORY; err_ctx = "alloc"; ok = false; }
        else {
            ok = parallel_decode_strict(in_ptr, in_len, obuf, &actual_out, urlsafe != 0, false, 1);
            if (!ok) {
                if (!validate || ignore_ws) {
                    ok = b64_decode_non_strict(in_ptr, in_len, obuf, &actual_out, urlsafe != 0, 1);
                    if (!ok) { err = ERROR_OUTOFMEMORY; err_ctx = "alloc"; }
                } else invalid_b64 = true;
            }
            if (ok) {
                HANDLE hfOut = CreateFileW(pdst.data(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hfOut == INVALID_HANDLE_VALUE) { err = GetLastError(); err_ctx = "create output file"; ok = false; }
                else {
                    if (actual_out > 0 && !win_write_exact(hfOut, obuf, actual_out, &err)) {
                        err_ctx = "write output file"; ok = false; CloseHandle(hfOut); DeleteFileW(pdst.data());
                    } else CloseHandle(hfOut);
                }
            }
            free(obuf);
        }
    } else {
        size_t max_out = (in_len / 4 + 1) * 3;
        if (in_len % 4 == 0) {
            size_t pad = 0;
            if (in_ptr[in_len - 1] == '=') pad++;
            if (in_ptr[in_len - 2] == '=') pad++;
            max_out = (in_len / 4) * 3 - pad;
        } else if (validate && !ignore_ws) { invalid_b64 = true; ok = false; }

        if (ok) {
            bool used_mmap = false;
            MmapReservationGuard mmap_guard;
            if (mmap_guard.try_acquire(max_out)) {
                HANDLE hfOut = CreateFileW(pdst.data(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hfOut != INVALID_HANDLE_VALUE) {
                    LARGE_INTEGER osz; osz.QuadPart = (LONGLONG)max_out;
                    if (SetFilePointerEx(hfOut, osz, nullptr, FILE_BEGIN) && SetEndOfFile(hfOut)) {
                        HANDLE hmOut = CreateFileMappingW(hfOut, nullptr, PAGE_READWRITE, 0, 0, nullptr);
                        if (hmOut) {
                            uint8_t* pOut = (uint8_t*)MapViewOfFile(hmOut, FILE_MAP_WRITE, 0, 0, 0);
                            if (pOut) {
                                used_mmap = true;
                                if ((!validate || ignore_ws) && has_non_b64_prefix(in_ptr, in_len, urlsafe != 0)) {
                                    ok = b64_decode_non_strict(in_ptr, in_len, pOut, &actual_out, urlsafe != 0, threads);
                                    if (!ok) { err = ERROR_OUTOFMEMORY; err_ctx = "alloc"; }
                                } else {
                                    ok = parallel_decode_strict(in_ptr, in_len, pOut, &actual_out, urlsafe != 0, true, threads);
                                    if (!ok && (!validate || ignore_ws)) {
                                        ok = b64_decode_non_strict(in_ptr, in_len, pOut, &actual_out, urlsafe != 0, threads);
                                        if (!ok) { err = ERROR_OUTOFMEMORY; err_ctx = "alloc"; }
                                    } else if (!ok) invalid_b64 = true;
                                }
                                UnmapViewOfFile(pOut); CloseHandle(hmOut);
                                if (!ok) { CloseHandle(hfOut); DeleteFileW(pdst.data()); }
                                else {
                                    if (actual_out != max_out) {
                                        LARGE_INTEGER ts; ts.QuadPart = (LONGLONG)actual_out;
                                        SetFilePointerEx(hfOut, ts, nullptr, FILE_BEGIN); SetEndOfFile(hfOut);
                                    }
                                    CloseHandle(hfOut);
                                }
                            } else CloseHandle(hmOut);
                        }
                    }
                    if (!used_mmap) { CloseHandle(hfOut); DeleteFileW(pdst.data()); }
                }
            }
            if (!used_mmap) {
                const size_t WIN_IN = 16ULL * 1024ULL * 1024ULL;
                const size_t WIN_OUT = (WIN_IN / 4 + 1) * 3 + 32;
                uint8_t* obuf = (uint8_t*)malloc(WIN_OUT);
                HANDLE hfOut = CreateFileW(pdst.data(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                if (!obuf || hfOut == INVALID_HANDLE_VALUE) {
                    err = hfOut == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_OUTOFMEMORY;
                    err_ctx = hfOut == INVALID_HANDLE_VALUE ? "create output file" : "alloc";
                    ok = false;
                    if (hfOut != INVALID_HANDLE_VALUE) { CloseHandle(hfOut); DeleteFileW(pdst.data()); }
                    free(obuf);
                } else {
                    if (!validate || ignore_ws) {
                        // Stream write from non-strict buffer in bounded windows
                        size_t rem = in_len, off = 0;
                        actual_out = 0;
                        // Fallback to single decode when <= max_out fits in obuf or chunked strip
                        char* cbuf = (char*)malloc(256 * 1024 + 64);
                        if (!cbuf) { err = ERROR_OUTOFMEMORY; err_ctx = "alloc"; ok = false; }
                        else {
                            const uint8_t* tbl = urlsafe ? B64_DEC_URL : B64_DEC_STD;
                            size_t carry = 0; bool saw_pad = false;
                            while (rem > 0 && !saw_pad) {
                                size_t take = rem > (256 * 1024) ? (256 * 1024) : rem;
                                size_t n = strip_invalid_to_buf(in_ptr + off, take, cbuf + carry, urlsafe != 0, &saw_pad);
                                off += take; rem -= take;
                                size_t tot = carry + n; size_t full4 = (tot / 4) * 4;
                                if (full4 > 0) {
                                    size_t dn = 0;
                                    decode_slice_strict(cbuf, full4, obuf, &dn, urlsafe != 0, false, false);
                                    if (dn > 0 && !win_write_exact(hfOut, obuf, dn, &err)) { err_ctx = "write"; ok = false; break; }
                                    actual_out += dn;
                                }
                                carry = tot - full4;
                                if (carry > 0) memmove(cbuf, cbuf + full4, carry);
                            }
                            if (ok && carry >= 2) {
                                uint8_t tb[2]; size_t tn = 0;
                                uint8_t a = tbl[(uint8_t)cbuf[0]], b = tbl[(uint8_t)cbuf[1]];
                                if (carry == 2) tb[tn++] = (uint8_t)((a << 2) | (b >> 4));
                                else { uint8_t c = tbl[(uint8_t)cbuf[2]]; tb[tn++] = (uint8_t)((a << 2) | (b >> 4)); tb[tn++] = (uint8_t)(((b & 0x0F) << 4) | (c >> 2)); }
                                if (!win_write_exact(hfOut, tb, tn, &err)) { err_ctx = "write"; ok = false; }
                                actual_out += tn;
                            }
                            free(cbuf);
                        }
                    } else {
                        size_t rem = in_len, off = 0; actual_out = 0;
                        while (rem > 0) {
                            size_t take = rem > WIN_IN ? WIN_IN : rem;
                            size_t dn = 0;
                            bool dok = parallel_decode_strict(in_ptr + off, take, obuf, &dn, urlsafe != 0, false, threads);
                            if (dok && rem != take && in_ptr[off + take - 1] == '=') dok = false;
                            if (!dok) { invalid_b64 = true; ok = false; break; }
                            if (dn > 0 && !win_write_exact(hfOut, obuf, dn, &err)) { err_ctx = "write"; ok = false; break; }
                            actual_out += dn; off += take; rem -= take;
                        }
                    }
                    free(obuf);
                    CloseHandle(hfOut);
                    if (!ok) DeleteFileW(pdst.data());
                }
            }
        }
    }
#else
    if (in_len == 0) {
        int fd_out = open(pdst.data(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd_out < 0) { err = errno; err_ctx = "create output"; ok = false; }
        else close(fd_out);
    } else if (in_len < 256 * 1024) {
        uint8_t* obuf = (uint8_t*)malloc((in_len / 4 + 1) * 3 + 32);
        if (!obuf) { err = ENOMEM; err_ctx = "alloc"; ok = false; }
        else {
            ok = parallel_decode_strict(in_ptr, in_len, obuf, &actual_out, urlsafe != 0, false, 1);
            if (!ok) {
                if (!validate || ignore_ws) {
                    ok = b64_decode_non_strict(in_ptr, in_len, obuf, &actual_out, urlsafe != 0, 1);
                    if (!ok) { err = ENOMEM; err_ctx = "alloc"; }
                } else invalid_b64 = true;
            }
            if (ok) {
                int fd_out = open(pdst.data(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
                if (fd_out < 0) { err = errno; err_ctx = "create output"; ok = false; }
                else {
                    if (actual_out > 0 && !write_all_posix(fd_out, obuf, actual_out)) { err = errno; err_ctx = "write"; ok = false; close(fd_out); unlink(pdst.data()); }
                    else close(fd_out);
                }
            }
            free(obuf);
        }
    } else {
        size_t max_out = (in_len / 4 + 1) * 3;
        if (in_len % 4 == 0) {
            size_t pad = 0;
            if (in_ptr[in_len - 1] == '=') pad++;
            if (in_ptr[in_len - 2] == '=') pad++;
            max_out = (in_len / 4) * 3 - pad;
        } else if (validate && !ignore_ws) { invalid_b64 = true; ok = false; }
        if (ok) {
            bool used_mmap = false;
            MmapReservationGuard mmap_guard;
            if (mmap_guard.try_acquire(max_out)) {
                int fd_out = open(pdst.data(), O_RDWR | O_CREAT | O_TRUNC, 0666);
                if (fd_out >= 0) {
                    if (ftruncate(fd_out, (off_t)max_out) == 0) {
                        void* pOutVoid = mmap(nullptr, max_out, PROT_READ | PROT_WRITE, MAP_SHARED, fd_out, 0);
                        if (pOutVoid != MAP_FAILED) {
                            used_mmap = true;
                            if ((!validate || ignore_ws) && has_non_b64_prefix(in_ptr, in_len, urlsafe != 0)) {
                                ok = b64_decode_non_strict(in_ptr, in_len, (uint8_t*)pOutVoid, &actual_out, urlsafe != 0, threads);
                                if (!ok) { err = ENOMEM; err_ctx = "alloc"; }
                            } else {
                                ok = parallel_decode_strict(in_ptr, in_len, (uint8_t*)pOutVoid, &actual_out, urlsafe != 0, true, threads);
                                if (!ok && (!validate || ignore_ws)) {
                                    ok = b64_decode_non_strict(in_ptr, in_len, (uint8_t*)pOutVoid, &actual_out, urlsafe != 0, threads);
                                    if (!ok) { err = ENOMEM; err_ctx = "alloc"; }
                                } else if (!ok) invalid_b64 = true;
                            }
                            munmap(pOutVoid, max_out);
                            if (!ok) { close(fd_out); unlink(pdst.data()); }
                            else {
                                if (actual_out != max_out && ftruncate(fd_out, (off_t)actual_out) != 0) {}
                                close(fd_out);
                            }
                        }
                    }
                    if (!used_mmap) { close(fd_out); unlink(pdst.data()); }
                }
            }
            if (!used_mmap) {
                const size_t WIN_IN = 16ULL * 1024ULL * 1024ULL;
                const size_t WIN_OUT = (WIN_IN / 4 + 1) * 3 + 32;
                uint8_t* obuf = (uint8_t*)malloc(WIN_OUT);
                int fd_out = open(pdst.data(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
                if (!obuf || fd_out < 0) {
                    err = fd_out < 0 ? errno : ENOMEM; err_ctx = fd_out < 0 ? "create" : "alloc"; ok = false;
                    if (fd_out >= 0) { close(fd_out); unlink(pdst.data()); }
                    free(obuf);
                } else {
                    if (!validate || ignore_ws) {
                        char* cbuf = (char*)malloc(256 * 1024 + 64);
                        if (!cbuf) { err = ENOMEM; err_ctx = "alloc"; ok = false; }
                        else {
                            const uint8_t* tbl = urlsafe ? B64_DEC_URL : B64_DEC_STD;
                            size_t rem = in_len, off = 0, carry = 0; bool saw_pad = false; actual_out = 0;
                            while (rem > 0 && !saw_pad) {
                                size_t take = rem > (256 * 1024) ? (256 * 1024) : rem;
                                size_t n = strip_invalid_to_buf(in_ptr + off, take, cbuf + carry, urlsafe != 0, &saw_pad);
                                off += take; rem -= take;
                                size_t tot = carry + n; size_t full4 = (tot / 4) * 4;
                                if (full4 > 0) {
                                    size_t dn = 0;
                                    decode_slice_strict(cbuf, full4, obuf, &dn, urlsafe != 0, false, false);
                                    if (dn > 0 && !write_all_posix(fd_out, obuf, dn)) { err = errno; err_ctx = "write"; ok = false; break; }
                                    actual_out += dn;
                                }
                                carry = tot - full4;
                                if (carry > 0) memmove(cbuf, cbuf + full4, carry);
                            }
                            if (ok && carry >= 2) {
                                uint8_t tb[2]; size_t tn = 0;
                                uint8_t a = tbl[(uint8_t)cbuf[0]], b = tbl[(uint8_t)cbuf[1]];
                                if (carry == 2) tb[tn++] = (uint8_t)((a << 2) | (b >> 4));
                                else { uint8_t c = tbl[(uint8_t)cbuf[2]]; tb[tn++] = (uint8_t)((a << 2) | (b >> 4)); tb[tn++] = (uint8_t)(((b & 0x0F) << 4) | (c >> 2)); }
                                if (!write_all_posix(fd_out, tb, tn)) { err = errno; err_ctx = "write"; ok = false; }
                                actual_out += tn;
                            }
                            free(cbuf);
                        }
                    } else {
                        size_t rem = in_len, off = 0; actual_out = 0;
                        while (rem > 0) {
                            size_t take = rem > WIN_IN ? WIN_IN : rem;
                            size_t dn = 0;
                            bool dok = parallel_decode_strict(in_ptr + off, take, obuf, &dn, urlsafe != 0, false, threads);
                            if (dok && rem != take && in_ptr[off + take - 1] == '=') dok = false;
                            if (!dok) { invalid_b64 = true; ok = false; break; }
                            if (dn > 0 && !write_all_posix(fd_out, obuf, dn)) { err = errno; err_ctx = "write"; ok = false; break; }
                            actual_out += dn; off += take; rem -= take;
                        }
                    }
                    free(obuf); close(fd_out);
                    if (!ok) unlink(pdst.data());
                }
            }
        }
    }
#endif
    Py_END_ALLOW_THREADS

    if (!ok) {
        if (invalid_b64) PyErr_SetString(PyExc_ValueError, "Invalid base64-encoded input");
        else set_platform_error(err_ctx, err);
        return nullptr;
    }
    return PyLong_FromSize_t(actual_out);
}

static PyObject* py_resource_stats(PyObject* self, PyObject*) {
    unsigned allowed_cpus = query_allowed_cpus();
    uint64_t avail_mem = query_available_memory_bytes();
    bool low_mem = is_low_memory_pressure();
    uint64_t reserved_mem = 0;
    unsigned active_jobs = 0;
    {
        std::lock_guard<std::mutex> lk(g_gov_mu);
        reserved_mem = g_reserved_memory_bytes;
        active_jobs = g_active_heavy_jobs;
    }
    return Py_BuildValue(
        "{s:I,s:K,s:O,s:K,s:K,s:I,s:I,s:K,s:I,s:I}",
        "allowed_cpus", allowed_cpus,
        "available_memory_bytes", (unsigned long long)avail_mem,
        "low_memory_pressure", low_mem ? Py_True : Py_False,
        "reserved_memory_bytes", (unsigned long long)reserved_mem,
        "reserved_mmap_bytes", (unsigned long long)g_reserved_mmap_bytes.load(std::memory_order_relaxed),
        "active_heavy_jobs", active_jobs,
        "active_extra_workers", g_active_extra_workers.load(std::memory_order_relaxed),
        "max_memory_bytes", (unsigned long long)g_cfg_max_memory_bytes.load(std::memory_order_relaxed),
        "max_workers", effective_max_workers(),
        "max_concurrent_jobs", effective_max_concurrent_jobs()
    );
}

static PyObject* py_set_limits(PyObject* self, PyObject* args, PyObject* kwargs) {
    static const char* kwlist[] = {"max_memory_bytes", "max_workers", "max_concurrent_jobs", nullptr};
    PyObject* mem_obj = nullptr, *wrk_obj = nullptr, *job_obj = nullptr;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|OOO", (char**)kwlist, &mem_obj, &wrk_obj, &job_obj)) {
        return nullptr;
    }

    auto parse_opt_u64 = [](PyObject* obj, uint64_t* out, bool* has_val) -> bool {
        if (!obj) { *has_val = false; return true; }
        *has_val = true;
        if (obj == Py_None) { *out = 0; return true; }
        long long v = PyLong_AsLongLong(obj);
        if (v == -1 && PyErr_Occurred()) return false;
        if (v < 0) { PyErr_SetString(PyExc_ValueError, "Limit must be >= 0 or None"); return false; }
        *out = (uint64_t)v;
        return true;
    };

    uint64_t new_mem = 0, new_wrk = 0, new_job = 0;
    bool has_mem = false, has_wrk = false, has_job = false;
    if (!parse_opt_u64(mem_obj, &new_mem, &has_mem)) return nullptr;
    if (!parse_opt_u64(wrk_obj, &new_wrk, &has_wrk)) return nullptr;
    if (!parse_opt_u64(job_obj, &new_job, &has_job)) return nullptr;

    if (has_mem) g_cfg_max_memory_bytes.store(new_mem, std::memory_order_relaxed);
    if (has_wrk) {
        if (new_wrk > MAX_THREADS_CAP) new_wrk = MAX_THREADS_CAP;
        g_cfg_max_workers.store((unsigned)new_wrk, std::memory_order_relaxed);
    }
    if (has_job) {
        g_cfg_max_concurrent_jobs.store((unsigned)new_job, std::memory_order_relaxed);
    }
    g_gov_cv.notify_all();
    return py_resource_stats(self, nullptr);
}

static PyObject* py_simd_info(PyObject* self, PyObject*) {
    const char* active = "scalar";
    if (g_has_avx512vbmi) active = "avx512_vbmi";
    else if (g_has_avx2) active = "avx2";
    else if (g_has_ssse3) active = "ssse3";
    else if (g_has_neon) active = "neon";
    unsigned allowed_cpus = query_allowed_cpus();
    uint64_t avail_mem = query_available_memory_bytes();
    return Py_BuildValue("{s:s,s:O,s:O,s:O,s:O,s:I,s:I,s:K,s:O}",
        "active_isa", active,
        "avx512_vbmi", g_has_avx512vbmi ? Py_True : Py_False,
        "avx2", g_has_avx2 ? Py_True : Py_False,
        "ssse3", g_has_ssse3 ? Py_True : Py_False,
        "neon", g_has_neon ? Py_True : Py_False,
        "hardware_threads", g_hw_threads,
        "allowed_cpus", allowed_cpus,
        "available_memory_bytes", (unsigned long long)avail_mem,
        "low_memory_pressure", is_low_memory_pressure() ? Py_True : Py_False
    );
}

static PyMethodDef BlitzB64Methods[] = {
    {"b64encode", (PyCFunction)py_b64encode, METH_VARARGS | METH_KEYWORDS, "Encode bytes-like object to base64 bytes."},
    {"b64decode", (PyCFunction)py_b64decode, METH_VARARGS | METH_KEYWORDS, "Decode base64 bytes-like object to bytes."},
    {"file_to_base64", (PyCFunction)py_file_to_base64, METH_VARARGS | METH_KEYWORDS, "Convert a file directly to a base64 file."},
    {"base64_to_file", (PyCFunction)py_base64_to_file, METH_VARARGS | METH_KEYWORDS, "Convert a base64 file directly to a binary file."},
    {"file_to_b64_bytes", (PyCFunction)py_file_to_b64_bytes, METH_VARARGS | METH_KEYWORDS, "Read and base64-encode a file directly into bytes."},
    {"b64_bytes_to_file", (PyCFunction)py_b64_bytes_to_file, METH_VARARGS | METH_KEYWORDS, "Decode base64 bytes directly into a file."},
    {"simd_info", (PyCFunction)py_simd_info, METH_NOARGS, "Return runtime SIMD, CPU affinity, and available memory info."},
    {"resource_stats", (PyCFunction)py_resource_stats, METH_NOARGS, "Return live process-wide memory reservation and concurrency stats."},
    {"set_limits", (PyCFunction)py_set_limits, METH_VARARGS | METH_KEYWORDS, "Configure process-wide memory, worker thread, and concurrent job limits."},
    {nullptr, nullptr, 0, nullptr}
};

static struct PyModuleDef blitzb64_module = {
    PyModuleDef_HEAD_INIT,
    "_blitzb64",
    "High-speed multithreaded resource-aware SIMD Base64 and file-conversion C++ extension.",
    -1,
    BlitzB64Methods
};

PyMODINIT_FUNC PyInit__blitzb64(void) {
    init_cpu_features();
    init_dec_tables();
    return PyModule_Create(&blitzb64_module);
}
