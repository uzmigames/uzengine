# GI local-light + emissive coverage (GI-01 / GI-10) - design and validation

Status: **IMPLEMENTED, OFF BY DEFAULT, GPU VALIDATION PENDING**. Source: the 2026-11-23 lighting
review (`E:/UzmiEngine/_evidence/lighting/review-2026-11-23/gi/findings.md`, GI-01 high, GI-10 medium);
rulebook task `.rulebook/tasks/gi-local-light-emissive-coverage`. Written 2026-11-26 from a close
reading of the committed tree (no build, no capture: the working tree was carrying unrelated WIP).

Companion specs: `surface-radiance-cache.md` (the record, the light list, the K-strongest rule this
replaces), `gi-system.md` (the SDF gather / radiance cache), `rt-reflections.md`.

---

## 1. The problem

The frame's point / spot / rect lights reach global illumination through exactly one path: the
surface radiance cache's binding record (`SurfaceCacheParams::lightsSrv`, stage 2). The TLAS writers
(DDGI probe trace, RT reflections) shade them only while that record is bound, i.e. only with
`r.GI.SurfaceCache` on (default off), and the SDF consumers never shade them at all:

| GI path | hit shading before this change | local lights | emissive |
|---|---|---|---|
| SDF final gather / ReSTIR GI (`sdf_reflections.hlsli::ShadeSdfReflectionHit`) | sun (field shadow trace) + probe E/pi, GDF reflectance | only through a readable cache cell another TLAS writer filled | same |
| Deferred SDF reflections (`deferred_lighting_ps.hlsl` -> `GatherSdfReflections`) | same | same | same |
| Radiance-cache probes (`radiance_cache_trace_cs.hlsl`, the `t >= 0` branch) | sun (field shadow trace) + previous probes, GDF reflectance | same | same |
| DDGI probe trace / RT reflections / DXR gather | sun (shadow ray) + probe E/pi, exact material | with the cache record only | DDGI, RT: with the cache; DXR gather: always |

So with the default feature set the sun is the only light that bounces, and interiors / night
scenes lit by local lights get no diffuse GI (GI-01). On top of that the stage-2 cell lighting keeps
the K strongest lights at a hit deterministically and drops the rest - an energy loss, not noise,
and a ranking that flickers at the K boundary (GI-10).

## 2. What the tree offers (survey)

- **The light list.** `SurfaceCacheBuildLights` (CPU) writes one 80-byte `SurfaceCacheLight` per
  point / spot / rect light of the frame into an upload-heap `StructuredBuffer`, ringed per frame in
  flight, named by the 96-byte binding record; `SurfaceCacheLocalLightRadiance` (shader) scans the
  records, keeps the K strongest by their unshadowed Lambert luminance and traces one shadow ray per
  kept light on the TLAS. The record itself is already bound to every GI consumer when the cache
  is on: the SSGI root DWORDs (gather, ReSTIR GI, DXR gather), the radiance-cache trace's root
  constant 12, the DDGI trace's root constant 12, the RT reflection pass's DWORD 16, and - for the
  deferred lighting's SDF reflections - `LightingCB::surfaceCacheParamsSrv`, its former pad.
- **Clustered light lists (block B.7)** are screen-space (tile x depth slice of the view frustum):
  they cannot serve a GI hit, which is off screen by construction.
- **The light BVH** (`include/light_bvh.hlsli`) holds emissive triangles and the sun for the path
  tracer only, is built only under `r.LightBVH` before mesh upload, and has no point / spot / rect
  leaves. Extending it is a path-tracer data-structure change, not a reuse.
- **The global distance field** stores distance in R and the nearest surface's diffuse reflectance
  in GBA. It has no emissive channel and an SDF hit has no mesh identity, so there is **no emissive
  source at an SDF hit**; `GITrace_HitEmissive` needs a TLAS hit (mesh id, primitive, barycentrics).
- **The deferred lighting PS** builds its `SdfReflectionScene` field by field (no zero-init): any
  new field of that struct is uninitialized there, so the SDF reflections can only receive new data
  through what the PS already passes - the record SRV.

## 3. Options

### 3.1 How the light list reaches the SDF consumers

