#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#ifdef __vita__
#include <psp2/kernel/cpu.h>       // SCE_KERNEL_CPU_MASK_SYSTEM
#include <psp2/kernel/threadmgr.h>  // sceKernelGetThreadId, affinity change
#endif

namespace sk {

// M119: a fixed set of worker threads that run one job over `count` indices
// -- the renderer's horizontal bands at a higher Resolution. The calling
// thread works too, and Run returns once every index is done.
//
// Indices are handed out one at a time from a shared counter, so a band full
// of wall and creature does not hold up the frame while the threads that
// drew sky sit idle.
class BandPool {
public:
    static constexpr int kMaxSharedThreads = 16;

    explicit BandPool(int workers) {
        for (int i = 0; i < workers; ++i) {
            // The first worker asks for the Vita's system-reserved fourth
            // core; see WorkerLoop for why a failure is harmless.
            const bool tryFourthCore = (i == 0);
            threads_.emplace_back([this, tryFourthCore] { WorkerLoop(tryFourthCore); });
        }
    }
    ~BandPool() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        for (std::thread& t : threads_) t.join();
    }
    BandPool(const BandPool&) = delete;
    BandPool& operator=(const BandPool&) = delete;

    int threadCount() const { return static_cast<int>(threads_.size()) + 1; }

    // What the pool actually did since the last call: `wallUs` is the sum of
    // Run durations, `jobUs` the sum of every job's own duration, and `peak`
    // the most jobs that ever ran at once. `jobUs / wallUs` is the average
    // concurrency, so a pool that only ever drains on the calling thread
    // reads 1 here and up to `threads` when every core helps.
    struct Stats {
        unsigned long long runs = 0;
        unsigned long long jobUs = 0;
        unsigned long long wallUs = 0;
        int peak = 0;
        int threads = 0;
        unsigned hardware = 0;
    };
    Stats TakeStats() {
        Stats s;
        s.runs = runs_.exchange(0);
        s.jobUs = jobUs_.exchange(0);
        s.wallUs = wallUs_.exchange(0);
        s.peak = peak_.exchange(0);
        s.threads = threadCount();
        s.hardware = std::thread::hardware_concurrency();
        return s;
    }

    void Run(int count, const std::function<void(int)>& job) {
        if (count <= 0) return;
        const auto runStart = std::chrono::steady_clock::now();
        {
            // The job and counters are only ever written while no worker is
            // inside Drain -- a straggler from the last Run must be out
            // before they change under it.
            std::unique_lock<std::mutex> lock(mutex_);
            done_.wait(lock, [this] { return active_ == 0; });
            job_ = &job;
            count_ = count;
            next_.store(0);
            remaining_ = count;
            ++generation_;
        }
        wake_.notify_all();
        Drain();
        std::unique_lock<std::mutex> lock(mutex_);
        done_.wait(lock, [this] { return remaining_ == 0 && active_ == 0; });
        wallUs_.fetch_add(static_cast<unsigned long long>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - runStart).count()));
        runs_.fetch_add(1);
    }

    // One pool for the process, sized to the machine, created on first use
    // and deliberately never destroyed: its threads are parked on a
    // condition variable, and the OS reclaims them at exit without the
    // static-destruction-order questions a destructor would raise.
    static BandPool& Shared() {
        static BandPool* pool = new BandPool(DefaultWorkers());
        return *pool;
    }

private:
    static int DefaultWorkers() {
        const unsigned hw = std::thread::hardware_concurrency();
        const int n = hw == 0 ? 4 : static_cast<int>(hw);
        // Parenthesized: windows.h defines min/max as macros, and main.cpp
        // includes it before this header.
        return (std::max)(0, (std::min)(n, kMaxSharedThreads) - 1);
    }

    void Drain() {
        for (;;) {
            const int i = next_.fetch_add(1);
            if (i >= count_) return;
            const int running = ++concurrent_;
            int seen = peak_.load();
            while (running > seen && !peak_.compare_exchange_weak(seen, running)) {}
            const auto jobStart = std::chrono::steady_clock::now();
            (*job_)(i);
            jobUs_.fetch_add(static_cast<unsigned long long>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - jobStart).count()));
            --concurrent_;
            std::lock_guard<std::mutex> lock(mutex_);
            if (--remaining_ == 0) done_.notify_all();
        }
    }

    void WorkerLoop(bool tryFourthCore) {
#ifdef __vita__
        // CapUnlocker (when installed under *KERNEL) lifts the ban on the
        // system-reserved fourth core; without the plugin this call fails
        // with an illegal-affinity error and the thread stays on the user
        // cores, so a machine without it behaves exactly as before.
        if (tryFourthCore) {
            sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(),
                                                 SCE_KERNEL_CPU_MASK_SYSTEM);
        }
#endif
        unsigned long long seen = 0;
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [&] { return stop_ || generation_ != seen; });
                if (stop_) return;
                seen = generation_;
                ++active_;
            }
            Drain();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (--active_ == 0) done_.notify_all();
            }
        }
    }

    std::vector<std::thread> threads_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable done_;
    const std::function<void(int)>* job_ = nullptr;
    int count_ = 0;
    std::atomic<int> next_{0};
    int remaining_ = 0;
    int active_ = 0;  // workers inside Drain
    unsigned long long generation_ = 0;
    bool stop_ = false;
    std::atomic<unsigned long long> runs_{0}, jobUs_{0}, wallUs_{0};
    std::atomic<int> peak_{0}, concurrent_{0};
};

}  // namespace sk
