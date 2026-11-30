# Shadowkey GXM Combined — SKVT00006

The combined gameplay VPK installs as `SKVT00006` and uses the existing game data and saves under `ux0:/data/shadowkey/`. Both modes use indexed world geometry, cached model projections, mixed FP16/FP32 shading, RGBA8 textures, gameplay probe culling, shared geometry for eligible gameplay frames, and indexed placement-script lookup.

| Empty marker in `ux0:/data/shadowkey/` | Effect on next launch |
| --- | --- |
| `gxm-combined-render` | Enables fused vertex staging and specialized foliage UV shaders. Remove the marker for the control mode. |
| `gxm-probe-verify` | Compares optimized and reference probe coverage. Remove the marker for timing runs to avoid including the comparison cost. |
| `gxm-test-load-game03` | Loads `game03.sav` at startup through the regular save-load flow. Use a test copy of the save. |
| `gxm-autotest-combined-render` | Runs fixed-camera renderer trials in ABBA order for `dstar_w` and `GhstPass`, writes `gxm-autotest-combined-render.tsv`, and exits. Remove the marker to play. |

For a gameplay A/B, use the same test save, initial camera, and game settings. Restart after changing the marker. In `shadowkey_gxm_combined_render.log`, check `GXM combined gameplay`, `GXM probe culling mode`, and `GXM shared geometry mode`. Compare several warm intervals of `GXM gameplay (ms/frame)` and inspect `GXM combined gameplay geometry` for treatment coverage. Record `Saved game first gameplay present` and `Saved game entity load split (ms)` separately. After travel, check `GXM zone transition scratch` for release of temporary geometry. Compare foliage, sky, depth, and HUD at matching views.

Build from the repository root with VitaSDK and the offline Cg compiler.

```sh
cmake -S port -B /tmp/shadowkey-combined-render \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
  -DCMAKE_BUILD_TYPE=Release \
  -DSK_VITA_VARIANT=gxm-hd-fast-lut-opaque \
  -DSK_VITA_GXM_COMBINED_RENDER=ON \
  -DSK_PSP2CGC="$PSP2CGC"
cmake --build /tmp/shadowkey-combined-render --target shadowkey-vpk -j 8
cp /tmp/shadowkey-combined-render/shadowkey \
  gxm-profile/vita-gxm-combined-tuned/shadowkey-gxm-combined-tuned.vpk
```