**A. A light-list binding of its own per consumer** (a new root DWORD / cbuffer field for the
radiance-cache trace, the SSGI root constants, the DDGI and RT passes, and a new `LightingCB` field
for the deferred PS). Clean separation of "cache" and "lights"; but five binding plumbings, a
`LightingCB` layout change (pinned by the layout test) and an edit of `deferred_lighting_ps.hlsl`
to fill a new `SdfReflectionScene` field - the file the user is currently editing. Large diff,
touches a WIP file.

**B. Generalize the record that is already bound everywhere.** `SurfaceCacheParams` becomes the
*GI lighting record*: with `r.GI.LocalLights` on and the cache off it is published without the
table (every table descriptor the sentinel, no stage 1-4 flag) and with the light list, both K and
the emissive flag set. Every consumer reaches the lights through the binding it already has, the
deferred PS included and untouched; the two table entry points (`SurfaceCacheQuery`,
`SurfaceCacheUpdateSlot`) learn that `keysUav == sentinel` means "no cell". Cost: the record's
meaning widens (already true since stage 3 added the camera row for consumers without a PerFrameCB).

**Chosen: B.** It is the smallest diff that covers all three named paths, and it is the only one
that reaches the deferred PS without editing it.

### 3.2 Shadow visibility at an SDF hit

The TLAS writers trace a `RayQuery` per kept light. The SDF consumers have no TLAS (the gather
shaders "contain no ray-query instructions and remain usable without DXR"), so each kept light gets
one **field shadow trace of the sun's kind** in its own consumer: `TraceSdfRay(..., 2u, normal)`
in `sdf_reflections.hlsli`, `TraceGDF` from the lifted hit in the radiance-cache trace. The trace
stops `kSurfaceCacheSdfShadowClearance` = 10 cm short of the light (twice the field's 5 cm hit
tolerance: the expanded field registers a surface early and a light sits inside its fixture's
band); a hit or an exhausted march shadows the light, as it does for the sun.

### 3.3 Which lights a hit traces (GI-10) and the cost bound

Per hit the cost is `M` unshadowed evaluations (one 80-byte load and ~30-60 ALU each, the LTC
form factor for a rect) plus `K` shadow traces (a sphere trace of up to `traceSteps` 3D taps for an
SDF consumer, one `RayQuery` for a TLAS writer). The traces dominate by two orders of magnitude,
so **K is the cost knob and M the safety valve**:

- **K-reservoir selection** (`surface_cache_light_select.hlsli`, contract section "GI-10"): the
  hit streams the list once; with at most K relevant lights (w > 0) it keeps them all with weight 1
  (the stage-2 sum, bit for bit); with more it keeps K independent weighted reservoirs (Chao 1982),
  each holding light i with probability `w_i / W` and worth `W / (K w_i)`. The expectation of the
  sum over the kept slots is the sum over all lights (section 5), for every K >= 1 and any light
  count, so one shadow trace per SDF hit (`r.GI.LocalLights.SdfLights` = 1) is already unbiased;
  the cache writers keep K = `r.GI.SurfaceCache.LocalLights` = 4. Duplicate slots are merged into
  one trace. The stage-2 **K-strongest truncation stays under `r.GI.LocalLights.TopK`** for A/B.
- Alternatives weighed: systematic sampling (lower variance, but two passes over the list);
  sampling without replacement (needs inclusion probabilities; not worth it); a world-space light
  grid (bounded per-cell cost regardless of M - the right follow-up for scenes with hundreds of
  relevant lights, but a new subsystem: CPU build, buffers, record fields; not justified here).
- **The CPU cap** (`SurfaceCacheRankLights`, `r.GI.LocalLights.MaxLights` = 64): with more records
  than the cap, the frame keeps the ones that can give a receiver inside the probe volume the most
  irradiance (intensity, a rect's times its area, over the squared distance from the light to the
  volume; zero when its range cannot reach it) and drops the rest. With <= 64 lights nothing is
  dropped. This is the **one truncation** of the path; it bounds the per-hit scan of the hit-heavy
  consumers once per frame instead of per hit.

### 3.4 Emissive

