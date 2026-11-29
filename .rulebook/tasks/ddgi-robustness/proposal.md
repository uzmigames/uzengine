# Proposal: DDGI robustness: back-face classification, depth-aware second bounce, EMA, diagnostics

## Why
DDGI has several correctness and quality gaps: it shades back-face hits as lit surfaces with no probe classification/relocation, its second-bounce lookup ignores the depth atlas, its irradiance EMA has no first-write replace and a hardcoded alpha, and per-dispatch diagnostics run in the production path.

## What Changes
- **GI-03** (medium): No back-face handling, probe classification or relocation; back-face hits leak light (ddgi_probe_common.hlsli:276). Add classification/relocation + back-face rejection (Chebyshev + normal-weight floor only partially mitigate).
- **GI-13** (low): GI-ReSTIR correctness rests on a CPU gate the shader does not encode (RR survival) — encode it in the shader.
- **GI-17** (low): DDGI second-bounce lookup ignores the depth atlas and reads the nearest texel without visibility.
- **GI-21** (low): DDGI irradiance EMA has no first-write replace and a hardcoded 0.12 alpha.
- **GI-22** (low): DDGI diagnostics (CVar string lookups per dispatch) run in the production path — gate them out.

## Impact
- Source: findings from the 2026-11-23 Fable lighting review (E:/UzmiEngine/_evidence/lighting/review-2026-11-23/).
- Breaking change: NO — correctness/quality/perf improvements to existing lighting.
- Severity mix: medium, low, low, low, low.
