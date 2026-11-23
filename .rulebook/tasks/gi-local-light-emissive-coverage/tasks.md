> **Created 2026-11-23 from the Fable lighting review.** Findings + code citations: `E:/UzmiEngine/_evidence/lighting/review-2026-11-23/` (findings.md/json per slice). Not started.

## 1. Implementation
- [ ] 1.1 [GI-01, high] Local lights + emissive reach GI only via the opt-in surface cache (radiance_cache_trace_cs:748-796, sdf_reflections.hlsli:246-310); make local-light + emissive contribution available to the SDF final gather, SDF reflections and radiance-cache probes without requiring the surface cache.
- [ ] 1.2 [GI-10, medium] Surface-cache local lights keep the K strongest deterministically; the remainder are dropped — revisit the selection (stochastic/importance) so dropped lights still contribute.

## 2. Tail (mandatory — enforced by rulebook v5.3.0)
- [ ] 2.1 Update or create documentation covering the implementation
- [ ] 2.2 Write tests covering the new behavior
- [ ] 2.3 Run tests and confirm they pass
