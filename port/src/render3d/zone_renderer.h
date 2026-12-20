#pragma once

// A from-scratch software renderer for the tile-grid wall/floor/ceiling
// geometry docs/RENDERER_3D.md's "tile-grid wall/surface-face renderer"
// section documents -- NOT a port of that pipeline's exact fixed-point
// scanline/clip algorithm (Poly3D_ClipAgainstPlane's Sutherland-Hodgman
// clip, the 1/z reciprocal LUTs, etc). Per the project's Phase 2 decision
// (docs/ROADMAP.md: behavioral RE, not byte-exact recompilation), this
// uses ordinary floating-point perspective projection and a standard
// barycentric/edge-function triangle rasterizer with a z-buffer, reading
// the *same* real per-zone data (world/zone.h) the original renders from.
//
// Known simplifications vs. the real engine (see zone_renderer.cpp for
// the reasoning behind each): no TileGrid_RaycastVisibility (a fixed-
// radius tile scan instead), no near-plane clipping (a quad/triangle is
// dropped whole if any corner is behind the camera), and always ceiling
// band A (the eye-height-vs-threshold comparison that picks A/B is
// skipped). M9 added the Bullseye lighting bake (see below) -- tile
// faces are no longer unconditionally unlit. M11 added the wall
// "upper band" stepped second segment (see below) -- no longer skipped.
//
// M8 added placed-entity rendering (real .ent placements resolved
// through entities.txt -> models.idx/.huge, world/entity_types.h +
// world/model_archive.h) on top of M6's tile-grid geometry.
//
// A real finding from building this: MODEL_FORMAT.md never pinned down
// the model resource's local coordinate axes. Empirically (see
// zone_renderer.cpp's entity-transform comment), they're **Y-up**: a
// real barrel model's bounding box is round in local X/Z and tall in
// local Y, and a real door model's is thin in local Z, wide in local X,
// tall in local Y -- both only make sense with local Y as the vertical
// axis. Worth folding back into MODEL_FORMAT.md once independently
// re-confirmed against more model/context pairs.
//
// M8 wrote this paragraph as a list of open questions specific to entity
// rendering -- "frame 0 only", "skin 0 only", "no orientation", "no
// confirmed vertex-to-world scale factor". **All four are now closed**, the
// last two by M71: `Actor3D_TransformAndSubmitModel` (0x10056eb0) applies
// `BuildRotationMatrix3x4`'s full three-angle rotation and an 8.8
// per-instance scale from `actor+0x5e`, and both come straight off the
// `.ent` record (docs/ZONE_FORMAT.md). Frames arrived in M28, skins in M28's
// per-instance appearance work.
//
// What remains simplified here: **no distance culling** (every resolved
// entity in the zone is submitted every frame, regardless of the
// renderRadius tile scan below), and model lighting is the M35 RGB-scale
// approximation rather than the engine's own fade-rasterizer + `engine
// +0x5c4` lookup table, which was never extracted -- so a large model
// spanning several cells (a roof, a tree) reads darker than the walls
// around it.
//
// World Z-scale investigation (this session, follow-up to the above):
// confirmed, by decompiling SurfaceFace_BuildAndProject (0x1005d784),
// that X/Y/Z genuinely share ONE raw-unit scale in the real engine --
// it feeds camera-relative X, Y, and height deltas into the exact same
// rotation-matrix weighted-sum-then->>8 formula with no separate height
// scale factor, which is only geometrically valid if all three share one
// unit. So the port's single kTileScale divisor applied uniformly to
// X/Y/Z (unchanged since M6) was already correct -- not a bug. The
// "implausibly tall room" read from M8's renders turned out to be real:
// azra's own .zcp data has a *median* floor-to-ceiling height of ~6800
// raw units (~27 tile-widths) across all 15,659 open cells, with many
// exact/near-exact multiples of a tile (15.00, 19.00, 22.00, 34.00
// tile-heights, plus 1/8-tile-quantized fractions) -- genuine,
// intentional level data, not degenerate placeholder cells. A "floor +
// nearby wall, ceiling out of frame" render is what a normal eye-level
// view of a room that tall actually looks like; it isn't a rendering
// defect. Full writeup: docs/RENDERER_3D.md's "World X/Y/Z share one
// uniform fixed-point scale" open-follow-up entry.
//
// What *did* get fixed as a result: the player eye-height offset above
// the floor (render3d/camera.h's kEyeHeightOffset) was a bare guess of
// 128 raw units -- implausibly small once real room heights are in the
// thousands. Recalibrated to 800 using two independent real model-height
// measurements from M8's entity data (a door's local-space height span
// is ~1036 raw units, a barrel's ~373 -- both consistent with a person
// roughly 800-900 raw units tall). The real engine's own equivalent
// field (docs/ZONE_FORMAT.md: `player+0x224`, set once in
// `GameEngine_InitLevel`, 0x10024dec) wasn't recovered -- it reads a
// per-zone/per-something constant this pass didn't trace to its source.
//
// M9 -- lighting. world/zone.cpp's Zone::BakeLighting() reproduces
// Bullseye_BakeLighting/Bullseye_PropagateLight (docs/ZONE_FORMAT.md): a
// 2D ray-cast light-propagation-with-wall-bounce from every light-source
// cell, plus each cell's .zcp lightDelta, baked once at zone load exactly
// like the real engine (not per-frame). Applied here as a **flat per-face**
// value (still a simplification vs. the real per-vertex blend across
// tiles) driving the *actual* mechanism this session corrected: each
// tile's baked light level directly selects one of `.zlu`'s 64 brightness
// rungs (zone.h's PaletteColor() comment has the full writeup) -- not a
// post-hoc RGB multiply on an already-resolved color, which is what an
// earlier pass here did and which produced near-black/banded walls once
// a real screenshot comparison caught it (a texture-index-keyed guess at
// which `.zlu` bytes to read picked the *darkest* rung for several real
// wall textures, regardless of the tile's actual light level). Entity
// models (M8) are still **not** lit by any of this -- unconditionally
// full-bright, matching M8's own scope. The ray-cast itself is also an
// approximation of the original's exact integer stepping (see zone.cpp's
// PropagateLight comment); LightLevelToBrightness()'s [0,1] float and its
// small ambient floor still exist for other callers (test/debug output)
// but the tile-grid renderer no longer goes through it -- clamping the
// raw baked value into `.zlu`'s real [4,63] rung range (RENDERER_3D.md's
// documented per-vertex scalar clamp) already keeps fully-unlit geometry
// visible without a separate stylized floor.
//
// M11 -- second wall band + the .zsk mesh. Two pieces:
//
// 1. The wall "upper band" (docs/ZONE_FORMAT.md: each wall direction can
//    fire up to two stacked draws, a floor-anchored "lower band" and a
//    ceiling-anchored "upper band", when a neighboring open tile's floor
//    or ceiling height differs from this tile's own -- a stepped ledge
//    or lintel). zone_renderer.cpp's CollectFaces() now compares each
//    open tile's edge-corner heights against its open neighbors' mirrored
//    edge (using this renderer's own corner-index convention, since the
//    real per-corner NE/SE/SW/NW mapping was never independently
//    confirmed -- see the "SIMPLIFICATION" comment there) and draws a
//    kick-wall segment (this tile's own `*_lo` index) up to the
//    neighbor's floor and/or a lintel segment (`*_hi`) down from this
//    tile's ceiling to the neighbor's ceiling, only when that neighbor's
//    edge height actually differs -- an ordinary flat corridor draws
//    nothing extra. Tiles whose neighbor is a genuine wall/out-of-bounds
//    are unchanged (single full-span wall, as before).
//
// 2. The `<zone>.zsk` mesh, drawn via the same `SubmitModel()` helper M8's
//    entity loop was refactored to share. **M11 read this as the zone's own
//    baked room geometry and M70 corrected it: it is the zone's skybox**
//    (see the M70 block at the bottom of this comment, and
//    docs/ZONE_FORMAT.md). Everything M11 established about the *format*
//    stands -- it is an ordinary `MODEL_FORMAT.md` resource, `H5==H2*3`
//    invariant and all; only what the mesh depicts, and therefore where it
//    is drawn, changed.
//
// M66 -- the crash this file carried since M56, and one behind it. Two
// corrections, both in zone_renderer.cpp with the full reasoning:
//
//  * The "no near-plane clipping" line at the top of this comment has been
//    stale since M30/M35 -- there is a clipper, and its documented output
//    bound (`count + 1`) was wrong for the quads this pipeline feeds it.
//    Floor/ceiling quads are bilinear patches (four independent corner
//    heights, non-planar for 33,363 of the 248,001 open tiles across the
//    21 zones) and M28's corner nudge can cost the projected ring its
//    convexity, so a quad could clip to six vertices into room for five
//    and smash this function's own stack frame. Quads are now split into
//    their two triangles *before* clipping, which restores the bound
//    exactly and clips the geometry that actually gets rasterized.
//
//  * A model whose skin has no area is skipped rather than clamped
//    against an inverted range. Nine of the 21 zones load a `.zsk`
//    declaring `height = 0`, which aborted a Debug build on the first frame
//    of each of them. (M70 answers *why* those nine say that, and stops
//    them reaching this guard: see ParseSkyboxResource. The guard stays --
//    it is about the rasterizer's own precondition, not about `.zsk`.)
//
// M70 -- `.zsk` is the zone's **skybox**, not its room geometry.
//
// The evidence, in the order it settles the question:
//
//  * **The engine says so.** The zone loader's debug markers around this
//    file's `WholeFile_Load` read `"InitLevel Pre skybox load"` /
//    `"InitLevel Post skybox load"`, and the object it stores the resource
//    on (`engine+0x62c`, whose `+0x54` is the model pointer) is created by
//    a line whose marker is `"Bullseye constructer Post newing Skybox"`.
//
//  * **The data says so.** Twelve of the 21 zones' skins are a fisheye sky
//    -- azra's is a night sky with two moons, drgnfld/ghstpass/snowline/
//    stouttp share a blue day sky, glaciercrawl a grey blizzard one -- and
//    the mesh is a closed 30-vertex dome (four shrinking rings around a
//    single apex) whose apex vertex maps to texel (127,129), the exact
//    centre of the 256x256 skin. The apex is the zenith.
//
//  * **The draw order says so.** In `Render3DScene` this mesh is not one
//    more thing drawn into the scene: it is the *alternative to clearing
//    the frame*. `if (!engine+0xbe0e || !skybox->model) { fill all
//    176*208 words with bgColour | 0x7fff0000 } else {
//    RoomGeometry_TransformAndSort(); }`, before any wall or actor.
//
//  * **The rasterizer says so.** `RoomFace_RasterizeTextured` writes
//    `texel | 0x7fff0000` -- the same far-depth word that flat fill writes
//    -- with no depth test, no depth compare, no lighting term and no
//    chroma-key cutout. It paints background.
//
// So this port draws it first, anchored to the camera (rotating with the
// view, never translating with it), unlit, and without touching the depth
// buffer, so every wall and actor drawn afterwards is in front of it. The
// two placement constants come from the decompiled transform: a fixed
// `+270` raw units along the model's up axis (the `(0, 270, 0)` in
// `BuildRotationMatrix3x4`) and a `0x200`/8.8 = **2x** scale, which the
// zone loader writes to `skybox+0x5e` on every load -- answering the one
// open question docs/RENDERER_3D.md left about that field.
//
// M11's "no per-instance world offset" conclusion was right about the
// original having no such field and wrong about what follows from it: with
// no world position, the mesh does not sit *anywhere* in the zone. It sits
// on the camera.

