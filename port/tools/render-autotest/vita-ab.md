# Shadowkey GXM A/B on Vita

Install `shadowkey-gxm-ab.vpk` (title ID `SKVT00002`). Create an empty file named `gxm-autotest-ab` in `ux0:data/shadowkey/` and launch **Shadowkey GXM A-B**. Keep the app in the foreground for about two minutes. The app uses the installed game assets, saves the report to `ux0:data/shadowkey/gxm-autotest-ab.tsv`, and exits. Another benchmark launch replaces this report.

Remove `gxm-autotest-ab` to launch the game normally. For gameplay checks with the model projection cache, place an empty `gxm-model-projection-cache` in the same data directory before launching. Remove that marker to return to the usual renderer. The benchmark selects its own settings. The markers and report path are distinct from those used by `SKVT00001`.

Each run warms up for at least two seconds and samples for at least five seconds. All runs use the same 460 × 544 GXM scene target with 2× MSAA, transparent HUD, and fixed cameras from the host sweep.

| Zone / pose | Trial | A | B | Order |
| --- | --- | --- | --- | --- |
| dstar_w / 73 | Indexed | Expanded geometry | Indexed geometry | ABBA |
| dstar_w / 73 | Model projection | Per-face projection | Cached model projection | ABBA |
| GhstPass / 343 | Indexed | Expanded geometry | Indexed geometry | BA |
| GhstPass / 343 | Vegetation | Draw cutout vegetation | Skip those draws | ABBA |
| drgnfld / 383 | Indexed | Expanded geometry | Indexed geometry | AB |

The model projection and vegetation trials both use indexed geometry. Vegetation isolation keeps CPU scene recording and vertex packing intact. It omits GXM submissions for the renderer's cutout vegetation model list. The report checks that the trial omits vegetation geometry while preserving the recorded scene. All other trials require matching triangles, batches, submitted indices, and draw call counts.

The report flushes at each start and result. A full run ends with `DONE	16`. `ERROR` identifies an incomplete run. Use delivered FPS and frame times to compare the paired runs. `render_ms` covers all CPU scene recording. `draw_ms` and `present_ms` measure the enclosing GXM calls. The individual stage columns are CPU wall times in milliseconds and include blocking where the driver waits. They do not directly measure GPU execution. Stage measurements and geometry counts are averaged over the sampled frames where applicable.

Build in a VitaSDK shell with the GXM opaque profile.

```sh
cmake -S port -B /tmp/shadowkey-geometry-load \
  -DSK_VITA_VARIANT=gxm-hd-fast-lut-opaque -DSK_VITA_GXM_INDEXED_WORLD=ON \
  -DSK_VITA_GXM_AUTOTEST=ON
cmake --build /tmp/shadowkey-geometry-load --target shadowkey-vpk -j 8
cp /tmp/shadowkey-geometry-load/shadowkey shadowkey-gxm-ab.vpk
```
