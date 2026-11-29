> **Created 2026-11-23 from the Fable lighting review.** Findings + code citations: `E:/UzmiEngine/_evidence/lighting/review-2026-11-23/` (findings.md/json per slice). Not started.

## 1. Implementation
- [ ] 1.1 [GI-03, medium] No back-face handling, probe classification or relocation; back-face hits leak light (ddgi_probe_common.hlsli:276). Add classification/relocation + back-face rejection (Chebyshev + normal-weight floor only partially mitigate).
- [ ] 1.2 [GI-13, low] GI-ReSTIR correctness rests on a CPU gate the shader does not encode (RR survival) — encode it in the shader.
- [ ] 1.3 [GI-17, low] DDGI second-bounce lookup ignores the depth atlas and reads the nearest texel without visibility.
- [ ] 1.4 [GI-21, low] DDGI irradiance EMA has no first-write replace and a hardcoded 0.12 alpha.
- [ ] 1.5 [GI-22, low] DDGI diagnostics (CVar string lookups per dispatch) run in the production path — gate them out.

## 2. Tail (mandatory — enforced by rulebook v5.3.0)
- [ ] 2.1 Update or create documentation covering the implementation
- [ ] 2.2 Write tests covering the new behavior
- [ ] 2.3 Run tests and confirm they pass
