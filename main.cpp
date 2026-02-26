#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "im2d.hpp"

namespace {

constexpr size_t kPageSize = 4096;
constexpr int kDefaultWidth = 1920;
constexpr int kDefaultHeight = 1080;
constexpr int kDefaultIterations = 5000;
constexpr int kDefaultProgressInterval = 500;
constexpr int kFormat = RK_FORMAT_RGBA_8888;
constexpr int kBytesPerPixel = 4;

std::mutex g_log_mutex;

void log_line(const std::string &msg) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    std::cout << msg << std::endl;
}

struct Options {
    int width = kDefaultWidth;
    int height = kDefaultHeight;
    int iterations = kDefaultIterations;
    int threads = 0;
    int progress_interval = kDefaultProgressInterval;
    bool use_import_virtualaddr = true;
};

struct WorkerResult {
    bool ok = true;
    int fail_iter = -1;
    std::string message;
};

class AlignedBuffer {
public:
    AlignedBuffer() = default;
    ~AlignedBuffer() {
        reset();
    }

    bool allocate(size_t bytes) {
        reset();
        if (bytes == 0) {
            return false;
        }
        if (posix_memalign(&ptr_, kPageSize, bytes) != 0) {
            ptr_ = nullptr;
            size_ = 0;
            return false;
        }
        size_ = bytes;
        std::memset(ptr_, 0, size_);
        return true;
    }

    void reset() {
        if (ptr_ != nullptr) {
            std::free(ptr_);
            ptr_ = nullptr;
            size_ = 0;
        }
    }

    void *data() const {
        return ptr_;
    }

    size_t size() const {
        return size_;
    }

private:
    void *ptr_ = nullptr;
    size_t size_ = 0;
};

void print_usage(const char *bin) {
    std::cout
        << "Usage: " << bin << " [options]\n"
        << "Options:\n"
        << "  --threads N          Number of worker threads (default: hw threads)\n"
        << "  --iters N            Iterations per thread (default: " << kDefaultIterations << ")\n"
        << "  --width N            Frame width (default: " << kDefaultWidth << ")\n"
        << "  --height N           Frame height (default: " << kDefaultHeight << ")\n"
        << "  --progress N         Print progress every N iterations (default: " << kDefaultProgressInterval << ")\n"
        << "  --direct-wrap        Use wrapbuffer_virtualaddr() directly (skip importbuffer_virtualaddr)\n"
        << "  --help               Show this help\n";
}

bool parse_positive_int(const std::string &s, int &out) {
    if (s.empty()) {
        return false;
    }
    char *end = nullptr;
    long v = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str() || *end != '\0') {
        return false;
    }
    if (v <= 0 || v > std::numeric_limits<int>::max()) {
        return false;
    }
    out = static_cast<int>(v);
    return true;
}

bool parse_args(int argc, char **argv, Options &opt) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help") {
            print_usage(argv[0]);
            return false;
        }
        if (arg == "--direct-wrap") {
            opt.use_import_virtualaddr = false;
            continue;
        }
        if (i + 1 >= argc) {
            std::cerr << "Missing value for: " << arg << "\n";
            return false;
        }
        int parsed = 0;
        if (!parse_positive_int(argv[i + 1], parsed)) {
            std::cerr << "Invalid integer for " << arg << ": " << argv[i + 1] << "\n";
            return false;
        }
        if (arg == "--threads") {
            opt.threads = parsed;
        } else if (arg == "--iters") {
            opt.iterations = parsed;
        } else if (arg == "--width") {
            opt.width = parsed;
        } else if (arg == "--height") {
            opt.height = parsed;
        } else if (arg == "--progress") {
            opt.progress_interval = parsed;
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            return false;
        }
        ++i;
    }
    return true;
}

IM_STATUS configure_rga_for_current_thread() {
    return imconfig(
        IM_CONFIG_SCHEDULER_CORE,
        IM_SCHEDULER_RGA3_CORE0 | IM_SCHEDULER_RGA3_CORE1
    );
}

void fill_src_pattern(AlignedBuffer &src, int tid, int iter) {
    uint8_t *p = static_cast<uint8_t *>(src.data());
    for (size_t i = 0; i < src.size(); ++i) {
        p[i] = static_cast<uint8_t>((i + (tid * 17) + (iter * 31)) & 0xFF);
    }
}

