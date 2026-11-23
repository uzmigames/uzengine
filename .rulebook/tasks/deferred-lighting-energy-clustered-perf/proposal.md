# Proposal: Deferred lighting energy fixes + clustered-light perf

## Why
The deferred combine has several energy and performance issues: the specular multi-scatter term reads the pre-replacement/pre-lightmap irradiance (lightmapped interiors leak unoccluded sky into metal specular), the glass path drops Lo and the opaque share, clustered light indexing is per-pixel divergent into a 43 KB cbuffer with a 640-light overflow fallback, plus several hard thresholds/floors.

## What Changes
- **DS-03** (medium): Specular multi-scatter uses cosineIrradiance (pre-SSGI-blend, pre-lightmap, untinted) — use the final indirect source so baked/GI-lit metals do not leak unoccluded sky. (Touches the baked-lightmap consume block.)
- **DS-09** (medium): ThinTranslucent (glass) path discards Lo and the (1-transmission) opaque share.
- **DS-11** (medium): Clustered path does per-pixel divergent indexing into a 43 KB light cbuffer and the overflow fallback evaluates all 640 lights (20x cost cliff) — restructure (structured buffer / tighter cluster lists).
- **DS-13** (low): Specular occlusion switches off at a hard metallic > 0.5 threshold — smooth it.
- **DS-16** (low): Sphere-light diffuse keeps raw 1/d^2 with a 1 mm^2 floor.
- **DS-17** (low): skyLightMinAmbient doubles as the AO floor for every GI source — decouple.
- **DS-19** (low): Contact-shadow length is a fraction of the far plane and the result is binary.

## Impact
- Source: findings from the 2026-11-23 Fable lighting review (E:/UzmiEngine/_evidence/lighting/review-2026-11-23/).
- Breaking change: NO — correctness/quality/perf improvements to existing lighting.
- Severity mix: medium, medium, medium, low, low, low, low.
