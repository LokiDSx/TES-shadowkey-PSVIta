# Smooth distance haze and sky filtering on Vita

The GXM build uses 460 × 544 with 2× MSAA. Create an empty `gxm-smooth-haze` file in `ux0:/data/shadowkey/` and restart to blend neighboring distance-fog colors from the zone's original `.zfg` table. With the marker absent, the build uses stepped fog. Check the `GXM smooth haze` line in the render log.

Use the same copy of `game03.sav`, camera, fog setting, clock settings, and other markers for both modes. Keep `gxm-limit-foliage-range` and `gxm-extend-terrain-range` consistent when reproducing the current GhstPass setup. Move the camera across a slope, trees, and the skyline after capturing several warm windows at the initial camera. Enable `gxm-audit-terrain-range` in a separate diagnostic run.

## What contributes to the visible edges

- **Fog bands.** The original GXM shaders select one of sixteen fog levels. The smooth path interpolates between the same colors on terrain and models, retaining the existing alpha-test, lighting, texture sampling, and hit flash paths. Smooth fog can add a palette lookup to a fragment. Measure the effect on the physical console with the same camera and settings.
- **Far silhouettes and the sky.** The final GhstPass fog row maps 4,096 RGB444 inputs to eight similar colors. Fully fogged objects can look flat against the separately rendered sky. The original 256 × 256 sky texture uses a dithered RGB444 palette and point sampling. Smooth distance fog has no effect on sky filtering or the shape of the model geometry.
- **Geometry beyond the terrain.** The terrain audit compares each model's conservative bound with a single terrain reach for the frame. It records placements that still emit geometry, before GPU depth and alpha tests. In the supplied GhstPass log, the audit reported 9–36 such placements over nine views. The sample at yaw 1.859 rad included rocks, trading gate, spiders, archers, attached bows and mace, and the Witch Tree. The earlier marker limits static foliage. It leaves scripted actors, props and quest objects available to gameplay.

Blowing Up uses continuous view-depth fog in its room material shaders (`platform/vita/shaders/room_v.cg`, `room_f.cg`). Its separate half-resolution pass is for transparent dust and explosions. That pass uses previous-frame depth, then composites the particle layer. Shadowkey blends the zone-authored fog colors in its existing material draws.

## Skyline follow-up

A useful ground limit along the skyline needs to account for direction. The current frame-wide maximum can be set by a distant face on one side while the ground ends sooner on the other. The audit lists submitted models before depth and alpha tests, so an entry alone cannot identify which silhouette appears on screen. Compare the same camera with isolated categories before changing culling. In particular, archive model 107 is shared by ordinary red mushrooms and a loot variant. The entity type is needed to distinguish them.

The SKVT00012 package adds an independent sky-filtering experiment. Create an empty `gxm-smooth-sky` marker to enable it. Compare it with the haze marker held constant. It interpolates four wrapped samples from the original sky texture and uses continuous UVs. This costs three additional texture reads per sky fragment and can soften the visible texel pattern. Terrain materials and silhouette geometry use the same path in both sky modes.
