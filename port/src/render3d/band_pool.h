#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#ifdef __vita__
#include <psp2/kernel/cpu.h>       // SCE_KERNEL_CPU_MASK_SYSTEM
#include <psp2/kernel/processmgr.h>  // sceKernelGetProcessTimeWide
#include <psp2/kernel/threadmgr.h>  // sceKernelGetThreadId, affinity change
#endif

namespace sk {

// The clock every timing in this file reads. The device's
// std::chrono::steady_clock::now() takes newlib's RTC path and costs
// about 4.6 us a call; this pool reads it twice per job (entry and exit)
// and a frame runs a few hundred jobs, so the price sat inside the very
// windows being measured. The kernel's process time is one syscall
// returning microseconds: coarse enough for the millisecond reports,
// cheap enough to sample. Off the device the standard clock stands in.
#ifdef __vita__
class PoolClock {
public:
    using rep = int64_t;
    using period = std::micro;
    using duration = std::chrono::duration<rep, period>;
    using time_point = std::chrono::time_point<PoolClock, duration>;
    static time_point now() { return time_point(duration(sceKernelGetProcessTimeWide())); }
};
#else
using PoolClock = std::chrono::steady_clock;
#endif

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
    // reads 1 here and up to `threads` when every core helps. `tags` splits
    // the same totals by the tag each Run was called with, so one line can
    // say which call site cost what.
    struct TagTotals {
        const char* tag = nullptr;
        unsigned long long runs = 0;
        unsigned long long jobUs = 0;
        unsigned long long wallUs = 0;
    };
    static constexpr int kMaxTags = 8;

    struct Stats {
        unsigned long long runs = 0;
        unsigned long long jobUs = 0;
        unsigned long long wallUs = 0;
        int peak = 0;
        int threads = 0;
        unsigned hardware = 0;
        int tagCount = 0;
        TagTotals tags[kMaxTags] = {};
    };
    Stats TakeStats() {
        Stats s;
        s.runs = runs_.exchange(0);
        s.jobUs = jobUs_.exchange(0);
        s.wallUs = wallUs_.exchange(0);
        s.peak = peak_.exchange(0);
        s.threads = threadCount();
        s.hardware = std::thread::hardware_concurrency();
        for (int i = 0; i < tagCount_; ++i) s.tags[s.tagCount++] = tags_[i];
        tagCount_ = 0;
        return s;
    }

    // The most recent Run's own split, for the caller that ran it: `jobUs`
    // is every job's duration summed over the threads that ran them and
    // `wallUs` that Run's wall, so `jobUs / wallUs` is its average thread
    // count. TakeStats() does not touch it -- a caller can read it right
    // after its own Run and leave the windowed totals alone.
    struct LastRun {
        unsigned long long jobUs = 0;
        unsigned long long wallUs = 0;
        int jobs = 0;
    };
    LastRun lastRun() const {
        return {lastJobUs_.load(std::memory_order_relaxed),
                lastWallUs_.load(std::memory_order_relaxed),
                lastJobs_.load(std::memory_order_relaxed)};
    }

    // `tag` names the call site for the windowed totals; pass a string
    // literal (it is kept as a pointer and merged by content).
    void Run(int count, const std::function<void(int)>& job, const char* tag = nullptr) {
        if (count <= 0) return;
        const auto runStart = PoolClock::now();
        const auto jobUsBefore = jobUs_.load(std::memory_order_relaxed);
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
        const auto wallUs = static_cast<unsigned long long>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                PoolClock::now() - runStart).count());
        const auto jobUs = jobUs_.load(std::memory_order_relaxed) - jobUsBefore;
        wallUs_.fetch_add(wallUs);
        runs_.fetch_add(1);
        // Both views of this Run land here, under the lock this tail already
        // holds: the caller's own (lastRun) and the tag's slice of the
        // windowed totals.
        lastJobUs_.store(jobUs, std::memory_order_relaxed);
        lastWallUs_.store(wallUs, std::memory_order_relaxed);
        lastJobs_.store(count, std::memory_order_relaxed);
        if (tag) {
            TagTotals* slot = nullptr;
            for (int i = 0; i < tagCount_; ++i) {
                if (std::strcmp(tags_[i].tag, tag) == 0) { slot = &tags_[i]; break; }
            }
            if (!slot && tagCount_ < kMaxTags) {
                slot = &tags_[tagCount_++];
                // Fresh slot: TakeStats() only resets the count, so the
                // counters start here rather than carrying the last window.
                slot->tag = tag;
                slot->runs = 0;
                slot->jobUs = 0;
                slot->wallUs = 0;
            }
            if (slot) {
                ++slot->runs;
                slot->jobUs += jobUs;
                slot->wallUs += wallUs;
            }
        }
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
            const auto jobStart = PoolClock::now();
            (*job_)(i);
            jobUs_.fetch_add(static_cast<unsigned long long>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    PoolClock::now() - jobStart).count()));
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
    // The last Run's own split, and the per-tag slice of the windowed
    // totals (both written under mutex_ in Run's tail).
    std::atomic<unsigned long long> lastJobUs_{0}, lastWallUs_{0};
    std::atomic<int> lastJobs_{0};
    TagTotals tags_[kMaxTags] = {};
    int tagCount_ = 0;
};

}  // namespace sk