#include <array>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "graphics/backbuffer.h"
#include "render3d/camera.h"
#include "render3d/gpu_frame.h"
#include "world/model_archive.h"
#include "world/zone.h"

namespace sk {

// A real .ent placement (world/zone.h's Zone::EntPlacement) already
// resolved to a models.idx archive index via entities.txt
// (world/entity_types.h) -- the renderer only needs the resolved index,
// not the typeId or category.
struct PlacedEntity {
    float x = 0, y = 0, z = 0;  // world units, same convention as Camera
    int modelArchiveIndex = -1;
    // M15: local rotation around the vertical axis, radians -- only ever
    // non-zero for a live DoorExecutable instance replaying its script's
    // real AddRotationTurn() calls (main.cpp, door_executable.h). Every
    // other placed entity keeps 0, matching this file's existing "no
    // orientation" scope note above (still true for everything but doors).
    float yaw = 0.0f;
    // M71: the placement's other two orientation channels, radians, in the
    // engine's own raw sense (no port-space conversion -- they are fed
    // straight into the transcribed `BuildRotationMatrix3x4`, see
    // zone_renderer.cpp). `rotA` is the object's `+0xa8` channel
    // (`.ent`'s `rotOrScale[2]`), `rotB` its `+0xb2` (`rotOrScale[0]`).
    // Zero for 97% of shipped placements and for everything this port
    // creates at runtime, which is why yaw-only survived this long.
    float rotA = 0.0f;
    float rotB = 0.0f;
    // Real per-instance appearance, from a monster script's own
    // SetSkin()/SetScale() (simkin_bindings/monster_executable.h) -- both
    // were soft-failed and unused before, so every creature drew as skin 0
    // at 1:1. Defaults keep every other placement (props, doors, pickups,
    // the skybox) rendering exactly as before.
    int skinIndex = 0;
    float scale = 1.0f;
    // M28: which of the model's animation frames to draw. 0 (the resting
    // pose) for every static prop, and what M8-M27 drew for everything --
    // live creatures now advance it through their current clip, see
    // world/model_archive.h's AnimationClip and main.cpp's AI loop.
    int frameIndex = 0;
    // M85: which actor this geometry belongs to, for the object-ID buffer
    // the melee target search reads. `Actor3D_TransformAndSubmitModel`'s
    // third parameter, which `FUN_10064ffc` fills from `actor+0x2d4` -- a
    // byte the engine hands out per live actor and registers in
    // `engine+0x14620[id]` -- and which every stencil-family rasterizer
    // stamps into `engine+0x5b8` at each pixel it actually draws. 0 is the
    // engine's own "nothing here" (FUN_1001afb0 returns null for it), so
    // props, doors, pickups and arrows keep the default and stay
    // unpickable, exactly as `FUN_10064ffc`'s non-actor arm leaves them.
    int objectId = 0;
    // M86: which row of the hit-flash ramp to redraw this model out of,
    // or -1 for the ordinary textured draw. `Actor3D_TransformAndSubmit
    // Model`'s last parameter (`actor+0x152`), the one whose != -1 case is
    // the whole reason Poly3D_RasterizeTextured_v8 exists. See
    // HitFlashRamps above.
    int flashLevel = -1;
    // M119: which thing in the world this is, stable from one tick to the
    // next -- how a Frame Rate above the original pairs this tick's entry
    // with the last tick's to draw it in between (engine/frame_interpolation.h).
    // 0 means "never moves" (a static prop) and is drawn where it stands.
    uint64_t interpKey = 0;
    bool bypassGroundRange = false;  // In-flight models, such as arrows.
    bool isDoor = false;
    bool doorClosed = false;
};

// ---- M79: the sprite billboard, `FUN_1008b25c` + `FUN_1004f91c` ----
//
// The second thing this pipeline draws that is not a mesh. The engine's
// animated-sprite entity class -- spell projectiles
// (simkin_bindings/spell_projectile.h) and scripted effects
// (simkin_bindings/effect_entity.h) are both instances of it -- has its own
// draw that submits a `global.spr` slot as a screen-aligned quad rather
// than any geometry, and this port carried the state for both since M48 and
// M63 while drawing neither. "The fireball that comes out" is that gap.
//
// `FUN_1008b25c` builds the quad in **camera space** and hands it to
// `FUN_1004f91c`:
//
//     halfW = ((i16)(sizeX * spriteW) * spriteW) >> 8      // both twice
//     halfH = ((i16)(sizeY * spriteH) * spriteH) >> 8
//     draw(x0 = cx - halfW, y0 = cy + 2*halfH,
//          x1 = cx + halfW, y1 = cy, depth = cz, ...)
//
// -- so a billboard is **bottom-anchored** at the entity's own Z and
// symmetric about it horizontally. `FUN_1004f91c` then projects the two
// corners with exactly the projection camera.h already recovered
// (`0x5800 + x*0x5800/z`, `0x6800 - y*0x6800/z`, with `engine+0x608`'s
// aspect prescale making both focal lengths 104) and culls at `depth < 5`.
//
// **The blend, and an M63 correction.** `FUN_1004f218`'s last two arguments
// are the entity's `+0x58` and `+0x138`, and Ghidra mis-typed
// `FUN_1004f91c`'s parameter list by one, which is how M63 came to read
// `+0x138` as a *size* scale. It is not: `+0x58` selects the blit mode (0 =
// straight copy, 1 = blend) and `+0x138` is the **blend level**, quantised
// by `(level + 0x1f) >> 6` into 0 = draw nothing, 1 = 25% source, 2 = 50%,
// 3 = 75%, 4 = fully opaque. So a scripted effect's "scale ramp" from
// `scaleStart` to `scaleEnd` is a **fade**, and the engine's blood spurt
// ramping `0x100 -> 0x40` fades from solid to a quarter rather than
// shrinking. A spell projectile passes `+0x58 = 0`, so a fireball is drawn
// opaque and its `0x80` never matters.
struct SpriteBillboard {
    float x = 0, y = 0, z = 0;      // world units; the quad's bottom centre
    const Sprite* sprite = nullptr;  // a decoded global.spr slot
    // `FUN_1008b25c`'s two half-extents, in world units. Computed by the
    // owning entity (simkin_bindings/effect_entity.h's EffectHalfWidth /
    // EffectHalfHeight) because the doubled sprite-dimension multiply is
    // part of that class, not of the renderer.
    int halfWidth = 0, halfHeight = 0;
    int blendMode = 0;    // entity+0x58
    int blendLevel = 0x100;  // entity+0x138
    uint64_t interpKey = 0;  // M119, as PlacedEntity::interpKey
};

// `FUN_1004f91c`'s own `if ((int)depth < 5) return;`, in raw world units.
constexpr float kBillboardNearDepth = 5.0f;

// M35: a model's own forward axis is its **local +Z**, and this is the
// offset that reconciles that with `PlacedEntity::yaw`, which (like every
// other heading in this port) measures from world +X.
//
// Decompiled, not guessed. `BuildRotationMatrix3x4` (FUN_10073a70) builds
// the actor transform from three Euler angles; setting the other two to
// zero and keeping only the third leaves
//
//     row0 = [ cos, 0, sin ]      out0 = screen right
//     row1 = [   0, 1,   0 ]      out1 = screen up
//     row2 = [-sin, 0, cos ]      out2 = camera depth
//
// and `Actor3D_TransformAndSubmitModel`'s own vertex loop (FUN_10056eb0)
// applies those rows to the vertex's three int16s in file order. So the
// heading angle rotates file components 1 and 3 about component 2 --
// component 2 is up (which this port already had right), and at heading 0
// component 3 maps straight to camera *depth*: the model faces directly
// away from a camera looking the same way, i.e. **forward is local +Z**.
//
// Independently corroborated by the shipped geometry: measuring frame 0's
// bounding box, every quadruped is longest along Z (Azra_Rat 311x422x1182,
// Alpha_Wolf 238x481x893 -- the body runs along Z), every humanoid is
// *narrowest* along Z (Bandit_Thug 218x668x120 -- shoulders across X,
// depth in Z), and door.s is a slab whose thin axis is Z (519x1036x30 --
// its normal, which is exactly a door's facing).
//
// This port was rotating local +X to the heading instead, so every
// creature was drawn a quarter-turn off: they turned to track the player
// but always presented their flank.
//
// **Sign corrected in M36, from observation.** The derivation above fixes
// the axis but not which way along it a model faces, and the first
// attempt (-pi/2, reading component 3 as pointing *away* from the camera
// at heading zero) turned the reported flank into a reported back -- half
// a turn out, which is the signature of exactly this sign. Models are
// authored facing the viewer, so forward is local **-Z**: at heading zero
// component 3 grows *toward* the camera. Everything else stands.
constexpr float kModelForwardYawOffset = 1.57079632679f;  // +pi/2

// M70 -- the skybox's placement, all three values read straight out of
// `RoomGeometry_TransformAndSort` (0x10057890) and the zone loader.
//
// The engine's transform is
//
//     view = R_camera * (R_skybox * (vertex * scale) + (0, 270, 0))
//
// with **no camera position term anywhere**: the mesh turns with the view
// and never translates with it, which is the whole of what makes it a
// skybox rather than a piece of the world.
//
// * `kSkyboxUpOffset` is that literal `(0, 270, 0)` (`0x10e`), applied
//   along the model's own up axis -- local +Y, which the shipped mesh
//   confirms is the zenith: its apex vertex is the one that maps to the
//   centre of the sky texture.
// * `kSkyboxScale` is `skybox+0x5e`, which the zone loader sets to `0x200`
//   -- 2.0 in the field's 8.8 units -- immediately after every successful
//   `.zsk` load. This resolves docs/RENDERER_3D.md's open question about
//   whether that scale byte is ever non-identity: it is never anything
//   *but* 2x.
// * `kSkyboxYaw` is the fixed `-0x4000` (a quarter turn) that the same
//   function subtracts from the skybox object's own yaw -- which the
//   loader zeroes, along with its pitch and roll, on every load. This is
//   the one constant here with a purely cosmetic effect (it spins the sky
//   about the vertical axis, moving azra's moons to a different compass
//   bearing) and the one that can't be checked against a device screenshot,
//   so it is transcribed from the code rather than tuned.
// M71 -- the constant every placed model is drawn *below* its stored Z.
//
// `Actor3D_TransformAndSubmitModel` (0x10056eb0) hands its rotation builder
// the vertical translation
//
//     (actor->z /* +0xa4 */ - player->eyeZ /* +0x224 */) + -0x40
//
// for every actor that is not the player themselves (the player's own body
// model takes `+0x30` instead, on the other arm of the same `if`). So a
// placement's `.ent` Z is not where the model's origin lands: the engine
// sinks it 64 raw units -- a quarter of a tile, and at this game's scale
// (a door model is 1036 units tall, so ~2 mm/unit) about 13 cm.
//
// That is exactly the reported symptom this milestone started from: tables
// and chests floating a few inches clear of the floor. The level data puts
// most floor props' lowest vertex at or just above the tile's floor height
// -- `!table`'s single most common placement is `z == floorHeight` to the
// unit -- and the original then pushes them 64 units *into* the ground, so
// legs and bases disappear into the floor instead of hovering over it.
constexpr float kEntityDrawZOffset = -64.0f;

constexpr float kSkyboxUpOffset = 270.0f;
constexpr float kSkyboxScale = 2.0f;
constexpr float kSkyboxYaw = -1.57079632679f;  // -pi/2, i.e. -0x4000

// The flat background the frame starts as -- `Render3DScene`'s
// `engine+0x630`, the colour it fills all 176*208 scene words with when
// there is no skybox to draw. M130: traced -- the field has exactly one
// store in the image, the engine constructor's `*(engine + 0x630) = 0`
// (0x10009... `FUN_1001a848`'s caller), so the fill is black. (The other
// `+0x630` in the decompile is the player's quest-solved array.) Named so
// a test can ask "is this pixel still bare background?" without
// hardcoding it twice.
constexpr uint16_t kBackgroundFill = PackRGB565(0, 0, 0);


// ---- M86: the hit flash, `engine+0x5060` ----
//
// A damaged creature turns red for a third of a second. The port had
// nothing at all here; the engine has a whole rasterizer for it.
//
// `Actor3D_TransformAndSubmitModel`'s last parameter is normally -1, and
// `Poly3D_ClipAndDispatch` routes -1 to the ordinary stencil rasterizers.
// When it is *not* -1 the poly goes to `Poly3D_RasterizeTextured_v8`
// instead, whose inner loop replaces the texel with a palette read:
//
//     texel = *(u16 *)texAddr;
//     if (texel != 0xf0f) {
//         i = (flash << 5) | ((texel & 0xf00) >> 7);      // byte index
//         *dst = *(u16 *)(engine + 0x5060 + i) | ...;
//     }
//
// -- i.e. **the creature is redrawn out of a 16-entry ramp, keyed on its
// own red nibble** (`(texel & 0xf00) >> 8` once the byte index is folded
// back to a halfword one), with no light term and no fog. So a flashing
// creature is a flat silhouette in one colour family that still keeps its
// own light/dark shape, which is why it reads as a flash rather than as a
// solid blob.
//
// `FUN_1000f4b4` fills fourteen of those ramps at boot through
// `FUN_1000f304(engine, row, r0, g0, b0, r1, g1, b1)`, which walks
// 16 steps of `(end - start)/16` and packs each as
// `g & 0xfff0 | (r >> 4) << 8 | (b >> 4)` -- RGB444, R in bits 11..8,
// G in 7..4, B in 3..0, the same layout ExpandRGB444 already reads.
// Rows 0..6 are **red** and rows 7..13 **green**, each row a dark-to-full
// ramp with a progressively brighter floor.
struct HitFlashRamps {
    // [row][step] in RGB444. 14 rows, matching FUN_1000f4b4 exactly.
    uint16_t entry[14][16] = {};
    HitFlashRamps();
};
const HitFlashRamps& FlashRamps();

// One ramp entry already in the backbuffer's RGB565, for the callers
// outside this file -- the HUD's own flashed frame (M86) blits through a
// ramp row and has no business converting colour formats itself.
uint16_t FlashRamp565(int row, int step);

// `FUN_10067c3c(entity, period, min, max)` arms one. It writes the ramp
// row bounds to `+0x150`/`+0x151`, seeds the current row at `min`, sets
// the direction `+0x154` to +1, reloads the step timer `+0x15e` from the
// period `+0x15c`, and sets the total `+0x158` to `(max - min) * period
// * 2` -- one full sweep up and back. `FUN_10064f08`, called from the
// draw path, then ticks it: both timers count down by the engine's own
// per-frame delta, the row steps by the direction each time the step
// timer expires, and the row reverses at each end (halving the period on
// the way back through the minimum, so a long flash accelerates).
//
// Both shipped call sites are creature-side:
//
//   * `FUN_10081844(creature, damage, ...)` -- the creature's own take-
//     damage handler, right before it applies the damage -- arms
//     `(8, 0, 5)`, the red rows.
//   * the AI tick `FUN_10082224` arms `(8, 7, 0xc)`, the green rows,
//     while the creature carries a negative timed stat modifier or is
//     burning (`+0x308`).
//
// At this port's frame delta (kAiFrameDeltaUnits, 10 units of 1/256 s)
// a period of 8 steps the row exactly once per tick, so the damage flash
// is 80 units == 8 ticks == **0.31 s**: 0,1,2,3,4,5 then back down.
struct HitFlash {
    int row = -1;      // `+0x152`, and the renderer's flashLevel. -1 = off.
    int rowMin = 0;    // `+0x150`
    int rowMax = 0;    // `+0x151`
    int dir = 1;       // `+0x154`
    int period = 0;    // `+0x15c`
    int stepTimer = 0; // `+0x15e`
    int total = -1;    // `+0x158`, -1 == not running

