# Proposal: Local shadow atlas: per-tile culling/caching, deterministic allocation, dead-code cleanup

## Why
Every local shadow tile redraws the full draw list each frame with no light-range/face culling or caching, tiles are handed out first-come by component order (shadow presence depends on scene order, with a silent cap), and there is a dead second PCSS implementation plus dead CVars/fields.

## What Changes
- **DS-04** (medium): Every local shadow tile re-draws the whole draw list each frame — add per-tile light-range/face culling + caching for static lights.
- **DS-05** (medium): Tile allocation is first-come by component order with a silent cap (spots before points) — make allocation deterministic/priority-based and surface the cap.
- **DS-12** (low): Remove dead shadow_pcss.hlsli, dead ShadowDataCB fields, dead CVars and dead EvalIBL lacking WorldToCubemap.

## Impact
- Source: findings from the 2026-11-23 Fable lighting review (E:/UzmiEngine/_evidence/lighting/review-2026-11-23/).
- Breaking change: NO — correctness/quality/perf improvements to existing lighting.
- Severity mix: medium, medium, low.
