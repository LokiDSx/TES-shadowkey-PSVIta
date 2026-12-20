#include "platform/gxm/world.h"
// The staged vertex pack: `PrepareGeometry` runs the pack on the worker pool
// at the top of Draw -- ahead of the frame's wait for the previous one -- and
// Draw then copies the result into the pool in one pass. The A/B builds have
// always had it; the shipping build has it now too. The empty
// `no-gxm-staged-pack` file in the data root puts the shipping build back on
// its old one-thread pack.
#if defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER) || \
    defined(SK_VITA_GXM_OPAQUE_MODELS)
#define SK_VITA_GXM_STAGED_PACK 1
#endif
// The direct pack: pack into the frame's own (already allocated) pool buffer
// in one pass, on the workers, instead of staging the result on the heap and
// copying it into video memory afterwards. The staging existed to pack ahead
// of the frame's rendering wait -- and the wait measured at 0.03 ms, the GPU
// finishes long before the CPU asks -- so all it bought was a second pass:
// 17 ms of heap pack plus a 22 ms copy. Shipping only: the A/B builds keep
// their staging comparison untouched.
#if defined(SK_VITA_GXM_STAGED_PACK) && defined(SK_VITA_GXM_OPAQUE_MODELS) && \
    !defined(SK_VITA_GXM_COMBINED_RENDER) && !defined(SK_VITA_GXM_AUTOTEST)
#define SK_VITA_GXM_DIRECT_PACK 1
#endif
#ifdef SK_VITA_GXM_COMBINED_LUT
#include "platform/gxm/surface_palette.h"
#endif
#include "assets/sprite_archive.h"
#include "graphics/viewport.h"
#ifdef SK_VITA_GXM_STAGED_PACK
#include "render3d/band_pool.h"
#endif
#include "render3d/zone_renderer.h"
#include "world/model_archive.h"
#include "world/zone.h"
#include <vita2d.h>
#ifdef SK_VITA_GXM_HD
#include "platform/sdl/render_report.h"
#include <psp2/kernel/sysmem.h>
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <new>
#ifdef SK_VITA_GXM_STATE_CACHE_AB
#include <optional>
#endif
#include <type_traits>

namespace sk::gxm {
namespace {
using Texture = std::unique_ptr<vita2d_texture, decltype(&vita2d_free_texture)>;
Texture Empty() { return Texture(nullptr, vita2d_free_texture); }
constexpr auto rgba = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
// The uniforms world_f.cg and its passes declare: the batch constants that
// used to ride in every vertex. kind picks the shader's branch, modelSize
// tiles the models and sky, blend is the sprite's alpha, flash the
// hit-flash row, clearColor the fullscreen clear. Each program reads the
// subset it needs, so a handle it does not declare stays null.
struct WorldUniforms {
    const SceGxmProgramParameter* kind = nullptr;
    const SceGxmProgramParameter* modelSize = nullptr;
    const SceGxmProgramParameter* blend = nullptr;
    const SceGxmProgramParameter* flash = nullptr;
    const SceGxmProgramParameter* clearColor = nullptr;
};

WorldUniforms FindWorldUniforms(const SceGxmProgram* program) {
    WorldUniforms found;
    found.kind = sceGxmProgramFindParameterByName(program, "kind");
    found.modelSize = sceGxmProgramFindParameterByName(program, "modelSize");
    found.blend = sceGxmProgramFindParameterByName(program, "blend");
    found.flash = sceGxmProgramFindParameterByName(program, "flash");
    found.clearColor = sceGxmProgramFindParameterByName(program, "clearColor");
    return found;
}

struct Program {
    std::vector<char> bytes;
    SceGxmShaderPatcherId id = nullptr;
    WorldUniforms uniforms;
    const SceGxmProgram* data() const {
        return reinterpret_cast<const SceGxmProgram*>(bytes.data());
    }
    bool load(const char* file) {
        std::ifstream in(file, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
        if (bytes.empty() || sceGxmProgramCheck(data()) != 0 ||
            sceGxmShaderPatcherRegisterProgram(vita2d_get_shader_patcher(), data(), &id) != 0)
            return false;
        uniforms = FindWorldUniforms(data());
        return true;
    }
};
// 36 bytes: position is Pack's CPU-projected x/y alone. world_v.cg forces
// w to one and forms the depth (invW * 0.018) from uvw.z, so the stream
// carries neither constant, and the batch constants -- kind, model size,
// blend, flash -- left for the fragment uniforms above. What remains is
// per-vertex only: uvw, the packed surface slot (tile.x) with its detail
// step (tile.y), and the light and fog rungs.
struct Vertex {
    float position[2], uvw[3], tile[2], shading[2];
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    float visibility = 1.0f;
#endif
};
#ifdef SK_VITA_GXM_OPAQUE_MODELS
static_assert(sizeof(Vertex) == 10 * sizeof(float), "the pack writes whole floats");
#else
static_assert(sizeof(Vertex) == 9 * sizeof(float), "the pack writes whole floats");
#endif
constexpr unsigned kDrawVertexLimit = 65535;  // Whole triangles in the U16 draw.
#ifdef SK_VITA_GXM_INDEXED_WORLD
constexpr unsigned kPoolBytes = 12 * 1024 * 1024;
struct IndexedDraw {
    const Vertex* vertices;
    const uint16_t* indices;
};
constexpr unsigned kVertexCacheSize = 256;
struct VertexCacheEntry {
    const GpuVertex* source = nullptr;
    uint16_t index = 0;
};
static_assert(sizeof(GpuVertex) == 9 * sizeof(uint32_t));

unsigned VertexCacheSlot(const GpuVertex& v) {
    uint32_t bits[5];
    std::memcpy(bits, &v, sizeof(bits)); // x, y, invW, uOverW, vOverW
    const uint32_t key = bits[0] ^ (bits[1] * 31u) ^ (bits[2] * 73u) ^
                         (bits[3] * 127u) ^ (bits[4] * 251u);
    return ((key ^ (key >> 16)) * 0x9e3779b1u) >> 24;
}

bool SameVertex(const GpuVertex& a, const GpuVertex& b) {
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    if (a.visibility != b.visibility) return false;
#endif
    uint32_t lhs[8], rhs[8];
    std::memcpy(lhs, &a, sizeof(lhs));
    std::memcpy(rhs, &b, sizeof(rhs));
    return ((lhs[0] ^ rhs[0]) | (lhs[1] ^ rhs[1]) |
            (lhs[2] ^ rhs[2]) | (lhs[3] ^ rhs[3]) |
            (lhs[4] ^ rhs[4]) | (lhs[5] ^ rhs[5]) |
            (lhs[6] ^ rhs[6]) | (lhs[7] ^ rhs[7])) == 0;
}
#else
constexpr unsigned kPoolBytes = 4 * 1024 * 1024;
#endif

bool SmoothHazeEnabled() {
#ifdef SK_VITA_GXM_SMOOTH_HAZE
#ifdef SK_VITA_GXM_OPTIMIZED
    static const bool enabled = !std::ifstream("ux0:/data/shadowkey/no-gxm-smooth-haze").good();
#else
    static const bool enabled = std::ifstream("ux0:/data/shadowkey/gxm-smooth-haze").good();
#endif
    return enabled;
#else
    return false;
#endif
}

float PackFog(float fog, bool smoothHaze) {
    return smoothHaze ? -fog - 1.0f : fog;
}

bool SmoothSkyEnabled() {
#ifdef SK_VITA_GXM_SMOOTH_SKY
    static const bool enabled = std::ifstream("ux0:/data/shadowkey/gxm-smooth-sky").good();
    return enabled;
#else
    return false;
#endif
}

float ModelMaterialKind(const GpuBatch& batch) {
    if (batch.kind != GpuBatch::Kind::Sky) return 1.0f;
    // Keep the smooth sky material in the generic shader's sky range.
    return SmoothSkyEnabled() ? 2.25f : 2.0f;
}

#ifdef SK_VITA_GXM_VS_TRANSFORM
// Indices into State::vsUniform -- the six scalars world_v.cg projects
// with: screen center, 2/size and the focal length from GpuFrame.
enum : int {
    kVsUniformCenterX,
    kVsUniformCenterY,
    kVsUniformScaleX,
    kVsUniformScaleY,
    kVsUniformFocalX,
    kVsUniformFocalY,
    kVsUniformCount
};
#endif

// The surface's atlas slot and hue group as one number the fragment
// shader decodes: the integer code sits mid-bucket (code * 16 + 8) so the
// interpolated value cannot land on the decode's boundary and floor to the
// neighbouring tile. The decode then walks an exact integer, so the row,
// the column and the rung it derives are bit-exact.
inline float PackTile(const GpuVertex& v) {
    const uint32_t code = (v.params & 255u) + ((v.params >> 8) & 3u) * 256u;
    return float(code * 16u + 8u);
}

Vertex PackVertex(const GpuVertex& v, float scaleX, float scaleY) {
#ifdef SK_VITA_GXM_VS_TRANSFORM
    (void)scaleX;
    (void)scaleY;
#endif
    Vertex out{
#ifdef SK_VITA_GXM_VS_TRANSFORM
        // View-space raw (see GpuFrame): right and up; invW rides uvw.
        // world_v.cg maps this to clip space and forms the depth
        // (invW * 0.018), so the hardware depth test is bit-for-bit
        // what it was.
        {v.x, v.y},
#else
        // scaleX/scaleY are the frame's 2/width and 2/height, computed once
        // per frame by the caller: one multiply each where the exact
        // quotient cost a divide per vertex.
        {v.x*scaleX-1, 1-v.y*scaleY},
#endif
        {v.uOverW, v.vOverW, v.invW},
        {PackTile(v), float(128-(v.params>>16))},
        {v.light, PackFog(v.fog, SmoothHazeEnabled())}};
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    out.visibility = v.visibility;
#endif
    return out;
}

struct VertexPackBatch {
    explicit VertexPackBatch(const GpuBatch& batch)
        : flash(float(batch.flashLevel)), smoothHaze(SmoothHazeEnabled()) {
        if (batch.model) {
            kind = ModelMaterialKind(batch);
            modelWidth = float(batch.model->width);
            modelHeight = float(batch.model->height);
        } else if (batch.sprite) {
            kind = 3;
            blend = batch.blendMode == 1 ? batch.blendLevel * 0.25f : 1;
        }
    }

    void Pack(Vertex& out, const GpuVertex& v, float scaleX, float scaleY) const {
#ifdef SK_VITA_GXM_VS_TRANSFORM
        (void)scaleX;
        (void)scaleY;
#endif
        out = {
#ifdef SK_VITA_GXM_VS_TRANSFORM
            // View-space raw for world_v.cg; see PackVertex.
            {v.x, v.y},
#else
            {v.x*scaleX-1, 1-v.y*scaleY},
#endif
            {v.uOverW, v.vOverW, v.invW},
            {PackTile(v), float(128-(v.params>>16))},
            {v.light, PackFog(v.fog, smoothHaze)}};
#ifdef SK_VITA_GXM_OPAQUE_MODELS
        out.visibility = v.visibility;
#endif
    }

    // The draw loop hands these five to the fragment program as uniforms
    // (SetWorldUniforms); the pack writes none of them into the stream.
    float kind = 0, modelWidth = 0, modelHeight = 0, blend = 0, flash;
    bool smoothHaze;
};

// Hand the bound fragment program its uniforms: one reserve per call, the
// way libvita2d reserves before its own draws, so the region this draw
// reads is never a region the CPU writes again before the GPU has moved
// past it. `modelSize` and `clearColor` are null when the caller has none
// to give; a program that declares none of the five is left alone -- an
// empty reserve would be pure scene-uniform churn.
bool SetWorldUniforms(SceGxmContext* ctx, const WorldUniforms& uniforms,
                      float kind, const float* modelSize, float blend,
                      float flash, const float* clearColor) {
    if (!uniforms.kind && !uniforms.modelSize && !uniforms.blend &&
        !uniforms.flash && !uniforms.clearColor)
        return true;
    void* buffer = nullptr;
    if (sceGxmReserveFragmentDefaultUniformBuffer(ctx, &buffer) < 0 || !buffer)
        return false;
    if (uniforms.kind)
        sceGxmSetUniformDataF(buffer, uniforms.kind, 0, 1, &kind);
    if (uniforms.modelSize && modelSize)
        sceGxmSetUniformDataF(buffer, uniforms.modelSize, 0, 2, modelSize);
    if (uniforms.blend)
        sceGxmSetUniformDataF(buffer, uniforms.blend, 0, 1, &blend);
    if (uniforms.flash)
        sceGxmSetUniformDataF(buffer, uniforms.flash, 0, 1, &flash);
    if (uniforms.clearColor && clearColor)
        sceGxmSetUniformDataF(buffer, uniforms.clearColor, 0, 4, clearColor);
    return true;
}
#ifdef SK_VITA_GXM_STAGED_PACK
struct GeometryStaging {
    struct Job {
        unsigned first, count;
        VertexPackBatch pack;
        // Parts mode: where this job's output lands in the pool and which
        // chunk part `first` indexes. On the copied path both reduce to
        // `first` itself.
        unsigned dstFirst = 0, part = 0;
#ifdef SK_VITA_GXM_INDEXED_WORLD
        unsigned uniqueCount = 0, packedFirst = 0, indexBase = 0;
#endif
    };
    const GpuFrame* frame = nullptr;
    size_t capacity = 0;
    std::unique_ptr<Vertex[]> vertices;
    std::vector<Job> jobs;
    double ms = 0;
#ifdef SK_VITA_GXM_INDEXED_WORLD
    struct DrawChunk {
        unsigned first, packedFirst;
        size_t firstJob;
    };
    std::vector<DrawChunk> draws;
    std::unique_ptr<uint16_t[]> indices;
    bool indexed = false;
    unsigned vertexCount = 0;
#endif
};
#endif
#ifdef SK_VITA_GXM_HD
#ifdef SK_VITA_GXM_AUTOTEST
// The benchmark's report header records MSAA2 as the run's condition, so
// the benchmark builds keep the sample mode their references were made
// under instead of changing it along with the shipping renderer.
constexpr auto worldMsaa = SCE_GXM_MULTISAMPLE_2X;
#else
// The offscreen world target's sample mode, and the mode every world
// fragment program is created with: Init sets it before either exists.
// Turning 2x off measured no frame win -- the resolve wait costs 0.80 ms
// per 1k triangles with it on and off -- so the default stays 2x for the
// edges it cleans up. The empty `no-gxm-msaa` file in the data root drops
// it for an A/B on the same install.
SceGxmMultisampleMode worldMsaa = SCE_GXM_MULTISAMPLE_2X;
#endif

struct OffscreenTarget {
    SceGxmRenderTarget* target = nullptr;
    SceGxmColorSurface color{};
    SceGxmDepthStencilSurface depth{};
    SceUID memory = -1;
    void* depthData = nullptr;
    bool depthMapped = false;

