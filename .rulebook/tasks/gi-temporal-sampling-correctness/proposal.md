# Proposal: GI temporal + sampling correctness (SSGI/GI-ReSTIR/GI-hit shadows) + async buffer growth

## Why
Several GI temporal/sampling paths are incorrect or stalling: SSGI temporal accumulation ignores motion vectors and has no history clamp, GI-ReSTIR temporal reuse has no camera reprojection (DI does), sun shadow rays at GI hits are capped at the GI trace distance, two SSGI paths reconstruct geometric normals inconsistently, and a per-frame WaitIdle stalls on any GPU buffer growth.

## What Changes
- **GI-04** (medium): Sun shadow rays at GI hit points are capped at the GI trace distance — large occluders beyond it are missed.
- **GI-05** (medium): SSGI temporal accumulation ignores motion vectors and has no history clamp (ghosting/smearing under motion).
- **GI-06** (medium): GI-ReSTIR temporal reuse reads the previous reservoir at the same pixel index — add camera reprojection like DI.
- **GI-18** (low): SSGI-ReSTIR initial pass reconstructs geometric normal differently than the rest of SSGI.
- **GI-19** (low): Legacy screen-space SSGI march compares against a fabricated depth ramp.
- **GI-09** (medium): WaitIdle on the per-frame path whenever a GPU buffer grows (materials, lights, BVH) — make growth async/double-buffered.

## Impact
- Source: findings from the 2026-11-23 Fable lighting review (E:/UzmiEngine/_evidence/lighting/review-2026-11-23/).
- Breaking change: NO — correctness/quality/perf improvements to existing lighting.
- Severity mix: medium, medium, medium, low, low, medium.
