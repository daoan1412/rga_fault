#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <ctime>
#include <deque>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "im2d.hpp"

namespace {

constexpr size_t kPageSize = 4096;
constexpr int kWidth = 1920;
constexpr int kHeight = 1080;
constexpr int kFormat = RK_FORMAT_RGBA_8888;
constexpr size_t kBytes = static_cast<size_t>(kWidth) * static_cast<size_t>(kHeight) * 4u;
constexpr size_t kQueueCap = 8192;

std::atomic<bool> g_running {true};

struct Metrics {
    std::atomic<uint64_t> submit_ok {0};
    std::atomic<uint64_t> submit_fail {0};
    std::atomic<uint64_t> cleanup_done {0};
    std::atomic<uint64_t> fence_wait_ok {0};
    std::atomic<uint64_t> fence_wait_fail {0};
    std::atomic<uint64_t> queue_drop {0};
};

struct JobForCleanup {
    uint64_t id = 0;
    void *src_ptr = nullptr;
    void *dst_ptr = nullptr;
    rga_buffer_handle_t src_handle = 0;
    rga_buffer_handle_t dst_handle = 0;
};

struct JobForFence {
    uint64_t id = 0;
    int fence_fd = -1;
};

template <typename T>
class BoundedQueue {
public:
    explicit BoundedQueue(size_t cap) : cap_(cap) {}

    bool push(T item) {
        std::lock_guard<std::mutex> lock(mu_);
        if (q_.size() >= cap_) {
            return false;
        }
        q_.push_back(std::move(item));
        cv_.notify_one();
        return true;
    }

    bool pop(T *out) {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait_for(lock, std::chrono::milliseconds(50), [this] {
            return !q_.empty() || !g_running.load();
        });
        if (q_.empty()) {
            return false;
        }
        *out = std::move(q_.front());
        q_.pop_front();
        return true;
    }

    void notify_all() {
        cv_.notify_all();
    }

private:
    const size_t cap_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<T> q_;
};

bool alloc_aligned(size_t size, void **ptr_out, uint8_t pattern) {
    if (posix_memalign(ptr_out, kPageSize, size) != 0) {
        return false;
    }
    memset(*ptr_out, pattern, size);
    return true;
}

void release_job_resources(JobForCleanup *job) {
    if (job->src_handle > 0) {
        releasebuffer_handle(job->src_handle);
        job->src_handle = 0;
    }
    if (job->dst_handle > 0) {
        releasebuffer_handle(job->dst_handle);
        job->dst_handle = 0;
    }
    free(job->src_ptr);
    free(job->dst_ptr);
    job->src_ptr = nullptr;
    job->dst_ptr = nullptr;
}

std::string now_string() {
    std::time_t now = std::time(nullptr);
    std::tm tm_now {};
    localtime_r(&now, &tm_now);

    std::ostringstream oss;
    oss << std::put_time(&tm_now, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

void on_signal(int) {
    g_running.store(false);
}

void submit_worker(int thread_id,
                   BoundedQueue<JobForCleanup> *cleanup_q,
                   BoundedQueue<JobForFence> *fence_q,
                   Metrics *metrics) {
    imconfig(IM_CONFIG_SCHEDULER_CORE, IM_SCHEDULER_RGA3_CORE0 | IM_SCHEDULER_RGA3_CORE1);

    std::minstd_rand rng(static_cast<unsigned int>(thread_id + 1234));
    std::uniform_int_distribution<int> small_delay_us(0, 300);

    while (g_running.load()) {
        void *src_ptr = nullptr;
        void *dst_ptr = nullptr;
        if (!alloc_aligned(kBytes, &src_ptr, static_cast<uint8_t>(0x10 + (thread_id & 0x3f))) ||
            !alloc_aligned(kBytes, &dst_ptr, static_cast<uint8_t>(0x80 + (thread_id & 0x3f)))) {
            metrics->submit_fail++;
            free(src_ptr);
            free(dst_ptr);
            continue;
        }

        rga_buffer_handle_t src_handle = importbuffer_virtualaddr(src_ptr, static_cast<int>(kBytes));
        rga_buffer_handle_t dst_handle = importbuffer_virtualaddr(dst_ptr, static_cast<int>(kBytes));
        if (src_handle <= 0 || dst_handle <= 0) {
            if (src_handle > 0) {
                releasebuffer_handle(src_handle);
            }
            if (dst_handle > 0) {
                releasebuffer_handle(dst_handle);
            }
            free(src_ptr);
            free(dst_ptr);
            metrics->submit_fail++;
            continue;
        }

        rga_buffer_t src_buf = wrapbuffer_handle(src_handle, kWidth, kHeight, kFormat);
        rga_buffer_t dst_buf = wrapbuffer_handle(dst_handle, kWidth, kHeight, kFormat);

        int release_fence_fd = -1;
        IM_STATUS ret = imcopy(src_buf, dst_buf, 0, &release_fence_fd);
        if (ret != IM_STATUS_SUCCESS) {
            releasebuffer_handle(src_handle);
            releasebuffer_handle(dst_handle);
            free(src_ptr);
            free(dst_ptr);
            metrics->submit_fail++;
            continue;
        }

        const uint64_t id = ++metrics->submit_ok;
        JobForCleanup job_cleanup;
        job_cleanup.id = id;
        job_cleanup.src_ptr = src_ptr;
        job_cleanup.dst_ptr = dst_ptr;
        job_cleanup.src_handle = src_handle;
        job_cleanup.dst_handle = dst_handle;

        JobForFence job_fence;
        job_fence.id = id;
        job_fence.fence_fd = release_fence_fd;

        if ((id % 3) == 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(small_delay_us(rng)));
        }

        bool fence_pushed = fence_q->push(std::move(job_fence));
        if (!fence_pushed) {
            if (release_fence_fd > 0) {
                close(release_fence_fd);
            }
            release_job_resources(&job_cleanup);
            metrics->queue_drop++;
            continue;
        }

        bool cleanup_pushed = cleanup_q->push(std::move(job_cleanup));
        if (!cleanup_pushed) {
            release_job_resources(&job_cleanup);
            metrics->queue_drop++;
            continue;
        }

        if ((id % 1000) == 0) {
            std::cout << "ts=\"" << now_string() << "\""
                      << " submit_ok=" << id
                      << " submit_fail=" << metrics->submit_fail.load()
                      << " cleanup_done=" << metrics->cleanup_done.load()
                      << " fence_ok=" << metrics->fence_wait_ok.load()
                      << " fence_fail=" << metrics->fence_wait_fail.load()
                      << " queue_drop=" << metrics->queue_drop.load()
                      << "\n";
        }
    }
}

void cleanup_worker(int thread_id, BoundedQueue<JobForCleanup> *cleanup_q, Metrics *metrics) {
    std::minstd_rand rng(static_cast<unsigned int>(thread_id + 9000));
    std::uniform_int_distribution<int> delay_us(0, 200);

    while (g_running.load()) {
        JobForCleanup job;
        if (!cleanup_q->pop(&job)) {
            continue;
        }

        if ((job.id & 1ULL) == 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(delay_us(rng)));
        }

        /*
         * Intentional race:
         * release handle + free memory from a different thread before fence wait.
         */
        release_job_resources(&job);
        ++metrics->cleanup_done;
    }
}

void fence_worker(int thread_id, BoundedQueue<JobForFence> *fence_q, Metrics *metrics) {
    std::minstd_rand rng(static_cast<unsigned int>(thread_id + 5000));
    std::uniform_int_distribution<int> wait_us(50, 4000);
    std::uniform_int_distribution<int> wait_policy(0, 9);

    while (g_running.load()) {
        JobForFence job;
        if (!fence_q->pop(&job)) {
            continue;
        }

        if (job.fence_fd <= 0) {
            ++metrics->fence_wait_fail;
            continue;
        }

        std::this_thread::sleep_for(std::chrono::microseconds(wait_us(rng)));

        if (wait_policy(rng) <= 6) {
            IM_STATUS ret = imsync(job.fence_fd);
            if (ret == IM_STATUS_SUCCESS) {
                ++metrics->fence_wait_ok;
            } else {
                ++metrics->fence_wait_fail;
            }
        } else {
            close(job.fence_fd);
            ++metrics->fence_wait_fail;
        }
    }
}

}  // namespace