The TLAS writers already carry `GITrace_HitEmissive`; the record's emissive flag now reaches them
without the cache (`r.GI.LocalLights.Emissive`, default on), so DDGI, RT reflections and the DXR
gather add the hit mesh's emission exactly as they do with the cache on. **At an SDF hit there is
nothing to read** (section 2). Two ways exist and neither is in this change:

- *Emissive proxy lights*: convert emissive mesh instances to point / rect records on the CPU.
  Cheap and uniform, but biased near large emitters (a ceiling panel as a point), needs a stop
  distance for the shadow ray through the emitter's own hull, and double-counts with the engine's
  own precedent of pairing an emissive quad with an explicit rect light
  (`scripts/rendering/surface-cache-locallight.uzscene`).
- *A GDF emissive channel*: a per-voxel mean emission beside the reflectance (one more R11G11B10
  volume per cascade, ~32 MB at 128^3 x 4; the composite reads the material table's per-mesh
  emission). Principled (Lumen keeps emissive on its surface cache cards), a separate task.

**Decision needed (flagged, not guessed):** emissive at SDF hits ships as neither; the SDF paths
get local lights only. Recommendation: the GDF emissive channel as its own rulebook task.

### 3.5 Gating and the default

`r.GI.LocalLights` **defaults to 0**. The default frame binds no record without the cache, and with
the cache on and the switch off every stage-3 expression is unchanged (section 6), so the default
and OFF outputs are byte-identical. The default was kept off because this change is perf-sensitive
and reaches the user only through a close reading; **flipping it to 1 after the AFK validation
(section 8) is the recommended follow-up** - the finding is "high" precisely because the default
frame has no local-light GI.

## 4. The change

Shaders (`runtime/shaders/runtime/gi/`):

- `surface_cache_contract.hlsli`: the record's last pad becomes `sdfLocalLights` (K for the SDF
  consumers; 96 bytes unchanged, the layout test's name map holds on both sides); flag
  `kSurfaceCacheFlagLightsTopK` (1024); `kSurfaceCacheSdfShadowClearance`; the scalar reservoir
  math (`SurfaceCacheSelectionUniform`, `SurfaceCacheReservoirUniform`, `SurfaceCacheReservoirAccepts`,
  `SurfaceCacheReservoirWeight`, `SurfaceCacheSelectionEnumerates`) - scalar so the gtest runs it.
- **new** `surface_cache_light_select.hlsli` (no ray-query code): `SurfaceCacheLightIrradianceOverPi`
  (moved from `surface_cache_lights.hlsli`), the hit seed (`SurfaceCacheLightSeed` hashes the hit
  position for the SDF consumers, whose rays rotate every frame; the TLAS writers hash the area
  sample they already draw), the rect area sample, the shadow target, and `SurfaceCacheSelectLights`
  (exact enumeration / K reservoirs / K strongest, compile-time indexed arrays as before).
- `surface_cache_lights.hlsli`: `SurfaceCacheLocalLightRadianceK` over the shared selection with
  `RayQuery` visibility; `SurfaceCacheLocalLightRadiance` keeps its signature (K = `localLights`).
- `surface_cache.hlsli`: `SurfaceCacheQuery` returns "no cell" and `SurfaceCacheUpdateSlot` returns
  "no slot" when `keysUav` is the sentinel (the table-less record). With the cache on the sentinel
  never occurs: no change.
- `sdf_reflections.hlsli`: `SdfReflectionLocalLightIrradianceOverPi` (field shadow traces) and its
  Lambert term in `ShadeSdfReflectionHit` wherever the sun is shaded inline (a cache miss, DirectMode 1;
  a readable cell under DirectMode 0 returns before it, its sun layer already holding the TLAS writers'
  local lights). Under `UZ_GI_HIT_SPECULAR` the term takes the LUT's diffuse weight like the sun's
  Lambert; the lobe stays the sun's. The SDF-writes diagnostic feeds it into the cell's sun layer.
