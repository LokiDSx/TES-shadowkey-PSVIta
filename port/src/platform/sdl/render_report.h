#pragma once

#if defined(SK_VITA_GXM_PROBE_CULL) || defined(SK_VITA_GXM_COMBINED_RENDER)
#include <chrono>
#endif

namespace sk {
void WriteRenderReport(const char* event, unsigned frames, double totalMs, const char* detail = "");
#if defined(SK_VITA_GXM_PROBE_CULL) || defined(SK_VITA_GXM_COMBINED_RENDER)
using RenderClock = std::chrono::steady_clock;
enum class FrameStage {
    Geometry, PriorWait, Prepare, WorldDraw, WorldEnd, Layer, Hud,
    Overlay, ResolveWait, Composite, DisplayEnd, Swap,
    LoopDelay, Tick, Interpolate, Count
};
void MeasureFrameStage(FrameStage stage, RenderClock::duration elapsed);
void BeginMeasuredTick(RenderClock::time_point start);
void EndMeasuredTick(RenderClock::time_point end);
void BeginMeasuredFrame(RenderClock::time_point start);
void SetMeasuredFrameMode(int fpsSetting, bool covered, bool probes);
void MeasurePresentCalls(bool enabled);
void EndMeasuredFrame(RenderClock::time_point present);
void ResetMeasuredFrame();
void RequestRenderReportFlush();
void ShutdownRenderReport();
#endif
}
