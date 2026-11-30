# Vertex packing and foliage A/B on Vita

Install `shadowkey-gxm-pack-foliage-ab.vpk` (title ID `SKVT00003`). Create an empty file named `gxm-autotest-pack-foliage` in `ux0:data/shadowkey/` and launch **Shadowkey GXM Pack and Foliage**. Keep the app in the foreground for about two minutes. It uses the installed game assets, writes `ux0:data/shadowkey/gxm-autotest-pack-foliage.tsv`, and exits. The next benchmark launch replaces that report. Remove the marker to launch the game normally.

Both trials run in ABBA order at the fixed `dstar_w` pose 73 and `GhstPass` pose 343. Each run warms up for at least two seconds and samples for at least five. All trials use indexed geometry, per-face model projection, full-precision shaders, a 460 × 544 GXM scene target with 2× MSAA, and a transparent HUD. The app leaves the device clock settings as configured by the console.

| Trial | A | B |
| --- | --- | --- |
| `fast_pack` | Original GXM vertex staging | Fast GXM vertex staging |
| `cutout_uv` | Specialized cutout shader | Cutout shaders with fixed texture sizes for the 32 × 32 and 64 × 64 vegetation skins |

Every run checks triangle, batch, vegetation, index, draw call and staging counts against its paired mode. `cutout_uv_batches` and `cutout_uv_triangles` show how much geometry used the candidate shader. They are zero in A and positive in B. Both modes draw foliage using the authored geometry. Offline inspection found no wholly transparent authored triangles suitable for removal. If the report stops with `cutout_uv_coverage`, check whether the `no-gxm-shader-specialization` marker is present in the data directory.

The report flushes each `START` and `RESULT`. A complete run ends with `DONE 16` separated by a tab. Use delivered FPS and frame times for end-to-end comparisons. Compare `vertex_pack_ms` for the packing trial. Individual stage columns show CPU wall times, including driver waits. Measure on a physical Vita for hardware performance.

Build from the repository root in a VitaSDK shell. Set `PSP2CGC` to the path of the offline Vita shader compiler.

```sh
cmake -S port -B /tmp/shadowkey-geometry-load \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
  -DSK_PSP2CGC="$PSP2CGC" \
  -DSK_VITA_VARIANT=gxm-hd-fast-lut-opaque -DSK_VITA_GXM_INDEXED_WORLD=ON \
  -DSK_VITA_GXM_AUTOTEST=OFF -DSK_VITA_GXM_PACK_FOLIAGE_AB=ON \
  -DSK_VITA_PROBE_CULL=OFF -DSK_VITA_GPU_DRAW_ISOLATION=OFF -DSK_VITA_HALF_EXPERIMENT=OFF
cmake --build /tmp/shadowkey-geometry-load --target shadowkey-vpk -j 8
mkdir -p ../gxm-profile/vita-gxm-pack-foliage
cp /tmp/shadowkey-geometry-load/shadowkey \
  ../gxm-profile/vita-gxm-pack-foliage/shadowkey-gxm-pack-foliage-ab.vpk
```
