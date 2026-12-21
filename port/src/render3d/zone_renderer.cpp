#include "render3d/zone_renderer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <memory>
#include <cmath>
#include <optional>
#include <tuple>
#include <vector>

#include "render3d/band_pool.h"

#ifdef SK_VITA
#include <psp2/kernel/processmgr.h>
#endif

namespace sk {

// The clock every timing in this file reads. The device's
// std::chrono::steady_clock::now() takes newlib's RTC path and costs
// about 4.6 us a call; this file takes thousands a frame -- the
// per-model phases, the face-loop probe, the model spans, the job walls
// -- so that price sat inside the very windows being measured, some
// 30 ms of CPU a frame. The kernel's process time is one syscall
// returning microseconds: coarse enough for the millisecond reports,
// cheap enough to sample. Off the device the standard clock stands in.
#ifdef SK_VITA
class RenderClock {
public:
    using rep = int64_t;
    using period = std::micro;
    using duration = std::chrono::duration<rep, period>;
    using time_point = std::chrono::time_point<RenderClock, duration>;
    static constexpr bool is_steady = true;
    static time_point now() noexcept {
        return time_point(duration(static_cast<rep>(sceKernelGetProcessTimeWide())));
    }
};
#else
using RenderClock = std::chrono::steady_clock;
#endif

// ---- M86: the hit-flash ramps and their timer ----
//
// `FUN_1000f304(engine, row, r0, g0, b0, r1, g1, b1)`, transcribed. The
// real one does the interpolation in floats and truncates each channel
// back to an int per step, which is why this does too rather than folding
// the divide into the pack -- the two disagree by a rung at several steps.
HitFlashRamps::HitFlashRamps() {
    struct Row {
        int r0, g0, b0, r1, g1, b1;
    };
    // `FUN_1000f4b4`, verbatim and in order: seven red rows then seven
    // green ones, each family four copies of the same dark-floored ramp
    // followed by three with progressively brighter floors.
    static const Row kRows[14] = {
        {0x40, 0, 0, 0xff, 0, 0}, {0x40, 0, 0, 0xff, 0, 0}, {0x40, 0, 0, 0xff, 0, 0},
        {0x40, 0, 0, 0xff, 0, 0}, {0x80, 0, 0, 0xff, 0, 0}, {0xc0, 0, 0, 0xff, 0, 0},
        {0xff, 0, 0, 0xff, 0, 0}, {0, 0x40, 0, 0, 0xff, 0}, {0, 0x40, 0, 0, 0xff, 0},
        {0, 0x40, 0, 0, 0xff, 0}, {0, 0x40, 0, 0, 0xff, 0}, {0, 0x80, 0, 0, 0xff, 0},
        {0, 0xc0, 0, 0, 0xff, 0}, {0, 0xff, 0, 0, 0xff, 0},
    };
    for (int row = 0; row < 14; ++row) {
        const Row& d = kRows[row];
        // The real step is `(end - start) * DAT_1000f4a0` with that
        // constant 1/16 -- sixteen entries spanning the range exclusive of
        // the endpoint, not fifteen steps inclusive of it.
        const float dr = static_cast<float>(d.r1 - d.r0) / 16.0f;
        const float dg = static_cast<float>(d.g1 - d.g0) / 16.0f;
        const float db = static_cast<float>(d.b1 - d.b0) / 16.0f;
        float r = static_cast<float>(d.r0), g = static_cast<float>(d.g0),
              b = static_cast<float>(d.b0);
        for (int i = 0; i < 16; ++i) {
            const int ri = static_cast<int>(r), gi = static_cast<int>(g),
                      bi = static_cast<int>(b);
            // `uVar1 & 0xfff0 | (r >> 4) << 8 | (b >> 4)` -- green keeps
            // its own bits 4..7 in place rather than being shifted down
            // and back, which is the same thing for a 0..255 channel.
            entry[row][i] = static_cast<uint16_t>((gi & 0xF0) | ((ri >> 4) << 8) | (bi >> 4));
            r += dr;
            g += dg;
            b += db;
        }
    }
}

const HitFlashRamps& FlashRamps() {
    static const HitFlashRamps ramps;
    return ramps;
}

// `FUN_10067c3c`.
void HitFlash::Arm(int periodUnits, int minRow, int maxRow) {
    period = periodUnits;
    rowMin = minRow;
    rowMax = maxRow;
    stepTimer = periodUnits;
    total = (maxRow - minRow) * periodUnits * 2;
    dir = 1;
    row = minRow;
}

// `FUN_10064f08`. The real one is called from the draw path rather than
// the tick, which is why it takes the frame delta rather than a tick
// count; the port calls it once per world tick with the same
// kAiFrameDeltaUnits every other engine timer in this port uses.
void HitFlash::Tick(int deltaUnits) {
    if (total == -1) return;
    total -= deltaUnits;
    if (total < 1) {
        total = -1;
        row = -1;
        return;
    }
    stepTimer -= deltaUnits;
    if (stepTimer >= 1) return;
    row += dir;
    stepTimer = period;
    if (row > rowMax) {
        row = rowMax;
        dir = -1;
    }
    if (row < rowMin) {
        row = rowMin;
        dir = 1;
        // The real line, and the reason a flash that survives a full
        // round trip speeds up rather than repeating at one rate.
        period >>= 1;
    }
}

namespace {

// Smooth appearance state for placed models: each placement's fade toward
// drawable (1) or gone (0). Updated once per GPU frame on the serial head.
std::vector<float> g_entityFade;
using EntityFadeKey = std::tuple<uint64_t, int, int>;
std::vector<EntityFadeKey> g_entityFadeKeys;
unsigned long long g_entityFadeZoneSerial = 0;
RenderClock::time_point g_entityFadeLast{};
bool g_entityFadeStarted = false;

struct Vec3 {
    float x = 0, y = 0, z = 0;
};

struct Face {
    Vec3 corners[4];  // winding: 0,1,2,3 around the quad
    int surIndex = 0xff;
    uint8_t hueGroup = 0;      // This session (decompiled confirmation): the
                               // relevant tile's own ZmpCell::flags bits 4-5
                               // -- the *blocking neighbor's* cell for a wall
                               // face, the current tile's own cell for
                               // floor/ceiling. See zone.h's PaletteColor().
    // Which world axis drives this face's U (and V) -- SurfaceFace_
    // BuildAndProject's `param_5`, chosen per wall direction by
    // Render3DScene. See zone.h's FaceOrient.
    FaceOrient orient = FaceOrient::Floor;
};

// Real corner-index -> corner-position convention, decompiled this
// session from Render3DScene (0x100166c8) by reading which world X/Y each
// vertex slot is assigned in the floor block and in all four wall blocks:
//
//     index 0 = (x0, y1)   index 1 = (x1, y1)
//     index 2 = (x1, y0)   index 3 = (x0, y0)
//
// i.e. starting at the tile's -X/+Y corner and going clockwise in
// (X right, Y down) terms. This port previously assumed the exact
// *reverse* order (0 = (x0,y0) ... 3 = (x0,y1)), which mirrors every
// sloped tile's floor and ceiling about its diagonal. Invisible on the
// flat tiles that make up most of a zone -- which is why it survived this
// long -- but wrong wherever ZcpEntry::floorHeight[4] genuinely varies,
// and it also flowed into Zone::FloorHeightAt()'s bilinear sample, so the
// ground the player physically stood on was mirrored too.
constexpr float kCornerDx[4] = {0.0f, 1.0f, 1.0f, 0.0f};
constexpr float kCornerDy[4] = {1.0f, 1.0f, 0.0f, 0.0f};

// A floor or ceiling quad: the tile's four stored corner heights placed at
// the four corner positions above.
void AddFloorCeiling(std::vector<Face>& faces, const Zone& zone, int tx, int ty,
                      const int16_t heights[4], uint8_t surIndex, uint8_t hueGroup,
                      FaceOrient orient) {
    if (surIndex == 0xff || zone.surfaceDisabled(surIndex)) return;
    Face f;
    f.surIndex = surIndex;
    f.hueGroup = hueGroup;
    f.orient = orient;
    for (int i = 0; i < 4; ++i) {
        f.corners[i] = {static_cast<float>(tx) + kCornerDx[i],
                        static_cast<float>(ty) + kCornerDy[i],
                        static_cast<float>(heights[i])};
    }
    faces.push_back(f);
}

// One vertical wall band spanning the shared edge between two tiles. The
// edge has two endpoints (each a corner position both tiles share); at
// each, the band runs from `lo` up to `hi`. Skipped entirely when it has
// no vertical extent at either endpoint, matching the real code's own
// "both edges degenerate" early-out.
void AddWallBand(std::vector<Face>& faces, const Zone& zone, float ax, float ay, float bx, float by,
                  float loA, float hiA, float loB, float hiB, uint8_t surIndex, uint8_t hueGroup,
                  FaceOrient orient) {
    if (surIndex == 0xff || zone.surfaceDisabled(surIndex)) return;
    if (hiA <= loA && hiB <= loB) return;
    Face f;
    f.surIndex = surIndex;
    f.hueGroup = hueGroup;
    f.orient = orient;
    f.corners[0] = {ax, ay, loA};
    f.corners[1] = {bx, by, loB};
    f.corners[2] = {bx, by, hiB};
    f.corners[3] = {ax, ay, hiA};
    faces.push_back(f);
}

// One of the four wall directions, as Render3DScene's four near-identical
// blocks actually implement them.
struct WallDirection {
    int dx, dy;
    // The two shared corner positions along this edge, given as
    // (current tile's corner index, neighbouring tile's corner index).
    // Both indices name the same physical point under the corner
    // convention above.
    int curA, nbrA;
    int curB, nbrB;
    // Byte offsets into the *neighbour's* ZcpEntry. `main` is the band
    // that runs from the neighbour's ceiling up to this tile's ceiling
    // (the bulk of an ordinary wall); `step` is the one from this tile's
    // floor up to a raised neighbour floor (a ledge/kick wall).
    //
    // NOTE the roles are the opposite way round from what
    // docs/ZONE_FORMAT.md's field names suggest: `*_lo` (0x16-0x19) is the
    // *main/upper* band and `*_hi` (0x1a-0x1d) is the *lower* floor-step
    // band. Confirmed directly -- the 0x1a-family index is the one passed
    // for the floor-height-comparison draw in every one of the four
    // blocks.
    int mainOffset, stepOffset;
};

// Direction -> (edge corners, neighbour byte offsets). Derived corner by
// corner from the decompile, not by assumption: e.g. the +X block pairs
// this tile's floor[2]/floor[1] against the neighbour's floor[3]/floor[0],
// which under the corner convention above are exactly the two points
// (x1,y0) and (x1,y1) that the two tiles share.
constexpr WallDirection kWallDirections[4] = {
    // +X: neighbour cell is `pbVar36 + 8`, indices 0x16 / 0x1a.
    {1, 0, 2, 3, 1, 0, 0x16, 0x1a},
    // -X: neighbour cell is `pbVar36 - 8`, indices 0x17 / 0x1b.
    {-1, 0, 0, 1, 3, 2, 0x17, 0x1b},
    // +Y: neighbour row +1, indices 0x18 / 0x1c.
    {0, 1, 1, 2, 0, 3, 0x18, 0x1c},
    // -Y: neighbour row -1, indices 0x19 / 0x1d.
    {0, -1, 3, 0, 2, 1, 0x19, 0x1d},
};

// The per-direction `.sur` index bytes, addressed the way the real code
// does (a raw byte offset into the 36-byte entry) rather than by field
// name, so kWallDirections above can stay a plain table.
uint8_t SurIndexAt(const ZcpEntry& e, int byteOffset) {
    switch (byteOffset) {
        case 0x16: return e.surIndexE_lo;
        case 0x17: return e.surIndexW_lo;
        case 0x18: return e.surIndexS_lo;
        case 0x19: return e.surIndexN_lo;
        case 0x1a: return e.surIndexE_hi;
        case 0x1b: return e.surIndexW_hi;
        case 0x1c: return e.surIndexS_hi;
        case 0x1d: return e.surIndexN_hi;
        default: return 0xff;
    }
}

// Collects the faces to draw around the camera's tile.
//
// **Rewritten this session against a full decompile of Render3DScene's
// (0x100166c8) tile-grid traversal**, replacing an approximation that had
// stood since M6. What the port used to do: for each open tile, if a
// neighbour was a wall tile (or out of bounds), draw one full-height quad
// from that tile's *own* `surIndex<dir>_lo`. What the real engine
// actually does, and what this now does:
//
//  * A face's `.sur` index comes from the **neighbouring** tile's `.zcp`
//    entry, never the current tile's. Measured against real shipped data,
//    the two disagree for 100% of azra's wall boundaries, 98% of
//    snowline's, 92% of ghstpass's and 12% of crypt1's -- so most walls in
//    most zones were being drawn with the wrong material outright. (Real
//    example: azra's wall tiles hand back a surface whose flags bit5 marks
//    it *disabled*, i.e. the real game deliberately draws nothing there
//    and shows the open sky beyond a canyon edge; the port was filling it
//    in with the grass texture off the tile the player was standing on.)
//  * Faces are not gated on "is the neighbour a wall". Every tile
//    boundary can carry a face; `0xff` in the neighbour's index byte means
//    "no face here", and the geometry is gated purely by comparing the two
//    tiles' corner heights. A flat corridor's boundaries produce
//    zero-height bands and simply draw nothing, which is why this doesn't
//    fill open floors with walls.
//  * Each direction fires up to two bands: a floor **step** band (this
//    tile's floor up to a raised neighbour floor) and a **main** band
//    (from `max(this floor, neighbour ceiling)` up to this tile's
//    ceiling). A solid wall neighbour -- floor high, ceiling low -- makes
//    the two together span the full opening, which is where ordinary
//    walls come from.
//  * Wall tiles are iterated too (only their floor/ceiling is suppressed).
//    The height comparisons make this self-consistent rather than
//    double-drawing: for a boundary between an open tile and a solid one,
//    every band on the solid tile's side comes out degenerate.
//  * A face only draws when the camera is on the current tile's own side
//    of that edge (an implicit already-passed/backface cull), unless the
//    tile's `flags` bit3 forces it.
//  * The floor draws only when `ceilingBandThreshold < cameraZ` or
//    `flags` bit2 is set; the ceiling picks band A or B by the same
//    comparison. Both were previously unconditional/always-A.
//
// M41: `visibleTiles` is now the real per-frame set from
// `TileGrid_RaycastVisibility` (Zone::RaycastVisibleTiles) rather than a
// fixed-radius square scan -- which is both the real shape (rays stop at
// walls, so a closed room no longer builds faces for the whole
// neighbourhood behind it) and the real order (the original runs its
// raycast immediately before this loop). An out-of-bounds neighbour is
// still skipped; the real code reads past the grid there, and its own
// raycast never reaches those tiles in practice.
std::vector<Face> CollectFaces(const Zone& zone,
                                const std::vector<std::pair<int, int>>& visibleTiles,
                                float cameraWorldX, float cameraWorldY, float cameraWorldZ) {
    std::vector<Face> faces;
    // Two faces per visible tile is the observed average (floor plus
    // ceiling, before the wall and bound filters); seeding the capacity
    // keeps the build out of its repeated growth-and-copy cycle.
    faces.reserve(visibleTiles.size() * 2);
    for (const std::pair<int, int>& tile : visibleTiles) {
        {
            const int tx = tile.first;
            const int ty = tile.second;
            if (!zone.InBounds(tx, ty)) continue;
            const ZmpCell& cell = zone.CellAt(tx, ty);
            const ZcpEntry& t = zone.TypeOf(cell);
            // Floor/ceiling take their `.zlu` hue family from this tile's
            // own cell; a wall face takes it from the neighbour whose
            // material it is drawing (see zone.h's PaletteColor()).
            uint8_t ownHueGroup = static_cast<uint8_t>((cell.flags >> 4) & 0x3);

            const float x0 = static_cast<float>(tx) * kTileScale;
            const float x1 = x0 + kTileScale;
            const float y0 = static_cast<float>(ty) * kTileScale;
            const float y1 = y0 + kTileScale;

            if (!cell.IsWall()) {
                // Real floor gate: `(flags & 2) == 0 && (ZcpEntry+2 <
                // cameraEyeZ || (flags & 4))`. Note it reads the entry's
                // *floor* threshold at offset 2, NOT the ceiling one at
                // offset 4 -- see ZcpEntry's comment. bit2 forces the draw
                // regardless of the height comparison, mechanically like
                // bit3's wall force-draw.
                bool floorVisible = cameraWorldZ > static_cast<float>(t.floorBandThreshold) ||
                                     (cell.flags & 0x04) != 0;
                if (floorVisible) {
                    AddFloorCeiling(faces, zone, tx, ty, t.floorHeight, t.surIndexFloor,
                                     ownHueGroup, FaceOrient::Floor);
                }
                // Real ceiling A/B band selection: the threshold is this
                // tile's ceilingBandThreshold, or its ceilingHeight[3]
                // when flags bit6 is set. Below it you are under the
                // ceiling and see band A; at or above it you are on top of
                // it and see band B.
                int16_t ceilThreshold =
                    (cell.flags & 0x40) ? t.ceilingHeight[3] : t.ceilingBandThreshold;
                uint8_t ceilSur = cameraWorldZ < static_cast<float>(ceilThreshold)
                                       ? t.surIndexCeilingA
                                       : t.surIndexCeilingB;
                AddFloorCeiling(faces, zone, tx, ty, t.ceilingHeight, ceilSur, ownHueGroup,
                                 FaceOrient::Ceiling);
            }

            for (const WallDirection& d : kWallDirections) {
                int nx = tx + d.dx, ny = ty + d.dy;
                if (!zone.InBounds(nx, ny)) continue;

                // Camera-side gate: the face only draws when the camera is
                // still on this tile's side of the shared edge. flags bit3
                // forces it regardless (plausibly "always double-sided",
                // exact intent unconfirmed -- docs/RENDERER_3D.md).
                bool cameraSide;
                if (d.dx > 0) {
                    cameraSide = cameraWorldX < x1;
                } else if (d.dx < 0) {
                    cameraSide = cameraWorldX > x0;
                } else if (d.dy > 0) {
                    cameraSide = cameraWorldY < y1;
                } else {
                    cameraSide = cameraWorldY > y0;
                }
                if (!cameraSide && (cell.flags & 0x08) == 0) continue;

                const ZmpCell& nCell = zone.CellAt(nx, ny);
                const ZcpEntry& n = zone.TypeOf(nCell);
                uint8_t mainIdx = SurIndexAt(n, d.mainOffset);
                // The real code gates the *whole* direction on the main
                // index alone -- a 0xff there skips the step band too.
                if (mainIdx == 0xff) continue;
                uint8_t stepIdx = SurIndexAt(n, d.stepOffset);
                uint8_t nbrHueGroup = static_cast<uint8_t>((nCell.flags >> 4) & 0x3);

                // Both bands share one orientation code, taken from the
                // *main* index's flip-U bit (the real code computes
                // `uVar9` once, before either draw). For the two X-facing
                // directions that bit swaps which of the two U forms is
                // used; the Y-facing directions pass a literal 2/3.
                FaceOrient orient;
                if (d.dx > 0) {
                    orient = zone.surface(mainIdx).flipU() ? FaceOrient::UPlusY
                                                            : FaceOrient::UMinusY;
                } else if (d.dx < 0) {
                    orient = zone.surface(mainIdx).flipU() ? FaceOrient::UMinusY
                                                            : FaceOrient::UPlusY;
                } else if (d.dy > 0) {
                    orient = FaceOrient::UPlusX;
                } else {
                    orient = FaceOrient::UMinusX;
                }

                // The two shared corner positions along this edge.
                float ax = static_cast<float>(tx) + kCornerDx[d.curA];
                float ay = static_cast<float>(ty) + kCornerDy[d.curA];
                float bx = static_cast<float>(tx) + kCornerDx[d.curB];
                float by = static_cast<float>(ty) + kCornerDy[d.curB];

                float curFloorA = static_cast<float>(t.floorHeight[d.curA]);
                float curFloorB = static_cast<float>(t.floorHeight[d.curB]);
                float curCeilA = static_cast<float>(t.ceilingHeight[d.curA]);
                float curCeilB = static_cast<float>(t.ceilingHeight[d.curB]);
                float nbrFloorA = static_cast<float>(n.floorHeight[d.nbrA]);
                float nbrFloorB = static_cast<float>(n.floorHeight[d.nbrB]);
                float nbrCeilA = static_cast<float>(n.ceilingHeight[d.nbrA]);
                float nbrCeilB = static_cast<float>(n.ceilingHeight[d.nbrB]);

                // Step band: this tile's floor up to a raised neighbour
                // floor. Real condition is an OR across the two edge
                // endpoints, so a band that only rises at one end still
                // draws.
                if (curFloorA < nbrFloorA || curFloorB < nbrFloorB) {
                    AddWallBand(faces, zone, ax, ay, bx, by, curFloorA, nbrFloorA, curFloorB,
                                 nbrFloorB, stepIdx, nbrHueGroup, orient);
                }
                // Main band: from max(this floor, neighbour ceiling) up to
                // this tile's ceiling.
                float loA = std::max(curFloorA, nbrCeilA);
                float loB = std::max(curFloorB, nbrCeilB);
                AddWallBand(faces, zone, ax, ay, bx, by, loA, curCeilA, loB, curCeilB, mainIdx,
                             nbrHueGroup, orient);
            }
        }
    }
    return faces;
}

// Near-plane clip, Sutherland-Hodgman against `forward >= kNearPlane` --
// the same operation Poly3D_ClipAgainstPlane performs in the original
// (which this port deliberately does not reproduce instruction-for-
// instruction, per docs/ROADMAP.md's Phase 2 decision). Returns the
// clipped vertex count.
//
// **M66 -- the bound, and the crash the old one caused.** This used to be
// documented as "`out` must have room for `count + 1`", which is the
// textbook figure and is only true for a **planar** input polygon: a plane
// meets a planar convex polygon in a line, so exactly two edges cross it,
// giving `kept + 2 <= count + 1` outputs. Feed it a polygon whose vertices
// are *not* coplanar and that reasoning collapses -- the in/out pattern can
// alternate all the way around the ring, and every one of the `count` edges
// can contribute a crossing vertex on top of the kept ones. The real bound
// is therefore `2 * count`, and this port had a real non-planar caller: a
// tile's floor/ceiling quad is built from four independent corner heights
// (AddFloorCeiling above), i.e. a bilinear patch, not a plane.
//
// That caller passed a 5-entry buffer. It only ever overflowed once the
// camera could pitch (M30) -- with `pitch == 0` a vertex's view `forward`
// does not depend on its height at all, so `forward` is an affine function
// of (x, y) over a flat unit square and its in/out pattern can never
// alternate. Add pitch and the height term enters, and a sloped tile
// straddling the near plane produces 6 vertices into room for 5. See
// `Render`'s own comment for what the port does about it now, and
// docs/PORT_ROADMAP.md's M66 entry for the reproduction.
//
// `capacity` is not defensive dressing: it is the invariant the old code
// stated in prose and got wrong, now stated somewhere the compiler and the
// running program can both see it.
//
// M125 -- **the guard is per write, not per input vertex.** M66's version
// checked `n + 2 > capacity` before every vertex, reserving room for a kept
// vertex *and* a crossing even where only one of them is written. A
// triangle clips to at most 4 vertices, and every caller passes exactly 4,
// so the case "first vertex in, second out, third in" -- out, crossing,
// crossing, then the third vertex -- reached the third vertex with n == 3,
// failed `3 + 2 > 4` and dropped it. The polygon came back as a triangle
// instead of a quad and half the clipped area was never drawn. That is the
// wall that vanished as the player walked up to it (one of a face's two
// triangles straddles the near plane whenever a wall comes within about a
// tile of the eye at an angle), with the level showing through the gap,
// and the same chunks missing from any model close to the camera.
constexpr float kNearPlane = 0.05f;  // tile units

int ClipNear(const ViewVertex* in, int count, ViewVertex* out, int capacity) {
    int n = 0;
    for (int i = 0; i < count; ++i) {
        const ViewVertex& a = in[i];
        const ViewVertex& b = in[(i + 1) % count];
        bool aIn = a.forward >= kNearPlane;
        bool bIn = b.forward >= kNearPlane;
        if (aIn) {
            if (n >= capacity) break;  // unreachable for a planar input; see above
            out[n++] = a;
        }
        if (aIn != bIn) {
            if (n >= capacity) break;
            float t = (kNearPlane - a.forward) / (b.forward - a.forward);
            ViewVertex m;
            m.right = a.right + (b.right - a.right) * t;
            m.forward = kNearPlane;
            m.up = a.up + (b.up - a.up) * t;
            m.u = a.u + (b.u - a.u) * t;
            m.v = a.v + (b.v - a.v) * t;
            m.light = a.light + (b.light - a.light) * t;
            out[n++] = m;
        }
    }
    return n;
}

struct ProjectedVertex {
    float sx = 0, sy = 0;  // screen space
    float invW = 0;        // 1/viewForward, for perspective-correct interpolation
    float u = 0, v = 0;    // texture-space, already divided by w (i.e. u/w, v/w)
    // Real per-vertex light/fog scalar (SurfaceFace_BuildAndProject writes
    // it to `vertex+6`; SurfaceFace_RasterizeTextured_v3 interpolates it
    // across each scanline to pick the `.zlu` brightness rung per pixel).
    // Kept in the raw ZmpCell::lightLevel fixed-point, already clamped to
    // the real [0x400, 0x3f00] range. Interpolated affinely in screen
    // space, matching the original -- not perspective-divided like u/v.
    float light = 0;
    // M89: the engine's *other* per-vertex scalar, and the one that was
    // missing entirely. Both fade rasterizer families compute
    // `fog = min(viewDepth * engine[0x5c8] >> 8, 0xffff)` in their
    // prologue (SurfaceFace_RasterizeTextured_v2's is the clearest:
    // `rec[0x10] = rec[0x08] * engine[0x5c8] >> 8`, capped at 0xffff),
    // interpolate it across the span and OR `fog & 0xf000` into the pixel
    // word -- so its **top nibble** is a 0..15 fog level, and
    // CompositeSceneBufferToScreen resolves that through `<zone>.zfg`.
    // Interpolated affinely in screen space, exactly like `light`.
    float fog = 0;
    float depthWorld = 0;  // view-forward distance, raw world units
    float visibility = 1.0f;
#ifdef SK_VITA_GXM_VS_TRANSFORM
    // The vertex-shader projection spike: view-space right/up, filled
    // instead of sx/sy when the sink feeds a GpuFrame (TriangleSink::
    // gpuViewSpace). u/v then stay in raw texel units as well, for the
    // shader to perspective-divide. sx/sy are simply never computed on
    // that path, so no screen mapping happens on the CPU at all.
    float right = 0, up = 0;
#endif
};

// M89: the per-vertex fog scalar and the level its top nibble encodes.
// `kDefaultZoomScale` is the engine's own boot value for `engine+0x608`
// (0x100, set in the engine constructor and floored there by the only
// code that moves it), which picks the 25-tile visibility tier -- so fog
// saturates at ~12 tiles.
constexpr int kDefaultZoomScale = 0x100;

// Draw-distance scale: fog reaches opaque, the visibility march ends and the
// Azra placement range ends 1.5x farther out than the original look.
constexpr float kDrawDistanceScale = 1.5f;
constexpr float kVitaVisibilityScale = 1.5f;

float FogOpaqueTiles(int fogPercent, float distanceScale) {
    if (fogPercent <= 0) return 1e9f;
    static const float kScale = static_cast<float>(Zone::FogScaleFor(kDefaultZoomScale));
    return 15.0f * 4096.0f * 100.0f * distanceScale /
           (kScale * static_cast<float>(fogPercent));
}

float FogScalar(float depthWorld, int fogPercent, float distanceScale) {
    static const float kScale = static_cast<float>(Zone::FogScaleFor(kDefaultZoomScale));
    if (fogPercent == 100)
        return std::clamp(depthWorld * kScale / (256.0f * distanceScale), 0.0f, 65535.0f);
    // M123: the Fog setting scales `engine+0x5c8` and nothing else.
    const float scale =
        kScale * static_cast<float>(fogPercent) / (100.0f * distanceScale);
    return std::clamp(depthWorld * scale / 256.0f, 0.0f, 65535.0f);
}

// M123: how far the visibility march reaches for a fog density. At the
// device's density the fog is opaque at half the default tier's 25 steps,
// well inside what is drawn; lighter fog moves that point out, so the march
// is lengthened to keep the drawn edge behind it -- same 140-degree fan, the
// rays multiplied so their spacing at the far end is unchanged, and both
// tile caps grown with the area. Capped at 64 tiles (half a map), which is
// what Off draws.
Zone::VisibilityTier VisibilityTierForFog(int fogPercent, bool extendRange,
                                          float distanceScale, int maxSteps,
                                          size_t& softCap, size_t& hardCap) {
    Zone::VisibilityTier tier = Zone::TierFor(kDefaultZoomScale);
    softCap = Zone::kVisibleSoftCap;
    hardCap = Zone::kVisibleHardCap;
    constexpr int kMinDenseSteps = 10;
    const int base = tier.maxSteps;
    int steps = base;
    if (fogPercent <= 0) {
        steps = maxSteps;
    } else {
        // The fog goes opaque at half the tier's range; the draw-distance
        // scale moves that point out, so the march follows it. Denser fog
        // (the adaptive walk) pulls the edge in behind the opaque point.
        const float wanted = static_cast<float>(base) * 100.0f * distanceScale /
                             static_cast<float>(fogPercent);
        steps = static_cast<int>(std::ceil(wanted));
    }
    if (extendRange) steps += 2;
    steps = std::clamp(steps, fogPercent > 100 ? kMinDenseSteps : 1, maxSteps);
    if (steps == base) return tier;
    tier.rayCount = tier.rayCount * steps / base;
    tier.angleStep = tier.angleStep * base / steps;
    tier.maxSteps = steps;
    const size_t area = static_cast<size_t>(steps) * static_cast<size_t>(steps);
    const size_t baseArea = static_cast<size_t>(base) * static_cast<size_t>(base);
    softCap = Zone::kVisibleSoftCap * area / baseArea;
    hardCap = Zone::kVisibleHardCap * area / baseArea;
    return tier;
}

int FogLevelOf(float fogScalar) {
    return std::clamp(static_cast<int>(fogScalar) >> 12, 0, 15);
}

// A closed leaf defines a portal plane through its thinner horizontal axis.
// The covered width follows the mesh, including a pivot on the hinge.
struct ClosedDoorPortal {
    float nx, ny, plane;
    float minSide, maxSide, bottom, top;
    float eyeNormal, eyeSide, eyeZ;

