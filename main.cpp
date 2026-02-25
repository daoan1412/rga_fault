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

enum class FaultMode {
    kRead,
    kWrite,
    kBoth,
};

struct Options {
    int threads = 0;
    uint64_t loops = 0;  // 0 = run until SIGINT/SIGTERM.
    bool import_bad_phy = false;
    bool async_mode = false;
    FaultMode mode = FaultMode::kBoth;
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

bool parse_mode_arg(const char *value, FaultMode *out) {
    if (value == nullptr || out == nullptr) {
        return false;
    }

    const std::string mode(value);
    if (mode == "read") {
        *out = FaultMode::kRead;
        return true;
    }
    if (mode == "write") {
        *out = FaultMode::kWrite;
        return true;
    }
    if (mode == "both") {
        *out = FaultMode::kBoth;
        return true;
    }

    return false;
}

const char *fault_mode_to_string(FaultMode mode) {
    switch (mode) {
        case FaultMode::kRead:
            return "read";
        case FaultMode::kWrite:
            return "write";
        case FaultMode::kBoth:
            return "both";
    }

    return "unknown";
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
        } else if (arg == "--mode") {
            if (i + 1 >= argc || !parse_mode_arg(argv[++i], &opt->mode)) {
                return false;
            }
        } else if (arg == "--help" || arg == "-h") {
            return false;
        } else {
            return false;
        }
    }

    return true;
}

void print_usage(const char *prog) {
    std::cout << "Usage: " << prog
              << " [--threads N] [--loops N] [--import-bad-phy] [--async] [--mode read|write|both]\n"
              << "  --threads N        Number of worker threads (default: hw threads)\n"
              << "  --loops N          Iterations per thread (default: 0 = run until signal)\n"
              << "  --import-bad-phy   Import bad PA by importbuffer_physicaladdr()\n"
              << "  --async            Submit async + wait by imsync() (can hang on hard faults)\n"
              << "  --mode             Fault target: read / write / both (default: both)\n";
}