    ~OffscreenTarget() {
        if (target) sceGxmDestroyRenderTarget(target);
        if (depthMapped) sceGxmUnmapMemory(depthData);
        if (memory >= 0) sceKernelFreeMemBlock(memory);
    }
};
#else
constexpr auto worldMsaa = SCE_GXM_MULTISAMPLE_NONE;
#endif

struct Skin {
    Texture texture = Empty();
    bool opaque = false;
};
struct BatchArt {
    vita2d_texture* texture;
    bool opaque = false;
};

#if defined(SK_VITA_GXM_DRAW_ISOLATION) || defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER)
bool IsVegetation(const Model& model) {
    // Resource IDs from the shipped models.txt. Check the skin separately.
    switch (model.archiveIndex) {
        case 0:    // fern
        case 1:    // foxgloveplant
        case 6:    // pinetree
        case 83:   // witchtree
        case 126:  // herbplant
        case 136:  // DFtree
        case 137:  // DFtree2
        case 195:  // roots
            return true;
        default:
            return false;
    }
}

struct IsolationCounts {
    unsigned eligibleBatches = 0, eligibleTris = 0;
    unsigned skippedBatches = 0, skippedTris = 0;

    void Add(const IsolationCounts& frame) {
        eligibleBatches += frame.eligibleBatches;
        eligibleTris += frame.eligibleTris;
        skippedBatches += frame.skippedBatches;
        skippedTris += frame.skippedTris;
    }
};
#endif

struct State {
    bool fastVertexPack = false;
#ifdef SK_VITA_GXM_COMBINED_RENDER
    unsigned long long stagingZoneSerial = 0;
    double stagingTotalMs = 0;
    unsigned stagedFrames = 0;
    uint64_t cutoutUvBatchTotal = 0;
    uint64_t cutoutUvTriangleTotal = 0;
#endif
#ifdef SK_VITA_GXM_STAGED_PACK
    bool fuseVertexPack = false;
    GeometryStaging staging;
    // Why the last frame did or did not stage -- the only way to tell an
    // uninstalled build from a rejected pack in the log.
    unsigned packAttempts = 0, packStaged = 0;
    double packPoolMs = 0;
    // The pack Run's own split (band_pool lastRun): the summed job time
    // against the wall says whether the pack really runs on the workers --
    // `packJobMs / packPoolMs` is its average thread count.
    double packJobMs = 0;
    unsigned long long packVerts = 0, packJobs = 0;
    const char* packReject = "-";
#endif
#ifdef SK_VITA_GXM_INDEXED_WORLD
    bool useIndexedWorld = false;
    GeometryStats geometryStats{};
    std::vector<IndexedDraw> indexedDraws;
#endif
    // The frame's per-batch art lookups, kept across Draw calls: the
    // contents are refilled every frame, the heap block is not.
    std::vector<BatchArt> art;
#ifdef SK_VITA_GXM_STATE_CACHE_AB
    bool useStateCache = false;
    StateCacheStats stateCacheStats{};
#endif
#ifdef SK_VITA_GXM_SHADER_SPECIALIZATION
    enum class Pass { Clear, Sky, Surface, Cutout, Billboard, Count };
    struct Shader {
        Program program;
        SceGxmFragmentProgram* fp = nullptr;
    };
    std::array<Shader, static_cast<size_t>(Pass::Count)> specialized;
    bool useSpecialized = false;
#if defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
    std::array<Shader, 2> cutoutUv;
    bool useCutoutUv = false;
    bool halfCutoutActive = false;
#endif
#ifdef SK_VITA_GXM_HALF_EXPERIMENT
    bool useRgb444 = false;
    bool reportedRgb444Fallback = false;
#endif
    SceGxmFragmentProgram* Fragment(Pass pass) const {
        return specialized[static_cast<size_t>(pass)].fp;
    }
#endif
    // The uniforms the program currently bound as `fp` declares: the batch
    // constants (kind, model size, blend, flash) left the vertex stream and
    // reach the fragment stage through these instead. Null when `fp` is not
    // one of this file's programs -- no default uniform to rewrite then.
    const WorldUniforms* UniformsFor(const SceGxmFragmentProgram* fp) const {
        if (fp == this->fp) return &frag.uniforms;
#ifdef SK_VITA_GXM_OPAQUE_MODELS
        // fpNoBlend was patched from the same s.frag.id program, so it
        // declares the very same uniform parameters as fp does.
        if (fpNoBlend && fp == fpNoBlend) return &frag.uniforms;
        if (opaqueFp && fp == opaqueFp) return &opaqueFrag.uniforms;
        if (fadeFp && fp == fadeFp) return &fadeFrag.uniforms;
#endif
#ifdef SK_VITA_GXM_SHADER_SPECIALIZATION
        for (const auto& shader : specialized)
            if (shader.fp && fp == shader.fp) return &shader.program.uniforms;
#if defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
        for (const auto& shader : cutoutUv)
            if (shader.fp && fp == shader.fp) return &shader.program.uniforms;
#endif
#endif
        return nullptr;
    }
#if defined(SK_VITA_GXM_DRAW_ISOLATION) || defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER)
    bool skipVegetation = false;
#endif
#if defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER)
    FrameTiming frameTiming{};
#endif
#ifdef SK_VITA_GXM_DRAW_ISOLATION
    bool skipOpaqueModels = false;
    std::array<IsolationCounts, 2> isolationFrame{}, isolationTotals{};
#endif
    Program vert, frag;
    SceGxmVertexProgram* vp = nullptr;
    SceGxmFragmentProgram* fp = nullptr;
    // The generic program with no blend unit, for batches whose surviving
    // fragments all carry alpha one (created in Init, chosen in Draw).
    // Null when unavailable; the sprite's translucent blend is the one
    // case the blend unit is still needed for.
    SceGxmFragmentProgram* fpNoBlend = nullptr;
#ifdef SK_VITA_GXM_VS_TRANSFORM
    // world_v.cg's projection uniforms, resolved once in Init.
    const SceGxmProgramParameter* vsUniform[kVsUniformCount] = {};
#endif
    Texture atlas = Empty(), palette = Empty(), fog = Empty(), scene = Empty(), overlay = Empty();
    std::map<std::pair<const Model*,int>,Skin> skins;
    std::map<const Sprite*,Texture> sprites;
    unsigned long long serial = 0;
    bool uploaded = false;
    unsigned drawn = 0, failed = 0;
    int sceneWidth = 0;
    // The present runs in two phases: PresentBegin records what PresentEnd
    // still needs, and the gameplay path calls PresentEnd only after the
    // next frame's record -- so the record runs inside the GPU's window.
    bool pendingPresent = false;
    bool presentShowScene = false;
    bool presentCoveredHud = false;
    const Backbuffer* presentLayer = nullptr;
    bool deferPresent = false;
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    Program opaqueFrag;
    SceGxmFragmentProgram* opaqueFp = nullptr;
    Program fadeFrag;
    SceGxmFragmentProgram* fadeFp = nullptr;
    bool useOpaque = false;
    bool drawReady = false;
    using OpaqueClock = std::chrono::steady_clock;
    OpaqueClock::time_point statsStart{}, lastPresent{};
    OpaqueClock::time_point presentStart{}, resolveStart{};
    std::array<double, 9> frameStages{}, stageTotals{};
    // `prep`'s own four: the resize/zone upload, the per-batch art lookup,
    // the vertex pack, and `fill` -- the part of the pack window that is
    // actually the fill (the staged memcpy or the serial pack), so that
    // `pack - fill` is the pool reset and the pool allocation.
    double prepZoneMs = 0.0, prepArtMs = 0.0, prepPackMs = 0.0, prepFillMs = 0.0;
    std::array<double, 4> prepTotals{};
    unsigned frames = 0;
    unsigned modelBatches = 0, eligibleBatches = 0, opaqueBatches = 0;
    unsigned modelTris = 0, eligibleTris = 0, opaqueTris = 0;
    unsigned frameModelBatches = 0, frameEligibleBatches = 0, frameOpaqueBatches = 0;
    unsigned frameModelTris = 0, frameEligibleTris = 0, frameOpaqueTris = 0;
    unsigned coveredFrames = 0;
#endif
#ifdef SK_VITA_GXM_DIRECT
    bool displaySceneOpen = false;
    using Clock = std::chrono::steady_clock;
    Clock::time_point statsSince{};
    Clock::time_point overlayStart{}, overlayReady{};
    std::array<double, 5> stages{};
    unsigned statsFrames = 0;
#elif defined(SK_VITA_GXM_HD)
    std::unique_ptr<OffscreenTarget> offscreen;
#endif
};
std::unique_ptr<State> state;

uint32_t Color444(unsigned c, unsigned alpha = 255) {
    return RGBA8(((c >> 8) & 15)*17, ((c >> 4) & 15)*17, (c & 15)*17, alpha);
}
uint32_t Color565(unsigned c, unsigned alpha = 255) {
    unsigned r = c >> 11, g = (c >> 5) & 63, b = c & 31;
    return RGBA8((r<<3)|(r>>2), (g<<2)|(g>>4), (b<<3)|(b>>2), alpha);
}
template<class Pixel = uint32_t, class Fn>
void Fill(vita2d_texture* tex, Fn pixel) {
    auto* data = static_cast<uint8_t*>(vita2d_texture_get_datap(tex));
    unsigned stride = vita2d_texture_get_stride(tex);
    for (unsigned y=0; y<vita2d_texture_get_height(tex); ++y) {
        auto* row = reinterpret_cast<Pixel*>(data + y*stride);
        for (unsigned x=0; x<vita2d_texture_get_width(tex); ++x) row[x] = pixel(x,y);
    }
}
vita2d_texture* CreateTexture(unsigned w, unsigned h, SceGxmTextureFormat format) {
    auto* tex = vita2d_create_empty_texture_format(w, h, format);
    if (tex) {
        // Some libvita2d builds leave these render-target fields uninitialized
        // for plain textures, but vita2d_free_texture still reads both fields.
        tex->gxm_rtgt = nullptr;
        tex->depth_UID = 0;
    }
    return tex;
}

bool Resize(Texture& tex, unsigned w, unsigned h, bool target = false,
            SceGxmTextureFormat format = rgba) {
    if (tex && vita2d_texture_get_width(tex.get())==w && vita2d_texture_get_height(tex.get())==h)
        return true;
    tex.reset(target ? vita2d_create_empty_texture_rendertarget(w,h,rgba)
                     : CreateTexture(w,h,format));
    if (tex) vita2d_texture_set_filters(tex.get(),SCE_GXM_TEXTURE_FILTER_POINT,SCE_GXM_TEXTURE_FILTER_POINT);
    return bool(tex);
}
#if defined(SK_VITA_GXM_HD) && !defined(SK_VITA_GXM_DIRECT)
bool ResizeOffscreen(State& s, unsigned width, unsigned height) {
    if (s.offscreen && vita2d_texture_get_width(s.scene.get()) == width &&
        vita2d_texture_get_height(s.scene.get()) == height) return true;

    Texture resolved = Empty();
    if (!Resize(resolved, width, height)) return false;

    auto offscreen = std::make_unique<OffscreenTarget>();
    const unsigned stride = vita2d_texture_get_stride(resolved.get()) / sizeof(uint32_t);
    // The scale mode follows the target's sample mode: a downscale resolves
    // the target's MSAA samples into this surface.
    const auto scaleMode = worldMsaa == SCE_GXM_MULTISAMPLE_NONE
                               ? SCE_GXM_COLOR_SURFACE_SCALE_NONE
                               : SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE;
    if (sceGxmColorSurfaceInit(&offscreen->color, SCE_GXM_COLOR_FORMAT_A8B8G8R8,
            SCE_GXM_COLOR_SURFACE_LINEAR, scaleMode,
            SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, width, height, stride,
            vita2d_texture_get_datap(resolved.get())) < 0) return false;

    const unsigned depthWidth = (width + SCE_GXM_TILE_SIZEX - 1) & ~(SCE_GXM_TILE_SIZEX - 1);
    const unsigned depthHeight = (height + SCE_GXM_TILE_SIZEY - 1) & ~(SCE_GXM_TILE_SIZEY - 1);
    // GXM 2x multisampling doubles depth samples along Y; the stride is
    // unchanged. One sample per pixel without it.
    const unsigned depthSamples = worldMsaa == SCE_GXM_MULTISAMPLE_NONE ? 1u : 2u;
    const unsigned depthSize = depthWidth * depthHeight * depthSamples * sizeof(uint32_t);
    const unsigned allocationSize = (depthSize + 4095) & ~4095u;
    offscreen->memory = sceKernelAllocMemBlock("shadowkey_world_depth",
        SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, allocationSize, nullptr);
    if (offscreen->memory < 0 ||
        sceKernelGetMemBlockBase(offscreen->memory, &offscreen->depthData) < 0 ||
        sceGxmMapMemory(offscreen->depthData, allocationSize,
            static_cast<SceGxmMemoryAttribFlags>(SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE)) < 0) return false;
    offscreen->depthMapped = true;
    if (sceGxmDepthStencilSurfaceInit(&offscreen->depth, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24,
            SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, depthWidth, offscreen->depthData, nullptr) < 0)
        return false;
    sceGxmDepthStencilSurfaceSetBackgroundDepth(&offscreen->depth, 0);

    SceGxmRenderTargetParams params{};
    params.width = width;
    params.height = height;
    params.scenesPerFrame = 1;
    params.multisampleMode = worldMsaa;
    params.driverMemBlock = -1;
    if (sceGxmCreateRenderTarget(&params, &offscreen->target) < 0) return false;

    s.offscreen = std::move(offscreen);
    s.scene = std::move(resolved);
    char details[104];
    std::snprintf(details, sizeof(details), " | scene %ux%u | stride %u px | %s",
                  width, height, stride,
                  worldMsaa == SCE_GXM_MULTISAMPLE_NONE ? "MSAA off" : "MSAA 2x");
    WriteRenderReport("GXM offscreen ready", 0, 0, details);
    return true;
}
#endif

bool UploadZone(const Zone& zone) {
    State& s = *state;
    if (s.uploaded && s.serial == zone.resourceSerial()) return true;
    s.uploaded = false;
    s.skins.clear();
    s.sprites.clear();
    if (!s.atlas) s.atlas.reset(CreateTexture(2048,2048,SCE_GXM_TEXTURE_FORMAT_U8_R));
#ifdef SK_VITA_GXM_COMBINED_LUT
    if (!s.atlas || !Resize(s.palette, kSurfacePaletteWidth, kSurfacePaletteHeight) ||
        !Resize(s.fog, 256, 256)) return false;
#else
    if (!s.atlas || !Resize(s.palette,256,128) || !Resize(s.fog,256,256)) return false;
#endif
    vita2d_texture_set_filters(s.atlas.get(),SCE_GXM_TEXTURE_FILTER_POINT,SCE_GXM_TEXTURE_FILTER_POINT);
    auto* data = static_cast<uint8_t*>(vita2d_texture_get_datap(s.atlas.get()));
    unsigned pitch = vita2d_texture_get_stride(s.atlas.get());
    std::memset(data,0,pitch*2048);
    for (int slot=0; slot<256; ++slot) {
        const auto* source = zone.textureSlotData(slot);
        for (int y=0; y<128; ++y) {
            auto* dest = data + ((slot/16)*128+y)*pitch + (slot%16)*128;
            if (source) std::memcpy(dest,source+y*128,128);
            else if (slot == zone.textureSlotCount())
                for (int x=0; x<128; ++x) dest[x]=zone.TexelAt(slot,x,y);
        }
    }
    Fill(s.palette.get(),[&](int x,int y) {
#ifdef SK_VITA_GXM_COMBINED_LUT
        if (y % 64 == kFlashRow) {
            if (y / 64 < 14 && x < 16) return Color444(FlashRamps().entry[y / 64][x]);
            return 0u;
        }
        const auto entry = SurfacePaletteAt(zone, x, y);
        return Color444(entry.rgb444, entry.opaque ? 255 : 0);
#else
        if (y>=80 && y<94 && x<16) return Color444(FlashRamps().entry[y-80][x]);
        int rung = std::clamp(y,4,63);
        return Color444(zone.PaletteColor(std::clamp(y-rung,0,3),rung<<8,x));
#endif
    });
    Fill(s.fog.get(),[&](int x,int y) {
        return Color444(zone.FogColor(y/16,(y%16)*256+x));
    });
    s.serial = zone.resourceSerial();
    s.uploaded = true;
    return true;
}
BatchArt Art(const GpuBatch& batch) {
    if (batch.kind == GpuBatch::Kind::Surface) return {state->atlas.get()};
    if (batch.model) {
        const auto key = std::make_pair(batch.model,batch.skinIndex);
        auto& skin = state->skins.try_emplace(key).first->second;
        if (!skin.texture) {
#ifdef SK_VITA_GXM_OPAQUE_MODELS
            skin.opaque = batch.model->width > 0 && batch.model->height > 0;
#endif
            auto readTexel = [&](int x,int y){
                const auto color = batch.model->TexelAt(batch.skinIndex,x,y);
#ifdef SK_VITA_GXM_OPAQUE_MODELS
                // Classify the actual upload. TexelAt supplies the chroma key
                // for invalid skins and any truncated portion of a skin.
                skin.opaque &= (color & 0xfff) != 0xf0f;
#endif
                return color & 0xfff;
            };
            auto alpha = [](unsigned color) {
#ifdef SK_VITA_GXM_SHADER_SPECIALIZATION
                if (state->useSpecialized && color == 0xf0f) return 0u;
#endif
                return 255u;
            };
#ifdef SK_VITA_GXM_HALF_EXPERIMENT
            if (state->useRgb444) {
                if (Resize(skin.texture,batch.model->width,batch.model->height,
                        false,SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_ARGB)) {
                    Fill<uint16_t>(skin.texture.get(),[&](int x,int y){
                        const auto color = readTexel(x,y);
                        return color | ((alpha(color) >> 4) << 12);
                    });
                    return {skin.texture.get(), skin.opaque};
                }
                if (!state->reportedRgb444Fallback) {
                    WriteRenderReport("GXM model skin format", 0, 0,
                                      " | ARGB4444 allocation failed | retrying RGBA8");
                    state->reportedRgb444Fallback = true;
                }
            }
#endif
            if (Resize(skin.texture,batch.model->width,batch.model->height))
                Fill(skin.texture.get(),[&](int x,int y){
                    const auto color = readTexel(x,y);
                    return Color444(color,alpha(color));
                });
        }
        return {skin.texture.get(), skin.opaque};
    }
    if (!batch.sprite) return {nullptr};
    const auto& sprite = *batch.sprite;
    auto& tex = state->sprites.try_emplace(&sprite,Empty()).first->second;
    if (!tex && Resize(tex,sprite.width,sprite.height))
        Fill(tex.get(),[&](int x,int y){
            size_t i = y*sprite.width+x;
            return sprite.opaque[i] ? Color565(sprite.pixels[i]) : 0u;
        });
    return {tex.get()};
}
}

bool Init() {
#ifdef SK_VITA_GXM_SMOOTH_SKY
    WriteRenderReport("GXM smooth sky", 0, 0,
                      SmoothSkyEnabled() ? " | bilinear wrapped UV" : " | point sampled UV");
#endif
#ifdef SK_VITA_GXM_SMOOTH_HAZE
    WriteRenderReport("GXM smooth haze", 0, 0,
                      SmoothHazeEnabled() ? " | interpolated LUT" : " | stepped LUT");
#endif
#if defined(SK_VITA_GXM_HD)
#ifndef SK_VITA_GXM_AUTOTEST
    // Read once, before the target and the fragment programs are created
    // from it. The benchmark builds skip the switch; their header says
    // MSAA2.
    if (std::ifstream("ux0:/data/shadowkey/no-gxm-msaa").good())
        worldMsaa = SCE_GXM_MULTISAMPLE_NONE;
#endif
    WriteRenderReport("GXM world MSAA", 0, 0,
                      worldMsaa == SCE_GXM_MULTISAMPLE_NONE ? " | off" : " | 2x");
#endif
#ifdef SK_VITA_GXM_DIRECT
    vita2d_init_advanced_with_msaa(kPoolBytes, worldMsaa);
#else
    vita2d_init_advanced_with_msaa(kPoolBytes,SCE_GXM_MULTISAMPLE_NONE);
#endif
    if (!vita2d_get_context() || !vita2d_get_shader_patcher()) return false;
#ifdef SK_VITA_GXM_INDEXED_WORLD
    // libvita2d's init return value does not report temporary-pool allocation.
    vita2d_pool_reset();
    const bool poolReady = vita2d_pool_memalign(16, 16) != nullptr;
    vita2d_pool_reset();
    if (!poolReady) {
        WriteRenderReport("GXM indexed staging pool allocation failed", 0, 0, " | 12 MiB");
        vita2d_fini();
        return false;
    }
#endif
    state = std::make_unique<State>();
    auto& s = *state;
#ifdef SK_VITA_GXM_INDEXED_WORLD
#ifdef SK_VITA_GXM_COMBINED_RENDER
    s.useIndexedWorld = true;
#else
    s.useIndexedWorld = std::ifstream("ux0:/data/shadowkey/gxm-indexed-world").good();
#endif
#endif
#if defined(SK_VITA_GXM_STAGED_PACK) && defined(SK_VITA_GXM_OPAQUE_MODELS) && \
    !defined(SK_VITA_GXM_COMBINED_RENDER) && !defined(SK_VITA_GXM_AUTOTEST)
    // Pack on the pool, like the A/B builds always did. Off with the empty
    // `no-gxm-staged-pack` file in the data root, which also leaves the
    // fallback on the shipping build's original one-thread pack.
    s.fuseVertexPack = !std::ifstream("ux0:/data/shadowkey/no-gxm-staged-pack").good();
    s.fastVertexPack = false;
#ifdef SK_VITA_GXM_HD
    // A startup marker: this line in the log says the binary has the staged
    // pack at all, which the per-window line alone cannot tell from an older
    // install.
    WriteRenderReport("GXM staged vertex pack build", 0, 0,
                      s.fuseVertexPack ? " | default on | BandPool pack"
                                       : " | default off");
#endif
#endif
#ifdef SK_VITA_GXM_VS_TRANSFORM
    // Startup marker: this line is the only way an installed build says it
    // projects vertices in the vertex shader rather than on the CPU.
    WriteRenderReport("GXM vertex-shader projection", 0, 0, " | on");
#endif
#ifdef SK_VITA_GXM_DEFER_PRESENT
    // The pipelined present is on unless the empty `no-gxm-defer-present`
    // file in the data root says otherwise; the startup marker is how an
    // installed build says which of the two it is running.
    s.deferPresent =
        !std::ifstream("ux0:/data/shadowkey/no-gxm-defer-present").good();
    WriteRenderReport("GXM deferred present", 0, 0,
                      s.deferPresent ? " | on | record inside the GPU window"
                                     : " | off | no-gxm-defer-present");
#endif
    auto* patcher = vita2d_get_shader_patcher();
    bool ok = s.vert.load("app0:world_v.gxp") && s.frag.load("app0:world_f.gxp");
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    const char* names[] = {"position","sampleData","tile","shading","visibility"};
    const unsigned offsets[] = {0,2,5,7,9};
    const uint8_t components[] = {2,3,2,2,1};
#else
    const char* names[] = {"position","sampleData","tile","shading"};
    const unsigned offsets[] = {0,2,5,7};
    const uint8_t components[] = {2,3,2,2};
#endif
    constexpr unsigned attrCount = sizeof(names) / sizeof(names[0]);
    SceGxmVertexAttribute attrs[attrCount]{};
    for (unsigned i=0; ok && i<attrCount; ++i) {
        auto* param = sceGxmProgramFindParameterByName(s.vert.data(),names[i]);
        if (!param) { ok=false; break; }
        attrs[i] = {0,static_cast<uint16_t>(offsets[i]*sizeof(float)),SCE_GXM_ATTRIBUTE_FORMAT_F32,
                    components[i],
                    static_cast<uint16_t>(sceGxmProgramParameterGetResourceIndex(param))};
    }
#ifdef SK_VITA_GXM_VS_TRANSFORM
    // The vertex shader's projection uniforms; Draw fills them per frame.
    const char* uniformNames[] = {"uCenterX", "uCenterY", "uScaleX", "uScaleY",
                                  "uFocalX", "uFocalY"};
    for (int i = 0; ok && i < kVsUniformCount; ++i) {
        s.vsUniform[i] = sceGxmProgramFindParameterByName(s.vert.data(), uniformNames[i]);
        if (!s.vsUniform[i]) ok = false;
    }
#endif
    SceGxmVertexStream stream{sizeof(Vertex),SCE_GXM_INDEX_SOURCE_INDEX_16BIT};
    SceGxmBlendInfo blend{};
    blend.colorMask=SCE_GXM_COLOR_MASK_ALL;
    blend.colorFunc=blend.alphaFunc=SCE_GXM_BLEND_FUNC_ADD;
    blend.colorSrc=SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
    blend.colorDst=SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.alphaSrc=SCE_GXM_BLEND_FACTOR_ONE;
    blend.alphaDst=SCE_GXM_BLEND_FACTOR_ZERO;
    if (!ok || sceGxmShaderPatcherCreateVertexProgram(patcher,s.vert.id,attrs,attrCount,&stream,1,&s.vp)<0 ||
        sceGxmShaderPatcherCreateFragmentProgram(patcher,s.frag.id,SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
            worldMsaa,&blend,s.vert.data(),&s.fp)<0) {
        std::printf("GXM world shader setup failed\n");
        Shutdown();
        return false;
    }
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    if (!s.fadeFrag.load("app0:world_f_fade.gxp") ||
        sceGxmShaderPatcherCreateFragmentProgram(patcher, s.fadeFrag.id,
            SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, worldMsaa, nullptr, s.vert.data(),
            &s.fadeFp) < 0) {
        std::printf("GXM visibility shader setup failed\n");
        Shutdown();
        return false;
    }
#endif
#ifdef SK_VITA_GXM_SHADER_SPECIALIZATION
    const bool specialize = !std::ifstream("ux0:/data/shadowkey/no-gxm-shader-specialization").good();
    // Indexed in State::Pass order. Surface, sky, clear, and eligible masked
    // models produce alpha one for all fragments that survive.
    const char* passFiles[] = {"app0:world_f_clear.gxp", "app0:world_f_sky.gxp",
                           "app0:world_f_surface.gxp", "app0:world_f_cutout.gxp",
                           "app0:world_f_billboard.gxp"};
    auto loadPasses = [&](bool half) {
        for (size_t i = 0; i < s.specialized.size(); ++i) {
            auto& shader = s.specialized[i];
            const auto pass = static_cast<State::Pass>(i);
            const auto* blendInfo = pass == State::Pass::Billboard ? &blend : nullptr;
            const char* file = passFiles[i];
#if defined(SK_VITA_GXM_HALF_EXPERIMENT) || defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
            if (half && pass == State::Pass::Surface) file = "app0:world_f_surface_half.gxp";
            if (half && pass == State::Pass::Cutout) file = "app0:world_f_cutout_half.gxp";
#endif
            if (!shader.program.load(file) ||
                sceGxmShaderPatcherCreateFragmentProgram(patcher, shader.program.id,
                    SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, worldMsaa, blendInfo, s.vert.data(), &shader.fp) != 0) {
                for (auto& partial : s.specialized) {
                    if (partial.fp) sceGxmShaderPatcherReleaseFragmentProgram(patcher, partial.fp);
                    if (partial.program.id) sceGxmShaderPatcherUnregisterProgram(patcher, partial.program.id);
                    partial = {};
                }
                return false;
            }
        }
        return true;
    };
    bool halfActive = false;
#if defined(SK_VITA_GXM_HALF_EXPERIMENT) || defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
    const bool halfRequested = specialize &&
        !std::ifstream("ux0:/data/shadowkey/no-gxm-half-shaders").good();
    halfActive = halfRequested && loadPasses(true);
    WriteRenderReport("GXM shader precision mode", 0, 0,
                      halfActive ? " | requested on | active mixed FP16/FP32" :
                      halfRequested ? " | requested on | shader unavailable, SKVU shaders selected" :
                                      " | requested off | SKVU shaders selected");
#endif
    const bool loaded = halfActive || (specialize && loadPasses(false));
    s.useSpecialized = loaded;
#if defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
    s.halfCutoutActive = halfActive;
    constexpr int cutoutSizes[] = {32, 64};
    for (size_t i = 0; loaded && i < s.cutoutUv.size(); ++i) {
        auto& shader = s.cutoutUv[i];
        char file[64];
        std::snprintf(file, sizeof(file), "app0:world_f_cutout_uv_%d_%s.gxp",
                      cutoutSizes[i], halfActive ? "half" : "full");
        if (shader.program.load(file)) {
            sceGxmShaderPatcherCreateFragmentProgram(patcher, shader.program.id,
                SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, worldMsaa, nullptr, s.vert.data(), &shader.fp);
        }
    }
#endif
    WriteRenderReport("GXM shader specialization mode", 0, 0,
                      loaded ? " | requested on | active specialized" :
                      specialize ? " | requested on | shader unavailable, SKVR baseline active" :
                                   " | requested off | SKVR baseline active");
#endif
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    const bool requested = !std::ifstream("ux0:/data/shadowkey/no-gxm-opaque-models").good();
    auto loadOpaque = [&](const char* file) {
        if (!s.opaqueFrag.load(file)) return false;
        if (sceGxmShaderPatcherCreateFragmentProgram(patcher,s.opaqueFrag.id,
                SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,worldMsaa,nullptr,s.vert.data(),&s.opaqueFp) == 0)
            return true;
        sceGxmShaderPatcherUnregisterProgram(patcher, s.opaqueFrag.id);
        s.opaqueFrag = {};
        return false;
    };
#if defined(SK_VITA_GXM_HALF_EXPERIMENT) || defined(SK_VITA_GXM_FUSED_FP16_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
    const bool halfOpaque = requested && halfActive && loadOpaque("app0:world_f_opaque_half.gxp");
    WriteRenderReport("GXM opaque shader precision mode", 0, 0,
                      halfOpaque ? " | mixed FP16/FP32" : " | SKVU shader selected");
    s.useOpaque = halfOpaque || (requested && loadOpaque("app0:world_f_opaque.gxp"));
#else
    s.useOpaque = requested && loadOpaque("app0:world_f_opaque.gxp");
#endif
    WriteRenderReport("GXM opaque mode", 0, 0,
                      s.useOpaque ? " | requested on | active on" :
                      requested ? " | requested on | shader unavailable, baseline active" :
                                  " | requested off | active off");
    // The same generic program patched with no blend unit. Every fragment
    // that survives this shader's clip writes alpha one: the palette and
    // fog LUTs hold opaque texels (the clip discards the rest) and the
    // smooth-haze rows blend only against equally opaque rows. src*1 +
    // dst*0 therefore writes exactly what the blended program writes,
    // while the hardware skips the blend work. The sprite (kind 3) is the
    // exception: it returns the batch's translucent blend as alpha, so it
    // keeps s.fp. The batch loop's program choice lives in this build
    // path, so the blendless program exists only here too.
    const bool blendlessRequested =
        !std::ifstream("ux0:/data/shadowkey/no-gxm-blendless-world").good();
    if (blendlessRequested &&
        sceGxmShaderPatcherCreateFragmentProgram(patcher, s.frag.id,
            SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, worldMsaa, nullptr,
            s.vert.data(), &s.fpNoBlend) != 0)
        s.fpNoBlend = nullptr;
    WriteRenderReport("GXM blendless world mode", 0, 0,
                      s.fpNoBlend ? " | requested on | active on" :
                      blendlessRequested ? " | requested on | unavailable, baseline active" :
                                           " | requested off | active off");
#endif
#ifdef SK_VITA_GXM_DRAW_ISOLATION
    s.skipVegetation = std::ifstream("ux0:/data/shadowkey/gxm-skip-cutout-vegetation").good();
    s.skipOpaqueModels = std::ifstream("ux0:/data/shadowkey/gxm-skip-opaque-models").good();
    char isolationMode[100];
    std::snprintf(isolationMode, sizeof(isolationMode),
                  " | skip cutout vegetation %s | skip opaque models %s",
                  s.skipVegetation ? "on" : "off", s.skipOpaqueModels ? "on" : "off");
    WriteRenderReport("GXM draw isolation mode", 0, 0, isolationMode);
#endif
#ifdef SK_VITA_GXM_HALF_EXPERIMENT
    s.useRgb444 = !std::ifstream("ux0:/data/shadowkey/no-gxm-rgb444").good();
    WriteRenderReport("GXM model skin format", 0, 0,
                      s.useRgb444 ? " | ARGB4444 preferred" : " | RGBA8");
#endif
#ifdef SK_VITA_GXM_COMBINED_LUT
    WriteRenderReport("GXM combined surface LUT", 0, 0, " | 256x1024 | palette and fog");
#endif
#ifdef SK_VITA_GXM_COMBINED_RENDER
#if defined(SK_VITA_GXM_OPTIMIZED)
    const bool combinedRequested = !std::ifstream("ux0:/data/shadowkey/no-gxm-combined-render").good();
#elif defined(SK_VITA_GXM_WORKER_GAMEPLAY_AB)
    constexpr bool combinedRequested = true;
#else
    const bool combinedRequested = std::ifstream("ux0:/data/shadowkey/gxm-combined-render").good();
#endif
    const bool combinedReady = s.cutoutUv[0].fp && s.cutoutUv[1].fp;
    s.fuseVertexPack = s.useCutoutUv = combinedRequested && combinedReady;
    WriteRenderReport("GXM combined gameplay", 0, 0,
                      !combinedRequested ? " | baseline | indexed" :
                      combinedReady ? " | fused packing and cutout UV | indexed" :
                                      " | baseline | indexed | cutout UV shader unavailable");
#endif
    std::printf("Renderer: GXM world\n");
    return true;
}
bool Active() { return state && state->fp; }
#ifdef SK_VITA_GXM_COMBINED_RENDER
bool CombinedGameplayActive() {
    return state && state->fuseVertexPack && state->useCutoutUv;
}
std::size_t GeometryScratchBytes() {
    if (!state) return 0;
    const auto& stage = state->staging;
    return stage.capacity * (sizeof(Vertex) + sizeof(uint16_t)) +
           stage.jobs.capacity() * sizeof(GeometryStaging::Job) +
           stage.draws.capacity() * sizeof(GeometryStaging::DrawChunk);
}
void ReleaseGeometryScratch() {
    // Run waits for all workers and Draw copies the staging data to the GPU pool.
    if (!state) return;
    state->staging = {};
    state->stagingZoneSerial = 0;
}
#endif
#ifdef SK_VITA_GXM_INDEXED_WORLD
void SetIndexedWorld(bool enabled) {
    if (state) state->useIndexedWorld = enabled;
}
GeometryStats LastGeometryStats() {
    return state ? state->geometryStats : GeometryStats{};
}
#endif
#ifdef SK_VITA_GXM_STATE_CACHE_AB
void SetStateCache(bool enabled) {
    if (state) state->useStateCache = enabled;
}
StateCacheStats LastStateCacheStats() {
    return state ? state->stateCacheStats : StateCacheStats{};
}
#endif
#ifdef SK_VITA_GXM_STAGED_PACK
void SetFastVertexPack(bool enabled) {
    if (state) state->fastVertexPack = enabled;
}
void SetFusedVertexPack(bool enabled) {
    if (state) {
        state->fuseVertexPack = enabled;
        state->staging.frame = nullptr;
    }
}

void PrepareGeometry(const GpuFrame& frame) {
    if (!state || !state->fuseVertexPack) return;
    ++state->packAttempts;
    const auto start = std::chrono::steady_clock::now();
    auto& stage = state->staging;
    stage.frame = nullptr;
    const size_t vertexCount = frame.vertices.size();
    size_t bytesPerVertex = sizeof(Vertex);
#ifdef SK_VITA_GXM_INDEXED_WORLD
    if (state->useIndexedWorld) bytesPerVertex += sizeof(uint16_t);
#endif
    if (vertexCount > (kPoolBytes - 1024) / bytesPerVertex) {
        state->packReject = "oversize";
        return;
    }
    if (vertexCount > stage.capacity) {
#ifdef SK_VITA_GXM_COMBINED_RENDER
        // Avoid retaining the previous zone's buffers while allocating larger ones.
        stage.vertices.reset();
        stage.indices.reset();
        stage.capacity = 0;
#endif
        std::unique_ptr<Vertex[]> vertices(new (std::nothrow) Vertex[vertexCount]);
        if (!vertices) {
            state->packReject = "alloc";
            return;
        }
#ifdef SK_VITA_GXM_INDEXED_WORLD
        std::unique_ptr<uint16_t[]> indices(new (std::nothrow) uint16_t[vertexCount]);
        if (!indices) {
            state->packReject = "alloc";
            return;
        }
        stage.indices = std::move(indices);
#endif
        stage.vertices = std::move(vertices);
        stage.capacity = vertexCount;
    }

    constexpr unsigned kJobVertexLimit = 1536;  // Keep every job triangle aligned.
    stage.jobs.clear();
#ifdef SK_VITA_GXM_INDEXED_WORLD
    stage.draws.clear();
    stage.indexed = state->useIndexedWorld;
#endif
    for (const auto& batch : frame.batches) {
        const VertexPackBatch pack(batch);
        const unsigned end = batch.firstVertex + batch.vertexCount;
        for (unsigned first = batch.firstVertex; first < end;) {
            const unsigned drawEnd = first + std::min(kDrawVertexLimit, end - first);
#ifdef SK_VITA_GXM_INDEXED_WORLD
            if (stage.indexed) stage.draws.push_back({first, 0, stage.jobs.size()});
#endif
            for (; first < drawEnd;) {
                const unsigned count = std::min(kJobVertexLimit, drawEnd - first);
                stage.jobs.push_back({first, count, pack});
                first += count;
            }
        }
    }

    const float scaleX = 2.0f / static_cast<float>(frame.width);
    const float scaleY = 2.0f / static_cast<float>(frame.height);
    auto& pool = BandPool::Shared();
    pool.Run(static_cast<int>(stage.jobs.size()), [&](int i) {
        auto& job = stage.jobs[i];
        const auto* source = frame.vertices.data() + job.first;
        auto* dest = stage.vertices.get() + job.first;
#ifdef SK_VITA_GXM_INDEXED_WORLD
        if (stage.indexed) {
            auto* indices = stage.indices.get() + job.first;
            std::array<VertexCacheEntry, kVertexCacheSize> cache{};
            unsigned uniqueCount = 0;
            for (unsigned j = 0; j < job.count; ++j) {
                const auto& vertex = source[j];
                auto& entry = cache[VertexCacheSlot(vertex)];
                if (!entry.source || !SameVertex(*entry.source, vertex)) {
                    entry = {&vertex, static_cast<uint16_t>(uniqueCount)};
                    job.pack.Pack(dest[uniqueCount++], vertex, scaleX, scaleY);
                }
                indices[j] = entry.index;
            }
            job.uniqueCount = uniqueCount;
            return;
        }
#endif
        for (unsigned j = 0; j < job.count; ++j)
            job.pack.Pack(dest[j], source[j], scaleX, scaleY);
    }, "stage");

#ifdef SK_VITA_GXM_INDEXED_WORLD
    if (stage.indexed) {
        unsigned nextVertex = 0;
        for (size_t i = 0; i < stage.draws.size(); ++i) {
            auto& draw = stage.draws[i];
            draw.packedFirst = nextVertex;
            const size_t end = i + 1 == stage.draws.size()
                ? stage.jobs.size() : stage.draws[i + 1].firstJob;
            for (size_t j = draw.firstJob; j < end; ++j) {
                auto& job = stage.jobs[j];
                job.packedFirst = nextVertex;
                job.indexBase = nextVertex - draw.packedFirst;
                nextVertex += job.uniqueCount;
            }
        }
        // Shards share one draw. Rebase each shard's indices in its original
        // triangle order. A draw has at most kDrawVertexLimit source vertices.
        pool.Run(static_cast<int>(stage.jobs.size()), [&](int i) {
            const auto& job = stage.jobs[i];
            if (!job.indexBase) return;
            auto* indices = stage.indices.get() + job.first;
            for (unsigned j = 0; j < job.count; ++j)
                indices[j] = static_cast<uint16_t>(indices[j] + job.indexBase);
        }, "rebase");
        stage.vertexCount = nextVertex;
    }
#endif
    stage.frame = &frame;
    stage.ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
    state->packPoolMs += stage.ms;
    state->packReject = "ok";
}
#endif  // SK_VITA_GXM_STAGED_PACK
// How many vertices the pool must hold: the record's linear copy when it
// exists, otherwise (parts mode, see GpuFrame::packFromParts) the sum of
// the batches' runs.
size_t FrameVertexCount(const GpuFrame& frame) {
    if (!frame.vertices.empty() || !frame.recordParts) return frame.vertices.size();
    size_t count = 0;
    for (const GpuBatch& batch : frame.batches) count += batch.vertexCount;
    return count;
}
// Parts-mode frames carry no linear vertex copy. The staged and serial
// pack paths still read one, so rebuild it here -- the old merge's cost,
// paid only when the direct pack is off (`no-gxm-staged-pack`).
void MaterializeRecordParts(GpuFrame& frame) {
    if (!frame.recordParts || !frame.vertices.empty()) return;
    frame.vertices.reserve(FrameVertexCount(frame));
    for (size_t b = 0; b < frame.batches.size(); ++b) {
        const GpuBatch& batch = frame.batches[b];
        const auto& part = (*frame.recordParts)[frame.batchSourcePart[b]];
        const auto first = static_cast<std::ptrdiff_t>(frame.batchSourceFirst[b]);
        frame.vertices.insert(frame.vertices.end(),
                              part.vertices.begin() + first,
                              part.vertices.begin() + first + batch.vertexCount);
    }
}
#ifdef SK_VITA_GXM_DIRECT_PACK
// Bring one line the pack is about to touch into the cache ahead of time.
// GCC and Clang map this to PLD/PLDW on the Vita; MSVC has no equivalent
// and the Windows builds measure nothing here, so the call drops out.
inline void PrefetchLine(const void* address, bool forWrite) {
#if defined(__GNUC__)
    __builtin_prefetch(address, forWrite ? 1 : 0, 3);
#else
    (void)address;
    (void)forWrite;
#endif
}
// Pack the frame straight into `dest` -- the frame's own pool buffer, already
// allocated below the wait -- on the pool's workers: one pass over the
// vertices instead of a heap pack plus a copy into video memory. The jobs and
// their packing are PrepareGeometry's, minus the staging buffer the copy
// needed; the indexed path keeps its staging (the dedup compaction has to
// know every shard's unique count before anything can be placed), so this is
// only ever called with `useIndexedWorld` off.
void PackInto(const GpuFrame& frame, Vertex* dest) {
    if (!state || !dest) return;
    auto& stage = state->staging;
    ++state->packAttempts;
    const auto start = std::chrono::steady_clock::now();
    constexpr unsigned kJobVertexLimit = 1536;  // Keep every job triangle aligned.
    stage.jobs.clear();
    unsigned long long packed = 0;
    for (size_t b = 0; b < frame.batches.size(); ++b) {
        const auto& batch = frame.batches[b];
        const VertexPackBatch pack(batch);
        // Parts mode: `first` indexes the chunk part the batch's run came
        // from and the output lands at the batch's linear first; on the
        // copied path both are the batch's own firstVertex.
        const unsigned part = frame.recordParts ? frame.batchSourcePart[b] : 0;
        const unsigned srcFirst = frame.recordParts ? frame.batchSourceFirst[b]
                                                    : batch.firstVertex;
        const unsigned dstFirst = batch.firstVertex;
        const unsigned end = srcFirst + batch.vertexCount;
        for (unsigned first = srcFirst; first < end; first += kJobVertexLimit) {
            const unsigned count = std::min(kJobVertexLimit, end - first);
            stage.jobs.push_back({first, count, pack,
                                  dstFirst + (first - srcFirst), part});
            packed += count;
        }
    }
    const float scaleX = 2.0f / static_cast<float>(frame.width);
    const float scaleY = 2.0f / static_cast<float>(frame.height);
    BandPool::Shared().Run(static_cast<int>(stage.jobs.size()), [&](int i) {
        const auto& job = stage.jobs[i];
        const GpuVertex* source = frame.recordParts
            ? (*frame.recordParts)[job.part].vertices.data() + job.first
            : frame.vertices.data() + job.first;
        Vertex* out = dest + job.dstFirst;
        // Both streams land on cold lines -- the pool region was just reset
        // and the part arenas were written earlier in the frame -- so each
        // store waits out a write-allocate linefill and each load a miss the
        // loop's dependency chain cannot hide. Touching the lines well
        // ahead lets the refill run under Pack's arithmetic; only
        // addresses move, so the packed bytes are exactly what they were.
        constexpr unsigned kPrefetchAhead = 32;
        for (unsigned j = 0; j < job.count; ++j) {
            if (j + kPrefetchAhead < job.count) {
                PrefetchLine(source + j + kPrefetchAhead, /*forWrite=*/false);
                PrefetchLine(out + j + kPrefetchAhead, /*forWrite=*/true);
            }
            job.pack.Pack(out[j], source[j], scaleX, scaleY);
        }
    }, "pack");
    state->packPoolMs += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
    if (!stage.jobs.empty()) {
        // Read before anything else can run another Run: this pack's own
        // job time, against the wall above, is its average thread count.
        const auto last = BandPool::Shared().lastRun();
        state->packJobMs += last.jobUs / 1000.0;
        state->packVerts += packed;
        state->packJobs += stage.jobs.size();
    }
    state->packReject = "direct";
#ifdef SK_VITA_GXM_INDEXED_WORLD
    state->geometryStats.vertices = static_cast<unsigned>(frame.vertices.size());
    state->geometryStats.bytes = static_cast<unsigned>(frame.vertices.size() * sizeof(Vertex));
#endif
}
#endif  // SK_VITA_GXM_DIRECT_PACK
// The A/B hooks below read State members (`skipVegetation`, `frameTiming`)
// that only the A/B builds declare, so they keep their own guard.
#if defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER)
void SetSkipVegetation(bool enabled) {
    if (state) state->skipVegetation = enabled;
}
#if defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
void SetCutoutUv(bool enabled) {
#ifdef SK_VITA_GXM_SHADER_SPECIALIZATION
    if (state) state->useCutoutUv = enabled;
#else
    (void)enabled;
#endif
}
#endif
FrameTiming LastFrameTiming() {
    return state ? state->frameTiming : FrameTiming{};
}
#endif
void Shutdown() {
    if (!state) return;
    vita2d_wait_rendering_done();
    auto* p=vita2d_get_shader_patcher();
#ifdef SK_VITA_GXM_SHADER_SPECIALIZATION
#if defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
    for (auto& shader : state->cutoutUv) {
        if (shader.fp) sceGxmShaderPatcherReleaseFragmentProgram(p, shader.fp);
        if (shader.program.id) sceGxmShaderPatcherUnregisterProgram(p, shader.program.id);
    }
#endif
    for (auto& shader : state->specialized) {
        if (shader.fp) sceGxmShaderPatcherReleaseFragmentProgram(p, shader.fp);
        if (shader.program.id) sceGxmShaderPatcherUnregisterProgram(p, shader.program.id);
    }
#endif
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    if (state->fadeFp) sceGxmShaderPatcherReleaseFragmentProgram(p,state->fadeFp);
    if (state->fadeFrag.id) sceGxmShaderPatcherUnregisterProgram(p,state->fadeFrag.id);
    if (state->opaqueFp) sceGxmShaderPatcherReleaseFragmentProgram(p,state->opaqueFp);
    if (state->opaqueFrag.id) sceGxmShaderPatcherUnregisterProgram(p,state->opaqueFrag.id);
    if (state->fpNoBlend) sceGxmShaderPatcherReleaseFragmentProgram(p,state->fpNoBlend);
#endif
    if (state->fp) sceGxmShaderPatcherReleaseFragmentProgram(p,state->fp);
    if (state->vp) sceGxmShaderPatcherReleaseVertexProgram(p,state->vp);
    if (state->frag.id) sceGxmShaderPatcherUnregisterProgram(p,state->frag.id);
    if (state->vert.id) sceGxmShaderPatcherUnregisterProgram(p,state->vert.id);
    std::printf("GXM world frames: %u, software fallbacks: %u\n",state->drawn,state->failed);
    state.reset();
    vita2d_fini();
}
bool Draw(GpuFrame& frame) {
    auto& s = *state;
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    const auto frameStart = State::OpaqueClock::now();
#endif
#ifdef SK_VITA_GXM_COMBINED_RENDER
    if (s.stagingZoneSerial != frame.zone->resourceSerial()) {
        const bool changingZone = s.stagingZoneSerial != 0;
        const auto scratchBefore = static_cast<unsigned>(GeometryScratchBytes());
        ReleaseGeometryScratch();
        s.stagingZoneSerial = frame.zone->resourceSerial();
        if (changingZone) {
            char detail[64];
            std::snprintf(detail, sizeof(detail), " | bytes before %u | bytes after %u",
                          scratchBefore, static_cast<unsigned>(GeometryScratchBytes()));
            WriteRenderReport("GXM draw zone scratch release", 0, 0, detail);
        }
    }
#endif
#if defined(SK_VITA_GXM_STAGED_PACK)
    // The shipping build packs straight into the pool below -- one pass, no
    // staging -- and only falls back to the staging comparison when the frame
    // is indexed (the dedup compaction needs the scratch buffer first) or when
    // the empty `no-gxm-staged-pack` file says so. If a frame cannot stage
    // (allocation, an oversized frame), `staged` stays false and Draw packs
    // on this thread exactly as before.
    auto& stage = s.staging;
    bool staged = false;
    bool directPack = false;
#ifdef SK_VITA_GXM_DIRECT_PACK
    directPack = s.fuseVertexPack;
#ifdef SK_VITA_GXM_INDEXED_WORLD
    directPack = directPack && !s.useIndexedWorld;
#endif
#endif
    if (directPack) {
        stage.frame = nullptr;
        ++s.packStaged;
    } else {
        MaterializeRecordParts(frame);
        PrepareGeometry(frame);
        staged = stage.frame == &frame;
        stage.frame = nullptr;
#ifdef SK_VITA_GXM_INDEXED_WORLD
        if (staged && stage.indexed != s.useIndexedWorld) s.packReject = "indexed";
        staged = staged && stage.indexed == s.useIndexedWorld;
#endif
        if (staged) ++s.packStaged;
    }
#if defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER)
    s.frameTiming = {};
    if (staged) s.frameTiming.geometryStageMs = stage.ms;
#endif
#endif
#ifdef SK_VITA_GXM_INDEXED_WORLD
    s.geometryStats = {};
    s.indexedDraws.clear();
#endif
#ifdef SK_VITA_GXM_STATE_CACHE_AB
    s.stateCacheStats = {};
#endif
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    s.drawReady = false;
#endif
#ifdef SK_VITA_GXM_DIRECT
    const auto reuseStart = State::Clock::now();
#endif
#ifdef SK_VITA_GXM_COMBINED_RENDER
    const auto reuseBegin = State::OpaqueClock::now();
#endif
#ifdef SK_VITA_GXM_DEFER_PRESENT
    // PresentEnd already drained the GPU before this Draw: the deferred
    // present runs between the record and here, and the pack below writes
    // past the display's own pool region instead of over it.
#else
    vita2d_wait_rendering_done();
#endif
#ifdef SK_VITA_GXM_DIRECT
    s.stages[0] += std::chrono::duration<double, std::milli>(State::Clock::now() - reuseStart).count();
#endif
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    const auto reuseDone = State::OpaqueClock::now();
#endif
    ++s.failed;
    s.sceneWidth = frame.width;
    // A linear GXM colour surface needs an eight-pixel aligned stride.
#if defined(SK_VITA_GXM_DIRECT)
    if (!UploadZone(*frame.zone)) return false;
    if (!s.drawn) {
        char details[104];
        std::snprintf(details, sizeof(details), " | viewport %ux%u | display stride 1024 px | %s"
#ifdef SK_VITA_GXM_DIRECT_NO_FULLSCREEN_CLEAR
                      " | viewport and bars clear"
#endif
                      , unsigned(frame.width), unsigned(frame.height),
                      worldMsaa == SCE_GXM_MULTISAMPLE_NONE ? "MSAA off" : "MSAA 2x");
        WriteRenderReport("GXM direct display world", 0, 0, details);
    }
#elif defined(SK_VITA_GXM_HD)
    if (!ResizeOffscreen(s, frame.width, frame.height) || !UploadZone(*frame.zone)) return false;
#else
    if (!Resize(s.scene,(frame.width+7)&~7,frame.height,true) || !UploadZone(*frame.zone)) return false;
#endif
    // Reused across frames; the fill below rewrites every entry, so only
    // the capacity needs to track the batch count.
    auto& art = s.art;
    art.clear();
    art.reserve(frame.batches.size());
#if defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER) || \
    defined(SK_VITA_GXM_OPAQUE_MODELS)
    const auto artStart = State::OpaqueClock::now();
#endif
    for (const auto& batch : frame.batches) {
        art.push_back(Art(batch));
        if (!art.back().texture) return false;
    }
#if defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER) || \
    defined(SK_VITA_GXM_OPAQUE_MODELS)
    const auto artDone = State::OpaqueClock::now();
#endif
#ifdef SK_VITA_GXM_DEFER_PRESENT
    // No reset: the cursor sits just past the display region PresentEnd
    // allocated, and the scene that last read this pack's region was
    // drained by that same PresentEnd. PresentEnd resets the pool for the
    // display once the GPU is done with everything before it.
#else
    vita2d_pool_reset();
#endif
    const size_t vertexCount = FrameVertexCount(frame);
    const size_t vertexBytes = vertexCount * sizeof(Vertex);
    size_t bytes = vertexBytes;
#ifdef SK_VITA_GXM_INDEXED_WORLD
    const size_t indexBytes = s.useIndexedWorld ? frame.vertices.size() * sizeof(uint16_t) : 0;
    bytes += indexBytes;
#endif
    if (bytes+1024 > vita2d_pool_free_space()) return false;
    auto* vertices = static_cast<Vertex*>(vita2d_pool_memalign(bytes ? bytes : sizeof(Vertex),16));
    if (!vertices) return false;
    auto packFrame = [&](auto fast) {
        const float scaleX = 2.0f / static_cast<float>(frame.width);
        const float scaleY = 2.0f / static_cast<float>(frame.height);
#ifdef SK_VITA_GXM_INDEXED_WORLD
        if (s.useIndexedWorld) {
            auto* nextVertex = vertices;
            // Reserve the worst-case vertex region so both streams can be written
            // directly to GPU memory. Only the compacted prefix is used for draws.
            auto* nextIndex = reinterpret_cast<uint16_t*>(vertices + frame.vertices.size());
            for (const auto& b : frame.batches) {
                VertexPackBatch pack(b);
                for (unsigned j = 0; j < b.vertexCount;) {
                    const unsigned count = std::min(kDrawVertexLimit, b.vertexCount - j);
                    auto* chunkVertices = nextVertex;
                    s.indexedDraws.push_back({chunkVertices, nextIndex});
                    std::array<VertexCacheEntry, kVertexCacheSize> cache{};
                    for (unsigned k = 0; k < count; ++k) {
                        const auto& v = frame.vertices[b.firstVertex + j + k];
                        auto& entry = cache[VertexCacheSlot(v)];
                        // Vertex attributes must compare bit-for-bit. A cache
                        // collision only leads to packing the vertex again.
                        bool matches = false;
                        if (entry.source) {
                            if constexpr (decltype(fast)::value)
                                matches = SameVertex(*entry.source, v);
                            else
                                matches = std::memcmp(entry.source, &v, sizeof(v)) == 0;
                        }
                        if (!matches) {
                            entry = {&v, static_cast<uint16_t>(nextVertex - chunkVertices)};
                            if constexpr (decltype(fast)::value)
                                pack.Pack(*nextVertex, v, scaleX, scaleY);
                            else
                                *nextVertex = PackVertex(v, scaleX, scaleY);
                            ++nextVertex;
                        }
                        *nextIndex++ = entry.index;
                    }
                    j += count;
                }
            }
            s.geometryStats.vertices = static_cast<unsigned>(nextVertex - vertices);
            s.geometryStats.bytes = s.geometryStats.vertices * sizeof(Vertex) + indexBytes;
        } else
#endif
        {
            for (const auto& b : frame.batches) {
                VertexPackBatch pack(b);
                for (unsigned i = b.firstVertex; i < b.firstVertex + b.vertexCount; ++i) {
                    if constexpr (decltype(fast)::value)
                        pack.Pack(vertices[i], frame.vertices[i], scaleX, scaleY);
                    else
                        vertices[i] = PackVertex(frame.vertices[i], scaleX, scaleY);
                }
            }
#ifdef SK_VITA_GXM_INDEXED_WORLD
            s.geometryStats.vertices = static_cast<unsigned>(frame.vertices.size());
            s.geometryStats.bytes = static_cast<unsigned>(vertexBytes);
#endif
        }
    };
#if defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER) || \
    defined(SK_VITA_GXM_OPAQUE_MODELS)
    const auto fillStart = State::OpaqueClock::now();
#endif
#ifdef SK_VITA_GXM_DIRECT_PACK
    if (directPack) {
        PackInto(frame, vertices);
    } else
#endif
#ifdef SK_VITA_GXM_STAGED_PACK
    if (staged) {
#ifdef SK_VITA_GXM_INDEXED_WORLD
        if (s.useIndexedWorld) {
            auto* indices = reinterpret_cast<uint16_t*>(vertices + frame.vertices.size());
            for (const auto& draw : stage.draws)
                s.indexedDraws.push_back({vertices + draw.packedFirst, indices + draw.first});
            for (const auto& job : stage.jobs)
                std::memcpy(vertices + job.packedFirst, stage.vertices.get() + job.first,
                            job.uniqueCount * sizeof(Vertex));
            if (indexBytes) std::memcpy(indices, stage.indices.get(), indexBytes);
            s.geometryStats.vertices = stage.vertexCount;
            s.geometryStats.bytes = stage.vertexCount * sizeof(Vertex) + indexBytes;
        } else
#endif
        {
            if (vertexBytes) std::memcpy(vertices, stage.vertices.get(), vertexBytes);
#ifdef SK_VITA_GXM_INDEXED_WORLD
            s.geometryStats.vertices = static_cast<unsigned>(frame.vertices.size());
            s.geometryStats.bytes = static_cast<unsigned>(vertexBytes);
#endif
        }
    } else
#endif
    if (s.fastVertexPack)
        packFrame(std::true_type{});
    else
        packFrame(std::false_type{});
#if defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER) || \
    defined(SK_VITA_GXM_OPAQUE_MODELS)
    const auto fillDone = State::OpaqueClock::now();
#endif
#ifdef SK_VITA_GXM_HD
    auto* clear = static_cast<Vertex*>(vita2d_pool_memalign(3 * sizeof(Vertex), 16));
    if (!clear) return false;
    const auto background = Color565(frame.background565);
    constexpr float corners[3][2] = {{-1, -1}, {-1, 3}, {3, -1}};
    for (unsigned i = 0; i < 3; ++i) {
#ifdef SK_VITA_GXM_VS_TRANSFORM
        // world_v.cg projects view space, so solve each NDC corner back:
        // with invW = 1, right = ndcX * width / (2*focalX) and up = ndcY
        // * height / (2*focalY) land on this exact corner again. That
        // invW rides uvw.z; the clear's depth mark is now the negative
        // tile.x the vertex shader tests -- the fragment side recognizes
        // the draw by its kind uniform instead, and the background color
        // is the clearColor uniform both read.
        clear[i] = {{corners[i][0] * frame.width / (2.0f * frame.focalX),
                     corners[i][1] * frame.height / (2.0f * frame.focalY)},
                    {0, 0, 1}, {-1, 0}, {0, 0}};
#else
        // uvw.z is zero, so the depth the shader forms (uvw.z * 0.018)
        // stays the zero the clear has always written.
        clear[i] = {{corners[i][0], corners[i][1]}, {0, 0, 0}, {-1, 0}, {0, 0}};
#endif
    }
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    const auto submitStart = State::OpaqueClock::now();
    s.frameModelBatches = s.frameEligibleBatches = s.frameOpaqueBatches = 0;
    s.frameModelTris = s.frameEligibleTris = s.frameOpaqueTris = 0;
#ifdef SK_VITA_GXM_DRAW_ISOLATION
    s.isolationFrame = {};
#endif
#endif
    auto* ctx = vita2d_get_context();
#ifdef SK_VITA_GXM_DIRECT
    vita2d_start_drawing_advanced(nullptr, 0);
    s.displaySceneOpen = true;
#ifndef SK_VITA_GXM_DIRECT_NO_FULLSCREEN_CLEAR
    sceGxmSetViewport(ctx, 480, 480, 272, -272, 0.5f, 0.5f);
    sceGxmSetFrontDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
    vita2d_set_clear_color(0xff000000);
    vita2d_clear_screen();
#endif
#else
    if (sceGxmBeginScene(ctx, 0, s.offscreen->target, nullptr, nullptr, nullptr,
                         &s.offscreen->color, &s.offscreen->depth) < 0) return false;
#endif
#else
    sceGxmDepthStencilSurfaceSetBackgroundDepth(&s.scene->gxm_sfd,0);
    vita2d_set_clear_color(Color565(frame.background565));
    vita2d_start_drawing_advanced(s.scene.get(),0);
    auto* ctx=vita2d_get_context();
#endif
#ifdef SK_VITA_GXM_STATE_CACHE_AB
    // These values belong to this world pass. libvita2d also uses this context.
    std::optional<SceGxmDepthFunc> depthFunc;
    std::optional<SceGxmDepthWriteMode> depthWrite;
    const SceGxmTexture* fragmentTexture = nullptr;
    const auto skipRepeated = [&](bool repeated) {
        if (!repeated) return false;
        if (s.useStateCache) {
            ++s.stateCacheStats.avoided;
            return true;
        }
        ++s.stateCacheStats.repeated;
        return false;
    };
#endif
    const auto setDepthFunc = [&](SceGxmDepthFunc func) {
#ifdef SK_VITA_GXM_STATE_CACHE_AB
        if (skipRepeated(depthFunc == func)) return;
        depthFunc = func;
#endif
        sceGxmSetFrontDepthFunc(ctx, func);
    };
    const auto setDepthWrite = [&](SceGxmDepthWriteMode mode) {
#ifdef SK_VITA_GXM_STATE_CACHE_AB
        if (skipRepeated(depthWrite == mode)) return;
        depthWrite = mode;
#endif
        sceGxmSetFrontDepthWriteEnable(ctx, mode);
    };
    const auto setFragmentTexture = [&](const SceGxmTexture* texture) {
#ifdef SK_VITA_GXM_STATE_CACHE_AB
        if (skipRepeated(fragmentTexture == texture)) return;
        fragmentTexture = sceGxmSetFragmentTexture(ctx, 0, texture) >= 0 ? texture : nullptr;
#else
        sceGxmSetFragmentTexture(ctx, 0, texture);
#endif
    };
    setDepthFunc(SCE_GXM_DEPTH_FUNC_ALWAYS);
    setDepthWrite(SCE_GXM_DEPTH_WRITE_DISABLED);
#ifndef SK_VITA_GXM_HD
    vita2d_clear_screen();
#ifdef SK_VITA_GXM_STATE_CACHE_AB
    depthFunc.reset();
    depthWrite.reset();
#endif
#endif
#ifdef SK_VITA_GXM_DIRECT
    const auto viewport = FitPreservingAspect(960, 544, frame.width, frame.height);
    sceGxmSetViewport(ctx, viewport.x + viewport.width * 0.5f, viewport.width * 0.5f,
                      viewport.y + viewport.height * 0.5f, -viewport.height * 0.5f, 0, 1);
#else
    sceGxmSetViewport(ctx,frame.width*0.5f,frame.width*0.5f,frame.height*0.5f,-frame.height*0.5f,0,1);
#endif
    sceGxmSetCullMode(ctx,SCE_GXM_CULL_NONE);
    sceGxmSetVertexProgram(ctx,s.vp);
#ifdef SK_VITA_GXM_VS_TRANSFORM
    // world_v.cg projects view space with these six scalars -- the same
    // center, 2/size and focal the CPU projection used to apply. One
    // reserve covers the clear and every batch below, the way libvita2d
    // reserves before its own draws.
    {
        void* uniformBuffer = nullptr;
        if (sceGxmReserveVertexDefaultUniformBuffer(ctx, &uniformBuffer) < 0 ||
            !uniformBuffer)
            return false;
        const float values[kVsUniformCount] = {
            frame.width * 0.5f, frame.height * 0.5f,
            2.0f / frame.width, 2.0f / frame.height,
            frame.focalX, frame.focalY};
        for (int i = 0; i < kVsUniformCount; ++i)
            sceGxmSetUniformDataF(uniformBuffer, s.vsUniform[i], 0, 1, &values[i]);
    }
#endif
    // The fragment program bound on this context. The clear binds it below,
    // the batch loop rebinds it per program switch, and every draw rewrites
    // its uniforms through UniformsFor(currentFp).
    auto* currentFp = s.fp;
#ifdef SK_VITA_GXM_SHADER_SPECIALIZATION
    if (s.useSpecialized)
        currentFp = s.Fragment(State::Pass::Clear);
    sceGxmSetFragmentProgram(ctx,currentFp);
#else
    sceGxmSetFragmentProgram(ctx,s.fp);
#endif
    sceGxmSetFragmentTexture(ctx,1,&s.palette->gxm_tex);
    sceGxmSetFragmentTexture(ctx,2,&s.fog->gxm_tex);
    bool ok=true;
#ifdef SK_VITA_GXM_HD
    // Use the 2x world fragment program to clear this target. The libvita2d
    // display clear program remains single-sampled.
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    // The clear shader branch has no texture read. Give Vita3K the same
    // RGBA first binding in both A/B modes for the shared generic shader.
    setFragmentTexture(&s.palette->gxm_tex);
#else
    setFragmentTexture(&s.atlas->gxm_tex);
#endif
#ifdef SK_VITA_GXM_DIRECT
    // The display target owns its depth surface. Clear our viewport to the
    // far depth explicitly before the world's reversed depth test.
    setDepthWrite(SCE_GXM_DEPTH_WRITE_ENABLED);
#endif
    // The clear's kind mark and background color are uniforms now; the
    // three vertices carry position and depth only.
    const float clearRgba[4] = {
        float(background & 255) / 255, float((background >> 8) & 255) / 255,
        float((background >> 16) & 255) / 255, 1};
    if (const auto* uniforms = s.UniformsFor(currentFp))
        ok = SetWorldUniforms(ctx, *uniforms, -1.0f, nullptr, 1.0f, -1.0f, clearRgba);
    sceGxmSetVertexStream(ctx, 0, clear);
    ok = ok && sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16,
                          vita2d_get_linear_indices(), 3) >= 0;
#endif
#ifdef SK_VITA_GXM_INDEXED_WORLD
    auto indexedDraw = s.indexedDraws.begin();
#endif
    for (size_t i=0; ok && i<frame.batches.size(); ++i) {
        const auto& b=frame.batches[i];
        bool sky=b.kind==GpuBatch::Kind::Sky;
        setDepthFunc(sky ? SCE_GXM_DEPTH_FUNC_ALWAYS : SCE_GXM_DEPTH_FUNC_GREATER);
        setDepthWrite(sky ? SCE_GXM_DEPTH_WRITE_DISABLED : SCE_GXM_DEPTH_WRITE_ENABLED);
#ifdef SK_VITA_GXM_OPAQUE_MODELS
        const bool model = b.kind == GpuBatch::Kind::Model;
        // Flash rows 0..13, like the fog texture, always return alpha one.
        const bool eligible = model && art[i].opaque && b.flashLevel < 14;
        const bool partial = model && b.hasPartialVisibility;
        const bool opaque = s.useOpaque && eligible && !partial;
#if defined(SK_VITA_GXM_DRAW_ISOLATION) || defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER)
        const bool vegetation = model && b.model && !art[i].opaque &&
                                b.flashLevel < 14 && IsVegetation(*b.model);
#ifdef SK_VITA_GXM_DRAW_ISOLATION
        const bool skipDraw = (vegetation && s.skipVegetation) || (eligible && s.skipOpaqueModels);
#else
        const bool skipDraw = vegetation && s.skipVegetation;
#endif
#if defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER)
        if (vegetation) {
            ++s.frameTiming.vegetationBatches;
            s.frameTiming.vegetationTriangles += b.vertexCount / 3;
        }
#endif
#ifdef SK_VITA_GXM_DRAW_ISOLATION
        if (vegetation || eligible) {
            auto& counts = s.isolationFrame[vegetation ? 0 : 1];
            const unsigned tris = b.vertexCount / 3;
            ++counts.eligibleBatches;
            counts.eligibleTris += tris;
            counts.skippedBatches += skipDraw;
            counts.skippedTris += skipDraw ? tris : 0;
        }
#endif
        const bool opaqueSubmitted = opaque && !skipDraw;
#else
        const bool opaqueSubmitted = opaque;
#endif
        s.frameModelBatches += model;
        s.frameEligibleBatches += eligible;
        s.frameOpaqueBatches += opaqueSubmitted;
        s.frameModelTris += model ? b.vertexCount / 3 : 0;
        s.frameEligibleTris += eligible ? b.vertexCount / 3 : 0;
        s.frameOpaqueTris += opaqueSubmitted ? b.vertexCount / 3 : 0;
        // Only the sprite needs the blend unit: its surviving fragments
        // carry the batch's translucent alpha, while every other kind's
        // carry one (see the blendless program in Init), so the blendless
        // program renders them with identical output. A smooth-haze
        // surface can lerp two palette rows across the clip, so it keeps
        // the blended program.
        const bool blendNeeded = b.kind == GpuBatch::Kind::Billboard ||
                                 (b.kind == GpuBatch::Kind::Surface &&
                                  SmoothHazeEnabled());
        auto* fp = opaque ? s.opaqueFp
                          : (blendNeeded || !s.fpNoBlend ? s.fp : s.fpNoBlend);
#ifdef SK_VITA_GXM_SHADER_SPECIALIZATION
        if (s.useSpecialized && !partial) {
            switch (b.kind) {
            case GpuBatch::Kind::Surface:
                fp = s.Fragment(State::Pass::Surface);
                break;
            case GpuBatch::Kind::Sky:
                fp = s.Fragment(State::Pass::Sky);
                break;
            case GpuBatch::Kind::Billboard:
                fp = s.Fragment(State::Pass::Billboard);
                break;
            case GpuBatch::Kind::Model:
                if (!art[i].opaque && b.flashLevel < 14) {
                    fp = s.Fragment(State::Pass::Cutout);
#if defined(SK_VITA_GXM_PACK_FOLIAGE_AB) || defined(SK_VITA_GXM_COMBINED_RENDER)
                    if (s.useCutoutUv && vegetation && !skipDraw && b.model->width == b.model->height) {
                        const int size = b.model->width;
                        if (size == 32 || size == 64) {
                            if (auto* faster = s.cutoutUv[size == 64].fp) {
                                fp = faster;
                                if (s.halfCutoutActive) ++s.frameTiming.halfCutoutUvBatches;
                                ++s.frameTiming.cutoutUvBatches;
                                s.frameTiming.cutoutUvTriangles += b.vertexCount / 3;
                            }
                        }
                    }
                    if (!skipDraw && s.halfCutoutActive && fp == s.Fragment(State::Pass::Cutout))
                        ++s.frameTiming.halfCutoutBatches;
#endif
                }
                break;
            }
        }
#endif
        if (partial) fp = s.fadeFp;
        if (fp != currentFp) {
            sceGxmSetFragmentProgram(ctx, fp);
            currentFp = fp;
#ifdef SK_VITA_GXM_STATE_CACHE_AB
            fragmentTexture = nullptr;
#endif
        }
#endif
        // The batch constants left the vertex stream: kind, model size,
        // sprite blend and hit-flash row reach the fragment program as
        // uniforms, rewritten per batch against the program now bound.
        if (const auto* uniforms = s.UniformsFor(currentFp)) {
            const VertexPackBatch values(b);
            const float modelSize[2] = {values.modelWidth, values.modelHeight};
            if (!SetWorldUniforms(ctx, *uniforms, values.kind, modelSize,
                                  values.blend, values.flash, nullptr))
                ok = false;
        }
        setFragmentTexture(&art[i].texture->gxm_tex);
        for (unsigned j=0; j<b.vertexCount && ok;) {
            const unsigned count = std::min(kDrawVertexLimit, b.vertexCount - j);
            const Vertex* stream = vertices + b.firstVertex + j;
            const uint16_t* indices = vita2d_get_linear_indices();
#ifdef SK_VITA_GXM_INDEXED_WORLD
            if (s.useIndexedWorld) {
                stream = indexedDraw->vertices;
                indices = indexedDraw->indices;
                ++indexedDraw;
            }
#endif
            sceGxmSetVertexStream(ctx,0,stream);
#if defined(SK_VITA_GXM_DRAW_ISOLATION) || defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER)
            if (!skipDraw)
#endif
            {
                ok = sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16,
                                indices, count) >= 0;
#ifdef SK_VITA_GXM_INDEXED_WORLD
                if (ok) {
                    ++s.geometryStats.drawCalls;
                    s.geometryStats.indices += count;
                }
#endif
            }
            j+=count;
        }
    }
    setDepthFunc(SCE_GXM_DEPTH_FUNC_ALWAYS);
    setDepthWrite(SCE_GXM_DEPTH_WRITE_DISABLED);
#if defined(SK_VITA_GXM_DIRECT)
    if (!ok) {
        vita2d_end_drawing();
        s.displaySceneOpen = false;
    }
#elif defined(SK_VITA_GXM_HD)
#if defined(SK_VITA_GXM_PROBE_CULL) || defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER)
    const auto worldEndStart = State::OpaqueClock::now();
#endif
    if (sceGxmEndScene(ctx, nullptr, nullptr) < 0) ok = false;
    // The submitted scene owns its textures and pool vertices until Present.
    // The CPU may rebuild the underlay and HUD before waiting for the resolve.
#else
    vita2d_end_drawing();
    vita2d_wait_rendering_done();
#endif
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    if (ok) {
        const auto end = State::OpaqueClock::now();
        const auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
#ifdef SK_VITA_GXM_COMBINED_RENDER
        s.frameStages[0] = ms(reuseDone - reuseBegin);
        s.frameStages[1] = ms((submitStart - reuseDone) + (reuseBegin - frameStart));
#else
        s.frameStages[0] = ms(reuseDone - frameStart);
        s.frameStages[1] = ms(submitStart - reuseDone);
#endif
        s.frameStages[2] = ms(end - submitStart);
        s.prepZoneMs = ms(artStart - reuseDone);
        s.prepArtMs = ms(artDone - artStart);
        s.prepPackMs = ms(submitStart - artDone);
        s.prepFillMs = ms(fillDone - fillStart);
#if defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER)
        s.frameTiming.priorWaitMs = s.frameStages[0];
        s.frameTiming.worldArtMs = ms(artDone - reuseDone);
        s.frameTiming.vertexPackMs = ms(submitStart - artDone);
        s.frameTiming.worldDrawMs = ms(worldEndStart - submitStart);
        s.frameTiming.worldEndMs = ms(end - worldEndStart);
#endif
#if defined(SK_VITA_GXM_PROBE_CULL) || defined(SK_VITA_GXM_COMBINED_RENDER)
#ifdef SK_VITA_GXM_COMBINED_RENDER
        MeasureFrameStage(FrameStage::PriorWait, reuseDone - reuseBegin);
        MeasureFrameStage(FrameStage::Prepare, (submitStart - reuseDone) + (reuseBegin - frameStart));
#else
        MeasureFrameStage(FrameStage::PriorWait, reuseDone - frameStart);
        MeasureFrameStage(FrameStage::Prepare, submitStart - reuseDone);
#endif
        MeasureFrameStage(FrameStage::WorldDraw, worldEndStart - submitStart);
        MeasureFrameStage(FrameStage::WorldEnd, end - worldEndStart);
#endif
        s.drawReady = true;
    }
#endif
    if (ok) { --s.failed; ++s.drawn; }
    return ok;
}
// The present runs in two phases. PresentBegin's half ends at the overlay
// fill; PresentEnd's half drains the GPU, records the display and swaps.
// Present (menus, the software fallback) runs both halves back to back,
// which is what the single-function present always did. The gameplay path
// calls them apart under SK_VITA_GXM_DEFER_PRESENT, so the next frame's
// record runs inside the GPU's render window instead of after its wait.
static bool PresentPhase(const Backbuffer* layer, const Backbuffer* under, bool coveredHud,
                         bool begin);
