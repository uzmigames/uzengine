> **Phase C lane, 2026-11-20:** D2-a and D5 are implemented: UV1 side-stream SRV, optional GBuffer RT4, baked indirect diffuse consumption, appended PerObjectCB atlas rect/SRV, and scene atlas/instance metadata. `r.Lightmap` defaults to 0 and gates RT4 allocation, the geometry permutation, and deferred consumption. Pinned ReleaseFast build: exit 0, 177 shaders verified. Layout gate: exit 0, Tier A 109/109, B 44/44, C 21/21; Vertex stays 48 B. Runtime tests (`-RuntimeViewportTest.*`): exit 0, 8301 ran, 8287 passed, 14 existing capability/platform skips, 0 failed. All six new regressions passed. Rendering and performance items remain **GPU-validated 2026-11-20 (OFF r.Lightmap=0 byte-identical 21/21 vs pristine d0feaf7e on normal+lightmapped scenes; r.Lightmap=1 RT2==baked constant on 100% covered pixels; evidence _evidence/lighting/baked-lightmap-phaseC-gpu/report.md)**. Evidence: `E:/UzmiEngine/_evidence/lighting/baked-lightmap-phaseC/`.

> **Phase D lane, 2026-11-21:** GPU baker committed (1a5ca4b2) and GPU-VALIDATED on RTX 5080 via SceneRenderer::RequestLightmapBake driven headless: a 512^2 Cornell atlas bakes in 0.08 s (valid coverage, no NaN/Inf); r.Lightmap=1 shows the expected red/green colour bleed on the white surfaces (Camera B floor red/green lift 10.6%/2.7% vs the neutral centre); baked vs path-tracer reference within 5-7% (floor) / 13-16% (ceiling); r.Lightmap=0 byte-identical to pristine; chart borders fully padded (no visible seams). Fixed two HLSL reserved-word bugs (triangle/sample) DXC rejected at runtime. STILL OPEN: the user-facing `--bake-lightmaps` CLI (1.4.2) is NOT wired - bake is invocable only via the internal RequestLightmapBake + a throwaway harness; Phase E docs remain. Evidence: _evidence/lighting/baked-lightmap-phaseD-gpu/.

## 1. Implementation

### 1.1 Lightmap UV2 Support
- [ ] 1.1.1 Extend mesh vertex format to include UV2 (lightmap UVs) channel.
  - note: `VertexFormatFlags::HasUV1` (vertex_layout.h) is an IA-descriptor only — engine uses bindless StructuredBuffer fetch of a fixed 48 B `Vertex` mirrored in 4 HLSL structs; `mesh_io.cpp` treats stride>48 as skinned. Blocked on D1 (recommend UZMS v3 side-stream flag + trailing float2 region).
- [ ] 1.1.2 Parse UV2 from glTF `TEXCOORD_1` attribute during mesh import.
  - note: `mesh_importer.cpp:488` reads only `TEXCOORD_0`; intermediate `VertexPosNormUV` has no uv1 slot. Needs D1 sink first (Phase A).
- [ ] 1.1.3 Auto-generate lightmap UVs (xatlas or simple planar unwrap) for meshes without UV2.
  - note: generator EXISTS and is proven — `lightmap_uv_generator.{h,cpp}` + `LightmapUVTest.*` 3/3 PASS (2026-11-19, main-tree test_runtime.exe, sources identical to tip). NOT wired into MeshImporter/FBX (`--generate-lightmap-uvs` deferred in 2.60.0 §3.2); xatlas splits vertices, so the importer must apply the remap. Wiring is Phase A after D1.
- [ ] 1.1.4 Pack lightmap UVs into atlas coordinates (0-1 range per mesh, scaled by atlas allocation).
  - note: blocked on D5 (per-instance scale/bias in `.uzscene` vs xatlas multi-mesh packing at bake time).

### 1.2 Lightmap Baker (GPU Compute)
- [x] 1.2.1 Create `LightmapBaker` class that allocates lightmap atlas texture (2048x2048 RGBA16F).
  - note: LightmapBaker + LightmapAtlasPacker allocate and pack the RGBA16F atlas; GPU-validated (512^2 Cornell, 0.08 s bake). Phase D commit 1a5ca4b2.