- `radiance_cache_trace_cs.hlsl`: `RadianceCacheLocalLightIrradianceOverPi` (`TraceGDF` from the
  hit lifted by 2 x kSurfaceEpsilon, the sun's origin) and its term in the inline branch; it joins
  the direct layer (`pathStats.y`, DirectMode 1).
- `dxr_diffuse_gather.hlsli`: the TLAS term with the gather's K (`sdfLocalLights`) and bias, seeded by
  the hit position; scaled by the variant's albedo and LUT weight.
- DDGI trace and RT reflections: **no shader change** - the record reaches them as before, the two
  guards turn their query / update into a miss, and the local-light + emissive terms they already
  add on a miss run.

CPU (`runtime/engine/renderer/`):

- `gi/surface_radiance_cache.h/.cpp`: CVars `r.GI.LocalLights` (0), `.SdfLights` (1), `.MaxLights`
  (64), `.Emissive` (1), `.TopK` (0) and their accessors; `SdfConsumersUseRecord()` /
  `DdgiConsumerBound()` = the stage-3 switch (`SdfConsumersBound()`, unchanged: reads or writes; `.DDGI`)
  OR `r.GI.LocalLights` - a consumer takes the published record for either of its parts, and whether one
  was published this frame stays `GetParamsSrv`'s answer; `SurfaceCacheLightRank` / `SurfaceCacheRankLights` (the cap); `SurfaceCacheLightingRecord`
  (the table-less record, pure); `EnsureRecordResources` (the record and light rings alone, split
  out of `EnsureResources`); `PublishLightingRecord` (builds, ranks and uploads the list, writes
  the record, marks the frame published); `FrameInputs::giRadius`; `Resolve` sets `sdfLocalLights`,
  ranks the list and sets the A/B flag when the switch is on (with it off: unchanged).
- `frame/frame_gi_passes.cpp`: `RegisterSurfaceCacheResolvePass` registers
  `RegisterGILightingRecordPass` in the cache's place when the cache is off (same point of the
  frame, once per frame, the `LightingCB` pad written the same way); the DDGI binding uses
  `DdgiConsumerBound()`; both passes pass the probe grid's half-diagonal as `giRadius`.
- `scene/scene_renderer_impl.h`: the declaration.

Tests: `runtime/tests/engine/renderer/test_surface_cache.cpp`, section "GI-01 / GI-10" (section 7).

## 5. Correctness: the estimator

Let the hit see lights `i = 1..M` with unshadowed Lambert terms `f_i` (RGB), relevance
`w_i = luminance(f_i) > 0`, visibility `V_i`, `W = sum_i w_i`. The direct term is `D = sum_i f_i V_i`.

- **M <= K (exact).** Every relevant light is kept with weight 1: the estimate *is* `D` and it is
  the stage-2 sum in the same order (the first K relevant lights fill the slots in scan order, as
  the old top-K did when nothing was dropped). Bit for bit.
- **M > K (reservoirs).** Reservoir `s` streams the M lights with Chao's update (accept candidate
  `i` with probability `w_i / W_i`, `W_i` the running sum including `w_i`), so it ends holding light
  `i` with probability exactly `w_i / W`. Its estimate is `f_{i_s} V_{i_s} W / (K w_{i_s})`, and
  `E[f_i V_i (W / w_i) 1{i_s = i}] = (w_i / W) f_i V_i W / w_i = f_i V_i`; summing over the K slots
  gives `E[estimate] = sum_i f_i V_i = D`. Unbiased for every K >= 1. Merging duplicate slots sums
  their weights for one trace: a regrouping of the same sum.
- **Variance.** With `w_i = luminance(f_i)`, every slot's *unshadowed* estimate has luminance
  `w_i W / (K w_i) = W / K`: the unshadowed luminance of the hit is exactly `W` on every frame, so the
  only randomness is in chroma and in visibility, and no estimate exceeds the unshadowed total (no
  fireflies). The 20-candle corridor gets `W` times the chroma and visibility of one candle drawn
  in proportion to its contribution; the probe EMA, the cache cells and the gather's temporal
  accumulation average that out. The stage-2 rule gave the K brightest candles and nothing else.
- **Variates.** One hash per candidate (`SurfaceCacheSelectionUniform`, XXH32 of (seed, i), 24 bits)
  shifted per slot by the golden ratio modulo 1: for a fixed slot the sequence over candidates is
  uniform and independent, so each reservoir is a valid sampler; across slots the shifts stratify,
  which lowers the variance and never biases a slot. SDF consumers seed with the hit position:
  the gather's and the probes' rays rotate per frame, so successive hits of one receiver land on
  different positions and seeds, while ReSTIR GI's replayed target (the same position again) stays
  deterministic, which its resampling assumes.
