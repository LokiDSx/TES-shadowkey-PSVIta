#include "platform/sdl/render_report.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#if defined(SK_VITA_GXM_PROBE_CULL) || defined(SK_VITA_GXM_COMBINED_RENDER)
#include <atomic>
#include <numeric>
#include <psp2/display.h>
#include <psp2/gxm.h>
#endif

namespace sk {
namespace {
// One path ladder for every build: the A/B variants keep the files they
// always wrote, the shipping variants fall through to the same files the
// old synchronous writer used.
constexpr const char* kReportPath =
#if defined(SK_VITA_GXM_WORKER_GAMEPLAY_AB)
    "ux0:/data/shadowkey/shadowkey_gxm_worker_gameplay.log";
#elif defined(SK_VITA_GXM_WORKER_STATE_AB)
    "ux0:/data/shadowkey/shadowkey_gxm_worker_state.log";
#elif defined(SK_VITA_GXM_OPTIMIZED)
    "ux0:/data/shadowkey/shadowkey_gxm_optimized.log";
#elif defined(SK_VITA_GXM_COMBINED_RENDER)
    "ux0:/data/shadowkey/shadowkey_gxm_combined_render.log";
#elif defined(SK_VITA_GXM_DRAW_ISOLATION)
    "ux0:/data/shadowkey/shadowkey_gxm_hd_gpu_draw_isolation.log";
#elif defined(SK_VITA_GXM_PROBE_CULL)
    "ux0:/data/shadowkey/shadowkey_gxm_hd_probe_cull.log";
#elif defined(SK_VITA_GXM_OPAQUE_MODELS)
    "ux0:/data/shadowkey/shadowkey_gxm_hd_opaque.log";
#elif defined(SK_VITA_GXM_DIRECT_NO_FULLSCREEN_CLEAR)
    "ux0:/data/shadowkey/shadowkey_gxm_hd_direct_noclear.log";
#elif defined(SK_VITA_GXM_DIRECT) && defined(SK_VITA_GXM_COMBINED_LUT)
    "ux0:/data/shadowkey/shadowkey_gxm_hd_direct_lut.log";
#elif defined(SK_VITA_GXM_COMBINED_LUT)
    "ux0:/data/shadowkey/shadowkey_gxm_hd_fast_lut.log";
#elif defined(SK_VITA_GXM_DIRECT)
    "ux0:/data/shadowkey/shadowkey_gxm_hd_direct.log";
#elif defined(SK_VITA_GXM_HD) && defined(SK_VITA_GXM_FAST)
    "ux0:/data/shadowkey/shadowkey_gxm_hd_fast.log";
#elif defined(SK_VITA_GXM_FAST)
    "ux0:/data/shadowkey/shadowkey_gxm_fast.log";
#elif defined(SK_VITA_GXM_HD)
    "ux0:/data/shadowkey/shadowkey_gxm_hd.log";
#elif defined(SK_VITA_GXM)
    "ux0:/data/shadowkey/shadowkey_gxm.log";
#else
    "ux0:/data/shadowkey/shadowkey_cull.log";
#endif
    ;
constexpr unsigned kWake = 1;
constexpr unsigned kStop = 2;
constexpr size_t kBatchSize = 64 * 1024;
struct ReportBatch {
    std::array<char, kBatchSize> bytes;
    size_t used = 0;
    unsigned dropped = 0;
};
ReportBatch batches[2]{};
unsigned activeBatch = 0;
SceUID reportMutex = -1, reportEvent = -1, reportThread = -1;

void PersistBatch(ReportBatch& batch) {
    if (!batch.used && !batch.dropped) return;
    if (batch.dropped) {
        const int marker = std::snprintf(batch.bytes.data() + batch.used, kBatchSize - batch.used,
            "Render report queue dropped %u records\n", batch.dropped);
        batch.used += static_cast<size_t>(marker);
    }
    const int flags = SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND;
    int fd = sceIoOpen(kReportPath, flags, 0666);
    if (fd < 0) {
        sceIoMkdir("ux0:/data", 0777);
        sceIoMkdir("ux0:/data/shadowkey", 0777);
        fd = sceIoOpen(kReportPath, flags, 0666);
    }
    if (fd < 0) {
        std::fprintf(stderr, "Render report batch open failed: %#x\n", unsigned(fd));
    } else {
        size_t written = 0;
        while (written < batch.used) {
            const int n = sceIoWrite(fd, batch.bytes.data() + written, batch.used - written);
            if (n <= 0) break;
            written += static_cast<size_t>(n);
        }
        const int sync = sceIoSyncByFd(fd, 0);
        const int close = sceIoClose(fd);
        if (written != batch.used || sync < 0 || close < 0)
            std::fprintf(stderr, "Render report batch failed: %u/%u, sync %d, close %d\n",
                unsigned(written), unsigned(batch.used), sync, close);
    }
    batch.used = 0;
    batch.dropped = 0;
}

int ReportWorker(SceSize, void*) {
    for (;;) {
        SceUInt32 events = 0;
        SceUInt32 timeout = 500000;
        sceKernelWaitEventFlag(reportEvent, kWake | kStop,
            SCE_EVENT_WAITOR | SCE_EVENT_WAITCLEAR_PAT, &events, &timeout);
        sceKernelLockMutex(reportMutex, 1, nullptr);
        ReportBatch& pending = batches[activeBatch];
        activeBatch ^= 1;
        sceKernelUnlockMutex(reportMutex, 1);
        PersistBatch(pending);
        if (events & kStop) return 0;
    }
}

void StopReportWorker() {
    if (reportThread >= 0) {
        sceKernelSetEventFlag(reportEvent, kStop);
        sceKernelWaitThreadEnd(reportThread, nullptr, nullptr);
        sceKernelDeleteThread(reportThread);
        reportThread = -1;
    }
    if (reportEvent >= 0) {
        sceKernelDeleteEventFlag(reportEvent);
        reportEvent = -1;
    }
    if (reportMutex >= 0) {
        sceKernelDeleteMutex(reportMutex);
        reportMutex = -1;
    }
}

bool StartReportWorker() {
    reportMutex = sceKernelCreateMutex("sk report mutex", 0, 0, nullptr);
    reportEvent = sceKernelCreateEventFlag("sk report events", 0, 0, nullptr);
    if (reportMutex >= 0 && reportEvent >= 0) {
        const SceUID thread = sceKernelCreateThread("sk report writer", ReportWorker,
            0x10000100, 64 * 1024, 0, 0, nullptr);
        if (thread >= 0) {
            if (sceKernelStartThread(thread, 0, nullptr) >= 0) {
                reportThread = thread;
                std::atexit(StopReportWorker);
                return true;
            }
            sceKernelDeleteThread(thread);
        }
    }
    StopReportWorker();
    std::fprintf(stderr, "Render report worker could not start\n");
    return false;
}

// The frame-stage measurement around the writer is A/B-only; the writer
// itself above runs in every build that reports.
#if defined(SK_VITA_GXM_PROBE_CULL) || defined(SK_VITA_GXM_COMBINED_RENDER)
double Ms(RenderClock::duration duration) {
    return std::chrono::duration<double, std::milli>(duration).count();
}

struct ReportEnqueue {
    unsigned calls = 0;
    double total = 0, diagnostic = 0;

