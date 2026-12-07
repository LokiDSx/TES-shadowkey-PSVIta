#pragma once
#include <cstddef>
#include "graphics/backbuffer.h"
#include "render3d/gpu_frame.h"
namespace sk::gxm {
bool Init();
void Shutdown();
bool Active();
#ifdef SK_VITA_GXM_COMBINED_RENDER
bool CombinedGameplayActive();
std::size_t GeometryScratchBytes();
void ReleaseGeometryScratch();
#endif
#ifdef SK_VITA_GXM_INDEXED_WORLD
struct GeometryStats {
    unsigned vertices = 0, indices = 0, bytes = 0, drawCalls = 0;
};
void SetIndexedWorld(bool enabled);
GeometryStats LastGeometryStats();
#endif
#ifdef SK_VITA_GXM_STATE_CACHE_AB
struct StateCacheStats {
    unsigned repeated = 0;  // Redundant GXM calls submitted in the baseline.
    unsigned avoided = 0;   // Redundant GXM calls skipped with the cache enabled.
};
void SetStateCache(bool enabled);
StateCacheStats LastStateCacheStats();
#endif
#if defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER)
struct FrameTiming {
    double priorWaitMs = 0, worldArtMs = 0, vertexPackMs = 0;
    double geometryStageMs = 0;
    double worldDrawMs = 0, worldEndMs = 0;
    double overlayMs = 0, resolveWaitMs = 0, compositeMs = 0, displayEndMs = 0, swapMs = 0;
    unsigned vegetationBatches = 0, vegetationTriangles = 0;
#if defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
    unsigned cutoutUvBatches = 0, cutoutUvTriangles = 0;
    unsigned halfCutoutBatches = 0, halfCutoutUvBatches = 0;
#endif
    bool presented = false;
};
void SetSkipVegetation(bool enabled);
#if defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
void SetCutoutUv(bool enabled);
#endif
void SetFastVertexPack(bool enabled);
void SetFusedVertexPack(bool enabled);
// Stage the final ordered batches on CPU workers for the immediately following Draw.
void PrepareGeometry(const GpuFrame& frame);
FrameTiming LastFrameTiming();
#endif
bool Draw(GpuFrame& frame);
bool Present(const Backbuffer& layer, const Backbuffer* under, bool coveredHud = false);
#ifdef SK_VITA_GXM_DEFER_PRESENT
// The pipelined present, in two phases: PresentBegin writes the overlay at
// the end of one frame, PresentEnd -- called after the next frame's record
// -- waits for the GPU, displays and swaps. Menus and the software fallback
// keep the all-in-one Present, which runs both phases back to back.
bool PresentBegin(const Backbuffer& layer, const Backbuffer* under, bool coveredHud);
bool PresentEnd();
#endif
}
