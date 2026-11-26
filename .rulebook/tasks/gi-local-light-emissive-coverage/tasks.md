> **Created 2026-11-23 from the Fable lighting review.** Findings + code citations: `E:/UzmiEngine/_evidence/lighting/review-2026-11-23/` (findings.md/json per slice).
> **2026-11-26: implemented behind `r.GI.LocalLights` (default 0, byte-identical default frame).** Design, cost bound, unbiasedness argument and the GPU validation plan: `docs/specs/rendering/gi-local-light-coverage.md`. Emissive at SDF hits has no data source (the GDF carries distance + reflectance only) and is left as a flagged decision (GDF emissive channel vs proxy lights) in that doc, section 3.4 / 9.

## 1. Implementation
- [x] 1.1 [GI-01, high] Local lights + emissive reach GI only via the opt-in surface cache (radiance_cache_trace_cs:748-796, sdf_reflections.hlsli:246-310); make local-light + emissive contribution available to the SDF final gather, SDF reflections and radiance-cache probes without requiring the surface cache. (Local lights on all three SDF paths + the DXR gather with field / ray shadow traces; emissive without the cache on the TLAS writers; the GI lighting record published without the table under `r.GI.LocalLights`.)
- [x] 1.2 [GI-10, medium] Surface-cache local lights keep the K strongest deterministically; the remainder are dropped — revisit the selection (stochastic/importance) so dropped lights still contribute. (K-reservoir selection, unbiased for every K, exact with at most K relevant lights; `r.GI.LocalLights.TopK` keeps the truncation for A/B.)

## 2. Tail (mandatory — enforced by rulebook v5.3.0)
- [x] 2.1 Update or create documentation covering the implementation (`docs/specs/rendering/gi-local-light-coverage.md`, a cross-reference in `surface-radiance-cache.md`)
- [x] 2.2 Write tests covering the new behavior (`runtime/tests/engine/renderer/test_surface_cache.cpp`, section GI-01 / GI-10)
- [ ] 2.3 Run tests and confirm they pass (not run in the WIP-broken working tree: the gtest target and the GPU plan of the doc's section 8 run in a clean tree)