    bool Blocks(float x, float y, float z, float slack = 0.0f) const {
        const float targetNormal = x * nx + y * ny;
        const float eyeDistance = plane - eyeNormal;
        const float rayDepth = targetNormal - eyeNormal;
        if (std::fabs(eyeDistance) < 1.0f || eyeDistance * rayDepth <= 0.0f ||
            std::fabs(rayDepth) <= std::fabs(eyeDistance)) return false;
        const float t = eyeDistance / rayDepth;
        const float side = eyeSide + t * (-x * ny + y * nx - eyeSide);
        const float height = eyeZ + t * (z - eyeZ);
        return side >= minSide - slack && side <= maxSide + slack &&
               height >= bottom - slack && height <= top + slack;
    }
};

std::optional<ClosedDoorPortal> MakeClosedDoorPortal(const Zone& zone, const Camera& camera,
                                                    const PlacedEntity& door, const Model& model) {
    if (model.vertsPerFrame == 0 || door.rotA != 0.0f || door.rotB != 0.0f ||
        door.scale == 0.0f) return std::nullopt;
    const ModelVertex& first = model.VertexAt(door.frameIndex, 0);
    float minX = first.x * door.scale, maxX = minX;
    float minZ = first.z * door.scale, maxZ = minZ;
    float minY = first.y * door.scale, maxY = minY;
    for (int i = 1; i < model.vertsPerFrame; ++i) {
        const ModelVertex& v = model.VertexAt(door.frameIndex, i);
        minX = std::min(minX, v.x * door.scale);
        maxX = std::max(maxX, v.x * door.scale);
        minY = std::min(minY, v.y * door.scale);
        maxY = std::max(maxY, v.y * door.scale);
        minZ = std::min(minZ, v.z * door.scale);
        maxZ = std::max(maxZ, v.z * door.scale);
    }
    const float yaw = -(door.yaw + kModelForwardYawOffset);
    const float c = std::cos(yaw), s = std::sin(yaw);
    const bool normalIsX = maxX - minX < maxZ - minZ;
    const float nx = normalIsX ? c : s;
    const float ny = normalIsX ? -s : c;
    const float plane = door.x * nx + door.y * ny +
                        (normalIsX ? (minX + maxX) : (minZ + maxZ)) * 0.5f;
    const float side = -door.x * ny + door.y * nx;
    const float minSide = side + (normalIsX ? minZ : -maxX);
    const float maxSide = side + (normalIsX ? maxZ : -minX);
    if (maxSide <= minSide || maxY <= minY) return std::nullopt;
    const float midSide = (minSide + maxSide) * 0.5f;
    const float midX = plane * nx - midSide * ny, midY = plane * ny + midSide * nx;
    float bottom = door.z + kEntityDrawZOffset + minY;
    float top = door.z + kEntityDrawZOffset + maxY;
    const float floor = zone.CollisionFloorHeightAt(midX, midY, bottom + 128.0f);
    const float ceiling = zone.CollisionCeilingHeightAt(midX, midY, (bottom + top) * 0.5f);
    // Close small lintel and threshold gaps in an enclosed storey. A door
    // in the open or below another storey keeps its mesh's vertical bound.
    if (floor <= bottom && bottom - floor <= kTileScale) bottom = floor;
    if (ceiling >= top && ceiling - top <= kTileScale) top = ceiling;
    return ClosedDoorPortal{nx, ny, plane, minSide, maxSide, bottom, top,
                            camera.x * nx + camera.y * ny, -camera.x * ny + camera.y * nx,
                            camera.z};
}

bool PortalBlocksModel(const ClosedDoorPortal& portal, const PlacedEntity& e, const Model& model,
                       float radiusWorld) {
    const float baseZ = e.z + kEntityDrawZOffset;
    if (model.vertsPerFrame == 0 || e.rotA != 0.0f || e.rotB != 0.0f ||
        !portal.Blocks(e.x, e.y, baseZ, radiusWorld)) return false;
    const float yaw = -(e.yaw + kModelForwardYawOffset);
    const float c = std::cos(yaw), s = std::sin(yaw);
    for (int i = 0; i < model.vertsPerFrame; ++i) {
        const ModelVertex& v = model.VertexAt(e.frameIndex, i);
        const float x = e.x + c * (v.x * e.scale) + s * (v.z * e.scale);
        const float y = e.y - s * (v.x * e.scale) + c * (v.z * e.scale);
        if (!portal.Blocks(x, y, baseZ + v.y * e.scale)) return false;
    }
    return true;
}

// M119: the rows [begin, end) of the target one pass may write. The whole
// frame is one span at the original Resolution; above it the frame is split
// into horizontal bands drawn on separate threads (see ZoneRenderer::Render),
// and every rasterizer clips its row range to its band. Nothing in any of
// them reads or writes a pixel outside the row it is on, so the bands never
// touch, and each pixel is computed by exactly the arithmetic it would have
// been in one pass.
struct RowSpan {
    int begin;
    int end;
};

// 4-bit-per-channel color (docs/GRAPHICS_FORMAT.md), 0x0RGB -> RGB565 for
// the backbuffer. `brightness` (M9, [0,1]-ish) scales each channel before
// packing -- see Zone::BakeLighting()/LightLevelToBrightness().
uint16_t ExpandRGB444(uint16_t raw444, float brightness) {
    uint8_t r = static_cast<uint8_t>((raw444 >> 8) & 0xf);
    uint8_t g = static_cast<uint8_t>((raw444 >> 4) & 0xf);
    uint8_t b = static_cast<uint8_t>(raw444 & 0xf);
    auto shade = [&](uint8_t c) {
        return static_cast<uint8_t>(std::clamp(static_cast<float>(c) * 17.0f * brightness, 0.0f, 255.0f));
    };
    return PackRGB565(shade(r), shade(g), shade(b));
}

// M142: `static_cast<int>(std::floor(f))` / `std::ceil(f)` on the
// rasterizers' float coordinates are real libm calls on the Vita
// (`floorf`/`ceilf` -- two of them per *painted pixel* for the texel
// address, four more per triangle for the bounding box; visible as `bl
// floorf` in the RasterizeTriangleT disassembly). Truncation toward zero
// is already what `static_cast<int>` does; floor and ceil differ from it
// only by the one step the fractional part puts on the wrong side --
// negative fractions for floor, positive for ceil -- so one compare and
// one conditional add/sub replaces the call. Bit-identical for every
// finite value whose truncated form fits an int: a float >= 2^24 has no
// fractional part left to lose, so the int->float round-trip the compare
// does is exact there and the adjustment never fires (and out-of-range /
// non-finite input is the same undefined cast the old code did anyway,
// on the same value). The tracked `.ppm` dumps check exactly this.
int FloorToInt(float f) {
    const int i = static_cast<int>(f);
    return i - (f < static_cast<float>(i) ? 1 : 0);
}

int CeilToInt(float f) {
    const int i = static_cast<int>(f);
    return i + (f > static_cast<float>(i) ? 1 : 0);
}

// M123: every rasterizer writes `ExpandRGB444(raw, 1.0f)`, a float multiply
// and clamp per channel per pixel. At brightness 1 it is a pure function of
// the 12-bit colour, so it is a 4096-entry table filled by that same
// function -- the same values, without the arithmetic.
//
// M142: the table moved out of a function-local `static`. That static is a
// thread-safe-initialization guard: every call -- i.e. every painted pixel,
// in every rasterizer -- paid a `dmb` + guard-word load + branch before it
// could index the table, and the guard kept the call itself from inlining
// (the Vita dump shows a plain `bl ExpandRGB444Full` in the pixel loop).
// At namespace scope the table is filled once during static init, the
// values are the same ones that same function produced, and the accessor
// below is a single masked load the compiler inlines everywhere.
const std::array<uint16_t, 4096> g_ExpandRGB444FullTable = [] {
    std::array<uint16_t, 4096> t{};
    for (int i = 0; i < 4096; ++i) t[static_cast<size_t>(i)] = ExpandRGB444(static_cast<uint16_t>(i), 1.0f);
    return t;
}();

uint16_t ExpandRGB444Full(uint16_t raw444) { return g_ExpandRGB444FullTable[raw444 & 0x0fff]; }

// M123: **which pixels of a row can be inside a triangle.** The rasterizers
// below test every pixel of the triangle's bounding box with three edge
// functions; a large near-camera triangle leaves half its box empty, and at
// a high Resolution that is most of the frame's work. On one row each edge
// function is linear in x, `w(x) = A*x + K`, so the inside run is an
// interval this solves for -- in double precision, and widened by the
// worst-case rounding of the float test the loop still runs on every pixel
// it visits. The narrowing only ever skips pixels that test would reject,
// so the output is identical bit for bit (the tracked .ppm dumps, and
// m119's narrowed-vs-full comparison at 3x, check exactly that). An edge
// too close to horizontal to bound a row reliably is simply not used.
bool g_SpanNarrowing = true;

void ClipRowToTriangle(const ProjectedVertex& a, const ProjectedVertex& b,
                       const ProjectedVertex& c, float area, int py, int boxW, int boxH,
                       int& lo, int& hi) {
    if (!g_SpanNarrowing) return;
    const double sy = static_cast<double>(py) + 0.5;
    const double sign = area > 0 ? 1.0 : -1.0;
    // The float test's error is a few ulps of its largest product, which is
    // bounded by the box's area; 4e-6 of it is a generous multiple of that.
    const double err = 4e-6 * (static_cast<double>(boxW) + 2.0) * (static_cast<double>(boxH) + 2.0);
    double xmin = static_cast<double>(lo), xmax = static_cast<double>(hi) + 1.0;
    auto edge = [&](const ProjectedVertex& p, const ProjectedVertex& q) {
        // w = (p.sx - x) * (q.sy - y) - (p.sy - y) * (q.sx - x)
        //   = x * (p.sy - q.sy) + [p.sx * (q.sy - y) - (p.sy - y) * q.sx]
        const double A = (static_cast<double>(p.sy) - q.sy) * sign;
        const double K = (static_cast<double>(p.sx) * (q.sy - sy) -
                          (static_cast<double>(p.sy) - sy) * q.sx) * sign;
        if (std::fabs(A) < 0.25) return;  // too flat to bound a row safely
        const double root = -K / A;
        const double slack = 1.0 + err / std::fabs(A);
        if (A > 0) {
            xmin = std::max(xmin, root - slack);
        } else {
            xmax = std::min(xmax, root + slack);
        }
    };
    edge(b, c);
    edge(c, a);
    edge(a, b);
    // Pixel px is sampled at px + 0.5.
    const double first = std::floor(xmin - 0.5);
    const double last = std::ceil(xmax - 0.5);
    if (first > lo) lo = static_cast<int>(std::min(first, static_cast<double>(hi) + 1.0));
    if (last < hi) hi = static_cast<int>(std::max(last, static_cast<double>(lo) - 1.0));
}

// Prepared once for the rows of a triangle. Keep the original numerator
// evaluation and division, so subpixel span boundaries stay exact.
class PreparedSpanClip {
public:
    PreparedSpanClip(bool enabled, const ProjectedVertex& a, const ProjectedVertex& b,
                     const ProjectedVertex& c, float area, int boxW, int boxH)
        : enabled_(enabled && g_SpanNarrowing) {
        if (!enabled_) return;
        sign_ = area > 0 ? 1.0 : -1.0;
        const double err = 4e-6 * (static_cast<double>(boxW) + 2.0) * (static_cast<double>(boxH) + 2.0);
        AddEdge(b, c, err);
        AddEdge(c, a, err);
        AddEdge(a, b, err);
    }
    void Clip(int py, int& lo, int& hi) const {
        if (!enabled_) return;
        const double sy = static_cast<double>(py) + 0.5;
        double xmin = static_cast<double>(lo), xmax = static_cast<double>(hi) + 1.0;
        for (unsigned i = 0; i < count_; ++i) {
            const Edge& edge = edges_[i];
            const double k = (edge.px * (edge.qy - sy) - (edge.py - sy) * edge.qx) * sign_;
            const double root = -k / edge.slope;
            if (edge.slope > 0) xmin = std::max(xmin, root - edge.slack);
            else xmax = std::min(xmax, root + edge.slack);
        }
        const double first = xmin - 0.5;
        const double last = xmax - 0.5;
        if (first >= static_cast<double>(lo) + 1.0)
            lo = static_cast<int>(std::min(std::floor(first), static_cast<double>(hi) + 1.0));
        if (last <= static_cast<double>(hi) - 1.0)
            hi = static_cast<int>(std::max(std::ceil(last), static_cast<double>(lo) - 1.0));
    }

private:
    struct Edge { double px, py, qx, qy, slope, slack; };
    void AddEdge(const ProjectedVertex& p, const ProjectedVertex& q, double err) {
        const double slope = (static_cast<double>(p.sy) - q.sy) * sign_;
        if (std::fabs(slope) < 0.25) return;
        edges_[count_++] = {p.sx, p.sy, q.sx, q.sy, slope, 1.0 + err / std::fabs(slope)};
    }
    Edge edges_[3];
    double sign_ = 1.0;
    unsigned count_ = 0;
    bool enabled_;
};

}  // namespace

void SetRasterSpanNarrowingForTest(bool enabled) { g_SpanNarrowing = enabled; }

namespace {

// The real detail-reduction mask (SurfaceFace_ClipAndDispatch, 0x1005d074):
// the texel index is AND-ed with 0x7f/0x7e/0x7c/0x78 depending on the
// triangle's own average view depth (its three vertices weighted 1:2:1,
// >>2), thresholded at 0x400/0x800/0xc00 raw world units -- i.e. 4/8/12
// tiles. Far geometry therefore samples a coarser texel grid, which is
// both what the original looks like and a cheap anti-aliasing measure at
// this resolution.
int SurfaceDetailMask(float depthA, float depthB, float depthC) {
    float avg = (depthA + 2.0f * depthB + depthC) * 0.25f;
    if (avg < 1024.0f) return 0x7f;
    if (avg < 2048.0f) return 0x7e;
    if (avg < 3072.0f) return 0x7c;
    return 0x78;
}

// Restrict the original rasterizer to the exact native pixel centres used
// by melee and auto-aim. Keep the full-frame box for coverage arithmetic.
struct ObjectProbeLayout {
    static constexpr int firstY = 104;
    static constexpr int stepY = 20;
    static constexpr int count = 5;
    static constexpr int lastY = firstY + (count - 1) * stepY;

    static int FirstRow(int minY) {
        return firstY + (std::max(0, minY - firstY) + stepY - 1) / stepY * stepY;
    }

    static int Index(int y) { return (y - firstY) / stepY; }
};

// Camera-space half planes bounding the five probe pixels. Expand by a
// pixel on either side so exclusion also respects the rasterizer's
// floor/ceil triangle bounds.
struct ObjectProbeFrustum {
    struct Plane {
        float slope;
        float length;

        explicit Plane(float value) : slope(value), length(std::sqrt(1.0f + value * value)) {}
        bool Excludes(float axis, float forward, float radius) const {
            return axis - slope * forward > radius * length;
        }
    };

    ObjectProbeFrustum(int width, int height, float focalX, float focalY)
        : left((width * 0.5f - (width / 2 - 1)) / focalX),
          right((width / 2 + 1 - width * 0.5f) / focalX),
          top((height * 0.5f - (ObjectProbeLayout::firstY - 1)) / focalY),
          bottom((ObjectProbeLayout::lastY + 1 - height * 0.5f) / focalY) {}

    bool Excludes(float x, float y, float forward, float radius) const {
        return forward + radius < kNearPlane ||
               left.Excludes(-x, forward, radius) || right.Excludes(x, forward, radius) ||
               top.Excludes(y, forward, radius) || bottom.Excludes(-y, forward, radius);
    }

