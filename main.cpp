#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "im2d.hpp"
#include "im2d_common.h"

namespace {

constexpr size_t kPageSize = 4096;
constexpr int kWidth = 1920;
constexpr int kHeight = 1080;
constexpr int kFormat = RK_FORMAT_RGBA_8888;
constexpr uint64_t kFaultAddrs[] = {
    0x1000ULL,
    0x10000ULL,
    0x40000000ULL,
    0xFFFFFFFFULL,
};

std::atomic<bool> g_stop {false};

struct Options {
    int threads = 0;
    uint64_t loops = 0;  // 0 = run until SIGINT/SIGTERM.
    bool import_bad_phy = false;
    bool async_mode = false;
};

bool alloc_aligned(size_t size, void **ptr_out) {
    if (posix_memalign(ptr_out, kPageSize, size) != 0) {
        return false;
    }
    memset(*ptr_out, 0x33, size);
    return true;
}

std::string now_string() {
    std::time_t now = std::time(nullptr);
    std::tm tm_now {};
    localtime_r(&now, &tm_now);

    std::ostringstream oss;
    oss << std::put_time(&tm_now, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

void stop_handler(int) {
    g_stop.store(true);
}

bool parse_int_arg(const char *value, int *out) {
    if (value == nullptr || out == nullptr || *value == '\0') {
        return false;
    }
    char *end = nullptr;
    const long parsed = strtol(value, &end, 10);
    if (end == nullptr || *end != '\0' || parsed <= 0 || parsed > 1024) {
        return false;
    }
    *out = static_cast<int>(parsed);
    return true;
}

bool parse_u64_arg(const char *value, uint64_t *out) {
    if (value == nullptr || out == nullptr || *value == '\0') {
        return false;
    }
    char *end = nullptr;
    const unsigned long long parsed = strtoull(value, &end, 10);
    if (end == nullptr || *end != '\0') {
        return false;
    }
    *out = static_cast<uint64_t>(parsed);
    return true;
}

bool parse_args(int argc, char **argv, Options *opt) {
    if (opt == nullptr) {
        return false;
    }

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--threads") {
            if (i + 1 >= argc || !parse_int_arg(argv[++i], &opt->threads)) {
                return false;
            }
        } else if (arg == "--loops") {
            if (i + 1 >= argc || !parse_u64_arg(argv[++i], &opt->loops)) {
                return false;
            }
        } else if (arg == "--import-bad-phy") {
            opt->import_bad_phy = true;
        } else if (arg == "--async") {
            opt->async_mode = true;
        } else if (arg == "--help" || arg == "-h") {
            return false;
        } else {
            return false;
        }
    }

    return true;
}

void print_usage(const char *prog) {
    std::cout << "Usage: " << prog << " [--threads N] [--loops N] [--import-bad-phy] [--async]\n"
              << "  --threads N        Number of worker threads (default: hw threads)\n"
              << "  --loops N          Iterations per thread (default: 0 = run until signal)\n"
              << "  --import-bad-phy   Import bad source PA with importbuffer_physicaladdr()\n"
              << "  --async            Submit async + wait by imsync() (can hang on hard faults)\n";
}

void worker(int thread_id,
            const Options &opt,
            std::atomic<uint64_t> *total_counter,
            std::atomic<uint64_t> *submit_fail_counter,
            std::atomic<uint64_t> *wait_fail_counter) {
    const size_t bytes = static_cast<size_t>(kWidth) * static_cast<size_t>(kHeight) * 4u;
    void *dst_ptr = nullptr;
    if (!alloc_aligned(bytes, &dst_ptr)) {
        std::cerr << "thread=" << thread_id << " alloc failed\n";
        return;
    }

    rga_buffer_handle_t dst_handle = 0;
    rga_buffer_t dst_buf_by_handle {};
    if (opt.import_bad_phy) {
        dst_handle = importbuffer_virtualaddr(dst_ptr, static_cast<int>(bytes));
        if (dst_handle == 0) {
            std::cerr << "thread=" << thread_id << " importbuffer_virtualaddr(dst) failed\n";
            free(dst_ptr);
            return;
        }
        dst_buf_by_handle = wrapbuffer_handle(dst_handle, kWidth, kHeight, kFormat);
    }

    const size_t addr_count = sizeof(kFaultAddrs) / sizeof(kFaultAddrs[0]);
    size_t addr_idx = static_cast<size_t>(thread_id) % addr_count;

    uint64_t loop = 0;
    while (!g_stop.load()) {
        if (opt.loops > 0 && loop >= opt.loops) {
            break;
        }

        const uint64_t bad_pa = kFaultAddrs[addr_idx];
        rga_buffer_handle_t src_handle = 0;
        rga_buffer_t src_buf {};
        rga_buffer_t dst_buf {};

        if (opt.import_bad_phy) {
            src_handle = importbuffer_physicaladdr(bad_pa, static_cast<int>(bytes));
            if (src_handle > 0) {
                src_buf = wrapbuffer_handle(src_handle, kWidth, kHeight, kFormat);
            }
            dst_buf = dst_buf_by_handle;
        } else {
            src_buf = wrapbuffer_physicaladdr_t(reinterpret_cast<void *>(bad_pa),
                                                kWidth,
                                                kHeight,
                                                kWidth,
                                                kHeight,
                                                kFormat);
            dst_buf = wrapbuffer_virtualaddr_t(dst_ptr,
                                               kWidth,
                                               kHeight,
                                               kWidth,
                                               kHeight,
                                               kFormat);
        }

        int submit_ret = IM_STATUS_FAILED;
        int wait_ret = IM_STATUS_FAILED;
        int fence_fd = -1;

        if (opt.import_bad_phy && src_handle == 0) {
            submit_ret = IM_STATUS_FAILED;
            wait_ret = IM_STATUS_FAILED;
        } else {
            if (opt.async_mode) {
                submit_ret = imcopy(src_buf, dst_buf, 0, &fence_fd);
                if (submit_ret == IM_STATUS_SUCCESS && fence_fd >= 0) {
                    wait_ret = imsync(fence_fd);
                } else {
                    wait_ret = submit_ret;
                }
            } else {
                submit_ret = imcopy(src_buf, dst_buf, 1, nullptr);
                wait_ret = submit_ret;
            }
        }

        const uint64_t total = ++(*total_counter);
        if (submit_ret != IM_STATUS_SUCCESS) {
            ++(*submit_fail_counter);
        }
        if (wait_ret != IM_STATUS_SUCCESS) {
            ++(*wait_fail_counter);
        }

        if ((total % 1000) == 0) {
            std::cout << "ts=\"" << now_string() << "\""
                      << " total=" << total
                      << " thread=" << thread_id
                      << " addr=0x" << std::hex << bad_pa << std::dec
                      << " submit_ret=" << submit_ret
                      << " submit_msg=\"" << imStrError((IM_STATUS)submit_ret) << "\""
                      << " wait_ret=" << wait_ret
                      << " wait_msg=\"" << imStrError((IM_STATUS)wait_ret) << "\""
                      << " submit_fail=" << submit_fail_counter->load()
                      << " wait_fail=" << wait_fail_counter->load()
                      << "\n";
        }

        if (src_handle > 0) {
            releasebuffer_handle(src_handle);
        }

        addr_idx = (addr_idx + 1) % addr_count;
        ++loop;
    }

    if (dst_handle > 0) {
        releasebuffer_handle(dst_handle);
    }
    free(dst_ptr);
}

}  // namespace

