# Proposal: GI local-light + emissive coverage across all GI paths

## Why
Local lights and emissive meshes only reach global illumination through the opt-in surface cache. The SDF final gather, SDF reflections and the radiance-cache probes shade hits with sun + sky only; DDGI / RT reflections add the local-light term only when the cache record is bound. Interiors lit by local lights therefore get no bounced/indirect contribution unless the surface cache is enabled.

## What Changes
- **GI-01** (high): Local lights + emissive reach GI only via the opt-in surface cache (radiance_cache_trace_cs:748-796, sdf_reflections.hlsli:246-310); make local-light + emissive contribution available to the SDF final gather, SDF reflections and radiance-cache probes without requiring the surface cache.
- **GI-10** (medium): Surface-cache local lights keep the K strongest deterministically; the remainder are dropped — revisit the selection (stochastic/importance) so dropped lights still contribute.

## Impact
- Source: findings from the 2026-11-23 Fable lighting review (E:/UzmiEngine/_evidence/lighting/review-2026-11-23/).
- Breaking change: NO — correctness/quality/perf improvements to existing lighting.
- Severity mix: high, medium.