int main() {
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    const unsigned int hw_threads = std::thread::hardware_concurrency();
    const int submit_threads = (hw_threads == 0) ? 4 : std::max(2, static_cast<int>(hw_threads / 2));
    const int cleanup_threads = std::max(2, submit_threads / 2);
    const int fence_threads = 1;

    std::cout << "rga_fault: async importbuffer race test\n";
    std::cout << "submit_threads=" << submit_threads
              << " cleanup_threads=" << cleanup_threads
              << " fence_threads=" << fence_threads
              << " size=" << kWidth << "x" << kHeight
              << " format=RK_FORMAT_RGBA_8888\n";

    BoundedQueue<JobForCleanup> cleanup_q(kQueueCap);
    BoundedQueue<JobForFence> fence_q(kQueueCap);
    Metrics metrics;

    std::vector<std::thread> threads;
    threads.reserve(static_cast<size_t>(submit_threads + cleanup_threads + fence_threads));

    for (int i = 0; i < submit_threads; ++i) {
        threads.emplace_back(submit_worker, i, &cleanup_q, &fence_q, &metrics);
    }
    for (int i = 0; i < cleanup_threads; ++i) {
        threads.emplace_back(cleanup_worker, i, &cleanup_q, &metrics);
    }
    for (int i = 0; i < fence_threads; ++i) {
        threads.emplace_back(fence_worker, i, &fence_q, &metrics);
    }

    while (g_running.load()) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    cleanup_q.notify_all();
    fence_q.notify_all();

    for (auto &t : threads) {
        if (t.joinable()) {
            t.join();
        }
    }

    std::cout << "stopped:"
              << " submit_ok=" << metrics.submit_ok.load()
              << " submit_fail=" << metrics.submit_fail.load()
              << " cleanup_done=" << metrics.cleanup_done.load()
              << " fence_ok=" << metrics.fence_wait_ok.load()
              << " fence_fail=" << metrics.fence_wait_fail.load()
              << " queue_drop=" << metrics.queue_drop.load()
              << "\n";

    return 0;
}
