> **Created 2026-11-23 from the Fable lighting review.** Findings + code citations: `E:/UzmiEngine/_evidence/lighting/review-2026-11-23/` (findings.md/json per slice). Not started.

## 1. Implementation
- [ ] 1.1 [DS-03, medium] Specular multi-scatter uses cosineIrradiance (pre-SSGI-blend, pre-lightmap, untinted) — use the final indirect source so baked/GI-lit metals do not leak unoccluded sky. (Touches the baked-lightmap consume block.)
- [ ] 1.2 [DS-09, medium] ThinTranslucent (glass) path discards Lo and the (1-transmission) opaque share.
- [ ] 1.3 [DS-11, medium] Clustered path does per-pixel divergent indexing into a 43 KB light cbuffer and the overflow fallback evaluates all 640 lights (20x cost cliff) — restructure (structured buffer / tighter cluster lists).
- [ ] 1.4 [DS-13, low] Specular occlusion switches off at a hard metallic > 0.5 threshold — smooth it.
- [ ] 1.5 [DS-16, low] Sphere-light diffuse keeps raw 1/d^2 with a 1 mm^2 floor.
- [ ] 1.6 [DS-17, low] skyLightMinAmbient doubles as the AO floor for every GI source — decouple.
- [ ] 1.7 [DS-19, low] Contact-shadow length is a fraction of the far plane and the result is binary.

## 2. Tail (mandatory — enforced by rulebook v5.3.0)
- [ ] 2.1 Update or create documentation covering the implementation
- [ ] 2.2 Write tests covering the new behavior
- [ ] 2.3 Run tests and confirm they pass
