# Shadowkey render autotest

Build with CMake and a host C++17 compiler. From the repository root in WSL:

```sh
cmake -S port/tools/render-autotest -B /tmp/sk-autotest -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/sk-autotest -j 6
/tmp/sk-autotest/shadowkey_render_autotest ../Data/shadowkey/game port/tools/render-autotest/all-levels.tsv
/tmp/sk-autotest/shadowkey_render_autotest ../Data/shadowkey/game /tmp/ghstpass.tsv GhstPass
```

The test discovers map names from the root's `.zmp` files. An optional exact zone name selects one map. The route visits the authored spawn, an open tile nearest each named region's center, and one open tile per occupied 16×16 tile block. It deduplicates tiles and records eight headings per anchor, 45 degrees apart. This follows the Max Payne 2 room autotest's approach of collecting comparable samples at reproducible viewpoints. Shadowkey uses sampled camera positions across the map rather than scripted player movement between viewpoints.

The TSV starts with a `#HEADER` schema for each row type. Each map reports its load and render status. `SKIP_ANCHOR` records named positions without a usable tile. `POSE` gives the camera, host wall time for `RenderGpu`, and the unmodified world and model batch counts. The test checks that each frame emits triangles and that per-instance spans account for all emitted model vertices. Any failed map produces a nonzero exit status.

`MODEL` groups source placements by model archive ID. `OBJECT` identifies a placement by its zero-based index in the zone's parsed placements, its type ID and world coordinates. Both are ranked within a map by total emitted triangles. Peak triangle and area pose IDs refer to `POSE` rows in the same map. The number of emitting poses captures how often geometry reached the draw list, including triangles later covered by another object. Summed triangle area is viewport-clipped and can exceed the viewport area because triangles overlap. It excludes alpha testing, depth testing and MSAA. The renderer's base GXM backend expands three vertices per triangle into a 60-byte vertex format, so multiplying emitted triangles by 180 gives vertex staging bytes for that path.

`host_submit_model_sum_ms` adds host elapsed time around the model submission step on the renderer's worker threads. It includes work on models that emit zero triangles. Workers may overlap. Host wall time and model timing vary between runs. The other fields are reproducible for a given build and data set. These runs use authored placements and animation frame zero, without loading a save, running scripts or evolving doors, enemies, or spawned effects. Actual Vita GPU timing and texture upload costs require a device run.

## Twilite door regression

```sh
cmake -S port/tools/render-autotest -B /tmp/sk-door-autotest -DCMAKE_BUILD_TYPE=Release \
  -DSK_RENDER_AUTOTEST_SPHERICAL_VISIBILITY=ON
cmake --build /tmp/sk-door-autotest -j 6
/tmp/sk-door-autotest/shadowkey_render_autotest ../Data/shadowkey/game /tmp/twilite-closed.tsv --twilite-door-closed
/tmp/sk-door-autotest/shadowkey_render_autotest ../Data/shadowkey/game /tmp/twilite-open.tsv --twilite-door-open
```

The two modes render authored placements in Twilite from fixed camera poses
on both sides of `4a_left`. The open mode applies the quest script's quarter
turn to that door. With spherical visibility enabled, the `DOOR_CHECK` rows
record whether the expected models emitted vertices or covered a positive
area in the viewport. Any failed check produces a nonzero exit status.

Coverage measures viewport-clipped geometry submitted to GXM. The host test
does not measure final pixels after the hardware depth test and texture
cutout, or load a save and run the door script.
## Vita gameplay build

Install `shadowkey-gxm-optimized.vpk` (SKVT00015) alongside the earlier
test builds. It uses the existing data and saves under `ux0:/data/shadowkey/`
and starts at the usual menu. From the repository root, with VitaSDK and the
offline Cg compiler configured:

```sh
cmake -S port -B /tmp/shadowkey-gxm-optimized \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
  -DCMAKE_BUILD_TYPE=Release -DSK_VITA_VARIANT=gxm-optimized \
  -DSK_PSP2CGC="$PSP2CGC"
cmake --build /tmp/shadowkey-gxm-optimized --target shadowkey-vpk -j 8
cp /tmp/shadowkey-gxm-optimized/shadowkey port/shadowkey-gxm-optimized.vpk
```

The standard 11:13 gameplay scene is 460 x 544 with 2x MSAA. The profile uses
point-sampled sky, smooth haze, indexed geometry, cached model projections,
probe culling, shared geometry, indexed script lookup, fused staging, cutout
UV shaders and persistent worker frames. Static foliage uses the terrain range
limit. GhstPass and Twilite use the conservative frame-wide ground-model cutoff
at the original terrain reach.

Markers are optional. The previous autotest, scripted startup, terrain audit
and range experiment markers are ignored. Empty files named
`no-gxm-combined-render`, `no-gxm-worker-reuse`, `no-gxm-smooth-haze`,
`no-gxm-limit-foliage-range`, `no-gxm-ground-range`, or
`no-gxm-twilite-ground-range` in the data directory disable the corresponding
feature at the next launch. Timing is written to `shadowkey_gxm_optimized.log`.

## Vita benchmarks

- [Gameplay worker-frame reuse A/B](vita-worker-gameplay.md)
- [Worker geometry, GXM state cache, and visibility scratch ABBA](vita-worker-state.md)
- [Combined gameplay A/B](vita-combined.md)

- [Early geometry packing and mixed FP16 foliage A/B](vita-fused-fp16-ab.md)
- [Vertex packing and foliage A/B](vita-pack-foliage-ab.md)
- [Indexed geometry, model projection, and vegetation isolation A/B](vita-ab.md)