    bool active() const { return total != -1 && row >= 0; }
    // FUN_10067c3c.
    void Arm(int periodUnits, int minRow, int maxRow);
    // FUN_10064f08, once per frame with the engine's per-frame delta.
    void Tick(int deltaUnits);
};

// The two shipped arming calls, named so a call site reads as what it is.
constexpr int kFlashPeriodUnits = 8;
constexpr int kFlashRedMin = 0, kFlashRedMax = 5;
constexpr int kFlashGreenMin = 7, kFlashGreenMax = 0xc;

// M123: the rasterizers' per-row span narrowing (zone_renderer.cpp's
// ClipRowToTriangle) is on unless a test switches it off to compare a frame
// drawn both ways. It never changes a pixel; that comparison is the proof.
void SetRasterSpanNarrowingForTest(bool enabled);

// A vertex in camera space, before the perspective divide -- the stage the
// real engine's Poly3D_ClipAgainstPlane operates on. Keeping this separate
// from ProjectedVertex lets the near plane actually *clip* a polygon
// (producing new vertices along the plane) instead of dropping it whole,
// which is what M6-M27 did and what left a hole in the floor/ceiling
// around the camera's own tile: those quads always have corners behind the
// eye, so they were culled entirely every frame.
struct ViewVertex {
    float right = 0, forward = 0, up = 0;
    float u = 0, v = 0;   // texel units, NOT yet divided by w
    float light = 0;
};

// One model instance's transformed vertex, kept between frames in
// ZoneRenderer::m_ModelPositions so the record stops allocating a fresh
// vector per entity every pass (that churn was most of `model body`'s
// xform phase). `filledFrame` replaces the old `ready` flag: the scratch
// outlives the frame now, so an entry is valid only for the frame serial
// that filled it. RenderGpu bumps ZoneRenderer::m_ModelFillSerial each
// pass and SubmitModel refills any entry whose serial does not match;
// zero is the never-filled value, and the serial starts at zero and is
// bumped before the first fill, so no live entry can carry it.
struct ModelViewPosition {
    ViewVertex view;
    uint64_t filledFrame = 0;
};

class ZoneRenderer {
public:
    // Tile radius (in tiles) around the camera to scan for faces to
    // draw -- a stand-in for the real TileGrid_RaycastVisibility.
    int renderRadius = 20;

