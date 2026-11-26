# GI temporal + sampling correctness (GI-04 / 05 / 06 / 09 / 18 / 19) - design and validation

Status: **IMPLEMENTED, GPU VALIDATION PENDING**. Source: the 2026-11-23 lighting review
(`E:/UzmiEngine/_evidence/lighting/review-2026-11-23/gi/findings.md`); rulebook task
`.rulebook/tasks/gi-temporal-sampling-correctness`. Written 2026-11-26 from a close reading of the
committed tree (no build, no capture: the working tree was carrying unrelated WIP). Two of the six
fixes change the default frame (GI-04, GI-19: pure correctness fixes of code that ran); GI-05 is
behind two new CVars that default to the old behaviour; GI-06 and GI-18 change only opt-in paths
(`r.PathTracer.GIReSTIR`, `r.GI.ReSTIR`); GI-09 changes no pixel.

Companion specs: `gi-system.md` (the SDF gather, radiance cache, DDGI), `restir-di.md` /
`pipeline-path-tracer.md` (the reservoir passes and the camera history GI-06 reuses),
`gi-local-light-coverage.md` (the sibling fix set from the same review, same validation style).

---

## 1. GI-04 - sun shadow rays at GI hit points were capped at the GI trace distance

**What was wrong.** Every GI writer shades its hit with the sun through a shadow ray, and every one
of them bounded that ray by the GI *trace* distance: `maxTraceDistance` (DDGI: probe-spacing-derived;
radiance cache: the grid diameter, `2 * r.GI.RadianceCache.GridExtent`), `scene.traceDistance` (the
SDF gather and reflections, `r.GI.Reflections.Distance`, 5000 cm), `rayMaxDistance` (RT reflections,
`r.RayTracing.Reflections.MaxDistance`). A directional light is
occluded by anything along the whole scene, so a building, cliff or overhang farther than that from
the hit sun-lit the GI underneath it while the direct lighting (shadow maps) was correctly shadowed:
the bright GI floor in shadowed streets and under bridges.

**What changed.**
- `common/constants.hlsli`: `kDirectionalShadowRayTMax = 1e7` cm - the bound the path tracer's own
  sun rays already used (`pathtracer_raygen.hlsl:81`, `pathtracer_closesthit.hlsl:356`).
- TLAS paths now trace the sun shadow ray to it: `gi/ddgi_probe_common.hlsli` (`TraceProbeRay`),
  `gi/dxr_diffuse_gather.hlsli` (`GatherDxrSunVisibility`), `reflections/rt_reflection_cs.hlsl`.
- `gi/radiance_cache_trace_cs.hlsl`: `TraceGDF(shadowOrigin, L, kDirectionalShadowRayTMax)`. Outside
  every cascade `SampleGdfDistance` returns 1e9, so the sphere march escapes (-1) on the first step
  after it leaves the coarsest clipmap (1600 m half-extent) whatever bound >= that step is used -
  the constant costs exactly one more step than an exact exit distance would.
- `gi/sdf_reflections.hlsli`: new `SdfSunShadowDistance(scene, origin, direction)` - the slab exit of
  the coarsest valid clipmap along the ray, never below `scene.traceDistance` - used by
  `ShadeSdfReflectionHit`'s sun trace. This path needed an exact bound: outside every clipmap
  `SampleSdfRayDistances` returns 65504 per step, so a 1e7 bound would have spent ~150 steps, exhausted
  `traceSteps` (`r.GI.Reflections.Steps`, 96; -2) and read as *shadowed*.

**Correctness / perf.** An `ACCEPT_FIRST_HIT_AND_END_SEARCH` ray costs about the same at any TMax
(it stops at the first occluder, and an escaping ray traverses the same TLAS top levels), so the TLAS
change is free. The SDF marches now run from the hit to the edge of the field instead of to the GI
grid's edge; in open space the sphere-tracing step grows with the distance to the nearest surface, so
the extra steps are few, and the risk is a march that exhausts its budget (-2, shadowed) where it used
to escape within the shorter bound - the V2 capture below measures that. Local-light shadow rays keep
their finite `dist - clearance` bounds (they are correct).

## 2. GI-05 - SSGI temporal accumulation ignored motion vectors and had no history clamp

