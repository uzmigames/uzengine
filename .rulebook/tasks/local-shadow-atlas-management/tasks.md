> **Created 2026-11-23 from the Fable lighting review.** Findings + code citations: `E:/UzmiEngine/_evidence/lighting/review-2026-11-23/` (findings.md/json per slice). Not started.

## 1. Implementation
- [ ] 1.1 [DS-04, medium] Every local shadow tile re-draws the whole draw list each frame — add per-tile light-range/face culling + caching for static lights.
- [ ] 1.2 [DS-05, medium] Tile allocation is first-come by component order with a silent cap (spots before points) — make allocation deterministic/priority-based and surface the cap.
- [ ] 1.3 [DS-12, low] Remove dead shadow_pcss.hlsli, dead ShadowDataCB fields, dead CVars and dead EvalIBL lacking WorldToCubemap.

## 2. Tail (mandatory — enforced by rulebook v5.3.0)
- [ ] 2.1 Update or create documentation covering the implementation
- [ ] 2.2 Write tests covering the new behavior
- [ ] 2.3 Run tests and confirm they pass
