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

extern "C" {
#include "RgaApi.h"
}

namespace {

constexpr size_t kPageSize = 4096;
constexpr int kWidth = 1920;
constexpr int kHeight = 1080;
constexpr int kFormat = RK_FORMAT_RGBA_8888;
constexpr uint64_t kFaultAddrs[] = {
    0x1000ULL,
    0x10000ULL,
    0x40000000ULL,
};

struct Config {
    uint64_t phys_addr = 0;
    bool read_mode = true;
};

bool alloc_aligned(size_t size, void **ptr_out) {
    if (posix_memalign(ptr_out, kPageSize, size) != 0) {
        return false;
    }
    memset(*ptr_out, 0x5A, size);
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

int run_once(const Config &cfg, void *src_ptr, void *dst_ptr) {
    rga_info_t src {};
    rga_info_t dst {};

    rga_set_rect(&src.rect, 0, 0, kWidth, kHeight, kWidth, kHeight, kFormat);
    rga_set_rect(&dst.rect, 0, 0, kWidth, kHeight, kWidth, kHeight, kFormat);

    src.sync_mode = RGA_BLIT_ASYNC;
    dst.sync_mode = RGA_BLIT_ASYNC;

    if (cfg.read_mode) {
        src.phyAddr = reinterpret_cast<void *>(cfg.phys_addr);
        src.mmuFlag = 0;
        dst.virAddr = dst_ptr;
        dst.mmuFlag = 1;
    } else {
        src.virAddr = src_ptr;
        src.mmuFlag = 1;
        dst.phyAddr = reinterpret_cast<void *>(cfg.phys_addr);
        dst.mmuFlag = 0;
    }

    return c_RkRgaBlit(&src, &dst, nullptr);
}

void worker(int thread_id, std::atomic<uint64_t> *counter) {
    const size_t bytes = static_cast<size_t>(kWidth) * static_cast<size_t>(kHeight) * 4u;

    void *src_ptr = nullptr;
    void *dst_ptr = nullptr;
    if (!alloc_aligned(bytes, &src_ptr) || !alloc_aligned(bytes, &dst_ptr)) {
        std::cerr << "thread=" << thread_id << " alloc failed\n";
        free(src_ptr);
        free(dst_ptr);
        return;
    }

    size_t idx = static_cast<size_t>(thread_id) % (sizeof(kFaultAddrs) / sizeof(kFaultAddrs[0]));
    bool read_mode = (thread_id % 2 == 0);

    while (true) {
        Config cfg;
        cfg.phys_addr = kFaultAddrs[idx];
        cfg.read_mode = read_mode;

        const int ret = run_once(cfg, src_ptr, dst_ptr);
        const uint64_t total = ++(*counter);

        if ((total % 1000) == 0) {
            std::cout << "ts=\"" << now_string() << "\""
                      << " total=" << total
                      << " thread=" << thread_id
                      << " mode=" << (cfg.read_mode ? "read" : "write")
                      << " addr=0x" << std::hex << cfg.phys_addr << std::dec
                      << " ret=" << ret << "\n";
        }

        idx = (idx + 1) % (sizeof(kFaultAddrs) / sizeof(kFaultAddrs[0]));
        read_mode = !read_mode;
    }
}

}  // namespace

int main() {
    const unsigned int hw_threads = std::thread::hardware_concurrency();
    const int thread_count = (hw_threads == 0) ? 8 : static_cast<int>(hw_threads);

    std::cout << "rga_fault: start stress with " << thread_count << " threads\n";
    std::cout << "pattern: raw_mix_one style bad phyAddr read/write async blit\n";

    std::atomic<uint64_t> counter {0};
    std::vector<std::thread> threads;
    threads.reserve(static_cast<size_t>(thread_count));

    for (int i = 0; i < thread_count; ++i) {
        threads.emplace_back(worker, i, &counter);
    }

    for (auto &t : threads) {
        t.join();
    }

    return 0;
}