    // M123: fog density in percent of the engine's (pc_settings.cfg's own
    // `fog` value, which the port's adaptive fog steps from there). 100 is
    // the original arithmetic exactly. Below 100 the view
    // also reaches further, so that the edge of the drawn world stays inside
    // the fog: see Render().
    int fogPercent = 100;

    // Draw the zone's skybox, or flat-fill the frame with a background
    // colour instead. This is the real `engine+0xbe0e`: the zone loader
    // sets it when `<zone>.zsk` loads and clears it when the load fails,
    // and `Render3DScene` picks between exactly these two arms on it.
    // Left on, like the original's, for every zone that has a `.zsk`;
    // m70_skybox_smoke turns it off to measure what the sky contributes.
    bool drawSkybox = true;

    // M119: the most horizontal bands a frame larger than 176x208 is split
    // into for the worker threads (see Render). 0 lets the machine decide;
    // 1 draws in one pass -- which m119_pc_settings_smoke uses to show the
    // bands change no pixel.
    int bandLimit = 0;

    // Diagnostic: split a *native* 176x208 frame the same way a larger one
    // is split -- recorded first, then replayed in bands -- so lastTimings()
    // reports `record` and `raster` separately instead of the single
    // interleaved number the one-pass native path can only report (see the
    // note on Timings below). Off by default: the one-pass path is the
    // shipped one and this adds a record/replay round trip to it. Armed by
    // an empty `splitrender` file in the Vita data root (main.cpp).
    bool splitRender = false;