**What was wrong.** `ssgi_temporal_accum_cs.hlsl` (and its stable-temporal twin) reprojected the
history by `previousViewProj` alone - where this *world point* was last frame - so a surface that
moved inherited the history of whatever stood at its new place (the plane/normal gate rejects most of
it, and then the history resets; an in-plane slide passes it and smears). Nothing bounded a stale
history when only the lighting changed (a moving light, flicker, time of day): with alpha 0.05 and a
64-frame count the GI trailed by a second or more. The velocity SRV (`g_velocitySrvIndex`) and a
gamma DWORD (`g_varianceClipGammaBits`, parked at 1.0 as a "reserved ABI slot") were uploaded every
frame and read by neither shader. The SSGI-ReSTIR temporal pass (`SsgiRestirReproject`) had the same
static reprojection.

**What changed** (all behind CVars; OFF/0 runs the previous arithmetic bit for bit):
- `r.SSGI.TemporalVelocity` (bool, default **false**; `ssgi_renderer.cpp`). ON: both temporal shaders
  take the 16th root DWORD `g_temporalFlags` (`UZ_SSGI_TEMPORAL_VELOCITY`) and reproject through the
  GBuffer velocity - RG16F, full-resolution pixels of motion since the last frame, previous position
  = `pixel - velocity`, the `taa_resolve_cs.hlsl` / `nrd_reproject_cs.hlsl` convention. A surface
  whose velocity names a pixel more than one full pixel away from the static reprojection *moved*:
  its taps are gated by `SurfaceMovingPlaneTolerance` (2% of the camera distance, NRD's relative-depth
  rule, instead of the static 0.1% - the stored geometry is where the point WAS) and its history is
  capped at `kSsgiMovingHistoryCap = 4` frames (alpha >= 1/4; NRD caps its diffuse history at 2 under
  motion, 4 keeps more of the 8-ray gather's noise down). The stable variant applies the cap after
  its confidence logic so it bounds both modes. The SSGI-ReSTIR temporal pass gets the velocity SRV
  in the former `reserved1` root DWORD (`SSGIRestirRootConstants::velocitySrv`, UINT32_MAX = static)
  and relaxes `SsgiRestirCompatible`'s plane scale to 0.02 for a moved surface (reuse is unbiased at
  any gate - the direction is replayed from the receiver with targets at both domains).
- `r.SSGI.TemporalClampGamma` (float, default **0** = off). > 0: the accepted history is clamped per
  channel to mean +- gamma sigma of the current frame's 3x3 receiver-plane neighbourhood of the
  denoised half-resolution input (`ClampGatherHistory`), gamma tightened to 0.5 on a moved surface -
  NRD's k = 3 at rest / 0.5 moving (`nrd_reproject_cs.hlsl`) and the TAA resolve's variance box. A
  lighting change the geometric gate cannot see then enters at the neighbourhood's rate; a converged
  history inside the neighbourhood's spread passes through unchanged. The clamp needs two compatible
  taps (the centre alone has no spread). AO history is not clamped.
- Camera-only motion is unchanged in every mode: the velocity then equals the static reprojection,
  `moving` is false, and the gate/cap/gamma stay at their at-rest values.

**Helpers reused.** `SurfaceCompatible` was refactored into `SurfaceCompatibleTolerance` (bit-identical
wrapper kept) in `ssgi_surface.hlsli`; the moving gate, the cap and the clamp constants mirror
`nrd_reproject_cs.hlsl` (`NrdHistoryUV`, `NrdClampHistory`'s mean +- k sigma, motion cap); the
velocity read mirrors `taa_resolve_cs.hlsl`.

**Correctness / perf.** OFF: the only root-constant change is the 16th DWORD and the gamma value
(both unread when off); `SetRootConstants(..., 16)` - the signature has 24. ON: one velocity load per
gather pixel; the clamp adds 9 depth + 9 normal + 9 colour loads per half-resolution pixel.

## 3. GI-06 - GI-ReSTIR temporal reuse read the previous reservoir at the same pixel

**What was wrong.** `restir_gi_temporal_cs.hlsl` read `previous[index]`; `restir_temporal_cs.hlsl`
(DI) reprojects the primary hit through `RestirCameraHistory`. Worse, the CPU gave the GI passes
`restirHistory = accumulatedFrames > 0`, and the accumulation resets on every camera move (the
signature hashes `unjitteredViewProj`), so GI-ReSTIR temporal reuse never ran under motion at all - it
converged only for a static camera.

**What changed.**
- `include/restir_di.hlsli`: `RestirHistoryPixel(camera, position, pixel, width, height, out
  historyPixel)` - DI's inline reprojection factored out unchanged (same pixel while
  `cameraMoved == 0`, else the inverse of the raygen mapping, false behind the camera / off screen).
  `restir_temporal_cs.hlsl` calls it (same arithmetic as before); `restir_gi_temporal_cs.hlsl` now
  reads `RestirCameraHistory` through `restirHistory - 1` and reprojects with it, keeping its own
  plane/normal gate and MIS.