int main(int argc, char **argv) {
    Options opt;
    const unsigned int hw_threads = std::thread::hardware_concurrency();
    opt.threads = (hw_threads == 0) ? 8 : static_cast<int>(hw_threads);

    if (!parse_args(argc, argv, &opt)) {
        print_usage(argv[0]);
        return 1;
    }

    signal(SIGINT, stop_handler);
    signal(SIGTERM, stop_handler);

    std::cout << "rga_fault: im2d stress for DMA read bus error simulation\n"
              << "rga info:\n"
              << querystring(RGA_VERSION) << "\n";
    std::cout << "threads=" << opt.threads
              << " loops=" << opt.loops
              << " import_bad_phy=" << (opt.import_bad_phy ? "true" : "false")
              << " async=" << (opt.async_mode ? "true" : "false")
              << "\n";
    std::cout << "pattern: bad src physical address -> imcopy(src,dst,"
              << (opt.async_mode ? " async)+imsync" : " sync)") << "\n";

    const int core_mask = IM_SCHEDULER_RGA3_CORE0 | IM_SCHEDULER_RGA3_CORE1;
    const int cfg_ret = imconfig(IM_CONFIG_SCHEDULER_CORE, static_cast<uint64_t>(core_mask));
    if (cfg_ret != IM_STATUS_SUCCESS) {
        std::cerr << "warning: imconfig(IM_CONFIG_SCHEDULER_CORE) failed: "
                  << cfg_ret << " " << imStrError((IM_STATUS)cfg_ret) << "\n";
    }

    std::atomic<uint64_t> total_counter {0};
    std::atomic<uint64_t> submit_fail_counter {0};
    std::atomic<uint64_t> wait_fail_counter {0};
    std::vector<std::thread> threads;
    threads.reserve(static_cast<size_t>(opt.threads));

    for (int i = 0; i < opt.threads; ++i) {
        threads.emplace_back(worker, i, std::cref(opt), &total_counter, &submit_fail_counter, &wait_fail_counter);
    }

    for (auto &t : threads) {
        t.join();
    }

    std::cout << "done: total=" << total_counter.load()
              << " submit_fail=" << submit_fail_counter.load()
              << " wait_fail=" << wait_fail_counter.load() << "\n";
    return 0;
}