    // Experimental Vita distance profile for Azra.
    bool cullDistantAzraModels = false;

    // Drop a placement whose bounding sphere projects to under 2 px of
    // the target: a speck that small cannot pay for the face loop over its
    // triangles, and the bands would reject most of the commands on replay
    // anyway. Armed on the Vita (main.cpp) unless the empty
    // `no-gxm-size-cull` file sits in the data root; off by default so the
    // Windows reference builds keep every placement the soft path draws.
    bool screenSizeCull = false;

    // Drop a model face that fits between every pixel centre of the target
    // before it enters the GPU frame: the rasterizer paints nothing for
    // such a face (the face loop's `tiny drop` reports the same faces --
    // it only runs its own edge walk while this is off, since the sink
    // scores them itself when it is on), yet its three vertices still cost
    // a slot in the staged pack and a slice of the GXM draw. Armed on the
    // Vita (main.cpp) unless the empty `no-gxm-subpixel-reject` file sits
    // in the data root; off by default so the Windows reference builds
    // record every face the smoke tests compare against the software frame.
    bool subpixelModelReject = false;

    // Walk the object probes (the five ids down the centre column the melee
    // search reads) on the worker pool: each chunk rasterizes its own five
    // probes and the merge replays the chunks in submission order, so the
    // five ids are bit-for-bit the one-thread walk's. Armed by default; the
    // empty `no-gxm-probe-parallel` file in the Vita data root (main.cpp)
    // keeps the one-thread walk for an A/B.
    bool parallelObjectProbes = true;

