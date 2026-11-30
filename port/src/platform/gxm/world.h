#pragma once
#include "graphics/backbuffer.h"
#include "render3d/gpu_frame.h"
namespace sk::gxm {
bool Init();
void Shutdown();
bool Active();
#ifdef SK_VITA_GXM_INDEXED_WORLD
struct GeometryStats {
    unsigned vertices = 0, indices = 0, bytes = 0, drawCalls = 0;
};
void SetIndexedWorld(bool enabled);
GeometryStats LastGeometryStats();
#endif
#ifdef SK_VITA_GXM_AUTOTEST
struct FrameTiming {
    double priorWaitMs = 0, worldArtMs = 0, vertexPackMs = 0;
    double worldDrawMs = 0, worldEndMs = 0;
    double overlayMs = 0, resolveWaitMs = 0, compositeMs = 0, displayEndMs = 0, swapMs = 0;
    unsigned vegetationBatches = 0, vegetationTriangles = 0;
    bool presented = false;
};
void SetSkipVegetation(bool enabled);
FrameTiming LastFrameTiming();
#endif
bool Draw(const GpuFrame& frame);
bool Present(const Backbuffer& layer, const Backbuffer* under, bool coveredHud = false);
}