    Plane left, right, top, bottom;
};

// M123: `kFast` is the above-native variant -- see RasterizeTriangle below.
template <bool kFast, bool kProbes = false>
void RasterizeTriangleT(Backbuffer* backbuffer, int width, float* depthBuffer, const RowSpan& rows,
                        const ProjectedVertex& a, const ProjectedVertex& b,
                        const ProjectedVertex& c, const Zone& zone, int textureIndex,
                        uint8_t hueGroup, bool preparedRaster = false) {
    float area = (b.sx - a.sx) * (c.sy - a.sy) - (b.sy - a.sy) * (c.sx - a.sx);
    if (std::fabs(area) < 1e-6f) return;
    const float invArea = 1.0f / area;  // M123, kFast only
    const int detailMask = SurfaceDetailMask(a.depthWorld, b.depthWorld, c.depthWorld);
    const uint8_t* texture = zone.textureSlotData(textureIndex);

    int minX = std::max(0, FloorToInt(std::min({a.sx, b.sx, c.sx})));
    int maxX = std::min(width - 1, CeilToInt(std::max({a.sx, b.sx, c.sx})));
    int minY = std::max(rows.begin, FloorToInt(std::min({a.sy, b.sy, c.sy})));
    int maxY = std::min(rows.end - 1, CeilToInt(std::max({a.sy, b.sy, c.sy})));
    if (minX > maxX || minY > maxY) return;
    const int centreX = width / 2;
    if constexpr (kProbes) {
        if (centreX < minX || centreX > maxX) return;
    }

    const PreparedSpanClip span(preparedRaster, a, b, c, area, maxX - minX + 1, maxY - minY + 1);
    const int firstY = kProbes ? ObjectProbeLayout::FirstRow(minY) : minY;
    const int lastY = kProbes ? std::min(maxY, ObjectProbeLayout::lastY) : maxY;
    for (int py = firstY; py <= lastY; py += kProbes ? ObjectProbeLayout::stepY : 1) {
        int rowLo = minX, rowHi = maxX;  // M123: see ClipRowToTriangle
        if (preparedRaster) span.Clip(py, rowLo, rowHi);
        else ClipRowToTriangle(a, b, c, area, py, maxX - minX + 1, maxY - minY + 1, rowLo, rowHi);
        if constexpr (kProbes) {
            rowLo = std::max(rowLo, centreX);
            rowHi = std::min(rowHi, centreX);
        }
        // M123: above native, the edge functions along a row are a start and
        // a slope (`w(x) = w(minX) + (x - minX) * dw`) instead of the full
        // form. Anchored at the box's own left edge, not the narrowed span's,
        // so a pixel's value never depends on where the narrowing began.
        const float rowSy = static_cast<float>(py) + 0.5f;
        const float rowSx = static_cast<float>(minX) + 0.5f;
        const float w0Lo = (b.sx - rowSx) * (c.sy - rowSy) - (b.sy - rowSy) * (c.sx - rowSx);
        const float w1Lo = (c.sx - rowSx) * (a.sy - rowSy) - (c.sy - rowSy) * (a.sx - rowSx);
        const float w2Lo = (a.sx - rowSx) * (b.sy - rowSy) - (a.sy - rowSy) * (b.sx - rowSx);
        const float dw0 = b.sy - c.sy, dw1 = c.sy - a.sy, dw2 = a.sy - b.sy;
        for (int px = rowLo; px <= rowHi; ++px) {
            float w0, w1, w2;
            if constexpr (kFast) {
                const float dx = static_cast<float>(px - minX);
                w0 = w0Lo + dx * dw0;
                w1 = w1Lo + dx * dw1;
                w2 = w2Lo + dx * dw2;
            } else {
                float sx = static_cast<float>(px) + 0.5f;
                float sy = static_cast<float>(py) + 0.5f;
                w0 = (b.sx - sx) * (c.sy - sy) - (b.sy - sy) * (c.sx - sx);
                w1 = (c.sx - sx) * (a.sy - sy) - (c.sy - sy) * (a.sx - sx);
                w2 = (a.sx - sx) * (b.sy - sy) - (a.sy - sy) * (b.sx - sx);
            }
            bool inside = (w0 >= 0 && w1 >= 0 && w2 >= 0) || (w0 <= 0 && w1 <= 0 && w2 <= 0);
            if (!inside) continue;
            float l0, l1, l2;
            if constexpr (kFast) {
                l0 = w0 * invArea;
                l1 = w1 * invArea;
                l2 = w2 * invArea;
            } else {
                l0 = w0 / area;
                l1 = w1 / area;
                l2 = w2 / area;
            }

            float invW = l0 * a.invW + l1 * b.invW + l2 * c.invW;
            if (invW <= 0.0f) continue;
            const int depthIndex = kProbes ? ObjectProbeLayout::Index(py) : py * width + px;
            if (invW <= depthBuffer[static_cast<size_t>(depthIndex)]) continue;  // farther, skip

            float u, v;
            if constexpr (kFast) {
                const float rcpW = 1.0f / invW;
                u = (l0 * a.u + l1 * b.u + l2 * c.u) * rcpW;
                v = (l0 * a.v + l1 * b.v + l2 * c.v) * rcpW;
            } else {
                u = (l0 * a.u + l1 * b.u + l2 * c.u) / invW;
                v = (l0 * a.v + l1 * b.v + l2 * c.v) / invW;
            }
            // Real texel addressing: `mask & (uv >> 8)` -- a *wrap*, not a
            // clamp, so a surface whose real .sur shift makes its texture
            // repeat several times across a face genuinely tiles (see
            // zone.h's SurfaceUv()). u/v already carry texel units here,
            // so the >>8 is folded into that conversion; floor() handles
            // negative coordinates (real uOffset/vOffset values are often
            // negative) correctly before the mask wraps them.
            int tx = FloorToInt(u) & detailMask;
            int ty = FloorToInt(v) & detailMask;

            // The detail mask confines both coordinates to [0, 127].
            // Preserve checked sampling for incomplete slots in truncated assets.
            uint8_t texel = texture ? texture[ty * 128 + tx] : zone.TexelAt(textureIndex, tx, ty);
            // Per-pixel light, affinely interpolated across the triangle
            // exactly like the original's per-scanline interpolation of
            // the same value -- this is what selects the `.zlu` brightness
            // rung, so brightness is baked into the palette lookup rather
            // than applied as a post-hoc RGB scale (ExpandRGB444 gets a
            // flat 1.0 below, same as the unlit model rasterizer).
            float lightF = l0 * a.light + l1 * b.light + l2 * c.light;
            uint16_t lightLevel = static_cast<uint16_t>(
                std::clamp(lightF, 0.0f, static_cast<float>(kMaxLightLevel)));
            uint16_t raw444 = zone.PaletteColor(hueGroup, lightLevel, texel);
            if (raw444 == 0x0f0f) continue;  // chroma-key cutout (docs/GRAPHICS_FORMAT.md)

            if constexpr (kProbes) {
                depthBuffer[static_cast<size_t>(depthIndex)] = invW;
                continue;
            }
            // M89: the fog remap, last, on the finished colour word --
            // exactly where CompositeSceneBufferToScreen applies it. The
            // chroma-key test stays *above* it because the engine's
            // rasterizer tests the palette read, not the fogged result.
            const float fogF = l0 * a.fog + l1 * b.fog + l2 * c.fog;
            raw444 = zone.FogColor(FogLevelOf(fogF), raw444);

            depthBuffer[static_cast<size_t>(depthIndex)] = invW;
            backbuffer->SetPixel(px, py, ExpandRGB444Full(raw444));
        }
    }
}

// Same rasterizer shape as RasterizeTriangle above, but samples a
// model's own raw pixel data directly (no zone .sur/.ztx/.zlu
// palette/atlas indirection -- see world/model_archive.h) and u/v are
// already texel-space pixel coordinates rather than the tile renderer's
// 0..1 UVs (docs/MODEL_FORMAT.md's UV table is itself an 8.8-ish
// fixed-point pixel coordinate, so no extra *width/*height scale is
// needed here, just a clamp).
// `asSkybox` (M70) switches this to the behaviour of the engine's separate
// skybox rasterizer, `RoomFace_RasterizeTextured` (0x10055f38), whose whole
// inner loop is one store:
//
//     *dst = texel | 0x7fff0000;
//
// -- the same far-depth word `Render3DScene`'s flat background fill writes.
// No depth compare, no depth write, no light term, no chroma-key cutout.
// Here that means: don't read or write depthBuffer (so every wall and actor
// drawn afterwards passes its own test over the sky), and don't scale by
// the M35 light/fog factor. Skipping the cutout is faithful rather than
// load-bearing -- no shipped `.zsk` skin contains a single 0x0f0f texel.
template <bool kFast, bool kProbes = false>
void RasterizeModelTriangleT(Backbuffer* backbuffer, int width, float* depthBuffer,
                            const RowSpan& rows,
                             const ProjectedVertex& a, const ProjectedVertex& b,
                             const ProjectedVertex& c, const Model& model, int skinIndex,
                             bool asSkybox, uint8_t* objectIds,
                             uint8_t objectId, int flashLevel,
                             const Zone* zone, bool preparedRaster = false,
                             float* objectIdDepths = nullptr) {
    // M66: a model with no skin pixels has nothing to sample. Every texel
    // would come back as the chroma key anyway (Model::TexelAt returns
    // 0x0f0f for any out-of-range coordinate), so this changes nothing
    // that reaches the screen -- but without it the `std::clamp(..., 0,
    // model.width - 1)` calls below are handed `hi < lo`, which is
    // undefined behaviour and which a Debug MSVC STL turns into an
    // outright `abort()` ("invalid bounds arguments passed to std::clamp").
    //
    // This is not hypothetical: nine of the twenty-one shipped zones --
    // broken1, broken2, crypt1, crypt2, crypt3, erthcave, ffarena,
    // lothcav and twilite -- ship a `.zsk` whose texture header reads
    // skinCount=256, width=256, **height=0**, so entering any of them killed
    // a Debug build on the first frame. M70 answers why those nine say that
    // and stops them arriving here at all (ParseSkyboxResource); this guard
    // stays because it is about the rasterizer's own precondition.
    if (model.width <= 0 || model.height <= 0 || model.skinCount <= 0) return;

    float area = (b.sx - a.sx) * (c.sy - a.sy) - (b.sy - a.sy) * (c.sx - a.sx);
    if (std::fabs(area) < 1e-6f) return;
    const float invArea = 1.0f / area;  // M123, kFast only

    int minX = std::max(0, FloorToInt(std::min({a.sx, b.sx, c.sx})));
    int maxX = std::min(width - 1, CeilToInt(std::max({a.sx, b.sx, c.sx})));
    int minY = std::max(rows.begin, FloorToInt(std::min({a.sy, b.sy, c.sy})));
    int maxY = std::min(rows.end - 1, CeilToInt(std::max({a.sy, b.sy, c.sy})));
    if (minX > maxX || minY > maxY) return;
    const int centreX = width / 2;
    if constexpr (kProbes) {
        if (centreX < minX || centreX > maxX) return;
    }

    const PreparedSpanClip span(preparedRaster, a, b, c, area, maxX - minX + 1, maxY - minY + 1);
    const int firstY = kProbes ? ObjectProbeLayout::FirstRow(minY) : minY;
    const int lastY = kProbes ? std::min(maxY, ObjectProbeLayout::lastY) : maxY;
    for (int py = firstY; py <= lastY; py += kProbes ? ObjectProbeLayout::stepY : 1) {
        int rowLo = minX, rowHi = maxX;  // M123: see ClipRowToTriangle
        if (preparedRaster) span.Clip(py, rowLo, rowHi);
        else ClipRowToTriangle(a, b, c, area, py, maxX - minX + 1, maxY - minY + 1, rowLo, rowHi);
        if constexpr (kProbes) {
            rowLo = std::max(rowLo, centreX);
            rowHi = std::min(rowHi, centreX);
        }
        // M123: above native, the edge functions along a row are a start and
        // a slope (`w(x) = w(minX) + (x - minX) * dw`) instead of the full
        // form. Anchored at the box's own left edge, not the narrowed span's,
        // so a pixel's value never depends on where the narrowing began.
        const float rowSy = static_cast<float>(py) + 0.5f;
        const float rowSx = static_cast<float>(minX) + 0.5f;
        const float w0Lo = (b.sx - rowSx) * (c.sy - rowSy) - (b.sy - rowSy) * (c.sx - rowSx);
        const float w1Lo = (c.sx - rowSx) * (a.sy - rowSy) - (c.sy - rowSy) * (a.sx - rowSx);
        const float w2Lo = (a.sx - rowSx) * (b.sy - rowSy) - (a.sy - rowSy) * (b.sx - rowSx);
        const float dw0 = b.sy - c.sy, dw1 = c.sy - a.sy, dw2 = a.sy - b.sy;
        for (int px = rowLo; px <= rowHi; ++px) {
            const int depthIndex = kProbes ? ObjectProbeLayout::Index(py) : py * width + px;
            if (preparedRaster && asSkybox && depthBuffer[depthIndex] != 0.0f) continue;
            float w0, w1, w2;
            if constexpr (kFast) {
                const float dx = static_cast<float>(px - minX);
                w0 = w0Lo + dx * dw0;
                w1 = w1Lo + dx * dw1;
                w2 = w2Lo + dx * dw2;
            } else {
                float sx = static_cast<float>(px) + 0.5f;
                float sy = static_cast<float>(py) + 0.5f;
                w0 = (b.sx - sx) * (c.sy - sy) - (b.sy - sy) * (c.sx - sx);
                w1 = (c.sx - sx) * (a.sy - sy) - (c.sy - sy) * (a.sx - sx);
                w2 = (a.sx - sx) * (b.sy - sy) - (a.sy - sy) * (b.sx - sx);
            }
            bool inside = (w0 >= 0 && w1 >= 0 && w2 >= 0) || (w0 <= 0 && w1 <= 0 && w2 <= 0);
            if (!inside) continue;
            float l0, l1, l2;
            if constexpr (kFast) {
                l0 = w0 * invArea;
                l1 = w1 * invArea;
                l2 = w2 * invArea;
            } else {
                l0 = w0 / area;
                l1 = w1 / area;
                l2 = w2 / area;
            }

            float invW = l0 * a.invW + l1 * b.invW + l2 * c.invW;
            if (invW <= 0.0f) continue;
            if (!asSkybox && invW <= depthBuffer[static_cast<size_t>(depthIndex)]) {
                continue;  // farther, skip
            }
            // M123: the sky fills only what nothing opaque claimed.
            if (!preparedRaster && asSkybox && depthBuffer[static_cast<size_t>(depthIndex)] != 0.0f) continue;

            float u, v;
            if constexpr (kFast) {
                const float rcpW = 1.0f / invW;
                u = (l0 * a.u + l1 * b.u + l2 * c.u) * rcpW;
                v = (l0 * a.v + l1 * b.v + l2 * c.v) * rcpW;
            } else {
                u = (l0 * a.u + l1 * b.u + l2 * c.u) / invW;
                v = (l0 * a.v + l1 * b.v + l2 * c.v) / invW;
            }
            // Post-M134: wrapped, not clamped. Poly3D_RasterizeTextured
            // addresses `(mask & u) + ((mask & v) << sizeClass)` with
            // `mask = (1 << sizeClass) - 1` (RoomFace_RasterizeTextured
            // does the same with a fixed 0xff), and the shipped UVs rely
            // on it: sword.bin's 16x16 skin is addressed out to u=42,
            // v=64. Clamping smeared the skin's last column -- blue on all
            // five weapon models -- over every bandit's blade. Every
            // texture is a square power of two.
            int tx = static_cast<int>(u) & (model.width - 1);
            int ty = static_cast<int>(v) & (model.height - 1);

            uint16_t raw444 = model.TexelAt(skinIndex, tx, ty);
            if (asSkybox) {
                if constexpr (!kProbes) backbuffer->SetPixel(px, py, ExpandRGB444Full(raw444));
                continue;
            }
            if (raw444 == 0x0f0f) continue;  // chroma-key cutout

            depthBuffer[static_cast<size_t>(depthIndex)] = invW;
            // M89 -- **models are not lit at all**, and M35's RGB scale by
            // cell light is why every large model, every roof and every
            // loot bag in this port read far too dark.
            //
            // M35 wrote, correctly, that the actor pipeline computes
            // `intensity = clamp(vertexZ * engine[+0x5c8] >> 8, 0,
            // 0xffff)`, ORs its top nibble into the colour word, and lets
            // CompositeSceneBufferToScreen resolve that through the
            // `engine+0x5c4` table -- and then, because neither the factor
            // nor the table had been extracted, substituted the *surface*
            // pipeline's `cellLight - depth/2` as an RGB scale.
            //
            // Both are extracted now. `engine+0x5c8` is
            // `0x10000 / (visibilityTier.maxSteps / 2)`, written at the
            // top of TileGrid_RaycastVisibility; `engine+0x5c4` is the
            // whole of `<zone>.zfg`, a ninth per-zone file. And with the
            // real path in place the substitution has to go: reading
            // `Poly3D_RasterizeTextured_v3`'s inner loop, the pixel it
            // stores is
            //
            //     *dst = texel | (fog & 0xf000) | (depth << 16);
            //
            // where `texel` is a straight 16bpp read out of the model's
            // own skin. No palette, no rung, no light term anywhere in the
            // actor pipeline -- a model carries its own lit-looking RGB444
            // artwork and the engine only fogs it. So: full texture
            // colour, fog, nothing else.
            //
            // M85: the stencil half of the real actor rasterizers --
            // `*(u8 *)(engine + 0x5b8 + x + y * 0xb0) = objectId`, at
            // every pixel actually drawn, after the chroma-key cutout and
            // after the depth test, which is where the engine has it too.
            // That ordering is the whole point: what the buffer holds is
            // what you can *see*, so a creature behind a wall or behind
            // another creature cannot be the one the melee search finds.
            if (objectIds != nullptr && objectId != 0) {
                objectIds[static_cast<size_t>(depthIndex)] = objectId;
                // The depth this stamp went in at. A later id-0 model may
                // push `depthBuffer` further without touching the id, so a
                // reader that has to replay chunks in submission order (the
                // probe walk) needs to know how near the id itself was to
                // tell whether that write would have been accepted at all.
                if (objectIdDepths != nullptr) objectIdDepths[static_cast<size_t>(depthIndex)] = invW;
            }
            if constexpr (kProbes) continue;
            // M86: `Poly3D_RasterizeTextured_v8`'s replacement for the
            // texel -- a read out of the ramp row `flashLevel`, indexed by
            // the texel's own red nibble, with no light term (v8 is one of
            // the fade=N variants). See zone_renderer.h's HitFlashRamps.
            if (flashLevel >= 0) {
                const HitFlashRamps& ramps = FlashRamps();
                const int row = std::clamp(flashLevel, 0, 13);
                const int step = (raw444 >> 8) & 0xF;
                backbuffer->SetPixel(px, py, ExpandRGB444Full(ramps.entry[row][step]));
                continue;
            }
            const float fogF = l0 * a.fog + l1 * b.fog + l2 * c.fog;
            if (zone != nullptr) raw444 = zone->FogColor(FogLevelOf(fogF), raw444);
            backbuffer->SetPixel(px, py, ExpandRGB444Full(raw444));
        }
    }
}

// M123: **the above-native rasterizers trade the last bit for speed.** Five
// float divides a pixel (three barycentric `w / area`, two perspective
// `/ invW`) become one reciprocal and multiplies. That moves results in the
// last bit, so it is used only when the frame is larger than the device's:
// at Resolution Original every pixel is still the arithmetic the tracked
// .ppm dumps pin. Chosen by the target's size, never by the band schedule,
// so a banded frame and a one-pass frame of the same size stay identical.
//
// M141: **on the Vita the fast variant is not an above-native choice at
// all.** Cortex-A9's VFPv3 has no hardware float divide, so every `/` in the
// inner loop is a software `__aeabi_fdiv` call. At the native 176x208 the
// slow path pays five of them for a pixel that shades, and still three for
// every pixel the depth test rejects before it ever reaches a texel; the fast
// path pays one and zero. The two differ only in the last bit -- precisely
// the bit the tracked .ppm dumps pin -- and nothing on this target compares
// against those dumps, so that fidelity is not worth a fifth of the frame.
// Everywhere else the original rule stands: the target's size picks the
// variant, never the band schedule, so a banded frame and a one-pass frame
// of the same size stay identical.
constexpr bool kNativeUsesFastRaster =
#ifdef SK_VITA
    true;
#else
    false;
#endif

void RasterizeTriangle(Backbuffer& backbuffer, std::vector<float>& depthBuffer, const RowSpan& rows,
                        const ProjectedVertex& a, const ProjectedVertex& b,
                        const ProjectedVertex& c, const Zone& zone, int textureIndex,
                        uint8_t hueGroup, bool preparedRaster = false) {
    if (kNativeUsesFastRaster || backbuffer.width() > Backbuffer::kWidth) {
        RasterizeTriangleT<true>(&backbuffer, backbuffer.width(), depthBuffer.data(), rows, a, b, c, zone, textureIndex,
                                 hueGroup, preparedRaster);
    } else {
        RasterizeTriangleT<false>(&backbuffer, backbuffer.width(), depthBuffer.data(), rows, a, b, c, zone, textureIndex,
                                  hueGroup, preparedRaster);
    }
}

void RasterizeModelTriangle(Backbuffer& backbuffer, std::vector<float>& depthBuffer,
                            const RowSpan& rows, const ProjectedVertex& a,
                            const ProjectedVertex& b, const ProjectedVertex& c,
                            const Model& model, int skinIndex, bool asSkybox = false,
                            uint8_t* objectIds = nullptr, uint8_t objectId = 0,
                            int flashLevel = -1, const Zone* zone = nullptr, bool preparedRaster = false) {
    if (kNativeUsesFastRaster || backbuffer.width() > Backbuffer::kWidth) {
        RasterizeModelTriangleT<true>(&backbuffer, backbuffer.width(), depthBuffer.data(), rows, a, b, c, model, skinIndex,
                                      asSkybox, objectIds, objectId, flashLevel, zone, preparedRaster);
    } else {
        RasterizeModelTriangleT<false>(&backbuffer, backbuffer.width(), depthBuffer.data(), rows, a, b, c, model, skinIndex,
                                       asSkybox, objectIds, objectId, flashLevel, zone, preparedRaster);
    }
}

// M119: a billboard after projection -- what FillBillboard needs to draw it.
struct BillboardQuad {
    const Sprite* sprite;
    float x0, x1, y0, y1, spanX, spanY, invW;
    int blendMode, level;
#ifdef SK_VITA_GXM_VS_TRANSFORM
    // View-space anchor and half extents for the vertex-shader projection
    // (the screen-space corners above still drive the near cull and the
    // software blit, which need them).
    float right = 0, up = 0, halfW = 0, halfH = 0;
#endif
};

// M119: the second half of the billboard blit -- everything after the quad
// is projected -- split out so a recorded frame can replay it per band.
void FillBillboard(Backbuffer& backbuffer, std::vector<float>& depthBuffer, const RowSpan& rows,
                   const BillboardQuad& q) {
    const Sprite* sprite = q.sprite;
    const float x0 = q.x0, x1 = q.x1, y0 = q.y0, y1 = q.y1;
    const float spanX = q.spanX, spanY = q.spanY, invW = q.invW;
    const int blendMode = q.blendMode, level = q.level;
    const int px0 = std::max(0, FloorToInt(x0));
    const int px1 = std::min(backbuffer.width(), CeilToInt(x1));
    const int py0 = std::max(rows.begin, FloorToInt(y0));
    const int py1 = std::min(rows.end, CeilToInt(y1));

    for (int py = py0; py < py1; ++py) {
        const int sy = static_cast<int>((static_cast<float>(py) + 0.5f - y0) / spanY *
                                         static_cast<float>(sprite->height));
        if (sy < 0 || sy >= sprite->height) continue;
        uint16_t* row = backbuffer.Row(py);
        for (int px = px0; px < px1; ++px) {
            const int sx = static_cast<int>((static_cast<float>(px) + 0.5f - x0) / spanX *
                                             static_cast<float>(sprite->width));
            if (sx < 0 || sx >= sprite->width) continue;
            const size_t si = static_cast<size_t>(sy) * static_cast<size_t>(sprite->width) +
                              static_cast<size_t>(sx);
            // The real blit's own colour-key test (`!= 0x0f0f`), which the
            // decoder already turned into this mask.
            if (!sprite->opaque[si]) continue;
            const size_t di = static_cast<size_t>(py) * backbuffer.width() + static_cast<size_t>(px);
            if (invW <= depthBuffer[di]) continue;  // something nearer is already there
            const uint16_t src = sprite->pixels[si];
            uint16_t out = src;
            if (blendMode == 1) {
                // `(src >> k & mask) + (dst >> k & mask)` on 4-bit channels
                // in the original; the same weights on this port's RGB565.
                const uint16_t dst = row[px];
                auto mix = [&](int shift, int mask) {
                    const int s = (src >> shift) & mask;
                    const int d = (dst >> shift) & mask;
                    int v = 0;
                    if (level == 1) v = (s + 3 * d) / 4;
                    else if (level == 2) v = (s + d) / 2;
                    else v = (3 * s + d) / 4;
                    return v > mask ? mask : v;
                };
                out = static_cast<uint16_t>((mix(11, 0x1f) << 11) | (mix(5, 0x3f) << 5) |
                                             mix(0, 0x1f));
            }
            row[px] = out;
            depthBuffer[di] = invW;
        }
    }
}

// M119: where the submit functions below send each primitive once it is
// projected.
//
// A *direct* sink rasterizes it on the spot over the whole frame -- the
// single pass this renderer always was, and still is at the original
// 176x208. A *recording* sink stores it instead, in submission order, so
// that at a higher Resolution the transform, clip and projection happen
// once and the horizontal bands (see ZoneRenderer::Render) only rasterize:
// each band replays the list over its own rows. Replaying calls exactly the
// rasterizer the direct sink would have, with exactly the values it would
// have passed, so a band's pixels are the one-pass frame's pixels.
// A tiny model triangle often fits between all pixel centers. Use the
// exact same affine edge evaluation as the Vita model rasterizer. Not
// compiled away anymore: the frame's face loop counts how many faces this
// would drop, as a diagnostic (the original-* variants always had it).
bool TinyModelTriangleMayCover(const ProjectedVertex& a, const ProjectedVertex& b,
                               const ProjectedVertex& c, int width, int height) {
    const int minX = std::max(0, FloorToInt(std::min({a.sx, b.sx, c.sx})));
    const int maxX = std::min(width - 1, CeilToInt(std::max({a.sx, b.sx, c.sx})));
    const int minY = std::max(0, FloorToInt(std::min({a.sy, b.sy, c.sy})));
    const int maxY = std::min(height - 1, CeilToInt(std::max({a.sy, b.sy, c.sy})));
    if (minX > maxX || minY > maxY) return false;
    if ((maxX - minX + 1) * (maxY - minY + 1) > 4) return true;

    const float sx = static_cast<float>(minX) + 0.5f;
    const float dw0 = b.sy - c.sy, dw1 = c.sy - a.sy, dw2 = a.sy - b.sy;
    for (int py = minY; py <= maxY; ++py) {
        const float sy = static_cast<float>(py) + 0.5f;
        const float w0Lo = (b.sx - sx) * (c.sy - sy) - (b.sy - sy) * (c.sx - sx);
        const float w1Lo = (c.sx - sx) * (a.sy - sy) - (c.sy - sy) * (a.sx - sx);
        const float w2Lo = (a.sx - sx) * (b.sy - sy) - (a.sy - sy) * (b.sx - sx);
        for (int px = minX; px <= maxX; ++px) {
            const float dx = static_cast<float>(px - minX);
            const float w0 = w0Lo + dx * dw0, w1 = w1Lo + dx * dw1, w2 = w2Lo + dx * dw2;
            if ((w0 >= 0 && w1 >= 0 && w2 >= 0) ||
                (w0 <= 0 && w1 <= 0 && w2 <= 0)) return true;
        }
    }
    return false;
}

struct ModelProjection {
    ViewVertex view;
    ProjectedVertex screen;
    bool ready = false;
};

class TriangleSink {
public:
    TriangleSink(Backbuffer& backbuffer, std::vector<float>& depthBuffer, bool recording,
                 bool cacheModelProjection, bool preparedRaster, bool resolveModelPositions)
        : backbuffer_(&backbuffer), depthBuffer_(&depthBuffer), recording_(recording),
          width_(backbuffer.width()), height_(backbuffer.height()),
          cacheModelProjection_(cacheModelProjection), preparedRaster_(preparedRaster),
          resolveModelPositions_(resolveModelPositions) {}