    // Experimental GXM scenery range, based on the frame's terrain extent.
    bool extendGpuTerrainRange = false;
    bool limitFoliageToTerrainRange = false;
    bool limitModelsToTerrainRange = false;
    bool useDirectionalTerrainRange = false;
    bool auditGpuTerrainRange = false;
    struct DistantGpuModel {
        size_t entityIndex = 0;
        uint32_t vertexCount = 0;
    };
    const std::vector<DistantGpuModel>& lastGpuDistantModels() const { return m_GpuDistantModels; }
    size_t lastGpuFoliageCulled() const { return m_GpuFoliageCulled; }
    size_t lastGpuGroundModelsCulled() const { return m_GpuGroundModelsCulled; }
    const std::vector<size_t>& lastGpuGroundModelsSkipped() const { return m_GpuGroundModelsSkipped; }
    float lastGpuTerrainRange() const { return m_GpuTerrainRange; }

    // Keep GPU chunk allocations between frames for benchmark comparisons.
    bool reuseGpuWorkerFrames = false;
    // Number of chunk vectors whose capacity grew during the latest GPU frame.
    void ReleaseGpuWorkerFrames() const;
    size_t lastGpuWorkerCapacityGrowths() const { return m_GpuWorkerCapacityGrowths; }
    size_t retainedGpuWorkerBytes() const { return m_RetainedGpuWorkerBytes; }
    // Reuse temporary visibility storage while rerunning the same visibility and face traversal.
    bool reuseVisibilityScratch = false;
    size_t lastVisibilityCapacityGrowths() const { return m_VisibilityCapacityGrowths; }
    size_t retainedVisibilityBytes() const { return m_RetainedVisibilityBytes; }