- `pipeline_path_tracer_pass.cpp`: the GI reservoirs get their own `RestirHistoryValid` evaluation
  (the DI inputs with `enabled = giRestir`, `previousEnabled = giRestirPreviousEnabled`), their own
  "frames since the history was dropped" counter (`giRestirFrame`, the reuse passes' `sampleIndex`,
  as DI's reservoir passes use `restirFrame` - under a moving camera the old `accumulatedFrames`
  seed was 0 every frame, the same stream variate each frame), and the camera-history SRV + 1 as
  `restirHistory` for the temporal and spatial dispatches (the resolve keeps the accumulation
  index). The camera is uploaded whenever either family runs (`restirEnabled || giRestir`); fresh
  GI reservoirs clear `giRestirPreviousEnabled`.

**Correctness / perf.** With a static camera `RestirHistoryPixel` returns the same pixel and the
history rule coincides with the old flag, so the static-camera frame is unchanged; under motion the
GI history now survives exactly as DI's does (a transport change, frame gap, reset or scene edit still
drops it). One 96-byte structured read per pixel.

## 4. GI-18 - SSGI-ReSTIR initial pass used a different geometric-normal reconstruction

`ssgi_restir_initial_cs.hlsl` called `SurfaceGeometricNormal`; the plain gather (`ssgi_trace_cs.hlsl`)
calls `SurfaceGatherGeometricNormal`, which retries the four one-pixel triangles where the two-pixel
derivative crosses an edge, so toggling `r.GI.ReSTIR` changed which receivers got GI. The initial pass
now calls the gather's function. `SurfaceGatherGeometricNormal` returns `SurfaceGeometricNormal`'s
value unchanged unless the gather rejects unavailable samples (`sdfSampleRotation`'s high bit) and the
first estimator failed, so the change is confined to exactly the receivers the finding named.

## 5. GI-19 - the legacy screen-space SSGI march compared against a fabricated depth ramp

**What was wrong.** `LinearScreenSpaceMarch` (`ssgi_trace_cs.hlsl`, the `r.GI.FinalGather 0` /
`r.SSGI 1` path) stepped in UV along the projected direction and compared the depth buffer against
`lerp(d, d + 5000 * t, t)` with `t` the step fraction - a ramp independent of the ray's direction - with
a thickness that grew `(1 + 10 t)`; its hits were a heuristic, not geometry. It also reconstructed two
world positions per step and used neither, and projected a 1 m end point that could land behind the
camera.

**What changed.** Clip space is linear in the ray parameter, so device depth z/w is linear along the
projected 2D segment (the perspective-correct interpolation rasterizers rely on). The march projects
the origin and a far end (`farPlane` cm along the ray, clipped to w = `nearPlane` when the ray points
at the camera), walks the 2D segment in `r.SSGI.StepSize` steps bounded by `r.SSGI.MaxMarchSteps` and
the existing `kMaxRayDist` (0.5 UV, previously unused), interpolates `lerp(z0/w0, z1/w1, f)` at the
walked fraction, linearises both depths and registers a hit when the ray has passed *behind* the
surface by less than `r.SSGI.Thickness` (cm). The dead reconstructions are gone; the
`r.SSGI.Thickness` comment in `ssgi_renderer.cpp` that described the 5 km bug is updated.
`test_gi_temporal_sampling.cpp` checks the depth identity and the near clip with the engine's own
`Mat4`. Misses still contribute 0 (no sky/probe fallback) and the output is still not E/pi - the
finding's second half, left as a follow-up (section 9).

## 6. GI-09 - WaitIdle on the per-frame path whenever a GPU buffer grew

**What was wrong.** `pipeline_path_tracer_pass.cpp` called `device->WaitIdle()` before destroying a
buffer at eight sites: the per-slot upload tables (materials, directional lights, light-BVH nodes /
lights / config, volume grids) when their capacity grew, the readback histogram on a resize, and the
reservoirs + accumulation on a resolution change; `global_distance_field.cpp` drained the GPU before
mapping a diagnostic readback. Every new mesh, light or emitter drained the whole GPU mid-frame.

**The contract.** The app records frame N only after waiting on frame fence `N % 3`
(`Application::kFramesInFlight = 3`, `application.cpp` "Fence wait"), so frame N - 3 has completed on
the graphics queue when frame N starts. The renderer already rests on this: the triple-buffered
instance ring ("No WaitIdle needed - fence sync in the app layer", `frame_sync.cpp`) and the
`kStagingRetireFrames = 3` buckets (`frame_setup.cpp`). `DX12Device::DestroyBuffer` is immediate.

**What changed** (`pipeline_path_tracer_pass.h/.cpp`, `global_distance_field.cpp`).
- `kPathTracerFrameSlots = 3`, `GrownCapacity(current, needed)` (at least double, at least the
  need) and `FrameRetireQueue<Handle>` (`Retire(handle, frame)`, `Collect(frame, destroy)` destroys
  what retired `kPathTracerFrameSlots` or more frames earlier whatever the Retire/Collect order within
  a frame, `Drain`) - pure, next to `RestirHistoryValid`, unit-tested without a device.
- Per-slot tables (`slot = frameIndex % 3`): the slot's old buffer was last read by frame
  `frameIndex - 3`, which the fence has completed, so it is destroyed outright and the new one is
  created with `GrownCapacity` (streaming growth re-creates a table O(log n) times). The lightmap
  baker's `UploadSceneTables` calls run in the same per-frame loop with the same `frameIndex`, so
  the contract covers them.
- Resources every frame references (reservoirs, accumulation / compensation textures, the
  histogram + its readbacks) retire into the queues under the current frame and are destroyed by
  `Collect` at the top of `AddPass` three frames later; `~Impl` drains after its shutdown WaitIdle.
- `GlobalDistanceField::ServiceFieldCompare` already waited four frames (> 3 in flight) before
  mapping its readbacks; the WaitIdle before the map is removed.
- Kept: the `r.ReSTIR.Readback` diagnostic's WaitIdle (a synchronous CPU read of this frame's
  reservoirs, a stall by design) and `~Impl`'s.