    // M129: a sink that fills a GpuFrame (render3d/gpu_frame.h) -- the same
    // projected triangles, for a graphics card to rasterize. There is no
    // backbuffer and no depth plane on this side at all.
    TriangleSink(GpuFrame& gpu, int width, int height, bool cacheModelProjection,
                 bool subpixelReject = false)
        : backbuffer_(nullptr), depthBuffer_(nullptr), recording_(true), gpu_(&gpu),
          width_(width), height_(height), cacheModelProjection_(cacheModelProjection),
          subpixelReject_(subpixelReject) {}

    // True when the emit for this sink must skip a face that covers no
    // pixel centre (ZoneRenderer::subpixelModelReject). Only the GpuFrame
    // sink ever answers true: the software and probe sinks rasterize the
    // face themselves and keep the record the bands replay.
    bool rejectsSubpixelFaces() const { return subpixelReject_; }

    // Faces this sink dropped for covering no pixel centre (zero unless
    // rejectsSubpixelFaces()). The render report prints it next to the
    // `tiny drop` counter; while this sink scores, the loop's countEmit
    // skips the same walk and the report shows this number for both.
    int subpixelDropped() const { return subpixelDropped_; }

    TriangleSink(int width, int height, float* probeDepth, uint8_t* probeIds,
                 float* probeIdDepth = nullptr)
        : backbuffer_(nullptr), depthBuffer_(nullptr), recording_(false),
          probeDepth_(probeDepth), probeIds_(probeIds), probeIdDepth_(probeIdDepth),
          width_(width), height_(height) {}

    uint32_t gpuVertexCount() const { return static_cast<uint32_t>(gpu_->vertices.size()); }

#ifdef SK_VITA_GXM_VS_TRANSFORM
    // True when this sink fills a GpuFrame for the vertex-shader
    // projection: vertices then keep view-space right/up and raw u/v for
    // world_v.cg to project. Software and probe sinks -- anything that
    // rasterizes the ProjectedVertex itself -- always answer false.
    bool gpuViewSpace() const { return gpu_ != nullptr; }
#endif

    int width() const { return width_; }
    int height() const { return height_; }

    // M141: how many primitives this sink holds -- the frame's triangle
    // load, which is what the HUD's CMD counter reads. Only a recording
    // sink has any; a direct (one-pass) sink rasterizes as it goes.
    size_t commandCount() const { return commands_.size(); }

    std::array<size_t, 4> RecordingCounts() const {
        return {commands_.size(), surfaces_.size(), models_.size(), quads_.size()};
    }
    void ReserveRecording(const std::array<size_t, 4>& previous) {
        auto reserve = [](auto& vector, size_t count) {
            constexpr size_t limit = 8192;
            if (count && count <= limit)
                vector.reserve(std::min(limit, count + count / 8 + 4));
        };
        reserve(commands_, previous[0]);
        reserve(surfaces_, previous[1]);
        reserve(models_, previous[2]);
        reserve(quads_, previous[3]);
    }

    bool ResolveModelPositions() const { return resolveModelPositions_; }

    ModelProjection* BeginModelProjection(const Model& model) {
        // Cache models whose triangle corners reuse enough vertex indices.
        if (!cacheModelProjection_ || model.vertsPerFrame <= 0 ||
            model.faces.size() <= static_cast<size_t>(model.vertsPerFrame)) return nullptr;
        modelProjection_.clear();
        modelProjection_.resize(static_cast<size_t>(model.vertsPerFrame));
        return modelProjection_.data();
    }

    void Surface(const ProjectedVertex& a, const ProjectedVertex& b, const ProjectedVertex& c,
                 const Zone& zone, int textureIndex, uint8_t hueGroup) {
        if (probeDepth_) {
            if (kNativeUsesFastRaster || width_ > Backbuffer::kWidth) {
                RasterizeTriangleT<true, true>(nullptr, width_, probeDepth_, FullFrame(),
                                               a, b, c, zone, textureIndex, hueGroup);
            } else {
                RasterizeTriangleT<false, true>(nullptr, width_, probeDepth_, FullFrame(),
                                                a, b, c, zone, textureIndex, hueGroup);
            }
            return;
        }
        if (gpu_) {
            const uint32_t params =
                (static_cast<uint32_t>(textureIndex) & 0xffu) |
                (static_cast<uint32_t>(hueGroup & 0x3) << 8) |
                (static_cast<uint32_t>(SurfaceDetailMask(a.depthWorld, b.depthWorld, c.depthWorld))
                 << 16);
            GpuBatch& batch = GpuBatchFor(GpuBatch::Kind::Surface, nullptr, 0, -1);
            GpuEmit(batch, a, params);
            GpuEmit(batch, b, params);
            GpuEmit(batch, c, params);
            return;
        }
        if (!recording_) {
            RasterizeTriangle(*backbuffer_, *depthBuffer_, FullFrame(), a, b, c, zone, textureIndex,
                              hueGroup, preparedRaster_);
            return;
        }
        surfaces_.push_back(SurfaceTri{a, b, c, &zone, textureIndex, hueGroup});
        Record(Kind::Surface, surfaces_.size() - 1, a, b, c);
    }

    void ModelTriangle(const ProjectedVertex& a, const ProjectedVertex& b,
                       const ProjectedVertex& c, const Model& model, int skinIndex, bool asSkybox,
                       uint8_t* objectIds, uint8_t objectId, int flashLevel, const Zone* zone,
                       bool partialVisibility) {
#ifdef SK_VITA_CPU_MODEL_CACHE
        // Keep the direct path free of an extra bounding-box pass.
        if (!gpu_ && recording_ && cacheModelProjection_ &&
            !TinyModelTriangleMayCover(a, b, c, width_, height_))
            return;
#endif
        if (probeDepth_) {
            if (kNativeUsesFastRaster || width_ > Backbuffer::kWidth) {
                RasterizeModelTriangleT<true, true>(nullptr, width_, probeDepth_, FullFrame(),
                    a, b, c, model, skinIndex, false, probeIds_, objectId, -1, zone,
                    /*preparedRaster=*/false, probeIdDepth_);
            } else {
                RasterizeModelTriangleT<false, true>(nullptr, width_, probeDepth_, FullFrame(),
                    a, b, c, model, skinIndex, false, probeIds_, objectId, -1, zone,
                    /*preparedRaster=*/false, probeIdDepth_);
            }
            return;
        }
        if (gpu_) {
            // Same edge walk countEmit scores as `tiny drop`: the face
            // covers no pixel centre, so the GPU rasterizer would paint
            // nothing for it while its vertices still cost a staged-pack
            // slot and a slice of the GXM draw. Opt-in (see the flag's
            // header comment) so the reference smoke frames stay byte-for-
            // byte identical with it off.
            if (subpixelReject_ &&
                !TinyModelTriangleMayCover(a, b, c, width_, height_)) {
                ++subpixelDropped_;
                return;
            }
            GpuBatch& batch = GpuBatchFor(asSkybox ? GpuBatch::Kind::Sky : GpuBatch::Kind::Model,
                                         &model, skinIndex, asSkybox ? -1 : flashLevel,
                                         partialVisibility);
            GpuEmit(batch, a, 0);
            GpuEmit(batch, b, 0);
            GpuEmit(batch, c, 0);
            return;
        }
        if (!recording_) {
            RasterizeModelTriangle(*backbuffer_, *depthBuffer_, FullFrame(), a, b, c, model,
                                   skinIndex, asSkybox, objectIds, objectId, flashLevel, zone, preparedRaster_);
            return;
        }
        models_.push_back(
            ModelTri{a, b, c, &model, skinIndex, asSkybox, objectIds, objectId, flashLevel, zone});
        Record(Kind::Model, models_.size() - 1, a, b, c);
    }

    void Billboard(const BillboardQuad& q) {
        if (gpu_) {
            // Two triangles over the quad. `u`/`v` run 0..1 across the sprite
            // and the depth is the one value the software blit tests with.
            GpuBatch batch;
            batch.kind = GpuBatch::Kind::Billboard;
            batch.firstVertex = static_cast<uint32_t>(gpu_->vertices.size());
            batch.sprite = q.sprite;
            batch.blendMode = q.blendMode;
            batch.blendLevel = q.level;
#ifdef SK_VITA_GXM_VS_TRANSFORM
            // View-space corners: right +- halfW, and up .. up + 2*halfH
            // (the top edge the screen y0 was solved from). Index 0 of ys
            // is that top edge, the same corner q.y0 names in screen space.
            const float xs[2] = {q.right - q.halfW, q.right + q.halfW};
            const float ys[2] = {q.up + 2.0f * q.halfH, q.up};
#else
            const float xs[2] = {q.x0, q.x1}, ys[2] = {q.y0, q.y1};
#endif
            constexpr int kCorners[6][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}};
            for (const auto& corner : kCorners) {
                GpuVertex v;
                v.x = xs[corner[0]];
                v.y = ys[corner[1]];
                v.invW = q.invW;
#ifdef SK_VITA_GXM_VS_TRANSFORM
                v.uOverW = static_cast<float>(corner[0]);
                v.vOverW = static_cast<float>(corner[1]);
#else
                v.uOverW = static_cast<float>(corner[0]) * q.invW;
                v.vOverW = static_cast<float>(corner[1]) * q.invW;
#endif
                gpu_->vertices.push_back(v);
            }
            batch.vertexCount = 6;
            gpu_->batches.push_back(batch);
            return;
        }
        if (!recording_) {
            FillBillboard(*backbuffer_, *depthBuffer_, FullFrame(), q);
            return;
        }
        quads_.push_back(q);
        commands_.push_back(Command{Kind::Billboard, quads_.size() - 1, FloorToInt(q.y0),
                                    CeilToInt(q.y1)});
    }

    // Draws every recorded primitive, in order, clipped to `rows`.
    void Replay(const RowSpan& rows) const {
        for (const Command& cmd : commands_) {
            if (cmd.maxY < rows.begin || cmd.minY >= rows.end) continue;
            switch (cmd.kind) {
                case Kind::Surface: {
                    const SurfaceTri& t = surfaces_[cmd.index];
                    RasterizeTriangle(*backbuffer_, *depthBuffer_, rows, t.a, t.b, t.c, *t.zone,
                                      t.textureIndex, t.hueGroup, preparedRaster_);
                    break;
                }
                case Kind::Model: {
                    const ModelTri& t = models_[cmd.index];
                    RasterizeModelTriangle(*backbuffer_, *depthBuffer_, rows, t.a, t.b, t.c,
                                           *t.model, t.skinIndex, t.asSkybox, t.objectIds,
                                           t.objectId, t.flashLevel, t.zone, preparedRaster_);
                    break;
                }
                case Kind::Billboard:
                    FillBillboard(*backbuffer_, *depthBuffer_, rows, quads_[cmd.index]);
                    break;
            }
        }
    }

private:
    enum class Kind : uint8_t { Surface, Model, Billboard };
    struct Command {
        Kind kind;
        size_t index;
        int minY, maxY;  // a conservative row range, for skipping whole bands
    };
    struct SurfaceTri {
        ProjectedVertex a, b, c;
        const Zone* zone;
        int textureIndex;
        uint8_t hueGroup;
    };
    struct ModelTri {
        ProjectedVertex a, b, c;
        const Model* model;
        int skinIndex;
        bool asSkybox;
        uint8_t* objectIds;
        uint8_t objectId;
        int flashLevel;
        const Zone* zone;
    };

    RowSpan FullFrame() const { return RowSpan{0, height_}; }

    // M129: the batch a GPU triangle of this kind joins -- the last one when
    // it draws with the same state, else a new one. Surfaces carry their
    // texture, hue and detail mask per vertex, so every run of them is one
    // batch whatever they are textured with.
    GpuBatch& GpuBatchFor(GpuBatch::Kind kind, const Model* model, int skinIndex, int flashLevel,
                          bool partial = false) {
        if (!gpu_->batches.empty()) {
            GpuBatch& last = gpu_->batches.back();
            if (last.kind == kind && last.model == model && last.skinIndex == skinIndex &&
                last.flashLevel == flashLevel && last.hasPartialVisibility == partial &&
                kind != GpuBatch::Kind::Billboard) {
                return last;
            }
        }
        GpuBatch batch;
        batch.kind = kind;
        batch.firstVertex = static_cast<uint32_t>(gpu_->vertices.size());
        batch.model = model;
        batch.skinIndex = skinIndex;
        batch.flashLevel = flashLevel;
        batch.hasPartialVisibility = partial;
        gpu_->batches.push_back(batch);
        return gpu_->batches.back();
    }

    void GpuEmit(GpuBatch& batch, const ProjectedVertex& p, uint32_t params) {
        GpuVertex v;
#ifdef SK_VITA_GXM_VS_TRANSFORM
        // Only a GpuFrame sink reaches GpuEmit, and under the spike that
        // frame wants view space: right, up, raw u/v. world.cpp's Pack
        // hands those to world_v.cg, which does the screen mapping.
        v.x = p.right;
        v.y = p.up;
        v.invW = p.invW;
        v.uOverW = p.u;
        v.vOverW = p.v;
#else
        v.x = p.sx;
        v.y = p.sy;
        v.invW = p.invW;
        v.uOverW = p.u;
        v.vOverW = p.v;
#endif
        v.light = p.light;
        v.fog = p.fog;
        v.visibility = p.visibility;
        v.params = params;
        gpu_->vertices.push_back(v);
        ++batch.vertexCount;
    }

    void Record(Kind kind, size_t index, const ProjectedVertex& a, const ProjectedVertex& b,
                const ProjectedVertex& c) {
        commands_.push_back(Command{kind, index, FloorToInt(std::min({a.sy, b.sy, c.sy})),
                                    CeilToInt(std::max({a.sy, b.sy, c.sy}))});
    }