void worker_fn(int tid,
               const Options &opt,
               std::atomic<bool> &stop_flag,
               std::atomic<int> &failed_threads,
               WorkerResult &result) {
    const size_t bytes = static_cast<size_t>(opt.width) * static_cast<size_t>(opt.height) * kBytesPerPixel;
    if (bytes > static_cast<size_t>(std::numeric_limits<int>::max())) {
        result.ok = false;
        result.message = "buffer size is too large for importbuffer_virtualaddr(int size)";
        ++failed_threads;
        stop_flag.store(true, std::memory_order_relaxed);
        return;
    }

    AlignedBuffer src;
    AlignedBuffer dst;
    if (!src.allocate(bytes) || !dst.allocate(bytes)) {
        result.ok = false;
        result.message = "posix_memalign failed";
        ++failed_threads;
        stop_flag.store(true, std::memory_order_relaxed);
        return;
    }

    std::ostringstream intro;
    intro << "[thread " << tid << "] src_va=0x" << std::hex
          << reinterpret_cast<uintptr_t>(src.data())
          << " dst_va=0x" << reinterpret_cast<uintptr_t>(dst.data())
          << std::dec
          << " src_above_4g=" << (reinterpret_cast<uintptr_t>(src.data()) > 0xFFFFFFFFULL ? "yes" : "no")
          << " dst_above_4g=" << (reinterpret_cast<uintptr_t>(dst.data()) > 0xFFFFFFFFULL ? "yes" : "no");
    log_line(intro.str());

    IM_STATUS cfg = configure_rga_for_current_thread();
    if (cfg != IM_STATUS_SUCCESS && cfg != IM_STATUS_NOERROR) {
        result.ok = false;
        result.message = std::string("imconfig failed: ") + imStrError(cfg);
        ++failed_threads;
        stop_flag.store(true, std::memory_order_relaxed);
        return;
    }
    {
        std::ostringstream oss;
        oss << "[thread " << tid << "] imconfig ok status=" << static_cast<int>(cfg)
            << " (" << imStrError(cfg) << ")";
        log_line(oss.str());
    }

    rga_buffer_handle_t src_handle = 0;
    rga_buffer_handle_t dst_handle = 0;
    rga_buffer_t src_buf {};
    rga_buffer_t dst_buf {};

    if (opt.use_import_virtualaddr) {
        src_handle = importbuffer_virtualaddr(src.data(), static_cast<int>(bytes));
        dst_handle = importbuffer_virtualaddr(dst.data(), static_cast<int>(bytes));
        if (src_handle == 0 || dst_handle == 0) {
            if (src_handle != 0) {
                releasebuffer_handle(src_handle);
            }
            if (dst_handle != 0) {
                releasebuffer_handle(dst_handle);
            }
            result.ok = false;
            result.message = "importbuffer_virtualaddr failed";
            ++failed_threads;
            stop_flag.store(true, std::memory_order_relaxed);
            return;
        }
        src_buf = wrapbuffer_handle(src_handle, opt.width, opt.height, kFormat);
        dst_buf = wrapbuffer_handle(dst_handle, opt.width, opt.height, kFormat);
    } else {
        src_buf = wrapbuffer_virtualaddr(src.data(), opt.width, opt.height, kFormat);
        dst_buf = wrapbuffer_virtualaddr(dst.data(), opt.width, opt.height, kFormat);
    }

    for (int iter = 1; iter <= opt.iterations; ++iter) {
        if (stop_flag.load(std::memory_order_relaxed)) {
            break;
        }

        fill_src_pattern(src, tid, iter);
        std::memset(dst.data(), 0, dst.size());

        cfg = configure_rga_for_current_thread();
        if (cfg != IM_STATUS_SUCCESS && cfg != IM_STATUS_NOERROR) {
            result.ok = false;
            result.fail_iter = iter;
            result.message = std::string("imconfig failed in-loop: ") + imStrError(cfg);
            ++failed_threads;
            stop_flag.store(true, std::memory_order_relaxed);
            break;
        }

        IM_STATUS ret = imcopy(src_buf, dst_buf, 1);
        if (ret != IM_STATUS_SUCCESS && ret != IM_STATUS_NOERROR) {
            result.ok = false;
            result.fail_iter = iter;
            result.message = std::string("imcopy failed: ") + imStrError(ret);
            ++failed_threads;
            stop_flag.store(true, std::memory_order_relaxed);
            break;
        }

        if (std::memcmp(src.data(), dst.data(), bytes) != 0) {
            result.ok = false;
            result.fail_iter = iter;
            result.message = "dst content mismatch after imcopy";
            ++failed_threads;
            stop_flag.store(true, std::memory_order_relaxed);
            break;
        }

        if ((iter % opt.progress_interval) == 0) {
            std::ostringstream oss;
            oss << "[thread " << tid << "] ok iter=" << iter;
            log_line(oss.str());
        }
    }

    if (opt.use_import_virtualaddr) {
        if (src_handle != 0) {
            releasebuffer_handle(src_handle);
        }
        if (dst_handle != 0) {
            releasebuffer_handle(dst_handle);
        }
    }
}

} // namespace

int main(int argc, char **argv) {
    Options opt;
    if (!parse_args(argc, argv, opt)) {
        return 1;
    }

    if (opt.threads <= 0) {
        const unsigned int hw = std::thread::hardware_concurrency();
        opt.threads = (hw == 0) ? 4 : static_cast<int>(hw);
    }

    std::cout << "rga_fault start"
              << " threads=" << opt.threads
              << " width=" << opt.width
              << " height=" << opt.height
              << " iterations=" << opt.iterations
              << " mode=" << (opt.use_import_virtualaddr ? "importbuffer_virtualaddr" : "wrapbuffer_virtualaddr")
              << "\n";
    std::cout << "scheduler core mask: IM_SCHEDULER_RGA3_CORE0 | IM_SCHEDULER_RGA3_CORE1\n";

    std::atomic<bool> stop_flag {false};
    std::atomic<int> failed_threads {0};
    std::vector<WorkerResult> results(static_cast<size_t>(opt.threads));
    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(opt.threads));

    for (int i = 0; i < opt.threads; ++i) {
        workers.emplace_back(worker_fn, i, std::cref(opt), std::ref(stop_flag), std::ref(failed_threads), std::ref(results[static_cast<size_t>(i)]));
    }

    for (auto &t : workers) {
        t.join();
    }

    bool all_ok = (failed_threads.load(std::memory_order_relaxed) == 0);
    for (int i = 0; i < opt.threads; ++i) {
        const WorkerResult &r = results[static_cast<size_t>(i)];
        if (!r.ok) {
            std::cerr << "[thread " << i << "] FAILED"
                      << " iter=" << r.fail_iter
                      << " reason=" << r.message << "\n";
        }
    }

    if (all_ok) {
        std::cout << "RESULT: PASS (no RGA error detected)\n";
        return 0;
    }

    std::cerr << "RESULT: FAIL (RGA error detected)\n";
    return 2;
}