**Correctness / perf.** No pixel changes. Growth costs one `CreateBuffer` instead of a full GPU
drain; a resize keeps the old resolution's reservoirs alive for three frames (both sets coexist
briefly, ~2 x the reservoir footprint of the smaller resolution).

## 7. Files

Shaders: `common/constants.hlsli`, `gi/ddgi_probe_common.hlsli`, `gi/dxr_diffuse_gather.hlsli`,
`gi/radiance_cache_trace_cs.hlsl`, `gi/sdf_reflections.hlsli`, `reflections/rt_reflection_cs.hlsl`,
`ssgi/ssgi_surface.hlsli`, `ssgi/ssgi_temporal_accum_cs.hlsl`, `ssgi/ssgi_stable_temporal_accum_cs.hlsl`,
`ssgi/ssgi_restir_gi.hlsli`, `ssgi/ssgi_restir_temporal_cs.hlsl`, `ssgi/ssgi_restir_initial_cs.hlsl`,
`ssgi/ssgi_trace_cs.hlsl`, `include/restir_di.hlsli`, `pathtracing/restir_temporal_cs.hlsl`,
`pathtracing/restir_gi_temporal_cs.hlsl`. C++: `renderer/gi/ssgi_renderer.h/.cpp`,
`renderer/gi/global_distance_field.cpp`, `renderer/passes/pathtracing/pipeline_path_tracer_pass.h/.cpp`.
Tests: `runtime/tests/engine/renderer/test_gi_temporal_sampling.cpp` (GI-09 queue timing / order /
drain, `GrownCapacity`, the GI history rule with GI's flags, the GI-19 depth identity).

## 8. GPU validation plan (for the AFK window)

Build a clean tree first. Captures: `runtime/build/bin/uzengine.exe --project <p> --frames N
--screenshot <png> --screenshot-frame N --cvar k=v ...` (`application_args.cpp`; `--camera-x/y/z/yaw/
pitch` for a fixed pose); per-pixel max-|delta| between PNGs with the `max_code_delta` helper of
`scripts/rendering/area-light-shadows/verify.py` or any equivalent. Moving-camera runs use the Lua
drivers the projects already carry (`scripts/rendering/sponza-flicker-w-motion.lua`: hold 120 /
strafe 120 at 0.5 cm per frame / hold / cut / hold; `sponza-longsweep-camera.lua`); capture at frame
boundaries inside the strafe (e.g. its relative frames 180 and 230) as well as at the end.

**V0 - default and OFF byte-identity (must pass first).**
1. `sample/projects/sponza.uzproject` (default CVars: no SDF gather, no PT ReSTIR) HEAD vs this
   build: `max_code_delta 0`.
2. `scripts/rendering/sponza-flicker-w-motion.uzproject` (`r.GI.FinalGather 1`, `r.RadianceCache 1`)
   with the sun pointing straight down and the capture poses *under the open atrium* so no occluder
   beyond the GI trace distance exists: GI-04 is then a no-op and the frame must be `max_code_delta 0`
   against HEAD, both still and mid-strafe (this also proves GI-05 OFF and GI-09 change nothing).
   Any delta here is a bug, not tuning.
3. `scripts/rendering/gi-restir-indirect.uzproject --path-trace --cvar r.PathTracer.GIReSTIR=1`
   (static camera, 64 frames) HEAD vs this build: `max_code_delta 0` (GI-06 static-camera identity).

**V1 - GI-04, far occluders shadow GI hits (TLAS + SDF).**
`sponza-flicker-w-motion.uzproject` pose W (the barred window) with the sun low (`--cvar` the sun
entity's pitch or the scene's `day_night` time) so the atrium's far wall / roof occludes the sun at
gather hits more than `r.GI.Reflections.Distance` (50 m; and `2 x r.GI.RadianceCache.GridExtent` =
40 m for the probes) away, HEAD vs this build, `r.Lighting.DebugMode=4` (the SSGI/gather term the
lighting consumed; `3` is the lit irradiance): the GI under the roofline darkens where the direct
shadow map is dark; the sun-lit floor is unchanged within noise. Repeat with
`r.RayTracing.Reflections=1` (RT reflections) and `r.RayTracing.GI=1` (DDGI) for the TLAS writers, and
`r.GI.FinalGather.DXR=1` for the DXR gather if a TLAS is available.

**V2 - GI-04, the SDF march budget.** Same pose, `r.GI.RadianceCache.Diagnostic=1` (allocates the
per-probe trace-diagnostics buffer: surface, traceStats, skyStats, pathStats, classification; read it
back with the existing readback or PIX): the probes' mean sun-term luminance (`pathStats.y`) under the
roof drops; `skyStats.z` (exhausted primary rays) must not rise. For the gather, compare the ROI mean
of the sun-lit floor HEAD vs new: a drop > 2% there means sun shadow marches are exhausting their
budget (-2 reads as shadowed) - the knob is `r.GI.Reflections.Steps`, and the fallback is to bound
`SdfSunShadowDistance` by a multiple of `traceDistance` instead of the clipmap exit (section 9).

**V3 - GI-05, motion.** `sponza-flicker-w-motion.uzproject`, `r.GI.FinalGather 1`:
- A: defaults; B: `--cvar r.SSGI.TemporalVelocity=1`; C: B + `--cvar r.SSGI.TemporalClampGamma=3`.
  Camera-only motion (the strafe): A, B and C must agree within noise mid-strafe (velocity == static
  reprojection for a static world, `moving` false) - a difference here is a convention bug (sign or
  jitter) in the velocity read.
- Object motion: a 5-line Lua `on_update` translating a mesh entity (`uz.entity.set_position`,
  `lua_entity_api.cpp`) 1 cm per frame across the lit floor, 240 frames. A: the object's GI resets
  every frame (noise, its history rejected); B: the object carries a stable GI that follows it and
  trails no more than 4 frames (the cap); C: same, with the clamp. Capture the object mid-motion and
  10 frames after it stops: no ghost of the object's previous positions on the floor in B / C.
- Lighting change without geometry motion: `sample/projects/day_night_cycle.uzproject` with
  `r.GI.FinalGather 1`, sun sweeping. A: the GI trails the direct light by ~20+ frames (alpha
  0.05); C: the GI follows within the neighbourhood's spread (compare the GI ROI's lag against the
  direct-light ROI frame by frame). B alone does not help here (expected).