    Backbuffer* backbuffer_;
    std::vector<float>* depthBuffer_;
    bool recording_;
    GpuFrame* gpu_ = nullptr;  // M129
    bool cacheModelProjection_ = false;
    bool subpixelReject_ = false;
    int subpixelDropped_ = 0;
    bool preparedRaster_ = false;
    bool resolveModelPositions_ = false;
    std::vector<ModelProjection> modelProjection_;
    float* probeDepth_ = nullptr;
    uint8_t* probeIds_ = nullptr;
    float* probeIdDepth_ = nullptr;
    int width_ = 0, height_ = 0;
    std::vector<Command> commands_;
    std::vector<SurfaceTri> surfaces_;
    std::vector<ModelTri> models_;
    std::vector<BillboardQuad> quads_;
};

// Transforms and rasterizes every face of one model instance, positioned
// by a tile-space X/Y offset plus a raw-world-unit Z offset -- shared by
// M8's per-entity placement loop and M70's skybox (which passes the
// camera's own position as its offset -- see the skybox block at the top of
// ZoneRenderer::Render, and zone_renderer.h's header comment for why).
// See RasterizeModelTriangle's own header comment for the local-axis/scale
// assumptions baked into the per-vertex transform below.
// asSkybox (M70): draw with the engine's skybox rasterizer semantics --
// unlit, and neither tested against nor written into the depth buffer.
// The per-vertex cell-light lookup is skipped with it, since a skybox
// vertex has no meaningful tile to stand on.
// entityYaw (M15): local rotation around the vertical axis, radians --
// applied to each vertex's local X/Z before the camera transform, so a
// door instance (see zone_renderer.h's PlacedEntity::yaw) visibly swings
// open. Zero for every caller before M15 (the skybox, and every entity
// but a live door), so this is purely additive -- cosEntityYaw=1/
// sinEntityYaw=0 reduces the new rotation to a no-op.

void SubmitModel(TriangleSink& sink, const Zone& zone, const Model& model, int skinIndex, float offsetTileX, float offsetTileY,
                  float offsetZ, float camX, float camY, float camZ, float cosYaw, float sinYaw,
                  float cosPitch, float sinPitch, float focalX, float focalY,
                  float entityYaw = 0.0f, float scale = 1.0f, int frameIndex = 0,
                  bool asSkybox = false, float rotA = 0.0f, float rotB = 0.0f,
                  uint8_t* objectIds = nullptr, uint8_t objectId = 0, int flashLevel = -1,
                  int fogPercent = 100, const ObjectProbeFrustum* probeFrustum = nullptr,
                  bool screenSizeCull = false,
                  std::vector<ModelViewPosition>* recordPositions = nullptr,
                  const std::vector<ModelViewPosition>* reusePositions = nullptr,
                  // The frame serial the two vectors above are keyed on
                  // (ZoneRenderer::m_ModelFillSerial). The default is a
                  // serial no frame ever carries, so a caller that omits it
                  // refills every vertex rather than trusting one another
                  // frame filled.
                  uint64_t fillSerial = ~uint64_t{0},
                  ZoneRenderer::RecordPhases* ph = nullptr, float fogMix = 1.0f,
                  float visibility = 1.0f, float visibilityRadius = 0.0f,
                  float distanceScale = kDrawDistanceScale) {
    // Chunk-phase instrumentation: `modelBody` times the face loop after
    // the placement matrix. Null `ph` -- every non-chunk caller -- skips
    // the clocks entirely.
    using PhClock = RenderClock;
    // M35: see kModelForwardYawOffset -- a model's forward is its local
    // +Z, so a heading measured from world +X needs a quarter turn taken
    // out of it before it can be used as a rotation of the local axes.
    // M70: the skybox's rotation isn't a heading at all -- it is the fixed
    // -0x4000 the engine hands its own transform (see kSkyboxYaw), applied
    // in the same place a placed entity's converted heading lands.
    float modelYaw = asSkybox ? kSkyboxYaw : entityYaw + kModelForwardYawOffset;

    // M141: **a placement the whole view frustum misses is never looked at
    // again.** SubmitModel walks every face of every model with no culling
    // at all -- its call site says as much ("no orientation, no distance
    // culling") -- and a zone carries hundreds of placements, so most of the
    // `record` phase was transforming, clipping and projecting geometry that
    // ends up outside the 176x208 frame. Worse, every one of those triangles
    // also became a command that each of the twelve bands had to read and
    // reject again on replay, so the same waste showed up in `raster` too.
    //
    // What is tested is the sphere the placement rotates about: the model's
    // own origin, which the rotation matrix cannot move, at a radius taken
    // over every animation frame (Model::boundsRadiusSq) and multiplied by
    // the instance's own uniform scale. All four frustum side planes pass
    // through the eye, so "does the sphere clear one of them" is the whole
    // test -- and it is conservative in the right direction: the region it
    // keeps strictly contains what ClipNear can ever draw, so nothing
    // visible can be lost. The skybox is exempt because it *is* the frame
    // clear and has to be there whatever the camera does.
    if (!asSkybox) {
        const float radius =
            std::sqrt(model.boundsRadiusSq) * std::fabs(scale) / kTileScale;
        const float cx = offsetTileX - camX;
        const float cy = offsetTileY - camY;
        const float cz = offsetZ / kTileScale - camZ;
        const float rright = cx * sinYaw - cy * cosYaw;
        const float flatF = cx * cosYaw + cy * sinYaw;
        const float rforward = flatF * cosPitch - cz * sinPitch;
        const float rup = cz * cosPitch + flatF * sinPitch;
        if (probeFrustum && std::isfinite(radius) && std::isfinite(rright) &&
            std::isfinite(rforward) && std::isfinite(rup)) {
            // Inflate for rounding in the per-vertex rotation, translation,
            // camera transform and projection. Keep near-plane intersections
            // on the original path because clipping uses interpolated vertices.
            const float slack = 1e-5f * (1.0f + radius + std::fabs(offsetTileX) +
                std::fabs(offsetTileY) + std::fabs(offsetZ / kTileScale) +
                std::fabs(camX) + std::fabs(camY) + std::fabs(camZ));
            const float paddedRadius = radius + slack;
            if ((rforward - paddedRadius > kNearPlane || rforward + paddedRadius < kNearPlane) &&
                probeFrustum->Excludes(rright, rup, rforward, paddedRadius)) {
                return;
            }
        }
        // The screen maps |right| <= forward * (width/2 / focalX), which is
        // the wedge the two planes below bound; the plane normals carry a
        // 1/sqrt(1 + tan^2) the test folds in as `lenX`/`lenY`.
        const float tanX = (sink.width() * 0.5f) / focalX;
        const float tanY = (sink.height() * 0.5f) / focalY;
        const float lenX = std::sqrt(tanX * tanX + 1.0f);
        const float lenY = std::sqrt(tanY * tanY + 1.0f);
        if (std::fabs(rright) - tanX * rforward > radius * lenX) return;
        if (std::fabs(rup) - tanY * rforward > radius * lenY) return;
        // A sphere that projects to under two pixels of this target
        // changes at most a speck of the frame, and its face loop, clip and
        // command replay cost exactly what a model in plain sight costs --
        // so when `screenSizeCull` is on, it never runs. The bound is
        // conservative in the keep direction: the sphere's nearest point
        // gives the largest screen radius the placement can ever have (as
        // the eye approaches the sphere the tangent circle grows without
        // limit, so anything that touches or straddles the near plane
        // fails the test below and stays), and only a model still under
        // two pixels at that range is dropped. Both passes read the
        // same member, so the pick probe refuses exactly what the frame
        // does not draw.
        if (screenSizeCull && std::isfinite(radius) && radius > 0.0f &&
            std::isfinite(rright) && std::isfinite(rup) && std::isfinite(rforward)) {
            const float distSq = rright * rright + rup * rup + rforward * rforward;
            const float nearest = std::sqrt(distSq) - radius;
            if (nearest > 0.0f) {
                constexpr float kMinScreenRadiusPx = 2.0f;
                const float focal = std::max(focalX, focalY);
                if (focal * radius / nearest < kMinScreenRadiusPx) {
                    if (ph) ++ph->sizeCulled;
                    return;
                }
            }
        }
    }
    const auto phMid = ph ? PhClock::now() : PhClock::time_point{};
    // Split point inside `modelBody`: the transform half (placement matrix,
    // per-vertex view/projection) runs phMid -> phMid2, the face loop and
    // its emit run phMid2 -> phAddBody. One extra clock read per model.
    auto phMid2 = phMid;
    const auto phAddBody = [&] {
        if (!ph) return;
        const auto now = PhClock::now();
        ph->modelBody +=
            std::chrono::duration<double, std::milli>(now - phMid).count();
        ph->modelXform +=
            std::chrono::duration<double, std::milli>(phMid2 - phMid).count();
        ++ph->bodyRuns;
    };
    // The face-loop probe draws one face in 31 (see RecordPhases), so each
    // sampled interval is stored scaled up to the frame it stands for.
    const auto probeMs = [](PhClock::time_point end, PhClock::time_point begin) {
        return std::chrono::duration<double, std::milli>(end - begin).count() * 31.0;
    };

    // M71 -- the placement transform, now `BuildRotationMatrix3x4`
    // (0x10073a70) verbatim instead of the yaw-only special case that
    // stood since M15.
    //
    // The engine builds an actor's rotation from **three** angles, read off
    // the object at `+0xa8`, `+0xb2` and `+0xb6` -- which
    // docs/ZONE_FORMAT.md already traced back to the `.ent` record's
    // `rotOrScale[2]`, `rotOrScale[0]` and `unkA`'s low halfword. Only the
    // third was ever plumbed through here, so the 232 placements carrying a
    // real `+0xb2` and the 204 carrying a real `+0xa8` (out of 8,258 across
    // the 21 zones) all drew bolt upright.
    //
    // Transcribing the matrix means naming its angles the way the *call*
    // does, not the way a human would: `A` is the object's `+0xa8` channel,
    // `B` its `+0xb2`, and `C` its heading. The third argument the engine
    // passes is `heading + 0x8000` -- a **half turn** on top of the stored
    // heading, which is the other half of the facing bug M71 fixed (see
    // main.cpp's PlacementYawRadians). Expressed against this port's own
    // `entityYaw`, that whole chain collapses to `C = -modelYaw`:
    //
    //     entityYaw = pi/2 - heading           (main.cpp, engine -> port)
    //     modelYaw  = entityYaw + pi/2         (kModelForwardYawOffset)
    //               = pi - heading
    //     C         = heading + pi == -modelYaw   (mod 2pi)
    //
    // so the yaw-only case below reduces to exactly the two lines this
    // function used to have, and A == B == 0 (97% of all placements, and
    // every door, monster, projectile and the skybox) costs nothing.
    const float cA = std::cos(rotA), sA = std::sin(rotA);
    const float cB = std::cos(rotB), sB = std::sin(rotB);
    const float cC = std::cos(-modelYaw), sC = std::sin(-modelYaw);
    // dst[0..2] / [4..6] / [8..10] of BuildRotationMatrix3x4, in the
    // engine's own (worldX, up, worldY) row order.
    const float m0 = cA * cC - sC * sB * sA;
    const float m1 = sC * sB * cA + sA * cC;
    const float m2 = sC * cB;
    const float m4 = -cB * sA;
    const float m5 = cB * cA;
    const float m6 = -sB;
    const float m8 = -cC * sB * sA - sC * cA;
    const float m9 = cC * sB * cA - sC * sA;
    const float m10 = cB * cC;
    const float centerX = sink.width() * 0.5f;
    const float centerY = sink.height() * 0.5f;
    const auto toView = [&](const ModelVertex& vertex) {
        // Keep the operand order of the original per-corner transform.
        const float sxv = vertex.x * scale, syv = vertex.y * scale, szv = vertex.z * scale;
        const float lx = m0 * sxv + m1 * syv + m2 * szv;
        const float lup = m4 * sxv + m5 * syv + m6 * szv;
        const float lz = m8 * sxv + m9 * syv + m10 * szv;
        const float rx = offsetTileX + lx / kTileScale - camX;
        const float ry = offsetTileY + lz / kTileScale - camY;
        const float rz = (offsetZ + lup) / kTileScale - camZ;
        const float flatForward = rx * cosYaw + ry * sinYaw;

        ViewVertex out{};
        out.right = rx * sinYaw - ry * cosYaw;
        out.forward = flatForward * cosPitch - rz * sinPitch;
        out.up = rz * cosPitch + flatForward * sinPitch;
        out.light = static_cast<float>(kMaxLightLevel);
        return out;
    };
    const bool partialVisibility = visibility < 1.0f || visibilityRadius > 0.0f;
    const auto project = [&](const ViewVertex& in) {
        ProjectedVertex out;
        out.invW = 1.0f / in.forward;
        out.depthWorld = in.forward * kTileScale;
        out.light = in.light;
        out.fog = FogScalar(out.depthWorld, fogPercent, distanceScale);
        out.visibility = visibility;
        if (visibilityRadius > 0.0f) {
            const float distanceSq = in.right * in.right + in.up * in.up +
                                     in.forward * in.forward;
            const float inner = 0.8f * visibilityRadius;
            if (distanceSq > inner * inner) {
                const float t = std::clamp((visibilityRadius - std::sqrt(distanceSq)) /
                                           (visibilityRadius - inner), 0.0f, 1.0f);
                out.visibility *= t * t * (3.0f - 2.0f * t);
            }
        }
        const float mix = std::min(fogMix, out.visibility);
        if (mix < 1.0f) out.fog += (65535.0f - out.fog) * (1.0f - mix);
#ifdef SK_VITA_GXM_VS_TRANSFORM
        if (sink.gpuViewSpace()) {
            // The vertex shader maps to the screen; u/v stay raw texel
            // units for its perspective divide, exactly what Pack used to
            // receive pre-divided. sx/sy are not computed at all, which
            // is where this path's share of `model body` goes.
            out.right = in.right;
            out.up = in.up;
            out.u = in.u;
            out.v = in.v;
            return out;
        }
#endif
        out.sx = centerX + in.right * focalX * out.invW;
        out.sy = centerY - in.up * focalY * out.invW;
        out.u = in.u * out.invW;
        out.v = in.v * out.invW;
        return out;
    };

    if (recordPositions) {
        if (model.vertsPerFrame > 0 &&
            model.faces.size() > static_cast<size_t>(model.vertsPerFrame)) {
            recordPositions->resize(static_cast<size_t>(model.vertsPerFrame));
        } else {
            // The slot outlives the frame now: a leftover from an earlier
            // model must not be read here (the empty vector is what sends
            // preparedView down its uncached path, as a fresh one did).
            recordPositions->clear();
        }
    }
    const auto preparedView = [&](int index) {
        if (reusePositions && !reusePositions->empty() &&
            (*reusePositions)[index].filledFrame == fillSerial)
            return (*reusePositions)[index].view;
        if (recordPositions && !recordPositions->empty()) {
            ModelViewPosition& entry = (*recordPositions)[index];
            if (entry.filledFrame != fillSerial) {
                if (ph) ++ph->fills;
                entry.view = toView(model.VertexAt(frameIndex, index));
                entry.filledFrame = fillSerial;
            }
            return entry.view;
        }
        if (ph) ++ph->fills;
        return toView(model.VertexAt(frameIndex, index));
    };

    ModelProjection* cache = sink.BeginModelProjection(model);
    if (ph && !cache) {
        ++ph->noCacheModels;
        ph->noCacheFaces += static_cast<int>(model.faces.size());
    }
    const bool resolvedPositions = cache && sink.ResolveModelPositions();
    bool allPositionsInFront = resolvedPositions;
    if (resolvedPositions) {
        bool anyInFront = false;
        for (int index = 0; index < model.vertsPerFrame; ++index) {
            ModelProjection& entry = cache[index];
            entry.view = toView(model.VertexAt(frameIndex, index));
            entry.ready = entry.view.forward >= kNearPlane;
            if (entry.ready) entry.screen = project(entry.view);
            anyInFront |= entry.ready;
            allPositionsInFront &= entry.ready;
        }
        // No edge of a triangle can cross the near plane if all positions
        // are outside it. The old polygon clip returned no corners.
        if (!anyInFront) {
            // Everything spent here was transform work; close the split at
            // the same instant so modelXform takes the whole delta.
            if (ph) phMid2 = PhClock::now();
            phAddBody();
            return;
        }
    }
    if (ph) phMid2 = PhClock::now();
    // Count, never drop: what a backface cull and a sub-pixel reject would
    // each save on this frame. The area sign is screen-space winding; the
    // tiny test is the affine edge walk the model rasterizer uses.
    const auto countEmit = [&](const ProjectedVertex& pa, const ProjectedVertex& pb,
                               const ProjectedVertex& pc) {
        if (!ph) return;
        const float area = (pb.sx - pa.sx) * (pc.sy - pa.sy) -
                           (pc.sx - pa.sx) * (pb.sy - pa.sy);
        if (area < 0.0f) ++ph->areaNeg; else ++ph->areaPos;
        // ModelTriangle walks this same edge whenever the sink rejects
        // sub-pixel faces, so scoring it here too paid for a second edge
        // walk on every face; the sink's own `sub drop` then carries the
        // number, and the report prints the larger of the two counters.
        if (sink.rejectsSubpixelFaces()) return;
        if (!TinyModelTriangleMayCover(pa, pb, pc, sink.width(), sink.height()))
            ++ph->tinyWouldDrop;
    };
    for (const ModelFace& face : model.faces) {
        if (ph) ++ph->facesWalked;
        // One face in 31 carries a clock around the loop's three segments,
        // scaled back up where the sample is stored (see RecordPhases). The
        // stride is prime so a model whose face count repeats cannot line the
        // samples up with the same corner of every instance.
        const bool probeFace = ph && (ph->facesWalked % 31) == 0;
        const PhClock::time_point probeT0 =
            probeFace ? PhClock::now() : PhClock::time_point{};
        PhClock::time_point probeT1{}, probeT2{};
        if (face.vA < 0 || face.vB < 0 || face.vC < 0 ||
            face.vC >= model.vertsPerFrame || face.vB >= model.vertsPerFrame ||
            face.vA >= model.vertsPerFrame || face.uA < 0 || face.uB < 0 ||
            face.uC < 0 || static_cast<size_t>(face.uC) >= model.uvs.size() ||
            static_cast<size_t>(face.uB) >= model.uvs.size() ||
            static_cast<size_t>(face.uA) >= model.uvs.size()) {
            continue;  // shouldn't happen (MODEL_FORMAT.md's index invariant), guard anyway
        }

        const int vertexIndices[3] = {face.vA, face.vB, face.vC};
        const int uvIndices[3] = {face.uA, face.uB, face.uC};
        if (resolvedPositions) {
            const ModelProjection& va = cache[face.vA];
            const ModelProjection& vb = cache[face.vB];
            const ModelProjection& vc = cache[face.vC];
            if (allPositionsInFront || (va.ready && vb.ready && vc.ready)) {
                ProjectedVertex triangle[3];
                for (int i = 0; i < 3; ++i) {
                    triangle[i] = cache[vertexIndices[i]].screen;
                    const ModelUv& uv = model.uvs[static_cast<size_t>(uvIndices[i])];
                    triangle[i].u = (uv.u / 256.0f) * triangle[i].invW;
                    triangle[i].v = (uv.v / 256.0f) * triangle[i].invW;
                }
                countEmit(triangle[0], triangle[1], triangle[2]);
                sink.ModelTriangle(triangle[0], triangle[1], triangle[2], model, skinIndex,
                                   asSkybox, objectIds, objectId, flashLevel, &zone,
                                   partialVisibility);
                continue;
            }
            if (!va.ready && !vb.ready && !vc.ready) continue;
        }
        ViewVertex vv3[3];
        ProjectedVertex cachedTriangle[3];
        const ModelProjection* entry[3] = {};
        bool allInFront = cache && !resolvedPositions;
        if (allInFront) {
            // The cached fast path wants only each entry's forward and its
            // screen projection, so the loop below holds the entries
            // themselves and leaves vv3 for the clip branch: copying three
            // ViewVertex and re-indexing the cache for the screen on every
            // unclipped face was pure overhead on the common path.
            for (int i = 0; i < 3; ++i) {
                ModelProjection& e = cache[vertexIndices[i]];
                if (!e.ready) {
                    e.view = preparedView(vertexIndices[i]);
                    if (e.view.forward >= kNearPlane) e.screen = project(e.view);
                    e.ready = true;
                }
                entry[i] = &e;
                allInFront &= e.view.forward >= kNearPlane;
            }
            if (allInFront) {
                // On an unclipped face ClipNear preserves corner order.
                // Projection is identical for a shared position; UVs still
                // belong to the face.
                for (int i = 0; i < 3; ++i) {
                    cachedTriangle[i] = entry[i]->screen;
                    const ModelUv& uv = model.uvs[static_cast<size_t>(uvIndices[i])];
#ifdef SK_VITA_GXM_VS_TRANSFORM
                    if (sink.gpuViewSpace()) {
                        // Raw texel units again; the vertex shader divides.
                        cachedTriangle[i].u = uv.u / 256.0f;
                        cachedTriangle[i].v = uv.v / 256.0f;
                    } else
#endif
                    {
                        cachedTriangle[i].u = (uv.u / 256.0f) * cachedTriangle[i].invW;
                        cachedTriangle[i].v = (uv.v / 256.0f) * cachedTriangle[i].invW;
                    }
                }
                if (probeFace) probeT1 = PhClock::now();
                countEmit(cachedTriangle[0], cachedTriangle[1], cachedTriangle[2]);
                if (probeFace) probeT2 = PhClock::now();
                sink.ModelTriangle(cachedTriangle[0], cachedTriangle[1], cachedTriangle[2], model,
                                   skinIndex, asSkybox, objectIds, objectId, flashLevel, &zone,
                                   partialVisibility);
                if (probeFace) {
                    ph->probeHead += probeMs(probeT1, probeT0);
                    ph->probeCount += probeMs(probeT2, probeT1);
                    ph->probeEmit += probeMs(PhClock::now(), probeT2);
                    ++ph->probeSamples;
                }
                continue;
            }
            // A vertex behind the near plane sends the face down the clip
            // branch, which does walk all three ViewVertex -- materialize
            // them from the entries now, with the face's UVs on top.
            for (int i = 0; i < 3; ++i) {
                vv3[i] = entry[i]->view;
                const ModelUv& uv = model.uvs[static_cast<size_t>(uvIndices[i])];
                vv3[i].u = uv.u / 256.0f;
                vv3[i].v = uv.v / 256.0f;
            }
        } else {
            for (int i = 0; i < 3; ++i) {
                if (resolvedPositions) {
                    vv3[i] = cache[vertexIndices[i]].view;
                } else {
                    vv3[i] = preparedView(vertexIndices[i]);
                }
                const ModelUv& uv = model.uvs[static_cast<size_t>(uvIndices[i])];
                vv3[i].u = uv.u / 256.0f;
                vv3[i].v = uv.v / 256.0f;
            }
        }

        // Same real near-plane clip the tile-grid pipeline above uses --
        // previously a model triangle with any vertex behind the eye was
        // dropped whole, which made a model visibly vanish in chunks the
        // moment the player walked up to it.
        ViewVertex clipped[4];
        if (ph) ++ph->clipFaces;
        int clippedCount = ClipNear(vv3, 3, clipped, 4);
        if (clippedCount < 3) {
            if (probeFace) {
                ph->probeHead += probeMs(PhClock::now(), probeT0);
                ++ph->probeSamples;
            }
            continue;
        }

        ProjectedVertex pvc[4];
        for (int i = 0; i < clippedCount; ++i) pvc[i] = project(clipped[i]);
        if (probeFace) probeT1 = PhClock::now();
        for (int i = 1; i + 1 < clippedCount; ++i) {
            if (probeFace) probeT2 = PhClock::now();
            countEmit(pvc[0], pvc[i], pvc[i + 1]);
            const PhClock::time_point probeT3 =
                probeFace ? PhClock::now() : PhClock::time_point{};
            sink.ModelTriangle(pvc[0], pvc[i], pvc[i + 1], model, skinIndex, asSkybox, objectIds,
                               objectId, flashLevel, &zone, partialVisibility);
            if (probeFace) {
                ph->probeCount += probeMs(probeT3, probeT2);
                ph->probeEmit += probeMs(PhClock::now(), probeT3);
            }
        }
        if (probeFace) {
            ph->probeHead += probeMs(probeT1, probeT0);
            ++ph->probeSamples;
        }
    }
    phAddBody();
}

// M79 -- `FUN_1008b25c` + `FUN_1004f91c` + `FUN_1004f218`'s blit, for one
// screen-aligned `global.spr` quad. See zone_renderer.h's SpriteBillboard
// block for where every constant here comes from.
//
// Depth: the engine's framebuffer word packs the quad's depth into its high
// half and the blit's per-pixel test is `myDepth < storedDepth`, writing the
// whole word on success -- i.e. it both tests and writes, like the mesh
// pipeline. Reproduced with this port's own `invW` convention (larger is
// nearer), which makes the test the same comparison the model rasteriser
// already uses.
void SubmitBillboard(TriangleSink& sink,
                      const SpriteBillboard& bb, float camX, float camY, float camZ,
                      float cosYaw, float sinYaw, float cosPitch, float sinPitch, float focalX,
                      float focalY) {
    const Sprite* sprite = bb.sprite;
    if (!sprite || sprite->width <= 0 || sprite->height <= 0) return;

    // `FUN_1004f218`'s opening: the blend level decides whether there is
    // anything to draw at all, and a level of 4 collapses back to the plain
    // copy. The rounding (`+ 0x1f`, or `+ 0x5e` when negative) is the
    // engine's own.
    int blendMode = bb.blendMode;
    int level = bb.blendLevel;
    if (blendMode == 1) {
        int rounded = level + 0x1f;
        if (rounded < 0) rounded = level + 0x5e;
        level = rounded >> 6;
        if (level == 0) return;
        if (level == 4) blendMode = 0;
    }

    // Camera space, in the tile units the rest of this file works in.
    const float rx = bb.x / kTileScale - camX;
    const float ry = bb.y / kTileScale - camY;
    const float rz = bb.z / kTileScale - camZ;
    const float right = rx * sinYaw - ry * cosYaw;
    const float flatForward = rx * cosYaw + ry * sinYaw;
    const float forward = flatForward * cosPitch - rz * sinPitch;
    const float up = rz * cosPitch + flatForward * sinPitch;
    const float depthWorld = forward * kTileScale;
    if (depthWorld < kBillboardNearDepth) return;  // FUN_1004f91c's own cull

    const float halfW = static_cast<float>(bb.halfWidth) / kTileScale;
    const float halfH = static_cast<float>(bb.halfHeight) / kTileScale;
    const float invW = 1.0f / forward;
    // The two corners the engine projects, and only those two: a billboard
    // is axis-aligned on screen, so everything between them is a stretch.
    const float x0 = sink.width() * 0.5f + (right - halfW) * focalX * invW;
    const float x1 = sink.width() * 0.5f + (right + halfW) * focalX * invW;
    const float y1 = sink.height() * 0.5f - up * focalY * invW;  // bottom
    const float y0 = sink.height() * 0.5f - (up + 2.0f * halfH) * focalY * invW;  // top
    const float spanX = x1 - x0, spanY = y1 - y0;
    if (spanX <= 0.0f || spanY <= 0.0f) return;

    BillboardQuad quad{sprite, x0, x1, y0, y1, spanX, spanY, invW, blendMode, level};
#ifdef SK_VITA_GXM_VS_TRANSFORM
    // The vertex shader projects these back to exactly x0/x1/y0/y1: the
    // bottom edge sits at view-up `up`, the top at `up + 2*halfH`.
    quad.right = right;
    quad.up = up;
    quad.halfW = halfW;
    quad.halfH = halfH;
#endif
    sink.Billboard(quad);
}

}  // namespace

struct ZoneRenderer::FramePreparation::Data {
    std::vector<std::pair<int, int>> raycastTiles;
    std::vector<std::pair<int, int>> visibleTiles;
    std::vector<Face> faces;
    std::vector<std::array<ViewVertex, 4>> faceVertices;
    std::vector<const Model*> entityModels;
};

ZoneRenderer::FramePreparation::FramePreparation() = default;
ZoneRenderer::FramePreparation::~FramePreparation() = default;

void ZoneRenderer::Render(Backbuffer& backbuffer, const Zone& zone, const Camera& camera,
                           const std::vector<PlacedEntity>& entities, ModelArchive* models,
                           const std::vector<SpriteBillboard>& billboards) const {
    RenderInternal(&backbuffer, nullptr, backbuffer.width(), backbuffer.height(), zone, camera,
                   entities, models, billboards);
}

// M129: the same frame, recorded for a graphics card instead of rasterized
// here. Everything up to the rasterizer is the code Render() runs -- the
// raycast, the faces, the transform, clip and projection -- so the two paths
// cannot drift apart; see render3d/gpu_frame.h.
int ZoneRenderer::SceneLightBonus(int tx, int ty, uint32_t salt, bool* pinned) const {
    int bonus = 0;
    if (lights.playerGlow) {
        const int dx = tx > lights.playerTileX ? tx - lights.playerTileX : lights.playerTileX - tx;
        const int dy = ty > lights.playerTileY ? ty - lights.playerTileY : lights.playerTileY - ty;
        const int d = dx > dy ? dx : dy;
        if (d <= 3) bonus += (3 - d) * 0x400;
    }
    uint32_t n = 0;
    for (const std::pair<int, int>& e : lights.emitterTiles) {
        ++n;
        if (e.first != tx || e.second != ty) continue;
        // One draw of the engine's generator per emitter per vertex.
        uint32_t h = lights.seed * 2654435761u ^ (static_cast<uint32_t>(tx) * 73856093u) ^
                     (static_cast<uint32_t>(ty) * 19349663u) ^ (salt * 83492791u) ^ (n * 2246822519u);
        h ^= h >> 15;
        h *= 2246822519u;
        h ^= h >> 13;
        bonus += 2 + static_cast<int>(h & 3u) * 0x100;
    }
    for (const std::pair<int, int>& e : lights.fullTiles) {
        if (e.first == tx && e.second == ty) {
            if (pinned) *pinned = true;
            break;
        }
    }
    return bonus;
}

void ZoneRenderer::ReleaseGpuWorkerFrames() const {
    // BandPool::Run completes before RenderGpu returns.
    std::vector<GpuFrame>().swap(m_GpuWorkerFrames);
    m_GpuWorkerZone = nullptr;
    m_GpuWorkerZoneSerial = 0;
    m_RetainedGpuWorkerBytes = 0;
}

// Prices one RenderClock read: the phases, the face-loop probe, the model
// spans and the job walls take thousands a frame, so what the clock costs
// lands inside the windows it measures (the device's steady_clock costs
// about 4.6 us, RenderClock a fraction of one). Called from the render
// report, outside every timed region.
double ZoneRenderer::sampleClockReadUs() const {
    RenderClock::rep sink = 0;
    const auto t0 = RenderClock::now();
    for (int i = 0; i < 256; ++i) sink = sink + RenderClock::now().time_since_epoch().count();
    const auto t1 = RenderClock::now();
    if (sink == 0) return -1.0;  // unreachable; keeps every read in the loop
    return std::chrono::duration<double, std::micro>(t1 - t0).count() / 256.0;
}

void ZoneRenderer::RenderGpu(GpuFrame& frame, int width, int height, const Zone& zone,
                              const Camera& camera, const std::vector<PlacedEntity>& entities,
                              ModelArchive* models,
                              const std::vector<SpriteBillboard>& billboards,
                              FramePreparation* preparation, bool cacheModelProjection) const {
    m_GpuWorkerCapacityGrowths = 0;
    m_VisibilityCapacityGrowths = 0;
    // The retained model-position scratch (m_ModelPositions) now describes
    // an earlier frame: bump the serial so every entry refills on first
    // touch. The probe pass does not bump it -- it reads what this call
    // fills, under this very serial.
    ++m_ModelFillSerial;
    if (preparation) preparation->data_.reset();
    frame.Clear();
    frame.width = width;
    frame.height = height;
    // The same expression RenderInternal projects with (its `focalY`,
    // where focalX always equals focalY), recorded for the backend:
    // SK_VITA_GXM_VS_TRANSFORM needs it back to feed world_v.cg's
    // uniforms and to solve the fullscreen clear's corners.
    frame.focalX = (height * 0.5f) / std::tan(camera.fovY * 0.5f);
    frame.focalY = frame.focalX;
    frame.zone = &zone;
    frame.background565 = kBackgroundFill;
    if (width <= 0 || height <= 0) return;
    if (preparation) {
        preparation->data_ = std::make_unique<FramePreparation::Data>();
        // One slot per entity, kept between frames; SubmitModel resizes the
        // slot itself to the model's vertex count.
        m_ModelPositions.resize(entities.size());
    }
    RenderInternal(nullptr, &frame, width, height, zone, camera, entities, models, billboards,
                   false, nullptr, false, preparation ? preparation->data_.get() : nullptr,
                   nullptr, cacheModelProjection);
}