bool Present(const Backbuffer& layer, const Backbuffer* under, bool coveredHud) {
    PresentPhase(nullptr, nullptr, false, false);
    if (!PresentPhase(&layer, under, coveredHud, true)) return false;
    return PresentPhase(nullptr, nullptr, false, false);
}
#ifdef SK_VITA_GXM_DEFER_PRESENT
bool PresentBegin(const Backbuffer& layer, const Backbuffer* under, bool coveredHud) {
    return PresentPhase(&layer, under, coveredHud, true);
}
bool PresentEnd() { return PresentPhase(nullptr, nullptr, false, false); }
#endif
static bool PresentPhase(const Backbuffer* layer, const Backbuffer* under, bool coveredHud,
                         bool begin) {
    auto& s=*state;
#if defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER)
    if (begin) {
        s.frameTiming.presented = false;
        s.staging.frame = nullptr;
    }
#endif
    const bool showScene = begin ? (under || coveredHud) : s.presentShowScene;
    if (begin) {
#if defined(SK_VITA_GXM_PROBE_CULL) || defined(SK_VITA_GXM_COMBINED_RENDER)
    if (!showScene) ResetMeasuredFrame();
#endif
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    s.presentStart = State::OpaqueClock::now();
    if (!showScene) {
        s.lastPresent = {};
#ifdef SK_VITA_GXM_COMBINED_RENDER
        s.stagingTotalMs = 0;
        s.stagedFrames = 0;
        s.cutoutUvBatchTotal = s.cutoutUvTriangleTotal = 0;
#endif
#ifdef SK_VITA_GXM_DRAW_ISOLATION
        s.isolationTotals = {};
#endif
        s.frames = 0;
        s.stageTotals = {};
        s.modelBatches = s.eligibleBatches = s.opaqueBatches = 0;
        s.modelTris = s.eligibleTris = s.opaqueTris = 0;
        s.coveredFrames = 0;
    }
#endif
#if defined(SK_VITA_GXM_DIRECT)
    if (showScene && !s.displaySceneOpen) return false;
    if (!showScene) vita2d_wait_rendering_done();
    s.overlayStart = State::Clock::now();
#elif defined(SK_VITA_GXM_HD)
    // Draw drained the previous display before submitting this world. Its
    // offscreen scene never reads the overlay. Menu frames have no such drain.
    if (!showScene) vita2d_wait_rendering_done();
#else
    vita2d_wait_rendering_done();
#endif
    if (!Resize(s.overlay,layer->width(),layer->height())) {
#ifdef SK_VITA_GXM_DIRECT
        if (s.displaySceneOpen) {
            vita2d_end_drawing();
            s.displaySceneOpen = false;
        }
#endif
        return false;
    }
    // The overlay is a full-screen surface that stays mostly transparent
    // over the scene, so a row with nothing to show is bulk-zeroed instead
    // of walked pixel by pixel: the old Fill pushed every texel of every
    // row through the callback -- a coverage test (or an underlay compare),
    // a branch and a 565 convert each -- and the empty rows are the bulk
    // of that work. Rows with content pay the same per-pixel convert they
    // always did; a fresh texture is fully written on the first frame just
    // as before, so no stale texel can survive the skip.
    auto* overlayData = static_cast<uint8_t*>(vita2d_texture_get_datap(s.overlay.get()));
    const unsigned overlayStride = vita2d_texture_get_stride(s.overlay.get());
    const unsigned overlayW = vita2d_texture_get_width(s.overlay.get());
    const unsigned overlayH = vita2d_texture_get_height(s.overlay.get());
    for (unsigned y = 0; y < overlayH; ++y) {
        auto* out = reinterpret_cast<uint32_t*>(overlayData + y * overlayStride);
        const uint16_t* src = layer->Row(y);
        if (coveredHud) {
            const uint8_t* coverage = layer->CoverageRow(y);
            unsigned any = 0;
            for (unsigned x = 0; x < overlayW; ++x) any |= coverage[x];
            if (!any) {
                std::memset(out, 0, overlayW * sizeof(uint32_t));
                continue;
            }
            for (unsigned x = 0; x < overlayW; ++x)
                out[x] = coverage[x] ? Color565(src[x], coverage[x]) : 0u;
        } else {
            const uint16_t* und =
                under ? under->Data() + static_cast<size_t>(y) * layer->width() : nullptr;
            if (und && std::memcmp(src, und, overlayW * sizeof(uint16_t)) == 0) {
                std::memset(out, 0, overlayW * sizeof(uint32_t));
                continue;
            }
            for (unsigned x = 0; x < overlayW; ++x)
                out[x] = und && src[x] == und[x] ? 0u : Color565(src[x]);
        }
    }
        // Begin's half ends here: the overlay is written. A deferred frame
        // waits for PresentEnd, which the next frame calls after its
        // record; without deferral the display half below runs in this
        // same call, exactly as the single-function present did.
        s.presentLayer = layer;
        s.presentShowScene = showScene;
        s.presentCoveredHud = coveredHud;
#ifdef SK_VITA_GXM_DIRECT
        s.overlayReady = State::Clock::now();
#endif
#ifdef SK_VITA_GXM_OPAQUE_MODELS
        s.resolveStart = State::OpaqueClock::now();
#endif
        s.pendingPresent = true;
        if (s.deferPresent && showScene) return true;
        s.pendingPresent = false;
    } else {
        if (!s.pendingPresent) return true;
        s.pendingPresent = false;
    }
    // The display half: drain the GPU, record the display, swap.
#if defined(SK_VITA_GXM_HD)
    // The display samples the resolved scene and reuses the shared vertex pool.
    if (showScene) vita2d_wait_rendering_done();
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    const auto resolveDone = State::OpaqueClock::now();
#endif
#endif
    const auto v=FitPreservingAspect(960,544,s.presentLayer->width(),s.presentLayer->height());
#ifdef SK_VITA_GXM_DIRECT
    // Draw has already recorded the world using this pool. The HUD is
    // appended to that scene, so its vertices remain live through EndScene.
    if (!showScene) vita2d_start_drawing();
    sceGxmSetViewport(vita2d_get_context(),480,480,272,-272,0.5f,0.5f);
    if (!showScene) {
        vita2d_set_clear_color(0xff000000);
        vita2d_clear_screen();
    } else {
        // Black bars also mask geometry outside the projection rectangle.
        if (v.x) vita2d_draw_rectangle(0, 0, v.x, 544, 0xff000000);
        if (v.x + v.width < 960)
            vita2d_draw_rectangle(v.x + v.width, 0, 960 - v.x - v.width, 544, 0xff000000);
        if (v.y) vita2d_draw_rectangle(v.x, 0, v.width, v.y, 0xff000000);
        if (v.y + v.height < 544)
            vita2d_draw_rectangle(v.x, v.y + v.height, v.width, 544 - v.y - v.height, 0xff000000);
    }
#else
    vita2d_pool_reset();
    vita2d_set_clear_color(0xff000000);
    vita2d_start_drawing();
    sceGxmSetViewport(vita2d_get_context(),480,480,272,-272,0.5f,0.5f);
    vita2d_clear_screen();
#endif
    auto blit=[&](vita2d_texture* tex){
        vita2d_draw_texture_scale(tex,v.x,v.y,float(v.width)/vita2d_texture_get_width(tex),
                                  float(v.height)/vita2d_texture_get_height(tex));
    };
#ifndef SK_VITA_GXM_DIRECT
    if (showScene) {
        int h = vita2d_texture_get_height(s.scene.get());
        vita2d_draw_texture_part_scale(s.scene.get(),v.x,v.y,0,0,s.sceneWidth,h,
                                       float(v.width)/s.sceneWidth,float(v.height)/h);
    }
#endif
    blit(s.overlay.get());
#if defined(SK_VITA_GXM_PROBE_CULL) || defined(SK_VITA_GXM_COMBINED_RENDER)
    if (showScene) MeasurePresentCalls(true);
#endif
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    const auto hudDone = State::OpaqueClock::now();
#endif
#ifdef SK_VITA_GXM_DIRECT
    const auto hudSubmitted = State::Clock::now();
#endif
    vita2d_end_drawing();
#ifdef SK_VITA_GXM_DIRECT
    s.displaySceneOpen = false;
    const auto sceneEnded = State::Clock::now();
#endif
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    const auto endScene = State::OpaqueClock::now();
#endif
    vita2d_swap_buffers();
#if defined(SK_VITA_GXM_PROBE_CULL) || defined(SK_VITA_GXM_COMBINED_RENDER)
    if (showScene) MeasurePresentCalls(false);
#endif
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    if (showScene && s.drawReady) {
        const auto done = State::OpaqueClock::now();
#if defined(SK_VITA_GXM_PROBE_CULL) || defined(SK_VITA_GXM_COMBINED_RENDER)
        MeasureFrameStage(FrameStage::Overlay, s.resolveStart - s.presentStart);
        MeasureFrameStage(FrameStage::ResolveWait, resolveDone - s.resolveStart);
        MeasureFrameStage(FrameStage::Composite, hudDone - resolveDone);
        MeasureFrameStage(FrameStage::DisplayEnd, endScene - hudDone);
        MeasureFrameStage(FrameStage::Swap, done - endScene);
        EndMeasuredFrame(done);
#endif
        const auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
#if defined(SK_VITA_GXM_AUTOTEST) || defined(SK_VITA_GXM_COMBINED_RENDER)
        s.frameTiming.overlayMs = ms(s.resolveStart - s.presentStart);
        s.frameTiming.resolveWaitMs = ms(resolveDone - s.resolveStart);
        s.frameTiming.compositeMs = ms(hudDone - resolveDone);
        s.frameTiming.displayEndMs = ms(endScene - hudDone);
        s.frameTiming.swapMs = ms(done - endScene);
        s.frameTiming.presented = true;
#endif
        if (s.lastPresent != State::OpaqueClock::time_point{}) {
            if (!s.frames) s.statsStart = s.lastPresent;
            s.frameStages[3] = ms(s.resolveStart - s.presentStart);
            s.frameStages[4] = ms(resolveDone - s.resolveStart);
            s.frameStages[5] = ms(hudDone - resolveDone);
            s.frameStages[6] = ms(endScene - hudDone);
            s.frameStages[7] = ms(done - endScene);
            s.frameStages[8] = ms(done - s.lastPresent);
            for (size_t i = 0; i < s.stageTotals.size(); ++i) s.stageTotals[i] += s.frameStages[i];
            s.prepTotals[0] += s.prepZoneMs;
            s.prepTotals[1] += s.prepArtMs;
            s.prepTotals[2] += s.prepPackMs;
            s.prepTotals[3] += s.prepFillMs;
            ++s.frames;
#ifdef SK_VITA_GXM_COMBINED_RENDER
            s.stagedFrames += s.frameTiming.geometryStageMs > 0;
            s.stagingTotalMs += s.frameTiming.geometryStageMs;
            s.cutoutUvBatchTotal += s.frameTiming.cutoutUvBatches;
            s.cutoutUvTriangleTotal += s.frameTiming.cutoutUvTriangles;
#endif
            s.modelBatches += s.frameModelBatches;
            s.eligibleBatches += s.frameEligibleBatches;
            s.opaqueBatches += s.frameOpaqueBatches;
            s.modelTris += s.frameModelTris;
            s.eligibleTris += s.frameEligibleTris;
            s.opaqueTris += s.frameOpaqueTris;
            s.coveredFrames += s.presentCoveredHud;
#ifdef SK_VITA_GXM_DRAW_ISOLATION
            for (size_t i = 0; i < s.isolationTotals.size(); ++i)
                s.isolationTotals[i].Add(s.isolationFrame[i]);
#endif
            if (done - s.statsStart >= std::chrono::seconds(5)) {
                const double n = s.frames;
                const auto& t = s.stageTotals;
                char details[440];
                std::snprintf(details, sizeof(details),
                    " | %s | frame %.2f | prior wait %.2f | prep %.2f | world submit/end %.2f | overlay %.2f | resolve wait %.2f | HUD submit %.2f | display end %.2f | swap %.2f | opaque/eligible/model batches %.1f/%.1f/%.1f tris %.1f/%.1f/%.1f | covered %u/%u | prep zone %.2f | art %.2f | pack %.2f | fill %.2f",
                    s.useOpaque ? "opaque" : "baseline", t[8]/n,t[0]/n,t[1]/n,t[2]/n,
                    t[3]/n,t[4]/n,t[5]/n,t[6]/n,t[7]/n,
                    s.opaqueBatches/n,s.eligibleBatches/n,s.modelBatches/n,
                    s.opaqueTris/n,s.eligibleTris/n,s.modelTris/n,s.coveredFrames,s.frames,
                    s.prepTotals[0]/n,s.prepTotals[1]/n,s.prepTotals[2]/n,s.prepTotals[3]/n);
#ifdef SK_VITA_GXM_COMBINED_RENDER
                WriteRenderReport("GXM gameplay (ms/frame)", s.frames,
                                  t[0]+t[1]+t[2]+t[3]+t[4]+t[5]+t[6]+t[7], details);
                char combined[224];
                std::snprintf(combined, sizeof(combined),
                    " | %s | staging %.2f ms/frame | staged %u/%u | UV batches %.1f/frame | UV tris %.1f/frame | scratch %u bytes | software fallbacks %u total",
                    CombinedGameplayActive() ? "combined" : "baseline",
                    s.stagingTotalMs/n, s.stagedFrames, s.frames,
                    s.cutoutUvBatchTotal/n, s.cutoutUvTriangleTotal/n,
                    static_cast<unsigned>(GeometryScratchBytes()), s.failed);
                WriteRenderReport("GXM combined gameplay geometry", s.frames, 0, combined);
                s.stagingTotalMs = 0;
                s.stagedFrames = 0;
                s.cutoutUvBatchTotal = s.cutoutUvTriangleTotal = 0;
#else
                WriteRenderReport("GXM opaque A/B (ms/frame)", s.frames,
                                  t[0]+t[1]+t[2]+t[3]+t[4]+t[5]+t[6]+t[7], details);
#ifdef SK_VITA_GXM_STAGED_PACK
                char packDetail[240];
                const double packPoolFrame = s.packPoolMs / n;
                const double packJobFrame = s.packJobMs / n;
                std::snprintf(packDetail, sizeof(packDetail),
                    " | fuse %s | staged %u/%u | pool %.2f ms/frame | job %.2f ms/frame"
                    " | x%.2f | verts %.0f | jobs %.0f | last %s",
                    s.fuseVertexPack ? "on" : "off", s.packStaged, s.packAttempts,
                    packPoolFrame, packJobFrame,
                    packPoolFrame > 0.0 ? packJobFrame / packPoolFrame : 0.0,
                    s.packVerts / n, s.packJobs / n, s.packReject);
                WriteRenderReport("GXM staged vertex pack", s.frames, 0, packDetail);
                s.packStaged = s.packAttempts = 0;
                s.packPoolMs = 0;
                s.packJobMs = 0;
                s.packVerts = s.packJobs = 0;
                s.packReject = "-";
#endif
#endif
#ifdef SK_VITA_GXM_DRAW_ISOLATION
                const auto& vegetation = s.isolationTotals[0];
                const auto& opaque = s.isolationTotals[1];
                char isolation[300];
                std::snprintf(isolation, sizeof(isolation),
                    " | cutout vegetation %s | batches skipped/eligible %u/%u | tris skipped/eligible %u/%u"
                    " | opaque models %s | batches skipped/eligible %u/%u | tris skipped/eligible %u/%u",
                    s.skipVegetation ? "skip" : "draw",
                    vegetation.skippedBatches, vegetation.eligibleBatches,
                    vegetation.skippedTris, vegetation.eligibleTris,
                    s.skipOpaqueModels ? "skip" : "draw",
                    opaque.skippedBatches, opaque.eligibleBatches,
                    opaque.skippedTris, opaque.eligibleTris);
                WriteRenderReport("GXM draw isolation (totals)", s.frames, 0, isolation);
                s.isolationTotals = {};
#endif
                s.frames = 0;
                s.stageTotals = {};
                s.prepTotals = {};
                s.modelBatches = s.eligibleBatches = s.opaqueBatches = 0;
                s.modelTris = s.eligibleTris = s.opaqueTris = 0;
                s.coveredFrames = 0;
            }
        }
        s.lastPresent = done;
        s.drawReady = false;
    }
#endif
#ifdef SK_VITA_GXM_DIRECT
    if (showScene) {
        const auto done = State::Clock::now();
        const auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
        s.stages[1] += ms(s.overlayReady - s.overlayStart);
        s.stages[2] += ms(hudSubmitted - s.overlayReady);
        s.stages[3] += ms(sceneEnded - hudSubmitted);
        s.stages[4] += ms(done - sceneEnded);
        if (!s.statsFrames++) s.statsSince = done;
        if (done - s.statsSince >= std::chrono::seconds(5)) {
            const double n = s.statsFrames;
            const auto& t = s.stages;
            char detail[160];
            std::snprintf(detail, sizeof(detail),
                " | pool reuse wait %.2f | overlay %.2f | HUD submit %.2f | end scene %.2f | swap queue %.2f",
                t[0] / n, t[1] / n, t[2] / n, t[3] / n, t[4] / n);
            WriteRenderReport("GXM Direct display (ms/frame)", s.statsFrames,
                              t[1] + t[2] + t[3] + t[4], detail);
            s.statsFrames = 0;
            s.stages = {};
        }
    }
#endif
    return true;
}
}