    ReportEnqueue operator-(const ReportEnqueue& other) const {
        return {calls - other.calls, total - other.total, diagnostic - other.diagnostic};
    }
};
ReportEnqueue reportEnqueue, previousEnqueue, startEnqueue;
bool writingDiagnostic = false;
RenderClock::time_point frameStart, previousPresent, reportWindow;
RenderClock::time_point tickStart;
double tickStartEnqueue = 0;
using Stages = std::array<double, static_cast<size_t>(FrameStage::Count)>;
Stages stages{};
unsigned frameNumber = 0;
int frameFps = 0;
bool frameCovered = false, frameProbes = false;
std::atomic<SceUID> presentThread{-1};
double displayVblank, displayQueue;
struct FrameSample {
    unsigned number = 0;
    int fps = 0;
    bool covered = false, probes = false;
    double interval = 0, gap = 0, render = 0;
    double vblank = 0, queue = 0;
    Stages measured{};
    ReportEnqueue gapEnqueue, renderEnqueue;
} worst;

void FlushSlowFrame() {
    if (!worst.number) return;
    const auto& t = worst.measured;
    const auto& g = worst.gapEnqueue;
    const auto& r = worst.renderEnqueue;
    const double measuredGap = std::accumulate(t.begin() + static_cast<size_t>(FrameStage::LoopDelay),
                                               t.end(), 0.0);
    const double measuredRender = std::accumulate(t.begin(),
        t.begin() + static_cast<size_t>(FrameStage::LoopDelay), 0.0);
    // Probe validation can enqueue a report during the measured layer stage.
    char detail[1100];
    std::snprintf(detail, sizeof(detail),
        " | frame %u | fps setting %d | covered %d | probes %d"
        " | interval %.2f | render %.2f | gap %.2f"
        " | gap delay %.2f tick %.2f interp %.2f other %.2f"
        " | render geometry %.2f prior wait %.2f prep %.2f world draw %.2f world end %.2f"
        " layer %.2f HUD %.2f overlay %.2f resolve wait %.2f composite %.2f display end %.2f swap %.2f other %.2f"
        " | display end vblank %.2f | swap queue %.2f"
        " | gap report enqueue %u calls %.2f (diagnostic %.2f)"
        " | render report enqueue %u calls %.2f",
        worst.number, worst.fps, worst.covered, worst.probes,
        worst.interval, worst.render, worst.gap,
        t[12], t[13], t[14], worst.gap - measuredGap - g.total,
        t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7], t[8], t[9], t[10], t[11],
        worst.render - measuredRender, worst.vblank, worst.queue,
        g.calls, g.total, g.diagnostic, r.calls, r.total);
    writingDiagnostic = true;
    WriteRenderReport("GXM slow frame (ms)", 1, worst.interval, detail);
    writingDiagnostic = false;
    worst = {};
}
#endif
}