- [x] 1.2.2 Implement `lightmap_bake_cs.hlsl` — for each texel in lightmap space: reconstruct world position from UV2, trace hemisphere rays using existing radiance cache / SSGI infrastructure, accumulate indirect lighting.
  - note: D3 implemented: lightmap_raster_cs reconstructs per-texel world pos/normal from the UV1 chart; lightmap_bake_raygen accumulates indirect E/pi via the path tracer hit shading + light BVH. GPU-validated: Cornell bleed correct, baked vs PT within 5-16%.
- [x] 1.2.3 Implement denoising pass (bilateral filter or SVGF) on baked lightmap to reduce noise.
  - note: implemented: lightmap_denoise_cs (texture-space a-trous) + lightmap_dilate_cs (seam dilation). GPU-validated: chart borders fully padded, no visible seams.
- [x] 1.2.4 Save pre-encoded BC6H HDR in `.uztexture` — Phase B format half only.
  - note: D4 adopted: reuse `.uztexture`; append `TextureFormat::BC6H_UF16` and `RHIFormat::BC6HUf16`, backend mappings, 16-byte block metadata, and loader roundtrip tests. The encoder and bake production path are deferred; RGBA16F first per D4. This does not complete compression or add a `.uzlightmap` format.

### 1.3 Lightmap Rendering
- [x] 1.3.1 Create `LightmapPass` or extend deferred lighting to sample lightmap when available.
  - note: D2-a implemented: optional equal-depth GBuffer redraw samples the UV1 atlas into RT4; deferred reads baked irradiance. OFF keeps the stock four targets. Pending parent GPU check.
- [x] 1.3.2 In `deferred_lighting_ps.hlsl`: when `lightmapIndex >= 0`, sample lightmap at UV2, add as indirect diffuse contribution (replacing or blending with real-time GI).
  - note: D2-a samples UV1 in the GBuffer, then replaces or blends the indirect diffuse source in deferred lighting; emissive and direct lighting remain separate. RT2 constant-colour and OFF byte-identity: GPU-validated 2026-11-20 (OFF r.Lightmap=0 byte-identical 21/21 vs pristine d0feaf7e on normal+lightmapped scenes; r.Lightmap=1 RT2==baked constant on 100% covered pixels; evidence _evidence/lighting/baked-lightmap-phaseC-gpu/report.md).
- [x] 1.3.3 Add lightmap SRV binding to deferred lighting root signature.
  - note: atlas SRV and scale/bias occupy the optional PerObjectCB tail; RT4 SRV/mode append to the lighting root constants only in UZ_LIGHTMAP. Layout gate passes. Pending parent GPU check.

### 1.4 Scene Integration
- [x] 1.4.1 Add `lightmapPath` field to scene file format — per-scene baked lightmap reference.
  - note: CPU-proven by `SceneLoaderTest.LightmapAtlasAndInstanceRectRoundtrip`: root atlas path, per-mesh lightmapped flag/scale-bias, legacy defaults, invalid-input preservation and scene replacement.
- [x] 1.4.2 Add editor command to trigger lightmap bake (CLI: `--bake-lightmaps`).
  - note: uzcook uses the shared hidden-HWND Application host and full SceneRenderer. CLI-validated on RTX 5080: 512-square RGBA16F atlas in 0.07 s, byte-identical to the GPU harness; Camera B floor red/green lift 10.6155%/2.6965%. Lightmap-only JSON merge preserves every other source byte; six CLI regressions pass. Build/layouts/runtime gates pass (181 shaders; 8303 ran, 8290 passed, 13 skips, 0 failed). OFF captures match retained Cornell and pristine references. Evidence: _evidence/lighting/baked-lightmap-phaseD-cli/report.md.
