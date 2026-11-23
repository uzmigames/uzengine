# Proposal: Fix aerial-perspective volume integration

## Why
The AP volume writes per-slice segments (inscattering=0; throughput=1 per voxel, near/far = adjacent slice centres) while deferred_lighting_ps applies one sample as the camera-to-depth integral, so distance haze is far too weak. It also samples a multi-scatter LUT that no pass ever writes. Latent because r.AerialPerspective defaults false.

## What Changes
- **ATM-01** (high): AP volume stores per-slice segments but is consumed as the camera-to-depth integral — make the volume store the accumulated transmittance/inscatter (or the consumer integrate across slices).
- **ATM-05** (medium): AP volume samples a multi-scatter LUT that no pass writes — write it or remove the dependency.

## Impact
- Source: findings from the 2026-11-23 Fable lighting review (E:/UzmiEngine/_evidence/lighting/review-2026-11-23/).
- Breaking change: NO — correctness/quality/perf improvements to existing lighting.
- Severity mix: high, medium.