    // M126: where the last Render() spent its time, in milliseconds. `record`
    // is everything up to the rasterizer: the visibility raycast, the face
    // build, and transforming, clipping and projecting every triangle.
    // `raster` is the pixel work. At the native size the two are
    // interleaved in one pass, and the whole frame is reported as `record`.
    //
    // `phases` splits the GPU frame's *chunks* -- the parallel middle of
    // `record` -- by what the work is, as CPU time summed over the chunks
    // (so they add up to roughly `chunks * average thread count`, not to the
    // `chunks` wall the record split reports). The finer split (probe, face
    // xform, face tri, model prep) existed to decide what a vertex-shader
    // transform could remove; it cost a clock read per face and per model
    // -- about 5,000 reads, near a tenth of the summed chunk time -- so it
    // is gone now that the decision is made. What is left is the term the
    // spike attacks (`modelBody`), everything a chunk spends on anything
    // else (`rest`: the face loop, the culls, chunk setup, sky,
    // billboards), and `jobWall`, the sum of the chunks' own durations --
    // the check that the phases did not swallow a phase somewhere.
    struct RecordPhases {
        double modelBody = 0.0;  // model: faces -- transform, clip, emit
        double modelXform = 0.0;  // model: placement matrix + view/proj only
        double rest = 0.0;       // everything else in the chunk
        double jobWall = 0.0;    // the chunks' durations, summed
        int sizeCulled = 0;      // placements screenSizeCull dropped
        int bodyRuns = 0;        // placements whose face loop ran
        int facesWalked = 0;     // model faces the loop looked at
        // Diagnostics for the emit path, counted but never dropped: the
        // screen-area sign split (a backface cull's yield and whether the
        // windings agree at all) and the faces no pixel center falls in
        // (a sub-pixel reject's yield).
        int areaPos = 0;
        int areaNeg = 0;
        int tinyWouldDrop = 0;
        // Faces the GPU sink actually dropped for it (subpixelModelReject);
        // zero with the flag off, and otherwise meant to land on
        // `tinyWouldDrop` -- the two run the same edge walk.
        int subpixelDropped = 0;
        // Which path the model face loop took, counted but never dropped.
        // `BeginModelProjection` refuses a model whose faces do not outnumber
        // its vertices, and every face of such a model then runs ClipNear and
        // projects three corners itself instead of reusing the cache --
        // `noCacheFaces` is that share of `facesWalked`, `clipFaces` the
        // faces that reached ClipNear on any model, and `fills` the lazy
        // per-vertex transforms the loop performed.
        int noCacheModels = 0;
        int noCacheFaces = 0;
        int clipFaces = 0;
        int fills = 0;
        // A 1-in-31 sample of the model face loop's three segments, scaled
        // back up to per-frame milliseconds: `probeHead` is the loop head
        // (index guard, cache fill, fetch and UV -- or ClipNear and the
        // projection of a clipped face), `probeCount` the diagnostic
        // countEmit, `probeEmit` the sink's ModelTriangle. Four clock reads
        // per sampled face, so the sample stays a percent of the loop it
        // measures; `probeSamples` is the sample size it ran over.
        double probeHead = 0.0;
        double probeCount = 0.0;
        double probeEmit = 0.0;
        int probeSamples = 0;
    };
    struct Timings {
        double recordMs = 0.0;
        double rasterMs = 0.0;
        // M141: `recordMs`' serial head -- the visibility raycast, the ring
        // expansion around the camera and CollectFaces, every one of which
        // runs before the pool is handed the transform/clip/project chunks.
        // `recordMs - serialMs` is the half the threads actually split, and
        // only a banded frame sets it at all.
        double serialMs = 0.0;
        // The card frame's own serial tail: after the pool has recorded every
        // chunk, their vertices and batches are stitched into one frame in
        // chunk order, which is one thread's memcpy, and the empty chunks are
        // then walked again to keep their storage. Together with `serialMs`
        // it splits `recordMs` into head (raycast, ring, CollectFaces),
        // middle (the pool's transform/clip/project chunks) and tail (the
        // stitch), so a slow record says which of the three it was.
        double mergeMs = 0.0;
        // M141: the frame's triangle load -- the faces and entities the
        // passes walked, and the primitives the chunks recorded for the bands
        // to replay. `commandCount` is 0 on a one-pass frame, which records
        // nothing and rasterizes straight through.
        int faceCount = 0;
        int entityCount = 0;
        int commandCount = 0;
        RecordPhases phases;
    };
    Timings lastTimings() const { return m_Timings; }

    // The price of one read of the renderer's clock, in microseconds
    // (zone_renderer.cpp's RenderClock). The report prints it next to the
    // face-loop probe: a clock costing microseconds would sit inside the
    // very windows it measures.
    double sampleClockReadUs() const;

    // M130: the two terms of `SurfaceFace_BuildAndProject`'s per-vertex
    // light that M89 traced and left out. Both are added before the
    // [0x400, 0x3f00] clamp, to a vertex by the tile it belongs to:
    //
    //   * the player's glow -- `player+0x228`, a byte the weapon-fire
    //     function (`FUN_10002a38`) sets the first time the player attacks
    //     with an item in hand and nothing clears: `(3 - d) * 0x400` for a
    //     tile within three of the player's, `d` the larger axis distance;
    //   * each entity linked into the tile whose template id is 3
    //     (`!lantern`), 0x47 (`!torch01`) or 0x1787 adds `2 + (rand & 3) *
    //     0x100`, a flicker.
    //
    // An entity with `+0x86` bit 4 pins the vertex to 0x3f00; `fullTiles`
    // carries those. M131 traced the bit's three writers: the cast's own
    // projectile (0x10047044's spawn -- **a spell in flight lights the
    // tile it is over**), an effect created with the engine-side "lit"
    // argument (only a multiplayer mirror packet ever passes it), and the
    // actor tick copying `+0x1b0`, which only the weapon-fire function
    // sets and only the player runs -- and the tick skips the player. So
    // in a single-player game it is the spell projectile and nothing else.
    //
    // `blind` is `stats+0x44 & 4` on the player -- the Blind status. The
    // base term becomes `(cellLight - depth / 2) >> 2`: the world at a
    // quarter of its light, before the glow and the emitters are added.
    // The game fills this in
    // once a tick; `seed` stands in for the engine's random stream so the
    // software and Direct3D frames of one tick flicker alike.
    struct SceneLights {
        bool playerGlow = false;
        int playerTileX = 0, playerTileY = 0;
        std::vector<std::pair<int, int>> emitterTiles;  // one entry per emitter
        std::vector<std::pair<int, int>> fullTiles;
        bool blind = false;
        uint32_t seed = 0;
    };
    SceneLights lights;
    // The light a vertex of tile (tx, ty) gains from the above; `pinned`
    // is set when it is forced to full. `salt` tells vertices apart.
    int SceneLightBonus(int tx, int ty, uint32_t salt, bool* pinned) const;

    // `entities`/`models` are optional (default: none drawn) so M6/M7
    // call sites and smoke tests that only care about tile-grid geometry
    // don't need to change. `models` is non-const because Model parsing
    // is lazy/cached (world/model_archive.h).
    void Render(Backbuffer& backbuffer, const Zone& zone, const Camera& camera,
                const std::vector<PlacedEntity>& entities = {}, ModelArchive* models = nullptr,
                const std::vector<SpriteBillboard>& billboards = {}) const;

    // One GPU render and its matching probe pass share this preparation.
    // The zone, camera, entities, archive and lighting must match.
    class FramePreparation {
    public:
        FramePreparation();
        ~FramePreparation();

    private:
        friend class ZoneRenderer;
        struct Data;
        std::unique_ptr<Data> data_;
    };

