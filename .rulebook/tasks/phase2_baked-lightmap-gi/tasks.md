> **Lane note 2026-11-19 (Phase A CPU plumbing):** D1-B adopted: optional UZMS v3 UV1 side stream, with unflagged v2 bytes preserved and runtime `Vertex` still 48 B. Completed below: 1.1.1 CPU/format half, 1.1.2, 1.1.3 importer wiring, 4.2 and 4.3 for Phase A. Pinned Zig build: exit 0, 174 shaders; layouts 107/44/21 agree; CPU suite: 8295 ran, 8282 passed, 13 existing platform/capability skips, 0 failed, exit 0. `LightmapUVStream.*` 9/9 and existing `LightmapUVTest.*` 3/3 pass. No GPU binding, baking, BC6H, sampling, scene integration, or render behavior was added. All remaining work is Phase B/C/D/E, still gated on D2-D5. Assessment: `E:/UzmiEngine/_evidence/lighting/baked-lightmap/report.md`; implementation and crash-fix evidence: `E:/UzmiEngine/_evidence/lighting/baked-lightmap-phaseA/report.md`.

## 1. Implementation

### 1.1 Lightmap UV2 Support
- [x] 1.1.1 Extend mesh format to include UV2 (lightmap UVs) channel — Phase A CPU/format half only.
  - note: D1-B implemented: `kUzMeshFlag_HasLightmapUV`, trailing float2 per vertex after optional skeleton path, `Mesh::lightmapUVs`, v2 golden-byte identity, flagged and legacy skinned loads proven. Main UV1 vertex strides remain 48/56 B. GPU-side binding/fetch remains unchecked work for Phase C after D2.
- [x] 1.1.2 Parse UV2 from glTF `TEXCOORD_1` attribute during mesh import.
  - note: glTF UV1 and FBX UV set 1 reach the CPU mesh side stream. Tests preserve UV-to-position correspondence through vertex fetch remapping and exercise FBX alternate and malformed mappings.
- [x] 1.1.3 Auto-generate lightmap UVs (xatlas or simple planar unwrap) for meshes without UV2 — Phase A importer wiring.
  - note: opt-in `uzcook --generate-lightmap-uvs` reaches glTF/FBX importers and cache invalidation. Default OFF. xatlas split remap is applied to geometry, UV0, tangents, indices, and FBX bone data. Cube split/remap and opt-in tests pass. Per-instance atlas allocation remains 1.1.4.
- [ ] 1.1.4 Pack lightmap UVs into atlas coordinates (0-1 range per mesh, scaled by atlas allocation).
  - note: blocked on D5 (per-instance scale/bias in `.uzscene` vs xatlas multi-mesh packing at bake time).

### 1.2 Lightmap Baker (GPU Compute)
- [ ] 1.2.1 Create `LightmapBaker` class that allocates lightmap atlas texture (2048x2048 RGBA16F).
  - note: nothing exists. Phase D, after D3.
- [ ] 1.2.2 Implement `lightmap_bake_cs.hlsl` — for each texel in lightmap space: reconstruct world position from UV2, trace hemisphere rays using existing radiance cache / SSGI infrastructure, accumulate indirect lighting.
  - note: SSGI is screen-space and cannot drive a bake; radiance cache is a sparse probe cache. Engine has a DXR path tracer + light BVH (`passes/pathtracing`) — recommended bake engine (D3). World pos per texel needs a UV1-chart raster pass first.
- [ ] 1.2.3 Implement denoising pass (bilateral filter or SVGF) on baked lightmap to reduce noise.
  - note: NRD exists but is screen-space; texture-space à-trous + seam dilation recommended. Phase D.
- [ ] 1.2.4 Compress and save lightmap as `.uzlightmap` asset (BC6H compressed HDR).
  - note: no BC6H anywhere (`RHIFormat` has BC1/3/4/5/7 only; `.uztexture` `TextureFormat` likewise; basis_universal BC6H encoder sources present but only the transcoder is compiled). Blocked on D4 (recommend reuse `.uztexture` + BC6H enums; RGBA16F allowed first). Phase B.

