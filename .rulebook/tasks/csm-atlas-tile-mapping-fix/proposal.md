# Proposal: Fix CSM shadow-atlas tile V-axis mapping for 5-8 cascades

## Why
shadow.hlsli::GetCascadeTileOffset uses 1/cols for both U and V, but ShadowAtlas::Init allocates cols x rows tiles (3x2 / 4x2 for 5-8 cascades). Sun shadows are wrong for every cascade whenever farShadowCascadeCount > 0 (exposed via the Lua light API). Latent at the 4-cascade default.

## What Changes
- **DS-01** (high): GetCascadeTileOffset uses 1/cols for U and V; atlas is cols x rows. Fix the V-axis divisor so 5-8 cascade sun shadows are correct; add a regression test across cascade counts.

## Impact
- Source: findings from the 2026-11-23 Fable lighting review (E:/UzmiEngine/_evidence/lighting/review-2026-11-23/).
- Breaking change: NO — correctness/quality/perf improvements to existing lighting.
- Severity mix: high.
