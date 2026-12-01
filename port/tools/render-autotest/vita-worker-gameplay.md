# Shadowkey Worker Gameplay A/B (SKVT00008)

SKVT00008 installs alongside SKVT00006 and SKVT00007 and uses the existing data and saves under `ux0:/data/shadowkey/`. Both modes use the tuned combined renderer with fused vertex packing, specialized foliage UV shaders, and a 460 × 544 scene with 2× MSAA.

| Empty marker under `ux0:/data/shadowkey/` | Effect on next launch |
| --- | --- |
| `gxm-worker-reuse` | Selects B, persistent worker frames. With the marker absent, A uses transient worker frames. |
| `gxm-test-load-game03` | Loads slot 3 through the normal saved-game path. Use a test copy. |
| `gxm-test-worker-reload` | With the slot 3 startup marker present, reads and reloads the same slot once after the first five-second fast-renderer window. |

Restart the app between A and B. Use the same save, camera and game settings. Collect multiple warm windows for each mode and compare `GXM gameplay (ms/frame)`, `GXM Fast stages (ms/frame)`, and `GXM combined gameplay geometry` in `shadowkey_gxm_worker_gameplay.log`.

`GXM gameplay worker capacity` reports the number of worker vertex and batch vectors whose capacity increased during the sampled frames, the mean per frame, and the final retained vertex and batch capacity in bytes. One vector can allocate more than once in a frame. `GXM gameplay worker release` reports capacity before and after a load or return to menu. With the optional reload enabled, check for a release to zero followed by new gameplay windows.

## Build

From the repository root with VitaSDK and the offline Cg compiler:

```sh
cmake -S port -B /tmp/shadowkey-worker-gameplay \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
  -DCMAKE_BUILD_TYPE=Release \
  -DSK_VITA_VARIANT=gxm-hd-fast-lut-opaque \
  -DSK_VITA_GXM_COMBINED_RENDER=ON \
  -DSK_VITA_GXM_WORKER_GAMEPLAY_AB=ON \
  -DSK_PSP2CGC="$PSP2CGC"
cmake --build /tmp/shadowkey-worker-gameplay --target shadowkey-vpk -j 8
cp /tmp/shadowkey-worker-gameplay/shadowkey shadowkey-gxm-worker-gameplay-ab.vpk
```
