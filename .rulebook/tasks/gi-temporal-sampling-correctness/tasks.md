> **Created 2026-11-23 from the Fable lighting review.** Findings + code citations: `E:/UzmiEngine/_evidence/lighting/review-2026-11-23/` (findings.md/json per slice). Not started.

## 1. Implementation
- [ ] 1.1 [GI-04, medium] Sun shadow rays at GI hit points are capped at the GI trace distance — large occluders beyond it are missed.
- [ ] 1.2 [GI-05, medium] SSGI temporal accumulation ignores motion vectors and has no history clamp (ghosting/smearing under motion).
- [ ] 1.3 [GI-06, medium] GI-ReSTIR temporal reuse reads the previous reservoir at the same pixel index — add camera reprojection like DI.
- [ ] 1.4 [GI-18, low] SSGI-ReSTIR initial pass reconstructs geometric normal differently than the rest of SSGI.
- [ ] 1.5 [GI-19, low] Legacy screen-space SSGI march compares against a fabricated depth ramp.
- [ ] 1.6 [GI-09, medium] WaitIdle on the per-frame path whenever a GPU buffer grows (materials, lights, BVH) — make growth async/double-buffered.

## 2. Tail (mandatory — enforced by rulebook v5.3.0)
- [ ] 2.1 Update or create documentation covering the implementation
- [ ] 2.2 Write tests covering the new behavior
- [ ] 2.3 Run tests and confirm they pass