- Static noise floor: pose W held 300 frames, A vs C: C's converged image must stay within noise
  of A (the clamp must not bite a converged history; if it does, raise gamma - 3 is NRD's value for a
  denoised input, the gather's denoised half-res input is the same kind of signal).

**V4 - GI-06, GI-ReSTIR under camera motion.** `gi-restir-indirect.uzproject --path-trace --cvar
r.PathTracer.GIReSTIR=1` with `unified-denoiser-motion.lua`'s pattern (a camera step at frame 64) or
a 0.5 cm per frame strafe: HEAD's log says `GI-ReSTIR: ... history=0` on every moving frame and the
indirect term is one-sample noise; this build logs `history=1` and the indirect term's variance
mid-strafe is close to the static-camera variance (reservoir M reaches its cap). The static-camera
image equals HEAD (V0.3). Also `r.ReSTIR.DI=0` with GI-ReSTIR on: the camera history must still be
uploaded (history=1 under motion) - the old gate uploaded it only under DI.

**V5 - GI-18.** `sponza-flicker-w-motion.uzproject`, `r.GI.FinalGather 1`, `r.GI.ReSTIR 1`, with the
gather's unavailable-sample rejection on (the mode that sets `sdfSampleRotation`'s high bit): the set
of black (unsupported) receivers with `r.GI.ReSTIR 1` equals the set with `r.GI.ReSTIR 0` (compare the
alpha channel / zero-output masks of the half-resolution trace texture).