- **The cap** is the one biased step (a dropped light contributes nothing). It acts only beyond
  `.MaxLights` records, drops by a global rank and is reported as such.

## 6. Byte-identity of the OFF path

With `r.GI.LocalLights 0`:

- Cache off (the default): no record is published, `GetParamsSrv` is the sentinel for every
  consumer, the `LightingCB` pad stays the sentinel; every consumer takes the branch it took before.
- Cache on: the record carries `sdfLocalLights = 0` and no `LightsTopK` flag; the list is built
  under the same condition and not ranked; the SDF consumers return from the new term before
  touching the list (`localLambert = albedo * 0`), and every stage-3 expression keeps its shape
  with the term added last (`x + 0.0 == x` for every finite `x`). The cache writers' selection:
  at most K relevant lights = the stage-2 sum in the stage-2 order; more than K = the reservoir
  estimate (the GI-10 fix, the only behaviour change under a non-default setting), or the stage-2
  truncation with `.TopK 1`.
- The shader **binaries** of the deferred lighting PS, the SSGI / gather permutations and the
  radiance-cache trace do change (they now contain the dormant selection code), so their pass
  timings are to be re-measured with the switch off (section 8, A/B 0) - the stage-2 note in
  `surface_cache_lights.hlsli` measured +0.1 ms on the reflection shader for the same reason.

## 7. CPU tests (`test_surface_cache.cpp`, GI-01 / GI-10)

- The record: `sdfLocalLights` at byte 92 on both sides, 96 bytes kept, default 0; the A/B flag
  disjoint from every stage flag and the debug field; the clearance wider than the TLAS bias.
- The defaults: every `r.GI.LocalLights*` default as listed; the stage-3 predicate `SdfConsumersBound()`
  keeps its meaning (true at the defaults, the pre-existing stage-3 test), and with the cache off and the
  switch off nothing is published: a fresh cache answers the sentinel and `PublishLightingRecord` refuses.
- `SurfaceCacheLightingRecord`: every table field the sentinel, no stage flag, the list and both K,
  the A/B flag, the no-light case.
- The rank and the cap: inside / past / out of reach of the region, the 1 m floor, the rect's area,
  the no-region case; the cap keeps the highest ranks in scan order, ties to the earlier record,
  leaves small lists alone, the unreachable light goes first.
- The selection, run on the CPU with the contract's variates over scalar relevances (7 lights, one
  dead, two shadowed, one half shadowed): for K = 1..4 the mean over 20 000 seeds is within 1.5 %
  of the exact shadowed sum in luminance and in a chroma channel; every hit's unshadowed luminance
  is exactly W; at most K traces; with K >= the relevant count the selection enumerates in scan
  order with weight 1; nothing with no relevant light or K = 0.

What the CPU cannot pin: the HLSL loop's compile-time indexing, the field shadow traces and the
end-to-end energy - section 8.

## 8. GPU validation plan (for the AFK window)

Build a clean tree first (the working tree carries unrelated WIP that breaks the build). Captures:
`runtime/build/bin/uzengine.exe --project <p> --frames 240 --screenshot <png> --screenshot-frame 240
--cvar k=v ...` (`application_args.cpp`); compare with the `max_code_delta` helper of
`scripts/rendering/area-light-shadows/verify.py` or any per-pixel max-|delta| over the PNGs.

**V0 - OFF path byte-identity (must pass first).**
1. `sample/projects/sponza.uzproject`, default CVars, HEAD build vs this build: `max_code_delta 0`.
2. The same with `--cvar r.GI.SurfaceCache=1 --cvar r.GI.SurfaceCache.LocalLights=4` on
   `scripts/rendering/surface-cache-locallight.uzproject` (one rect light: at most K relevant lights
   at every hit, so the cache path must be bit-identical too): `max_code_delta 0`.