    // M129: the same frame as a triangle list for a graphics card to draw
    // (render3d/gpu_frame.h), projected for a `width` x `height` target of
    // any size -- not only whole multiples of 176x208. Leaves the object-ID
    // buffer alone: that still describes the last frame Render() drew.
    void RenderGpu(GpuFrame& frame, int width, int height, const Zone& zone, const Camera& camera,
                   const std::vector<PlacedEntity>& entities = {}, ModelArchive* models = nullptr,
                   const std::vector<SpriteBillboard>& billboards = {},
                   FramePreparation* preparation = nullptr,
                   bool cacheModelProjection = false) const;

    // M85: `engine+0x5b8` -- the second 176x208 buffer the stencil-family
    // rasterizers stamp an actor id into for every pixel they draw, which
    // is how the real melee attack picks its target (see main.cpp's
    // pickMeleeTarget). Cleared to 0 at the top of every Render, so it
    // always describes the frame just drawn. `mutable` only so Render can
    // stay const for the dozen smoke tests that hold the renderer by
    // value; nothing outside Render writes it.
    //
    // M119: (x, y) is always a *native* screen point -- the engine's five
    // melee probes are fixed 176x208 coordinates -- whatever size the frame
    // was drawn at. At a higher Resolution the buffer is a whole multiple
    // of 176x208 and the probe reads the centre of the block that native
    // pixel became; at the native size that is the pixel itself.
    void RenderObjectProbes(int width, const Zone& zone, const Camera& camera,
                            const std::vector<PlacedEntity>& entities, ModelArchive* models,
                            double* traversalMs = nullptr, bool cullProbeModels = true,
                            const FramePreparation* preparation = nullptr) const;

    uint8_t ObjectIdAt(int x, int y) const {
        if (m_ObjectProbesValid) {
            if (x != kProbeX || y < kProbeFirstY || y > kProbeLastY ||
                (y - kProbeFirstY) % kProbeYStep != 0) return 0;
            return m_ProbeObjectIds[(y - kProbeFirstY) / kProbeYStep];
        }
        if (x < 0 || y < 0 || x >= Backbuffer::kWidth || y >= Backbuffer::kHeight) return 0;
        // M120: and at a wider Aspect Ratio the device's 176 columns are
        // the middle of the target, so the probe is offset into them.
        const int scale = m_IdHeight / Backbuffer::kHeight;
        const int column = (m_IdWidth / (scale < 1 ? 1 : scale) - Backbuffer::kWidth) / 2;
        x += column;
        if (scale <= 1) return m_ObjectIds[static_cast<size_t>(y) * m_IdWidth + x];
        const int hx = x * scale + scale / 2;
        const int hy = y * scale + scale / 2;
        return m_ObjectIds[static_cast<size_t>(hy) * m_IdWidth + hx];
    }

private:
    static constexpr int kProbeX = 88;
    static constexpr int kProbeFirstY = 104;
    static constexpr int kProbeYStep = 20;
    static constexpr int kProbeCount = 5;
    static constexpr int kProbeLastY = kProbeFirstY + (kProbeCount - 1) * kProbeYStep;

    void RenderInternal(Backbuffer* backbuffer, GpuFrame* gpuFrame, int targetWidth,
                        int targetHeight, const Zone& zone, const Camera& camera,
                        const std::vector<PlacedEntity>& entities, ModelArchive* models,
                        const std::vector<SpriteBillboard>& billboards,
                        bool objectProbes = false, double* probeTraversalMs = nullptr,
                        bool cullProbeModels = false,
                        FramePreparation::Data* record = nullptr,
                        const FramePreparation::Data* reuse = nullptr,
                        bool cacheGpuModelProjection = false) const;

    mutable bool m_ObjectProbesValid = false;
    mutable uint8_t m_ProbeObjectIds[kProbeCount] = {};

    mutable std::vector<uint8_t> m_ObjectIds =
        std::vector<uint8_t>(static_cast<size_t>(Backbuffer::kWidth) * Backbuffer::kHeight, 0);
    mutable int m_IdWidth = Backbuffer::kWidth;
    mutable int m_IdHeight = Backbuffer::kHeight;  // M120
    // M119: kept between frames rather than reallocated every Render --
    // 5MB a frame at 6x is worth not churning at 144 frames a second.
    mutable std::vector<float> m_DepthBuffer;
    mutable Timings m_Timings;  // M126
    // Count hints only. Sinks and their asset references still die per frame.
    mutable size_t m_ReserveFaceChunks = 0;
    mutable std::vector<std::array<size_t, 4>> m_RecordingCounts;
    // The per-entity view-position scratch (ModelViewPosition) persists
    // across frames; each entry names the serial that filled it. RenderGpu
    // sizes it when it records with a preparation, and both the record and
    // the probe pass reach it through the pointers SubmitModel already
    // takes -- the probe reads what the record filled for the same serial.
    mutable std::vector<std::vector<ModelViewPosition>> m_ModelPositions;
    mutable std::unordered_map<int, float> m_VisibilityModelRadii;
    mutable const ModelArchive* m_VisibilityModelArchive = nullptr;
    mutable unsigned long long m_VisibilityModelZoneSerial = 0;
    mutable uint64_t m_ModelFillSerial = 0;
    mutable std::vector<GpuFrame> m_GpuWorkerFrames;
    mutable const Zone* m_GpuWorkerZone = nullptr;
    mutable unsigned long long m_GpuWorkerZoneSerial = 0;
    mutable size_t m_GpuWorkerCapacityGrowths = 0;
    mutable std::vector<DistantGpuModel> m_GpuDistantModels;
    mutable size_t m_GpuFoliageCulled = 0;
    mutable float m_GpuTerrainRange = 0.0f;
    mutable size_t m_GpuGroundModelsCulled = 0;
    mutable std::vector<size_t> m_GpuGroundModelsSkipped;
    mutable size_t m_RetainedGpuWorkerBytes = 0;
    mutable const Zone* m_VisibilityZone = nullptr;
    mutable unsigned long long m_VisibilityZoneSerial = 0;
    mutable Zone::VisibilityScratch m_RaycastScratch;
    mutable std::vector<std::pair<int, int>> m_VisibleTiles;
    mutable std::vector<uint8_t> m_VisibilityRing;
    mutable size_t m_VisibilityCapacityGrowths = 0;
    mutable size_t m_RetainedVisibilityBytes = 0;
};

}  // namespace sk
