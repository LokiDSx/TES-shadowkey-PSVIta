# Early geometry packing and mixed FP16 foliage A/B on Vita

Install `shadowkey-gxm-fused-fp16-ab.vpk` (title ID `SKVT00004`). Place an empty `gxm-autotest-fused-fp16` file in `ux0:data/shadowkey/` and launch **Shadowkey GXM Fused FP16**. Keep it in the foreground for about two minutes. The app reads the installed assets, replaces `ux0:data/shadowkey/gxm-autotest-fused-fp16.tsv`, and exits. Remove the marker for a normal game launch.

Both trials run in ABBA order at `dstar_w` pose 73 and `GhstPass` pose 343. Each run warms up for at least two seconds and samples for at least five. Both modes use indexed geometry, the model projection cache, a 460 × 544 GXM scene target with 2× MSAA, a transparent HUD, and the console’s current clock settings.

| Trial | A | B |
| --- | --- | --- |
| `fused_pack` | Original GXM vertex staging | Pack vertices and generate indices using the CPU worker pool, then copy to GXM staging during draw |
| `cutout_uv` | Generic mixed FP16/FP32 cutout | Mixed FP16/FP32 cutout with fixed dimensions for 32 × 32 and 64 × 64 foliage skins |

During `cutout_uv`, both modes use original geometry staging. The shaders retain FP32 for UV math and use FP16 for sampled color and LUT indices. `half_cutout_batches` counts generic mixed-precision batches. `half_cutout_uv_batches` counts fixed-size mixed-precision batches and equals `cutout_uv_batches` in B. If the report stops at `cutout_uv_coverage` or `cutout_half_inactive`, check the data directory for `no-gxm-shader-specialization` and `no-gxm-half-shaders`.

A complete report ends with `DONE` and `16`, separated by a tab. Compare delivered FPS and complete frame times. For the packing trial, compare `geometry_prepare_ms` plus `vertex_pack_ms` across both modes. `geometry_prepare_ms` covers early CPU preparation and `vertex_pack_ms` includes GXM staging during draw. `draw_ms` excludes the early preparation stage. Each run checks geometry and draw call counts. Staging counts must be stable within each mode, and the parallel packer can stage more vertices due to deduplication within each job. Measure performance on a physical Vita.

Build from the repository root in a VitaSDK shell with `PSP2CGC` set to the offline shader compiler path.

```sh
cmake -S port -B /tmp/shadowkey-geometry-load \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
  -DSK_PSP2CGC="$PSP2CGC" \
  -DSK_VITA_VARIANT=gxm-hd-fast-lut-opaque -DSK_VITA_GXM_INDEXED_WORLD=ON \
  -DSK_VITA_GXM_AUTOTEST=OFF -DSK_VITA_GXM_PACK_FOLIAGE_AB=OFF \
  -DSK_VITA_GXM_FUSED_FP16_AB=ON -DSK_VITA_PROBE_CULL=OFF \
  -DSK_VITA_GPU_DRAW_ISOLATION=OFF -DSK_VITA_HALF_EXPERIMENT=OFF
cmake --build /tmp/shadowkey-geometry-load --target shadowkey-vpk -j 8
mkdir -p ../gxm-profile/vita-gxm-fused-fp16
cp /tmp/shadowkey-geometry-load/shadowkey \
  ../gxm-profile/vita-gxm-fused-fp16/shadowkey-gxm-fused-fp16-ab.vpk
```