#if defined(SK_VITA_GXM_PROBE_CULL) || defined(SK_VITA_GXM_COMBINED_RENDER)
void MeasureFrameStage(FrameStage stage, RenderClock::duration elapsed) {
    stages[static_cast<size_t>(stage)] += Ms(elapsed);
}

void BeginMeasuredTick(RenderClock::time_point start) {
    tickStart = start;
    tickStartEnqueue = reportEnqueue.total;
}

void EndMeasuredTick(RenderClock::time_point end) {
    if (tickStart == RenderClock::time_point{}) return;
    stages[static_cast<size_t>(FrameStage::Tick)] +=
        Ms(end - tickStart) - (reportEnqueue.total - tickStartEnqueue);
    tickStart = {};
}

void BeginMeasuredFrame(RenderClock::time_point start) {
    // Original frame rate renders inside the simulation tick. Stop measuring
    // the tick through the render and resume it at the GXM present boundary.
    if (tickStart != RenderClock::time_point{}) {
        EndMeasuredTick(start);
        BeginMeasuredTick(start);
    }
    frameStart = start;
    startEnqueue = reportEnqueue;
}

void SetMeasuredFrameMode(int fpsSetting, bool covered, bool probes) {
    frameFps = fpsSetting;
    frameCovered = covered;
    frameProbes = probes;
}

void MeasurePresentCalls(bool enabled) {
    if (enabled) displayVblank = displayQueue = 0;
    presentThread.store(enabled ? sceKernelGetThreadId() : -1, std::memory_order_relaxed);
}

extern "C" int __real_sceDisplayWaitVblankStart();
extern "C" int __wrap_sceDisplayWaitVblankStart() {
    // libvita2d's display callback may also call this API on its own thread.
    if (presentThread.load(std::memory_order_relaxed) != sceKernelGetThreadId())
        return __real_sceDisplayWaitVblankStart();
    const auto start = RenderClock::now();
    const int result = __real_sceDisplayWaitVblankStart();
    displayVblank += Ms(RenderClock::now() - start);
    return result;
}

extern "C" int __real_sceGxmDisplayQueueAddEntry(SceGxmSyncObject*, SceGxmSyncObject*, const void*);
extern "C" int __wrap_sceGxmDisplayQueueAddEntry(SceGxmSyncObject* oldBuffer,
                                                SceGxmSyncObject* newBuffer, const void* data) {
    if (presentThread.load(std::memory_order_relaxed) != sceKernelGetThreadId())
        return __real_sceGxmDisplayQueueAddEntry(oldBuffer, newBuffer, data);
    const auto start = RenderClock::now();
    const int result = __real_sceGxmDisplayQueueAddEntry(oldBuffer, newBuffer, data);
    displayQueue += Ms(RenderClock::now() - start);
    return result;
}

