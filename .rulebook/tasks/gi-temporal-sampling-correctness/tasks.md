> **Created 2026-11-23 from the Fable lighting review.** Findings + code citations: `E:/UzmiEngine/_evidence/lighting/review-2026-11-23/` (findings.md/json per slice).
> **2026-11-26:** 1.1-1.6, 2.1, 2.2 implemented from a close reading of HEAD (no build/run: the working tree carried unrelated WIP). Design notes, helper reuse and the AFK GPU validation plan: `docs/specs/rendering/gi-temporal-sampling-correctness.md`. GI-05 is behind `r.SSGI.TemporalVelocity` / `r.SSGI.TemporalClampGamma` (default off/0 = byte-identical); GI-04 and GI-19 change the default frame (pure correctness fixes); GI-06 / GI-18 touch opt-in paths only; GI-09 changes no pixel.

## 1. Implementation
- [x] 1.1 [GI-04, medium] Sun shadow rays at GI hit points are capped at the GI trace distance — large occluders beyond it are missed.
- [x] 1.2 [GI-05, medium] SSGI temporal accumulation ignores motion vectors and has no history clamp (ghosting/smearing under motion).
- [x] 1.3 [GI-06, medium] GI-ReSTIR temporal reuse reads the previous reservoir at the same pixel index — add camera reprojection like DI.
- [x] 1.4 [GI-18, low] SSGI-ReSTIR initial pass reconstructs geometric normal differently than the rest of SSGI.
- [x] 1.5 [GI-19, low] Legacy screen-space SSGI march compares against a fabricated depth ramp.
- [x] 1.6 [GI-09, medium] WaitIdle on the per-frame path whenever a GPU buffer grows (materials, lights, BVH) — make growth async/double-buffered.

## 2. Tail (mandatory — enforced by rulebook v5.3.0)
- [x] 2.1 Update or create documentation covering the implementation
- [x] 2.2 Write tests covering the new behavior (`runtime/tests/engine/renderer/test_gi_temporal_sampling.cpp`)
- [ ] 2.3 Run tests and confirm they pass (blocked on a clean-tree build; then the GPU plan in the spec's section 8)