3. Pass timings with the switch off (RenderDoc or the engine's profiler): `DeferredLighting`,
   `SSGI_*`, `RadianceCache_Trace`, `RT_Reflections` within noise of HEAD (expect <= +0.1 ms each).

**V1 - GI-01, the SDF gather and the deferred SDF reflections.**
`scripts/rendering/surface-cache-locallight-gi.uzproject` (the lamp's bounce on diffuse receivers
seen from the floor; `r.GI.FinalGather 1`, `r.GI.Reflections 1`; the scene has no sun entity and a
black sky, so the rect light / emissive fixture is the only light). Three captures:
- A: `r.GI.LocalLights=0` (default) - the receivers outside the lamp's direct pool are black;
- B: `r.GI.LocalLights=1` - the receivers facing the lit block show the lamp's bounce (the block's
  colour), the SDF reflections of the lit block show it lit; `--cvar r.Lighting.DebugMode=3`
  (the irradiance view) isolates the gather;
- C: `r.GI.SurfaceCache=1` (stage 3 reads on) with `r.GI.LocalLights=0` - the reference the finding
  measured against: B must land within the cache's own noise of C on the receivers (report the
  ROI mean ratio B/C; expect 0.8-1.2, the cache averages hundreds of samples, B is one trace per
  hit per frame under the gather's own accumulation).
Also B with `r.GI.LocalLights.SdfLights=4`: less noise, same mean (the estimate is unbiased for any K).

**V2 - GI-01, the radiance-cache probes.**
Same project, `r.GI.FinalGather 0`, `r.GI.Reflections 0` so the probe SH is what the deferred
lighting consumes (`r.RadianceCache 1`): A vs B as above on the receivers; `r.GI.RadianceCache.Diagnostic=1`
logs the probes' mean sun-term luminance (`pathStats.y`, now including the local lights): it must
rise from ~0 (A) to > 0 (B) on the probes near the block.

**V3 - GI-01, the TLAS writers without the cache.**
`scripts/rendering/surface-cache-locallight.uzproject` (RT reflections of the off-screen lit block)
with `r.GI.SurfaceCache=0`: A `r.GI.LocalLights=0` (the reflected block is unlit, the emissive quad
dark) vs B `r.GI.LocalLights=1` (lit block, lit emissive quad) vs C `r.GI.SurfaceCache=1` (stage 2):
B within the cache's noise of C. With `r.RayTracing.GI=1` the same on the DDGI-lit receivers.

**V4 - GI-10, the selection.**
`scripts/rendering/lights-reference-400.uzproject` (400 lights) or Sponza with the lights of
`sample/content/scenes/` that carry many point lights, `r.GI.LocalLights=1`,
`r.GI.LocalLights.SdfLights=1`:
- `r.GI.LocalLights.TopK=1` vs `0` on a receiver lit by more than K lights: the reservoir capture
  (0) is brighter where the truncation dropped lights, and its temporal mean over 240 frames is
  stable (no flicker at the K boundary when the camera glides); the `TopK=1` capture is darker and
  deterministic.
- `r.GI.LocalLights.MaxLights=8` vs `64` with 400 lights: the cap removes distant lights only
  (the near receivers unchanged within noise), and `RadianceCache_Trace` / `SSGI` timings drop with
  the cap (the scan is the per-hit cost the cap bounds).

**V5 - perf with the switch on** (Sponza, interior pose, `r.GI.LocalLights=1`, the scene's point
lights): report `SSGI_*`, `DeferredLighting`, `RadianceCache_Trace` deltas against V0.3. Expectation:
one extra sphere trace per gather hit (`SdfLights 1`), shorter than the sun's; if the gather's delta
exceeds its sun-shadow cost, the shadow clearance or the trace steps for shadow rays are the knobs,
not K.

**Expected visible result:** interiors lit by local lights receive bounced light of the lit
surfaces' colour from every GI path, the sun-only frame unchanged where the switch is off.

## 9. Open decisions for the task owner

1. **Default of `r.GI.LocalLights`**: 0 in this change (byte-identical default); flip to 1 once V0-V5
   pass and the perf delta is accepted.
2. **Emissive at SDF hits**: GDF emissive channel (recommended, separate task) vs proxy lights.
3. **`r.GI.LocalLights.SdfLights` default** (1): raise to 2 if V1's noise on mirrors (SDF
   reflections with roughness <= 0.04 take one ray per pixel and no temporal pass) is judged visible.