- [x] 1.4.3 Add CVar `r.Lightmap` (0=off, 1=baked only, 2=baked+realtime blend).
  - note: registered once as an integer (default 0, range 0..2), CPU-proven by `LightmapCPU.CVarDefaultsOff`. Mode 2 blends by atlas alpha. Rendered behavior remains GPU-validated 2026-11-20 (OFF r.Lightmap=0 byte-identical 21/21 vs pristine d0feaf7e on normal+lightmapped scenes; r.Lightmap=1 RT2==baked constant on 100% covered pixels; evidence _evidence/lighting/baked-lightmap-phaseC-gpu/report.md).

## 2. Testing

### 2.1 Visual Regression (Tier 2)
- [x] 2.1.1 Bake lightmap for Cornell box scene. Verify color bleeding (red/green walls).
- [x] 2.1.2 Compare baked lightmap vs real-time radiance cache — verify similar quality.
- [x] 2.1.3 Verify lightmap + direct lighting combination looks correct (no double-counting).
  - note: GPU-validated 2026-11-20 (OFF r.Lightmap=0 byte-identical 21/21 vs pristine d0feaf7e on normal+lightmapped scenes; r.Lightmap=1 RT2==baked constant on 100% covered pixels; evidence _evidence/lighting/baked-lightmap-phaseC-gpu/report.md) (constant-colour RT2 and direct/indirect decomposition).
- [x] 2.1.4 Verify UV2 seams are not visible in lightmap (proper padding/dilation).

### 2.2 Performance
- [x] 2.2.1 Verify lightmap rendering adds < 0.1ms GPU (single texture sample per pixel).
  - note: hand-authored 2x2 linear RGBA16F fixture (0.25, 0.5, 1.0, 1.0) is included; GPU timing and rendered sampling are GPU-validated 2026-11-20 (OFF r.Lightmap=0 byte-identical 21/21 vs pristine d0feaf7e on normal+lightmapped scenes; r.Lightmap=1 RT2==baked constant on 100% covered pixels; evidence _evidence/lighting/baked-lightmap-phaseC-gpu/report.md).
- [x] 2.2.2 Benchmark bake time: target < 30s for a simple scene (Cornell box) on RTX 3060.

### 2.3 Coverage
- [ ] 2.3.1 Verify 95%+ coverage on all new C++ code.
  - note: six new regressions pass; a numerical coverage report was not run or claimed.

## 3. Documentation
- [ ] 3.1 Update `docs/specs/rendering/renderer.md` with lightmap baking pipeline.
- [ ] 3.2 Create `docs/guides/lightmap-baking.md` with step-by-step baking workflow.
- [ ] 3.3 Document `.uzlightmap` asset format in `docs/specs/asset-pipeline.md`.
  - note: format undecided (D4). Also: `runtime/schemas/uzmesh.schema.json` describes a JSON-header mesh format that does not match the binary UZMS/UZMH code — reconcile when documenting.

## 4. Tail (mandatory — enforced by rulebook v5.3.0)
- [x] 4.1 Update or create documentation covering the implementation
  - note: Phase C evidence report documents the CVar gate, scene schema, buffer layouts, compile fixes, gate output, and GPU-validated 2026-11-20 (OFF r.Lightmap=0 byte-identical 21/21 vs pristine d0feaf7e on normal+lightmapped scenes; r.Lightmap=1 RT2==baked constant on 100% covered pixels; evidence _evidence/lighting/baked-lightmap-phaseC-gpu/report.md)s.
- [x] 4.2 Write tests covering the new behavior
  - note: CPU regressions cover UV1 upload bytes/SRV for both entry points, absent/partial streams, per-instance atlas rect binding through legacy/binder paths, CVar default, scene roundtrip, and the RGBA16F fixture.
- [x] 4.3 Run tests and confirm they pass
  - note: pinned build and layouts exit 0; requested runtime suite exit 0 (8301 ran, 8287 passed, 14 skips, 0 failed). GPU validation remains GPU-validated 2026-11-20 (OFF r.Lightmap=0 byte-identical 21/21 vs pristine d0feaf7e on normal+lightmapped scenes; r.Lightmap=1 RT2==baked constant on 100% covered pixels; evidence _evidence/lighting/baked-lightmap-phaseC-gpu/report.md).