void EndMeasuredFrame(RenderClock::time_point present) {
    // The standalone renderer workload has its own timers and presents without
    // opening a gameplay sample.
    if (frameStart == RenderClock::time_point{}) {
        stages = {};
        return;
    }
    ++frameNumber;
    if (previousPresent != RenderClock::time_point{}) {
        const FrameSample sample{frameNumber, frameFps, frameCovered, frameProbes,
            Ms(present - previousPresent), Ms(frameStart - previousPresent),
            Ms(present - frameStart), displayVblank, displayQueue,
            stages, startEnqueue - previousEnqueue, reportEnqueue - startEnqueue};
        const double adjusted = sample.interval - sample.gapEnqueue.diagnostic;
        if (!worst.number || adjusted > worst.interval - worst.gapEnqueue.diagnostic) worst = sample;
    }
    frameStart = {};
    if (reportWindow == RenderClock::time_point{}) reportWindow = present;
    previousPresent = present;
    previousEnqueue = reportEnqueue;
    stages = {};
    if (tickStart != RenderClock::time_point{}) BeginMeasuredTick(present);
    if (present - reportWindow >= std::chrono::seconds(5)) {
        FlushSlowFrame();
        reportWindow = present;
    }
}

void ResetMeasuredFrame() {
    FlushSlowFrame();
    frameStart = {};
    previousPresent = {};
    reportWindow = {};
    tickStart = {};
    stages = {};
}

void RequestRenderReportFlush() {
    if (reportThread >= 0) sceKernelSetEventFlag(reportEvent, kWake);
}

void ShutdownRenderReport() {
    StopReportWorker();
}
#endif

void WriteRenderReport(const char* event, unsigned frames, double totalMs, const char* detail) {
    static const bool startedWorker = StartReportWorker();
    char line[1280];
    const int length = std::snprintf(line, sizeof(line),
        "%s | world frames: %u | mean render: %.2f ms%s\n",
        event, frames, frames ? totalMs / frames : 0.0, detail);
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(line)) return;

    if (!startedWorker || reportThread < 0) {
        // No writer thread: fall back to the old synchronous append so a
        // failed thread start still leaves a log behind.
        const int flags = SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND;
        int fd = sceIoOpen(kReportPath, flags, 0666);
        if (fd < 0) {
            sceIoMkdir("ux0:/data", 0777);
            sceIoMkdir("ux0:/data/shadowkey", 0777);
            fd = sceIoOpen(kReportPath, flags, 0666);
        }
        if (fd < 0) {
            std::fprintf(stderr, "Render report open failed: %#x\n", unsigned(fd));
            return;
        }
        int written = 0;
        while (written < length) {
            const int n = sceIoWrite(fd, line + written, length - written);
            if (n <= 0) break;
            written += n;
        }
        const int sync = sceIoSyncByFd(fd, 0);
        const int close = sceIoClose(fd);
        if (written != length || sync < 0 || close < 0)
            std::fprintf(stderr, "Render report write failed: %d/%d, sync %d, close %d\n",
                         written, length, sync, close);
        return;
    }
#if defined(SK_VITA_GXM_PROBE_CULL) || defined(SK_VITA_GXM_COMBINED_RENDER)
    const auto started = RenderClock::now();
#endif
    sceKernelLockMutex(reportMutex, 1, nullptr);
    ReportBatch& batch = batches[activeBatch];
    // Keep room for the overflow marker. Drop the rest of this batch after
    // its first loss so the marker follows all accepted records in order.
    if (batch.dropped || static_cast<size_t>(length) > kBatchSize - batch.used - 64) {
        ++batch.dropped;
    } else {
        std::memcpy(batch.bytes.data() + batch.used, line, static_cast<size_t>(length));
        batch.used += static_cast<size_t>(length);
    }
    sceKernelUnlockMutex(reportMutex, 1);
#if defined(SK_VITA_GXM_PROBE_CULL) || defined(SK_VITA_GXM_COMBINED_RENDER)
    ++reportEnqueue.calls;
    const double total = Ms(RenderClock::now() - started);
    reportEnqueue.total += total;
    if (writingDiagnostic) reportEnqueue.diagnostic += total;
#endif
}

}
