# Shadowkey GXM Terrain Range (SKVT00010)

The package uses the combined GXM renderer with 2× MSAA. It installs alongside the earlier packages and shares their data and saves under `ux0:/data/shadowkey/`.

| Empty marker under `ux0:/data/shadowkey/` | Effect on next launch |
| --- | --- |
| `gxm-extend-terrain-range` | Adds two steps to the visibility rays, from 25 to 27 at default fog. Ray density and visibility tile caps scale with reach. The 64-step maximum and fog density stay the same. |
| `gxm-limit-foliage-range` | Skips distant fern, foxglove, pine and Dark Forest scenery models (archive IDs 0, 1, 6, 136 and 137) when the entity has neither an object ID nor an interpolation key. |
| `gxm-audit-terrain-range` | Samples emitted model geometry on the first presented gameplay frame and about every five seconds thereafter. |
| `gxm-test-load-game03` | Loads save slot 3 at startup. |

With the audit marker enabled, read `shadowkey_gxm_combined_render.log` in the same directory. Each sample starts with the zone, camera tile coordinates and yaw. Model rows report the archive ID, placement coordinates, runtime ID status, and GXM vertex count. The range is the greatest horizontal distance from the camera to a collected terrain face corner. A model qualifies when its entire bounding sphere lies beyond that radius and its draw emits vertices. Final depth occlusion and pixel coverage depend on the GPU. Use a screenshot from the logged viewpoint to confirm a model on screen.

Restart between comparisons and use the same save, camera, fog and frame settings. Enable each range marker independently to measure its contribution. Leave the audit marker off when collecting performance windows.

## GhstPass ground models (SKVT00013)

`shadowkey-gxm-ground-range.vpk` applies the ground model range by default in GhstPass. It skips a model draw when the entire scaled bounding sphere lies beyond both 24 tiles and the frame's terrain reach plus 8 tiles. The body and its attached weapon use the larger radius of the two models. In-flight arrows, sky and sprite billboards are outside this model range check. The check runs on the GXM draw path. Scripts, collisions and object probes keep their existing behavior.

| Empty marker under `ux0:/data/shadowkey/` | Effect on next launch |
| --- | --- |
| `no-gxm-ground-range` | Restores model range behavior from SKVT00011 for an A/B test. |
| `gxm-directional-ground-range` | Also compares model bounds with terrain extent along eight directions. Use for separate testing. |
| `gxm-audit-terrain-range` | Reports `GXM model skipped by ground range` with archive ID, placement and object ID every five seconds. This records model submission decisions before GPU visibility. |

Keep the existing foliage and terrain markers identical between runs. On slot 3, the Witch Tree near `(73.50, 106.50)` appears as archive model `83`. Compare its audit entry and the view from the same camera. Approach the tree to verify it reappears in range and check nearby ridges and scripted actors during the approach.

SKVT00013 uses point-sampled sky even if `gxm-smooth-sky` remains in the data directory. The `gxm-smooth-haze` marker still enables smooth haze independently.

For SKVT00013, replace `-DSK_VITA_GXM_TERRAIN_RANGE=ON` in the build command below with `-DSK_VITA_GXM_GROUND_RANGE=ON -DSK_VITA_GXM_SMOOTH_HAZE=ON -DSK_VITA_GXM_SMOOTH_SKY=OFF` and name the copied package `shadowkey-gxm-ground-range.vpk`.

## Build

From the repository root with VitaSDK and the offline Cg compiler:

```sh
cmake -S port -B /tmp/shadowkey-terrain-range \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
  -DCMAKE_BUILD_TYPE=Release \
  -DSK_VITA_VARIANT=gxm-hd-fast-lut-opaque \
  -DSK_VITA_GXM_COMBINED_RENDER=ON \
  -DSK_VITA_GXM_TERRAIN_RANGE=ON \
  -DSK_PSP2CGC="$PSP2CGC"
cmake --build /tmp/shadowkey-terrain-range --target shadowkey-vpk -j 8
cp /tmp/shadowkey-terrain-range/shadowkey port/shadowkey-gxm-terrain-range.vpk
```