void ZoneRenderer::RenderObjectProbes(int width, const Zone& zone, const Camera& camera,
                                      const std::vector<PlacedEntity>& entities,
                                      ModelArchive* models, double* traversalMs,
                                      bool cullProbeModels, const FramePreparation* preparation) const {
    static_assert(kProbeFirstY == ObjectProbeLayout::firstY &&
                  kProbeYStep == ObjectProbeLayout::stepY &&
                  kProbeCount == ObjectProbeLayout::count);
    std::fill_n(m_ProbeObjectIds, kProbeCount, uint8_t{0});
    m_ObjectProbesValid = true;
    if (traversalMs) *traversalMs = 0.0;
    if (!models || width < Backbuffer::kWidth ||
        std::none_of(entities.begin(), entities.end(), [](const PlacedEntity& entity) {
            return (entity.objectId & 0xff) != 0;
        })) return;
    RenderInternal(nullptr, nullptr, width, Backbuffer::kHeight, zone, camera, entities,
                   models, {}, /*objectProbes=*/true, traversalMs, cullProbeModels, nullptr,
                   preparation ? preparation->data_.get() : nullptr);
}

void ZoneRenderer::RenderInternal(Backbuffer* backbufferPtr, GpuFrame* gpuFrame, int targetWidth,
                                   int targetHeight, const Zone& zone, const Camera& camera,
                                   const std::vector<PlacedEntity>& entities, ModelArchive* models,
                                   const std::vector<SpriteBillboard>& billboards,
                                   bool objectProbes, double* probeTraversalMs,
                                   bool cullProbeModels, FramePreparation::Data* record,
                                   const FramePreparation::Data* reuse,
                                   bool cacheGpuModelProjection) const {
    // The engine's flat background fill: `Render3DScene` writes
    // `engine+0x630 | 0x7fff0000` into all 176*208 scene words when there
    // is no skybox to draw. Here it also backstops the skybox itself, which
    // in practice covers the frame -- the mesh is a closed dome around the
    // camera. (The colour is this port's own; `engine+0x630`'s value was
    // never traced.)
    const auto frameStart = RenderClock::now();  // M126: lastTimings()
    const auto zoneSerial = zone.resourceSerial();
    const bool sphericalVisibility =
#ifdef SK_VITA_GXM_OPAQUE_MODELS
        gpuFrame && !objectProbes;
#else
        false;
#endif
    const float sceneScale = sphericalVisibility ? kVitaVisibilityScale : 1.0f;
    const float distanceScale = kDrawDistanceScale * sceneScale;
    if (m_GpuWorkerZone && (!reuseGpuWorkerFrames || m_GpuWorkerZone != &zone ||
                            m_GpuWorkerZoneSerial != zoneSerial)) {
        ReleaseGpuWorkerFrames();
    }
    if (m_VisibilityZone && (!reuseVisibilityScratch || m_VisibilityZone != &zone ||
                            m_VisibilityZoneSerial != zoneSerial)) {
        m_RaycastScratch = Zone::VisibilityScratch{};
        decltype(m_VisibleTiles)().swap(m_VisibleTiles);
        decltype(m_VisibilityRing)().swap(m_VisibilityRing);
        m_VisibilityZone = nullptr;
        m_RetainedVisibilityBytes = 0;
    }
    // M119: at the original 176x208 the frame is drawn in one pass on this
    // thread, exactly as it always was. A higher Resolution multiplies the
    // pixels by the square of its scale, so there the passes are recorded
    // and the rows split into bands rasterized on the shared worker pool --
    // same pixels, same arithmetic, a fraction of the time.
    const int height = targetHeight;
    int bands = 1;
    // `splitRender` lets the native size in as well -- the diagnostic that
    // separates record from raster where they are otherwise interleaved.
    if (backbufferPtr && (targetWidth > Backbuffer::kWidth || splitRender)) {
        bands = std::max(1, std::min(height / 16, BandPool::Shared().threadCount() * 3));
        if (bandLimit > 0) bands = std::min(bands, bandLimit);
    }
    // M126: and in bands, each band clears its own rows of all three planes
    // just before it draws them (see the dispatch below), instead of this
    // thread clearing ~19MB at 6x before anything else can start.
    const bool clearInBands = bands > 1;
    if (backbufferPtr && !clearInBands) backbufferPtr->Fill(kBackgroundFill);
    // M85: the object-ID buffer starts every frame empty, the way
    // `FUN_10015354`'s `memset(engine+0x5b8, 0, 0x8f00)` clears the real
    // one (0x8f00 == 176 * 208) before the scene is drawn.
    //
    // M119: both per-pixel planes are the size of whatever this frame is
    // drawn into -- the native 176x208, or a whole multiple of it when the
    // player picked a higher Resolution -- and the depth plane is kept
    // between frames instead of reallocated. Every entry of both is reset
    // here, so a frame never sees the previous one's values either way.
    //
    // M129: a GPU frame touches none of them. The object-ID buffer in
    // particular keeps describing the last frame the *software* path drew,
    // which is what the melee probes read (main.cpp draws one at the native
    // size on every gameplay tick for exactly that).
    const size_t pixelCount = static_cast<size_t>(targetWidth) * targetHeight;
    std::vector<float>& depthBuffer = m_DepthBuffer;
    if (backbufferPtr) {
        m_ObjectProbesValid = false;
        m_IdWidth = targetWidth;
        m_IdHeight = targetHeight;
        if (clearInBands) {
            m_ObjectIds.resize(pixelCount);
            depthBuffer.resize(pixelCount);
        } else {
            m_ObjectIds.assign(pixelCount, static_cast<uint8_t>(0));
            depthBuffer.assign(pixelCount, 0.0f);
        }
    }

    // M41: the real visible-tile set. `TileGrid_RaycastVisibility` runs
    // once per frame in the original, immediately before its face-drawing
    // loop, and this pipeline is that loop -- so the two are called in the
    // same order and for the same reason. Replaces M6's fixed-radius
    // square scan, the last placeholder left in this pipeline.
    std::vector<std::pair<int, int>> localVisibleTiles;
    auto& visibleTiles = reuseVisibilityScratch ? m_VisibleTiles : localVisibleTiles;
    if (reuseVisibilityScratch) {
        m_VisibilityZone = &zone;
        m_VisibilityZoneSerial = zoneSerial;
    }
    const size_t visibleCapacity = visibleTiles.capacity();
    m_VisibilityCapacityGrowths = 0;
    if (reuse) {
        visibleTiles = reuse->raycastTiles;
    } else {
        size_t softCap = Zone::kVisibleSoftCap, hardCap = Zone::kVisibleHardCap;
        const Zone::VisibilityTier tier = VisibilityTierForFog(
            fogPercent, (gpuFrame || objectProbes) && extendGpuTerrainRange, distanceScale,
            sphericalVisibility ? 96 : 64, softCap, hardCap);
        Zone::VisibilityScratch localScratch;
        auto& scratch = reuseVisibilityScratch ? m_RaycastScratch : localScratch;
        zone.RaycastVisibleTiles(camera.x, camera.y, camera.yaw, tier, softCap, hardCap,
                                 visibleTiles, scratch);
        m_VisibilityCapacityGrowths = scratch.capacityGrowths;
    }
    if (record) record->raycastTiles = visibleTiles;
    // The original visible-entity pass draws only placements standing in a
    // tile the visibility fan reached. Keep that fan's own tile mask here,
    // before the ring and view-cone additions that exist for surfaces.
    std::vector<uint8_t> entityTileMask;
    if (gpuFrame && !objectProbes && zone.width() > 0 && zone.height() > 0) {
        entityTileMask.assign(
            static_cast<size_t>(zone.width()) * static_cast<size_t>(zone.height()), 0);
        for (const auto& t : visibleTiles) {
            if (t.first >= 0 && t.second >= 0 && t.first < zone.width() &&
                t.second < zone.height())
                entityTileMask[static_cast<size_t>(t.second) * static_cast<size_t>(zone.width()) +
                               static_cast<size_t>(t.first)] = 1;
        }
    }
    // M139, a port addition: the tiles around the camera, whatever their
    // bearing. The engine's fan is 140 degrees wide and passes through the
    // camera, so a surface more than ~70 degrees off the facing never enters
    // the set. Looking down, the bottom corners of the view meet the floor
    // about 90 degrees to the side; looking up, the side edges meet the
    // ceiling there -- and in a tall room much further off than the fixed
    // five tiles M139 allowed: Loth'Na's caverns are 1536 units high, and
    // in a wide window the view's side edge reaches that ceiling some fifteen
    // tiles away at the look-up limit.
    //
    // M140: so the radius comes from the view itself -- the edge rays whose
    // bearing is outside the fan, against the highest ceiling and lowest
    // floor near the camera -- and every tile in that square is added,
    // walls included: in a shaft or under a tall wall the geometry that
    // should show over a wall top is on its far side, which a fill bounded
    // by walls never reaches (an offline sweep of every Loth'Na tile found
    // exactly those). Anything added is behind a wall or the near plane
    // when it is not on screen, so the depth buffer and the clip keep the
    // frame otherwise unchanged; at the ordinary pitch the radius stays at
    // M139's five. Beyond five, only tiles outside the fan's bearing are
    // added, so the draw distance ahead is still the original's.
    {
        const int ctx = static_cast<int>(std::floor(camera.x / kTileScale));
        const int cty = static_cast<int>(std::floor(camera.y / kTileScale));

        // The vertical reach: highest ceiling and lowest floor corner within
        // a few tiles.
        constexpr int kHeightProbe = 4;
        float maxCeiling = camera.z, minFloor = camera.z;
        for (int dy = -kHeightProbe; dy <= kHeightProbe; ++dy) {
            for (int dx = -kHeightProbe; dx <= kHeightProbe; ++dx) {
                if (!zone.InBounds(ctx + dx, cty + dy)) continue;
                const ZmpCell& cell = zone.CellAt(ctx + dx, cty + dy);
                if (cell.IsWall()) continue;
                const ZcpEntry& type = zone.TypeOf(cell);
                for (int c = 0; c < 4; ++c) {
                    maxCeiling = std::max(maxCeiling, static_cast<float>(type.ceilingHeight[c]));
                    minFloor = std::min(minFloor, static_cast<float>(type.floorHeight[c]));
                }
            }
        }
        const float up = maxCeiling - camera.z;
        const float down = camera.z - minFloor;

        // The view's edge rays, in camera space (x right, y up, z ahead),
        // turned by the pitch (positive = looking down).
        const float tanY = std::tan(camera.fovY * 0.5f);
        const float tanX = tanY * static_cast<float>(targetWidth) / static_cast<float>(targetHeight);
        const float lift = -camera.pitch;
        const float cosL = std::cos(lift), sinL = std::sin(lift);
        constexpr float kFanHalfTan = 1.7320508f;  // tan 60: inside that, the fan has it
        float reach = 0.0f;
        auto probe = [&](float x, float y) {
            const float vertical = y * cosL + sinL;
            const float ahead = cosL - y * sinL;
            if (std::fabs(x) <= kFanHalfTan * ahead) return;  // within the fan
            const float horizontal = std::sqrt(x * x + ahead * ahead);
            if (vertical > 1e-3f && up > 0.0f) reach = std::max(reach, up * horizontal / vertical);
            if (vertical < -1e-3f && down > 0.0f) {
                reach = std::max(reach, down * horizontal / -vertical);
            }
        };
        constexpr int kEdgeSamples = 24;
        for (int i = 0; i <= kEdgeSamples; ++i) {
            const float s = -1.0f + 2.0f * static_cast<float>(i) / kEdgeSamples;
            probe(-tanX, s * tanY);
            probe(tanX, s * tanY);
            probe(s * tanX, tanY);
            probe(s * tanX, -tanY);
        }
        constexpr int kMinRing = 5;   // M139's, for the floor right beside you
        constexpr int kMaxRing = 24;  // past this it is fog, and a long way off
        const int ring = std::clamp(static_cast<int>(std::ceil(reach / kTileScale)) + 1, kMinRing,
                                    kMaxRing);

        const int width = zone.width(), heightTiles = zone.height();
        std::vector<uint8_t> localRing;
        auto& have = reuseVisibilityScratch ? m_VisibilityRing : localRing;
        const size_t ringCapacity = have.capacity();
        have.assign(static_cast<size_t>(width) * static_cast<size_t>(heightTiles), 0);
        m_VisibilityCapacityGrowths += static_cast<size_t>(have.capacity() > ringCapacity);
        auto index = [&](int tx, int ty) {
            return static_cast<size_t>(ty) * static_cast<size_t>(width) + static_cast<size_t>(tx);
        };
        for (const std::pair<int, int>& t : visibleTiles) {
            if (zone.InBounds(t.first, t.second)) have[index(t.first, t.second)] = 1;
        }
        // Ahead, the fan already has every tile the original draws, and its
        // reach is the game's draw distance -- so past M139's five tiles only
        // what lies outside the fan's bearing is added. (Adding the square
        // ahead too would draw further than the original at a wide aspect.)
        const float facingX = std::cos(camera.yaw), facingY = std::sin(camera.yaw);
        const float fanCos = std::cos(1.0471976f);  // 60 degrees either side
        for (int dy = -ring; dy <= ring; ++dy) {
            for (int dx = -ring; dx <= ring; ++dx) {
                const int tx = ctx + dx, ty = cty + dy;
                if (!zone.InBounds(tx, ty) || have[index(tx, ty)]) continue;
                if (std::max(std::abs(dx), std::abs(dy)) > kMinRing) {
                    const float vx = (tx + 0.5f) - camera.x / kTileScale;
                    const float vy = (ty + 0.5f) - camera.y / kTileScale;
                    const float len = std::sqrt(vx * vx + vy * vy);
                    if (len > 0.0f && (vx * facingX + vy * facingY) / len > fanCos) continue;
                }
                have[index(tx, ty)] = 1;
                visibleTiles.emplace_back(tx, ty);
            }
        }
    }
#ifdef SK_VITA_TILE_CULL
    // Project the view cone onto the map. If the view includes the vertical
    // axis, no horizontal cone can conservatively bound it.
    const float tanHalfY = std::tan(camera.fovY * 0.5f);
    const float minAhead = std::cos(camera.pitch) - tanHalfY * std::fabs(std::sin(camera.pitch));
    if (minAhead > 0.001f) {
        const float side = tanHalfY * targetWidth / targetHeight;
        const float cx = std::cos(camera.yaw), cy = std::sin(camera.yaw);
        const float eyeX = camera.x / kTileScale, eyeY = camera.y / kTileScale;
        // Tile half-width plus the maximum half-tile corner nudge.
        const float support = (std::fabs(cx) + std::fabs(cy)) * (minAhead + side) + 0.01f;
        visibleTiles.erase(std::remove_if(visibleTiles.begin(), visibleTiles.end(),
            [&](const std::pair<int, int>& tile) {
                const float dx = tile.first + 0.5f - eyeX, dy = tile.second + 0.5f - eyeY;
                const float ahead = dx * cx + dy * cy;
                const float right = dx * cy - dy * cx;
                return std::fabs(right) * minAhead > ahead * side + support;
            }), visibleTiles.end());
    }
#endif
    // Aspect-dependent visibility may produce different ordered tile lists.
    const bool reuseFaces = reuse && visibleTiles == reuse->visibleTiles;
    m_VisibilityCapacityGrowths += static_cast<size_t>(visibleTiles.capacity() > visibleCapacity);
    std::vector<Face> localFaces;
    if (record) {
        if (reuseVisibilityScratch) {
            record->visibleTiles = visibleTiles;
        } else {
            record->visibleTiles = std::move(visibleTiles);
        }
        record->faces = CollectFaces(zone, record->visibleTiles, camera.x, camera.y, camera.z);
        record->faceVertices.resize(record->faces.size());
    } else if (!reuseFaces) {
        localFaces = CollectFaces(zone, visibleTiles, camera.x, camera.y, camera.z);
    }
    if (reuseVisibilityScratch) {
        constexpr size_t kMaxVisibilityBytes = 512 * 1024;
        m_RetainedVisibilityBytes = m_RaycastScratch.capacityBytes() + m_VisibilityRing.capacity() +
                                    m_VisibleTiles.capacity() * sizeof(m_VisibleTiles.front());
        if (m_RetainedVisibilityBytes > kMaxVisibilityBytes) {
            m_RaycastScratch = Zone::VisibilityScratch{};
            decltype(m_VisibleTiles)().swap(m_VisibleTiles);
            decltype(m_VisibilityRing)().swap(m_VisibilityRing);
            m_RetainedVisibilityBytes = 0;
        }
    }
    const auto& faces = record ? record->faces : (reuseFaces ? reuse->faces : localFaces);

    float camX = camera.x / kTileScale, camY = camera.y / kTileScale, camZ = camera.z / kTileScale;
    const bool limitModelDistance = cullDistantAzraModels && zone.name() == "azra";
    // The fog goes opaque (FogLevel 15) at ~12 tiles at the default 100%
    // density and the scalar scales with the percentage (FogScalar), so a
    // denser fog hides models the range would still pay for: at 200% the
    // opaque point is ~6 tiles out. At the default density the 10-tile cap
    // is the smaller one and nothing changes.
    float modelRangeTiles = 10.0f * distanceScale;
    const float fogOpaqueTiles = FogOpaqueTiles(fogPercent, distanceScale);
    if (fogPercent > 100) modelRangeTiles = std::min(modelRangeTiles, fogOpaqueTiles);
    // Fog off has no opaque distance. Keep Azra's configured range on
    // that path and use a finite radius elsewhere.
    const float visibilityRadius = fogPercent > 0
        ? fogOpaqueTiles : (limitModelDistance ? modelRangeTiles : 32.0f * sceneScale);
    auto placementDistanceSq = [&](const PlacedEntity& e) {
        const float dx = e.x / kTileScale - camX;
        const float dy = e.y / kTileScale - camY;
        const float dz = (e.z + kEntityDrawZOffset) / kTileScale - camZ;
        return dx * dx + dy * dy + dz * dz;
    };
    auto placementRadius = [](const PlacedEntity& e, float localRadius) {
        return localRadius * std::fabs(e.scale) / kTileScale;
    };
    float cosYaw = std::cos(camera.yaw), sinYaw = std::sin(camera.yaw);
    float cosPitch = std::cos(camera.pitch), sinPitch = std::sin(camera.pitch);
    // forward = (cosYaw, sinYaw, 0); right = (sinYaw, -cosYaw, 0); up = (0,0,1)
    // M71: the real engine's projection. `focalX == focalY` is not a
    // "square-ish texel assumption" as this line used to say -- it is what
    // the binary does, and now for the decompiled reason: the two divides
    // use different constants (0x5800 = 88 across, 0x6800 = 104 down) but
    // `Render3DScene` pre-scales the camera matrix's screen-right row by
    // 208/176, which makes the horizontal focal length 88 * 208/176 = 104
    // as well. At the real `fovY` (kEngineFovY, pi/2) the expression below
    // evaluates to exactly 104, i.e. `0x6800 >> 8`. See camera.h.
    float focalY = (targetHeight * 0.5f) / std::tan(camera.fovY * 0.5f);
    float focalX = focalY;
    const bool useProbeFrustum = objectProbes && cullProbeModels &&
                                 std::isfinite(focalX) && focalX > 0.0f;
    const auto probeFrustum = useProbeFrustum
        ? std::optional<ObjectProbeFrustum>(std::in_place, targetWidth, targetHeight, focalX, focalY)
        : std::nullopt;

    // M119: every model the entities name, resolved here and not in the
    // passes below. The archive parses a model the first time it is asked
    // for it, which is a write, and the passes may run on several threads.
    std::vector<const Model*> localModels;
    auto& resolvedModels = record ? record->entityModels : localModels;
    if (!reuse && models) {
        resolvedModels.assign(entities.size(), nullptr);
        if (sphericalVisibility && (m_VisibilityModelArchive != models ||
                                    m_VisibilityModelZoneSerial != zoneSerial)) {
            m_VisibilityModelRadii.clear();
            m_VisibilityModelArchive = models;
            m_VisibilityModelZoneSerial = zoneSerial;
        }
        for (size_t i = 0; i < entities.size(); ++i) {
            const PlacedEntity& e = entities[i];
            // Keep the shared preparation populated for ID-probe geometry.
            if (sphericalVisibility && (!record || (e.objectId & 0xff) == 0)) {
                const auto radius = m_VisibilityModelRadii.find(e.modelArchiveIndex);
                // Every local vertex component fits in int16_t. Use the
                // full representable cube until the archive gives us its bound.
                constexpr float kUnknownRadius = 56756.0f;
                const float localRadius = radius == m_VisibilityModelRadii.end()
                    ? kUnknownRadius : radius->second;
                const float preload = 1.15f * visibilityRadius + placementRadius(e, localRadius);
                if (placementDistanceSq(e) > preload * preload) continue;
            }
            const Model* model = models->GetModel(e.modelArchiveIndex);
            resolvedModels[i] = model;
            if (sphericalVisibility && model) {
                auto result = m_VisibilityModelRadii.try_emplace(e.modelArchiveIndex, 0.0f);
                if (result.second) result.first->second = std::sqrt(model->boundsRadiusSq);
            }
        }
    }

    const auto& entityModels = reuse ? reuse->entityModels : resolvedModels;
    const bool haveEntityModels = models && entityModels.size() == entities.size();
    std::vector<ClosedDoorPortal> closedDoorPortals;
    if (sphericalVisibility && haveEntityModels) {
        for (size_t i = 0; i < entities.size(); ++i) {
            if (!entities[i].isDoor || !entities[i].doorClosed || !entityModels[i]) continue;
            if (const auto portal = MakeClosedDoorPortal(zone, camera, entities[i], *entityModels[i])) {
                closedDoorPortals.push_back(*portal);
            }
        }
    }

    enum RangeStatus : uint8_t { WithinRange, SkipModel, AuditModel };
    std::vector<RangeStatus> rangeStatus;
    std::vector<uint32_t> auditedVertexCounts;
    if (gpuFrame) {
        m_GpuFoliageCulled = 0;
        m_GpuGroundModelsCulled = 0;
        m_GpuGroundModelsSkipped.clear();
        m_GpuTerrainRange = 0.0f;
        m_GpuDistantModels.clear();
        const bool limitGround = limitModelsToTerrainRange &&
            camX >= 0.0f && camY >= 0.0f && camX < zone.width() && camY < zone.height();
        if (haveEntityModels &&
            (limitGround || limitFoliageToTerrainRange || auditGpuTerrainRange) && !faces.empty()) {
            // Project the whole terrain onto an octagon of axes. Each plane
            // supports every submitted face, even terrain behind a ridge.
            constexpr float diagonal = 0.70710678f;
            constexpr std::array<std::array<float, 2>, 8> axes{{
                {{1, 0}}, {{0, 1}}, {{-1, 0}}, {{0, -1}},
                {{diagonal, diagonal}}, {{-diagonal, diagonal}},
                {{-diagonal, -diagonal}}, {{diagonal, -diagonal}},
            }};
            std::array<float, axes.size()> supports{};
            const bool directional = limitGround && useDirectionalTerrainRange;
            float terrainRangeSq = 0.0f;
            for (const Face& face : faces) {
                for (const auto& corner : face.corners) {
                    float x = corner.x * kTileScale;
                    float y = corner.y * kTileScale;
                    zone.ApplyCornerNudge(&x, &y);
                    const float dx = x - camera.x;
                    const float dy = y - camera.y;
                    terrainRangeSq = std::max(terrainRangeSq, dx * dx + dy * dy);
                    if (directional) {
                        for (size_t j = 0; j < axes.size(); ++j) {
                            const float projection = dx * axes[j][0] + dy * axes[j][1];
                            supports[j] = std::max(supports[j], projection);
                        }
                    }
                }
            }
            m_GpuTerrainRange = std::sqrt(terrainRangeSq);
            if (auditGpuTerrainRange) auditedVertexCounts.resize(entityModels.size());
            rangeStatus.resize(entityModels.size(), WithinRange);
            for (size_t i = 0; i < entityModels.size(); ++i) {
                const PlacedEntity& entity = entities[i];
                const Model* model = entityModels[i];
                if (sphericalVisibility && entities[i].isDoor) continue;
                if (!model) continue;
                // Fern, foxglove, pine and Dark Forest scenery trees.
                const bool sceneryFoliage = !entity.interpKey && !entity.objectId &&
                    (model->archiveIndex == 0 || model->archiveIndex == 1 ||
                     model->archiveIndex == 6 || model->archiveIndex == 136 ||
                     model->archiveIndex == 137);
                if (!limitGround && !auditGpuTerrainRange && !sceneryFoliage) continue;
                const float dx = entity.x - camera.x;
                const float dy = entity.y - camera.y;
                const float distanceSq = dx * dx + dy * dy;
                constexpr float nearRange = 24.0f * kTileScale;
                const bool checkGround = limitGround && !entity.bypassGroundRange &&
                    distanceSq > nearRange * nearRange;
                if (!checkGround && !auditGpuTerrainRange && !sceneryFoliage) continue;
                const float radius = std::sqrt(model->boundsRadiusSq) * std::fabs(entity.scale);
                const float reach = m_GpuTerrainRange + radius;
                // Spare nearby models and leave room for the raycast to drop
                // terrain behind hills. The sphere includes scale and tilt.
                constexpr float guard = 8.0f * kTileScale;
                float groupRadius = radius;
                if (checkGround && entity.interpKey) {
                    // A weapon follows its adjacent body and shares the same
                    // interpolation identity and transform.
                    const size_t first = i ? i - 1 : i;
                    const size_t last = std::min(i + 1, entityModels.size() - 1);
                    for (size_t j = first; j <= last; ++j) {
                        if (j != i && entity.interpKey == entities[j].interpKey && entityModels[j]) {
                            const float otherRadius = std::sqrt(entityModels[j]->boundsRadiusSq) *
                                std::fabs(entities[j].scale);
                            groupRadius = std::max(groupRadius, otherRadius);
                        }
                    }
                }
                const float nearestLimit = nearRange + groupRadius;
                if (checkGround && distanceSq > nearestLimit * nearestLimit) {
                    const float guardedReach = m_GpuTerrainRange + guard + groupRadius;
                    bool outside = distanceSq > guardedReach * guardedReach;
                    for (size_t j = 0; directional && !outside && j < axes.size(); ++j) {
                        const float projection = dx * axes[j][0] + dy * axes[j][1];
                        outside = projection > supports[j] + guard + groupRadius;
                    }
                    if (outside) {
                        rangeStatus[i] = SkipModel;
                        ++m_GpuGroundModelsCulled;
                        if (auditGpuTerrainRange) m_GpuGroundModelsSkipped.push_back(i);
                        continue;
                    }
                }
                if (distanceSq > reach * reach) {
                    if (limitFoliageToTerrainRange && sceneryFoliage) {
                        rangeStatus[i] = SkipModel;
                        ++m_GpuFoliageCulled;
                    } else if (auditGpuTerrainRange) {
                        rangeStatus[i] = AuditModel;
                    }
                }
            }
        }
    }

    // Smooth appearance: serial fade update. A placement fades out when its
    // tile leaves the visibility fan or the range cull drops it, and fades
    // in when it becomes drawable again; the fade drives the model's fog
    // toward the opaque ceiling so it emerges from the haze instead of
    // popping in by tile-shaped sections.
    std::vector<float> entityFade;
    struct SphereVisibility {
        bool outside = false;
        bool fullyInside = true;
        bool occluded = false;
    };
    std::vector<SphereVisibility> entitySpheres;
    if (sphericalVisibility && haveEntityModels) entitySpheres.resize(entities.size());
    auto overlapsVisibleTile = [&](const PlacedEntity& e, float radius) {
        if (entityTileMask.empty()) return true;
        const float cx = e.x / kTileScale, cy = e.y / kTileScale;
        const int x0 = std::max(0, static_cast<int>(std::floor(cx - radius)));
        const int x1 = std::min(zone.width() - 1, static_cast<int>(std::floor(cx + radius)));
        const int y0 = std::max(0, static_cast<int>(std::floor(cy - radius)));
        const int y1 = std::min(zone.height() - 1, static_cast<int>(std::floor(cy + radius)));
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                if (!entityTileMask[static_cast<size_t>(y) * zone.width() + x]) continue;
                const float dx = cx - std::clamp(cx, float(x), float(x + 1));
                const float dy = cy - std::clamp(cy, float(y), float(y + 1));
                if (dx * dx + dy * dy <= radius * radius) return true;
            }
        }
        return false;
    };
    // The fade is a Vita-side effect (sphericalVisibility is the Vita gate
    // above): it runs only on the GPU frame, so enabling it on the desktop
    // would make the GPU path draw something the software path -- which the
    // m129 parity smoke compares against -- never sees.
    if (sphericalVisibility && haveEntityModels) {
        const float fadeSeconds = 0.45f * sceneScale;
        const RenderClock::time_point fadeNow = RenderClock::now();
        float dt = 0.0f;
        if (g_entityFadeStarted)
            dt = std::clamp(std::chrono::duration<float>(fadeNow - g_entityFadeLast).count(),
                            0.0f, 0.1f);
        g_entityFadeStarted = true;
        g_entityFadeLast = fadeNow;
        if (g_entityFadeZoneSerial != zoneSerial) {
            g_entityFade.clear();
            g_entityFadeKeys.clear();
            g_entityFadeZoneSerial = zoneSerial;
        }
        auto fadeKey = [](const PlacedEntity& e) {
            // A creature and its attached weapon share an interpolation key.
            return EntityFadeKey{e.interpKey, e.modelArchiveIndex, e.objectId};
        };
        size_t firstChanged = 0;
        const size_t shared = std::min(g_entityFadeKeys.size(), entities.size());
        while (firstChanged < shared &&
               g_entityFadeKeys[firstChanged] == fadeKey(entities[firstChanged])) {
            ++firstChanged;
        }
        std::map<EntityFadeKey, float> movedFade;
        if (firstChanged < shared) {
            for (size_t i = firstChanged; i < g_entityFadeKeys.size(); ++i) {
                if (std::get<0>(g_entityFadeKeys[i])) {
                    movedFade.emplace(g_entityFadeKeys[i], g_entityFade[i]);
                }
            }
        }
        g_entityFade.resize(entities.size(), 0.0f);
        g_entityFadeKeys.resize(entities.size());
        for (size_t i = firstChanged; i < entities.size(); ++i) {
            const auto key = fadeKey(entities[i]);
            if (i >= shared || key != g_entityFadeKeys[i]) {
                const auto old = movedFade.find(key);
                g_entityFade[i] = old == movedFade.end() ? 0.0f : old->second;
            }
            g_entityFadeKeys[i] = key;
        }
        const float step = dt / fadeSeconds;
        for (size_t i = 0; i < entities.size(); ++i) {
            const PlacedEntity& e = entities[i];
            const Model* m = entityModels[i];
            bool drawable = m != nullptr;
            if (drawable && sphericalVisibility) {
                const float radius = placementRadius(e, std::sqrt(m->boundsRadiusSq));
                const float distanceSq = placementDistanceSq(e);
                const float outer = visibilityRadius + radius;
                const float inner = 0.8f * visibilityRadius - radius;
                entitySpheres[i] = {distanceSq > outer * outer,
                                    inner >= 0.0f && distanceSq <= inner * inner};
                if (e.isDoor) {
                    g_entityFade[i] = 1.0f;
                    continue;
                }
                if (!entitySpheres[i].outside) {
                    for (const ClosedDoorPortal& portal : closedDoorPortals) {
                        if (!PortalBlocksModel(portal, e, *m, radius * kTileScale)) continue;
                        entitySpheres[i].occluded = true;
                        break;
                    }
                }
                if (entitySpheres[i].occluded) {
                    g_entityFade[i] = 0.0f;
                    continue;
                }
                const float tileRadius = (e.rotA != 0.0f || e.rotB != 0.0f) ? radius :
                    placementRadius(e, std::sqrt(m->boundsRadiusSqXZ));
                const bool terrainVisible = rangeStatus.empty() || rangeStatus[i] != SkipModel;
                drawable = !entitySpheres[i].outside && terrainVisible &&
                           overlapsVisibleTile(e, tileRadius);
            } else if (drawable && !entityTileMask.empty()) {
                const int tx = static_cast<int>(std::floor(e.x / kTileScale));
                const int ty = static_cast<int>(std::floor(e.y / kTileScale));
                if (tx < 0 || ty < 0 || tx >= zone.width() || ty >= zone.height() ||
                    !entityTileMask[static_cast<size_t>(ty) * static_cast<size_t>(zone.width()) +
                                    static_cast<size_t>(tx)])
                    drawable = false;
            }
            if (drawable && !sphericalVisibility && limitModelDistance) {
                const float dx = e.x / kTileScale - camX;
                const float dy = e.y / kTileScale - camY;
                const float distanceSq = dx * dx + dy * dy;
                const float radius =
                    std::sqrt(m->boundsRadiusSqXZ) * std::fabs(e.scale) / kTileScale;
                const float maxDistance = std::min(modelRangeTiles + radius, fogOpaqueTiles);
                if (distanceSq > maxDistance * maxDistance) drawable = false;
            }
            float& f = g_entityFade[i];
            const float target = drawable ? 1.0f : 0.0f;
            f = target > f ? std::min(target, f + step) : std::max(target, f - step);
            if (f <= 0.001f && !drawable) f = 0.0f;
        }
        entityFade = g_entityFade;
    }

    auto* modelSpans = gpuFrame ? gpuFrame->modelSpans : nullptr;
    if (modelSpans) modelSpans->assign(entities.size(), {});

    // The frame's four passes -- sky, tile faces, models, billboards -- in
    // the engine's order, into `sink` (see TriangleSink).
    //
    // M126: over a range of the faces and of the entities, and the sky and
    // billboards only when `tail` is set -- so the recording can be split
    // into chunks and run on the worker pool. Replaying the chunks in the
    // order they cover rebuilds exactly the command list one call over
    // everything would have recorded, so the frame is the same pixel for
    // pixel. See the dispatch at the bottom of Render().
    auto submitAll = [&](TriangleSink& sink, size_t faceBegin, size_t faceEnd,
                         size_t entityBegin, size_t entityEnd, bool tail,
                         RecordPhases* ph) {
        // M70: the skybox (<zone>.zsk), first and underneath everything.
        //
        // In `Render3DScene` this draw and the flat background fill above are
        // the two arms of one `if` -- the sky *is* the frame clear -- so it runs
        // before any wall or actor, writes no depth, and takes no light term.
        // zone_renderer.h's M70 block has the four independent lines of
        // evidence that `.zsk` is a skybox, and its kSkyboxScale block the three
        // placement constants.
        //
        // Anchoring it to the camera is the entire behavioural difference from
        // M11, and it is a translation the port has to write explicitly because
        // it transforms world-space vertices, where the original transforms
        // camera-space ones and simply never adds a camera position: passing the
        // camera's own X/Y/Z as the instance offset makes every sky vertex
        // camera-relative, which is the same thing.
        // M123: submitted further down -- see "the sky, last".

        for (size_t faceIndex = faceBegin; faceIndex < faceEnd; ++faceIndex) {
            const Face& face = faces[faceIndex];
            const SurfaceRecord& sur = zone.surface(face.surIndex);

            if (objectProbes) {
                // The probe rasterizer writes one column only (kProbes clips
                // every row to px == width/2), so a face clear of the camera's
                // vertical centre plane by more than a pixel cannot change a
                // probe depth or id -- and the probe pass walks every face of
                // the zone once per tick, where the column holds a handful.
                //
                // The test is exact rather than heuristic: screen x minus the
                // centre column is `right * focalX / forward`, clipping
                // interpolates both terms along an edge, so the four corners
                // bound every point the rasterizer can reach -- right is never
                // below the smallest corner value, and forward never exceeds
                // the distance to the farthest one (forward <= |p|, and the
                // clipped p is a convex combination of corners, so |p| is at
                // most the largest corner distance). Both are read from the
                // world corners the loop below transforms anyway.
                float rMin = 0.0f, rMax = 0.0f, d2Max = 0.0f;
                for (int i = 0; i < 4; ++i) {
                    float worldX = face.corners[i].x * kTileScale;
                    float worldY = face.corners[i].y * kTileScale;
                    zone.ApplyCornerNudge(&worldX, &worldY);
                    const float rx = worldX / kTileScale - camX;
                    const float ry = worldY / kTileScale - camY;
                    const float rz = face.corners[i].z / kTileScale - camZ;
                    const float lateral = rx * sinYaw - ry * cosYaw;
                    const float d2 = rx * rx + ry * ry + rz * rz;
                    if (i == 0) {
                        rMin = rMax = lateral;
                        d2Max = d2;
                    } else {
                        rMin = std::min(rMin, lateral);
                        rMax = std::max(rMax, lateral);
                        d2Max = std::max(d2Max, d2);
                    }
                }
                // Skip only with a full pixel of clearance, so the floor and
                // ceil the rasterizer derives from sx cannot reach the column.
                const float clearRight = rMin * focalX - 1.0f;
                if (clearRight > 0.0f && clearRight * clearRight > d2Max) continue;
                const float clearLeft = -rMax * focalX - 1.0f;
                if (clearLeft > 0.0f && clearLeft * clearLeft > d2Max) continue;
            }

            std::array<ViewVertex, 4> localVertices;
            auto& vv = record ? record->faceVertices[faceIndex] : localVertices;
            for (int i = 0; !reuseFaces && i < 4; ++i) {
                // Raw world units -- the frame the real engine does all of
                // this in (positions, the .sur UV offsets, and the half-tile
                // corner nudge are all expressed in it).
                float worldX = face.corners[i].x * kTileScale;
                float worldY = face.corners[i].y * kTileScale;
                float worldZ = face.corners[i].z;
                // Real half-tile vertex nudge (ZcpEntry::cornerNudge) -- moves
                // the vertex itself, so it feeds both the projection below and
                // the UV computation, exactly as in BuildAndProject.
                zone.ApplyCornerNudge(&worldX, &worldY);

                float rx = worldX / kTileScale - camX;
                float ry = worldY / kTileScale - camY;
                float rz = worldZ / kTileScale - camZ;

                vv[i].right = rx * sinYaw - ry * cosYaw;
                float flatForward = rx * cosYaw + ry * sinYaw;
                vv[i].forward = flatForward * cosPitch - rz * sinPitch;
                vv[i].up = rz * cosPitch + flatForward * sinPitch;

                zone.SurfaceUv(sur, face.orient, worldX, worldY, worldZ, &vv[i].u, &vv[i].v);

                // Real per-vertex light (SurfaceFace_BuildAndProject):
                //     vertex.light = engine+0x484 + cellLight - (viewDepth >> 1)
                // clamped to [0x400, 0x3f00]. `engine+0x484` is read exactly
                // once in the entire binary (this one site) and written
                // nowhere -- a whole-program decompiled grep this session
                // found zero writers -- so on EKA1's zeroed heap it is
                // effectively 0, the same "never explicitly initialised"
                // pattern already established for the eye-height field
                // (render3d/camera.h). The `- depth/2` term is the engine's
                // real distance fog; the port had no distance falloff at all
                // before this.
                int cellTx = static_cast<int>(std::floor(worldX / kTileScale));
                int cellTy = static_cast<int>(std::floor(worldY / kTileScale));
                float cellLight = static_cast<float>(zone.CellAt(cellTx, cellTy).lightLevel);
                float depthWorld = vv[i].forward * kTileScale;
                // M130: plus the player's glow and the tile's emitters.
                bool pinned = false;
                const int bonus = SceneLightBonus(
                    cellTx, cellTy,
                    static_cast<uint32_t>(i) + static_cast<uint32_t>(face.orient) * 4u, &pinned);
                // M131: the Blind status quarters the base term.
                const float baseLight = lights.blind ? (cellLight - depthWorld * 0.5f) * 0.25f
                                                     : cellLight - depthWorld * 0.5f;
                vv[i].light = pinned ? static_cast<float>(kMaxLightLevel)
                                     : std::clamp(baseLight + static_cast<float>(bonus),
                                                  static_cast<float>(kMinLightLevel),
                                                  static_cast<float>(kMaxLightLevel));
            }

            // M66: clip and draw the quad as the two triangles it has always
            // *been* drawn as, instead of clipping it once as a four-sided
            // polygon and fanning the result.
            //
            // This is the fix for the long-standing `ZoneRenderer::Render`
            // crash (docs/PORT_ROADMAP.md). The quad handed to the clipper is
            // not planar -- a tile's floor and ceiling each carry four
            // independent corner heights -- so once the camera could pitch, the
            // near-plane test could alternate in/out around its four corners
            // and ClipNear could return **six** vertices into a five-entry
            // buffer, writing past the end of both stack arrays below. The
            // overrun lands on this function's own frame, so the fault surfaces
            // as a wild read a line or two later rather than at the write that
            // caused it, which is why the recorded symptom was an access
            // violation inside this projection loop.
            //
            // Splitting first also makes the clip *correct* rather than merely
            // safe. Triangles are planar by construction, so ClipNear's
            // `count + 1` bound genuinely holds for them, and the two triangles
            // below are the exact pair the old fan produced for an unclipped
            // quad -- so a flat tile renders identically (u, v and light are
            // affine within a plane, so barycentric interpolation does not care
            // where the split runs). For a *sloped* tile the old code clipped
            // a surface that neither triangle actually covered; this clips the
            // geometry that gets rasterized.
            //
            // What visibly changes, measured rather than assumed: twelve of the
            // fourteen tracked `.ppm` render dumps come out byte-identical
            // across this change, and the two that move (the entity-render
            // views at yaw 0 and 270) move *entirely* because of
            // SurfaceDetailMask. That mask is chosen per triangle from its
            // three vertex depths, so changing which triangles exist near the
            // near plane can move a face into a different detail band. Pinning
            // the mask to a constant makes even those two byte-identical --
            // which is the check that says the difference is texel precision on
            // near-camera surfaces and nothing else. It is also the better
            // answer: the band is now picked from the triangles actually being
            // rasterized.
            constexpr int kQuadTriangles[2][3] = {{0, 1, 2}, {0, 2, 3}};
            for (const auto& tri : kQuadTriangles) {
                const auto& vertices = reuseFaces ? reuse->faceVertices[faceIndex] : vv;
                ViewVertex vv3[3] = {vertices[tri[0]], vertices[tri[1]], vertices[tri[2]]};

                ViewVertex clipped[4];
                int clippedCount = ClipNear(vv3, 3, clipped, 4);
                if (clippedCount < 3) continue;

                ProjectedVertex pv[4];
                for (int i = 0; i < clippedCount; ++i) {
                    pv[i].invW = 1.0f / clipped[i].forward;
                    pv[i].depthWorld = clipped[i].forward * kTileScale;
                    pv[i].light = clipped[i].light;
                    pv[i].fog = FogScalar(pv[i].depthWorld, fogPercent, distanceScale);  // M89, M123
#ifdef SK_VITA_GXM_VS_TRANSFORM
                    if (sink.gpuViewSpace()) {
                        // View space for the vertex shader; u/v raw.
                        pv[i].right = clipped[i].right;
                        pv[i].up = clipped[i].up;
                        pv[i].u = clipped[i].u;
                        pv[i].v = clipped[i].v;
                        continue;
                    }
#endif
                    pv[i].sx = targetWidth * 0.5f + clipped[i].right * focalX * pv[i].invW;
                    pv[i].sy = targetHeight * 0.5f - clipped[i].up * focalY * pv[i].invW;
                    pv[i].u = clipped[i].u * pv[i].invW;
                    pv[i].v = clipped[i].v * pv[i].invW;
                }
                for (int i = 1; i + 1 < clippedCount; ++i) {
                    sink.Surface(pv[0], pv[i], pv[i + 1], zone, sur.textureIndex, face.hueGroup);
                }
            }
        }

        // M8: placed entities (props, monsters, doors, ...) resolved via
        // world/entity_types.h + world/model_archive.h -- see this class's
        // header comment for how model coordinates map onto the world.
        if (haveEntityModels) {
            for (size_t entityIndex = entityBegin; entityIndex < entityEnd; ++entityIndex) {
                const RangeStatus range = rangeStatus.empty() ? WithinRange : rangeStatus[entityIndex];
                if (!sphericalVisibility && range == SkipModel) continue;
                const PlacedEntity& pe = entities[entityIndex];
                const Model* model = entityModels[entityIndex];
                if (!model) continue;
                const bool sphericalModel = sphericalVisibility;
                if (sphericalModel && (entitySpheres[entityIndex].outside ||
                                       entitySpheres[entityIndex].occluded)) continue;
                float placementFade = 1.0f;
                if (!entityFade.empty()) {
                    placementFade = entityFade[entityIndex];
                    if (placementFade <= 0.0f) continue;
                    if (!sphericalVisibility && !entityTileMask.empty()) {
                        const int etx = static_cast<int>(std::floor(pe.x / kTileScale));
                        const int ety = static_cast<int>(std::floor(pe.y / kTileScale));
                        if (etx < 0 || ety < 0 || etx >= zone.width() || ety >= zone.height() ||
                            !entityTileMask[static_cast<size_t>(ety) *
                                                 static_cast<size_t>(zone.width()) +
                                             static_cast<size_t>(etx)])
                            continue;
                    }
                }

                // Position/axis assumptions (undocumented in MODEL_FORMAT.md,
                // see zone_renderer.h): the model's local-space vertex units
                // match the .ent record's world-unit position scale
                // directly (no extra per-instance scale factor -- unverified,
                // simplest hypothesis absent contrary evidence), so the same
                // /kTileScale conversion used for x/y tile-float coordinates
                // above applies to vertex x/y too; z stays in raw world
                // units like the tile faces' heights do.
                //
                // The model's local axes are Y-up (local Y -> world Z),
                // *not* a direct X/Y/Z passthrough -- confirmed empirically
                // this session: a real barrel model's bounding box is
                // roughly circular in local X/Z (a barrel's round footprint)
                // and elongated in local Y (its height), which only makes
                // sense if local Y is "up." A real door model's bounding box
                // is thin in local Z, wide in local X, and tall in local Y --
                // consistent with the same convention (a door is a thin
                // panel, tall along its up axis).
                float baseTileX = pe.x / kTileScale;
                float baseTileY = pe.y / kTileScale;
                if (!sphericalVisibility && limitModelDistance) {
                    // 10 tiles, down from 16: a typical model out at 16 is
                    // a ~2 px dot the size cull drops anyway, while the
                    // models pass is the record's model body -- the frame's
                    // largest CPU stage. Tighter still under a denser fog
                    // (modelRangeTiles above).
                    const float kRangeTiles = modelRangeTiles;
                    const float dx = baseTileX - camX;
                    const float dy = baseTileY - camY;
                    const float distanceSq = dx * dx + dy * dy;
                    if (distanceSq > kRangeTiles * kRangeTiles) {
                        // Horizontal extent only: the placement's own distance
                        // is horizontal, so the 3D sphere (dominated by height
                        // for trees, doors, lanterns) is not the slack it gets.
                        const float radius = std::sqrt(model->boundsRadiusSqXZ) *
                                             std::fabs(pe.scale) / kTileScale;
                        // Never past the fog-opaque boundary: inside it a
                        // model still fades out with distance; beyond it
                        // only a fog-coloured silhouette could draw.
                        const float maxDistance = std::min(kRangeTiles + radius, fogOpaqueTiles);
                        if (distanceSq > maxDistance * maxDistance) continue;
                    }
                }
                float boundaryFade = 1.0f;
                if (!sphericalVisibility && limitModelDistance) {
                    const float bdx = baseTileX - camX;
                    const float bdy = baseTileY - camY;
                    const float distTiles = std::sqrt(bdx * bdx + bdy * bdy);
                    const float rXZ = std::sqrt(model->boundsRadiusSqXZ) *
                                      std::fabs(pe.scale) / kTileScale;
                    const float maxDistance = std::min(modelRangeTiles + rXZ, fogOpaqueTiles);
                    boundaryFade = std::clamp((maxDistance - distTiles) / 2.0f, 0.0f, 1.0f);
                }
                // M71: `Actor3D_TransformAndSubmitModel`'s own `-0x40` -- see
                // kEntityDrawZOffset. The offset is a *render* constant, not a
                                // position one, so it deliberately lives here rather than in
                // the placement: collision, tile stamps, use-range and the
                // automap all keep reading the .ent Z the engine stores.
                float baseZ = pe.z + kEntityDrawZOffset;

                // Real per-instance skin/scale (PlacedEntity), clamped to what
                // this resource actually has -- a script naming a skin the
                // model doesn't carry falls back to skin 0 rather than reading
                // past the pixel buffer.
                int skin =
                    (pe.skinIndex >= 0 && pe.skinIndex < model->skinCount) ? pe.skinIndex : 0;
                const auto modelStart = modelSpans ? RenderClock::now()
                                                   : RenderClock::time_point{};
                const uint32_t first = (modelSpans || range == AuditModel) ? sink.gpuVertexCount() : 0;
                // The scratch is sized by RenderGpu when this frame records
                // with a preparation; a probe pass that reaches here without
                // one (or before one) has no slots and passes null, exactly
                // as an empty preparation->modelPositions used to.
                std::vector<ModelViewPosition>* const slot =
                    m_ModelPositions.size() > entityIndex ? &m_ModelPositions[entityIndex]
                                                          : nullptr;
                SubmitModel(sink, zone, *model, skin, baseTileX,
                            baseTileY, baseZ, camX, camY, camZ, cosYaw, sinYaw, cosPitch, sinPitch, focalX, focalY,
                            pe.yaw, pe.scale, pe.frameIndex, /*asSkybox=*/false, pe.rotA, pe.rotB,
                            backbufferPtr ? m_ObjectIds.data() : nullptr,
                            static_cast<uint8_t>(pe.objectId & 0xFF),
                            pe.flashLevel, fogPercent, probeFrustum ? &*probeFrustum : nullptr,
                            screenSizeCull && !(sphericalModel && pe.isDoor),
                            record ? slot : nullptr, reuse ? slot : nullptr,
                            m_ModelFillSerial, ph, placementFade * boundaryFade,
                            sphericalModel ? placementFade : 1.0f,
                            sphericalModel && !entitySpheres[entityIndex].fullyInside
                                ? visibilityRadius : 0.0f, distanceScale);
                if (range == AuditModel)
                    auditedVertexCounts[entityIndex] = sink.gpuVertexCount() - first;
                if (modelSpans) {
                    const auto elapsed = RenderClock::now() - modelStart;
                    (*modelSpans)[entityIndex] = GpuModelSpan{
                        first, sink.gpuVertexCount() - first,
                        std::chrono::duration<double, std::milli>(elapsed).count()};
                }
            }
        }

        if (!tail) return;

        // M123: **the sky, last of the opaque passes, and only where nothing
        // opaque landed.** The engine draws it first as the frame clear: it
        // writes no depth and everything else covers it. Every surface and
        // model pixel that is drawn writes depth, so after them a pixel
        // still at depth 0 is exactly a pixel the sky would have shown --
        // and drawing it there now gives the identical frame while skipping
        // every pixel that was going to be overdrawn (all of them, indoors).
        // Still before the billboards, which blend over whatever is beneath.
        {
            const Model* sky = drawSkybox ? zone.SkyMesh() : nullptr;
            if (sky) {
                SubmitModel(sink, zone, *sky, /*skinIndex=*/0, camX, camY,
                            camera.z + kSkyboxUpOffset, camX, camY, camZ, cosYaw, sinYaw,
                            cosPitch, sinPitch, focalX, focalY, /*entityYaw=*/0.0f, kSkyboxScale,
                            /*frameIndex=*/0, /*asSkybox=*/true, 0.0f, 0.0f, nullptr, 0, -1,
                            fogPercent, nullptr, /*screenSizeCull=*/false, nullptr, nullptr,
                            m_ModelFillSerial, ph);
            }
        }

        // M79: the animated-sprite entities -- spell projectiles and scripted
        // effects. Last, like the engine's own draw order, and depth-tested
        // against everything above.
        for (const SpriteBillboard& bb : billboards) {
            // These are the same four world-space corners as SubmitBillboard's
            // screen-aligned quad, expressed in the camera right/up basis.
            const auto cornerBlocked = [&](const ClosedDoorPortal& portal, float side, float up) {
                return portal.Blocks(bb.x + side * sinYaw + up * cosYaw * sinPitch,
                                     bb.y - side * cosYaw + up * sinYaw * sinPitch,
                                     bb.z + up * cosPitch);
            };
            const float top = 2.0f * bb.halfHeight;
            if (std::any_of(closedDoorPortals.begin(), closedDoorPortals.end(),
                            [&](const ClosedDoorPortal& portal) {
                                return cornerBlocked(portal, -bb.halfWidth, 0.0f) &&
                                       cornerBlocked(portal, bb.halfWidth, 0.0f) &&
                                       cornerBlocked(portal, -bb.halfWidth, top) &&
                                       cornerBlocked(portal, bb.halfWidth, top);
                            })) continue;
            SubmitBillboard(sink, bb, camX, camY, camZ, cosYaw, sinYaw,
                            cosPitch, sinPitch, focalX, focalY);
        }    };

    using Clock = RenderClock;
    const auto msSince = [](Clock::time_point t) {
        return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
    };
    if (gpuFrame) {
        // M129: recorded in the same chunks as a banded frame, on the pool,
        // then stitched in chunk order -- sky first, because on a card the
        // sky really is drawn first (no depth, under everything), where the
        // software path draws it last into whatever is still empty (M123).
        const int threads = std::max(1, BandPool::Shared().threadCount());
        // More, smaller chunks than one per thread: the ranges are split by
        // count, not by cost, so a chunk whose 100 placements are all big
        // models finishes long after its neighbours and the pool idles (the
        // window's average concurrency sat at 2.6 of 4 threads). Two surface
        // and four entity chunks per thread keep every job short enough for
        // the tail of the Run to still have help.
        // The ranges are split by count, not by cost, so a chunk whose
        // placements are all heavy models finishes long after its neighbours
        // and the pool idles -- the record's average concurrency sat at 2.9
        // of 4 threads where the pack's uniform jobs reach 3.7. Four face
        // chunks and eight entity chunks per thread over divisors half as
        // large keep a chunk's worst case nearer its average, at the price
        // of more parts (a part still merges batches only with itself, so
        // the extra parts cost their share of the batch list and nothing
        // else).
        const size_t faceChunks =
            std::min<size_t>(static_cast<size_t>(threads) * 4, std::max<size_t>(1, faces.size() / 16));
        const size_t entityChunks =
            models ? std::min<size_t>(static_cast<size_t>(threads) * 8,
                                      std::max<size_t>(1, entities.size() / 4))
                   : 0;
        const size_t chunkCount = faceChunks + entityChunks + 1;
        std::vector<GpuFrame> localParts;
        // Parts mode: the host asked (GpuFrame::packFromParts) for the pack
        // to source these chunks directly, so they must outlive this call --
        // always the reused frames, never the transient locals, even when
        // the reuse A/B is off. A frame carrying model spans keeps the
        // linear copy (the spans index it), so it stays on the old path.
        const bool partsMode = gpuFrame->packFromParts && !modelSpans;
        auto& parts = (reuseGpuWorkerFrames || partsMode) ? m_GpuWorkerFrames : localParts;
        if ((reuseGpuWorkerFrames || partsMode) && !m_GpuWorkerZone) {
            m_GpuWorkerZone = &zone;
            m_GpuWorkerZoneSerial = zoneSerial;
        }
        if (parts.size() < chunkCount) parts.resize(chunkCount);
        std::array<unsigned, BandPool::kMaxSharedThreads * 12 + 1> capacityGrowths;
        // One phase slot per chunk: jobs run concurrently, so each writes
        // only its own slot and the totals are summed after the Run.
        std::array<RecordPhases, BandPool::kMaxSharedThreads * 12 + 1> phases{};
        // Everything up to here is the serial head: the visibility march, the
        // ring, TILE_CULL, CollectFaces and the model resolution above.
        const double serialMs = msSince(frameStart);
        BandPool::Shared().Run(static_cast<int>(chunkCount), [&](int c) {
            // Hand-out order only -- the parts keep the order the merge
            // stitches them in, and every part is still written by exactly
            // one job. The pool hands indices out 0,1,2,... though, and the
            // tail (sky and billboards) is one job that cannot be split:
            // dispatched last it began only after every other job had been
            // picked up, so its work landed on the very end of the Run. It
            // goes first now and runs alongside the rest.
            const size_t i = c == 0 ? chunkCount - 1 : static_cast<size_t>(c) - 1;
            RecordPhases& ph = phases[i];
            const auto jobStart = RenderClock::now();
            GpuFrame& part = parts[i];
            part.Clear();
            const size_t vertexCapacity = part.vertices.capacity();
            const size_t batchCapacity = part.batches.capacity();
            TriangleSink sink(part, targetWidth, targetHeight, cacheGpuModelProjection,
                              subpixelModelReject);
            if (i < faceChunks) {
                submitAll(sink, faces.size() * i / faceChunks, faces.size() * (i + 1) / faceChunks,
                          0, 0, /*tail=*/false, &ph);
            } else if (i < faceChunks + entityChunks) {
                const size_t e = i - faceChunks;
                submitAll(sink, 0, 0, entities.size() * e / entityChunks,
                          entities.size() * (e + 1) / entityChunks, /*tail=*/false, &ph);
            } else {
                submitAll(sink, 0, 0, 0, 0, /*tail=*/true, &ph);
            }
            ph.subpixelDropped = sink.subpixelDropped();
            capacityGrowths[i] = static_cast<unsigned>(part.vertices.capacity() > vertexCapacity) +
                                 static_cast<unsigned>(part.batches.capacity() > batchCapacity);
            ph.jobWall = std::chrono::duration<double, std::milli>(
                            RenderClock::now() - jobStart).count();
            ph.rest = ph.jobWall - ph.modelBody;
        }, "record");
        size_t total = 0;
        const auto mergeStart = Clock::now();
        for (size_t i = 0; i < chunkCount; ++i) {
            total += parts[i].vertices.size();
            m_GpuWorkerCapacityGrowths += capacityGrowths[i];
        }
        if (!partsMode) gpuFrame->vertices.reserve(total);
        // The linear offset the next batch lands at: `vertices.size()`
        // while the copy runs, a plain counter where the copy is skipped
        // and the pack reads the parts instead.
        uint32_t linearFirst = 0;
        for (int pass = 0; pass < 2; ++pass) {
            for (size_t i = 0; i < chunkCount; ++i) {
                const GpuFrame& part = parts[i];
                if (modelSpans && pass == 1 && i >= faceChunks && i < faceChunks + entityChunks) {
                    const size_t e = i - faceChunks;
                    for (size_t j = entities.size() * e / entityChunks;
                         j < entities.size() * (e + 1) / entityChunks; ++j) {
                        auto& span = (*modelSpans)[j];
                        if (span.vertexCount) span.firstVertex += linearFirst;
                    }
                }
                for (const GpuBatch& batch : part.batches) {
                    if ((batch.kind == GpuBatch::Kind::Sky) != (pass == 0)) continue;
                    GpuBatch merged = batch;
                    merged.firstVertex = linearFirst;
                    if (!partsMode) {
                        gpuFrame->vertices.insert(
                            gpuFrame->vertices.end(),
                            part.vertices.begin() + static_cast<std::ptrdiff_t>(batch.firstVertex),
                            part.vertices.begin() +
                                static_cast<std::ptrdiff_t>(batch.firstVertex + batch.vertexCount));
                    }
                    GpuBatch* last = gpuFrame->batches.empty() ? nullptr : &gpuFrame->batches.back();
                    // Parts mode merges only within one part: a batch's
                    // source stays a single (part, first) run -- ranges
                    // inside a part are contiguous by construction, since
                    // the sink appends the batch list and its vertices
                    // together.
                    if (last && last->kind == merged.kind && last->model == merged.model &&
                        last->skinIndex == merged.skinIndex &&
                        last->flashLevel == merged.flashLevel &&
                        last->hasPartialVisibility == merged.hasPartialVisibility &&
                        merged.kind != GpuBatch::Kind::Billboard &&
                        (!partsMode || gpuFrame->batchSourcePart.back() == i)) {
                        last->vertexCount += merged.vertexCount;
                    } else {
                        gpuFrame->batches.push_back(merged);
                        if (partsMode) {
                            gpuFrame->batchSourcePart.push_back(static_cast<uint32_t>(i));
                            gpuFrame->batchSourceFirst.push_back(batch.firstVertex);
                        }
                    }
                    linearFirst += merged.vertexCount;
                }
            }
        }
        if (partsMode) gpuFrame->recordParts = &parts;
        if (reuseGpuWorkerFrames) {
            // Retain storage only. Batches can reference zone or model assets.
            constexpr size_t kMaxRetainedBytes = 4 * 1024 * 1024;
            if (partsMode) {
                // The parts still hold this frame until Draw packs them:
                // keep every size (the next record clears them) and only
                // count what is retained.
                size_t retained = 0;
                for (const GpuFrame& part : parts)
                    retained += part.vertices.capacity() * sizeof(GpuVertex) +
                                part.batches.capacity() * sizeof(GpuBatch);
                m_RetainedGpuWorkerBytes = retained;
            } else {
                size_t remaining = kMaxRetainedBytes;
                for (GpuFrame& part : parts) {
                    part.Clear();
                    const size_t bytes = part.vertices.capacity() * sizeof(GpuVertex) +
                                         part.batches.capacity() * sizeof(GpuBatch);
                    if (bytes <= remaining) {
                        remaining -= bytes;
                    } else {
                        part = GpuFrame{};
                    }
                }
                m_RetainedGpuWorkerBytes = kMaxRetainedBytes - remaining;
            }
        }
        for (size_t i = 0; i < auditedVertexCounts.size(); ++i) {
            if (auditedVertexCounts[i])
                m_GpuDistantModels.push_back(DistantGpuModel{i, auditedVertexCounts[i]});
        }
        m_Timings = Timings{msSince(frameStart), 0.0};
        m_Timings.serialMs = serialMs;
        m_Timings.mergeMs = msSince(mergeStart);
        m_Timings.faceCount = static_cast<int>(faces.size());
        m_Timings.entityCount = static_cast<int>(entities.size());
        for (size_t i = 0; i < chunkCount; ++i) {
            m_Timings.phases.modelBody += phases[i].modelBody;
            m_Timings.phases.modelXform += phases[i].modelXform;
            m_Timings.phases.rest += phases[i].rest;
            m_Timings.phases.jobWall += phases[i].jobWall;
            m_Timings.phases.sizeCulled += phases[i].sizeCulled;
            m_Timings.phases.bodyRuns += phases[i].bodyRuns;
            m_Timings.phases.facesWalked += phases[i].facesWalked;
            m_Timings.phases.areaPos += phases[i].areaPos;
            m_Timings.phases.areaNeg += phases[i].areaNeg;
            m_Timings.phases.tinyWouldDrop += phases[i].tinyWouldDrop;
            m_Timings.phases.subpixelDropped += phases[i].subpixelDropped;
            m_Timings.phases.noCacheModels += phases[i].noCacheModels;
            m_Timings.phases.noCacheFaces += phases[i].noCacheFaces;
            m_Timings.phases.clipFaces += phases[i].clipFaces;
            m_Timings.phases.fills += phases[i].fills;
            m_Timings.phases.probeHead += phases[i].probeHead;
            m_Timings.phases.probeCount += phases[i].probeCount;
            m_Timings.phases.probeEmit += phases[i].probeEmit;
            m_Timings.phases.probeSamples += phases[i].probeSamples;
        }
        return;
    }
    if (objectProbes) {
        const auto traversalStart = probeTraversalMs ? Clock::now() : Clock::time_point{};
        if (!parallelObjectProbes) {
            // The one-thread walk this replaced, kept for an A/B -- see
            // parallelObjectProbes in zone_renderer.h.
            float probeDepth[kProbeCount]{};
            TriangleSink pick(targetWidth, height, probeDepth, m_ProbeObjectIds);
            submitAll(pick, 0, faces.size(), 0, entities.size(), /*tail=*/false, nullptr);
            if (probeTraversalMs) *probeTraversalMs = msSince(traversalStart);
            return;
        }
        // The probe pass is one column of five pixels, but it walks every
        // face and every placement of the zone to find what covers them, so
        // it costs nearly what a frame's record costs. Split it over the
        // pool the way the record below is split: each chunk rasterizes into
        // its own five depths, five ids and five id-depths, and the merge
        // replays the chunks in submission order -- the order one sink would
        // have seen them in -- so the five ids come out exactly where a
        // single-threaded walk leaves them. See the merge for why the third
        // array is needed.
        const int threads = std::max(1, BandPool::Shared().threadCount());
        const size_t faceChunks =
            std::min<size_t>(static_cast<size_t>(threads) * 2, std::max<size_t>(1, faces.size() / 32));
        const size_t entityChunks = models ? std::min<size_t>(static_cast<size_t>(threads) * 4,
                                                              std::max<size_t>(1, entities.size() / 8))
                                           : 0;
        const size_t chunkCount = faceChunks + entityChunks;
        std::vector<std::unique_ptr<TriangleSink>> chunks(chunkCount);
        std::vector<std::array<float, kProbeCount>> chunkDepth(chunkCount);
        std::vector<std::array<float, kProbeCount>> chunkIdDepth(chunkCount);
        std::vector<std::array<uint8_t, kProbeCount>> chunkIds(chunkCount);
        for (size_t i = 0; i < chunkCount; ++i) {
            chunks[i] = std::make_unique<TriangleSink>(targetWidth, height, chunkDepth[i].data(),
                                                       chunkIds[i].data(), chunkIdDepth[i].data());
        }
        BandPool::Shared().Run(static_cast<int>(chunkCount), [&](int c) {
            const size_t i = static_cast<size_t>(c);
            if (i < faceChunks) {
                submitAll(*chunks[i], faces.size() * i / faceChunks,
                          faces.size() * (i + 1) / faceChunks, 0, 0, /*tail=*/false, nullptr);
            } else if (entityChunks) {
                const size_t e = i - faceChunks;
                submitAll(*chunks[i], 0, 0, entities.size() * e / entityChunks,
                          entities.size() * (e + 1) / entityChunks, /*tail=*/false, nullptr);
            }
        }, "probe");
        float probeDepth[kProbeCount]{};
        uint8_t probeIds[kProbeCount]{};
        for (size_t i = 0; i < chunkCount; ++i) {
            for (int p = 0; p < kProbeCount; ++p) {
                // A chunk's writes are strictly nearer than its own last one
                // (the rasterizer only writes on a pass), so `chunkDepth` is
                // the chunk's maximum and `chunkIdDepth` the depth its last
                // id-stamping write went in at. The chunk therefore
                // contributes nothing while its maximum does not beat what
                // the earlier chunks left; when it does, the depth moves to
                // that maximum, and the id moves only if that stamp was
                // itself accepted -- `chunkIdDepth > before` says it was.
                // Faces stamp no id, so a chunk won by a wall leaves the id
                // alone, exactly as one thread does when no model ever got
                // past the walls.
                const float before = probeDepth[p];
                if (chunkDepth[i][p] <= before) continue;
                if (chunkIdDepth[i][p] > before) probeIds[p] = chunkIds[i][p];
                probeDepth[p] = chunkDepth[i][p];
            }
        }
        std::copy(probeIds, probeIds + kProbeCount, m_ProbeObjectIds);
        if (probeTraversalMs) *probeTraversalMs = msSince(traversalStart);
        return;
    }
    Backbuffer& backbuffer = *backbufferPtr;