**V6 - GI-19.** `sample/projects/sponza.uzproject --cvar r.SSGI=1 --cvar r.GI.FinalGather=0` (the
legacy march), HEAD vs new: HEAD's indirect is a direction-independent smear; the new one darkens
corners and under ledges (real occlusion) and lightens open floor. Sweep `r.SSGI.Thickness` 10 / 50 /
200: hits grow monotonically with thickness and the result is stable under the strafe. Not a
byte-identity item.

**V7 - GI-09, no stall.** Sponza with the engine profiler or PIX timing of the frame: (a) stream a
new emissive mesh in (or toggle `r.LightBVH`), (b) add a directional light, (c) resize the window with
`r.ReSTIR.DI=1` and `r.PathTracer.GIReSTIR=1`: the CPU frame time shows no WaitIdle spike (HEAD shows
one GPU drain per growth event), no device-removed / validation-layer error (a destroyed-in-flight
buffer would surface as one), and the GDF field-compare diagnostic
(`r.GI.GDF.Diagnostic.FieldCompare=1`, then a recentre) still logs a finite comparison. Also run the baker once (`uzcook` bake of a small
scene) - it shares `UploadSceneTables`.

**Expected visible result:** GI under large structures is shadowed like the direct light; with
`r.SSGI.TemporalVelocity 1` a moving object keeps a stable GI that follows it without ghosting, and
with `r.SSGI.TemporalClampGamma 3` lighting changes reach the GI within a few frames; GI-ReSTIR keeps
its history while the camera moves; the legacy SSGI shows real occlusion; buffer growth no longer
hitches.

## 9. Open decisions / follow-ups for the task owner

1. **GI-05 defaults.** Both CVars default to the old behaviour. If V3 passes, the production
   defaults should become `r.SSGI.TemporalVelocity 1` and `r.SSGI.TemporalClampGamma 3`; the cap (4)
   and the moving gamma (0.5) are constants, promote them to CVars only if V3 wants tuning.
2. **GI-04 SDF bound.** If V2 shows budget exhaustion, bound `SdfSunShadowDistance` by
   `k * traceDistance` (k = 4..8) instead of the clipmap exit, or give rayKind 2 its own step budget.
3. **GI-19 second half.** Misses contribute 0 (no sky / probe fallback) and the legacy output is not
   E/pi, so switching `r.GI.FinalGather` changes energy; the finding suggested removing the legacy
   mode or completing it. Out of this task's scope.
4. **GI-05 AO history** is reprojected with the colour but not clamped.
5. **GI-09 elsewhere.** The same per-slot WaitIdles exist in `frame_sync.cpp` (instance buffers,
   GPU-cull buffers) and `cloud_pass.cpp`; `FrameRetireQueue` can be lifted to `renderer/core` once a
   second pass wants it.