void worker(int thread_id,
            const Options &opt,
            std::atomic<uint64_t> *total_counter,
            std::atomic<uint64_t> *read_counter,
            std::atomic<uint64_t> *write_counter,
            std::atomic<uint64_t> *submit_fail_counter,
            std::atomic<uint64_t> *wait_fail_counter) {
    const size_t bytes = static_cast<size_t>(kWidth) * static_cast<size_t>(kHeight) * 4u;

    void *src_ptr = nullptr;
    void *dst_ptr = nullptr;
    if (!alloc_aligned(bytes, &src_ptr) || !alloc_aligned(bytes, &dst_ptr)) {
        std::cerr << "thread=" << thread_id << " alloc failed\n";
        free(src_ptr);
        free(dst_ptr);
        return;
    }

    rga_buffer_handle_t src_valid_handle = 0;
    rga_buffer_handle_t dst_valid_handle = 0;
    rga_buffer_t src_valid_by_handle {};
    rga_buffer_t dst_valid_by_handle {};
    if (opt.import_bad_phy) {
        src_valid_handle = importbuffer_virtualaddr(src_ptr, static_cast<int>(bytes));
        dst_valid_handle = importbuffer_virtualaddr(dst_ptr, static_cast<int>(bytes));
        if (src_valid_handle == 0 || dst_valid_handle == 0) {
            std::cerr << "thread=" << thread_id << " importbuffer_virtualaddr(src/dst) failed\n";
            if (src_valid_handle > 0) {
                releasebuffer_handle(src_valid_handle);
            }
            if (dst_valid_handle > 0) {
                releasebuffer_handle(dst_valid_handle);
            }
            free(src_ptr);
            free(dst_ptr);
            return;
        }
        src_valid_by_handle = wrapbuffer_handle(src_valid_handle, kWidth, kHeight, kFormat);
        dst_valid_by_handle = wrapbuffer_handle(dst_valid_handle, kWidth, kHeight, kFormat);
    }

    const size_t addr_count = sizeof(kFaultAddrs) / sizeof(kFaultAddrs[0]);
    size_t addr_idx = static_cast<size_t>(thread_id) % addr_count;

    uint64_t loop = 0;
    while (!g_stop.load()) {
        if (opt.loops > 0 && loop >= opt.loops) {
            break;
        }

        const bool write_mode = (opt.mode == FaultMode::kWrite) ||
                                ((opt.mode == FaultMode::kBoth) && (((loop + static_cast<uint64_t>(thread_id)) & 1ULL) != 0ULL));
        const uint64_t bad_pa = kFaultAddrs[addr_idx];

        rga_buffer_handle_t bad_handle = 0;
        rga_buffer_t src_buf {};
        rga_buffer_t dst_buf {};
        bool setup_ok = true;

        if (opt.import_bad_phy) {
            if (write_mode) {
                src_buf = src_valid_by_handle;
                bad_handle = importbuffer_physicaladdr(bad_pa, static_cast<int>(bytes));
                if (bad_handle > 0) {
                    dst_buf = wrapbuffer_handle(bad_handle, kWidth, kHeight, kFormat);
                } else {
                    setup_ok = false;
                }
            } else {
                bad_handle = importbuffer_physicaladdr(bad_pa, static_cast<int>(bytes));
                if (bad_handle > 0) {
                    src_buf = wrapbuffer_handle(bad_handle, kWidth, kHeight, kFormat);
                    dst_buf = dst_valid_by_handle;
                } else {
                    setup_ok = false;
                }
            }
        } else {
            if (write_mode) {
                src_buf = wrapbuffer_virtualaddr_t(src_ptr,
                                                   kWidth,
                                                   kHeight,
                                                   kWidth,
                                                   kHeight,
                                                   kFormat);
                dst_buf = wrapbuffer_physicaladdr_t(reinterpret_cast<void *>(bad_pa),
                                                    kWidth,
                                                    kHeight,
                                                    kWidth,
                                                    kHeight,
                                                    kFormat);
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
        }

        int submit_ret = IM_STATUS_FAILED;
        int wait_ret = IM_STATUS_FAILED;
        int fence_fd = -1;

        if (!setup_ok) {
            submit_ret = IM_STATUS_FAILED;
            wait_ret = IM_STATUS_FAILED;
        } else if (opt.async_mode) {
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

        const uint64_t total = ++(*total_counter);
        if (write_mode) {
            ++(*write_counter);
        } else {
            ++(*read_counter);
        }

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
                      << " mode=" << (write_mode ? "write" : "read")
                      << " addr=0x" << std::hex << bad_pa << std::dec
                      << " submit_ret=" << submit_ret
                      << " submit_msg=\"" << imStrError((IM_STATUS)submit_ret) << "\""
                      << " wait_ret=" << wait_ret
                      << " wait_msg=\"" << imStrError((IM_STATUS)wait_ret) << "\""
                      << " read_ops=" << read_counter->load()
                      << " write_ops=" << write_counter->load()
                      << " submit_fail=" << submit_fail_counter->load()
                      << " wait_fail=" << wait_fail_counter->load()
                      << "\n";
        }

        if (bad_handle > 0) {
            releasebuffer_handle(bad_handle);
        }

        addr_idx = (addr_idx + 1) % addr_count;
        ++loop;
    }

    if (src_valid_handle > 0) {
        releasebuffer_handle(src_valid_handle);
    }
    if (dst_valid_handle > 0) {
        releasebuffer_handle(dst_valid_handle);
    }

    free(src_ptr);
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

    std::cout << "rga_fault: im2d stress for DMA read/write bus error simulation\n"
              << "rga info:\n"
              << querystring(RGA_VERSION) << "\n";

    std::cout << "threads=" << opt.threads
              << " loops=" << opt.loops
              << " import_bad_phy=" << (opt.import_bad_phy ? "true" : "false")
              << " async=" << (opt.async_mode ? "true" : "false")
              << " mode=" << fault_mode_to_string(opt.mode)
              << "\n";

    std::cout << "pattern: bad physical on "
              << (opt.mode == FaultMode::kRead ? "src(read)" :
                  (opt.mode == FaultMode::kWrite ? "dst(write)" : "src+dst(read/write alternating)"))
              << " -> imcopy(src,dst," << (opt.async_mode ? " async)+imsync" : " sync)")
              << "\n";

    const int core_mask = IM_SCHEDULER_RGA3_CORE0 | IM_SCHEDULER_RGA3_CORE1;
    const int cfg_ret = imconfig(IM_CONFIG_SCHEDULER_CORE, static_cast<uint64_t>(core_mask));
    if (cfg_ret != IM_STATUS_SUCCESS) {
        std::cerr << "warning: imconfig(IM_CONFIG_SCHEDULER_CORE) failed: "
                  << cfg_ret << " " << imStrError((IM_STATUS)cfg_ret) << "\n";
    }

    std::atomic<uint64_t> total_counter {0};
    std::atomic<uint64_t> read_counter {0};
    std::atomic<uint64_t> write_counter {0};
    std::atomic<uint64_t> submit_fail_counter {0};
    std::atomic<uint64_t> wait_fail_counter {0};

    std::vector<std::thread> threads;
    threads.reserve(static_cast<size_t>(opt.threads));

    for (int i = 0; i < opt.threads; ++i) {
        threads.emplace_back(worker,
                             i,
                             std::cref(opt),
                             &total_counter,
                             &read_counter,
                             &write_counter,
                             &submit_fail_counter,
                             &wait_fail_counter);
    }

    for (auto &t : threads) {
        t.join();
    }

    std::cout << "done: total=" << total_counter.load()
              << " read_ops=" << read_counter.load()
              << " write_ops=" << write_counter.load()
              << " submit_fail=" << submit_fail_counter.load()
              << " wait_fail=" << wait_fail_counter.load() << "\n";

    return 0;
}