### 1.3 Lightmap Rendering
- [ ] 1.3.1 Create `LightmapPass` or extend deferred lighting to sample lightmap when available.
  - note: blocked on D2 — deferred is a fullscreen pass with no UV1; GBuffer (4 MRT) has no UV1/baked-irradiance channel. Recommend UE5-style: gbuffer_ps samples at UV1 → new RT4, deferred consumes. Phase C, gated by `r.Lightmap` default 0.
- [ ] 1.3.2 In `deferred_lighting_ps.hlsl`: when `lightmapIndex >= 0`, sample lightmap at UV2, add as indirect diffuse contribution (replacing or blending with real-time GI).
  - note: not implementable as written (no UV2 in the deferred pass); re-scope per D2. Must keep the RT2 indirect-only split correct and not fold into emissiveHDR.
- [ ] 1.3.3 Add lightmap SRV binding to deferred lighting root signature.
  - note: follows D2 (bindless index in PerFrameCB/PerObjectCB; cbuffer-layout gate `npm run test:layouts`). Phase C.

### 1.4 Scene Integration
- [ ] 1.4.1 Add `lightmapPath` field to scene file format — per-scene baked lightmap reference.
  - note: `.uzscene` JSON loader/serializer exists (`ecs/loaders/scene_loader`); also needs per-entity scale/bias + static flag (D5). Phase C.
- [ ] 1.4.2 Add editor command to trigger lightmap bake (CLI: `--bake-lightmaps`).
  - note: Phase D.
- [ ] 1.4.3 Add CVar `r.Lightmap` (0=off, 1=baked only, 2=baked+realtime blend).
  - note: not added in this lane (no CVar invented without the feature behind it). Phase C, default 0.

## 2. Testing

### 2.1 Visual Regression (Tier 2)
- [ ] 2.1.1 Bake lightmap for Cornell box scene. Verify color bleeding (red/green walls).
- [ ] 2.1.2 Compare baked lightmap vs real-time radiance cache — verify similar quality.
- [ ] 2.1.3 Verify lightmap + direct lighting combination looks correct (no double-counting).
- [ ] 2.1.4 Verify UV2 seams are not visible in lightmap (proper padding/dilation).

### 2.2 Performance
- [ ] 2.2.1 Verify lightmap rendering adds < 0.1ms GPU (single texture sample per pixel).
  - note: Phase C can prove the sampling path with a hand-authored constant-colour lightmap before any baker exists.
- [ ] 2.2.2 Benchmark bake time: target < 30s for a simple scene (Cornell box) on RTX 3060.

### 2.3 Coverage
- [ ] 2.3.1 Verify 95%+ coverage on all new C++ code.
  - note: Phase A has passing CPU regression tests; percentage coverage was not measured.

## 3. Documentation
- [ ] 3.1 Update `docs/specs/rendering/renderer.md` with lightmap baking pipeline.
- [ ] 3.2 Create `docs/guides/lightmap-baking.md` with step-by-step baking workflow.
- [ ] 3.3 Document `.uzlightmap` asset format in `docs/specs/asset-pipeline.md`.
  - note: format undecided (D4). Also: `runtime/schemas/uzmesh.schema.json` describes a JSON-header mesh format that does not match the binary UZMS/UZMH code — reconcile when documenting.

## 4. Tail (mandatory — enforced by rulebook v5.3.0)
- [ ] 4.1 Update or create documentation covering the implementation
  - note: Phase A evidence is recorded externally; full feature documentation remains Phase E after D2-D5.
- [x] 4.2 Write tests covering the new behavior — Phase A only.
  - note: `test_lightmap_uv_stream.cpp` covers v2/v3 serialization, skinned compatibility, source UV1, malformed FBX mappings, opt-in generation and chart-split remapping.
- [x] 4.3 Run tests and confirm they pass — Phase A only.
  - note: full requested filter `-RuntimeViewportTest.*`: 8295 ran, 8282 passed, 13 existing platform/capability skips, 0 failed, exit 0; new suite 9/9 and existing xatlas suite 3/3.
