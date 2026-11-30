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

## Vita benchmarks

- [Combined gameplay A/B](vita-combined.md)

- [Early geometry packing and mixed FP16 foliage A/B](vita-fused-fp16-ab.md)
- [Vertex packing and foliage A/B](vita-pack-foliage-ab.md)
- [Indexed geometry, model projection, and vegetation isolation A/B](vita-ab.md)
