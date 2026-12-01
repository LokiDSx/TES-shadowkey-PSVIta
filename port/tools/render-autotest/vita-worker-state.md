# Shadowkey Worker State A-B (SKVT00007)

The VPK installs alongside SKVT00006. Create an empty `ux0:/data/shadowkey/gxm-autotest-worker-state` file and launch SKVT00007. The app writes `ux0:/data/shadowkey/gxm-autotest-worker-state.tsv` and exits. Remove the marker to enter normal gameplay.

The fixed-camera runner uses `dstar_w` pose 73 and `GhstPass` pose 343. Both sides use the tuned SKVT00006 renderer settings, including a 460 × 544 scene target with 2× MSAA, indexed geometry, cached model projections, fused vertex packing, mixed FP16/FP32 shading, RGBA8 textures, and specialized foliage UV shaders. The runner presents a transparent HUD and uses the console’s current clock settings.

| Trial | A | B |
| --- | --- | --- |
| `worker_reuse` | Transient worker geometry buffers | Persistent worker geometry buffers |
| `state_cache` | Submit each world draw's GXM state | Skip redundant GXM state submissions |
| `visibility_scratch` | Transient visibility vectors | Persistent visibility vectors |

Each scene and trial runs in ABBA order. Each run warms up for at least 2 seconds and samples for at least 5 seconds. Check for `DONE	24` and review both runs per mode. Compare `render_ms` with `worker_capacity_growths` or `visibility_capacity_growths` for the two reuse trials, and `world_draw_ms` and `state_calls_avoided` for state caching. The counters are means per sampled frame. Capacity growth counts vectors whose capacity increased during a frame and can undercount allocations. The retained-byte columns report persistent buffer capacity. `state_calls_repeated` counts redundant calls submitted in control, and `state_calls_avoided` counts redundant calls skipped in treatment. Compare `p95_ms` and `p99_ms` alongside mean frame time. At short sample counts p99 can represent a single frame, so check both repetitions.

For visual validation, compare terrain, foliage, depth, sky and HUD at the same poses. The TSV checks draw workload and staging counts across modes.

The frame percentiles use the interval between consecutive presents. Runtime renderer diagnostics go to `ux0:/data/shadowkey/shadowkey_gxm_worker_state.log`.

## Build

Build from the repository root with VitaSDK and the offline Cg compiler.

```sh
cmake -S port -B /tmp/shadowkey-worker-state \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
  -DCMAKE_BUILD_TYPE=Release \
  -DSK_VITA_VARIANT=gxm-hd-fast-lut-opaque \
  -DSK_VITA_GXM_COMBINED_RENDER=ON \
  -DSK_VITA_GXM_WORKER_STATE_AB=ON \
  -DSK_PSP2CGC="$PSP2CGC"
cmake --build /tmp/shadowkey-worker-state --target shadowkey-vpk -j 8
cp /tmp/shadowkey-worker-state/shadowkey shadowkey-gxm-worker-state-ab.vpk
```