#ifdef SK_VITA_CPU_MODEL_CACHE
    const bool cacheModelProjection = true;
#else
    const bool cacheModelProjection = false;
#endif
#ifdef SK_VITA_CPU_PREPARED_RASTER
    const bool preparedRaster = true;
#else
    const bool preparedRaster = false;
#endif
#ifdef SK_VITA_CPU_MODE_TUNED
    const bool modeTuned = true;
#else
    const bool modeTuned = false;
#endif
    const bool resolveModelPositions = modeTuned && bands == 1;
    const bool reserveRecording = modeTuned && bands > 1;
    if (bands == 1) {
        TriangleSink direct(backbuffer, depthBuffer, /*recording=*/false, cacheModelProjection, preparedRaster, resolveModelPositions);
        submitAll(direct, 0, faces.size(), 0, entities.size(), /*tail=*/true, nullptr);
        m_Timings = Timings{msSince(frameStart), 0.0};
        m_Timings.faceCount = static_cast<int>(faces.size());
        m_Timings.entityCount = static_cast<int>(entities.size());
        return;
    }

    // M126: the recording on the pool too. It was a single thread's work
    // ahead of the bands -- the visibility raycast and face build are still
    // (they are cheap, and the raycast is a serial march), but transforming,
    // clipping and projecting every triangle is split into chunks: the
    // faces in contiguous runs, the entities in contiguous runs, and the
    // sky and billboards as one last chunk. Each chunk records into its own
    // sink; every band then replays the sinks in chunk order, which is
    // exactly the command sequence a single sink would have held. Nothing a
    // chunk reads is written during recording: the zone and models are
    // const (and resolved above), and the object-ID buffer is only written
    // by the replay.
    const int threads = std::max(1, BandPool::Shared().threadCount());
    const size_t faceChunks =
        std::min<size_t>(static_cast<size_t>(threads), std::max<size_t>(1, faces.size() / 64));
    // Entities vary far more in cost (most are behind the camera and leave
    // at the first test, a few are big models), so they get more, smaller
    // chunks for the pool to balance.
    const size_t entityChunks = models ? std::min<size_t>(static_cast<size_t>(threads) * 2,
                                                          std::max<size_t>(1, entities.size() / 8))
                                       : 0;
    const size_t chunkCount = faceChunks + entityChunks + 1;
    if (reserveRecording && (m_ReserveFaceChunks != faceChunks ||
                                 m_RecordingCounts.size() != chunkCount)) {
        m_ReserveFaceChunks = faceChunks;
        m_RecordingCounts.assign(chunkCount, {});
    }
    std::vector<std::unique_ptr<TriangleSink>> chunks(chunkCount);
    for (auto& chunk : chunks) {
        chunk = std::make_unique<TriangleSink>(backbuffer, depthBuffer, /*recording=*/true, cacheModelProjection, preparedRaster, resolveModelPositions);
    }
    // M141: the serial head of `record`, timed right before the pool takes
    // the parallel half -- the raycast and the face build above cannot be
    // split, so this is the floor every renderer has to pay.
    const double serialMs = msSince(frameStart);
    BandPool::Shared().Run(static_cast<int>(chunkCount), [&](int c) {
        const size_t i = static_cast<size_t>(c);
        TriangleSink& sink = *chunks[i];
        if (reserveRecording) sink.ReserveRecording(m_RecordingCounts[i]);
        if (i < faceChunks) {
            submitAll(sink, faces.size() * i / faceChunks, faces.size() * (i + 1) / faceChunks, 0, 0,
                      /*tail=*/false, nullptr);
        } else if (i < faceChunks + entityChunks) {
            const size_t e = i - faceChunks;
            submitAll(sink, 0, 0, entities.size() * e / entityChunks,
                      entities.size() * (e + 1) / entityChunks, /*tail=*/false, nullptr);
        } else {
            submitAll(sink, 0, 0, 0, 0, /*tail=*/true, nullptr);
        }
    }, "swrecord");
    m_Timings.recordMs = msSince(frameStart);
    m_Timings.serialMs = serialMs;
    m_Timings.faceCount = static_cast<int>(faces.size());
    m_Timings.entityCount = static_cast<int>(entities.size());
    // Summed, not accumulated: `m_Timings` outlives the frame, and the
    // counter used to climb by one frame's worth of commands every render.
    m_Timings.commandCount = 0;
    for (size_t i = 0; i < chunks.size(); ++i) {
        m_Timings.commandCount += static_cast<int>(chunks[i]->commandCount());
        if (reserveRecording) m_RecordingCounts[i] = chunks[i]->RecordingCounts();
    }
    const Clock::time_point rasterStart = Clock::now();
    BandPool::Shared().Run(bands, [&](int band) {
        const RowSpan rows{height * band / bands, height * (band + 1) / bands};
        const size_t width = static_cast<size_t>(backbuffer.width());
        const size_t first = static_cast<size_t>(rows.begin) * width;
        const size_t count = static_cast<size_t>(rows.end - rows.begin) * width;
        std::fill_n(backbuffer.Row(rows.begin), count, kBackgroundFill);
        std::fill_n(depthBuffer.begin() + static_cast<std::ptrdiff_t>(first), count, 0.0f);
        std::fill_n(m_ObjectIds.begin() + static_cast<std::ptrdiff_t>(first), count,
                    static_cast<uint8_t>(0));
        for (const auto& chunk : chunks) chunk->Replay(rows);
    }, "bands");
    m_Timings.rasterMs = msSince(rasterStart);

}

uint16_t FlashRamp565(int row, int step) {
    const int r = std::clamp(row, 0, 13);
    const int i = std::clamp(step, 0, 15);
    return ExpandRGB444(FlashRamps().entry[r][i], 1.0f);
}

}  // namespace sk
