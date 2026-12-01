#include "platform/gxm/autotest.h"
#include "platform/gxm/world.h"
#include "platform/sdl/window.h"
#include "render3d/zone_renderer.h"
#include "world/entity_types.h"
#include "world/model_archive.h"
#include "world/zone.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <vector>
#if defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
#include <cerrno>
#include <unistd.h>
#endif

namespace sk::gxm {
namespace {
using Clock = std::chrono::steady_clock;
constexpr int kWidth = 460;
constexpr int kHeight = 544;
constexpr auto kWarm = std::chrono::seconds(2);
constexpr auto kSample = std::chrono::seconds(5);
constexpr float kTurn = 6.28318530718f;

struct Scene {
    const char* zone;
    int pose;
    float x, y, z, yaw;
};

// Fixed camera coordinates from gxm-profile/autotest/all-levels.tsv.
constexpr std::array<Scene, 3> kScenes{{
    {"dstar_w", 73, 2176, 1920, -1360, kTurn / 8},
    {"GhstPass", 343, 26496, 14208, -3056, 7 * kTurn / 8},
    {"drgnfld", 383, 6016, 22400, -1672, 7 * kTurn / 8},
}};

std::vector<PlacedEntity> SceneEntities(const Zone& zone, const EntityTypeTable& types,
                                       ModelArchive& models) {
    std::vector<PlacedEntity> entities;
    for (const auto& entity : zone.entities()) {
        const auto* type = types.Lookup(entity.typeId);
        const auto* model = type ? models.GetModel(type->modelArchiveIndex) : nullptr;
        if (!model || model->faces.empty()) continue;
        PlacedEntity placed{static_cast<float>(entity.x), static_cast<float>(entity.y),
                            static_cast<float>(entity.z), type->modelArchiveIndex};
        placed.yaw = kTurn / 4 - entity.yawRaw * (kTurn / 65536);
        placed.rotA = entity.rotARaw * (kTurn / 65536);
        placed.rotB = entity.rotBRaw * (kTurn / 65536);
        placed.scale = entity.scaleRaw ? entity.scaleRaw / 256.0f : 1.0f;
        entities.push_back(placed);
    }
    return entities;
}

enum class Trial {
    Indexed, ModelProjection, Vegetation, FastPack, FusedPack, CutoutUv,
    WorkerReuse, StateCache, VisibilityScratch,
};

struct Run {
    size_t scene;
    Trial trial;
    bool treatment;
};

#if defined(SK_VITA_GXM_WORKER_STATE_AB)
constexpr std::array<Run, 24> kRuns{{
    {0, Trial::WorkerReuse, false}, {0, Trial::WorkerReuse, true},
    {0, Trial::WorkerReuse, true}, {0, Trial::WorkerReuse, false},
    {0, Trial::StateCache, false}, {0, Trial::StateCache, true},
    {0, Trial::StateCache, true}, {0, Trial::StateCache, false},
    {0, Trial::VisibilityScratch, false}, {0, Trial::VisibilityScratch, true},
    {0, Trial::VisibilityScratch, true}, {0, Trial::VisibilityScratch, false},
    {1, Trial::WorkerReuse, false}, {1, Trial::WorkerReuse, true},
    {1, Trial::WorkerReuse, true}, {1, Trial::WorkerReuse, false},
    {1, Trial::StateCache, false}, {1, Trial::StateCache, true},
    {1, Trial::StateCache, true}, {1, Trial::StateCache, false},
    {1, Trial::VisibilityScratch, false}, {1, Trial::VisibilityScratch, true},
    {1, Trial::VisibilityScratch, true}, {1, Trial::VisibilityScratch, false},
#elif defined(SK_VITA_GXM_COMBINED_RENDER)
constexpr std::array<Run, 8> kRuns{{
    {0, Trial::FusedPack, false}, {0, Trial::FusedPack, true},
    {0, Trial::FusedPack, true}, {0, Trial::FusedPack, false},
    {1, Trial::FusedPack, false}, {1, Trial::FusedPack, true},
    {1, Trial::FusedPack, true}, {1, Trial::FusedPack, false},
#else
constexpr std::array<Run, 16> kRuns{{
#if defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
    {0, Trial::FusedPack, false}, {0, Trial::FusedPack, true},
    {0, Trial::FusedPack, true}, {0, Trial::FusedPack, false},
    {0, Trial::CutoutUv, false}, {0, Trial::CutoutUv, true},
    {0, Trial::CutoutUv, true}, {0, Trial::CutoutUv, false},
    {1, Trial::FusedPack, false}, {1, Trial::FusedPack, true},
    {1, Trial::FusedPack, true}, {1, Trial::FusedPack, false},
    {1, Trial::CutoutUv, false}, {1, Trial::CutoutUv, true},
    {1, Trial::CutoutUv, true}, {1, Trial::CutoutUv, false},
#elif defined(SK_VITA_GXM_PACK_FOLIAGE_AB)
    {0, Trial::FastPack, false}, {0, Trial::FastPack, true},
    {0, Trial::FastPack, true}, {0, Trial::FastPack, false},
    {0, Trial::CutoutUv, false}, {0, Trial::CutoutUv, true},
    {0, Trial::CutoutUv, true}, {0, Trial::CutoutUv, false},
    {1, Trial::FastPack, false}, {1, Trial::FastPack, true},
    {1, Trial::FastPack, true}, {1, Trial::FastPack, false},
    {1, Trial::CutoutUv, false}, {1, Trial::CutoutUv, true},
    {1, Trial::CutoutUv, true}, {1, Trial::CutoutUv, false},
#else
    {0, Trial::Indexed, false}, {0, Trial::Indexed, true},
    {0, Trial::Indexed, true}, {0, Trial::Indexed, false},
    {0, Trial::ModelProjection, false}, {0, Trial::ModelProjection, true},
    {0, Trial::ModelProjection, true}, {0, Trial::ModelProjection, false},
    {1, Trial::Indexed, true}, {1, Trial::Indexed, false},
    {1, Trial::Vegetation, false}, {1, Trial::Vegetation, true},
    {1, Trial::Vegetation, true}, {1, Trial::Vegetation, false},
    {2, Trial::Indexed, false}, {2, Trial::Indexed, true},
#endif
#endif
}};

const char* TrialName(Trial trial) {
    switch (trial) {
        case Trial::Indexed: return "indexed";
        case Trial::ModelProjection: return "model_projection";
        case Trial::Vegetation: return "vegetation";
        case Trial::FastPack: return "fast_pack";
        case Trial::FusedPack: return "fused_pack";
        case Trial::CutoutUv: return "cutout_uv";
        case Trial::WorkerReuse: return "worker_reuse";
        case Trial::StateCache: return "state_cache";
        case Trial::VisibilityScratch: return "visibility_scratch";
    }
    return "";
}

constexpr std::array<double FrameTiming::*, 10> kStages{{
    &FrameTiming::priorWaitMs, &FrameTiming::worldArtMs, &FrameTiming::vertexPackMs,
    &FrameTiming::worldDrawMs, &FrameTiming::worldEndMs, &FrameTiming::overlayMs,
    &FrameTiming::resolveWaitMs, &FrameTiming::compositeMs, &FrameTiming::displayEndMs,
    &FrameTiming::swapMs,
}};

double Ms(Clock::duration elapsed) {
    return std::chrono::duration<double, std::milli>(elapsed).count();
}

struct Sample {
    double frameMs, renderMs, drawMs, presentMs;
    GeometryStats geometry;
    FrameTiming timing;
#ifdef SK_VITA_GXM_WORKER_STATE_AB
    size_t workerCapacityGrowths, workerRetainedBytes;
    StateCacheStats stateCache;
    size_t visibilityCapacityGrowths, visibilityRetainedBytes;
#endif
};

struct Workload {
    size_t triangles, batches;
    unsigned indices, drawCalls, vegetationBatches, vegetationTriangles;
    size_t vertices, bytes;
#if defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
    unsigned cutoutUvBatches, cutoutUvTriangles;
#endif
#if defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
    unsigned halfCutoutBatches, halfCutoutUvBatches;
#endif
};

bool SameWorkload(const Workload& a, const Workload& b) {
    return a.triangles == b.triangles && a.batches == b.batches &&
           a.indices == b.indices && a.drawCalls == b.drawCalls &&
           a.vegetationBatches == b.vegetationBatches &&
           a.vegetationTriangles == b.vegetationTriangles;
}

bool SameStaging(const Workload& a, const Workload& b) {
    return a.vertices == b.vertices && a.bytes == b.bytes;
}

void Report(std::ostream& out, const Scene& scene, size_t runIndex, std::vector<Sample>& samples,
            Clock::duration elapsed, const Workload& workload) {
    double render = 0, draw = 0, present = 0, vertices = 0, bytes = 0;
    std::array<double, kStages.size()> stages{};
    for (const auto& sample : samples) {
        for (size_t i = 0; i < kStages.size(); ++i) stages[i] += sample.timing.*kStages[i];
        render += sample.renderMs;
        draw += sample.drawMs;
        present += sample.presentMs;
        vertices += sample.geometry.vertices;
        bytes += sample.geometry.bytes;
    }
    std::sort(samples.begin(), samples.end(),
              [](const auto& a, const auto& b) { return a.frameMs < b.frameMs; });
    const auto n = samples.size();
    const auto& run = kRuns[runIndex];
    out << "RESULT\t" << scene.zone << '\t' << scene.pose << '\t'
        << TrialName(run.trial) << '\t' << (run.treatment ? 'B' : 'A')
        << '\t' << runIndex + 1 << '\t' << n << '\t' << Ms(elapsed)
        << '\t' << 1000 * n / Ms(elapsed) << '\t' << Ms(elapsed) / n
        << '\t' << samples[(n - 1) / 2].frameMs << '\t' << samples[n - 1 - n / 20].frameMs
        << '\t' << render / n << '\t' << draw / n << '\t' << present / n
        << '\t' << vertices / n << '\t' << workload.indices << '\t' << bytes / n
        << '\t' << workload.triangles << '\t' << workload.batches << '\t' << workload.drawCalls
        << '\t' << workload.vegetationBatches << '\t' << workload.vegetationTriangles;
    for (double total : stages) out << '\t' << total / n;
#if defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
    out << '\t' << workload.cutoutUvBatches << '\t' << workload.cutoutUvTriangles;
#endif
#if defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
    double preparation = 0;
    for (const auto& sample : samples) preparation += sample.timing.geometryStageMs;
    out << '\t' << preparation / n << '\t' << workload.halfCutoutBatches
        << '\t' << workload.halfCutoutUvBatches;
#endif
#ifdef SK_VITA_GXM_WORKER_STATE_AB
    double workerGrowths = 0, workerBytes = 0, repeated = 0, avoided = 0;
    double visibilityGrowths = 0, visibilityBytes = 0;
    for (const auto& sample : samples) {
        workerGrowths += sample.workerCapacityGrowths;
        workerBytes += sample.workerRetainedBytes;
        repeated += sample.stateCache.repeated;
        avoided += sample.stateCache.avoided;
        visibilityGrowths += sample.visibilityCapacityGrowths;
        visibilityBytes += sample.visibilityRetainedBytes;
    }
    out << '\t' << samples[n - 1 - n / 100].frameMs
        << '\t' << workerGrowths / n << '\t' << workerBytes / n
        << '\t' << repeated / n << '\t' << avoided / n
        << '\t' << visibilityGrowths / n << '\t' << visibilityBytes / n;
#endif
    out << std::endl;
}
}

int RunAutotest(const std::string& scriptRoot, const std::string& reportPath) {
#if defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
    // Vita3K can retain trailing bytes from an existing report after open with truncation.
    if (unlink(reportPath.c_str()) != 0 && errno != ENOENT) {
        std::printf("GXM autotest: could not remove previous report %s (errno %d)\n",
                    reportPath.c_str(), errno);
        return 1;
    }
#endif
    std::ofstream out(reportPath);
    if (!out) {
        std::printf("GXM autotest: could not open %s\n", reportPath.c_str());
        return 1;
    }
    out << "CONFIG\t460\t544\tMSAA2\t"
#if defined(SK_VITA_GXM_WORKER_STATE_AB)
        << "schema=5\tcombined=1\tindexed=1\tmodel_projection_cache=1\tcutout_precision=mixed_fp16_fp32\t"
           "fused_pack=1\tcutout_uv=1\t"
#elif defined(SK_VITA_GXM_COMBINED_RENDER)
        << "schema=4\tcombined=1\tindexed=1\tmodel_projection_cache=1\tcutout_precision=mixed_fp16_fp32\t"
#elif defined(SK_VITA_GXM_FUSED_FP16_AB)
        << "schema=4\tindexed=1\tmodel_projection_cache=1\tcutout_precision=mixed_fp16_fp32\t"
#elif defined(SK_VITA_GXM_PACK_FOLIAGE_AB)
        << "schema=3\tindexed=1\tmodel_projection_cache=0\t"
#else
        << "schema=2\t"
#endif
        << "warm_s=" << kWarm.count()
        << "\tsample_s=" << kSample.count() << std::endl;
    out << "COLUMNS\tzone\tpose\ttrial\tmode\trun\tframes\telapsed_ms\tfps\tmean_ms\tp50_ms\tp95_ms"
           "\trender_ms\tdraw_ms\tpresent_ms\tstaged_vertices\tsubmitted_indices\tstaged_bytes"
           "\ttriangles\tbatches\tgxm_draw_calls\tvegetation_batches\tvegetation_triangles"
           "\tprior_wait_ms\tworld_art_ms\tvertex_pack_ms\tworld_draw_ms\tworld_end_ms"
           "\toverlay_ms\tresolve_wait_ms\tcomposite_ms\tdisplay_end_ms\tswap_ms"
#if defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
           "\tcutout_uv_batches\tcutout_uv_triangles"
#endif
#if defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
           "\tgeometry_prepare_ms\thalf_cutout_batches\thalf_cutout_uv_batches"
#endif
#ifdef SK_VITA_GXM_WORKER_STATE_AB
           "\tp99_ms\tworker_capacity_growths\tworker_retained_bytes"
           "\tstate_calls_repeated\tstate_calls_avoided"
           "\tvisibility_capacity_growths\tvisibility_retained_bytes"
#endif
        << std::endl;
    out << std::fixed << std::setprecision(3);
    EntityTypeTable types;
    ModelArchive models;
    if (!types.Load(scriptRoot) || !models.Load(scriptRoot)) {
        out << "ERROR\tasset_load\t" << scriptRoot << std::endl;
        return 1;
    }
    Window window(Backbuffer::kWidth, Backbuffer::kHeight, L"Shadowkey GXM Autotest");
    if (!window.GpuRendererActive()) {
        out << "ERROR\tgxm_init" << std::endl;
        out.close();
        return 1;
    }
    Backbuffer hud;
    hud.ClearTransparent();
    Zone zone;
    Camera camera;
    ZoneRenderer renderer;
    GpuFrame frame;
    std::vector<PlacedEntity> entities;
    std::vector<Sample> samples;
    samples.reserve(600);
    size_t runIndex = 0;
    size_t loadedScene = kScenes.size();
    bool sampling = false;
    auto start = Clock::time_point{};
#ifdef SK_VITA_GXM_WORKER_STATE_AB
    auto priorPresent = Clock::time_point{};
#endif
    std::array<Workload, 2> references{};
    std::array<bool, 2> hasReference{};
    const char* error = nullptr;
    window.SetFocusLostCallback([&] {
        error = "backgrounded";
        window.Close();
    });
    window.RunMessageLoop([&] {
        const auto& run = kRuns[runIndex];
        const auto& scene = kScenes[run.scene];
        if (start == Clock::time_point{}) {
            if (runIndex == 0 || run.scene != kRuns[runIndex - 1].scene ||
                run.trial != kRuns[runIndex - 1].trial) {
                hasReference = {};
            }
            if (loadedScene != run.scene) {
                if (!zone.Load(scriptRoot, scene.zone)) {
                    error = "zone_load";
                    window.Close();
                    return;
                }
                loadedScene = run.scene;
                entities = SceneEntities(zone, types, models);
                camera.x = scene.x;
                camera.y = scene.y;
                camera.z = scene.z;
                camera.yaw = scene.yaw;
                camera.pitch = 0;
            }
            SetIndexedWorld(run.trial != Trial::Indexed || run.treatment);
            SetSkipVegetation(run.trial == Trial::Vegetation && run.treatment);
#if defined(SK_VITA_GXM_WORKER_STATE_AB)
            renderer.reuseGpuWorkerFrames = run.trial == Trial::WorkerReuse && run.treatment;
            renderer.reuseVisibilityScratch = run.trial == Trial::VisibilityScratch && run.treatment;
            SetStateCache(run.trial == Trial::StateCache && run.treatment);
            SetFusedVertexPack(true);
            SetCutoutUv(true);
#elif defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
#if defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
            SetFusedVertexPack(run.trial == Trial::FusedPack && run.treatment);
#else
            SetFastVertexPack(run.trial == Trial::FastPack && run.treatment);
#endif
#ifdef SK_VITA_GXM_COMBINED_RENDER
            SetCutoutUv(run.treatment);
#else
            SetCutoutUv(run.trial == Trial::CutoutUv && run.treatment);
#endif
#endif
            out << "START\t" << scene.zone << '\t' << scene.pose << '\t'
                << TrialName(run.trial) << '\t' << (run.treatment ? 'B' : 'A')
                << '\t' << runIndex + 1 << std::endl;
            sampling = false;
            samples.clear();
            start = Clock::now();
        }
        const auto begin = Clock::now();
        renderer.RenderGpu(frame, kWidth, kHeight, zone, camera, entities, &models, {}, nullptr,
#if defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
                           true);
#else
                           run.trial == Trial::ModelProjection && run.treatment);
#endif
        const auto rendered = Clock::now();
#ifdef SK_VITA_GXM_FUSED_FP16_AB
        PrepareGeometry(frame);
        const auto drawStart = Clock::now();
#else
        const auto drawStart = rendered;
#endif
        if (!Draw(frame)) {
            error = "gxm_draw";
            window.Close();
            return;
        }
        const auto drawn = Clock::now();
        if (!window.PresentCoveredGpuScene(hud)) {
            error = "gxm_present";
            window.Close();
            return;
        }
        const auto presented = Clock::now();
        const auto elapsed = presented - start;
        if (!sampling) {
            if (elapsed >= kWarm) {
                sampling = true;
                start = presented;
#ifdef SK_VITA_GXM_WORKER_STATE_AB
                priorPresent = presented;
#endif
            }
            return;
        }
        const auto geometry = LastGeometryStats();
        const auto timing = LastFrameTiming();
        const Workload workload{frame.triangleCount(), frame.batches.size(),
                                geometry.indices, geometry.drawCalls,
                                timing.vegetationBatches, timing.vegetationTriangles,
                                geometry.vertices, geometry.bytes,
#if defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
                                timing.cutoutUvBatches, timing.cutoutUvTriangles,
#endif
#if defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
                                timing.halfCutoutBatches, timing.halfCutoutUvBatches,
#endif
        };
        if (!timing.presented) {
            error = "missing_stage_timing";
            window.Close();
            return;
        }
        if (workload.triangles == 0 || workload.drawCalls == 0) {
            error = "empty_workload";
            window.Close();
            return;
        }
#if defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
#ifdef SK_VITA_GXM_WORKER_STATE_AB
        const bool fusedPack = true;
#else
        const bool fusedPack = run.trial == Trial::FusedPack && run.treatment;
#endif
        if (fusedPack != (timing.geometryStageMs > 0)) {
            error = "geometry_prepare_inactive";
            window.Close();
            return;
        }
#endif
        const size_t mode = run.treatment;
#if defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
#if defined(SK_VITA_GXM_WORKER_STATE_AB)
        const bool cutoutUv = true;
#elif defined(SK_VITA_GXM_COMBINED_RENDER)
        const bool cutoutUv = run.treatment;
#else
        const bool cutoutUv = run.trial == Trial::CutoutUv && run.treatment;
#endif
        if ((!cutoutUv && (workload.cutoutUvBatches || workload.cutoutUvTriangles)) ||
            (cutoutUv && (!workload.cutoutUvBatches || !workload.cutoutUvTriangles)) ||
            workload.cutoutUvBatches > workload.vegetationBatches ||
            workload.cutoutUvTriangles > workload.vegetationTriangles) {
            error = "cutout_uv_coverage";
            window.Close();
            return;
        }
#endif
#if defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
        if ((cutoutUv && workload.halfCutoutUvBatches != workload.cutoutUvBatches) ||
            (!cutoutUv && (!workload.halfCutoutBatches || workload.halfCutoutUvBatches))) {
            error = "cutout_half_inactive";
            window.Close();
            return;
        }
#endif
        if (!hasReference[mode]) {
            references[mode] = workload;
            hasReference[mode] = true;
        }
        const auto& a = references[0];
        const auto& b = references[1];
        bool comparable = true;
        if (hasReference[0] && hasReference[1]) {
            if (run.trial == Trial::Vegetation) {
                comparable = a.triangles == b.triangles && a.batches == b.batches &&
                             a.vegetationBatches == b.vegetationBatches &&
                             a.vegetationTriangles == b.vegetationTriangles &&
                             a.vegetationTriangles > 0 && a.drawCalls > b.drawCalls &&
                             a.indices == b.indices + 3 * a.vegetationTriangles;
            } else {
                comparable = SameWorkload(a, b);
                if (run.trial == Trial::FastPack || run.trial == Trial::CutoutUv ||
                    run.trial == Trial::WorkerReuse || run.trial == Trial::StateCache ||
                    run.trial == Trial::VisibilityScratch)
                    comparable = comparable && SameStaging(a, b);
#ifdef SK_VITA_GXM_WORKER_STATE_AB
                comparable = comparable &&
                    a.cutoutUvBatches == b.cutoutUvBatches &&
                    a.cutoutUvTriangles == b.cutoutUvTriangles &&
                    a.halfCutoutBatches == b.halfCutoutBatches &&
                    a.halfCutoutUvBatches == b.halfCutoutUvBatches;
#endif
            }
        }
        if (!SameWorkload(references[mode], workload) ||
            !SameStaging(references[mode], workload) ||
#if defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
            references[mode].cutoutUvBatches != workload.cutoutUvBatches ||
            references[mode].cutoutUvTriangles != workload.cutoutUvTriangles ||
#endif
#if defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
            references[mode].halfCutoutBatches != workload.halfCutoutBatches ||
            references[mode].halfCutoutUvBatches != workload.halfCutoutUvBatches ||
#endif
            !comparable) {
            error = "workload_changed";
            window.Close();
            return;
        }
#ifdef SK_VITA_GXM_WORKER_STATE_AB
        const auto cacheStats = LastStateCacheStats();
        const bool cacheEnabled = run.trial == Trial::StateCache && run.treatment;
        const auto workerBytes = renderer.retainedGpuWorkerBytes();
        const auto visibilityBytes = renderer.retainedVisibilityBytes();
        if ((cacheEnabled ? cacheStats.repeated != 0 : cacheStats.avoided != 0) ||
            (renderer.reuseGpuWorkerFrames != (workerBytes > 0)) ||
            (renderer.reuseVisibilityScratch != (visibilityBytes > 0))) {
            error = "treatment_coverage";
            window.Close();
            return;
        }
#endif
#ifdef SK_VITA_GXM_WORKER_STATE_AB
        const double frameMs = Ms(presented - priorPresent);
        priorPresent = presented;
#else
        const double frameMs = Ms(presented - begin);
#endif
        samples.push_back({frameMs, Ms(rendered - begin), Ms(drawn - drawStart),
                           Ms(presented - drawn), geometry, timing,
#ifdef SK_VITA_GXM_WORKER_STATE_AB
                           renderer.lastGpuWorkerCapacityGrowths(), workerBytes, cacheStats,
                           renderer.lastVisibilityCapacityGrowths(), visibilityBytes,
#endif
        });
        if (elapsed < kSample) return;
        Report(out, scene, runIndex, samples, elapsed, workload);
        start = {};
        if (++runIndex == kRuns.size()) window.Close();
    });
    if (runIndex != kRuns.size()) {
        const auto& run = kRuns[runIndex];
        const auto& scene = kScenes[run.scene];
        out << "ERROR\t" << (error ? error : "interrupted") << '\t' << scene.zone
            << '\t' << scene.pose << '\t' << TrialName(run.trial)
            << '\t' << (run.treatment ? 'B' : 'A') << '\t' << runIndex + 1 << std::endl;
        out.close();
        return 1;
    }
    out << "DONE\t" << kRuns.size() << std::endl;
    out.close();
    return out ? 0 : 1;
}
}
