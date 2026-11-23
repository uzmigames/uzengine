# Proposal: Atmosphere consistency: unify sun quantity, wire inert SkyAtmosphereCB fields, planet shadow

## Why
Four different sun quantities drive sky, AP, clouds and fog; half of SkyAtmosphereCB is inert (ozone, Mie absorption, skyLuminanceFactor, multi-scatter); there is no planet-shadow test for the sun in the sky/AP/IBL; and the sky IBL re-bake is a synchronous WaitIdle + SH readback.

## What Changes
- **ATM-03** (medium): No planet-shadow test for the sun in the sky, AP volume and IBL capture.
- **ATM-04** (medium): Half of SkyAtmosphereCB is inert (ozone, Mie absorption, skyLuminanceFactor, multi-scatter) — wire or remove.
- **ATM-06** (medium): Four different sun quantities drive sky/AP/clouds/fog — unify into one source of truth.
- **ATM-07** (low): Sky IBL re-bake is a synchronous WaitIdle + SH readback every ~30 passes — make async.

## Impact
- Source: findings from the 2026-11-23 Fable lighting review (E:/UzmiEngine/_evidence/lighting/review-2026-11-23/).
- Breaking change: NO — correctness/quality/perf improvements to existing lighting.
- Severity mix: medium, medium, medium, low.
